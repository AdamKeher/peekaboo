#include "CoreLoader.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <dlfcn.h>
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
    dlclose(library);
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
