#include "FakeMidiInput.h"

#ifdef _WIN32

#include <windows.h>
// mmsystem.h needs windows.h first; the blank line stops include sorting swapping them.

#include <mmsystem.h>

#include <cstring>
#include <iterator>

namespace adm::test {
namespace {

using InputCallback = void(CALLBACK*)(HMIDIIN, UINT, DWORD_PTR, DWORD_PTR, DWORD_PTR);

int g_device; // its address is the handle
InputCallback g_callback = nullptr;
bool g_started = false;

HMIDIIN Handle() { return reinterpret_cast<HMIDIIN>(&g_device); }

MMRESULT WINAPI Open(LPHMIDIIN handle, UINT, DWORD_PTR callback, DWORD_PTR, DWORD)
{
    g_callback = reinterpret_cast<InputCallback>(callback);
    *handle = Handle();
    return MMSYSERR_NOERROR;
}

MMRESULT WINAPI Header(HMIDIIN, LPMIDIHDR, UINT) { return MMSYSERR_NOERROR; }

MMRESULT WINAPI Start(HMIDIIN)
{
    g_started = true;
    return MMSYSERR_NOERROR;
}

MMRESULT WINAPI Stop(HMIDIIN)
{
    g_started = false;
    return MMSYSERR_NOERROR;
}

struct StandIn
{
    const char* name;
    void* function;
};

const StandIn kStandIns[] = {
    {"midiInOpen", reinterpret_cast<void*>(&Open)},
    {"midiInPrepareHeader", reinterpret_cast<void*>(&Header)},
    {"midiInUnprepareHeader", reinterpret_cast<void*>(&Header)},
    {"midiInAddBuffer", reinterpret_cast<void*>(&Header)},
    {"midiInStart", reinterpret_cast<void*>(&Start)},
    {"midiInStop", reinterpret_cast<void*>(&Stop)},
    {"midiInReset", reinterpret_cast<void*>(&Stop)},
    {"midiInClose", reinterpret_cast<void*>(&Stop)},
};

} // namespace

bool InstallFakeMidiInput(void* library)
{
    g_callback = nullptr;
    g_started = false;
    auto* base = static_cast<uint8_t*>(library);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    const auto& imports = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (imports.VirtualAddress == 0)
        return false;
    size_t found = 0;
    for (auto* from =
             reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + imports.VirtualAddress);
         from->Name != 0; ++from) {
        const auto* name =
            reinterpret_cast<const IMAGE_THUNK_DATA*>(base + from->OriginalFirstThunk);
        auto* slot = reinterpret_cast<IMAGE_THUNK_DATA*>(base + from->FirstThunk);
        for (; name->u1.AddressOfData != 0; ++name, ++slot) {
            if (IMAGE_SNAP_BY_ORDINAL(name->u1.Ordinal))
                continue;
            const auto* import =
                reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(base + name->u1.AddressOfData);
            for (const StandIn& standIn : kStandIns) {
                if (std::strcmp(reinterpret_cast<const char*>(import->Name), standIn.name) != 0)
                    continue;
                DWORD before = 0;
                if (!VirtualProtect(&slot->u1.Function, sizeof(slot->u1.Function), PAGE_READWRITE,
                                    &before))
                    return false;
                slot->u1.Function = reinterpret_cast<ULONG_PTR>(standIn.function);
                VirtualProtect(&slot->u1.Function, sizeof(slot->u1.Function), before, &before);
                ++found;
            }
        }
    }
    return found == std::size(kStandIns);
}

bool FakeMidiInputStarted() { return g_started; }

void SendFakeMidi(uint32_t message)
{
    if (g_callback && g_started)
        g_callback(Handle(), MIM_DATA, 0, message, 0);
}

} // namespace adm::test

#else

namespace adm::test {

bool InstallFakeMidiInput(void*) { return false; }

bool FakeMidiInputStarted() { return false; }

void SendFakeMidi(uint32_t) {}

} // namespace adm::test

#endif
