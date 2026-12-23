#include "CoreLoader.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#include <signal.h>
#include <unistd.h>
#include <cerrno>
#include <filesystem>
#include <map>
#include <mutex>
#include <set>
#ifdef __APPLE__
#include <sys/clonefile.h>
#endif
#endif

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

#ifndef _WIN32
// The images opened for a machine, each known by an address inside it (its
// peekaboo_core_get_api): dladdr() says whether that address is still mapped after dlclose(),
// whatever path the image came from.
struct MachineImages
{
    std::mutex mutex;
    std::map<void*, const void*> open; // handle -> its image's anchor
    std::set<const void*> used;        // images that built a machine and are still loaded
    CoreImageCounts counts;
    int copySerial = 0;
};

MachineImages& Images()
{
    static MachineImages images;
    return images;
}

const void* Anchor(void* library) { return Symbol(library, "peekaboo_core_get_api"); }

namespace fs = std::filesystem;

// This process's private copies: <temp>/peekaboo-core-<pid>/. Each copy is deleted as soon as it
// is open (its mapping keeps it), so the folder only outlives the process when it crashed between
// the copy and the open.
fs::path CopyFolder(long pid)
{
    std::error_code ec;
    return fs::temp_directory_path(ec) / ("peekaboo-core-" + std::to_string(pid));
}

// Another process's folder, left by a crash: gone with the process.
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
        if (pid == static_cast<long>(getpid()))
            continue;
        if (kill(static_cast<pid_t>(pid), 0) == -1 && errno == ESRCH) {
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
        fs::remove_all(CopyFolder(static_cast<long>(getpid())), ec);
    }
};

void* OpenPrivateCopy(const std::string& path, int serial, std::string* error)
{
    static std::once_flag leftovers;
    std::call_once(leftovers, RemoveLeftoverCopies);
    static CopyFolderAtExit atExit;

    const fs::path source = fs::absolute(fs::path(path));
    const fs::path folder = CopyFolder(static_cast<long>(getpid()));
    std::error_code ec;
    fs::create_directories(folder, ec);
    const fs::path copy = folder / (source.stem().string() + "-" + std::to_string(serial) +
                                    source.extension().string());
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
            *error = "Could not copy emulator core '" + path + "' to " + copy.string() +
                     (ec ? ": " + ec.message() : std::string{});
        return nullptr;
    }
    void* library = OpenCoreLibrary(copy.string(), error);
    fs::remove(copy, ec);
    fs::remove(folder, ec); // only when empty
    return library;
}
#endif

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
#ifdef _WIN32
    FreeLibrary(static_cast<HMODULE>(library));
#else
    MachineImages& images = Images();
    std::lock_guard<std::mutex> lock(images.mutex);
    const auto it = images.open.find(library);
    const void* anchor = it != images.open.end() ? it->second : nullptr;
    if (it != images.open.end())
        images.open.erase(it);
    dlclose(library);
    if (!anchor)
        return;
    Dl_info info{};
    if (dladdr(anchor, &info) != 0)
        ++images.counts.stillLoaded; // stays in `used`: never handed to a machine again
    else
        images.used.erase(anchor); // unloaded: another image may be mapped there later
#endif
}

void* OpenCoreLibraryForMachine(const std::string& path, std::string* error)
{
    void* library = OpenCoreLibrary(path, error);
#ifndef _WIN32
    if (!library)
        return nullptr;
    MachineImages& images = Images();
    std::lock_guard<std::mutex> lock(images.mutex);
    const void* anchor = Anchor(library);
    if (anchor && images.used.count(anchor) != 0) {
        // The image an earlier machine was built in, never unloaded: dlopen() of the same path
        // hands it back, with that machine's globals.
        dlclose(library);
        library = OpenPrivateCopy(path, ++images.copySerial, error);
        if (!library)
            return nullptr;
        anchor = Anchor(library);
        ++images.counts.copies;
    }
    if (anchor) {
        images.used.insert(anchor);
        images.open[library] = anchor;
    }
    ++images.counts.opened;
#endif
    return library;
}

CoreImageCounts GetCoreImageCounts()
{
#ifdef _WIN32
    return {};
#else
    MachineImages& images = Images();
    std::lock_guard<std::mutex> lock(images.mutex);
    return images.counts;
#endif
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
