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

// LoadLibrary / dlopen. nullptr, with `error` set, when the library won't open.
void* OpenCoreLibrary(const std::string& path, std::string* error = nullptr);
void CloseCoreLibrary(void* library);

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
