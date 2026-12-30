#include "CoreLoader.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#include <signal.h>
#include <unistd.h>
#include <cerrno>
#ifdef __APPLE__
#include <sys/clonefile.h>
#endif
#endif

#include <chrono>
#include <filesystem>
#include <map>
#include <mutex>
#include <set>
#include <thread>

namespace adm::pkc {
namespace {

void* Symbol(void* library, const char* name)
{
#ifdef _WIN32
    return reinterpret_cast<void*>(GetProcAddress(static_cast<HMODULE>(library), name));
#else
    return dlsym(library, name);
#endif
}

const PkcApi* NativeTable(void* library)
{
    const auto getApi = reinterpret_cast<PkcGetApiFn>(Symbol(library, "peekaboo_core_get_api"));
    return getApi ? getApi(PKC_ABI_MAJOR) : nullptr;
}

namespace fs = std::filesystem;

// An address inside the library's image, whatever path it came from.
const void* Anchor(void* library) { return Symbol(library, "peekaboo_core_get_api"); }

bool StillMapped(const void* anchor)
{
#ifdef _WIN32
    HMODULE module = nullptr;
    return GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                  GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                              static_cast<LPCSTR>(anchor), &module) != 0;
#else
    Dl_info info{};
    return dladdr(anchor, &info) != 0;
#endif
}

void CloseImage(void* library)
{
#ifdef _WIN32
    FreeLibrary(static_cast<HMODULE>(library));
#else
    dlclose(library);
#endif
}

long ProcessId()
{
#ifdef _WIN32
    return static_cast<long>(GetCurrentProcessId());
#else
    return static_cast<long>(getpid());
#endif
}

bool ProcessGone(long pid)
{
#ifdef _WIN32
    HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(pid));
    if (!process)
        return GetLastError() == ERROR_INVALID_PARAMETER; // no such process
    const bool ended = WaitForSingleObject(process, 0) == WAIT_OBJECT_0;
    CloseHandle(process);
    return ended;
#else
    return kill(static_cast<pid_t>(pid), 0) == -1 && errno == ESRCH;
#endif
}

// The images opened for a machine, each known by its anchor.
struct OpenImage
{
    const void* anchor = nullptr;
    fs::path copy; // the private copy it was opened from, while the file is there
};
struct MachineImages
{
    std::mutex mutex;
    std::map<void*, OpenImage> open; // by handle
    std::set<const void*> used;      // images that built a machine and are still loaded
    // Of those, the closed ones; true once a start has waited for it in vain.
    std::map<const void*, bool> closed;
    CoreImageCounts counts;
    int copySerial = 0;
};

MachineImages& Images()
{
    static MachineImages images;
    return images;
}

// Drops the closed images that have gone since: another image may be mapped there later.
void ForgetUnloaded(MachineImages& images)
{
    for (auto it = images.closed.begin(); it != images.closed.end();) {
        if (StillMapped(it->first)) {
            ++it;
            continue;
        }
        images.used.erase(it->first);
        it = images.closed.erase(it);
        --images.counts.stillLoaded;
    }
}

// Windows keeps a library loaded while a thread that began in it is still ending (the C runtime
// holds a reference for each), so a closed image can go some milliseconds after FreeLibrary():
// up to 160 on a loaded machine. One that hasn't gone after a second is waited for only once.
// Elsewhere a thread holds nothing, and an image still loaded stays loaded.
void WaitForLateUnload(MachineImages& images)
{
#ifdef _WIN32
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    for (;;) {
        {
            std::lock_guard<std::mutex> lock(images.mutex);
            ForgetUnloaded(images);
            const bool late = std::chrono::steady_clock::now() >= deadline;
            bool waiting = false;
            for (auto& [anchor, waited] : images.closed) {
                if (late)
                    waited = true;
                waiting = waiting || !waited;
            }
            if (!waiting)
                return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
#else
    std::lock_guard<std::mutex> lock(images.mutex);
    ForgetUnloaded(images);
#endif
}

// This process's private copies: <temp>/peekaboo-core-<pid>/. A copy is deleted as soon as it is
// open (its mapping keeps it), or on Windows, which won't delete a loaded library, once it is
// closed. So the folder outlives the process only when it crashed, or ended with a copy loaded.
fs::path CopyFolder(long pid)
{
    std::error_code ec;
    return fs::temp_directory_path(ec) / ("peekaboo-core-" + std::to_string(pid));
}

void RemoveCopy(const fs::path& copy)
{
    std::error_code ec;
    fs::remove(copy, ec);
    fs::remove(copy.parent_path(), ec); // only when empty
}

// Another process's folder, left behind: gone with the process.
void RemoveLeftoverCopies()
{
    std::error_code ec;
    const fs::path temp = fs::temp_directory_path(ec);
    if (ec)
        return;
    const std::string prefix = "peekaboo-core-";
    for (const auto& entry : fs::directory_iterator(temp, ec)) {
        const std::string name = entry.path().filename().string();
        if (name.rfind(prefix, 0) != 0 || name.size() == prefix.size())
            continue;
        const std::string digits = name.substr(prefix.size());
        if (digits.find_first_not_of("0123456789") != std::string::npos || digits.size() > 9)
            continue;
        const long pid = std::stol(digits);
        if (pid != ProcessId() && ProcessGone(pid)) {
            std::error_code removeError;
            fs::remove_all(entry.path(), removeError);
        }
    }
}

// This process's folder goes at exit, should a copy have been left in it.
struct CopyFolderAtExit
{
    ~CopyFolderAtExit()
    {
        std::error_code ec;
        fs::remove_all(CopyFolder(ProcessId()), ec);
    }
};

// Opens a private copy of `source`; `copy` is its file when that has to stay while it is open.
void* OpenPrivateCopy(const fs::path& source, int serial, fs::path& copy, std::string* error)
{
    static std::once_flag leftovers;
    std::call_once(leftovers, RemoveLeftoverCopies);
    static CopyFolderAtExit atExit;

    const fs::path folder = CopyFolder(ProcessId());
    std::error_code ec;
    fs::create_directories(folder, ec);
    copy = folder /
           (source.stem().string() + "-" + std::to_string(serial) + source.extension().string());
    fs::remove(copy, ec);
    bool made = false;
#ifdef __APPLE__
    // APFS shares the blocks: no data is copied.
    made = clonefile(source.c_str(), copy.c_str(), 0) == 0;
#endif
    if (!made)
        made = fs::copy_file(source, copy, fs::copy_options::overwrite_existing, ec);
    if (!made) {
        if (error)
            *error = "Could not copy emulator core '" + source.string() + "' to " + copy.string() +
                     (ec ? ": " + ec.message() : std::string{});
        return nullptr;
    }
#ifdef _WIN32
    void* library = LoadLibraryW(copy.c_str()); // the temp folder's name may not be ANSI
    if (!library) {
        if (error)
            *error = "Could not open emulator core '" + copy.string() + "'";
        RemoveCopy(copy);
    }
#else
    void* library = OpenCoreLibrary(copy.string(), error);
    RemoveCopy(copy);
    copy.clear();
#endif
    return library;
}

// The file an open library came from.
fs::path LibraryFile([[maybe_unused]] void* library, const std::string& path)
{
#ifdef _WIN32
    std::wstring name(32768, L'\0');
    name.resize(GetModuleFileNameW(static_cast<HMODULE>(library), name.data(),
                                   static_cast<DWORD>(name.size())));
    if (!name.empty())
        return fs::path(name);
#endif
    return fs::absolute(fs::path(path));
}

} // namespace

const char* CoreKindName(CoreKind kind)
{
    switch (kind) {
        case CoreKind::Native:
            return "native";
        default:
            return "unknown";
    }
}

void* OpenCoreLibrary(const std::string& path, std::string* error)
{
#ifdef _WIN32
    void* library = LoadLibraryA(path.c_str());
    if (!library && error)
        *error = "Could not open emulator core '" + path + "'";
#else
    void* library = dlopen(path.c_str(), RTLD_LAZY | RTLD_LOCAL);
    if (!library && error) {
        *error = "Could not open emulator core '" + path + "'";
        if (const char* err = dlerror())
            *error += std::string(": ") + err;
    }
#endif
    return library;
}

void CloseCoreLibrary(void* library)
{
    if (!library)
        return;
    MachineImages& images = Images();
    std::lock_guard<std::mutex> lock(images.mutex);
    OpenImage image;
    if (const auto it = images.open.find(library); it != images.open.end()) {
        image = it->second;
        images.open.erase(it);
    }
    CloseImage(library);
    if (!image.anchor)
        return;
    if (StillMapped(image.anchor)) {
        ++images.counts.stillLoaded; // stays in `used`: never handed to a machine again
        images.closed[image.anchor] = false;
    } else {
        images.used.erase(image.anchor); // unloaded: another image may be mapped there later
    }
    if (!image.copy.empty())
        RemoveCopy(image.copy);
}

void* OpenCoreLibraryForMachine(const std::string& path, std::string* error)
{
    MachineImages& images = Images();
    WaitForLateUnload(images);
    void* library = OpenCoreLibrary(path, error);
    if (!library)
        return nullptr;
    std::lock_guard<std::mutex> lock(images.mutex);
    OpenImage image;
    image.anchor = Anchor(library);
    if (image.anchor && images.used.count(image.anchor) != 0) {
        // The image an earlier machine was built in, still loaded: opening the same path hands it
        // back, with that machine's globals.
        const fs::path file = LibraryFile(library, path);
        CloseImage(library);
        library = OpenPrivateCopy(file, ++images.copySerial, image.copy, error);
        if (!library)
            return nullptr;
        image.anchor = Anchor(library);
        ++images.counts.copies;
    }
    if (image.anchor) {
        images.used.insert(image.anchor);
        images.open[library] = image;
    }
    ++images.counts.opened;
    return library;
}

CoreImageCounts GetCoreImageCounts()
{
    MachineImages& images = Images();
    std::lock_guard<std::mutex> lock(images.mutex);
    return images.counts;
}

CoreKind DetectCoreKind(void* library)
{
    if (!library)
        return CoreKind::Unknown;
    return Symbol(library, "peekaboo_core_get_api") ? CoreKind::Native : CoreKind::Unknown;
}

std::string CheckCoreLibrary(void* library, CoreKind kind)
{
    switch (kind) {
        case CoreKind::Native: {
            const PkcApi* api = NativeTable(library);
            if (!api)
                return "its peekaboo_core_get_api() has no table for ABI " +
                       std::to_string(PKC_ABI_MAJOR) + ".x";
            if (api->abi_major != PKC_ABI_MAJOR || api->abi_minor > PKC_ABI_MINOR)
                return "it speaks ABI " + std::to_string(api->abi_major) + "." +
                       std::to_string(api->abi_minor) + ", newer than this Peekaboo's " +
                       std::to_string(PKC_ABI_MAJOR) + "." + std::to_string(PKC_ABI_MINOR);
            if (!api->create || !api->destroy || !api->last_error)
                return "its table has no create(), destroy() or last_error()";
            return {};
        }
        default:
            return library ? "it is not a Peekaboo core (no peekaboo_core_get_api export)"
                           : "no library";
    }
}

std::string CoreLibraryVersion(void* library, CoreKind kind)
{
    if (kind == CoreKind::Native) {
        const PkcApi* api = NativeTable(library);
        return api && api->version ? std::string(api->version) : std::string{};
    }
    return {};
}

PkcStatus MakeCore(void* library, CoreKind kind, const PkcHost* host, MadeCore& out,
                   std::string* error)
{
    out = MadeCore{};
    out.kind = kind;
    PkcStatus status = PKC_E_UNSUPPORTED;
    if (kind == CoreKind::Native) {
        out.api = NativeTable(library);
        if (!out.api) {
            if (error)
                *error = "no peekaboo_core_get_api table for this ABI";
            return PKC_E_UNSUPPORTED;
        }
        status = out.api->create(host, &out.core);
    } else if (error) {
        *error = "not a Peekaboo core";
    }
    if (status != PKC_OK) {
        if (error && error->empty())
            *error = out.api ? out.api->last_error() : "no core API";
        out.core = nullptr;
    }
    return status;
}

} // namespace adm::pkc
