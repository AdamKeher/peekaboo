#pragma once

// CoreLoader.h - whether a library is a Peekaboo core, and how to make one (phase 1's core
// factory). A core exports peekaboo_core_get_api() and makes its own PkcCore (the WinUAE fork,
// external/winuae). AmigaEmulator opens, checks and makes every core through here. (Until phase
// 5's cutover a library without the export was checked as our PuAE fork, through an adapter.)

#include "peekaboo_core.h"

#include <string>

namespace adm::pkc {

enum class CoreKind {
    Unknown, // no library, or one without peekaboo_core_get_api
    Native,  // exports peekaboo_core_get_api
};

const char* CoreKindName(CoreKind kind);

// LoadLibrary / dlopen. nullptr, with `error` set, when the library won't open. For a look at
// the library (its exports, its version): a machine is built in one OpenCoreLibraryForMachine
// opened.
void* OpenCoreLibrary(const std::string& path, std::string* error = nullptr);
// Closes either kind of open; one OpenCoreLibraryForMachine made is counted (CoreImageCounts).
void CloseCoreLibrary(void* library);

// The library opened to build a machine in. The WinUAE fork's state is global and it builds one
// machine per loaded image (core-api.md F23), so each machine needs an image no machine has used
// yet, and closing the library has to unload it. Windows does. macOS's dyld never unloads an image
// with thread-local variables (cores before 2.0.9 have them), and glibc keeps one loaded while a
// thread still has a thread_local destructor to run. On those systems an image that built a
// machine and is still loaded is never handed out again: a private copy of the library is opened
// instead (a new image, with globals of its own) and deleted once it is open.
void* OpenCoreLibraryForMachine(const std::string& path, std::string* error = nullptr);

// What OpenCoreLibraryForMachine and CloseCoreLibrary have seen this run. All zero on Windows,
// where closing the library unloads it.
struct CoreImageCounts
{
    int opened = 0;      // images opened for a machine
    int stillLoaded = 0; // of those, closed but still loaded: each one's memory stays in use
    int copies = 0;      // private copies opened, because the last image was still loaded
};
CoreImageCounts GetCoreImageCounts();

// From the library's exports: peekaboo_core_get_api makes it native, whatever else it has.
CoreKind DetectCoreKind(void* library);

// Why the library can't be used as this kind, or empty. A native core: its table must exist for
// our ABI major and say a minor no newer than ours. Any other library isn't a Peekaboo core.
std::string CheckCoreLibrary(void* library, CoreKind kind);

// The version the library reports: a native core's PkcApi::version. Empty when it has none.
std::string CoreLibraryVersion(void* library, CoreKind kind);

// A machine's handle, and the table its calls go through: a native core's create().
struct MadeCore
{
    CoreKind kind = CoreKind::Unknown;
    const PkcApi* api = nullptr;
    PkcCore* core = nullptr;
};
PkcStatus MakeCore(void* library, CoreKind kind, const PkcHost* host, MadeCore& out,
                   std::string* error = nullptr);

} // namespace adm::pkc
