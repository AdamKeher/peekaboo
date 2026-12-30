#include "AmigaEmulator.h"

#include "AdfWrapper.h"
#include "ArMemoryAccess.h"
#include "AviRecorder.h"
#include "CdMedia.h"
#include "Constants.h"
#include "CoreWords.h"
#include "EmulatorOptions.h"
#include "ExecIntrospect.h"
#include "FfmpegRecorder.h"
#include "HostExecutableLauncher.h"
#include "KickstartRoms.h"
#include "Latin1Text.h"
#include "LaunchOptions.h"
#include "Logger.h"
#include "PortDeviceInput.h"
#include "WaveformCapture.h"
#include "WhdloadInstall.h"
#include "coreapi/CoreLoader.h"
#include "coreapi/KeyCodes.h"
#include "coreapi/NativeMachine.h"

#include <miniaudio.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

// Platform specific includes for dynamic loading
// Platform specific includes for dynamic loading
// ADM_NO_GL: built without the GUI's libraries (ADM_BUILD_GUI off). There is no display
// texture then, and no GLFW to read gamepads from.
#ifdef _WIN32
#ifndef ADM_NO_GL
#include <glad/glad.h>
#endif
#include <windows.h>
#undef CreateDirectory
#undef DeleteFile
#else
#include <dlfcn.h>
#ifndef ADM_NO_GL
#include <glad/glad.h>
#endif
#include <unistd.h>
#endif

#ifndef ADM_NO_GL
#include <GLFW/glfw3.h>
#endif

#include <stb_image_write.h> // declarations only; implementation in external/stb/stb_image_write_impl.cpp

namespace {
// PuAE's write-protect handling (disk_setwriteprotect -> diskfile_readonly) chmods the
// underlying image file on the host filesystem. A leftover read-only temp image would
// otherwise block both rewriting (ofstream open fails with EACCES) and deletion
// (throwing fs::remove terminates the app).
void ClearReadOnlyAttribute(const std::string& path)
{
    std::error_code ec;
    std::filesystem::permissions(path, std::filesystem::perms::owner_write,
                                 std::filesystem::perm_options::add, ec);
}

void RemoveTempDiskImage(std::string& path)
{
    if (path.empty())
        return;
    ClearReadOnlyAttribute(path);
    std::error_code ec;
    std::filesystem::remove(path, ec);
    if (ec)
        adm::core::Logger::Warn("Emulator: Failed to remove temp disk image {}: {}", path,
                                ec.message());
    path.clear();
}
} // namespace

// Libretro constants usually defined in libretro.h
#define RETRO_ENVIRONMENT_GET_OVERSCAN                       2
#define RETRO_ENVIRONMENT_GET_CAN_DUPE                       3
#define RETRO_ENVIRONMENT_SET_PIXEL_FORMAT                   10
#define RETRO_ENVIRONMENT_SET_MESSAGE                        6
#define RETRO_ENVIRONMENT_SET_MESSAGE_EXT                    60
#define RETRO_ENVIRONMENT_GET_LED_INTERFACE                  46
#define RETRO_ENVIRONMENT_SET_DISK_CONTROL_INTERFACE         25
#define RETRO_ENVIRONMENT_GET_DISK_CONTROL_INTERFACE_VERSION 57
#define RETRO_ENVIRONMENT_SET_DISK_CONTROL_EXT_INTERFACE     58
#define RETRO_ENVIRONMENT_SET_KEYBOARD_CALLBACK              12
#define RETRO_ENVIRONMENT_SET_CONTROLLER_INFO                35
#define RETRO_ENVIRONMENT_SET_SYSTEM_AV_INFO                 32
#define RETRO_ENVIRONMENT_SET_GEOMETRY                       37
#define RETRO_DEVICE_NONE                                    0
#define RETRO_DEVICE_JOYPAD                                  1
#define RETRO_DEVICE_MOUSE                                   2
#define RETRO_DEVICE_KEYBOARD                                3

#define RETRO_DEVICE_ID_MOUSE_X     0
#define RETRO_DEVICE_ID_MOUSE_Y     1
#define RETRO_DEVICE_ID_MOUSE_LEFT  2
#define RETRO_DEVICE_ID_MOUSE_RIGHT 3
// Redefinition removed: RETRO_DEVICE_ID_MOUSE_MIDDLE is defined in the header

struct retro_message
{
    const char* msg;
    unsigned frames;
};

typedef void (*retro_set_led_state_t)(int led, int state);

struct retro_led_interface
{
    retro_set_led_state_t set_led_state;
};

// Whether the core's own log is let through. Read on the emulation thread, written from the
// UI thread when the Emulator menu toggles it, so it is atomic rather than a plain bool.
static std::atomic<bool> g_coreVerboseLog{false};

// PUAE hands us everything it writes through this callback, and the libretro build of
// write_log() emits *all* of it at RETRO_LOG_INFO - warnings included. Filtering below
// RETRO_LOG_WARN therefore threw the whole core log away, which is why diagnostics that would
// have settled real questions (save_blitter_new()'s "BLITTER active while saving state" is the
// one that prompted this) have never been readable from inside Peekaboo.
//
// It is still off by default. PUAE at INFO writes several lines per save state and per disk
// event, this runs on the emulation thread, and at fifty frames a second the volume would bury
// the host's own log. The Emulator menu turns it on for as long as somebody is reading it.
//
// Levels are mapped rather than flattened: the old code logged everything as a warning, so the
// few genuine warnings that did get through were indistinguishable from ordinary chatter.
void adm::AmigaEmulator::SetCoreLogVerbose(bool enable)
{
    g_coreVerboseLog.store(enable, std::memory_order_relaxed);
}

bool adm::AmigaEmulator::IsCoreLogVerbose()
{
    return g_coreVerboseLog.load(std::memory_order_relaxed);
}

// PkcHost::log. The adapter has formatted the line (cut at 1 KB: UAE's help block is a few KB in
// one call, and a diagnostic is still a diagnostic with its tail cut off).
static void CoreHostLog(void*, uint32_t level, const char* text, size_t len)
{
    if (level < PKC_LOG_WARN && !g_coreVerboseLog.load(std::memory_order_relaxed))
        return;
    // Strip trailing newlines; Logger adds its own line terminator.
    std::string msg(text, len);
    while (!msg.empty() && (msg.back() == '\n' || msg.back() == '\r'))
        msg.pop_back();
    if (msg.empty())
        return;
    switch (level) {
        case PKC_LOG_ERROR:
            adm::core::Logger::Error("Core: {}", msg);
            break;
        case PKC_LOG_WARN:
            adm::core::Logger::Warn("Core: {}", msg);
            break;
        default:
            adm::core::Logger::Info("Core: {}", msg);
            break;
    }
}

namespace adm {

int AmigaEmulator::s_nextInstanceId = 0;

static const std::vector<AmigaModelInfo> kAmigaModels = {
    {AmigaModel::A500OG, "A500OG", "A500OG", "A500 OG - Amiga 500 (v1.3, OCS, 0.5MB Chip)", "512",
     "0", "0"},
    {AmigaModel::A500, "A500", "A500", "A500 - Amiga 500 (v1.3, OCS, 0.5MB Chip + 0.5MB Slow)",
     "512", "512", "0"},
    {AmigaModel::A500Plus, "A500+", "A500PLUS", "A500+ - Amiga 500+ (v2.04, ECS, 1MB Chip)", "1024",
     "0", "0"},
    {AmigaModel::A600, "A600", "A600", "A600 - Amiga 600 (v2.05, ECS, 2MB Chip + 8MB Fast)", "2048",
     "0", "8192"},
    {AmigaModel::A1200OG, "A1200OG", "A1200OG", "A1200 OG - Amiga 1200 (v3.1, AGA, 2MB Chip)",
     "2048", "0", "0"},
    {AmigaModel::A1200, "A1200", "A1200", "A1200 - Amiga 1200 (v3.1, AGA, 2MB Chip + 8MB Fast)",
     "2048", "0", "8192"},
    {AmigaModel::A2000OG, "A2000OG", "A2000OG",
     "A2000 OG - Amiga 2000 (v1.3, OCS, 0.5MB Chip + 0.5MB Slow)", "512", "512", "0"},
    {AmigaModel::A2000, "A2000", "A2000", "A2000 - Amiga 2000 (v2.04, ECS, 1MB Chip)", "1024", "0",
     "0"},
    {AmigaModel::A4030, "A4030", "A4030", "A4030 - Amiga 4000/030 (v3.1, AGA, 2MB Chip + 8MB Fast)",
     "2048", "0", "8192"},
    {AmigaModel::A4040, "A4040", "A4040", "A4040 - Amiga 4000/040 (v3.1, AGA, 2MB Chip + 8MB Fast)",
     "2048", "0", "8192"},
    // Same machine as A4040 (same coreId, same ROM), plus an 8 MB Zorro III uaegfx board. The
    // A4000 is the natural home for RTG: 68030/040 with a 32-bit address space, which is what a
    // Zorro III board needs. Nothing appears on the RTG screen until the guest has Picasso96
    // installed.
    {AmigaModel::A4040RTG, "A4040RTG", "A4040",
     "A4040 RTG - Amiga 4000/040 (v3.1, AGA, 2MB Chip + 8MB Fast + 8MB RTG)", "2048", "0", "8192"},
    {AmigaModel::CDTV, "CDTV", "CDTV", "CDTV - Amiga CDTV (v1.3+ext, ECS, 1MB Chip)", "1024", "0",
     "0"},
    {AmigaModel::CD32, "CD32", "CD32", "CD32 - Amiga CD32 (v3.1+ext, AGA, 2MB Chip)", "2048", "0",
     "0"},
    {AmigaModel::CD32FR, "CD32FR", "CD32FR",
     "CD32FR - Amiga CD32 (v3.1+ext, AGA, 2MB Chip + 8MB Fast)", "2048", "0", "8192"},
};

const AmigaModelInfo& GetAmigaModelInfo(AmigaModel model)
{
    for (const auto& info : kAmigaModels) {
        if (info.model == model)
            return info;
    }
    return kAmigaModels[1]; // Default to A500
}

const std::vector<AmigaModelInfo>& GetAllAmigaModels() { return kAmigaModels; }

AmigaEmulator::AmigaEmulator()
{
    m_instanceId = s_nextInstanceId++;
    m_fpsTimer = std::chrono::steady_clock::now();
    RefreshConnectedControllers();
}

AmigaEmulator::~AmigaEmulator()
{
    // The CoreAudio device is owned for the lifetime of this instance, not per core
    // load (see UnloadCore). Release it here, at the instance's true end of life.
    // It goes first so the audio thread — the device tap's producer — is stopped before the taps
    // are closed; the taps then flush everything that thread staged.
    ShutdownAudio();
    StopAllAudioRecording();
    UnloadCore();
    if (!m_hostLaunchWorkspacePath.empty()) {
        std::error_code ec;
        std::filesystem::remove_all(m_hostLaunchWorkspacePath, ec);
        if (ec) {
            core::Logger::Warn("Emulator: could not remove fast-launch workspace '{}': {}",
                               m_hostLaunchWorkspacePath, ec.message());
        }
    }
    if (m_ownsSaveDir && !m_saveDir.empty()) {
        std::error_code tempError;
        std::error_code absoluteError;
        auto tempDirectory = std::filesystem::absolute(
                                 std::filesystem::temp_directory_path(tempError), absoluteError)
                                 .lexically_normal();
        if (tempDirectory.filename().empty())
            tempDirectory = tempDirectory.parent_path();
        const auto saveDirectory =
            std::filesystem::absolute(m_saveDir, absoluteError).lexically_normal();
        const std::string filename = saveDirectory.filename().string();
        const bool isOwnedSessionDirectory = !tempError && !absoluteError &&
                                             saveDirectory.parent_path() == tempDirectory &&
                                             filename.starts_with("peekaboo_session_");
        if (!isOwnedSessionDirectory) {
            core::Logger::Warn("Emulator: refusing to remove unexpected save directory '{}'",
                               m_saveDir);
        } else {
            std::error_code removeError;
            std::filesystem::remove_all(saveDirectory, removeError);
            if (removeError) {
                core::Logger::Warn("Emulator: could not remove session save directory '{}': {}",
                                   m_saveDir, removeError.message());
            }
        }
    }
}

namespace {
std::string& CorePathOverride()
{
    static std::string path;
    return path;
}

// The library for a new machine (LoadCore, ReinitCore). Where the last machine's image was still
// loaded and stayed so (CoreLoader.h), the machine runs in a private copy, and the log says so:
// an image left loaded keeps its memory.
void* OpenCoreForMachine(const std::string& path, std::string& error)
{
    const pkc::CoreImageCounts before = pkc::GetCoreImageCounts();
    void* library = pkc::OpenCoreLibraryForMachine(path, &error);
    const pkc::CoreImageCounts after = pkc::GetCoreImageCounts();
    if (library && after.copies > before.copies)
        core::Logger::Info("Emulator: the last machine's core image is still loaded, so this "
                           "machine runs in a private copy of {} (core images this run: {} "
                           "opened, {} left loaded)",
                           path, after.opened, after.stillLoaded);
    return library;
}

// Closes a library OpenCoreForMachine opened, and says when the system kept its image.
void CloseCoreForMachine(void* library)
{
    const int before = pkc::GetCoreImageCounts().stillLoaded;
    pkc::CloseCoreLibrary(library);
    const pkc::CoreImageCounts after = pkc::GetCoreImageCounts();
    if (after.stillLoaded > before)
        core::Logger::Info("Emulator: the core library is still loaded after it was closed; the "
                           "next machine doesn't start in it (core images this run: {} opened, "
                           "{} left loaded)",
                           after.opened, after.stillLoaded);
}
} // namespace

void AmigaEmulator::SetDefaultCorePath(const std::string& path) { CorePathOverride() = path; }

std::string AmigaEmulator::GetDefaultCorePath()
{
    if (!CorePathOverride().empty())
        return CorePathOverride();
#if defined(_WIN32)
    return "./emulation/peekaboo_core.dll";
#elif defined(__APPLE__)
    return "./emulation/peekaboo_core.dylib";
#else
    return "./emulation/peekaboo_core.so";
#endif
}

std::string AmigaEmulator::DuplicateCoreToTemp()
{
    namespace fs = std::filesystem;
    fs::path src = GetDefaultCorePath();
    std::error_code ec;
    if (!fs::exists(src, ec)) {
        core::Logger::Error("Emulator: DuplicateCoreToTemp: source core not found: {}",
                            src.string());
        return {};
    }

#ifdef _WIN32
    const unsigned long pid = static_cast<unsigned long>(GetCurrentProcessId());
#else
    const unsigned long pid = static_cast<unsigned long>(getpid());
#endif
    // The process id keeps Peekaboos running side by side off each other's copy. A native core
    // is copied for the same reason as PuAE: its state is global too (no core sets
    // PKC_CAP_MULTI_INSTANCE yet), and a second image of the library is a second set of globals.
    fs::path dst = fs::temp_directory_path() /
                   ("adm_" + src.stem().string() + "_preview_" + std::to_string(pid) + "_" +
                    std::to_string(s_nextInstanceId) + src.extension().string());

    fs::copy_file(src, dst, fs::copy_options::overwrite_existing, ec);
    if (ec) {
        core::Logger::Error("Emulator: DuplicateCoreToTemp: copy failed: {}", ec.message());
        return {};
    }
    return dst.string();
}

bool AmigaEmulator::VerifyCore(const std::string& corePath, std::string& outError)
{
    void* handle = pkc::OpenCoreLibrary(corePath, &outError);
    if (!handle)
        return false;

    // The loader knows what makes a core usable: peekaboo_core_get_api, and its ABI.
    const std::string problem = pkc::CheckCoreLibrary(handle, pkc::DetectCoreKind(handle));
    pkc::CloseCoreLibrary(handle);

    if (problem.empty())
        return true;
    outError = "Emulator core '" + corePath + "' can't be used: " + problem + ".";
    return false;
}

std::string AmigaEmulator::ProbeVersion(const std::string& corePath)
{
    void* handle = pkc::OpenCoreLibrary(corePath);
    if (!handle)
        return {};
    const std::string version = pkc::CoreLibraryVersion(handle, pkc::DetectCoreKind(handle));
    pkc::CloseCoreLibrary(handle);
    return version;
}

bool AmigaEmulator::LoadCore(const std::string& corePath)
{
    if (m_coreLoaded)
        UnloadCore();

    std::string openError;
    m_libHandle = OpenCoreForMachine(corePath, openError);
    if (!m_libHandle) {
        core::Logger::Error("Emulator: Failed to load core: {}", openError);
        return false;
    }
    // Only a Peekaboo core is taken: it exports peekaboo_core_get_api (coreapi/CoreLoader.h).
    // Not every caller runs VerifyCore first.
    if (pkc::DetectCoreKind(m_libHandle) != pkc::CoreKind::Native) {
        core::Logger::Error("Emulator: core '{}' is not a Peekaboo core (no "
                            "peekaboo_core_get_api export)",
                            corePath);
        CloseCoreForMachine(m_libHandle);
        m_libHandle = nullptr;
        return false;
    }
    m_corePath = corePath;
    core::Logger::Info("Emulator: LoadCore: a native core, {}", corePath);

    // Only the loader resolves the library's symbols; the core makes its own PkcCore.
    if (!CreateCore()) {
        UnloadCore();
        return false;
    }

    // The joystick port's device: the mouse, the keyboard and the first joypad are on the host's
    // port 0 (the Amiga's port 1); the keyboard comes through push_input.
    if (m_core) {
        const char* device = JoystickPortDevice();
        core::Logger::Info("Emulator: LoadCore: the joystick port is a {}", device);
        SetCorePortDevice(1, device);
        m_joypadPortActive[0] = true;
        // Port 1 stays unregistered until set_joystick asks for the Amiga's port 0,
        // so the emulated mouse keeps that port by default.
        m_joypadPortActive[1] = false;
        m_hostClaimedPort1 = false;
        m_padHeldKeys.clear();
        m_registeredPortDevice[0] = m_registeredPortDevice[1] = 0;
        ApplyPortDevices(true);
    }

    SetModel(m_currentModel);

    // The assembler is assemble() (PKC_CAP_ASSEMBLE, F18). Arming the debugger is the next
    // run's PKC_RUN_STEP_OVER, a trace's cancel PKC_ACTION_CANCEL_TRACE, the last watchpoint
    // hit PKC_SNAP_STOP_HIT's watch fields (group 7).

    // The emulated serial output used by KPrintF is PKC_STREAM_SERIAL_OUT.
    m_image.serialLogLine.clear();
    m_image.serialLastWasCr = false;
    m_image.kprintfBreakPending = false;
    m_image.hasKprintfHit = false;
    m_image.hasLatchedKprintf = false;

    // The toggles the host keeps for the core, given to this one.
    PushHostMirrors();

    // The core says what it has in its caps, and the host does without the rest.
    const bool hasFramePath = HasSnapshot(PKC_SNAP_FRAME_START) && HasStream(PKC_STREAM_BPLPT) &&
                              HasStream(PKC_STREAM_SPRPT) && HasStream(PKC_STREAM_BLIT) &&
                              HasStream(PKC_STREAM_COPPER) && HasStream(PKC_STREAM_CPU_TRACE) &&
                              HasStream(PKC_STREAM_SERIAL_OUT);
    if (!hasFramePath)
        core::Logger::Info("Emulator: LoadCore: the core has no frame anchor or frame rings "
                           "(FRAME_START, BPLPT, SPRPT, BLIT, COPPER, CPU_TRACE, SERIAL_OUT); "
                           "the windows that read them stay empty");

    m_coreVersionString = m_core.version();
    core::Logger::Info("Emulator: core version: {}", m_coreVersionString);

    m_coreLoaded = true;
    ArmFaults(); // the fault rules outlive a core reload
    UnblockOffThreadCoreCalls();
    return true;
}

// What the host keeps for the core and gives each core it loads: the display masks and options,
// clipboard sharing, the host ports, the guest debug arguments, the streams that outlive a
// reload and the forced boot ROM. LoadCore gives them to a new core; ReinitCore to the fresh
// image of the fork's library each new machine gets (F23), which starts without them.
void AmigaEmulator::PushHostMirrors()
{
    // Resolve display mask setters
    // Resolve the chipset display options (see PATCHES.md, "palette-vis")
    // Re-apply whatever masking the user had selected before this core was (re)loaded.
    PushDisplayMasks();
    PushDisplayOptions();

    // Resolve event capture APIs
    // The bitplane and sprite pointer, blit, idle and copper rings are streams (group 7c).
    // The blit words (PKC_CAP_BLIT_DATA) and the blitter-vis map (BLIT_VIS) too (group 7g).
    // The register-write, interrupt and bus-error logs are streams (group 7d).
    // The clipboard is clipboard_put / clipboard_get and PKC_SNAP_CLIPBOARD (group 9, F6).
    // The custom register peek is read_memory(PKC_SPACE_CUSTOM, PKC_MEM_PEEK) (group 6c).
    // Read by the boot ROM decision at the next machine start, so before any machine starts.
    if (HasKnob(PKC_KNOB_CLIPBOARD_SHARING))
        (void)m_core.KnobSet(PKC_KNOB_CLIPBOARD_SHARING, 0, m_clipboardSharing ? 1 : 0);

    // The CPU and Paula traces are PKC_STREAM_CPU_TRACE and PKC_STREAM_AUDIO (group 7e).

    // Bartman's debug gate and resources, and the host ports' status, are snapshots (group 6e).
    // Reverse execution is the rev_* calls, PKC_COND_ICOUNT, the REV_* knobs and the REV_WRITES
    // stream (group 8).

    // WHDLoad, archives, ROM identification and the bridge lists are services (group 9).
    // Host serial and parallel ports and MIDI (F12). A fresh core has none; give it the ones the
    // user chose.
    ApplyHostPorts(m_midiDevicesSet, m_serialPortSet, m_parallelOutputSet);

    // A watch slot's extra conditions are PKC_KNOB_WATCH_EXT (group 7).
    // Optional, core 1.110.0: ENGINE9000's guest debug registers. A fresh DLL's argument
    // registers are zero; give it the ones this session was told.
    if (HasKnob(PKC_KNOB_GUEST_DEBUG_ARG))
        for (int i = 0; i < core::kGuestDebugArgCount; ++i)
            (void)m_core.KnobSet(PKC_KNOB_GUEST_DEBUG_ARG, static_cast<uint32_t>(i),
                                 m_guestDebugArgs[static_cast<size_t>(i)]);
    // Frame timing, CPU wait attribution, the chipset checks and the SMC detector are streams
    // (group 7h) whose settings survive a core reload. Not here: the fork takes a stream only
    // once it is configured, and the SMC detector once its machine is built. Each machine is
    // given them as it starts (ReapplyCoreDebugState) and as it first runs (ArmOnceMachineBuilt).
    // The beam, the index frame and the DMA record are snapshots (group 6c).

    // The track reads are media_read_track (F17).
    // Optional (PuAE >= 1.78.0): per-drive write protect.
    // The disk write and DMA logs are PKC_STREAM_DISK_WRITE and DISK_DMA (group 7f).

    // The custom registers' write shadow is PKC_SNAP_CUSTOM, and the custom and CIA register
    // writes are write_memory (group 6, the rest).

    // Memory protection and fault injection are knob blocks (F10): PKC_KNOB_PROTECT,
    // FAULT_BUS and FAULT_DISK, and PKC_SNAP_FAULT_LAST. The fork takes the fault rules once its
    // machine is built: ArmOnceMachineBuilt gives each machine them again.

    // The CD command trace is PKC_STREAM_CD (group 7h).

    // The CPU test mode is cputest_* (group 9, F7).

    // Re-assert the Bartman force-boot-rom flag on every core load so the uaelib debug gate
    // is present from the next machine boot when the user has enabled the feature.
    if (HasKnob(PKC_KNOB_FORCE_BOOT_ROM))
        (void)m_core.KnobSet(PKC_KNOB_FORCE_BOOT_ROM, 0, m_bartmanDebugEnabled ? 1 : 0);
}

void AmigaEmulator::BlockOffThreadCoreCalls()
{
    // A background archive extraction (the CD Drive window's worker) or ROM identification (the
    // system-files scan) runs inside this DLL and through m_core. FreeLibrary() under it would
    // take that thread down with the mapping, and m_core is about to be replaced: wait it out
    // here, and turn away any that arrives from now until a core is made again.
    std::unique_lock<std::mutex> lock(m_offThreadCoreMutex);
    m_offThreadCoreBlocked = true;
    if (m_offThreadCoreCalls > 0)
        core::Logger::Info("Emulator: waiting for a background archive extraction or ROM "
                           "identification to finish before dropping the core");
    m_offThreadCoreIdle.wait(lock, [this] { return m_offThreadCoreCalls == 0; });
}

void AmigaEmulator::UnblockOffThreadCoreCalls()
{
    // The exports are resolved and m_core made: off-thread callers may enter the DLL again.
    std::lock_guard<std::mutex> lock(m_offThreadCoreMutex);
    m_offThreadCoreBlocked = false;
}

void AmigaEmulator::DropCoreImage(bool closeLibrary)
{
    // Stop, closing the emulator window, the power lamp and every new machine (ReinitCore) all
    // come through here, so this is the one place.
    BlockOffThreadCoreCalls();
    if (m_image.cpuTestOn) // the machine's memory map back before anything else
        (void)m_core.CputestEnd();
    // A waveform cannot outlive the machine it was recording: its frame bound counts that
    // machine's frames, and the taps it armed are this image's.
    if (IsWaveformActive())
        StopWaveform();
    if (m_coreLoaded) {
        // Preserve a final KPrintF fragment even when it did not end with a newline.
        DrainSerialOutput();
        FlushSerialLogLine();
        // Stop the live drives before anything else. Each FloppyBridge driver runs a
        // worker thread inside this library and holds a serial port open, and neither
        // retro_unload_game() nor retro_deinit() -> DISK_free() releases them. Left
        // running, the thread keeps the motor on and the head stepping after the
        // machine has stopped, then survives the FreeLibrary()/dlclose() below -
        // the next core load maps the same image at the same base and the orphan
        // wakes up inside it. Cores from 1.81.0 also do this in retro_deinit(); this
        // call is the one that reports, and it is idempotent. The core's destroy() tears
        // its runtime state down, and a live drive's worker thread is not part of that state.
        ShutdownBridgeDrives();
    }
    // The machine, then the core: never past the library it lives in.
    m_core.Reset();
    m_gameLoaded = false;
    if (closeLibrary) {
        CloseCoreForMachine(m_libHandle);
        m_libHandle = nullptr;
    }
    // The library's stops, latches, taps and what it was told go with it.
    m_image = CoreImageState{};
    ResetDemoPerformance(); // Bartman's idle markers came from this image's program
}

void AmigaEmulator::UnloadCore()
{
    m_nativePcmcia = {};
    if (m_image.cpuTestOn) // the machine's memory map back before anything else
        (void)m_core.CputestEnd();
    m_image.cpuTestOn = false;

    ClearInjectedMouseButtons();

    // A film cannot outlive the machine it was recording: close it here so the file is left
    // complete (headers patched, index written) rather than as a truncated stub.
    EndVideoCapture({});

    // Deliberately do NOT ShutdownAudio() here. Tearing down and recreating the
    // CoreAudio device on every power-cycle exhausts the macOS audio HAL after ~9
    // cycles (the same exhaustion InitAudio's reuse guard avoids per reload). The
    // host ma_device is independent of the core; leaving it alive lets the next load
    // reuse it via InitAudio()'s idempotent guard. The device is released in the
    // destructor, at the instance's true end of life.

    const bool wasLoaded = m_coreLoaded;
    DropCoreImage(true);
    if (wasLoaded) {
        // What the core said it has goes with it; CreateCore() reads the next one's.
        m_coreLoaded = false;
        m_coreCputest = false;
        m_coreFeatures = 0;
        m_coreStepOver = false;
        m_condMask = 0;
        m_mediaMask = 0;
        m_coreMediaFlags = false;
        m_coreDriveTypes = false;
        m_coreDriveBridges = false;
        m_coreHostPorts = false;
        m_coreHdActivity = false;
        m_coreMidi = false;
        m_coreBlitData = false;
        m_coreDebugCommand = false;
        m_coreAssemble = false;
        m_knobMask = 0;
        m_streamMask = 0;
        m_snapshotMask = 0;
        m_actionMask = 0;
        m_coreClipboard = m_coreClipboardIff = false;
        m_coreIdentifyRom = m_coreExtractArchive = false;
        m_coreReverse = false;
        // The core is gone, so no slot is bridged any more.
        for (bool& b : m_bridgeDrive)
            b = false;

#ifndef ADM_NO_GL
        if (m_textureID) {
            glDeleteTextures(1, &m_textureID);
            m_textureID = 0;
        }
#endif
        m_texAllocW = m_texAllocH = 0; // force reallocation when the texture is recreated
        m_presentedFrame.clear();
        m_presentedFrameW = m_presentedFrameH = 0;
    }
    m_coreLoaded = false;

    RemoveTempDiskImage(m_tempAdfPath);

    // Clean up per-drive temp files
    for (auto& path : m_tempAdfPaths)
        RemoveTempDiskImage(path);

    m_hostMountService.ClearEffective();
    m_aggregateHdActivityLatch = 0;
    m_aggregateHdActivityCount = 0;
}

bool AmigaEmulator::ReinitCore()
{
    if (!m_coreLoaded || !m_libHandle || !m_core)
        return false;

    // Drop the machine and the core, then make the core again. A core that can build machine
    // after machine in its loaded image (PKC_CAP_RECONFIGURE) keeps the image; one that can't
    // (WinUAE's state is global) gets a fresh image of its library. Either way the core is a new
    // one, with none of the last one's stops, latches or toggles: the same drop UnloadCore()
    // makes, with off-thread callers fenced off until CreateCore() has made the new one.

    // NOTE: deliberately do NOT ShutdownAudio() here. The host ma_device is
    // independent of the core; leaving it running lets the next LoadADF reuse it via
    // InitAudio()'s idempotent guard instead of churning a CoreAudio device per load.

    // A native core that can't build a second machine in a loaded image (no
    // PKC_CAP_RECONFIGURE: WinUAE's state is global, and it starts once) gets a fresh image of
    // its library, as a stop and a start give it. Without this a model change left the machine
    // stopped: configure() refused the next one.
    DropCoreImage(!m_coreReconfigure);
    if (!m_coreReconfigure) {
        std::string openError;
        m_libHandle = OpenCoreForMachine(m_corePath, openError);
        if (!m_libHandle) {
            core::Logger::Error("Emulator: ReinitCore: {}", openError);
            UnloadCore();
            return false;
        }
    }
    if (!CreateCore()) {
        UnloadCore();
        return false;
    }
    UnblockOffThreadCoreCalls();

    if (m_core) {
        SetCorePortDevice(1, JoystickPortDevice());
        m_joypadPortActive[0] = true;
        m_joypadPortActive[1] = false; // re-registered on demand by set_joystick
        m_hostClaimedPort1 = false;
        m_padHeldKeys.clear();
        m_registeredPortDevice[0] = m_registeredPortDevice[1] = 0;
        ApplyPortDevices(true);
    }

    SetModel(m_currentModel);
    // A fresh image (above) has none of the toggles LoadCore gave the last one (phase 4, E4).
    if (!m_coreReconfigure) {
        PushHostMirrors();
        ArmFaults();
    }
    return true;
}

bool AmigaEmulator::TakeMachineDown()
{
    if (!m_gameLoaded)
        return true;
    // F26: the fork builds one machine per loaded image (F23), so unconfiguring it in place left
    // the next configure refused ("a machine already exists") and the machine stopped. It gets
    // the fresh image a model change gives it.
    if (!m_coreReconfigure)
        return ReinitCore();
    (void)m_core.Unconfigure();
    m_gameLoaded = false;
    return true;
}

namespace {

// The memory map as the core reports it (PKC_SNAP_MEMORY_MAP, group 6b), into a fixed buffer.
constexpr size_t kMaxMemoryRegions = 32;
using MemoryMap = std::array<PkcMemRegion, kMaxMemoryRegions>;

size_t ReadMemoryMap(const pkc::Core& core, MemoryMap& out)
{
    size_t got = 0;
    if (!core.SnapshotInto(PKC_SNAP_MEMORY_MAP, 0, out.data(), sizeof(out), got))
        return 0;
    return got / sizeof(PkcMemRegion);
}

uint64_t MemoryMapSignature(const MemoryMap& map, size_t count)
{
    uint64_t sig = 1469598103934665603ull; // FNV-1a offset basis
    const auto mix = [&](uint64_t v) {
        sig = (sig ^ (v + 0x9e3779b97f4a7c15ull)) * 1099511628211ull;
    };
    mix(count);
    for (size_t i = 0; i < count; ++i) {
        mix(reinterpret_cast<uintptr_t>(map[i].host));
        mix(map[i].addr);
        mix(map[i].length);
    }
    return sig;
}

} // namespace

uint64_t AmigaEmulator::GetMemoryRegionsSignature() const
{
    // A signature over the regions (no allocation). Callers that only need to know whether the
    // layout changed (e.g. to avoid rebuilding derived data every frame) can poll this instead
    // of fetching the full region vector. Returns 0 when no game/core is loaded.
    if (!m_coreLoaded || !m_gameLoaded)
        return 0;
    MemoryMap map;
    const size_t count = ReadMemoryMap(m_core, map);
    return MemoryMapSignature(map, count);
}

std::vector<AmigaEmulator::MemoryRegion> AmigaEmulator::GetMemoryRegions() const
{
    if (!m_coreLoaded || !m_gameLoaded) {
        m_cachedRegionsValid = false;
        return {};
    }

    // The core builds the map (names, the Z2 wrap, the overlay fix: the adapter, 6b). If its
    // signature matches the last one, hand back the cached vector - its names are all short
    // enough for std::string SSO, so the return copy doesn't heap-allocate either.
    MemoryMap map;
    const size_t count = ReadMemoryMap(m_core, map);
    {
        const uint64_t sig = MemoryMapSignature(map, count);
        if (m_cachedRegionsValid && sig == m_cachedRegionsSig)
            return m_cachedRegions;
        m_cachedRegionsSig = sig;
    }

    std::vector<MemoryRegion> regions;
    regions.reserve(count);
    for (size_t i = 0; i < count; ++i) {
        MemoryRegion r;
        r.hostPtr = map[i].host;
        r.amigaAddr = map[i].addr;
        r.size = map[i].length;
        r.name = map[i].name;
        r.writable = (map[i].flags & PKC_REGION_WRITABLE) != 0;
        regions.push_back(r);
    }

    m_cachedRegions = regions;
    m_cachedRegionsValid = true;
    return regions;
}

bool AmigaEmulator::GetCpuExtState(core::CpuExtendedState& out) const
{
    if (!m_coreLoaded || !m_gameLoaded || !HasCpuExtState())
        return false;
    const auto ext = m_core.Snapshot<PkcCpuExtState>(PKC_SNAP_CPU_EXT);
    if (!ext)
        return false;
    static_assert(sizeof(core::CpuExtRaw) == sizeof(PkcCpuExtState),
                  "PkcCpuExtState is core::CpuExtRaw's layout");
    core::CpuExtRaw raw{};
    std::memcpy(&raw, &*ext, sizeof(raw));
    auto parsed = core::ParseCpuExtState(raw, static_cast<int>(sizeof(raw)));
    if (!parsed)
        return false;
    out = std::move(*parsed);
    return true;
}

bool AmigaEmulator::GetCpuState(CpuState& outState) const
{
    if (!m_coreLoaded || !m_gameLoaded)
        return false;

    const auto cpu = m_core.Snapshot<PkcCpuState>(PKC_SNAP_CPU);
    if (!cpu)
        return false;
    outState.pc = cpu->pc;
    outState.sr = cpu->sr;
    for (int i = 0; i < 8; i++) {
        outState.d[i] = cpu->d[i];
        outState.a[i] = cpu->a[i];
    }

    return true;
}

bool AmigaEmulator::Disassemble(uint32_t pc, char* mnemo, int mnemoSz, char* hex, int hexSz,
                                uint32_t& nextPc) const
{
    if (!m_coreLoaded || !m_gameLoaded)
        return false;
    const auto line = m_core.DisassembleOne(pc);
    if (!line) {
        nextPc = pc;
        return false;
    }
    // As the core copies them: cut to the caller's buffer, always terminated.
    const auto copy = [](char* out, int size, const char* text) {
        if (out && size > 0) {
            std::strncpy(out, text, static_cast<size_t>(size) - 1);
            out[size - 1] = '\0';
        }
    };
    copy(mnemo, mnemoSz, line->text);
    copy(hex, hexSz, line->hex);
    nextPc = pc + line->length;
    return nextPc != pc; // nextPc == pc indicates disasm failure
}

int AmigaEmulator::Assemble(const std::string& src, uint32_t addr, uint16_t* words,
                            int maxWords) const
{
    if (!m_coreAssemble || !m_coreLoaded || !m_gameLoaded)
        return -2;
    const size_t cap = maxWords > 0 ? size_t(maxWords) : 0;
    size_t count = 0;
    const pkc::Status s = m_core.Assemble(addr, src.c_str(), words, cap, count);
    if (s)
        return static_cast<int>(count);
    switch (s.status()) {
        case PKC_E_PARSE:
            return 0;
        case PKC_E_ARGUMENT:
            return -1;
        case PKC_E_BUFFER: {
            // The words that fit, and the whole count, as the core always answered.
            std::vector<uint16_t> all(count);
            if (!m_core.Assemble(addr, src.c_str(), all.data(), all.size(), count))
                return -2;
            if (words)
                std::copy_n(all.begin(), std::min(cap, count), words);
            return static_cast<int>(count);
        }
        default:
            return -2;
    }
}

void AmigaEmulator::PushDisplayMasks()
{
    // Both exports are optional (older cores / no core loaded yet) — the host-side masks are
    // still remembered and re-pushed once a core that has them is loaded.
    if (HasKnob(PKC_KNOB_BITPLANE_MASK))
        (void)m_core.KnobSet(PKC_KNOB_BITPLANE_MASK, 0,
                             core::EffectiveBitplaneMask(m_displayMasks));
    if (HasKnob(PKC_KNOB_SPRITE_MASK))
        (void)m_core.KnobSet(PKC_KNOB_SPRITE_MASK, 0, m_displayMasks.sprites);
    // Re-render the buffered frame so the new masking is visible immediately, including while
    // paused — this is what makes screenshots (MCP `screenshot`) reflect the current masks.
    RequestRedraw();
}

void AmigaEmulator::PushDisplayOptions()
{
    // Optional exports, same as the masks: remembered host-side and pushed once a core that has
    // them is loaded.
    if (HasKnob(PKC_KNOB_PALETTE_VIS))
        (void)m_core.KnobSet(PKC_KNOB_PALETTE_VIS, 0, m_paletteVisEnabled ? 1 : 0);
    if (HasKnob(PKC_KNOB_BPLCON1_SCROLL))
        (void)m_core.KnobSet(PKC_KNOB_BPLCON1_SCROLL, 0, m_bplcon1ScrollEnabled ? 1 : 0);
    if (HasKnob(PKC_KNOB_COPPER_BLOCK)) {
        auto range = pkc::Sized<PkcLineRange>();
        range.value = m_copperBlock.enabled ? 1 : 0;
        range.first_line = m_copperBlock.startLine;
        range.last_line = m_copperBlock.endLine;
        (void)m_core.KnobSetBlock(PKC_KNOB_COPPER_BLOCK, 0, range);
    }
    if (HasKnob(PKC_KNOB_BPLPTR_BLOCK)) {
        auto range = pkc::Sized<PkcLineRange>();
        range.value = m_bplPtrBlock.mask;
        range.first_line = m_bplPtrBlock.startLine;
        range.last_line = m_bplPtrBlock.endLine;
        (void)m_core.KnobSetBlock(PKC_KNOB_BPLPTR_BLOCK, 0, range);
    }
    if (HasKnob(PKC_KNOB_BLITTER_WRITES))
        (void)m_core.KnobSet(PKC_KNOB_BLITTER_WRITES, 0, m_blitterWritesEnabled ? 1 : 0);
    // The palette ramp is applied in the drawing stage, so re-rendering the buffered frame shows
    // it straight away. The BPLCON1 override is applied during bitplane fetch, so that one only
    // takes effect on the next emulated frame — the redraw costs nothing and is harmless.
    RequestRedraw();
}

void AmigaEmulator::FlushSerialLogLine()
{
    if (m_image.serialLogLine.empty())
        return;

    core::Logger::LogMessage(core::LogLevel::Debug, "KPrintF: " + m_image.serialLogLine);

    // Break-on-KPrintF-text: offer the completed line to the traps. Matching is line-based, so
    // the break lands at the end of the line (or, for output with no newline, up to one frame
    // later when the fragment is flushed) rather than inside the KPrintF call itself.
    if (auto hit = m_kprintfBreakpoints.MatchLine(m_image.serialLogLine)) {
        m_kprintfHit = std::move(*hit);
        m_image.hasKprintfHit = true;
        m_image.hasLatchedKprintf = true;
        m_image.kprintfBreakPending = true;
        core::Logger::LogMessage(core::LogLevel::Info,
                                 "KPrintF breakpoint hit: \"" + m_kprintfHit.text + "\"");
    }

    m_serialLines.emplace_back(++m_serialLineSeq, m_image.serialLogLine);
    while (m_serialLines.size() > 256)
        m_serialLines.pop_front();
    m_image.serialLogLine.clear();
}

void AmigaEmulator::DrainSerialOutput()
{
    if (!HasStream(PKC_STREAM_SERIAL_OUT))
        return;

    constexpr int kDrainSize = 4096;
    constexpr size_t kMaxLineSize = 4096;
    char bytes[kDrainSize];
    bool receivedBytes = false;

    while (true) {
        uint64_t cursor = 0;
        const auto read = m_core.StreamRead(PKC_STREAM_SERIAL_OUT, 0, cursor, bytes, kDrainSize);
        int count = read ? static_cast<int>(read->count) : 0;
        if (count <= 0)
            break;

        receivedBytes = true;
        count = std::min(count, kDrainSize);
        for (int i = 0; i < count; ++i) {
            unsigned char c = static_cast<unsigned char>(bytes[i]);

            // Treat either convention as a line ending without emitting a duplicate
            // empty entry for CRLF pairs, including pairs split across two drains.
            if (c == '\r') {
                FlushSerialLogLine();
                m_image.serialLastWasCr = true;
                continue;
            }
            if (c == '\n') {
                if (!m_image.serialLastWasCr)
                    FlushSerialLogLine();
                m_image.serialLastWasCr = false;
                continue;
            }
            m_image.serialLastWasCr = false;

            if (c == '\b') {
                if (!m_image.serialLogLine.empty()) {
                    bool removeUtf8Sequence =
                        (static_cast<unsigned char>(m_image.serialLogLine.back()) & 0xc0) == 0x80;
                    m_image.serialLogLine.pop_back();
                    while (removeUtf8Sequence && !m_image.serialLogLine.empty() &&
                           (static_cast<unsigned char>(m_image.serialLogLine.back()) & 0xc0) ==
                               0x80) {
                        m_image.serialLogLine.pop_back();
                    }
                    if (removeUtf8Sequence && !m_image.serialLogLine.empty())
                        m_image.serialLogLine.pop_back();
                }
            } else if (c == '\t' || (c >= 0x20 && c < 0x7f)) {
                m_image.serialLogLine.push_back(static_cast<char>(c));
            } else if (c >= 0x80) {
                // ImGui expects UTF-8. Amiga serial output is normally Latin-1, so
                // convert extended bytes rather than passing invalid UTF-8 through.
                m_image.serialLogLine.push_back(static_cast<char>(c < 0xc0 ? 0xc2 : 0xc3));
                m_image.serialLogLine.push_back(static_cast<char>(c < 0xc0 ? c : c - 0x40));
            }

            if (m_image.serialLogLine.size() >= kMaxLineSize)
                FlushSerialLogLine();
        }

        if (count < kDrainSize)
            break;
    }

    // KPrintF calls do not have to include a newline. Once a whole emulated frame
    // passes without another byte, treat the accumulated fragment as complete.
    if (!receivedBytes)
        FlushSerialLogLine();
}

void AmigaEmulator::SetDisplayMasks(const core::DisplayMasks& masks)
{
    m_displayMasks = masks;
    m_displayMasks.playfields &= 0x3;
    PushDisplayMasks();
}

void AmigaEmulator::SetBitplaneMask(uint8_t mask)
{
    m_displayMasks.bitplanes = mask;
    PushDisplayMasks();
}

void AmigaEmulator::SetSpriteMask(uint8_t mask)
{
    m_displayMasks.sprites = mask;
    PushDisplayMasks();
}

void AmigaEmulator::SetPlayfieldMask(uint8_t mask)
{
    m_displayMasks.playfields = mask & 0x3;
    PushDisplayMasks();
}

void AmigaEmulator::SetPaletteVisEnabled(bool enabled)
{
    if (m_paletteVisEnabled == enabled)
        return;
    m_paletteVisEnabled = enabled;
    PushDisplayOptions();
}

void AmigaEmulator::SetBplcon1ScrollEnabled(bool enabled)
{
    if (m_bplcon1ScrollEnabled == enabled)
        return;
    m_bplcon1ScrollEnabled = enabled;
    PushDisplayOptions();
}

void AmigaEmulator::SetCopperBlock(const core::CopperBlock& block)
{
    m_copperBlock.enabled = block.enabled;
    m_copperBlock.startLine = core::ClampBlockLine(block.startLine);
    m_copperBlock.endLine = core::ClampBlockLine(block.endLine);
    PushDisplayOptions();
}

void AmigaEmulator::SetBplPtrBlock(const core::BplPtrBlock& block)
{
    m_bplPtrBlock.mask = block.mask & core::kBplPtrBlockMaskAll;
    m_bplPtrBlock.startLine = core::ClampBlockLine(block.startLine);
    m_bplPtrBlock.endLine = core::ClampBlockLine(block.endLine);
    PushDisplayOptions();
}

void AmigaEmulator::SetBlitterWritesEnabled(bool enabled)
{
    if (m_blitterWritesEnabled == enabled)
        return;
    m_blitterWritesEnabled = enabled;
    PushDisplayOptions();
}

void AmigaEmulator::RequestRedraw()
{
    if (m_coreCanRedraw)
        (void)RedrawCoreFrame();
}

int AmigaEmulator::GetBplptEvents(BplptEvent* out, int maxEvents) const
{
    int count = std::min(m_image.bplptEventCount, maxEvents);
    if (out && count > 0)
        std::memcpy(out, m_bplptEvents, static_cast<size_t>(count) * sizeof(BplptEvent));
    return count;
}

int AmigaEmulator::GetSprptEvents(SprptEvent* out, int maxEvents) const
{
    int count = std::min(m_image.sprptEventCount, maxEvents);
    if (out && count > 0)
        std::memcpy(out, m_sprptEvents, static_cast<size_t>(count) * sizeof(SprptEvent));
    return count;
}

int AmigaEmulator::GetBlitEvents(BlitEvent* out, int maxEvents) const
{
    int count = std::min(m_image.blitEventCount, maxEvents);
    if (out && count > 0)
        std::memcpy(out, m_blitEvents, static_cast<size_t>(count) * sizeof(BlitEvent));
    return count;
}

static_assert(sizeof(AmigaEmulator::BlitVisSpan) == 12,
              "BlitVisSpan must match the core's span record (12 bytes)");

static_assert(sizeof(AmigaEmulator::BlitWord) == 8,
              "BlitWord must match adm_blit_word_t ABI (8 bytes)");

void AmigaEmulator::SetBlitDataCaptureEnabled(bool enabled)
{
    if (!HasBlitDataCapture())
        return; // core predates the destination-data capture

    // Deliberately not short-circuited on the mirror: this is also the path that re-arms
    // capture after a core reload, where the mirror and the core have gone out of step.
    (void)m_core.StreamConfig(PKC_STREAM_BLIT, 0,
                              PKC_STREAM_ENABLE | (enabled ? PKC_STREAM_BLIT_DATA : 0u));
    m_image.blitDataCaptureEnabled = enabled;
}

bool AmigaEmulator::IsBlitDataCaptureEnabled() const
{
    // A BLIT read of no records answers it: `extra` is 1 while the words are captured.
    if (HasBlitDataCapture()) {
        uint64_t cursor = 0;
        if (const auto read = m_core.StreamRead(PKC_STREAM_BLIT, 0, cursor, nullptr, 0))
            return read->extra != 0;
    }
    return m_image.blitDataCaptureEnabled;
}

int AmigaEmulator::GetBlitData(uint32_t off, uint32_t count, BlitWord* out) const
{
    if (!m_coreLoaded || !HasBlitDataCapture() || !out || count == 0)
        return 0;
    size_t written = 0;
    if (!m_core.StreamPayload(PKC_STREAM_BLIT, off, out, count, written))
        return 0;
    return static_cast<int>(written);
}

void AmigaEmulator::SetBlitterVisEnabled(bool enabled)
{
    m_blitVisRequested = enabled;
    ApplyBlitterVis();
}

void AmigaEmulator::SetBlitterVisForCapture(bool enabled)
{
    m_blitVisForCapture = enabled;
    ApplyBlitterVis();
}

// The map on while the overlay or a recording wants it. Compared against what the core was last
// told, which an unloaded core resets: a request outliving a core reload arms the next one.
void AmigaEmulator::ApplyBlitterVis()
{
    if (!HasStream(PKC_STREAM_BLIT_VIS))
        return; // core predates the provenance patch
    const bool enabled = m_blitVisRequested || m_blitVisForCapture;
    if (m_image.blitVisEnabled == enabled)
        return;

    // What the core was told, only once it took it: a refusal is tried again (a new machine's
    // first run, ArmOnceMachineBuilt).
    if (!m_core.StreamConfig(PKC_STREAM_BLIT_VIS, 0, enabled ? PKC_STREAM_ENABLE : 0u))
        return;
    m_image.blitVisEnabled = enabled;

    if (enabled) {
        m_image.blitVisSpans.resize(kMaxBlitVisSpans);
    } else {
        m_image.blitVisSpans.clear();
        m_image.blitVisSpans.shrink_to_fit();
    }
    m_image.blitVisSpanCount = 0;
}

int AmigaEmulator::GetBlitVisSpans(BlitVisSpan* out, int maxSpans) const
{
    int count = std::min(m_image.blitVisSpanCount, maxSpans);
    if (out && count > 0)
        std::memcpy(out, m_image.blitVisSpans.data(),
                    static_cast<size_t>(count) * sizeof(BlitVisSpan));
    return count;
}

void AmigaEmulator::ClearBlitterVisMap()
{
    // Re-arming the enabled state clears the map without reallocating its ~50 MB of tables.
    if (m_image.blitVisEnabled && HasStream(PKC_STREAM_BLIT_VIS))
        ClearStream(PKC_STREAM_BLIT_VIS);
    m_image.blitVisSpanCount = 0;
}

AmigaEmulator::BlitVisStats AmigaEmulator::GetBlitVisStats() const
{
    BlitVisStats stats;
    if (!HasSnapshot(PKC_SNAP_BLITTER_VIS_STATS))
        return stats;
    const auto got = m_core.Snapshot<PkcBlitterVisStats>(PKC_SNAP_BLITTER_VIS_STATS);
    if (!got)
        return stats;
    stats.enabled = got->enabled != 0;
    stats.writes = got->writes;
    stats.tags = got->tags;
    stats.spans = got->spans;
    return stats;
}

static_assert(sizeof(AmigaEmulator::IdleEvent) == 12,
              "IdleEvent must match adm_idle_event_t ABI (12 bytes)");

int AmigaEmulator::GetIdleEvents(IdleEvent* out, int maxEvents) const
{
    int count = std::min(m_image.idleEventCount, maxEvents);
    if (out && count > 0)
        std::memcpy(out, m_idleEvents, static_cast<size_t>(count) * sizeof(IdleEvent));
    return count;
}

void AmigaEmulator::ResetDemoPerformance()
{
    for (auto& interval : m_demoPerfIntervals)
        interval = {};
    m_demoPerfHead = 0;
    m_demoPerfCount = 0;
    m_demoTotalCycles = 0;
    m_demoIdleCycles = 0;
    m_demoTimingCycles = 0;
    m_demoTimingFrames = 0;
    m_demoAccumulatedIdleCycles = 0;
    m_demoIdleAtLastFrameEnd = 0;
    m_demoLastFrameEndCycle = 0;
    m_demoIdleStartCycle = 0;
    m_demoHaveFrameEnd = false;
    m_demoIdleActive = false;
    m_demoSawIdleStop = false;
    m_demoPerfAvailable = false;
    m_demoFps = 0.0f;
    m_demoIdlePercent = 0.0f;
}

void AmigaEmulator::UpdateDemoPerformance(uint32_t frameStart, uint32_t frameEnd)
{
    if (!m_cpuTraceEnabled || !m_bartmanDebugEnabled || !HasStream(PKC_STREAM_IDLE))
        return;

    const uint32_t frameCycles = frameEnd - frameStart;
    if (frameCycles == 0)
        return;

    // Derive the emulated CCK rate from actual core frame boundaries instead of assuming PAL.
    m_demoTimingCycles += frameCycles;
    ++m_demoTimingFrames;

    IdleEvent events[kMaxIdleEvents];
    int eventCount = ReadFrameRing(PKC_STREAM_IDLE, events, kMaxIdleEvents);
    eventCount = std::min(eventCount, kMaxIdleEvents);

    bool haveFrameEndMarker = false;
    uint32_t frameEndMarker = 0;
    for (int i = 0; i < eventCount; ++i) {
        const IdleEvent& event = events[i];
        if (event.cycle - frameStart >= frameCycles)
            continue;

        if (event.start != 0) {
            // Starts separated by stops are split idle segments. Keep the last segment start in
            // this video frame as its CPU-finished marker, but retain every segment for idle time.
            if (!m_demoIdleActive) {
                m_demoIdleActive = true;
                m_demoIdleStartCycle = event.cycle;
                haveFrameEndMarker = true;
                frameEndMarker = event.cycle;
            }
        } else if (m_demoIdleActive) {
            m_demoAccumulatedIdleCycles += event.cycle - m_demoIdleStartCycle;
            m_demoIdleActive = false;
            m_demoSawIdleStop = true;
        }
    }

    if (!haveFrameEndMarker)
        return;

    if (m_demoHaveFrameEnd && m_demoSawIdleStop) {
        const uint32_t totalCycles = frameEndMarker - m_demoLastFrameEndCycle;
        if (totalCycles > 0) {
            if (m_demoPerfCount == kDemoPerfWindowFrames) {
                const DemoPerfInterval& oldest = m_demoPerfIntervals[m_demoPerfHead];
                m_demoTotalCycles -= oldest.totalCycles;
                m_demoIdleCycles -= oldest.idleCycles;
            } else {
                ++m_demoPerfCount;
            }

            const uint64_t idleDelta = m_demoAccumulatedIdleCycles - m_demoIdleAtLastFrameEnd;
            const uint32_t idleCycles =
                static_cast<uint32_t>(std::min<uint64_t>(idleDelta, totalCycles));
            m_demoPerfIntervals[m_demoPerfHead] = {totalCycles, idleCycles};
            m_demoPerfHead = (m_demoPerfHead + 1) % kDemoPerfWindowFrames;
            m_demoTotalCycles += totalCycles;
            m_demoIdleCycles += idleCycles;

            const double cckPerSecond = m_targetFps * static_cast<double>(m_demoTimingCycles) /
                                        static_cast<double>(m_demoTimingFrames);
            m_demoFps = static_cast<float>(cckPerSecond * static_cast<double>(m_demoPerfCount) /
                                           static_cast<double>(m_demoTotalCycles));
            m_demoIdlePercent = static_cast<float>(100.0 * static_cast<double>(m_demoIdleCycles) /
                                                   static_cast<double>(m_demoTotalCycles));
            m_demoPerfAvailable = true;
        }
    }

    m_demoLastFrameEndCycle = frameEndMarker;
    m_demoIdleAtLastFrameEnd = m_demoAccumulatedIdleCycles;
    m_demoHaveFrameEnd = true;
    m_demoSawIdleStop = false;
}

int AmigaEmulator::GetCopperExecEvents(CopperExecEvent* out, int maxEvents) const
{
    int count = std::min(m_image.copperExecEventCount, maxEvents);
    if (out && count > 0)
        std::memcpy(out, m_copperExecEvents, static_cast<size_t>(count) * sizeof(CopperExecEvent));
    return count;
}

int AmigaEmulator::GetRegWriteEvents(RegWriteEvent* out, int maxEvents) const
{
    int count = std::min(m_image.regWriteEventCount, maxEvents);
    if (out && count > 0)
        std::memcpy(out, m_image.regWriteEvents.data(),
                    static_cast<size_t>(count) * sizeof(RegWriteEvent));
    return count;
}

bool AmigaEmulator::GetBeamPosition(int& outVpos, int& outHpos) const
{
    if (!HasSnapshot(PKC_SNAP_BEAM))
        return false;
    const auto beam = m_core.Snapshot<PkcBeam>(PKC_SNAP_BEAM);
    if (!beam)
        return false;
    outVpos = beam->vpos;
    outHpos = beam->hpos;
    return true;
}

int AmigaEmulator::GetCpuTrace(CpuTraceEntry* out, int max) const
{
    int count = std::min(m_image.cpuTraceCount, max);
    if (out && count > 0)
        std::memcpy(out, m_cpuTrace, static_cast<size_t>(count) * sizeof(CpuTraceEntry));
    return count;
}

void AmigaEmulator::ReapplyCoreDebugState() const
{
    // retro_load_game() re-initialises the core, which silently resets every core-side debug
    // toggle -- but the host's mirror of them survives. The result is a split brain:
    // IsCpuTraceEnabled() keeps returning true while the core has stopped tracing, so the
    // profiler, the frame scrubber, trace history and COV all report "no trace" with no
    // indication why, and toggling the setting off and on again is the only cure. Push the
    // mirrored state back into the core after every load instead.
    if (HasStream(PKC_STREAM_CPU_TRACE))
        (void)m_core.StreamConfig(PKC_STREAM_CPU_TRACE, 0,
                                  m_cpuTraceEnabled ? PKC_STREAM_ENABLE : 0u);
    // The channel mask is core state too, back to all four on a fresh core.
    if (m_forceSilent && HasKnob(PKC_KNOB_AUDIO_CHANNEL_MASK))
        (void)m_core.KnobSet(PKC_KNOB_AUDIO_CHANNEL_MASK, 0, 0);
    // A fixed clock restarts from its time with each machine, before Kickstart reads it.
    if (HasKnob(PKC_KNOB_RTC_FIXED))
        (void)m_core.KnobSet(PKC_KNOB_RTC_FIXED, 0, m_fixedRtc);
    // The streams a new machine starts without (December review EMU-07): from its first frame,
    // now that the core is configured. The SMC detector and the fault rules need the machine
    // built, at its first run (ArmOnceMachineBuilt).
    if (HasStream(PKC_STREAM_FRAME_TIMING) && m_frameTimingMode != core::FrameTimingMode::Off)
        (void)m_core.StreamConfig(PKC_STREAM_FRAME_TIMING, 0, PKC_STREAM_ENABLE,
                                  static_cast<uint32_t>(m_frameTimingMode));
    if (m_cpuWaitCapture && HasStream(PKC_STREAM_CPU_WAIT))
        (void)m_core.StreamConfig(PKC_STREAM_CPU_WAIT, 0, PKC_STREAM_ENABLE);
    if (m_chipChecks && HasStream(PKC_STREAM_CHIPCHECK))
        (void)m_core.StreamConfig(PKC_STREAM_CHIPCHECK, 0, PKC_STREAM_ENABLE);
    m_image.armedOnceBuilt = false;
}

void AmigaEmulator::ArmOnceMachineBuilt()
{
    m_image.armedOnceBuilt = true;
    // A stream the start could not give (a start that does not pass ReapplyCoreDebugState, a
    // core that refused it before its machine), and the SMC detector, which needs the machine.
    const auto arm = [&](uint32_t stream, bool wanted) {
        if (wanted && HasStream(stream) && !StreamCapturing(stream))
            (void)m_core.StreamConfig(stream, 0, PKC_STREAM_ENABLE);
    };
    arm(PKC_STREAM_CPU_WAIT, m_cpuWaitCapture);
    arm(PKC_STREAM_CHIPCHECK, m_chipChecks);
    arm(PKC_STREAM_SMC, m_smc);
    // Frame timing reports its mode in the state's low bits, not as capturing.
    const auto mode = static_cast<uint32_t>(m_frameTimingMode);
    if (m_frameTimingMode != core::FrameTimingMode::Off && HasStream(PKC_STREAM_FRAME_TIMING) &&
        (FrameTimingState() & 3u) != mode)
        (void)m_core.StreamConfig(PKC_STREAM_FRAME_TIMING, 0, PKC_STREAM_ENABLE, mode);
    // The blitter-vis map a new image has not been given (its record of what it was told
    // starts at off).
    ApplyBlitterVis();
    ArmFaults();
}

bool AmigaEmulator::StreamCapturing(uint32_t stream) const
{
    if (!m_coreLoaded || !HasStream(stream))
        return false;
    uint64_t cursor = 0;
    const auto read = m_core.StreamRead(stream, 0, cursor, nullptr, 0);
    return read && (read->flags & PKC_STREAM_CAPTURING) != 0;
}

bool AmigaEmulator::SetFixedRtc(int64_t seconds)
{
    m_fixedRtc = seconds < 0 ? 0 : seconds;
    if (!HasKnob(PKC_KNOB_RTC_FIXED))
        return !m_coreLoaded; // applied when a core that can is loaded
    (void)m_core.KnobSet(PKC_KNOB_RTC_FIXED, 0, m_fixedRtc);
    return true;
}

void AmigaEmulator::SetClipboardSharing(bool on)
{
    m_clipboardSharing = on;
    if (HasKnob(PKC_KNOB_CLIPBOARD_SHARING))
        (void)m_core.KnobSet(PKC_KNOB_CLIPBOARD_SHARING, 0, on ? 1 : 0);
}

AmigaEmulator::ClipboardStatus AmigaEmulator::GetClipboardStatus() const
{
    ClipboardStatus s;
    s.sharing = m_clipboardSharing;
    if (!m_coreLoaded || !m_coreClipboard)
        return s;
    const auto c = m_core.Snapshot<PkcClipboardState>(PKC_SNAP_CLIPBOARD);
    if (!c)
        return s;
    s.amigaReady = (c->status & 2) != 0;
    s.hostTextWaiting = (c->status & 4) != 0;
    s.amigaWrites = c->guest_seq;
    s.delivered = c->delivered_seq;
    s.amigaPicture = c->guest_kind == PKC_CLIP_IFF;
    return s;
}

bool AmigaEmulator::PutAmigaClipboardText(const std::string& utf8)
{
    if (!m_coreLoaded || !m_coreClipboard)
        return false;
    const std::string latin1 = core::Utf8ToLatin1(utf8);
    return static_cast<bool>(m_core.ClipboardPut(PKC_CLIP_TEXT, latin1.data(), latin1.size()));
}

bool AmigaEmulator::GetAmigaClipboardText(std::string& utf8, uint32_t* writes) const
{
    if (writes)
        *writes = 0;
    if (!m_coreLoaded || !m_coreClipboard)
        return false;
    if (writes)
        *writes = GetClipboardStatus().amigaWrites;
    std::vector<uint8_t> latin1;
    if (!m_core.ClipboardGet(PKC_CLIP_TEXT, latin1))
        return false;
    utf8 = core::Latin1ToUtf8(std::string(latin1.begin(), latin1.end()));
    return true;
}

namespace {

std::string PcmciaPathUtf8(const std::filesystem::path& path)
{
    const auto value = path.u8string();
    return {reinterpret_cast<const char*>(value.data()), value.size()};
}

} // namespace

AmigaEmulator::PcmciaStatus AmigaEmulator::GetPcmciaStatus() const
{
    PcmciaStatus s;
    if (!m_coreLoaded || !m_gameLoaded || !HasPcmciaControl())
        return s;
    const auto info = m_core.MediaGet(PKC_MEDIA_PCMCIA);
    if (!info)
        return s;
    s.hasSlot = info->slot_present != 0;
    // The API's card kinds are PuAE's, and the host's: 1 SRAM, 2 CompactFlash (ATA), 3 other.
    s.kind = static_cast<PcmciaCardKind>(info->kind);
    s.readOnly = (info->flags & PKC_MEDIA_WRITE_PROTECT) != 0;
    s.insertPending = info->busy == 1;
    s.ejectPending = info->busy == 2;
    s.lastInsertFailed = (info->flags & PKC_MEDIA_INSERT_FAILED) != 0;
    s.memoryHidden = (info->flags & PKC_MEDIA_HIDDEN) != 0;
    if (info->path[0])
        s.image = std::filesystem::path(
            std::u8string(reinterpret_cast<const char8_t*>(info->path), std::strlen(info->path)));
    return s;
}

bool AmigaEmulator::InsertPcmciaCard(PcmciaCardKind kind, const std::filesystem::path& image,
                                     bool readOnly, std::string& error)
{
    if (!HasPcmciaControl()) {
        error = core::CoreWords("this core cannot change PCMCIA cards (needs core 1.135.0)");
        return false;
    }
    if (!m_coreLoaded || !m_gameLoaded) {
        error = "no machine is running";
        return false;
    }
    if (kind != PcmciaCardKind::Sram && kind != PcmciaCardKind::CompactFlash) {
        error = "a card is SRAM or CompactFlash";
        return false;
    }
    std::error_code ec;
    if (!std::filesystem::is_regular_file(image, ec)) {
        error = "no such file: " + PcmciaPathUtf8(image);
        return false;
    }
    const auto size = std::filesystem::file_size(image, ec);
    if (ec || size == 0) {
        error = "the image is empty: " + PcmciaPathUtf8(image);
        return false;
    }
    if (kind == PcmciaCardKind::Sram && size > (4u << 20) + (256u << 10)) {
        error = "an SRAM card holds at most 4 MB (and 256 KB of attribute memory)";
        return false;
    }
    const std::string path = PcmciaPathUtf8(image);
    const pkc::Status inserted = m_core.MediaInsert(
        PKC_MEDIA_PCMCIA, path.c_str(), readOnly ? uint32_t{PKC_MEDIA_WRITE_PROTECT} : 0u,
        kind == PcmciaCardKind::Sram ? PKC_MEDIA_KIND_PCMCIA_SRAM : PKC_MEDIA_KIND_PCMCIA_ATA);
    if (inserted.status() == PKC_E_NOT_FOUND) {
        error = "this machine has no PCMCIA slot (the A600 and A1200 have one)";
        return false;
    }
    if (!inserted) {
        error = "the core refused the card (path too long?)";
        return false;
    }
    m_nativePcmcia = {kind == PcmciaCardKind::Sram ? uint32_t{PKC_MEDIA_KIND_PCMCIA_SRAM}
                                                   : uint32_t{PKC_MEDIA_KIND_PCMCIA_ATA},
                      path, readOnly};
    core::Logger::Info("Emulator: PCMCIA: {} card '{}' going in{}", PcmciaCardKindName(kind), path,
                       readOnly ? " (read-only)" : "");
    return true;
}

bool AmigaEmulator::EjectPcmciaCard(std::string& error)
{
    if (!HasPcmciaControl()) {
        error = core::CoreWords("this core cannot change PCMCIA cards (needs core 1.135.0)");
        return false;
    }
    if (!m_coreLoaded || !m_gameLoaded) {
        error = "no machine is running";
        return false;
    }
    if (!m_core.MediaEject(PKC_MEDIA_PCMCIA)) {
        error = "this machine has no PCMCIA slot (the A600 and A1200 have one)";
        return false;
    }
    m_nativePcmcia = {};
    core::Logger::Info("Emulator: PCMCIA: card coming out");
    return true;
}

bool AmigaEmulator::CreateBlankSramCard(const std::filesystem::path& image, size_t bytes,
                                        std::string& error)
{
    if (bytes == 0 || bytes > (4u << 20)) {
        error = "an SRAM card is 1 byte to 4 MB";
        return false;
    }
    std::ofstream out(image, std::ios::binary | std::ios::trunc);
    if (!out) {
        error = "cannot write " + PcmciaPathUtf8(image);
        return false;
    }
    const std::vector<char> zeros(bytes, 0);
    out.write(zeros.data(), static_cast<std::streamsize>(zeros.size()));
    if (!out) {
        error = "cannot write " + PcmciaPathUtf8(image);
        return false;
    }
    return true;
}

int AmigaEmulator::PutAmigaClipboardIff(const std::vector<uint8_t>& form)
{
    if (!HasClipboardPictures() || form.size() > 10000000)
        return -1;
    const auto put = m_core.ClipboardPut(PKC_CLIP_IFF, form.data(), form.size());
    if (put)
        return 1;
    return put.status() == PKC_E_STATE ? 0 : -1; // busy, or not a FORM
}

int AmigaEmulator::PutAmigaClipboardPicture(const uint8_t* rgb, int width, int height)
{
    if (!HasClipboardPictures())
        return -1;
    const auto form = core::EncodeIlbm(rgb, width, height);
    return form.empty() ? -1 : PutAmigaClipboardIff(form);
}

bool AmigaEmulator::GetAmigaClipboardIff(std::vector<uint8_t>& form, uint32_t* writes) const
{
    if (writes)
        *writes = 0;
    if (!HasClipboardPictures())
        return false;
    if (writes)
        *writes = GetClipboardStatus().amigaWrites;
    return static_cast<bool>(m_core.ClipboardGet(PKC_CLIP_IFF, form));
}

bool AmigaEmulator::GetAmigaClipboardPicture(core::IlbmImage& picture, std::string& error,
                                             uint32_t* writes) const
{
    std::vector<uint8_t> form;
    if (!GetAmigaClipboardIff(form, writes)) {
        error = "the Amiga's clipboard holds no picture";
        return false;
    }
    return core::DecodeIlbm(form.data(), form.size(), picture, error);
}

void AmigaEmulator::SetCpuTraceEnabled(bool enabled)
{
    if (m_cpuTraceEnabled != enabled)
        ResetDemoPerformance();
    m_cpuTraceEnabled = enabled;
    if (HasStream(PKC_STREAM_CPU_TRACE))
        (void)m_core.StreamConfig(PKC_STREAM_CPU_TRACE, 0, enabled ? PKC_STREAM_ENABLE : 0u);
}

AmigaEmulator::DisplayGeometry AmigaEmulator::GetDisplayGeometry() const
{
    DisplayGeometry g;
    if (const auto geometry = m_core.Snapshot<PkcDisplayGeometry>(PKC_SNAP_DISPLAY_GEOMETRY)) {
        g.fullW = geometry->full_w;
        g.fullH = geometry->full_h;
        g.cropX = geometry->crop_x;
        g.cropY = geometry->crop_y;
        g.visibleLeftBorder = geometry->visible_left_border;
        g.frameYAdjust = geometry->frame_y_adjust;
    }
    return g;
}

bool AmigaEmulator::ReadDmaRecord(uint32_t index, DmaSlotRecord** outPtr, int& outHposCount,
                                  int& outVposCount, int* outUsedLines) const
{
    if (outPtr)
        *outPtr = nullptr;
    outHposCount = 0;
    outVposCount = 0;
    if (outUsedLines)
        *outUsedLines = 0;
    if (!HasSnapshot(PKC_SNAP_DMA_RECORD))
        return false;
    const auto ref = m_core.Snapshot<PkcDmaRecordRef>(PKC_SNAP_DMA_RECORD, index);
    if (!ref || ref->record_size != sizeof(DmaSlotRecord))
        return false; // debug_dma off, or a core with another record layout
    if (outPtr)
        *outPtr = static_cast<DmaSlotRecord*>(const_cast<void*>(ref->records));
    outHposCount = ref->hpos;
    outVposCount = ref->vpos;
    // A core that predates `lines` leaves it 0, as an empty table does: the whole table then.
    if (outUsedLines)
        *outUsedLines = ref->lines > 0 && ref->lines <= ref->vpos ? ref->lines : ref->vpos;
    return true;
}

bool AmigaEmulator::GetDmaRecord(DmaSlotRecord** outPtr, int& outHposCount, int& outVposCount,
                                 int* outUsedLines) const
{
    return ReadDmaRecord(0, outPtr, outHposCount, outVposCount, outUsedLines);
}

bool AmigaEmulator::GetDmaRecordLive(DmaSlotRecord** outPtr, int& outHposCount, int& outVposCount,
                                     int* outUsedLines) const
{
    return ReadDmaRecord(1, outPtr, outHposCount, outVposCount, outUsedLines);
}

void AmigaEmulator::SetDebugDma(int mode)
{
    if (HasKnob(PKC_KNOB_DEBUG_DMA))
        (void)m_core.KnobSet(PKC_KNOB_DEBUG_DMA, 0, mode);
}

int AmigaEmulator::GetDebugDma() const
{
    if (!HasKnob(PKC_KNOB_DEBUG_DMA))
        return 0;
    const auto mode = m_core.KnobGet(PKC_KNOB_DEBUG_DMA);
    return mode ? static_cast<int>(*mode) : 0;
}

void AmigaEmulator::ArmDebugDmaForCapture()
{
    if (!HasDmaDebug() || GetDebugDma() != 0)
        return;
    SetDebugDma(1);
    m_captureArmedDebugDma = true;
}

bool AmigaEmulator::StartWaveform(const core::WaveformOptions& options, std::string& error)
{
    if (m_waveform && m_waveform->Active()) {
        error = "a waveform capture is already running, to " + m_waveform->Options().path +
                "; stop it first";
        return false;
    }
    if (!m_coreLoaded || !IsGameLoaded()) {
        error = "no machine is running";
        return false;
    }
    if (!HasDmaDebug()) {
        error = "this core does not record DMA slots";
        return false;
    }
    core::WaveformOptions o = options;
    o.ntsc = GetTargetFps() > 55.0;
    o.cycleExact = IsCpuWaitCycleExact();
    o.producer = fmt::format("Peekaboo {} (core {})", core::constants::AppVersion,
                             GetCoreVersion().empty() ? "?" : GetCoreVersion());
    auto capture = std::make_unique<core::WaveformCapture>();
    if (!capture->Start(o, error))
        return false;
    m_waveform = std::move(capture);
    // The record and the trace, from the next frame on. Each is turned back off at the end only
    // if this turned it on.
    m_waveArmedDebugDma = false;
    if (GetDebugDma() == 0) {
        SetDebugDma(1);
        m_waveArmedDebugDma = true;
    }
    m_waveArmedCpuTrace = false;
    if (!IsCpuTraceEnabled()) {
        SetCpuTraceEnabled(true);
        m_waveArmedCpuTrace = true;
    }
    core::Logger::Info("Waveform: armed, {} -> {}", core::DescribeWaveformOptions(o), o.path);
    return true;
}

void AmigaEmulator::ReleaseWaveformTaps()
{
    if (m_waveArmedDebugDma && m_coreLoaded && HasDmaDebug())
        SetDebugDma(0);
    m_waveArmedDebugDma = false;
    if (m_waveArmedCpuTrace && m_coreLoaded)
        SetCpuTraceEnabled(false);
    m_waveArmedCpuTrace = false;
}

core::WaveformStatus AmigaEmulator::StopWaveform()
{
    if (!m_waveform)
        return {};
    const bool wasActive = m_waveform->Active();
    core::WaveformStatus s = m_waveform->Stop();
    if (wasActive) {
        ReleaseWaveformTaps();
        core::Logger::Info("Waveform: stopped, {} frames, {} colour clocks, {} bytes -> {}",
                           s.framesWritten, s.clocks, s.bytes, s.path);
    }
    return s;
}

core::WaveformStatus AmigaEmulator::GetWaveformStatus() const
{
    return m_waveform ? m_waveform->Status() : core::WaveformStatus{};
}

bool AmigaEmulator::IsWaveformActive() const { return m_waveform && m_waveform->Active(); }

void AmigaEmulator::PumpWaveform()
{
    if (!m_waveform || !m_waveform->Active())
        return;
    core::WaveformFrame f;
    f.frame = m_totalFrameCount;
    f.whole = IsDmaRecordWholeFrame();
    DmaSlotRecord* recs = nullptr;
    int hc = 0, vc = 0;
    if (GetDmaRecord(&recs, hc, vc) && recs) {
        f.records = recs;
        f.hposCount = hc;
        f.vposCount = vc;
    }
    f.haveCycles = m_prevFrameStartCycle != 0 && m_image.frameStartCycle != 0;
    f.startCycle = m_prevFrameStartCycle;
    f.endCycle = m_image.frameStartCycle;
    f.trace = m_cpuTrace;
    f.traceCount = m_image.cpuTraceCount;
    f.traceOverflow = m_image.cpuTraceOverflow;
    f.writes = m_image.regWriteEvents.empty() ? nullptr : m_image.regWriteEvents.data();
    f.writeCount = m_image.regWriteEvents.empty() ? 0 : m_image.regWriteEventCount;
    m_waveform->OnFrame(f);

    if (!m_waveform->Active()) {
        ReleaseWaveformTaps();
        const auto s = m_waveform->Status();
        core::Logger::Info("Waveform: done, {} frames, {} colour clocks, {} bytes -> {}",
                           s.framesWritten, s.clocks, s.bytes, s.path);
        return;
    }
    // Another consumer dropping the record (a window closing, turbo) costs the next frame, which
    // the capture writes as a gap; it is back on for the one after.
    if (GetDebugDma() == 0) {
        SetDebugDma(1);
        m_waveArmedDebugDma = true;
    }
    if (!IsCpuTraceEnabled()) {
        SetCpuTraceEnabled(true);
        m_waveArmedCpuTrace = true;
    }
}

int AmigaEmulator::ReadDiskTrack(int drive, int track, uint8_t* buf, int buflen) const
{
    if (drive < 0 || drive > 3 || track < 0 || !buf || buflen <= 0)
        return -1;
    const uint32_t slot = PKC_MEDIA_DF0 + static_cast<uint32_t>(drive);
    size_t needed = 0;
    const pkc::Status s =
        m_core.MediaReadTrack(slot, static_cast<uint32_t>(track), buf, size_t(buflen), needed);
    if (s)
        return static_cast<int>(needed);
    if (s.status() != PKC_E_BUFFER)
        return -1;
    // A buffer smaller than the track gets the track's first bytes, as the core's read always
    // gave.
    std::vector<uint8_t> whole(needed);
    if (!m_core.MediaReadTrack(slot, static_cast<uint32_t>(track), whole.data(), whole.size(),
                               needed))
        return -1;
    std::memcpy(buf, whole.data(), size_t(buflen));
    return buflen;
}

int AmigaEmulator::DiskTrackBytes(int drive) const
{
    if (drive < 0 || drive > 3)
        return -1;
    size_t needed = 0;
    const pkc::Status s =
        m_core.MediaReadTrack(PKC_MEDIA_DF0 + static_cast<uint32_t>(drive), 0, nullptr, 0, needed);
    return s || s.status() == PKC_E_BUFFER ? static_cast<int>(needed) : -1;
}

bool AmigaEmulator::WriteDiskBytes(int drive, uint32_t diskByteOffset, const uint8_t* data,
                                   uint32_t numBytes)
{
    if (!m_core || drive < 0 || drive > 3 || (numBytes > 0 && !data))
        return false;

    // The disk is rebuilt from the core's own tracks, patched, and put back in. A track is as
    // many sectors as the image has - 11 on a DD disk, 22 on an HD one - and media_read_track
    // says how many track 0 has. Nothing is rebuilt from a drive the core can't read: an empty
    // or live drive, or a disk change still going in, which WinUAE takes about two seconds of
    // emulated time over - the one an earlier write's insert started among them. Those tracks
    // read nothing, and a disk rebuilt around them went back in as zeros (December review
    // EMU-08).
    constexpr int kDdTrackSize = 11 * 512;
    constexpr int kHdTrackSize = 22 * 512;
    constexpr int kNumTracks = 160;
    const int trackSize = DiskTrackBytes(drive);
    if (trackSize < 0) {
        core::Logger::Error("Emulator: WriteDiskBytes: DF{} reads no disk: empty, a live drive, "
                            "or a disk change still going in (about two seconds of running)",
                            drive);
        return false;
    }
    if (trackSize != kDdTrackSize && trackSize != kHdTrackSize) {
        core::Logger::Error("Emulator: WriteDiskBytes: DF{}'s tracks are {} bytes, not an ADF's",
                            drive, trackSize);
        return false;
    }
    const uint32_t diskTotal = static_cast<uint32_t>(kNumTracks * trackSize);
    if (diskByteOffset > diskTotal || numBytes > diskTotal - diskByteOffset)
        return false;

    std::vector<uint8_t> adf(diskTotal);
    for (int t = 0; t < kNumTracks; t++) {
        if (ReadDiskTrack(drive, t, adf.data() + size_t(t) * size_t(trackSize), trackSize) !=
            trackSize) {
            core::Logger::Error("Emulator: WriteDiskBytes: DF{} track {} did not read whole; the "
                                "disk is left as it is",
                                drive, t);
            return false;
        }
    }

    if (numBytes > 0)
        memcpy(adf.data() + diskByteOffset, data, numBytes);
    return InsertDisk(drive, adf);
}

// --- FloppyBridge -----------------------------------------------------------

std::string AmigaEmulator::BuildBridgeConfigString(const BridgeConfig& cfg)
{
    // Upstream's own serialisation, matching BridgeConfig::toString() in
    // the fork's od-peekaboo/floppybridge_lib.cpp, so a string written here is
    // interchangeable with one written by WinUAE's FloppyBridge.dll:
    //     [bridgeIndex|flags|comPort|bridgeMode|bridgeDensity]
    // flags packs autoCache (1), driveCable low bit (2), autoDetectComPort (4),
    // smartSpeed (8) and driveCable high bits (16|32). autoDetectComPort is
    // always off here: the UI picks a port from EnumBridgeComPorts().
    //
    // Bit 64 is allowWrites, and it is OURS rather than upstream's - upstream leaves
    // that bit free, so a string written here still reads correctly in WinUAE's
    // FloppyBridge.dll (which ignores the bit) and a string from it reads as
    // writes-not-allowed here, which is the safe default. See
    // the fork's od-peekaboo/floppybridge_lib.cpp, which parses it.
    const unsigned cable = (unsigned)cfg.driveCable;
    const unsigned flags = (cfg.autoCache ? 1u : 0u) | ((cable & 1u) << 1) | ((cable & 6u) << 3) |
                           (cfg.smartSpeed ? 8u : 0u) | (cfg.allowWrites ? 64u : 0u);

    std::string s = "[" + std::to_string(cfg.driverIndex) + "|" + std::to_string(flags) + "|" +
                    cfg.comPort + "|" + std::to_string(cfg.bridgeMode) + "|" +
                    std::to_string(cfg.bridgeDensity) + "]";

    // UAE's floppyslot::dfxprofile is TCHAR[32] and the core prefixes
    // "FloppyBridge:" (13 chars). Refuse rather than let the core truncate.
    constexpr size_t kMaxProfile = 32;
    constexpr size_t kPrefixLen = 13;
    if (s.size() + kPrefixLen + 1 > kMaxProfile)
        return std::string();

    return s;
}

bool AmigaEmulator::AttachBridgeDrive(unsigned driveIndex, const BridgeConfig& cfg)
{
    if (driveIndex >= 4 || !m_coreDriveBridges)
        return false;

    // Require a port. Measured: opening a port that does not exist fails in ~12 ms,
    // but leaving the field empty makes the driver auto-scan every serial device on
    // the machine and handshake with whatever answers - 819 ms on this machine, ~41
    // frames of stall inside DISK_vsync(). The UI always picks a port from
    // EnumBridgeComPorts(), so refusing here costs nothing.
    if (cfg.comPort.empty())
        return false;

    const std::string config = BuildBridgeConfigString(cfg);
    if (config.empty())
        return false;

    if (!m_core.ApplyConfig("peekaboo.drive." + std::to_string(driveIndex) + ".bridge=" + config +
                            "\n"))
        return false;

    m_bridgeDrive[driveIndex] = true;
    return true;
}

void AmigaEmulator::DetachBridgeDrive(unsigned driveIndex)
{
    if (driveIndex >= 4)
        return;

    m_bridgeDrive[driveIndex] = false;
    if (m_coreDriveBridges)
        (void)m_core.ApplyConfig("peekaboo.drive." + std::to_string(driveIndex) + ".bridge=\n");
}

int AmigaEmulator::ShutdownBridgeDrives()
{
    const bool anyBridged =
        std::any_of(std::begin(m_bridgeDrive), std::end(m_bridgeDrive), [](bool b) { return b; });

    if (!HasAction(PKC_ACTION_DRIVE_BRIDGE_SHUTDOWN)) {
        // Only worth saying when a slot is actually live: on an older core this is
        // the difference between a clean stop and a drive that keeps knocking.
        if (anyBridged)
            core::Logger::Warn("Live floppy: this core cannot stop its live drives on unload "
                               "(no adm_shutdown_drive_bridges; rebuild the core, expect "
                               "1.81.0 or later). The drive may keep running after the "
                               "machine stops.");
        return -1;
    }

    // The action reports no count: the drives that were open are the ones it stops.
    int stopped = 0;
    for (unsigned i = 0; i < 4; ++i) {
        BridgeStatus status;
        if (GetBridgeStatus(i, status) && status.opened)
            ++stopped;
    }
    (void)m_core.Action(PKC_ACTION_DRIVE_BRIDGE_SHUTDOWN);
    if (stopped > 0)
        core::Logger::Info("Live floppy: stopped {} live drive(s) before unloading the core",
                           stopped);
    for (bool& b : m_bridgeDrive)
        b = false;
    return stopped;
}

bool AmigaEmulator::IsBridgeDrive(unsigned driveIndex) const
{
    return driveIndex < 4 && m_bridgeDrive[driveIndex];
}

bool AmigaEmulator::GetBridgeStatus(unsigned driveIndex, BridgeStatus& out) const
{
    out = BridgeStatus{};
    if (driveIndex >= 4 || !HasSnapshot(PKC_SNAP_DRIVE_BRIDGE))
        return false;
    const auto state = m_core.Snapshot<PkcDriveBridgeState>(PKC_SNAP_DRIVE_BRIDGE, driveIndex);
    if (!state)
        return false;
    out.configured = state->configured;
    out.opened = state->opened;
    out.diskInDrive = state->disk_in_drive;
    out.writeProtected = state->write_protected;
    out.cylinder = state->cylinder;
    static_assert(sizeof(out.driverName) == sizeof(state->driver_name) &&
                  sizeof(out.lastError) == sizeof(state->last_error));
    std::memcpy(out.driverName, state->driver_name, sizeof(out.driverName));
    std::memcpy(out.lastError, state->last_error, sizeof(out.lastError));
    return true;
}

namespace {
// Split the core's newline-separated list export into a vector, dropping the
// trailing empty element the final '\n' produces.
} // namespace

std::vector<std::string> AmigaEmulator::GetKnownBridgeDriverList()
{
    // Only a fallback for when the core is not loaded - GetBridgeDriverList()
    // asks the core itself whenever it can. The index order is fixed by
    // staticDriverInfo() in the fork's od-peekaboo/floppybridge_lib.cpp, and the
    // names are each driver's own staticBridgeInformation().
    //
    // 0-2 are upstream FloppyDriveBridge. 3 and 4 are ours, and both are
    // streaming drivers: one track at a time, read from the platter on demand,
    // no cache and no read-ahead.
    // 5 is the XCopy board again, driven the way the Greaseweazle is: bounded
    // reads into the template's revolution cache.
    return {"DrawBridge aka Arduino Reader/Writer", "Greaseweazle", "SuperCard Pro",
            "XCopy Standalone (streaming)", "XCopy Standalone (buffered)"};
}

std::vector<std::string> AmigaEmulator::GetBridgeDriverList() const
{
    // Before the core is loaded there is nothing to ask, and "no drivers" would be
    // a lie: the drivers are compiled into the bundled core. Answer from the known
    // list so the UI can be configured with the emulator stopped. Once the core is
    // loaded it is the authority - including when it says nothing, which is what an
    // old core without bridge support genuinely means.
    if (!m_coreLoaded)
        return GetKnownBridgeDriverList();

    std::vector<std::string> out;
    if (!m_core.DriveBridgeDrivers(out))
        return {};
    return out;
}

std::vector<std::string> AmigaEmulator::EnumBridgeComPorts() const
{
    // Same reasoning as the driver list, except the fallback is a real host-side
    // enumeration rather than a fixed table: the ports exist whether or not the
    // core is loaded, and the user has to be able to pick one before starting.
    if (!m_coreLoaded)
        return EnumHostSerialPorts();

    // Enumeration walks the OS device list, not the serial link, so this does
    // not block on USB even with a device attached.
    std::vector<std::string> out;
    if (!m_core.DriveBridgePorts(out))
        return {};
    return out;
}

std::vector<std::string> AmigaEmulator::EnumHostSerialPorts()
{
    std::vector<std::string> out;
#ifdef _WIN32
    // QueryDosDevice with a null name lists every DOS device; the COMn entries are
    // exactly the ports present right now. kernel32 only - no setupapi, no registry.
    std::vector<char> buf(65536);
    DWORD len = QueryDosDeviceA(nullptr, buf.data(), (DWORD)buf.size());
    if (len == 0)
        return out;
    for (const char* p = buf.data(); *p; p += strlen(p) + 1) {
        if (strncmp(p, "COM", 3) != 0)
            continue;
        const char* digits = p + 3;
        if (*digits == 0)
            continue;
        bool numeric = true;
        for (const char* d = digits; *d; ++d)
            numeric = numeric && (*d >= '0' && *d <= '9');
        if (numeric)
            out.emplace_back(p);
    }
    std::sort(out.begin(), out.end(), [](const std::string& a, const std::string& b) {
        return std::stoi(a.substr(3)) < std::stoi(b.substr(3));
    });
#elif defined(__APPLE__)
    // Mirrors SerialIO.cpp's own macOS scan: USB serial devices only.
    std::error_code ec;
    for (const auto& e : std::filesystem::directory_iterator("/dev", ec)) {
        const std::string name = e.path().filename().string();
        if (name.rfind("tty.usb", 0) == 0)
            out.push_back("/dev/" + name);
    }
    std::sort(out.begin(), out.end());
#else
    // Mirrors SerialIO.cpp's Linux scan: a tty whose device link goes through usb,
    // which skips the virtual and bluetooth ttys that would otherwise flood the list.
    std::error_code ec;
    for (const auto& e : std::filesystem::directory_iterator("/sys/class/tty", ec)) {
        const std::string name = e.path().filename().string();
        std::error_code linkEc;
        // canonical() resolves the class symlink into /sys/devices/...; the "usb"
        // component only appears on the real device path, never on a virtual tty.
        const auto real = std::filesystem::canonical(e.path(), linkEc);
        if (linkEc)
            continue;
        const std::string t = real.string();
        if (t.find("/usb") == std::string::npos)
            continue;
        out.push_back("/dev/" + name);
    }
    std::sort(out.begin(), out.end());
#endif
    return out;
}

bool AmigaEmulator::GetCustomRegisters(core::Custom& outCustom) const
{
    if (!m_coreLoaded || !m_gameLoaded)
        return false;

    uint16_t buffer[256];
    std::memset(buffer, 0, sizeof(buffer));

    // The registers as last written (PKC_SNAP_CUSTOM), so reading a write-only one has no side
    // effects.
    size_t got = 0;
    if (!m_core.SnapshotInto(PKC_SNAP_CUSTOM, 0, buffer, sizeof(buffer), got) ||
        got != sizeof(buffer))
        return false;

    // The registers only hardware writes, where the read value is the one worth showing. Core
    // 1.139.0 peeks them without side effects. The bank's wget is the CPU's own read: on OCS it
    // takes DENISEID and HHPOSR for write-only registers and writes the chip bus into them, which
    // the register log showed as CPU writes every time the debugger looked. An older core keeps
    // that read for the registers every chipset has, and leaves those two at what was written.
    static constexpr uint32_t kReadable[] = {
        0x002, // DMACONR
        0x004, // VPOSR
        0x006, // VHPOSR
        0x00A, // JOY0DAT
        0x00C, // JOY1DAT
        0x010, // ADKCONR
        0x012, // POT0DAT
        0x014, // POT1DAT
        0x016, // POTGOR
        0x01C, // INTENAR
        0x01E, // INTREQR
        0x07C, // DENISEID (ECS Denise and AGA)
        0x1DA, // HHPOSR (ECS Agnus)
    };
    bool peeked = false;
    for (uint32_t offset : kReadable) {
        uint8_t word[2] = {};
        const auto read = m_core.ReadMemory(PKC_SPACE_CUSTOM, offset, word, 2, PKC_MEM_PEEK);
        if (read.status() == PKC_E_UNSUPPORTED)
            break; // a core that can't peek: the bank's read below
        peeked = true;
        if (read)
            buffer[offset / 2] = static_cast<uint16_t>(word[0] << 8 | word[1]);
    }
    if (!peeked) {
        for (uint32_t offset : kReadable) {
            uint8_t word[2] = {};
            if (offset != 0x07C && offset != 0x1DA &&
                m_core.ReadMemory(PKC_SPACE_CUSTOM, offset, word, 2, PKC_MEM_BUS))
                buffer[offset / 2] = static_cast<uint16_t>(word[0] << 8 | word[1]);
        }
    }
    // SPRxPOS/CTL/DATA/DATB: sprite DMA loads them past the write shadow, so ask the sprite
    // (PuAE core 1.140.0). Only a peek: the CPU's read of these write-only registers is the
    // write-only path. A core that can't peek them keeps the shadow.
    if (peeked) {
        for (uint32_t offset = 0x140; offset < 0x180; offset += 2) {
            uint8_t word[2] = {};
            if (m_core.ReadMemory(PKC_SPACE_CUSTOM, offset, word, 2, PKC_MEM_PEEK))
                buffer[offset / 2] = static_cast<uint16_t>(word[0] << 8 | word[1]);
        }
    }

    std::memcpy(&outCustom, buffer, sizeof(core::Custom));
    return true;
}

bool AmigaEmulator::ReadCustomRegisterWord(uint32_t offset, uint16_t& out) const
{
    if (offset / 2 >= sizeof(core::Custom) / 2)
        return false;
    core::Custom regs{};
    if (!GetCustomRegisters(regs))
        return false;
    out = reinterpret_cast<const volatile uint16_t*>(&regs)[offset / 2];
    return true;
}

bool AmigaEmulator::ExecuteDebugCommand(const std::string& cmd, std::string& output) const
{
    output.clear();
    if (!m_coreLoaded || !m_gameLoaded || !HasDebugCommand() || cmd.empty())
        return false;

    constexpr size_t kMaxOut = 256 * 1024;
    std::vector<char> out(kMaxOut, '\0');
    size_t written = 0;
    if (!m_core.DebugCommand(cmd.c_str(), out.data(), out.size(), written))
        return false;

    out[kMaxOut - 1] = '\0';
    const size_t len = std::min(written, kMaxOut - 1);
    output.assign(out.data(), len);
    if (written >= kMaxOut - 1) {
        output.append("\n[warn] Debug output truncated by host buffer.\n");
    }
    return true;
}

bool AmigaEmulator::IsDebugBreakPending() const
{
    // Host-side KPrintF-text break (see FlushSerialLogLine). Drained first, but the core's own
    // read-and-clear flag is still consumed below so a breakpoint that fired in the same frame
    // doesn't stop us a second time on resume.
    // An Exocet row breakpoint (RequestHostBreak) is reported the same way.
    const bool kprintfBreak = m_image.kprintfBreakPending || m_image.hostBreakPending;
    m_image.kprintfBreakPending = false;
    m_image.hostBreakPending = false;

    if (!m_coreLoaded || !m_gameLoaded || !m_core)
        return kprintfBreak;
    // Update() may already have taken the core's flag to end a catch-up batch.
    const bool latched = m_image.coreBreakLatched;
    m_image.coreBreakLatched = false;
    const bool pending = m_image.coreBreakPending;
    m_image.coreBreakPending = false;
    if (!pending && !latched) {
        // Nothing from the core: a KPrintF match is the whole reason for this break, so clear
        // any stale watchpoint details that would otherwise be reported alongside it.
        if (kprintfBreak)
            m_hasLatchedMemwatch = false;
        return kprintfBreak;
    }

    // A break just fired this frame. Latch the watchpoint hit (if any) that caused
    // it so the console banner and the Breakpoints window can both read it while
    // paused. Refresh every break so a later PC break clears any stale watch hit.
    m_hasLatchedMemwatch = false;
    // The run that stopped took the core's watch hit (PKC_SNAP_STOP_HIT's watch fields).
    if (const auto hit = m_core.Snapshot<PkcStopHit>(PKC_SNAP_STOP_HIT); hit && hit->watch_valid) {
        MemwatchHit h{};
        h.pc = hit->watch_pc;
        h.addr = hit->watch_addr;
        h.val = hit->watch_value;
        h.rwi = static_cast<int>(hit->watch_access);
        h.size = static_cast<int>(hit->watch_width);
        h.accessMask = hit->watch_source;
        h.reg = hit->watch_reg;
        m_latchedMemwatch = h;
        m_hasLatchedMemwatch = true;
    }
    return true;
}

bool AmigaEmulator::ConsumeKprintfHit(core::KprintfHit& out) const
{
    if (!m_image.hasKprintfHit)
        return false;
    out = m_kprintfHit;
    m_image.hasKprintfHit = false;
    return true;
}

bool AmigaEmulator::GetLastKprintfHit(core::KprintfHit& out) const
{
    if (!m_image.hasLatchedKprintf)
        return false;
    out = m_kprintfHit;
    return true;
}

void AmigaEmulator::CancelDebugTrace() const
{
    if (!m_coreLoaded || !m_gameLoaded || !HasAction(PKC_ACTION_CANCEL_TRACE))
        return;
    // An arm not yet run goes too: arming and then cancelling left nothing armed.
    m_image.stepOverNextRun = false;
    (void)m_core.Action(PKC_ACTION_CANCEL_TRACE);
}

void AmigaEmulator::ArmDebugTrace() const
{
    // The next run resumes over the debugger's stop (PKC_RUN_STEP_OVER), which clears the
    // core's pending break; a latched copy of it goes now, as it always did.
    m_image.coreBreakLatched = false;
    if (!m_coreLoaded || !m_gameLoaded || !m_coreStepOver)
        return;
    m_image.coreBreakPending = false;
    m_image.stepOverNextRun = true;
}

// Stop conditions (group 2b). Each kind has at most one live condition, the host's; arming
// replaces it. The core's hit latches reach the host through run()'s PkcStop (TakeStop) and are
// kept here until asked for, as the core kept them.
void AmigaEmulator::RemoveStop(uint32_t& id) const
{
    if (id == 0)
        return;
    (void)m_core.StopRemove(id); // PKC_E_NOT_FOUND: a one-shot that fired is already gone
    id = 0;
}

namespace {
PkcStopCond MakeStopCond(uint32_t kind, uint32_t flags)
{
    auto cond = pkc::Sized<PkcStopCond>();
    cond.kind = kind;
    cond.flags = flags;
    return cond;
}
} // namespace

void AmigaEmulator::TakeStop(const PkcStop& stop)
{
    if (stop.debug_break)
        m_image.coreBreakPending = true;
    if (stop.fired == 0)
        return;
    const auto hit = m_core.Snapshot<PkcStopHit>(PKC_SNAP_STOP_HIT);
    if (!hit)
        return;
    const auto fired = [&](uint32_t kind) { return (stop.fired >> kind) & 1u; };
    if (fired(PKC_COND_INSTRUCTIONS)) {
        m_image.stopInstructions = 0; // one-shot
        m_image.oneShotStopPc = hit->pc;
        m_image.oneShotExecuted = hit->value;
        m_image.oneShotStatus =
            static_cast<int>(hit->pc == hit->addr ? OneShotBreakpointStatus::Hit
                                                  : OneShotBreakpointStatus::BudgetExpired);
    }
    if (fired(PKC_COND_BOOTBLOCK)) {
        m_image.stopBootblock = 0; // one-shot
        m_image.fbHit = true;
        m_image.fbEntry = hit->entry;
    }
    if (fired(PKC_COND_EXCEPTION)) {
        m_image.exceptionHit = true;
        m_image.exceptionVector = static_cast<int>(hit->vector);
    }
    if (fired(PKC_COND_BEAM)) {
        m_image.stopBeam = 0; // one-shot
        m_image.beamHit = true;
    }
    if (fired(PKC_COND_DISK)) {
        m_image.diskBreakHit = true;
        std::memcpy(m_image.diskBreakEvent, hit->disk_event, sizeof(m_image.diskBreakEvent));
    }
    if (fired(PKC_COND_ICOUNT)) {
        m_image.stopIcount = 0; // one-shot
        m_image.revStopHit = true;
    }
    if (fired(PKC_COND_COPPER)) {
        m_image.stopCopper = 0; // one-shot
        m_image.copperStepHit = true;
        m_image.copperStepIp = hit->copper_ip;
        m_image.copperStepIr0 = hit->copper_ir0;
        m_image.copperStepIr1 = hit->copper_ir1;
        m_image.copperStepVpos = static_cast<uint16_t>(hit->vpos);
        m_image.copperStepHpos = static_cast<uint16_t>(hit->hpos);
    }
}

bool AmigaEmulator::ArmOneShotBreakpoint(uint32_t address, uint32_t instructionBudget) const
{
    if (!m_coreLoaded || !m_gameLoaded || !HasOneShotBreakpoint() || instructionBudget == 0)
        return false;
    RemoveStop(m_image.stopInstructions);
    auto cond = MakeStopCond(PKC_COND_INSTRUCTIONS, PKC_COND_ONE_SHOT);
    cond.addr = address;
    cond.count = instructionBudget;
    const auto id = m_core.StopAdd(cond);
    if (!id)
        return false;
    m_image.stopInstructions = *id;
    m_image.oneShotStatus = static_cast<int>(OneShotBreakpointStatus::Armed);
    m_image.oneShotStopPc = 0;
    m_image.oneShotExecuted = 0;
    m_image.oneShotBudget = instructionBudget;
    return true;
}

void AmigaEmulator::CancelOneShotBreakpoint() const
{
    if (!m_coreLoaded || !m_gameLoaded || !HasOneShotBreakpoint())
        return;
    if (m_image.stopInstructions != 0) {
        if (const auto live = m_core.StopFind(m_image.stopInstructions))
            m_image.oneShotExecuted = m_image.oneShotBudget - static_cast<uint32_t>(live->count);
        RemoveStop(m_image.stopInstructions);
    }
    if (m_image.oneShotStatus != static_cast<int>(OneShotBreakpointStatus::Idle))
        m_image.oneShotStatus = static_cast<int>(OneShotBreakpointStatus::Cancelled);
}

AmigaEmulator::OneShotBreakpointStatus
AmigaEmulator::GetOneShotBreakpointStatus(uint32_t* stopPc, uint32_t* executed) const
{
    if (stopPc)
        *stopPc = 0;
    if (executed)
        *executed = 0;
    if (!m_coreLoaded || !m_gameLoaded || !HasOneShotBreakpoint())
        return OneShotBreakpointStatus::Unavailable;
    const auto status = static_cast<OneShotBreakpointStatus>(m_image.oneShotStatus);
    if (status == OneShotBreakpointStatus::Armed) {
        // Still running: the progress is the core's (stop_list gives the budget left).
        if (executed && m_image.stopInstructions != 0) {
            if (const auto live = m_core.StopFind(m_image.stopInstructions))
                *executed = m_image.oneShotBudget - static_cast<uint32_t>(live->count);
        }
        return status;
    }
    if (stopPc)
        *stopPc = m_image.oneShotStopPc;
    if (executed)
        *executed = m_image.oneShotExecuted;
    return status;
}

void AmigaEmulator::ArmBreakOnBootblock(bool on) const
{
    if (!m_coreLoaded || !m_gameLoaded || !HasFb())
        return;
    RemoveStop(m_image.stopBootblock);
    if (!on)
        return;
    m_image.fbHit = false;
    if (const auto id = m_core.StopAdd(MakeStopCond(PKC_COND_BOOTBLOCK, PKC_COND_ONE_SHOT)))
        m_image.stopBootblock = *id;
}

bool AmigaEmulator::IsBootblockArmed() const
{
    if (!m_coreLoaded || !m_gameLoaded || !HasFb())
        return false;
    return m_image.stopBootblock != 0;
}

uint32_t AmigaEmulator::BootblockEntry() const
{
    if (!m_coreLoaded || !m_gameLoaded || !HasFb())
        return 0;
    return m_image.fbEntry;
}

bool AmigaEmulator::ConsumeBootblockHit() const
{
    if (!m_coreLoaded || !m_gameLoaded || !HasFb())
        return false;
    return std::exchange(m_image.fbHit, false);
}

void AmigaEmulator::ArmExceptionBreak(uint64_t mask) const
{
    if (!m_coreLoaded || !m_gameLoaded || !HasExceptionBreak())
        return;
    RemoveStop(m_image.stopException);
    m_image.exceptionHit = false;
    if (mask == 0)
        return;
    auto cond = MakeStopCond(PKC_COND_EXCEPTION, 0);
    cond.vectors = mask;
    if (const auto id = m_core.StopAdd(cond))
        m_image.stopException = *id;
}

bool AmigaEmulator::ConsumeExceptionHit(int& outVector) const
{
    if (!m_coreLoaded || !m_gameLoaded || !HasExceptionBreak() || !m_image.exceptionHit)
        return false;
    m_image.exceptionHit = false;
    outVector = m_image.exceptionVector;
    return true;
}

void AmigaEmulator::ArmBeamBreak(int vpos, int hpos) const
{
    if (!m_coreLoaded || !m_gameLoaded || !HasBeamBreak())
        return;
    RemoveStop(m_image.stopBeam);
    m_image.beamHit = false;
    if (vpos < 0)
        return;
    auto cond = MakeStopCond(PKC_COND_BEAM, PKC_COND_ONE_SHOT);
    cond.vpos = static_cast<uint32_t>(vpos);
    cond.hpos = static_cast<uint32_t>(hpos);
    if (const auto id = m_core.StopAdd(cond))
        m_image.stopBeam = *id;
}

int AmigaEmulator::GetDiskDmaPayload(uint32_t off, uint32_t len, uint8_t* out) const
{
    if (!m_coreLoaded || !HasStream(PKC_STREAM_DISK_DMA) || !out || len == 0)
        return 0;
    size_t written = 0;
    if (!m_core.StreamPayload(PKC_STREAM_DISK_DMA, off, out, len, written))
        return 0;
    return static_cast<int>(written);
}

void AmigaEmulator::ArmDiskBreak(int access, int cyl, int side, int sector, uint32_t addrLo,
                                 uint32_t addrHi) const
{
    if (!m_coreLoaded || !m_gameLoaded || !HasDiskBreak())
        return;
    RemoveStop(m_image.stopDisk);
    m_image.diskBreakHit = false;
    if (access < 0)
        return;
    auto cond = MakeStopCond(PKC_COND_DISK, 0);
    cond.event = static_cast<uint32_t>(access);
    cond.vpos = static_cast<uint32_t>(cyl);
    cond.hpos = static_cast<uint32_t>(side);
    cond.value = static_cast<uint32_t>(sector);
    cond.addr = addrLo;
    cond.end = addrHi;
    if (const auto id = m_core.StopAdd(cond))
        m_image.stopDisk = *id;
}

bool AmigaEmulator::IsDiskBreakArmed() const
{
    if (!m_coreLoaded || !m_gameLoaded || !HasDiskBreak())
        return false;
    return m_image.stopDisk != 0;
}

bool AmigaEmulator::ConsumeDiskBreakHit(DiskDmaEvent& outEvent) const
{
    if (!m_coreLoaded || !m_gameLoaded || !HasDiskBreak() || !m_image.diskBreakHit)
        return false;
    m_image.diskBreakHit = false;
    static_assert(sizeof(DiskDmaEvent) <= sizeof(m_image.diskBreakEvent));
    std::memcpy(&outEvent, m_image.diskBreakEvent, sizeof(DiskDmaEvent));
    return true;
}

bool AmigaEmulator::ConsumeBeamHit() const
{
    if (!m_coreLoaded || !m_gameLoaded || !HasBeamBreak())
        return false;
    return std::exchange(m_image.beamHit, false);
}

void AmigaEmulator::ArmCopperStep(bool on) const
{
    if (!m_coreLoaded || !m_gameLoaded || !HasCopperStep())
        return;
    RemoveStop(m_image.stopCopper);
    m_image.copperStepHit = false;
    if (!on)
        return;
    if (const auto id = m_core.StopAdd(MakeStopCond(PKC_COND_COPPER, PKC_COND_ONE_SHOT)))
        m_image.stopCopper = *id;
}

bool AmigaEmulator::IsCopperHeld() const
{
    if (!m_coreLoaded || !m_gameLoaded || !HasCopperStep())
        return false;
    const auto state = m_core.Snapshot<PkcCopperState>(PKC_SNAP_COPPER);
    return state && state->held != 0;
}

void AmigaEmulator::SetCpuWaitCapture(bool on)
{
    m_cpuWaitCapture = on;
    if (m_coreLoaded && HasStream(PKC_STREAM_CPU_WAIT))
        (void)m_core.StreamConfig(PKC_STREAM_CPU_WAIT, 0, on ? PKC_STREAM_ENABLE : 0u);
}

bool AmigaEmulator::IsCpuWaitCycleExact() const
{
    if (!m_coreLoaded || !HasStream(PKC_STREAM_CPU_WAIT))
        return false;
    uint64_t cursor = 0; // a read of no records: `extra` is the state, 4 a cycle-exact CPU
    const auto read = m_core.StreamRead(PKC_STREAM_CPU_WAIT, 0, cursor, nullptr, 0);
    return read && (read->extra & 4) != 0;
}

std::optional<core::CpuWaitReport> AmigaEmulator::GetCpuWaits(bool live, size_t maxPcs) const
{
    if (!m_coreLoaded || !HasSnapshot(PKC_SNAP_CPU_WAIT_FRAME))
        return std::nullopt;
    // 83 KB: on the heap, not the stack (see the AmigaEmulator stack-size note).
    auto raw = std::make_unique<core::cpuwait::RawFrame>();
    size_t got = 0;
    if (!m_core.SnapshotInto(PKC_SNAP_CPU_WAIT_FRAME, live ? 1 : 0, raw.get(),
                             sizeof(core::cpuwait::RawFrame), got) ||
        got != sizeof(core::cpuwait::RawFrame))
        return std::nullopt; // nothing yet, or a core built with another layout
    core::CpuWaitReport report;
    if (!core::SummarizeCpuWaits(*raw, maxPcs, report))
        return std::nullopt;
    return report;
}

void AmigaEmulator::SetChipChecks(bool on)
{
    m_chipChecks = on;
    if (m_coreLoaded && HasStream(PKC_STREAM_CHIPCHECK))
        (void)m_core.StreamConfig(PKC_STREAM_CHIPCHECK, 0, on ? PKC_STREAM_ENABLE : 0u);
}

bool AmigaEmulator::GetChipChecks(core::chipcheck::Report& out) const
{
    out = {};
    if (!m_coreLoaded || !HasStream(PKC_STREAM_CHIPCHECK))
        return false;
    out.entries.resize(core::chipcheck::kMaxEntries);
    uint64_t cursor = 0;
    const auto read =
        m_core.StreamRead(PKC_STREAM_CHIPCHECK, 0, cursor, out.entries.data(), out.entries.size());
    if (!read || read->record_size != sizeof(core::chipcheck::RawEntry)) {
        out.entries.clear(); // a core built with another entry layout
        return false;
    }
    out.on = (read->flags & PKC_STREAM_CAPTURING) != 0;
    out.dropped = static_cast<uint32_t>(read->lost);
    out.entries.resize(read->count);
    return true;
}

void AmigaEmulator::SetSmc(bool on)
{
    m_smc = on;
    if (m_coreLoaded && HasStream(PKC_STREAM_SMC))
        (void)m_core.StreamConfig(PKC_STREAM_SMC, 0, on ? PKC_STREAM_ENABLE : 0u);
}

bool AmigaEmulator::GetSmc(core::smc::Report& out) const
{
    out = {};
    if (!m_coreLoaded || !HasStream(PKC_STREAM_SMC))
        return false;
    out.entries.resize(core::smc::kMaxEntries);
    uint64_t cursor = 0;
    const auto read =
        m_core.StreamRead(PKC_STREAM_SMC, 0, cursor, out.entries.data(), out.entries.size());
    if (!read || read->record_size != sizeof(core::smc::RawEntry)) {
        out.entries.clear(); // a core built with another entry layout
        return false;
    }
    out.on = (read->flags & PKC_STREAM_CAPTURING) != 0;
    out.dropped = static_cast<uint32_t>(read->lost);
    out.codeWords = read->extra;
    out.entries.resize(read->count);
    return true;
}

void AmigaEmulator::ClearSmc()
{
    if (m_coreLoaded)
        ClearStream(PKC_STREAM_SMC);
}

void AmigaEmulator::ClearChipChecks()
{
    if (m_coreLoaded)
        ClearStream(PKC_STREAM_CHIPCHECK);
}

bool AmigaEmulator::ConsumeCopperStepHit(CopperStepHit& out) const
{
    if (!m_coreLoaded || !m_gameLoaded || !HasCopperStep() || !m_image.copperStepHit)
        return false;
    m_image.copperStepHit = false;
    out.ip = m_image.copperStepIp;
    out.ir0 = m_image.copperStepIr0;
    out.ir1 = m_image.copperStepIr1;
    out.vpos = m_image.copperStepVpos;
    out.hpos = m_image.copperStepHpos;
    return true;
}

bool AmigaEmulator::GetLastMemwatchHit(MemwatchHit& out) const
{
    if (!m_hasLatchedMemwatch)
        return false;
    out = m_latchedMemwatch;
    return true;
}

bool AmigaEmulator::WriteCustomRegister(uint32_t addr, uint16_t value) const
{
    if (!m_coreLoaded || !m_gameLoaded)
        return false;
    if (addr < 0xDFF000 || addr > 0xDFF1FE || (addr & 1u) != 0u)
        return false;

    // Intentional live write: the register's write handler runs between runs, as a CPU write
    // would (write_memory). This is the expected behaviour for debug register poking.
    const uint8_t word[2] = {static_cast<uint8_t>(value >> 8), static_cast<uint8_t>(value)};
    return static_cast<bool>(
        m_core.WriteMemory(PKC_SPACE_CUSTOM, addr - 0xDFF000u, word, 2, PKC_MEM_BUS));
}

bool AmigaEmulator::WriteCIARegister(uint32_t addr, uint8_t value) const
{
    if (!m_coreLoaded || !m_gameLoaded)
        return false;
    // CIA space, matching ArMemoryAccess::kCiaBase/kCiaEnd. Literals rather than that
    // header, so this file keeps no dependency on the console's memory facade.
    if (addr < 0xBFD000 || addr >= 0xBFF000)
        return false;

    // Same contract as WriteCustomRegister: a live write into the CIA's handler between runs
    // (write_memory). $BFD000-$BFDFFF selects CIA-B alone and $BFE000-$BFEFFF CIA-A alone; the
    // register is address bits 8-11.
    const uint32_t chip = (addr & 0x1000u) != 0 ? 1u : 0u;
    const uint32_t reg = (addr >> 8) & 0x0Fu;
    return static_cast<bool>(
        m_core.WriteMemory(PKC_SPACE_CIA, chip * 0x100u + reg, &value, 1, PKC_MEM_BUS));
}

bool AmigaEmulator::SetProtections(const std::vector<ProtectEntry>& entries) const
{
    if (!m_coreLoaded || !SupportsProtections())
        return false;
    // The core copies out of this buffer, so a temporary is fine; an empty block disarms the
    // table.
    static_assert(sizeof(ProtectEntry) == sizeof(PkcProtect));
    return static_cast<bool>(m_core.KnobSetBytes(PKC_KNOB_PROTECT, 0,
                                                 entries.empty() ? nullptr : entries.data(),
                                                 entries.size() * sizeof(ProtectEntry)));
}

int AmigaEmulator::GetProtectionCount() const
{
    if (!m_coreLoaded || !SupportsProtections())
        return -1;
    return static_cast<int>(m_core.KnobGet(PKC_KNOB_PROTECT).value_or(-1));
}

namespace {

// PKC_KNOB_FAULT_BUS / PKC_KNOB_FAULT_DISK's records (the fork's od-peekaboo/fault.cpp).
struct AdmBusFault
{
    uint32_t start, end, kinds, hits;
};
static_assert(sizeof(AdmBusFault) == 16, "AdmBusFault must match adm_fault_bus_t");
struct AdmDiskFault
{
    int32_t drive;
    uint32_t kind, rate;
    int32_t cylLo, cylHi, side;
    uint32_t hits;
};
static_assert(sizeof(AdmDiskFault) == 28, "AdmDiskFault must match adm_fault_disk_t");

} // namespace

void AmigaEmulator::ArmFaults()
{
    if (!HasFaultInjection())
        return;
    std::string ignored;
    if (!m_busFaults.empty())
        SetBusFaults(std::vector<core::BusFaultRule>(m_busFaults), ignored);
    if (!m_diskFaults.empty())
        SetDiskFaults(std::vector<core::DiskFaultRule>(m_diskFaults), m_faultSeed, ignored);
}

bool AmigaEmulator::SetBusFaults(const std::vector<core::BusFaultRule>& rules, std::string& error)
{
    if (!m_coreLoaded || !HasFaultInjection()) {
        error = core::CoreWords("the loaded core has no fault injection (PuAE 1.131.2 or later)");
        return false;
    }
    if (rules.size() > core::kMaxBusFaults) {
        error = fmt::format("at most {} bus fault ranges", core::kMaxBusFaults);
        return false;
    }
    std::vector<AdmBusFault> table;
    for (const auto& r : rules) {
        if (r.end <= r.start || !(r.access & core::kFaultAllAccess)) {
            error = "a bus fault range needs end past start and at least one access";
            return false;
        }
        table.push_back({r.start, r.end, r.access & core::kFaultAllAccess, 0});
    }
    m_busFaults = rules;
    for (auto& r : m_busFaults)
        r.hits = 0;
    const pkc::Status set =
        m_core.KnobSetBytes(PKC_KNOB_FAULT_BUS, 0, table.empty() ? nullptr : table.data(),
                            table.size() * sizeof(AdmBusFault));
    if (!set)
        error = set.error(); // the core's reason, which the MCP reply passes on
    return static_cast<bool>(set);
}

bool AmigaEmulator::SetDiskFaults(const std::vector<core::DiskFaultRule>& rules, uint64_t seed,
                                  std::string& error)
{
    if (!m_coreLoaded || !HasFaultInjection()) {
        error = core::CoreWords("the loaded core has no fault injection (PuAE 1.131.2 or later)");
        return false;
    }
    if (rules.size() > core::kMaxDiskFaults) {
        error = fmt::format("at most {} disk fault rules", core::kMaxDiskFaults);
        return false;
    }
    std::vector<AdmDiskFault> table;
    for (const auto& r : rules) {
        if (r.drive > 3 || r.side > 1 || r.ratePpm > core::kFaultRateMax ||
            (r.cylHi >= 0 && r.cylLo > r.cylHi)) {
            error = "a disk fault rule is out of range";
            return false;
        }
        table.push_back(
            {r.drive, static_cast<uint32_t>(r.kind), r.ratePpm, r.cylLo, r.cylHi, r.side, 0});
    }
    m_diskFaults = rules;
    for (auto& r : m_diskFaults)
        r.hits = 0;
    m_faultSeed = seed;
    // The block is the seed, then the rules (F10).
    std::vector<uint8_t> block(sizeof(uint64_t) + table.size() * sizeof(AdmDiskFault));
    std::memcpy(block.data(), &seed, sizeof(uint64_t));
    if (!table.empty())
        std::memcpy(block.data() + sizeof(uint64_t), table.data(),
                    table.size() * sizeof(AdmDiskFault));
    const pkc::Status set = m_core.KnobSetBytes(PKC_KNOB_FAULT_DISK, 0, block.data(), block.size());
    if (!set)
        error = set.error();
    return static_cast<bool>(set);
}

core::FaultStatus AmigaEmulator::GetFaultStatus() const
{
    core::FaultStatus s;
    s.bus = m_busFaults;
    s.disk = m_diskFaults;
    s.seed = m_faultSeed;
    s.supported = m_coreLoaded && HasFaultInjection();
    if (!s.supported)
        return s;
    // The hits are the core's, from the tables as it holds them (F10).
    std::vector<core::BusFaultRule> bus;
    std::vector<core::DiskFaultRule> disk;
    uint64_t seed = 0;
    ReadCoreFaultTables(bus, disk, seed);
    for (size_t i = 0; i < bus.size() && i < s.bus.size(); ++i)
        s.bus[i].hits = bus[i].hits;
    for (size_t i = 0; i < disk.size() && i < s.disk.size(); ++i)
        s.disk[i].hits = disk[i].hits;
    uint32_t last[4] = {};
    size_t got = 0;
    (void)m_core.SnapshotInto(PKC_SNAP_FAULT_LAST, 0, last, sizeof(last), got);
    s.last = {last[0], last[1], last[2], last[3]};
    return s;
}

bool AmigaEmulator::ReadCoreFaultTables(std::vector<core::BusFaultRule>& bus,
                                        std::vector<core::DiskFaultRule>& disk,
                                        uint64_t& seed) const
{
    bus.clear();
    disk.clear();
    seed = 0;
    if (!m_coreLoaded || !HasFaultInjection())
        return false;
    std::vector<uint8_t> block;
    if (!m_core.KnobGetBytes(PKC_KNOB_FAULT_BUS, 0, block))
        return false;
    for (size_t at = 0; at + sizeof(AdmBusFault) <= block.size(); at += sizeof(AdmBusFault)) {
        AdmBusFault r;
        std::memcpy(&r, block.data() + at, sizeof(r));
        bus.push_back({r.start, r.end, r.kinds, r.hits});
    }
    // The disk block: the seed, then the rules.
    if (!m_core.KnobGetBytes(PKC_KNOB_FAULT_DISK, 0, block) || block.size() < sizeof(uint64_t))
        return false;
    std::memcpy(&seed, block.data(), sizeof(uint64_t));
    for (size_t at = sizeof(uint64_t); at + sizeof(AdmDiskFault) <= block.size();
         at += sizeof(AdmDiskFault)) {
        AdmDiskFault r;
        std::memcpy(&r, block.data() + at, sizeof(r));
        disk.push_back({r.drive, static_cast<core::DiskFaultKind>(r.kind), r.rate, r.cylLo, r.cylHi,
                        r.side, r.hits});
    }
    return true;
}

bool AmigaEmulator::ClearProtections() const
{
    if (!m_coreLoaded || !SupportsProtections())
        return false;
    return static_cast<bool>(m_core.KnobSetBytes(PKC_KNOB_PROTECT, 0, nullptr, 0));
}

bool AmigaEmulator::ReadCIARegisterByte(bool chipB, int reg, uint8_t& out) const
{
    core::CIAState cia{};
    if (!GetCIARegisters(cia))
        return false;
    const core::CIAChip& c = chipB ? cia.b : cia.a;
    switch (reg) {
        case 0x0:
            out = c.pra;
            return true;
        case 0x1:
            out = c.prb;
            return true;
        case 0x2:
            out = c.dra;
            return true;
        case 0x3:
            out = c.drb;
            return true;
        case 0x4:
            out = c.talo;
            return true;
        case 0x5:
            out = c.tahi;
            return true;
        case 0x6:
            out = c.tblo;
            return true;
        case 0x7:
            out = c.tbhi;
            return true;
        case 0x8:
            out = c.todlo;
            return true;
        case 0x9:
            out = c.todmid;
            return true;
        case 0xA:
            out = c.todhi;
            return true;
        case 0xC:
            out = c.sdr;
            return true;
        case 0xD:
            out = c.icr;
            return true;
        case 0xE:
            out = c.cra;
            return true;
        case 0xF:
            out = c.crb;
            return true;
        default:
            return false; // 0xB is unused on the 8520
    }
}

bool AmigaEmulator::GetCIARegisters(core::CIAState& outCIA) const
{
    if (!m_coreLoaded || !m_gameLoaded)
        return false;

    const auto ciaA = m_core.Snapshot<PkcCiaState>(PKC_SNAP_CIA, 0);
    const auto ciaB = m_core.Snapshot<PkcCiaState>(PKC_SNAP_CIA, 1);
    if (!ciaA || !ciaB)
        return false;
    const struct
    {
        const PkcCiaState& a;
        const PkcCiaState& b;
    } raw{*ciaA, *ciaB};

    outCIA.a.pra = raw.a.pra;
    outCIA.a.prb = raw.a.prb;
    outCIA.a.dra = raw.a.dra;
    outCIA.a.drb = raw.a.drb;
    outCIA.a.talo = raw.a.talo;
    outCIA.a.tahi = raw.a.tahi;
    outCIA.a.tblo = raw.a.tblo;
    outCIA.a.tbhi = raw.a.tbhi;
    outCIA.a.todlo = raw.a.todlo;
    outCIA.a.todmid = raw.a.todmid;
    outCIA.a.todhi = raw.a.todhi;
    outCIA.a.sdr = raw.a.sdr;
    outCIA.a.icr = raw.a.icr;
    outCIA.a.imask = raw.a.imask;
    outCIA.a.cra = raw.a.cra;
    outCIA.a.crb = raw.a.crb;

    outCIA.b.pra = raw.b.pra;
    outCIA.b.prb = raw.b.prb;
    outCIA.b.dra = raw.b.dra;
    outCIA.b.drb = raw.b.drb;
    outCIA.b.talo = raw.b.talo;
    outCIA.b.tahi = raw.b.tahi;
    outCIA.b.tblo = raw.b.tblo;
    outCIA.b.tbhi = raw.b.tbhi;
    outCIA.b.todlo = raw.b.todlo;
    outCIA.b.todmid = raw.b.todmid;
    outCIA.b.todhi = raw.b.todhi;
    outCIA.b.sdr = raw.b.sdr;
    outCIA.b.icr = raw.b.icr;
    outCIA.b.imask = raw.b.imask;
    outCIA.b.cra = raw.b.cra;
    outCIA.b.crb = raw.b.crb;

    return true;
}

// --- Bartman debug resources ---------------------------------------------------------------
// The host-side DebugResource mirrors the core's adm_debug_resource_t byte-for-byte, so the
// core's getter writes straight into our array.
static_assert(sizeof(AmigaEmulator::DebugResource) == 56,
              "DebugResource must match adm_debug_resource_t layout");

int AmigaEmulator::GetDebugResources(DebugResource* out, int max) const
{
    if (!HasSnapshot(PKC_SNAP_DEBUG_RESOURCES) || !out || max <= 0)
        return 0;
    // A PkcSnapHeader, then as many entries as there is room for.
    std::vector<uint8_t> buf(sizeof(PkcSnapHeader) +
                             static_cast<size_t>(max) * sizeof(DebugResource));
    size_t got = 0;
    if (!m_core.SnapshotInto(PKC_SNAP_DEBUG_RESOURCES, 0, buf.data(), buf.size(), got))
        return 0;
    PkcSnapHeader head{};
    std::memcpy(&head, buf.data(), sizeof(head));
    if (head.record_size != sizeof(DebugResource))
        return 0;
    const int n = std::min(static_cast<int>(head.count), max);
    std::memcpy(out, buf.data() + sizeof(head), static_cast<size_t>(n) * sizeof(DebugResource));
    return n;
}

uint32_t AmigaEmulator::GetDebugResourceGeneration() const
{
    if (!HasSnapshot(PKC_SNAP_DEBUG_RESOURCES))
        return 0;
    PkcSnapHeader head{}; // the header alone: the generation, no entries
    size_t got = 0;
    if (!m_core.SnapshotInto(PKC_SNAP_DEBUG_RESOURCES, 0, &head, sizeof(head), got))
        return 0;
    return head.generation;
}

void AmigaEmulator::ClearDebugResources() const
{
    if (HasAction(PKC_ACTION_CLEAR_DEBUG_RESOURCES))
        (void)m_core.Action(PKC_ACTION_CLEAR_DEBUG_RESOURCES);
}

int AmigaEmulator::RefreshDebugDraw(core::bartdraw::Snapshot& s) const
{
    if (!m_coreLoaded || !HasStream(PKC_STREAM_DEBUG_DRAW))
        return -1;
    uint64_t cursor = 0; // a read of no records: the generation
    const auto probe = m_core.StreamRead(PKC_STREAM_DEBUG_DRAW, 0, cursor, nullptr, 0);
    if (!probe || probe->record_size != sizeof(core::bartdraw::RawCmd))
        return -1; // a core built with another entry layout
    if (probe->generation == s.generation)
        return 0;
    s.cmds.resize(core::bartdraw::kMaxCmds);
    cursor = 0;
    const auto read =
        m_core.StreamRead(PKC_STREAM_DEBUG_DRAW, 0, cursor, s.cmds.data(), s.cmds.size());
    if (read) {
        s.generation = read->generation;
        s.dropped = static_cast<uint32_t>(read->lost);
        s.calls = read->extra;
    }
    s.cmds.resize(read ? read->count : 0);
    return 1;
}

void AmigaEmulator::ClearDebugDraw() const
{
    if (m_coreLoaded)
        ClearStream(PKC_STREAM_DEBUG_DRAW);
}

// --- Reverse execution (patch 1530) ----------------------------------------------------------

bool AmigaEmulator::IsReverseSupported() const
{
    if (!m_coreLoaded || !m_gameLoaded || !HasReverse())
        return false;
    // The caps are read once, before a machine. The core counts on some CPUs only (the
    // cycle-exact 68000, 68010 and 68020) and refuses the position on the others; before its
    // machine is built it can't tell yet.
    const auto icount = m_core.RevGetIcount();
    return icount || icount.status() != PKC_E_UNSUPPORTED;
}

std::string AmigaEmulator::ReverseRefusal() const
{
    if (!m_coreLoaded || !m_gameLoaded || !HasReverse())
        return {};
    const auto icount = m_core.RevGetIcount();
    return !icount && icount.status() == PKC_E_UNSUPPORTED ? icount.error() : std::string{};
}

uint64_t AmigaEmulator::GetReversePosition() const
{
    if (!m_coreLoaded || !m_coreReverse)
        return 0;
    return m_core.RevGetIcount().value_or(0);
}

void AmigaEmulator::SetReversePosition(uint64_t pos) const
{
    if (m_coreLoaded && m_coreReverse)
        (void)m_core.RevSetIcount(pos);
}

bool AmigaEmulator::GetFrameStartPosition(uint64_t& pos) const
{
    if (!m_coreLoaded || !m_lastRestoreStateFromCapture)
        return false;
    const auto start = m_core.Snapshot<PkcFrameStart>(PKC_SNAP_FRAME_START);
    // The position belongs to one capture; it describes the state handed out only if that
    // state was the same capture.
    if (!start || start->seq == 0 || start->seq != m_image.lastFrameStartStateSeq)
        return false;
    pos = start->icount;
    return true;
}

void AmigaEmulator::ArmReverseStop(uint64_t pos) const
{
    if (!m_coreLoaded || !HasCondition(PKC_COND_ICOUNT))
        return;
    // One at a time: arming again moves it, and a hit not yet taken goes, as the core's did.
    RemoveStop(m_image.stopIcount);
    m_image.revStopHit = false;
    PkcStopCond cond = MakeStopCond(PKC_COND_ICOUNT, PKC_COND_ONE_SHOT);
    cond.count = pos;
    if (const auto id = m_core.StopAdd(cond))
        m_image.stopIcount = *id;
}

bool AmigaEmulator::TakeReverseStopHit() const
{
    if (!m_coreLoaded || !HasCondition(PKC_COND_ICOUNT))
        return false;
    const bool hit = m_image.revStopHit;
    m_image.revStopHit = false;
    RemoveStop(m_image.stopIcount); // not reached: disarmed now
    return hit;
}

bool AmigaEmulator::GetRecordedPc(uint64_t pos, uint32_t& pc) const
{
    return m_coreLoaded && m_coreReverse && m_core.RevRingPc(pos, pc);
}

bool AmigaEmulator::FindRecordedPc(uint64_t from, uint64_t lo, const std::vector<uint32_t>& pcs,
                                   uint64_t& found, uint64_t& covered) const
{
    covered = from;
    if (!m_coreLoaded || !m_coreReverse || pcs.empty())
        return false;
    uint64_t at = from;
    const bool hit = static_cast<bool>(m_core.RevRingFind(from, lo, pcs.data(), pcs.size(), at));
    if (hit)
        found = at;
    else
        covered = at;
    return hit;
}

void AmigaEmulator::SetReverseQuiet(bool quiet) const
{
    if (m_coreLoaded && HasKnob(PKC_KNOB_REV_QUIET))
        (void)m_core.KnobSet(PKC_KNOB_REV_QUIET, 0, quiet ? 1 : 0);
}

void AmigaEmulator::SetWriteWatch(uint32_t lo, uint32_t hi) const
{
    if (!m_coreLoaded || !HasKnob(PKC_KNOB_REV_WLOG))
        return;
    PkcAddrRange range{};
    range.size = sizeof(range);
    range.lo = lo;
    range.hi = hi;
    (void)m_core.KnobSetBlock(PKC_KNOB_REV_WLOG, 0, range);
}

std::vector<core::WriteRecord> AmigaEmulator::TakeWrites() const
{
    std::vector<core::WriteRecord> out;
    if (!m_coreLoaded || !HasStream(PKC_STREAM_REV_WRITES))
        return out;
    static_assert(sizeof(core::WriteRecord) == 24, "PKC_STREAM_REV_WRITES's record");
    constexpr size_t kMax = 4096; // the core keeps the newest 4096
    out.resize(kMax);
    uint64_t cursor = 0; // from the oldest it still holds
    const auto read = m_core.StreamRead(PKC_STREAM_REV_WRITES, 0, cursor, out.data(), kMax);
    out.resize(read ? read->count : 0);
    return out;
}

// --- Crass engine PROFILE block ------------------------------------------------------------
// A Crass-engine production built with `#define PROFILE` registers its ProfileBlock as a type-3
// Bartman resource. Reading it is a plain memory read of ~20 + 30 + 16*38 bytes; nothing is
// armed in the core and the emulated machine is not perturbed, which is the whole reason the
// engine publishes the numbers this way instead of being watched.
const core::CrassProfileStats& AmigaEmulator::GetCrassProfileStats() const
{
    if (m_crassProfileRun == m_totalRunCount)
        return m_crassProfile;
    m_crassProfileRun = m_totalRunCount;
    m_crassProfile = core::CrassProfileStats{};

    if (!m_coreLoaded || !m_gameLoaded || !HasSnapshot(PKC_SNAP_DEBUG_RESOURCES))
        return m_crassProfile;

    // Re-scan the registry only when it has actually changed. The generation also moves on the
    // clear a program load performs, so a stale address from the previous program is dropped
    // rather than followed into whatever now occupies that memory.
    const uint32_t gen = GetDebugResourceGeneration();
    if (!m_image.crassProfileResourceGenValid || gen != m_image.crassProfileResourceGen) {
        m_image.crassProfileResourceGen = gen;
        m_image.crassProfileResourceGenValid = true;
        m_crassProfileAddr = 0;
        std::vector<DebugResource> resources(kMaxDebugResources);
        const int count = GetDebugResources(resources.data(), kMaxDebugResources);
        for (int i = 0; i < count; ++i) {
            if (resources[i].type == static_cast<uint16_t>(DebugResourceType::Profile)) {
                m_crassProfileAddr = resources[i].address;
                break;
            }
        }
    }
    if (m_crassProfileAddr == 0)
        return m_crassProfile;

    // Same guest-memory path read_memory uses: an ArMemoryAccess over the host-mapped banks.
    // Only writable banks are offered as valid targets, which is exactly chip/slow/fast RAM -
    // Kickstart is the one read-only region, and a profiler block can never live in ROM.
    core::ArMemoryAccess mem;
    std::vector<core::ArMemoryAccess::Region> memRegions;
    std::vector<core::CrassProfileRam> ram;
    for (const auto& r : GetMemoryRegions()) {
        if (!r.hostPtr || !r.writable)
            continue;
        memRegions.push_back({r.hostPtr, r.amigaAddr, r.size, r.name, r.writable});
        ram.push_back({r.amigaAddr, r.size});
    }
    if (ram.empty())
        return m_crassProfile;
    mem.SetRegions(std::move(memRegions));

    auto read = [&mem](uint32_t addr, uint8_t* out, uint32_t len) {
        std::vector<bool> valid;
        mem.Read(addr, out, len, &valid);
        for (uint32_t i = 0; i < len; ++i) {
            if (i >= valid.size() || !valid[i])
                return false;
        }
        return true;
    };
    core::ReadCrassProfile(read, ram, m_crassProfileAddr, m_crassProfile);
    return m_crassProfile;
}

// --- Crass engine Exocet block ---------------------------------------------------------------
// A program may register its ExoBlock as a type-4 Bartman resource (core/ExocetBlock.h); a disk
// that ships registers nothing - no call that only means something under an emulator - and its
// block is found by its magic. As with the PROFILE block, reading it is plain memory reads:
// nothing in the core is armed.
const core::ExocetBlockState& AmigaEmulator::GetExocetBlock() const
{
    if (m_exocetBlockRun == m_totalRunCount)
        return m_exocetBlock;
    m_exocetBlockRun = m_totalRunCount;
    m_exocetBlock = core::ExocetBlockState{};

    if (!m_coreLoaded || !m_gameLoaded)
        return m_exocetBlock;

    // The registry moves on every clear a program load performs, so an address from the
    // previous program is dropped rather than followed into whatever holds that memory now.
    if (HasSnapshot(PKC_SNAP_DEBUG_RESOURCES)) {
        const uint32_t gen = GetDebugResourceGeneration();
        if (!m_image.exocetResourceGenValid || gen != m_image.exocetResourceGen) {
            m_image.exocetResourceGen = gen;
            m_image.exocetResourceGenValid = true;
            m_exocetBlockAddr = 0;
            std::vector<DebugResource> resources(kMaxDebugResources);
            const int count = GetDebugResources(resources.data(), kMaxDebugResources);
            for (int i = 0; i < count; ++i) {
                if (resources[i].type == static_cast<uint16_t>(DebugResourceType::Exocet)) {
                    m_exocetBlockAddr = resources[i].address;
                    break;
                }
            }
        }
    }

    // The PROFILE reader's memory path: RAM banks only, so ROM can never pass for a block.
    core::ArMemoryAccess mem;
    std::vector<core::ArMemoryAccess::Region> memRegions;
    std::vector<core::ExocetRam> ram;
    std::vector<MemoryRegion> banks;
    for (const auto& r : GetMemoryRegions()) {
        if (!r.hostPtr || !r.writable)
            continue;
        memRegions.push_back({r.hostPtr, r.amigaAddr, r.size, r.name, r.writable});
        ram.push_back({r.amigaAddr, r.size});
        banks.push_back(r);
    }
    if (ram.empty())
        return m_exocetBlock;
    mem.SetRegions(std::move(memRegions));

    auto read = [&mem](uint32_t addr, uint8_t* out, uint32_t len) {
        std::vector<bool> valid;
        mem.Read(addr, out, len, &valid);
        for (uint32_t i = 0; i < len; ++i) {
            if (i >= valid.size() || !valid[i])
                return false;
        }
        return true;
    };
    if (m_exocetBlockAddr != 0) {
        core::ReadExocetBlock(read, ram, m_exocetBlockAddr, m_exocetBlock);
        return m_exocetBlock;
    }

    // Unregistered: the address last found, while it still reads as a block over a real
    // exocet.bin; else a scan of RAM for one (core::FindExocetBlock), at most every 50 frames
    // while there is none.
    if (m_exocetScanAddr != 0) {
        core::ExocetBlockState s;
        if (core::ReadExocetBlock(read, ram, m_exocetScanAddr, s) && s.arena.valid) {
            m_exocetBlock = std::move(s);
            return m_exocetBlock;
        }
        m_exocetScanAddr = 0;
    }
    if (m_exocetScanRunValid && m_totalRunCount - m_exocetScanRun < 50)
        return m_exocetBlock;
    m_exocetScanRun = m_totalRunCount;
    m_exocetScanRunValid = true;
    std::vector<core::ExocetHostBank> hosts;
    for (const auto& r : banks)
        hosts.push_back({r.amigaAddr, r.size, r.hostPtr});
    m_exocetScanAddr = core::FindExocetBlock(read, ram, hosts, m_exocetBlock);
    return m_exocetBlock;
}

// The disk's memory map (core/CrassMemMap.h): the table the block points at, and exec's own
// account of memory - its MemHeaders and their free chunks - which the table is laid over.
const core::ExocetMemoryState& AmigaEmulator::GetExocetMemory() const
{
    if (m_exocetMemoryRun == m_totalRunCount)
        return m_exocetMemory;
    m_exocetMemoryRun = m_totalRunCount;
    m_exocetMemory = core::ExocetMemoryState{};

    const core::ExocetBlockState& block = GetExocetBlock();
    if (!block.present || block.memmapAddress == 0)
        return m_exocetMemory;

    const auto regions = GetMemoryRegions();
    std::vector<core::ExocetRam> ram;
    for (const auto& r : regions)
        if (r.hostPtr && r.writable)
            ram.push_back({r.amigaAddr, r.size});
    const auto find = [&regions](uint32_t addr) -> const uint8_t* {
        for (const auto& r : regions)
            if (r.hostPtr && addr >= r.amigaAddr && addr - r.amigaAddr < r.size)
                return r.hostPtr + (addr - r.amigaAddr);
        return nullptr;
    };
    const auto read = [&find](uint32_t addr, uint8_t* out, uint32_t len) {
        for (uint32_t i = 0; i < len; ++i) {
            const uint8_t* p = find(addr + i);
            if (!p)
                return false;
            out[i] = *p;
        }
        return true;
    };

    // A table caught mid-change is shown as it stood, marked: the machine may be stopped there
    core::CrassMemMapTable table;
    core::ReadCrassMemMap(read, ram, block.memmapAddress, table);
    if (!table.present)
        return m_exocetMemory;

    core::exec::Readers r;
    r.readByte = [&find](uint32_t addr, bool& ok) -> uint8_t {
        const uint8_t* p = find(addr);
        ok = p != nullptr;
        return ok ? *p : uint8_t{0};
    };
    r.readLong = [&find](uint32_t addr, bool& ok) -> uint32_t {
        uint32_t v = 0;
        ok = true;
        for (uint32_t i = 0; i < 4; ++i) {
            const uint8_t* p = find(addr + i);
            if (!p) {
                ok = false;
                return 0;
            }
            v = (v << 8) | *p;
        }
        return v;
    };
    r.isMapped = [&find](uint32_t addr) { return find(addr) != nullptr; };

    std::vector<core::CrassMemHeader> headers;
    if (const auto execBase = core::exec::ExecBase(r)) {
        for (const auto& mh : core::exec::ListMemHeaders(r, *execBase)) {
            core::CrassMemHeader h;
            h.name = mh.name;
            h.attributes = mh.attributes;
            h.lower = mh.lower;
            h.upper = mh.upper;
            h.free = mh.free;
            for (const auto& c : core::exec::ListFreeChunks(r, mh))
                h.chunks.push_back({c.addr, c.bytes});
            headers.push_back(std::move(h));
        }
    }
    m_exocetMemory.present = true;
    m_exocetMemory.owners = block.owners;
    m_exocetMemory.table = std::move(table);
    m_exocetMemory.regions = core::LayOutCrassMemory(headers, m_exocetMemory.table);
    return m_exocetMemory;
}

void AmigaEmulator::SetBartmanDebugSupport(bool enabled)
{
    if (m_bartmanDebugEnabled != enabled)
        ResetDemoPerformance();
    m_bartmanDebugEnabled = enabled;
    if (HasKnob(PKC_KNOB_FORCE_BOOT_ROM))
        (void)m_core.KnobSet(PKC_KNOB_FORCE_BOOT_ROM, 0, enabled ? 1 : 0);
}

bool AmigaEmulator::GetDebugGateInfo(DebugGateInfo& out) const
{
    // The export reads the gate's opcode out of Amiga memory, which only exists once a machine has
    // been built: a core that is loaded but never ran (Preferences or the setup wizard load one to
    // identify ROMs) crashed in memory_get_word with the Bartman window open.
    if (!HasSnapshot(PKC_SNAP_DEBUG_GATE) || !m_coreLoaded || !m_gameLoaded)
        return false;
    const auto gate = m_core.Snapshot<PkcDebugGate>(PKC_SNAP_DEBUG_GATE);
    if (!gate)
        return false;
    out.gateAddr = gate->gate_addr;
    out.opcode = gate->opcode;
    out.bootRomType = gate->boot_rom_type;
    out.force = gate->force;
    return true;
}

std::vector<std::string> AmigaEmulator::GetMissingBartmanSymbols() const
{
    std::vector<std::string> missing;
    if (!HasSnapshot(PKC_SNAP_DEBUG_RESOURCES)) {
        missing.emplace_back("adm_get_debug_resources");
        missing.emplace_back("adm_get_debug_resource_generation");
    }
    if (!HasAction(PKC_ACTION_CLEAR_DEBUG_RESOURCES))
        missing.emplace_back("adm_clear_debug_resources");
    if (!HasKnob(PKC_KNOB_FORCE_BOOT_ROM))
        missing.emplace_back("adm_set_force_boot_rom");
    if (!HasSnapshot(PKC_SNAP_DEBUG_GATE))
        missing.emplace_back("adm_get_debug_gate_info");
    return missing;
}

void AmigaEmulator::SetSystemDirectory(const std::string& path)
{
    // The core takes the folders at create(), so a change reaches it at the next load.
    m_systemDir = path;

    // PuAE keys content-specific configuration and redirected floppy writes by the
    // content basename. ADM intentionally uses stable temp names such as
    // adm_emulator_0_df0.adf, so using the shared system directory as the save
    // directory causes a previous process's *_save.adf.gz to be applied to an
    // unrelated disk on the next launch. Keep PuAE's save/cache files in a unique
    // directory for this emulator instance instead. The directory remains stable
    // across power cycles and is removed by the destructor.
    if (m_ownsSaveDir && !m_saveDir.empty())
        return;

    std::error_code ec;
    const auto tempDirectory = std::filesystem::temp_directory_path(ec);
    if (!ec) {
        const auto nonce = std::chrono::system_clock::now().time_since_epoch().count();
        for (int attempt = 0; attempt < 4; ++attempt) {
            const auto candidate =
                tempDirectory / ("peekaboo_session_" + std::to_string(nonce) + "_" +
                                 std::to_string(m_instanceId) + "_" + std::to_string(attempt));
            ec.clear();
            if (std::filesystem::create_directory(candidate, ec)) {
                m_saveDir = candidate.string();
                m_ownsSaveDir = true;
                return;
            }
            if (ec)
                break;
        }
    }

    // Falling back keeps the emulator usable on systems whose temp directory is
    // unavailable, although the core's write redirects will once again be persistent.
    m_saveDir = path;
    core::Logger::Warn("Emulator: could not create an isolated save directory; using '{}'", path);
}

void AmigaEmulator::SetModel(AmigaModel model)
{
    m_currentModel = model;
    m_variablesUpdated = true;
}

bool AmigaEmulator::SelectModelPreset(AmigaModel model)
{
    struct PresetVariables
    {
        const char* kickstart;
        const char* chipMemory;
        const char* slowMemory;
        const char* fastMemory;
        // uaegfx board VRAM in MB, "0" for no graphics card. Written for every preset, not just
        // the one that wants a board: the option is sticky like any other, so a model switch has
        // to be able to take the board away again.
        const char* rtgMemory = "0";
    };

    // These values use PuAE's current core-option encoding. Keeping them explicit makes the menu
    // descriptions authoritative even where PuAE's own defaults differ (notably A600/A2000 ROMs).
    PresetVariables preset{};
    switch (model) {
        case AmigaModel::A500OG:
            preset = {"kick34005.A500", "1", "0", "0"};
            break;
        case AmigaModel::A500:
            preset = {"kick34005.A500", "1", "2", "0"};
            break;
        case AmigaModel::A500Plus:
            preset = {"kick37175.A500", "2", "0", "0"};
            break;
        case AmigaModel::A600:
            preset = {"kick37350.A600", "4", "0", "8"};
            break;
        case AmigaModel::A1200OG:
            preset = {"kick40068.A1200", "4", "0", "0"};
            break;
        case AmigaModel::A1200:
            preset = {"kick40068.A1200", "4", "0", "8"};
            break;
        case AmigaModel::A2000OG:
            preset = {"kick34005.A500", "1", "2", "0"};
            break;
        case AmigaModel::A2000:
            preset = {"kick37175.A500", "2", "0", "0"};
            break;
        case AmigaModel::A4030:
        case AmigaModel::A4040:
            preset = {"kick40068.A4000", "4", "0", "8"};
            break;
        // The A4000 is the natural home for RTG: an 030/040 with a 32-bit address space, which
        // is what a Zorro III board needs. 8 MB is well beyond any real card of the era (a
        // Picasso IV had 4) and leaves Picasso96 plenty for offscreen bitmaps.
        case AmigaModel::A4040RTG:
            preset = {"kick40068.A4000", "4", "0", "8", "8"};
            break;
        case AmigaModel::CDTV:
            preset = {"kick34005.A500", "2", "0", "0"};
            break;
        // The core resolves kick40060.CD32 under its Amiga Forever and TOSEC names too, and adds
        // the extended ROM and the NVRAM file itself (retro_config_kickstart).
        case AmigaModel::CD32:
            preset = {"kick40060.CD32", "4", "0", "0"};
            break;
        case AmigaModel::CD32FR:
            preset = {"kick40060.CD32", "4", "0", "8"};
            break;
    }

    m_currentModel = model;

    // A legacy saved puae_model value would otherwise take priority in the core's answers.
    m_userVariables.erase("puae_model");
    m_userVariables.erase("puae_chip_memory");
    m_userVariables.erase("puae_slow_memory");
    m_userVariables.erase("puae_fast_memory");

    m_userVariables["puae_cpu_model"] = "auto";
    m_userVariables["puae_fpu_model"] = "auto";
    // The chipset revisions sit below the model: a new machine starts from its own chips.
    for (const auto& setting : core::kMachineSettingKeys)
        m_userVariables[setting.key] = "auto";
    m_userVariables["puae_kickstart"] = preset.kickstart;
    m_userVariables["puae_chipmem_size"] = preset.chipMemory;
    m_userVariables["puae_bogomem_size"] = preset.slowMemory;
    m_userVariables["puae_fastmem_size"] = preset.fastMemory;
    // "auto", not "0". The core answers ANY non-auto z3mem_size with cpu_24bit_addressing=false
    // (libretro-core.c, GET_VAR("z3mem_size")) - so asking for no Z3 RAM also took the address
    // space to 32 bits on every model. A 68EC020 has 24 address lines, so an A1200 or CD32 ran
    // software that leaves garbage in an address's top byte when the hardware would not.
    // "auto" gives the same 0 MB of Z3 RAM from preset_opt and leaves the addressing to the
    // model preset, which already has it right: 24-bit everywhere, 32-bit on the A4000s.
    m_userVariables["puae_z3mem_size"] = "auto";
    // Zorro III always: a Zorro II board caps at 8 MB and has to share the $200000-$A00000
    // window with Fast RAM, which every preset that has a board also fills. Presets without a
    // board still write the type, so it cannot be left over from a previous machine.
    m_userVariables["puae_gfxcard_size"] = preset.rtgMemory;
    m_userVariables["puae_gfxcard_type"] = "ZorroIII";
    m_variablesUpdated = true;

    // PuAE snapshots core options during retro_init(). An unload/load_game cycle inside the same
    // initialised core therefore rebuilds the old machine once before noticing these new values.
    // Reinitialising here makes a live menu selection equivalent to Stop followed by Power On.
    return !m_coreLoaded || ReinitCore();
}

void AmigaEmulator::SetDriveEnabled(int drive, bool enabled)
{
    if (drive >= 0 && drive <= 3)
        m_driveEnabled[drive] = enabled;
}

std::string AmigaEmulator::NativeMachineText(const char* contentPath) const
{
    const auto& info = GetAmigaModelInfo(m_currentModel);
    pkc::NativeMachine machine;
    machine.modelId = info.id;
    // A model without a row in the native table boots as WinUAE's default machine (a 68000 A500)
    // whatever its Kickstart needs: CD32FR did, until 21 Dec 2026.
    if (pkc::NativeKickstartName(info.id).empty())
        core::Logger::Error("Emulator: the native core has no machine for model {}; WinUAE's "
                            "default A500 is built instead",
                            info.id);
    // The preset's ROM (or the user's), in the ROM folder; none found, the core's own.
    std::string rom = ResolveCoreVariable("puae_kickstart");
    if (rom.empty() || rom == "auto")
        rom = std::string(pkc::NativeKickstartName(info.id));
    if (!rom.empty()) {
        std::filesystem::path path = std::filesystem::u8path(rom);
        if (path.is_relative())
            path = std::filesystem::u8path(m_systemDir) / path;
        std::error_code ec;
        if (std::filesystem::is_regular_file(path, ec))
            machine.kickstartPath = path.string();
        else
            core::Logger::Warn("Emulator: no Kickstart at {}; the core boots its own ROM",
                               path.string());
    }
    // A CD32's or CDTV's extended ROM, under any of the names PuAE found it by, unless the
    // Kickstart is the 1 MB CD32 dump that holds both; and its NVRAM in the save folder.
    // Every CD machine (CD32, CD32FR, CDTV) by MachineRoms' list, not by name here.
    const bool cdtv = info.id == std::string_view("CDTV");
    if (core::MachineRoms::IsCdMachine(info.id) && !machine.kickstartPath.empty()) {
        std::error_code ec;
        const auto size = std::filesystem::file_size(machine.kickstartPath, ec);
        if (cdtv || (!ec && size <= 512u * 1024u + 11u)) {
            for (const auto& requirement : core::MachineRoms::ExtraRequirements(info.id)) {
                if (requirement.role != "extended ROM")
                    continue;
                for (const auto& name : requirement.names) {
                    const auto candidate =
                        std::filesystem::u8path(m_systemDir) / std::filesystem::u8path(name);
                    if (std::filesystem::is_regular_file(candidate, ec)) {
                        machine.extendedRomPath = candidate.string();
                        break;
                    }
                }
            }
            if (machine.extendedRomPath.empty())
                core::Logger::Warn("Emulator: no {} extended ROM in {}", info.id, m_systemDir);
        }
    }
    // The MMU (core-api.md F52 (c)): only an explicit "full" or "ec". PuAE's "auto" (the CPU's
    // own MMU) stays none on the fork, so the A4030 and A4040 keep the loops it is checked on.
    if (const std::string mmu = ResolveCoreVariable("puae_mmu_model"); mmu == "full" || mmu == "ec")
        machine.mmuModel = mmu;
    // The chipset revisions (PuAE's 1190): any value but auto, by the option's own name, which is
    // WinUAE's.
    const auto revision = [&](const char* key, std::string& out) {
        if (const std::string value = ResolveCoreVariable(key); !value.empty() && value != "auto")
            out = value;
    };
    revision("puae_chipset", machine.chipset);
    revision("puae_chipset_compatible", machine.chipsetCompatible);
    revision("puae_agnus_model", machine.agnusModel);
    revision("puae_agnus_size", machine.agnusSize);
    revision("puae_denise_model", machine.deniseModel);
    // The CPU's emulation (PuAE's rows for normal, compatible and memory; "exact", the default,
    // keeps the model row's).
    if (const std::string cpu = ResolveCoreVariable("puae_cpu_compatibility");
        cpu == "normal" || cpu == "compatible" || cpu == "memory")
        machine.cpuCompatibility = cpu;
    // The network (PuAE's 1230/1240), where the core has it.
    machine.bsdsocket = (m_coreFeatures & PKC_FEATURE_BSDSOCKET) != 0 &&
                        ResolveCoreVariable("puae_bsdsocket") == "enabled";
    if ((m_coreFeatures & PKC_FEATURE_A2065) != 0) {
        if (const std::string card = ResolveCoreVariable("puae_a2065");
            card == "slirp" || card == "slirp_inbound")
            machine.a2065 = card;
        machine.sana2 = ResolveCoreVariable("puae_sana2") == "enabled";
    }
    // Zorro III Fast RAM, as PuAE writes it: any value but auto (0 too) with the CPU off 24-bit
    // addressing.
    if (const std::string z3 = ResolveCoreVariable("puae_z3mem_size"); !z3.empty() && z3 != "auto")
        machine.z3Memory = z3;
    // The RTG board (PuAE's 1730): uaegfx or an emulated card, by the names WinUAE's own rows
    // take; 0 MB is none. The A4040RTG preset sets 8 MB of uaegfx on Zorro III.
    const std::string rtgSize = ResolveCoreVariable("puae_gfxcard_size");
    if (!rtgSize.empty() && rtgSize != "auto" && rtgSize != "0") {
        machine.rtgSize = rtgSize;
        machine.rtgType = ResolveCoreVariable("puae_gfxcard_type");
    }
    // The extended ROM the user chose (Preferences, System > Extended ROM; PuAE's 1290), on any
    // model, in place of the model's own: a path as it is, a name in the ROM folder. "auto"
    // leaves the model's.
    const std::string extendedRom = ResolveCoreVariable("puae_kickstart_ext");
    if (!extendedRom.empty() && extendedRom != "auto") {
        std::filesystem::path path = std::filesystem::u8path(extendedRom);
        if (path.is_relative())
            path = std::filesystem::u8path(m_systemDir) / path;
        std::error_code ec;
        if (std::filesystem::is_regular_file(path, ec))
            machine.extendedRomPath = path.string();
        else
            core::Logger::Warn("Emulator: no extended ROM at {}", path.string());
    }
    const auto memory = [this](const char* key) {
        const std::string value = ResolveCoreVariable(key);
        return value == "auto" ? std::string{} : value;
    };
    // The freezer cartridge, as PuAE's own lines for it (patch 1600): the built-in Action
    // Replay 5 is its ROM image given as a file; a missing image is no cartridge
    // (FreezeCartridge says why).
    const std::string cartridge = ResolveCoreVariable("puae_cartridge");
    if (cartridge == "hrtmon") {
        machine.cartridge = "hrtmon";
    } else if (cartridge == "ar5") {
        machine.cartridge = BuiltinCartridgeRomPath();
    } else if (cartridge == "file") {
        const std::string file = ResolveCoreVariable("puae_cartridge_file");
        if (!file.empty() && file != "none")
            machine.cartridge = file;
    }
    machine.chipMemory = memory("puae_chipmem_size");
    machine.slowMemory = memory("puae_bogomem_size");
    machine.fastMemory = memory("puae_fastmem_size");
    machine.picture = NativePictureFromOptions();
    // What a power-on reads (F75): the CPU and FPU over the preset's, PAL or NTSC, the sound
    // card (where the core has them), the flicker fixer and the CD drive's speed. Then what a
    // running machine takes, which PushCoreOptionsIfChanged sends again on a change.
    machine.cpuModel = ResolveCoreVariable("puae_cpu_model");
    machine.fpuModel = ResolveCoreVariable("puae_fpu_model");
    machine.videoStandard = ResolveCoreVariable("puae_video_standard");
    if ((m_coreFeatures & PKC_FEATURE_SOUND_BOARD) != 0)
        machine.soundBoard = ResolveCoreVariable("puae_sound_board");
    machine.flickerFixer = ResolveCoreVariable("puae_gfx_flickerfixer") == "enabled";
    machine.cdSpeed = ResolveCoreVariable("puae_cd_speed");
    machine.live = NativeLiveFromOptions().live;
    for (int i = 0; i < 4; i++)
        machine.floppyTypes[static_cast<size_t>(i)] =
            m_driveEnabled[i] ? GetEffectiveFloppyDriveType(i) : -1;
    if (contentPath && pkc::IsFloppyImagePath(contentPath)) {
        machine.df0 = contentPath;
    } else if (contentPath && pkc::IsUaeConfigPath(contentPath)) {
        // The .uae HostMountService wrote (hard drives, host directories, a CD image) or the
        // user's own: its hardware lines, before the machine's, which win (Q6).
        std::ifstream in(std::filesystem::u8path(contentPath), std::ios::binary);
        if (in) {
            std::string line;
            while (std::getline(in, line)) {
                if (!line.empty() && line.back() == '\r')
                    line.pop_back();
                machine.uaeText += line + "\n";
            }
        } else {
            core::Logger::Warn("Emulator: can't read {} for the native core", contentPath);
        }
    } else if (contentPath) {
        core::Logger::Warn("Emulator: a native core boots floppies and .uae files only so far, "
                           "not {}",
                           contentPath);
    }
    // A CD32's or CDTV's NVRAM, its saved games and settings, kept between sessions in the
    // profile's nvram folder (F75): one file for every disc with Shared NVRAM on, else one per
    // disc, named for the disc the launch .uae puts in the drive (none: the shared file).
    if (core::MachineRoms::IsCdMachine(info.id)) {
        std::error_code ec;
        auto dir = std::filesystem::absolute(core::ProfilePath("nvram"), ec);
        if (ec)
            dir = core::ProfilePath("nvram");
        std::filesystem::create_directories(dir, ec);
        const bool shared = ResolveCoreVariable("puae_shared_nvram") == "enabled";
        machine.flashPath =
            NvramPath(dir, cdtv, shared ? std::string{} : CdImageName(machine.uaeText)).string();
    }
    std::string unmapped;
    std::string text = pkc::NativeMachineLines(machine, &unmapped);
    if (!unmapped.empty())
        core::Logger::Warn("Emulator: no .uae row for {}; the core's defaults stand", unmapped);
    return text;
}

std::string AmigaEmulator::CdImageName(const std::string& uaeText)
{
    // The last cdimage0= row wins, as in WinUAE: a path, quoted or not, then its options.
    std::string path;
    std::istringstream in(uaeText);
    for (std::string line; std::getline(in, line);) {
        if (line.rfind("cdimage0=", 0) != 0)
            continue;
        std::string value = line.substr(9);
        if (!value.empty() && value.front() == '"') {
            const size_t end = value.find('"', 1);
            value = value.substr(1, end == std::string::npos ? std::string::npos : end - 1);
        } else if (const size_t comma = value.find(','); comma != std::string::npos) {
            value.resize(comma);
        }
        path = value;
    }
    // A .uae written on Windows names its disc with backslashes, which only Windows' own
    // std::filesystem takes as separators. Only a drive or UNC path: elsewhere a backslash is
    // a character a file name can have.
    const bool windowsPath = (path.size() > 2 && path[1] == ':' && path[2] == '\\') ||
                             path.rfind("\\\\", 0) == 0;
    if (windowsPath)
        std::replace(path.begin(), path.end(), '\\', '/');
    if (path.empty())
        return {};
    const auto stem = std::filesystem::u8path(path).stem().u8string();
    std::string name(stem.begin(), stem.end());
    for (char& c : name)
        if (std::string_view("<>:\"/\\|?*").find(c) != std::string_view::npos ||
            static_cast<unsigned char>(c) < 0x20)
            c = '_';
    return name;
}

bool AmigaEmulator::ConfigureMachine(const char* contentPath)
{
    // The machine as .uae lines (NativeMachine.h), from the options as the host has them now,
    // the drives, and what to boot. The core never sees the puae_* keys themselves (F21).
    m_nativePictureSent = pkc::NativePictureKeys(NativePictureFromOptions());
    m_nativeLiveSent = pkc::NativeLiveLines(NativeLiveFromOptions());
    m_allFloppiesProtectedSent = AllFloppiesWriteProtected();
    m_cartridgeAtStart = ResolveCoreVariable("puae_cartridge"); // the machine's at power-on
    if (m_cartridgeAtStart == "ar5" && BuiltinCartridgeRomPath().empty())
        core::Logger::Warn("Freezer cartridge: the built-in Action Replay 5 ROM "
                           "(assets/cartridges/action-replay-5.rom) is missing; "
                           "starting with no cartridge");
    std::string text = NativeMachineText(contentPath);
    for (int i = 0; i < 4; i++) {
        const std::string drive = "peekaboo.drive." + std::to_string(i);
        text += drive + ".enabled=" + (m_driveEnabled[i] ? "1" : "0") + "\n";
        text += drive + ".type=" + std::to_string(GetEffectiveFloppyDriveType(i)) + "\n";
    }
    const pkc::Status status = m_core.Configure(text);
    m_startError.clear();
    if (!status) {
        const std::string& refusal = status.error();
        if (refusal.find("a machine already exists") != std::string::npos ||
            refusal.find("a machine has run") != std::string::npos) {
            // The core builds one machine per loaded image: this one is the image an earlier
            // machine ran in, which closing the library did not unload.
            const pkc::CoreImageCounts images = pkc::GetCoreImageCounts();
            core::Logger::Error("Emulator: configure: the core library was not reloaded: {} is "
                                "still the image an earlier machine ran in, and the core builds "
                                "one machine per image (core images this run: {} opened, {} "
                                "left loaded). The core said: {}",
                                m_corePath, images.opened, images.stillLoaded, refusal);
        } else {
            core::Logger::Warn("Emulator: configure: {}", refusal);
        }
        m_startError = "the core refused the machine: " + refusal;
    }
    if (status && m_nativePcmcia.kind != 0 && HasMediaSlot(PKC_MEDIA_PCMCIA))
        (void)m_core.MediaInsert(PKC_MEDIA_PCMCIA, m_nativePcmcia.path.c_str(),
                                 m_nativePcmcia.readOnly ? uint32_t{PKC_MEDIA_WRITE_PROTECT} : 0u,
                                 m_nativePcmcia.kind);
    return status.has_value();
}

void AmigaEmulator::ApplyCoreAvInfo()
{
    const auto av = m_core.GetAvInfo();
    if (!av)
        return;
    m_maxWidth = av->max_width;
    m_maxHeight = av->max_height;
    if (av->aspect > 0.0f)
        m_aspectRatio = m_fullFrameAspect = av->aspect;
    m_geometryPictureW = m_geometryPictureH = 0; // a new machine: no picture announced yet
    UpdatePictureAspect();                       // the pixel aspect option's
    if (av->fps > 0.0)
        m_targetFps = av->fps;
    m_refreshHz = m_refreshHzLogged = m_targetFps; // a new machine: no frame has run yet
    m_frameCckSeen = 0;
    if (av->sample_rate > 0.0)
        m_coreSampleRate = av->sample_rate;
}

bool AmigaEmulator::IsHdFloppyImage(const std::vector<uint8_t>& data, const std::string& fileExt)
{
    return fileExt == "adf" && data.size() >= 80u * 2u * 22u * 512u;
}

void AmigaEmulator::SetFloppyDriveType(int drive, int type)
{
    if (drive < 0 || drive > 3 || type < kFloppyTypeAuto || type > kFloppyType525)
        return;
    m_floppyType[drive] = type;
    ApplyFloppyDriveType(drive);
}

int AmigaEmulator::GetFloppyDriveType(int drive) const
{
    return drive >= 0 && drive <= 3 ? m_floppyType[drive] : kFloppyTypeAuto;
}

int AmigaEmulator::GetEffectiveFloppyDriveType(int drive) const
{
    if (drive < 0 || drive > 3)
        return kFloppyTypeDD;
    if (m_floppyType[drive] != kFloppyTypeAuto)
        return m_floppyType[drive];
    return m_floppyHdDisk[drive] ? kFloppyTypeHD : kFloppyTypeDD;
}

int AmigaEmulator::GetMachineFloppyDriveType(int drive) const
{
    if (!m_coreDriveTypes || !m_gameLoaded || drive < 0 || drive > 3)
        return -1;
    const auto state = m_core.Snapshot<PkcDriveState>(PKC_SNAP_DRIVE, static_cast<uint32_t>(drive));
    return state && state->present ? static_cast<int>(state->type) : -1;
}

void AmigaEmulator::ApplyFloppyDriveType(int drive) const
{
    if (m_coreDriveTypes && m_gameLoaded && drive >= 0 && drive <= 3)
        (void)m_core.ApplyConfig("peekaboo.drive." + std::to_string(drive) + ".type=" +
                                 std::to_string(GetEffectiveFloppyDriveType(drive)) + "\n");
}

float AmigaEmulator::VolumeGain() const
{
    const float v = static_cast<float>(m_volume.load(std::memory_order_relaxed)) / 100.0f;
    return v * v;
}

void AmigaEmulator::SetVolume(int percent)
{
    m_volume.store(std::clamp(percent, 0, 100), std::memory_order_relaxed);
    // the pull device: miniaudio scales after the callback; the push device: PushAudio does
    if (m_audioDevice)
        ma_device_set_master_volume(m_audioDevice, VolumeGain());
}

void AmigaEmulator::SetFloppySound(bool enabled)
{
    SetFloppySoundVolume(enabled ? m_floppySoundVolume : 0);
}

void AmigaEmulator::SetFloppySoundVolume(int percent)
{
    percent = std::clamp(percent, 0, 100);
    // Silence is a toggle state, not a preference: only an audible level is worth remembering, so
    // the toolbar checkbox has a volume to come back to.
    if (percent > 0)
        m_floppySoundVolume = percent;

    // A user variable: PreferencesView pushes its whole page into the user map, which the
    // machine's options are read from.
    m_userVariables["puae_floppy_sound"] = std::to_string(100 - percent);
    m_variablesUpdated = true; // PushCoreOptionsIfChanged sends it to a running machine
}

int AmigaEmulator::GetFloppySoundVolume() const
{
    // The value the core is actually given, by the same precedence GET_VARIABLE applies.
    const std::string attenuation = ResolveCoreVariable("puae_floppy_sound");
    if (attenuation.empty())
        return m_floppySoundVolume;
    return std::clamp(100 - std::atoi(attenuation.c_str()), 0, 100);
}

void AmigaEmulator::SetVideoResolution(VideoResolution resolution)
{
    m_videoResolution = resolution;

    const char* value = "lores";
    if (resolution == VideoResolution::Hires)
        value = "hires";
    else if (resolution == VideoResolution::SuperHires)
        value = "superhires";

    // User variables, not core ones, for the reason spelled out in SetFloppySoundVolume: the
    // Preferences dialog pushes its whole page into the user map, so a core-side write here was
    // outvoted by the next Apply and the Display window's resolution combo silently stopped
    // working.
    m_userVariables["puae_video_resolution"] = value;
    // Vertical doubling pairs with any horizontal resolution above lores, so square-ish pixels
    // and progressive interlace handling come along with it.
    m_userVariables["puae_video_vresolution"] =
        (resolution == VideoResolution::Lores) ? "single" : "double";
    m_variablesUpdated = true;
}

AmigaEmulator::VideoResolution AmigaEmulator::GetVideoResolution() const
{
    // Resolved rather than remembered, so a resolution chosen in Emulator Preferences is what the
    // Display window's combo reports.
    const std::string value = ResolveCoreVariable("puae_video_resolution");
    if (value == "lores")
        return VideoResolution::Lores;
    if (value == "hires")
        return VideoResolution::Hires;
    if (value == "superhires")
        return VideoResolution::SuperHires;
    // "auto" and the auto- variants leave the choice to the core; report the last explicit pick.
    return m_videoResolution;
}

std::string AmigaEmulator::ResolveCoreVariable(const std::string& key) const
{
    // 0. This session's override (MCP set_core_option) beats even the user's setting.
    if (auto it = m_sessionVariables.find(key); it != m_sessionVariables.end())
        return it->second;

    // 1. A user override beats everything else.
    if (auto it = m_userVariables.find(key); it != m_userVariables.end())
        return it->second;

    // 2b. The analog stick mouse, from the input configuration.
    if (std::string v = core::AnalogMouseCoreValue(m_inputConfig.analogMouse, key); !v.empty())
        return v;

    // 3. Peekaboo's own default for the options the Preferences dialog manages. One table, so
    //    the dialog cannot show a default the core was never given.
    if (const auto def = core::EmulatorOptionDefault(key); !def.empty())
        return std::string(def);

    return {};
}

void AmigaEmulator::SetUserVariable(const std::string& key, const std::string& value)
{
    m_userVariables[key] = value;
    m_variablesUpdated = true;
}

void AmigaEmulator::SetSessionVariable(const std::string& key, const std::string& value)
{
    if (value.empty())
        m_sessionVariables.erase(key);
    else
        m_sessionVariables[key] = value;
    m_variablesUpdated = true;
}

void AmigaEmulator::ClearUserVariable(const std::string& key)
{
    m_userVariables.erase(key);
    m_variablesUpdated = true;
}

void AmigaEmulator::SetUserVariables(const std::unordered_map<std::string, std::string>& vars)
{
    m_userVariables = vars;
    m_variablesUpdated = true;
}

void AmigaEmulator::ClearAllUserVariables()
{
    m_userVariables.clear();
    m_variablesUpdated = true;
}

bool AmigaEmulator::CreateCore()
{
    PkcHost host{};
    host.size = sizeof(host);
    host.log = &CoreHostLog;
    host.system_dir = m_systemDir.c_str();
    host.save_dir = m_saveDir.c_str();

    // The core's ABI is checked here as well as in VerifyCore: LoadCore's callers don't all
    // verify first.
    const std::string problem = pkc::CheckCoreLibrary(m_libHandle, pkc::CoreKind::Native);
    if (!problem.empty()) {
        core::Logger::Error("Emulator: core {} can't be used: {}", m_corePath, problem);
        return false;
    }
    pkc::MadeCore made;
    std::string makeError;
    if (pkc::MakeCore(m_libHandle, pkc::CoreKind::Native, &host, made, &makeError) != PKC_OK) {
        core::Logger::Error("Emulator: Failed to load required symbols from core ({}).", makeError);
        return false;
    }
    const PkcApi* api = made.api;
    PkcCore* handle = made.core;
    m_core = pkc::Core(api, handle);
    ++m_coreImageGeneration; // a new image: none of the last one's stops, its ids from 1 again
    // A core without the frame-start capture says so whatever the machine; one with it has
    // nothing to give before a machine exists (PKC_E_STATE / PKC_E_NOT_FOUND).
    {
        std::vector<uint8_t> probe;
        m_coreHasFrameStartState =
            m_core.SnapshotBytes(PKC_SNAP_FRAME_START_STATE, 0, probe).status() !=
            PKC_E_UNSUPPORTED;
    }
    if (const auto caps = m_core.GetCaps()) {
        m_coreCanRedraw = (caps->flags & PKC_CAP_REDRAW) != 0;
        m_coreReconfigure = (caps->flags & PKC_CAP_RECONFIGURE) != 0;
        m_condMask = caps->cond_mask;
        m_mediaMask = caps->media_mask;
        m_coreMediaFlags = (caps->flags & PKC_CAP_MEDIA_FLAGS) != 0;
        m_coreDriveTypes = (caps->flags & PKC_CAP_DRIVE_TYPES) != 0;
        m_coreDriveBridges = (caps->flags & PKC_CAP_DRIVE_BRIDGES) != 0;
        m_coreHostPorts = (caps->flags & PKC_CAP_HOST_PORTS) != 0;
        m_coreHdActivity = ((caps->event_mask >> PKC_EVENT_HD_ACTIVITY) & 1u) != 0;
        m_coreMidi = (caps->flags & PKC_CAP_MIDI) != 0;
        m_coreBlitData = (caps->flags & PKC_CAP_BLIT_DATA) != 0;
        m_coreDebugCommand = (caps->flags & PKC_CAP_DEBUG_COMMAND) != 0;
        m_coreAssemble = (caps->flags & PKC_CAP_ASSEMBLE) != 0;
        m_coreStepOver = (caps->flags & PKC_CAP_STEP_OVER) != 0;
        m_coreReverse = (caps->flags & PKC_CAP_REVERSE) != 0;
        m_coreClipboard = (caps->flags & PKC_CAP_CLIPBOARD) != 0;
        m_coreClipboardIff = (caps->flags & PKC_CAP_CLIPBOARD_IFF) != 0;
        m_coreCputest = (caps->flags & PKC_CAP_CPUTEST) != 0;
        m_coreFeatures = caps->features;
        m_coreIdentifyRom = (caps->flags & PKC_CAP_IDENTIFY_ROM) != 0;
        // ExtractArchive reads this off the UI thread, but only once LoadCore has unblocked it.
        m_coreExtractArchive = (caps->flags & PKC_CAP_EXTRACT_ARCHIVE) != 0;
        m_snapshotMask = caps->snapshot_mask;
        m_actionMask = caps->action_mask;
        m_knobMask = caps->knob_mask;
        m_streamMask = caps->stream_mask;
        m_inputMask = caps->input_mask;
    }

    // No init step: create() made the core, configure() builds the machine.
    return true;
}

void AmigaEmulator::NativeStickMouse(int32_t dx[2], int32_t dy[2])
{
    // libretro-mapper.c: with an analog joystick in either port the left sticks are the pots';
    // otherwise puae_analogmouse left / both moves the mouse with them, and right / both with
    // the right sticks, whatever is in the ports. Libretro port j's sticks (the Amiga's port
    // 1 - j) move mouse j, the Amiga's port j - except port 0's while an analog joystick is in
    // it (retro_mouse_port_taken).
    const core::AnalogMouseConfig& cfg = m_inputConfig.analogMouse;
    const bool anyAnalog = m_inputConfig.portDevices[0] == core::PortDevice::Analog ||
                           m_inputConfig.portDevices[1] == core::PortDevice::Analog;
    const bool left = !anyAnalog && (cfg.stick == core::AnalogMouseStick::Left ||
                                     cfg.stick == core::AnalogMouseStick::Both);
    const bool right =
        cfg.stick == core::AnalogMouseStick::Right || cfg.stick == core::AnalogMouseStick::Both;
    const int deadzone = core::SnapAnalogDeadzone(cfg.deadzone);
    // The speeds as PuAE reads them: atof of the option's text.
    const auto speed = [&](const char* key) {
        return static_cast<float>(std::atof(core::AnalogMouseCoreValue(cfg, key).c_str()));
    };
    const float speeds[2] = {speed("puae_analogmouse_speed"),
                             speed("puae_analogmouse_speed_right")};
    for (int mouse = 0; mouse < 2; ++mouse) {
        dx[mouse] = dy[mouse] = 0;
        const int sticksPort = 1 - mouse; // libretro pad `mouse` is the Amiga's port 1 - mouse
        for (int stick = 0; stick < 2; ++stick) {
            if (!(stick == 0 ? left : right))
                continue;
            const core::MouseStep step = core::PuaeAnalogMouse(
                GetAnalogAxis(sticksPort, stick * 2), GetAnalogAxis(sticksPort, stick * 2 + 1),
                deadzone, speeds[stick], m_stickMouseRemainder[mouse][stick]);
            dx[mouse] += step.dx;
            dy[mouse] += step.dy;
        }
    }
    if (m_inputConfig.portDevices[0] == core::PortDevice::Analog)
        dx[0] = dy[0] = 0;
}

pkc::NativePicture AmigaEmulator::NativePictureFromOptions() const
{
    pkc::NativePicture picture;
    picture.resolution = ResolveCoreVariable("puae_video_resolution");
    picture.vresolution = ResolveCoreVariable("puae_video_vresolution");
    picture.crop = ResolveCoreVariable("puae_crop");
    picture.cropMode = ResolveCoreVariable("puae_crop_mode");
    picture.cropDelay = ResolveCoreVariable("puae_crop_delay");
    picture.horizontalPos = ResolveCoreVariable("puae_horizontal_pos");
    picture.verticalPos = ResolveCoreVariable("puae_vertical_pos");
    return picture;
}

pkc::NativeMachine AmigaEmulator::NativeLiveFromOptions() const
{
    pkc::NativeMachine machine;
    machine.modelId = GetAmigaModelInfo(m_currentModel).id;
    if (const std::string chipset = ResolveCoreVariable("puae_chipset"); chipset != "auto")
        machine.chipset = chipset;
    pkc::NativeLive& live = machine.live;
    live.collisionLevel = ResolveCoreVariable("puae_collision_level");
    live.blits = ResolveCoreVariable("puae_immediate_blits");
    live.stereoSeparation = ResolveCoreVariable("puae_sound_stereo_separation");
    live.interpolation = ResolveCoreVariable("puae_sound_interpol");
    live.soundFilter = ResolveCoreVariable("puae_sound_filter");
    live.soundFilterType = ResolveCoreVariable("puae_sound_filter_type");
    live.cdVolume = ResolveCoreVariable("puae_sound_volume_cd");
    live.floppySpeed = ResolveCoreVariable("puae_floppy_speed");
    live.floppySoundAttenuation = 100 - GetFloppySoundVolume();
    live.floppySoundEmptyMute = ResolveCoreVariable("puae_floppy_sound_empty_mute") == "enabled";
    return machine;
}

void AmigaEmulator::PushCoreOptionsIfChanged()
{
    if (!m_variablesUpdated || !m_core)
        return;
    m_variablesUpdated = false;
    // The core is given .uae lines at configure; while it runs, what changes the picture (crop,
    // position, the auto resolutions) and the options a running machine takes (F75: the
    // chipset's, the sound's, the drives' speed and sounds). The rest wait for the next
    // power-on (Preferences marks them).
    const std::string keys = pkc::NativePictureKeys(NativePictureFromOptions());
    if (keys != m_nativePictureSent) {
        const auto applied = m_core.ApplyConfig(keys);
        if (!applied)
            core::Logger::Warn("Emulator: picture options: {}", applied.error());
        else
            m_nativePictureSent = keys;
    }
    // Only a running machine: before its first run the configure gave them.
    if (!m_gameLoaded)
        return;
    // Preferences' Write Protection (F75) protects every drive over its padlock; each
    // frame's AssertFloppyWriteProtect() pushes it. A disk whose protection that changes goes
    // out and back in, as the padlock's does (ReinsertDisk), so AmigaDOS re-reads the tab.
    if (const bool all = AllFloppiesWriteProtected(); all != m_allFloppiesProtectedSent) {
        m_allFloppiesProtectedSent = all;
        for (unsigned i = 0; i < 4; ++i)
            if (!m_floppyWriteProtect[i] && m_diskInserted[i] && !m_bridgeDrive[i])
                (void)ReinsertDisk(i);
    }
    const std::string live = pkc::NativeLiveLines(NativeLiveFromOptions());
    if (live != m_nativeLiveSent) {
        const auto applied = m_core.ApplyConfig(live);
        if (!applied)
            core::Logger::Warn("Emulator: machine options: {}", applied.error());
        else
            m_nativeLiveSent = live;
    }
}

void AmigaEmulator::DrainCoreEvents()
{
    // "Any drive" is PuAE's own lamp 1, which is exactly DF0-DF3 together: it changes, at most
    // once a run, when they do between two polls. So the four are taken whole first and
    // compared after, never one event at a time (DF0 going off as DF1 comes on is no change).
    const auto anyFloppy = [this] {
        return m_image.floppyLamp[0] || m_image.floppyLamp[1] || m_image.floppyLamp[2] ||
               m_image.floppyLamp[3];
    };
    const bool floppyWas = anyFloppy();
    PkcEvent events[32];
    for (;;) {
        const size_t n = m_core.PollEvents(events);
        for (size_t i = 0; i < n; ++i) {
            const PkcEvent& e = events[i];
            if (e.kind == PKC_EVENT_LED) {
                if (e.index >= PKC_LED_DF0 && e.index < PKC_LED_DF0 + 4) {
                    m_image.floppyLamp[e.index - PKC_LED_DF0] = e.value != 0;
                } else if (e.index == PKC_LED_HD && e.value != 0) {
                    // The aggregate hard-drive lamp; a core with PKC_EVENT_HD_ACTIVITY also
                    // reports each filesystem unit.
                    const int status = e.value == 2 ? 2 : 1;
                    m_aggregateHdActivityLatch = std::max(m_aggregateHdActivityLatch, status);
                    ++m_aggregateHdActivityCount;
                }
            } else if (e.kind == PKC_EVENT_HD_ACTIVITY) {
                // One filesystem unit's reads or writes since the last poll (group 3d).
                m_hostMountService.RecordActivity(static_cast<int>(e.index), e.value,
                                                  static_cast<uint32_t>(e.x));
            } else if (e.kind == PKC_EVENT_GEOMETRY) {
                // The picture's new shape; UpdatePictureAspect turns it into the aspect.
                m_geometryPictureW = static_cast<unsigned>(e.x);
                m_geometryPictureH = static_cast<unsigned>(e.y);
            }
        }
        if (n < std::size(events))
            break;
    }
    UpdatePictureAspect();
    const bool floppyNow = anyFloppy();
    if (floppyNow != floppyWas) {
        m_driveLedState = floppyNow;
        if (floppyNow)
            m_driveActiveLatch = true;
    }
}

// The frame's size already arrives with every get_frame; what would be lost is the shape, and a
// cropped picture drawn at the whole frame's aspect is stretched (a 320x240 crop of a 360x287
// frame by 6%).
//
// The core's own aspect_ratio is NOT taken: at load it reported the frame with square lores
// pixels (720/574 for PAL), and that is what the window has always drawn, while every later
// announcement carries the 26:25 PAL pixel - 4% wider. Adopting it would change every uncropped
// PAL picture. So the start-up aspect is scaled by the picture's shape against the whole frame's:
// 1 with no crop, whatever the resolution.
//
// Worked out after every drain, from the last announced picture and the frame's size now. Only
// when the event came, it took a frame's size that had not caught up: the CD32's boot screen
// going laced announced 1440x574 while the frame was still 1440x287, and the picture was drawn
// at half its width from then on.
//
// The pixel aspect option (puae_video_aspect, F75) scales it last: PixelAspect().
//
// None of that is for a graphics card's screen. It has square pixels, and the core announces no
// picture for it: the last one announced is the chipset's, whose shape against the card's frame
// drew an 800x600 Workbench at 2.36:1.
void AmigaEmulator::UpdatePictureAspect()
{
    const unsigned w = m_geometryPictureW;
    const unsigned h = m_geometryPictureH;
    const float full = m_fullFrameAspect;
    if (full <= 0.0f)
        return;
    float aspect = full * PixelAspect();
    DisplayGeometry frame{};
    if (const RtgState rtg = GetRtgState(); rtg.active) {
        frame = GetDisplayGeometry();
        // The frame the card's switch lands on is still the chipset's: its shape stands.
        if (frame.fullW != static_cast<int>(rtg.width) ||
            frame.fullH != static_cast<int>(rtg.height) || rtg.height == 0)
            return;
        aspect = static_cast<float>(rtg.width) / static_cast<float>(rtg.height);
    } else if (w != 0 && h != 0) {
        frame = GetDisplayGeometry();
        if (frame.fullW <= 0 || frame.fullH <= 0)
            return;
        aspect *= (static_cast<float>(w) / static_cast<float>(h)) /
                  (static_cast<float>(frame.fullW) / static_cast<float>(frame.fullH));
    }
    if (aspect != m_aspectRatio) {
        core::Logger::Debug("Emulator: picture {}x{} of {}x{}, aspect {:.4f} (was {:.4f})", w, h,
                            frame.fullW, frame.fullH, aspect, m_aspectRatio);
        m_aspectRatio = aspect;
    }
}

int AmigaEmulator::FramesToSkip() const
{
    // WinUAE's gfx_framerate isn't used: its 6.1 Denise draws every line whatever it says
    // (nodraw() is unused), and only the frame's presentation is skipped, which the core
    // doesn't do anyway. The host's presentation is the work left to save.
    const std::string skip = ResolveCoreVariable("puae_gfx_framerate");
    return skip == "1" ? 1 : skip == "2" ? 2 : 0;
}

bool AmigaEmulator::FrameSkipPresents(int framesToSkip, int& skipped)
{
    if (framesToSkip <= 0 || skipped >= framesToSkip) {
        skipped = 0;
        return true;
    }
    ++skipped;
    return false;
}

float AmigaEmulator::PixelAspect() const
{
    // A pixel's width against its height, against the square pixel the window draws by
    // default: PuAE's for a PAL television (26:25, 4% wider) and an NTSC one.
    const std::string aspect = ResolveCoreVariable("puae_video_aspect");
    if (aspect == "PAL")
        return 9600000.0f / 9221927.0f;
    if (aspect == "NTSC")
        return 28512.0f / 33173.0f;
    return 1.0f; // auto and 1:1: square, as Peekaboo has always drawn the picture
}

void AmigaEmulator::PollHostMountActivity()
{
    // Each unit's activity arrives as PKC_EVENT_HD_ACTIVITY in DrainCoreEvents (group 3d),
    // which runs just before this.
    if (HasSnapshot(PKC_SNAP_FILESYSTEM_UNITS)) {
        int32_t units[32]{};
        size_t got = 0;
        (void)m_core.SnapshotInto(PKC_SNAP_FILESYSTEM_UNITS, 0, units, sizeof(units), got);
        m_hostMountService.ConfirmActiveUnits(
            std::vector<int>(units, units + std::min(got / sizeof(int32_t), std::size(units))));
    }
    m_hostMountService.CheckConfirmationTimeout();
}

void AmigaEmulator::PresentCoreFrame(const void* data, unsigned width, unsigned height,
                                     size_t pitch)
{
    // PuAE may announce its framebuffer during retro_init() with a non-null data pointer but
    // zero dimensions. There is no frame to upload in that case, and touching OpenGL here also
    // makes core initialization unnecessarily dependent on a current rendering context.
    if (!data || width == 0 || height == 0)
        return;

    if (width != m_width || height != m_height) {
        m_width = width;
        m_height = height;
    }

    // Digest first. Everything below this point is presentation, and a headless stepper
    // turns presentation off (m_acceptVideoRefresh = presentFrame) - hashing after the
    // early-out would produce no digest at all for exactly the runs that need one.
    if (m_frameDigestEnabled) {
        unsigned bytesPerPixel = 2;
        if (m_pixelFormat == RETRO_PIXEL_FORMAT_XRGB8888)
            bytesPerPixel = 4;
        // Several refreshes in one frame fold together rather than the last one winning.
        m_videoDigestPending = core::Fnv1a64Value(
            core::HashFramebuffer(data, width, height, pitch, bytesPerPixel,
                                  static_cast<uint32_t>(m_pixelFormat), m_digestExclusions),
            m_videoDigestPending);
    }

    // A/V capture reads the core's framebuffer directly, and like the digest above it sits
    // ABOVE the presentation early-out: a run that is not presenting still has to record.
    if (IsVideoRecording())
        CaptureVideoFrame(data, width, height, pitch);

    if (!m_acceptVideoRefresh)
        return;

    // Sample the scrub-preview thumbnail before anything touches OpenGL: it is a straight
    // read of the core's framebuffer, so it costs nothing on the GPU and still works when
    // there is no GL context at all.
    if (m_thumbEnabled && --m_thumbCountdown <= 0) {
        m_thumbCountdown = m_thumbInterval;
        CaptureThumbnail(data, width, height, pitch);
    }

    // Below the presentation early-out, unlike the digest: the count describes the picture on
    // screen, and a frame that is not presented never reaches the screen.
    if (m_colourCountEnabled) {
        m_frameColours.count = m_colourCounter.Count(
            data, width, height, pitch, m_pixelFormat == RETRO_PIXEL_FORMAT_XRGB8888 ? 4u : 2u);
        m_frameColours.black = m_colourCounter.SawBlack();
    }

#ifdef ADM_NO_GL
    // No OpenGL in this build: the frame is kept in memory instead, for CaptureScreenshotPNG
    // and CaptureFrameRGBA.
    KeepPresentedFrame(data, width, height, pitch);
#else
    // Everything below uploads the frame into an OpenGL texture. glad only resolves the GL
    // entry points once a context has been made current, so a headless embedder (unit tests,
    // batch tooling) would call straight through a null function pointer. Dimensions above are
    // still tracked; only the upload is skipped, and the frame is kept in memory instead so a
    // screenshot still has a picture to return.
    if (!glad_glGenTextures) {
        KeepPresentedFrame(data, width, height, pitch);
        return;
    }

    if (m_textureID == 0) {
        glGenTextures(1, &m_textureID);
        glBindTexture(GL_TEXTURE_2D, m_textureID);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        m_texAllocW = m_texAllocH = 0; // new texture has no storage yet
    }

    glBindTexture(GL_TEXTURE_2D, m_textureID);

    GLenum format = GL_BGRA;
    GLenum type = GL_UNSIGNED_SHORT_1_5_5_5_REV;

    if (m_pixelFormat == RETRO_PIXEL_FORMAT_XRGB8888) {
        format = GL_BGRA;
        type = GL_UNSIGNED_BYTE;
    } else if (m_pixelFormat == RETRO_PIXEL_FORMAT_RGB565) {
        format = GL_RGB;
        type = GL_UNSIGNED_SHORT_5_6_5;
    } else if (m_pixelFormat == RETRO_PIXEL_FORMAT_0RGB1555) {
        format = GL_BGRA;
        type = GL_UNSIGNED_SHORT_1_5_5_5_REV;
    }

    glPixelStorei(GL_UNPACK_ROW_LENGTH, pitch / (type == GL_UNSIGNED_BYTE ? 4 : 2));

    // Reallocate texture storage only when the size or pixel format actually changed; otherwise
    // update in place. glTexImage2D reallocates the GPU texture every call — wasteful for the
    // hottest texture in the app, which keeps the same dimensions frame after frame.
    if (static_cast<int>(width) != m_texAllocW || static_cast<int>(height) != m_texAllocH ||
        format != m_texAllocFormat || type != m_texAllocType) {
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, width, height, 0, format, type, data);
        m_texAllocW = static_cast<int>(width);
        m_texAllocH = static_cast<int>(height);
        m_texAllocFormat = format;
        m_texAllocType = type;
    } else {
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, width, height, format, type, data);
    }
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
#endif // ADM_NO_GL
}

// What the last run or redraw handed over: the picture as PuAE's video callback used to bring
// it, from inside retro_run.
void AmigaEmulator::DeliverCoreFrame()
{
    const auto frame = m_core.GetFrame();
    if (!frame)
        return;
    switch (frame->format) {
        case PKC_PIXEL_XRGB8888:
            m_pixelFormat = RETRO_PIXEL_FORMAT_XRGB8888;
            break;
        case PKC_PIXEL_RGB565:
            m_pixelFormat = RETRO_PIXEL_FORMAT_RGB565;
            break;
        default:
            m_pixelFormat = RETRO_PIXEL_FORMAT_0RGB1555;
            break;
    }
    PresentCoreFrame((frame->flags & PKC_FRAME_REPEAT) ? nullptr : frame->pixels, frame->width,
                     frame->height, frame->pitch);
}

// The sound the last run made, in one block as retro_run delivered it - an empty one too (a run
// stopped early), since the audio taps and the push cushion have always seen those.
void AmigaEmulator::DeliverCoreAudio()
{
    const size_t waiting = m_core.AudioWaiting();
    if (m_coreAudio.size() < std::max<size_t>(waiting * 2, 2))
        m_coreAudio.resize(std::max<size_t>(waiting * 2, 2));
    const size_t frames = m_core.ReadAudio(m_coreAudio);
    WriteAudioSamples(m_coreAudio.data(), frames);
}

bool AmigaEmulator::RedrawCoreFrame()
{
    if (!m_core.Redraw())
        return false;
    DeliverCoreFrame();
    return true;
}

// The frame as the core delivered it, rows packed to the width. Converting it is left to the
// capture that wants it: this runs for every presented frame, a screenshot only now and then.
void AmigaEmulator::KeepPresentedFrame(const void* data, unsigned width, unsigned height,
                                       size_t pitch)
{
    const size_t rowBytes =
        static_cast<size_t>(width) * (m_pixelFormat == RETRO_PIXEL_FORMAT_XRGB8888 ? 4 : 2);
    m_presentedFrame.resize(rowBytes * height);
    const auto* base = static_cast<const uint8_t*>(data);
    for (unsigned y = 0; y < height; ++y)
        std::memcpy(m_presentedFrame.data() + rowBytes * y, base + static_cast<size_t>(y) * pitch,
                    rowBytes);
    m_presentedFrameW = width;
    m_presentedFrameH = height;
    m_presentedFrameFormat = m_pixelFormat;
}

bool AmigaEmulator::CopyPresentedFrameRGBA(std::vector<uint8_t>& out, int& w, int& h) const
{
    if (m_presentedFrame.empty() || m_presentedFrameW == 0 || m_presentedFrameH == 0)
        return false;
    out.resize(static_cast<size_t>(m_presentedFrameW) * m_presentedFrameH * 4);
    ConvertFramebufferToRGBA(m_presentedFrame.data(), m_presentedFrameW, m_presentedFrameH,
                             m_presentedFrame.size() / m_presentedFrameH, m_presentedFrameFormat,
                             out.data());
    w = static_cast<int>(m_presentedFrameW);
    h = static_cast<int>(m_presentedFrameH);
    return true;
}

void AmigaEmulator::SetThumbnailCapture(bool enabled, int everyNFrames)
{
    m_thumbInterval = std::max(1, everyNFrames);
    if (m_thumbEnabled == enabled)
        return;
    m_thumbEnabled = enabled;
    // Fire on the very next frame so a scrub has something to show immediately rather than
    // after a whole interval of nothing.
    m_thumbCountdown = enabled ? 1 : 0;
    if (!enabled) {
        m_thumbRGB.clear();
        m_thumbRGB.shrink_to_fit();
        m_thumbW = m_thumbH = 0;
    }
}

// The core's framebuffer at native size, as RGBA top row first - what the capture sinks take. The
// format handling mirrors CaptureThumbnail's, including its UNKNOWN-means-0RGB1555 default.
void AmigaEmulator::ConvertFramebufferToRGBA(const void* data, unsigned width, unsigned height,
                                             size_t pitch, retro_pixel_format pixelFormat,
                                             uint8_t* out)
{
    const auto* base = static_cast<const uint8_t*>(data);
    const bool xrgb8888 = pixelFormat == RETRO_PIXEL_FORMAT_XRGB8888;
    const bool rgb565 = pixelFormat == RETRO_PIXEL_FORMAT_RGB565;

    for (unsigned y = 0; y < height; ++y) {
        const uint8_t* row = base + static_cast<size_t>(y) * pitch;
        for (unsigned x = 0; x < width; ++x) {
            if (xrgb8888) {
                const uint8_t* p = row + static_cast<size_t>(x) * 4;
                *out++ = p[2];
                *out++ = p[1];
                *out++ = p[0];
            } else {
                uint16_t v = 0;
                std::memcpy(&v, row + static_cast<size_t>(x) * 2, sizeof(v));
                if (rgb565) {
                    // Replicate the high bits into the low ones so full-scale stays full.
                    const uint8_t r = static_cast<uint8_t>((v >> 8) & 0xF8);
                    const uint8_t g = static_cast<uint8_t>((v >> 3) & 0xFC);
                    const uint8_t b = static_cast<uint8_t>((v << 3) & 0xF8);
                    *out++ = static_cast<uint8_t>(r | (r >> 5));
                    *out++ = static_cast<uint8_t>(g | (g >> 6));
                    *out++ = static_cast<uint8_t>(b | (b >> 5));
                } else { // 0RGB1555
                    const uint8_t r = static_cast<uint8_t>((v >> 7) & 0xF8);
                    const uint8_t g = static_cast<uint8_t>((v >> 2) & 0xF8);
                    const uint8_t b = static_cast<uint8_t>((v << 3) & 0xF8);
                    *out++ = static_cast<uint8_t>(r | (r >> 5));
                    *out++ = static_cast<uint8_t>(g | (g >> 5));
                    *out++ = static_cast<uint8_t>(b | (b >> 5));
                }
            }
            *out++ = 255; // opaque
        }
    }
}

void AmigaEmulator::CaptureVideoFrame(const void* data, unsigned width, unsigned height,
                                      size_t pitch)
{
    if (!data || width == 0 || height == 0)
        return;
    m_captureFrameScratch.resize(static_cast<size_t>(width) * height * 4);
    m_captureFrameWidth = static_cast<int>(width);
    m_captureFrameHeight = static_cast<int>(height);
    ConvertFramebufferToRGBA(data, width, height, pitch, m_pixelFormat,
                             m_captureFrameScratch.data());
    m_captureFramePending = true;
}

void AmigaEmulator::CaptureThumbnail(const void* data, unsigned width, unsigned height,
                                     size_t pitch)
{
    constexpr int tw = kThumbnailWidth;
    constexpr int th = kThumbnailHeight;
    m_thumbRGB.resize(static_cast<size_t>(tw) * th * 3);

    // The source x offsets are the same for every row, so computing them once turns the
    // inner loop into a table lookup plus a format conversion.
    uint32_t xs[tw];
    for (int x = 0; x < tw; ++x)
        xs[x] = (static_cast<uint32_t>(x) * width) / tw;

    const auto* base = static_cast<const uint8_t*>(data);
    uint8_t* out = m_thumbRGB.data();

    // Same format set the texture upload below handles; UNKNOWN follows its 0RGB1555
    // default rather than producing a blank preview.
    const bool xrgb8888 = m_pixelFormat == RETRO_PIXEL_FORMAT_XRGB8888;
    const bool rgb565 = m_pixelFormat == RETRO_PIXEL_FORMAT_RGB565;

    for (int y = 0; y < th; ++y) {
        const uint8_t* row = base + (static_cast<size_t>(y) * height / th) * pitch;
        for (int x = 0; x < tw; ++x) {
            if (xrgb8888) {
                const uint8_t* p = row + static_cast<size_t>(xs[x]) * 4;
                *out++ = p[2];
                *out++ = p[1];
                *out++ = p[0];
            } else {
                uint16_t v = 0;
                std::memcpy(&v, row + static_cast<size_t>(xs[x]) * 2, sizeof(v));
                if (rgb565) {
                    // Replicate the high bits into the low ones so full-scale stays full.
                    const uint8_t r = static_cast<uint8_t>((v >> 8) & 0xF8);
                    const uint8_t g = static_cast<uint8_t>((v >> 3) & 0xFC);
                    const uint8_t b = static_cast<uint8_t>((v << 3) & 0xF8);
                    *out++ = static_cast<uint8_t>(r | (r >> 5));
                    *out++ = static_cast<uint8_t>(g | (g >> 6));
                    *out++ = static_cast<uint8_t>(b | (b >> 5));
                } else { // 0RGB1555
                    const uint8_t r = static_cast<uint8_t>((v >> 7) & 0xF8);
                    const uint8_t g = static_cast<uint8_t>((v >> 2) & 0xF8);
                    const uint8_t b = static_cast<uint8_t>((v << 3) & 0xF8);
                    *out++ = static_cast<uint8_t>(r | (r >> 5));
                    *out++ = static_cast<uint8_t>(g | (g >> 5));
                    *out++ = static_cast<uint8_t>(b | (b >> 5));
                }
            }
        }
    }

    m_thumbW = tw;
    m_thumbH = th;
    ++m_thumbSeq;
}

bool AmigaEmulator::CopyThumbnail(std::vector<uint8_t>& out, int& w, int& h) const
{
    if (m_thumbRGB.empty() || m_thumbW <= 0 || m_thumbH <= 0)
        return false;
    out = m_thumbRGB;
    w = m_thumbW;
    h = m_thumbH;
    return true;
}

bool AmigaEmulator::CaptureScreenshotPNG(std::vector<uint8_t>& out) const
{
    out.clear();
    int w = 0;
    int h = 0;
    std::vector<uint8_t> rgb;
    if (m_textureID == 0) {
        // No display texture - a build without OpenGL, or no context: the frame
        // VideoRefreshCallback kept in memory instead.
        std::vector<uint8_t> rgba;
        if (!CopyPresentedFrameRGBA(rgba, w, h))
            return false;
        const size_t pixels = static_cast<size_t>(w) * h;
        rgb.resize(pixels * 3);
        for (size_t i = 0; i < pixels; ++i)
            std::memcpy(&rgb[i * 3], &rgba[i * 4], 3);
    } else {
#ifndef ADM_NO_GL
        w = m_texAllocW > 0 ? m_texAllocW : static_cast<int>(m_width);
        h = m_texAllocH > 0 ? m_texAllocH : static_cast<int>(m_height);
        if (w <= 0 || h <= 0)
            return false;

        // Read the display texture back as 24-bit RGB. The texture's internal format is GL_RGB,
        // so a GL_RGB/GL_UNSIGNED_BYTE read is a straight copy with no alpha noise. Rows are
        // top-first, which is what PNG wants — no vertical flip needed.
        rgb.resize(static_cast<size_t>(w) * h * 3);
        glBindTexture(GL_TEXTURE_2D, m_textureID);
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        glGetTexImage(GL_TEXTURE_2D, 0, GL_RGB, GL_UNSIGNED_BYTE, rgb.data());
        glPixelStorei(GL_PACK_ALIGNMENT, 4);
        glBindTexture(GL_TEXTURE_2D, 0);
#endif
    }

    auto writeCb = [](void* ctx, void* data, int size) {
        auto* vec = static_cast<std::vector<uint8_t>*>(ctx);
        const auto* bytes = static_cast<const uint8_t*>(data);
        vec->insert(vec->end(), bytes, bytes + size);
    };
    int rc = stbi_write_png_to_func(writeCb, &out, w, h, 3, rgb.data(), w * 3);
    return rc != 0 && !out.empty();
}

bool AmigaEmulator::CaptureFrameRGBA(std::vector<uint8_t>& out, int& w, int& h) const
{
    out.clear();
    w = h = 0;
    // No display texture: the frame kept in memory, as in CaptureScreenshotPNG.
    if (m_textureID == 0)
        return CopyPresentedFrameRGBA(out, w, h);
#ifndef ADM_NO_GL
    int tw = m_texAllocW > 0 ? m_texAllocW : static_cast<int>(m_width);
    int th = m_texAllocH > 0 ? m_texAllocH : static_cast<int>(m_height);
    if (tw <= 0 || th <= 0)
        return false;

    // Read the display texture back as 32-bit RGBA, top row first — exactly what gif-h expects.
    out.resize(static_cast<size_t>(tw) * th * 4);
    glBindTexture(GL_TEXTURE_2D, m_textureID);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, out.data());
    glPixelStorei(GL_PACK_ALIGNMENT, 4);
    glBindTexture(GL_TEXTURE_2D, 0);

    w = tw;
    h = th;
    return true;
#else
    return false;
#endif
}

void AmigaEmulator::PrepareFrameInput()
{
    // The core takes its input once a run, at the start, and the host pushes it just before:
    // this is the one moment where the input the core is about to see is fully resolved, so it
    // is where a frame's input is both captured and, during a replay, substituted. (PuAE's
    // input poll inside retro_run did this until group 3b.)
    if (m_replayActive) {
        // A replayed frame with no input set runs with nothing held rather than with
        // whatever the host happens to be doing.
        ApplyInputState(m_replayFramePending ? m_replayInput : core::FrameInput{});
        m_replayFramePending = false;
        return;
    }

    PollGamepad();
    if (m_inputCaptureEnabled)
        CaptureFrameInput();
}

void AmigaEmulator::QueueCoreKey(bool down, int retroKey)
{
    if (m_coreLoaded)
        m_image.coreKeyEvents.emplace_back(retroKey, down);
}

void AmigaEmulator::PushFrameInput()
{
    m_inputPush.clear();
    auto add = [this](uint32_t kind) -> PkcInput& {
        PkcInput& e = m_inputPush.emplace_back(pkc::Sized<PkcInput>());
        e.kind = kind;
        return e;
    };

    // Key edges in the order they happened.
    for (const auto& [key, down] : m_image.coreKeyEvents) {
        PkcInput& e = add(PKC_INPUT_KEY);
        e.code = pkc::AmigaKeyFromRetroKey(static_cast<unsigned>(key));
        e.value = down ? 1 : 0;
    }
    m_image.coreKeyEvents.clear();

    // The analog stick mouse, as motion (PuAE's mapping, which the host now makes).
    int32_t stickX[2] = {0, 0}, stickY[2] = {0, 0};
    NativeStickMouse(stickX, stickY);
    if (stickX[1] || stickY[1]) {
        PkcInput& e = add(PKC_INPUT_MOUSE);
        e.port = 1;
        e.dx = stickX[1];
        e.dy = stickY[1];
    }

    // The mouse (the Amiga's port 0): all the motion the core has not taken yet.
    {
        PkcInput& e = add(PKC_INPUT_MOUSE);
        e.port = 0;
        e.dx = m_mouseDeltaX + stickX[0];
        e.dy = m_mouseDeltaY + stickY[0];
        if (m_mouseLeft || m_injectedMouseLeft)
            e.buttons |= PKC_MOUSE_LEFT;
        if (m_mouseRight || m_injectedMouseRight)
            e.buttons |= PKC_MOUSE_RIGHT;
        if (m_mouseMiddle)
            e.buttons |= PKC_MOUSE_MIDDLE;
    }

    // The pads, Amiga numbering. The host's own pad and injection slot 0 drive the Amiga's
    // port 1; slot 1 and the host's port-1 buttons drive its port 0.
    for (uint32_t amigaPort = 0; amigaPort < 2; ++amigaPort) {
        uint32_t bits = 0;
        for (int i = 0; i < 16; ++i) {
            const bool held = amigaPort == 1
                                  ? (m_joypadButtons[i] || m_injectedJoyButtons[0][i])
                                  : (m_injectedJoyButtons[1][i] || m_hostPort1Buttons[i]);
            if (held)
                bits |= 1u << i;
        }
        PkcInput& e = add(PKC_INPUT_JOYSTICK);
        e.port = amigaPort;
        e.buttons = pkc::JoyFromRetroPad(bits);
    }

    // The sticks. With an analog joystick in either port PuAE turns every left stick into pot
    // input (and a deflected one switches that port's mouse off), so a port without one gets
    // none.
    for (int amigaPort = 0; amigaPort < 2; ++amigaPort) {
        const bool analog = m_inputConfig.portDevices[amigaPort] == core::PortDevice::Analog;
        const bool noLeft =
            !analog && m_inputConfig.portDevices[1 - amigaPort] == core::PortDevice::Analog;
        // A native core takes the stick as the pots' value: PuAE's deadzone is applied here, and
        // an axis PuAE wouldn't send isn't pushed (the core keeps the last). The right stick is
        // PuAE's analog stick mouse, sent as motion above.
        if (analog) {
            const core::AnalogPots pots = core::PuaeAnalogDeadzone(
                GetAnalogAxis(amigaPort, 0), GetAnalogAxis(amigaPort, 1),
                core::SnapAnalogDeadzone(m_inputConfig.analogMouse.deadzone));
            for (int axis = 0; axis < 2; ++axis) {
                if (!(axis == 0 ? pots.sendX : pots.sendY))
                    continue;
                PkcInput& e = add(PKC_INPUT_ANALOG);
                e.port = static_cast<uint32_t>(amigaPort);
                e.code = static_cast<uint32_t>(axis);
                e.value = axis == 0 ? pots.x : pots.y;
            }
            continue;
        }
        for (int axis = 0; axis < kAnalogAxes; ++axis) {
            PkcInput& e = add(PKC_INPUT_ANALOG);
            e.port = static_cast<uint32_t>(amigaPort);
            e.code = static_cast<uint32_t>(axis);
            e.value = (axis < 2 && noLeft) ? 0 : GetAnalogAxis(amigaPort, axis);
        }
    }

    // The light pen on the Amiga's port 1, as the pixel of the picture last shown (the core
    // places it on the frame it hands over: see core/PortDeviceInput.h).
    {
        PkcInput& e = add(PKC_INPUT_LIGHTPEN);
        e.port = 1;
        if (HasLightPen()) {
            const LightPenState pen = GetLightPen();
            e.code = 1;
            e.x = core::PenPixel(pen.point.u, static_cast<int>(m_width));
            e.y = core::PenPixel(pen.point.v, static_cast<int>(m_height));
            e.dx = static_cast<int32_t>(m_width);
            e.dy = static_cast<int32_t>(m_height);
            e.buttons = pen.trigger ? 1u : 0u;
            e.value = pen.point.inside ? 1 : 0;
        }
    }

    // Only the kinds the core takes. Said once, not every frame, when the rest are left out.
    const std::vector<PkcInput>* push = &m_inputPush;
    bool cut = false;
    for (const PkcInput& e : m_inputPush)
        cut |= e.kind >= 32 || ((m_inputMask >> e.kind) & 1u) == 0;
    if (cut) {
        m_inputTaken.clear();
        for (const PkcInput& e : m_inputPush)
            if (e.kind < 32 && ((m_inputMask >> e.kind) & 1u) != 0)
                m_inputTaken.push_back(e);
        push = &m_inputTaken;
        if (!m_inputCutLogged) {
            m_inputCutLogged = true;
            core::Logger::Info("Emulator: the core takes input kinds {:#x} only; the rest are "
                               "not pushed",
                               m_inputMask);
        }
    }
    if (pkc::Status s = m_core.PushInput(*push); !s)
        core::Logger::Warn("Emulator: push_input: {}", s.error());
}

void AmigaEmulator::SetTotalFrameCount(uint64_t frame)
{
    m_totalFrameCount = frame;
    m_frameCountedEarly = false;
    // Anything scheduled against an absolute frame number refers to a timeline that no
    // longer applies; releasing it now is better than having it fire at a random point.
    m_pendingKeys.clear();
    m_scheduledInput.clear();
    m_injectedKeys.clear();
    m_injectedMouseLeft = false;
    m_injectedMouseRight = false;
    m_injectedMouseLeftReleaseFrame = 0;
    m_injectedMouseRightReleaseFrame = 0;
}

void AmigaEmulator::SetInputCaptureEnabled(bool enabled)
{
    m_inputCaptureEnabled = enabled;
    if (!enabled) {
        m_lastFrameInput = core::FrameInput{};
        m_pendingKeyEvents.clear();
    }
}

void AmigaEmulator::SetFrameDigestEnabled(bool enabled)
{
    if (m_frameDigestEnabled == enabled)
        return;
    m_frameDigestEnabled = enabled;
    // Whatever was half-accumulated belonged to a frame nobody is going to compare.
    m_videoDigestPending = 0;
    m_audioDigestPending.Reset();
    m_lastFrameDigest = FrameDigest{};
}

void AmigaEmulator::SetFrameColourCountEnabled(bool enabled)
{
    if (m_colourCountEnabled == enabled)
        return;
    m_colourCountEnabled = enabled;
    m_frameColours = FrameColours{};
    if (!enabled) {
        m_colourCounter.Release();
        return;
    }
    // The frame on screen now, so a paused machine has a figure before the next one. Read back
    // from the display texture (or the copy kept without one) in RGBA: a different byte order
    // from the core's, the same number of distinct colours.
    std::vector<uint8_t> rgba;
    int w = 0;
    int h = 0;
    if (CaptureFrameRGBA(rgba, w, h) && w > 0 && h > 0) {
        m_frameColours.count =
            m_colourCounter.Count(rgba.data(), static_cast<unsigned>(w), static_cast<unsigned>(h),
                                  static_cast<size_t>(w) * 4, 4);
        m_frameColours.black = m_colourCounter.SawBlack();
    }
}

void AmigaEmulator::SetStableFrameStop(int frames)
{
    const bool wasArmed = m_stableStopFrames > 0 || m_stableStopHit || m_stableHavePrev;
    if (frames > 0) {
        if (!wasArmed) {
            m_stableDigestWasOn = m_frameDigestEnabled;
            SetFrameDigestEnabled(true);
        }
        m_stableStopFrames = frames;
        m_stableRun = 0;
        m_stableHavePrev = false;
        m_stableStopHit = false;
        return;
    }
    m_stableStopFrames = 0;
    m_stableRun = 0;
    m_stableHavePrev = false;
    if (wasArmed && !m_stableDigestWasOn)
        SetFrameDigestEnabled(false);
    m_stableDigestWasOn = false;
}

uint64_t AmigaEmulator::ComputeRamDigest() const
{
    uint64_t hash = core::kFnvOffsetBasis;
    for (const MemoryRegion& region : GetMemoryRegions()) {
        // ROM is not state; a bank with no host pointer is not readable at all.
        if (!region.hostPtr || !region.writable || region.size == 0)
            continue;
        // The address and size go in as well as the contents, so a machine with different
        // memory fitted cannot collide with one that merely has different bytes in it.
        hash = core::Fnv1a64Value(region.amigaAddr, hash);
        hash = core::Fnv1a64Value(region.size, hash);
        hash = core::Fnv1a64(region.hostPtr, region.size, hash);
    }
    return hash;
}

void AmigaEmulator::CaptureFrameInput()
{
    core::FrameInput in;
    for (int i = 0; i < 16; ++i) {
        if (m_joypadButtons[i] || m_injectedJoyButtons[0][i])
            in.joypad[0] |= static_cast<uint16_t>(1u << i);
        if (m_injectedJoyButtons[1][i] || m_hostPort1Buttons[i])
            in.joypad[1] |= static_cast<uint16_t>(1u << i);
    }

    in.mouseDeltaX = m_mouseDeltaX;
    in.mouseDeltaY = m_mouseDeltaY;
    if (m_mouseLeft || m_injectedMouseLeft)
        in.mouseButtons |= 0x01;
    if (m_mouseRight || m_injectedMouseRight)
        in.mouseButtons |= 0x02;
    if (m_mouseMiddle)
        in.mouseButtons |= 0x04;

    in.keysDown.reserve(m_pressedKeys.size() + m_injectedKeys.size());
    for (int k : m_pressedKeys)
        in.keysDown.push_back(static_cast<uint16_t>(k));
    for (const auto& [k, expiry] : m_injectedKeys) {
        if (m_pressedKeys.count(k) == 0)
            in.keysDown.push_back(static_cast<uint16_t>(k));
    }
    // The set iterates in bucket order; sorting keeps a frame's capture reproducible so a
    // recorded timeline compares equal to a replayed one.
    std::sort(in.keysDown.begin(), in.keysDown.end());

    in.keyEvents.swap(m_pendingKeyEvents);
    m_pendingKeyEvents.clear();

    // The sticks and the pen as PushFrameInput will hand them over this frame: the core asks
    // for every axis of both ports each poll, and for the pen at the end of the frame.
    for (int port = 0; port < core::FrameInput::kAnalogPorts; ++port)
        for (int axis = 0; axis < kAnalogAxes; ++axis)
            in.analog[port][axis] = GetAnalogAxis(port, axis);
    if (HasLightPen()) {
        const LightPenState pen = GetLightPen();
        in.pen = core::FrameInput::Pen{pen.point.u, pen.point.v, pen.point.inside, pen.trigger};
    }

    m_lastFrameInput = std::move(in);
}

void AmigaEmulator::ApplyInputState(const core::FrameInput& in)
{
    for (int i = 0; i < 16; ++i) {
        m_joypadButtons[i] = ((in.joypad[0] >> i) & 1) != 0;
        m_injectedJoyButtons[0][i] = false;
        m_injectedJoyButtons[1][i] = ((in.joypad[1] >> i) & 1) != 0;
        m_hostPort1Buttons[i] = false;
    }

    m_mouseDeltaX = in.mouseDeltaX;
    m_mouseDeltaY = in.mouseDeltaY;
    m_mouseLeft = (in.mouseButtons & 0x01) != 0;
    m_mouseRight = (in.mouseButtons & 0x02) != 0;
    m_mouseMiddle = (in.mouseButtons & 0x04) != 0;
    m_injectedMouseLeft = false;
    m_injectedMouseRight = false;

    // Injected holds carry a release frame that means nothing on a replayed frame, so the
    // recorded held-key set replaces both maps outright.
    m_pressedKeys.clear();
    m_injectedKeys.clear();
    for (uint16_t k : in.keysDown)
        m_pressedKeys.insert(static_cast<int>(k));

    for (const auto& ev : in.keyEvents)
        QueueCoreKey(ev.down, ev.key);

    // The recorded sticks and pen become the host's, with nothing injected over them, as the
    // joypad does. PollGamepad (which rebuilds the host sticks) does not run on a replayed
    // frame, and nothing but EmulatorView sets the host pen.
    for (int port = 0; port < core::FrameInput::kAnalogPorts; ++port) {
        ClearInjectedAnalog(port);
        for (int axis = 0; axis < kAnalogAxes; ++axis)
            m_hostAnalog[port][axis] = in.analog[port][axis];
    }
    ReleaseInjectedLightPen();
    m_hostPen = LightPenState{};
    if (in.pen) {
        m_hostPen.point = core::PenPoint{in.pen->u, in.pen->v, in.pen->inside};
        m_hostPen.trigger = in.pen->trigger;
    }
}

void AmigaEmulator::BeginInputReplay()
{
    if (m_replayActive)
        return;
    // Park the live input so a rewind cannot leave a key or button stuck down once the
    // machine is handed back to the user.
    CaptureFrameInput();
    m_savedLiveInput = m_lastFrameInput;
    // Port 1's host buttons are polled afresh every frame; restoring them as injected holds on
    // the way out would leave them stuck down.
    m_savedLiveInput.joypad[1] = static_cast<uint16_t>(GetInjectedJoypadMask(1));
    // Only the held-key set is parked. The edges CaptureFrameInput just drained were
    // already delivered to the core when they happened; restoring them on the way out
    // would fire every keypress a second time.
    m_savedLiveInput.keyEvents.clear();
    // Injected sticks and pen are parked as they are, injected, so they still hold (and still
    // release) after the replay; the host pen too, which only EmulatorView would put back.
    for (int port = 0; port < core::FrameInput::kAnalogPorts; ++port)
        for (int axis = 0; axis < kAnalogAxes; ++axis)
            m_savedInjectedAnalog[port][axis] = m_injectedAnalog[port][axis];
    m_savedInjectedPenPoint = m_injectedPenPoint;
    m_savedInjectedPenTrigger = m_injectedPenTrigger;
    m_savedHostPen = m_hostPen;
    m_replayActive = true;
    m_replayFramePending = false;
}

void AmigaEmulator::EndInputReplay()
{
    if (!m_replayActive)
        return;
    m_replayActive = false;
    m_replayFramePending = false;
    ApplyInputState(m_savedLiveInput);
    m_savedLiveInput = core::FrameInput{};
    m_pendingKeyEvents.clear();
    for (int port = 0; port < core::FrameInput::kAnalogPorts; ++port)
        for (int axis = 0; axis < kAnalogAxes; ++axis)
            m_injectedAnalog[port][axis] = m_savedInjectedAnalog[port][axis];
    m_injectedPenPoint = m_savedInjectedPenPoint;
    m_injectedPenTrigger = m_savedInjectedPenTrigger;
    m_hostPen = m_savedHostPen;
}

void AmigaEmulator::SetReplayInput(const core::FrameInput& input)
{
    m_replayInput = input;
    m_replayFramePending = true;
}

bool AmigaEmulator::StartEmpty()
{
    if (!m_coreLoaded)
        return false;
    for (bool& hd : m_floppyHdDisk)
        hd = false;

    if (!TakeMachineDown())
        return false;

    m_totalFrameCount = 0;
    m_frameCountedEarly = false;
    ++m_sessionId; // frame numbering just rebased; see GetSessionId()
    ResetDemoPerformance();
    ClearInjectedMouseButtons();

    if (ConfigureMachine(nullptr)) {
        m_gameLoaded = true;
        m_cdDriveInMachine = IsCdMachine();
        ReapplyCoreDebugState();
        ApplyPortDevices(true);

        ApplyCoreAvInfo();

        m_lastFrameTime = std::chrono::steady_clock::now();
        m_frameAccumulator = 0.0;
        m_image.frameStartCycle = 0;
        m_prevFrameStartCycle = 0;
        // Start every game with the vpos-0 capture OFF and nothing latched. Arming it is
        // Application::UpdateFrameHistory()'s decision, re-made every redraw, because the
        // capture is a real per-frame perturbation of the running machine and not merely a
        // cost - see SetStateCaptureEnabled(). Told to the core explicitly rather than
        // assumed: a first load never goes through UnloadCore(), so the core would otherwise
        // keep whatever the previous session left armed.
        m_image.lastFrameStartStateSeq = 0;
        m_image.restorableStateRequested = false;
        m_image.stateCaptureArmed = false;
        if (m_coreHasFrameStartState)
            (void)m_core.KnobSet(PKC_KNOB_STATE_CAPTURE, 0, 0);
        m_image.frameStartsSinceRestore = 0;
        m_restoreAnchorPending = false;

        // Flush stale ring buffer data from previous session
        ClearStream(PKC_STREAM_BPLPT);
        ClearStream(PKC_STREAM_SPRPT);
        ClearAudioTrace();
        ClearStream(PKC_STREAM_BLIT);
        ClearBlitterVisMap();
        ClearStream(PKC_STREAM_DISK_DMA);
        ClearStream(PKC_STREAM_IDLE);
        ClearStream(PKC_STREAM_COPPER);
        ClearStream(PKC_STREAM_REG_WRITE);
        ClearStream(PKC_STREAM_CPU_TRACE);

        InitAudio();

        return true;
    }

    return false;
}

bool AmigaEmulator::LoadUaeConfig(const std::string& configPath)
{
    if (!m_coreLoaded)
        return false;
    for (bool& hd : m_floppyHdDisk)
        hd = false;

    if (!std::filesystem::exists(configPath)) {
        core::Logger::Warn("Emulator: UAE config not found: {}", configPath);
        return false;
    }

    if (!TakeMachineDown())
        return false;

    m_totalFrameCount = 0;
    m_frameCountedEarly = false;
    ++m_sessionId; // frame numbering just rebased; see GetSessionId()
    ResetDemoPerformance();
    ClearInjectedMouseButtons();

    // Pass the .uae file directly to the core — PuAE natively parses UAE config files
    if (ConfigureMachine(configPath.c_str())) {
        m_gameLoaded = true;
        m_cdDriveInMachine = IsCdMachine();
        m_uaeConfigHasCdDrive = false; // StartHostMountProfile sets it after this returns
        ReapplyCoreDebugState();
        ApplyPortDevices(true);
        m_uaeConfigPath = configPath;
        m_uaeConfigChosenPath = configPath; // StartHostMountProfile corrects a generated one's

        ApplyCoreAvInfo();

        m_lastFrameTime = std::chrono::steady_clock::now();
        m_frameAccumulator = 0.0;
        m_image.frameStartCycle = 0;
        m_prevFrameStartCycle = 0;
        // Start every game with the vpos-0 capture OFF and nothing latched. Arming it is
        // Application::UpdateFrameHistory()'s decision, re-made every redraw, because the
        // capture is a real per-frame perturbation of the running machine and not merely a
        // cost - see SetStateCaptureEnabled(). Told to the core explicitly rather than
        // assumed: a first load never goes through UnloadCore(), so the core would otherwise
        // keep whatever the previous session left armed.
        m_image.lastFrameStartStateSeq = 0;
        m_image.restorableStateRequested = false;
        m_image.stateCaptureArmed = false;
        if (m_coreHasFrameStartState)
            (void)m_core.KnobSet(PKC_KNOB_STATE_CAPTURE, 0, 0);
        m_image.frameStartsSinceRestore = 0;
        m_restoreAnchorPending = false;

        ClearStream(PKC_STREAM_BPLPT);
        ClearStream(PKC_STREAM_SPRPT);
        ClearAudioTrace();
        ClearStream(PKC_STREAM_BLIT);
        ClearBlitterVisMap();
        ClearStream(PKC_STREAM_DISK_DMA);
        ClearStream(PKC_STREAM_IDLE);
        ClearStream(PKC_STREAM_COPPER);
        ClearStream(PKC_STREAM_REG_WRITE);
        ClearStream(PKC_STREAM_CPU_TRACE);
        // The registry is a static in the core, so neither retro_unload_game nor the ReinitCore
        // that precedes a host-mount launch empties it. Without this, an F5 run through the 7474
        // /api/run path inherits the previous program's Bartman resources - pointers into memory
        // the new program now owns. LoadADF has always cleared it; this path had not.
        ClearDebugResources();
        ClearStream(PKC_STREAM_DEBUG_DRAW);

        InitAudio();

        core::Logger::Info("Emulator: Loaded UAE config: {}", configPath);
        return true;
    }

    return false;
}

void AmigaEmulator::ClearUaeConfig()
{
    m_uaeConfigPath.clear();
    m_uaeConfigChosenPath.clear();
}

std::string AmigaEmulator::GetUaeConfigName() const
{
    if (m_uaeConfigPath.empty() || m_uaeConfigChosenPath.empty())
        return {};
    return std::filesystem::path(m_uaeConfigChosenPath).stem().string();
}

void AmigaEmulator::SetCapsImgEnv()
{
    // The core resolves capsimg from retro_system_directory + "capsimg.so", but we
    // ship "capsimg.dylib" (and the system dir may be a custom kickstart folder).
    // Probe the likely locations and export the first that exists as an absolute
    // path; the core's load_capslib() honours ADM_CAPSIMG_PATH.
    namespace fs = std::filesystem;
    std::vector<fs::path> candidates;
#ifdef _WIN32
    // On Windows it is capsimg.dll.
    if (!m_systemDir.empty())
        candidates.emplace_back(fs::path(m_systemDir) / "capsimg.dll");
    candidates.emplace_back("./emulation/capsimg.dll");
#endif
    if (!m_systemDir.empty()) {
        candidates.emplace_back(fs::path(m_systemDir) / "capsimg.dylib");
        candidates.emplace_back(fs::path(m_systemDir) / "capsimg.so");
    }
    candidates.emplace_back("./emulation/capsimg.dylib");
    candidates.emplace_back("./emulation/capsimg.so");

    for (const auto& c : candidates) {
        std::error_code ec;
        if (fs::exists(c, ec)) {
            std::string abs = fs::absolute(c, ec).string();
            if (ec)
                abs = c.string();
#ifdef _WIN32
            _putenv_s("ADM_CAPSIMG_PATH", abs.c_str());
#else
            setenv("ADM_CAPSIMG_PATH", abs.c_str(), 1);
#endif
            return;
        }
    }
    core::Logger::Warn("Emulator: capsimg plugin not found; IPF copy protection will not run");
}

bool AmigaEmulator::RunBootBlock(const std::vector<uint8_t>& sector0,
                                 const std::vector<uint8_t>& sector1)
{
    constexpr size_t kAdfSize = 80u * 2u * 11u * 512u;

    // Load the template ADF and patch its bootblock (first two sectors).
    static const std::vector<std::string> kTemplatePaths = {
        "images/bootblock_template.adf",
        "../images/bootblock_template.adf",
        "../../images/bootblock_template.adf",
    };

    std::vector<uint8_t> adf;
    for (const auto& path : kTemplatePaths) {
        std::ifstream f(path, std::ios::binary);
        if (f.is_open()) {
            adf.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
            break;
        }
    }

    if (adf.size() < kAdfSize) {
        // Fallback: blank disk.
        adf.assign(kAdfSize, 0);
    }

    std::copy_n(sector0.begin(), std::min<size_t>(512, sector0.size()), adf.begin());
    std::copy_n(sector1.begin(), std::min<size_t>(512, sector1.size()), adf.begin() + 512);
    return LoadADF(adf, "adf");
}

bool AmigaEmulator::LoadADF(const std::vector<uint8_t>& adfData, const std::string& fileExt)
{
    if (!m_coreLoaded)
        return false;
    // DF0 boots this disk; the other drives are filled after the load, through InsertDisk.
    for (bool& hd : m_floppyHdDisk)
        hd = false;
    m_floppyHdDisk[0] = IsHdFloppyImage(adfData, fileExt);

    // For raw IPF images, point the core's CAPS plugin loader at our bundled
    // capsimg (it searches the system dir for "capsimg.so", but we ship
    // "capsimg.dylib"). The env override matches the ADM_DRIVEx_ENABLED pattern.
    if (fileExt == "ipf")
        SetCapsImgEnv();

    // Unload any previously loaded game first. PuAE opens the disk image itself
    // (need_fullpath) and keeps a handle on it; on Windows that handle can hold a
    // write lock on the temp path, so we must release it before rewriting the
    // same file below — otherwise the ofstream open fails with "permission denied".
    if (!TakeMachineDown())
        return false;

    // PUAE requires need_fullpath — write the image to a temp file. The extension
    // mirrors the source format; PuAE detects IPF by the "CAPS" magic regardless,
    // but a correct extension keeps zfile's format handling unambiguous.
    std::error_code tmpEc;
    auto tempDir = std::filesystem::temp_directory_path(tmpEc);
    if (tmpEc) {
        core::Logger::Error("Emulator: Failed to resolve temp directory: {}", tmpEc.message());
        return false;
    }
    // Make sure the directory actually exists and is writable before we rely on it.
    std::filesystem::create_directories(tempDir, tmpEc);
    m_tempAdfPath = (tempDir / ("adm_emulator_" + TempImageTag() + "." + fileExt)).string();

    // A previous session's file may have been chmod'ed read-only by PuAE's
    // write-protect handling; clear it or the open below fails with EACCES.
    ClearReadOnlyAttribute(m_tempAdfPath);
    std::ofstream ofs(m_tempAdfPath, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) {
        core::Logger::Error("Emulator: Failed to open temp disk image for writing: {} ({})",
                            m_tempAdfPath, std::strerror(errno));
        return false;
    }
    if (!ofs.write(reinterpret_cast<const char*>(adfData.data()), adfData.size())) {
        core::Logger::Error("Emulator: Failed to write temp disk image: {} ({})", m_tempAdfPath,
                            std::strerror(errno));
        return false;
    }
    ofs.close();
    if (ofs.fail()) {
        core::Logger::Error("Emulator: Failed to flush temp disk image: {} ({})", m_tempAdfPath,
                            std::strerror(errno));
        return false;
    }

    m_totalFrameCount = 0;
    m_frameCountedEarly = false;
    ++m_sessionId; // frame numbering just rebased; see GetSessionId()
    ResetDemoPerformance();
    ClearInjectedMouseButtons();
    m_driveLedState = false;
    m_driveActiveLatch = false;

    // Bartman debug support: (re)assert force-boot-rom before the machine boots so the uaelib
    // gate ($F0FF60) is installed when rtarea is set up during load.
    if (HasKnob(PKC_KNOB_FORCE_BOOT_ROM))
        (void)m_core.KnobSet(PKC_KNOB_FORCE_BOOT_ROM, 0, m_bartmanDebugEnabled ? 1 : 0);

    if (ConfigureMachine(m_tempAdfPath.c_str())) {
        m_gameLoaded = true;
        m_cdDriveInMachine = IsCdMachine();
        ReapplyCoreDebugState();
        ApplyPortDevices(true);

        ApplyCoreAvInfo();

        m_lastFrameTime = std::chrono::steady_clock::now();
        m_frameAccumulator = 0.0;
        m_image.frameStartCycle = 0;
        m_prevFrameStartCycle = 0;
        // Start every game with the vpos-0 capture OFF and nothing latched. Arming it is
        // Application::UpdateFrameHistory()'s decision, re-made every redraw, because the
        // capture is a real per-frame perturbation of the running machine and not merely a
        // cost - see SetStateCaptureEnabled(). Told to the core explicitly rather than
        // assumed: a first load never goes through UnloadCore(), so the core would otherwise
        // keep whatever the previous session left armed.
        m_image.lastFrameStartStateSeq = 0;
        m_image.restorableStateRequested = false;
        m_image.stateCaptureArmed = false;
        if (m_coreHasFrameStartState)
            (void)m_core.KnobSet(PKC_KNOB_STATE_CAPTURE, 0, 0);
        m_image.frameStartsSinceRestore = 0;
        m_restoreAnchorPending = false;

        // Flush stale ring buffer data from previous session
        ClearStream(PKC_STREAM_BPLPT);
        ClearStream(PKC_STREAM_SPRPT);
        ClearAudioTrace();
        ClearStream(PKC_STREAM_BLIT);
        ClearBlitterVisMap();
        ClearStream(PKC_STREAM_DISK_DMA);
        ClearStream(PKC_STREAM_IDLE);
        ClearStream(PKC_STREAM_COPPER);
        ClearStream(PKC_STREAM_REG_WRITE);
        ClearStream(PKC_STREAM_CPU_TRACE);
        ClearDebugResources();
        ClearStream(PKC_STREAM_DEBUG_DRAW);

        InitAudio();

        return true;
    }

    return false;
}

bool AmigaEmulator::RunExecutable(const std::vector<uint8_t>& exeData, const std::string& filename)
{
    std::vector<uint8_t> adfData = CreateBootableADF(exeData, filename);
    if (adfData.empty())
        return false;

    return LoadADF(adfData);
}

std::filesystem::path AmigaEmulator::NvramPath(const std::filesystem::path& saveDir, bool cdtv,
                                               const std::string& disc)
{
    const char* machine = cdtv ? "cdtv" : "cd32";
    if (!disc.empty())
        return saveDir / std::filesystem::u8path(disc + "." + machine + ".nvr");
    const auto nvram = saveDir / (std::string(machine) + ".nvr");
    // PuAE kept it under its own name: the machine's saved settings carry over, once.
    const auto puae = saveDir / (cdtv ? "puae_libretro_cdtv.nvr" : "puae_libretro.nvr");
    std::error_code ec;
    if (!std::filesystem::exists(nvram, ec) && std::filesystem::is_regular_file(puae, ec) &&
        std::filesystem::copy_file(puae, nvram, ec))
        core::Logger::Info("Emulator: carried PuAE's {} over to {}", puae.string(), nvram.string());
    return nvram;
}

bool AmigaEmulator::RunHostExecutable(const std::string& programPath, std::string& outError)
{
    outError.clear();
    if (!m_coreLoaded) {
        outError = "the core is not loaded";
        return false;
    }

    const auto started = std::chrono::steady_clock::now();
    if (m_hostLaunchWorkspacePath.empty()) {
        std::error_code ec;
        auto tempDirectory = std::filesystem::temp_directory_path(ec);
        if (ec) {
            outError = "unable to resolve temporary directory: " + ec.message();
            return false;
        }
        const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
        m_hostLaunchWorkspacePath =
            (tempDirectory /
             ("peekaboo_host_run_" + std::to_string(m_instanceId) + "_" + std::to_string(nonce)))
                .string();
    }

    auto launch = core::HostExecutableLauncher::Prepare(
        std::filesystem::path(programPath), std::filesystem::path(m_hostLaunchWorkspacePath),
        outError);
    if (!launch)
        return false;

    if (!StartHostMountProfile(launch->profile, outError))
        return false;

    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - started);
    core::Logger::Info("Emulator: host-launched '{}' from DH1 in {} ms",
                       launch->programPath.string(), elapsed.count());
    return true;
}

bool AmigaEmulator::StartConfiguredHostMounts(
    std::string& outError, const std::optional<std::filesystem::path>& baseConfig)
{
    return StartHostMountProfile(CreateLaunchProfile(baseConfig), outError);
}

core::EmulatorLaunchProfile
AmigaEmulator::CreateLaunchProfile(const std::optional<std::filesystem::path>& baseConfig) const
{
    auto profile = m_hostMountService.CreateConfiguredProfile(baseConfig);
    profile.modelId = GetAmigaModelInfo(m_currentModel).id;
    profile.cdImage = m_configuredCdImage;
    return profile;
}

std::optional<core::MachineConfig> AmigaEmulator::GetMachineConfig() const
{
    if (!m_coreLoaded || !m_gameLoaded || !HasMachineConfig())
        return std::nullopt;
    const auto machine = m_core.Snapshot<PkcMachine>(PKC_SNAP_MACHINE);
    if (!machine)
        return std::nullopt;
    static_assert(core::kMachineConfigValueCount == 10, "PkcMachine has ten values");
    const int values[core::kMachineConfigValueCount] = {
        machine->chipset_mask, machine->compatible,      machine->agnus_model, machine->agnus_size,
        machine->denise_model, machine->cpu_model,       machine->fpu_model,   machine->mmu_model,
        machine->mmu_ec,       machine->address_space_24};
    return core::ParseMachineConfig(values, core::kMachineConfigValueCount);
}

void AmigaEmulator::SetSerialPort(const core::SerialPortTarget& target)
{
    m_serialPort = target;
    m_serialPortSet = true;
    if (m_coreLoaded)
        ApplyHostPorts(false, true, false);
}

void AmigaEmulator::SetParallelOutput(const std::filesystem::path& path)
{
    m_parallelOutput = path;
    m_parallelOutputSet = true;
    if (m_coreLoaded)
        ApplyHostPorts(false, false, true);
}

void AmigaEmulator::SetMidiDevices(int outDevice, int inDevice)
{
    m_midiOutDevice = std::max(outDevice, -2);
    m_midiInDevice = std::max(inDevice, -1);
    m_midiDevicesSet = true;
    if (m_coreLoaded)
        ApplyHostPorts(true, false, false);
}

void AmigaEmulator::ApplyHostPorts(bool midi, bool serial, bool parallel)
{
    std::string lines;
    if (midi && m_coreMidi)
        lines += "peekaboo.midi.out=" + std::to_string(m_midiOutDevice) +
                 "\npeekaboo.midi.in=" + std::to_string(m_midiInDevice) + "\n";
    if (serial && m_coreHostPorts)
        lines += "peekaboo.serial.port=" + m_serialPort.ToCoreName() + "\n";
    if (parallel && m_coreHostPorts) {
        const auto path = m_parallelOutput.u8string();
        lines += "peekaboo.parallel.output=" +
                 std::string(reinterpret_cast<const char*>(path.c_str()), path.size()) + "\n";
    }
    if (lines.empty())
        return;
    if (const auto applied = m_core.ApplyConfig(lines); !applied)
        core::Logger::Warn("Emulator: the host ports: {}", applied.error());
}

std::optional<core::HostPortsStatus> AmigaEmulator::GetHostPortsStatus() const
{
    if (!m_coreLoaded || !HasSnapshot(PKC_SNAP_HOSTIO))
        return std::nullopt;
    std::vector<uint8_t> wire; // the core's struct, whatever its size
    if (!m_core.SnapshotBytes(PKC_SNAP_HOSTIO, 0, wire))
        return std::nullopt;
    const size_t known =
        std::min(wire.size(), static_cast<size_t>(core::kHostPortsStatusWireSizeMidi));
    return core::ParseHostPortsStatus(wire.data(), static_cast<int>(known));
}

bool AmigaEmulator::IsCdMachine() const
{
    return core::MachineRoms::IsCdMachine(GetAmigaModelInfo(m_currentModel).id);
}

bool AmigaEmulator::NeedsGeneratedConfig() const
{
    const auto& mounts = m_hostMountService.GetConfiguredMounts();
    return std::any_of(mounts.begin(), mounts.end(),
                       [](const auto& mount) { return mount.enabled; }) ||
           !m_configuredCdImage.empty() || IsCdMachine();
}

bool AmigaEmulator::StartHostMountProfile(const core::EmulatorLaunchProfile& profile,
                                          std::string& outError)
{
    outError.clear();
    if (!m_coreLoaded) {
        outError = "the core is not loaded";
        return false;
    }
    if (m_hostLaunchWorkspacePath.empty()) {
        std::error_code ec;
        const auto temporary = std::filesystem::temp_directory_path(ec);
        if (ec) {
            outError = "unable to resolve temporary directory: " + ec.message();
            return false;
        }
        const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
        m_hostLaunchWorkspacePath =
            (temporary /
             ("peekaboo_host_run_" + std::to_string(m_instanceId) + "_" + std::to_string(nonce)))
                .string();
    }

    std::filesystem::path configPath;
    core::EmulatorLaunchProfile effectiveProfile;
    auto launchProfile = profile;
    if (launchProfile.modelId.empty())
        launchProfile.modelId = GetAmigaModelInfo(m_currentModel).id;
    // The CD32 FMV module goes in here because every CD32 boots through this function
    // (NeedsGeneratedConfig), whoever built the profile. The setting decides, also for a profile
    // copied from the last launch's effective one (RecoverRestoredHostMount).
    launchProfile.cd32FmvRom.clear();
    if (m_cd32Fmv.enabled && core::TakesCd32Fmv(launchProfile.modelId)) {
        const auto lookup = FindCd32FmvRom();
        if (lookup.rom) {
            launchProfile.cd32FmvRom = lookup.rom->path;
            const auto rom = lookup.rom->path.generic_u8string();
            core::Logger::Info("CD32 FMV: the module is in, ROM '{}' ({})",
                               std::string(reinterpret_cast<const char*>(rom.data()), rom.size()),
                               lookup.rom->DisplayName());
        } else {
            core::Logger::Warn("CD32 FMV: {}; the CD32 starts without the module", lookup.problem);
        }
    }
    if (!m_hostMountService.PrepareLaunch(launchProfile, m_hostLaunchWorkspacePath, configPath,
                                          outError, &effectiveProfile))
        return false;

    // PuAE keeps filesystem process state across retro_load_game calls. ReinitCore is the
    // established stable cold-start path and is required whenever a generated mount profile is
    // applied, including repeated Bartman F5 runs.
    if (m_gameLoaded && !ReinitCore()) {
        outError = "unable to reinitialise the core for the host mount profile";
        m_hostMountService.MarkFailed(outError);
        return false;
    }
    if (!LoadUaeConfig(configPath.string())) {
        outError = "the core rejected the generated host-directory configuration";
        core::Logger::Error("Host mounts: the core rejected generated config '{}'",
                            configPath.string());
        m_hostMountService.MarkFailed(outError, false);
        return false;
    }
    core::Logger::Info("Host mounts: the core accepted generated config '{}'", configPath.string());
    // The generated file is Peekaboo's, not a .uae the user chose: that is its base, if any.
    m_uaeConfigChosenPath =
        launchProfile.baseUaeConfig ? launchProfile.baseUaeConfig->string() : std::string{};
    m_hostMountService.MarkEffective(effectiveProfile);
    m_cdDriveInMachine = !effectiveProfile.cdImage.empty() ||
                         core::MachineRoms::IsCdMachine(effectiveProfile.modelId.empty()
                                                            ? GetAmigaModelInfo(m_currentModel).id
                                                            : effectiveProfile.modelId);
    m_uaeConfigHasCdDrive = m_cdDriveInMachine;
    if (!HasSnapshot(PKC_SNAP_FILESYSTEM_UNITS) && !m_image.reportedAggregateHdFallback) {
        core::Logger::Warn("Host mounts: this core cannot confirm active filesystem units; "
                           "using generated-config state and aggregate HD activity");
        m_image.reportedAggregateHdFallback = true;
    }
    m_aggregateHdActivityLatch = 0;
    m_aggregateHdActivityCount = 0;
    return true;
}

// AmigaDOS caps a filename at 30 characters and reads ':' and '/' as path
// separators, so a name lifted straight out of a TOSEC archive
// ("3D Demo II (1992-12)(Anarchy)[TP#2].exe", 39 characters) is refused outright by
// adfFileOpen. Trim the stem rather than the tail so the extension survives.
static std::string ToAmigaFilename(const std::string& name)
{
    std::string base = name;
    const size_t slash = base.find_last_of("/\\");
    if (slash != std::string::npos)
        base = base.substr(slash + 1);

    for (char& ch : base) {
        if (ch == ':' || ch == '/' || ch == '\\' || ch == '"' ||
            static_cast<unsigned char>(ch) < 0x20)
            ch = '-';
    }

    // AmigaDOS accepts a trailing space and then nothing can address the file.
    while (!base.empty() && base.back() == ' ')
        base.pop_back();

    constexpr size_t kMaxNameLen = 30; // ADF_MAX_NAME_LEN
    if (base.size() > kMaxNameLen) {
        std::string ext;
        const size_t dot = base.find_last_of('.');
        if (dot != std::string::npos && dot > 0 && base.size() - dot <= 5)
            ext = base.substr(dot);
        std::string stem = base.substr(0, kMaxNameLen - ext.size());
        while (!stem.empty() && stem.back() == ' ')
            stem.pop_back();
        base = stem + ext;
    }

    return base.empty() ? std::string("Program") : base;
}

/*static*/ std::vector<uint8_t>
AmigaEmulator::CreateBootableADF(const std::vector<uint8_t>& exeData, const std::string& filename)
{
    const std::string amigaName = ToAmigaFilename(filename);

    // Try to load template from assets/run.adf
    // Check multiple paths relative to potential CWDs (executable dir, project root)
    const std::vector<std::string> templatePaths = {"assets/run.adf", "../assets/run.adf",
                                                    "../../assets/run.adf"};

    std::vector<uint8_t> diskData;
    bool loaded = false;

    for (const auto& path : templatePaths) {
        std::ifstream file(path, std::ios::binary);
        if (file.is_open()) {
            diskData.assign((std::istreambuf_iterator<char>(file)),
                            std::istreambuf_iterator<char>());
            loaded = true;
            core::Logger::Info("Emulator: Loaded run template from: {}", path);
            break;
        }
    }

    core::AdfHandler handler;
    // A scratch disk this function formats and fills itself. AdfHandler defaults to
    // write-protected, which is right for images the user opens and wrong for one
    // built here.
    handler.SetWriteProtected(false);
    bool mountSuccess = false;

    if (loaded && !diskData.empty()) {
        mountSuccess = handler.Mount(std::move(diskData));
        if (!mountSuccess) {
            core::Logger::Error("Emulator: Failed to mount run.adf template.");
        }
    }

    // Fallback to blank disk if template fails
    if (!mountSuccess) {
        core::Logger::Warn("Emulator: Template not found or invalid. Creating blank OFS disk.");
        diskData.resize(901120, 0);
        if (!handler.Mount(std::move(diskData))) {
            core::Logger::Error("Emulator: Failed to mount blank memory buffer.");
            return {};
        }
        if (!handler.Format("InstantRun", true)) {
            core::Logger::Error("Emulator: Failed to format memory disk.");
            return {};
        }
    }

    // Import executable to root
    if (!handler.ImportFile(0, amigaName, exeData)) {
        core::Logger::Error("Emulator: Failed to inject executable '{}'.", amigaName);
        return {};
    }

    // Handle S directory (find or create)
    auto tree = handler.GetFileTree();
    int32_t sSector = 0;

    // Look for existing 'S' directory
    for (const auto& node : tree.children) {
        if (node.name == "S" && node.isDir) {
            sSector = node.startSector;
            break;
        }
    }

    // If not found, create it
    if (sSector == 0) {
        if (!handler.CreateDirectory(0, "S")) {
            core::Logger::Error("Emulator: Failed to create S directory.");
            return {};
        }
        // Find it again to get sector
        tree = handler.GetFileTree();
        for (const auto& node : tree.children) {
            if (node.name == "S" && node.isDir) {
                sSector = node.startSector;
                break;
            }
        }
    }

    if (sSector == 0) {
        core::Logger::Error("Emulator: Could not find/create S directory sector.");
        return {};
    }

    // Check if startup-sequence exists in S and delete it (to avoid duplication/errors)
    const adm::core::FileNode* sNode = nullptr;
    // Helper to find S node in fresh tree is safer but we can just scan children of root since S is
    // at root
    for (const auto& node : tree.children) {
        if (node.startSector == sSector) {
            sNode = &node;
            break;
        }
    }

    if (sNode) {
        for (const auto& child : sNode->children) {
            if (child.name == "startup-sequence") {
                handler.DeleteFile(sSector, "startup-sequence");
                break;
            }
        }
    }

    // Create new startup-sequence. Quote the command unconditionally: nearly every
    // scene release carries spaces in its name, and unquoted, AmigaDOS runs the first
    // word and passes the rest as arguments.
    std::string startupContent = "\"" + amigaName + "\"\n";
    std::vector<uint8_t> startupData(startupContent.begin(), startupContent.end());

    if (!handler.ImportFile(sSector, "startup-sequence", startupData)) {
        core::Logger::Error("Emulator: Failed to create startup-sequence.");
        return {};
    }

    return handler.GetImageContent();
}

void AmigaEmulator::HarvestDiskEventsAndState()
{
    m_image.diskWriteEventCount = 0;
    if (HasStream(PKC_STREAM_DISK_WRITE)) {
        m_image.diskWriteEventCount =
            ReadFrameRing(PKC_STREAM_DISK_WRITE, m_diskWriteEventCache, kMaxDiskWriteEvents);
        m_image.diskWriteEventCount = std::min(
            m_image.diskWriteEventCount, kMaxDiskWriteEvents); // guard against ABI/version skew
        ClearStream(PKC_STREAM_DISK_WRITE);
    }
    // The disk DMA ring is deliberately NOT drained per frame: it is a session log,
    // and its payload arena must stay addressable until the profiler has copied the
    // bytes out. Events carry a monotonic seq, so the profiler dedups on that and
    // the ring is only rewound by an explicit clear (start / disk change / reset).
    m_image.diskDmaEventCount = 0;
    if (HasStream(PKC_STREAM_DISK_DMA)) {
        const int n = ReadFrameRing(PKC_STREAM_DISK_DMA, m_diskDmaEventCache, kMaxDiskDmaEvents);
        m_image.diskDmaEventCount = std::clamp(n, 0, kMaxDiskDmaEvents); // guard ABI/version skew
    }
    PollDiskState();
}

// Fetches the Paula channel trace and filters it to the CCK window [winLo, winHi).
void AmigaEmulator::HarvestAudioTrace(bool doFilter, uint32_t winLo, uint32_t winHi)
{
    SyncAudioTraceEnabled();
    if (AudioTraceWanted() && HasStream(PKC_STREAM_AUDIO)) {
        for (int ch = 0; ch < kAudioChannels; ++ch) {
            if (m_audioTrace[ch].size() < static_cast<size_t>(kMaxAudioSamples))
                m_audioTrace[ch].resize(kMaxAudioSamples);
            int rawCount = ReadFrameRing(PKC_STREAM_AUDIO, m_audioTrace[ch].data(),
                                         kMaxAudioSamples, nullptr, static_cast<uint32_t>(ch));
            rawCount = std::min(rawCount, kMaxAudioSamples); // guard against ABI/version skew
            if (rawCount < 0)
                rawCount = 0;
            if (doFilter) {
                int n = 0;
                for (int i = 0; i < rawCount; i++) {
                    uint32_t cyc = m_audioTrace[ch][i].cycle;
                    if (cyc >= winLo && cyc < winHi)
                        m_audioTrace[ch][n++] = m_audioTrace[ch][i];
                }
                m_image.audioTraceCount[ch] = n;
            } else {
                m_image.audioTraceCount[ch] = rawCount;
            }
        }
    } else {
        for (int ch = 0; ch < kAudioChannels; ++ch)
            m_image.audioTraceCount[ch] = 0;
    }
}

bool AmigaEmulator::RunOneRetroFrame(bool countFrame, bool presentFrame, bool harvestFrame,
                                     uint32_t runFlags)
{
    if (m_image.cpuTestOn)
        return false; // the CPU test mode has the memory map: no frame may run
    ++m_totalRunCount;
    m_lastRunFieldCck = 0; // set below if this run ends a field that can be measured

    m_prevFrameStartCycle = m_image.frameStartCycle;

    // Before the frame, not after: the guest can sample /WPRO at any point inside
    // retro_run(), so the flag has to be right going in.
    AssertFloppyWriteProtect();

    // Held silence: not every way of starting a machine passes ReapplyCoreDebugState(), and a
    // fresh core comes up with all four voices on.
    if (m_forceSilent && HasKnob(PKC_KNOB_AUDIO_CHANNEL_MASK)) {
        if (const auto mask = m_core.KnobGet(PKC_KNOB_AUDIO_CHANNEL_MASK); mask && *mask != 0)
            (void)m_core.KnobSet(PKC_KNOB_AUDIO_CHANNEL_MASK, 0, 0);
    }

    // DMA recording is switched between runs, never during one, so its state now holds for
    // the whole run. See IsDmaRecordWholeFrame().
    const bool dmaRecording = GetDebugDma() != 0;
    if (!dmaRecording)
        m_dmaFrameArmedFromStart = false;

    PushCoreOptionsIfChanged();

    // A finished Copper step holds the Copper only while the machine stands still: run()
    // releases it, and this is the one place the core runs, so that covers every path - a
    // resume, a step, a frame-history replay or scrub.

    auto frameStart = std::chrono::steady_clock::now();
    m_acceptVideoRefresh = presentFrame;
    const uint64_t frameIndex = m_totalFrameCount;
    PrepareFrameInput();
    PushFrameInput();
    // An ArmDebugTrace since the last run makes this one resume over the debugger's stop.
    if (m_image.stepOverNextRun) {
        runFlags |= PKC_RUN_STEP_OVER;
        m_image.stepOverNextRun = false;
    }
    // Resuming over a stop clears the core's break flag before it runs.
    if (runFlags & PKC_RUN_STEP_OVER)
        m_image.coreBreakPending = false;
    const auto stop = m_core.RunFrame(runFlags);
    m_image.machineBuilt = true;
    if (!m_image.armedOnceBuilt)
        ArmOnceMachineBuilt();
    if (stop)
        TakeStop(*stop);
    // The core takes all the mouse motion it is given.
    if (m_core)
        m_mouseDeltaX = m_mouseDeltaY = 0;
    // The picture, then the sound: the order retro_run handed them over in, at its end. Inside
    // the timed window and before presentation is switched back on, as the callbacks were.
    // The lamps and the picture's shape changed inside the run, before the picture was handed
    // over: take them first.
    DrainCoreEvents();
    if (stop) {
        DeliverCoreFrame();
        DeliverCoreAudio();
    }
    m_acceptVideoRefresh = true;
    auto frameEnd = std::chrono::steady_clock::now();
    if (m_image.tapIrq || m_image.tapRegs)
        PumpEventTaps(frameIndex);
    if (m_image.tapCd || m_image.tapBus)
        PumpCdBusTaps(frameIndex);

    // A bounded one-shot returns directly from the CPU dispatch loop at an arbitrary
    // point in the chipset frame. adm_redraw_frame() swaps PUAE's live drawing buffers
    // and calls draw_frame(); that is only safe for debugger-staged stops and can
    // dereference incomplete drawing state after a direct pre-instruction stop.
    bool boundedOneShotStop = false;
    if (HasOneShotBreakpoint()) {
        const auto status = static_cast<OneShotBreakpointStatus>(m_image.oneShotStatus);
        boundedOneShotStop = status == OneShotBreakpointStatus::Hit ||
                             status == OneShotBreakpointStatus::BudgetExpired;
    }
    // A reverse-execution stop (patch 1530) returns from the same place, before an instruction.
    if (!boundedOneShotStop && m_image.revStopHit)
        boundedOneShotStop = true;

    DrainSerialOutput();
    PollHostMountActivity();

    float coreMs = std::chrono::duration<float, std::milli>(frameEnd - frameStart).count();
    m_lastCoreMs = coreMs;

    // The frame-start cycle anchor the core stamped inside the run.
    if (const auto start = m_core.Snapshot<PkcFrameStart>(PKC_SNAP_FRAME_START))
        m_image.frameStartCycle = start->cycle;

    // A real frame boundary occurred if the vsync anchor was stamped during this run, which
    // run() reports. Not "the anchor moved", the obvious test and what this used to do: the
    // anchor is a cycle count, and cycle counts are restored with the save state, so re-running
    // the same frame from the same restored state stamps the *same* anchor every time. Restore
    // frame N-1 and re-run N twice in a row and the second run reported no boundary crossed,
    // marked a whole frame partial, and failed the seek with "did not re-run cleanly" -
    // reproducible in Peekaboo by seeking to the frame the playhead is already parked on.
    // Timeline playback restores a state every frame, so this path runs constantly.
    const bool frameBoundaryCrossed = stop && stop->frame_ended != 0;
    // A restored machine that has not crossed a frame start of its own: the core's anchor
    // (not in a save state) still names the timeline that was left. Its frame began where the
    // restore put it.
    if (m_restoreAnchorPending) {
        if (frameBoundaryCrossed)
            m_restoreAnchorPending = false;
        else
            m_image.frameStartCycle = m_restoreAnchor;
    }

    // Frame length in colour clocks, straight from the core's vpos=0 anchor. A PAL frame is
    // 312 lines x 227 CCK = 70,824 (71,051 for a long frame). This is the ground truth for
    // whether the emulated machine is really running short frames or whether the audio the core
    // produced per frame is simply wrong.
    m_diagRetroRunCalls.fetch_add(1, std::memory_order_relaxed);
    if (frameBoundaryCrossed) {
        m_diagFrameBoundaries.fetch_add(1, std::memory_order_relaxed);
        if (m_prevFrameStartCycle != 0 && m_image.frameStartCycle > m_prevFrameStartCycle) {
            const uint32_t cck = m_image.frameStartCycle - m_prevFrameStartCycle;
            m_diagFrameCckTotal.fetch_add(cck, std::memory_order_relaxed);
            m_diagFrameCckCount.fetch_add(1, std::memory_order_relaxed);
            uint32_t prevMin = m_diagFrameCckMin.load(std::memory_order_relaxed);
            while (cck < prevMin && !m_diagFrameCckMin.compare_exchange_weak(
                                        prevMin, cck, std::memory_order_relaxed)) {
            }
            uint32_t prevMax = m_diagFrameCckMax.load(std::memory_order_relaxed);
            while (cck > prevMax && !m_diagFrameCckMax.compare_exchange_weak(
                                        prevMax, cck, std::memory_order_relaxed)) {
            }
            NoteFrameLength(cck);
            m_lastRunFieldCck = cck;
        }
    }

    if (frameBoundaryCrossed)
        UpdateDemoPerformance(m_prevFrameStartCycle, m_image.frameStartCycle);

    // Each frame is counted once. A run that a breakpoint stops partway through a frame counts
    // it at the stop, so the stop reports the frame it is in, and the boundary that later ends
    // that frame does not count it again: it used to, and a stop advanced the count by 2 while
    // the program saw one frame.
    // The first run after a native core's load counts a stop partway through the frame the same
    // way, even a step's or a replay's: that load ran on to the frame end itself, so the run
    // reports none and the stop would name the frame before (core-api.md F54). PuAE applies a
    // load inside its next run, which reports the frame end, so its count never takes this path.
    const bool countLoadedFrame = m_loadRanOn && stop && !frameBoundaryCrossed;
    m_loadRanOn = false;
    if (frameBoundaryCrossed) {
        if (!m_frameCountedEarly)
            m_totalFrameCount++;
        m_frameCountedEarly = false;
    } else if ((countFrame || countLoadedFrame) && !m_frameCountedEarly) {
        m_totalFrameCount++;
        m_frameCountedEarly = true;
    }

    if (frameBoundaryCrossed)
        ++m_image.frameStartsSinceRestore;
    if (frameBoundaryCrossed) {
        // The frame that just ended was recorded whole only if recording was on when it began
        // and stayed on; the one that just began, if it is on now.
        m_dmaRecordWholeFrame = (dmaRecording && m_dmaFrameArmedFromStart) ? m_totalFrameCount : 0;
        m_dmaFrameArmedFromStart = dmaRecording;
    }

    // After the frame count has moved, so each hit's frame maps onto the host's count.
    DrainMemwatchLog();
    DrainGuestDebugEvents();
    DrainFrameTiming();

    // Close the frame's digest where the frame counter turns over, which is ahead of both
    // paths that fire m_onFrameComplete - so a consumer reading it from that callback is
    // reading the frame it was just told about.
    if (m_frameDigestEnabled && (countFrame || frameBoundaryCrossed)) {
        m_lastFrameDigest.video = m_videoDigestPending;
        m_lastFrameDigest.audio = m_audioDigestPending.Hash();
        m_lastFrameDigest.audioSamples = m_audioDigestPending.Frames();
        m_videoDigestPending = 0;
        m_audioDigestPending.Reset();

        // The stable-picture stop: a frame that delivered no picture neither extends nor
        // breaks the run.
        if (m_stableStopFrames > 0 && m_lastFrameDigest.video != 0) {
            if (m_stableHavePrev && m_lastFrameDigest.video == m_stablePrev)
                ++m_stableRun;
            else
                m_stableRun = 1;
            m_stablePrev = m_lastFrameDigest.video;
            m_stableHavePrev = true;
            if (m_stableRun >= m_stableStopFrames) {
                m_stableStopFrames = 0;
                m_stableStopHit = true;
                m_image.hostBreakPending = true;
            }
        }
    }

    if (m_injectedMouseLeft && m_totalFrameCount >= m_injectedMouseLeftReleaseFrame) {
        m_injectedMouseLeft = false;
        m_injectedMouseLeftReleaseFrame = 0;
    }
    if (m_injectedMouseRight && m_totalFrameCount >= m_injectedMouseRightReleaseFrame) {
        m_injectedMouseRight = false;
        m_injectedMouseRightReleaseFrame = 0;
    }
    // After the releases, so a click starting on the frame another one ends is not cut short.
    ApplyDueScheduledInput();
    ClearExpiredInjectedKeys();

    if (countFrame) {
        // Rolling 1-second FPS
        m_fpsFrameCount++;
        float fpsElapsed = std::chrono::duration<float>(frameEnd - m_fpsTimer).count();
        if (fpsElapsed >= 1.0f) {
            m_rollingFps = m_fpsFrameCount / fpsElapsed;
            m_fpsFrameCount = 0;
            m_fpsTimer = frameEnd;
        }

        // Push sample into circular buffer
        m_perfHistory[m_perfHistoryHead] = {coreMs, m_rollingFps};
        m_perfHistoryHead = (m_perfHistoryHead + 1) % kPerfHistorySize;
        if (m_perfHistoryCount < kPerfHistorySize)
            ++m_perfHistoryCount;
    }

    // An intermediate completed frame cannot be observed before the next retro_run(). Keep all
    // emulation-facing bookkeeping above and disk state below, but defer large debug-ring copies
    // until the final catch-up frame. A mid-frame return is always harvested in full, and so is
    // every frame of a composed film: its composer draws each frame from that frame's own logs
    // (the Exocet video's palette strip, sprites and blitter fill), the catch-up ones included.
    const bool composingFilm = m_videoCompose && IsVideoRecording();
    // A waveform capture takes every frame's CPU trace and register log, as harvest-every-frame
    // does.
    const bool harvestAll = m_harvestEveryFrame || IsWaveformActive();
    if (!harvestFrame && frameBoundaryCrossed && !composingFilm && !harvestAll) {
        HarvestDiskEventsAndState();
        // This return skips the block that recomputes m_partialFrame, so clear it here: a
        // boundary was crossed, which is the definition of a whole frame. Left stale from
        // an earlier breakpoint stop it would tell the recorder to skip a perfectly good
        // frame, and a skipped frame is the hole this hook exists to close.
        m_partialFrame = false;
        // A composed film draws each frame's scopes, the catch-up frames' too: their samples
        // are gone once the next retro_run() starts.
        if (m_audioTraceForCapture && IsVideoRecording())
            HarvestAudioTrace(true, m_prevFrameStartCycle, m_image.frameStartCycle);
        // An intermediate catch-up frame is still a whole frame, and the frame-history
        // recorder has to see it: this is the only moment its machine state can be
        // serialized before the next retro_run() overwrites it.
        if (m_onFrameComplete && !m_frameCallbacksMuted)
            m_onFrameComplete(m_totalFrameCount);
        if (m_frameObserver && !m_frameCallbacksMuted)
            m_frameObserver(m_totalFrameCount);
        WriteCapturedFrame();
        return true;
    }

    // Suppressed presentation is only requested for expected whole intermediate frames. If a
    // breakpoint stopped the core early, redraw its buffered partial image before returning.
    if (!presentFrame && !frameBoundaryCrossed && !boundedOneShotStop && m_coreCanRedraw)
        (void)RedrawCoreFrame();

    // Determine the CCK window the harvested events are filtered to.
    //  - Normal frame boundary crossed: the just-completed whole frame [prevStart, start).
    //  - retro_run() stopped early (a breakpoint fired mid-frame, so no vpos==0 crossing):
    //    the partial frame so far, [frameStart, breakCycle]. Every event carries an absolute
    //    CCK stamp, so clipping is just a range change. (Pause / Step-Frame always cross a
    //    boundary, so they keep showing whole frames — only breakpoints land here.)
    bool doFilter = frameBoundaryCrossed;
    uint32_t winLo = m_prevFrameStartCycle;
    uint32_t winHi = m_image.frameStartCycle;
    m_partialFrame = false;
    if (!frameBoundaryCrossed && m_image.frameStartCycle != 0) {
        uint32_t nowCycle = 0;
        int bvpos = 0, bhpos = 0;
        if (const auto beam = m_core.Snapshot<PkcBeam>(PKC_SNAP_BEAM)) {
            nowCycle = beam->cycle;
            bvpos = beam->vpos;
            bhpos = beam->hpos;
        }
        if (nowCycle > m_image.frameStartCycle) {
            winLo = m_image.frameStartCycle;
            winHi = nowCycle + 1; // inclusive of the break cycle
            doFilter = true;
            m_partialFrame = true;
            m_breakCycle = nowCycle;
            m_breakVpos = bvpos;
            m_breakHpos = bhpos;
        }
    }

    // The rest of this harvest is pure UI-feed data for the debugger windows (bplpt/sprpt/blit/
    // copper/reg-write/CPU-trace) - nothing else in the emulator reads it. Skipped while turbo
    // is suppressing it (see SetDebugHarvestSuppressed): none of it is meaningful while the
    // machine is running flat out, so fetching/filtering it every host frame is cost paid for
    // nobody to look at.
    if (m_debugHarvestSuppressed && !harvestAll) {
        m_image.bplptEventCount = 0;
        m_image.sprptEventCount = 0;
        m_image.blitEventCount = 0;
        m_image.blitVisSpanCount = 0;
        m_image.idleEventCount = 0;
        for (int ch = 0; ch < kAudioChannels; ++ch)
            m_image.audioTraceCount[ch] = 0;
        m_image.copperExecEventCount = 0;
        m_image.copperExecOverflow = false;
        m_image.regWriteEventCount = 0;
        m_image.regWriteOverflow = false;
        m_image.cpuTraceCount = 0;
        m_image.cpuTraceOverflow = false;
    } else {
        // Fetch and CCK-window-filter bplpt events
        {
            int rawCount = ReadFrameRing(PKC_STREAM_BPLPT, m_bplptEvents, kMaxBplptEvents);
            rawCount = std::min(rawCount, kMaxBplptEvents); // guard against ABI/version skew
            if (doFilter) {
                int n = 0;
                for (int i = 0; i < rawCount; i++) {
                    uint32_t cyc = m_bplptEvents[i].cycle;
                    if (cyc >= winLo && cyc < winHi)
                        m_bplptEvents[n++] = m_bplptEvents[i];
                }
                m_image.bplptEventCount = n;
            } else {
                m_image.bplptEventCount = rawCount;
            }
        }

        // Fetch and CCK-window-filter sprpt events. The adapter joins each pointer write to the
        // colours at it.
        {
            int rawCount = ReadFrameRing(PKC_STREAM_SPRPT, m_sprptEvents, kMaxSprptEvents);
            rawCount = std::min(rawCount, kMaxSprptEvents); // guard against ABI/version skew

            if (doFilter) {
                int n = 0;
                for (int i = 0; i < rawCount; i++) {
                    uint32_t cyc = m_sprptEvents[i].cycle;
                    if (cyc >= winLo && cyc < winHi)
                        m_sprptEvents[n++] = m_sprptEvents[i];
                }
                m_image.sprptEventCount = n;
            } else {
                m_image.sprptEventCount = rawCount;
            }
        }

        // Fetch and CCK-window-filter blit events
        {
            int rawCount = ReadFrameRing(PKC_STREAM_BLIT, m_blitEvents, kMaxBlitEvents);
            rawCount = std::min(rawCount, kMaxBlitEvents); // guard against ABI/version skew
            if (doFilter) {
                int n = 0;
                for (int i = 0; i < rawCount; i++) {
                    uint32_t cyc = m_blitEvents[i].start_cycle;
                    if (cyc >= winLo && cyc < winHi)
                        m_blitEvents[n++] = m_blitEvents[i];
                }
                m_image.blitEventCount = n;
            } else {
                m_image.blitEventCount = rawCount;
            }
        }

        // Fetch blitter-vis provenance spans. Unlike the event rings these describe the whole
        // frame that was just drawn, so there is no CCK window to filter them against.
        if (m_image.blitVisEnabled && HasStream(PKC_STREAM_BLIT_VIS) &&
            !m_image.blitVisSpans.empty()) {
            int rawCount =
                ReadFrameRing(PKC_STREAM_BLIT_VIS, m_image.blitVisSpans.data(), kMaxBlitVisSpans);
            m_image.blitVisSpanCount =
                std::min(rawCount, kMaxBlitVisSpans); // guard against ABI skew
        } else {
            m_image.blitVisSpanCount = 0;
        }

        // Fetch and CCK-window-filter idle-region events (Bartman debug_start_idle/stop_idle).
        // Optional: only present when the loaded core exports idle profiling. A start/stop pair can
        // straddle the frame boundary (idle usually brackets the vblank wait), so the scrubber
        // pairs the windowed events and treats a lone start/stop as running to the frame edge.
        if (HasStream(PKC_STREAM_IDLE)) {
            int rawCount = ReadFrameRing(PKC_STREAM_IDLE, m_idleEvents, kMaxIdleEvents);
            rawCount = std::min(rawCount, kMaxIdleEvents); // guard against ABI/version skew
            if (doFilter) {
                int n = 0;
                for (int i = 0; i < rawCount; i++) {
                    uint32_t cyc = m_idleEvents[i].cycle;
                    if (cyc >= winLo && cyc < winHi)
                        m_idleEvents[n++] = m_idleEvents[i];
                }
                m_image.idleEventCount = n;
            } else {
                m_image.idleEventCount = rawCount;
            }
        } else {
            m_image.idleEventCount = 0;
        }

        // Fetch and CCK-window-filter the Paula channel trace. Same window as every other event
        // source, so the scopes line up with the frame scrubber playhead instead of drifting.
        HarvestAudioTrace(doFilter, winLo, winHi);

        // Fetch and CCK-window-filter copper events
        {
            bool overflow = false;
            int rawCount = ReadFrameRing(PKC_STREAM_COPPER, m_copperExecEvents,
                                         kMaxCopperExecEvents, &overflow);
            rawCount = std::min(rawCount, kMaxCopperExecEvents); // guard against ABI/version skew
            if (doFilter) {
                int n = 0;
                for (int i = 0; i < rawCount; i++) {
                    uint32_t cyc = m_copperExecEvents[i].absolute_cycle;
                    if (cyc >= winLo && cyc < winHi)
                        m_copperExecEvents[n++] = m_copperExecEvents[i];
                }
                m_image.copperExecEventCount = n;
            } else {
                m_image.copperExecEventCount = rawCount;
            }
            m_image.copperExecOverflow = overflow;
        }

        // Fetch and CCK-window-filter custom-register writes. Optional export: a core predating
        // the register-log patch leaves the pointer null and the log simply stays empty.
        if (HasStream(PKC_STREAM_REG_WRITE)) {
            bool overflow = false;
            if (m_image.regWriteEvents.empty())
                m_image.regWriteEvents.resize(kMaxRegWriteEvents);
            int rawCount = ReadFrameRing(PKC_STREAM_REG_WRITE, m_image.regWriteEvents.data(),
                                         kMaxRegWriteEvents, &overflow);
            rawCount = std::min(rawCount, kMaxRegWriteEvents); // guard against ABI/version skew
            if (doFilter) {
                int n = 0;
                for (int i = 0; i < rawCount; i++) {
                    uint32_t cyc = m_image.regWriteEvents[i].absolute_cycle;
                    if (cyc >= winLo && cyc < winHi)
                        m_image.regWriteEvents[n++] = m_image.regWriteEvents[i];
                }
                m_image.regWriteEventCount = n;
            } else {
                m_image.regWriteEventCount = rawCount;
            }
            m_image.regWriteOverflow = overflow;
        } else {
            m_image.regWriteEventCount = 0;
            m_image.regWriteOverflow = false;
        }

        // Fetch and CCK-window-filter CPU trace
        {
            bool overflow = false;
            // Index 1 is the exact completed hardware frame; index 0 the whole ring, filtered.
            const bool exactCompletedFrame = frameBoundaryCrossed;
            int rawCount = ReadFrameRing(PKC_STREAM_CPU_TRACE, m_cpuTrace, kMaxCpuTraceEntries,
                                         &overflow, exactCompletedFrame ? 1u : 0u);
            rawCount = std::min(rawCount, kMaxCpuTraceEntries); // guard against ABI/version skew
            if (doFilter && !exactCompletedFrame) {
                int n = 0;
                for (int i = 0; i < rawCount; i++) {
                    uint32_t cyc = m_cpuTrace[i].absolute_cycle;
                    if (cyc >= winLo && cyc < winHi)
                        m_cpuTrace[n++] = m_cpuTrace[i];
                }
                m_image.cpuTraceCount = n;
            } else {
                m_image.cpuTraceCount = rawCount;
            }
            m_image.cpuTraceOverflow = overflow;
        }

    } // !m_debugHarvestSuppressed

    HarvestDiskEventsAndState();

    // Whole frames only. A mid-frame breakpoint stop is not a state anything can seek to;
    // the RunForStep() that carries the frame to its boundary fires this instead.
    const bool frameCallbacks =
        (countFrame || frameBoundaryCrossed) && !m_partialFrame && !m_frameCallbacksMuted;
    // The waveform capture takes the record of the frame that just ended. Every frame that
    // crossed a boundary, a muted one aside (profile_state's side runs; the gap shows).
    if (frameBoundaryCrossed && !m_frameCallbacksMuted)
        PumpWaveform();
    if (m_onFrameComplete && frameCallbacks)
        m_onFrameComplete(m_totalFrameCount);
    if (m_frameObserver && frameCallbacks)
        m_frameObserver(m_totalFrameCount);

    // Whole frames only here too: a partial frame is the previous picture with a band of the
    // new one over it, which would show up in the film as a tear. After the frame hook, so a
    // composed picture shows what the hook recorded of this frame (the Exocet video's parts).
    // Whole frames only here too: a partial frame is the previous picture with a band of the
    // new one over it, which would show up in the film as a tear.
    if ((countFrame || frameBoundaryCrossed) && !m_partialFrame)
        WriteCapturedFrame();
    return frameBoundaryCrossed;
}

// The frame just completed, into the recording: called at every whole frame, the catch-up
// batch's intermediate ones included - each carries its sound into the film, so each needs its
// picture or the two drift apart. A frame the core did not draw again (a dupe: we answer
// RETRO_ENVIRONMENT_GET_CAN_DUPE yes) is the last picture again, for the same reason.
void AmigaEmulator::WriteCapturedFrame()
{
    if (!IsVideoRecording() || (!m_captureFramePending && m_captureFrameScratch.empty()))
        return;
    if (!m_captureFramePending)
        ++m_captureFramesRepeated;
    m_captureFramePending = false;
    bool written = false;
    if (m_videoCompose) {
        VideoCaptureOptions::ComposeSource source;
        source.rgba = m_captureFrameScratch.data();
        source.width = m_captureFrameWidth;
        source.height = m_captureFrameHeight;
        // Its shape now, not when the film started: a recording from a cold boot goes from
        // the Kickstart's screen to whatever mode the demo sets
        const double aspect = m_aspectRatio > 0.0f ? static_cast<double>(m_aspectRatio) : 4.0 / 3.0;
        core::AviRecorder::ChooseScale(m_captureFrameWidth, m_captureFrameHeight, aspect,
                                       source.scaleX, source.scaleY);
        if (!m_videoCompose(source, m_videoComposed)) {
            EndVideoCapture("The picture could not be composed.");
            return;
        }
        written = m_videoCapture->WriteVideoFrame(
            m_videoComposed.data(), m_videoCapture->OutputWidth(), m_videoCapture->OutputHeight());
    } else {
        // A mode change (hires to lores, interlace on) on an "auto" resolution: every later
        // frame would be refused and the picture freeze while the sound ran on. The film ends
        // here, kept, with the reason.
        if (m_captureFrameWidth != m_captureSourceWidth ||
            m_captureFrameHeight != m_captureSourceHeight) {
            EndVideoCapture(fmt::format("The picture changed size ({}x{} -> {}x{}); recording "
                                        "stopped.",
                                        m_captureSourceWidth, m_captureSourceHeight,
                                        m_captureFrameWidth, m_captureFrameHeight));
            return;
        }
        written = m_videoCapture->WriteVideoFrame(m_captureFrameScratch.data(), m_captureFrameWidth,
                                                  m_captureFrameHeight);
    }
    // Two refusals end the film: a full AVI, closed while every size in it is still valid,
    // and an FFmpeg encoder that has died, whose result says why.
    if (!written && m_videoCapture->IsFull()) {
        const uint32_t frames = m_videoCapture->FramesWritten();
        EndVideoCapture(fmt::format("Stopped at the 4 GB AVI limit after {} frames ({:.1f} s).",
                                    frames, m_targetFps > 0.0 ? frames / m_targetFps : 0.0));
    } else if (!written && m_videoCapture->HasFailed()) {
        EndVideoCapture("The recording stopped.");
    }
}

void AmigaEmulator::Update()
{
    if (!m_coreLoaded || !m_gameLoaded)
        return;

    // Time spent emulating, so a main-thread delivery gap can be attributed to emulation cost
    // rather than to host-side work elsewhere in the frame.
    const auto updateEntry = std::chrono::steady_clock::now();
    struct UpdateTimer
    {
        AmigaEmulator* self;
        std::chrono::steady_clock::time_point entry;
        ~UpdateTimer()
        {
            const double ms =
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - entry)
                    .count();
            const uint32_t us = static_cast<uint32_t>(ms * 1000.0);
            uint32_t prev = self->m_audioUpdateMaxUs.load(std::memory_order_relaxed);
            while (us > prev && !self->m_audioUpdateMaxUs.compare_exchange_weak(
                                    prev, us, std::memory_order_relaxed)) {
            }
            self->m_audioUpdateTotalUs.fetch_add(us, std::memory_order_relaxed);
            self->m_audioUpdateCount.fetch_add(1, std::memory_order_relaxed);
            if (ms > 40.0)
                self->m_audioUpdateSlow.fetch_add(1, std::memory_order_relaxed);
        }
    } updateTimer{this, updateEntry};

    auto now = std::chrono::steady_clock::now();
    double elapsed = std::chrono::duration<double>(now - m_lastFrameTime).count();
    m_lastFrameTime = now;

    // How far behind we are willing to catch up before declaring the time lost. Both limits below
    // used to be far tighter (100 ms, and a 2-frame accumulator collapsed to 1), which made any
    // host-side stall permanently delete the audio for it: a measured 200 ms delivery gap dropped
    // ~340 ms of audio in a 20 s capture, and no amount of buffering can cover samples that were
    // never generated. Catch-up frames are cheap — intermediate frames already skip presentation
    // via the presentFrame flag — so the bound only needs to stop a slow host spiralling.
    static constexpr double kMaxCatchUpFrames = 12.0;

    // The machine's live field rate, not the one it was configured with: a program that switches
    // a PAL machine to NTSC fields runs 59.3 of them a second, and paced at 49.92 makes 16% too
    // little sound, far past what the +-0.6% audio pace below can take up.
    const double frameDuration = 1.0 / (m_refreshHz > 1.0 ? m_refreshHz : m_targetFps);
    const double maxElapsed = kMaxCatchUpFrames * frameDuration;

    // Cap large time gaps (e.g. window was minimized) to avoid an unbounded burst of frames.
    if (elapsed > maxElapsed) {
        // Emulated time we are choosing never to run. The audio for it is never generated, so no
        // amount of host-side buffering can cover the resulting hole — count it as a distinct
        // cause from a ring-buffer underrun.
        RecordDiscardedEmulatedTime(elapsed - maxElapsed, 0);
        elapsed = maxElapsed;
    }

    // Hold the audio ring at its setpoint by running fractionally fast or slow (+-0.6%), as WinUAE
    // does. Only at normal speed with sound playing: turbo and mute drain the ring on purpose.
    m_audioPace = 1.0;
    if (m_audioInitialized && !m_isMuted && m_speedMultiplier == 1.0) {
        if (m_pushActive) {
            if (PushPlaying(now))
                m_audioPace =
                    m_audioCushion.PaceFactor(m_pushQueuedEma, m_audioCushion.PushSetpoint());
        } else if (m_audioPrimed.load(std::memory_order_acquire)) {
            m_audioPace =
                m_audioCushion.PaceFactor(m_audioRingLevelEma.load(std::memory_order_relaxed));
        }
    }
    // Follow the default output device, which miniaudio did by itself.
    if (m_pushActive && now - m_pushLastDeviceCheck > std::chrono::seconds(1)) {
        m_pushLastDeviceCheck = now;
        // closed: a failed reopen has no enumerator, so DefaultDeviceChanged says no
        if (!m_pushOut->IsOpen() || m_pushOut->DefaultDeviceChanged())
            ReopenPushOutput();
    }
    m_frameAccumulator += elapsed * m_speedMultiplier * m_audioPace;

    // Bound the backlog, but run it rather than discarding it. Collapsing to a single frame here
    // was the dominant source of audio holes after a stall.
    if (m_speedMultiplier <= 1.0 && m_frameAccumulator > kMaxCatchUpFrames * frameDuration) {
        RecordDiscardedEmulatedTime(m_frameAccumulator - kMaxCatchUpFrames * frameDuration, 1);
        m_frameAccumulator = kMaxCatchUpFrames * frameDuration;
    }

    int framesDue = static_cast<int>(m_frameAccumulator / frameDuration);
    // A run-until-frame target caps the batch: at warp speed the accumulator is worth tens of
    // frames, and running the whole batch sails past the target before anyone can look at it.
    bool capped = false;
    if (m_image.frameBreakTarget && m_image.frameBreakTarget <= m_totalFrameCount)
        m_image.frameBreakTarget = 0;
    uint64_t stopTarget = m_frameStopTarget > m_totalFrameCount ? m_frameStopTarget : 0;
    if (m_image.frameBreakTarget && (!stopTarget || m_image.frameBreakTarget < stopTarget))
        stopTarget = m_image.frameBreakTarget;
    if (stopTarget) {
        const uint64_t remaining = stopTarget - m_totalFrameCount;
        if (remaining < static_cast<uint64_t>(framesDue)) {
            framesDue = static_cast<int>(remaining);
            capped = true;
        }
    }
    // At turbo the accumulator isn't bounded above (the kMaxCatchUpFrames cap a few lines up
    // only applies at <=1x). Worse, this call happens once per host loop iteration no matter
    // what, so every emulated frame it runs is "free" against the fixed per-iteration cost
    // (ImGui frame build, window compositing, glfwSwapBuffers) that iteration pays regardless —
    // a big batch amortizes that fixed cost over many frames, a tiny one pays it almost per
    // frame. Measured: at content-dependent cost of ~5-6ms/frame and this app's fixed
    // per-iteration cost, an 8ms box only fits ~1-2 frames per call, so throughput collapsed to
    // roughly the fixed-cost-bound iteration rate instead of the CPU-bound retro_run() rate.
    // 32ms keeps most of that amortization (dozens of frames per call at this content's cost)
    // while still bounding worst-case blocking to a fraction of the ~660ms this cured — the
    // stall-recovery/steady-state-overload case that made turbo feel frozen in the first place.
    constexpr double kMaxBatchMs = 32.0;
    const auto batchStart = std::chrono::steady_clock::now();
    for (int frame = 0; frame < framesDue; ++frame) {
        bool finalFrame = (frame + 1 == framesDue);
        // Only the frame flagged final gets presented (see below), so the time box has to
        // promote its stop point to final rather than just breaking out of the loop, or the
        // display would freeze on screen while frames keep silently advancing underneath it.
        if (!finalFrame && m_speedMultiplier > 1.0) {
            const double elapsedMs = std::chrono::duration<double, std::milli>(
                                         std::chrono::steady_clock::now() - batchStart)
                                         .count();
            if (elapsedMs >= kMaxBatchMs)
                finalFrame = true;
        }
        // Older compatible cores without the redraw export keep their original presentation
        // cadence so a mid-frame breakpoint can never hide its last video callback.
        bool presentFrame = finalFrame || !m_coreCanRedraw;
        // Preferences' Frame Skip (F75): at normal speed the batch's own frame is shown one
        // time in two or three; the rest run whole and harvest, but aren't copied, uploaded or
        // filtered. Never a frame a run stops on, and never while a recording takes them all.
        if (presentFrame && finalFrame && m_coreCanRedraw) {
            const bool skipping = !capped && m_speedMultiplier == 1.0 && !IsVideoRecording();
            presentFrame = FrameSkipPresents(skipping ? FramesToSkip() : 0, m_framesSkipped);
        }
        const bool completed = RunOneRetroFrame(true, presentFrame, finalFrame);
        // The emulated time the run covered: the field's own length when it ended a measured one,
        // else a field at the current rate. A long field (a mode switch made a 131 ms one) holds
        // the next run back for the time its sound covers - the rest of its batch too, below -
        // and fields of any length leave the emulated clock on the wall clock. Clamped, so a
        // field that never ended can't stall the machine for its length.
        const double ran = m_lastRunFieldCck
                               ? std::clamp(m_lastRunFieldCck / ColourClockHz(), 1.0 / 300.0, 0.25)
                               : frameDuration;
        m_frameAccumulator -= ran;
        if (!completed || finalFrame)
            break;
        // A breakpoint can stop the core in a call that ALSO crossed a frame boundary - a
        // VBlank handler's first instruction runs just after vpos 0 - and that call reports the
        // frame complete. Running the batch's next frame then executed the instruction under
        // the breakpoint before anyone saw the stop, which was reported one instruction late
        // (1 stop in 10 on Kickstart's level-3 handler, 22 Nov 2026). Take the core's flag
        // here, keep it for IsDebugBreakPending(), and end the batch on the frame it stopped in.
        if (m_image.coreBreakPending) {
            m_image.coreBreakPending = false;
            m_image.coreBreakLatched = true;
            if (m_coreCanRedraw)
                (void)RedrawCoreFrame();
            break;
        }
        // A host break raised by a frame the batch did not expect to stop on: stop anyway, and
        // show the frame it stopped on, which the batch had not presented.
        if (m_image.hostBreakPending) {
            if (m_coreCanRedraw)
                (void)RedrawCoreFrame();
            break;
        }
        // A field long enough to cover the time the rest of the batch was for (a mode switch
        // made a 131 ms one) ends the batch on itself, shown as the breaks above are. The batch
        // was sized before any field ran; running on would make the next fields' sound ahead of
        // the clock, on top of the long field's, and the audio cushion cuts sound that far
        // ahead. Half a field of slack, so fields that merely alternate in length (interlace,
        // NTSC's long and short lines) never end a batch early.
        if (m_frameAccumulator < 0.5 * frameDuration) {
            if (m_coreCanRedraw)
                (void)RedrawCoreFrame();
            break;
        }
    }
    // Wall time we deliberately declined to spend, so it must not burst out on the next call.
    // A debt is kept: a long field the batch ran still holds the next run back.
    if (capped) {
        RecordDiscardedEmulatedTime(m_frameAccumulator, 2);
        m_frameAccumulator = std::min(m_frameAccumulator, 0.0);
    }
}

// The field rate the machine is running at: its crystal over the length of the frame that just
// ended, counted between two of the core's vpos-0 anchors. The frame's length follows the program,
// and a pace that doesn't follow it makes the wrong amount of sound: Super Street Fighter II
// Turbo's CD32 intro clears BEAMCON0's PAL bit, and its 263-line fields (59,832.5 colour clocks,
// 59.28 Hz) ran 49.92 a second - 16% of its sound never made, its picture slowed to match.
// WinUAE's vblank_hz, which the core hands over as PkcFrame::refresh_hz, is not this: after that
// switch it is worked out from the NTSC crystal on a PAL machine and a line count that wanders,
// 59.02 to 59.92 Hz, which is more than the +-0.6% audio pace can take up.
void AmigaEmulator::NoteFrameLength(uint32_t cck)
{
    // The mean of the last few fields, less any far from their median: one odd field is not a
    // rate. The machine coming up measured a 236,105-clock first field (15 Hz), and a reset or a
    // restore part-way through a frame cuts one short. A mean, not the median itself, because
    // fields mix: interlace alternates 313 and 312 lines, NTSC 227- and 228-clock lines, and
    // the game above runs mostly 71,051-clock fields with a 70,790 among them, where a median of
    // three paced 50.10 Hz against 49.93 and made 0.3% too much sound. A switch is blended in
    // over the window, 8 fields; PAL to NTSC (84%) is inside the band and blends.
    constexpr size_t kWindow = std::tuple_size_v<decltype(m_frameCckRecent)>;
    m_frameCckRecent[m_frameCckSeen % kWindow] = cck;
    ++m_frameCckSeen;
    const size_t n = std::min<size_t>(m_frameCckSeen, kWindow); // the first n are filled
    if (n < 3)
        return;
    std::array<uint32_t, kWindow> sorted = m_frameCckRecent;
    std::sort(sorted.begin(), sorted.begin() + static_cast<std::ptrdiff_t>(n));
    const double median = sorted[n / 2];
    double sum = 0.0;
    size_t used = 0;
    for (size_t i = 0; i < n; ++i) {
        if (sorted[i] >= median * 0.8 && sorted[i] <= median * 1.25) {
            sum += sorted[i];
            ++used;
        }
    }
    const double meanCck = sum / static_cast<double>(used); // the median itself is always used
    const double hz = ColourClockHz() / meanCck;
    // WinUAE's own bounds for a field rate.
    if (!(hz >= 10.0 && hz <= 300.0))
        return;
    m_refreshHz = hz;
    // Interlace alternates 49.92 and 50.08 Hz fields, so only a real change is told, and a program
    // that changes its frame every field is told once a second.
    const auto now = std::chrono::steady_clock::now();
    if (std::abs(hz - m_refreshHzLogged) >= 0.5 &&
        now - m_refreshHzLoggedAt >= std::chrono::seconds(1)) {
        core::Logger::Info("Emulator: field rate {:.3f} Hz ({:.0f} colour clocks a field; was "
                           "{:.3f})",
                           hz, meanCck, m_refreshHzLogged);
        m_refreshHzLogged = hz;
        m_refreshHzLoggedAt = now;
    }
}

void AmigaEmulator::RecordDiscardedEmulatedTime(double seconds, int site)
{
    if (seconds <= 0.0)
        return;
    m_audioTimeDiscardEvents.fetch_add(1, std::memory_order_relaxed);
    m_audioTimeDiscardedFrames.fetch_add(static_cast<uint64_t>(seconds * m_coreSampleRate),
                                         std::memory_order_relaxed);
    if (site >= 0 && site < 3)
        m_audioTimeDiscardBySite[site].fetch_add(1, std::memory_order_relaxed);
}

void AmigaEmulator::StepOneFrame(bool presentFrame)
{
    if (!m_coreLoaded || !m_gameLoaded)
        return;
    RunOneRetroFrame(true, presentFrame);
    m_lastFrameTime = std::chrono::steady_clock::now();
    m_frameAccumulator = 0.0;
}

void AmigaEmulator::RunForStep()
{
    if (!m_coreLoaded || !m_gameLoaded)
        return;
    RunOneRetroFrame(false);
}

void AmigaEmulator::RunToFrameEnd()
{
    if (!m_coreLoaded || !m_gameLoaded)
        return;
    // retro_run() returns at the next frame boundary (vpos==0) OR when a breakpoint stops
    // it early. To guarantee the partial frame completes, loop until a real boundary is
    // crossed, each run stepping over the instruction at any breakpoint we land on rather
    // than re-firing it forever. Capped so a pathological breakpoint (e.g. one that hits every
    // scanline) can't spin indefinitely.
    constexpr int kMaxIters = 600; // a PAL frame is ~313 lines; this comfortably clears one
    for (int i = 0; i < kMaxIters; ++i) {
        if (RunOneRetroFrame(false, true, true, PKC_RUN_STEP_OVER))
            break; // crossed a real frame boundary — the frame is complete
    }
    // Intermediate iterations latched debug-break-pending in the core; clear it so the next
    // Play/Resume doesn't immediately re-pause on a stale flag.
    m_image.coreBreakPending = false;
    m_image.coreBreakLatched = false;
    m_lastFrameTime = std::chrono::steady_clock::now();
    m_frameAccumulator = 0.0;
}

size_t AmigaEmulator::GetStateSize() const
{
    if (!m_coreLoaded || !m_gameLoaded)
        return 0;
    return m_core.StateSize().value_or(0);
}

std::vector<uint8_t> AmigaEmulator::SaveState() const
{
    if (!m_coreLoaded || !m_gameLoaded)
        return {};
    const size_t size = m_core.StateSize().value_or(0);
    if (size == 0)
        return {};
    std::vector<uint8_t> data(size);
    if (const auto saved = m_core.StateSave(data); !saved) {
        core::Logger::Error("Emulator: SaveState: {}", saved.error());
        return {};
    }
    return data;
}

bool AmigaEmulator::LoadState(const std::vector<uint8_t>& data) const
{
    if (!m_coreLoaded || !m_gameLoaded || data.empty())
        return false;
    // Note: we deliberately do NOT pre-check retro_serialize_size() against data.size().
    // PUAE computes that size from currprefs, which can still be stale immediately after
    // retro_load_game (before the first frame reconfigures memory), so the sizes legitimately
    // differ even for a compatible snapshot. retro_unserialize() uses the data's own length
    // and validates the state internally, returning false if it cannot apply it.
    if (const auto size = m_core.StateSize(); size && *size != data.size()) {
        core::Logger::Warn("Emulator: LoadState: state size differs (core reports {}, snapshot is "
                           "{}) — attempting restore anyway",
                           *size, data.size());
    }
    // A native core's load of a frame-start capture runs on to the stop that ended the frame
    // before, a few lines into the replayed one (core-api.md F31): what its rings record there is
    // the replayed frame's, so they are emptied before the load rather than after it.
    ClearCoreEventRings();
    if (!m_core.StateLoad(data))
        return false;
    ++m_stateRestoreCount;

    // The state carries the custom registers' write shadow, so PKC_SNAP_CUSTOM reads the
    // restored machine.
    m_image.frameStartsSinceRestore = 0;
    m_frameCountedEarly = false;
    m_loadRanOn = true;
    m_dmaRecordWholeFrame = 0;
    m_dmaFrameArmedFromStart = false;

    // The restore rewound the cycle counter, so the frame the machine runs next stamps its
    // events with cycles the timeline it left has already used. The core's event rings are
    // filtered by cycle window, not cleared per frame: left alone, the harvest takes the old
    // timeline's copies of the frame along with the re-run's (goto_frame logged a frame three
    // times over). Empty them, and start the next window where the restored machine stands -
    // the anchor from before the restore lies after it on a step back, and that window was
    // empty (rewind logged nothing). (The rings were emptied before the load, above.)
    uint32_t restoredAt = 0;
    if (HasSnapshot(PKC_SNAP_BEAM)) {
        PkcBeam beam{};
        if (const auto got = m_core.Snapshot<PkcBeam>(PKC_SNAP_BEAM))
            beam = *got;
        restoredAt = beam.cycle;
        const int vp = beam.vpos, hp = beam.hpos;
        // A frame-start state is on line 0, a few clocks in: the frame began hpos clocks before
        // it, where the vsync anchor is stamped. Measured from there, the re-run frame is a
        // whole frame long (the blitter log's bus share divides by it).
        if (vp == 0 && hp > 0 && static_cast<uint32_t>(hp) <= restoredAt)
            restoredAt -= static_cast<uint32_t>(hp);
        // Run on past line 0, the replayed frame began where the core's load says it did.
        constexpr uint32_t kLongFrameCck = 313u * 228u;
        if (vp > 0) {
            if (const auto start = m_core.Snapshot<PkcFrameStart>(PKC_SNAP_FRAME_START);
                start && start->cycle <= restoredAt && restoredAt - start->cycle < kLongFrameCck)
                restoredAt = start->cycle;
        }
    }
    m_image.frameStartCycle = m_prevFrameStartCycle = restoredAt;
    m_restoreAnchor = restoredAt;
    m_restoreAnchorPending = HasSnapshot(PKC_SNAP_BEAM);
    return true;
}

void AmigaEmulator::ClearCoreEventRings() const
{
    // The rings RunOneRetroFrame filters to a frame's cycle window. The CPU trace is read by
    // frame (adm_get_cpu_trace_frame) and the disk and interrupt logs by position, so they stay.
    static constexpr uint32_t kRings[] = {PKC_STREAM_BPLPT,  PKC_STREAM_SPRPT,
                                          PKC_STREAM_BLIT,   PKC_STREAM_IDLE,
                                          PKC_STREAM_COPPER, PKC_STREAM_REG_WRITE};
    for (const uint32_t kind : kRings)
        ClearStream(kind);
    ClearStream(PKC_STREAM_AUDIO);
    // The register tap reads that ring by position, which the clear put back to 0.
    if (HasStream(PKC_STREAM_REG_WRITE))
        m_image.tapRegPos = 0;
}

void AmigaEmulator::SetStateCaptureEnabled(bool enable)
{
    if (!m_coreHasFrameStartState)
        return;
    if (enable == m_image.stateCaptureArmed)
        return;
    (void)m_core.KnobSet(PKC_KNOB_STATE_CAPTURE, 0, enable ? 1 : 0);
    m_image.stateCaptureArmed = enable;
    // The reverse-execution PC ring goes with it: a position is only restorable while
    // frame-start states are being taken, and the ring verifies every landing.
    if (HasKnob(PKC_KNOB_REV_RING))
        (void)m_core.KnobSet(PKC_KNOB_REV_RING, 0, enable ? 1 : 0);
    // Disarming drops whatever the core was holding, so the next reader must not be able to
    // mistake the stale sequence for a fresh capture.
    if (!enable)
        m_image.lastFrameStartStateSeq = 0;
}

// The savestate the core took at the newest frame start, and the capture it belongs to.
bool AmigaEmulator::ReadFrameStartState(std::vector<uint8_t>& out, uint64_t& seq) const
{
    if (!m_core.SnapshotBytes(PKC_SNAP_FRAME_START_STATE, 0, out))
        return false;
    const auto start = m_core.Snapshot<PkcFrameStart>(PKC_SNAP_FRAME_START);
    if (!start)
        return false;
    seq = start->seq;
    return true;
}

bool AmigaEmulator::SaveStateForRestoreInto(std::vector<uint8_t>& out)
{
    if (!m_coreLoaded || !m_gameLoaded)
        return false;
    if (m_image.stateCaptureArmed && m_coreHasFrameStartState) {
        // resize() inside is a no-op once the buffer has the size: the core overwrites it all.
        if (uint64_t seq = 0; ReadFrameStartState(out, seq)) {
            m_image.lastFrameStartStateSeq = seq;
            m_lastRestoreStateFromCapture = true;
            return true;
        }
    }
    // Anything less usual - capture unarmed, nothing captured yet - goes the long way, which
    // also does that path's bookkeeping.
    bool fromCapture = false;
    out = SaveStateForRestore(&fromCapture);
    m_lastRestoreStateFromCapture = fromCapture;
    return !out.empty();
}

std::vector<uint8_t> AmigaEmulator::SaveStateForRestore(bool* fromFrameStart)
{
    if (fromFrameStart)
        *fromFrameStart = false;
    if (!m_coreLoaded || !m_gameLoaded)
        return {};
    // Latched only when the ask arrives with the capture unarmed, because that is the case
    // the arming policy got wrong: this caller is about to be handed a mid-field state, and
    // the next one should not be. An ask that the capture was already serving proves nothing
    // and must not latch - otherwise the timeline recorder, which asks once a frame, would
    // pin the capture on for the rest of the session the first time a debugger window opened.
    if (!m_image.stateCaptureArmed)
        m_image.restorableStateRequested = true;
    if (m_coreHasFrameStartState) {
        std::vector<uint8_t> out;
        if (uint64_t seq = 0; ReadFrameStartState(out, seq)) {
            m_image.lastFrameStartStateSeq = seq;
            if (fromFrameStart)
                *fromFrameStart = true;
            return out;
        }
        // Capture is compiled in but nothing has been taken yet - it is off, or no frame
        // boundary has gone past since it was turned on. Fall through rather than fail.
    }
    if (!m_warnedNoFrameStartCapture) {
        m_warnedNoFrameStartCapture = true;
        core::Logger::Warn(
            "Emulator: no vpos-0 save state available ({}); falling back to a mid-field "
            "serialize. Restoring it rewinds the chipset behind the CPU, so a program that "
            "races the beam may not resume cleanly.",
            m_coreHasFrameStartState ? "capture not armed yet" : "core predates the capture");
    }
    return SaveState();
}

uint32_t AmigaEmulator::AddDebuggerStop(const PkcStopCond& cond, std::string* error) const
{
    if (!m_coreLoaded || !m_gameLoaded || !HasDebuggerStops()) {
        if (error)
            *error = "no machine, or the core has no breakpoint nodes";
        return 0;
    }
    const auto id = m_core.StopAdd(cond);
    if (!id) {
        if (error)
            *error = id.error();
        return 0;
    }
    return *id;
}

bool AmigaEmulator::RemoveDebuggerStop(uint32_t id) const
{
    if (id == 0 || !m_coreLoaded || !m_gameLoaded || !HasDebuggerStops())
        return false;
    const auto s = m_core.StopRemove(id);
    return s || s.status() == PKC_E_NOT_FOUND;
}

std::vector<AmigaEmulator::DebuggerStop> AmigaEmulator::ListDebuggerStops() const
{
    std::vector<DebuggerStop> out;
    if (!m_coreLoaded || !m_gameLoaded || !HasDebuggerStops())
        return out;
    const auto list = m_core.StopList();
    if (!list)
        return out;
    for (const auto& [id, cond] : *list) {
        if (cond.kind == PKC_COND_PC || cond.kind == PKC_COND_MEMORY)
            out.push_back({id, cond});
    }
    return out;
}

bool AmigaEmulator::SetMemwatchExt(int slot, const core::MemwatchExt& ext)
{
    if (!HasMemwatchExt() || slot < 0)
        return false;
    // core::MemwatchExt's flags are PKC_WATCH_*'s.
    static_assert(core::MemwatchExt::kValue == PKC_WATCH_VALUE &&
                  core::MemwatchExt::kOld == PKC_WATCH_OLD &&
                  core::MemwatchExt::kSize == PKC_WATCH_WIDTH &&
                  core::MemwatchExt::kAddrMask == PKC_WATCH_ADDR_MASK);
    PkcWatchExt x{};
    x.size = sizeof(x);
    x.flags = ext.flags;
    x.value = ext.value;
    x.old_value = ext.oldValue;
    x.value_mask = ext.valueMask;
    x.addr_mask = ext.addrMask;
    x.addr_compare = ext.addrCompare;
    x.width = static_cast<uint32_t>(ext.size);
    return static_cast<bool>(
        m_core.KnobSetBytes(PKC_KNOB_WATCH_EXT, static_cast<uint32_t>(slot), &x, sizeof(x)));
}

void AmigaEmulator::DrainMemwatchLog()
{
    if (!HasStream(PKC_STREAM_MEMWATCH))
        return;
    if (m_memwatchWire.empty())
        m_memwatchWire.resize(65536);
    for (;;) {
        uint64_t cursor = 0;
        const auto read = m_core.StreamRead(PKC_STREAM_MEMWATCH, 0, cursor, m_memwatchWire.data(),
                                            m_memwatchWire.size());
        if (!read)
            break;
        const uint32_t frameNow = read->extra; // the core's vsync count at the drain
        m_memwatchLogDropped += read->lost;
        const int n = static_cast<int>(read->count);
        if (n <= 0)
            break;
        for (int i = 0; i < n; ++i) {
            const MemwatchLogWire& w = m_memwatchWire[static_cast<size_t>(i)];
            MemwatchLogHit h;
            h.pc = w.pc;
            h.addr = w.addr;
            h.value = w.value;
            h.accessMask = w.accessMask;
            // The core counts vsyncs; an entry's age in them is its age in host frames.
            const uint32_t age = frameNow - w.frame;
            h.frame = m_totalFrameCount >= age ? m_totalFrameCount - age : 0;
            h.vpos = w.vpos;
            h.hpos = w.hpos;
            h.slot = w.slot;
            h.rwi = w.rwi;
            h.size = w.size;
            if (m_memwatchLog.size() >= kMaxMemwatchLog) {
                m_memwatchLog.pop_front();
                ++m_memwatchLogDropped;
            }
            m_memwatchLog.push_back(h);
        }
        if (n < static_cast<int>(m_memwatchWire.size()))
            break;
    }
}

std::vector<AmigaEmulator::MemwatchLogHit> AmigaEmulator::TakeMemwatchLog(uint64_t* dropped)
{
    DrainMemwatchLog(); // anything a mid-frame stop left in the ring
    std::vector<MemwatchLogHit> out(m_memwatchLog.begin(), m_memwatchLog.end());
    m_memwatchLog.clear();
    if (dropped)
        *dropped = m_memwatchLogDropped;
    m_memwatchLogDropped = 0;
    return out;
}

void AmigaEmulator::DrainGuestDebugEvents()
{
    if (!HasStream(PKC_STREAM_GUEST_DEBUG))
        return;
    if (m_guestDebugWire.empty())
        m_guestDebugWire.resize(4096);
    for (;;) {
        uint64_t cursor = 0;
        const auto read = m_core.StreamRead(PKC_STREAM_GUEST_DEBUG, 0, cursor,
                                            m_guestDebugWire.data(), m_guestDebugWire.size());
        if (!read)
            break;
        m_guestDebugDropped += read->lost;
        const int n = static_cast<int>(read->count);
        if (n <= 0)
            break;
        for (int i = 0; i < n; ++i) {
            const GuestDebugWire& w = m_guestDebugWire[static_cast<size_t>(i)];
            core::GuestDebugEvent e;
            e.type = static_cast<core::GuestDebugEventType>(w.type);
            e.index = w.index;
            e.value = w.value;
            e.value2 = w.value2;
            e.pc = w.pc;
            e.cycle = (static_cast<uint64_t>(w.cycleHi) << 32) | w.cycleLo;
            e.frame = m_totalFrameCount;
            e.vpos = w.vpos;
            e.hpos = w.hpos;
            e.nextFrame = (w.flags & 1) != 0;
            if (m_guestDebugEvents.size() >= kMaxGuestDebugEvents) {
                m_guestDebugEvents.pop_front();
                ++m_guestDebugDropped;
            }
            m_guestDebugEvents.push_back(e);
        }
        if (n < static_cast<int>(m_guestDebugWire.size()))
            break;
    }
}

std::vector<core::GuestDebugEvent> AmigaEmulator::TakeGuestDebugEvents(uint64_t* dropped)
{
    DrainGuestDebugEvents(); // anything a mid-frame stop left in the ring
    std::vector<core::GuestDebugEvent> out(m_guestDebugEvents.begin(), m_guestDebugEvents.end());
    m_guestDebugEvents.clear();
    if (dropped)
        *dropped = m_guestDebugDropped;
    m_guestDebugDropped = 0;
    return out;
}

void AmigaEmulator::SetGuestDebugArgs(const std::array<uint32_t, core::kGuestDebugArgCount>& args)
{
    m_guestDebugArgs = args;
    if (!HasKnob(PKC_KNOB_GUEST_DEBUG_ARG))
        return;
    for (int i = 0; i < core::kGuestDebugArgCount; ++i)
        (void)m_core.KnobSet(PKC_KNOB_GUEST_DEBUG_ARG, static_cast<uint32_t>(i),
                             m_guestDebugArgs[static_cast<size_t>(i)]);
}

std::string AmigaEmulator::GuestDebugName(bool counter, int index) const
{
    if (!HasSnapshot(PKC_SNAP_GUEST_DEBUG_NAME) || index < 0 || index > 0xFF)
        return {};
    char name[64] = {0};
    size_t got = 0;
    const uint32_t slot = static_cast<uint32_t>(index) | (counter ? 0x100u : 0u);
    if (!m_core.SnapshotInto(PKC_SNAP_GUEST_DEBUG_NAME, slot, name, sizeof(name), got))
        return {};
    return std::string(name, got);
}

void AmigaEmulator::SetFrameTimingMode(core::FrameTimingMode mode)
{
    m_frameTimingMode = mode;
    if (!HasStream(PKC_STREAM_FRAME_TIMING))
        return;
    (void)m_core.StreamConfig(PKC_STREAM_FRAME_TIMING, 0,
                              mode != core::FrameTimingMode::Off ? PKC_STREAM_ENABLE : 0u,
                              static_cast<uint32_t>(mode));
}

uint32_t AmigaEmulator::FrameTimingState() const
{
    // A read of no records: only the info, whose `extra` is the core's timing state.
    if (!HasStream(PKC_STREAM_FRAME_TIMING))
        return 0;
    uint64_t cursor = 0;
    const auto read = m_core.StreamRead(PKC_STREAM_FRAME_TIMING, 0, cursor, nullptr, 0);
    return read ? read->extra : 0u;
}

bool AmigaEmulator::FrameTimingCapturing() const { return (FrameTimingState() & 4) != 0; }

bool AmigaEmulator::FrameTimingSitesFull() const { return (FrameTimingState() & 8) != 0; }

void AmigaEmulator::DrainFrameTiming()
{
    if (!HasStream(PKC_STREAM_FRAME_TIMING))
        return;
    if (m_frameTimingWire.empty())
        m_frameTimingWire.resize(2048);
    for (;;) {
        uint64_t cursor = 0;
        const auto read = m_core.StreamRead(PKC_STREAM_FRAME_TIMING, 0, cursor,
                                            m_frameTimingWire.data(), m_frameTimingWire.size());
        if (!read)
            break;
        m_frameTimingDropped += read->lost;
        const int n = static_cast<int>(read->count);
        if (n <= 0)
            break;
        for (int i = 0; i < n; ++i) {
            const FrameTimingWire& w = m_frameTimingWire[static_cast<size_t>(i)];
            core::FrameTimingRecord r;
            r.frame = w.frame;
            r.flags = w.flags;
            r.startLine = w.startLine;
            r.firstLine = w.firstLine;
            r.presentLine = w.presentLine;
            r.phase = w.phase;
            r.nextFrame = w.nextFrame != 0;
            r.phaseCck = w.phaseCck;
            r.polls = w.polls;
            r.pollCck = w.pollCck;
            r.blits = w.blits;
            r.blitCck = w.blitCck;
            r.stallCck = w.stallCck;
            r.pollStallCck = w.pollStallCck;
            r.nastyCck = w.nastyCck;
            r.pollNastyCck = w.pollNastyCck;
            if (m_frameTimingRecords.size() >= kMaxFrameTimingRecords) {
                m_frameTimingRecords.pop_front();
                ++m_frameTimingDropped;
            }
            m_frameTimingRecords.push_back(r);
        }
        if (n < static_cast<int>(m_frameTimingWire.size()))
            break;
    }
}

std::vector<core::FrameTimingRecord> AmigaEmulator::TakeFrameTiming(uint64_t* dropped)
{
    DrainFrameTiming();
    std::vector<core::FrameTimingRecord> out(m_frameTimingRecords.begin(),
                                             m_frameTimingRecords.end());
    m_frameTimingRecords.clear();
    if (dropped)
        *dropped = m_frameTimingDropped;
    m_frameTimingDropped = 0;
    return out;
}

std::vector<core::FrameTimingSite> AmigaEmulator::FrameTimingSites() const
{
    if (!HasSnapshot(PKC_SNAP_FRAME_TIMING_SITES))
        return {};
    std::vector<FrameTimingSiteWire> wire(128);
    size_t got = 0;
    if (!m_core.SnapshotInto(PKC_SNAP_FRAME_TIMING_SITES, 0, wire.data(),
                             wire.size() * sizeof(FrameTimingSiteWire), got))
        return {};
    const size_t n = got / sizeof(FrameTimingSiteWire);
    std::vector<core::FrameTimingSite> out;
    for (size_t i = 0; i < n; ++i) {
        const FrameTimingSiteWire& w = wire[i];
        out.push_back({w.pc, static_cast<int>(w.phase), w.count, w.cycles, w.longest});
    }
    return out;
}

void AmigaEmulator::SetIndexCapture(bool on) const
{
    if (!m_coreLoaded || !HasKnob(PKC_KNOB_INDEX_CAPTURE))
        return;
    (void)m_core.KnobSet(PKC_KNOB_INDEX_CAPTURE, 0, on ? 1 : 0);
}

bool AmigaEmulator::IsIndexCaptureOn() const
{
    if (!m_coreLoaded || !HasKnob(PKC_KNOB_INDEX_CAPTURE))
        return false;
    const auto on = m_core.KnobGet(PKC_KNOB_INDEX_CAPTURE);
    return on && *on != 0;
}

bool AmigaEmulator::GetIndexFrame(std::vector<IndexLineHeader>& headers,
                                  std::vector<uint8_t>& pixels, int& lineShift) const
{
    if (!m_coreLoaded || !m_gameLoaded || !HasSnapshot(PKC_SNAP_INDEX_FRAME))
        return false;
    lineShift = 0;
    // A PkcIndexFrame, the line headers, then the pixel rows (2.3 MB).
    std::vector<uint8_t> raw;
    if (!m_core.SnapshotBytes(PKC_SNAP_INDEX_FRAME, 0, raw) || raw.size() < sizeof(PkcIndexFrame))
        return false;
    PkcIndexFrame head{};
    std::memcpy(&head, raw.data(), sizeof(head));
    const size_t headerBytes = static_cast<size_t>(kIndexMaxLines) * sizeof(IndexLineHeader);
    const size_t pixelBytes = static_cast<size_t>(kIndexMaxLines) * kIndexLineBytes;
    if (head.lines != static_cast<uint32_t>(kIndexMaxLines) ||
        head.line_header_size != sizeof(IndexLineHeader) ||
        head.line_bytes != static_cast<uint32_t>(kIndexLineBytes) ||
        raw.size() < sizeof(head) + headerBytes + pixelBytes)
        return false; // a core with another layout
    headers.resize(kIndexMaxLines);
    std::memcpy(headers.data(), raw.data() + sizeof(head), headerBytes);
    pixels.resize(pixelBytes);
    std::memcpy(pixels.data(), raw.data() + sizeof(head) + headerBytes, pixelBytes);
    lineShift = head.line_shift;
    return true;
}

bool AmigaEmulator::GetFrameStartCustom(bool previous, uint16_t (&out)[256]) const
{
    if (!m_coreLoaded || !m_gameLoaded || !HasFrameStartCustom())
        return false;
    // The core keeps the two most recent frame starts. Before the first boundary after a load
    // or restore it still holds the previous timeline's, so count them here.
    if (m_image.frameStartsSinceRestore < (previous ? 2u : 1u))
        return false;
    size_t got = 0;
    const pkc::Status read =
        m_core.SnapshotInto(PKC_SNAP_FRAME_START_CUSTOM, previous ? 1u : 0u, out, sizeof(out), got);
    return read && got == sizeof(out);
}

AmigaEmulator::PerfStats AmigaEmulator::GetPerfStats() const
{
    const bool demoAvailable = m_cpuTraceEnabled && m_bartmanDebugEnabled && m_demoPerfAvailable;
    return {m_rollingFps, m_lastCoreMs, m_demoFps, m_demoIdlePercent, demoAvailable};
}

const AmigaEmulator::PerfSample* AmigaEmulator::GetPerfHistory(int& outCount, int& outHead) const
{
    outCount = m_perfHistoryCount;
    outHead = m_perfHistoryHead;
    return m_perfHistory;
}

bool AmigaEmulator::Reset()
{
    if (!m_coreLoaded)
        return false;

    // A warm boot has to leave the machine standing: rebuilding it (HardReset) re-creates
    // every drive from the config/DF0 image alone, which is what used to throw away the disk
    // the user had booted and hand the boot back to the hard drive. Ctrl+Amiga+Amiga is
    // handled inside UAE's keyboard layer (inputdevice_do_keyboard), not by the running
    // program, so it also works on a machine that has already crashed.
    if (!m_gameLoaded || !m_coreLoaded) {
        HardReset();
        return false;
    }

    // Drop anything the previous session was holding down; a stuck key would otherwise be
    // part of the reset combination, and a stuck Alt turns the keyboard reset into a hard one.
    ClearInjectedMouseButtons();

    ResetDemoPerformance();

    // Stale ring data belongs to the pre-reset machine.
    ClearStream(PKC_STREAM_BPLPT);
    ClearStream(PKC_STREAM_SPRPT);
    ClearAudioTrace();
    ClearStream(PKC_STREAM_BLIT);
    ClearBlitterVisMap();
    ClearStream(PKC_STREAM_DISK_DMA);
    ClearStream(PKC_STREAM_IDLE);
    ClearStream(PKC_STREAM_COPPER);
    ClearStream(PKC_STREAM_REG_WRITE);
    ClearStream(PKC_STREAM_CPU_TRACE);

    // UAE holds the CPU in reset while the keys are down and performs the reset itself on
    // release, so the combination must span more than one frame. keyboard_reset_seq only runs
    // away past five seconds of holding (which would escalate to a hard reset), so a short
    // hold is exactly the soft, keyboard-initiated reset uae_reset(0, 1) we want.
    // A chord, not a key with modifiers: all three go down on the same frame (UAE does not mind
    // their order), so the CPU is held in reset from the next frame. As PressKey's modifiers,
    // Right Amiga came a frame after the other two, and with a breakpoint firing in that frame
    // of normal running the machine never rebooted (APcBreakpointSurvivesAWarmReset).
    constexpr uint32_t kResetHoldFrames = 3;
    for (const RetroKey key : {RetroKey::LCtrl, RetroKey::LSuper, RetroKey::RSuper})
        PressKey(static_cast<int>(key), kResetHoldFrames);

    core::Logger::Info("Emulator: Warm reset (Ctrl+Amiga+Amiga) — drive media left in place");
    return true;
}

void AmigaEmulator::HardReset()
{
    if (!m_coreLoaded)
        return;

    // Use unload+reload instead of reset(PKC_RESET_HARD), which on PuAE routes through
    // retro_reset_hard() → retro_create_config() + uae_reset() path, which intermittently crashes.
    // The unload+reload cycle is the same stable path used by LoadADF/StartEmpty/LoadUaeConfig.
    if (!TakeMachineDown())
        return;

    m_totalFrameCount = 0;
    m_frameCountedEarly = false;
    ++m_sessionId; // frame numbering just rebased; see GetSessionId()
    ResetDemoPerformance();
    ClearInjectedMouseButtons();

    const char* content = !m_uaeConfigPath.empty() ? m_uaeConfigPath.c_str()
                          : !m_tempAdfPath.empty() ? m_tempAdfPath.c_str()
                                                   : nullptr;
    const bool loaded = ConfigureMachine(content);

    if (loaded) {
        m_gameLoaded = true;
        // the same config as before the reset: a CD drive it gave a non-CD model stays
        m_cdDriveInMachine = IsCdMachine() || (!m_uaeConfigPath.empty() && m_uaeConfigHasCdDrive);
        ReapplyCoreDebugState();
        ApplyPortDevices(true);

        ApplyCoreAvInfo();

        m_lastFrameTime = std::chrono::steady_clock::now();
        m_frameAccumulator = 0.0;
    }

    for (int i = 0; i < 4; i++)
        m_currentTracks[i] = 0;
    m_currentSide = 0;
    m_image.frameStartCycle = 0;
    m_prevFrameStartCycle = 0;

    ClearStream(PKC_STREAM_BPLPT);
    ClearStream(PKC_STREAM_SPRPT);
    ClearAudioTrace();
    ClearStream(PKC_STREAM_BLIT);
    ClearBlitterVisMap();
    ClearStream(PKC_STREAM_DISK_DMA);
    ClearStream(PKC_STREAM_IDLE);
    ClearStream(PKC_STREAM_COPPER);
    ClearStream(PKC_STREAM_REG_WRITE);
    ClearStream(PKC_STREAM_CPU_TRACE);

    InitAudio();
}

bool AmigaEmulator::InsertDisk(unsigned driveIndex, const std::vector<uint8_t>& adfData,
                               const std::string& fileExt)
{
    if (!m_coreLoaded || !m_gameLoaded || driveIndex > 3)
        return false;
    // A machine with no floppy drive takes no disk: the CD32 would boot it ahead of the CD.
    const char* modelId = GetAmigaModelInfo(m_currentModel).id;
    if (!core::MachineRoms::HasFloppyDrive(modelId)) {
        core::Logger::Info("Emulator: InsertDisk: the {} has no floppy drive; DF{} stays empty",
                           modelId, driveIndex);
        return false;
    }

    // Raw IPF reaches the core's CAPS plugin loader, which needs our bundled
    // capsimg pointed out to it - LoadADF does the same for the boot disk.
    if (fileExt == "ipf")
        SetCapsImgEnv();

    // Write the image to a temp file (unique per instance + drive). The extension
    // has to mirror the source format or the libretro loader routes the file to
    // the wrong reader - see LoadADF. As LoadADF does too, a temp folder that isn't there is a
    // refusal, not a throw out of the insert, and the file is checked after close(): a full
    // volume leaves a short file, which the core would mount as the disk (December review
    // EMU-09).
    std::error_code tmpEc;
    const auto tempDir = std::filesystem::temp_directory_path(tmpEc);
    if (tmpEc) {
        core::Logger::Error("Emulator: InsertDisk: no temp directory: {}", tmpEc.message());
        return false;
    }
    std::string tempPath = (tempDir / ("adm_emulator_" + TempImageTag() + "_df" +
                                       std::to_string(driveIndex) + "." + fileExt))
                               .string();

    ClearReadOnlyAttribute(tempPath);
    std::ofstream ofs(tempPath, std::ios::binary);
    if (!ofs.write(reinterpret_cast<const char*>(adfData.data()), adfData.size())) {
        core::Logger::Error("Emulator: InsertDisk: failed to write temp ADF: {}", tempPath);
        return false;
    }
    ofs.close();
    if (ofs.fail()) {
        core::Logger::Error("Emulator: InsertDisk: failed to flush temp ADF: {}", tempPath);
        return false;
    }
    m_tempAdfPaths[driveIndex] = tempPath;

    // The drive's type goes in with the disk: an Automatic drive turns HD for an HD image.
    m_floppyHdDisk[driveIndex] = IsHdFloppyImage(adfData, fileExt);
    ApplyFloppyDriveType(static_cast<int>(driveIndex));

    // The core puts back the slot's write protection, which the insert clears.
    const bool protect = FloppyWriteProtected(static_cast<int>(driveIndex));
    const pkc::Status inserted =
        m_core.MediaInsert(PKC_MEDIA_DF0 + driveIndex, tempPath.c_str(),
                           protect ? uint32_t{PKC_MEDIA_WRITE_PROTECT} : 0u);
    if (!inserted) {
        core::Logger::Error("Emulator: InsertDisk: {}", inserted.error());
        return false;
    }

    core::Logger::Info("Emulator: InsertDisk: SUCCESS — mounted ADF in DF{} ({}){}", driveIndex,
                       tempPath, protect ? " [write-protected]" : "");
    return true;
}

// Presents a write-protect change to the guest as what it physically is: the disk
// coming out, the tab moving, and the disk going back in.
//
// Setting the core's forced flag alone is not enough in practice. Only drive_insert()
// leaves the drive in the state that sticks - it sets drv->wrprot as well as
// drv->forcedwrprot - and only a disk change makes AmigaDOS re-read the protection
// and drop the filesystem buffers it still holds for a disk the user has just locked.
// Without the re-insert those buffers are written to a disk PuAE now refuses, and the
// guest reads its own writes back as garbage: the repeating "read/write error"
// requester and the files that are gone after a reset.
//
// The image the core already has is what goes back in, NOT the host's copy: the
// guest's writes live in that temp file, and re-inserting from the document would
// silently roll the disk back to how it was mounted. The gap is UAE's own two-second
// disk-change delay, which is what gives every program time to notice.
bool AmigaEmulator::ReinsertDisk(unsigned driveIndex)
{
    if (!m_coreLoaded || !m_gameLoaded || driveIndex > 3)
        return false;
    // A live drive has a real disk in it; its tab is the hardware's business.
    if (m_bridgeDrive[driveIndex])
        return false;

    // DF0 booted through retro_load_game() is backed by m_tempAdfPath; every other
    // slot, and DF0 after a hot swap, by m_tempAdfPaths[].
    std::string path = m_tempAdfPaths[driveIndex];
    if (path.empty() && driveIndex == 0)
        path = m_tempAdfPath;
    if (path.empty())
        return false;

    // Naming the file again rather than trusting the core's own record of the slot, which the
    // eject has just cleared. The insert clears the slot's protection too, and the core puts it
    // back now rather than at the next frame's assert, so the value is already right when the
    // delayed drive_insert() reads changed_prefs two seconds from here.
    const bool protect = FloppyWriteProtected(static_cast<int>(driveIndex));
    const pkc::Status inserted =
        m_core.MediaInsert(PKC_MEDIA_DF0 + driveIndex, path.c_str(),
                           PKC_MEDIA_REINSERT | (protect ? uint32_t{PKC_MEDIA_WRITE_PROTECT} : 0u));
    if (!inserted) {
        core::Logger::Error("Emulator: ReinsertDisk: {}", inserted.error());
        return false;
    }

    core::Logger::Info("Emulator: DF{} re-inserted so the guest re-reads the disk{}", driveIndex,
                       protect ? " [write-protected]" : " [writable]");
    return true;
}

void AmigaEmulator::EjectDisk(unsigned driveIndex)
{
    if (!m_coreLoaded || !m_gameLoaded || driveIndex > 3)
        return;
    m_floppyHdDisk[driveIndex] = false;

    if (const pkc::Status ejected = m_core.MediaEject(PKC_MEDIA_DF0 + driveIndex); !ejected) {
        core::Logger::Error("Emulator: EjectDisk: {}", ejected.error());
        return;
    }

    core::Logger::Info("Emulator: EjectDisk: ejected DF{}", driveIndex);

    // Clean up temp file
    RemoveTempDiskImage(m_tempAdfPaths[driveIndex]);
}

bool AmigaEmulator::HasWhdloadSupport() const
{
    return m_coreLoaded && !core::WhdloadInstall::FindPayloadDirectory().empty();
}

bool AmigaEmulator::PrepareWhdloadPayload(bool buttonWait, bool noWriteCache, int prefsMode,
                                          int theme, WhdloadPayload& out, std::string& outError)
{
    outError.clear();
    if (!m_coreLoaded) {
        outError = "the core is not loaded";
        return false;
    }
    // F29 (a): the core has no payload; the host installs Peekaboo's own copy of PuAE's, into
    // the folders PuAE's export used: <save>/WHDLoad, <save>/WHDSaves, <system>/WHDLoad.prefs.
    core::WhdloadSettings settings;
    settings.buttonWait = buttonWait;
    settings.noWriteCache = noWriteCache;
    settings.prefsMode = prefsMode;
    settings.theme = theme;
    core::WhdloadInstall::Result installed;
    const bool ok = core::WhdloadInstall::Install(
        core::WhdloadInstall::FindPayloadDirectory(), std::filesystem::u8path(m_systemDir),
        std::filesystem::u8path(m_saveDir), settings, installed, outError);
    out.whdloadDirectory = installed.whdloadDirectory;
    out.savesDirectory = installed.savesDirectory;
    return ok;
}

bool AmigaEmulator::InsertCd(const std::string& imagePath)
{
    if (!m_coreLoaded || !m_gameLoaded || !HasCdControl())
        return false;
    if (!m_core.MediaInsert(PKC_MEDIA_CD0, imagePath.c_str()))
        return false;
    core::Logger::Info("Emulator: CD0 insert requested: {}", imagePath);
    return true;
}

void AmigaEmulator::EjectCd()
{
    if (!m_coreLoaded || !m_gameLoaded || !HasCdControl())
        return;
    (void)m_core.MediaEject(PKC_MEDIA_CD0);
    core::Logger::Info("Emulator: CD0 eject requested");
}

std::string AmigaEmulator::GetCdImage() const
{
    if (!m_coreLoaded || !m_gameLoaded || !HasCdControl())
        return {};
    const auto info = m_core.MediaGet(PKC_MEDIA_CD0);
    return info ? std::string(info->path) : std::string();
}

int AmigaEmulator::GetCdLed() const
{
    if (!m_gameLoaded)
        return 0;
    const auto info = m_core.MediaGet(PKC_MEDIA_CD0);
    return info && (info->flags & PKC_MEDIA_ACTIVITY) != 0 ? 1 : 0;
}

// The services are asked for off the UI thread (the system-files scan, the CD Drive window's
// worker): under the mutex the fence takes, so they read as missing while an image is dropped.
bool AmigaEmulator::HasArchiveExtraction() const
{
    std::lock_guard<std::mutex> lock(m_offThreadCoreMutex);
    return !m_offThreadCoreBlocked && m_coreExtractArchive;
}

bool AmigaEmulator::HasRomIdentification() const
{
    std::lock_guard<std::mutex> lock(m_offThreadCoreMutex);
    return !m_offThreadCoreBlocked && m_coreIdentifyRom;
}

// Counted in, so DropCoreImage() cannot free the DLL or replace m_core while this thread is
// inside it. `service` is one of the library's caps, written only while calls are blocked.
bool AmigaEmulator::EnterOffThreadCoreCall(const bool& service) const
{
    {
        std::lock_guard<std::mutex> lock(m_offThreadCoreMutex);
        if (m_offThreadCoreBlocked || !service)
            return false;
        ++m_offThreadCoreCalls;
    }
    if (m_offThreadCallHookForTest)
        m_offThreadCallHookForTest();
    return true;
}

void AmigaEmulator::LeaveOffThreadCoreCall() const
{
    {
        std::lock_guard<std::mutex> lock(m_offThreadCoreMutex);
        --m_offThreadCoreCalls;
    }
    m_offThreadCoreIdle.notify_all();
}

bool AmigaEmulator::ExtractArchive(const std::filesystem::path& archive,
                                   const std::filesystem::path& destination) const
{
    if (!EnterOffThreadCoreCall(m_coreExtractArchive))
        return false;
    const auto archiveUtf8 = archive.u8string();
    const auto destinationUtf8 = destination.u8string();
    // A service: the library's table, no machine; m_core stays put while this is counted in.
    const bool ok = static_cast<bool>(
        m_core.ExtractArchive(reinterpret_cast<const char*>(archiveUtf8.c_str()),
                              reinterpret_cast<const char*>(destinationUtf8.c_str())));
    LeaveOffThreadCoreCall();
    return ok;
}

bool AmigaEmulator::ListArchive(const std::filesystem::path& archive,
                                std::vector<pkc::ArchiveFile>& out) const
{
    out.clear();
    if (!EnterOffThreadCoreCall(m_coreExtractArchive))
        return false;
    const auto archiveUtf8 = archive.u8string();
    const bool ok = static_cast<bool>(
        m_core.ListArchive(reinterpret_cast<const char*>(archiveUtf8.c_str()), out));
    LeaveOffThreadCoreCall();
    return ok;
}

bool AmigaEmulator::ExtractArchiveLimited(const std::filesystem::path& archive,
                                          const std::filesystem::path& destination,
                                          uint64_t maxBytes, std::string* error) const
{
    if (!EnterOffThreadCoreCall(m_coreExtractArchive)) {
        if (error)
            *error = "the emulator core has no archive extraction";
        return false;
    }
    const auto archiveUtf8 = archive.u8string();
    const auto destinationUtf8 = destination.u8string();
    const auto extracted = m_core.ExtractArchiveLimit(
        reinterpret_cast<const char*>(archiveUtf8.c_str()),
        reinterpret_cast<const char*>(destinationUtf8.c_str()), maxBytes);
    LeaveOffThreadCoreCall();
    if (!extracted && error)
        *error = extracted.error();
    return static_cast<bool>(extracted);
}

int AmigaEmulator::IdentifyRom(const std::filesystem::path& file,
                               const std::filesystem::path& keyDirectory,
                               core::RomIdentity& out) const
{
    // Counted in as ExtractArchive is: the system-files scan calls this on a thread of its own.
    if (!EnterOffThreadCoreCall(m_coreIdentifyRom))
        return -1;
    const auto fileUtf8 = file.u8string();
    const auto keyUtf8 = keyDirectory.u8string();
    PkcRomInfo info{};
    const auto identified = m_core.IdentifyRom(
        reinterpret_cast<const char*>(fileUtf8.c_str()),
        keyDirectory.empty() ? nullptr : reinterpret_cast<const char*>(keyUtf8.c_str()), info);
    LeaveOffThreadCoreCall();
    int result = -1; // unreadable, or no such service
    if (identified)
        result = 1;
    else if (identified.status() == PKC_E_NOT_FOUND)
        result = 0;
    if (identified.status() == PKC_E_UNSUPPORTED || identified.status() == PKC_E_ARGUMENT)
        return -1;

    out.name = info.name;
    out.model = info.model;
    out.version = info.version;
    out.revision = info.revision;
    out.romVersion = info.subversion;
    out.romRevision = info.subrevision;
    out.crc32 = info.crc32;
    out.size = info.length;
    out.type = info.type;
    // The database's cloanto flag says Cloanto distributes this ROM, not that this file is
    // encrypted - Amiga Forever's own ROMs have been plain for years. The file's header says.
    char header[11] = {};
    std::ifstream in(file, std::ios::binary);
    out.encrypted = in.read(header, sizeof(header)) && std::memcmp(header, "AMIROMTYPE1", 11) == 0;
    return result;
}

AmigaEmulator::RtgState AmigaEmulator::GetRtgState() const
{
    RtgState state;
    if (!HasRtg())
        return state;
    const auto rtg = m_core.Snapshot<PkcRtgState>(PKC_SNAP_RTG);
    if (!rtg)
        return state;
    state.boardSize = rtg->board_size;
    state.width = rtg->width;
    state.height = rtg->height;
    state.depth = rtg->depth;
    state.active = rtg->active != 0;
    return state;
}

void AmigaEmulator::PollDiskState()
{
    if (!HasSnapshot(PKC_SNAP_DRIVE))
        return;

    for (int i = 0; i < 4; ++i) {
        const auto drive = m_core.Snapshot<PkcDriveState>(PKC_SNAP_DRIVE, static_cast<uint32_t>(i));
        if (!drive)
            return;
        m_currentSide = static_cast<int32_t>(drive->side); // one side for every drive
        m_currentTracks[i] = static_cast<int>(drive->track);
        m_driveMotorState[i] = drive->motor != 0;
        m_driveWriteState[i] = drive->writing != 0;
        m_diskInserted[i] = drive->disk_in != 0;
        m_diskWriteProtected[i] = drive->write_protected != 0;

        // Detector, not the enforcement - AssertFloppyWriteProtect() re-pushes before
        // every retro_run(). Finding the core writable here therefore means a path
        // inside the frame that just ran cleared the flag, and the guest could have
        // written a track to a disk the user had locked. Count it, correct it now
        // rather than waiting for the next frame's assert, and say so once: a
        // non-zero drift names the core path that needs its own fix. Only this
        // direction is tested - the core legitimately reports "protected" for an
        // empty drive and under the global floppy_read_only option.
        if (FloppyWriteProtected(i) && m_diskInserted[i] && !m_diskWriteProtected[i] &&
            !m_bridgeDrive[i] && m_coreMediaFlags) {
            (void)m_core.MediaSetFlags(PKC_MEDIA_DF0 + static_cast<uint32_t>(i),
                                       PKC_MEDIA_WRITE_PROTECT);
            m_diskWriteProtected[i] = true;
            const uint32_t n = ++m_image.floppyWriteProtectDrift[i];
            if (n == 1 || n % 250 == 0) {
                core::Logger::Warn("Emulator: DF{} lost its forced write protection inside the "
                                   "core and was writable for a frame (x{}); re-applied",
                                   i, n);
            }
        }
    }
}

// The host owns forced write protection, so the host has to keep saying so. Several
// core paths clear floppy[n].forcedwrprot without asking: drive_eject(), the delayed
// drive_insert() that DISK_reinsert() schedules two seconds after every libretro
// insert (it re-applies drv->newnamewriteprotected, which nothing here sets),
// restore_disk() on every save-state restore (drive_insert(..., false)), and
// disk_setwriteprotect() itself. Kickstart samples the /WPRO line fresh immediately
// before every track write - trackdisk.device does btst #3,$BFE001 and returns
// TDERR_WriteProt - so one frame with the flag dropped is not a cosmetic glitch: the
// guest writes the track, PuAE's drive_write_data() throws the data away because
// protection came back, and AmigaDOS reads its own write back as garbage. That is the
// repeating "read/write error" requester and the file that vanishes on reboot, in
// place of a clean "disk is write protected". Re-asserting is four stores per frame.
void AmigaEmulator::AssertFloppyWriteProtect()
{
    if (!m_coreMediaFlags)
        return;
    const bool all = AllFloppiesWriteProtected();
    for (int i = 0; i < 4; ++i) {
        // A live drive's protection is the tab on the physical disk, reported by the
        // bridge. Forcing the core's flag would override the hardware's own answer.
        if (m_bridgeDrive[i])
            continue;
        (void)m_core.MediaSetFlags(
            PKC_MEDIA_DF0 + static_cast<uint32_t>(i),
            all || m_floppyWriteProtect[i] ? uint32_t{PKC_MEDIA_WRITE_PROTECT} : 0u);
    }
}

bool AmigaEmulator::AllFloppiesWriteProtected() const
{
    return ResolveCoreVariable("puae_floppy_write_protection") == "enabled";
}

bool AmigaEmulator::FloppyWriteProtected(int driveIndex) const
{
    if (driveIndex < 0 || driveIndex > 3)
        return true;
    return m_floppyWriteProtect[driveIndex] || AllFloppiesWriteProtected();
}

void AmigaEmulator::SetFloppyWriteProtect(int driveIndex, bool writeProtected)
{
    if (driveIndex < 0 || driveIndex > 3)
        return;
    m_floppyWriteProtect[driveIndex] = writeProtected;
    if (m_coreMediaFlags) {
        (void)m_core.MediaSetFlags(
            PKC_MEDIA_DF0 + static_cast<uint32_t>(driveIndex),
            FloppyWriteProtected(driveIndex) ? uint32_t{PKC_MEDIA_WRITE_PROTECT} : 0u);
        return;
    }
    // A padlock the emulated machine cannot see is worse than no padlock: the host
    // refuses its own edits, the guest writes happily, and the two disagree in
    // silence. Say so once per core, while a machine is actually running - with none
    // loaded there is nothing to protect yet.
    if (writeProtected && m_coreLoaded && !m_image.warnedNoWriteProtectSupport) {
        m_image.warnedNoWriteProtectSupport = true;
        core::Logger::Warn(
            "Emulator: this core cannot write-protect a floppy - the padlock protects the "
            "host's copy of the image, but the emulated machine still sees a writable disk");
    }
}

void AmigaEmulator::SetMouseState(int16_t deltaX, int16_t deltaY, bool leftBtn, bool rightBtn,
                                  bool middleBtn)
{
    m_mouseDeltaX += deltaX;
    m_mouseDeltaY += deltaY;
    m_mouseLeft = leftBtn;
    m_mouseRight = rightBtn;
    m_mouseMiddle = middleBtn;
}

uint64_t AmigaEmulator::ClickMouseButton(MouseButton button, uint32_t durationFrames)
{
    const uint64_t releaseFrame = m_totalFrameCount + std::max<uint32_t>(durationFrames, 1);
    if (button == MouseButton::Left) {
        m_injectedMouseLeft = true;
        m_injectedMouseLeftReleaseFrame = releaseFrame;
    } else {
        m_injectedMouseRight = true;
        m_injectedMouseRightReleaseFrame = releaseFrame;
    }
    return releaseFrame;
}

void AmigaEmulator::ClearInjectedMouseButtons()
{
    m_injectedMouseLeft = false;
    m_injectedMouseRight = false;
    m_injectedMouseLeftReleaseFrame = 0;
    m_injectedMouseRightReleaseFrame = 0;
    // Injected keys and joypad buttons are cleared here too: every caller of this is a
    // session boundary (core unload, game load, reset) that also resets m_totalFrameCount,
    // which would otherwise leave key holds with release frames far in the future.
    ClearInjectedKeys();
    for (int p = 0; p < kJoypadPorts; ++p) {
        ClearInjectedJoypad(p);
        ClearInjectedAnalog(p);
    }
    ReleaseInjectedLightPen();
    m_scheduledInput.clear();
}

void AmigaEmulator::ScheduleInput(const ScheduledInput& in)
{
    if (in.frame <= m_totalFrameCount) {
        ApplyScheduledInput(in);
        return;
    }
    // Stable insert: two inputs for one frame apply in the order they were scheduled.
    const auto at =
        std::upper_bound(m_scheduledInput.begin(), m_scheduledInput.end(), in.frame,
                         [](uint64_t frame, const ScheduledInput& s) { return frame < s.frame; });
    m_scheduledInput.insert(at, in);
}

void AmigaEmulator::ApplyScheduledInput(const ScheduledInput& in)
{
    switch (in.kind) {
        case ScheduledInput::Kind::MouseClick:
            ClickMouseButton(in.button, in.durationFrames);
            break;
        case ScheduledInput::Kind::Joypad:
            if (in.releaseAll)
                ClearInjectedJoypad(in.port);
            for (int id = 0; id < 16; ++id) {
                if (in.changeMask & (1u << id))
                    SetInjectedJoypadButton(in.port, id, (in.downMask & (1u << id)) != 0);
            }
            break;
        case ScheduledInput::Kind::LightPen:
            if (in.releaseAll)
                ReleaseInjectedLightPen();
            SetInjectedLightPen(in.penPoint, in.penTrigger);
            break;
        case ScheduledInput::Kind::Analog:
            if (in.releaseAll)
                ClearInjectedAnalog(in.port);
            for (int axis = 0; axis < kAnalogAxes; ++axis)
                if (in.analog[axis])
                    SetInjectedAnalogAxis(in.port, axis, *in.analog[axis]);
            break;
    }
}

void AmigaEmulator::ApplyDueScheduledInput()
{
    // A replayed frame carries its recorded input; a scheduled one waits for live frames.
    if (m_replayActive)
        return;
    size_t due = 0;
    while (due < m_scheduledInput.size() && m_scheduledInput[due].frame <= m_totalFrameCount)
        ++due;
    if (due == 0)
        return;
    const std::vector<ScheduledInput> now(m_scheduledInput.begin(), m_scheduledInput.begin() + due);
    m_scheduledInput.erase(m_scheduledInput.begin(), m_scheduledInput.begin() + due);
    for (const auto& in : now)
        ApplyScheduledInput(in);
}

int AmigaEmulator::GetCartridgeKind() const
{
    if (!m_gameLoaded || !HasCartridgeButton())
        return 0;
    const auto info = m_core.MediaGet(PKC_MEDIA_CARTRIDGE);
    return info ? static_cast<int>(info->kind) : 0;
}

const char* AmigaEmulator::CartridgeName(int kind)
{
    switch (kind) {
        case 1:
            return "Action Replay 1";
        case 2:
            return "Action Replay 2";
        case 3:
            return "Action Replay 3";
        case 4:
            return "HRTMon";
        case 5:
            return "Action Replay 1200";
        case 6:
            return "Super IV";
        default:
            return "none";
    }
}

std::string AmigaEmulator::GetCartridgeName() const
{
    const int kind = GetCartridgeKind();
    if (kind == 3 && m_cartridgeAtStart == "ar5")
        return "Action Replay 5";
    return CartridgeName(kind);
}

/*static*/ std::string AmigaEmulator::BuiltinCartridgeRomPath()
{
    // The working directory is the program's own; a test or a build-tree run finds the source
    // tree's copy, as CreateBootableADF finds assets/run.adf. Absolute, as the core opens it.
    for (const char* assets : {"assets", "../assets", "../../assets"}) {
        std::error_code ec;
        const auto path = std::filesystem::absolute(
            std::filesystem::path(assets) / "cartridges" / "action-replay-5.rom", ec);
        if (!ec && std::filesystem::is_regular_file(path, ec))
            return path.lexically_normal().string();
    }
    return {};
}

bool AmigaEmulator::FreezeCartridge(std::string* why)
{
    const auto fail = [why](const std::string& reason) {
        if (why)
            *why = reason;
        return false;
    };
    if (!m_gameLoaded)
        return fail("no machine is running");
    if (!HasCartridgeButton())
        return fail(
            core::CoreWords("this core has no freezer cartridge support (needs core 1.124.0)"));
    if (GetCartridgeKind() == 0 && m_cartridgeAtStart == "ar5")
        return fail("the built-in Action Replay 5 ROM is missing "
                    "(assets/cartridges/action-replay-5.rom next to Peekaboo)");
    if (GetCartridgeKind() == 0)
        return fail("no cartridge is plugged in (Preferences > Freezer Cartridge, then restart)");
    if (!m_core.Action(PKC_ACTION_FREEZE))
        return fail("the cartridge is already active");
    return true;
}

core::Cd32FmvRomLookup AmigaEmulator::FindCd32FmvRom() const
{
    core::RomIdentifier identify;
    if (core::KickstartRoms::Available(*this)) {
        identify = [this](const std::filesystem::path& file, const std::filesystem::path& keyDir) {
            return core::KickstartRoms::Identify(*this, file, keyDir);
        };
    }
    return core::FindCd32FmvRom(m_cd32Fmv.rom, std::filesystem::path(m_systemDir), identify);
}

std::optional<uint32_t> AmigaEmulator::GetCd32FmvRomAddress() const
{
    std::string memoryMap;
    if (!ExecuteDebugCommand("dm", memoryMap))
        return std::nullopt;
    return core::FindCd32FmvRomBank(memoryMap);
}

void AmigaEmulator::SetEventTaps(bool interrupts, bool registers)
{
    if (!HasEventTaps())
        interrupts = registers = false;
    // A tap turned on starts at the present: read nothing, keep the position.
    if (interrupts && !m_image.tapIrq) {
        m_image.tapIrqPos = 0;
        (void)ReadPositionRing(PKC_STREAM_IRQ, m_image.tapIrqPos, nullptr, 0, nullptr);
    }
    if (registers && !m_image.tapRegs) {
        m_image.tapRegPos = 0;
        (void)ReadPositionRing(PKC_STREAM_REG_WRITE, m_image.tapRegPos, nullptr, 0, nullptr);
    }
    m_image.tapIrq = interrupts;
    m_image.tapRegs = registers;
    if (!interrupts) {
        m_image.tappedIrq.clear();
        m_image.tapIrqLost = 0;
    }
    if (!registers) {
        m_image.tappedRegs.clear();
        m_image.tapRegLost = 0;
    }
}

void AmigaEmulator::PumpEventTaps(uint64_t frame)
{
    // Up to a whole ring per read; what does not fit the host buffer is counted as lost.
    if (m_image.tapIrq && HasStream(PKC_STREAM_IRQ)) {
        constexpr int kMax = 4096;
        m_tapScratch.resize(kMax * sizeof(IrqEvent));
        uint32_t lost = 0;
        const int n =
            ReadPositionRing(PKC_STREAM_IRQ, m_image.tapIrqPos, m_tapScratch.data(), kMax, &lost);
        m_image.tapIrqLost += lost;
        const auto* ev = reinterpret_cast<const IrqEvent*>(m_tapScratch.data());
        for (int i = 0; i < n; ++i) {
            if (m_image.tappedIrq.size() >= kMaxTapped) {
                m_image.tapIrqLost += static_cast<uint64_t>(n - i);
                break;
            }
            m_image.tappedIrq.push_back({frame, ev[i]});
        }
    }
    if (m_image.tapRegs && HasStream(PKC_STREAM_REG_WRITE)) {
        m_tapScratch.resize(kMaxRegWriteEvents * sizeof(RegWriteEvent));
        uint32_t lost = 0;
        const int n = ReadPositionRing(PKC_STREAM_REG_WRITE, m_image.tapRegPos, m_tapScratch.data(),
                                       kMaxRegWriteEvents, &lost);
        m_image.tapRegLost += lost;
        const auto* ev = reinterpret_cast<const RegWriteEvent*>(m_tapScratch.data());
        for (int i = 0; i < n; ++i) {
            if (m_image.tappedRegs.size() >= kMaxTapped) {
                m_image.tapRegLost += static_cast<uint64_t>(n - i);
                break;
            }
            m_image.tappedRegs.push_back({frame, ev[i]});
        }
    }
}

void AmigaEmulator::DrainEventTaps(std::vector<TappedIrq>& irqs,
                                   std::vector<TappedRegWrite>& writes, uint64_t& lostIrqs,
                                   uint64_t& lostWrites)
{
    irqs.insert(irqs.end(), m_image.tappedIrq.begin(), m_image.tappedIrq.end());
    writes.insert(writes.end(), m_image.tappedRegs.begin(), m_image.tappedRegs.end());
    m_image.tappedIrq.clear();
    m_image.tappedRegs.clear();
    lostIrqs += m_image.tapIrqLost;
    lostWrites += m_image.tapRegLost;
    m_image.tapIrqLost = m_image.tapRegLost = 0;
}

int AmigaEmulator::BeginCpuTest()
{
    if (!m_coreLoaded || !m_gameLoaded || !HasCpuTestMode())
        return -1;
    if (m_image.cpuTestOn)
        return 1;
    const auto begun = m_core.CputestBegin();
    m_image.cpuTestOn = static_cast<bool>(begun);
    if (begun)
        return 1;
    return begun.status() == PKC_E_UNSUPPORTED ? 0 : -1; // this CPU can't be, or no memory
}

bool AmigaEmulator::RunCpuTest(core::CpuTestState& state,
                               const std::vector<std::pair<uint32_t, uint8_t>>& ramIn,
                               const std::vector<uint32_t>& readAddrs,
                               std::vector<uint8_t>& readOut)
{
    if (!m_image.cpuTestOn)
        return false;
    m_cpuTestRam.resize(ramIn.size() * 2);
    for (size_t i = 0; i < ramIn.size(); ++i) {
        m_cpuTestRam[2 * i] = ramIn[i].first;
        m_cpuTestRam[2 * i + 1] = ramIn[i].second;
    }
    readOut.assign(readAddrs.size(), 0);
    return static_cast<bool>(m_core.CputestRun(&state, sizeof(state), m_cpuTestRam.data(),
                                               ramIn.size(), readAddrs.data(), readOut.data(),
                                               readAddrs.size()));
}

void AmigaEmulator::EndCpuTest()
{
    if (!m_image.cpuTestOn)
        return;
    (void)m_core.CputestEnd();
    m_image.cpuTestOn = false;
}

std::vector<core::CdTraceRecord> AmigaEmulator::GetCdTrace() const
{
    std::vector<core::CdTraceRecord> out;
    if (!m_coreLoaded || !HasStream(PKC_STREAM_CD))
        return out;
    out.resize(64);
    uint64_t cursor = 0;
    const auto read = m_core.StreamRead(PKC_STREAM_CD, 0, cursor, out.data(), out.size());
    out.resize(read ? read->count : 0);
    return out;
}

void AmigaEmulator::ClearCdTrace()
{
    if (m_coreLoaded)
        ClearStream(PKC_STREAM_CD);
}

double AmigaEmulator::ColourClockHz() const
{
    return GetTargetFps() > 55.0 ? core::kCckHzNtsc : core::kCckHzPal;
}

void AmigaEmulator::SetCdBusTaps(bool cd, bool bus)
{
    if (!HasCdTrace())
        cd = false;
    if (!HasBusEvents())
        bus = false;
    // A tap turned on starts at the present.
    if (cd && !m_image.tapCd) {
        const auto now = GetCdTrace();
        m_image.tapCdFloor = now.empty() ? 0 : now.back().seq;
        m_image.tapCdTaken.clear();
    }
    if (bus && !m_image.tapBus) {
        m_image.tapBusPos = 0;
        (void)ReadPositionRing(PKC_STREAM_BUS, m_image.tapBusPos, nullptr, 0, nullptr);
    }
    m_image.tapCd = cd;
    m_image.tapBus = bus;
    if (!cd)
        m_image.tappedCd.clear();
    if (!bus) {
        m_image.tappedBus.clear();
        m_image.tapBusLost = 0;
    }
}

void AmigaEmulator::PumpCdBusTaps(uint64_t frame)
{
    if (m_image.tapCd && HasStream(PKC_STREAM_CD)) {
        const auto recs = GetCdTrace();
        uint32_t newestCommand = 0;
        for (const auto& r : recs)
            if (!(r.flags & core::kCdTraceUnsolicited))
                newestCommand = r.seq;
        const uint32_t newest = recs.empty() ? 0 : recs.back().seq;
        for (const auto& r : recs) {
            if (r.seq <= m_image.tapCdFloor || m_image.tapCdTaken.count(r.seq))
                continue;
            bool done = r.t[core::kCdReplied].Set();
            if (done && (r.flags & core::kCdTraceDataRead) && !r.t[core::kCdFirstUnit].Set())
                done = newestCommand > r.seq; // a read waits for its first sector
            if (!done && newest - r.seq < 48)
                continue; // still in the ring for a while yet
            m_image.tapCdTaken.insert(r.seq);
            if (m_image.tappedCd.size() < kMaxTapped)
                m_image.tappedCd.push_back({frame, r});
        }
        // Seqs that can no longer come back from the core.
        while (!m_image.tapCdTaken.empty() && newest - *m_image.tapCdTaken.begin() >= 64)
            m_image.tapCdTaken.erase(m_image.tapCdTaken.begin());
    }
    if (m_image.tapBus && HasStream(PKC_STREAM_BUS)) {
        constexpr int kMax = 256; // the core's ring
        m_tapScratch.resize(kMax * sizeof(core::BusEventRecord));
        uint32_t lost = 0;
        const int n =
            ReadPositionRing(PKC_STREAM_BUS, m_image.tapBusPos, m_tapScratch.data(), kMax, &lost);
        m_image.tapBusLost += lost;
        const auto* ev = reinterpret_cast<const core::BusEventRecord*>(m_tapScratch.data());
        for (int i = 0; i < n; ++i) {
            if (m_image.tappedBus.size() >= kMaxTapped) {
                m_image.tapBusLost += static_cast<uint64_t>(n - i);
                break;
            }
            m_image.tappedBus.push_back({frame, ev[i]});
        }
    }
}

void AmigaEmulator::DrainCdBusTaps(std::vector<TappedCd>& cd, std::vector<TappedBus>& bus,
                                   uint64_t& lostBus)
{
    cd.insert(cd.end(), m_image.tappedCd.begin(), m_image.tappedCd.end());
    bus.insert(bus.end(), m_image.tappedBus.begin(), m_image.tappedBus.end());
    m_image.tappedCd.clear();
    m_image.tappedBus.clear();
    lostBus += m_image.tapBusLost;
    m_image.tapBusLost = 0;
}

std::vector<AmigaEmulator::PendingKeyInfo> AmigaEmulator::GetPendingKeys() const
{
    std::vector<PendingKeyInfo> out;
    out.reserve(m_pendingKeys.size());
    for (const auto& pk : m_pendingKeys)
        out.push_back({pk.code, pk.pressFrame, pk.durationFrames});
    return out;
}

AmigaEmulator::KeyPress AmigaEmulator::PressKey(int retroKeyCode, uint32_t durationFrames,
                                                const std::vector<int>& modifiers)
{
    return PressKeyAt(retroKeyCode, m_totalFrameCount, durationFrames, modifiers);
}

AmigaEmulator::KeyPress AmigaEmulator::PressKeyAt(int retroKeyCode, uint64_t pressFrame,
                                                  uint32_t durationFrames,
                                                  const std::vector<int>& modifiers)
{
    const uint32_t hold = std::max<uint32_t>(durationFrames, 1);
    uint64_t start = std::max(pressFrame, m_totalFrameCount);

    // A press may not begin while the same key is still down from an earlier one, or
    // the guest never sees the key-up that separates them and two presses read as one.
    // Find the last frame on which any code involved in this press is still occupied -
    // by a live hold or by an already-queued press - and start after it. This is what
    // makes repeated press_key calls on a paused machine queue instead of collapsing.
    uint64_t busyUntil = 0;
    auto noteBusy = [&](int code) {
        if (auto it = m_injectedKeys.find(code); it != m_injectedKeys.end())
            busyUntil = std::max(busyUntil, it->second);
        for (const auto& pk : m_pendingKeys) {
            if (pk.code == code)
                busyUntil = std::max(busyUntil, pk.pressFrame + pk.durationFrames);
        }
    };
    for (int mod : modifiers)
        noteBusy(mod);
    noteBusy(retroKeyCode);

    // busyUntil is the release frame of the blocking press; +1 leaves one frame with the
    // key up between them, which is the gap a keyboard-scanning program needs to count
    // two distinct keystrokes.
    const bool queued = busyUntil > 0 && start <= busyUntil;
    if (queued)
        start = busyUntil + 1;

    // Modifiers go down a frame ahead of the key and come up with it. The core turns one
    // frame's key events into Amiga key codes in RetroKey order, and every modifier's code is
    // above every character's: pressed on the same frame, Shift+A reached the Amiga as A
    // then Shift, and typed "a". Coming up together is harmless - the key's code is lower,
    // so it goes up first.
    const uint64_t keyStart = modifiers.empty() ? start : start + 1;
    const uint64_t releaseFrame = keyStart + hold;

    auto schedule = [&](int code, uint64_t at) {
        if (at <= m_totalFrameCount) {
            auto& frame = m_injectedKeys[code];
            frame = std::max(frame, releaseFrame);
            QueueCoreKey(true, code);
        } else {
            m_pendingKeys.push_back({code, at, static_cast<uint32_t>(releaseFrame - at)});
        }
    };

    for (int mod : modifiers)
        schedule(mod, start);
    schedule(retroKeyCode, keyStart);
    return KeyPress{keyStart, releaseFrame, queued};
}

bool AmigaEmulator::IsInjectedKeyHeld(int retroKeyCode) const
{
    return m_injectedKeys.count(retroKeyCode) > 0;
}

void AmigaEmulator::ClearInjectedKeys()
{
    for (const auto& [code, frame] : m_injectedKeys) {
        QueueCoreKey(false, code);
    }
    m_injectedKeys.clear();
    m_pendingKeys.clear();
}

// Per-frame injected-key housekeeping: start any press whose frame has arrived, then
// release any hold that has expired. Called once per emulated frame from RunOneRetroFrame.
void AmigaEmulator::ClearExpiredInjectedKeys()
{
    for (auto it = m_pendingKeys.begin(); it != m_pendingKeys.end();) {
        if (m_totalFrameCount >= it->pressFrame) {
            auto& frame = m_injectedKeys[it->code];
            frame = std::max(frame, m_totalFrameCount + it->durationFrames);
            QueueCoreKey(true, it->code);
            it = m_pendingKeys.erase(it);
        } else {
            ++it;
        }
    }

    for (auto it = m_injectedKeys.begin(); it != m_injectedKeys.end();) {
        if (m_totalFrameCount >= it->second) {
            QueueCoreKey(false, it->first);
            it = m_injectedKeys.erase(it);
        } else {
            ++it;
        }
    }
}

void AmigaEmulator::SetInjectedJoypadButton(int port, int retroPadId, bool down)
{
    if (port < 0 || port >= kJoypadPorts || retroPadId < 0 || retroPadId >= 16)
        return;
    m_injectedJoyButtons[port][retroPadId] = down;
}

void AmigaEmulator::ClearInjectedJoypad(int port)
{
    if (port < 0 || port >= kJoypadPorts)
        return;
    for (bool& b : m_injectedJoyButtons[port])
        b = false;
}

uint32_t AmigaEmulator::GetInjectedJoypadMask(int port) const
{
    if (port < 0 || port >= kJoypadPorts)
        return 0;
    uint32_t mask = 0;
    for (int i = 0; i < 16; ++i) {
        if (m_injectedJoyButtons[port][i])
            mask |= (1u << i);
    }
    return mask;
}

bool AmigaEmulator::IsJoypadPortActive(int port) const
{
    return port >= 0 && port < kJoypadPorts && m_joypadPortActive[port];
}

bool AmigaEmulator::EnsureJoypadPortDevice(int port)
{
    if (port < 0 || port >= kJoypadPorts)
        return false;
    if (m_joypadPortActive[port])
        return true;
    if (!m_coreLoaded || !m_core)
        return false;
    // A configured analog joystick or light pen keeps the port; it takes the joypad buttons
    // as its own fire buttons.
    if (PortDeviceRegistration(port) != 0) {
        m_joypadPortActive[port] = true;
        return true;
    }

    // Port 0 mirrors SetControllerType()'s device selection (a CD32 pad is still a
    // joypad as far as injection is concerned); port 1 is always a plain joystick,
    // because the Amiga's port 0 has no CD32 pad variant worth emulating here.
    const char* device = port == 0 ? JoystickPortDevice() : "joystick";
    core::Logger::Info("Emulator: Registering joypad on pad slot {} ({})", port, device);
    SetCorePortDevice(port == 0 ? 1 : 0, device);
    m_joypadPortActive[port] = true;
    return true;
}

void AmigaEmulator::SetKeyState(RetroKey key, bool down)
{
    if (down) {
        m_pressedKeys.insert(static_cast<int>(key));
    } else {
        m_pressedKeys.erase(static_cast<int>(key));
    }
}

void AmigaEmulator::SendKeyEvent(bool down, RetroKey key)
{
    SetKeyState(key, down);
    // Host input is ignored while a recorded frame is being replayed - accepting it would
    // make the replayed frame diverge from the one that was recorded.
    if (m_replayActive)
        return;
    if (m_inputCaptureEnabled)
        m_pendingKeyEvents.push_back({static_cast<uint16_t>(key), down});
    QueueCoreKey(down, static_cast<int>(key));
}

void AmigaEmulator::SetControllerType(ControllerType type)
{
    m_controllerType = type;

    // A configured analog joystick or light pen in the joystick port stays there.
    if (m_coreLoaded && m_core && PortDeviceRegistration(0) == 0) {
        // The adapter knows the CD32 pad's device id (SET_CONTROLLER_INFO).
        const char* device = JoystickPortDevice();
        core::Logger::Info("Emulator: the joystick port is a {}", device);
        SetCorePortDevice(1, device);
    }
}

void AmigaEmulator::SetKeyboardJoystickEnabled(bool enabled)
{
    m_keyboardJoystickEnabled = enabled;
    if (!enabled) {
        std::memset(m_kbJoyButtons, 0, sizeof(m_kbJoyButtons));
    }
}

void AmigaEmulator::SetKeyboardJoyButton(int retroId, bool down)
{
    if (retroId >= 0 && retroId < 16) {
        m_kbJoyButtons[retroId] = down;
    }
}

void AmigaEmulator::SetInputConfig(const core::InputConfig& cfg)
{
    const bool optionsChanged = !(cfg.analogMouse == m_inputConfig.analogMouse) ||
                                core::IsLightDevice(cfg.portDevices[1]) != HasLightPen();
    m_inputConfig = cfg;
    ++m_inputConfigGeneration;
    // The analog stick mouse and a light pen's mouse speed are core options, answered from here
    // by ResolveCoreVariable.
    if (optionsChanged)
        m_variablesUpdated = true;
    ApplyPortDevices(false);
    if (!HasLightPen())
        ReleaseInjectedLightPen();
    // A source moved off the mouse port: if PollGamepad took the port for it and nothing is
    // routed there any more, the mouse gets it back now rather than at the next restart.
    bool anyOnPort0 = m_inputConfig.keyboardJoystick.routing.amigaPort == 0 ||
                      m_inputConfig.defaultPad.routing.amigaPort == 0;
    for (const auto& [name, pad] : m_inputConfig.pads)
        anyOnPort0 = anyOnPort0 || pad.routing.amigaPort == 0;
    if (!anyOnPort0) {
        std::memset(m_hostPort1Buttons, 0, sizeof(m_hostPort1Buttons));
        if (m_hostClaimedPort1 && GetInjectedJoypadMask(1) == 0 && m_coreLoaded && m_core &&
            PortDeviceRegistration(1) == 0) {
            core::Logger::Info("Emulator: Releasing pad slot 1 back to the mouse");
            SetCorePortDevice(0, "none");
            m_joypadPortActive[1] = false;
        }
        m_hostClaimedPort1 = false;
    }
}

uint32_t AmigaEmulator::GetHostJoypadMask(int amigaPort) const
{
    if (amigaPort != 0 && amigaPort != 1)
        return 0;
    const bool* buttons = amigaPort == 1 ? m_joypadButtons : m_hostPort1Buttons;
    uint32_t mask = 0;
    for (int i = 0; i < 16; ++i)
        if (buttons[i])
            mask |= 1u << i;
    return mask;
}

core::PortDevice AmigaEmulator::GetPortDevice(int amigaPort) const
{
    return amigaPort == 0 || amigaPort == 1 ? m_inputConfig.portDevices[amigaPort]
                                            : core::PortDevice::Default;
}

// The core API's name for a configured port device (peekaboo.port.<n>.device).
static const char* PortDeviceApiName(core::PortDevice device)
{
    switch (device) {
        case core::PortDevice::Analog:
            return "analog";
        case core::PortDevice::LightPen:
            return "lightpen";
        case core::PortDevice::LightGun:
            return "lightgun";
        case core::PortDevice::Default:
            break;
    }
    return "joystick";
}

void AmigaEmulator::SetCorePortDevice(int amigaPort, const char* device)
{
    const std::string line = "peekaboo.port." + std::to_string(amigaPort) + ".device=" + device;
    if (const auto applied = m_core.ApplyConfig(line); !applied)
        core::Logger::Warn("Emulator: {}: {}", line, applied.error());
}

const char* AmigaEmulator::JoystickPortDevice() const
{
    return m_controllerType == ControllerType::CD32Controller ? "cd32" : "joystick";
}

unsigned AmigaEmulator::PortDeviceRegistration(int libretroPort) const
{
    if (libretroPort != 0 && libretroPort != 1)
        return 0;
    switch (GetPortDevice(libretroPort == 0 ? 1 : 0)) {
        case core::PortDevice::Analog:
            return RETRO_DEVICE_PUAE_ANALOG;
        case core::PortDevice::LightPen:
            return RETRO_DEVICE_PUAE_LIGHTPEN;
        case core::PortDevice::LightGun:
            return RETRO_DEVICE_PUAE_LIGHTGUN;
        case core::PortDevice::Default:
            break;
    }
    return 0;
}

void AmigaEmulator::ApplyPortDevices(bool force)
{
    if (!m_core || (!m_coreLoaded && !force))
        return;
    for (int lp = 0; lp < kJoypadPorts; ++lp) {
        const unsigned want = PortDeviceRegistration(lp);
        if (want != 0) {
            if (force || m_registeredPortDevice[lp] != want) {
                core::Logger::Info("Emulator: pad slot {} (Amiga port {}) is a {}", lp,
                                   lp == 0 ? 1 : 0,
                                   core::PortDeviceName(GetPortDevice(lp == 0 ? 1 : 0)));
                SetCorePortDevice(lp == 0 ? 1 : 0,
                                  PortDeviceApiName(GetPortDevice(lp == 0 ? 1 : 0)));
                m_joypadPortActive[lp] = true;
            }
        } else if (m_registeredPortDevice[lp] != 0) {
            // Back to what the joystick handling gives the port: the joystick or CD32 pad in
            // the joystick port, the mouse (nothing on pad slot 1) in the mouse port.
            // An injected joystick (set_joystick) in the mouse port keeps it.
            const char* device = GetInjectedJoypadMask(1) != 0 ? "joystick" : "none";
            if (lp == 0)
                device = JoystickPortDevice();
            core::Logger::Info("Emulator: pad slot {} back to {}", lp, device);
            SetCorePortDevice(lp == 0 ? 1 : 0, device);
            m_joypadPortActive[lp] = std::strcmp(device, "none") != 0;
            if (lp == 1)
                m_hostClaimedPort1 = false;
        }
        m_registeredPortDevice[lp] = want;
    }
}

void AmigaEmulator::SetHostLightPen(const core::PenPoint& point, bool trigger)
{
    m_hostPen.point = point;
    m_hostPen.trigger = trigger;
}

void AmigaEmulator::SetInjectedLightPen(const std::optional<core::PenPoint>& point,
                                        std::optional<bool> trigger)
{
    if (point)
        m_injectedPenPoint = point;
    if (trigger)
        m_injectedPenTrigger = trigger;
}

void AmigaEmulator::ReleaseInjectedLightPen()
{
    m_injectedPenPoint.reset();
    m_injectedPenTrigger.reset();
}

AmigaEmulator::LightPenState AmigaEmulator::GetLightPen() const
{
    LightPenState pen = m_hostPen;
    if (m_injectedPenPoint)
        pen.point = *m_injectedPenPoint;
    if (m_injectedPenTrigger)
        pen.trigger = *m_injectedPenTrigger;
    return pen;
}

void AmigaEmulator::SetInjectedAnalogAxis(int amigaPort, int axis, int16_t value)
{
    if ((amigaPort == 0 || amigaPort == 1) && axis >= 0 && axis < kAnalogAxes)
        m_injectedAnalog[amigaPort][axis] = value;
}

void AmigaEmulator::ClearInjectedAnalog(int amigaPort)
{
    if (amigaPort == 0 || amigaPort == 1)
        for (auto& axis : m_injectedAnalog[amigaPort])
            axis.reset();
}

int16_t AmigaEmulator::GetAnalogAxis(int amigaPort, int axis) const
{
    if ((amigaPort != 0 && amigaPort != 1) || axis < 0 || axis >= kAnalogAxes)
        return 0;
    if (const auto& injected = m_injectedAnalog[amigaPort][axis])
        return *injected;
    return m_hostAnalog[amigaPort][axis];
}

bool AmigaEmulator::IsAnalogAxisInjected(int amigaPort, int axis) const
{
    return (amigaPort == 0 || amigaPort == 1) && axis >= 0 && axis < kAnalogAxes &&
           m_injectedAnalog[amigaPort][axis].has_value();
}

#ifndef ADM_NO_GL
// core::PadInputs() names GLFW's standard gamepad layout by number.
static_assert(GLFW_GAMEPAD_BUTTON_A == 0 && GLFW_GAMEPAD_BUTTON_Y == 3 &&
              GLFW_GAMEPAD_BUTTON_BACK == 6 && GLFW_GAMEPAD_BUTTON_GUIDE == 8 &&
              GLFW_GAMEPAD_BUTTON_RIGHT_THUMB == 10 && GLFW_GAMEPAD_BUTTON_DPAD_UP == 11 &&
              GLFW_GAMEPAD_BUTTON_DPAD_RIGHT == 12 && GLFW_GAMEPAD_BUTTON_DPAD_DOWN == 13 &&
              GLFW_GAMEPAD_BUTTON_DPAD_LEFT == 14);
static_assert(GLFW_GAMEPAD_AXIS_LEFT_X == 0 && GLFW_GAMEPAD_AXIS_LEFT_Y == 1 &&
              GLFW_GAMEPAD_AXIS_RIGHT_X == 2 && GLFW_GAMEPAD_AXIS_RIGHT_Y == 3 &&
              GLFW_GAMEPAD_AXIS_LEFT_TRIGGER == 4 && GLFW_GAMEPAD_AXIS_RIGHT_TRIGGER == 5);
#endif

void AmigaEmulator::PollGamepad()
{
    if (!m_core)
        return;

    // Host joystick state per Amiga port, rebuilt from scratch every poll: [0] is the mouse
    // port (pad slot 1), [1] the joystick port (pad slot 0).
    bool port[2][16] = {};
    bool wantPort0 = false;
    const uint64_t frame = m_totalFrameCount;

    auto route = [&](bool held[16], const core::JoystickRouting& routing) {
        if (routing.amigaPort != 0 && routing.amigaPort != 1)
            return;
        core::ApplyAutofire(held, routing, frame);
        for (int i = 0; i < 16; ++i)
            port[routing.amigaPort][i] = port[routing.amigaPort][i] || held[i];
        if (routing.amigaPort == 0)
            wantPort0 = true;
    };

    // Keyboard joystick: the view sets m_kbJoyButtons from the configured keys.
    if (m_keyboardJoystickEnabled) {
        bool held[16];
        std::copy(std::begin(m_kbJoyButtons), std::end(m_kbJoyButtons), held);
        route(held, m_inputConfig.keyboardJoystick.routing);
    }

    std::unordered_set<int> padKeys;
    // Each port's sticks: the most deflected of the controllers routed there, axis by axis.
    int16_t analog[2][kAnalogAxes] = {};
#ifndef ADM_NO_GL
    const auto& padInputs = core::PadInputs();
    for (int joyId : m_connectedJoystickIds) {
        GLFWgamepadstate gpState;
        if (!glfwGetGamepadState(joyId, &gpState))
            continue;
        const char* rawName = glfwGetJoystickName(joyId);
        const std::string controllerName = rawName ? rawName : "";
        const core::PadConfig& pad = m_inputConfig.PadFor(controllerName);
        if (pad.routing.amigaPort == 0 || pad.routing.amigaPort == 1) {
            for (int axis = 0; axis < kAnalogAxes; ++axis) {
                const int16_t v = core::AnalogAxisFromUnit(gpState.axes[axis]);
                int16_t& slot = analog[pad.routing.amigaPort][axis];
                if (std::abs(v) > std::abs(slot))
                    slot = v;
            }
        }

        bool held[16] = {};
        bool active = false;
        for (const auto& input : padInputs) {
            const bool pressed = input.axis
                                     ? gpState.axes[input.index] * static_cast<float>(input.sign) >
                                           core::kPadAxisThreshold
                                     : gpState.buttons[input.index] == GLFW_PRESS;
            if (!pressed)
                continue;
            active = true;
            auto it = pad.bindings.find(input.name);
            if (it == pad.bindings.end())
                continue;
            const core::InputTarget& target = it->second;
            if (target.kind == core::InputTarget::Kind::Joypad && target.code >= 0 &&
                target.code < 16)
                held[target.code] = true;
            else if (target.kind == core::InputTarget::Kind::Key)
                padKeys.insert(target.code);
        }

        // The CD32 pad / joystick choice is the joystick port's: a controller in use there
        // switches the port to the device type chosen for it.
        if (active && pad.routing.amigaPort == 1 && !controllerName.empty()) {
            ControllerType preferredType = ControllerType::StandardJoystick;
            auto it = m_controllerConfigs.find(controllerName);
            if (it != m_controllerConfigs.end())
                preferredType = it->second;
            if (m_controllerType != preferredType) {
                core::Logger::Info(
                    "Emulator: Input active from '{}'. Switching to {}", controllerName,
                    (preferredType == ControllerType::CD32Controller) ? "CD32" : "Joystick");
                SetControllerType(preferredType);
            }
        }
        route(held, pad.routing);
    }
#endif

    std::copy(std::begin(port[1]), std::end(port[1]), m_joypadButtons);
    std::copy(std::begin(port[0]), std::end(port[0]), m_hostPort1Buttons);
    std::memcpy(m_hostAnalog, analog, sizeof(m_hostAnalog));
    // The mouse port only becomes a joystick port when something routed there is used, so
    // configuring it alone does not take the mouse away from a machine that needs it.
    if (wantPort0 && GetHostJoypadMask(0) != 0 && !m_joypadPortActive[1]) {
        if (EnsureJoypadPortDevice(1))
            m_hostClaimedPort1 = true;
    }

    // Controller inputs bound to Amiga keys: one press when the first binding goes down, one
    // release when the last comes up.
    for (int code : padKeys)
        if (!m_padHeldKeys.count(code))
            SendKeyEvent(true, static_cast<RetroKey>(code));
    for (int code : m_padHeldKeys)
        if (!padKeys.count(code))
            SendKeyEvent(false, static_cast<RetroKey>(code));
    m_padHeldKeys.swap(padKeys);
}

std::vector<AmigaEmulator::ConnectedController> AmigaEmulator::GetConnectedControllers() const
{
    std::vector<ConnectedController> controllers;
#ifndef ADM_NO_GL
    controllers.reserve(m_connectedJoystickIds.size());
    for (int id : m_connectedJoystickIds) {
        ConnectedController c;
        c.id = id;
        const char* name = glfwGetJoystickName(id);
        c.name = name ? name : "Unknown Controller";

        auto it = m_controllerConfigs.find(c.name);
        if (it != m_controllerConfigs.end()) {
            c.type = it->second;
        } else {
            c.type = ControllerType::StandardJoystick;
        }
        controllers.push_back(c);
    }
#endif
    return controllers;
}

void AmigaEmulator::RefreshConnectedControllers()
{
    m_connectedJoystickIds.clear();
#ifndef ADM_NO_GL
    for (int id = GLFW_JOYSTICK_1; id <= GLFW_JOYSTICK_LAST; ++id) {
        if (glfwJoystickPresent(id))
            m_connectedJoystickIds.push_back(id);
    }
#endif
}

void AmigaEmulator::SetControllerType(const std::string& controllerName, ControllerType type)
{
    m_controllerConfigs[controllerName] = type;
}

/*
    // Try gamepad API first (has standard mapping)
    GLFWgamepadstate gpState;
    if (glfwGetGamepadState(joyId, &gpState)) {
        // D-pad
        m_joypadButtons[RETRO_DEVICE_ID_JOYPAD_UP] = gpState.buttons[GLFW_GAMEPAD_BUTTON_DPAD_UP];
        m_joypadButtons[RETRO_DEVICE_ID_JOYPAD_DOWN] =
            gpState.buttons[GLFW_GAMEPAD_BUTTON_DPAD_DOWN];
        m_joypadButtons[RETRO_DEVICE_ID_JOYPAD_LEFT] =
            gpState.buttons[GLFW_GAMEPAD_BUTTON_DPAD_LEFT];
        m_joypadButtons[RETRO_DEVICE_ID_JOYPAD_RIGHT] =
            gpState.buttons[GLFW_GAMEPAD_BUTTON_DPAD_RIGHT];

        // Also use left analog stick as d-pad (threshold 0.5)
        if (gpState.axes[GLFW_GAMEPAD_AXIS_LEFT_X] < -0.5f)
            m_joypadButtons[RETRO_DEVICE_ID_JOYPAD_LEFT] = true;
        if (gpState.axes[GLFW_GAMEPAD_AXIS_LEFT_X] > 0.5f)
            m_joypadButtons[RETRO_DEVICE_ID_JOYPAD_RIGHT] = true;
        if (gpState.axes[GLFW_GAMEPAD_AXIS_LEFT_Y] < -0.5f)
            m_joypadButtons[RETRO_DEVICE_ID_JOYPAD_UP] = true;
        if (gpState.axes[GLFW_GAMEPAD_AXIS_LEFT_Y] > 0.5f)
            m_joypadButtons[RETRO_DEVICE_ID_JOYPAD_DOWN] = true;

        // Face buttons: map Xbox/PS layout to libretro
        // GLFW A (south) -> libretro B (fire 1 / CD32 Red)
        // GLFW B (east)  -> libretro A (fire 2 / CD32 Blue)
        // GLFW X (west)  -> libretro Y (CD32 Green)
        // GLFW Y (north) -> libretro X (CD32 Yellow)
        m_joypadButtons[RETRO_DEVICE_ID_JOYPAD_B] = gpState.buttons[GLFW_GAMEPAD_BUTTON_A];
        m_joypadButtons[RETRO_DEVICE_ID_JOYPAD_A] = gpState.buttons[GLFW_GAMEPAD_BUTTON_B];
        m_joypadButtons[RETRO_DEVICE_ID_JOYPAD_Y] = gpState.buttons[GLFW_GAMEPAD_BUTTON_X];
        m_joypadButtons[RETRO_DEVICE_ID_JOYPAD_X] = gpState.buttons[GLFW_GAMEPAD_BUTTON_Y];

        // Shoulder buttons (CD32 Fwd/Rwd)
        m_joypadButtons[RETRO_DEVICE_ID_JOYPAD_L] =
            gpState.buttons[GLFW_GAMEPAD_BUTTON_LEFT_BUMPER];
        m_joypadButtons[RETRO_DEVICE_ID_JOYPAD_R] =
            gpState.buttons[GLFW_GAMEPAD_BUTTON_RIGHT_BUMPER];

        // Start/Select (CD32 Play/Pause)
        m_joypadButtons[RETRO_DEVICE_ID_JOYPAD_START] = gpState.buttons[GLFW_GAMEPAD_BUTTON_START];
        m_joypadButtons[RETRO_DEVICE_ID_JOYPAD_SELECT] = gpState.buttons[GLFW_GAMEPAD_BUTTON_BACK];

        return;
    }

    // Fallback: raw joystick API for unrecognized controllers
    int axisCount = 0;
    const float* axes = glfwGetJoystickAxes(joyId, &axisCount);
    int btnCount = 0;
    const unsigned char* buttons = glfwGetJoystickButtons(joyId, &btnCount);

    if (axes && axisCount >= 2) {
        if (axes[0] < -0.5f)
            m_joypadButtons[RETRO_DEVICE_ID_JOYPAD_LEFT] = true;
        if (axes[0] > 0.5f)
            m_joypadButtons[RETRO_DEVICE_ID_JOYPAD_RIGHT] = true;
        if (axes[1] < -0.5f)
            m_joypadButtons[RETRO_DEVICE_ID_JOYPAD_UP] = true;
        if (axes[1] > 0.5f)
            m_joypadButtons[RETRO_DEVICE_ID_JOYPAD_DOWN] = true;
    }

    if (buttons) {
        // Map first two buttons as fire 1 and fire 2
        if (btnCount > 0)
            m_joypadButtons[RETRO_DEVICE_ID_JOYPAD_B] = buttons[0];
        if (btnCount > 1)
            m_joypadButtons[RETRO_DEVICE_ID_JOYPAD_A] = buttons[1];
        if (btnCount > 2)
            m_joypadButtons[RETRO_DEVICE_ID_JOYPAD_Y] = buttons[2];
        if (btnCount > 3)
            m_joypadButtons[RETRO_DEVICE_ID_JOYPAD_X] = buttons[3];
        if (btnCount > 4)
            m_joypadButtons[RETRO_DEVICE_ID_JOYPAD_L] = buttons[4];
        if (btnCount > 5)
            m_joypadButtons[RETRO_DEVICE_ID_JOYPAD_R] = buttons[5];
        if (btnCount > 6)
            m_joypadButtons[RETRO_DEVICE_ID_JOYPAD_START] = buttons[6];
        if (btnCount > 7)
    }
}
*/

// --- Audio ---

namespace {

// Single teardown implementations for the audio device and resampler — the class used to carry
// four hand-written copies of these cleanup sequences that had to stay in sync.
void DestroyAudioDevice(ma_device*& dev)
{
    if (!dev)
        return;
    ma_device_stop(dev);
    ma_device_uninit(dev);
    delete dev;
    dev = nullptr;
}

void DestroyAudioResampler(void*& rs)
{
    if (!rs)
        return;
    ma_resampler_uninit(static_cast<ma_resampler*>(rs), nullptr);
    delete static_cast<ma_resampler*>(rs);
    rs = nullptr;
}

} // namespace

// Temp disk images are named per emulator instance - but m_instanceId is a process-local
// counter, so a second Peekaboo process starts at 0 again and lands on the same filename.
// The core reads sectors out of that file lazily while the guest boots, so a collision does
// not fail loudly: the disk simply changes underneath a running machine. Folding the process
// id in makes the name unique across processes as well as within one.
//
// Found by the scenario harness: two concurrent CTest jobs both mounting a disk produced a
// mid-run divergence at frame 319 that reproduced nowhere else.
std::string AmigaEmulator::TempImageTag() const
{
#ifdef _WIN32
    const unsigned long pid = static_cast<unsigned long>(GetCurrentProcessId());
#else
    const unsigned long pid = static_cast<unsigned long>(getpid());
#endif
    return std::to_string(pid) + "_" + std::to_string(m_instanceId);
}

void AmigaEmulator::InitAudio()
{
    if (!m_audioDeviceEnabled)
        return;

    // Reloading a game does not change the host audio device. Tearing down and
    // recreating the CoreAudio device on every reload exhausts the macOS audio HAL
    // after a handful of cycles (e.g. flicking through boot-block previews crashed
    // the emulator on ~the 9th load). Reuse the existing device when the core sample
    // rate is unchanged; just flush stale samples from the ring buffer.
    uint32_t coreRate = static_cast<uint32_t>(m_coreSampleRate);
    // (a push output that was lost and never reopened is not reused: it is opened again below)
    if (m_audioInitialized && m_audioInitCoreRate == coreRate && m_pushActive &&
        m_pushOut->IsOpen()) {
        // Nothing queued belongs to the new session.
        m_pushOut->Flush();
        m_pushLastWrite = {};
        m_pushQueuedEma = m_audioCushion.PushSetpoint();
        return;
    }
    if (m_audioInitialized && m_audioInitCoreRate == coreRate && !m_pushActive) {
        // Stop the device before touching the ring. AudioDeviceCallback reads m_audioRing and
        // both positions on the audio thread, so clearing them underneath a running device is a
        // data race - and the two unpaired position stores let a callback observe the old read
        // position against a zeroed write position, which reads as a nearly full ring of stale
        // zeros. Stopping is cheap and, unlike uninit, does not touch the host audio HAL, so the
        // device reuse this path exists for is preserved.
        const bool wasStarted = m_audioDevice && ma_device_is_started(m_audioDevice);
        if (wasStarted)
            ma_device_stop(m_audioDevice);

        m_audioWritePos.store(0);
        m_audioReadPos.store(0);
        std::memset(m_audioRing, 0, sizeof(m_audioRing));
        // The ring was just emptied, so the cushion has to be rebuilt before output resumes.
        m_audioPrimed.store(false, std::memory_order_release);
        m_audioLastOutL = 0.0f;
        m_audioLastOutR = 0.0f;

        if (wasStarted && ma_device_start(m_audioDevice) != MA_SUCCESS) {
            core::Logger::Error("Emulator: Failed to restart emulator audio device after flush");
            ShutdownAudio();
            return;
        }
        return;
    }

    ShutdownAudio();

#ifdef _WIN32
    if (OpenPushOutput(coreRate))
        return;
#endif

    m_audioDevice = new ma_device;

    // Open at native device rate — miniaudio handles conversion from our callback rate
    ma_device_config config = ma_device_config_init(ma_device_type_playback);
    config.playback.format = ma_format_f32;
    config.playback.channels = 2;
    config.sampleRate = 0; // Use native device rate
    config.dataCallback = AudioDeviceCallback;
    config.pUserData = this;
    // 10 ms periods. Whatever the device queues is latency against the picture, and the old
    // 1024-frame period measured a mean of 58 ms queued in WASAPI (3 x 1024 frames); 10 ms
    // periods measure 19.5 ms. Producer jitter is the ring's job, not the device's.
    config.periodSizeInMilliseconds = 10;

    if (ma_device_init(nullptr, &config, m_audioDevice) != MA_SUCCESS) {
        core::Logger::Error("Emulator: Failed to initialize emulator audio device");
        delete m_audioDevice;
        m_audioDevice = nullptr;
        return;
    }

    ma_device_set_master_volume(m_audioDevice, VolumeGain());
    m_deviceSampleRate = m_audioDevice->sampleRate;
    uint32_t coreSampleRate = static_cast<uint32_t>(m_coreSampleRate);

    // What the device queues behind the ring. WASAPI's low-latency shared mode hands back a
    // buffer that is not period x periods, so ask it directly there.
    m_audioDevicePeriodFrames = m_audioDevice->playback.internalPeriodSizeInFrames;
    m_audioDeviceBufferFrames = m_audioDevice->playback.internalPeriodSizeInFrames *
                                m_audioDevice->playback.internalPeriods;
#ifdef MA_SUPPORT_WASAPI
    if (m_audioDevice->pContext->backend == ma_backend_wasapi &&
        m_audioDevice->wasapi.actualBufferSizeInFramesPlayback != 0)
        m_audioDeviceBufferFrames = m_audioDevice->wasapi.actualBufferSizeInFramesPlayback;
#endif

    // Set up resampler if rates differ
    m_needsResampling = (m_deviceSampleRate != coreSampleRate);
    if (m_needsResampling) {
        auto* resampler = new ma_resampler;
        ma_resampler_config resamplerConfig = ma_resampler_config_init(
            ma_format_f32, 2, coreSampleRate, m_deviceSampleRate, ma_resample_algorithm_linear);
        if (ma_resampler_init(&resamplerConfig, nullptr, resampler) != MA_SUCCESS) {
            core::Logger::Error("Emulator: Failed to initialize audio resampler");
            delete resampler;
            m_needsResampling = false;
        } else {
            m_audioResampler = resampler;
        }
    }

    m_audioWritePos.store(0);
    m_audioReadPos.store(0);
    std::memset(m_audioRing, 0, sizeof(m_audioRing));

    // Cushion the ring by two emulated frames' worth of audio, and never less than 2048 frames
    // (~46 ms at 44.1 kHz). The core hands over a whole frame's audio at once (882 frames at PAL,
    // 484-1600 on a demo that reprograms Paula every tick), up to a host refresh late, while the
    // device takes 10 ms at a time, so the ring has to ride out a block plus a refresh of jitter.
    // Every frame of cushion is also latency against the picture: four frames here, behind
    // 1024-frame device periods, played music-synced demos ~6 fields late. m_audioCushion holds
    // the ring at this target instead of letting a catch-up burst leave it deeper for good.
    const double framesPerAmigaFrame =
        (m_targetFps > 1.0) ? (m_coreSampleRate / m_targetFps) : 882.0;
    m_audioTargetFrames = static_cast<uint32_t>(framesPerAmigaFrame * 2.0);
    m_audioTargetFrames =
        std::clamp<uint32_t>(m_audioTargetFrames, 2048, static_cast<uint32_t>(kAudioRingSize / 4));
    // The floor is judged over a second of output.
    m_audioCushion.Reset(m_audioTargetFrames, static_cast<uint32_t>(framesPerAmigaFrame),
                         m_audioDevicePeriodFrames, m_deviceSampleRate);
    m_audioPrimed.store(false, std::memory_order_release);
    m_audioLastOutL = 0.0f;
    m_audioLastOutR = 0.0f;

    if (ma_device_start(m_audioDevice) != MA_SUCCESS) {
        core::Logger::Error("Emulator: Failed to start emulator audio device");
        DestroyAudioResampler(m_audioResampler);
        DestroyAudioDevice(m_audioDevice);
        m_needsResampling = false;
        return;
    }

    m_audioInitialized = true;
    m_audioInitCoreRate = coreRate;
}

void AmigaEmulator::ShutdownAudio()
{
    if (!m_audioInitialized)
        return;

    if (m_pushOut) {
        m_pushOut->Close();
        m_pushOut.reset();
    }
    m_pushActive = false;
    DestroyAudioDevice(m_audioDevice);
    DestroyAudioResampler(m_audioResampler);

    m_needsResampling = false;
    m_audioInitialized = false;
}

bool AmigaEmulator::StartVideoRecording(const std::string& path, const VideoCaptureOptions& options,
                                        std::string& outError)
{
    outError.clear();
    if (!m_coreLoaded || !m_gameLoaded) {
        outError = "the emulator is not running";
        return false;
    }
    if (IsVideoRecording()) {
        outError = "a recording is already running";
        return false;
    }

    CaptureGeometry geometry;
    if (!GetCaptureGeometry(geometry)) {
        outError = "no frame has been rendered yet";
        return false;
    }
    // A composed film is the composer's picture, at its size and shape, made from the frame.
    const bool composed = static_cast<bool>(options.compose);
    if (composed && (options.composeWidth <= 0 || options.composeHeight <= 0)) {
        outError = "the composed picture has no size";
        return false;
    }
    const int width = composed ? options.composeWidth : geometry.width;
    const int height = composed ? options.composeHeight : geometry.height;
    const int scaleX = composed ? 1 : geometry.scaleX;
    const int scaleY = composed ? 1 : geometry.scaleY;
    const double aspect = composed ? static_cast<double>(width) / height : geometry.aspect;
    // A composed picture has square pixels: its own size is its shape, exactly.
    const int aspectNum = composed ? width : static_cast<int>(std::lround(aspect * 10000.0));
    const int aspectDen = composed ? height : 10000;
    // A frame a field, so the film runs at the field rate the program runs at as it starts, not
    // the one the machine was configured with: 263-line fields on a PAL machine are a 59 fps
    // film, where 50 left the picture 16% behind its sound. Round rather than truncate: a
    // 49.92 Hz PAL machine is a 50 fps film, not a 49 fps one.
    const int fps = static_cast<int>(GetRefreshHz() + 0.5);
    // The core's own rate and its native int16 payload, the same lossless stream the Core audio
    // tap records - not the device rate, which is resampled.
    const uint32_t sampleRate = static_cast<uint32_t>(m_coreSampleRate);

    const auto& info = core::GetVideoCaptureCodecInfo(options.codec);
    if (options.enlargeTo4K && !info.needsFfmpeg) {
        outError = "4K needs one of FFmpeg's codecs: H.264, H.265 or FFV1";
        return false;
    }
    std::unique_ptr<core::VideoCaptureSink> sink;
    if (info.needsFfmpeg) {
        core::FfmpegRecorder::Config config;
        config.path = path;
        config.executable = options.ffmpegExecutable;
        config.codec = options.codec;
        config.quality = options.quality >= 0 ? options.quality : info.defaultQuality;
        config.width = width;
        config.height = height;
        config.scaleX = scaleX;
        config.scaleY = scaleY;
        config.aspectNum = aspectNum;
        config.aspectDen = aspectDen;
        config.enlargeTo4K = options.enlargeTo4K;
        config.fps = fps;
        config.sampleRate = sampleRate;
        auto recorder = std::make_unique<core::FfmpegRecorder>();
        if (!recorder->Begin(config, outError))
            return false;
        sink = std::move(recorder);
    } else {
        core::AviRecorder::Config config;
        config.path = path;
        config.codec = options.codec == core::VideoCaptureCodec::Zmbv
                           ? core::AviRecorder::VideoCodec::Zmbv
                           : core::AviRecorder::VideoCodec::Uncompressed;
        config.width = width;
        config.height = height;
        config.scaleX = scaleX;
        config.scaleY = scaleY;
        config.aspectNum = aspectNum;
        config.aspectDen = aspectDen;
        config.fps = fps;
        config.sampleRate = sampleRate;
        auto recorder = std::make_unique<core::AviRecorder>();
        if (!recorder->Begin(config, outError))
            return false;
        sink = std::move(recorder);
    }

    m_videoCaptureStatus.clear();
    m_captureFramePending = false;
    m_captureFrameScratch.clear(); // nothing to repeat until the first frame of this film
    m_captureFramesRepeated = 0;
    m_videoCapture = std::move(sink);
    m_videoCompose = options.compose;
    m_captureSourceWidth = width;
    m_captureSourceHeight = height;
    core::Logger::Info("Capture: recording {} {}x{} (from {}x{}, shown at {:.4f}){} at {} fps, {} "
                       "Hz audio to '{}'",
                       info.label, m_videoCapture->OutputWidth(), m_videoCapture->OutputHeight(),
                       width, height, aspect, composed ? ", composed" : "", fps, sampleRate,
                       m_videoCapture->Path());
    return true;
}

bool AmigaEmulator::GetCaptureGeometry(CaptureGeometry& out) const
{
    // The size the core last announced through VideoRefreshCallback. Not CaptureFrameRGBA:
    // that reads back the GL texture, so it answers nothing without a context. A film cannot
    // change size part-way through, so this is fixed for the whole recording and a later frame
    // of another size is dropped rather than stretched.
    out.width = static_cast<int>(m_width);
    out.height = static_cast<int>(m_height);
    if (out.width <= 0 || out.height <= 0)
        return false;
    // The shape the emulator window shows, which is what the GIF recorder stretches to as well:
    // the core's own aspect, PAL/NTSC pixel shape included. The frame is enlarged by whole
    // numbers towards it (720x287 becomes 720x574, each lores pixel a sharp 2x2 block; a
    // superhires 1440x287 becomes 1440x1148) and the exact value goes in the file for players
    // that honour it.
    out.aspect = m_aspectRatio > 0.0f ? static_cast<double>(m_aspectRatio) : 4.0 / 3.0;
    core::AviRecorder::ChooseScale(out.width, out.height, out.aspect, out.scaleX, out.scaleY);
    return true;
}

bool AmigaEmulator::GetVideoCaptureSize(int& outWidth, int& outHeight, int& sourceWidth,
                                        int& sourceHeight, double* displayAspect) const
{
    CaptureGeometry geometry;
    if (!m_coreLoaded || !m_gameLoaded || !GetCaptureGeometry(geometry)) {
        outWidth = outHeight = sourceWidth = sourceHeight = 0;
        return false;
    }
    outWidth = geometry.width * geometry.scaleX;
    outHeight = geometry.height * geometry.scaleY;
    sourceWidth = geometry.width;
    sourceHeight = geometry.height;
    if (displayAspect)
        *displayAspect = geometry.aspect;
    return true;
}

bool AmigaEmulator::StopVideoRecording()
{
    if (!m_videoCapture)
        return false;
    EndVideoCapture({});
    return true;
}

void AmigaEmulator::EndVideoCapture(const std::string& reason)
{
    if (!m_videoCapture)
        return;
    m_videoCapture->End();
    m_captureFramePending = false;
    if (m_captureFramesRepeated)
        core::Logger::Info("Capture: {} of {} frames repeat one the core did not draw again",
                           m_captureFramesRepeated, m_videoCapture->FramesWritten());
    m_videoCompose = nullptr; // the composer's GL objects go with it, here on the main thread
    m_videoComposed.clear();
    m_videoComposed.shrink_to_fit();
    // The taps the composer asked for, off again unless a window still wants them
    SetAudioTraceForCapture(false);
    SetBlitterVisForCapture(false);
    if (m_captureArmedDebugDma) {
        SetDebugDma(0);
        m_captureArmedDebugDma = false;
    }
    if (m_videoCapture->IsFinishing()) {
        // The result is not known until the mux is done; PollVideoCapture reports it.
        m_videoCaptureStatus.clear();
        m_finishingCaptures.push_back({std::move(m_videoCapture), reason});
        return;
    }
    const std::string result = m_videoCapture->ResultMessage();
    m_videoCaptureStatus = reason.empty() ? result : reason + " " + result;
    m_lastCapture = std::move(m_videoCapture);
}

bool AmigaEmulator::IsVideoFinishing() const
{
    return std::any_of(m_finishingCaptures.begin(), m_finishingCaptures.end(),
                       [](const FinishingCapture& f) { return f.sink->IsFinishing(); });
}

void AmigaEmulator::PollVideoCapture()
{
    for (auto it = m_finishingCaptures.begin(); it != m_finishingCaptures.end();) {
        if (it->sink->IsFinishing()) {
            ++it;
            continue;
        }
        const std::string result = it->sink->ResultMessage();
        m_videoCaptureStatus = it->reason.empty() ? result : it->reason + " " + result;
        m_lastCapture = std::move(it->sink); // its finishing thread is done
        it = m_finishingCaptures.erase(it);
    }
}

// The recording running now, else the one still being written out, else the last one to end.
const core::VideoCaptureSink* AmigaEmulator::LatestVideoCapture() const
{
    if (m_videoCapture)
        return m_videoCapture.get();
    if (!m_finishingCaptures.empty())
        return m_finishingCaptures.back().sink.get();
    return m_lastCapture.get();
}

uint32_t AmigaEmulator::GetVideoFramesRecorded() const
{
    const auto* sink = LatestVideoCapture();
    return sink ? sink->FramesWritten() : 0;
}

uint64_t AmigaEmulator::GetVideoBytesWritten() const
{
    const auto* sink = LatestVideoCapture();
    return sink ? sink->BytesWritten() : 0;
}

std::string AmigaEmulator::GetVideoPath() const
{
    const auto* sink = LatestVideoCapture();
    return sink ? sink->Path() : std::string();
}

bool AmigaEmulator::StartAudioRecording(AudioTap tap, const std::string& path, double maxSeconds,
                                        std::string& outError)
{
    core::AudioRecorder::Config config;
    config.path = path;
    config.channels = 2;
    config.maxSeconds = maxSeconds;

    if (tap == AudioTap::Core) {
        // The core's own rate, and its native int16 payload — a lossless copy of what PuAE made.
        config.sampleRate = static_cast<uint32_t>(m_coreSampleRate);
        config.float32 = false;
        return m_tapCore.Start(config, outError);
    }

    if (!m_audioInitialized) {
        outError = "no host audio device — the device tap has nothing to capture";
        return false;
    }
    // The device tap runs at whatever rate the sound card opened at, in float, so it is a lossless
    // copy of the buffer miniaudio receives.
    config.sampleRate = m_deviceSampleRate;
    config.float32 = true;
    return m_tapDevice.Start(config, outError);
}

void AmigaEmulator::StopAudioRecording(AudioTap tap)
{
    if (tap == AudioTap::Core)
        m_tapCore.Stop();
    else
        m_tapDevice.Stop();
}

void AmigaEmulator::StopAllAudioRecording()
{
    m_tapCore.Stop();
    m_tapDevice.Stop();
}

bool AmigaEmulator::IsAudioRecording(AudioTap tap) const
{
    return (tap == AudioTap::Core) ? m_tapCore.IsRecording() : m_tapDevice.IsRecording();
}

core::AudioRecorder::Stats AmigaEmulator::GetAudioRecordingStats(AudioTap tap) const
{
    return (tap == AudioTap::Core) ? m_tapCore.GetStats() : m_tapDevice.GetStats();
}

void AmigaEmulator::DrainAudioRecorders()
{
    m_tapCore.Drain();
    m_tapDevice.Drain();
}

AmigaEmulator::AudioStats AmigaEmulator::GetAudioStats() const
{
    AudioStats stats;
    stats.initialized = m_audioInitialized;
    stats.muted = m_isMuted;
    stats.resampling = m_needsResampling;
    stats.backend = m_pushActive ? "wasapi-push" : (m_audioInitialized ? "miniaudio" : "");
    stats.coreSampleRate = m_coreSampleRate;
    stats.deviceSampleRate = m_deviceSampleRate;
    stats.targetFps = m_targetFps;
    stats.refreshHz = m_refreshHz; // the rate Update() paces by

    stats.framesProduced = m_audioFramesProduced.load(std::memory_order_relaxed);
    stats.framesDroppedOverrun = m_audioFramesDroppedOverrun.load(std::memory_order_relaxed);
    stats.framesConsumed = m_audioFramesConsumed.load(std::memory_order_relaxed);
    stats.framesHeld = m_audioFramesHeld.load(std::memory_order_relaxed);
    stats.framesDroppedResampler = m_audioFramesDroppedResampler.load(std::memory_order_relaxed);
    stats.deviceCallbacks = m_audioDeviceCallbacks.load(std::memory_order_relaxed);
    stats.underrunCallbacks = m_audioUnderrunCallbacks.load(std::memory_order_relaxed);

    stats.ringSize = static_cast<uint32_t>(kAudioRingSize);
    stats.ringLevel = m_audioRingLevel.load(std::memory_order_relaxed);
    const uint32_t ringMin = m_audioRingLevelMin.load(std::memory_order_relaxed);
    stats.ringLevelMin = (ringMin == 0xFFFFFFFFu) ? 0 : ringMin;
    stats.ringLevelMax = m_audioRingLevelMax.load(std::memory_order_relaxed);
    // Push output adapts its target; the callback device's is fixed.
    stats.ringTarget = m_pushActive ? m_audioCushion.Target() : m_audioTargetFrames;
    const uint64_t levelSamples = m_audioRingLevelSamples.load(std::memory_order_relaxed);
    stats.ringLevelMean =
        levelSamples ? static_cast<double>(m_audioRingLevelTotal.load(std::memory_order_relaxed)) /
                           static_cast<double>(levelSamples)
                     : 0.0;
    stats.framesTrimmed = m_audioFramesTrimmed.load(std::memory_order_relaxed);
    stats.trimEvents = m_audioTrimEvents.load(std::memory_order_relaxed);
    const uint32_t minPlaying = m_audioRingLevelMinPlaying.load(std::memory_order_relaxed);
    stats.ringLevelMinPlaying = (minPlaying == 0xFFFFFFFFu) ? 0 : minPlaying;
    stats.pacePpm = (m_audioPace - 1.0) * 1e6;
    for (size_t i = 0; i < stats.produceGapHist.size(); ++i)
        stats.produceGapHist[i] = m_audioProduceGapHist[i].load(std::memory_order_relaxed);
    stats.devicePeriodFrames = m_audioDevicePeriodFrames;
    stats.deviceBufferFrames = m_audioDeviceBufferFrames;
    // Push output has no second queue: what is waiting in the device buffer is all of it.
    if (levelSamples && m_coreSampleRate > 0.0 && m_pushActive)
        stats.latencyMs = stats.ringLevelMean * 1000.0 / m_coreSampleRate;
    else if (levelSamples && m_coreSampleRate > 0.0 && m_deviceSampleRate > 0)
        stats.latencyMs = stats.ringLevelMean * 1000.0 / m_coreSampleRate +
                          m_audioDeviceBufferFrames * 1000.0 / m_deviceSampleRate;
    if (m_pushActive)
        stats.ringSize = m_audioDeviceBufferFrames;

    stats.lastBlockFrames = m_audioLastBlockFrames.load(std::memory_order_relaxed);
    const uint32_t blockMin = m_audioMinBlockFrames.load(std::memory_order_relaxed);
    stats.minBlockFrames = (blockMin == 0xFFFFFFFFu) ? 0 : blockMin;
    stats.maxBlockFrames = m_audioMaxBlockFrames.load(std::memory_order_relaxed);
    stats.blockCount = m_audioBlockCount.load(std::memory_order_relaxed);
    const uint64_t blockTotal = m_audioBlockFrameTotal.load(std::memory_order_relaxed);
    stats.meanBlockFrames =
        stats.blockCount ? static_cast<double>(blockTotal) / static_cast<double>(stats.blockCount)
                         : 0.0;

    stats.timeDiscardEvents = m_audioTimeDiscardEvents.load(std::memory_order_relaxed);
    stats.timeDiscardedFrames = m_audioTimeDiscardedFrames.load(std::memory_order_relaxed);
    stats.timeDiscardElapsedClamp = m_audioTimeDiscardBySite[0].load(std::memory_order_relaxed);
    stats.timeDiscardAccumulatorClamp = m_audioTimeDiscardBySite[1].load(std::memory_order_relaxed);
    stats.timeDiscardFrameStopCap = m_audioTimeDiscardBySite[2].load(std::memory_order_relaxed);

    const uint64_t gapCount = m_audioProduceGapCount.load(std::memory_order_relaxed);
    const uint64_t gapTotalUs = m_audioProduceGapTotalMs.load(std::memory_order_relaxed);
    stats.produceGapMeanMs =
        gapCount ? static_cast<double>(gapTotalUs) / static_cast<double>(gapCount) / 1000.0 : 0.0;
    stats.produceGapMaxMs =
        static_cast<double>(m_audioProduceGapMaxUs.load(std::memory_order_relaxed)) / 1000.0;
    stats.produceStalls = m_audioProduceStalls.load(std::memory_order_relaxed);

    const uint64_t updateCount = m_audioUpdateCount.load(std::memory_order_relaxed);
    const uint64_t updateTotalUs = m_audioUpdateTotalUs.load(std::memory_order_relaxed);
    stats.updateMeanMs =
        updateCount ? static_cast<double>(updateTotalUs) / static_cast<double>(updateCount) / 1000.0
                    : 0.0;
    stats.updateMaxMs =
        static_cast<double>(m_audioUpdateMaxUs.load(std::memory_order_relaxed)) / 1000.0;
    stats.updateSlow = m_audioUpdateSlow.load(std::memory_order_relaxed);

    stats.retroRunCalls = m_diagRetroRunCalls.load(std::memory_order_relaxed);
    stats.frameBoundaries = m_diagFrameBoundaries.load(std::memory_order_relaxed);
    const uint64_t cckCount = m_diagFrameCckCount.load(std::memory_order_relaxed);
    stats.frameCckMean =
        cckCount ? static_cast<double>(m_diagFrameCckTotal.load(std::memory_order_relaxed)) /
                       static_cast<double>(cckCount)
                 : 0.0;
    const uint32_t cckMin = m_diagFrameCckMin.load(std::memory_order_relaxed);
    stats.frameCckMin = (cckMin == 0xFFFFFFFFu) ? 0 : cckMin;
    stats.frameCckMax = m_diagFrameCckMax.load(std::memory_order_relaxed);
    return stats;
}

void AmigaEmulator::ResetAudioStats()
{
    m_audioFramesProduced.store(0, std::memory_order_relaxed);
    m_audioFramesDroppedOverrun.store(0, std::memory_order_relaxed);
    m_audioFramesConsumed.store(0, std::memory_order_relaxed);
    m_audioFramesHeld.store(0, std::memory_order_relaxed);
    m_audioFramesDroppedResampler.store(0, std::memory_order_relaxed);
    m_audioDeviceCallbacks.store(0, std::memory_order_relaxed);
    m_audioUnderrunCallbacks.store(0, std::memory_order_relaxed);
    m_audioRingLevelMin.store(0xFFFFFFFFu, std::memory_order_relaxed);
    m_audioRingLevelMax.store(0, std::memory_order_relaxed);
    m_audioRingLevelTotal.store(0, std::memory_order_relaxed);
    m_audioRingLevelSamples.store(0, std::memory_order_relaxed);
    m_audioFramesTrimmed.store(0, std::memory_order_relaxed);
    m_audioTrimEvents.store(0, std::memory_order_relaxed);
    m_audioRingLevelMinPlaying.store(0xFFFFFFFFu, std::memory_order_relaxed);
    for (auto& bucket : m_audioProduceGapHist)
        bucket.store(0, std::memory_order_relaxed);
    m_audioLastBlockFrames.store(0, std::memory_order_relaxed);
    m_audioMinBlockFrames.store(0xFFFFFFFFu, std::memory_order_relaxed);
    m_audioMaxBlockFrames.store(0, std::memory_order_relaxed);
    m_audioBlockCount.store(0, std::memory_order_relaxed);
    m_audioBlockFrameTotal.store(0, std::memory_order_relaxed);
    m_audioTimeDiscardEvents.store(0, std::memory_order_relaxed);
    m_audioTimeDiscardedFrames.store(0, std::memory_order_relaxed);
    for (auto& site : m_audioTimeDiscardBySite)
        site.store(0, std::memory_order_relaxed);
    m_audioProduceGapCount.store(0, std::memory_order_relaxed);
    m_audioProduceGapTotalMs.store(0, std::memory_order_relaxed);
    m_audioProduceGapMaxUs.store(0, std::memory_order_relaxed);
    m_audioProduceStalls.store(0, std::memory_order_relaxed);
    m_audioUpdateMaxUs.store(0, std::memory_order_relaxed);
    m_audioUpdateTotalUs.store(0, std::memory_order_relaxed);
    m_audioUpdateCount.store(0, std::memory_order_relaxed);
    m_audioUpdateSlow.store(0, std::memory_order_relaxed);
    m_diagRetroRunCalls.store(0, std::memory_order_relaxed);
    m_diagFrameBoundaries.store(0, std::memory_order_relaxed);
    m_diagFrameCckTotal.store(0, std::memory_order_relaxed);
    m_diagFrameCckCount.store(0, std::memory_order_relaxed);
    m_diagFrameCckMin.store(0xFFFFFFFFu, std::memory_order_relaxed);
    m_diagFrameCckMax.store(0, std::memory_order_relaxed);
    m_audioHaveLastProduce = false;
}

// --- Paula channel telemetry ---------------------------------------------------------------
// Everything above this line measures the host audio path. Everything below reads the chipset.

void AmigaEmulator::SetAudioTraceEnabled(bool enabled)
{
    m_audioTraceEnabled = enabled;
    if (AudioTraceWanted()) {
        for (auto& buf : m_audioTrace)
            buf.resize(kMaxAudioSamples);
    }
    SyncAudioTraceEnabled();
    if (!AudioTraceWanted()) {
        for (int i = 0; i < kAudioChannels; ++i)
            m_image.audioTraceCount[i] = 0;
    }
}

void AmigaEmulator::SetAudioTraceForCapture(bool enabled)
{
    m_audioTraceForCapture = enabled;
    SetAudioTraceEnabled(m_audioTraceEnabled);
}

// The tap lives in the core, so arming it before a core is loaded can only record the intent.
// Reconciling here rather than at the call site means every path that brings a core up - first
// load, reload, session restore - completes a pending request without the caller knowing.
void AmigaEmulator::SyncAudioTraceEnabled()
{
    if (!HasStream(PKC_STREAM_AUDIO))
        return;
    if (m_image.audioTraceEnabledCore == AudioTraceWanted())
        return;
    // Recorded only once the core took it, so a refusal is asked again at the next frame.
    if (m_core.StreamConfig(PKC_STREAM_AUDIO, 0, AudioTraceWanted() ? PKC_STREAM_ENABLE : 0u))
        m_image.audioTraceEnabledCore = AudioTraceWanted();
}

void AmigaEmulator::ClearAudioTrace()
{
    ClearStream(PKC_STREAM_AUDIO);
    for (int i = 0; i < kAudioChannels; ++i)
        m_image.audioTraceCount[i] = 0;
}

const AmigaEmulator::AudioSampleEvent* AmigaEmulator::GetAudioTrace(int channel,
                                                                    int& outCount) const
{
    outCount = 0;
    if (channel < 0 || channel >= kAudioChannels)
        return nullptr;
    outCount = m_image.audioTraceCount[channel];
    return outCount > 0 ? m_audioTrace[channel].data() : nullptr;
}

void AmigaEmulator::SetAudioChannelMask(uint8_t mask)
{
    if (HasKnob(PKC_KNOB_AUDIO_CHANNEL_MASK))
        (void)m_core.KnobSet(PKC_KNOB_AUDIO_CHANNEL_MASK, 0,
                             m_forceSilent ? 0 : static_cast<uint8_t>(mask & 0x0F));
}

void AmigaEmulator::SetForceSilent(bool on)
{
    m_forceSilent = on;
    if (on) {
        m_isMuted = true;
        if (HasKnob(PKC_KNOB_AUDIO_CHANNEL_MASK))
            (void)m_core.KnobSet(PKC_KNOB_AUDIO_CHANNEL_MASK, 0, 0);
    }
}

uint8_t AmigaEmulator::GetAudioChannelMask() const
{
    // All four voices audible is the hardware default, and the right answer for a core that
    // cannot report — never tell the UI everything is muted just because the export is missing.
    if (!HasKnob(PKC_KNOB_AUDIO_CHANNEL_MASK))
        return 0x0F;
    const auto mask = m_core.KnobGet(PKC_KNOB_AUDIO_CHANNEL_MASK);
    return mask ? static_cast<uint8_t>(*mask & 0x0F) : uint8_t{0x0F};
}

AmigaEmulator::AudioFilterState AmigaEmulator::GetAudioFilterState() const
{
    AudioFilterState state;
    if (!HasSnapshot(PKC_SNAP_AUDIO_FILTER))
        return state;
    const auto filter = m_core.Snapshot<PkcAudioFilter>(PKC_SNAP_AUDIO_FILTER);
    if (!filter)
        return state;
    state.ledFilterOn = filter->led_filter_on != 0;
    state.model = static_cast<int>(filter->model);
    return state;
}

void AmigaEmulator::WriteAudioSamples(const int16_t* data, size_t frames)
{
    // Accumulated across every block the core delivers in a frame and closed at the frame
    // boundary. Like the core tap below, deliberately outside any audio-device guard: a
    // headless run has no device and still has to produce this.
    if (m_frameDigestEnabled)
        m_audioDigestPending.AddSamples(data, frames);

    // Tap B — exactly what the core synthesised, captured before Peekaboo's ring buffer can
    // perturb it. Deliberately outside the m_audioInitialized guard: a headless run has no audio
    // device, and that lane still needs the core's output.
    // A/V capture takes the same stream as the core tap: what PuAE synthesised, before the ring
    // buffer. Held by the recorder until the frame boundary closes it, so each audio chunk sits
    // beside the picture it belongs to.
    if (IsVideoRecording())
        m_videoCapture->WriteAudio(data, frames);

    if (m_tapCore.IsRecording()) {
        core::AudioRecorder::BlockInfo block;
        // Total frames the core has delivered so far — the tap's own timeline, independent of
        // whether a host audio device exists at all.
        block.frameIndex = m_audioBlockFrameTotal.load(std::memory_order_relaxed);
        block.frames = static_cast<uint32_t>(frames);
        m_tapCore.PushInt16(data, frames);
        m_tapCore.PushBlock(block);
    }

    // Producer-jitter statistics: how many frames each retro_run() handed us. Recorded even when
    // there is no device, since this is the metric that distinguishes a well-behaved guest from
    // one that delivers uneven blocks.
    if (frames > 0) {
        // Wall-clock gap since the previous delivery. The device drains ~1024 frames every ~23 ms,
        // so a gap much longer than that is the main thread stalling, which is a different fault
        // from the core simply delivering uneven block sizes.
        const auto now = std::chrono::steady_clock::now();
        if (m_audioHaveLastProduce) {
            const double gapMs =
                std::chrono::duration<double, std::milli>(now - m_audioLastProduceTime).count();
            m_audioProduceGapCount.fetch_add(1, std::memory_order_relaxed);
            m_audioProduceGapTotalMs.fetch_add(static_cast<uint64_t>(gapMs * 1000.0),
                                               std::memory_order_relaxed);
            const uint32_t gapUs = static_cast<uint32_t>(gapMs * 1000.0);
            uint32_t prevGap = m_audioProduceGapMaxUs.load(std::memory_order_relaxed);
            while (gapUs > prevGap && !m_audioProduceGapMaxUs.compare_exchange_weak(
                                          prevGap, gapUs, std::memory_order_relaxed)) {
            }
            // A gap this long cannot be covered by the priming cushion, so it is a direct
            // explanation for an underrun rather than background jitter.
            if (gapMs > 40.0)
                m_audioProduceStalls.fetch_add(1, std::memory_order_relaxed);
            size_t bucket = 0;
            while (bucket < kProduceGapEdgesMs.size() && gapMs >= kProduceGapEdgesMs[bucket])
                ++bucket;
            m_audioProduceGapHist[bucket].fetch_add(1, std::memory_order_relaxed);
        }
        m_audioLastProduceTime = now;
        m_audioHaveLastProduce = true;

        const uint32_t blockFrames = static_cast<uint32_t>(frames);
        m_audioLastBlockFrames.store(blockFrames, std::memory_order_relaxed);
        m_audioBlockCount.fetch_add(1, std::memory_order_relaxed);
        m_audioBlockFrameTotal.fetch_add(frames, std::memory_order_relaxed);
        uint32_t prevMin = m_audioMinBlockFrames.load(std::memory_order_relaxed);
        while (blockFrames < prevMin && !m_audioMinBlockFrames.compare_exchange_weak(
                                            prevMin, blockFrames, std::memory_order_relaxed)) {
        }
        uint32_t prevMax = m_audioMaxBlockFrames.load(std::memory_order_relaxed);
        while (blockFrames > prevMax && !m_audioMaxBlockFrames.compare_exchange_weak(
                                            prevMax, blockFrames, std::memory_order_relaxed)) {
        }
    }

    if (!m_audioInitialized)
        return;

    if (m_pushActive) {
        PushAudio(data, frames);
        return;
    }

    constexpr float scale = 1.0f / 32768.0f;

    size_t writePos = m_audioWritePos.load(std::memory_order_relaxed);
    size_t readPos = m_audioReadPos.load(std::memory_order_acquire);

    size_t written = 0;
    for (; written < frames; written++) {
        size_t nextWrite = (writePos + 1) % kAudioRingSize;
        if (nextWrite == readPos)
            break;
        m_audioRing[writePos * 2] = static_cast<float>(data[written * 2]) * scale;
        m_audioRing[writePos * 2 + 1] = static_cast<float>(data[written * 2 + 1]) * scale;
        writePos = nextWrite;
    }

    m_audioWritePos.store(writePos, std::memory_order_release);

    m_audioFramesProduced.fetch_add(written, std::memory_order_relaxed);
    if (written < frames)
        m_audioFramesDroppedOverrun.fetch_add(frames - written, std::memory_order_relaxed);
}

bool AmigaEmulator::OpenPushOutput(uint32_t coreRate)
{
    auto out = std::make_unique<core::WasapiPushOutput>();
    std::string error;
    // 200 ms of room: far more than the cushion ever holds, so a catch-up burst is clipped by the
    // cushion's cap rather than by the device.
    if (!out->Open(coreRate, 200, error)) {
        core::Logger::Warn("Emulator: WASAPI push output unavailable ({}); using miniaudio", error);
        return false;
    }
    m_pushOut = std::move(out);
    m_pushActive = true;
    m_needsResampling = false;
    m_deviceSampleRate = m_pushOut->DeviceSampleRate() ? m_pushOut->DeviceSampleRate() : coreRate;
    m_audioDeviceBufferFrames = m_pushOut->BufferFrames();
    m_audioDevicePeriodFrames = m_pushOut->EnginePeriodFrames();
    ConfigurePushCushion(coreRate);
    m_audioInitialized = true;
    m_audioInitCoreRate = coreRate;
    core::Logger::Info("Emulator: audio via WASAPI push - buffer {} frames, engine period {}, "
                       "cushion {} frames",
                       m_audioDeviceBufferFrames, m_audioDevicePeriodFrames, m_audioTargetFrames);
    return true;
}

void AmigaEmulator::ConfigurePushCushion(uint32_t coreRate)
{
    // The queue has to hold a block plus one engine pass: blocks land a whole emulated frame at a
    // time, up to a host refresh late, and the engine takes a period at a time. Measured with
    // 882-frame blocks on a 60 Hz loop and a 10 ms engine: 1323 never starved and kept 10 ms
    // spare, 882 starved on a third of the blocks.
    const double block = (m_targetFps > 1.0) ? (m_coreSampleRate / m_targetFps) : 882.0;
    const uint32_t period = m_audioDevicePeriodFrames ? m_audioDevicePeriodFrames : coreRate / 100;
    m_audioTargetFrames = static_cast<uint32_t>(block) + period;
    m_audioCushion.Reset(m_audioTargetFrames, static_cast<uint32_t>(block), period, coreRate);
    // Up to 60 ms (two blocks and two periods at PAL) on a host loop that starves it, back down
    // half a period per 30 s without a starve.
    m_audioCushion.SetPushRange(2 * static_cast<uint32_t>(block) + 2 * period, 30 * coreRate);
    m_pushQueuedEma = m_audioCushion.PushSetpoint();
    m_pushLastWrite = {};
}

void AmigaEmulator::ReopenPushOutput()
{
    const auto now = std::chrono::steady_clock::now();
    if (now - m_pushLastReopen < std::chrono::seconds(1))
        return;
    m_pushLastReopen = now;
    std::string error;
    if (!m_pushOut->Open(m_audioInitCoreRate, 200, error)) {
        core::Logger::Warn("Emulator: WASAPI push output lost ({}), retrying", error);
        return;
    }
    m_deviceSampleRate =
        m_pushOut->DeviceSampleRate() ? m_pushOut->DeviceSampleRate() : m_audioInitCoreRate;
    m_audioDeviceBufferFrames = m_pushOut->BufferFrames();
    m_audioDevicePeriodFrames = m_pushOut->EnginePeriodFrames();
    // another device can have another engine period: the cushion is sized for it again
    ConfigurePushCushion(m_audioInitCoreRate);
    core::Logger::Info("Emulator: WASAPI push output reopened on the default device");
}

bool AmigaEmulator::PushPlaying(std::chrono::steady_clock::time_point now) const
{
    return m_pushLastWrite != std::chrono::steady_clock::time_point{} &&
           now - m_pushLastWrite < std::chrono::milliseconds(200);
}

void AmigaEmulator::PushAudio(const int16_t* data, size_t frames)
{
    // Muted (turbo mutes too): queue nothing, and the device plays silence.
    if (m_isMuted || frames == 0)
        return;
    // A reopen that failed (no endpoint yet, say) leaves the output closed: try again, at most
    // once a second, rather than going quiet for the rest of the session
    if (!m_pushOut->IsOpen()) {
        ReopenPushOutput();
        return;
    }
    // The volume, before anything else here reads the block - the crossfade, the tail's fade
    // and Tap C all hear what the sound card does
    if (const float gain = VolumeGain(); gain < 1.0f) {
        m_pushGainScratch.resize(frames * 2);
        for (size_t i = 0; i < frames * 2; ++i)
            m_pushGainScratch[i] = static_cast<int16_t>(data[i] * gain);
        data = m_pushGainScratch.data();
    }
    uint32_t queued = 0;
    if (!m_pushOut->Queued(queued)) {
        ReopenPushOutput();
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    // An empty queue straight after a write is a starve; after a pause or a stop it is a start.
    const bool playing = PushPlaying(now);
    m_pushLastWrite = now;

    m_audioRingLevel.store(queued, std::memory_order_relaxed);
    if (playing) {
        if (queued > m_audioRingLevelMax.load(std::memory_order_relaxed))
            m_audioRingLevelMax.store(queued, std::memory_order_relaxed);
        if (queued < m_audioRingLevelMin.load(std::memory_order_relaxed))
            m_audioRingLevelMin.store(queued, std::memory_order_relaxed);
        if (queued < m_audioRingLevelMinPlaying.load(std::memory_order_relaxed))
            m_audioRingLevelMinPlaying.store(queued, std::memory_order_relaxed);
        m_audioRingLevelTotal.fetch_add(queued, std::memory_order_relaxed);
        m_audioRingLevelSamples.fetch_add(1, std::memory_order_relaxed);
        // ~0.4 s at a block per frame.
        m_pushQueuedEma += 0.05 * (static_cast<double>(queued) - m_pushQueuedEma);
    } else {
        m_pushQueuedEma = m_audioCushion.PushSetpoint();
    }

    const core::AudioCushion::PushPlan plan =
        m_audioCushion.PlanPush(queued, static_cast<uint32_t>(frames), playing);
    uint32_t silence = 0;
    if (plan.silence) {
        if (!m_pushOut->Write(nullptr, plan.silence, silence)) {
            ReopenPushOutput();
            return;
        }
        if (plan.starved) {
            m_audioUnderrunCallbacks.fetch_add(1, std::memory_order_relaxed);
            m_audioFramesHeld.fetch_add(silence, std::memory_order_relaxed);
        }
    }

    const int16_t* src = data;
    size_t count = frames;
    if (plan.skip) {
        // Keep the newest audio, the part that belongs with the picture on screen, and crossfade
        // into it from where the queue left off so the cut does not click.
        count = frames - plan.skip;
        const int16_t* kept = data + static_cast<size_t>(plan.skip) * 2;
        m_pushScratch.assign(kept, kept + count * 2);
        const size_t fade = std::min<size_t>({64, plan.skip, count});
        for (size_t i = 0; i < fade; ++i) {
            const float gain = static_cast<float>(i + 1) / static_cast<float>(fade + 1);
            for (size_t ch = 0; ch < 2; ++ch)
                m_pushScratch[i * 2 + ch] = static_cast<int16_t>(data[i * 2 + ch] * (1.0f - gain) +
                                                                 m_pushScratch[i * 2 + ch] * gain);
        }
        src = m_pushScratch.data();
        m_audioFramesTrimmed.fetch_add(plan.skip, std::memory_order_relaxed);
        m_audioTrimEvents.fetch_add(1, std::memory_order_relaxed);
    }

    uint32_t written = 0;
    if (count && !m_pushOut->Write(src, static_cast<uint32_t>(count), written)) {
        ReopenPushOutput();
        return;
    }
    if (written) {
        m_pushLastL = src[(written - 1) * 2];
        m_pushLastR = src[(written - 1) * 2 + 1];
        m_pushTail = true;
    }
    m_audioDeviceCallbacks.fetch_add(1, std::memory_order_relaxed);
    m_audioFramesProduced.fetch_add(written, std::memory_order_relaxed);
    m_audioFramesConsumed.fetch_add(written, std::memory_order_relaxed);
    if (written < count)
        m_audioFramesDroppedOverrun.fetch_add(count - written, std::memory_order_relaxed);

    // Tap C - exactly what was queued for the sound card, silence included.
    if (m_tapDevice.IsRecording()) {
        m_pushTapScratch.assign(static_cast<size_t>(silence + written) * 2, 0.0f);
        for (size_t i = 0; i < static_cast<size_t>(written) * 2; ++i)
            m_pushTapScratch[static_cast<size_t>(silence) * 2 + i] = src[i] / 32768.0f;
        core::AudioRecorder::BlockInfo block;
        block.frameIndex = m_audioDeviceCallbacks.load(std::memory_order_relaxed);
        block.frames = silence + written;
        block.ringLevel = queued;
        block.held = playing ? silence : 0;
        block.dropped = plan.skip;
        m_tapDevice.PushFloat(m_pushTapScratch.data(), silence + written);
        m_tapDevice.PushBlock(block);
    }
}

void AmigaEmulator::EndPushStream()
{
    // Whatever the queue does now is a stop, not a starve: the next write is a fresh start. A main
    // thread stall never comes through here, so its empty queue still counts.
    m_pushLastWrite = {};
    // The sound card would otherwise drop off the last sample when the queue runs out, which
    // clicks - FillUnderrun's fade, for the push device.
    const bool fade = m_pushActive && m_pushTail && !m_isMuted && m_pushOut->IsOpen();
    m_pushTail = false;
    if (!fade)
        return;
    constexpr uint32_t kFadeFrames = 64;
    int16_t tail[kFadeFrames * 2];
    for (uint32_t i = 0; i < kFadeFrames; ++i) {
        const float gain = 1.0f - static_cast<float>(i + 1) / static_cast<float>(kFadeFrames + 1);
        tail[i * 2] = static_cast<int16_t>(m_pushLastL * gain);
        tail[i * 2 + 1] = static_cast<int16_t>(m_pushLastR * gain);
    }
    uint32_t written = 0;
    m_pushOut->Write(tail, kFadeFrames, written);
    // Tap C is everything queued for the sound card, this tail included. Left out, the tap
    // could not hear the fade that timeline playback once queued behind every replayed frame.
    if (written && m_tapDevice.IsRecording()) {
        m_pushTapScratch.resize(static_cast<size_t>(written) * 2);
        for (size_t i = 0; i < static_cast<size_t>(written) * 2; ++i)
            m_pushTapScratch[i] = tail[i] / 32768.0f;
        core::AudioRecorder::BlockInfo block;
        block.frameIndex = m_audioDeviceCallbacks.load(std::memory_order_relaxed);
        block.frames = written;
        m_tapDevice.PushFloat(m_pushTapScratch.data(), written);
        m_tapDevice.PushBlock(block);
    }
}

uint32_t AmigaEmulator::FillUnderrun(AmigaEmulator* emu, float* out, uint32_t validFrames,
                                     uint32_t frameCount)
{
    // The ring ran dry mid-buffer. The old behaviour repeated the last sample for the rest of the
    // callback, which is a DC step followed by a flat line — that is what "crunch" sounded like,
    // and it was measured filling 23% of the output stream. Fade to silence over a short ramp
    // instead: it removes the click at the discontinuity without inventing audible signal.
    constexpr uint32_t kFadeFrames = 64;

    float fromL = emu->m_audioLastOutL;
    float fromR = emu->m_audioLastOutR;
    if (validFrames > 0) {
        fromL = out[(validFrames - 1) * 2];
        fromR = out[(validFrames - 1) * 2 + 1];
    }

    const uint32_t missing = frameCount - validFrames;
    const uint32_t fade = std::min(kFadeFrames, missing);

    for (uint32_t i = 0; i < fade; ++i) {
        const float gain = 1.0f - static_cast<float>(i + 1) / static_cast<float>(fade + 1);
        out[(validFrames + i) * 2] = fromL * gain;
        out[(validFrames + i) * 2 + 1] = fromR * gain;
    }
    if (missing > fade) {
        std::memset(&out[(validFrames + fade) * 2], 0, (missing - fade) * 2 * sizeof(float));
    }

    // Rebuild the cushion before consuming again, rather than limping along at zero occupancy and
    // underrunning on every subsequent callback.
    emu->m_audioPrimed.store(false, std::memory_order_release);
    emu->m_audioLastOutL = 0.0f;
    emu->m_audioLastOutR = 0.0f;
    return missing;
}

size_t AmigaEmulator::DropOldestAudio(AmigaEmulator* emu, size_t readPos, size_t available,
                                      size_t drop)
{
    drop = std::min(drop, available);
    // Crossfade the first frames after the cut with the ones being skipped, so the jump in the
    // waveform does not click. Only frames between the read and write positions are touched, and
    // the producer never writes there. fade <= drop keeps the two ranges apart.
    constexpr size_t kFadeFrames = 64;
    const size_t newPos = (readPos + drop) % kAudioRingSize;
    const size_t fade = std::min({kFadeFrames, drop, available - drop});
    for (size_t i = 0; i < fade; ++i) {
        const float gain = static_cast<float>(i + 1) / static_cast<float>(fade + 1);
        const size_t from = (readPos + i) % kAudioRingSize;
        const size_t to = (newPos + i) % kAudioRingSize;
        for (size_t ch = 0; ch < 2; ++ch) {
            float& dst = emu->m_audioRing[to * 2 + ch];
            dst = emu->m_audioRing[from * 2 + ch] * (1.0f - gain) + dst * gain;
        }
    }
    emu->m_audioFramesTrimmed.fetch_add(drop, std::memory_order_relaxed);
    emu->m_audioTrimEvents.fetch_add(1, std::memory_order_relaxed);
    return newPos;
}

void AmigaEmulator::AudioDeviceCallback(ma_device* device, void* output, const void* /*input*/,
                                        uint32_t frameCount)
{
    AmigaEmulator* emu = static_cast<AmigaEmulator*>(device->pUserData);
    float* out = static_cast<float*>(output);

    if (!emu || !emu->m_audioInitialized || emu->m_isMuted) {
        std::memset(out, 0, frameCount * 2 * sizeof(float));
        if (emu && emu->m_isMuted) {
            emu->m_audioReadPos.store(emu->m_audioWritePos.load(std::memory_order_acquire),
                                      std::memory_order_release);
        }
        return;
    }

    // Read available samples from ring buffer into a temp buffer at core sample rate
    size_t readPos = emu->m_audioReadPos.load(std::memory_order_relaxed);
    size_t writePos = emu->m_audioWritePos.load(std::memory_order_acquire);

    // Calculate available frames in ring buffer
    size_t available = 0;
    if (writePos >= readPos)
        available = writePos - readPos;
    else
        available = kAudioRingSize - readPos + writePos;

    // Ring occupancy at entry — the number that says whether this callback was starved.
    const uint32_t ringLevel = static_cast<uint32_t>(available);
    emu->m_audioDeviceCallbacks.fetch_add(1, std::memory_order_relaxed);
    emu->m_audioRingLevel.store(ringLevel, std::memory_order_relaxed);
    uint32_t prevMin = emu->m_audioRingLevelMin.load(std::memory_order_relaxed);
    while (ringLevel < prevMin && !emu->m_audioRingLevelMin.compare_exchange_weak(
                                      prevMin, ringLevel, std::memory_order_relaxed)) {
    }
    uint32_t prevMax = emu->m_audioRingLevelMax.load(std::memory_order_relaxed);
    while (ringLevel > prevMax && !emu->m_audioRingLevelMax.compare_exchange_weak(
                                      prevMax, ringLevel, std::memory_order_relaxed)) {
    }

    // Per-callback accounting, reported to the tap C sidecar so a glitch in the waveform can be
    // traced to the callback that produced it.
    uint32_t heldFrames = 0;
    uint32_t droppedFrames = 0;
    uint32_t trimmedFrames = 0;
    size_t consumedFrames = 0;

    // Latency priming. The producer is bursty — the core flushes audio whenever its internal
    // buffer fills, so block sizes vary with what the emulated program is doing (measured at
    // 484-1600 frames for a demo that drives Paula hard, against a steady 882 for one that does
    // not). The consumer is paced by the sound card. With no target occupancy the ring sits near
    // empty and starves on most callbacks, so we hold output until it has built up a cushion.
    if (!emu->m_audioPrimed.load(std::memory_order_acquire)) {
        if (available < emu->m_audioTargetFrames) {
            // Still filling: emit silence rather than consuming a buffer we cannot sustain.
            std::memset(out, 0, frameCount * 2 * sizeof(float));
            emu->m_audioLastOutL = 0.0f;
            emu->m_audioLastOutR = 0.0f;
            if (emu->m_tapDevice.IsRecording()) {
                core::AudioRecorder::BlockInfo block;
                block.frameIndex = emu->m_audioDeviceCallbacks.load(std::memory_order_relaxed);
                block.frames = frameCount;
                block.ringLevel = ringLevel;
                emu->m_tapDevice.PushFloat(out, frameCount);
                emu->m_tapDevice.PushBlock(block);
            }
            return;
        }
        emu->m_audioPrimed.store(true, std::memory_order_release);
        trimmedFrames = emu->m_audioCushion.OnPrime(ringLevel);
        emu->m_audioRingLevelEma.store(static_cast<float>(emu->m_audioCushion.Setpoint()),
                                       std::memory_order_relaxed);
    } else {
        trimmedFrames = emu->m_audioCushion.OnCallback(ringLevel, frameCount);
    }
    // Anything queued past the target is audio whose picture is already on screen. Playing it
    // would put the sound that far behind the picture for the rest of the session.
    if (trimmedFrames > 0) {
        readPos = DropOldestAudio(emu, readPos, available, trimmedFrames);
        available -= trimmedFrames;
    }
    emu->m_audioRingLevelTotal.fetch_add(available, std::memory_order_relaxed);
    emu->m_audioRingLevelSamples.fetch_add(1, std::memory_order_relaxed);
    {
        const uint32_t playing = static_cast<uint32_t>(available);
        uint32_t prev = emu->m_audioRingLevelMinPlaying.load(std::memory_order_relaxed);
        while (playing < prev && !emu->m_audioRingLevelMinPlaying.compare_exchange_weak(
                                     prev, playing, std::memory_order_relaxed)) {
        }
        // Smoothed over ~0.5 s of output for the pace controller.
        const float alpha = std::min(1.0f, static_cast<float>(frameCount) /
                                               (0.5f * static_cast<float>(device->sampleRate)));
        const float ema = emu->m_audioRingLevelEma.load(std::memory_order_relaxed);
        emu->m_audioRingLevelEma.store(ema + alpha * (static_cast<float>(available) - ema),
                                       std::memory_order_relaxed);
    }

    if (!emu->m_needsResampling) {
        // No resampling needed — copy directly
        uint32_t toCopy = std::min(static_cast<uint32_t>(available), frameCount);
        for (uint32_t i = 0; i < toCopy; i++) {
            out[i * 2] = emu->m_audioRing[readPos * 2];
            out[i * 2 + 1] = emu->m_audioRing[readPos * 2 + 1];
            readPos = (readPos + 1) % kAudioRingSize;
        }
        consumedFrames = toCopy;
        if (toCopy < frameCount) {
            heldFrames = FillUnderrun(emu, out, toCopy, frameCount);
        }
    } else {
        // Resampling needed: read from ring into contiguous temp buffer,
        // then resample into output
        // Estimate how many source frames we need for the requested output frames
        auto* resampler = static_cast<ma_resampler*>(emu->m_audioResampler);
        ma_uint64 requiredInput = 0;
        ma_resampler_get_required_input_frame_count(resampler, frameCount, &requiredInput);

        size_t toRead = std::min(static_cast<size_t>(requiredInput), available);

        // Use a stack buffer for reasonable sizes, otherwise limit
        constexpr size_t kMaxTempFrames = 4096;
        if (toRead > kMaxTempFrames)
            toRead = kMaxTempFrames;

        float tempBuf[kMaxTempFrames * 2];
        size_t scanPos = readPos;
        for (size_t i = 0; i < toRead; i++) {
            tempBuf[i * 2] = emu->m_audioRing[scanPos * 2];
            tempBuf[i * 2 + 1] = emu->m_audioRing[scanPos * 2 + 1];
            scanPos = (scanPos + 1) % kAudioRingSize;
        }

        ma_uint64 inFrames = toRead;
        ma_uint64 outFrames = frameCount;
        ma_resampler_process_pcm_frames(resampler, tempBuf, &inFrames, out, &outFrames);

        // Advance the read position by what the resampler actually consumed, not by what we
        // offered it. Advancing by toRead discarded the difference on every callback.
        readPos = (readPos + static_cast<size_t>(inFrames)) % kAudioRingSize;
        consumedFrames = static_cast<size_t>(inFrames);

        if (outFrames < frameCount) {
            heldFrames = FillUnderrun(emu, out, static_cast<uint32_t>(outFrames), frameCount);
        }
    }

    // Track the last real sample so the next underrun can fade from it rather than jumping.
    if (consumedFrames > 0 && heldFrames < frameCount) {
        const uint32_t lastReal = frameCount - heldFrames - 1;
        emu->m_audioLastOutL = out[lastReal * 2];
        emu->m_audioLastOutR = out[lastReal * 2 + 1];
    }

    emu->m_audioReadPos.store(readPos, std::memory_order_release);

    emu->m_audioFramesConsumed.fetch_add(consumedFrames, std::memory_order_relaxed);
    if (heldFrames > 0) {
        emu->m_audioFramesHeld.fetch_add(heldFrames, std::memory_order_relaxed);
        emu->m_audioUnderrunCallbacks.fetch_add(1, std::memory_order_relaxed);
    }
    if (droppedFrames > 0)
        emu->m_audioFramesDroppedResampler.fetch_add(droppedFrames, std::memory_order_relaxed);

    // Tap C — the exact buffer handed to the sound card, plus the accounting that explains it.
    if (emu->m_tapDevice.IsRecording()) {
        core::AudioRecorder::BlockInfo block;
        block.frameIndex = emu->m_audioDeviceCallbacks.load(std::memory_order_relaxed);
        block.frames = frameCount;
        block.ringLevel = ringLevel;
        block.held = heldFrames;
        block.dropped = droppedFrames + trimmedFrames;
        emu->m_tapDevice.PushFloat(out, frameCount);
        emu->m_tapDevice.PushBlock(block);
    }
}

} // namespace adm
