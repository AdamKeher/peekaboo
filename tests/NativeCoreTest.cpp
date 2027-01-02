// The WinUAE fork's core (a native core) driven through the core API directly, one feature a
// test. Each test loads a fresh image of the library (one machine per image, F23) and skips
// unless PEEKABOO_TEST_WINUAE_CORE names the fork's peekaboo_core.dll. Run from the worktree
// root: the ROMs are read from ./emulation.

#include "FakeMidiInput.h"
#include "core/AmigaEmulator.h"
#include "core/AmigaMfmDecoder.h"
#include "core/CdTrace.h"
#include "core/EmulatorStateOps.h"
#include "core/EmulatorStateStore.h"
#include "core/FdiConverter.h"
#include "core/FrameTimeline.h"
#include "core/HostPorts.h"
#include "core/KickstartRoms.h"
#include "core/Machine.h"
#include "core/PortDeviceInput.h"
#include "core/ScenarioRunner.h"
#include "core/WhdloadInstall.h"
#include "core/coreapi/CoreLoader.h"
#include "core/coreapi/NativeMachine.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <regex>
#include <sstream>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

namespace {

namespace pkc = adm::pkc;
namespace fs = std::filesystem;

std::string WinuaeCorePath()
{
    const char* path = std::getenv("PEEKABOO_TEST_WINUAE_CORE");
    return path ? std::string(path) : std::string{};
}

// The core's log, every level, as PkcHost::log gives it (the emulator thread's lines too).
std::mutex g_coreLogMutex;
std::string g_coreLog;

void CaptureCoreLog(void*, uint32_t, const char* text, size_t len)
{
    std::lock_guard<std::mutex> lock(g_coreLogMutex);
    if (g_coreLog.size() < (4u << 20))
        g_coreLog.append(text, len);
}

std::string CoreLog()
{
    std::lock_guard<std::mutex> lock(g_coreLogMutex);
    return g_coreLog;
}

// F24's measurement (the finishing run's B4, phase 5's B1 and B2) on one machine: a frame-start
// capture loaded back, the 50 frames after it against the live run's.
struct BeamRaceReload
{
    int pictures = 0, settled = 0, sound = 0; // settled: pictures 4 to 50 alike
    bool ramSame = false;
    int loadsAlike = 0; // a second load's pictures as the first's; -1: its RAM isn't
};

// One loaded image of the fork, its core, and a scratch save directory.
class NativeCore : public ::testing::Test
{
protected:
    void SetUp() override
    {
        corePath = WinuaeCorePath();
        if (corePath.empty())
            GTEST_SKIP() << "PEEKABOO_TEST_WINUAE_CORE is not set";
        ASSERT_TRUE(fs::is_regular_file(corePath)) << corePath;
        romDir = fs::absolute("emulation");
        saveDir = fs::temp_directory_path() /
                  ("peekaboo_nativecore_" +
                   std::string(::testing::UnitTest::GetInstance()->current_test_info()->name()));
        fs::create_directories(saveDir);
        romDirText = romDir.string();
        saveDirText = saveDir.string();
        host.size = sizeof(host);
        host.system_dir = romDirText.c_str();
        host.save_dir = saveDirText.c_str();
        host.log = &CaptureCoreLog;
        {
            std::lock_guard<std::mutex> lock(g_coreLogMutex);
            g_coreLog.clear();
        }

        std::string error;
        // A machine per test, each in an image of its own (CoreLoader.h).
        library = pkc::OpenCoreLibraryForMachine(corePath, &error);
        ASSERT_NE(library, nullptr) << error;
        ASSERT_EQ(pkc::DetectCoreKind(library), pkc::CoreKind::Native);
        ASSERT_EQ(pkc::MakeCore(library, pkc::CoreKind::Native, &host, made, &error), PKC_OK)
            << error;
        api = made.api;
        core = made.core;
    }

    void TearDown() override
    {
        if (api && core)
            api->destroy(core);
        if (library)
            pkc::CloseCoreLibrary(library);
        std::error_code ec;
        if (!saveDir.empty())
            fs::remove_all(saveDir, ec);
    }

    // The A500 preset with Kickstart 1.3, as the host would give it.
    std::string A500Text(const std::string& df0 = {}) const
    {
        pkc::NativeMachine machine;
        machine.modelId = "A500";
        machine.kickstartPath = (romDir / "kick34005.A500").string();
        machine.chipMemory = "1";
        machine.slowMemory = "2";
        machine.fastMemory = "0";
        machine.df0 = df0;
        return pkc::NativeMachineLines(machine);
    }

    PkcStop RunFrames(uint64_t frames)
    {
        PkcRunRequest request{};
        request.size = sizeof(request);
        request.until = PKC_UNTIL_FRAMES;
        request.count = frames;
        PkcStop stop{};
        stop.size = sizeof(stop);
        EXPECT_EQ(api->run(core, &request, &stop), PKC_OK) << api->last_error();
        return stop;
    }

    std::string corePath;
    fs::path romDir, saveDir;
    std::string romDirText, saveDirText;
    PkcHost host{};
    void* library = nullptr;
    pkc::MadeCore made;
    const PkcApi* api = nullptr;
    PkcCore* core = nullptr;

    void MeasureBeamRaceReload(const char* model, const char* rom, BeamRaceReload& out);
};

std::vector<uint8_t> FileBytes(const fs::path& path, size_t n)
{
    std::ifstream in(path, std::ios::binary);
    std::vector<uint8_t> out(n);
    in.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(n));
    out.resize(static_cast<size_t>(in.gcount()));
    return out;
}

} // namespace

// The version: ours, WinUAE's release and the fork's commit (F21's run, item 4).
TEST_F(NativeCore, TheVersionNamesTheForksCommit)
{
    const std::string version = api->version;
    EXPECT_TRUE(
        std::regex_match(version, std::regex(R"(2\.0\.\d+\+winuae-6\.1\.0-[0-9a-f]{7}(-dirty)?)")))
        << version;
}

// F21: a peekaboo.* key the core doesn't take is refused, naming the line; the drive keys become
// .uae lines; plain .uae keys go to WinUAE.
TEST_F(NativeCore, ConfigureRefusesAPeekabooKeyItDoesntTake)
{
    const std::string text = A500Text() + "peekaboo.bogus.key=1\n";
    EXPECT_EQ(api->configure(core, text.c_str()), PKC_E_CONFIG);
    const std::string error = api->last_error();
    EXPECT_NE(error.find("peekaboo.bogus.key=1"), std::string::npos) << error;
    // A live drive is apply_config's, never configure's (as on PuAE).
    EXPECT_EQ(api->configure(core, (A500Text() + "peekaboo.drive.0.bridge=x\n").c_str()),
              PKC_E_CONFIG);

    const std::string good = A500Text() + "peekaboo.drive.0.enabled=1\npeekaboo.drive.0.type=0\n"
                                          "peekaboo.drive.1.enabled=1\npeekaboo.drive.1.type=1\n"
                                          "peekaboo.drive.2.enabled=0\npeekaboo.drive.2.type=0\n"
                                          "no_such_winuae_key=1\n";
    ASSERT_EQ(api->configure(core, good.c_str()), PKC_OK) << api->last_error();
    // F23: the configuration file is this image's own.
    std::string uae;
    for (const auto& entry : fs::directory_iterator(saveDir))
        if (entry.path().extension() == ".uae")
            uae = entry.path().filename().string();
    EXPECT_TRUE(std::regex_match(uae, std::regex(R"(peekaboo_core_\d+_[0-9a-f]+\.uae)"))) << uae;
    std::ifstream in(saveDir / uae);
    const std::string written((std::istreambuf_iterator<char>(in)),
                              std::istreambuf_iterator<char>());
    in.close();
    EXPECT_EQ(written.find("\npeekaboo."), std::string::npos) << written;
    EXPECT_NE(written.find("floppy1type=1\n"), std::string::npos) << written;
    EXPECT_NE(written.find("floppy2type=-1\n"), std::string::npos) << written;
    EXPECT_NE(written.find("nr_floppies=2\n"), std::string::npos) << written;
    EXPECT_NE(written.find("no_such_winuae_key=1\n"), std::string::npos) << written;
    RunFrames(2);

    // destroy() takes the image's files with it.
    api->destroy(core);
    core = nullptr;
    for (const auto& entry : fs::directory_iterator(saveDir))
        EXPECT_EQ(entry.path().filename().string().rfind("peekaboo_core_", 0), std::string::npos)
            << entry.path();
}

// Phase 3 B1 (PuAE's 1260): a Kickstart the CPU can't run, an A1200 ROM on the A500's 68000.
// WinUAE's memory_reset() answers it with notify_user() and uae_restart(), back to its GUI. In
// PuAE's port that left the CPU tables unbuilt, and the host process died on a call through NULL;
// on the fork real_main() met the same ROM again and restarted forever, so the first run() never
// returned. The fork refuses the restart: run() returns, the machine runs on with the ROM (which
// fails, as on the real CPU), and the core's log says why in PuAE's words.
TEST_F(NativeCore, AKickstartTheCpuCantRunLeavesTheProcessAlive)
{
    pkc::NativeMachine machine;
    machine.modelId = "A500";
    machine.kickstartPath = (romDir / "kick40068.A1200").string();
    machine.chipMemory = "1";
    machine.slowMemory = "2";
    machine.fastMemory = "0";
    ASSERT_EQ(api->configure(core, pkc::NativeMachineLines(machine).c_str()), PKC_OK)
        << api->last_error();

    // The run on a thread of its own, so a run() that never returns fails the test rather than
    // hanging the suite. Then the image is left loaded: unloading it under a running emulator
    // thread would take the process down.
    struct Outcome
    {
        std::promise<int32_t> result;
        PkcStop stop{};
    };
    auto outcome = std::make_shared<Outcome>();
    std::future<int32_t> result = outcome->result.get_future();
    std::thread([api = api, core = core, outcome] {
        PkcRunRequest request{};
        request.size = sizeof(request);
        request.until = PKC_UNTIL_FRAMES;
        request.count = 50;
        outcome->stop.size = sizeof(outcome->stop);
        outcome->result.set_value(api->run(core, &request, &outcome->stop));
    }).detach();
    if (result.wait_for(std::chrono::seconds(60)) != std::future_status::ready) {
        core = nullptr;
        api = nullptr;
        library = nullptr;
        FAIL() << "run() didn't return: WinUAE restarted into a GUI the core hasn't";
    }
    ASSERT_EQ(result.get(), PKC_OK) << api->last_error();
    EXPECT_EQ(outcome->stop.reason, uint32_t(PKC_STOP_UNTIL));
    EXPECT_EQ(outcome->stop.frame, 50u);
    const std::string log = CoreLog();
    EXPECT_NE(log.find("Kickstart 'KS ROM v3.1 (A1200)' needs a 68EC020 or later CPU, but this "
                       "machine has a 68000 with 24-bit addressing; it is not expected to boot."),
              std::string::npos)
        << log.substr(log.size() > 6000 ? log.size() - 6000 : 0);
    // The machine runs on, and a reset meets the check again without a restart.
    ASSERT_EQ(api->reset(core, PKC_RESET_HARD), PKC_OK) << api->last_error();
    EXPECT_EQ(RunFrames(10).frame, 60u);
}

// F22: a kind the core doesn't take (one past the last, say) is ignored, and the keys beside it
// still arrive.
TEST_F(NativeCore, PushInputIgnoresKindsItDoesntTake)
{
    ASSERT_EQ(api->configure(core, A500Text().c_str()), PKC_OK) << api->last_error();
    PkcInput events[2]{};
    events[0].size = events[1].size = sizeof(PkcInput);
    events[0].kind = PKC_INPUT_PADDLE + 1;
    events[1].kind = PKC_INPUT_KEY;
    events[1].code = 0x40;
    events[1].value = 1;
    EXPECT_EQ(api->push_input(core, events, 2), PKC_OK) << api->last_error();
}

// read_memory / write_memory on RAM and ROM, through WinUAE's banks, and the memory map.
TEST_F(NativeCore, MemoryReadsRamAndRomWithoutSideEffects)
{
    ASSERT_EQ(api->configure(core, A500Text().c_str()), PKC_OK) << api->last_error();
    uint8_t buf[16]{};
    EXPECT_EQ(api->read_memory(core, PKC_SPACE_CPU, 0, buf, 4, PKC_MEM_PEEK), PKC_E_STATE);
    RunFrames(300); // past exec's start: ExecBase is at $4
    PkcCaps caps{};
    caps.size = sizeof(caps);
    ASSERT_EQ(api->get_caps(core, &caps), PKC_OK);
    EXPECT_NE(caps.space_mask & (1u << PKC_SPACE_CPU), 0u);
    EXPECT_NE(caps.snapshot_mask & (uint64_t(1) << PKC_SNAP_MEMORY_MAP), 0u);

    // The Kickstart, as the file has it.
    const auto rom = FileBytes(romDir / "kick34005.A500", 16);
    ASSERT_EQ(rom.size(), 16u);
    ASSERT_EQ(api->read_memory(core, PKC_SPACE_CPU, 0xFC0000, buf, 16, PKC_MEM_PEEK), PKC_OK)
        << api->last_error();
    EXPECT_EQ(std::memcmp(buf, rom.data(), 16), 0);
    // ExecBase.
    ASSERT_EQ(api->read_memory(core, PKC_SPACE_CPU, 4, buf, 4, 0), PKC_OK) << api->last_error();
    const uint32_t execBase =
        (uint32_t(buf[0]) << 24) | (uint32_t(buf[1]) << 16) | (uint32_t(buf[2]) << 8) | buf[3];
    EXPECT_NE(execBase, 0u);
    EXPECT_EQ(execBase & 1u, 0u);

    // Chip RAM written and read back.
    const uint8_t pattern[4] = {0xDE, 0xAD, 0xBE, 0xEF};
    ASSERT_EQ(api->write_memory(core, PKC_SPACE_CPU, 0x70000, pattern, 4, 0), PKC_OK)
        << api->last_error();
    ASSERT_EQ(api->read_memory(core, PKC_SPACE_CPU, 0x70000, buf, 4, PKC_MEM_PEEK), PKC_OK);
    EXPECT_EQ(std::memcmp(buf, pattern, 4), 0);

    // The custom chips and the CIAs answer as unmapped (reading them has side effects), and so
    // does nothing; the ROM can't be written.
    EXPECT_EQ(api->read_memory(core, PKC_SPACE_CPU, 0xDFF006, buf, 2, PKC_MEM_PEEK),
              PKC_E_NOT_FOUND);
    EXPECT_EQ(api->read_memory(core, PKC_SPACE_CPU, 0xBFE001, buf, 1, PKC_MEM_PEEK),
              PKC_E_NOT_FOUND);
    EXPECT_EQ(api->write_memory(core, PKC_SPACE_CPU, 0xFC0000, pattern, 4, 0), PKC_E_NOT_FOUND);
    ASSERT_EQ(api->read_memory(core, PKC_SPACE_CPU, 0xFC0000, buf, 4, PKC_MEM_PEEK), PKC_OK);
    EXPECT_EQ(std::memcmp(buf, rom.data(), 4), 0);
    EXPECT_EQ(api->read_memory(core, PKC_SPACE_CPU, 0, buf, 4, PKC_MEM_BUS), PKC_E_UNSUPPORTED);

    // The memory map: Chip RAM at 0 and the Kickstart where the CPU sees it, with host
    // pointers that read what read_memory reads.
    PkcMemRegion regions[32]{};
    size_t needed = 0;
    ASSERT_EQ(api->get_snapshot(core, PKC_SNAP_MEMORY_MAP, 0, regions, sizeof(regions), &needed),
              PKC_OK)
        << api->last_error();
    const size_t count = needed / sizeof(PkcMemRegion);
    bool chip = false, kick = false, slow = false;
    for (size_t i = 0; i < count; ++i) {
        const PkcMemRegion& r = regions[i];
        if (std::string(r.name) == "Chip RAM" && r.addr == 0) {
            chip = true;
            EXPECT_EQ(r.length, 512u * 1024u);
            EXPECT_NE(r.flags & PKC_REGION_CHIP, 0u);
            EXPECT_EQ(std::memcmp(r.host + 0x70000, pattern, 4), 0);
        }
        if (std::string(r.name) == "Slow RAM" && r.addr == 0xC00000)
            slow = true;
        // A 256 KB Kickstart may be listed as its 512 KB bank at $F80000 (mirrored).
        if (std::string(r.name) == "Kickstart ROM" && r.addr <= 0xFC0000 &&
            r.addr + r.length > 0xFC0000) {
            kick = true;
            EXPECT_NE(r.flags & PKC_REGION_ROM, 0u);
            EXPECT_EQ(std::memcmp(r.host + (0xFC0000 - r.addr), rom.data(), 16), 0);
        }
    }
    EXPECT_TRUE(chip);
    EXPECT_TRUE(slow);
    EXPECT_TRUE(kick);
}

// Phase 5's B6 (Adam's Q6): a base .uae's rows are the base and the options change them, on the
// machine the fork builds. The file asks for 2 MB of Chip RAM and 4 MB of Fast; the options
// say 512 KB and none, and leave Slow RAM to the file (auto: no row), which asks for 1 MB.
TEST_F(NativeCore, TheOptionsWinOverABaseUae)
{
    pkc::NativeMachine machine;
    machine.modelId = "A500";
    machine.kickstartPath = (romDir / "kick34005.A500").string();
    machine.chipMemory = "1";
    machine.fastMemory = "0";
    machine.uaeText = "chipmem_size=4\nfastmem_size=4\nbogomem_size=4\n";
    ASSERT_EQ(api->configure(core, pkc::NativeMachineLines(machine).c_str()), PKC_OK)
        << api->last_error();
    RunFrames(2);
    PkcMemRegion regions[32]{};
    size_t needed = 0;
    ASSERT_EQ(api->get_snapshot(core, PKC_SNAP_MEMORY_MAP, 0, regions, sizeof(regions), &needed),
              PKC_OK)
        << api->last_error();
    uint32_t chip = 0, slow = 0, fast = 0;
    for (size_t i = 0; i < needed / sizeof(PkcMemRegion); ++i) {
        const std::string name = regions[i].name;
        if (name == "Chip RAM" && regions[i].addr == 0)
            chip = regions[i].length;
        else if (name == "Slow RAM")
            slow += regions[i].length;
        else if (name.find("Fast") != std::string::npos)
            fast += regions[i].length;
    }
    EXPECT_EQ(chip, 512u * 1024u) << "the option's, not the file's 2 MB";
    EXPECT_EQ(fast, 0u) << "the option's none, not the file's 4 MB";
    EXPECT_EQ(slow, 1024u * 1024u) << "Slow RAM on auto: the file's 1 MB";
}

namespace {

// A copy of a disk in the test's own folder: the core may write to what it is given.
fs::path CopyDisk(const fs::path& from, const fs::path& dir, const std::string& name)
{
    const fs::path to = dir / name;
    fs::copy_file(from, to, fs::copy_options::overwrite_existing);
    return to;
}

const fs::path kCosmicOrbs = "D:/scratch/pk-winuae-build/appcheck/main/cosmicorbs.adf";

} // namespace

// media_* on DF0-DF3 after configure: before the first run (the configuration's floppy lines)
// and with a machine (WinUAE's disk code); the drive's state and lamps.
TEST_F(NativeCore, FloppiesGoInAndOutAndTheDriveSaysSo)
{
    if (!fs::is_regular_file(kCosmicOrbs))
        GTEST_SKIP() << "no " << kCosmicOrbs;
    const fs::path disk = CopyDisk(kCosmicOrbs, saveDir, "disk.adf");
    const std::string diskPath = disk.generic_string();
    PkcCaps caps{};
    caps.size = sizeof(caps);
    ASSERT_EQ(api->get_caps(core, &caps), PKC_OK);
    EXPECT_EQ(caps.media_mask & 0xFu, 0xFu);
    EXPECT_NE(caps.flags & PKC_CAP_MEDIA_FLAGS, 0u);
    EXPECT_NE(caps.event_mask & (1u << PKC_EVENT_LED), 0u);
    EXPECT_NE(caps.snapshot_mask & (uint64_t(1) << PKC_SNAP_DRIVE), 0u);

    const std::string text = A500Text() + "peekaboo.drive.0.enabled=1\npeekaboo.drive.0.type=0\n"
                                          "peekaboo.drive.1.enabled=1\npeekaboo.drive.1.type=0\n";
    ASSERT_EQ(api->configure(core, text.c_str()), PKC_OK) << api->last_error();
    PkcMediaRequest request{};
    request.size = sizeof(request);
    request.path = diskPath.c_str();
    request.flags = PKC_MEDIA_WRITE_PROTECT;
    // Before the first run: into the configuration.
    ASSERT_EQ(api->media_insert(core, PKC_MEDIA_DF0, &request), PKC_OK) << api->last_error();
    PkcMediaInfo info{};
    info.size = sizeof(info);
    ASSERT_EQ(api->media_get(core, PKC_MEDIA_DF0, &info), PKC_OK);
    EXPECT_EQ(info.present, 1u);
    EXPECT_EQ(std::string(info.path), diskPath);
    EXPECT_EQ(info.slot_present, 1u);
    info = PkcMediaInfo{};
    info.size = sizeof(info);
    ASSERT_EQ(api->media_get(core, PKC_MEDIA_DF0 + 2, &info), PKC_OK);
    EXPECT_EQ(info.slot_present, 0u);

    RunFrames(400); // Kickstart 1.3 reads the boot block well before this
    info = PkcMediaInfo{};
    info.size = sizeof(info);
    ASSERT_EQ(api->media_get(core, PKC_MEDIA_DF0, &info), PKC_OK) << api->last_error();
    EXPECT_EQ(info.present, 1u);
    EXPECT_EQ(std::string(info.path), diskPath);
    EXPECT_NE(info.flags & PKC_MEDIA_WRITE_PROTECT, 0u);
    EXPECT_EQ(info.drive_type, 0u);
    PkcDriveState drive{};
    size_t needed = 0;
    ASSERT_EQ(api->get_snapshot(core, PKC_SNAP_DRIVE, 0, &drive, sizeof(drive), &needed), PKC_OK);
    EXPECT_EQ(drive.present, 1u);
    EXPECT_EQ(drive.disk_in, 1u);
    EXPECT_EQ(drive.write_protected, 1u);

    // The lamps: the power LED came on, and DF0's motor ran (the disk boots).
    bool power = false, df0 = false, track = false;
    PkcEvent events[256];
    for (size_t n; (n = api->poll_events(core, events, 256)) > 0;)
        for (size_t i = 0; i < n; ++i) {
            if (events[i].kind == PKC_EVENT_LED && events[i].index == PKC_LED_POWER &&
                events[i].value)
                power = true;
            if (events[i].kind == PKC_EVENT_LED && events[i].index == PKC_LED_DF0 &&
                events[i].value)
                df0 = true;
            if (events[i].kind == PKC_EVENT_DRIVE_TRACK && events[i].index == 0 &&
                events[i].value > 0)
                track = true;
        }
    EXPECT_TRUE(power);
    EXPECT_TRUE(df0);
    EXPECT_TRUE(track);

    // Write protection: cheap and silent.
    ASSERT_EQ(api->media_set_flags(core, PKC_MEDIA_DF0, 0), PKC_OK) << api->last_error();
    ASSERT_EQ(api->get_snapshot(core, PKC_SNAP_DRIVE, 0, &drive, sizeof(drive), &needed), PKC_OK);
    RunFrames(1);
    ASSERT_EQ(api->get_snapshot(core, PKC_SNAP_DRIVE, 0, &drive, sizeof(drive), &needed), PKC_OK);
    EXPECT_EQ(drive.write_protected, 0u);
    ASSERT_EQ(api->media_set_flags(core, PKC_MEDIA_DF0, PKC_MEDIA_WRITE_PROTECT), PKC_OK);
    RunFrames(1);
    ASSERT_EQ(api->get_snapshot(core, PKC_SNAP_DRIVE, 0, &drive, sizeof(drive), &needed), PKC_OK);
    EXPECT_EQ(drive.write_protected, 1u);

    // DF1 after the machine is built: in at the next frames.
    const fs::path second = CopyDisk(kCosmicOrbs, saveDir, "second.adf");
    const std::string secondPath = second.generic_string();
    request.path = secondPath.c_str();
    ASSERT_EQ(api->media_insert(core, PKC_MEDIA_DF0 + 1, &request), PKC_OK) << api->last_error();
    // WinUAE's insert delay: a drive that has had no disk since reset still holds its change
    // line, so the disk goes in after its two-second eject-and-insert.
    RunFrames(150);
    info = PkcMediaInfo{};
    info.size = sizeof(info);
    ASSERT_EQ(api->media_get(core, PKC_MEDIA_DF0 + 1, &info), PKC_OK);
    EXPECT_EQ(std::string(info.path), secondPath);
    ASSERT_EQ(api->get_snapshot(core, PKC_SNAP_DRIVE, 1, &drive, sizeof(drive), &needed), PKC_OK);
    EXPECT_EQ(drive.disk_in, 1u);

    // Out: at once.
    ASSERT_EQ(api->media_eject(core, PKC_MEDIA_DF0 + 1), PKC_OK) << api->last_error();
    info = PkcMediaInfo{};
    info.size = sizeof(info);
    ASSERT_EQ(api->media_get(core, PKC_MEDIA_DF0 + 1, &info), PKC_OK);
    EXPECT_EQ(info.present, 0u);
    EXPECT_NE(info.flags & PKC_MEDIA_WRITE_PROTECT, 0u); // an empty drive reports protected
    RunFrames(1);
    ASSERT_EQ(api->get_snapshot(core, PKC_SNAP_DRIVE, 1, &drive, sizeof(drive), &needed), PKC_OK);
    EXPECT_EQ(drive.disk_in, 0u);
    // A drive that isn't fitted refuses.
    EXPECT_EQ(api->media_insert(core, PKC_MEDIA_DF0 + 2, &request), PKC_E_STATE);
}

namespace {

// A floppy whose boot block copies the ports into chip RAM forever: JOY1DAT to $100, CIA-A's PRA
// (the fire buttons, active low) to $102, JOY0DAT (the mouse counters) to $104. What the stick
// and mouse did is then read back from RAM, with no side effects on the chips.
fs::path PortEchoDisk(const fs::path& dir)
{
    std::vector<uint8_t> disk(901120, 0);
    const uint8_t code[] = {
        0x33, 0xF9, 0x00, 0xDF, 0xF0, 0x0C, 0x00, 0x00, 0x01, 0x00, // move.w $dff00c,$100
        0x13, 0xF9, 0x00, 0xBF, 0xE0, 0x01, 0x00, 0x00, 0x01, 0x02, // move.b $bfe001,$102
        0x33, 0xF9, 0x00, 0xDF, 0xF0, 0x0A, 0x00, 0x00, 0x01, 0x04, // move.w $dff00a,$104
        0x60, 0xE0,                                                 // bra.s the first
    };
    disk[0] = 'D';
    disk[1] = 'O';
    disk[2] = 'S';
    disk[3] = 0;
    disk[11] = 0x70; // root block 880
    disk[10] = 0x03;
    std::memcpy(disk.data() + 12, code, sizeof(code));
    uint32_t sum = 0;
    for (size_t i = 0; i < 1024; i += 4) {
        const uint32_t v = (uint32_t(disk[i]) << 24) | (uint32_t(disk[i + 1]) << 16) |
                           (uint32_t(disk[i + 2]) << 8) | disk[i + 3];
        const uint32_t before = sum;
        sum += v;
        if (sum < before)
            ++sum;
    }
    sum = ~sum;
    disk[4] = uint8_t(sum >> 24);
    disk[5] = uint8_t(sum >> 16);
    disk[6] = uint8_t(sum >> 8);
    disk[7] = uint8_t(sum);
    const fs::path path = dir / "portecho.adf";
    std::ofstream out(path, std::ios::binary);
    out.write(reinterpret_cast<const char*>(disk.data()), std::streamsize(disk.size()));
    return path;
}

void PushPorts(const PkcApi* api, PkcCore* core, uint32_t joy1, uint32_t mouseButtons,
               int32_t dx = 0, int32_t dy = 0)
{
    PkcInput in[3]{};
    for (auto& e : in)
        e.size = sizeof(e);
    in[0].kind = PKC_INPUT_MOUSE;
    in[0].port = 0;
    in[0].dx = dx;
    in[0].dy = dy;
    in[0].buttons = mouseButtons;
    in[1].kind = PKC_INPUT_JOYSTICK;
    in[1].port = 0;
    in[2].kind = PKC_INPUT_JOYSTICK;
    in[2].port = 1;
    in[2].buttons = joy1;
    ASSERT_EQ(api->push_input(core, in, 3), PKC_OK) << api->last_error();
}

} // namespace

// The mouse on port 0 and the joystick on port 1, as the chips see them.
TEST_F(NativeCore, TheStickAndTheMouseReachThePorts)
{
    const fs::path disk = PortEchoDisk(saveDir);
    ASSERT_EQ(api->configure(core, A500Text(disk.generic_string()).c_str()), PKC_OK)
        << api->last_error();
    PkcCaps caps{};
    caps.size = sizeof(caps);
    ASSERT_EQ(api->get_caps(core, &caps), PKC_OK);
    EXPECT_NE(caps.input_mask & (1u << PKC_INPUT_MOUSE), 0u);
    EXPECT_NE(caps.input_mask & (1u << PKC_INPUT_JOYSTICK), 0u);
    auto peek = [&](uint32_t addr) {
        uint8_t b[2] = {};
        EXPECT_EQ(api->read_memory(core, PKC_SPACE_CPU, addr, b, 2, 0), PKC_OK);
        return uint16_t((b[0] << 8) | b[1]);
    };
    // Kickstart 1.3 boots the disk; the loop runs from then on.
    const uint8_t marker[2] = {0xAB, 0xCD};
    PushPorts(api, core, 0, 0);
    RunFrames(40); // past the ROM overlay at 0: chip RAM is at $100 from exec's start
    ASSERT_EQ(api->write_memory(core, PKC_SPACE_CPU, 0x100, marker, 2, 0), PKC_OK);
    RunFrames(400);
    ASSERT_NE(peek(0x100), 0xABCD) << "the boot block never ran";
    // JOY1DAT's direction bits (1, 0, 9, 8: the HRM's table); the rest is the port's counter,
    // which WinUAE steps as a stick's lines change.
    EXPECT_EQ(peek(0x100) & 0x0303, 0x0000); // the stick at rest
    EXPECT_EQ(peek(0x102) & 0xC000, 0xC000); // neither fire button
    const uint16_t mouse0 = peek(0x104);

    PushPorts(api, core, PKC_JOY_RIGHT | PKC_JOY_FIRE1, 0);
    RunFrames(2);
    EXPECT_EQ(peek(0x100) & 0x0303, 0x0003); // right: bit 1, and bit 1 ^ bit 0 = down = 0
    EXPECT_EQ(peek(0x102) & 0x8000, 0u) << "port 1's fire (CIA-A PA7) not low";
    EXPECT_NE(peek(0x102) & 0x4000, 0u);

    PushPorts(api, core, PKC_JOY_UP | PKC_JOY_LEFT, 0);
    RunFrames(2);
    EXPECT_EQ(peek(0x100) & 0x0303, 0x0200); // left: bit 9; up: bit 9 ^ bit 8 = 1
    EXPECT_NE(peek(0x102) & 0x8000, 0u);

    PushPorts(api, core, 0, PKC_MOUSE_LEFT, 20, 10);
    RunFrames(2);
    EXPECT_EQ(peek(0x100) & 0x0303, 0x0000);
    EXPECT_EQ(peek(0x102) & 0x4000, 0u) << "the left mouse button (CIA-A PA6) not low";
    const uint16_t mouse1 = peek(0x104);
    EXPECT_EQ(uint8_t(mouse1 - mouse0), 20) << std::hex << mouse0 << " -> " << mouse1;
    EXPECT_EQ(uint8_t((mouse1 >> 8) - (mouse0 >> 8)), 10);

    // Held state holds until pushed again; motion is taken once.
    RunFrames(2);
    EXPECT_EQ(peek(0x104), mouse1);
    EXPECT_EQ(peek(0x102) & 0x4000, 0u);
    PushPorts(api, core, 0, 0);
    RunFrames(2);
    EXPECT_NE(peek(0x102) & 0x4000, 0u);
}

namespace {

// A floppy whose boot block writes block 2 through trackdisk (the boot's own IOStdReq) and then
// flushes it: CMD_WRITE's io_Error to $108, CMD_UPDATE's to $109, $1234 at $10A when done. The
// block written starts $DEADBEEF.
fs::path WritingDisk(const fs::path& dir)
{
    const uint16_t code[] = {
        0x23FC, 0xDEAD, 0xBEEF, 0x0004, 0x0000, // move.l #$deadbeef,$40000
        0x2449,                                 // move.l a1,a2
        0x357C, 0x0003, 0x001C,                 // move.w #CMD_WRITE,IO_COMMAND(a2)
        0x257C, 0x0004, 0x0000, 0x0028,         // move.l #$40000,IO_DATA(a2)
        0x257C, 0x0000, 0x0200, 0x0024,         // move.l #512,IO_LENGTH(a2)
        0x257C, 0x0000, 0x0400, 0x002C,         // move.l #1024,IO_OFFSET(a2)
        0x224A,                                 // move.l a2,a1
        0x4EAE, 0xFE38,                         // jsr DoIO(a6)
        0x13EA, 0x001F, 0x0000, 0x0108,         // move.b IO_ERROR(a2),$108
        0x357C, 0x0004, 0x001C,                 // move.w #CMD_UPDATE,IO_COMMAND(a2)
        0x224A,                                 // move.l a2,a1
        0x4EAE, 0xFE38,                         // jsr DoIO(a6)
        0x13EA, 0x001F, 0x0000, 0x0109,         // move.b IO_ERROR(a2),$109
        0x33FC, 0x1234, 0x0000, 0x010A,         // move.w #$1234,$10a
        0x60FE,                                 // bra.s *
    };
    std::vector<uint8_t> disk(901120, 0);
    const uint8_t head[12] = {'D', 'O', 'S', 0, 0, 0, 0, 0, 0, 0, 0x03, 0x70};
    std::memcpy(disk.data(), head, sizeof(head));
    for (size_t i = 0; i < sizeof(code) / sizeof(code[0]); ++i) {
        disk[12 + i * 2] = uint8_t(code[i] >> 8);
        disk[13 + i * 2] = uint8_t(code[i]);
    }
    uint32_t sum = 0;
    for (size_t i = 0; i < 1024; i += 4) {
        const uint32_t v = (uint32_t(disk[i]) << 24) | (uint32_t(disk[i + 1]) << 16) |
                           (uint32_t(disk[i + 2]) << 8) | disk[i + 3];
        const uint32_t before = sum;
        sum += v;
        if (sum < before)
            ++sum;
    }
    sum = ~sum;
    for (int i = 0; i < 4; ++i)
        disk[4 + i] = uint8_t(sum >> (24 - 8 * i));
    const fs::path path = dir / "writing.adf";
    std::ofstream out(path, std::ios::binary);
    out.write(reinterpret_cast<const char*>(disk.data()), std::streamsize(disk.size()));
    return path;
}

} // namespace

// The guest refuses to write to a protected disk: protection asked for before the first run
// (the configuration's floppy0wp line, forced again at the first stop) reaches trackdisk.
TEST_F(NativeCore, TheGuestCantWriteToAProtectedDisk)
{
    const fs::path disk = WritingDisk(saveDir);
    const std::string path = disk.generic_string();
    ASSERT_EQ(api->configure(core, A500Text(path).c_str()), PKC_OK) << api->last_error();
    ASSERT_EQ(api->media_set_flags(core, PKC_MEDIA_DF0, PKC_MEDIA_WRITE_PROTECT), PKC_OK)
        << api->last_error();
    RunFrames(600);
    uint8_t got[4] = {};
    ASSERT_EQ(api->read_memory(core, PKC_SPACE_CPU, 0x108, got, 4, 0), PKC_OK);
    ASSERT_EQ((got[2] << 8) | got[3], 0x1234) << "the boot block never finished";
    // Kickstart 1.3's trackdisk.device buffers a track: CMD_WRITE fills the buffer, and the
    // refusal comes when CMD_UPDATE writes it out.
    EXPECT_EQ(got[0], 0) << "CMD_WRITE";
    EXPECT_EQ(got[1], 28) << "CMD_UPDATE: not TDERR_WriteProt";
    const std::vector<uint8_t> block = FileBytes(disk, 1028);
    ASSERT_EQ(block.size(), 1028u);
    EXPECT_EQ(block[1024], 0);
}

// ... and writes to one that isn't, through to the file.
TEST_F(NativeCore, TheGuestWritesToAnUnprotectedDisk)
{
    const fs::path disk = WritingDisk(saveDir);
    ASSERT_EQ(api->configure(core, A500Text(disk.generic_string()).c_str()), PKC_OK)
        << api->last_error();
    RunFrames(600);
    uint8_t got[4] = {};
    ASSERT_EQ(api->read_memory(core, PKC_SPACE_CPU, 0x108, got, 4, 0), PKC_OK);
    ASSERT_EQ((got[2] << 8) | got[3], 0x1234) << "the boot block never finished";
    EXPECT_EQ(got[0], 0);
    EXPECT_EQ(got[1], 0);
    api->destroy(core); // WinUAE writes the track back by the time the drive stops at the latest
    core = nullptr;
    const std::vector<uint8_t> block = FileBytes(disk, 1028);
    ASSERT_EQ(block.size(), 1028u);
    EXPECT_EQ(block[1024], 0xDE);
    EXPECT_EQ(block[1027], 0xEF);
}

// The picture in PuAE's shape (Q4): the host's lines ask for it, the core crops to it and says
// where it sits on the beam, in the frame and the geometry snapshot.
TEST_F(NativeCore, ThePictureIsPuaesWindowAndSaysWhereItIs)
{
    ASSERT_EQ(api->configure(core, A500Text().c_str()), PKC_OK) << api->last_error();
    PkcCaps caps{};
    caps.size = sizeof(caps);
    ASSERT_EQ(api->get_caps(core, &caps), PKC_OK);
    EXPECT_NE(caps.snapshot_mask & (uint64_t(1) << PKC_SNAP_DISPLAY_GEOMETRY), 0u);
    // Known at configure, before a frame: the host takes the aspect then.
    PkcAvInfo av{};
    av.size = sizeof(av);
    ASSERT_EQ(api->get_av_info(core, &av), PKC_OK);
    EXPECT_EQ(av.base_width, 720u);
    EXPECT_EQ(av.base_height, 287u);
    EXPECT_FLOAT_EQ(av.aspect, 720.0f / 574.0f);
    RunFrames(100);
    PkcFrame frame{};
    frame.size = sizeof(frame);
    ASSERT_EQ(api->get_frame(core, &frame), PKC_OK) << api->last_error();
    EXPECT_EQ(frame.width, 720u);
    EXPECT_EQ(frame.height, 287u);
    EXPECT_EQ(frame.pixel_shres, 2u);
    EXPECT_EQ(frame.line_rows, 1u);
    EXPECT_EQ(frame.window_x, 109 * 4); // PuAE's lores pixel 109 ...
    EXPECT_EQ(frame.window_y, 26);      // ... of line 26
    PkcDisplayGeometry g{};
    size_t needed = 0;
    ASSERT_EQ(api->get_snapshot(core, PKC_SNAP_DISPLAY_GEOMETRY, 0, &g, sizeof(g), &needed), PKC_OK)
        << api->last_error();
    // As the host's AmigaScreenMap reads it: hires (full_w > 400), one row a line (full_h <= 300).
    EXPECT_GT(g.full_w, 400);
    EXPECT_LE(g.full_h, 300);
    EXPECT_EQ((g.crop_x + g.visible_left_border) / 2, 109);
    EXPECT_EQ(g.frame_y_adjust + g.crop_y, 26);

    // A host with ABI 0.6's PkcFrame gets what it has room for.
    struct
    {
        PkcFrame frame;
        uint32_t guard;
    } old{};
    old.frame.size = offsetof(PkcFrame, window_x);
    old.frame.window_x = -7;
    ASSERT_EQ(api->get_frame(core, &old.frame), PKC_OK);
    EXPECT_EQ(old.frame.width, 720u);
    EXPECT_EQ(old.frame.window_x, -7);
}

namespace {

// A floppy whose boot block is `code` (at offset 12), with the root block at 880 and the sum
// Kickstart checks.
fs::path BootBlockDisk(const fs::path& path, const uint8_t* code, size_t length)
{
    std::vector<uint8_t> disk(901120, 0);
    disk[0] = 'D';
    disk[1] = 'O';
    disk[2] = 'S';
    disk[3] = 0;
    disk[10] = 0x03;
    disk[11] = 0x70; // root block 880
    std::memcpy(disk.data() + 12, code, length);
    uint32_t sum = 0;
    for (size_t i = 0; i < 1024; i += 4) {
        const uint32_t v = (uint32_t(disk[i]) << 24) | (uint32_t(disk[i + 1]) << 16) |
                           (uint32_t(disk[i + 2]) << 8) | disk[i + 3];
        const uint32_t before = sum;
        sum += v;
        if (sum < before)
            ++sum;
    }
    sum = ~sum;
    disk[4] = uint8_t(sum >> 24);
    disk[5] = uint8_t(sum >> 16);
    disk[6] = uint8_t(sum >> 8);
    disk[7] = uint8_t(sum);
    std::ofstream out(path, std::ios::binary);
    out.write(reinterpret_cast<const char*>(disk.data()), std::streamsize(disk.size()));
    return path;
}

// A boot block that turns the interrupts off, plays its own bytes on audio channel 0 over and
// over, and copies the beam position into COLOR00 forever: a picture that changes every frame
// and sound that isn't silence, with nothing in the guest waiting on the host.
fs::path RasterAndSoundDisk(const fs::path& dir)
{
    const uint8_t code[] = {
        0x33, 0xFC, 0x7F, 0xFF, 0x00, 0xDF, 0xF0, 0x9A,             // move.w #$7fff,INTENA
        0x41, 0xFA, 0xFF, 0xF6,                                     // lea start(pc),a0
        0x23, 0xC8, 0x00, 0xDF, 0xF0, 0xA0,                         // move.l a0,AUD0LC
        0x33, 0xFC, 0x01, 0xF4, 0x00, 0xDF, 0xF0, 0xA4,             // move.w #500,AUD0LEN
        0x33, 0xFC, 0x01, 0x2C, 0x00, 0xDF, 0xF0, 0xA6,             // move.w #300,AUD0PER
        0x33, 0xFC, 0x00, 0x40, 0x00, 0xDF, 0xF0, 0xA8,             // move.w #64,AUD0VOL
        0x33, 0xFC, 0x82, 0x01, 0x00, 0xDF, 0xF0, 0x96,             // move.w #$8201,DMACON
        0x33, 0xF9, 0x00, 0xDF, 0xF0, 0x06, 0x00, 0xDF, 0xF1, 0x80, // move.w VHPOSR,COLOR00
        0x60, 0xF4,                                                 // bra.s the copy
    };
    return BootBlockDisk(dir / "rastersound.adf", code, sizeof(code));
}

uint64_t Fnv(const void* data, size_t n, uint64_t h)
{
    const auto* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < n; i++) {
        h ^= p[i];
        h *= 1099511628211ull;
    }
    return h;
}

// What a machine does over the next 50 frames: the pictures, the sound, the chip RAM after.
struct After
{
    uint64_t pictures = 1469598103934665603ull;
    std::vector<int16_t> sound;
    std::vector<uint8_t> chip;
    uint64_t frame = 0;
};

uint64_t FrameHash(const PkcApi* api, PkcCore* core)
{
    PkcFrame frame{};
    frame.size = sizeof(frame);
    EXPECT_EQ(api->get_frame(core, &frame), PKC_OK) << api->last_error();
    return Fnv(frame.pixels, size_t(frame.pitch) * frame.height, 1469598103934665603ull);
}

void DrainAudio(const PkcApi* api, PkcCore* core, std::vector<int16_t>* into = nullptr)
{
    std::vector<int16_t> chunk(48000 * 2);
    size_t got = 0;
    while ((got = api->read_audio(core, chunk.data(), chunk.size() / 2)) > 0)
        if (into)
            into->insert(into->end(), chunk.begin(), chunk.begin() + std::ptrdiff_t(got * 2));
}

} // namespace

// Q5 and the host's restore path: with PKC_KNOB_STATE_CAPTURE armed the core takes a state at
// each frame start (line 0, mid-instruction on a cycle-exact CPU: WinUAE's tracer carries the
// instruction), and a load of it resumes there: the frame count, the RAM 50 frames on and the
// amount of sound are the capture's. The pictures and samples aren't yet (F24).
TEST_F(NativeCore, AFrameStartStateLoadsBackToTheSameMachine)
{
    const fs::path disk = RasterAndSoundDisk(saveDir);
    ASSERT_EQ(api->configure(core, A500Text(disk.string()).c_str()), PKC_OK) << api->last_error();
    PkcCaps caps{};
    caps.size = sizeof(caps);
    ASSERT_EQ(api->get_caps(core, &caps), PKC_OK);
    EXPECT_NE(caps.flags & PKC_CAP_STATE, 0u);
    EXPECT_NE(caps.knob_mask & (uint64_t(1) << PKC_KNOB_STATE_CAPTURE), 0u);
    size_t size = 0;
    EXPECT_EQ(api->state_size(core, &size), PKC_E_STATE); // WinUAE reads the machine at the start
    std::vector<uint8_t> none;
    size_t needed = 0;
    EXPECT_EQ(api->get_snapshot(core, PKC_SNAP_FRAME_START_STATE, 0, nullptr, 0, &needed),
              PKC_E_NOT_FOUND);
    ASSERT_EQ(api->knob_set(core, PKC_KNOB_STATE_CAPTURE, 0, 1), PKC_OK) << api->last_error();

    RunFrames(450); // the boot block has been running a while
    DrainAudio(api, core);
    ASSERT_EQ(api->state_size(core, &size), PKC_OK) << api->last_error();
    EXPECT_GT(size, size_t(1024 * 1024)); // the A500's chip and slow RAM, uncompressed
    PkcFrameStart start{};
    ASSERT_EQ(api->get_snapshot(core, PKC_SNAP_FRAME_START, 0, &start, sizeof(start), &needed),
              PKC_OK);
    EXPECT_GT(start.seq, 0u);
    ASSERT_EQ(api->get_snapshot(core, PKC_SNAP_FRAME_START_STATE, 0, nullptr, 0, &needed),
              PKC_E_BUFFER);
    EXPECT_EQ(needed, size);
    std::vector<uint8_t> saved(needed);
    ASSERT_EQ(
        api->get_snapshot(core, PKC_SNAP_FRAME_START_STATE, 0, saved.data(), saved.size(), &needed),
        PKC_OK)
        << api->last_error();

    auto record = [&](After& out) {
        for (int i = 0; i < 50; i++) {
            out.frame = RunFrames(1).frame;
            out.pictures = Fnv(&out.pictures, sizeof(out.pictures), FrameHash(api, core));
            DrainAudio(api, core, &out.sound);
        }
        out.chip.resize(512 * 1024);
        ASSERT_EQ(api->read_memory(core, PKC_SPACE_CPU, 0, out.chip.data(), out.chip.size(),
                                   PKC_MEM_PEEK),
                  PKC_OK)
            << api->last_error();
    };
    After first, again;
    record(first);
    ASSERT_FALSE(first.sound.empty());
    EXPECT_EQ(first.frame, 500u);

    // A capture each frame, and the size holds.
    PkcFrameStart later{};
    ASSERT_EQ(api->get_snapshot(core, PKC_SNAP_FRAME_START, 0, &later, sizeof(later), &needed),
              PKC_OK);
    EXPECT_EQ(later.seq, start.seq + 50);
    size_t now = 0;
    ASSERT_EQ(api->state_size(core, &now), PKC_OK);
    EXPECT_EQ(now, size);

    // The capture is line 0 of the field after frame 450; the load runs on to the stop the
    // capture was followed by (F31), so the machine is after frame 450, as PuAE's state is, and
    // the next run draws frame 451 whole. Nothing of those few lines is left to read.
    ASSERT_EQ(api->state_load(core, saved.data(), saved.size()), PKC_OK) << api->last_error();
    std::vector<int16_t> leftover;
    DrainAudio(api, core, &leftover);
    EXPECT_TRUE(leftover.empty());
    record(again);
    EXPECT_EQ(again.frame, 500u);
    EXPECT_EQ(again.sound.size(), first.sound.size());
    EXPECT_TRUE(again.chip == first.chip);
    // F24 (the finishing run's part B4): the same pictures and sound. WinUAE's restore lands the
    // beam two colour clocks behind the CPU, so the beam-racing loop drew another pattern (27 of
    // the 50 frames alike), and resets Paula's sampler phase, so about one frame in four sounded
    // different; the layer moves the beam on and carries the phase in the state.
    EXPECT_EQ(again.pictures, first.pictures);
    EXPECT_TRUE(again.sound == first.sound);

    // Disarmed: the capture held goes.
    ASSERT_EQ(api->knob_set(core, PKC_KNOB_STATE_CAPTURE, 0, 0), PKC_OK);
    EXPECT_EQ(api->get_snapshot(core, PKC_SNAP_FRAME_START_STATE, 0, nullptr, 0, &needed),
              PKC_E_NOT_FOUND);
}

// F76: a bare WinUAE stream, what a .uss holds, loads. The fork's state is its header and
// WinUAE's stream ("ASF " to the END chunk), then Paula's block and padding, which a restore
// stops before; given from "ASF " on, as a .uss with WinUAE's CONF and LOG chunks after END is,
// it restores to the same RAM, and the frame count goes on from the machine's.
TEST_F(NativeCore, ABareWinuaeStreamLoads)
{
    ASSERT_EQ(api->configure(core, A500Text().c_str()), PKC_OK) << api->last_error();
    RunFrames(300); // Kickstart 1.3's insert-disk screen
    DrainAudio(api, core);
    size_t size = 0;
    ASSERT_EQ(api->state_size(core, &size), PKC_OK) << api->last_error();
    std::vector<uint8_t> saved(size);
    ASSERT_EQ(api->state_save(core, saved.data(), saved.size()), PKC_OK) << api->last_error();
    const uint8_t asf[4] = {'A', 'S', 'F', ' '};
    const auto at = std::search(saved.begin(), saved.end(), std::begin(asf), std::end(asf));
    ASSERT_NE(at, saved.end());
    ASSERT_NE(at, saved.begin()); // the fork's own header is first
    const std::vector<uint8_t> uss(at, saved.end());
    std::vector<uint8_t> chipBefore(512 * 1024);
    ASSERT_EQ(api->read_memory(core, PKC_SPACE_CPU, 0, chipBefore.data(), chipBefore.size(),
                               PKC_MEM_PEEK),
              PKC_OK);

    RunFrames(100); // the machine moves on: its RAM is not the save's
    const uint64_t framesBefore = RunFrames(1).frame;
    ASSERT_EQ(api->state_load(core, uss.data(), uss.size()), PKC_OK) << api->last_error();
    std::vector<uint8_t> chipAfter(512 * 1024);
    ASSERT_EQ(
        api->read_memory(core, PKC_SPACE_CPU, 0, chipAfter.data(), chipAfter.size(), PKC_MEM_PEEK),
        PKC_OK);
    EXPECT_TRUE(chipAfter == chipBefore);
    // No frame count in a bare stream: the machine's goes on, never back to 0.
    EXPECT_GT(RunFrames(1).frame, framesBefore);
    // Something that is neither is still refused.
    const std::vector<uint8_t> junk(64, 0x55);
    EXPECT_EQ(api->state_load(core, junk.data(), junk.size()), PKC_E_ARGUMENT);
}

// The drive sounds come from the library (2.0.8): upstream's loader, which reads WinUAE's A500
// samples from od-win32/resources by path and logs "Unix driveclick: ..." either way, never runs,
// and they reach the sound. Kickstart 1.3 with DF0 empty steps the drive to look for a disk while
// Paula is silent, so every sample that isn't 0 is the drive's.
TEST_F(NativeCore, TheDriveSoundsAreBuiltIn)
{
    const std::string text = A500Text() + "floppy0sound=1\nfloppy0soundvolume_disk=0\n"
                                          "floppy0soundvolume_empty=0\n";
    ASSERT_EQ(api->configure(core, text.c_str()), PKC_OK) << api->last_error();
    std::vector<int16_t> sound;
    for (int i = 0; i < 6; i++) {
        RunFrames(50);
        DrainAudio(api, core, &sound);
    }
    const std::string log = CoreLog();
    EXPECT_EQ(log.find("Unix driveclick"), std::string::npos) << log;
    EXPECT_EQ(log.find("didn't decode"), std::string::npos) << log;
    ASSERT_FALSE(sound.empty());
    EXPECT_TRUE(std::any_of(sound.begin(), sound.end(), [](int16_t s) { return s != 0; }));
}

// F75: Preferences' Video Standard reaches the machine. NTSC runs at NTSC's field rate and
// sound a frame (44100 / 59.83), PAL at PAL's.
TEST_F(NativeCore, TheVideoStandardOptionBuildsAnNtscMachine)
{
    pkc::NativeMachine machine;
    machine.modelId = "A500";
    machine.kickstartPath = (romDir / "kick34005.A500").string();
    machine.videoStandard = "NTSC";
    ASSERT_EQ(api->configure(core, pkc::NativeMachineLines(machine).c_str()), PKC_OK)
        << api->last_error();
    RunFrames(100);
    PkcAvInfo av{};
    av.size = sizeof(av);
    ASSERT_EQ(api->get_av_info(core, &av), PKC_OK) << api->last_error();
    EXPECT_GT(av.fps, 59.0);
    EXPECT_LT(av.fps, 61.0);
    std::vector<int16_t> sound;
    DrainAudio(api, core);
    RunFrames(60);
    DrainAudio(api, core, &sound);
    EXPECT_NEAR(double(sound.size()) / 2 / 60, 44100.0 / 59.83, 4.0);
}

// F75: the drive volume reaches a running machine through apply_config (WinUAE's
// driveclick_check_prefs at the frame end): silent at configure, heard once it is turned up.
TEST_F(NativeCore, TheDriveVolumeChangesOnARunningMachine)
{
    pkc::NativeMachine machine;
    machine.modelId = "A500";
    machine.kickstartPath = (romDir / "kick34005.A500").string();
    machine.live.floppySoundAttenuation = 100; // silent
    ASSERT_EQ(api->configure(core, pkc::NativeMachineLines(machine).c_str()), PKC_OK)
        << api->last_error();
    const auto loud = [](const std::vector<int16_t>& s) {
        return std::any_of(s.begin(), s.end(), [](int16_t v) { return v != 0; });
    };
    std::vector<int16_t> silent;
    for (int i = 0; i < 6; i++) {
        RunFrames(50);
        DrainAudio(api, core, &silent);
    }
    ASSERT_FALSE(silent.empty());
    EXPECT_FALSE(loud(silent)) << "the drive is silent at 100";
    machine.live.floppySoundAttenuation = 0;
    ASSERT_EQ(api->apply_config(core, pkc::NativeLiveLines(machine).c_str(), nullptr), PKC_OK)
        << api->last_error();
    std::vector<int16_t> heard;
    for (int i = 0; i < 6; i++) {
        RunFrames(50);
        DrainAudio(api, core, &heard);
    }
    EXPECT_TRUE(loud(heard)) << "Kickstart 1.3 steps the empty drive";
}

// F75 and 2.0.8: a sound card is an expansion board on the machine (WinUAE's autoconfig log).
TEST_F(NativeCore, ASoundCardIsFitted)
{
    PkcCaps caps{};
    caps.size = sizeof(caps);
    ASSERT_EQ(api->get_caps(core, &caps), PKC_OK);
    ASSERT_NE(caps.features & PKC_FEATURE_SOUND_BOARD, 0u);
    pkc::NativeMachine machine;
    machine.modelId = "A500";
    machine.kickstartPath = (romDir / "kick34005.A500").string();
    machine.soundBoard = "toccata";
    ASSERT_EQ(api->configure(core, pkc::NativeMachineLines(machine).c_str()), PKC_OK)
        << api->last_error();
    RunFrames(100);
    const std::string log = CoreLog();
    EXPECT_TRUE(std::regex_search(log, std::regex(R"(Card \d+: 'Toccata')"))) << log;
    EXPECT_NE(log.find("Z2 0x00e90000"), std::string::npos) << log; // its Zorro II slot
}

// Phase 4, E1: PuAE halves its sound rate for good after one VPOSW write (custom.c's "someone
// poked VPOSW" branch latches 15625 / the lines of the frame the write cut short: about 485
// samples a frame for 882). The fork has no such branch; its clock is the colour clock, set
// again only when the frame's shape has changed for several frames. The audio validation disk
// that showed it plays a steady tone, writes $8000 to VPOSW on line 303 once (vpos back to 47:
// one frame 256 lines long), and runs on. The sound a frame stays 44100 / the frame's rate, and
// the long frame shows as one 100-frame window above the rest.
TEST_F(NativeCore, AVposwWriteLeavesTheSoundRateAlone)
{
    fs::path adf;
    for (auto dir = fs::current_path(); !dir.empty(); dir = dir.parent_path()) {
        if (fs::exists(dir / "tests/audio_validation/fixtures/vposw_303.adf")) {
            adf = dir / "tests/audio_validation/fixtures/vposw_303.adf";
            break;
        }
        if (dir == dir.parent_path())
            break;
    }
    if (adf.empty())
        GTEST_SKIP() << "no tests/audio_validation/fixtures/vposw_303.adf";
    ASSERT_EQ(api->configure(core, A500Text(adf.string()).c_str()), PKC_OK) << api->last_error();
    std::vector<double> got, expected; // stereo frames of sound, a 100-frame window each
    double windowGot = 0, windowExpected = 0;
    for (int i = 1; i <= 1500; ++i) {
        RunFrames(1);
        std::vector<int16_t> sound;
        DrainAudio(api, core, &sound);
        PkcFrame frame{};
        frame.size = sizeof(frame);
        ASSERT_EQ(api->get_frame(core, &frame), PKC_OK);
        ASSERT_GT(frame.refresh_hz, 40.0f);
        windowGot += double(sound.size() / 2);
        windowExpected += 44100.0 / frame.refresh_hz;
        if (i % 100 == 0) {
            got.push_back(windowGot / 100);
            expected.push_back(windowExpected / 100);
            windowGot = windowExpected = 0;
        }
    }
    std::string windows;
    for (size_t w = 0; w < got.size(); ++w)
        windows += std::to_string(int(got[w] * 10 + 0.5) / 10.0).substr(0, 5) + " ";
    std::printf("E1 sound a frame, 100-frame windows: %s\n", windows.c_str());
    // The last 500 frames, long after the write (the disk boots by about frame 400 and writes
    // 150 frames later): the colour clock's rate, not half of it.
    double last = 0, lastExpected = 0;
    for (size_t w = got.size() - 5; w < got.size(); ++w) {
        last += got[w] / 5;
        lastExpected += expected[w] / 5;
    }
    EXPECT_NEAR(last, lastExpected, 2.0);
    EXPECT_GT(last, 870.0);
    // The write happened: one window carries the long frame's extra lines.
    const double top = *std::max_element(got.begin() + 3, got.end());
    EXPECT_GT(top - last, 3.0) << "no window shows the long frame: did the disk write VPOSW?";
}

// Phase 4, E2: PuAE mixes rate / 50 samples a PAL frame (882), though a 313-line frame lasts
// 1/49.92 s; the host's stems keep to it. The fork mixes on the colour clock: 44100 / the
// frame's rate, 883.4 on PAL, so the stems take that on the native core
// (BatchMedia.TheStemsFrameIsTheCoresMixFrame). The beam-racing tone disk, 1000 frames after
// it has booted: the sound is the frames' rate to within 0.05%, and not 882 a frame.
TEST_F(NativeCore, ASoundFrameIsItsColourClocks)
{
    const fs::path disk = RasterAndSoundDisk(saveDir);
    ASSERT_EQ(api->configure(core, A500Text(disk.string()).c_str()), PKC_OK) << api->last_error();
    RunFrames(450);
    DrainAudio(api, core);
    double got = 0, expected = 0;
    for (int i = 0; i < 1000; ++i) {
        RunFrames(1);
        std::vector<int16_t> sound;
        DrainAudio(api, core, &sound);
        PkcFrame frame{};
        frame.size = sizeof(frame);
        ASSERT_EQ(api->get_frame(core, &frame), PKC_OK);
        got += double(sound.size() / 2);
        expected += 44100.0 / frame.refresh_hz;
    }
    std::printf(
        "E2 1000 frames: %.0f stereo samples, the frames' rate says %.0f (PuAE's 882,000)\n", got,
        expected);
    EXPECT_NEAR(got, expected, expected * 0.0005);
    EXPECT_GT(got, 882000.0 + 900.0);
}

// F24 on the 68020 (part D2): the finishing run's part B4 measured on the A1200's m68k_run_2ce.
// The beam-racing, sound-making boot block of the test above, a frame-start capture at frame
// 450 loaded back, and the 50 frames after it compared one by one with the live run's: the
// pictures, the sound and the RAM. Since phase 5's B1 (F51) the sound and the RAM are the live
// run's and so is every picture from the fourth on; the first three are not (core-api.md F62:
// the replay doesn't know how much of the last bus cycle the 68020's internal cycles overlapped,
// so the loop's quarter-colour-clock phase is a quarter out until it falls back into step).
TEST_F(NativeCore, AnA1200FrameStartStateDrawsAndSoundsAsTheLiveRun)
{
    if (!fs::is_regular_file(romDir / "kick40068.A1200"))
        GTEST_SKIP() << "no kick40068.A1200 in emulation/";
    BeamRaceReload r;
    MeasureBeamRaceReload("A1200", "kick40068.A1200", r);
    EXPECT_EQ(r.settled, 47) << "a picture from the fourth on isn't the live run's";
    EXPECT_EQ(r.sound, 50);
    EXPECT_TRUE(r.ramSame);
    EXPECT_EQ(r.loadsAlike, 50);
}

// F24 on the 68030 and 68040 (phase 5's B2), the same measurement on the A4030 (m68k_run_2ce on a
// 68030) and the A4040 (m68k_run_3ce), as the host's rows make them. Two loads of one state, after
// runs of different lengths, are one machine: on the A4030 since `regs.ce020extracycles` (a stall
// every 16 instructions on any CPU but the 68020) is in the state; before, 27 of 50 pictures. The
// RAM and the sound are the live run's (the A4030 49 of 50 frames of sound), the pictures aren't:
// WinUAE has no CPU tracer there, so the capture's instruction in flight isn't replayed, and no
// fixed shift of the beam or the CPU (up to 16 colour clocks) brings one back (core-api.md F63).
TEST_F(NativeCore, AnA4030FrameStartStateLoadsToOneMachine)
{
    if (!fs::is_regular_file(romDir / "kick40068.A4000"))
        GTEST_SKIP() << "no kick40068.A4000 in emulation/";
    BeamRaceReload r;
    MeasureBeamRaceReload("A4030", "kick40068.A4000", r);
    EXPECT_GE(r.sound, 49);
    EXPECT_TRUE(r.ramSame);
    EXPECT_EQ(r.loadsAlike, 50);
}

TEST_F(NativeCore, AnA4040FrameStartStateLoadsToOneMachine)
{
    if (!fs::is_regular_file(romDir / "kick40068.A4000"))
        GTEST_SKIP() << "no kick40068.A4000 in emulation/";
    BeamRaceReload r;
    MeasureBeamRaceReload("A4040", "kick40068.A4000", r);
    EXPECT_EQ(r.sound, 50);
    EXPECT_TRUE(r.ramSame);
    EXPECT_EQ(r.loadsAlike, 50);
}

void NativeCore::MeasureBeamRaceReload(const char* model, const char* rom, BeamRaceReload& out)
{
    pkc::NativeMachine machine;
    machine.modelId = model;
    machine.kickstartPath = (romDir / rom).string();
    machine.chipMemory = "2";
    machine.slowMemory = "0";
    machine.fastMemory = "0";
    machine.df0 = RasterAndSoundDisk(saveDir).string();
    ASSERT_EQ(api->configure(core, pkc::NativeMachineLines(machine).c_str()), PKC_OK)
        << api->last_error();
    ASSERT_EQ(api->knob_set(core, PKC_KNOB_STATE_CAPTURE, 0, 1), PKC_OK) << api->last_error();
    RunFrames(450);
    DrainAudio(api, core);
    size_t needed = 0;
    ASSERT_EQ(api->get_snapshot(core, PKC_SNAP_FRAME_START_STATE, 0, nullptr, 0, &needed),
              PKC_E_BUFFER);
    std::vector<uint8_t> saved(needed);
    ASSERT_EQ(
        api->get_snapshot(core, PKC_SNAP_FRAME_START_STATE, 0, saved.data(), saved.size(), &needed),
        PKC_OK)
        << api->last_error();
    struct Run
    {
        std::vector<uint64_t> pictures;
        std::vector<std::vector<int16_t>> sound;
        std::vector<uint8_t> chip;
    };
    auto record = [&](Run& out) {
        for (int i = 0; i < 50; i++) {
            RunFrames(1);
            out.pictures.push_back(FrameHash(api, core));
            out.sound.emplace_back();
            DrainAudio(api, core, &out.sound.back());
        }
        out.chip.resize(2 * 1024 * 1024);
        ASSERT_EQ(api->read_memory(core, PKC_SPACE_CPU, 0, out.chip.data(), out.chip.size(),
                                   PKC_MEM_PEEK),
                  PKC_OK);
    };
    Run live, again, again2;
    record(live);
    ASSERT_EQ(api->state_load(core, saved.data(), saved.size()), PKC_OK) << api->last_error();
    DrainAudio(api, core);
    record(again);
    // A second load, after a run of another length: the same machine as the first (F50).
    RunFrames(7);
    ASSERT_EQ(api->state_load(core, saved.data(), saved.size()), PKC_OK) << api->last_error();
    DrainAudio(api, core);
    record(again2);
    for (size_t i = 0; i < 50; ++i) {
        out.pictures += live.pictures[i] == again.pictures[i] ? 1 : 0;
        out.settled += i >= 3 && live.pictures[i] == again.pictures[i] ? 1 : 0;
        out.sound += live.sound[i] == again.sound[i] ? 1 : 0;
    }
    out.ramSame = live.chip == again.chip;
    for (size_t i = 0; i < 50; ++i)
        out.loadsAlike += again.pictures[i] == again2.pictures[i] ? 1 : 0;
    out.loadsAlike = again.chip == again2.chip ? out.loadsAlike : -1;
    std::printf("D2 %s: %d of 50 pictures (%d of 47 from the fourth) and %d of 50 frames of "
                "sound as the live run; RAM %s; a second load %d of 50 pictures as the first\n",
                model, out.pictures, out.settled, out.sound, out.ramSame ? "the same" : "differs",
                out.loadsAlike);
}

namespace {

// A boot block whose main loop waits in STOP for its own vertical-blank handler: supervisor mode
// through TRAP #0, every interrupt off but VERTB, a handler at $6C that counts at $60000, and a
// loop that counts at $60004 and copies VHPOSR to COLOR00 after each STOP.
fs::path StopLoopDisk(const fs::path& dir)
{
    const uint8_t code[] = {
        0x41, 0xFA, 0x00, 0x08,                                     // lea super(pc),a0
        0x21, 0xC8, 0x00, 0x80,                                     // move.l a0,$80.w
        0x4E, 0x40,                                                 // trap #0
        0x33, 0xFC, 0x7F, 0xFF, 0x00, 0xDF, 0xF0, 0x9A,             // super: INTENA all off
        0x33, 0xFC, 0x7F, 0xFF, 0x00, 0xDF, 0xF0, 0x9C,             // INTREQ all clear
        0x41, 0xFA, 0x00, 0x24,                                     // lea handler(pc),a0
        0x21, 0xC8, 0x00, 0x6C,                                     // move.l a0,$6c.w
        0x33, 0xFC, 0xC0, 0x20, 0x00, 0xDF, 0xF0, 0x9A,             // INTENA: master + VERTB
        0x4E, 0x72, 0x20, 0x00,                                     // loop: stop #$2000
        0x52, 0xB9, 0x00, 0x06, 0x00, 0x04,                         // addq.l #1,$60004
        0x33, 0xF9, 0x00, 0xDF, 0xF0, 0x06, 0x00, 0xDF, 0xF1, 0x80, // move.w VHPOSR,COLOR00
        0x60, 0xEA,                                                 // bra.s loop
        0x52, 0xB9, 0x00, 0x06, 0x00, 0x00,                         // handler: addq.l #1,$60000
        0x33, 0xFC, 0x00, 0x20, 0x00, 0xDF, 0xF0, 0x9C,             // INTREQ: VERTB
        0x33, 0xFC, 0x00, 0x20, 0x00, 0xDF, 0xF0, 0x9C,             // (twice, as the OS does)
        0x4E, 0x73,                                                 // rte
    };
    return BootBlockDisk(dir / "stoploop.adf", code, sizeof(code));
}

uint32_t Long(const std::vector<uint8_t>& chip, size_t at)
{
    return (uint32_t(chip[at]) << 24) | (uint32_t(chip[at + 1]) << 16) |
           (uint32_t(chip[at + 2]) << 8) | chip[at + 3];
}

} // namespace

// Phase 3 part C1, F42: WinUAE 6.1's save_cpu_trace() writes the trace's stopped word as bit 0
// "in STOP as the traced instruction began" | bit 1 "in STOP now", and restore_cpu_trace() read it
// back whole, so a CPU saved waiting in STOP came back with 3; m68k_resumestopped() moves the PC
// past a STOP only for 1, so the interrupt that ended the wait stacked the STOP's own address and
// its RTE ran the STOP again: the main loop's work came an interrupt late after every load. A
// frame-start state taken while the loop waits, loaded, runs on as the live run did.
TEST_F(NativeCore, AStateSavedInStopRunsOnAsTheLiveRun)
{
    const fs::path disk = StopLoopDisk(saveDir);
    ASSERT_EQ(api->configure(core, A500Text(disk.string()).c_str()), PKC_OK) << api->last_error();
    ASSERT_EQ(api->knob_set(core, PKC_KNOB_STATE_CAPTURE, 0, 1), PKC_OK) << api->last_error();
    RunFrames(450); // the boot block has been waiting in STOP a while
    size_t needed = 0;
    ASSERT_EQ(api->get_snapshot(core, PKC_SNAP_FRAME_START_STATE, 0, nullptr, 0, &needed),
              PKC_E_BUFFER);
    std::vector<uint8_t> saved(needed);
    ASSERT_EQ(
        api->get_snapshot(core, PKC_SNAP_FRAME_START_STATE, 0, saved.data(), saved.size(), &needed),
        PKC_OK)
        << api->last_error();

    auto record = [&](After& out) {
        for (int i = 0; i < 50; i++) {
            out.frame = RunFrames(1).frame;
            out.pictures = Fnv(&out.pictures, sizeof(out.pictures), FrameHash(api, core));
            DrainAudio(api, core);
        }
        out.chip.resize(512 * 1024);
        ASSERT_EQ(api->read_memory(core, PKC_SPACE_CPU, 0, out.chip.data(), out.chip.size(),
                                   PKC_MEM_PEEK),
                  PKC_OK)
            << api->last_error();
    };
    After live, loaded;
    record(live);
    const uint32_t handler = Long(live.chip, 0x60000), loop = Long(live.chip, 0x60004);
    EXPECT_GT(handler, 200u) << "the handler runs every frame";
    EXPECT_GT(loop, 200u) << "the loop runs after every interrupt";

    ASSERT_EQ(api->state_load(core, saved.data(), saved.size()), PKC_OK) << api->last_error();
    record(loaded);
    EXPECT_EQ(loaded.frame, live.frame);
    EXPECT_EQ(Long(loaded.chip, 0x60000), handler);
    EXPECT_EQ(Long(loaded.chip, 0x60004), loop) << "the loop ran an interrupt late after the load";
    EXPECT_TRUE(loaded.chip == live.chip);
    EXPECT_EQ(loaded.pictures, live.pictures);
}

// state_save at a stop: the same fixed size over saves, after a load and after a reset; a load
// of it comes back to the save's frame count. (Exact only at a frame start: the restore lands on
// line 0, and the stop is on line 4. PuAE's is the same, and the host prefers the capture.)
TEST_F(NativeCore, AStateSavedAtAStopHasAFixedSize)
{
    const fs::path disk = RasterAndSoundDisk(saveDir);
    ASSERT_EQ(api->configure(core, A500Text(disk.string()).c_str()), PKC_OK) << api->last_error();
    RunFrames(300);
    size_t size = 0;
    ASSERT_EQ(api->state_size(core, &size), PKC_OK) << api->last_error();
    std::vector<uint8_t> saved(size);
    ASSERT_EQ(api->state_save(core, saved.data(), saved.size()), PKC_OK) << api->last_error();
    std::vector<uint8_t> small(size - 1);
    EXPECT_EQ(api->state_save(core, small.data(), small.size()), PKC_E_ARGUMENT);
    for (int i = 0; i < 10; i++) {
        RunFrames(3);
        size_t now = 0;
        ASSERT_EQ(api->state_size(core, &now), PKC_OK);
        EXPECT_EQ(now, size);
        std::vector<uint8_t> more(now);
        ASSERT_EQ(api->state_save(core, more.data(), more.size()), PKC_OK) << api->last_error();
    }
    ASSERT_EQ(api->state_load(core, saved.data(), saved.size()), PKC_OK) << api->last_error();
    EXPECT_EQ(RunFrames(10).frame, 310u);
    ASSERT_EQ(api->reset(core, PKC_RESET_HARD), PKC_OK);
    RunFrames(5);
    size_t afterReset = 0;
    ASSERT_EQ(api->state_size(core, &afterReset), PKC_OK);
    EXPECT_EQ(afterReset, size);

    // Not a state of this core: refused, and the machine runs on.
    std::vector<uint8_t> junk(size, 0xAB);
    EXPECT_EQ(api->state_load(core, junk.data(), junk.size()), PKC_E_ARGUMENT);
    EXPECT_EQ(RunFrames(1).reason, uint32_t(PKC_STOP_UNTIL));
}

namespace {

// A floppy whose boot block copies POTGOR to $106, over and over (the OS still running).
fs::path PotEchoDisk(const fs::path& dir)
{
    const uint8_t code[] = {
        0x33, 0xF9, 0x00, 0xDF, 0xF0, 0x16, 0x00, 0x00, 0x01, 0x06, // move.w $dff016,$106
        0x60, 0xF4,                                                 // bra.s the move
    };
    return BootBlockDisk(dir / "potecho.adf", code, sizeof(code));
}

} // namespace

// Phase 1 part G: peekaboo.port.<n>.device through apply_config. Only a CD32 pad is sent the
// CD32 buttons, so the mouse port keeps its middle button (a CD32 pad floats that line), and the
// host can say what is in each port before there is a machine.
TEST_F(NativeCore, ApplyConfigSaysWhatIsInEachPort)
{
    auto apply = [&](const char* text) { return api->apply_config(core, text, nullptr); };
    EXPECT_EQ(apply("peekaboo.port.1.device=cd32\n"), PKC_OK) << api->last_error();
    EXPECT_EQ(apply("peekaboo.port.1.device=analog\n"), PKC_OK) << api->last_error();
    EXPECT_EQ(apply("peekaboo.port.0.device=lightpen\n"), PKC_E_CONFIG); // port 1's (part E)
    EXPECT_NE(std::string(api->last_error()).find("peekaboo.port.0.device=lightpen"),
              std::string::npos)
        << api->last_error();
    EXPECT_EQ(apply("peekaboo.port.2.device=joystick\n"), PKC_E_CONFIG);
    EXPECT_EQ(apply("peekaboo.port.0.device=wheel\n"), PKC_E_CONFIG);
#ifdef _WIN32
    // PKC_CAP_MIDI (the finishing run's part E2): PuAE's ranges, out -2.., in -1..
    EXPECT_EQ(apply("peekaboo.midi.out=-2\npeekaboo.midi.in=-1\n"), PKC_OK) << api->last_error();
    EXPECT_EQ(apply("peekaboo.midi.out=-3\n"), PKC_E_CONFIG);
    EXPECT_EQ(apply("peekaboo.midi.in=-2\n"), PKC_E_CONFIG);
    EXPECT_EQ(apply("peekaboo.midi.out=one\n"), PKC_E_CONFIG);
#else
    EXPECT_EQ(apply("peekaboo.midi.out=0\n"), PKC_E_CONFIG); // MIDI is winmm's, Windows only
#endif
    EXPECT_EQ(apply("peekaboo.serial.port=\n"), PKC_OK); // the host's port (part E, Q8 #5)
    EXPECT_EQ(apply("cpu_speed=max\n"), PKC_E_STATE);    // a machine's line, and no machine
    EXPECT_EQ(apply("; a comment\n\npeekaboo.port.1.device=joystick\n"), PKC_OK);

    const fs::path disk = PotEchoDisk(saveDir);
    ASSERT_EQ(api->configure(core, A500Text(disk.generic_string()).c_str()), PKC_OK)
        << api->last_error();
    auto peek = [&](uint32_t addr) {
        uint8_t b[2] = {};
        EXPECT_EQ(api->read_memory(core, PKC_SPACE_CPU, addr, b, 2, 0), PKC_OK);
        return uint16_t((b[0] << 8) | b[1]);
    };
    const uint8_t marker[2] = {0xAB, 0xCD};
    PushPorts(api, core, 0, 0, 1, 0); // the mouse is in port 0
    RunFrames(40);
    ASSERT_EQ(api->write_memory(core, PKC_SPACE_CPU, 0x106, marker, 2, 0), PKC_OK);
    RunFrames(400);
    ASSERT_NE(peek(0x106), 0xABCD) << "the boot block never ran";

    // POTGOR's DATLX (bit 8) is port 0's pin 5: the middle mouse button, low when pressed.
    const uint16_t released = peek(0x106);
    PushPorts(api, core, 0, PKC_MOUSE_MIDDLE);
    RunFrames(3);
    const uint16_t pressed = peek(0x106);
    EXPECT_NE(released & 0x0100, 0u) << std::hex << released;
    EXPECT_EQ(pressed & 0x0100, 0u)
        << "the middle button doesn't reach POTGOR: " << std::hex << released << " -> " << pressed;

    // A CD32 pad in port 0 floats the line: the button no longer reads.
    PushPorts(api, core, 0, 0);
    ASSERT_EQ(apply("peekaboo.port.0.device=cd32\n"), PKC_OK) << api->last_error();
    RunFrames(3);
    PushPorts(api, core, 0, PKC_MOUSE_MIDDLE);
    RunFrames(3);
    EXPECT_NE(peek(0x106) & 0x0100, 0u) << std::hex << peek(0x106);

    // And back.
    PushPorts(api, core, 0, 0);
    ASSERT_EQ(apply("peekaboo.port.0.device=none\n"), PKC_OK) << api->last_error();
    RunFrames(3);
    PushPorts(api, core, 0, PKC_MOUSE_MIDDLE);
    RunFrames(3);
    EXPECT_EQ(peek(0x106) & 0x0100, 0u) << std::hex << peek(0x106);
}

// apply_config on a stopped machine: a drive fitted and taken out (PKC_CAP_DRIVE_TYPES), a
// memory line that needs a reset said so, a key WinUAE doesn't take logged and not refused,
// and a refused line changes nothing.
TEST_F(NativeCore, ApplyConfigChangesAStoppedMachine)
{
    ASSERT_EQ(api->configure(core, A500Text().c_str()), PKC_OK) << api->last_error();
    PkcCaps caps{};
    caps.size = sizeof(caps);
    ASSERT_EQ(api->get_caps(core, &caps), PKC_OK);
    EXPECT_NE(caps.flags & PKC_CAP_DRIVE_TYPES, 0u);
    RunFrames(5);
    auto drive = [&](uint32_t n) {
        PkcDriveState state{};
        state.size = sizeof(state);
        size_t needed = 0;
        EXPECT_EQ(api->get_snapshot(core, PKC_SNAP_DRIVE, n, &state, sizeof(state), &needed),
                  PKC_OK)
            << api->last_error();
        return state;
    };
    ASSERT_EQ(drive(1).present, 0u);
    PkcApplyResult result{};
    result.size = sizeof(result);
    ASSERT_EQ(api->apply_config(core, "peekaboo.drive.1.type=1\n", &result), PKC_OK)
        << api->last_error();
    EXPECT_EQ(result.flags, 0u);
    RunFrames(1);
    EXPECT_EQ(drive(1).present, 1u);
    EXPECT_EQ(drive(1).type, 1u);

    // A refused line takes the others with it.
    EXPECT_EQ(api->apply_config(core, "peekaboo.drive.1.type=-1\npeekaboo.bogus=1\n", &result),
              PKC_E_CONFIG);
    RunFrames(1);
    EXPECT_EQ(drive(1).present, 1u);
    ASSERT_EQ(api->apply_config(core, "peekaboo.drive.1.enabled=0\n", &result), PKC_OK)
        << api->last_error();
    RunFrames(1);
    EXPECT_EQ(drive(1).present, 0u);

    ASSERT_EQ(api->apply_config(core, "not_a_winuae_key=1\n", &result), PKC_OK)
        << api->last_error();
    EXPECT_EQ(result.flags, 0u);
    ASSERT_EQ(api->apply_config(core, "chipmem_size=4\n", &result), PKC_OK) << api->last_error();
    EXPECT_NE(result.flags & PKC_APPLY_NEEDS_RESET, 0u);
    EXPECT_EQ(RunFrames(2).reason, uint32_t(PKC_STOP_UNTIL));
}

// Phase 1 part I: the host paces the machine by the rate it reads before the first frame, and
// the core makes its sound at the machine's own rate (883 frames a PAL field at 44.1 kHz). Before
// WinUAE has worked it out the core says a long PAL field, 1/49.92 s: what Kickstart runs on once
// it has set LOF (WinUAE's rate follows the bit; the first frames after a reset are short ones,
// 1/50.08 s).
TEST_F(NativeCore, TheFieldRateIsTheMachinesBeforeTheFirstFrame)
{
    ASSERT_EQ(api->configure(core, A500Text().c_str()), PKC_OK) << api->last_error();
    PkcAvInfo before{};
    before.size = sizeof(before);
    ASSERT_EQ(api->get_av_info(core, &before), PKC_OK) << api->last_error();
    EXPECT_NEAR(before.fps, 3546895.0 / (313.0 * 227.0), 1e-3);
    RunFrames(300);
    PkcAvInfo after{};
    after.size = sizeof(after);
    ASSERT_EQ(api->get_av_info(core, &after), PKC_OK) << api->last_error();
    EXPECT_NEAR(after.fps, before.fps, 1e-3);
}

TEST_F(NativeCore, AnNtscMachineSaysSoBeforeItStarts)
{
    ASSERT_EQ(api->configure(core, (A500Text() + "ntsc=true\n").c_str()), PKC_OK)
        << api->last_error();
    PkcAvInfo info{};
    info.size = sizeof(info);
    ASSERT_EQ(api->get_av_info(core, &info), PKC_OK) << api->last_error();
    EXPECT_NEAR(info.fps, 3579545.0 / (263.0 * 227.5), 1e-3);
}

namespace {

// A boot block that turns the interrupts off, selects DF0 with its motor off, and watches CIA-A's
// /CHNG (PRA bit 2, low while the drive has seen a disk change and no step since): the line's
// state to $100, the number of times it fell to $102. Nothing steps the head, so a change stays.
fs::path ChangeWatchDisk(const fs::path& path)
{
    const uint8_t code[] = {
        0x33, 0xFC, 0x7F, 0xFF, 0x00, 0xDF, 0xF0, 0x9A, // move.w #$7fff,$dff09a
        0x13, 0xFC, 0x00, 0xFF, 0x00, 0xBF, 0xD1, 0x00, // move.b #$ff,$bfd100
        0x13, 0xFC, 0x00, 0xF7, 0x00, 0xBF, 0xD1, 0x00, // move.b #$f7,$bfd100 (SEL0)
        0x72, 0x00,                                     // moveq #0,d1
        0x74, 0x04,                                     // moveq #4,d2
        0x10, 0x39, 0x00, 0xBF, 0xE0, 0x01,             // loop: move.b $bfe001,d0
        0x02, 0x00, 0x00, 0x04,                         // andi.b #4,d0
        0x13, 0xC0, 0x00, 0x00, 0x01, 0x00,             // move.b d0,$100
        0xB4, 0x00,                                     // cmp.b d0,d2
        0x67, 0x0A,                                     // beq.s same
        0x14, 0x00,                                     // move.b d0,d2
        0x52, 0x41,                                     // addq.w #1,d1
        0x33, 0xC1, 0x00, 0x00, 0x01, 0x02,             // move.w d1,$102
        0x60, 0xE0,                                     // same: bra.s loop
    };
    return BootBlockDisk(path, code, sizeof(code));
}

} // namespace

// F27: the host writes every disk for a drive to one file, so a swap is the same path with other
// bytes. The same bytes again (the host mounting the document it booted) change nothing the guest
// sees; other bytes are a disk change.
TEST_F(NativeCore, AnotherDiskUnderTheSamePathIsADiskChange)
{
    const fs::path disk = ChangeWatchDisk(saveDir / "df0.adf");
    const std::string diskPath = disk.generic_string();
    ASSERT_EQ(api->configure(core, A500Text(diskPath).c_str()), PKC_OK) << api->last_error();
    RunFrames(400);
    uint8_t got[4] = {};
    ASSERT_EQ(api->read_memory(core, PKC_SPACE_CPU, 0x100, got, 4, 0), PKC_OK);
    ASSERT_EQ(got[0], 4) << "/CHNG is low after the boot (or the boot block never ran)";
    EXPECT_EQ((got[2] << 8) | got[3], 0);

    // The same bytes under the same path: no disk change.
    PkcMediaRequest request{};
    request.size = sizeof(request);
    request.path = diskPath.c_str();
    ASSERT_EQ(api->media_insert(core, PKC_MEDIA_DF0, &request), PKC_OK) << api->last_error();
    RunFrames(150);
    ASSERT_EQ(api->read_memory(core, PKC_SPACE_CPU, 0x100, got, 4, 0), PKC_OK);
    EXPECT_EQ(got[0], 4);
    EXPECT_EQ((got[2] << 8) | got[3], 0);

    // Another disk written over the file: the guest sees the change.
    std::vector<uint8_t> other = FileBytes(disk, 901120);
    ASSERT_EQ(other.size(), 901120u);
    other[880 * 512 + 100] ^= 0xFF;
    {
        std::ofstream out(disk, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(other.data()), std::streamsize(other.size()));
    }
    ASSERT_EQ(api->media_insert(core, PKC_MEDIA_DF0, &request), PKC_OK) << api->last_error();
    RunFrames(150); // WinUAE's eject-and-insert delay is about two seconds
    ASSERT_EQ(api->read_memory(core, PKC_SPACE_CPU, 0x100, got, 4, 0), PKC_OK);
    EXPECT_EQ(got[0], 0);
    EXPECT_GE((got[2] << 8) | got[3], 1);
    PkcMediaInfo info{};
    info.size = sizeof(info);
    ASSERT_EQ(api->media_get(core, PKC_MEDIA_DF0, &info), PKC_OK);
    EXPECT_EQ(info.present, 1u);
    EXPECT_EQ(std::string(info.path), diskPath);
}

// December review EMU-08: WriteDiskBytes rebuilds the disk from the core's tracks and puts it back
// in, a disk change WinUAE takes about two seconds over, and no track reads in that time. A second
// write before the change was in rebuilt the disk from tracks that read nothing: with the machine
// paused, two WDS in a row put in a disk of zeros with the second write's bytes in it. It is
// refused now, the disk keeps the first write and everything else, and a write once the change is
// in goes through.
TEST(NativeCoreHost, SecondDiskWriteBeforeTheChangeKeepsTheDisk)
{
    const std::string corePath = WinuaeCorePath();
    if (corePath.empty())
        GTEST_SKIP() << "PEEKABOO_TEST_WINUAE_CORE is not set";
    constexpr size_t kTrack = 11 * 512;
    // No zero sector anywhere, and no two sectors alike: a zeroed track can't pass for the disk.
    std::vector<uint8_t> adf(160 * kTrack);
    for (size_t i = 0; i < adf.size(); ++i)
        adf[i] = static_cast<uint8_t>(((i / 512) * 7 + i) | 0x01);
    const auto original = [&](int t) {
        return std::vector<uint8_t>(adf.begin() + t * kTrack, adf.begin() + (t + 1) * kTrack);
    };

    auto emulator = std::make_unique<adm::AmigaEmulator>();
    emulator->SetMuted(true);
    emulator->SetSystemDirectory(fs::absolute("emulation").string());
    ASSERT_TRUE(emulator->SelectModelPreset(adm::AmigaModel::A500));
    ASSERT_TRUE(emulator->LoadCore(corePath));
    ASSERT_TRUE(emulator->LoadADF(adf, "adf")) << emulator->GetStartError();
    // The disk is in once the drive reads again.
    const auto settled = [&]() {
        for (int i = 0; i < 300 && emulator->DiskTrackBytes(0) < 0; ++i)
            emulator->StepOneFrame(false);
        return emulator->DiskTrackBytes(0) == int(kTrack);
    };
    const auto track = [&](int t) {
        std::vector<uint8_t> buf(kTrack);
        EXPECT_EQ(emulator->ReadDiskTrack(0, t, buf.data(), int(buf.size())), int(kTrack));
        return buf;
    };
    for (int i = 0; i < 5; ++i)
        emulator->StepOneFrame(false);
    ASSERT_TRUE(settled());

    const std::vector<uint8_t> aa(512, 0xAA);
    const std::vector<uint8_t> bb(512, 0xBB);
    ASSERT_TRUE(emulator->WriteDiskBytes(0, 0, aa.data(), 512));
    EXPECT_LT(emulator->DiskTrackBytes(0), 0) << "the written disk goes in as a disk change";
    EXPECT_FALSE(emulator->WriteDiskBytes(0, 1024, bb.data(), 512))
        << "a write while the disk is going in has no disk to rebuild";
    ASSERT_TRUE(settled());
    std::vector<uint8_t> want = original(0);
    std::fill_n(want.begin(), 512, uint8_t{0xAA});
    EXPECT_TRUE(track(0) == want) << "the first write, and nothing of the second";
    EXPECT_TRUE(track(40) == original(40)) << "the rest of the disk";
    EXPECT_TRUE(track(159) == original(159));

    ASSERT_TRUE(emulator->WriteDiskBytes(0, 1024, bb.data(), 512))
        << "the change is in: the next write goes through";
    ASSERT_TRUE(settled());
    std::fill_n(want.begin() + 1024, 512, uint8_t{0xBB});
    EXPECT_TRUE(track(0) == want);
    EXPECT_TRUE(track(40) == original(40));
    emulator->UnloadCore();
}

// December review EMU-09: InsertDisk writes the disk to a temp file for the core to open. A TMP
// that names no folder threw filesystem_error out of the insert (out of a swap, or the UI's
// insert); it is a refusal now, and the drive keeps the disk it has.
TEST(NativeCoreHost, AnInsertWithNoTempFolderMountsNothing)
{
    const std::string corePath = WinuaeCorePath();
    if (corePath.empty())
        GTEST_SKIP() << "PEEKABOO_TEST_WINUAE_CORE is not set";
    constexpr size_t kTrack = 11 * 512;
    const std::vector<uint8_t> first(160 * kTrack, 0x11);
    const std::vector<uint8_t> second(160 * kTrack, 0x22);

    auto emulator = std::make_unique<adm::AmigaEmulator>();
    emulator->SetMuted(true);
    emulator->SetSystemDirectory(fs::absolute("emulation").string());
    ASSERT_TRUE(emulator->SelectModelPreset(adm::AmigaModel::A500));
    ASSERT_TRUE(emulator->LoadCore(corePath));
    ASSERT_TRUE(emulator->LoadADF(first, "adf")) << emulator->GetStartError();
    for (int i = 0; i < 5; ++i)
        emulator->StepOneFrame(false);
    ASSERT_EQ(emulator->DiskTrackBytes(0), int(kTrack));

#ifdef _WIN32
    const char* kTempVars[] = {"TMP", "TEMP"};
#else
    const char* kTempVars[] = {"TMPDIR"};
#endif
    const auto setVar = [](const char* name, const std::string& value) {
#ifdef _WIN32
        _putenv_s(name, value.c_str());
#else
        setenv(name, value.c_str(), 1);
#endif
    };
    std::vector<std::string> saved;
    for (const char* name : kTempVars) {
        const char* value = std::getenv(name);
        saved.emplace_back(value ? value : "");
    }
    const fs::path missing = fs::temp_directory_path() / "no-such-folder" / "deeper";
    ASSERT_FALSE(fs::exists(missing));
    for (const char* name : kTempVars)
        setVar(name, missing.string());
    bool inserted = true;
    EXPECT_NO_THROW(inserted = emulator->InsertDisk(0, second));
    for (size_t i = 0; i < saved.size(); ++i)
        setVar(kTempVars[i], saved[i]);
    EXPECT_FALSE(inserted);

    EXPECT_EQ(emulator->DiskTrackBytes(0), int(kTrack)) << "no disk change was started";
    std::vector<uint8_t> track(kTrack);
    ASSERT_EQ(emulator->ReadDiskTrack(0, 0, track.data(), int(track.size())), int(kTrack));
    EXPECT_EQ(track[0], 0x11);
    emulator->UnloadCore();
}

// F26: a document loaded over a running machine (the app's and MCP's run_document) starts, through
// the host. The host takes the machine down and builds the next; the fork builds one machine per
// loaded image (F23), so it gets a fresh image, as a model change gives it. A hard reset and an
// empty start build the machine again the same way.
TEST(NativeCoreHost, ADocumentLoadedOverARunningMachineStarts)
{
    const std::string corePath = WinuaeCorePath();
    if (corePath.empty())
        GTEST_SKIP() << "PEEKABOO_TEST_WINUAE_CORE is not set";
    if (!fs::is_regular_file(kCosmicOrbs))
        GTEST_SKIP() << "no " << kCosmicOrbs;
    const std::vector<uint8_t> adf = FileBytes(kCosmicOrbs, 901120);
    ASSERT_EQ(adf.size(), 901120u);

    auto emulator = std::make_unique<adm::AmigaEmulator>();
    emulator->SetMuted(true);
    emulator->SetSystemDirectory(fs::absolute("emulation").string());
    ASSERT_TRUE(emulator->SelectModelPreset(adm::AmigaModel::A500));
    ASSERT_TRUE(emulator->LoadCore(corePath));
    const auto runs = [&](const char* what) {
        EXPECT_TRUE(emulator->IsGameLoaded()) << what << ": " << emulator->GetStartError();
        const uint64_t before = emulator->GetTotalFrameCount();
        for (int i = 0; i < 30; ++i)
            emulator->StepOneFrame(false);
        EXPECT_GE(emulator->GetTotalFrameCount(), before + 30) << what;
    };
    ASSERT_TRUE(emulator->StartEmpty()) << emulator->GetStartError();
    runs("the first machine");

    ASSERT_TRUE(emulator->LoadADF(adf, "adf")) << emulator->GetStartError();
    EXPECT_LT(emulator->GetTotalFrameCount(), 30u); // a new machine: the count starts again
    runs("a document over it");
    ASSERT_TRUE(emulator->LoadADF(adf, "adf")) << emulator->GetStartError();
    runs("a second document over that");

    emulator->HardReset();
    runs("a hard reset");
    ASSERT_TRUE(emulator->StartEmpty()) << emulator->GetStartError();
    runs("an empty start over it");
}

// Phase 4, E4: on PuAE a load resets the core's debug toggles (retro_load_game), and the host
// pushes its mirrors back after each one (ReapplyCoreDebugState). On the fork each new machine is
// a fresh image of the library (F23; ReinitCore), so every toggle the host gave the core is gone,
// not only the debug ones: LoadCore's own pushes (the display masks, clipboard sharing, the guest
// debug arguments, the forced boot ROM) have to reach each new image too. Set before the first
// machine; checked after an empty start, a document over it, and a hard reset.
//
// December review EMU-07: the chipset checks, CPU wait capture, the SMC detector, frame timing and
// the fault rules too. The fork takes a stream only once configured, and the SMC detector and the
// fault rules only once the machine is built: they were pushed before either, refused, and never
// given again, while the host went on showing them on.
TEST(NativeCoreHost, TheHostsTogglesReachEachNewMachine)
{
    const std::string corePath = WinuaeCorePath();
    if (corePath.empty())
        GTEST_SKIP() << "PEEKABOO_TEST_WINUAE_CORE is not set";
    if (!fs::is_regular_file(kCosmicOrbs))
        GTEST_SKIP() << "no " << kCosmicOrbs;
    const std::vector<uint8_t> adf = FileBytes(kCosmicOrbs, 901120);
    ASSERT_EQ(adf.size(), 901120u);

    auto emulator = std::make_unique<adm::AmigaEmulator>();
    emulator->SetMuted(true);
    emulator->SetSystemDirectory(fs::absolute("emulation").string());
    ASSERT_TRUE(emulator->SelectModelPreset(adm::AmigaModel::A500));
    ASSERT_TRUE(emulator->LoadCore(corePath));
    emulator->SetCpuTraceEnabled(true);
    emulator->SetBitplaneMask(0x01);
    emulator->SetClipboardSharing(false);
    std::array<uint32_t, adm::core::kGuestDebugArgCount> args{};
    args[0] = 0x1234;
    emulator->SetGuestDebugArgs(args);
    emulator->SetBartmanDebugSupport(true);
    emulator->SetChipChecks(true);
    emulator->SetCpuWaitCapture(true);
    emulator->SetSmc(true);
    emulator->SetFrameTimingMode(adm::core::FrameTimingMode::On);
    adm::core::BusFaultRule rule;
    rule.start = 0x00A00000; // nothing on an A500 reads it
    rule.end = 0x00A00002;
    rule.access = adm::core::kFaultRead;
    std::string faultError;
    (void)emulator->SetBusFaults({rule}, faultError); // kept: there is no machine to take it yet
    const auto knob = [&](uint32_t kind) {
        return emulator->CoreApiForTest().KnobGet(kind, 0).value_or(-1);
    };
    const auto check = [&](const char* what) {
        ASSERT_TRUE(emulator->IsGameLoaded()) << what << ": " << emulator->GetStartError();
        for (int i = 0; i < 5; ++i)
            emulator->StepOneFrame(false);
        EXPECT_TRUE(emulator->IsCpuTraceEnabled()) << what;
        EXPECT_GT(emulator->GetCpuTraceCount(), 0) << what << ": the CPU trace";
        EXPECT_EQ(knob(PKC_KNOB_BITPLANE_MASK), 0x01) << what << ": the bitplane mask";
        EXPECT_EQ(knob(PKC_KNOB_CLIPBOARD_SHARING), 0) << what << ": clipboard sharing";
        EXPECT_EQ(knob(PKC_KNOB_GUEST_DEBUG_ARG), 0x1234) << what << ": the guest debug argument";
        EXPECT_EQ(knob(PKC_KNOB_FORCE_BOOT_ROM), 1) << what << ": the forced boot ROM";
        adm::core::chipcheck::Report checks;
        EXPECT_TRUE(emulator->GetChipChecks(checks) && checks.on) << what << ": the chip checks";
        EXPECT_TRUE(emulator->IsChipChecksLive()) << what << ": the chip checks";
        EXPECT_TRUE(emulator->IsCpuWaitCaptureLive()) << what << ": CPU wait capture";
        EXPECT_TRUE(emulator->IsSmcLive()) << what << ": the SMC detector";
        EXPECT_TRUE(emulator->FrameTimingCapturing()) << what << ": frame timing";
        std::vector<adm::core::BusFaultRule> bus;
        std::vector<adm::core::DiskFaultRule> disk;
        uint64_t seed = 0;
        EXPECT_TRUE(emulator->ReadCoreFaultTables(bus, disk, seed)) << what;
        ASSERT_EQ(bus.size(), 1u) << what << ": the bus fault rule";
        EXPECT_EQ(bus[0].start, rule.start) << what;
    };
    ASSERT_TRUE(emulator->StartEmpty()) << emulator->GetStartError();
    check("an empty start");
    ASSERT_TRUE(emulator->LoadADF(adf, "adf")) << emulator->GetStartError();
    check("a document over it");
    emulator->HardReset();
    check("a hard reset");
    emulator->UnloadCore();
}

// December review EMU-A1: a new machine is a fresh image of the library, and what the host kept of
// the last image goes with it whichever way the image went - ReinitCore (a hard reset here) as
// UnloadCore. What the host last told the core of the vpos-0 state capture was reset only by an
// unload, so after a hard reset SetStateCaptureEnabled(true) believed it already armed and the new
// image was never told: frame history fell back to mid-field states.
TEST(NativeCoreHost, ANewImageKeepsNoneOfTheLastImagesState)
{
    const std::string corePath = WinuaeCorePath();
    if (corePath.empty())
        GTEST_SKIP() << "PEEKABOO_TEST_WINUAE_CORE is not set";
    auto emulator = std::make_unique<adm::AmigaEmulator>();
    emulator->SetMuted(true);
    emulator->SetSystemDirectory(fs::absolute("emulation").string());
    ASSERT_TRUE(emulator->SelectModelPreset(adm::AmigaModel::A500));
    ASSERT_TRUE(emulator->LoadCore(corePath));
    ASSERT_TRUE(emulator->StartEmpty()) << emulator->GetStartError();
    if (!emulator->HasFrameStartStateCapture())
        GTEST_SKIP() << "the core has no frame-start state capture";
    const auto armed = [&]() {
        return emulator->CoreApiForTest().KnobGet(PKC_KNOB_STATE_CAPTURE, 0).value_or(-1);
    };
    for (int i = 0; i < 5; ++i)
        emulator->StepOneFrame(false);
    emulator->SetStateCaptureEnabled(true);
    ASSERT_TRUE(emulator->IsStateCaptureEnabled());
    ASSERT_EQ(armed(), 1);
    for (int i = 0; i < 5; ++i)
        emulator->StepOneFrame(false);

    emulator->HardReset();
    ASSERT_TRUE(emulator->IsGameLoaded()) << emulator->GetStartError();
    EXPECT_FALSE(emulator->IsStateCaptureEnabled()) << "the new image has been told nothing";
    EXPECT_EQ(armed(), 0);
    emulator->SetStateCaptureEnabled(true);
    EXPECT_EQ(armed(), 1) << "the capture is armed in the new image";
    for (int i = 0; i < 5; ++i)
        emulator->StepOneFrame(false);
    EXPECT_TRUE(emulator->IsGameLoaded());
    emulator->UnloadCore();
}

namespace {

// A core::Machine on the fork, started to the Kickstart screen; null when there is no core.
std::unique_ptr<adm::core::Machine> StartMachine()
{
    const std::string corePath = WinuaeCorePath();
    if (corePath.empty())
        return nullptr;
    auto machine = std::make_unique<adm::core::Machine>(fs::temp_directory_path() /
                                                        "peekaboo-native-machine-states");
    auto& emulator = machine->Emulator();
    emulator.SetMuted(true);
    emulator.SetSystemDirectory(fs::absolute("emulation").string());
    if (!emulator.SelectModelPreset(adm::AmigaModel::A500) || !emulator.LoadCore(corePath))
        return nullptr;
    std::string error;
    if (!machine->Boot(adm::core::BootRequest{}, error))
        return nullptr;
    return machine;
}

struct NewMachineLog : adm::core::MachineListener
{
    explicit NewMachineLog(const adm::core::Machine& m) : machine(m) {}
    void OnNewMachine() override { heard.push_back(machine.LastNewMachine()); }
    const adm::core::Machine& machine;
    std::vector<adm::core::NewMachine> heard;
};

} // namespace

// December review EMU-A2: one signal for a new machine, saying whether the core image went with
// it. A start and a hard reset replace the image (the fork has no reconfigure); a warm reset keeps
// it; and an image the emulator made by itself, with no Boot or Reset of the machine's, is told
// at the next host frame all the same, once.
TEST(NativeCoreHost, EveryNewMachineIsOneSignal)
{
    auto machine = StartMachine();
    if (!machine)
        GTEST_SKIP() << "no fork core, or the machine did not start";
    auto& emulator = machine->Emulator();
    EXPECT_TRUE(machine->LastNewMachine().coreImageReplaced) << "a start makes an image";
    EXPECT_EQ(machine->LastNewMachine().coreImageGeneration, emulator.GetCoreImageGeneration());
    NewMachineLog log(*machine);
    auto subscription = machine->Listen(log);
    for (int i = 0; i < 5; ++i)
        emulator.StepOneFrame(false);
    machine->BeginHostFrame();
    EXPECT_TRUE(log.heard.empty()) << "nothing new: nothing told";

    machine->Reset();
    ASSERT_EQ(log.heard.size(), 1u);
    EXPECT_FALSE(log.heard[0].coreImageReplaced) << "a warm reset keeps the image";

    const uint64_t before = emulator.GetCoreImageGeneration();
    emulator.HardReset(); // the emulator by itself
    ASSERT_TRUE(emulator.IsGameLoaded()) << emulator.GetStartError();
    machine->BeginHostFrame();
    machine->BeginHostFrame();
    ASSERT_EQ(log.heard.size(), 2u);
    EXPECT_TRUE(log.heard[1].coreImageReplaced);
    EXPECT_GT(log.heard[1].coreImageGeneration, before);
    machine->Stop();
    machine->BeginHostFrame();
    EXPECT_EQ(log.heard.size(), 2u) << "no machine, nothing to tell";
}

// December review EMU-A2 (pass C2b): a scenario recording breaks where its machine is replaced -
// a hard reset (a new core image) or a state loaded under it - and Stop then writes nothing and
// says why, rather than a file that splices two runs under the first one's manifest. A warm reset
// is recorded through, as it was.
TEST(NativeCoreHost, AScenarioBreaksWhereItsMachineIsReplaced)
{
    auto machine = StartMachine();
    if (!machine)
        GTEST_SKIP() << "no fork core, or the machine did not start";
    auto& emulator = machine->Emulator();
    adm::core::ScenarioRecorder recorder;
    auto subscription = machine->Listen(recorder);
    const fs::path file = fs::temp_directory_path() / "peekaboo-native-scenario.pkscn";
    std::error_code ec;
    const auto record = [&](int frames) {
        for (int i = 0; i < frames; ++i) {
            machine->BeginHostFrame();
            emulator.StepOneFrame(false);
        }
    };
    adm::core::ScenarioRecorder::Options options;
    options.coldBoot = true;
    std::string error;

    // A hard reset.
    ASSERT_TRUE(recorder.Start(emulator, options, error)) << error;
    record(5);
    ASSERT_EQ(recorder.FrameCount(), 5u);
    emulator.HardReset();
    record(5);
    EXPECT_EQ(recorder.FrameCount(), 5u) << "nothing recorded after the break";
    EXPECT_NE(recorder.BrokenReason().find("rebuilt"), std::string::npos)
        << recorder.BrokenReason();
    fs::remove(file, ec);
    EXPECT_FALSE(recorder.Stop(file, error));
    EXPECT_NE(error.find("after 5 frames"), std::string::npos) << error;
    EXPECT_FALSE(fs::exists(file, ec));
    EXPECT_FALSE(recorder.IsRecording()) << "a broken recording ends at Stop";

    // A state loaded under it.
    ASSERT_TRUE(recorder.Start(emulator, options, error)) << error;
    record(3);
    ASSERT_TRUE(machine->SaveState("p4-scenario", false).ok);
    record(2);
    ASSERT_TRUE(machine->LoadState("p4-scenario").ok);
    record(2);
    EXPECT_EQ(recorder.FrameCount(), 5u);
    EXPECT_FALSE(recorder.BrokenReason().empty());
    EXPECT_FALSE(recorder.Stop(file, error));
    EXPECT_FALSE(fs::exists(file, ec));

    // A warm reset is recorded through.
    ASSERT_TRUE(recorder.Start(emulator, options, error)) << error;
    record(3);
    machine->Reset();
    record(3);
    EXPECT_TRUE(recorder.BrokenReason().empty()) << recorder.BrokenReason();
    EXPECT_EQ(recorder.FrameCount(), 6u);
    EXPECT_TRUE(recorder.Stop(file, error)) << error;
    EXPECT_TRUE(fs::exists(file, ec));
    fs::remove(file, ec);
    (void)machine->States().Remove("p4-scenario");
}

// December review EMU-17: a scenario recorded in the app dropped the guest debug arguments the
// program read while it ran (peekaboo --debug-arg, then SCEN REC), and a replay of a scenario with
// none kept whatever the session had. The manifest records them now; a replay gives the program
// the scenario's, zeros when it has none, and puts the session's back after.
TEST(NativeCoreHost, AScenarioCarriesItsGuestDebugArguments)
{
    auto machine = StartMachine();
    if (!machine)
        GTEST_SKIP() << "no fork core, or the machine did not start";
    auto& emulator = machine->Emulator();
    if (!emulator.CoreApiForTest().KnobGet(PKC_KNOB_GUEST_DEBUG_ARG, 0))
        GTEST_SKIP() << "the core has no guest debug arguments";
    // What the program reads at $B7E900.
    const auto guestReads = [&]() {
        return emulator.CoreApiForTest().KnobGet(PKC_KNOB_GUEST_DEBUG_ARG, 0).value_or(-1);
    };
    std::array<uint32_t, adm::core::kGuestDebugArgCount> args{};
    args[0] = 7;
    emulator.SetGuestDebugArgs(args);

    adm::core::ScenarioRecorder recorder;
    auto subscription = machine->Listen(recorder);
    adm::core::ScenarioRecorder::Options options;
    options.coldBoot = true;
    std::string error;
    ASSERT_TRUE(recorder.Start(emulator, options, error)) << error;
    for (int i = 0; i < 3; ++i) {
        machine->BeginHostFrame();
        emulator.StepOneFrame(false);
    }
    const fs::path file = fs::temp_directory_path() / "peekaboo-native-scenario-args.pkscn";
    std::error_code ec;
    ASSERT_TRUE(recorder.Stop(file, error)) << error;
    adm::core::ScenarioFile scenario;
    ASSERT_TRUE(scenario.Load(file, error)) << error;
    fs::remove(file, ec);
    ASSERT_EQ(scenario.manifest.debugArgs.size(), 1u) << "the argument, without trailing zeros";
    EXPECT_EQ(scenario.manifest.debugArgs[0], 7u);

    // Replayed in a session whose argument is 9: the scenario's, then none.
    args[0] = 9;
    emulator.SetGuestDebugArgs(args);
    const auto readDuringReplay = [&]() {
        int64_t seen = -1;
        const auto firstFrame = [&](uint64_t done, uint64_t total) {
            if (done < total && seen < 0)
                seen = guestReads();
        };
        const auto result = adm::core::ScenarioPlayer::Replay(emulator, scenario, {}, firstFrame);
        EXPECT_TRUE(result.ok) << result.error;
        return seen;
    };
    EXPECT_EQ(readDuringReplay(), 7);
    EXPECT_EQ(emulator.GuestDebugArgs()[0], 9u) << "the session's are put back";
    EXPECT_EQ(guestReads(), 9);
    scenario.manifest.debugArgs.clear();
    EXPECT_EQ(readDuringReplay(), 0) << "a scenario with none runs with none";
    EXPECT_EQ(emulator.GuestDebugArgs()[0], 9u);
    EXPECT_EQ(guestReads(), 9);
}

// December review APP-A1 (pass C2b): quitting during SCEN REC destroyed the recorder after the
// machine, and ~ScenarioRecorder put the capture flags back on the freed emulator. The app's
// Shutdown abandons the recording before the machine goes now, which holds because an abandoned
// recorder has put the machine's flags back and keeps no emulator: destroying it after the
// machine touches nothing.
TEST(NativeCoreHost, AnAbandonedRecordingLetsGoOfItsMachine)
{
    auto machine = StartMachine();
    if (!machine)
        GTEST_SKIP() << "no fork core, or the machine did not start";
    auto& emulator = machine->Emulator();
    const bool hadInputCapture = emulator.IsInputCaptureEnabled();
    auto recorder = std::make_unique<adm::core::ScenarioRecorder>();
    adm::core::ScenarioRecorder::Options options;
    options.coldBoot = true;
    std::string error;
    ASSERT_TRUE(recorder->Start(emulator, options, error)) << error;
    EXPECT_TRUE(emulator.IsInputCaptureEnabled()) << "a recording captures the input";

    recorder->Abandon();
    EXPECT_FALSE(recorder->IsRecording()) << "an abandoned recorder keeps no emulator";
    EXPECT_EQ(emulator.IsInputCaptureEnabled(), hadInputCapture) << "and has put the flag back";

    machine.reset();  // the machine goes first, as in Application::Shutdown
    recorder.reset(); // then the recorder, with nothing left to touch
}

// December review EMU-04: a new machine drops the frame timeline. With an A-B loop playing, a
// reset or a new disk left the loop, the playback and the old machine's frames in place, and the
// next AdvancePlayback restored an old frame into the new machine: the reset seemed to do nothing.
// Here a warm reset (Machine::Reset) and a hard reset the emulator made by itself (told at the
// next host frame).
TEST(NativeCoreHost, ANewMachineDropsTheFrameTimeline)
{
    auto machine = StartMachine();
    if (!machine)
        GTEST_SKIP() << "no fork core, or the machine did not start";
    auto& emulator = machine->Emulator();
    if (!emulator.HasFrameStartStateCapture())
        GTEST_SKIP() << "the core has no frame-start state capture";
    adm::core::FrameTimeline timeline;
    adm::core::FrameTimelineOps ops;
    ops.emulator = [&]() { return emulator.IsGameLoaded() ? &emulator : nullptr; };
    ops.isRunning = [&]() { return machine->IsRunning(); };
    ops.isPaused = [&]() { return machine->IsPaused(); };
    ops.setPaused = [&](bool paused) { machine->Run().SetPaused(paused); };
    ops.stepFrame = [&]() { machine->Run().StepFrame(); };
    ops.debuggerOpen = []() { return false; };
    ops.mcpClient = []() { return false; };
    timeline.Init(ops, nullptr);
    timeline.SetAgentRecording(true);
    auto subscription = machine->Listen(timeline);
    const auto record = [&](int frames) {
        for (int i = 0; i < frames; ++i) {
            timeline.UpdateSettings();
            machine->BeginHostFrame();
            emulator.StepOneFrame(false);
        }
    };
    const auto loopAndPlay = [&]() {
        uint64_t oldest = 0, newest = 0;
        if (!timeline.History().Range(oldest, newest) || newest < oldest + 8)
            return false;
        if (!timeline.SetLoop(oldest + 2, newest - 2).empty())
            return false;
        timeline.SetPlaying(true);
        return timeline.IsDrivingMachine() && timeline.GetPlayback().playing;
    };
    const auto dropped = [&](const char* what) {
        SCOPED_TRACE(what);
        uint64_t oldest = 0, newest = 0;
        EXPECT_FALSE(timeline.IsDrivingMachine());
        EXPECT_FALSE(timeline.GetPlayback().playing);
        EXPECT_FALSE(timeline.GetLoop(oldest, newest));
        EXPECT_FALSE(timeline.History().Range(oldest, newest)) << "the old machine's frames";
        const uint64_t restores = emulator.GetStateRestoreCount();
        timeline.AdvancePlayback();
        EXPECT_EQ(emulator.GetStateRestoreCount(), restores) << "an old frame was put back";
    };

    record(30);
    ASSERT_TRUE(loopAndPlay());
    machine->Reset();
    dropped("a warm reset");

    record(30);
    ASSERT_TRUE(loopAndPlay());
    emulator.HardReset();
    ASSERT_TRUE(emulator.IsGameLoaded()) << emulator.GetStartError();
    machine->BeginHostFrame();
    dropped("a hard reset");
}

// Phase 4, E6: the custom registers as last written (PKC_SNAP_CUSTOM) are a write shadow, not
// in a state file. PuAE's state_load rebuilds it from the state (RegisterWriteLive's test); the
// host relies on that. On the fork a restore runs custom_reset, which clears the shadow after the
// state's registers are in, so a restore has to put it back: the shadow is the state's registers,
// not the last ones written, and not zero.
// Phase 5 F3: a state the PuAE core saved - its blob a bare UAE savestate stream, its version
// 1.x - is refused on the fork with a message that names PuAE, before the core sees it, and the
// machine runs on. One whose meta lost its version is known by its first bytes.
TEST(NativeCoreHost, APuaeStateIsRefusedWithAMessage)
{
    const std::string corePath = WinuaeCorePath();
    if (corePath.empty())
        GTEST_SKIP() << "PEEKABOO_TEST_WINUAE_CORE is not set";
    auto emulator = std::make_unique<adm::AmigaEmulator>();
    auto& emu = *emulator;
    emu.SetMuted(true);
    emu.SetSystemDirectory(fs::absolute("emulation").string());
    ASSERT_TRUE(emu.SelectModelPreset(adm::AmigaModel::A500));
    ASSERT_TRUE(emu.LoadCore(corePath));
    ASSERT_TRUE(emu.StartEmpty()) << emu.GetStartError();
    for (int i = 0; i < 5; ++i)
        emu.StepOneFrame(false);
    const fs::path dir = fs::temp_directory_path() / "peekaboo-native-puae-state";
    std::error_code ec;
    fs::remove_all(dir, ec);
    adm::core::EmulatorStateStore store(dir);
    std::vector<uint8_t> blob(1176576, 0);
    const char asf[] = "ASF \0\0\0&";
    std::copy(asf, asf + 8, blob.begin());
    std::string error;
    ASSERT_TRUE(store.Save("puae", blob, 400, "1.140.2+2b0ed42", "", false, error)) << error;
    ASSERT_TRUE(store.Save("bare", blob, 400, "", "", false, error)) << error;
    for (const char* name : {"puae", "bare"}) {
        SCOPED_TRACE(name);
        const auto r = adm::core::LoadEmulatorState(emu, store, name, "");
        EXPECT_FALSE(r.ok);
        EXPECT_NE(r.error.find("saved by PuAE"), std::string::npos) << r.error;
    }
    // The fork's own state still loads, and the machine runs on.
    const std::vector<uint8_t> own = emu.SaveState();
    ASSERT_FALSE(own.empty());
    EXPECT_FALSE(adm::core::IsPuaeState(own));
    ASSERT_TRUE(store.Save("own", own, 5, emu.GetCoreVersion(), "", false, error)) << error;
    const auto r = adm::core::LoadEmulatorState(emu, store, "own", "");
    EXPECT_TRUE(r.ok) << r.error;
    const uint64_t before = emu.GetTotalFrameCount();
    emu.StepOneFrame(false);
    EXPECT_TRUE(emu.IsGameLoaded());
    EXPECT_GT(emu.GetTotalFrameCount(), before);
    fs::remove_all(dir, ec);
}

// A native core builds its machine in its first frame and refuses a restore before it ("no
// machine"): a snapshot loaded onto a machine that has just started, before any frame has run (an
// MCP start straight followed by load_state), runs that frame first.
TEST(NativeCoreHost, ASnapshotLoadsOntoAMachineThatHasNotRunYet)
{
    const std::string corePath = WinuaeCorePath();
    if (corePath.empty())
        GTEST_SKIP() << "PEEKABOO_TEST_WINUAE_CORE is not set";
    auto emulator = std::make_unique<adm::AmigaEmulator>();
    auto& emu = *emulator;
    emu.SetMuted(true);
    emu.SetSystemDirectory(fs::absolute("emulation").string());
    ASSERT_TRUE(emu.SelectModelPreset(adm::AmigaModel::A500));
    ASSERT_TRUE(emu.LoadCore(corePath));
    ASSERT_TRUE(emu.StartEmpty()) << emu.GetStartError();
    for (int i = 0; i < 100; ++i)
        emu.StepOneFrame(false);
    const fs::path dir = fs::temp_directory_path() / "peekaboo-native-fresh-load";
    std::error_code ec;
    fs::remove_all(dir, ec);
    adm::core::EmulatorStateStore store(dir);
    const auto saved = adm::core::SaveEmulatorState(emu, store, "at100", "", false);
    ASSERT_TRUE(saved.ok) << saved.error;
    const auto chip = [&emu]() {
        for (const auto& region : emu.GetMemoryRegions())
            if (region.hostPtr && region.amigaAddr == 0)
                return std::vector<uint8_t>(region.hostPtr, region.hostPtr + region.size);
        return std::vector<uint8_t>{};
    };
    // The snapshot restored onto the machine that took it: the chip RAM it holds.
    ASSERT_TRUE(adm::core::LoadEmulatorState(emu, store, "at100", "").ok);
    const std::vector<uint8_t> expected = chip();
    ASSERT_FALSE(expected.empty());

    ASSERT_TRUE(emu.StartEmpty()) << emu.GetStartError();
    ASSERT_EQ(emu.GetTotalFrameCount(), 0u);
    const auto r = adm::core::LoadEmulatorState(emu, store, "at100", "");
    EXPECT_TRUE(r.ok) << r.error;
    EXPECT_TRUE(chip() == expected) << "the fresh machine is not the snapshot's";
    emu.StepOneFrame(false);
    EXPECT_TRUE(emu.IsGameLoaded());
    fs::remove_all(dir, ec);
}

// Start, Stop and Start again, and a start over a running machine: the core builds one machine per
// loaded image, so each is built in an image of its own. On macOS (and Linux, once a core
// thread_local's destructor has run on a thread) the system kept the closed library loaded, and
// the second machine was refused ("a machine already exists"); CoreLoader.h opens a private copy
// there.
TEST(NativeCoreHost, StartStopStartBuildsTheNextMachine)
{
    const std::string corePath = WinuaeCorePath();
    if (corePath.empty())
        GTEST_SKIP() << "PEEKABOO_TEST_WINUAE_CORE is not set";
    auto emulator = std::make_unique<adm::AmigaEmulator>();
    auto& emu = *emulator;
    emu.SetMuted(true);
    emu.SetSystemDirectory(fs::absolute("emulation").string());
    ASSERT_TRUE(emu.SelectModelPreset(adm::AmigaModel::A500));
    const auto runs = [&emu](const char* which) {
        SCOPED_TRACE(which);
        ASSERT_TRUE(emu.StartEmpty()) << emu.GetStartError();
        const uint64_t before = emu.GetTotalFrameCount();
        for (int i = 0; i < 20; ++i)
            emu.StepOneFrame(false);
        EXPECT_TRUE(emu.IsGameLoaded());
        EXPECT_EQ(emu.GetTotalFrameCount(), before + 20);
    };
    ASSERT_TRUE(emu.LoadCore(corePath));
    runs("the first machine");
    emu.UnloadCore(); // Stop
    ASSERT_TRUE(emu.LoadCore(corePath));
    runs("the machine after a stop");
    runs("a machine started over a running one"); // StartEmpty takes the last one down first
    emu.UnloadCore();
    // Every image left loaded was followed by one of its own: never the old one again.
    const pkc::CoreImageCounts images = pkc::GetCoreImageCounts();
    EXPECT_LE(images.stillLoaded, images.opened);
    EXPECT_LE(images.copies, images.stillLoaded);
}

// An image an earlier machine ran in is never handed to the next one, whatever keeps it loaded:
// here a second open of the library, as a thread of the core's that is still running does on
// Windows. There every start after such a stop was refused, "a machine already exists".
TEST(NativeCoreHost, AMachineStartsWhileTheLastOnesImageIsHeld)
{
    const std::string corePath = WinuaeCorePath();
    if (corePath.empty())
        GTEST_SKIP() << "PEEKABOO_TEST_WINUAE_CORE is not set";
    auto emulator = std::make_unique<adm::AmigaEmulator>();
    auto& emu = *emulator;
    emu.SetMuted(true);
    emu.SetSystemDirectory(fs::absolute("emulation").string());
    ASSERT_TRUE(emu.SelectModelPreset(adm::AmigaModel::A500));
    const auto runs = [&emu](const char* which) {
        SCOPED_TRACE(which);
        ASSERT_TRUE(emu.StartEmpty()) << emu.GetStartError();
        const uint64_t before = emu.GetTotalFrameCount();
        for (int i = 0; i < 20; ++i)
            emu.StepOneFrame(false);
        EXPECT_EQ(emu.GetTotalFrameCount(), before + 20);
    };
    ASSERT_TRUE(emu.LoadCore(corePath));
    runs("the first machine");
    void* held = pkc::OpenCoreLibrary(corePath);
    ASSERT_NE(held, nullptr);
    emu.UnloadCore();
    EXPECT_EQ(pkc::GetCoreImageCounts().stillLoaded, 1);
    ASSERT_TRUE(emu.LoadCore(corePath));
    runs("a machine while the last one's image is held");
    EXPECT_EQ(pkc::GetCoreImageCounts().copies, 1);
    runs("a machine started over that one");
    EXPECT_EQ(pkc::GetCoreImageCounts().copies, 2);
    emu.UnloadCore();
    // Let go: the library itself again, and no copy.
    pkc::CloseCoreLibrary(held);
    ASSERT_TRUE(emu.LoadCore(corePath));
    EXPECT_EQ(pkc::GetCoreImageCounts().stillLoaded, 0);
    runs("a machine after it was let go");
    EXPECT_EQ(pkc::GetCoreImageCounts().copies, 2);
    emu.UnloadCore();
#ifdef _WIN32
    // Held for a moment only, as by a thread that is ending: waited for, with no copy.
    held = pkc::OpenCoreLibrary(corePath);
    ASSERT_NE(held, nullptr);
    ASSERT_TRUE(emu.LoadCore(corePath));
    runs("a machine before the late unload");
    emu.UnloadCore();
    std::thread late([held] {
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        pkc::CloseCoreLibrary(held);
    });
    const bool loaded = emu.LoadCore(corePath);
    late.join();
    ASSERT_TRUE(loaded);
    runs("the machine that waited");
    EXPECT_EQ(pkc::GetCoreImageCounts().copies, 2);
    emu.UnloadCore();
#endif
}

TEST(NativeCoreHost, TheWriteShadowFollowsARestore)
{
    const std::string corePath = WinuaeCorePath();
    if (corePath.empty())
        GTEST_SKIP() << "PEEKABOO_TEST_WINUAE_CORE is not set";
    auto emulator = std::make_unique<adm::AmigaEmulator>();
    auto& emu = *emulator;
    emu.SetMuted(true);
    emu.SetSystemDirectory(fs::absolute("emulation").string());
    ASSERT_TRUE(emu.SelectModelPreset(adm::AmigaModel::A500));
    ASSERT_TRUE(emu.LoadCore(corePath));
    ASSERT_TRUE(emu.StartEmpty()) << emu.GetStartError();
    for (int i = 0; i < 20; ++i)
        emu.StepOneFrame(false);
    const auto word = [&](uint32_t offset) {
        uint16_t v = 0xDEAD;
        EXPECT_TRUE(emu.ReadCustomRegisterWord(offset, v)) << std::hex << offset;
        return v;
    };
    ASSERT_TRUE(emu.WriteCustomRegister(0xDFF084, 0x0001)); // COP2LCH
    ASSERT_TRUE(emu.WriteCustomRegister(0xDFF086, 0x2340)); // COP2LCL
    ASSERT_TRUE(emu.WriteCustomRegister(0xDFF0A6, 0x0123)); // AUD0PER
    EXPECT_EQ(word(0x084), 0x0001);
    EXPECT_EQ(word(0x086), 0x2340);

    const std::vector<uint8_t> state = emu.SaveState();
    ASSERT_FALSE(state.empty());
    ASSERT_TRUE(emu.WriteCustomRegister(0xDFF084, 0x0005));
    ASSERT_TRUE(emu.WriteCustomRegister(0xDFF086, 0x6780));
    ASSERT_TRUE(emu.WriteCustomRegister(0xDFF0A6, 0x0456));
    EXPECT_EQ(word(0x086), 0x6780);
    ASSERT_TRUE(emu.LoadState(state));
    EXPECT_EQ(word(0x084), 0x0001);
    EXPECT_EQ(word(0x086), 0x2340);
    EXPECT_EQ(word(0x0A6), 0x0123);

    // The machine runs on after it, and a second restore of the same state agrees.
    for (int i = 0; i < 5; ++i)
        emu.StepOneFrame(false);
    ASSERT_TRUE(emu.LoadState(state));
    EXPECT_EQ(word(0x086), 0x2340);
    emu.UnloadCore();
}

// ---- Services (part C of the services run): identify_rom, extract_archive -----------------------

namespace {

uint32_t Crc32(const std::vector<uint8_t>& data)
{
    uint32_t crc = 0xFFFFFFFFu;
    for (const uint8_t b : data) {
        crc ^= b;
        for (int k = 0; k < 8; ++k)
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

// A .zip with stored (uncompressed) entries, written by hand: a name ending in '/' is a folder.
void WriteStoredZip(const fs::path& path,
                    const std::vector<std::pair<std::string, std::vector<uint8_t>>>& entries)
{
    std::vector<uint8_t> out, central;
    const auto le16 = [](std::vector<uint8_t>& v, uint32_t x) {
        v.push_back(uint8_t(x));
        v.push_back(uint8_t(x >> 8));
    };
    const auto le32 = [&](std::vector<uint8_t>& v, uint32_t x) {
        le16(v, x & 0xFFFF);
        le16(v, x >> 16);
    };
    for (const auto& [name, data] : entries) {
        const uint32_t offset = uint32_t(out.size());
        const uint32_t crc = Crc32(data);
        le32(out, 0x04034b50);
        le16(out, 20);
        le16(out, 0);
        le16(out, 0); // stored
        le16(out, 0);
        le16(out, 0x21); // 1980-01-01
        le32(out, crc);
        le32(out, uint32_t(data.size()));
        le32(out, uint32_t(data.size()));
        le16(out, uint32_t(name.size()));
        le16(out, 0);
        out.insert(out.end(), name.begin(), name.end());
        out.insert(out.end(), data.begin(), data.end());
        le32(central, 0x02014b50);
        le16(central, 20);
        le16(central, 20);
        le16(central, 0);
        le16(central, 0);
        le16(central, 0);
        le16(central, 0x21);
        le32(central, crc);
        le32(central, uint32_t(data.size()));
        le32(central, uint32_t(data.size()));
        le16(central, uint32_t(name.size()));
        le16(central, 0);
        le16(central, 0);
        le16(central, 0);
        le16(central, 0);
        le32(central, name.back() == '/' ? 0x10u : 0u);
        le32(central, offset);
        central.insert(central.end(), name.begin(), name.end());
    }
    const uint32_t centralAt = uint32_t(out.size());
    out.insert(out.end(), central.begin(), central.end());
    le32(out, 0x06054b50);
    le16(out, 0);
    le16(out, 0);
    le16(out, uint32_t(entries.size()));
    le16(out, uint32_t(entries.size()));
    le32(out, uint32_t(central.size()));
    le32(out, centralAt);
    le16(out, 0);
    std::ofstream file(path, std::ios::binary);
    file.write(reinterpret_cast<const char*>(out.data()), std::streamsize(out.size()));
}

// A .7z written by hand: the files' bytes back to back in one folder whose coder is Copy (stored),
// then an uncompressed header naming them. Every file has bytes (no empty streams).
void WriteStored7z(const fs::path& path,
                   const std::vector<std::pair<std::string, std::vector<uint8_t>>>& entries)
{
    // 7z's NUMBER: the first byte's leading 1 bits count the little-endian bytes after it.
    const auto number = [](std::vector<uint8_t>& v, uint64_t x) {
        int extra = 0;
        while (extra < 8 && x >= (uint64_t(1) << (7 * (extra + 1))))
            ++extra;
        const uint8_t high = extra < 8 ? uint8_t(x >> (8 * extra)) : 0;
        v.push_back(uint8_t((0xFF00u >> extra) & 0xFFu) | high);
        for (int i = 0; i < extra; ++i)
            v.push_back(uint8_t(x >> (8 * i)));
    };
    const auto le32 = [](std::vector<uint8_t>& v, uint32_t x) {
        for (int i = 0; i < 4; ++i)
            v.push_back(uint8_t(x >> (8 * i)));
    };
    const auto le64 = [&](std::vector<uint8_t>& v, uint64_t x) {
        le32(v, uint32_t(x));
        le32(v, uint32_t(x >> 32));
    };

    std::vector<uint8_t> packed, names;
    for (const auto& [name, data] : entries) {
        packed.insert(packed.end(), data.begin(), data.end());
        for (const char16_t c : fs::path(std::u8string(name.begin(), name.end())).u16string()) {
            names.push_back(uint8_t(c));
            names.push_back(uint8_t(c >> 8));
        }
        names.push_back(0);
        names.push_back(0);
    }

    std::vector<uint8_t> header = {0x01, 0x04, 0x06}; // Header, MainStreamsInfo, PackInfo
    number(header, 0);                                // the pack position
    number(header, 1);                                // one pack stream
    header.push_back(0x09);                           // Size
    number(header, packed.size());
    header.push_back(0x00);
    header.insert(header.end(), {0x07, 0x0B}); // UnpackInfo, Folder
    number(header, 1);                         // one folder
    header.push_back(0x00);                    // not external
    number(header, 1);                         // one coder
    header.insert(header.end(), {0x01, 0x00}); // a one-byte id, simple: Copy
    header.push_back(0x0C);                    // CodersUnpackSize
    number(header, packed.size());
    header.push_back(0x00);
    header.insert(header.end(), {0x08, 0x0D}); // SubStreamsInfo, NumUnpackStream
    number(header, entries.size());
    if (entries.size() > 1) {
        header.push_back(0x09); // Size: every stream's but the last
        for (size_t i = 0; i + 1 < entries.size(); ++i)
            number(header, entries[i].second.size());
    }
    header.insert(header.end(), {0x0A, 0x01}); // CRC, all defined
    for (const auto& entry : entries)
        le32(header, Crc32(entry.second));
    header.insert(header.end(), {0x00, 0x00}); // the ends of SubStreamsInfo and MainStreamsInfo
    header.push_back(0x05);                    // FilesInfo
    number(header, entries.size());
    header.push_back(0x11); // Name
    number(header, names.size() + 1);
    header.push_back(0x00); // not external
    header.insert(header.end(), names.begin(), names.end());
    header.insert(header.end(), {0x00, 0x00}); // the ends of FilesInfo and Header

    std::vector<uint8_t> start;
    le64(start, packed.size());
    le64(start, header.size());
    le32(start, Crc32(header));
    std::vector<uint8_t> out = {'7', 'z', 0xBC, 0xAF, 0x27, 0x1C, 0x00, 0x04};
    le32(out, Crc32(start));
    out.insert(out.end(), start.begin(), start.end());
    out.insert(out.end(), packed.begin(), packed.end());
    out.insert(out.end(), header.begin(), header.end());
    std::ofstream file(path, std::ios::binary);
    file.write(reinterpret_cast<const char*>(out.data()), std::streamsize(out.size()));
}

std::vector<uint8_t> AllBytes(const fs::path& path)
{
    std::ifstream in(path, std::ios::binary);
    return std::vector<uint8_t>(std::istreambuf_iterator<char>(in), {});
}

} // namespace

// identify_rom from WinUAE's ROM database, with PuAE's answers: found, not in the database, or
// not a ROM at all.
TEST_F(NativeCore, IdentifyRomKnowsTheKickstarts)
{
    PkcCaps caps{};
    caps.size = sizeof(caps);
    ASSERT_EQ(api->get_caps(core, &caps), PKC_OK);
    EXPECT_NE(caps.flags & PKC_CAP_IDENTIFY_ROM, 0u);
    EXPECT_NE(caps.flags & PKC_CAP_EXTRACT_ARCHIVE, 0u);

    PkcRomInfo info{};
    info.size = sizeof(info);
    const std::string kick = (romDir / "kick34005.A500").string();
    ASSERT_EQ(api->identify_rom(kick.c_str(), romDirText.c_str(), &info), PKC_OK)
        << api->last_error();
    EXPECT_STREQ(info.name, "KS ROM v1.3 (A500,A1000,A2000)");
    EXPECT_STREQ(info.model, "A500/A1000/A2000");
    EXPECT_EQ(info.version, 1);
    EXPECT_EQ(info.revision, 3);
    EXPECT_EQ(info.subversion, 34);
    EXPECT_EQ(info.subrevision, 5);
    EXPECT_EQ(info.crc32, 0xc4f0f55fu);
    EXPECT_EQ(info.length, 262144u);

    // An ADF is hashed and not found; a file too small to be a ROM, or none, can't be read.
    const fs::path disk = PortEchoDisk(saveDir);
    info = PkcRomInfo{};
    info.size = sizeof(info);
    EXPECT_EQ(api->identify_rom(disk.string().c_str(), nullptr, &info), PKC_E_NOT_FOUND);
    EXPECT_EQ(info.length, 901120u);
    const fs::path tiny = saveDir / "tiny.rom";
    std::ofstream(tiny, std::ios::binary) << "AMIGA";
    EXPECT_EQ(api->identify_rom(tiny.string().c_str(), nullptr, &info), PKC_E_IO);
    EXPECT_EQ(api->identify_rom((saveDir / "none.rom").string().c_str(), nullptr, &info), PKC_E_IO);
    info.size = 4;
    EXPECT_EQ(api->identify_rom(kick.c_str(), nullptr, &info), PKC_E_ARGUMENT);
}

// extract_archive through zfile's archivers: a .zip's files and folders, an existing file left
// as it is, and anything but a .zip or .7z refused, as PuAE's export does.
TEST_F(NativeCore, ExtractArchiveUnpacksAZip)
{
    std::vector<uint8_t> data(256);
    for (size_t i = 0; i < data.size(); ++i)
        data[i] = uint8_t(i);
    const fs::path zip = saveDir / "set.zip";
    WriteStoredZip(zip, {{"readme.txt", {'h', 'e', 'l', 'l', 'o'}},
                         {"dir/", {}},
                         {"dir/data.bin", data},
                         {"keep.txt", {'t', 'h', 'e', 'i', 'r', 's'}}});
    const fs::path dest = saveDir / "out" / "deeper";
    fs::create_directories(dest);
    std::ofstream(dest / "keep.txt", std::ios::binary) << "mine";
    ASSERT_EQ(api->extract_archive(zip.generic_string().c_str(), dest.generic_string().c_str()),
              PKC_OK)
        << api->last_error();
    EXPECT_EQ(AllBytes(dest / "readme.txt"), (std::vector<uint8_t>{'h', 'e', 'l', 'l', 'o'}));
    EXPECT_EQ(AllBytes(dest / "dir" / "data.bin"), data);
    EXPECT_EQ(AllBytes(dest / "keep.txt"), (std::vector<uint8_t>{'m', 'i', 'n', 'e'}));

    // The folder is made when it isn't there.
    const fs::path fresh = saveDir / "fresh";
    ASSERT_EQ(api->extract_archive(zip.string().c_str(), fresh.string().c_str()), PKC_OK)
        << api->last_error();
    EXPECT_EQ(AllBytes(fresh / "dir" / "data.bin"), data);

    const fs::path lha = saveDir / "set.lha";
    fs::copy_file(zip, lha);
    EXPECT_EQ(api->extract_archive(lha.string().c_str(), fresh.string().c_str()), PKC_E_IO);
    EXPECT_EQ(api->extract_archive((saveDir / "none.zip").string().c_str(), fresh.string().c_str()),
              PKC_E_IO);
}

// EMU-01: an archive is outside data. A member whose path climbs out of the folder ("../"), is
// rooted ("/...") or names a drive ("C:/...") fails the whole extraction, in a .zip and in a .7z,
// before anything is written; nothing lands outside the folder. So does a .zip member whose name
// isn't UTF-8, which no path can be made of. A .7z of ordinary names, written the same way,
// unpacks.
TEST_F(NativeCore, ExtractArchiveKeepsEveryMemberInsideTheFolder)
{
    const std::vector<uint8_t> good = {'g', 'o', 'o', 'd'};
    const std::vector<uint8_t> evil = {'e', 'v', 'i', 'l'};

    const fs::path plain = saveDir / "plain.7z";
    WriteStored7z(plain, {{"readme.txt", good}, {"dir/data.bin", evil}});
    const fs::path plainOut = saveDir / "plain";
    ASSERT_EQ(api->extract_archive(plain.string().c_str(), plainOut.string().c_str()), PKC_OK)
        << api->last_error();
    EXPECT_EQ(AllBytes(plainOut / "readme.txt"), good);
    EXPECT_EQ(AllBytes(plainOut / "dir" / "data.bin"), evil);

    // Where each member would land if it were let out: inside saveDir (TearDown removes it), but
    // never inside the folder the archive is extracted to.
    const fs::path dest = saveDir / "in" / "dest";
    const fs::path outside = saveDir / "outside";
    const std::vector<std::pair<std::string, fs::path>> escapes = {
        {"../escape.txt", saveDir / "in" / "escape.txt"},
        {"/" + (outside / "rooted.txt").relative_path().generic_string(), outside / "rooted.txt"},
        {(outside / "drive.txt").generic_string(), outside / "drive.txt"},
    };
    int n = 0;
    for (const auto& [member, landing] : escapes) {
        for (const bool sevenZip : {false, true}) {
            SCOPED_TRACE(member + (sevenZip ? " in a .7z" : " in a .zip"));
            const fs::path archive =
                saveDir / ("bad" + std::to_string(n++) + (sevenZip ? ".7z" : ".zip"));
            const std::vector<std::pair<std::string, std::vector<uint8_t>>> entries = {
                {"good.txt", good}, {member, evil}};
            if (sevenZip)
                WriteStored7z(archive, entries);
            else
                WriteStoredZip(archive, entries);
            EXPECT_EQ(api->extract_archive(archive.string().c_str(), dest.string().c_str()),
                      PKC_E_IO);
            EXPECT_FALSE(fs::exists(landing));
            EXPECT_FALSE(fs::exists(dest / "good.txt")) << "written before the bad member was seen";
        }
    }

#ifdef _WIN32
    // A name in the archive's own code page (no UTF-8 flag), not valid UTF-8: it threw
    // filesystem_error out of the core. (A POSIX path is bytes, so there it is a name.)
    const fs::path ansi = saveDir / "ansi.zip";
    WriteStoredZip(ansi, {{"good.txt", good}, {"spiel\x8e.adf", evil}});
    EXPECT_EQ(api->extract_archive(ansi.string().c_str(), dest.string().c_str()), PKC_E_IO);
#endif

    std::error_code ec;
    EXPECT_TRUE(!fs::exists(dest, ec) || fs::is_empty(dest, ec));
    EXPECT_FALSE(fs::exists(outside, ec));
}

namespace {

// list_archive's answer: its entries ("<bytes> <path>"), sorted, after checking that the list is
// NUL-separated with an empty string at the end and `needed` long.
std::vector<std::string> ListedEntries(const PkcApi* api, const fs::path& archive)
{
    size_t needed = 0;
    EXPECT_EQ(api->list_archive(archive.string().c_str(), nullptr, 0, &needed), PKC_E_BUFFER);
    std::vector<char> buf(needed);
    EXPECT_EQ(api->list_archive(archive.string().c_str(), buf.data(), buf.size(), &needed), PKC_OK)
        << api->last_error();
    EXPECT_EQ(needed, buf.size());
    std::vector<std::string> entries;
    if (buf.size() < 2 || buf.back() != '\0' || buf[buf.size() - 2] != '\0') {
        ADD_FAILURE() << "the list doesn't end with an empty string";
        return entries;
    }
    for (size_t i = 0; buf[i] != '\0'; i += entries.back().size() + 1)
        entries.emplace_back(&buf[i]);
    std::sort(entries.begin(), entries.end());
    return entries;
}

} // namespace

// December review EMU-05 (ABI 1.1): list_archive gives the files extract_archive would write,
// each with its path below the folder and the bytes the archive says it holds (a folder is not a
// file), unpacking nothing; extract_archive_limit writes nothing when the files come to more than
// its budget, in a .zip and in a .7z. A .zip whose one file says it holds 3 GB is listed as that
// and refused under a budget before any of it is unpacked. What extract_archive refuses before
// writing, list_archive refuses too.
TEST_F(NativeCore, ListArchiveAndItsLimitGoByTheSizesTheArchiveGives)
{
    ASSERT_GE(api->size,
              offsetof(PkcApi, extract_archive_limit) + sizeof(api->extract_archive_limit));
    ASSERT_NE(api->list_archive, nullptr);
    ASSERT_NE(api->extract_archive_limit, nullptr);
    EXPECT_GE(api->abi_minor, 1u);

    const std::vector<uint8_t> hi = {'h', 'i'};
    const std::vector<uint8_t> disk(300, 0x5A);
    const std::vector<std::string> listed = {"2 readme.txt", "300 Set/Disk 1.adf"};
    for (const bool sevenZip : {false, true}) {
        SCOPED_TRACE(sevenZip ? "a .7z" : "a .zip");
        const fs::path archive = saveDir / (sevenZip ? "set.7z" : "set.zip");
        if (sevenZip)
            WriteStored7z(archive, {{"readme.txt", hi}, {"Set/Disk 1.adf", disk}});
        else
            WriteStoredZip(archive, {{"readme.txt", hi}, {"Set/", {}}, {"Set/Disk 1.adf", disk}});
        EXPECT_EQ(ListedEntries(api, archive), listed);

        const fs::path dest = saveDir / (sevenZip ? "seven" : "zip");
        EXPECT_EQ(api->extract_archive_limit(archive.string().c_str(), dest.string().c_str(), 301),
                  PKC_E_IO);
        EXPECT_NE(std::string(api->last_error()).find("302 bytes, more than the 301 allowed"),
                  std::string::npos)
            << api->last_error();
        std::error_code ec;
        EXPECT_TRUE(!fs::exists(dest, ec) || fs::is_empty(dest, ec));
        ASSERT_EQ(api->extract_archive_limit(archive.string().c_str(), dest.string().c_str(), 302),
                  PKC_OK)
            << api->last_error();
        EXPECT_EQ(AllBytes(dest / "readme.txt"), hi);
        EXPECT_EQ(AllBytes(dest / "Set" / "Disk 1.adf"), disk);
    }

    // The file's uncompressed size, in its local header (+22) and its central one (+24), says 3 GB.
    const fs::path liar = saveDir / "liar.zip";
    WriteStoredZip(liar, {{"Huge.adf", {'x'}}});
    std::vector<uint8_t> bytes = AllBytes(liar);
    const uint8_t centralSignature[] = {0x50, 0x4B, 0x01, 0x02};
    const auto central = std::search(bytes.begin(), bytes.end(), std::begin(centralSignature),
                                     std::end(centralSignature));
    ASSERT_NE(central, bytes.end());
    for (const size_t at : {size_t(22), size_t(central - bytes.begin()) + 24}) {
        const uint8_t threeGb[] = {0x00, 0x00, 0x00, 0xC0};
        std::copy(std::begin(threeGb), std::end(threeGb), bytes.begin() + at);
    }
    std::ofstream(liar, std::ios::binary)
        .write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
    EXPECT_EQ(ListedEntries(api, liar), std::vector<std::string>{"3221225472 Huge.adf"});
    const fs::path liarOut = saveDir / "liar";
    EXPECT_EQ(api->extract_archive_limit(liar.string().c_str(), liarOut.string().c_str(),
                                         256ull * 1024 * 1024),
              PKC_E_IO);
    std::error_code ec;
    EXPECT_TRUE(!fs::exists(liarOut, ec) || fs::is_empty(liarOut, ec));

    const fs::path bad = saveDir / "bad.zip";
    WriteStoredZip(bad, {{"good.txt", hi}, {"../escape.txt", hi}});
    size_t needed = 0;
    char small[16];
    EXPECT_EQ(api->list_archive(bad.string().c_str(), small, sizeof small, &needed), PKC_E_IO);
    EXPECT_EQ(std::string(api->last_error()).rfind("list_archive: '", 0), 0u) << api->last_error();
    EXPECT_NE(std::string(api->last_error()).find("is outside the folder"), std::string::npos)
        << api->last_error();
    const fs::path lha = saveDir / "set.lha";
    fs::copy_file(saveDir / "set.zip", lha);
    EXPECT_EQ(api->list_archive(lha.string().c_str(), small, sizeof small, &needed), PKC_E_IO);
    EXPECT_EQ(
        api->list_archive((saveDir / "none.zip").string().c_str(), small, sizeof small, &needed),
        PKC_E_IO);
    EXPECT_EQ(api->list_archive(lha.string().c_str(), small, sizeof small, nullptr),
              PKC_E_ARGUMENT);
    EXPECT_EQ(api->extract_archive_limit(lha.string().c_str(), liarOut.string().c_str(), 1024),
              PKC_E_IO);
}

// December review EMU-02: ExtractArchive (the CD Drive window's worker) and IdentifyRom (the
// system-files scan) run on threads of their own, inside the DLL and through m_core. A new machine
// drops the library's image (ReinitCore, here from a hard reset): it waits for such a call to
// leave before the image goes, and the call answers from the image it entered. Only an unload
// waited for ExtractArchive, and IdentifyRom was not counted at all.
TEST(NativeCoreHost, ANewMachineWaitsForAnOffThreadCoreCall)
{
    const std::string corePath = WinuaeCorePath();
    if (corePath.empty())
        GTEST_SKIP() << "PEEKABOO_TEST_WINUAE_CORE is not set";
    const fs::path kick = fs::absolute("emulation") / "kick34005.A500";
    if (!fs::is_regular_file(kick))
        GTEST_SKIP() << "no " << kick.string();
    const fs::path dir = fs::temp_directory_path() / "peekaboo-native-offthread-call";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir);
    const fs::path zip = dir / "set.zip";
    WriteStoredZip(zip, {{"readme.txt", {'h', 'i'}}});

    auto emulator = std::make_unique<adm::AmigaEmulator>();
    emulator->SetMuted(true);
    emulator->SetSystemDirectory(fs::absolute("emulation").string());
    ASSERT_TRUE(emulator->SelectModelPreset(adm::AmigaModel::A500));
    ASSERT_TRUE(emulator->LoadCore(corePath));
    ASSERT_TRUE(emulator->StartEmpty()) << emulator->GetStartError();
    ASSERT_TRUE(emulator->HasRomIdentification());
    ASSERT_TRUE(emulator->HasArchiveExtraction());

    // EMU-05 added ListArchive and ExtractArchiveLimited (core 2.0.6): fenced the same way.
    enum class Call { IdentifyRom, ExtractArchive, ListArchive, ExtractArchiveLimited };
    for (const Call call : {Call::IdentifyRom, Call::ExtractArchive, Call::ListArchive,
                            Call::ExtractArchiveLimited}) {
        SCOPED_TRACE(call == Call::IdentifyRom      ? "IdentifyRom"
                     : call == Call::ExtractArchive ? "ExtractArchive"
                     : call == Call::ListArchive    ? "ListArchive"
                                                    : "ExtractArchiveLimited");
        // The call is held inside, counted in, until the machine has been asked to go.
        std::promise<void> inside;
        std::promise<void> release;
        std::shared_future<void> released = release.get_future().share();
        std::atomic<bool> held{false};
        emulator->SetOffThreadCoreCallHookForTest([&]() {
            if (!held.exchange(true)) {
                inside.set_value();
                released.wait();
            }
        });
        int answer = -2;
        std::thread worker([&]() {
            if (call == Call::ExtractArchive) {
                answer = emulator->ExtractArchive(zip, dir / "out") ? 1 : 0;
            } else if (call == Call::ListArchive) {
                std::vector<adm::pkc::ArchiveFile> files;
                answer = emulator->ListArchive(zip, files) && files.size() == 1 ? 1 : 0;
            } else if (call == Call::ExtractArchiveLimited) {
                answer = emulator->ExtractArchiveLimited(zip, dir / "limited", 1024) ? 1 : 0;
            } else {
                adm::core::RomIdentity id;
                answer = emulator->IdentifyRom(kick, {}, id);
            }
        });
        inside.get_future().wait();
        std::atomic<bool> rebuilt{false};
        std::thread machine([&]() {
            emulator->HardReset();
            rebuilt = true;
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        EXPECT_FALSE(rebuilt.load()) << "the image went while a call was inside it";
        release.set_value();
        worker.join();
        machine.join();
        emulator->SetOffThreadCoreCallHookForTest(nullptr);
        EXPECT_TRUE(rebuilt.load());
        EXPECT_EQ(answer, 1);
        EXPECT_TRUE(emulator->IsGameLoaded()) << emulator->GetStartError();
    }
    // The new image takes calls again.
    adm::core::RomIdentity id;
    EXPECT_EQ(emulator->IdentifyRom(kick, {}, id), 1);
    EXPECT_TRUE(fs::exists(dir / "out" / "readme.txt", ec));
    EXPECT_TRUE(fs::exists(dir / "limited" / "readme.txt", ec));
    emulator->UnloadCore();
    EXPECT_FALSE(emulator->HasRomIdentification());
    EXPECT_EQ(emulator->IdentifyRom(kick, {}, id), -1);
    fs::remove_all(dir, ec);
}

// TheServicesAnswerAsPuaesDo compared the fork's identify_rom and extract_archive with the PuAE
// adapter's through the factory (part C), every file in emulation/ and PEEKABOO_TEST_ARCHIVES'
// archives. PuAE went at the phase 5 cutover; the services keep their own cases above.

// Part E of the services run: a CD32, and its disc in CD0 as PuAE's adm_cd_* give it: out at
// once, in again after WinUAE's three-second delay. PEEKABOO_TEST_CD32_CUE names a disc (a .cue).
TEST_F(NativeCore, TheCd32TakesItsDiscOutAndBackIn)
{
    const char* cue = std::getenv("PEEKABOO_TEST_CD32_CUE");
    if (!cue || !fs::is_regular_file(cue))
        GTEST_SKIP() << "PEEKABOO_TEST_CD32_CUE is not set";
    PkcCaps caps{};
    caps.size = sizeof(caps);
    ASSERT_EQ(api->get_caps(core, &caps), PKC_OK);
    EXPECT_NE(caps.media_mask & (1u << PKC_MEDIA_CD0), 0u);

    pkc::NativeMachine machine;
    machine.modelId = "CD32";
    machine.kickstartPath = (romDir / "kick40060.CD32").string();
    machine.extendedRomPath = (romDir / "kick40060.CD32.ext").string();
    machine.flashPath = (saveDir / "cd32.nvr").string();
    machine.chipMemory = "4";
    machine.uaeText = std::string("cdimage0=\"") + fs::path(cue).generic_string() + "\",\n";
    std::string unmapped;
    const std::string text = pkc::NativeMachineLines(machine, &unmapped);
    EXPECT_EQ(unmapped, "");
    ASSERT_EQ(api->configure(core, text.c_str()), PKC_OK) << api->last_error();
    RunFrames(300);

    const auto get = [&] {
        PkcMediaInfo info{};
        info.size = sizeof(info);
        EXPECT_EQ(api->media_get(core, PKC_MEDIA_CD0, &info), PKC_OK) << api->last_error();
        return info;
    };
    PkcMediaInfo info = get();
    EXPECT_EQ(info.slot_present, 1u);
    EXPECT_EQ(info.present, 1u);
    EXPECT_NE(std::string(info.path).find("Chuck Rock"), std::string::npos) << info.path;
    const std::string inserted = info.path;

    ASSERT_EQ(api->media_eject(core, PKC_MEDIA_CD0), PKC_OK) << api->last_error();
    RunFrames(5);
    info = get();
    EXPECT_EQ(info.present, 0u) << info.path;

    PkcMediaRequest request{};
    request.size = sizeof(request);
    request.path = cue;
    ASSERT_EQ(api->media_insert(core, PKC_MEDIA_CD0, &request), PKC_OK) << api->last_error();
    RunFrames(5);
    EXPECT_EQ(get().present, 0u); // WinUAE puts it in three seconds after the old one came out
    RunFrames(200);
    info = get();
    EXPECT_EQ(info.present, 1u);
    EXPECT_NE(std::string(info.path).find("Chuck Rock"), std::string::npos) << info.path;

    request.path = "";
    EXPECT_EQ(api->media_insert(core, PKC_MEDIA_CD0, &request), PKC_E_ARGUMENT);
    EXPECT_EQ(api->media_set_flags(core, PKC_MEDIA_CD0, 0), PKC_E_UNSUPPORTED);
    const PkcStop stop = RunFrames(600);
    EXPECT_GE(stop.frame, 1100u);
}

// Part C through the host: the settings' ROM list (KickstartRoms::Scan, what the System Files
// page shows) with the core loaded. It named the same ROMs as with PuAE loaded at the cutover.
TEST(NativeCoreHost, TheSettingsRomListNamesTheRoms)
{
    const std::string corePath = WinuaeCorePath();
    if (corePath.empty())
        GTEST_SKIP() << "PEEKABOO_TEST_WINUAE_CORE is not set";
    const fs::path romDir = fs::absolute("emulation");
    const auto scan = [&](const std::string& core) {
        auto emulator = std::make_unique<adm::AmigaEmulator>();
        emulator->SetMuted(true);
        emulator->SetSystemDirectory(romDir.string());
        EXPECT_TRUE(emulator->LoadCore(core)) << core;
        EXPECT_TRUE(adm::core::KickstartRoms::Available(*emulator)) << core;
        std::vector<std::string> out;
        for (const auto& rom : adm::core::KickstartRoms::Scan(*emulator, romDir))
            out.push_back(rom.path.filename().string() + ": " + rom.DisplayName() + " | " +
                          rom.VersionLabel() + " | " + rom.DetailLine());
        return out;
    };
    const auto roms = scan(corePath);
    EXPECT_GE(roms.size(), 10u);
    std::string all;
    for (const auto& line : roms)
        all += line + "\n";
    // The A500's ROM, which every machine test boots, as PuAE's list named it.
    const std::string a500 = "kick34005.A500: KS ROM v1.3 (A500,A1000,A2000) | Kickstart 1.3 (rev "
                             "34.5) | 256 KB, CRC C4F0F55F, A500/A1000/A2000";
    EXPECT_NE(std::find(roms.begin(), roms.end(), a500), roms.end()) << all;
    if (const char* out = std::getenv("PEEKABOO_TEST_ROMLIST_TXT"))
        std::ofstream(out) << all;
}

// F29 (a): a native core has no WHDLoad payload; the host installs Peekaboo's own (whdload/ in
// the working directory) into the folders PuAE's export uses: <save>/WHDLoad, <save>/WHDSaves and
// <system>/WHDLoad.prefs.
TEST(NativeCoreHost, TheHostInstallsWhdloadForANativeCore)
{
    const std::string corePath = WinuaeCorePath();
    if (corePath.empty())
        GTEST_SKIP() << "PEEKABOO_TEST_WINUAE_CORE is not set";
    if (adm::core::WhdloadInstall::FindPayloadDirectory().empty())
        GTEST_SKIP() << "no whdload/ in " << fs::current_path();
    const fs::path system = fs::temp_directory_path() / "peekaboo_nativecore_whdload_system";
    std::error_code ec;
    fs::remove_all(system, ec);
    fs::create_directories(system);
    auto emulator = std::make_unique<adm::AmigaEmulator>();
    emulator->SetMuted(true);
    emulator->SetSystemDirectory(system.string());
    EXPECT_FALSE(emulator->HasWhdloadSupport());
    ASSERT_TRUE(emulator->LoadCore(corePath));
    EXPECT_TRUE(emulator->HasWhdloadSupport());
    adm::AmigaEmulator::WhdloadPayload payload;
    std::string error;
    ASSERT_TRUE(emulator->PrepareWhdloadPayload(true, true, 2, 1, payload, error)) << error;
    EXPECT_EQ(fs::weakly_canonical(payload.whdloadDirectory),
              fs::weakly_canonical(fs::path(emulator->GetSaveDirectory()) / "WHDLoad"));
    EXPECT_TRUE(fs::is_regular_file(payload.whdloadDirectory / "C" / "WHDLoad"));
    EXPECT_TRUE(fs::is_directory(payload.whdloadDirectory / "L"));
    EXPECT_TRUE(fs::is_directory(payload.savesDirectory));
    std::ifstream prefs(system / "WHDLoad.prefs", std::ios::binary);
    const std::string text((std::istreambuf_iterator<char>(prefs)), {});
    EXPECT_NE(text.find("\nSplashDelay=200\n"), std::string::npos);
    emulator->UnloadCore();
    emulator.reset();
    fs::remove_all(system, ec);
}

// F28's question, headless: Workbench 1.3 to frame 4500 with the frame-start capture armed
// from frame PEEKABOO_F28_ARM (-1: never), as the app arms it when its MCP server is up. The
// picture's hash and the free-memory longword go to stdout for a script to compare.
// PEEKABOO_F28_DISK names the disk; a copy is booted.
TEST_F(NativeCore, F28WorkbenchWithTheCaptureArmed)
{
    const char* disk = std::getenv("PEEKABOO_F28_DISK");
    const char* armText = std::getenv("PEEKABOO_F28_ARM");
    if (!disk || !armText)
        GTEST_SKIP() << "PEEKABOO_F28_DISK and PEEKABOO_F28_ARM are not set";
    const fs::path copy = saveDir / "wb13.adf";
    // A read-only disk's copy is read-only too, and the folder is named by the PID, which comes
    // round again: an earlier run's copy has to be made writable to be replaced.
    std::error_code ec;
    fs::permissions(copy, fs::perms::owner_write, fs::perm_options::add, ec);
    fs::copy_file(disk, copy, fs::copy_options::overwrite_existing);
    fs::permissions(copy, fs::perms::owner_write, fs::perm_options::add, ec);
    const long arm = std::strtol(armText, nullptr, 10);
    const uint64_t total = std::getenv("PEEKABOO_F28_FRAMES")
                               ? std::strtoull(std::getenv("PEEKABOO_F28_FRAMES"), nullptr, 10)
                               : 4500;
    ASSERT_EQ(api->configure(core, A500Text(copy.generic_string()).c_str()), PKC_OK)
        << api->last_error();
    uint64_t done = 0;
    if (arm >= 0) {
        if (arm > 0)
            done = RunFrames(uint64_t(arm)).frame;
        ASSERT_EQ(api->knob_set(core, PKC_KNOB_STATE_CAPTURE, 0, 1), PKC_OK) << api->last_error();
    }
    // In steps of one frame, as the app runs it; a frame-start state read each frame, as frame
    // history and the timeline read it.
    while (done < total)
        done = RunFrames(1).frame;
    PkcFrame frame{};
    frame.size = sizeof(frame);
    ASSERT_EQ(api->get_frame(core, &frame), PKC_OK) << api->last_error();
    uint64_t hash = 1469598103934665603ull;
    for (uint32_t y = 0; y < frame.height; ++y) {
        const auto* row = static_cast<const uint8_t*>(frame.pixels) + size_t(y) * frame.pitch;
        for (uint32_t x = 0; x < std::min<uint32_t>(frame.width * 4, frame.pitch); ++x)
            hash = (hash ^ row[x]) * 1099511628211ull;
    }
    if (const char* raw = std::getenv("PEEKABOO_F28_RAW")) {
        std::ofstream out(raw, std::ios::binary);
        const uint32_t dims[3] = {frame.width, frame.height, frame.pitch};
        out.write(reinterpret_cast<const char*>(dims), sizeof(dims));
        out.write(static_cast<const char*>(frame.pixels),
                  std::streamsize(size_t(frame.pitch) * frame.height));
    }
    std::printf("F28 arm=%ld frame=%llu hash=%016llx\n", arm, static_cast<unsigned long long>(done),
                static_cast<unsigned long long>(hash));
}

namespace {

// tests/native/picture_probe.s: one bitplane of a pattern no two rows share, in the display
// window `params` gives (DIWSTRT, DIWSTOP, DDFSTRT, DDFSTOP, BPLCON0, BPL1MOD: the code's last
// twelve bytes).
fs::path PictureProbeDisk(const fs::path& path, const std::array<uint16_t, 6>& params)
{
    static const uint8_t code[] = {
#include "native/picture_probe.inc"
    };
    std::vector<uint8_t> bytes(std::begin(code), std::end(code));
    const size_t at = bytes.size() - 12;
    for (size_t i = 0; i < params.size(); ++i) {
        bytes[at + 2 * i] = uint8_t(params[i] >> 8);
        bytes[at + 2 * i + 1] = uint8_t(params[i]);
    }
    return BootBlockDisk(path, bytes.data(), bytes.size());
}

// The picture's colours alone (FNV-1a over R, G, B a pixel, from the standard offset basis), as
// a PNG of it would give them.
uint64_t RgbHash(const PkcFrame& frame)
{
    uint64_t hash = 14695981039346656037ull;
    for (uint32_t y = 0; y < frame.height; ++y) {
        const auto* row = static_cast<const uint8_t*>(frame.pixels) + size_t(y) * frame.pitch;
        for (uint32_t x = 0; x < frame.width; ++x) {
            uint32_t p = 0;
            std::memcpy(&p, row + size_t(x) * 4, 4);
            for (const uint8_t v : {uint8_t(p >> 16), uint8_t(p >> 8), uint8_t(p)})
                hash = (hash ^ v) * 1099511628211ull;
        }
    }
    return hash;
}

struct Picture
{
    uint32_t width = 0, height = 0;
    int cropX = 0, cropY = 0, leftBorder = 0, firstLine = 0;
    uint64_t rgb = 0;
    uint32_t corner = 0; // the top left pixel, as XRGB8888
};

Picture ThePicture(const PkcApi* api, PkcCore* core)
{
    Picture out;
    PkcFrame frame{};
    frame.size = sizeof(frame);
    EXPECT_EQ(api->get_frame(core, &frame), PKC_OK) << api->last_error();
    out.width = frame.width;
    out.height = frame.height;
    out.rgb = RgbHash(frame);
    if (frame.pixels && frame.width && frame.height) {
        std::memcpy(&out.corner, frame.pixels, 4);
        if (const char* raw = std::getenv("PEEKABOO_PICTURE_RAW")) {
            std::ofstream dump(raw, std::ios::binary);
            const uint32_t dims[3] = {frame.width, frame.height, frame.pitch};
            dump.write(reinterpret_cast<const char*>(dims), sizeof(dims));
            dump.write(static_cast<const char*>(frame.pixels),
                       std::streamsize(size_t(frame.pitch) * frame.height));
        }
    }
    PkcDisplayGeometry g{};
    size_t needed = 0;
    EXPECT_EQ(api->get_snapshot(core, PKC_SNAP_DISPLAY_GEOMETRY, 0, &g, sizeof(g), &needed), PKC_OK)
        << api->last_error();
    out.cropX = g.crop_x;
    out.cropY = g.crop_y;
    out.leftBorder = g.visible_left_border;
    out.firstLine = g.frame_y_adjust;
    return out;
}

} // namespace

// Night run part D (Q5): the crop, the centring and the auto resolutions are PuAE's. The probe's
// pictures are pinned to PuAE's own: each hash is of PuAE's screenshot of the same disk with the
// same options (night/d/pictrial.py), so a match is the same pixels.
TEST_F(NativeCore, TheCropAndTheCentringArePuaes)
{
    pkc::NativeMachine machine;
    machine.modelId = "A500";
    machine.kickstartPath = (romDir / "kick34005.A500").string();
    machine.chipMemory = "1";
    machine.slowMemory = "2";
    machine.fastMemory = "0";
    // PAL lores 320 x 256 from $2c81.
    machine.df0 =
        PictureProbeDisk(saveDir / "picture.adf", {0x2c81, 0x2cc1, 0x0038, 0x00d0, 0x1200, 0x0000})
            .string();
    machine.picture.crop = "auto";
    ASSERT_EQ(api->configure(core, pkc::NativeMachineLines(machine).c_str()), PKC_OK)
        << api->last_error();
    PkcCaps caps{};
    caps.size = sizeof(caps);
    ASSERT_EQ(api->get_caps(core, &caps), PKC_OK);
    EXPECT_NE(caps.event_mask & (1u << PKC_EVENT_GEOMETRY), 0u);
    RunFrames(700);
    // Auto: the display window, centred (PuAE: 640 x 256 at 40, 18 of its 720 x 287 canvas).
    Picture p = ThePicture(api, core);
    EXPECT_EQ(p.width, 640u);
    EXPECT_EQ(p.height, 256u);
    EXPECT_EQ(p.cropX, 40);
    EXPECT_EQ(p.cropY, 18);
    EXPECT_EQ(p.leftBorder, 218);
    EXPECT_EQ(p.firstLine, 26);
    EXPECT_EQ(p.corner & 0xFFFFFFu, 0x112233u); // COLOR00 $123
    EXPECT_EQ(p.rgb, 0x644d67c637ae050bull);
    // The host heard the shape change.
    bool told = false;
    PkcEvent events[64];
    for (size_t n; (n = api->poll_events(core, events, 64)) > 0;)
        for (size_t i = 0; i < n; ++i)
            if (events[i].kind == PKC_EVENT_GEOMETRY && events[i].x == 640 && events[i].y == 256)
                told = true;
    EXPECT_TRUE(told);

    // Live, as PuAE takes its options: medium, moved by hand.
    PkcApplyResult result{};
    result.size = sizeof(result);
    ASSERT_EQ(api->apply_config(core,
                                "peekaboo.picture.crop=medium\n"
                                "peekaboo.picture.horizontal_pos=10\n"
                                "peekaboo.picture.vertical_pos=5\n",
                                &result),
              PKC_OK)
        << api->last_error();
    RunFrames(10);
    p = ThePicture(api, core);
    EXPECT_EQ(p.width, 640u);
    EXPECT_EQ(p.height, 240u);
    EXPECT_EQ(p.cropX, 0);
    EXPECT_EQ(p.cropY, 5);
    EXPECT_EQ(p.leftBorder, 198);
    EXPECT_EQ(p.rgb, 0x6698ed4691322d39ull);

    // A value PuAE doesn't have is refused, and nothing changes.
    EXPECT_EQ(api->apply_config(core, "peekaboo.picture.crop=sideways\n", &result), PKC_E_CONFIG);
    RunFrames(2);
    EXPECT_EQ(ThePicture(api, core).rgb, 0x6698ed4691322d39ull);
}

// An interlaced screen: line-doubled by the auto line mode, cropped to medium.
TEST_F(NativeCore, ALacedScreenIsDoubledAndCroppedAsPuaesIs)
{
    pkc::NativeMachine machine;
    machine.modelId = "A500";
    machine.kickstartPath = (romDir / "kick34005.A500").string();
    machine.chipMemory = "1";
    machine.slowMemory = "2";
    machine.fastMemory = "0";
    // PAL hires laced, 640 x 512 from $2c81.
    machine.df0 =
        PictureProbeDisk(saveDir / "lace.adf", {0x2c81, 0x2cc1, 0x0038, 0x00d0, 0x9204, 0x0000})
            .string();
    machine.picture.crop = "medium";
    ASSERT_EQ(api->configure(core, pkc::NativeMachineLines(machine).c_str()), PKC_OK)
        << api->last_error();
    RunFrames(700);
    const Picture p = ThePicture(api, core);
    EXPECT_EQ(p.width, 640u);
    EXPECT_EQ(p.height, 480u);
    EXPECT_EQ(p.cropX, 40);
    EXPECT_EQ(p.cropY, 50);
    EXPECT_EQ(p.rgb, 0x83e27af599b69269ull);
}

namespace {

// tests/native/input_probe.s: at each vertical blank it stores POT0DAT, POT1DAT, JOY0DAT,
// JOY1DAT, CIA-A's PRA, POTGOR and the beam (the light pen's latch once the pen has fired) at
// $100-$10F, and counts the frames at $110.
fs::path InputProbeDisk(const fs::path& path)
{
    static const uint8_t code[] = {
#include "native/input_probe.inc"
    };
    return BootBlockDisk(path, code, sizeof(code));
}

// What the probe stored: POT1DAT, JOY1DAT, POTGOR, VHPOSR (0 = not compared) and CIA-A's PRA.
struct ProbeWords
{
    uint16_t pot1 = 0, joy1 = 0, potgor = 0, vhpos = 0;
    uint8_t ciaa = 0xFC;
};

// One step: what port 1 holds, then the words the probe stores four frames later.
struct InputStep
{
    const char* name = "";
    uint32_t joy = 0; // PKC_JOY_*
    bool stick = false;
    int stickX = 0, stickY = 0; // libretro's values: set_analog's -1 .. 1 by AnalogAxisFromUnit
    int penX = -1, penY = 0;    // a pixel of the 720x287 picture; -1 = no pen
    bool trigger = false;
    ProbeWords want;
};

InputStep Buttons(const char* name, uint32_t joy, ProbeWords want)
{
    InputStep s;
    s.name = name;
    s.joy = joy;
    s.want = want;
    return s;
}

InputStep Stick(const char* name, int x, int y, uint32_t joy, ProbeWords want)
{
    InputStep s = Buttons(name, joy, want);
    s.stick = true;
    s.stickX = x;
    s.stickY = y;
    return s;
}

InputStep Pen(const char* name, int x, int y, bool trigger, ProbeWords want)
{
    InputStep s = Buttons(name, 0, want);
    s.penX = x;
    s.penY = y;
    s.trigger = trigger;
    return s;
}

} // namespace

// Night run part E (Q6): what is in port 1, as tests/native/input_probe.s reads it. The words
// are PuAE's for the same input from a boot, step for step: peekaboo-headless with the bundled
// PuAE core and MCP set_analog / set_joystick / set_lightpen, four frames a step from frame 400
// (night/e/inputtrial.py). The stick goes through PuAE's deadzone as the host sends it. Not
// compared: the beam read just before the vertical blank (WinUAE raises VERTB a few cycles later
// than PuAE).
class NativeCoreInput : public NativeCore
{
protected:
    void Run(const char* device, const std::vector<InputStep>& steps)
    {
        ASSERT_EQ(
            api->apply_config(
                core, (std::string("peekaboo.port.1.device=") + device + "\n").c_str(), nullptr),
            PKC_OK)
            << api->last_error();
        const fs::path disk = InputProbeDisk(saveDir / "input.adf");
        ASSERT_EQ(api->configure(core, A500Text(disk.generic_string()).c_str()), PKC_OK)
            << api->last_error();
        auto peek = [&](uint32_t addr) {
            uint8_t b[2] = {};
            EXPECT_EQ(api->read_memory(core, PKC_SPACE_CPU, addr, b, 2, 0), PKC_OK);
            return uint16_t((b[0] << 8) | b[1]);
        };
        RunFrames(400);
        ASSERT_NE(peek(0x112), 0) << "the probe never ran";
        PkcFrame frame{};
        frame.size = sizeof(frame);
        ASSERT_EQ(api->get_frame(core, &frame), PKC_OK) << api->last_error();
        ASSERT_EQ(frame.width, 720u);
        ASSERT_EQ(frame.height, 287u);
        for (const InputStep& step : steps) {
            SCOPED_TRACE(step.name);
            std::vector<PkcInput> in;
            auto add = [&](uint32_t kind) -> PkcInput& {
                in.emplace_back();
                in.back().size = sizeof(PkcInput);
                in.back().kind = kind;
                in.back().port = 1;
                return in.back();
            };
            add(PKC_INPUT_JOYSTICK).buttons = step.joy;
            if (step.stick) {
                const adm::core::AnalogPots pots =
                    adm::core::PuaeAnalogDeadzone(step.stickX, step.stickY, 20);
                if (pots.sendX)
                    add(PKC_INPUT_ANALOG).value = pots.x;
                if (pots.sendY) {
                    PkcInput& e = add(PKC_INPUT_ANALOG);
                    e.code = 1;
                    e.value = pots.y;
                }
            }
            if (step.penX >= 0) {
                PkcInput& e = add(PKC_INPUT_LIGHTPEN);
                e.code = 1;
                e.x = step.penX;
                e.y = step.penY;
                e.dx = 720;
                e.dy = 287;
                e.buttons = step.trigger ? 1u : 0u;
            }
            ASSERT_EQ(api->push_input(core, in.data(), in.size()), PKC_OK) << api->last_error();
            RunFrames(4);
            EXPECT_EQ(peek(0x102), step.want.pot1) << std::hex << "POT1DAT";
            EXPECT_EQ(peek(0x106), step.want.joy1) << std::hex << "JOY1DAT";
            EXPECT_EQ(peek(0x108) >> 8, step.want.ciaa) << std::hex << "CIA-A PRA";
            EXPECT_EQ(peek(0x10A), step.want.potgor) << std::hex << "POTGOR";
            if (step.want.vhpos)
                EXPECT_EQ(peek(0x10E), step.want.vhpos) << std::hex << "VHPOSR (the latch)";
        }
    }
};

// The stick charges the pots at PuAE's scale (multiplier 100, offset 0); a stick in the deadzone
// or an axis at 0 leaves the count where it was. Fire 1 and 2 are the left and right lines.
// Port 1's pin 9 is pulled up as PuAE has it (POTGOR bit 14 once the count is past 100).
TEST_F(NativeCoreInput, TheAnalogStickReadsAsOnPuae)
{
    Run("analog", {
                      Buttons("centred", 0, {0x8080, 0x0000, 0x5500}),
                      Stick("right", 32767, 0, 0, {0xE380, 0x0000, 0x5500}),
                      Stick("left", -32767, 0, 0, {0x1D80, 0x0000, 0x5500}),
                      Stick("half down", 0, 16384, 0, {0x1D86, 0x0000, 0x5500}),
                      Stick("diagonal", 22937, -22937, 0, {0xB64A, 0x0000, 0x4500}),
                      Stick("in the deadzone", 3277, 1638, 0, {0xB64A, 0x0000, 0x4500}),
                      Stick("0.3 right", 9830, 0, 0, {0x804A, 0x0000, 0x4500}),
                      Stick("0.6, 0.25", 19660, 8192, 0, {0x9C80, 0x0000, 0x5500}),
                      Stick("fire 1: left", 19660, 8192, PKC_JOY_FIRE1, {0x9C80, 0xFF00, 0x5500}),
                      Stick("fire 2: right", 19660, 8192, PKC_JOY_FIRE2, {0x9C80, 0x00FF, 0x5500}),
                      Stick("let go", 0, 0, 0, {0x9C80, 0x0000, 0x5500}),
                  });
}

// A joystick's second button line is pulled up as PuAE has it, and two directions at once step
// JOY1DAT's counter as PuAE's order (up / down first) does.
TEST_F(NativeCoreInput, AJoysticksLinesReadAsOnPuae)
{
    const uint32_t kDownRight = PKC_JOY_DOWN | PKC_JOY_RIGHT;
    Run("joystick",
        {
            Buttons("at rest", 0, {0x0131, 0x0000, 0x4500}),
            Buttons("fire", PKC_JOY_FIRE1, {0x0131, 0x0000, 0x4500, 0, 0x7C}),
            Buttons("fire 2", PKC_JOY_FIRE2, {0x3131, 0x0000, 0x0500}),
            Buttons("down, right", PKC_JOY_FIRE2 | kDownRight, {0x3131, 0x0002, 0x0500}),
            Buttons("let go", 0, {0x0131, 0x0004, 0x4500}),
        });
}

namespace {

// Where PuAE latches the pen across the picture: the pixel's line + 1, and past about x 580 on
// the line after with an hpos past the line's end.
std::vector<InputStep> PenSteps(ProbeWords pulled, ProbeWords released)
{
    return {
        Pen("centre", 360, 143, false, {0x0131, 0x0000, 0x5500, 0xAAAE}),
        Pen("100,50", 100, 50, false, {0x0131, 0x0000, 0x5500, 0x4D6D}),
        Pen("101,50", 101, 50, false, {0x0131, 0x0000, 0x5500, 0x4D6D}),
        Pen("102,51", 102, 51, false, {0x0131, 0x0000, 0x5500, 0x4E6E}),
        Pen("103,52", 103, 52, false, {0x0131, 0x0000, 0x5500, 0x4F6E}),
        Pen("10,250", 10, 250, false, {0x0131, 0x0000, 0x5500, 0x1557}),
        Pen("the corner", 0, 0, false, {0x0131, 0x0000, 0x5500, 0x1B55}),
        Pen("580,100", 580, 100, false, {0x0131, 0x0000, 0x5500, 0x80E5}),
        Pen("700,20", 700, 20, false, {0x0131, 0x0000, 0x5500, 0x3103}),
        Pen("pulled", 300, 200, true, pulled),
        Pen("released", 300, 200, false, released),
    };
}

} // namespace

// The light pen's switch is port 1's pin 5 (POTGOR bit 12). After the trigger, POT1DAT is the
// fork's own: PuAE's trigger is a mouse button, which makes port 1 a mouse port from then on
// (POT1DAT 0A31, then 0A0A).
TEST_F(NativeCoreInput, TheLightPenLatchesAsOnPuae)
{
    Run("lightpen", PenSteps({0x0131, 0x0000, 0x4500, 0xE39F}, {0x0131, 0x0000, 0x5500, 0xE39F}));
}

// The gun's trigger is port 1's left line. Once it's released JOY1DAT is the fork's own: PuAE
// leaves its counter at 8700, still reading left, and port 1 a mouse port (POT1DAT 0A0A).
TEST_F(NativeCoreInput, TheLightgunLatchesAsOnPuae)
{
    Run("lightgun", PenSteps({0x0131, 0xFF00, 0x5500, 0xE39F}, {0x0131, 0x0000, 0x5500, 0xE39F}));
}

namespace {

fs::path RegsProbeDisk(const fs::path& path)
{
    static const uint8_t code[] = {
#include "native/regs_probe.inc"
    };
    return BootBlockDisk(path, code, sizeof(code));
}

} // namespace

// Phase 2 group 1 through the API itself: tests/native/regs_probe.s loops with known registers,
// set_register changes one of them and a custom register, and the snapshots and the custom peek
// read them back. (CoreDebuggerBasicsTest.cpp compares the snapshots with PuAE's.)
TEST_F(NativeCore, SetRegisterChangesWhatTheSnapshotsRead)
{
    const fs::path disk = RegsProbeDisk(saveDir / "regs.adf");
    ASSERT_EQ(api->configure(core, A500Text(disk.generic_string()).c_str()), PKC_OK)
        << api->last_error();
    PkcCaps caps{};
    caps.size = sizeof(caps);
    ASSERT_EQ(api->get_caps(core, &caps), PKC_OK);
    for (uint32_t kind : {PKC_SNAP_CPU, PKC_SNAP_CPU_EXT, PKC_SNAP_CIA, PKC_SNAP_CUSTOM,
                          PKC_SNAP_BEAM, PKC_SNAP_MACHINE})
        EXPECT_TRUE(caps.snapshot_mask & (uint64_t(1) << kind)) << kind;
    EXPECT_TRUE(caps.space_mask & (1u << PKC_SPACE_CUSTOM));
    EXPECT_TRUE(caps.flags & PKC_CAP_DEBUG_COMMAND);
    EXPECT_TRUE(caps.flags & PKC_CAP_ASSEMBLE);

    auto cpu = [&] {
        PkcCpuState s{};
        size_t needed = 0;
        EXPECT_EQ(api->get_snapshot(core, PKC_SNAP_CPU, 0, &s, sizeof(s), &needed), PKC_OK)
            << api->last_error();
        return s;
    };
    PkcCpuState s{};
    for (int i = 0; i < 32 && !(s.d[0] == 0xDD000000u && s.pc == s.d[7]); ++i) {
        RunFrames(25);
        s = cpu();
    }
    ASSERT_EQ(s.d[0], 0xDD000000u) << "the probe never reached its loop";
    ASSERT_EQ(s.pc, s.d[7]);

    // A data register, then the loop's next frame leaves it as written.
    ASSERT_EQ(api->set_register(core, PKC_REG_CPU, 3, 0xCAFEBABEu), PKC_OK) << api->last_error();
    EXPECT_EQ(cpu().d[3], 0xCAFEBABEu);
    RunFrames(1);
    EXPECT_EQ(cpu().d[3], 0xCAFEBABEu);
    EXPECT_EQ(cpu().pc, s.pc);
    EXPECT_EQ(api->set_register(core, PKC_REG_CPU, 99, 0), PKC_E_ARGUMENT);

    // A custom register: written through its handler, so the write shadow has it.
    ASSERT_EQ(api->set_register(core, PKC_REG_CUSTOM, 0x180, 0x0456), PKC_OK) << api->last_error();
    uint16_t shadow[256] = {};
    size_t needed = 0;
    ASSERT_EQ(api->get_snapshot(core, PKC_SNAP_CUSTOM, 0, shadow, sizeof(shadow), &needed), PKC_OK);
    EXPECT_EQ(needed, sizeof(shadow));
    EXPECT_EQ(shadow[0x180 / 2], 0x0456);
    EXPECT_EQ(shadow[0x09A / 2], 0x7FFF) << "INTENA as written";

    // The peek: INTENAR (everything off), and a register with no peek.
    uint8_t word[2] = {0xFF, 0xFF};
    EXPECT_EQ(api->read_memory(core, PKC_SPACE_CUSTOM, 0x01C, word, 2, PKC_MEM_PEEK), PKC_OK);
    EXPECT_EQ(word[0] << 8 | word[1], 0);
    EXPECT_EQ(api->read_memory(core, PKC_SPACE_CUSTOM, 0x180, word, 2, PKC_MEM_PEEK),
              PKC_E_NOT_FOUND);

    // CIA-B as the probe left it; reading it twice changes nothing.
    for (int i = 0; i < 2; ++i) {
        PkcCiaState cia{};
        ASSERT_EQ(api->get_snapshot(core, PKC_SNAP_CIA, 1, &cia, sizeof(cia), &needed), PKC_OK);
        EXPECT_EQ(cia.talo | cia.tahi << 8, 0x1234);
        EXPECT_EQ(cia.tblo | cia.tbhi << 8, 0x5678);
    }
    PkcCiaState none{};
    EXPECT_EQ(api->get_snapshot(core, PKC_SNAP_CIA, 2, &none, sizeof(none), &needed),
              PKC_E_ARGUMENT);

    PkcMachine machine{};
    ASSERT_EQ(api->get_snapshot(core, PKC_SNAP_MACHINE, 0, &machine, sizeof(machine), &needed),
              PKC_OK);
    EXPECT_EQ(machine.cpu_model, 68000);
    PkcBeam beam{};
    ASSERT_EQ(api->get_snapshot(core, PKC_SNAP_BEAM, 0, &beam, sizeof(beam), &needed), PKC_OK);
    EXPECT_LT(beam.vpos, 320);

    // The disassembler and the assembler round-trip ADDQ.W #1,D5.
    uint16_t words[4] = {};
    size_t count = 0;
    ASSERT_EQ(api->assemble(core, s.pc, "addq.w #1,d5", words, 4, &count), PKC_OK);
    ASSERT_EQ(count, 1u);
    EXPECT_EQ(words[0], 0x5245);
    EXPECT_EQ(api->assemble(core, s.pc, "xyzzy d0", words, 4, &count), PKC_E_PARSE);
    PkcDisasmLine line{};
    uint32_t written = 0;
    ASSERT_EQ(api->disassemble(core, s.pc, 1, &line, &written), PKC_OK);
    EXPECT_EQ(written, 1u);
    EXPECT_EQ(line.length, 2u);
    EXPECT_EQ(std::string(line.text).substr(0, 5), "BRA.B") << line.text;

    // The console: WinUAE 6.1's text (Q6).
    char out[4096] = {};
    ASSERT_EQ(api->debug_command(core, "r", out, sizeof(out), &needed), PKC_OK);
    EXPECT_NE(std::string(out).find("CAFEBABE"), std::string::npos) << out;
}

namespace {

// A boot block in user mode that asks for a level 1 interrupt over and over. The handler counts
// its calls at $60004, and at $60000 the ones whose stacked SR has the supervisor bit.
fs::path InterruptStormDisk(const fs::path& path)
{
    const uint8_t code[] = {
        0x41, 0xFA, 0x00, 0x3C,                         // lea handler(pc),a0
        0x21, 0xC8, 0x00, 0x64,                         // move.l a0,$64.w
        0x33, 0xFC, 0x7F, 0xFF, 0x00, 0xDF, 0xF0, 0x9A, // INTENA: all off
        0x33, 0xFC, 0x7F, 0xFF, 0x00, 0xDF, 0xF0, 0x9C, // INTREQ: all clear
        0x42, 0xB9, 0x00, 0x06, 0x00, 0x00,             // clr.l $60000
        0x42, 0xB9, 0x00, 0x06, 0x00, 0x04,             // clr.l $60004
        0x33, 0xFC, 0xC0, 0x04, 0x00, 0xDF, 0xF0, 0x9A, // INTENA: SOFT on
        0x33, 0xFC, 0x80, 0x04, 0x00, 0xDF, 0xF0, 0x9C, // loop: INTREQ: SOFT
        0x4E, 0x71, 0x4E, 0x71, 0x4E, 0x71, 0x4E, 0x71, // nop x 4
        0x60, 0xEE,                                     // bra.s loop
        0x33, 0xFC, 0x00, 0x04, 0x00, 0xDF, 0xF0, 0x9C, // handler: INTREQ: SOFT clear
        0x52, 0xB9, 0x00, 0x06, 0x00, 0x04,             // addq.l #1,$60004
        0x08, 0x17, 0x00, 0x05,                         // btst #5,(sp)
        0x67, 0x06,                                     // beq.s ok
        0x52, 0xB9, 0x00, 0x06, 0x00, 0x00,             // addq.l #1,$60000
        0x4E, 0x73,                                     // ok: rte
    };
    return BootBlockDisk(path, code, sizeof(code));
}

} // namespace

// What the host asks at each frame's end; a library image builds one machine, so one a test.
class NativeCoreAsked : public NativeCore, public ::testing::WithParamInterface<const char*>
{
protected:
    void Ask(const std::string& what)
    {
        size_t needed = 0;
        PkcCpuState cpu{};
        PkcCpuExtState ext{};
        char out[4096];
        PkcStatus status = PKC_OK;
        if (what == "Registers")
            status = api->get_snapshot(core, PKC_SNAP_CPU, 0, &cpu, sizeof(cpu), &needed);
        else if (what == "ExtendedRegisters")
            status = api->get_snapshot(core, PKC_SNAP_CPU_EXT, 0, &ext, sizeof(ext), &needed);
        else if (what == "RegisterWrite")
            status = api->set_register(core, PKC_REG_CPU, 7, 0xCAFEBABEu);
        else if (what == "ConsoleR")
            status = api->debug_command(core, "r", out, sizeof(out), &needed);
        ASSERT_EQ(status, PKC_OK) << api->last_error();
    }
};

// F78: a run ends at a frame's end, which can be part-way through an exception, after the CPU
// took the SR and before it pushed it. A host that asked for the registers there (a debugger
// window does, every frame) had the supervisor bit put in the SR about to be pushed, and the
// program came back from its interrupt in supervisor mode, on the wrong stack.
TEST_P(NativeCoreAsked, AtAFrameEndLeavesTheInterruptsAlone)
{
    const fs::path disk = InterruptStormDisk(saveDir / "storm.adf");
    ASSERT_EQ(api->configure(core, A500Text(disk.generic_string()).c_str()), PKC_OK)
        << api->last_error();
    std::vector<uint8_t> counts(8);
    const auto read = [&] {
        ASSERT_EQ(api->read_memory(core, PKC_SPACE_CPU, 0x60000, counts.data(), counts.size(),
                                   PKC_MEM_PEEK),
                  PKC_OK)
            << api->last_error();
    };
    // Kickstart's memory check leaves both all ones; the boot block clears them.
    const auto booted = [&] { return Long(counts, 0) == 0 && Long(counts, 4) != 0; };
    for (int i = 0; i < 32 && !booted(); ++i) {
        RunFrames(25);
        read();
    }
    ASSERT_TRUE(booted()) << "the disk never booted in user mode";
    const uint32_t before = Long(counts, 4);
    for (int i = 0; i < 300; ++i) {
        RunFrames(1);
        Ask(GetParam());
    }
    read();
    EXPECT_GT(Long(counts, 4) - before, 100000u);
    EXPECT_EQ(Long(counts, 0), 0u) << "interrupts that stacked the supervisor bit";
}

INSTANTIATE_TEST_SUITE_P(Host, NativeCoreAsked,
                         ::testing::Values("Nothing", "Registers", "ExtendedRegisters",
                                           "RegisterWrite", "ConsoleR"),
                         [](const auto& info) { return std::string(info.param); });

// The machine a debugger test runs on (the finishing run's part B3, core-api.md F52 (c)): the A500;
// an A4030 and an A4040 on the loops they run (m68k_run_2p / 3ce); and the same two with their MMU
// on, where WinUAE runs m68k_run_mmu030 / mmu040. The stops, the console's steps, the CPU trace and
// the chipset checks are hooks every one of those loops reaches. What differs from the A500 is
// pinned by machine: core-api.md F55 (the MMU loops) and F56 (the 68030 and 68040).
struct ProbeMachine
{
    const char* name;
    const char* model;
    const char* kickstart;
    const char* mmu; // puae_mmu_model, "" for none

    bool Is68000() const { return std::string_view(model) == "A500"; }
    bool Is68040() const { return std::string_view(model) == "A4040"; }
    bool HasMmu() const { return *mmu != 0; }
};

class NativeCoreMachine : public NativeCore, public ::testing::WithParamInterface<ProbeMachine>
{
protected:
    void SetUp() override
    {
        NativeCore::SetUp();
        if (IsSkipped() || HasFatalFailure())
            return;
        if (!fs::is_regular_file(romDir / GetParam().kickstart))
            GTEST_SKIP() << "no " << GetParam().kickstart << " in emulation/";
    }

    std::string MachineText(const std::string& df0) const
    {
        const ProbeMachine& m = GetParam();
        if (std::string_view(m.model) == "A500")
            return A500Text(df0);
        pkc::NativeMachine machine;
        machine.modelId = m.model;
        machine.kickstartPath = (romDir / m.kickstart).string();
        machine.chipMemory = "2";
        machine.slowMemory = "0";
        machine.fastMemory = "0";
        machine.df0 = df0;
        machine.mmuModel = m.mmu;
        return pkc::NativeMachineLines(machine);
    }
};

// Phase 2 group 2: WinUAE's debugger run by the API. tests/native/regs_probe.s ends in a BRA.S
// to itself at D7; each kind of stop is armed there and the run comes back with it.
TEST_P(NativeCoreMachine, TheDebuggersStopsComeBackFromRun)
{
    const fs::path disk = RegsProbeDisk(saveDir / "stops.adf");
    ASSERT_EQ(api->configure(core, MachineText(disk.generic_string()).c_str()), PKC_OK)
        << api->last_error();
    PkcCaps caps{};
    caps.size = sizeof(caps);
    ASSERT_EQ(api->get_caps(core, &caps), PKC_OK);
    for (uint32_t kind : {PKC_COND_PC, PKC_COND_MEMORY, PKC_COND_INSTRUCTIONS, PKC_COND_BOOTBLOCK,
                          PKC_COND_EXCEPTION, PKC_COND_BEAM})
        EXPECT_TRUE(caps.cond_mask & (uint64_t(1) << kind)) << kind;
    EXPECT_TRUE(caps.flags & PKC_CAP_STEP_OVER);
    EXPECT_TRUE(caps.snapshot_mask & (uint64_t(1) << PKC_SNAP_STOP_HIT));
    EXPECT_TRUE(caps.stream_mask & (uint64_t(1) << PKC_STREAM_CPU_TRACE));
    EXPECT_TRUE(caps.action_mask & (uint64_t(1) << PKC_ACTION_CANCEL_TRACE));

    auto cpu = [&] {
        PkcCpuState s{};
        size_t needed = 0;
        EXPECT_EQ(api->get_snapshot(core, PKC_SNAP_CPU, 0, &s, sizeof(s), &needed), PKC_OK);
        return s;
    };
    PkcCpuState s{};
    for (int i = 0; i < 32 && !(s.d[0] == 0xDD000000u && s.pc == s.d[7]); ++i) {
        RunFrames(25);
        s = cpu();
    }
    ASSERT_EQ(s.pc, s.d[7]) << "the probe never reached its loop";
    const uint32_t loop = s.pc;
    auto frameEnd = [&] {
        PkcRunRequest request{};
        request.size = sizeof(request);
        request.until = PKC_UNTIL_FRAME_END;
        PkcStop stop{};
        stop.size = sizeof(stop);
        EXPECT_EQ(api->run(core, &request, &stop), PKC_OK) << api->last_error();
        return stop;
    };
    auto cond = [](uint32_t kind, uint32_t flags) {
        PkcStopCond c{};
        c.size = sizeof(c);
        c.kind = kind;
        c.flags = flags;
        c.slot = PKC_SLOT_ANY;
        c.cond_slot = PKC_SLOT_ANY;
        return c;
    };
    auto hit = [&] {
        PkcStopHit h{};
        size_t needed = 0;
        EXPECT_EQ(api->get_snapshot(core, PKC_SNAP_STOP_HIT, 0, &h, sizeof(h), &needed), PKC_OK)
            << api->last_error();
        return h;
    };

    // A PC node: the debugger stops before the loop's BRA, inside the frame, and the next run
    // goes on over it (to come back to it).
    PkcStopCond pc = cond(PKC_COND_PC, 0);
    pc.addr = loop;
    uint32_t pcId = 0;
    ASSERT_EQ(api->stop_add(core, &pc, &pcId), PKC_OK) << api->last_error();
    for (int i = 0; i < 2; ++i) {
        const PkcStop stop = frameEnd();
        EXPECT_EQ(stop.reason, uint32_t(PKC_STOP_DEBUGGER)) << i;
        EXPECT_EQ(stop.debug_break, 1u);
        EXPECT_EQ(stop.frame_ended, 0u);
        EXPECT_EQ(stop.pc, loop);
    }
    PkcStopCond listed[24] = {};
    uint32_t ids[24] = {};
    size_t count = 0;
    ASSERT_EQ(api->stop_list(core, ids, listed, 24, &count), PKC_OK);
    ASSERT_EQ(count, 1u);
    EXPECT_EQ(ids[0], pcId);
    EXPECT_EQ(listed[0].slot, 19u) << "PC nodes from the top";
    EXPECT_EQ(listed[0].addr, loop);
    ASSERT_EQ(api->stop_remove(core, pcId), PKC_OK);
    PkcStop stop = frameEnd();
    EXPECT_EQ(stop.reason, uint32_t(PKC_STOP_UNTIL));
    EXPECT_EQ(stop.frame_ended, 1u);

    // Twenty nodes, and no twenty-first.
    std::vector<uint32_t> many;
    for (uint32_t i = 0; i < 20; ++i) {
        PkcStopCond c = cond(PKC_COND_PC, 0);
        c.addr = 0x00F00000 + i * 2;
        uint32_t id = 0;
        ASSERT_EQ(api->stop_add(core, &c, &id), PKC_OK) << i;
        many.push_back(id);
    }
    PkcStopCond extra = cond(PKC_COND_PC, 0);
    extra.addr = 0x00F10000;
    uint32_t extraId = 0;
    EXPECT_EQ(api->stop_add(core, &extra, &extraId), PKC_E_STATE);
    for (uint32_t id : many)
        EXPECT_EQ(api->stop_remove(core, id), PKC_OK);

    // A watch on the BRA's fetch: the debugger's stop, and STOP_HIT has the access.
    PkcStopCond watch = cond(PKC_COND_MEMORY, 0);
    watch.addr = loop;
    watch.end = loop + 1;
    watch.access = PKC_ACCESS_EXEC | PKC_ACCESS_CPU;
    uint32_t watchId = 0;
    ASSERT_EQ(api->stop_add(core, &watch, &watchId), PKC_OK) << api->last_error();
    stop = frameEnd();
    PkcStopHit h{};
    if (GetParam().Is68000()) {
        EXPECT_EQ(stop.reason, uint32_t(PKC_STOP_DEBUGGER));
        h = hit();
        EXPECT_EQ(h.watch_valid, 1u);
        EXPECT_EQ(h.watch_access, uint32_t(PKC_ACCESS_EXEC));
    } else {
        // A 68030 and a 68040 run the loop from their instruction cache: no fetch reaches the
        // bus, so no exec watch on it fires (F56).
        EXPECT_EQ(stop.reason, uint32_t(PKC_STOP_UNTIL));
    }
    ASSERT_EQ(api->stop_list(core, ids, listed, 24, &count), PKC_OK);
    ASSERT_EQ(count, 1u);
    EXPECT_EQ(listed[0].slot, 0u) << "watch slots from the bottom";
    ASSERT_EQ(api->stop_remove(core, watchId), PKC_OK);

    // INSTRUCTIONS: the budget runs out, then the PC is reached; a condition, not a debugger
    // stop (PuAE's rule).
    PkcStopCond budget = cond(PKC_COND_INSTRUCTIONS, PKC_COND_ONE_SHOT);
    budget.addr = 0x1;
    budget.count = 5;
    uint32_t budgetId = 0;
    ASSERT_EQ(api->stop_add(core, &budget, &budgetId), PKC_OK) << api->last_error();
    stop = frameEnd();
    EXPECT_EQ(stop.reason, uint32_t(PKC_STOP_CONDITION));
    EXPECT_EQ(stop.condition, budgetId);
    EXPECT_EQ(stop.cond_kind, uint32_t(PKC_COND_INSTRUCTIONS));
    EXPECT_EQ(stop.debug_break, 0u);
    h = hit();
    EXPECT_EQ(h.value, 5u);
    EXPECT_EQ(h.pc, loop);
    EXPECT_EQ(api->stop_remove(core, budgetId), PKC_E_NOT_FOUND) << "one-shot";
    budget.addr = loop;
    budget.count = 100;
    ASSERT_EQ(api->stop_add(core, &budget, &budgetId), PKC_OK);
    stop = frameEnd();
    EXPECT_EQ(stop.cond_kind, uint32_t(PKC_COND_INSTRUCTIONS));
    EXPECT_EQ(hit().pc, hit().addr);

    // The console: a step, PuAE's fx, and a trace cancelled before it ran.
    char out[256] = {};
    size_t needed = 0;
    ASSERT_EQ(api->debug_command(core, "t", out, sizeof(out), &needed), PKC_OK);
    stop = frameEnd();
    EXPECT_EQ(stop.reason, uint32_t(PKC_STOP_DEBUGGER));
    EXPECT_EQ(stop.frame_ended, 0u);
    ASSERT_EQ(api->debug_command(core, "fx 0 1", out, sizeof(out), &needed), PKC_OK);
    stop = frameEnd();
    EXPECT_EQ(stop.reason, uint32_t(PKC_STOP_DEBUGGER));
    EXPECT_EQ(stop.frame_ended, 0u);
    ASSERT_EQ(api->debug_command(core, "fx 0 1", out, sizeof(out), &needed), PKC_OK);
    ASSERT_EQ(api->action(core, PKC_ACTION_CANCEL_TRACE, nullptr, 0), PKC_OK);
    stop = frameEnd();
    EXPECT_EQ(stop.reason, uint32_t(PKC_STOP_UNTIL));

    // The beam: one-shot, at the line asked for.
    PkcStopCond beam = cond(PKC_COND_BEAM, PKC_COND_ONE_SHOT);
    beam.vpos = 150;
    uint32_t beamId = 0;
    ASSERT_EQ(api->stop_add(core, &beam, &beamId), PKC_OK) << api->last_error();
    stop = RunFrames(2);
    EXPECT_EQ(stop.reason, uint32_t(PKC_STOP_CONDITION));
    EXPECT_EQ(stop.cond_kind, uint32_t(PKC_COND_BEAM));
    EXPECT_NEAR(int(stop.vpos), 150, 1);

    // The CPU trace: the last whole frame is the loop.
    PkcStreamConfig on{};
    on.size = sizeof(on);
    on.flags = PKC_STREAM_ENABLE;
    ASSERT_EQ(api->stream_config(core, PKC_STREAM_CPU_TRACE, 0, &on), PKC_OK);
    RunFrames(2);
    std::vector<PkcCpuTraceRecord> trace(60000);
    uint64_t cursor = 0;
    PkcStreamInfo info{};
    info.size = sizeof(info);
    ASSERT_EQ(
        api->stream_read(core, PKC_STREAM_CPU_TRACE, 1, &cursor, trace.data(), trace.size(), &info),
        PKC_OK);
    EXPECT_GT(info.count, 1000u);
    ASSERT_GT(info.count, 0u);
    EXPECT_EQ(trace[0].pc, loop);
    // The instruction's own length and words (F33, phase 5's B5): a BRA.S is 2 bytes. PuAE's
    // 0570 took the CPU table's length (bytes) as words, 4 bytes with the next word after it.
    EXPECT_EQ(trace[0].raw_len, 2u);
    EXPECT_EQ(trace[0].raw[0], 0x60);
    EXPECT_EQ(trace[0].raw[1], 0xFE);
    EXPECT_EQ(trace[0].raw[2], 0);
    on.flags = 0;
    ASSERT_EQ(api->stream_config(core, PKC_STREAM_CPU_TRACE, 0, &on), PKC_OK);

    // An exception: ILLEGAL where the PC is; the stop is at the handler, with its vector.
    PkcStopCond exc = cond(PKC_COND_EXCEPTION, 0);
    exc.vectors = uint64_t(1) << 4;
    uint32_t excId = 0;
    ASSERT_EQ(api->stop_add(core, &exc, &excId), PKC_OK) << api->last_error();
    const uint8_t illegal[2] = {0x4A, 0xFC};
    ASSERT_EQ(api->write_memory(core, PKC_SPACE_CPU, 0x70000, illegal, 2, 0), PKC_OK);
    ASSERT_EQ(api->set_register(core, PKC_REG_CPU, PKC_CPU_PC, 0x70000), PKC_OK)
        << api->last_error();
    stop = frameEnd();
    EXPECT_EQ(stop.reason, uint32_t(PKC_STOP_CONDITION));
    EXPECT_EQ(stop.cond_kind, uint32_t(PKC_COND_EXCEPTION));
    EXPECT_EQ(hit().vector, 4u);
    // On every loop (F56: the 68040's stop was at the ILLEGAL, the PC written again at the
    // boundary after the exception had been taken; fixed in phase 5's B3).
    EXPECT_NE(stop.pc, 0x70000u);

    // Reverse execution counts on the 68000's loops only: on the MMU loops it is refused, and
    // the refusal names the MMU.
    if (*GetParam().mmu) {
        uint64_t icount = 0;
        EXPECT_EQ(api->rev_get_icount(core, &icount), PKC_E_UNSUPPORTED);
        EXPECT_NE(std::string(api->last_error()).find("MMU 680"), std::string::npos)
            << api->last_error();
    }
}

// BOOTBLOCK, armed before the machine has run: the stop is the ROM's jump into the boot block,
// 12 bytes past its DOS signature (PuAE's 0580).
TEST_F(NativeCore, TheBootBlockStopIsTheRomsJumpIntoIt)
{
    const fs::path disk = RegsProbeDisk(saveDir / "fb.adf");
    ASSERT_EQ(api->configure(core, A500Text(disk.generic_string()).c_str()), PKC_OK)
        << api->last_error();
    PkcStopCond c{};
    c.size = sizeof(c);
    c.kind = PKC_COND_BOOTBLOCK;
    c.flags = PKC_COND_ONE_SHOT;
    c.slot = PKC_SLOT_ANY;
    c.cond_slot = PKC_SLOT_ANY;
    uint32_t id = 0;
    ASSERT_EQ(api->stop_add(core, &c, &id), PKC_OK) << api->last_error();
    const PkcStop stop = RunFrames(1000);
    ASSERT_EQ(stop.reason, uint32_t(PKC_STOP_CONDITION));
    EXPECT_EQ(stop.condition, id);
    EXPECT_EQ(stop.cond_kind, uint32_t(PKC_COND_BOOTBLOCK));
    PkcStopHit hit{};
    size_t needed = 0;
    ASSERT_EQ(api->get_snapshot(core, PKC_SNAP_STOP_HIT, 0, &hit, sizeof(hit), &needed), PKC_OK);
    EXPECT_EQ(hit.entry, stop.pc);
    uint8_t dos[3] = {};
    ASSERT_EQ(api->read_memory(core, PKC_SPACE_CPU, stop.pc - 12, dos, 3, 0), PKC_OK);
    EXPECT_EQ(std::string(reinterpret_cast<char*>(dos), 3), "DOS");
    EXPECT_LT(stop.frame, 1000u);
}

// F72 (phase 5 part H): the host's writes to Denise's registers at a frame end all reach Denise.
// On a cycle-exact machine the CPU's write goes into the current cycle's slot of Denise's ring;
// stopped, the cycle doesn't move, so of 32 colour writes only the last reached Denise (the
// vAmigaTS sweep's --black-palette left COLOR15 as the reset's random fill). The probe disk paints
// COLOR00 $123; one write of all 32 colours, COLOR00 red and the rest green, turns it red.
TEST_F(NativeCore, EveryColourTheHostWritesReachesDenise)
{
    const fs::path disk = RegsProbeDisk(saveDir / "colours.adf");
    ASSERT_EQ(api->configure(core, A500Text(disk.generic_string()).c_str()), PKC_OK)
        << api->last_error();
    size_t needed = 0;
    PkcCpuState s{};
    for (int i = 0; i < 32 && !(s.d[0] == 0xDD000000u && s.pc == s.d[7]); ++i) {
        RunFrames(25);
        ASSERT_EQ(api->get_snapshot(core, PKC_SNAP_CPU, 0, &s, sizeof(s), &needed), PKC_OK);
    }
    ASSERT_EQ(s.pc, s.d[7]) << "the probe never reached its loop";
    const auto top = [&] {
        PkcFrame frame{};
        frame.size = sizeof(frame);
        EXPECT_EQ(api->get_frame(core, &frame), PKC_OK) << api->last_error();
        const auto* row = static_cast<const uint8_t*>(frame.pixels) +
                          size_t(frame.height / 5) * frame.pitch + size_t(frame.width / 2) * 4;
        uint32_t p = 0;
        std::memcpy(&p, row, 4);
        return p & 0xffffff;
    };
    ASSERT_EQ(top(), 0x112233u);
    uint8_t colours[64];
    for (int i = 0; i < 32; i++) {
        colours[i * 2] = i == 0 ? 0x0F : 0x00;
        colours[i * 2 + 1] = i == 0 ? 0x00 : 0xF0;
    }
    ASSERT_EQ(api->write_memory(core, PKC_SPACE_CUSTOM, 0x180, colours, sizeof(colours), 0), PKC_OK)
        << api->last_error();
    RunFrames(2);
    EXPECT_EQ(top(), 0xff0000u) << "COLOR00 didn't reach Denise";
}

// Phase 2 group 3: line 0's cycle every frame, the custom registers at the last two frame
// starts, and redraw: at a stop inside a frame, the picture down to the beam.
TEST_F(NativeCore, FrameStartsAndRedraw)
{
    const fs::path disk = RegsProbeDisk(saveDir / "frames.adf");
    ASSERT_EQ(api->configure(core, A500Text(disk.generic_string()).c_str()), PKC_OK)
        << api->last_error();
    PkcCaps caps{};
    caps.size = sizeof(caps);
    ASSERT_EQ(api->get_caps(core, &caps), PKC_OK);
    EXPECT_TRUE(caps.flags & PKC_CAP_REDRAW);
    EXPECT_TRUE(caps.snapshot_mask & (uint64_t(1) << PKC_SNAP_FRAME_START_CUSTOM));
    size_t needed = 0;
    PkcCpuState s{};
    for (int i = 0; i < 32 && !(s.d[0] == 0xDD000000u && s.pc == s.d[7]); ++i) {
        RunFrames(25);
        ASSERT_EQ(api->get_snapshot(core, PKC_SNAP_CPU, 0, &s, sizeof(s), &needed), PKC_OK);
    }
    ASSERT_EQ(s.pc, s.d[7]) << "the probe never reached its loop";
    auto frameEnd = [&] {
        PkcRunRequest request{};
        request.size = sizeof(request);
        request.until = PKC_UNTIL_FRAME_END;
        PkcStop stop{};
        stop.size = sizeof(stop);
        EXPECT_EQ(api->run(core, &request, &stop), PKC_OK) << api->last_error();
        return stop;
    };

    // A PAL frame is 312 or 313 lines of 227 colour clocks, from one line 0 to the next.
    PkcFrameStart a{}, b{};
    frameEnd();
    ASSERT_EQ(api->get_snapshot(core, PKC_SNAP_FRAME_START, 0, &a, sizeof(a), &needed), PKC_OK);
    frameEnd();
    ASSERT_EQ(api->get_snapshot(core, PKC_SNAP_FRAME_START, 0, &b, sizeof(b), &needed), PKC_OK);
    const uint32_t cck = b.cycle - a.cycle;
    EXPECT_TRUE(cck == 312u * 227 || cck == 313u * 227) << cck;
    EXPECT_EQ(b.seq, 0u) << "no capture armed";

    // The probe's COLOR00 and its DMA and interrupts off, at both frame starts.
    for (uint32_t which : {0u, 1u}) {
        uint16_t regs[256] = {};
        ASSERT_EQ(api->get_snapshot(core, PKC_SNAP_FRAME_START_CUSTOM, which, regs, sizeof(regs),
                                    &needed),
                  PKC_OK)
            << api->last_error();
        EXPECT_EQ(regs[0x180 >> 1], 0x0123) << which;
        EXPECT_EQ(regs[0x096 >> 1] & 0x7fff, 0) << which;
        EXPECT_EQ(regs[0x09a >> 1] & 0x7fff, 0) << which;
    }
    uint16_t regs[256] = {};
    EXPECT_EQ(api->get_snapshot(core, PKC_SNAP_FRAME_START_CUSTOM, 2, regs, sizeof(regs), &needed),
              PKC_E_ARGUMENT);

    // COLOR00 red from here; the next frame stops at line 150 and redraw shows it red above
    // the beam and the frame before below it.
    PkcFrame frame{};
    frame.size = sizeof(frame);
    ASSERT_EQ(api->get_frame(core, &frame), PKC_OK);
    const auto pixel = [&](double down) {
        const uint32_t y = uint32_t(frame.height * down);
        const auto* row = static_cast<const uint8_t*>(frame.pixels) + size_t(y) * frame.pitch;
        uint32_t p = 0;
        std::memcpy(&p, row + size_t(frame.width / 2) * 4, 4);
        return p & 0xffffff;
    };
    EXPECT_EQ(pixel(0.2), 0x112233u);
    const uint8_t red[2] = {0x0F, 0x00};
    ASSERT_EQ(api->write_memory(core, PKC_SPACE_CUSTOM, 0x180, red, 2, 0), PKC_OK)
        << api->last_error();
    PkcStopCond beam{};
    beam.size = sizeof(beam);
    beam.kind = PKC_COND_BEAM;
    beam.flags = PKC_COND_ONE_SHOT;
    beam.slot = PKC_SLOT_ANY;
    beam.cond_slot = PKC_SLOT_ANY;
    beam.vpos = 150;
    uint32_t id = 0;
    ASSERT_EQ(api->stop_add(core, &beam, &id), PKC_OK) << api->last_error();
    const PkcStop stop = RunFrames(2);
    ASSERT_EQ(stop.cond_kind, uint32_t(PKC_COND_BEAM));
    const uint64_t shown = frame.frame;
    ASSERT_EQ(api->redraw(core), PKC_OK) << api->last_error();
    frame = PkcFrame{};
    frame.size = sizeof(frame);
    ASSERT_EQ(api->get_frame(core, &frame), PKC_OK);
    EXPECT_EQ(frame.frame, shown) << "redraw shows the frame again; it does not end one";
    EXPECT_EQ(pixel(0.2), 0xff0000u);
    EXPECT_NE(pixel(0.9), 0xff0000u);
}

// F36: the fork's machine is built by the first run (PuAE's exists from load). A console command
// that arms a trace, made before it, waits for the first frame end; one that reads the machine
// says there is none yet.
TEST_F(NativeCore, AConsoleTraceBeforeTheFirstRunWaitsForTheMachine)
{
    ASSERT_EQ(api->configure(core, A500Text("").c_str()), PKC_OK) << api->last_error();
    char out[512] = {};
    size_t needed = 0;
    EXPECT_EQ(api->debug_command(core, "r", out, sizeof(out), &needed), PKC_E_STATE);
    ASSERT_EQ(api->debug_command(core, "f f80000 1000000", out, sizeof(out), &needed), PKC_OK)
        << api->last_error();
    const PkcStop stop = RunFrames(50);
    EXPECT_EQ(stop.reason, uint32_t(PKC_STOP_DEBUGGER));
    EXPECT_GE(stop.pc, 0xF80000u);
    EXPECT_LT(stop.pc, 0x1000000u);
    EXPECT_GE(stop.frame, 1u) << "armed at the first frame end";
    EXPECT_LT(stop.frame, 50u);
    EXPECT_EQ(api->debug_command(core, "r", out, sizeof(out), &needed), PKC_OK);
}

// Phase 2 part E (Q8 #1): the freezer cartridge, through the host as on PuAE
// (FreezerCartridge.AnA500StartedWithActionReplay5FreezesIntoIt): the built-in Action Replay 5
// is an Action Replay 3 board, its ROM at $400000 and its RAM after it; the button hands it the
// machine.
TEST(NativeCoreHost, AnA500StartedWithActionReplay5FreezesIntoIt)
{
    const std::string corePath = WinuaeCorePath();
    if (corePath.empty())
        GTEST_SKIP() << "PEEKABOO_TEST_WINUAE_CORE is not set";
    auto emulator = std::make_unique<adm::AmigaEmulator>();
    emulator->SetMuted(true);
    emulator->SetSystemDirectory(fs::absolute("emulation").string());
    ASSERT_TRUE(emulator->SelectModelPreset(adm::AmigaModel::A500));
    emulator->SetUserVariable("puae_cartridge", "ar5");
    ASSERT_TRUE(emulator->LoadCore(corePath));
    EXPECT_TRUE(emulator->HasCartridgeOption());
    ASSERT_TRUE(emulator->HasCartridgeButton());
    ASSERT_TRUE(emulator->StartEmpty()) << emulator->GetStartError();
    for (int i = 0; i < 50; ++i)
        emulator->StepOneFrame(false);
    ASSERT_EQ(emulator->GetCartridgeKind(), 3) << "no Action Replay 3 board was mapped";
    EXPECT_EQ(emulator->GetCartridgeName(), "Action Replay 5");
    adm::AmigaEmulator::CpuState before{};
    ASSERT_TRUE(emulator->GetCpuState(before));
    EXPECT_FALSE(before.pc >= 0x400000 && before.pc < 0x450000) << std::hex << before.pc;

    std::string why;
    ASSERT_TRUE(emulator->FreezeCartridge(&why)) << why;
    for (int i = 0; i < 10; ++i)
        emulator->StepOneFrame(false);
    adm::AmigaEmulator::CpuState after{};
    ASSERT_TRUE(emulator->GetCpuState(after));
    EXPECT_GE(after.pc, 0x400000u) << std::hex << "PC $" << after.pc;
    EXPECT_LT(after.pc, 0x450000u) << std::hex << "PC $" << after.pc;
}

// The third run's stretch (group 9, PuAE's 1290): the extended ROM the user chose reaches the
// fork on any model, as on PuAE: an A500 given the CD32's extended ROM maps it.
TEST(NativeCoreHost, TheExtendedRomTheUserChoseIsMapped)
{
    const std::string corePath = WinuaeCorePath();
    if (corePath.empty())
        GTEST_SKIP() << "PEEKABOO_TEST_WINUAE_CORE is not set";
    const fs::path rom = fs::absolute("emulation") / "kick40060.CD32.ext";
    if (!fs::is_regular_file(rom))
        GTEST_SKIP() << "no CD32 extended ROM in emulation/";
    std::ifstream in(rom, std::ios::binary);
    std::vector<uint8_t> head(16);
    in.read(reinterpret_cast<char*>(head.data()), std::streamsize(head.size()));
    ASSERT_TRUE(in);
    auto mapped = [&](const std::string& choice) {
        auto emulator = std::make_unique<adm::AmigaEmulator>();
        emulator->SetMuted(true);
        emulator->SetSystemDirectory(fs::absolute("emulation").string());
        EXPECT_TRUE(emulator->SelectModelPreset(adm::AmigaModel::A500));
        emulator->SetUserVariable("puae_kickstart_ext", choice);
        EXPECT_TRUE(emulator->LoadCore(corePath));
        EXPECT_TRUE(emulator->StartEmpty()) << emulator->GetStartError();
        for (int i = 0; i < 5; ++i)
            emulator->StepOneFrame(false);
        std::string where;
        for (const auto& region : emulator->GetMemoryRegions()) {
            if (region.hostPtr && region.size >= head.size() &&
                std::memcmp(region.hostPtr, head.data(), head.size()) == 0 &&
                region.amigaAddr != 0xF80000)
                where += region.name + " $" + std::to_string(region.amigaAddr) + ";";
        }
        return where;
    };
    EXPECT_EQ(mapped("auto"), "") << "an A500 has no extended ROM of its own";
    EXPECT_NE(mapped("kick40060.CD32.ext"), "") << "a name in the ROM folder";
    EXPECT_NE(mapped(rom.string()), "") << "a path";
}

// The finishing run's part B2 (core-api.md F53, PuAE's 1730): an RTG board through WinUAE's own
// rows. The A4040RTG's 8 MB uaegfx board fits now that the natmem reservation is made before the
// configuration is read, and autoconfigures: the core's log names it, nothing cuts it to 0, and
// PKC_SNAP_RTG says 8 MB, with no RTG mode on screen at the Kickstart's insert-disk picture.
TEST_F(NativeCore, TheRtgBoardAutoconfigures)
{
    if (!fs::is_regular_file(romDir / "kick40068.A4000"))
        GTEST_SKIP() << "no A4000 Kickstart in emulation/";
    pkc::NativeMachine machine;
    machine.modelId = "A4040RTG";
    machine.kickstartPath = (romDir / "kick40068.A4000").string();
    machine.chipMemory = "4";
    machine.slowMemory = "0";
    machine.fastMemory = "8";
    machine.rtgSize = "8";
    machine.rtgType = "ZorroIII";
    ASSERT_EQ(api->configure(core, pkc::NativeMachineLines(machine).c_str()), PKC_OK)
        << api->last_error();
    RunFrames(100);
    const std::string log = CoreLog();
    EXPECT_EQ(log.find("larger than maximum reserved"), std::string::npos) << log;
    std::istringstream lines(log);
    std::string line, cards;
    while (std::getline(lines, line)) {
        if (line.find("Card ") != std::string::npos)
            cards += line + "\n";
    }
    EXPECT_NE(cards.find("UAE"), std::string::npos) << cards;

    PkcRtgState rtg{};
    size_t needed = 0;
    ASSERT_EQ(api->get_snapshot(core, PKC_SNAP_RTG, 0, &rtg, sizeof(rtg), &needed), PKC_OK)
        << api->last_error();
    EXPECT_EQ(rtg.size, sizeof(PkcRtgState));
    EXPECT_EQ(rtg.board_size, 8u * 1024 * 1024);
    EXPECT_EQ(rtg.active, 0u);
    EXPECT_EQ(rtg.width, 0u);
}

// Zorro III Fast RAM, the host's puae_z3mem_size as PuAE writes it (z3mem_size= with the CPU off
// 24-bit addressing): 64 MB on an A4040 autoconfigures as a Zorro III RAM card. (The board never
// needed the natmem reservation: fixup_prefs() cuts only the RTG board and Z3 chip RAM by it.)
TEST_F(NativeCore, ZorroIIIFastRamFits)
{
    if (!fs::is_regular_file(romDir / "kick40068.A4000"))
        GTEST_SKIP() << "no A4000 Kickstart in emulation/";
    pkc::NativeMachine machine;
    machine.modelId = "A4040";
    machine.kickstartPath = (romDir / "kick40068.A4000").string();
    machine.chipMemory = "4";
    machine.slowMemory = "0";
    machine.fastMemory = "8";
    machine.z3Memory = "64";
    ASSERT_EQ(api->configure(core, pkc::NativeMachineLines(machine).c_str()), PKC_OK)
        << api->last_error();
    RunFrames(100);
    const std::string log = CoreLog();
    EXPECT_EQ(log.find("larger than max reserved"), std::string::npos) << log;
    std::istringstream lines(log);
    std::string line, cards;
    while (std::getline(lines, line)) {
        if (line.find("Card ") != std::string::npos)
            cards += line + "\n";
    }
    EXPECT_NE(cards.find("Z3"), std::string::npos) << cards;
    EXPECT_NE(cards.find("64M RAM"), std::string::npos) << cards; // expansion.cpp's card line
}

// Phase 3 B1 through the host: PuAE's own check
// (AmigaModelConfiguration.KickstartTheCpuCannotRunStartsInsteadOfCrashingTheHost). The A500
// preset with the A1200's ROM starts, runs 50 frames and holds the ROM it was given.
TEST(NativeCoreHost, AKickstartTheCpuCantRunStarts)
{
    const std::string corePath = WinuaeCorePath();
    if (corePath.empty())
        GTEST_SKIP() << "PEEKABOO_TEST_WINUAE_CORE is not set";
    if (!fs::is_regular_file(fs::absolute("emulation") / "kick40068.A1200"))
        GTEST_SKIP() << "no kick40068.A1200 in emulation/";
    auto start = [](const std::string& path) {
        auto emulator = std::make_unique<adm::AmigaEmulator>();
        emulator->SetMuted(true);
        emulator->SetSystemDirectory(fs::absolute("emulation").string());
        EXPECT_TRUE(emulator->SelectModelPreset(adm::AmigaModel::A500));
        emulator->SetUserVariable("puae_kickstart", "kick40068.A1200");
        EXPECT_TRUE(emulator->LoadCore(path));
        EXPECT_TRUE(emulator->StartEmpty()) << emulator->GetStartError();
        for (int i = 0; i < 50; ++i)
            emulator->StepOneFrame(false);
        EXPECT_TRUE(emulator->IsGameLoaded()) << path;
        EXPECT_GE(emulator->GetTotalFrameCount(), 50u) << path;
        uint16_t version = 0;
        for (const auto& region : emulator->GetMemoryRegions())
            if (region.name == "Kickstart ROM" && region.hostPtr && region.size >= 14)
                version = uint16_t((region.hostPtr[12] << 8) | region.hostPtr[13]);
        emulator->UnloadCore();
        return version;
    };
    EXPECT_EQ(start(corePath), 40u) << "the machine should hold the ROM it was given";
}

// The board through the host (the A4040RTG preset: 8 MB of uaegfx on Zorro III): GetRtgState()
// gives the board's size and no RTG mode at the insert-disk picture, as PuAE's did.
TEST(NativeCoreHost, TheRtgBoardIsTheA4040RtgPresets)
{
    const std::string corePath = WinuaeCorePath();
    if (corePath.empty())
        GTEST_SKIP() << "PEEKABOO_TEST_WINUAE_CORE is not set";
    if (!fs::is_regular_file(fs::absolute("emulation") / "kick40068.A4000"))
        GTEST_SKIP() << "no A4000 Kickstart in emulation/";
    auto state = [](const std::string& path) {
        auto emulator = std::make_unique<adm::AmigaEmulator>();
        emulator->SetMuted(true);
        emulator->SetSystemDirectory(fs::absolute("emulation").string());
        EXPECT_TRUE(emulator->SelectModelPreset(adm::AmigaModel::A4040RTG));
        EXPECT_TRUE(emulator->LoadCore(path));
        EXPECT_TRUE(emulator->StartEmpty()) << emulator->GetStartError();
        for (int i = 0; i < 100; ++i)
            emulator->StepOneFrame(false);
        const auto rtg = emulator->GetRtgState();
        emulator->UnloadCore();
        return rtg;
    };
    const auto rtg = state(corePath);
    EXPECT_EQ(rtg.boardSize, 8u * 1024 * 1024);
    const std::string mode = "active " + std::to_string(rtg.active) + ", " +
                             std::to_string(rtg.width) + "x" + std::to_string(rtg.height) + "x" +
                             std::to_string(rtg.depth);
    EXPECT_EQ(mode, "active 0, 0x0x0") << "PuAE's";
}

// The finishing run's part C1 (PuAE's 0690): the disk stop, through the host. A
// read of cylinder 0, side 0 (the boot block's track, Kickstart 1.3 reading cosmicorbs) stops
// after the instruction that wrote DSKLEN, with the transfer's record; with a sector it stops
// as the transfer ends, the record's payload holding that sector's header. The records are
// PuAE's but for the cycles and the MFM position (timing), as the core gave them at the cutover.
TEST(NativeCoreHost, TheDiskStopsAtTheBootBlocksTrack)
{
    const std::string corePath = WinuaeCorePath();
    if (corePath.empty())
        GTEST_SKIP() << "PEEKABOO_TEST_WINUAE_CORE is not set";
    const fs::path disk = "D:/scratch/pk-winuae-build/appcheck/main/cosmicorbs.adf";
    std::ifstream in(disk, std::ios::binary);
    const std::vector<uint8_t> adf((std::istreambuf_iterator<char>(in)),
                                   std::istreambuf_iterator<char>());
    if (adf.size() != 901120)
        GTEST_SKIP() << "no " << disk;
    struct Hit
    {
        bool stopped = false;
        int frames = 0;
        uint32_t pcAfter = 0;
        adm::AmigaEmulator::DiskDmaEvent ev{};
    };
    auto hit = [&](const std::string& path, int sector) {
        Hit h;
        auto emulator = std::make_unique<adm::AmigaEmulator>();
        emulator->SetMuted(true);
        emulator->SetSystemDirectory(fs::absolute("emulation").string());
        EXPECT_TRUE(emulator->SelectModelPreset(adm::AmigaModel::A500));
        EXPECT_TRUE(emulator->LoadCore(path));
        EXPECT_TRUE(emulator->LoadADF(adf));
        EXPECT_TRUE(emulator->HasDiskBreak()) << path;
        emulator->ArmDiskBreak(1, 0, 0, sector, 0, 0);
        EXPECT_TRUE(emulator->IsDiskBreakArmed());
        for (h.frames = 0; h.frames < 600 && !h.stopped; ++h.frames) {
            emulator->StepOneFrame(false);
            h.stopped = emulator->ConsumeDiskBreakHit(h.ev);
        }
        adm::AmigaEmulator::CpuState cpu{};
        if (emulator->GetCpuState(cpu))
            h.pcAfter = cpu.pc;
        emulator->ArmDiskBreak(-1, -1, -1, -1, 0, 0);
        EXPECT_FALSE(emulator->IsDiskBreakArmed());
        emulator->UnloadCore();
        return h;
    };
    // The record as text, but for the cycles and the MFM position (timing).
    const auto record = [](const Hit& h, bool start) {
        char text[256];
        std::snprintf(text, sizeof(text),
                      "dir %u drive %u cyl %u side %u copper %u pc $%X dskpt $%X dsklen $%X "
                      "words %u sync $%X adkcon $%X aborted %u end $%X payload %u",
                      h.ev.direction, h.ev.drive, h.ev.cyl, h.ev.side, h.ev.fromCopper, h.ev.pc,
                      h.ev.dskptStart, h.ev.dsklen, h.ev.words, h.ev.dsksync, h.ev.adkcon,
                      h.ev.aborted, h.ev.dskptEnd, h.ev.payloadLen);
        std::string out = text;
        if (start) { // after the instruction that wrote DSKLEN
            std::snprintf(text, sizeof(text), " pc after $%X", h.pcAfter);
            out += text;
        }
        return out;
    };
    for (const int sector : {-1, 0}) {
        SCOPED_TRACE(sector < 0 ? "at the start" : "sector 0, at the end");
        const Hit h = hit(corePath, sector);
        ASSERT_TRUE(h.stopped) << "the core never stopped";
        EXPECT_EQ(
            record(h, sector < 0),
            sector < 0
                ? "dir 2 drive 0 cyl 0 side 0 copper 0 pc $FEA22E dskpt $2064 dsklen $9CBE words "
                  "7358 sync $0 adkcon $1100 aborted 0 end $2064 payload 0 pc after $FEA232"
                : "dir 2 drive 0 cyl 0 side 0 copper 0 pc $FEA22E dskpt $2064 dsklen $9CBE words "
                  "7358 sync $0 adkcon $1100 aborted 0 end $59E0 payload 14716")
            << "PuAE's";
        if (sector < 0) {
            EXPECT_EQ(h.ev.payloadLen, 0u) << "a start hit has no payload yet";
            EXPECT_EQ(h.ev.endCycle, 0u);
        } else {
            EXPECT_GT(h.ev.payloadLen, 0u);
        }
    }
}

// The guest takes a folder mounted as DH0 and boots from it, and one as DH1 alongside: the
// host's mount service confirms each unit through PKC_SNAP_FILESYSTEM_UNITS (the finishing run's
// part C2), as on PuAE. Without it the core's mounts stay Effective.
TEST(NativeCoreHost, TheFilesystemUnitsAreConfirmed)
{
    const std::string corePath = WinuaeCorePath();
    if (corePath.empty())
        GTEST_SKIP() << "PEEKABOO_TEST_WINUAE_CORE is not set";
    const fs::path root = fs::temp_directory_path() / "peekaboo-native-fs-units";
    std::error_code ignored;
    fs::remove_all(root, ignored);
    fs::create_directories(root / "boot" / "s");
    fs::create_directories(root / "data");
    std::ofstream(root / "boot" / "s" / "startup-sequence") << "echo \"hello\"\n";
    std::ofstream(root / "data" / "readme") << "data\n";
    using adm::core::HostMountDevice;
    using adm::core::HostMountRuntimeState;
    struct Seen
    {
        HostMountRuntimeState dh0 = HostMountRuntimeState::Disabled;
        HostMountRuntimeState dh1 = HostMountRuntimeState::Disabled;
        int frames = 0;
    };
    auto run = [&](const std::string& path) {
        Seen s;
        auto emulator = std::make_unique<adm::AmigaEmulator>();
        emulator->SetMuted(true);
        emulator->SetSystemDirectory(fs::absolute("emulation").string());
        EXPECT_TRUE(emulator->SelectModelPreset(adm::AmigaModel::A500));
        EXPECT_TRUE(emulator->LoadCore(path));
        adm::core::EmulatorLaunchProfile profile = emulator->CreateLaunchProfile();
        profile.mounts = {adm::core::DefaultHostMount(HostMountDevice::DH0),
                          adm::core::DefaultHostMount(HostMountDevice::DH1)};
        for (auto& m : profile.mounts) {
            m.enabled = true;
            m.readOnly = true;
        }
        profile.mounts[0].hostDirectory = root / "boot";
        profile.mounts[0].volumeLabel = "Boot";
        profile.mounts[0].bootPriority = 5;
        profile.mounts[1].hostDirectory = root / "data";
        profile.mounts[1].volumeLabel = "Data";
        profile.mounts[1].bootPriority = -128;
        profile.bootIntent = adm::core::EmulatorBootIntent::Directory;
        std::string error;
        EXPECT_TRUE(emulator->StartHostMountProfile(profile, error)) << error;
        const auto& service = emulator->GetHostMountService();
        for (; s.frames < 1500; ++s.frames) {
            emulator->StepOneFrame(false);
            if (service.GetRuntimeState(HostMountDevice::DH0) == HostMountRuntimeState::Confirmed &&
                service.GetRuntimeState(HostMountDevice::DH1) == HostMountRuntimeState::Confirmed)
                break;
        }
        s.dh0 = service.GetRuntimeState(HostMountDevice::DH0);
        s.dh1 = service.GetRuntimeState(HostMountDevice::DH1);
        emulator->UnloadCore();
        return s;
    };
    const Seen seen = run(corePath);
    fs::remove_all(root, ignored);
    const int confirmed = int(HostMountRuntimeState::Confirmed);
    EXPECT_EQ(int(seen.dh0), confirmed) << "DH0 after " << seen.frames << " frames";
    EXPECT_EQ(int(seen.dh1), confirmed) << "DH1 after " << seen.frames << " frames";
}

// Phase 5 part H (phase 1's item 2): the WHDSaves volume a WHDLoad launch mounts
// (WhdloadLaunch::BuildProfile's volumesAfter: WHDSaves, read-write, priority -128) takes the
// guest's writes on the fork. A Kickstart 3.1 A1200 boots a host folder whose startup-sequence
// writes WHDSaves:test.sav with the shell's built-in Echo, as WHDLoad writes a game's save through
// dos.library; the file lands in the host folder. WHDLoad's own save is a manual check.
TEST(NativeCoreHost, TheGuestWritesIntoWhdsaves)
{
    const std::string corePath = WinuaeCorePath();
    if (corePath.empty())
        GTEST_SKIP() << "PEEKABOO_TEST_WINUAE_CORE is not set";
    const fs::path romDir = fs::absolute("emulation");
    if (!fs::is_regular_file(romDir / "kick40068.A1200"))
        GTEST_SKIP() << "no kick40068.A1200 in " << romDir;
    const fs::path root = fs::temp_directory_path() / "peekaboo-native-whdsaves";
    std::error_code ignored;
    fs::remove_all(root, ignored);
    fs::create_directories(root / "boot" / "s");
    fs::create_directories(root / "WHDSaves");
    // Binary: a CR before the newline would end up in the file's name (test.sav\r).
    std::ofstream(root / "boot" / "s" / "startup-sequence", std::ios::binary)
        << "echo \"PKSAVE\" >WHDSaves:test.sav\n";
    const fs::path saved = root / "WHDSaves" / "test.sav";

    auto emulator = std::make_unique<adm::AmigaEmulator>();
    emulator->SetMuted(true);
    emulator->SetSystemDirectory(romDir.string());
    ASSERT_TRUE(emulator->SelectModelPreset(adm::AmigaModel::A1200));
    ASSERT_TRUE(emulator->LoadCore(corePath));
    adm::core::EmulatorLaunchProfile profile = emulator->CreateLaunchProfile();
    profile.mounts = {adm::core::DefaultHostMount(adm::core::HostMountDevice::DH0)};
    profile.mounts[0].enabled = true;
    profile.mounts[0].readOnly = true;
    profile.mounts[0].hostDirectory = root / "boot";
    profile.mounts[0].volumeLabel = "Boot";
    profile.mounts[0].bootPriority = 5;
    profile.volumesAfter = {{"WHDSaves", "WHDSaves", root / "WHDSaves", false, -128}};
    profile.bootIntent = adm::core::EmulatorBootIntent::Directory;
    std::string error;
    ASSERT_TRUE(emulator->StartHostMountProfile(profile, error)) << error;
    int frames = 0;
    std::string text;
    for (; frames < 1500; ++frames) {
        emulator->StepOneFrame(false);
        if (frames % 25 == 0 && fs::is_regular_file(saved, ignored)) {
            std::ifstream in(saved);
            std::getline(in, text);
            if (text == "PKSAVE")
                break;
        }
    }
    emulator->UnloadCore();
    fs::remove_all(root, ignored);
    EXPECT_EQ(text, "PKSAVE") << "WHDSaves:test.sav after " << frames << " frames";
}

// The finishing run's part D1 (PuAE's 1190): the chipset options reach the fork's machine. A boot
// block stores VPOSR (Agnus's ID in bits 14-8) and DENISEID at $304 and $306 and then "PKD1" at
// $300; each case's IDs and PKC_SNAP_MACHINE's revisions are PuAE's.
TEST(NativeCoreHost, TheChipsetOptionsReachTheMachine)
{
    const std::string corePath = WinuaeCorePath();
    if (corePath.empty())
        GTEST_SKIP() << "PEEKABOO_TEST_WINUAE_CORE is not set";
    if (!fs::is_regular_file(fs::absolute("emulation") / "kick40068.A1200"))
        GTEST_SKIP() << "no A1200 Kickstart in emulation/";
    // lea $300,a0; move.w $dff004,4(a0); move.w $dff07c,6(a0); move.l #'PKD1',(a0); bra.s *
    const uint8_t code[] = {0x41, 0xF9, 0x00, 0x00, 0x03, 0x00, 0x31, 0x79, 0x00, 0xDF,
                            0xF0, 0x04, 0x00, 0x04, 0x31, 0x79, 0x00, 0xDF, 0xF0, 0x7C,
                            0x00, 0x06, 0x20, 0xBC, 0x50, 0x4B, 0x44, 0x31, 0x60, 0xFE};
    const fs::path dir = fs::temp_directory_path() / "peekaboo-native-chipset";
    fs::create_directories(dir);
    const fs::path diskPath = BootBlockDisk(dir / "chipset.adf", code, sizeof(code));
    std::ifstream in(diskPath, std::ios::binary);
    const std::vector<uint8_t> disk((std::istreambuf_iterator<char>(in)),
                                    std::istreambuf_iterator<char>());
    struct Seen
    {
        bool ran = false;
        uint16_t vposr = 0, deniseid = 0;
        adm::core::MachineConfig config{};
    };
    struct Case
    {
        adm::AmigaModel model;
        const char* option;
        const char* value;
        int agnusId;      // VPOSR bits 14-8, PAL
        const char* seen; // DENISEID and PKC_SNAP_MACHINE's revisions, as PuAE's were
    };
    const Case cases[] = {
        {adm::AmigaModel::A1200, nullptr, nullptr, 0x23,
         "denise $00F8 mask 7 compatible 9 agnus 0 size 0 denise 0"},
        {adm::AmigaModel::A1200, "puae_chipset", "ecs", 0x20,
         "denise $FFFC mask 3 compatible 9 agnus 0 size 0 denise 0"},
        {adm::AmigaModel::A1200, "puae_agnus_model", "velvet", 0x00,
         "denise $FFFC mask 7 compatible 9 agnus 1 size 0 denise 0"},
        {adm::AmigaModel::A1200, "puae_denise_model", "ecs", 0x23,
         "denise $00F8 mask 7 compatible 9 agnus 0 size 0 denise 5"},
        {adm::AmigaModel::A1200, "puae_agnus_size", "1m", 0x23,
         "denise $00F8 mask 7 compatible 9 agnus 0 size 2 denise 0"},
        {adm::AmigaModel::A1200, "puae_chipset_compatible", "A600", 0x23,
         "denise $00F8 mask 7 compatible 7 agnus 0 size 0 denise 0"},
        {adm::AmigaModel::A500, "puae_chipset", "ecs_agnus", 0x20,
         "denise $0000 mask 1 compatible 5 agnus 0 size 0 denise 0"},
    };
    auto run = [&](const std::string& path, const Case& c) {
        Seen s;
        auto emulator = std::make_unique<adm::AmigaEmulator>();
        emulator->SetMuted(true);
        emulator->SetSystemDirectory(fs::absolute("emulation").string());
        EXPECT_TRUE(emulator->SelectModelPreset(c.model));
        if (c.option)
            emulator->SetUserVariable(c.option, c.value);
        EXPECT_TRUE(emulator->LoadCore(path));
        EXPECT_TRUE(emulator->LoadADF(disk));
        for (int frame = 0; frame < 1500 && !s.ran; ++frame) {
            emulator->StepOneFrame(false);
            for (const auto& region : emulator->GetMemoryRegions()) {
                if (region.amigaAddr != 0 || !region.hostPtr || region.size < 0x400)
                    continue;
                const auto* m = static_cast<const uint8_t*>(region.hostPtr);
                s.ran = std::memcmp(m + 0x300, "PKD1", 4) == 0;
                s.vposr = uint16_t((m[0x304] << 8) | m[0x305]);
                s.deniseid = uint16_t((m[0x306] << 8) | m[0x307]);
            }
        }
        if (const auto config = emulator->GetMachineConfig())
            s.config = *config;
        emulator->UnloadCore();
        return s;
    };
    for (const Case& c : cases) {
        SCOPED_TRACE(std::string(c.model == adm::AmigaModel::A500 ? "A500 " : "A1200 ") +
                     (c.option ? std::string(c.option) + "=" + c.value : "as it comes"));
        const Seen s = run(corePath, c);
        ASSERT_TRUE(s.ran) << "the probe never ran";
        EXPECT_EQ((s.vposr >> 8) & 0x7F, c.agnusId) << std::hex << s.vposr;
        char text[160];
        // An OCS Denise has no ID: the bus's last value, left out.
        std::snprintf(
            text, sizeof(text), "denise $%04X mask %d compatible %d agnus %d size %d denise %d",
            c.model == adm::AmigaModel::A500 ? 0u : unsigned(s.deniseid), s.config.chipsetMask,
            s.config.compatible, s.config.agnusModel, s.config.agnusSize, s.config.deniseModel);
        EXPECT_EQ(std::string(text), c.seen);
    }
    std::error_code ignored;
    fs::remove_all(dir, ignored);
}

// A blank ISO 9660 disc of 40 sectors: a primary volume descriptor and its terminator.
static std::vector<char> BlankIso()
{
    std::vector<char> image(2048 * 40, 0);
    const char pvd[7] = {'\x01', 'C', 'D', '0', '0', '1', '\x01'};
    std::copy(pvd, pvd + 7, image.begin() + 2048 * 16);
    const char end[7] = {'\xFF', 'C', 'D', '0', '0', '1', '\x01'};
    std::copy(end, end + 7, image.begin() + 2048 * 17);
    return image;
}

static bool CdTraceDelivered(const adm::core::CdTraceRecord& r)
{
    return (r.flags & adm::core::kCdTraceDataRead) && r.units > 0;
}

// A CD32 on `corePath` with `image` in its drive, run until the drive has delivered a data sector
// (3000 frames at most): the CD trace up to then.
static std::vector<adm::core::CdTraceRecord> Cd32TraceUntilARead(const std::string& corePath,
                                                                 const fs::path& image)
{
    std::vector<adm::core::CdTraceRecord> trace;
    auto emulator = std::make_unique<adm::AmigaEmulator>();
    emulator->SetMuted(true);
    emulator->SetSystemDirectory(fs::absolute("emulation").string());
    EXPECT_TRUE(emulator->SelectModelPreset(adm::AmigaModel::CD32));
    EXPECT_TRUE(emulator->LoadCore(corePath));
    EXPECT_TRUE(emulator->HasCdTrace()) << corePath;
    adm::core::EmulatorLaunchProfile profile = emulator->CreateLaunchProfile();
    profile.modelId = "CD32";
    profile.cdImage = image;
    std::string error;
    EXPECT_TRUE(emulator->StartHostMountProfile(profile, error)) << error;
    for (int i = 0; i < 3000; i += 10) {
        for (int j = 0; j < 10; ++j)
            emulator->StepOneFrame(false);
        trace = emulator->GetCdTrace();
        if (std::any_of(trace.begin(), trace.end(), CdTraceDelivered))
            break;
    }
    emulator->ClearCdTrace();
    EXPECT_TRUE(emulator->GetCdTrace().empty()) << corePath;
    emulator->UnloadCore();
    return trace;
}

// The commands up to the first data read that delivered a sector: the bytes sent, the reply's
// first 16 bytes and the flags. Unsolicited replies (the media status) come when the timing says;
// they are left out.
static std::vector<std::string> CdTraceCommands(const std::vector<adm::core::CdTraceRecord>& trace)
{
    std::vector<std::string> out;
    for (const adm::core::CdTraceRecord& r : trace) {
        if (r.flags & adm::core::kCdTraceUnsolicited)
            continue;
        out.push_back(adm::core::CdTraceBytes(r.bytes, r.len) + " -> " +
                      adm::core::CdTraceBytes(r.reply, r.replyLen) + " flags " +
                      std::to_string(r.flags));
        if (CdTraceDelivered(r))
            break;
    }
    return out;
}

static std::string SideBySide(const std::vector<std::string>& left,
                              const std::vector<std::string>& right)
{
    std::string listing;
    for (size_t i = 0; i < std::max(left.size(), right.size()); ++i)
        listing += (i < left.size() ? left[i] : std::string("-")) + "   |   " +
                   (i < right.size() ? right[i] : std::string("-")) + "\n";
    return listing;
}

// The commands PuAE's CD32 sent the blank disc up to its first data read, with their replies
// (CdTraceCommands): the WinUAE core's were the same at the cutover.
static const std::vector<std::string>& BlankDiscCommands()
{
    static const std::vector<std::string> commands = {
        "15.00.EA ->  flags 0",
        "27.D8 -> 27.01.43.48.49.4E.4F.4E.20.20.4F.2D.36.35.38.2D flags 0",
        "35.01.C9 ->  flags 0",
        "44.00.00.00.00.00.00.03.00.00.00.00.B8 -> 44.00.BB flags 16",
        "53.AC -> 53.01.AB flags 0",
        "65.00.9A ->  flags 0",
        "75.01.89 ->  flags 0",
        "84.00.00.00.00.00.00.03.00.00.00.00.78 -> 84.00.7B flags 16",
        "95.01.69 ->  flags 0",
        "A5.00.5A ->  flags 0",
        "B5.01.49 ->  flags 0",
        "C5.00.3A ->  flags 0",
        "D5.01.29 ->  flags 0",
        "E5.00.1A ->  flags 0",
        "F5.01.09 ->  flags 0",
        "15.00.EA ->  flags 0",
        "25.01.D9 ->  flags 0",
        "35.00.CA ->  flags 0",
        "42.BD -> 42.01.BC flags 0",
        "55.00.AA ->  flags 0",
        "65.01.99 ->  flags 0",
        "74.00.02.16.00.02.40.80.00.00.04.00.AD -> 74.02.89 flags 8",
    };
    return commands;
}

// The lines as C++ string literals, to bless them.
static std::string Quoted(const std::vector<std::string>& lines)
{
    std::string out;
    for (const auto& line : lines)
        out += "\"" + line + "\",\n";
    return out;
}

// The finishing run's part D2 (PuAE's 1690): a CD32 with a blank ISO 9660 disc in its drive. Its
// Kickstart asks the drive who it is, reads the TOC and reads the data track, and each command it
// sends is traced: the same commands in the same order as on PuAE, with the same bytes and
// replies, and each stage after the one before.
TEST(NativeCoreHost, TheCdTraceIsTheBlankDiscs)
{
    using adm::core::CdTraceRecord;
    const std::string corePath = WinuaeCorePath();
    if (corePath.empty())
        GTEST_SKIP() << "PEEKABOO_TEST_WINUAE_CORE is not set";
    if (!fs::is_regular_file(fs::absolute("emulation") / "kick40060.CD32") ||
        !fs::is_regular_file(fs::absolute("emulation") / "kick40060.CD32.ext"))
        GTEST_SKIP() << "no CD32 ROMs in emulation/";
    const fs::path dir = fs::temp_directory_path() / "peekaboo-native-cdtrace";
    std::error_code ignored;
    fs::remove_all(dir, ignored);
    fs::create_directories(dir);
    const fs::path iso = dir / "blank.iso";
    {
        const std::vector<char> image = BlankIso();
        std::ofstream(iso, std::ios::binary).write(image.data(), std::streamsize(image.size()));
    }
    const auto onFork = Cd32TraceUntilARead(corePath, iso);
    fs::remove_all(dir, ignored);
    ASSERT_TRUE(std::any_of(onFork.begin(), onFork.end(), CdTraceDelivered)) << "no data read";
    const auto f = CdTraceCommands(onFork);
    EXPECT_EQ(f, BlankDiscCommands()) << "the core | PuAE\n"
                                      << SideBySide(f, BlankDiscCommands()) << Quoted(f);
    uint64_t lastAccepted = 0;
    for (const CdTraceRecord& r : onFork) {
        if (r.flags & adm::core::kCdTraceUnsolicited) {
            EXPECT_FALSE(r.t[adm::core::kCdAccepted].Set()) << "seq " << r.seq;
            EXPECT_TRUE(r.t[adm::core::kCdReplied].Set()) << "seq " << r.seq;
            continue;
        }
        ASSERT_TRUE(r.t[adm::core::kCdAccepted].Set()) << "seq " << r.seq;
        EXPECT_GT(r.t[adm::core::kCdAccepted].cck, lastAccepted) << "seq " << r.seq;
        lastAccepted = r.t[adm::core::kCdAccepted].cck;
        if (r.t[adm::core::kCdExecuted].Set()) {
            EXPECT_GE(r.t[adm::core::kCdExecuted].cck, r.t[adm::core::kCdAccepted].cck);
        }
        if (r.t[adm::core::kCdReplied].Set()) {
            ASSERT_TRUE(r.t[adm::core::kCdExecuted].Set()) << "replied, never run: " << r.seq;
            EXPECT_GE(r.t[adm::core::kCdReplied].cck, r.t[adm::core::kCdExecuted].cck);
        }
        if (r.t[adm::core::kCdFirstUnit].Set()) {
            EXPECT_TRUE(r.flags & adm::core::kCdTraceDataRead) << "seq " << r.seq;
        }
    }
}

// An uncompressed CHD (v5) of a one-track MODE1 disc, laid out as MAME's chdman lays out a CD:
// 2448-byte frames (2048 bytes of data, then zeros: no subcode), eight frames a hunk, the track's
// frames padded to a multiple of four, and the track described by CHT2 metadata. Each map entry
// is its hunk's offset in hunks, so the data starts on a hunk boundary. The header's SHA-1s are
// left zero: neither reader (MAME's chd.cpp on the fork, libchdr on PuAE) checks them on open.
static void WriteCdChd(const fs::path& path, const std::vector<char>& iso)
{
    constexpr uint32_t kFrame = 2448;
    constexpr uint32_t kHunk = 8 * kFrame;
    const uint32_t frames = uint32_t(iso.size() / 2048);
    const uint64_t logical = uint64_t((frames + 3) / 4 * 4) * kFrame;
    const uint32_t hunks = uint32_t((logical + kHunk - 1) / kHunk);
    const std::string meta = "TRACK:1 TYPE:MODE1 SUBTYPE:NONE FRAMES:" + std::to_string(frames) +
                             " PREGAP:0 PGTYPE:MODE1 PGSUB:NONE POSTGAP:0";
    std::vector<uint8_t> out(124, 0);
    const auto put32 = [&out](size_t at, uint32_t v) {
        for (int i = 0; i < 4; ++i)
            out[at + i] = uint8_t(v >> (24 - 8 * i));
    };
    const auto put64 = [&put32](size_t at, uint64_t v) {
        put32(at, uint32_t(v >> 32));
        put32(at + 4, uint32_t(v));
    };
    const uint64_t metaAt = 124 + uint64_t(hunks) * 4;
    const uint64_t firstHunk = (metaAt + 16 + meta.size() + 1 + kHunk - 1) / kHunk;
    std::memcpy(out.data(), "MComprHD", 8);
    put32(8, 124); // the header's length
    put32(12, 5);  // version; 16-31, the four compressors, zero: uncompressed
    put64(32, logical);
    put64(40, 124); // the map, after the header
    put64(48, metaAt);
    put32(56, kHunk); // hunk bytes
    put32(60, kFrame);
    out.resize(metaAt + 16, 0);
    for (uint32_t h = 0; h < hunks; ++h)
        put32(124 + size_t(h) * 4, uint32_t(firstHunk + h));
    // The metadata entry: tag, flags (1: in the checksum) over a 24-bit length, the next entry's
    // offset (none), then the text with its NUL.
    std::memcpy(&out[metaAt], "CHT2", 4);
    put32(metaAt + 4, 0x01000000u | uint32_t(meta.size() + 1));
    out.insert(out.end(), meta.begin(), meta.end());
    out.push_back(0);
    out.resize(firstHunk * kHunk, 0);
    for (uint32_t frame = 0; frame < hunks * 8; ++frame) {
        const size_t at = out.size();
        out.resize(at + kFrame, 0);
        if (frame < frames)
            std::memcpy(&out[at], &iso[size_t(frame) * 2048], 2048);
    }
    std::ofstream(path, std::ios::binary)
        .write(reinterpret_cast<const char*>(out.data()), std::streamsize(out.size()));
}

// The finishing run's part E1: CHD, MAME's compressed hunks format, which the fork reads once it
// has libFLAC (WITH_CHD); PuAE read it through libchdr. The blank disc of TheCdTraceIsTheBlankDiscs
// as an uncompressed CHD: the CD32's Kickstart sends the same commands, and gets the same replies,
// as with the ISO, up to its first sector read; and they are the ones PuAE's got.
TEST(NativeCoreHost, AChdIsReadAsItsIso)
{
    const std::string corePath = WinuaeCorePath();
    if (corePath.empty())
        GTEST_SKIP() << "PEEKABOO_TEST_WINUAE_CORE is not set";
    if (!fs::is_regular_file(fs::absolute("emulation") / "kick40060.CD32") ||
        !fs::is_regular_file(fs::absolute("emulation") / "kick40060.CD32.ext"))
        GTEST_SKIP() << "no CD32 ROMs in emulation/";
    const fs::path dir = fs::temp_directory_path() / "peekaboo-native-chd";
    std::error_code ignored;
    fs::remove_all(dir, ignored);
    fs::create_directories(dir);
    const std::vector<char> image = BlankIso();
    const fs::path iso = dir / "blank.iso";
    std::ofstream(iso, std::ios::binary).write(image.data(), std::streamsize(image.size()));
    const fs::path chd = dir / "blank.chd";
    WriteCdChd(chd, image);
    const auto readOne = [](const std::vector<adm::core::CdTraceRecord>& trace) {
        return std::any_of(trace.begin(), trace.end(), CdTraceDelivered);
    };
    const auto chdTrace = Cd32TraceUntilARead(corePath, chd);
    const auto iso9660 = CdTraceCommands(Cd32TraceUntilARead(corePath, iso));
    fs::remove_all(dir, ignored);
    ASSERT_TRUE(readOne(chdTrace)) << "the core never read a sector from the CHD";
    const auto chdCommands = CdTraceCommands(chdTrace);
    EXPECT_EQ(chdCommands, iso9660) << "CHD | ISO\n" << SideBySide(chdCommands, iso9660);
    EXPECT_EQ(chdCommands, BlankDiscCommands()) << "CHD | PuAE's\n"
                                                << SideBySide(chdCommands, BlankDiscCommands());
}

// The finishing run's part E1: an SCP flux image (scp.cpp). A boot block (p5/scpprobe.s) reads
// cylinder 79, head 1 through trackdisk, adds its longs and stores at $300 'PKS1', the sum,
// io_Error and io_Actual. The disk as an ADF, and as an SCP made from it here: each track
// trackdisk's MFM with its clock bits, read back as flux at 25 ns a tick, one revolution. From
// both images the track comes back whole with the bytes the test put there, as on PuAE.
TEST(NativeCoreHost, AnScpIsReadAsItsAdf)
{
    const std::string corePath = WinuaeCorePath();
    if (corePath.empty())
        GTEST_SKIP() << "PEEKABOO_TEST_WINUAE_CORE is not set";
    if (!fs::is_regular_file(fs::absolute("emulation") / "kick34005.A500"))
        GTEST_SKIP() << "no A500 Kickstart in emulation/";
    static const uint8_t code[] = {
        0x24, 0x49, 0x20, 0x3c, 0x00, 0x00, 0x16, 0x00, 0x22, 0x3c, 0x00, 0x01, 0x00, 0x02, 0x4e,
        0xae, 0xff, 0x3a, 0x26, 0x40, 0x4a, 0x80, 0x67, 0x5a, 0x22, 0x4a, 0x33, 0x7c, 0x00, 0x02,
        0x00, 0x1c, 0x23, 0x7c, 0x00, 0x00, 0x16, 0x00, 0x00, 0x24, 0x23, 0x4b, 0x00, 0x28, 0x23,
        0x7c, 0x00, 0x0d, 0xaa, 0x00, 0x00, 0x2c, 0x4e, 0xae, 0xfe, 0x38, 0x1e, 0x2a, 0x00, 0x1f,
        0x48, 0x87, 0x48, 0xc7, 0x2c, 0x2a, 0x00, 0x20, 0x20, 0x4b, 0x7a, 0x00, 0x34, 0x3c, 0x05,
        0x7f, 0xda, 0x98, 0x51, 0xca, 0xff, 0xfc, 0x22, 0x4a, 0x33, 0x7c, 0x00, 0x09, 0x00, 0x1c,
        0x42, 0xa9, 0x00, 0x24, 0x4e, 0xae, 0xfe, 0x38, 0x41, 0xf8, 0x03, 0x00, 0x20, 0xfc, 0x50,
        0x4b, 0x53, 0x31, 0x20, 0xc5, 0x20, 0xc7, 0x20, 0xc6, 0x60, 0xfe};
    const fs::path dir = fs::temp_directory_path() / "peekaboo-native-scp";
    std::error_code ignored;
    fs::remove_all(dir, ignored);
    fs::create_directories(dir);
    std::vector<uint8_t> adf;
    {
        std::ifstream in(BootBlockDisk(dir / "probe.adf", code, sizeof(code)), std::ios::binary);
        adf.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    fs::remove_all(dir, ignored);
    ASSERT_EQ(adf.size(), 901120u);
    constexpr size_t kTrackBytes = 11 * 512;
    uint8_t* far = &adf[159 * kTrackBytes];
    for (size_t i = 0; i < kTrackBytes; ++i)
        far[i] = uint8_t(i * 7 + (i >> 9) * 13 + 3);
    uint32_t expected = 0;
    for (size_t i = 0; i < kTrackBytes; i += 4)
        expected += (uint32_t(far[i]) << 24) | (uint32_t(far[i + 1]) << 16) |
                    (uint32_t(far[i + 2]) << 8) | far[i + 3];

    // The SCP: version 1.8, Amiga DD, one revolution, tracks 0-159 (cylinder * 2 + head), flux
    // from the index, 16-bit counts of 25 ns. A 2 us cell is 80 ticks.
    std::vector<uint8_t> scp = {'S', 'C', 'P', 0x18, 0x80, 1, 0, 159, 0x01, 0, 0, 0, 0, 0, 0, 0};
    scp.resize(0x10 + 168 * 4, 0);
    const auto putLe32 = [&scp](size_t at, uint32_t v) {
        for (int i = 0; i < 4; ++i)
            scp[at + i] = uint8_t(v >> (8 * i));
    };
    for (int track = 0; track < 160; ++track) {
        std::vector<std::array<uint8_t, 512>> sectors(11);
        for (int s = 0; s < 11; ++s)
            std::memcpy(sectors[s].data(), &adf[(size_t(track) * 11 + s) * 512], 512);
        // trackdisk's own gap: 11 sectors and 700 bytes make a 12668-byte track, 203 ms.
        const auto mfm =
            adm::core::AmigaMfmDecoder::EncodeWritableTrack(uint8_t(track), sectors, 700);
        std::vector<uint8_t> flux;
        uint32_t ticks = 0;
        const auto reversal = [&flux, &ticks](size_t cells) {
            flux.push_back(uint8_t((cells * 80) >> 8));
            flux.push_back(uint8_t(cells * 80));
            ticks += uint32_t(cells * 80);
        };
        size_t last = 0;
        const size_t bits = mfm.size() * 8;
        for (size_t bit = 0; bit < bits; ++bit) {
            if ((mfm[bit >> 3] >> (7 - (bit & 7))) & 1u) { // a reversal at every 1 cell
                reversal(bit + 1 - last);
                last = bit + 1;
            }
        }
        if (last < bits) // the cells after the last one, to the next revolution's first (its gap's)
            reversal(bits - last + 1);
        putLe32(0x10 + size_t(track) * 4, uint32_t(scp.size()));
        const size_t at = scp.size();
        scp.insert(scp.end(), {'T', 'R', 'K', uint8_t(track)});
        scp.resize(at + 16, 0);
        putLe32(at + 4, ticks);                     // the revolution's duration
        putLe32(at + 8, uint32_t(flux.size() / 2)); // its flux entries
        putLe32(at + 12, 16);                       // where they are, from "TRK"
        scp.insert(scp.end(), flux.begin(), flux.end());
    }

    struct Read
    {
        bool ran = false;
        uint32_t sum = 0;
        int32_t error = -1;
        uint32_t actual = 0;
    };
    const auto run = [](const std::string& path, const std::vector<uint8_t>& image,
                        const std::string& ext) {
        Read r;
        auto emulator = std::make_unique<adm::AmigaEmulator>();
        emulator->SetMuted(true);
        emulator->SetSystemDirectory(fs::absolute("emulation").string());
        EXPECT_TRUE(emulator->SelectModelPreset(adm::AmigaModel::A500));
        EXPECT_TRUE(emulator->LoadCore(path));
        EXPECT_TRUE(emulator->LoadADF(image, ext));
        const auto be32 = [](const uint8_t* p) {
            return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
        };
        for (int frame = 0; frame < 3000 && !r.ran; ++frame) {
            emulator->StepOneFrame(false);
            for (const auto& region : emulator->GetMemoryRegions()) {
                if (region.amigaAddr != 0 || !region.hostPtr || region.size < 0x400)
                    continue;
                const auto* m = static_cast<const uint8_t*>(region.hostPtr);
                if (std::memcmp(m + 0x300, "PKS1", 4) == 0) {
                    r.ran = true;
                    r.sum = be32(m + 0x304);
                    r.error = int32_t(be32(m + 0x308));
                    r.actual = be32(m + 0x30C);
                }
            }
        }
        emulator->UnloadCore();
        return r;
    };
    for (const char* ext : {"adf", "scp"}) {
        SCOPED_TRACE(ext);
        const Read r = run(corePath, ext == std::string("adf") ? adf : scp, ext);
        ASSERT_TRUE(r.ran) << "the boot block never stored its result";
        EXPECT_EQ(r.error, 0);
        EXPECT_EQ(r.actual, kTrackBytes);
        EXPECT_EQ(r.sum, expected);
    }
}

// The finishing run's part E2 (PuAE's 1220): MIDI over the serial port. A boot block sets the
// UART to MIDI speed (SERPER $71, 31113 baud, which the table rounds to 31400) or to 9600, with
// the host's MIDI out a device no machine has (4000), so no device opens and nothing sounds: at
// MIDI speed the core tries it and says why it failed, in PuAE's words; at 9600 it doesn't try.
TEST(NativeCoreHost, TheMidiDevicesAreTried)
{
    const std::string corePath = WinuaeCorePath();
    if (corePath.empty())
        GTEST_SKIP() << "PEEKABOO_TEST_WINUAE_CORE is not set";
    if (!fs::is_regular_file(fs::absolute("emulation") / "kick34005.A500"))
        GTEST_SKIP() << "no A500 Kickstart in emulation/";
    struct Seen
    {
        bool ran = false;
        bool midiCap = false;
        std::optional<adm::core::HostPortsStatus> status;
    };
    auto run = [&](const std::string& path, uint16_t serper, int out) {
        // move.w #serper,$dff032; move.l #'PKM1',$300; bra.s *
        const uint8_t code[] = {0x33,
                                0xFC,
                                uint8_t(serper >> 8),
                                uint8_t(serper),
                                0x00,
                                0xDF,
                                0xF0,
                                0x32,
                                0x23,
                                0xFC,
                                0x50,
                                0x4B,
                                0x4D,
                                0x31,
                                0x00,
                                0x00,
                                0x03,
                                0x00,
                                0x60,
                                0xFE};
        const fs::path dir = fs::temp_directory_path() / "peekaboo-native-midi";
        fs::create_directories(dir);
        const fs::path diskPath = BootBlockDisk(dir / "midi.adf", code, sizeof(code));
        std::ifstream in(diskPath, std::ios::binary);
        const std::vector<uint8_t> disk((std::istreambuf_iterator<char>(in)),
                                        std::istreambuf_iterator<char>());
        Seen s;
        auto emulator = std::make_unique<adm::AmigaEmulator>();
        emulator->SetMuted(true);
        emulator->SetSystemDirectory(fs::absolute("emulation").string());
        EXPECT_TRUE(emulator->SelectModelPreset(adm::AmigaModel::A500));
        emulator->SetMidiDevices(out, -1);
        EXPECT_TRUE(emulator->LoadCore(path));
        EXPECT_TRUE(emulator->LoadADF(disk));
        s.midiCap = emulator->HasMidi();
        int after = -1;
        for (int frame = 0; frame < 1500 && after < 5; ++frame) {
            emulator->StepOneFrame(false);
            if (after >= 0) {
                ++after;
                continue;
            }
            for (const auto& region : emulator->GetMemoryRegions()) {
                if (region.amigaAddr != 0 || !region.hostPtr || region.size < 0x400)
                    continue;
                const auto* m = static_cast<const uint8_t*>(region.hostPtr);
                if (std::memcmp(m + 0x300, "PKM1", 4) == 0) {
                    s.ran = true;
                    after = 0;
                }
            }
        }
        s.status = emulator->GetHostPortsStatus();
        emulator->UnloadCore();
        std::error_code ignored;
        fs::remove_all(dir, ignored);
        return s;
    };
    struct Case
    {
        uint16_t serper;
        int baud;
        bool tried;        // the UART at MIDI speed: the device is opened
        const char* error; // why it failed, in PuAE's words
    };
    for (const Case c : {Case{0x71, 31400, true, "cannot open MIDI out 4000 (error 2)"},
                         Case{0x170, 9600, false, ""}}) {
        SCOPED_TRACE("SERPER " + std::to_string(c.serper) + ", " + std::to_string(c.baud) +
                     " baud");
        const Seen s = run(corePath, c.serper, 4000);
        ASSERT_TRUE(s.ran) << "the probe never ran";
#ifndef _WIN32
        EXPECT_FALSE(s.midiCap) << "PKC_CAP_MIDI";
        GTEST_SKIP() << "the core has MIDI on Windows only";
#endif
        EXPECT_TRUE(s.midiCap) << "PKC_CAP_MIDI";
        ASSERT_TRUE(s.status && s.status->hasMidi);
        EXPECT_EQ(s.status->serialBaud, c.baud);
        EXPECT_EQ(s.status->midiOutDevice, 4000);
        EXPECT_EQ(s.status->midiInDevice, -1);
        EXPECT_FALSE(s.status->midiActive);
        EXPECT_EQ(!s.status->midiError.empty(), c.tried) << s.status->midiError;
        EXPECT_EQ(s.status->midiError, c.error);
        EXPECT_EQ(s.status->midiOutMessages, 0u);
    }
}

// The finishing run's part E3 (PuAE's 1230/1240): the network, from a program the startup-sequence
// runs (p5/netprobe_exe.s in the run's scratch): bsdsocket.library and uaenet.device are residents
// Kickstart 3.1 starts after DOS, so a boot block is too early. It opens bsdsocket.library, makes
// a TCP socket and closes it, asks expansion.library for the A2065 (Commodore 514, product 112) and
// looks for uaenet.device in exec's device list, then writes "PKN1" at $300. Nothing goes on the
// wire: SLIRP's NAT starts with the card, and the socket is never connected. Off, none of them is
// there; on, all three are, as on PuAE.
TEST(NativeCoreHost, TheNetworkIsThereWhenOn)
{
    const std::string corePath = WinuaeCorePath();
    if (corePath.empty())
        GTEST_SKIP() << "PEEKABOO_TEST_WINUAE_CORE is not set";
    if (!fs::is_regular_file(fs::absolute("emulation") / "kick40068.A1200"))
        GTEST_SKIP() << "no A1200 Kickstart in emulation/";
    const uint8_t probe[] = {
        0x00, 0x00, 0x03, 0xF3, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x3C, 0x00, 0x00, 0x03, 0xE9, 0x00, 0x00,
        0x00, 0x3C, 0x45, 0xF8, 0x03, 0x00, 0x42, 0xAA, 0x00, 0x04, 0x25, 0x7C, 0xFF, 0xFF, 0xFF,
        0xFF, 0x00, 0x08, 0x42, 0xAA, 0x00, 0x0C, 0x42, 0xAA, 0x00, 0x10, 0x42, 0xAA, 0x00, 0x14,
        0x25, 0x7C, 0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0x18, 0x2C, 0x78, 0x00, 0x04, 0x43, 0xFA, 0x00,
        0x92, 0x70, 0x00, 0x4E, 0xAE, 0xFD, 0xD8, 0x25, 0x40, 0x00, 0x04, 0x67, 0x24, 0x2C, 0x40,
        0x70, 0x02, 0x72, 0x01, 0x74, 0x00, 0x4E, 0xAE, 0xFF, 0xE2, 0x25, 0x40, 0x00, 0x08, 0x6B,
        0x08, 0x4E, 0xAE, 0xFF, 0x88, 0x25, 0x40, 0x00, 0x18, 0x22, 0x4E, 0x2C, 0x78, 0x00, 0x04,
        0x4E, 0xAE, 0xFE, 0x62, 0x2C, 0x78, 0x00, 0x04, 0x43, 0xFA, 0x00, 0x6C, 0x70, 0x00, 0x4E,
        0xAE, 0xFD, 0xD8, 0x4A, 0x80, 0x67, 0x28, 0x2C, 0x40, 0x91, 0xC8, 0x20, 0x3C, 0x00, 0x00,
        0x02, 0x02, 0x72, 0x70, 0x4E, 0xAE, 0xFF, 0xB8, 0x25, 0x40, 0x00, 0x0C, 0x67, 0x08, 0x20,
        0x40, 0x25, 0x68, 0x00, 0x20, 0x00, 0x10, 0x22, 0x4E, 0x2C, 0x78, 0x00, 0x04, 0x4E, 0xAE,
        0xFE, 0x62, 0x2C, 0x78, 0x00, 0x04, 0x4E, 0xAE, 0xFF, 0x7C, 0x41, 0xEE, 0x01, 0x5E, 0x43,
        0xFA, 0x00, 0x3C, 0x4E, 0xAE, 0xFE, 0xEC, 0x25, 0x40, 0x00, 0x14, 0x4E, 0xAE, 0xFF, 0x76,
        0x24, 0xBC, 0x50, 0x4B, 0x4E, 0x31, 0x70, 0x00, 0x4E, 0x75, 0x62, 0x73, 0x64, 0x73, 0x6F,
        0x63, 0x6B, 0x65, 0x74, 0x2E, 0x6C, 0x69, 0x62, 0x72, 0x61, 0x72, 0x79, 0x00, 0x65, 0x78,
        0x70, 0x61, 0x6E, 0x73, 0x69, 0x6F, 0x6E, 0x2E, 0x6C, 0x69, 0x62, 0x72, 0x61, 0x72, 0x79,
        0x00, 0x75, 0x61, 0x65, 0x6E, 0x65, 0x74, 0x2E, 0x64, 0x65, 0x76, 0x69, 0x63, 0x65, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x03, 0xF2};
    const fs::path root = fs::temp_directory_path() / "peekaboo-native-net";
    std::error_code ignored;
    fs::remove_all(root, ignored);
    fs::create_directories(root / "s");
    std::ofstream(root / "s" / "startup-sequence", std::ios::binary) << "probe\n"; // LF only
    std::ofstream(root / "probe", std::ios::binary)
        .write(reinterpret_cast<const char*>(probe), sizeof(probe));
    struct Seen
    {
        bool ran = false, bsdsocketCap = false, cardCap = false;
        uint32_t base = 0, socket = 0, configDev = 0, boardAddr = 0, uaenet = 0, closed = 0;
    };
    auto run = [&](const std::string& path, bool on) {
        Seen s;
        auto emulator = std::make_unique<adm::AmigaEmulator>();
        emulator->SetMuted(true);
        emulator->SetSystemDirectory(fs::absolute("emulation").string());
        EXPECT_TRUE(emulator->SelectModelPreset(adm::AmigaModel::A1200));
        if (on) {
            emulator->SetUserVariable("puae_bsdsocket", "enabled");
            emulator->SetUserVariable("puae_a2065", "slirp");
            emulator->SetUserVariable("puae_sana2", "enabled");
        }
        EXPECT_TRUE(emulator->LoadCore(path));
        s.bsdsocketCap = emulator->HasBsdsocket();
        s.cardCap = emulator->HasNetworkCard();
        adm::core::EmulatorLaunchProfile profile = emulator->CreateLaunchProfile();
        profile.mounts = {adm::core::DefaultHostMount(adm::core::HostMountDevice::DH0)};
        profile.mounts[0].enabled = true;
        profile.mounts[0].readOnly = true;
        profile.mounts[0].hostDirectory = root;
        profile.mounts[0].volumeLabel = "Net";
        profile.mounts[0].bootPriority = 5;
        profile.bootIntent = adm::core::EmulatorBootIntent::Directory;
        std::string error;
        EXPECT_TRUE(emulator->StartHostMountProfile(profile, error)) << error;
        auto word = [](const uint8_t* m) {
            return uint32_t(m[0]) << 24 | uint32_t(m[1]) << 16 | uint32_t(m[2]) << 8 | m[3];
        };
        for (int frame = 0; frame < 2000 && !s.ran; ++frame) {
            emulator->StepOneFrame(false);
            for (const auto& region : emulator->GetMemoryRegions()) {
                if (region.amigaAddr != 0 || !region.hostPtr || region.size < 0x400)
                    continue;
                const auto* m = static_cast<const uint8_t*>(region.hostPtr) + 0x300;
                if (std::memcmp(m, "PKN1", 4) != 0)
                    continue;
                s.ran = true;
                s.base = word(m + 4);
                s.socket = word(m + 8);
                s.configDev = word(m + 12);
                s.boardAddr = word(m + 16);
                s.uaenet = word(m + 20);
                s.closed = word(m + 24);
            }
        }
        emulator->UnloadCore();
        return s;
    };
    for (const bool on : {false, true}) {
        SCOPED_TRACE(on ? "bsdsocket, the A2065 on SLIRP, uaenet.device" : "no network");
        const Seen s = run(corePath, on);
        ASSERT_TRUE(s.ran) << "the probe never ran";
        EXPECT_TRUE(s.bsdsocketCap) << "PKC_FEATURE_BSDSOCKET";
        EXPECT_TRUE(s.cardCap) << "PKC_FEATURE_A2065";
        EXPECT_EQ(s.base != 0, on) << std::hex << s.base;
        EXPECT_EQ(s.configDev != 0, on);
        EXPECT_EQ(s.uaenet != 0, on);
        if (on) {
            EXPECT_GE(int32_t(s.socket), 0) << "a descriptor";
            EXPECT_LT(int32_t(s.socket), 64) << "a descriptor";
            EXPECT_EQ(s.closed, 0u);
        }
        // socket(), CloseSocket() and the board's address, as PuAE's were.
        char text[96];
        std::snprintf(text, sizeof(text), "socket %u closed %u board $%X", s.socket, s.closed,
                      s.boardAddr);
        EXPECT_EQ(std::string(text), on ? "socket 0 closed 0 board $E90000"
                                        : "socket 4294967295 closed 4294967295 board $0");
    }
    fs::remove_all(root, ignored);
}

// The finishing run's part E4: the live drives (FloppyBridge), checked without hardware. The
// driver list is PuAE's. With no drive, the state says so. A Greaseweazle
// on a port that isn't there is taken with no machine and with one. It fails to open at the next
// vertical blank, in PuAE's words (the host never lets a driver search the ports, so no real port
// is opened). The shutdown action leaves the drive empty, machine or not. And the core's image
// unloads after it, as a second machine shows (F23: one machine an image).
TEST(NativeCoreHost, TheLiveDrivesWithoutHardware)
{
    const std::string corePath = WinuaeCorePath();
    if (corePath.empty())
        GTEST_SKIP() << "PEEKABOO_TEST_WINUAE_CORE is not set";
    using Status = adm::AmigaEmulator::BridgeStatus;
    adm::AmigaEmulator::BridgeConfig cfg;
    cfg.driverIndex = 1; // Greaseweazle
    cfg.comPort = "COM250";
    struct Seen
    {
        bool support = false, portThere = false, takenWithNoMachine = false, started = false;
        bool taken = false, idleRead = false, failedRead = false, closedRead = false;
        int stoppedWithNoMachine = -2, stopped = -2;
        std::vector<std::string> drivers, ports;
        Status idle, failed, closed;
    };
    auto run = [&](const std::string& path) {
        Seen s;
        auto emulator = std::make_unique<adm::AmigaEmulator>();
        emulator->SetMuted(true);
        emulator->SetSystemDirectory(fs::absolute("emulation").string());
        EXPECT_TRUE(emulator->SelectModelPreset(adm::AmigaModel::A500));
        EXPECT_TRUE(emulator->LoadCore(path));
        s.support = emulator->HasBridgeSupport();
        s.drivers = emulator->GetBridgeDriverList();
        s.ports = emulator->EnumBridgeComPorts();
        s.portThere = std::find(s.ports.begin(), s.ports.end(), cfg.comPort) != s.ports.end();
        if (s.portThere) {
            emulator->UnloadCore();
            return s;
        }
        s.stoppedWithNoMachine = emulator->ShutdownBridgeDrives();
        s.takenWithNoMachine = emulator->AttachBridgeDrive(1, cfg);
        emulator->DetachBridgeDrive(1);
        s.started = emulator->StartEmpty();
        if (!s.started) {
            emulator->UnloadCore();
            return s;
        }
        for (int i = 0; i < 5; ++i)
            emulator->StepOneFrame(false);
        s.idleRead = emulator->GetBridgeStatus(1, s.idle);
        s.taken = emulator->AttachBridgeDrive(1, cfg);
        for (int i = 0; i < 5; ++i)
            emulator->StepOneFrame(false);
        s.failedRead = emulator->GetBridgeStatus(1, s.failed);
        s.stopped = emulator->ShutdownBridgeDrives();
        s.closedRead = emulator->GetBridgeStatus(1, s.closed);
        emulator->StepOneFrame(false); // the machine goes on without it
        emulator->UnloadCore();
        return s;
    };
    // Not the cylinder: DF1's head has never moved here, and on PuAE it is where an earlier
    // machine in this process left it (its image stays loaded after a machine with bsdsocket:
    // debugger-test-effect.md F13), 0 on the fork, whose image is new for each machine.
    auto show = [](const Status& s) {
        return "configured " + std::to_string(s.configured) + ", opened " +
               std::to_string(s.opened) + ", disk " + std::to_string(s.diskInDrive) +
               ", protected " + std::to_string(s.writeProtected) + ", driver '" + s.driverName +
               "', error '" + s.lastError + "'";
    };
    const Seen f = run(corePath);
    if (f.portThere)
        GTEST_SKIP() << "this machine has a " << cfg.comPort;
    const Seen again = run(corePath);
    EXPECT_TRUE(f.support) << "PKC_CAP_DRIVE_BRIDGES";
    std::string drivers;
    for (const auto& d : f.drivers)
        drivers += d + "|";
    EXPECT_EQ(drivers, "DrawBridge aka Arduino Reader/Writer|Greaseweazle|SuperCard Pro|XCopy "
                       "Standalone (streaming)|XCopy Standalone (buffered)|")
        << "PuAE's list";
    EXPECT_EQ(f.stoppedWithNoMachine, 0);
    EXPECT_TRUE(f.takenWithNoMachine);
    ASSERT_TRUE(f.started);
    ASSERT_TRUE(f.idleRead && f.failedRead && f.closedRead) << "PKC_SNAP_DRIVE_BRIDGE";
    EXPECT_EQ(show(f.idle), "configured 0, opened 0, disk 0, protected 0, driver '', error ''")
        << "no drive";
    EXPECT_TRUE(f.taken);
    EXPECT_EQ(show(f.failed), "configured 1, opened 0, disk 0, protected 1, driver '', error "
                              "'Greaseweazle board was not detected.'")
        << "a drive that won't open";
    RecordProperty("failed", show(f.failed));
    EXPECT_EQ(f.stopped, 0);
    EXPECT_EQ(show(f.closed), "configured 0, opened 0, disk 0, protected 0, driver '', error ''")
        << "after the shutdown action";
    EXPECT_TRUE(again.started) << "the core's image stayed loaded after its machine";
}

// With none plugged in, the slot is empty and the button says so.
TEST(NativeCoreHost, WithNoCartridgeTheButtonSaysSo)
{
    const std::string corePath = WinuaeCorePath();
    if (corePath.empty())
        GTEST_SKIP() << "PEEKABOO_TEST_WINUAE_CORE is not set";
    auto emulator = std::make_unique<adm::AmigaEmulator>();
    emulator->SetMuted(true);
    emulator->SetSystemDirectory(fs::absolute("emulation").string());
    ASSERT_TRUE(emulator->SelectModelPreset(adm::AmigaModel::A500));
    emulator->SetUserVariable("puae_cartridge", "disabled");
    ASSERT_TRUE(emulator->LoadCore(corePath));
    ASSERT_TRUE(emulator->StartEmpty()) << emulator->GetStartError();
    for (int i = 0; i < 5; ++i)
        emulator->StepOneFrame(false);
    EXPECT_EQ(emulator->GetCartridgeKind(), 0);
    std::string why;
    EXPECT_FALSE(emulator->FreezeCartridge(&why));
    EXPECT_NE(why.find("no cartridge"), std::string::npos) << why;
}

// Phase 2 part E (Q8 #5): what the Amiga sends out of its serial port, and its KPrintF, reach
// PKC_STREAM_SERIAL_OUT as PuAE's 0250 and 0260 put them there: a probe at $70000 sends "PK"
// through SERDAT, waiting for TBE, then calls KPrintF through uaelib ($F0FF60, function 86,
// which needs the boot ROM).
TEST_F(NativeCore, TheSerialOutputStreamHasSerdatAndKPrintF)
{
    const fs::path disk = RegsProbeDisk(saveDir / "serial.adf");
    ASSERT_EQ(
        api->configure(core, (A500Text(disk.generic_string()) + "boot_rom_uae=full\n").c_str()),
        PKC_OK)
        << api->last_error();
    PkcCaps caps{};
    caps.size = sizeof(caps);
    ASSERT_EQ(api->get_caps(core, &caps), PKC_OK);
    ASSERT_NE(caps.stream_mask & (uint64_t(1) << PKC_STREAM_SERIAL_OUT), 0u);
    EXPECT_NE(caps.flags & PKC_CAP_HOST_PORTS, 0u);
    EXPECT_NE(caps.snapshot_mask & (uint64_t(1) << PKC_SNAP_HOSTIO), 0u);
    RunFrames(100);
    uint64_t cursor = 0;
    std::vector<char> bytes(4096);
    PkcStreamInfo info{};
    info.size = sizeof(info);
    ASSERT_EQ(api->stream_read(core, PKC_STREAM_SERIAL_OUT, 0, &cursor, bytes.data(), bytes.size(),
                               &info),
              PKC_OK)
        << api->last_error();
    EXPECT_EQ(info.record_size, 1u);

    const uint8_t probe[] = {
        0x4B, 0xF9, 0x00, 0xDF, 0xF0, 0x00, // lea $dff000,a5
        0x3B, 0x7C, 0x00, 0x10, 0x00, 0x32, // move.w #$10,SERPER(a5)
        0x08, 0x2D, 0x00, 0x05, 0x00, 0x18, // btst #5,SERDATR(a5): TBE
        0x67, 0xF8,                         // beq.s back
        0x3B, 0x7C, 0x01, 0x50, 0x00, 0x30, // move.w #$150,SERDAT(a5): 'P', a stop bit
        0x08, 0x2D, 0x00, 0x05, 0x00, 0x18, // btst #5,SERDATR(a5)
        0x67, 0xF8,                         // beq.s back
        0x3B, 0x7C, 0x01, 0x4B, 0x00, 0x30, // move.w #$14B,SERDAT(a5): 'K'
        0x08, 0x2D, 0x00, 0x05, 0x00, 0x18, // btst #5,SERDATR(a5)
        0x67, 0xF8,                         // beq.s back
        0x48, 0x7A, 0x00, 0x10,             // pea text(pc)
        0x48, 0x78, 0x00, 0x56,             // pea 86.w
        0x4E, 0xB9, 0x00, 0xF0, 0xFF, 0x60, // jsr $f0ff60
        0x50, 0x8F,                         // addq.l #8,sp
        0x60, 0xFE,                         // bra.s *
        'P',  'K',  'C',  ' ',  'K',  'P',  'r', 'i', 'n', 't', 'F', 0,
    };
    ASSERT_EQ(api->write_memory(core, PKC_SPACE_CPU, 0x70000, probe, sizeof(probe), 0), PKC_OK)
        << api->last_error();
    ASSERT_EQ(api->set_register(core, PKC_REG_CPU, PKC_CPU_PC, 0x70000), PKC_OK)
        << api->last_error();
    RunFrames(5);
    info = PkcStreamInfo{};
    info.size = sizeof(info);
    ASSERT_EQ(api->stream_read(core, PKC_STREAM_SERIAL_OUT, 0, &cursor, bytes.data(), bytes.size(),
                               &info),
              PKC_OK)
        << api->last_error();
    const std::string text(bytes.data(), info.count);
    EXPECT_NE(text.find("PK"), std::string::npos) << "'" << text << "'";
    EXPECT_NE(text.find("PKC KPrintF"), std::string::npos) << "'" << text << "'";
    EXPECT_EQ(cursor, info.next);
    // Drained: read again, nothing.
    ASSERT_EQ(api->stream_read(core, PKC_STREAM_SERIAL_OUT, 0, &cursor, bytes.data(), bytes.size(),
                               &info),
              PKC_OK);
    EXPECT_EQ(info.count, 0u);

    // The host's ends, with no machine change: a parallel file, reported back at the next frame.
    const fs::path prn = saveDir / "serial.prn";
    const std::string lines = "peekaboo.parallel.output=" + prn.generic_string() + "\n";
    ASSERT_EQ(api->apply_config(core, lines.c_str(), nullptr), PKC_OK) << api->last_error();
    RunFrames(2);
    std::vector<uint8_t> status(4096);
    size_t needed = 0;
    ASSERT_EQ(api->get_snapshot(core, PKC_SNAP_HOSTIO, 0, status.data(), status.size(), &needed),
              PKC_OK)
        << api->last_error();
    // PuAE's adm_hostio_status, its MIDI fields too (PKC_CAP_MIDI on Windows, the finishing
    // run's part E2); the parallel path is at 516: seven ints, the serial name, peer and error,
    // two ints.
    EXPECT_EQ(needed, 1368u);
#ifdef _WIN32
    EXPECT_EQ(caps.flags & PKC_CAP_MIDI, uint32_t(PKC_CAP_MIDI));
#else
    EXPECT_EQ(caps.flags & PKC_CAP_MIDI, 0u);
#endif
    const std::string reported(reinterpret_cast<const char*>(status.data()) + 516);
    EXPECT_EQ(reported, prn.generic_string());
}

// The second run's group 7b: Bartman's debug_*() calls, UaeLib(88, command, argument) through
// $F0FF60 (WinUAE's own uaelib trap there, which Bartman's guard accepts), with the boot ROM from
// PKC_KNOB_FORCE_BOOT_ROM. A probe registers a bitmap and a palette (command 4, a debug_resource
// struct) and unregisters the bitmap by its address (6): PuAE's 0350-0370. Then it marks idle time
// (5: debug_start_idle, debug_stop_idle), PKC_STREAM_IDLE (PuAE's 0480, group 7c).
TEST_F(NativeCore, BartmanResourcesRegisterAndClear)
{
    PkcCaps caps{};
    caps.size = sizeof(caps);
    ASSERT_EQ(api->get_caps(core, &caps), PKC_OK);
    ASSERT_NE(caps.knob_mask & (uint64_t(1) << PKC_KNOB_FORCE_BOOT_ROM), 0u);
    ASSERT_NE(caps.snapshot_mask & (uint64_t(1) << PKC_SNAP_DEBUG_RESOURCES), 0u);
    ASSERT_NE(caps.snapshot_mask & (uint64_t(1) << PKC_SNAP_DEBUG_GATE), 0u);
    ASSERT_NE(caps.action_mask & (uint64_t(1) << PKC_ACTION_CLEAR_DEBUG_RESOURCES), 0u);
    // As the host does at each core load, before the machine is configured.
    ASSERT_EQ(api->knob_set(core, PKC_KNOB_FORCE_BOOT_ROM, 0, 1), PKC_OK) << api->last_error();
    int64_t force = 0;
    ASSERT_EQ(api->knob_get(core, PKC_KNOB_FORCE_BOOT_ROM, 0, &force), PKC_OK);
    EXPECT_EQ(force, 1);
    const fs::path disk = RegsProbeDisk(saveDir / "bartman.adf");
    ASSERT_EQ(api->configure(core, A500Text(disk.generic_string()).c_str()), PKC_OK)
        << api->last_error();
    RunFrames(100);

    PkcDebugGate gate{};
    size_t needed = 0;
    ASSERT_EQ(api->get_snapshot(core, PKC_SNAP_DEBUG_GATE, 0, &gate, sizeof(gate), &needed), PKC_OK)
        << api->last_error();
    EXPECT_EQ(gate.gate_addr, 0xF0FF60u);
    EXPECT_TRUE(gate.opcode == 0x4EB9u || gate.opcode == 0xA00Eu)
        << "the word at $F0FF60 is $" << std::hex << gate.opcode;
    EXPECT_NE(gate.boot_rom_type, 0);
    EXPECT_EQ(gate.force, 1);

    auto be16 = [](std::vector<uint8_t>& b, size_t at, uint16_t v) {
        b[at] = uint8_t(v >> 8);
        b[at + 1] = uint8_t(v);
    };
    auto be32 = [&](std::vector<uint8_t>& b, size_t at, uint32_t v) {
        be16(b, at, uint16_t(v >> 16));
        be16(b, at + 2, uint16_t(v));
    };
    // vscode-amiga-debug's struct debug_resource: address, size, name[32], type, flags, width,
    // height, planes (a palette's entry count at width).
    std::vector<uint8_t> structs(0x80, 0);
    be32(structs, 0x00, 0x60000);
    be32(structs, 0x04, 40 * 256 * 5);
    std::memcpy(&structs[0x08], "pkc bitmap", 10);
    be16(structs, 0x28, 0); // a bitmap
    be16(structs, 0x2A, 1); // interleaved
    be16(structs, 0x2C, 320);
    be16(structs, 0x2E, 256);
    be16(structs, 0x30, 5);
    be32(structs, 0x40, 0x62000);
    be32(structs, 0x44, 64);
    std::memcpy(&structs[0x48], "pkc palette", 11);
    be16(structs, 0x68, 1); // a palette
    be16(structs, 0x6C, 32);
    ASSERT_EQ(api->write_memory(core, PKC_SPACE_CPU, 0x71000, structs.data(), structs.size(), 0),
              PKC_OK)
        << api->last_error();
    const uint8_t probe[] = {
        0x48, 0x79, 0x00, 0x07, 0x10, 0x00, // pea $71000: the bitmap
        0x48, 0x78, 0x00, 0x04,             // pea 4.w: register
        0x48, 0x78, 0x00, 0x58,             // pea 88.w
        0x4E, 0xB9, 0x00, 0xF0, 0xFF, 0x60, // jsr $f0ff60
        0x4F, 0xEF, 0x00, 0x0C,             // lea 12(sp),sp
        0x48, 0x79, 0x00, 0x07, 0x10, 0x40, // pea $71040: the palette
        0x48, 0x78, 0x00, 0x04,             // pea 4.w
        0x48, 0x78, 0x00, 0x58,             // pea 88.w
        0x4E, 0xB9, 0x00, 0xF0, 0xFF, 0x60, // jsr $f0ff60
        0x4F, 0xEF, 0x00, 0x0C,             // lea 12(sp),sp
        0x48, 0x79, 0x00, 0x06, 0x00, 0x00, // pea $60000: the bitmap's address
        0x48, 0x78, 0x00, 0x06,             // pea 6.w: unregister
        0x48, 0x78, 0x00, 0x58,             // pea 88.w
        0x4E, 0xB9, 0x00, 0xF0, 0xFF, 0x60, // jsr $f0ff60
        0x4F, 0xEF, 0x00, 0x0C,             // lea 12(sp),sp
        0x48, 0x78, 0x00, 0x01,             // pea 1.w: idle starts
        0x48, 0x78, 0x00, 0x05,             // pea 5.w: set_idle
        0x48, 0x78, 0x00, 0x58,             // pea 88.w
        0x4E, 0xB9, 0x00, 0xF0, 0xFF, 0x60, // jsr $f0ff60
        0x4F, 0xEF, 0x00, 0x0C,             // lea 12(sp),sp
        0x42, 0xA7,                         // clr.l -(sp): idle ends
        0x48, 0x78, 0x00, 0x05,             // pea 5.w
        0x48, 0x78, 0x00, 0x58,             // pea 88.w
        0x4E, 0xB9, 0x00, 0xF0, 0xFF, 0x60, // jsr $f0ff60
        0x4F, 0xEF, 0x00, 0x0C,             // lea 12(sp),sp
        0x60, 0xFE,                         // bra.s *
    };
    ASSERT_EQ(api->write_memory(core, PKC_SPACE_CPU, 0x70000, probe, sizeof(probe), 0), PKC_OK)
        << api->last_error();
    ASSERT_EQ(api->set_register(core, PKC_REG_CPU, PKC_CPU_PC, 0x70000), PKC_OK)
        << api->last_error();
    RunFrames(3);

    // The header alone: the generation, three changes.
    PkcSnapHeader head{};
    ASSERT_EQ(api->get_snapshot(core, PKC_SNAP_DEBUG_RESOURCES, 0, &head, sizeof(head), &needed),
              PKC_OK)
        << api->last_error();
    EXPECT_EQ(head.count, 0u);
    EXPECT_EQ(head.generation, 3u);
    EXPECT_EQ(needed, sizeof(PkcSnapHeader) + sizeof(PkcDebugResource));
    std::vector<uint8_t> buf(sizeof(PkcSnapHeader) + 4 * sizeof(PkcDebugResource));
    ASSERT_EQ(api->get_snapshot(core, PKC_SNAP_DEBUG_RESOURCES, 0, buf.data(), buf.size(), &needed),
              PKC_OK)
        << api->last_error();
    std::memcpy(&head, buf.data(), sizeof(head));
    EXPECT_EQ(head.record_size, sizeof(PkcDebugResource));
    ASSERT_EQ(head.count, 1u);
    PkcDebugResource r{};
    std::memcpy(&r, buf.data() + sizeof(head), sizeof(r));
    EXPECT_EQ(r.address, 0x62000u);
    EXPECT_EQ(r.length, 64u);
    EXPECT_STREQ(r.name, "pkc palette");
    EXPECT_EQ(r.type, 1u);
    EXPECT_EQ(r.entries, 32);
    EXPECT_EQ(r.active, 1u);

    ASSERT_EQ(api->action(core, PKC_ACTION_CLEAR_DEBUG_RESOURCES, nullptr, 0), PKC_OK)
        << api->last_error();
    ASSERT_EQ(api->get_snapshot(core, PKC_SNAP_DEBUG_RESOURCES, 0, buf.data(), buf.size(), &needed),
              PKC_OK);
    std::memcpy(&head, buf.data(), sizeof(head));
    EXPECT_EQ(head.count, 0u);
    EXPECT_EQ(head.generation, 4u);

    // The idle marks, oldest first: a start, then an end a few instructions on.
    ASSERT_NE(caps.stream_mask & (uint64_t(1) << PKC_STREAM_IDLE), 0u);
    PkcIdleRecord idle[8]{};
    uint64_t cursor = 0;
    PkcStreamInfo info{};
    info.size = sizeof(info);
    ASSERT_EQ(api->stream_read(core, PKC_STREAM_IDLE, 0, &cursor, idle, 8, &info), PKC_OK)
        << api->last_error();
    EXPECT_EQ(info.record_size, sizeof(PkcIdleRecord));
    ASSERT_EQ(info.count, 2u);
    EXPECT_EQ(idle[0].start, 1u);
    EXPECT_EQ(idle[1].start, 0u);
    EXPECT_GT(idle[1].cycle, idle[0].cycle);
    EXPECT_LT(idle[1].cycle - idle[0].cycle, 200u) << "a few instructions apart";
    ASSERT_EQ(api->stream_clear(core, PKC_STREAM_IDLE, 0), PKC_OK);
    cursor = 0;
    ASSERT_EQ(api->stream_read(core, PKC_STREAM_IDLE, 0, &cursor, idle, 8, &info), PKC_OK);
    EXPECT_EQ(info.count, 0u);
}

// The second run's part E leftover: the chipset checks (PKC_STREAM_CHIPCHECK; PuAE's 1500), from
// WinUAE's own access validator. A probe writes a read-only register, reads a write-only one and
// reads a word from a CIA: one entry each, at its instruction (the read of a write-only register
// also writes the bus's last word into it, as the chip does: unused bits set in that word are a
// fifth). The validator's write_log lines
// stay out of the log unless its console switch (`wl`) is on, and the host's own register writes
// are never noted.
// F56 (part D3): the 68040 noted the first write after set_register(PC) twice. Whether the guest
// writes twice: a read-modify-write of RAM (ADDQ) as the first instruction at the new PC, and
// the word it counts in. It did on the 68040 (with and without the MMU): its loops can park
// between two instructions with no boundary check before the next, so the PC written again at
// the boundary (F40) sent the CPU back. Fixed in phase 5's B3: once on every loop.
TEST_P(NativeCoreMachine, TheFirstWriteAfterSettingThePcHappensOnce)
{
    const fs::path disk = RegsProbeDisk(saveDir / "firstwrite.adf");
    ASSERT_EQ(api->configure(core, MachineText(disk.generic_string()).c_str()), PKC_OK)
        << api->last_error();
    RunFrames(100);
    const uint8_t zero[] = {0, 0};
    ASSERT_EQ(api->write_memory(core, PKC_SPACE_CPU, 0x70100, zero, sizeof(zero), 0), PKC_OK);
    const uint8_t probe[] = {
        0x52, 0x79, 0x00, 0x07, 0x01, 0x00, // addq.w #1,$70100
        0x60, 0xFE,                         // bra.s *
    };
    ASSERT_EQ(api->write_memory(core, PKC_SPACE_CPU, 0x70000, probe, sizeof(probe), 0), PKC_OK);
    ASSERT_EQ(api->set_register(core, PKC_REG_CPU, PKC_CPU_PC, 0x70000), PKC_OK);
    RunFrames(2);
    uint8_t word[2] = {};
    ASSERT_EQ(api->read_memory(core, PKC_SPACE_CPU, 0x70100, word, sizeof(word), PKC_MEM_PEEK),
              PKC_OK);
    EXPECT_EQ((word[0] << 8) | word[1], 1)
        << "F56: the first instruction at a PC set_register wrote runs more than once";
}

TEST_P(NativeCoreMachine, ChipsetChecksNoteMisuseQuietly)
{
    PkcCaps caps{};
    caps.size = sizeof(caps);
    ASSERT_EQ(api->get_caps(core, &caps), PKC_OK);
    ASSERT_NE(caps.stream_mask & (uint64_t(1) << PKC_STREAM_CHIPCHECK), 0u);
    const fs::path disk = RegsProbeDisk(saveDir / "chipcheck.adf");
    ASSERT_EQ(api->configure(core, MachineText(disk.generic_string()).c_str()), PKC_OK)
        << api->last_error();
    RunFrames(100);
    PkcStreamConfig on{};
    on.size = sizeof(on);
    on.flags = PKC_STREAM_ENABLE;
    ASSERT_EQ(api->stream_config(core, PKC_STREAM_CHIPCHECK, 0, &on), PKC_OK) << api->last_error();

    // The host's own write of a read-only register: not the program's.
    const uint8_t word[] = {0x12, 0x34};
    ASSERT_EQ(api->write_memory(core, PKC_SPACE_CUSTOM, 0x004, word, sizeof(word), 0), PKC_OK)
        << api->last_error();
    const uint8_t probe[] = {
        0x33, 0xFC, 0x12, 0x34, 0x00, 0xDF, 0xF0, 0x04, // move.w #$1234,$dff004: VPOSR
        0x30, 0x39, 0x00, 0xDF, 0xF1, 0x00,             // move.w $dff100,d0: BPLCON0
        0x30, 0x39, 0x00, 0xBF, 0xE0, 0x00,             // move.w $bfe000,d0: a CIA word
        0x60, 0xFE,                                     // bra.s *
    };
    ASSERT_EQ(api->write_memory(core, PKC_SPACE_CPU, 0x70000, probe, sizeof(probe), 0), PKC_OK);
    ASSERT_EQ(api->set_register(core, PKC_REG_CPU, PKC_CPU_PC, 0x70000), PKC_OK);
    RunFrames(2);

    struct Entry // PuAE's adm_cc_entry_t
    {
        uint32_t pc, addr, count, first_frame, last_frame;
        uint16_t reg, value;
        uint8_t kind, source, size, write;
    };
    static_assert(sizeof(Entry) == 28);
    auto read = [&](std::vector<Entry>& out, PkcStreamInfo& info) {
        out.assign(256, Entry{});
        uint64_t cursor = 0;
        info = PkcStreamInfo{};
        info.size = sizeof(info);
        ASSERT_EQ(
            api->stream_read(core, PKC_STREAM_CHIPCHECK, 0, &cursor, out.data(), out.size(), &info),
            PKC_OK)
            << api->last_error();
        ASSERT_EQ(info.record_size, sizeof(Entry));
        out.resize(info.count);
    };
    auto describe = [](const std::vector<Entry>& entries) {
        std::string s;
        for (const Entry& e : entries) {
            char line[128];
            std::snprintf(line, sizeof(line), "kind %u reg $%03X pc $%06X source %u count %u\n",
                          unsigned(e.kind), unsigned(e.reg), unsigned(e.pc), unsigned(e.source),
                          unsigned(e.count));
            s += line;
        }
        return s;
    };
    std::vector<Entry> got;
    PkcStreamInfo info{};
    read(got, info);
    EXPECT_NE(info.flags & PKC_STREAM_CAPTURING, 0u);
    std::map<int, Entry> byKind;
    for (const Entry& e : got)
        byKind[e.kind] = e;
    const size_t busWord = byKind.count(5) && byKind[5].pc == 0x70008u ? 1 : 0;
    ASSERT_EQ(got.size(), 3u + busWord) << describe(got);
    ASSERT_EQ(byKind.count(3), 1u); // write to a read-only register
    // F55: on the MMU loops a CPU write is noted at the next instruction's PC (reads are right).
    EXPECT_EQ(byKind[3].pc, GetParam().HasMmu() ? 0x70008u : 0x70000u);
    EXPECT_EQ(byKind[3].reg, 0x004u);
    EXPECT_EQ(byKind[3].value, 0x1234u);
    EXPECT_EQ(byKind[3].write, 1u);
    // Once on every loop (F56: the 68040 ran the first instruction after set_register(PC)
    // twice, so noted its write twice; fixed in phase 5's B3).
    EXPECT_EQ(byKind[3].count, 1u);
    ASSERT_EQ(byKind.count(4), 1u); // read of a write-only register
    EXPECT_EQ(byKind[4].pc, 0x70008u);
    EXPECT_EQ(byKind[4].reg, 0x100u);
    EXPECT_EQ(byKind[4].write, 0u);
    ASSERT_EQ(byKind.count(11), 1u); // a word from a CIA
    EXPECT_EQ(byKind[11].pc, 0x7000Eu);
    EXPECT_EQ(byKind[11].size, 2u);
    for (const Entry& e : got)
        EXPECT_EQ(e.source, 0u);
    EXPECT_EQ(CoreLog().find("read-only custom register"), std::string::npos);

    // With the console's own validator on, its lines come back too.
    char out[4096];
    size_t needed = 0;
    ASSERT_EQ(api->debug_command(core, "wl", out, sizeof(out), &needed), PKC_OK);
    ASSERT_EQ(api->stream_clear(core, PKC_STREAM_CHIPCHECK, 0), PKC_OK);
    ASSERT_EQ(api->set_register(core, PKC_REG_CPU, PKC_CPU_PC, 0x70000), PKC_OK);
    RunFrames(2);
    read(got, info);
    EXPECT_EQ(got.size(), 3u + busWord) << describe(got);
    EXPECT_NE(CoreLog().find("Write access to read-only custom register 0004"), std::string::npos)
        << CoreLog().substr(0, 2000);
    ASSERT_EQ(api->debug_command(core, "wl", out, sizeof(out), &needed), PKC_OK);

    PkcStreamConfig off{};
    off.size = sizeof(off);
    ASSERT_EQ(api->stream_config(core, PKC_STREAM_CHIPCHECK, 0, &off), PKC_OK);
    read(got, info);
    EXPECT_EQ(info.flags & PKC_STREAM_CAPTURING, 0u);
    EXPECT_EQ(got.size(), 3u + busWord) << "off keeps what was found";
}

// Phase 2 part E (Q8 #6): an IPF needs CAPSImg, SPS's library, which the fork loads when the
// first one goes in. Without it media_insert refuses the disk and names the library, before the
// first run and after; the drive stays as it was. (With the library installed, the image below,
// the magic alone, would be a disk CAPSImg can't read: the test then has nothing to say.)
TEST_F(NativeCore, AnIpfWithoutCapsImgIsRefusedByName)
{
    const fs::path ipf = saveDir / "magic-only.ipf";
    {
        std::ofstream out(ipf, std::ios::binary);
        const char header[12] = {'C', 'A', 'P', 'S', 0, 0, 0, 12, 0, 0, 0, 0};
        out.write(header, sizeof(header));
    }
    const std::string text = A500Text() + "peekaboo.drive.0.enabled=1\npeekaboo.drive.0.type=0\n";
    ASSERT_EQ(api->configure(core, text.c_str()), PKC_OK) << api->last_error();
    const std::string path = ipf.generic_string();
    PkcMediaRequest request{};
    request.size = sizeof(request);
    request.path = path.c_str();
    const PkcStatus before = api->media_insert(core, PKC_MEDIA_DF0, &request);
    if (before == PKC_OK)
        GTEST_SKIP() << "CAPSImg is installed here: the refusal can't be seen";
    EXPECT_EQ(before, PKC_E_UNSUPPORTED);
    EXPECT_NE(std::string(api->last_error()).find("CAPSImg"), std::string::npos)
        << api->last_error();
    PkcMediaInfo info{};
    info.size = sizeof(info);
    ASSERT_EQ(api->media_get(core, PKC_MEDIA_DF0, &info), PKC_OK);
    EXPECT_EQ(info.present, 0u);

    RunFrames(10);
    EXPECT_EQ(api->media_insert(core, PKC_MEDIA_DF0, &request), PKC_E_UNSUPPORTED);
    EXPECT_NE(std::string(api->last_error()).find("CAPSImg"), std::string::npos)
        << api->last_error();
    RunFrames(2);
    info = PkcMediaInfo{};
    info.size = sizeof(info);
    ASSERT_EQ(api->media_get(core, PKC_MEDIA_DF0, &info), PKC_OK);
    EXPECT_EQ(info.present, 0u);
}

namespace {
// The colours in a frame's picture (XRGB8888, the high byte ignored), but for its `right`-most
// columns: the fork shows the right-hand horizontal blank there (a known difference from PuAE).
size_t FrameColours(const PkcApi* api, PkcCore* core, uint32_t right = 0)
{
    PkcFrame frame{};
    frame.size = sizeof(frame);
    EXPECT_EQ(api->get_frame(core, &frame), PKC_OK) << api->last_error();
    EXPECT_EQ(frame.format, uint32_t(PKC_PIXEL_XRGB8888));
    std::vector<uint32_t> seen;
    const auto* bytes = static_cast<const uint8_t*>(frame.pixels);
    for (uint32_t y = 0; y < frame.height; y++) {
        const auto* row = reinterpret_cast<const uint32_t*>(bytes + size_t(y) * frame.pitch);
        for (uint32_t x = 0; x + right < frame.width; x++) {
            const uint32_t c = row[x] & 0xFFFFFFu;
            if (std::find(seen.begin(), seen.end(), c) == seen.end())
                seen.push_back(c);
        }
    }
    return seen.size();
}
} // namespace

// Phase 2 part F (group 5): the bitplane, sprite and sound masks are WinUAE's own debug_bpl_mask,
// debug_sprite_mask and audio_channel_mask. They need no machine (the host sets them as it loads
// a core). Kickstart 1.3's insert-disk picture holds still: with no bitplanes it is one colour,
// and with them all back it is the picture it was.
TEST_F(NativeCore, TheDisplayAndSoundMasksHideWhatTheySay)
{
    int64_t value = 0;
    ASSERT_EQ(api->knob_get(core, PKC_KNOB_BITPLANE_MASK, 0, &value), PKC_OK) << api->last_error();
    EXPECT_EQ(value, 0xFF);
    ASSERT_EQ(api->knob_get(core, PKC_KNOB_SPRITE_MASK, 0, &value), PKC_OK);
    EXPECT_EQ(value, 0xFF);
    ASSERT_EQ(api->knob_get(core, PKC_KNOB_AUDIO_CHANNEL_MASK, 0, &value), PKC_OK);
    EXPECT_EQ(value, 0x0F);
    EXPECT_EQ(api->knob_set(core, PKC_KNOB_BITPLANE_MASK, 1, 0), PKC_E_ARGUMENT);

    ASSERT_EQ(api->configure(core, A500Text().c_str()), PKC_OK) << api->last_error();
    PkcCaps caps{};
    caps.size = sizeof(caps);
    ASSERT_EQ(api->get_caps(core, &caps), PKC_OK);
    for (uint32_t k : {uint32_t(PKC_KNOB_BITPLANE_MASK), uint32_t(PKC_KNOB_SPRITE_MASK),
                       uint32_t(PKC_KNOB_AUDIO_CHANNEL_MASK)})
        EXPECT_NE(caps.knob_mask & (uint64_t(1) << k), 0u) << k;

    RunFrames(300);
    const uint64_t shown = FrameHash(api, core);
    RunFrames(1);
    ASSERT_EQ(FrameHash(api, core), shown) << "Kickstart 1.3's picture isn't still";
    EXPECT_GT(FrameColours(api, core), 2u);

    ASSERT_EQ(api->knob_set(core, PKC_KNOB_BITPLANE_MASK, 0, 0), PKC_OK) << api->last_error();
    RunFrames(1);
    EXPECT_NE(FrameHash(api, core), shown);
    EXPECT_EQ(FrameColours(api, core, 8), 1u) << "no bitplanes: COLOR00 only";
    ASSERT_EQ(api->knob_set(core, PKC_KNOB_BITPLANE_MASK, 0, 0x01), PKC_OK);
    RunFrames(1);
    const uint64_t plane1 = FrameHash(api, core);
    EXPECT_NE(plane1, shown);
    EXPECT_EQ(FrameColours(api, core, 8), 2u) << "one bitplane: two colours";
    ASSERT_EQ(api->knob_set(core, PKC_KNOB_BITPLANE_MASK, 0, 0xFF), PKC_OK);
    RunFrames(1);
    EXPECT_EQ(FrameHash(api, core), shown);

    ASSERT_EQ(api->knob_set(core, PKC_KNOB_SPRITE_MASK, 0, 0x81), PKC_OK);
    ASSERT_EQ(api->knob_get(core, PKC_KNOB_SPRITE_MASK, 0, &value), PKC_OK);
    EXPECT_EQ(value, 0x81);
    ASSERT_EQ(api->knob_set(core, PKC_KNOB_SPRITE_MASK, 0, 0xFF), PKC_OK);
    ASSERT_EQ(api->knob_set(core, PKC_KNOB_AUDIO_CHANNEL_MASK, 0, 0x1A), PKC_OK);
    ASSERT_EQ(api->knob_get(core, PKC_KNOB_AUDIO_CHANNEL_MASK, 0, &value), PKC_OK);
    EXPECT_EQ(value, 0x0A);
    ASSERT_EQ(api->knob_set(core, PKC_KNOB_AUDIO_CHANNEL_MASK, 0, 0x0F), PKC_OK);
    RunFrames(1);
    EXPECT_EQ(FrameHash(api, core), shown);
}

// core-api.md F41: a switch that acts as a line is drawn (the bitplane and sprite masks, BPLCON1's
// scroll, the palette chart) shows on the stopped picture with redraw: the picture is the one the
// machine would have drawn with it, no time passes, and switched back it is the picture that was.
class NativeCoreRedraw : public NativeCore
{
protected:
    void WriteCustom(uint32_t reg, uint16_t value)
    {
        const uint8_t bytes[2] = {uint8_t(value >> 8), uint8_t(value)};
        ASSERT_EQ(api->write_memory(core, PKC_SPACE_CUSTOM, reg, bytes, 2, 0), PKC_OK)
            << api->last_error();
        RunFrames(1); // Denise takes one sprite register write a colour clock
    }

    // A still screen of one bitplane (picture_probe.s) scrolled by BPLCON1, with a sprite down
    // it: sprite 0's data written once and never moved on by DMA, so it is on every line.
    void ShowTheProbe(const std::string& config)
    {
        ASSERT_EQ(api->configure(core, config.c_str()), PKC_OK) << api->last_error();
        RunFrames(600);
        WriteCustom(0x102, 0x0055); // BPLCON1
        WriteCustom(0x104, 0x0024); // BPLCON2: the sprites in front
        WriteCustom(0x1A2, 0x0F00); // COLOR17
        WriteCustom(0x140, 0x0070); // SPR0POS
        WriteCustom(0x142, 0x0000); // SPR0CTL
        WriteCustom(0x144, 0xFFFF); // SPR0DATA
        RunFrames(4);
    }

    size_t Pixels(uint32_t rgb)
    {
        PkcFrame frame{};
        frame.size = sizeof(frame);
        EXPECT_EQ(api->get_frame(core, &frame), PKC_OK) << api->last_error();
        size_t n = 0;
        for (uint32_t y = 0; y < frame.height; y++) {
            const auto* row = reinterpret_cast<const uint32_t*>(
                static_cast<const uint8_t*>(frame.pixels) + size_t(y) * frame.pitch);
            n += size_t(std::count_if(row, row + frame.width,
                                      [&](uint32_t p) { return (p & 0xFFFFFF) == rgb; }));
        }
        return n;
    }

    // Where the machine is: the CPU, the beam and the frame shown.
    std::vector<uint8_t> Machine()
    {
        PkcCpuState cpu{};
        PkcBeam beam{};
        PkcFrame frame{};
        frame.size = sizeof(frame);
        size_t needed = 0;
        EXPECT_EQ(api->get_snapshot(core, PKC_SNAP_CPU, 0, &cpu, sizeof(cpu), &needed), PKC_OK);
        EXPECT_EQ(api->get_snapshot(core, PKC_SNAP_BEAM, 0, &beam, sizeof(beam), &needed), PKC_OK);
        EXPECT_EQ(api->get_frame(core, &frame), PKC_OK);
        std::vector<uint8_t> all(sizeof(cpu) + sizeof(beam) + sizeof(frame.frame));
        std::memcpy(all.data(), &cpu, sizeof(cpu));
        std::memcpy(all.data() + sizeof(cpu), &beam, sizeof(beam));
        std::memcpy(all.data() + sizeof(cpu) + sizeof(beam), &frame.frame, sizeof(frame.frame));
        return all;
    }

    void Set(uint32_t knob, int64_t value)
    {
        ASSERT_EQ(api->knob_set(core, knob, 0, value), PKC_OK) << api->last_error();
    }
    void Redraw() { ASSERT_EQ(api->redraw(core), PKC_OK) << api->last_error(); }

    // The machine stands at a frame end with a picture that holds still (each field's, laced).
    void EachSwitchShowsAtOnce(bool hasSprite)
    {
        struct Switch
        {
            const char* name;
            uint32_t knob;
            int64_t value, was;
            bool changes;
        };
        const uint64_t shown = FrameHash(api, core);
        RunFrames(2);
        ASSERT_EQ(FrameHash(api, core), shown) << "the picture isn't still";
        for (const Switch& s :
             {Switch{"no bitplanes", PKC_KNOB_BITPLANE_MASK, 0, 0xFF, true},
              Switch{"bitplane 2 off", PKC_KNOB_BITPLANE_MASK, 0xFD, 0xFF, !hasSprite},
              Switch{"no sprites", PKC_KNOB_SPRITE_MASK, 0, 0xFF, hasSprite},
              Switch{"sprite 1 off", PKC_KNOB_SPRITE_MASK, 0xFD, 0xFF, false},
              Switch{"no scroll", PKC_KNOB_BPLCON1_SCROLL, 0, 1, hasSprite},
              Switch{"the palette chart", PKC_KNOB_PALETTE_VIS, 1, 0, true}}) {
            SCOPED_TRACE(s.name);
            const std::vector<uint8_t> machine = Machine();
            Set(s.knob, s.value);
            Redraw();
            const uint64_t stopped = FrameHash(api, core);
            EXPECT_EQ(stopped != shown, s.changes);
            EXPECT_EQ(Machine(), machine) << "redraw moved the machine";
            Set(s.knob, s.was);
            Redraw();
            EXPECT_EQ(FrameHash(api, core), shown) << "switched back";
            Set(s.knob, s.value);
            RunFrames(4); // even: a laced picture is its two fields' in turn
            EXPECT_EQ(FrameHash(api, core), stopped) << "not what the machine draws with it";
            Set(s.knob, s.was);
            RunFrames(4);
            EXPECT_EQ(FrameHash(api, core), shown) << "the picture after it";
        }
    }
};

TEST_F(NativeCoreRedraw, ARedrawPutsTheDisplayMasksOnTheStoppedPicture)
{
    const fs::path disk =
        PictureProbeDisk(saveDir / "masks.adf", {0x2c81, 0x2cc1, 0x0038, 0x00d0, 0x1200, 0x0000});
    ShowTheProbe(A500Text(disk.generic_string()));
    EXPECT_GT(Pixels(0xFF0000), 1000u) << "no sprite on the picture";
    EXPECT_GT(Pixels(0xFFEE88), 10000u) << "no bitplane on the picture";
    EachSwitchShowsAtOnce(true);
}

// A laced picture is two fields in one buffer: both follow the switch.
TEST_F(NativeCoreRedraw, ARedrawPutsTheMasksOnBothFieldsOfALacedPicture)
{
    const fs::path disk =
        PictureProbeDisk(saveDir / "laced.adf", {0x2c81, 0x2cc1, 0x003c, 0x00d4, 0x9204, 0x0000});
    ShowTheProbe(A500Text(disk.generic_string()));
    EXPECT_GT(Pixels(0xFFEE88), 10000u) << "no bitplane on the picture";
    EachSwitchShowsAtOnce(true);
    Set(PKC_KNOB_BITPLANE_MASK, 0);
    Redraw();
    EXPECT_EQ(Pixels(0xFFEE88), 0u) << "a field kept its bitplane";
    Set(PKC_KNOB_BITPLANE_MASK, 0xFF);
}

// WinUAE's fast line path (a machine that isn't cycle-exact) draws from the line's state and
// Chip RAM, without Denise's copy, where the masks act.
TEST_F(NativeCoreRedraw, ARedrawPutsTheMasksOnLinesOfTheFastPath)
{
    ASSERT_EQ(api->configure(core, (A500Text() + "cpu_compatible=true\ncpu_cycle_exact=false\n"
                                                 "cpu_memory_cycle_exact=false\n")
                                       .c_str()),
              PKC_OK)
        << api->last_error();
    RunFrames(300);
    EachSwitchShowsAtOnce(false);
}

// At a stop inside a frame the picture is this frame down to the beam and the one before below
// it: a mask shows on both, and the frame then ends as if nothing had been drawn twice.
TEST_F(NativeCoreRedraw, AtAStopInsideAFrameTheWholePictureFollowsTheMask)
{
    const fs::path disk =
        PictureProbeDisk(saveDir / "beam.adf", {0x2c81, 0x2cc1, 0x0038, 0x00d0, 0x1200, 0x0000});
    ShowTheProbe(A500Text(disk.generic_string()));
    const uint64_t shown = FrameHash(api, core);
    PkcStopCond beam{};
    beam.size = sizeof(beam);
    beam.kind = PKC_COND_BEAM;
    beam.flags = PKC_COND_ONE_SHOT;
    beam.slot = PKC_SLOT_ANY;
    beam.cond_slot = PKC_SLOT_ANY;
    beam.vpos = 150;
    uint32_t id = 0;
    ASSERT_EQ(api->stop_add(core, &beam, &id), PKC_OK) << api->last_error();
    ASSERT_EQ(RunFrames(2).cond_kind, uint32_t(PKC_COND_BEAM));
    Redraw();
    const uint64_t stopped = FrameHash(api, core);
    const std::vector<uint8_t> machine = Machine();
    Set(PKC_KNOB_BITPLANE_MASK, 0);
    Redraw();
    EXPECT_EQ(Pixels(0xFFEE88), 0u) << "a part of the picture kept its bitplane";
    EXPECT_GT(Pixels(0xFF0000), 1000u) << "the sprite isn't masked";
    Set(PKC_KNOB_SPRITE_MASK, 0);
    Redraw();
    EXPECT_EQ(Pixels(0xFF0000), 0u) << "a part of the picture kept its sprite";
    Set(PKC_KNOB_BITPLANE_MASK, 0xFF);
    Set(PKC_KNOB_SPRITE_MASK, 0xFF);
    Redraw();
    EXPECT_EQ(FrameHash(api, core), stopped);
    EXPECT_EQ(Machine(), machine);
    RunFrames(1);
    EXPECT_EQ(FrameHash(api, core), shown) << "the frame it stopped in";
    RunFrames(3);
    EXPECT_EQ(FrameHash(api, core), shown);
}

// Phase 2 part G: the custom register writes and the interrupts taken, position rings read from
// a cursor (PuAE's 0500 and 1590): each record once, the newest kept when the reader takes fewer,
// a cursor past the count (a clear since) read from the start.
TEST_F(NativeCore, TheRegisterAndInterruptStreamsReadFromACursor)
{
    ASSERT_EQ(api->configure(core, A500Text().c_str()), PKC_OK) << api->last_error();
    PkcCaps caps{};
    caps.size = sizeof(caps);
    ASSERT_EQ(api->get_caps(core, &caps), PKC_OK);
    ASSERT_NE(caps.stream_mask & (uint64_t(1) << PKC_STREAM_REG_WRITE), 0u);
    ASSERT_NE(caps.stream_mask & (uint64_t(1) << PKC_STREAM_IRQ), 0u);
    RunFrames(300); // Kickstart 1.3's picture up: its copper list runs each frame

    std::vector<PkcRegWriteRecord> writes(16384);
    uint64_t cursor = 0;
    PkcStreamInfo info{};
    info.size = sizeof(info);
    ASSERT_EQ(api->stream_read(core, PKC_STREAM_REG_WRITE, 0, &cursor, writes.data(), writes.size(),
                               &info),
              PKC_OK)
        << api->last_error();
    EXPECT_EQ(info.record_size, sizeof(PkcRegWriteRecord));
    ASSERT_GT(info.count, 0u);
    EXPECT_EQ(cursor, info.next);
    bool fromCpu = false, fromCopper = false, intena = false, colour = false;
    for (uint32_t i = 0; i < info.count; i++) {
        const PkcRegWriteRecord& w = writes[i];
        EXPECT_EQ(w.reg & 0xFE01u, 0u) << "reg " << w.reg;
        EXPECT_LT(w.vpos, 320u);
        if (w.from_copper) {
            fromCopper = true;
            EXPECT_LT(w.pc, 0x80000u) << "a copper write's address is in Chip RAM";
            colour = colour || (w.reg >= 0x180 && w.reg < 0x1C0);
        } else {
            fromCpu = true;
            intena = intena || w.reg == 0x09A;
        }
    }
    EXPECT_TRUE(fromCpu);
    EXPECT_TRUE(fromCopper);
    EXPECT_TRUE(intena) << "exec writes INTENA";
    EXPECT_TRUE(colour) << "graphics' copper list sets the colours";
    for (uint32_t i = 1; i < info.count; i++)
        ASSERT_LE(writes[i - 1].cycle, writes[i].cycle) << i;

    // Nothing new: nothing read, the cursor where it was.
    const uint64_t at = cursor;
    ASSERT_EQ(api->stream_read(core, PKC_STREAM_REG_WRITE, 0, &cursor, writes.data(), writes.size(),
                               &info),
              PKC_OK);
    EXPECT_EQ(info.count, 0u);
    EXPECT_EQ(cursor, at);
    // A frame on: the writes past the cursor, and four from cursor 0 are the newest four.
    RunFrames(1);
    ASSERT_EQ(api->stream_read(core, PKC_STREAM_REG_WRITE, 0, &cursor, writes.data(), writes.size(),
                               &info),
              PKC_OK);
    ASSERT_GT(info.count, 0u);
    EXPECT_EQ(info.next, at + info.count);
    const PkcRegWriteRecord last = writes[info.count - 1];
    uint64_t from0 = 0;
    ASSERT_EQ(api->stream_read(core, PKC_STREAM_REG_WRITE, 0, &from0, writes.data(), 4, &info),
              PKC_OK);
    EXPECT_EQ(info.count, 4u);
    EXPECT_NE(info.flags & PKC_STREAM_OVERFLOW, 0u);
    EXPECT_EQ(info.lost, info.next - 4);
    EXPECT_EQ(std::memcmp(&writes[3], &last, sizeof(last)), 0);

    // A clear: the count starts again, and an old cursor reads from 0.
    const uint32_t generation = info.generation;
    ASSERT_EQ(api->stream_clear(core, PKC_STREAM_REG_WRITE, 0), PKC_OK);
    ASSERT_EQ(api->stream_read(core, PKC_STREAM_REG_WRITE, 0, &cursor, writes.data(), writes.size(),
                               &info),
              PKC_OK);
    EXPECT_EQ(info.count, 0u);
    EXPECT_EQ(cursor, 0u);
    EXPECT_NE(info.generation, generation);

    // The interrupts: Kickstart 1.3 takes each frame's vertical blank, at level 3.
    std::vector<PkcIrqRecord> irqs(4096);
    cursor = 0;
    ASSERT_EQ(api->stream_read(core, PKC_STREAM_IRQ, 0, &cursor, irqs.data(), irqs.size(), &info),
              PKC_OK)
        << api->last_error();
    EXPECT_EQ(info.record_size, sizeof(PkcIrqRecord));
    int vertb = 0;
    for (uint32_t i = 0; i < info.count; i++) {
        const PkcIrqRecord& r = irqs[i];
        EXPECT_GE(r.level, 1u);
        EXPECT_LE(r.level, 7u);
        EXPECT_GE(r.handler, 0xFC0000u) << "Kickstart's autovector handler";
        EXPECT_LT(int(r.sr >> 8 & 7), int(r.level)) << "the mask the interrupt found";
        if (r.level == 3 && (r.intreq & 0x0020) && (r.intena & 0x4020) == 0x4020)
            vertb++;
    }
    EXPECT_GE(vertb, 150) << "Kickstart 1.3 takes them from about frame 100";
}

// Phase 2 part F (group 5): PKC_KNOB_BPLCON1_SCROLL off draws the bitplanes with no BPLCON1
// scroll, as PuAE's 1020. Kickstart 1.3's picture scrolls by nothing, so the copper's BPLCON1
// MOVE (found in the register log) is made to scroll it by 7 and 7 lores pixels: with the knob
// off the picture is the unscrolled one again, and on, scrolled again.
TEST_F(NativeCore, TheScrollKnobDrawsTheBitplanesUnscrolled)
{
    int64_t value = 0;
    ASSERT_EQ(api->knob_get(core, PKC_KNOB_BPLCON1_SCROLL, 0, &value), PKC_OK) << api->last_error();
    EXPECT_EQ(value, 1);
    ASSERT_EQ(api->configure(core, A500Text().c_str()), PKC_OK) << api->last_error();
    PkcCaps caps{};
    caps.size = sizeof(caps);
    ASSERT_EQ(api->get_caps(core, &caps), PKC_OK);
    EXPECT_NE(caps.knob_mask & (uint64_t(1) << PKC_KNOB_BPLCON1_SCROLL), 0u);
    RunFrames(300);
    const uint64_t plain = FrameHash(api, core);

    // The copper's BPLCON1 write: its MOVE's data word is 2 bytes on.
    ASSERT_EQ(api->stream_clear(core, PKC_STREAM_REG_WRITE, 0), PKC_OK);
    RunFrames(1);
    std::vector<PkcRegWriteRecord> writes(16384);
    uint64_t cursor = 0;
    PkcStreamInfo info{};
    info.size = sizeof(info);
    ASSERT_EQ(api->stream_read(core, PKC_STREAM_REG_WRITE, 0, &cursor, writes.data(), writes.size(),
                               &info),
              PKC_OK);
    uint32_t move = 0;
    for (uint32_t i = 0; i < info.count && !move; i++)
        if (writes[i].from_copper && writes[i].reg == 0x102)
            move = writes[i].pc;
    ASSERT_NE(move, 0u) << "graphics' copper list writes BPLCON1";
    uint8_t word[2] = {};
    ASSERT_EQ(api->read_memory(core, PKC_SPACE_CPU, move, word, 2, PKC_MEM_PEEK), PKC_OK);
    ASSERT_EQ(word[0] << 8 | word[1], 0x0102) << "the MOVE's register word";
    const uint8_t scroll[2] = {0x00, 0x77};
    ASSERT_EQ(api->write_memory(core, PKC_SPACE_CPU, move + 2, scroll, 2, 0), PKC_OK);
    RunFrames(2);
    const uint64_t scrolled = FrameHash(api, core);
    ASSERT_NE(scrolled, plain);

    ASSERT_EQ(api->knob_set(core, PKC_KNOB_BPLCON1_SCROLL, 0, 0), PKC_OK) << api->last_error();
    ASSERT_EQ(api->knob_get(core, PKC_KNOB_BPLCON1_SCROLL, 0, &value), PKC_OK);
    EXPECT_EQ(value, 0);
    RunFrames(2);
    EXPECT_EQ(FrameHash(api, core), plain) << "no scroll: the unscrolled picture";
    ASSERT_EQ(api->knob_set(core, PKC_KNOB_BPLCON1_SCROLL, 0, 1), PKC_OK);
    RunFrames(2);
    EXPECT_EQ(FrameHash(api, core), scrolled);
}

namespace {

// Phase 5 part J: the index frame's pens through the palette against the picture handed over.
// How many playfield pixels were compared, and how many had the colour their pen names.
std::pair<int, int> IndexFrameAgainstThePicture(const PkcApi* api, PkcCore* core)
{
    struct LineHeader
    {
        int16_t x0Shres;
        uint16_t count;
        uint8_t pxShres, flags;
        int16_t gfxY;
        uint16_t planes, bplcon0;
    };
    static_assert(sizeof(LineHeader) == 12);
    size_t needed = 0;
    EXPECT_EQ(api->get_snapshot(core, PKC_SNAP_INDEX_FRAME, 0, nullptr, 0, &needed), PKC_E_BUFFER)
        << api->last_error();
    std::vector<uint8_t> raw(needed);
    EXPECT_EQ(api->get_snapshot(core, PKC_SNAP_INDEX_FRAME, 0, raw.data(), raw.size(), &needed),
              PKC_OK)
        << api->last_error();
    PkcIndexFrame head{};
    std::memcpy(&head, raw.data(), sizeof(head));
    EXPECT_EQ(head.lines, 1024u);
    EXPECT_EQ(head.line_header_size, sizeof(LineHeader));
    EXPECT_EQ(head.line_bytes, 2304u);
    if (head.lines != 1024 || head.line_bytes != 2304 || head.line_header_size != 12)
        return {0, 0};
    const auto* headers = reinterpret_cast<const LineHeader*>(raw.data() + sizeof(head));
    const uint8_t* rows = raw.data() + sizeof(head) + 1024 * sizeof(LineHeader);

    uint16_t regs[256] = {};
    EXPECT_EQ(api->get_snapshot(core, PKC_SNAP_FRAME_START_CUSTOM, 0, regs, sizeof(regs), &needed),
              PKC_OK);
    PkcFrame frame{};
    frame.size = sizeof(frame);
    EXPECT_EQ(api->get_frame(core, &frame), PKC_OK) << api->last_error();
    EXPECT_EQ(frame.format, uint32_t(PKC_PIXEL_XRGB8888));
    EXPECT_NE(frame.pixel_shres, 0u);
    if (frame.format != PKC_PIXEL_XRGB8888 || !frame.pixel_shres)
        return {0, 0};
    const int rowsPerLine = std::max(1, int(frame.line_rows));
    int compared = 0, matched = 0;
    for (int y = 0; y < 1024; y++) {
        const LineHeader& h = headers[y];
        if (!(h.flags & 1) || (h.flags & 6))
            continue; // no playfield, or HAM or dual playfield: the pen isn't the colour
        const int row = (y - frame.window_y) * rowsPerLine;
        if (row < 0 || row >= int(frame.height))
            continue;
        const auto* line = reinterpret_cast<const uint32_t*>(
            static_cast<const uint8_t*>(frame.pixels) + size_t(row) * frame.pitch);
        for (int i = 0; i < h.count; i++) {
            const int col = (h.x0Shres + i * h.pxShres - frame.window_x) / int(frame.pixel_shres);
            if (col < 0 || col >= int(frame.width))
                continue;
            const uint16_t c = regs[(0x180 >> 1) + (rows[size_t(y) * 2304 + i] & 31)];
            const uint32_t p = line[col];
            const uint32_t nibbles = ((p >> 12) & 0xF00) | ((p >> 8) & 0xF0) | ((p >> 4) & 0xF);
            compared++;
            matched += nibbles == (c & 0xFFF);
        }
    }
    return {compared, matched};
}

} // namespace

// Phase 5 part J (core-api.md F37): the index frame, made from the bitplane fetches. Kickstart
// 1.3's insert-disk picture, as drawn and scrolled by BPLCON1: each pen in the window, through
// the palette, is the colour the picture has there.
TEST_F(NativeCore, TheIndexFrameIsThePicturesPens)
{
    ASSERT_EQ(api->configure(core, A500Text().c_str()), PKC_OK) << api->last_error();
    PkcCaps caps{};
    caps.size = sizeof(caps);
    ASSERT_EQ(api->get_caps(core, &caps), PKC_OK);
    ASSERT_NE(caps.snapshot_mask & (uint64_t(1) << PKC_SNAP_INDEX_FRAME), 0u);
    ASSERT_NE(caps.knob_mask & (uint64_t(1) << PKC_KNOB_INDEX_CAPTURE), 0u);
    RunFrames(300);
    size_t needed = 0;
    EXPECT_EQ(api->get_snapshot(core, PKC_SNAP_INDEX_FRAME, 0, nullptr, 0, &needed), PKC_E_STATE)
        << "the capture is off";
    ASSERT_EQ(api->knob_set(core, PKC_KNOB_INDEX_CAPTURE, 0, 1), PKC_OK) << api->last_error();
    int64_t on = 0;
    ASSERT_EQ(api->knob_get(core, PKC_KNOB_INDEX_CAPTURE, 0, &on), PKC_OK);
    EXPECT_EQ(on, 1);
    RunFrames(2);
    auto [compared, matched] = IndexFrameAgainstThePicture(api, core);
    EXPECT_GT(compared, 20000);
    EXPECT_EQ(matched, compared);

    // Scrolled: the copper's BPLCON1 MOVE given $0077 (TheScrollKnobDrawsTheBitplanesUnscrolled).
    ASSERT_EQ(api->stream_clear(core, PKC_STREAM_REG_WRITE, 0), PKC_OK);
    RunFrames(1);
    std::vector<PkcRegWriteRecord> writes(16384);
    uint64_t cursor = 0;
    PkcStreamInfo info{};
    info.size = sizeof(info);
    ASSERT_EQ(api->stream_read(core, PKC_STREAM_REG_WRITE, 0, &cursor, writes.data(), writes.size(),
                               &info),
              PKC_OK);
    uint32_t move = 0;
    for (uint32_t i = 0; i < info.count && !move; i++)
        if (writes[i].from_copper && writes[i].reg == 0x102)
            move = writes[i].pc;
    ASSERT_NE(move, 0u);
    const uint8_t scroll[2] = {0x00, 0x77};
    ASSERT_EQ(api->write_memory(core, PKC_SPACE_CPU, move + 2, scroll, 2, 0), PKC_OK);
    RunFrames(2);
    std::tie(compared, matched) = IndexFrameAgainstThePicture(api, core);
    EXPECT_GT(compared, 20000);
    EXPECT_EQ(matched, compared) << "scrolled";

    ASSERT_EQ(api->knob_set(core, PKC_KNOB_INDEX_CAPTURE, 0, 0), PKC_OK);
    EXPECT_EQ(api->get_snapshot(core, PKC_SNAP_INDEX_FRAME, 0, nullptr, 0, &needed), PKC_E_STATE);
}

// The same on Workbench 1.3's hires screen (PEEKABOO_F28_DISK, as F28's test). The pointer is a
// sprite over the playfield: the pixels under it may differ, nothing else.
TEST_F(NativeCore, TheIndexFrameIsAHiresWorkbenchsPens)
{
    const char* disk = std::getenv("PEEKABOO_F28_DISK");
    if (!disk)
        GTEST_SKIP() << "PEEKABOO_F28_DISK is not set";
    const fs::path copy = saveDir / "wb13_index.adf";
    std::error_code ec;
    fs::permissions(copy, fs::perms::owner_write, fs::perm_options::add, ec);
    fs::copy_file(disk, copy, fs::copy_options::overwrite_existing);
    fs::permissions(copy, fs::perms::owner_write, fs::perm_options::add, ec);
    ASSERT_EQ(api->configure(core, A500Text(copy.generic_string()).c_str()), PKC_OK)
        << api->last_error();
    RunFrames(2500);
    ASSERT_EQ(api->knob_set(core, PKC_KNOB_INDEX_CAPTURE, 0, 1), PKC_OK) << api->last_error();
    RunFrames(2);
    const auto [compared, matched] = IndexFrameAgainstThePicture(api, core);
    EXPECT_GT(compared, 100000) << "a hires screen";
    EXPECT_LE(compared - matched, 16 * 32) << "only under the pointer";
}

namespace {

// Phase 5 part J2: where the palette chart's columns fall on a line of the picture. The chart
// (PuAE's) is a ramp through the 2^planes pens across the display window: the pen at lores x is
// (x - start) * pens / width. Each shift of that ramp from -8 to 8 lores pixels is compared with
// the picture's colours; the shift with the fewest misses, and how many it has.
struct ChartFit
{
    int shift = 99, misses = -1, pixels = 0;
};

ChartFit FitThePaletteChart(const PkcApi* api, PkcCore* core)
{
    uint16_t regs[256] = {};
    size_t needed = 0;
    EXPECT_EQ(api->get_snapshot(core, PKC_SNAP_FRAME_START_CUSTOM, 0, regs, sizeof(regs), &needed),
              PKC_OK);
    PkcFrame frame{};
    frame.size = sizeof(frame);
    EXPECT_EQ(api->get_frame(core, &frame), PKC_OK) << api->last_error();
    if (frame.format != PKC_PIXEL_XRGB8888 || !frame.pixel_shres)
        return {};
    // The line's window and depth from the index frame (its capture is on): the middle line of
    // the playfield. The registers at the frame start are another view's (the copper writes
    // the window more than once a frame).
    std::vector<uint8_t> raw;
    EXPECT_EQ(api->get_snapshot(core, PKC_SNAP_INDEX_FRAME, 0, nullptr, 0, &needed), PKC_E_BUFFER);
    raw.resize(needed);
    EXPECT_EQ(api->get_snapshot(core, PKC_SNAP_INDEX_FRAME, 0, raw.data(), raw.size(), &needed),
              PKC_OK)
        << api->last_error();
    if (raw.size() < sizeof(PkcIndexFrame) + 1024 * 12)
        return {};
    auto header = [&](int y, int field) {
        int16_t v = 0;
        std::memcpy(&v, raw.data() + sizeof(PkcIndexFrame) + size_t(y) * 12 + size_t(field), 2);
        return int(v);
    };
    int first = -1, last = -1;
    for (int y = 0; y < 1024; y++)
        if ((header(y, 4) >> 8 & 1) && header(y, 2) > 0) {
            first = first < 0 ? y : first;
            last = y;
        }
    if (first < 0)
        return {};
    const int line = (first + last) / 2;
    const int pxShres = header(line, 4) & 0xFF;
    const int start = header(line, 0) / 4, stop = start + header(line, 2) * pxShres / 4;
    const int pens = 1 << (header(line, 8) & 0xFFFF);
    const int row = (line - frame.window_y) * std::max(1, int(frame.line_rows));
    if (row < 0 || row >= int(frame.height) || stop <= start) {
        ADD_FAILURE() << "no line to fit: line " << line << " row " << row << " of " << frame.height
                      << ", window " << start << "-" << stop;
        return {};
    }
    const auto* pixels = reinterpret_cast<const uint32_t*>(
        static_cast<const uint8_t*>(frame.pixels) + size_t(row) * frame.pitch);
    ChartFit best;
    for (int shift = -8; shift <= 8; shift++) {
        int misses = 0, seen = 0;
        // Each of the picture's pixels in the window, in quarter lores pixels.
        for (int q = 4 * start; q < 4 * stop; q += int(frame.pixel_shres)) {
            const int col = (q - frame.window_x) / int(frame.pixel_shres);
            if (col < 0 || col >= int(frame.width))
                continue;
            const int pen =
                std::clamp((q - 4 * (shift + start)) * pens / (4 * (stop - start)), 0, pens - 1);
            const uint32_t p = pixels[col];
            const uint32_t nibbles = ((p >> 12) & 0xF00) | ((p >> 8) & 0xF0) | ((p >> 4) & 0xF);
            seen++;
            misses += nibbles != (regs[(0x180 >> 1) + pen] & 0xFFF);
        }
        if (best.misses < 0 || misses < best.misses)
            best = {shift, misses, seen};
    }
    return best;
}

} // namespace

// Phase 5 part J2 (core-api.md F43): the palette chart, PuAE's ENGINE9000 ramp, made where Denise
// copies the bitplane words. On Kickstart 1.3's picture each line is the ramp through its pens
// across the window, unscrolled and scrolled by BPLCON1 alike; off, the picture is back.
TEST_F(NativeCore, ThePaletteChartIsARampAcrossTheWindow)
{
    ASSERT_EQ(api->configure(core, A500Text().c_str()), PKC_OK) << api->last_error();
    PkcCaps caps{};
    caps.size = sizeof(caps);
    ASSERT_EQ(api->get_caps(core, &caps), PKC_OK);
    ASSERT_NE(caps.knob_mask & (uint64_t(1) << PKC_KNOB_PALETTE_VIS), 0u);
    RunFrames(300);
    const uint64_t shown = FrameHash(api, core);
    ASSERT_EQ(api->knob_set(core, PKC_KNOB_INDEX_CAPTURE, 0, 1), PKC_OK) << api->last_error();
    ASSERT_EQ(api->knob_set(core, PKC_KNOB_PALETTE_VIS, 0, 1), PKC_OK) << api->last_error();
    int64_t on = 0;
    ASSERT_EQ(api->knob_get(core, PKC_KNOB_PALETTE_VIS, 0, &on), PKC_OK);
    EXPECT_EQ(on, 1);
    RunFrames(2);
    ChartFit fit = FitThePaletteChart(api, core);
    EXPECT_GT(fit.pixels, 300);
    EXPECT_EQ(fit.shift, 0) << "misses " << fit.misses;
    EXPECT_EQ(fit.misses, 0) << "shift " << fit.shift;

    // Scrolled by the copper's BPLCON1 MOVE given $0077: the chart stays where it was.
    ASSERT_EQ(api->stream_clear(core, PKC_STREAM_REG_WRITE, 0), PKC_OK);
    RunFrames(1);
    std::vector<PkcRegWriteRecord> writes(16384);
    uint64_t cursor = 0;
    PkcStreamInfo info{};
    info.size = sizeof(info);
    ASSERT_EQ(api->stream_read(core, PKC_STREAM_REG_WRITE, 0, &cursor, writes.data(), writes.size(),
                               &info),
              PKC_OK);
    uint32_t move = 0;
    for (uint32_t i = 0; i < info.count && !move; i++)
        if (writes[i].from_copper && writes[i].reg == 0x102)
            move = writes[i].pc;
    ASSERT_NE(move, 0u);
    uint8_t was[2] = {};
    ASSERT_EQ(api->read_memory(core, PKC_SPACE_CPU, move + 2, was, 2, PKC_MEM_PEEK), PKC_OK);
    const uint8_t scroll[2] = {0x00, 0x77};
    ASSERT_EQ(api->write_memory(core, PKC_SPACE_CPU, move + 2, scroll, 2, 0), PKC_OK);
    RunFrames(2);
    fit = FitThePaletteChart(api, core);
    EXPECT_EQ(fit.shift, 0) << "scrolled; misses " << fit.misses;
    EXPECT_EQ(fit.misses, 0) << "scrolled; shift " << fit.shift;
    ASSERT_EQ(api->write_memory(core, PKC_SPACE_CPU, move + 2, was, 2, 0), PKC_OK);

    ASSERT_EQ(api->knob_set(core, PKC_KNOB_PALETTE_VIS, 0, 0), PKC_OK);
    ASSERT_EQ(api->knob_set(core, PKC_KNOB_INDEX_CAPTURE, 0, 0), PKC_OK);
    RunFrames(2);
    EXPECT_EQ(FrameHash(api, core), shown) << "the chart off: the picture";
}

// Phase 5 part J2: a machine that isn't cycle-exact draws a line that repeats the field before by
// WinUAE's fast line path, without its fetches or Denise's copy. While the index frame, the
// palette chart or the bitplane mask is on, every line is drawn: each works on every line, and
// the picture is the same afterwards.
TEST_F(NativeCore, AMachineNotCycleExactDrawsEveryLineForTheCaptures)
{
    ASSERT_EQ(api->configure(core, (A500Text() + "cpu_compatible=true\ncpu_cycle_exact=false\n"
                                                 "cpu_memory_cycle_exact=false\n")
                                       .c_str()),
              PKC_OK)
        << api->last_error();
    RunFrames(300);
    const uint64_t shown = FrameHash(api, core);
    RunFrames(1);
    ASSERT_EQ(FrameHash(api, core), shown) << "Kickstart 1.3's picture isn't still";

    ASSERT_EQ(api->knob_set(core, PKC_KNOB_INDEX_CAPTURE, 0, 1), PKC_OK) << api->last_error();
    RunFrames(1);
    const auto [compared, matched] = IndexFrameAgainstThePicture(api, core);
    EXPECT_GT(compared, 20000) << "every line of the index frame";
    EXPECT_EQ(matched, compared);

    ASSERT_EQ(api->knob_set(core, PKC_KNOB_BITPLANE_MASK, 0, 0), PKC_OK);
    RunFrames(1);
    EXPECT_EQ(FrameColours(api, core, 8), 1u) << "no bitplanes: COLOR00 only, every line";
    ASSERT_EQ(api->knob_set(core, PKC_KNOB_BITPLANE_MASK, 0, 0xFF), PKC_OK);

    ASSERT_EQ(api->knob_set(core, PKC_KNOB_PALETTE_VIS, 0, 1), PKC_OK);
    RunFrames(1);
    const ChartFit fit = FitThePaletteChart(api, core);
    EXPECT_EQ(fit.shift, 0) << "misses " << fit.misses;
    EXPECT_EQ(fit.misses, 0) << "shift " << fit.shift;
    ASSERT_EQ(api->knob_set(core, PKC_KNOB_PALETTE_VIS, 0, 0), PKC_OK);
    ASSERT_EQ(api->knob_set(core, PKC_KNOB_INDEX_CAPTURE, 0, 0), PKC_OK);

    RunFrames(2);
    EXPECT_EQ(FrameHash(api, core), shown) << "all off: the picture";
}

// The chart on Workbench 1.3's hires screen (PEEKABOO_F28_DISK, as F28's test).
TEST_F(NativeCore, ThePaletteChartIsARampOnAHiresWorkbench)
{
    const char* disk = std::getenv("PEEKABOO_F28_DISK");
    if (!disk)
        GTEST_SKIP() << "PEEKABOO_F28_DISK is not set";
    const fs::path copy = saveDir / "wb13_chart.adf";
    std::error_code ec;
    fs::permissions(copy, fs::perms::owner_write, fs::perm_options::add, ec);
    fs::copy_file(disk, copy, fs::copy_options::overwrite_existing);
    fs::permissions(copy, fs::perms::owner_write, fs::perm_options::add, ec);
    ASSERT_EQ(api->configure(core, A500Text(copy.generic_string()).c_str()), PKC_OK)
        << api->last_error();
    RunFrames(2500);
    ASSERT_EQ(api->knob_set(core, PKC_KNOB_INDEX_CAPTURE, 0, 1), PKC_OK) << api->last_error();
    ASSERT_EQ(api->knob_set(core, PKC_KNOB_PALETTE_VIS, 0, 1), PKC_OK) << api->last_error();
    RunFrames(2);
    const ChartFit fit = FitThePaletteChart(api, core);
    EXPECT_GT(fit.pixels, 600) << "a hires line";
    EXPECT_EQ(fit.shift, 0) << "misses " << fit.misses;
    EXPECT_EQ(fit.misses, 0) << "shift " << fit.shift;
}

namespace {

// A boot block that, with the interrupts off, counts in D0 and writes the count to $200 as a word
// and its low byte to $201 as a byte, forever.
fs::path WatchValueDisk(const fs::path& path)
{
    const uint8_t code[] = {
        0x33, 0xFC, 0x7F, 0xFF, 0x00, 0xDF, 0xF0, 0x9A, // move.w #$7fff,$dff09a
        0x70, 0x00,                                     // moveq #0,d0
        0x52, 0x40,                                     // loop: addq.w #1,d0
        0x33, 0xC0, 0x00, 0x00, 0x02, 0x00,             // move.w d0,$200
        0x13, 0xC0, 0x00, 0x00, 0x02, 0x01,             // move.b d0,$201
        0x60, 0xF0,                                     // bra.s loop
    };
    return BootBlockDisk(path, code, sizeof(code));
}

} // namespace

// The third run's part C: PKC_KNOB_WATCH_EXT, a watch slot's conditions on each access it catches
// (PuAE's 1440). A value condition stops only on that value, the width only on that access, the
// old value on what a write replaces, the address mask on the bytes an access touches.
TEST_F(NativeCore, AWatchsConditionsStopOnlyOnTheAccessTheyName)
{
    const fs::path disk = WatchValueDisk(saveDir / "watchvalue.adf");
    ASSERT_EQ(api->configure(core, A500Text(disk.generic_string()).c_str()), PKC_OK)
        << api->last_error();
    PkcCaps caps{};
    caps.size = sizeof(caps);
    ASSERT_EQ(api->get_caps(core, &caps), PKC_OK);
    ASSERT_TRUE(caps.knob_mask & (uint64_t(1) << PKC_KNOB_WATCH_EXT));
    auto cpu = [&] {
        PkcCpuState s{};
        size_t needed = 0;
        EXPECT_EQ(api->get_snapshot(core, PKC_SNAP_CPU, 0, &s, sizeof(s), &needed), PKC_OK);
        return s;
    };
    // Running: the count moves.
    uint8_t before[2] = {}, after[2] = {};
    for (int i = 0; i < 40 && before[0] == after[0] && before[1] == after[1]; ++i) {
        RunFrames(25);
        ASSERT_EQ(api->read_memory(core, PKC_SPACE_CPU, 0x200, before, 2, PKC_MEM_PEEK), PKC_OK);
        RunFrames(1);
        ASSERT_EQ(api->read_memory(core, PKC_SPACE_CPU, 0x200, after, 2, PKC_MEM_PEEK), PKC_OK);
    }
    ASSERT_FALSE(before[0] == after[0] && before[1] == after[1]) << "the boot block never ran";

    PkcStopCond watch{};
    watch.size = sizeof(watch);
    watch.kind = PKC_COND_MEMORY;
    watch.slot = PKC_SLOT_ANY;
    watch.cond_slot = PKC_SLOT_ANY;
    watch.addr = 0x200;
    watch.end = 0x201;
    watch.access = PKC_ACCESS_WRITE | PKC_ACCESS_CPU;
    uint32_t id = 0;
    ASSERT_EQ(api->stop_add(core, &watch, &id), PKC_OK) << api->last_error();
    uint32_t ids[4] = {};
    PkcStopCond listed[4] = {};
    size_t count = 0;
    ASSERT_EQ(api->stop_list(core, ids, listed, 4, &count), PKC_OK);
    ASSERT_EQ(count, 1u);
    const uint32_t slot = listed[0].slot;

    auto ext = [&](uint32_t flags, uint32_t value, uint32_t mask, uint32_t width) {
        PkcWatchExt x{};
        x.size = sizeof(x);
        x.flags = flags;
        x.value = value;
        x.old_value = value;
        x.value_mask = mask;
        x.addr_mask = 0xFFFFFF;
        x.addr_compare = value;
        x.width = width;
        return api->knob_set_block(core, PKC_KNOB_WATCH_EXT, slot, &x, sizeof(x));
    };
    // Runs to the watch's stop (a few frames at most); its access.
    auto runToWatch = [&] {
        PkcStopHit h{};
        for (int i = 0; i < 40; ++i) {
            PkcRunRequest request{};
            request.size = sizeof(request);
            request.until = PKC_UNTIL_FRAME_END;
            PkcStop stop{};
            stop.size = sizeof(stop);
            EXPECT_EQ(api->run(core, &request, &stop), PKC_OK) << api->last_error();
            if (stop.reason == PKC_STOP_DEBUGGER) {
                size_t needed = 0;
                EXPECT_EQ(api->get_snapshot(core, PKC_SNAP_STOP_HIT, 0, &h, sizeof(h), &needed),
                          PKC_OK);
                return h;
            }
        }
        ADD_FAILURE() << "the watch never stopped";
        return h;
    };

    const uint32_t t = (cpu().d[0] + 1000) & 0xFFFF;
    // The value as a word: the word write that writes it, not the byte write before or after.
    ASSERT_EQ(ext(PKC_WATCH_VALUE | PKC_WATCH_WIDTH, t, 0xFFFF, 2), PKC_OK) << api->last_error();
    PkcStopHit h = runToWatch();
    EXPECT_EQ(h.watch_valid, 1u);
    EXPECT_EQ(h.watch_addr, 0x200u);
    EXPECT_EQ(h.watch_width, 2u);
    EXPECT_EQ(h.watch_value & 0xFFFF, t);
    EXPECT_EQ(cpu().d[0] & 0xFFFF, t);

    // A byte value at the byte's width: the byte write at $201, and the count's next match.
    const uint32_t b = (t + 5) & 0xFF;
    ASSERT_EQ(ext(PKC_WATCH_VALUE | PKC_WATCH_WIDTH, b, 0xFF, 1), PKC_OK);
    h = runToWatch();
    EXPECT_EQ(h.watch_addr, 0x201u);
    EXPECT_EQ(h.watch_width, 1u);
    EXPECT_EQ(h.watch_value & 0xFF, b);
    EXPECT_EQ(cpu().d[0] & 0xFFFF, (t + 5) & 0xFFFF);

    // The old value: the word write that replaces t + 9 (the byte write left the word whole).
    ASSERT_EQ(ext(PKC_WATCH_OLD | PKC_WATCH_WIDTH, (t + 9) & 0xFFFF, 0xFFFF, 2), PKC_OK);
    h = runToWatch();
    EXPECT_EQ(h.watch_addr, 0x200u);
    EXPECT_EQ(h.watch_value & 0xFFFF, (t + 10) & 0xFFFF);
    EXPECT_EQ(cpu().d[0] & 0xFFFF, (t + 10) & 0xFFFF);

    // The address mask: only an access that touches $200 (the word write, never the byte at
    // $201), with a low byte of t + 20.
    {
        PkcWatchExt x{};
        x.size = sizeof(x);
        x.flags = PKC_WATCH_ADDR_MASK | PKC_WATCH_VALUE;
        x.value = (t + 20) & 0xFF;
        x.value_mask = 0xFF;
        x.addr_mask = 0xFFFFFF;
        x.addr_compare = 0x200;
        ASSERT_EQ(api->knob_set_block(core, PKC_KNOB_WATCH_EXT, slot, &x, sizeof(x)), PKC_OK);
    }
    h = runToWatch();
    EXPECT_EQ(h.watch_addr, 0x200u);
    EXPECT_EQ(h.watch_width, 2u);
    EXPECT_EQ(cpu().d[0] & 0xFFFF, (t + 20) & 0xFFFF);

    // No conditions: the next write stops it, the byte write after that word write.
    ASSERT_EQ(ext(0, 0, 0, 0), PKC_OK);
    h = runToWatch();
    EXPECT_EQ(h.watch_valid, 1u);
    EXPECT_EQ(h.watch_addr, 0x201u);
    EXPECT_EQ(cpu().d[0] & 0xFFFF, (t + 20) & 0xFFFF);

    // What it refuses: a width that isn't 1, 2 or 4; a slot no stop_add made.
    EXPECT_EQ(ext(PKC_WATCH_WIDTH, 0, 0, 3), PKC_E_ARGUMENT);
    {
        PkcWatchExt x{};
        x.size = sizeof(x);
        x.flags = PKC_WATCH_VALUE;
        EXPECT_EQ(api->knob_set_block(core, PKC_KNOB_WATCH_EXT, slot == 5 ? 6 : 5, &x, sizeof(x)),
                  PKC_E_ARGUMENT);
    }
    // Making the slot again clears its conditions: a value never written doesn't hold it back.
    ASSERT_EQ(ext(PKC_WATCH_VALUE | PKC_WATCH_WIDTH, 0x12345678, 0xFFFFFFFF, 4), PKC_OK);
    ASSERT_EQ(api->stop_remove(core, id), PKC_OK);
    ASSERT_EQ(api->stop_add(core, &watch, &id), PKC_OK);
    h = runToWatch();
    EXPECT_EQ(h.watch_valid, 1u);
    EXPECT_EQ(api->stop_remove(core, id), PKC_OK);
}

// Reverse execution on a 68020 (the third run's part B, core-api.md F51): the cycle-exact one
// (m68k_run_2ce, the A1200's) counts since phase 5's B1; one that isn't cycle-exact runs
// m68k_run_2p, so the position, setting it and a stop at one are refused, with the CPU the core
// read; the host's IsReverseSupported() reads that answer.
TEST_F(NativeCore, ReverseExecutionCountsOnACycleExact68020)
{
    ASSERT_EQ(api->configure(core, (A500Text() + "cpu_type=68ec020\ncpu_model=68020\n"
                                                 "cpu_24bit_addressing=true\ncpu_cycle_exact=true\n"
                                                 "cpu_memory_cycle_exact=true\n")
                                       .c_str()),
              PKC_OK)
        << api->last_error();
    RunFrames(5);
    uint64_t icount = 0;
    EXPECT_EQ(api->rev_get_icount(core, &icount), PKC_OK) << api->last_error();
    EXPECT_GT(icount, 0u);
}

TEST_F(NativeCore, ReverseExecutionIsRefusedOnA68020NotCycleExact)
{
    uint64_t icount = 0;
    ASSERT_EQ(api->configure(core, (A500Text() + "cpu_type=68ec020\ncpu_model=68020\n"
                                                 "cpu_24bit_addressing=true\ncpu_compatible=true\n"
                                                 "cpu_cycle_exact=false\n"
                                                 "cpu_memory_cycle_exact=false\n")
                                       .c_str()),
              PKC_OK)
        << api->last_error();
    RunFrames(5);
    PkcCpuState s{};
    size_t needed = 0;
    ASSERT_EQ(api->get_snapshot(core, PKC_SNAP_CPU, 0, &s, sizeof(s), &needed), PKC_OK);
    EXPECT_EQ(api->rev_get_icount(core, &icount), PKC_E_UNSUPPORTED);
    EXPECT_NE(std::string(api->last_error()).find("a 68020, cycle-exact 0"), std::string::npos)
        << api->last_error();
    EXPECT_EQ(api->rev_set_icount(core, 1000), PKC_E_UNSUPPORTED);
    PkcStopCond c{};
    c.size = sizeof(c);
    c.kind = PKC_COND_ICOUNT;
    c.flags = PKC_COND_ONE_SHOT;
    c.slot = PKC_SLOT_ANY;
    c.cond_slot = PKC_SLOT_ANY;
    c.count = 100000;
    uint32_t id = 0;
    EXPECT_EQ(api->stop_add(core, &c, &id), PKC_E_UNSUPPORTED);
}

// The 68000 that isn't cycle-exact (m68k_run_1) is refused too (phase 5, core-api.md F69): its
// replays part from the live run, and across frames from each other.
TEST_F(NativeCore, ReverseExecutionIsRefusedOnA68000NotCycleExact)
{
    ASSERT_EQ(api->configure(core, (A500Text() + "cpu_compatible=true\ncpu_cycle_exact=false\n"
                                                 "cpu_memory_cycle_exact=false\n")
                                       .c_str()),
              PKC_OK)
        << api->last_error();
    RunFrames(5);
    uint64_t icount = 0;
    EXPECT_EQ(api->rev_get_icount(core, &icount), PKC_E_UNSUPPORTED);
    EXPECT_NE(std::string(api->last_error()).find("a 68000, cycle-exact 0, compatible 1"),
              std::string::npos)
        << api->last_error();
    EXPECT_EQ(api->rev_set_icount(core, 1000), PKC_E_UNSUPPORTED);
}

// The third run's part D1: Bartman's drawing (PKC_STREAM_DEBUG_DRAW, PuAE's 1520), UaeLib(88,
// 0-3, a2, a3, a4) through $F0FF60. A probe clears, draws a rectangle, a filled one and a text of
// 70 characters (63 kept), then 1025 filled rectangles: 1024 entries kept, 4 dropped, 1029 calls.
TEST_F(NativeCore, BartmanDrawingKeepsTheListAndCountsWhatDidntFit)
{
    PkcCaps caps{};
    caps.size = sizeof(caps);
    ASSERT_EQ(api->get_caps(core, &caps), PKC_OK);
    ASSERT_NE(caps.stream_mask & (uint64_t(1) << PKC_STREAM_DEBUG_DRAW), 0u);
    ASSERT_EQ(api->knob_set(core, PKC_KNOB_FORCE_BOOT_ROM, 0, 1), PKC_OK) << api->last_error();
    const fs::path disk = RegsProbeDisk(saveDir / "bartdraw.adf");
    ASSERT_EQ(api->configure(core, A500Text(disk.generic_string()).c_str()), PKC_OK)
        << api->last_error();
    RunFrames(100);

    std::string text;
    for (int i = 0; i < 7; ++i)
        text += "0123456789";
    ASSERT_EQ(api->write_memory(core, PKC_SPACE_CPU, 0x71000, text.c_str(), text.size() + 1, 0),
              PKC_OK)
        << api->last_error();
    // Each call: pea a4 (the colour); pea a3; pea a2; pea command.w; pea 88.w; jsr $f0ff60;
    // lea 20(sp),sp.
    std::vector<uint8_t> probe;
    auto bytes = [&](std::initializer_list<uint8_t> b) { probe.insert(probe.end(), b); };
    auto peaL = [&](uint32_t v) {
        bytes({0x48, 0x79, uint8_t(v >> 24), uint8_t(v >> 16), uint8_t(v >> 8), uint8_t(v)});
    };
    auto call = [&](uint16_t command, uint32_t a2, uint32_t a3, uint32_t a4) {
        peaL(a4);
        peaL(a3);
        peaL(a2);
        bytes({0x48, 0x78, uint8_t(command >> 8), uint8_t(command)}); // pea command.w
        bytes({0x48, 0x78, 0x00, 0x58});                              // pea 88.w
        bytes({0x4E, 0xB9, 0x00, 0xF0, 0xFF, 0x60});                  // jsr $f0ff60
        bytes({0x4F, 0xEF, 0x00, 0x14});                              // lea 20(sp),sp
    };
    call(0, 0, 0, 0);                            // debug_clear
    call(1, 0x000A0014, 0x00640032, 0x00FF0000); // rect (10,20)-(100,50), red
    call(2, 0x001E0028, 0x00C80096, 0x0000FF00); // filled (30,40)-(200,150), green
    call(3, 0x00050006, 0x00071000, 0x00FFFFFF); // text at (5,6)
    bytes({0x3E, 0x3C, 0x04, 0x00});             // move.w #1024,d7
    const size_t loop = probe.size();
    call(2, 0x00010002, 0x00030004, 0x00123456);
    const size_t dbf = probe.size();
    const int16_t back = int16_t(int(loop) - int(dbf + 2));
    bytes({0x51, 0xCF, uint8_t(uint16_t(back) >> 8), uint8_t(back)}); // dbf d7,loop
    bytes({0x60, 0xFE});                                              // bra.s *
    ASSERT_EQ(api->write_memory(core, PKC_SPACE_CPU, 0x70000, probe.data(), probe.size(), 0),
              PKC_OK)
        << api->last_error();
    ASSERT_EQ(api->set_register(core, PKC_REG_CPU, PKC_CPU_PC, 0x70000), PKC_OK)
        << api->last_error();
    RunFrames(10);

    struct Entry // PuAE's adm_dd_entry_t
    {
        int16_t x0, y0, x1, y1;
        uint32_t rgb;
        uint8_t cmd;
        uint8_t pad[3];
        char text[64];
    };
    static_assert(sizeof(Entry) == 80);
    std::vector<Entry> list(2048);
    uint64_t cursor = 0;
    PkcStreamInfo info{};
    info.size = sizeof(info);
    ASSERT_EQ(
        api->stream_read(core, PKC_STREAM_DEBUG_DRAW, 0, &cursor, list.data(), list.size(), &info),
        PKC_OK)
        << api->last_error();
    EXPECT_EQ(info.record_size, sizeof(Entry));
    ASSERT_EQ(info.count, 1024u);
    EXPECT_EQ(info.lost, 4u);
    EXPECT_NE(info.flags & PKC_STREAM_OVERFLOW, 0u);
    EXPECT_EQ(info.extra, 1029u) << "every call, the clear included";
    EXPECT_EQ(cursor, 1024u);
    const uint32_t generation = info.generation;
    EXPECT_GE(generation, 1029u);

    EXPECT_EQ(list[0].cmd, 1);
    EXPECT_EQ(list[0].x0, 10);
    EXPECT_EQ(list[0].y0, 20);
    EXPECT_EQ(list[0].x1, 100);
    EXPECT_EQ(list[0].y1, 50);
    EXPECT_EQ(list[0].rgb, 0xFF0000u);
    EXPECT_EQ(list[1].cmd, 2);
    EXPECT_EQ(list[1].x0, 30);
    EXPECT_EQ(list[1].y1, 150);
    EXPECT_EQ(list[1].rgb, 0x00FF00u);
    EXPECT_EQ(list[2].cmd, 3);
    EXPECT_EQ(list[2].x0, 5);
    EXPECT_EQ(list[2].y0, 6);
    EXPECT_EQ(list[2].x1, 5);
    EXPECT_EQ(list[2].y1, 6);
    EXPECT_EQ(std::string(list[2].text), text.substr(0, 63));
    EXPECT_EQ(list[1023].cmd, 2);
    EXPECT_EQ(list[1023].x1, 3);
    EXPECT_EQ(list[1023].rgb, 0x123456u);

    // From a cursor, as the host's reads go; then a clear forgets the list and the dropped count.
    cursor = 1022;
    ASSERT_EQ(api->stream_read(core, PKC_STREAM_DEBUG_DRAW, 0, &cursor, list.data(), 8, &info),
              PKC_OK);
    EXPECT_EQ(info.count, 2u);
    EXPECT_EQ(cursor, 1024u);
    ASSERT_EQ(api->stream_clear(core, PKC_STREAM_DEBUG_DRAW, 0), PKC_OK) << api->last_error();
    cursor = 0;
    ASSERT_EQ(
        api->stream_read(core, PKC_STREAM_DEBUG_DRAW, 0, &cursor, list.data(), list.size(), &info),
        PKC_OK);
    EXPECT_EQ(info.count, 0u);
    EXPECT_EQ(info.lost, 0u);
    EXPECT_EQ(info.generation, generation + 1);
    EXPECT_EQ(info.extra, 1029u);
}

// The third run's part D4: the chipset write blocks (PuAE's 1040). A probe runs a copper list
// with interrupts and every other DMA off: line 30 BPL1PTH = $0005, line 50 BPL1PTH = $0001,
// line 100 COLOR00, line 120 BPL1PTL = $2340, line 150 COLOR00. PKC_STREAM_BPLPT records the
// pointer the BPL1PTL write makes: $12340, or $52340 when line 50's write was dropped.
// COPPER_BLOCK drops a write before the register-write stream sees it; BPLPTR_BLOCK after.
TEST_F(NativeCore, TheCopperAndBitplanePointerBlocksDropTheirWrites)
{
    PkcCaps caps{};
    caps.size = sizeof(caps);
    ASSERT_EQ(api->get_caps(core, &caps), PKC_OK);
    ASSERT_NE(caps.knob_mask & (uint64_t(1) << PKC_KNOB_COPPER_BLOCK), 0u);
    ASSERT_NE(caps.knob_mask & (uint64_t(1) << PKC_KNOB_BPLPTR_BLOCK), 0u);
    // Any time, machine or not, as the host pushes them at a core's load.
    PkcLineRange off{};
    off.size = sizeof(off);
    off.first_line = 52;
    off.last_line = 308;
    ASSERT_EQ(api->knob_set_block(core, PKC_KNOB_COPPER_BLOCK, 0, &off, sizeof(off)), PKC_OK)
        << api->last_error();
    ASSERT_EQ(api->configure(core, A500Text().c_str()), PKC_OK) << api->last_error();
    RunFrames(100);

    auto be = [](std::initializer_list<uint16_t> words) {
        std::vector<uint8_t> out;
        for (uint16_t w : words) {
            out.push_back(uint8_t(w >> 8));
            out.push_back(uint8_t(w));
        }
        return out;
    };
    const std::vector<uint8_t> list = be(
        {0x1E01, 0xFFFE, 0x00E0, 0x0005, 0x3201, 0xFFFE, 0x00E0, 0x0001, 0x6401, 0xFFFE, 0x0180,
         0x0F00, 0x7801, 0xFFFE, 0x00E2, 0x2340, 0x9601, 0xFFFE, 0x0180, 0x00F0, 0xFFFF, 0xFFFE});
    const std::vector<uint8_t> probe = be({
        0x4DF9, 0x00DF, 0xF000,         // lea $dff000,a6
        0x3D7C, 0x7FFF, 0x009A,         // move.w #$7fff,intena(a6)
        0x3D7C, 0x7FFF, 0x0096,         // move.w #$7fff,dmacon(a6)
        0x2D7C, 0x0007, 0x1000, 0x0080, // move.l #$71000,cop1lc(a6)
        0x3D40, 0x0088,                 // move.w d0,copjmp1(a6)
        0x3D7C, 0x8280, 0x0096,         // move.w #$8280,dmacon(a6): DMAEN, COPEN
        0x60FE,                         // bra.s *
    });
    ASSERT_EQ(api->write_memory(core, PKC_SPACE_CPU, 0x71000, list.data(), list.size(), 0), PKC_OK);
    ASSERT_EQ(api->write_memory(core, PKC_SPACE_CPU, 0x70000, probe.data(), probe.size(), 0),
              PKC_OK);
    ASSERT_EQ(api->set_register(core, PKC_REG_CPU, PKC_CPU_PC, 0x70000), PKC_OK);
    RunFrames(2);

    struct Frame
    {
        std::vector<int> colour_lines; // the copper's COLOR00 writes the stream saw
        bool bplpth_50 = false;        // the copper's line 50 BPL1PTH write, seen
        uint32_t ptr_120 = 0;          // the pointer line 120's BPL1PTL write made
    };
    auto frame = [&]() {
        EXPECT_EQ(api->stream_clear(core, PKC_STREAM_REG_WRITE, 0), PKC_OK);
        EXPECT_EQ(api->stream_clear(core, PKC_STREAM_BPLPT, 0), PKC_OK);
        RunFrames(1);
        Frame f;
        std::vector<PkcRegWriteRecord> writes(4096);
        uint64_t cursor = 0;
        PkcStreamInfo info{};
        info.size = sizeof(info);
        EXPECT_EQ(api->stream_read(core, PKC_STREAM_REG_WRITE, 0, &cursor, writes.data(),
                                   writes.size(), &info),
                  PKC_OK);
        for (uint32_t i = 0; i < info.count; ++i) {
            const PkcRegWriteRecord& w = writes[i];
            if (!w.from_copper)
                continue;
            if (w.reg == 0x180)
                f.colour_lines.push_back(w.vpos);
            if (w.reg == 0x0E0 && w.value == 0x0001)
                f.bplpth_50 = true;
        }
        std::vector<PkcBplptRecord> ptrs(1024);
        cursor = 0;
        EXPECT_EQ(
            api->stream_read(core, PKC_STREAM_BPLPT, 0, &cursor, ptrs.data(), ptrs.size(), &info),
            PKC_OK);
        for (uint32_t i = 0; i < info.count; ++i) {
            if (ptrs[i].plane == 0 && ptrs[i].vpos == 120)
                f.ptr_120 = ptrs[i].ptr;
        }
        return f;
    };

    Frame f = frame();
    EXPECT_EQ(f.colour_lines, (std::vector<int>{100, 150}));
    EXPECT_TRUE(f.bplpth_50);
    EXPECT_EQ(f.ptr_120, 0x12340u);

    PkcLineRange copper{};
    copper.size = sizeof(copper);
    copper.value = 1;
    copper.first_line = 110; // high to low is the same range
    copper.last_line = 90;
    ASSERT_EQ(api->knob_set_block(core, PKC_KNOB_COPPER_BLOCK, 0, &copper, sizeof(copper)), PKC_OK);
    PkcLineRange planes{};
    planes.size = sizeof(planes);
    planes.value = 1; // BPL1PT
    planes.first_line = 40;
    planes.last_line = 60;
    ASSERT_EQ(api->knob_set_block(core, PKC_KNOB_BPLPTR_BLOCK, 0, &planes, sizeof(planes)), PKC_OK);
    PkcLineRange got{};
    size_t needed = 0;
    ASSERT_EQ(api->knob_get_block(core, PKC_KNOB_BPLPTR_BLOCK, 0, &got, sizeof(got), &needed),
              PKC_OK);
    EXPECT_EQ(got.value, 1);
    EXPECT_EQ(got.first_line, 40);
    EXPECT_EQ(got.last_line, 60);
    f = frame();
    EXPECT_EQ(f.colour_lines, (std::vector<int>{150})) << "line 100's write dropped, unseen";
    EXPECT_TRUE(f.bplpth_50) << "a blocked pointer write is still seen";
    EXPECT_EQ(f.ptr_120, 0x52340u) << "line 50's BPL1PTH dropped";

    copper.value = 0;
    planes.value = 0;
    ASSERT_EQ(api->knob_set_block(core, PKC_KNOB_COPPER_BLOCK, 0, &copper, sizeof(copper)), PKC_OK);
    ASSERT_EQ(api->knob_set_block(core, PKC_KNOB_BPLPTR_BLOCK, 0, &planes, sizeof(planes)), PKC_OK);
    f = frame();
    EXPECT_EQ(f.colour_lines, (std::vector<int>{100, 150}));
    EXPECT_EQ(f.ptr_120, 0x12340u);
}

// The third run's part D3: the blitter's kill switch (PuAE's 1050). A probe clears 4 lines of 4
// words at $60000 to $FFFF with a D-only blit and waits for BBUSY to clear: with
// PKC_KNOB_BLITTER_WRITES at 0 the blit runs to its end and the memory keeps its $AA bytes.
TEST_F(NativeCore, TheBlitterKillSwitchDropsTheWritesNotTheBlit)
{
    PkcCaps caps{};
    caps.size = sizeof(caps);
    ASSERT_EQ(api->get_caps(core, &caps), PKC_OK);
    ASSERT_NE(caps.knob_mask & (uint64_t(1) << PKC_KNOB_BLITTER_WRITES), 0u);
    ASSERT_EQ(api->configure(core, A500Text().c_str()), PKC_OK) << api->last_error();
    RunFrames(100);
    const uint8_t probe[] = {
        0x4D, 0xF9, 0x00, 0xDF, 0xF0, 0x00,             // lea $dff000,a6
        0x3D, 0x7C, 0x82, 0x40, 0x00, 0x96,             // move.w #$8240,dmacon(a6)
        0x2D, 0x7C, 0x00, 0x06, 0x00, 0x00, 0x00, 0x54, // move.l #$60000,bltdpt(a6)
        0x3D, 0x7C, 0x00, 0x00, 0x00, 0x66,             // move.w #0,bltdmod(a6)
        0x3D, 0x7C, 0x01, 0xFF, 0x00, 0x40,             // move.w #$01ff,bltcon0(a6)
        0x3D, 0x7C, 0x00, 0x00, 0x00, 0x42,             // move.w #0,bltcon1(a6)
        0x3D, 0x7C, 0x01, 0x04, 0x00, 0x58,             // move.w #$0104,bltsize(a6)
        0x08, 0x2E, 0x00, 0x06, 0x00, 0x02,             // btst #6,dmaconr(a6)
        0x08, 0x2E, 0x00, 0x06, 0x00, 0x02,             // .wait: btst #6,dmaconr(a6)
        0x66, 0xF8,                                     // bne.s .wait
        0x60, 0xFE,                                     // bra.s *
    };
    const uint32_t done = 0x70000 + sizeof(probe) - 2;
    std::vector<uint8_t> fill(32, 0xAA);
    auto run = [&](int64_t writes) {
        EXPECT_EQ(api->knob_set(core, PKC_KNOB_BLITTER_WRITES, 0, writes), PKC_OK);
        int64_t now = -1;
        EXPECT_EQ(api->knob_get(core, PKC_KNOB_BLITTER_WRITES, 0, &now), PKC_OK);
        EXPECT_EQ(now, writes);
        EXPECT_EQ(api->write_memory(core, PKC_SPACE_CPU, 0x60000, fill.data(), fill.size(), 0),
                  PKC_OK);
        EXPECT_EQ(api->write_memory(core, PKC_SPACE_CPU, 0x70000, probe, sizeof(probe), 0), PKC_OK);
        EXPECT_EQ(api->set_register(core, PKC_REG_CPU, PKC_CPU_PC, 0x70000), PKC_OK);
        RunFrames(2);
        PkcCpuState s{};
        size_t needed = 0;
        EXPECT_EQ(api->get_snapshot(core, PKC_SNAP_CPU, 0, &s, sizeof(s), &needed), PKC_OK);
        EXPECT_EQ(s.pc, done) << "the blit ended";
        std::vector<uint8_t> mem(32);
        EXPECT_EQ(api->read_memory(core, PKC_SPACE_CPU, 0x60000, mem.data(), mem.size(), 0),
                  PKC_OK);
        return mem;
    };
    EXPECT_EQ(run(0), fill) << "the writes dropped";
    EXPECT_EQ(run(1), std::vector<uint8_t>(32, 0xFF)) << "the writes back";
}

// The third run's stretch (group 9, PuAE's 1610): PKC_KNOB_RTC_FIXED. An A500 with an MSM6242B
// clock, fixed at 1990-06-15 12:34:56 UTC: a probe reads the chip's thirteen registers (BCD
// digits, the low nibble of each odd byte at $DC0000) into $71000, and they say that date,
// whatever the host's clock and time zone; 0 gives the host's clock back.
TEST_F(NativeCore, AFixedClockReadsTheTimeItWasGiven)
{
    PkcCaps caps{};
    caps.size = sizeof(caps);
    ASSERT_EQ(api->get_caps(core, &caps), PKC_OK);
    ASSERT_NE(caps.knob_mask & (uint64_t(1) << PKC_KNOB_RTC_FIXED), 0u);
    const int64_t when = 645453296; // 1990-06-15 12:34:56 UTC
    ASSERT_EQ(api->knob_set(core, PKC_KNOB_RTC_FIXED, 0, when), PKC_OK) << api->last_error();
    int64_t got = 0;
    ASSERT_EQ(api->knob_get(core, PKC_KNOB_RTC_FIXED, 0, &got), PKC_OK);
    EXPECT_EQ(got, when);
    ASSERT_EQ(api->configure(core, (A500Text() + "rtc=MSM6242B\n").c_str()), PKC_OK)
        << api->last_error();
    RunFrames(100);
    const uint8_t probe[] = {
        0x41, 0xF9, 0x00, 0xDC, 0x00, 0x00, // lea $dc0000,a0
        0x43, 0xF9, 0x00, 0x07, 0x10, 0x00, // lea $71000,a1
        0x70, 0x0F,                         // moveq #15,d0
        0x12, 0xE8, 0x00, 0x03,             // .l: move.b 3(a0),(a1)+
        0x58, 0x88,                         // addq.l #4,a0
        0x51, 0xC8, 0xFF, 0xF8,             // dbf d0,.l
        0x60, 0xFE,                         // bra.s *
    };
    auto read = [&]() {
        EXPECT_EQ(api->write_memory(core, PKC_SPACE_CPU, 0x70000, probe, sizeof(probe), 0), PKC_OK);
        EXPECT_EQ(api->set_register(core, PKC_REG_CPU, PKC_CPU_PC, 0x70000), PKC_OK);
        RunFrames(1);
        std::vector<uint8_t> regs(16);
        EXPECT_EQ(api->read_memory(core, PKC_SPACE_CPU, 0x71000, regs.data(), regs.size(), 0),
                  PKC_OK);
        for (auto& r : regs)
            r &= 0x0F;
        return regs;
    };
    auto digits = [](const std::vector<uint8_t>& r, int at) { return r[at + 1] * 10 + r[at]; };
    std::vector<uint8_t> r = read();
    EXPECT_EQ(digits(r, 10), 90) << "year";
    EXPECT_EQ(digits(r, 8), 6) << "month";
    EXPECT_EQ(digits(r, 6), 15) << "day";
    EXPECT_EQ(digits(r, 4) % 20, 12) << "hour (24-hour)"; // bit 2 of the tens is PM in 12-hour
    EXPECT_EQ(digits(r, 2), 34) << "minute";
    // Two seconds of emulated time since the knob: 101 frames at 50 Hz.
    EXPECT_GE(digits(r, 0), 56);
    EXPECT_LE(digits(r, 0), 59);

    ASSERT_EQ(api->knob_set(core, PKC_KNOB_RTC_FIXED, 0, 0), PKC_OK);
    r = read();
    EXPECT_GE(digits(r, 10) + 1900 + (digits(r, 10) < 78 ? 100 : 0), 2024) << "the host's year";
}

// ---- Phase 3 part B: PuAE's fixes, re-tested on 6.1 (D:\scratch\pk-winuae-build\
// next-prompt-phase3-night.md). A test that passes on the fork as it is shows the bug isn't
// there; it stays, so a merge that brings it back is caught.

namespace {

// A boot block that writes `value` as a long at each address, turns the interrupts off (the OS
// may have its MemHeader where the pattern goes) and waits there.
fs::path GuestWritesDisk(const fs::path& path,
                         const std::vector<std::pair<uint32_t, uint32_t>>& writes)
{
    std::vector<uint8_t> code = {0x33, 0xFC, 0x7F, 0xFF, 0x00, 0xDF, 0xF0, 0x9A}; // INTENA off
    for (const auto& [addr, value] : writes) {
        code.insert(code.end(), {0x23, 0xFC}); // move.l #value,addr.l
        for (int s = 24; s >= 0; s -= 8)
            code.push_back(uint8_t(value >> s));
        for (int s = 24; s >= 0; s -= 8)
            code.push_back(uint8_t(addr >> s));
    }
    code.insert(code.end(), {0x60, 0xFE}); // bra.s *
    return BootBlockDisk(path, code.data(), code.size());
}

// B2: a Zorro II board of `mb` MB on the A500; the guest writes at its start, its last long and
// $7FFFFC (where PuAE's rotated 8 MB board wraps), and read_memory and the map's host pointer
// read the same bytes back. On the fork the board is one region: the natmem reservation runs
// the autoconfig scan before the board is allocated, so its bank's start is $200000 and the
// block isn't rotated (PuAE allocates at start 0 and its map splits the board in two).
void ZorroIIBoardReadsBack(const PkcApi* api, PkcCore* core, const fs::path& romDir,
                           const fs::path& saveDir, uint32_t mb)
{
    const uint32_t end = 0x200000 + mb * 0x100000;
    std::vector<std::pair<uint32_t, uint32_t>> writes = {{0x200000, 0x5045454Bu},
                                                         {end - 4, 0x41424F4Fu}};
    if (end > 0x800000)
        writes.push_back({0x7FFFFC, 0x57524150u});
    pkc::NativeMachine machine;
    machine.modelId = "A500";
    machine.kickstartPath = (romDir / "kick34005.A500").string();
    machine.chipMemory = "1";
    machine.slowMemory = "0";
    machine.fastMemory = std::to_string(mb);
    machine.df0 = GuestWritesDisk(saveDir / "z2.adf", writes).string();
    ASSERT_EQ(api->configure(core, pkc::NativeMachineLines(machine).c_str()), PKC_OK)
        << api->last_error();
    PkcRunRequest request{};
    request.size = sizeof(request);
    request.until = PKC_UNTIL_FRAMES;
    request.count = 400; // the boot block runs at about frame 200
    PkcStop stop{};
    stop.size = sizeof(stop);
    ASSERT_EQ(api->run(core, &request, &stop), PKC_OK) << api->last_error();

    PkcMemRegion regions[32]{};
    size_t needed = 0;
    ASSERT_EQ(api->get_snapshot(core, PKC_SNAP_MEMORY_MAP, 0, regions, sizeof(regions), &needed),
              PKC_OK)
        << api->last_error();
    std::vector<PkcMemRegion> board;
    for (size_t i = 0; i < needed / sizeof(PkcMemRegion); ++i)
        if (regions[i].addr < end && regions[i].addr + regions[i].length > 0x200000)
            board.push_back(regions[i]);
    ASSERT_EQ(board.size(), 1u) << "the board is one region on the fork";
    EXPECT_EQ(board[0].addr, 0x200000u);
    EXPECT_EQ(board[0].length, mb * 0x100000u);
    ASSERT_NE(board[0].host, nullptr);
    for (const auto& [addr, value] : writes) {
        uint8_t got[4]{};
        ASSERT_EQ(api->read_memory(core, PKC_SPACE_CPU, addr, got, 4, PKC_MEM_PEEK), PKC_OK)
            << std::hex << addr;
        const uint32_t v =
            (uint32_t(got[0]) << 24) | (uint32_t(got[1]) << 16) | (uint32_t(got[2]) << 8) | got[3];
        EXPECT_EQ(v, value) << std::hex << addr;
        EXPECT_EQ(std::memcmp(board[0].host + (addr - board[0].addr), got, 4), 0)
            << "the map's pointer, at " << std::hex << addr;
    }
}

#ifdef _WIN32
// The process's open handles (kernel32's GetProcessHandleCount, declared here rather than
// through <windows.h>).
extern "C"
    __declspec(dllimport) int __stdcall GetProcessHandleCount(void* process, unsigned long* count);
extern "C" __declspec(dllimport) void* __stdcall GetCurrentProcess(void);
unsigned long ProcessHandles()
{
    unsigned long n = 0;
    GetProcessHandleCount(GetCurrentProcess(), &n);
    return n;
}

// PROCESS_MEMORY_COUNTERS_EX, for the process's private memory.
struct ProcessMemory
{
    unsigned long cb = sizeof(ProcessMemory);
    unsigned long pageFaults = 0;
    size_t workingSetAndPools[6] = {};
    size_t pagefileUsage = 0;
    size_t peakPagefileUsage = 0;
    size_t privateUsage = 0;
};
extern "C" __declspec(dllimport) int __stdcall K32GetProcessMemoryInfo(void* process, void* memory,
                                                                       unsigned long size);
int64_t ProcessPrivateBytes()
{
    ProcessMemory memory;
    K32GetProcessMemoryInfo(GetCurrentProcess(), &memory, sizeof(memory));
    return static_cast<int64_t>(memory.privateUsage);
}
#endif

} // namespace

TEST_F(NativeCore, AFourMegabyteZorroIIBoardReadsBackWhereTheGuestWrote)
{
    ZorroIIBoardReadsBack(api, core, romDir, saveDir, 4);
}

TEST_F(NativeCore, AnEightMegabyteZorroIIBoardReadsBackWhereTheGuestWrote)
{
    ZorroIIBoardReadsBack(api, core, romDir, saveDir, 8);
}

// B2 through the host: the A500 with 8 MB of Zorro II RAM. The Memory Map lists it as one
// region (PuAE's was two when its machine was the first in the process, its block rotated:
// $200000 for 6 MB, then $800000 for 2 MB). Exec's MemHeader at the board's start holds the
// bytes it held on PuAE.
TEST(NativeCoreHost, AZorroIIBoardIsOneRegionWithExecsMemHeader)
{
    const std::string corePath = WinuaeCorePath();
    if (corePath.empty())
        GTEST_SKIP() << "PEEKABOO_TEST_WINUAE_CORE is not set";
    struct Seen
    {
        std::vector<std::pair<uint32_t, uint32_t>> board; // address, size
        std::vector<uint8_t> head;                        // 32 bytes at $200000
    };
    auto look = [](const std::string& path) {
        Seen s;
        auto emulator = std::make_unique<adm::AmigaEmulator>();
        emulator->SetMuted(true);
        emulator->SetSystemDirectory(fs::absolute("emulation").string());
        EXPECT_TRUE(emulator->SelectModelPreset(adm::AmigaModel::A500));
        emulator->SetUserVariable("puae_fastmem_size", "8");
        EXPECT_TRUE(emulator->LoadCore(path));
        EXPECT_TRUE(emulator->StartEmpty()) << emulator->GetStartError();
        for (int i = 0; i < 300; ++i)
            emulator->StepOneFrame(false);
        for (const auto& r : emulator->GetMemoryRegions()) {
            if (r.amigaAddr >= 0x200000 && r.amigaAddr < 0xA00000) {
                s.board.push_back({r.amigaAddr, r.size});
                if (r.amigaAddr == 0x200000 && r.hostPtr)
                    s.head.assign(r.hostPtr, r.hostPtr + 32);
            }
        }
        emulator->UnloadCore();
        return s;
    };
    const Seen seen = look(corePath);
    const std::vector<std::pair<uint32_t, uint32_t>> one = {{0x200000, 0x800000}};
    EXPECT_EQ(seen.board, one);
    ASSERT_EQ(seen.head.size(), 32u);
    EXPECT_EQ(seen.head[8], 10u) << "ln_Type NT_MEMORY";
    std::string head;
    for (const uint8_t byte : seen.head) {
        char hex[3];
        std::snprintf(hex, sizeof(hex), "%02X", byte);
        head += hex;
    }
    EXPECT_EQ(head, "0000040000C004C20A0000FC4E7C0005002000200020002000A00000007FFFE0")
        << "exec's MemHeader for the board, as on PuAE";
}

// B3 (PuAE's 1570): an A1200 stays 24-bit after a live CPU change. PuAE's front end rewrote
// address_space_24 from the CPU model on every option update, which is false for the 68EC020;
// the fork's apply_config sets only the lines it is given. With 24 bits every bank is mirrored
// each 16 MB, so the ROM answers at $01F80000 too. The control: a 32-bit A1200 has no mirror.
TEST_F(NativeCore, AnA1200StaysTwentyFourBitAfterALiveCpuChange)
{
    if (!fs::is_regular_file(romDir / "kick40068.A1200"))
        GTEST_SKIP() << "no kick40068.A1200 in emulation/";
    pkc::NativeMachine machine;
    machine.modelId = "A1200";
    machine.kickstartPath = (romDir / "kick40068.A1200").string();
    machine.chipMemory = "2";
    machine.slowMemory = "0";
    machine.fastMemory = "0";
    ASSERT_EQ(api->configure(core, pkc::NativeMachineLines(machine).c_str()), PKC_OK)
        << api->last_error();
    RunFrames(100);
    auto mirrored = [&]() {
        uint8_t low[16]{}, high[16]{};
        EXPECT_EQ(api->read_memory(core, PKC_SPACE_CPU, 0xF80000, low, 16, PKC_MEM_PEEK), PKC_OK);
        const int32_t status =
            api->read_memory(core, PKC_SPACE_CPU, 0x01F80000, high, 16, PKC_MEM_PEEK);
        return status == PKC_OK && std::memcmp(low, high, 16) == 0;
    };
    EXPECT_TRUE(mirrored()) << "a 68EC020 has 24-bit addressing";
    PkcApplyResult result{};
    result.size = sizeof(result);
    ASSERT_EQ(api->apply_config(core,
                                "cpu_compatible=false\ncpu_cycle_exact=false\n"
                                "cpu_memory_cycle_exact=false\n",
                                &result),
              PKC_OK)
        << api->last_error();
    RunFrames(5);
    ASSERT_EQ(api->reset(core, PKC_RESET_HARD), PKC_OK);
    RunFrames(100);
    EXPECT_TRUE(mirrored()) << "still 24-bit after the live CPU change";
    ASSERT_EQ(api->apply_config(core, "cpu_24bit_addressing=false\n", &result), PKC_OK)
        << api->last_error();
    RunFrames(5);
    ASSERT_EQ(api->reset(core, PKC_RESET_HARD), PKC_OK);
    RunFrames(100);
    EXPECT_FALSE(mirrored()) << "the control: 32-bit, no mirror";
}

// B4 (PuAE's 1760, debugger-test-effect.md): looking at DENISEID and HHPOSR on an OCS machine
// writes nothing. 6.1's own bank read takes both as write-only there and writes the bus latch
// into them (that is the CPU's read, PKC_MEM_BUS or no flag); the host reads custom registers
// with PKC_MEM_PEEK, which on the fork is peekaboo_custom_peek: no write, no register log.
TEST_F(NativeCore, PeekingDeniseIdAndHhposrOnOcsWritesNothing)
{
    ASSERT_EQ(api->configure(core, A500Text().c_str()), PKC_OK) << api->last_error();
    RunFrames(300);
    std::vector<PkcRegWriteRecord> writes(16384);
    uint64_t cursor = 0;
    PkcStreamInfo info{};
    info.size = sizeof(info);
    ASSERT_EQ(api->stream_read(core, PKC_STREAM_REG_WRITE, 0, &cursor, writes.data(), writes.size(),
                               &info),
              PKC_OK)
        << api->last_error();
    uint8_t w[2]{};
    EXPECT_EQ(api->read_memory(core, PKC_SPACE_CUSTOM, 0x07C, w, 2, PKC_MEM_PEEK), PKC_E_NOT_FOUND);
    EXPECT_EQ(api->read_memory(core, PKC_SPACE_CUSTOM, 0x1DA, w, 2, PKC_MEM_PEEK), PKC_E_NOT_FOUND);
    for (const uint32_t reg : {0x002u, 0x004u, 0x006u, 0x00Au, 0x00Cu, 0x00Eu, 0x010u, 0x012u,
                               0x014u, 0x016u, 0x018u, 0x01Au, 0x01Cu, 0x01Eu}) {
        const int32_t s = api->read_memory(core, PKC_SPACE_CUSTOM, reg, w, 2, PKC_MEM_PEEK);
        EXPECT_TRUE(s == PKC_OK || s == PKC_E_NOT_FOUND) << std::hex << reg << " " << s;
    }
    ASSERT_EQ(api->stream_read(core, PKC_STREAM_REG_WRITE, 0, &cursor, writes.data(), writes.size(),
                               &info),
              PKC_OK);
    EXPECT_EQ(info.count, 0u) << "a peek wrote to a register";
    // The CPU's read of DENISEID on OCS is a write of the bus latch, as on the chip: logged.
    api->read_memory(core, PKC_SPACE_CUSTOM, 0x07C, w, 2, 0);
    ASSERT_EQ(api->stream_read(core, PKC_STREAM_REG_WRITE, 0, &cursor, writes.data(), writes.size(),
                               &info),
              PKC_OK);
    std::printf("B4 control: a bus read of $07C logged %u write(s)%s\n", info.count,
                info.count && writes[0].reg == 0x07C ? " to $07C" : "");
}

// B5 (PuAE's 1390): the console's `fr <n>` takes node n off. In 5.3.1 `fr 19` fell through to
// `f <start> <end>`, armed a PC range and left the node on; 6.1 reads the number.
TEST_F(NativeCore, TheConsolesFrClearsTheNode)
{
    ASSERT_EQ(api->configure(core, A500Text().c_str()), PKC_OK) << api->last_error();
    RunFrames(100);
    PkcStopCond c{};
    c.size = sizeof(c);
    c.kind = PKC_COND_PC;
    c.addr = 0x70000; // nothing runs there
    c.slot = PKC_SLOT_ANY;
    uint32_t id = 0;
    ASSERT_EQ(api->stop_add(core, &c, &id), PKC_OK) << api->last_error();
    PkcStopCond listed[24] = {};
    uint32_t ids[24] = {};
    size_t count = 0;
    ASSERT_EQ(api->stop_list(core, ids, listed, 24, &count), PKC_OK);
    ASSERT_EQ(count, 1u);
    const uint32_t slot = listed[0].slot;
    char out[4096]{};
    size_t needed = 0;
    const std::string command = "fr " + std::to_string(slot);
    ASSERT_EQ(api->debug_command(core, command.c_str(), out, sizeof(out), &needed), PKC_OK)
        << api->last_error();
    EXPECT_NE(std::string(out).find("Breakpoint " + std::to_string(slot) + " removed."),
              std::string::npos)
        << out;
    ASSERT_EQ(api->stop_list(core, ids, listed, 24, &count), PKC_OK);
    EXPECT_EQ(count, 0u) << "the node is off";
    for (int i = 0; i < 3; ++i)
        EXPECT_EQ(RunFrames(1).reason, uint32_t(PKC_STOP_UNTIL)) << "nothing armed: " << i;
}

// B6 (PuAE's 1360): with the crop off the picture is the whole row, and a centring by hand can't
// move the crop past the row's end, where PuAE read the next row's first pixels down the right
// edge. The fork's port of PuAE's centring clamps the crop at 0; WinUAE then moves the line
// itself in its row (+10 lores: 20 pixels right), and the columns that leaves are the border's.
TEST_F(NativeCore, ACentringByHandStaysInsideTheRow)
{
    pkc::NativeMachine machine;
    machine.modelId = "A500";
    machine.kickstartPath = (romDir / "kick34005.A500").string();
    machine.chipMemory = "1";
    machine.slowMemory = "2";
    machine.fastMemory = "0";
    machine.df0 =
        PictureProbeDisk(saveDir / "picture.adf", {0x2c81, 0x2cc1, 0x0038, 0x00d0, 0x1200, 0x0000})
            .string();
    machine.picture.crop = "disabled";
    ASSERT_EQ(api->configure(core, pkc::NativeMachineLines(machine).c_str()), PKC_OK)
        << api->last_error();
    using Rows = std::vector<std::vector<uint32_t>>;
    auto rows = [&]() {
        PkcFrame frame{};
        frame.size = sizeof(frame);
        EXPECT_EQ(api->get_frame(core, &frame), PKC_OK) << api->last_error();
        Rows out(frame.height, std::vector<uint32_t>(frame.width));
        for (uint32_t y = 0; y < frame.height; ++y)
            for (uint32_t x = 0; x < frame.width; ++x) {
                uint32_t p = 0;
                std::memcpy(&p,
                            static_cast<const uint8_t*>(frame.pixels) + size_t(y) * frame.pitch +
                                size_t(x) * 4,
                            4);
                out[y][x] = p & 0xFFFFFFu;
            }
        return out;
    };
    RunFrames(700);
    EXPECT_EQ(ThePicture(api, core).cropX, 0);
    const Rows still = rows();
    ASSERT_GT(still.size(), 200u);
    const uint32_t border = still[2][2];
    PkcApplyResult result{};
    result.size = sizeof(result);
    for (const auto& [pos, expectShift] :
         {std::pair<const char*, int>{"peekaboo.picture.horizontal_pos=-10\n", 0},
          std::pair<const char*, int>{"peekaboo.picture.horizontal_pos=10\n", 20}}) {
        ASSERT_EQ(api->apply_config(core, pos, &result), PKC_OK) << api->last_error();
        RunFrames(10);
        const Picture p = ThePicture(api, core);
        PkcDisplayGeometry g{};
        size_t needed = 0;
        ASSERT_EQ(api->get_snapshot(core, PKC_SNAP_DISPLAY_GEOMETRY, 0, &g, sizeof(g), &needed),
                  PKC_OK);
        EXPECT_EQ(p.cropX, 0) << pos;
        EXPECT_LE(g.crop_x + int32_t(p.width), g.full_w) << pos;
        const Rows moved = rows();
        ASSERT_EQ(moved.size(), still.size()) << pos;
        const int width = int(still[0].size());
        // Each row is its own row moved, never another's; what the move leaves is border.
        int bad = 0;
        for (size_t y = 0; y < still.size(); ++y)
            for (int x = 0; x < width; ++x) {
                const int from = x - expectShift;
                const uint32_t want = from >= 0 && from < width ? still[y][size_t(from)] : border;
                bad += moved[y][size_t(x)] != want;
            }
        EXPECT_EQ(bad, 0) << pos << ": pixels not the row's own, moved " << expectShift;
    }
}

// B7 (PuAE's 0920-0950): the semaphores and comm pipes. 6.1's od-unix semaphores are a mutex and a
// condition variable (0920, 0930, 0950 are fixed there), but a directory unit's two comm pipes
// are freed at each reset without destroy_comm_pipe() (filesys.cpp's close_filesys_unit), and
// destroy_comm_pipe() never frees the pipe's buffer: six semaphores and the buffers a reset.
// winpthreads' condition variables hold kernel handles, so the process's handle count shows it.
TEST_F(NativeCore, ResetsWithADirectoryUnitDontLeakHandles)
{
#ifndef _WIN32
    GTEST_SKIP() << "counts Windows handles";
#else
    const fs::path dir = saveDir / "dh0";
    fs::create_directories(dir / "s");
    std::ofstream(dir / "s" / "startup-sequence") << "echo \"hello\"\n";
    const std::string text =
        A500Text() + "filesystem2=rw,DH0:Work:" + dir.generic_string() + ",0\n";
    ASSERT_EQ(api->configure(core, text.c_str()), PKC_OK) << api->last_error();
    RunFrames(200);
    ASSERT_EQ(api->reset(core, PKC_RESET_HARD), PKC_OK);
    RunFrames(60);
    const unsigned long before = ProcessHandles();
    for (int i = 0; i < 20; ++i) {
        ASSERT_EQ(api->reset(core, PKC_RESET_HARD), PKC_OK);
        RunFrames(60);
    }
    const unsigned long after = ProcessHandles();
    std::printf("B7 handles %lu -> %lu over 20 resets\n", before, after);
    EXPECT_LT(after, before + 20) << "handles grew by " << (after - before);
#endif
}

// save_state_internal() freed most of the blocks it wrote but not the expansion boards', the
// Picasso96's or a cartridge's (fixed in the fork's savestate.cpp, core 2.0.10): 55 KB a state on
// an A4040RTG, a cartridge's whole RAM with one fitted. The frame-start capture takes a state
// every frame, so Peekaboo grew by megabytes a second with a debugger window open.
TEST(NativeCoreHost, SavingAStateLeaksNoMemory)
{
#ifndef _WIN32
    GTEST_SKIP() << "reads Windows' count of the process's private memory";
#else
    const std::string corePath = WinuaeCorePath();
    if (corePath.empty())
        GTEST_SKIP() << "PEEKABOO_TEST_WINUAE_CORE is not set";
    if (!fs::is_regular_file(fs::absolute("emulation") / "kick40068.A4000"))
        GTEST_SKIP() << "no A4000 Kickstart in emulation/";
    const std::pair<adm::AmigaModel, const char*> machines[] = {
        {adm::AmigaModel::A4040RTG, "disabled"},
        {adm::AmigaModel::A500, "ar5"},
        {adm::AmigaModel::A500, "hrtmon"},
    };
    for (const auto& [model, cartridge] : machines) {
        SCOPED_TRACE(std::string(adm::GetAmigaModelInfo(model).id) + ", cartridge " + cartridge);
        auto emulator = std::make_unique<adm::AmigaEmulator>();
        emulator->SetMuted(true);
        emulator->SetSystemDirectory(fs::absolute("emulation").string());
        ASSERT_TRUE(emulator->SelectModelPreset(model));
        emulator->SetUserVariable("puae_cartridge", cartridge);
        ASSERT_TRUE(emulator->LoadCore(corePath));
        ASSERT_TRUE(emulator->StartEmpty()) << emulator->GetStartError();
        for (int i = 0; i < 50; ++i)
            emulator->StepOneFrame(false);
        for (int i = 0; i < 20; ++i) // the buffers a first save makes and keeps
            ASSERT_FALSE(emulator->SaveState().empty());
        const int64_t before = ProcessPrivateBytes();
        for (int i = 0; i < 200; ++i)
            ASSERT_FALSE(emulator->SaveState().empty());
        const int64_t grown = ProcessPrivateBytes() - before;
        std::printf("%s, cartridge %s: %lld KB over 200 states\n", adm::GetAmigaModelInfo(model).id,
                    cartridge, static_cast<long long>(grown / 1024));
        EXPECT_LT(grown, 2 * 1024 * 1024);
        emulator->UnloadCore();
    }
#endif
}

// ---- Phase 3 part C: WinUAE 6.1's own bugs, fixed in its code.

namespace {

// A boot block that waits for the blitter, then has it fill 4 rows of 16 words at $60100 with
// ones (D only, minterm $FF), and spins.
fs::path BlitFillDisk(const fs::path& dir)
{
    const uint8_t code[] = {
        0x33, 0xFC, 0x7F, 0xFF, 0x00, 0xDF, 0xF0, 0x9A,             // INTENA: all off
        0x33, 0xFC, 0x82, 0x40, 0x00, 0xDF, 0xF0, 0x96,             // DMACON: DMAEN | BLTEN
        0x4A, 0x39, 0x00, 0xDF, 0xF0, 0x02,                         // tst.b DMACONR
        0x08, 0x39, 0x00, 0x06, 0x00, 0xDF, 0xF0, 0x02,             // wait: btst #6,DMACONR
        0x66, 0xF6,                                                 // bne.s wait
        0x33, 0xFC, 0x01, 0xFF, 0x00, 0xDF, 0xF0, 0x40,             // BLTCON0: USED, D = 1
        0x33, 0xFC, 0x00, 0x00, 0x00, 0xDF, 0xF0, 0x42,             // BLTCON1
        0x33, 0xFC, 0x00, 0x00, 0x00, 0xDF, 0xF0, 0x66,             // BLTDMOD
        0x23, 0xFC, 0x00, 0x06, 0x01, 0x00, 0x00, 0xDF, 0xF0, 0x54, // BLTDPT = $60100
        0x33, 0xFC, 0x01, 0x10, 0x00, 0xDF, 0xF0, 0x58,             // BLTSIZE: 4 x 16 words
        0x60, 0xFE,                                                 // bra.s *
    };
    return BootBlockDisk(dir / "blitfill.adf", code, sizeof(code));
}

// A boot block that points the bus error vector at a handler, waits for $C0DE at $60210 (the
// host's go, once its watch is set: Kickstart writes there too while it boots), writes $1234 to
// $60300 and marks $60208 if the write came back. The handler keeps the 68000 group 0 frame's
// special status word at $60200 and the access address at $60204, and spins.
fs::path WatchedWriteDisk(const fs::path& dir)
{
    const uint8_t code[] = {
        0x33, 0xFC, 0x7F, 0xFF, 0x00, 0xDF, 0xF0, 0x9A, // INTENA: all off
        0x41, 0xFA, 0x00, 0x22,                         // lea handler(pc),a0
        0x21, 0xC8, 0x00, 0x08,                         // move.l a0,$8.w
        0x0C, 0x79, 0xC0, 0xDE, 0x00, 0x06, 0x02, 0x10, // wait: cmpi.w #$c0de,$60210
        0x66, 0xF6,                                     // bne.s wait
        0x33, 0xFC, 0x12, 0x34, 0x00, 0x06, 0x03, 0x00, // move.w #$1234,$60300
        0x33, 0xFC, 0x00, 0x01, 0x00, 0x06, 0x02, 0x08, // move.w #1,$60208
        0x60, 0xFE,                                     // bra.s *
        0x33, 0xD7, 0x00, 0x06, 0x02, 0x00,             // handler: move.w (sp),$60200
        0x23, 0xEF, 0x00, 0x02, 0x00, 0x06, 0x02, 0x04, // move.l 2(sp),$60204
        0x60, 0xFE,                                     // bra.s *
    };
    return BootBlockDisk(dir / "watchedwrite.adf", code, sizeof(code));
}

} // namespace

// C2, F46: WinUAE 6.1's cycle-exact blitter reported each D write to memwatch twice, from
// record_dma_blit() and again from blit_chipmem_agnus_wput(), so a logging watch on a blit's
// destination had two records a word. One blit of 64 words is 64 records, one an address.
TEST_F(NativeCore, ABlitterWriteIsOneWatchRecord)
{
    const fs::path disk = BlitFillDisk(saveDir);
    ASSERT_EQ(api->configure(core, A500Text(disk.string()).c_str()), PKC_OK) << api->last_error();
    RunFrames(2);
    PkcStopCond watch{};
    watch.size = sizeof(watch);
    watch.kind = PKC_COND_MEMORY;
    watch.flags = PKC_COND_LOG;
    watch.slot = PKC_SLOT_ANY;
    watch.cond_slot = PKC_SLOT_ANY;
    watch.addr = 0x60100;
    watch.end = 0x6017F;
    watch.access = PKC_ACCESS_WRITE | PKC_ACCESS_BLITTER;
    uint32_t id = 0;
    ASSERT_EQ(api->stop_add(core, &watch, &id), PKC_OK) << api->last_error();
    RunFrames(400);
    uint8_t filled[128]{};
    ASSERT_EQ(api->read_memory(core, PKC_SPACE_CPU, 0x60100, filled, sizeof(filled), PKC_MEM_PEEK),
              PKC_OK);
    for (size_t i = 0; i < sizeof(filled); ++i)
        ASSERT_EQ(filled[i], 0xFF) << "the blit never ran, byte " << i;
    std::vector<PkcMemwatchRecord> records(4096);
    uint64_t cursor = 0;
    PkcStreamInfo info{};
    info.size = sizeof(info);
    ASSERT_EQ(api->stream_read(core, PKC_STREAM_MEMWATCH, 0, &cursor, records.data(),
                               records.size(), &info),
              PKC_OK)
        << api->last_error();
    std::map<uint32_t, int> perAddress;
    for (uint32_t i = 0; i < info.count; ++i)
        if (records[i].addr >= 0x60100 && records[i].addr <= 0x6017F)
            ++perAddress[records[i].addr];
    int total = 0;
    for (const auto& [addr, n] : perAddress) {
        EXPECT_EQ(n, 1) << "records for $" << std::hex << addr;
        total += n;
    }
    EXPECT_EQ(perAddress.size(), 64u);
    EXPECT_EQ(total, 64);
}

// C3, F48: a watch of the console's with the BW modifier raises a bus error on a write. WinUAE
// 6.1's memwatch_func passed (rwi & 2) != 0 as hardware_exception2()'s `read`, so a write raised
// a read bus error. Where the flag shows: a 68000 without its prefetch emulation (the frame's
// R/W, bit 4 of the special status word, 1 for a read) and a 68010. A cycle-exact 68000 builds its
// frame from the access itself (the control), and WinUAE's 68020/030 frame without an MMU says
// read for every bus error (its own "partially implemented" frame B).
struct WatchedWrite
{
    uint16_t ssw = 0;
    uint32_t address = 0;
    bool cameBack = false;
};

WatchedWrite RunWatchedWrite(const PkcApi* api, PkcCore* core)
{
    const auto run = [&](uint64_t frames) {
        PkcRunRequest request{};
        request.size = sizeof(request);
        request.until = PKC_UNTIL_FRAMES;
        request.count = frames;
        PkcStop stop{};
        stop.size = sizeof(stop);
        EXPECT_EQ(api->run(core, &request, &stop), PKC_OK) << api->last_error();
    };
    run(400); // the boot block waits for the go
    const uint8_t zero[16]{};
    EXPECT_EQ(api->write_memory(core, PKC_SPACE_CPU, 0x60200, zero, sizeof(zero), 0), PKC_OK);
    char out[512]{};
    size_t needed = 0;
    EXPECT_EQ(api->debug_command(core, "w 0 60300 2 BW", out, sizeof(out), &needed), PKC_OK)
        << api->last_error();
    const uint8_t go[2] = {0xC0, 0xDE};
    EXPECT_EQ(api->write_memory(core, PKC_SPACE_CPU, 0x60210, go, sizeof(go), 0), PKC_OK);
    run(10);
    uint8_t got[10]{};
    EXPECT_EQ(api->read_memory(core, PKC_SPACE_CPU, 0x60200, got, sizeof(got), PKC_MEM_PEEK),
              PKC_OK);
    (void)api->debug_command(core, "w 0", out, sizeof(out), &needed);
    WatchedWrite w;
    w.ssw = uint16_t((got[0] << 8) | got[1]);
    w.address =
        (uint32_t(got[4]) << 24) | (uint32_t(got[5]) << 16) | (uint32_t(got[6]) << 8) | got[7];
    w.cameBack = got[8] != 0 || got[9] != 0;
    return w;
}

void ExpectAWriteFrame(const PkcApi* api, PkcCore* core, const std::string& text)
{
    ASSERT_EQ(api->configure(core, text.c_str()), PKC_OK) << api->last_error();
    const WatchedWrite w = RunWatchedWrite(api, core);
    EXPECT_FALSE(w.cameBack) << "the write came back without a bus error";
    EXPECT_EQ(w.address & 0xFFFFFF, 0x60300u);
    EXPECT_EQ(w.ssw & 0x10, 0) << "R/W says read; ssw $" << std::hex << w.ssw;
}

TEST_F(NativeCore, AWatchsBusErrorOnAWriteIsAWrite)
{
    ExpectAWriteFrame(api, core,
                      A500Text(WatchedWriteDisk(saveDir).string()) +
                          "cpu_compatible=false\ncpu_cycle_exact=false\n"
                          "cpu_memory_cycle_exact=false\nblitter_cycle_exact=false\n");
}

TEST_F(NativeCore, AWatchsBusErrorOnACycleExact68000IsTheAccess)
{
    ExpectAWriteFrame(api, core, A500Text(WatchedWriteDisk(saveDir).string()));
}

// C4 (PuAE's 1650): the drive reads the FDI track encodings FdiConverter::BuildFromAdf writes, on
// the fork as tests/FdiBootTest.cpp has them on PuAE: the validation disk boots and its program's
// code turns up in RAM. WinUAE 6.1's fdi2raw handed the drive every raw-MFM track empty
// (decode_raw_track copied the bit count as cells and never set fdi->out), and the
// sectors-described tracks after them took the process down (add_mfm_sync_bit stepped past
// bit_add's bound). Flux tracks booted only from phase 5's B4 (core-api.md F60): their test is
// apart.
namespace {

// Boots the validation disk from `image` (`ext`) on the core at `corePath`, through the host:
// the frame its program's code turned up in RAM at, or 0.
int FdiBootFrame(const std::string& corePath, const std::vector<uint8_t>& image,
                 const std::string& ext, int frames)
{
    constexpr char kMarker[] = "1234(<ABCD*<QRST"; // the validation program's code
    auto emu = std::make_unique<adm::AmigaEmulator>();
    emu->SetMuted(true);
    emu->SetSystemDirectory(fs::absolute("emulation").string());
    EXPECT_TRUE(emu->SelectModelPreset(adm::AmigaModel::A500));
    if (!emu->LoadCore(corePath) || !emu->LoadADF(image, ext))
        return 0;
    int found = 0;
    for (int f = 1; f <= frames && !found; ++f) {
        emu->StepOneFrame(false);
        if (f % 50 != 0)
            continue;
        for (const auto& r : emu->GetMemoryRegions()) {
            if (!r.hostPtr || r.size < sizeof(kMarker) - 1)
                continue;
            const uint8_t* begin = r.hostPtr;
            const uint8_t* end = begin + r.size;
            const auto* m = reinterpret_cast<const uint8_t*>(kMarker);
            if (std::search(begin, end, m, m + sizeof(kMarker) - 1) != end) {
                found = f;
                break;
            }
        }
    }
    emu->UnloadCore();
    return found;
}

std::vector<uint8_t> ValidationAdf()
{
    for (auto dir = fs::current_path(); !dir.empty(); dir = dir.parent_path()) {
        const fs::path p = dir / "tests/amiga_validation/fixtures/peekaboo_validation.adf";
        if (fs::exists(p)) {
            std::ifstream in(p, std::ios::binary);
            return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
        }
        if (dir == dir.parent_path())
            break;
    }
    return {};
}

} // namespace

TEST(NativeCoreHost, EveryFdiEncodingBootsOnTheFork)
{
    const std::string corePath = WinuaeCorePath();
    if (corePath.empty())
        GTEST_SKIP() << "PEEKABOO_TEST_WINUAE_CORE is not set";
    const std::vector<uint8_t> adf = ValidationAdf();
    if (adf.empty())
        GTEST_SKIP() << "no peekaboo_validation.adf above " << fs::current_path();
    ASSERT_EQ(adf.size(), 901120u);
    using adm::core::FdiConverter;
    EXPECT_NE(FdiBootFrame(corePath, adf, "adf", 1500), 0) << "the control: the ADF itself";
    for (const auto& [encoding, name] :
         {std::pair{FdiConverter::Encoding::SectorData, "sector data"},
          std::pair{FdiConverter::Encoding::RawMfm, "raw MFM"},
          std::pair{FdiConverter::Encoding::SectorsDescribed, "sectors described"}})
        EXPECT_NE(FdiBootFrame(corePath, FdiConverter::BuildFromAdf(adf, encoding), "fdi", 1500), 0)
            << name << " tracks";
}

// F60: flux tracks didn't boot on the fork (3000 frames). An uncompressed pulse stream was
// cached as a pointer into fdi2raw's source buffer, which the next track read from the file
// overwrites: track 0 read again after track 80 decoded track 80's pulses, 106488 cells with a
// bad sector at the seam, and the boot retried forever. Fixed in phase 5's B4.
TEST(NativeCoreHost, FluxFdiTracksBootOnTheFork)
{
    const std::string corePath = WinuaeCorePath();
    if (corePath.empty())
        GTEST_SKIP() << "PEEKABOO_TEST_WINUAE_CORE is not set";
    const std::vector<uint8_t> adf = ValidationAdf();
    ASSERT_EQ(adf.size(), 901120u);
    EXPECT_NE(FdiBootFrame(corePath,
                           adm::core::FdiConverter::BuildFromAdf(
                               adf, adm::core::FdiConverter::Encoding::Flux),
                           "fdi", 3000),
              0);
}

// F51 (core-api.md): on the fork's A1200 (68020 cycle-exact, m68k_run_2ce) a frame-start
// capture, loaded, is the machine the live run went on to be. The capture is taken mid-
// instruction at line 0 and WinUAE's CPU tracer replays that instruction. Two save points, each
// replayed four times; before phase 5's B1 two of four came out as the live run at frame 120
// and none at frame 150. Fixed by: do_cycles_ce020()'s leftover in the state (the alternating
// replays), a restore that keeps the prefetch pipeline the state carried (its refill ran two
// colour clocks on the restored chipset, through the tracer's playback), and F24's correction
// on the 68020 with the CPU held past the playback.
TEST_F(NativeCore, AnA1200FrameStartStateLoadsToTheLiveMachine)
{
    if (!fs::is_regular_file(romDir / "kick40068.A1200"))
        GTEST_SKIP() << "no kick40068.A1200 in emulation/";
    pkc::NativeMachine machine;
    machine.modelId = "A1200";
    machine.kickstartPath = (romDir / "kick40068.A1200").string();
    machine.chipMemory = "2";
    machine.slowMemory = "0";
    machine.fastMemory = "0";
    ASSERT_EQ(api->configure(core, pkc::NativeMachineLines(machine).c_str()), PKC_OK)
        << api->last_error();
    ASSERT_EQ(api->knob_set(core, PKC_KNOB_STATE_CAPTURE, 0, 1), PKC_OK) << api->last_error();
    struct Machine
    {
        PkcCpuState cpu{};
        std::vector<uint8_t> chip;
        bool operator==(const Machine& o) const
        {
            return chip == o.chip && cpu.pc == o.cpu.pc &&
                   std::memcmp(cpu.d, o.cpu.d, sizeof(cpu.d)) == 0 &&
                   std::memcmp(cpu.a, o.cpu.a, sizeof(cpu.a)) == 0;
        }
    };
    auto take = [&](uint64_t frames) {
        Machine m;
        RunFrames(frames);
        size_t n = 0;
        EXPECT_EQ(api->get_snapshot(core, PKC_SNAP_CPU, 0, &m.cpu, sizeof(m.cpu), &n), PKC_OK);
        m.chip.resize(2 * 1024 * 1024);
        EXPECT_EQ(
            api->read_memory(core, PKC_SPACE_CPU, 0, m.chip.data(), m.chip.size(), PKC_MEM_PEEK),
            PKC_OK);
        return m;
    };
    uint64_t frame = 0;
    for (const auto& [at, on] : {std::pair<uint64_t, uint64_t>{120, 1}, {150, 3}}) {
        RunFrames(at - frame);
        size_t needed = 0;
        ASSERT_EQ(api->get_snapshot(core, PKC_SNAP_FRAME_START_STATE, 0, nullptr, 0, &needed),
                  PKC_E_BUFFER);
        std::vector<uint8_t> saved(needed);
        ASSERT_EQ(api->get_snapshot(core, PKC_SNAP_FRAME_START_STATE, 0, saved.data(), saved.size(),
                                    &needed),
                  PKC_OK)
            << api->last_error();
        const Machine live = take(on);
        int same = 0;
        for (int i = 0; i < 4; ++i) {
            ASSERT_EQ(api->state_load(core, saved.data(), saved.size()), PKC_OK)
                << api->last_error();
            same += take(on) == live ? 1 : 0;
        }
        EXPECT_EQ(same, 4) << "frame " << at << ", " << on << " on: " << same
                           << " of 4 replays are the live run";
        frame = at + on;
    }
}

INSTANTIATE_TEST_SUITE_P(
    NativeCoreOn, NativeCoreMachine,
    ::testing::Values(ProbeMachine{"A500", "A500", "kick34005.A500", ""},
                      ProbeMachine{"A4030", "A4030", "kick40068.A4000", ""},
                      ProbeMachine{"A4040", "A4040", "kick40068.A4000", ""},
                      ProbeMachine{"A4030Mmu", "A4030", "kick40068.A4000", "full"},
                      ProbeMachine{"A4040Mmu", "A4040", "kick40068.A4000", "full"}),
    [](const ::testing::TestParamInfo<ProbeMachine>& info) { return info.param.name; });

// F79: MIDI in, from a keyboard that is this test's (FakeMidiInput.h). The boot block takes the
// bytes as Amiga software does, in an exec interrupt handler for RBF: SERDATR, then the request
// cleared. It logs each with the beam's line, and then works for as long as $308 says: a handler
// with something to do. Each byte must get there, whatever the handler does within a byte's time.
class NativeCoreMidiIn : public NativeCore
{
protected:
    void Run(const char* cpu, bool paced)
    {
        // clang-format off
        static const uint8_t code[] = {
            0x43, 0xFA, 0x00, 0x66, // lea serv(pc),a1
            0x41, 0xFA, 0x00, 0x3A, // lea handler(pc),a0
            0x23, 0x48, 0x00, 0x12, // move.l a0,18(a1): is_Code
            0x41, 0xFA, 0x00, 0x70, // lea buf(pc),a0
            0x23, 0x48, 0x00, 0x0E, // move.l a0,14(a1): is_Data
            0x21, 0xC8, 0x03, 0x04, // move.l a0,$304.w
            0x70, 0x0B, // moveq #11,d0: INTB_RBF
            0x4E, 0xAE, 0xFF, 0x5E, // jsr -162(a6): SetIntVector
            0x33, 0xFC, 0x00, 0x71, 0x00, 0xDF, 0xF0, 0x32, // move.w #113,SERPER: 31250 baud
            0x33, 0xFC, 0x08, 0x00, 0x00, 0xDF, 0xF0, 0x9C, // move.w #$0800,INTREQ
            0x33, 0xFC, 0x88, 0x00, 0x00, 0xDF, 0xF0, 0x9A, // move.w #$8800,INTENA
            0x21, 0xFC, 0x50, 0x4B, 0x4D, 0x31, 0x03, 0x00, // move.l #'PKM1',$300.w
            0x60, 0xFE, // bra.s *
            0x30, 0x28, 0x00, 0x18, // handler: move.w SERDATR(a0),d0
            0x31, 0x7C, 0x08, 0x00, 0x00, 0x9C, // move.w #$0800,INTREQ(a0)
            0x48, 0x40, // swap d0
            0x30, 0x28, 0x00, 0x06, // move.w VHPOSR(a0),d0
            0x32, 0x11, // move.w (a1),d1
            0xB2, 0x7C, 0x00, 0x40, // cmp.w #64,d1
            0x64, 0x06, // bhs.s full
            0x58, 0x51, // addq.w #4,(a1)
            0x23, 0x80, 0x10, 0x02, // move.l d0,2(a1,d1.w)
            0x32, 0x38, 0x03, 0x08, // full: move.w $308.w,d1
            0x51, 0xC9, 0xFF, 0xFE, // dbra d1,*
            0x4E, 0x75, // rts
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, // serv: an Interrupt
            0x02, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, // buf: the disk's zeros after it
        };
        // clang-format on
        if (!adm::test::InstallFakeMidiInput(library))
            GTEST_SKIP() << "this core has no MIDI input";
        pkc::NativeMachine machine;
        machine.modelId = "A500";
        machine.kickstartPath = (romDir / "kick34005.A500").string();
        machine.chipMemory = "1";
        machine.slowMemory = "2";
        machine.fastMemory = "0";
        machine.cpuCompatibility = cpu;
        machine.df0 = BootBlockDisk(saveDir / "midi.adf", code, sizeof(code)).generic_string();
        ASSERT_EQ(api->configure(core, pkc::NativeMachineLines(machine).c_str()), PKC_OK)
            << api->last_error();
        ASSERT_EQ(api->apply_config(core, "peekaboo.midi.in=0\n", nullptr), PKC_OK)
            << api->last_error();
        const auto peek = [&](uint32_t addr, size_t n) {
            std::vector<uint8_t> bytes(n);
            EXPECT_EQ(api->read_memory(core, PKC_SPACE_CPU, addr, bytes.data(), n, PKC_MEM_PEEK),
                      PKC_OK);
            return bytes;
        };
        const auto poke = [&](uint32_t addr, uint16_t value) {
            const uint8_t bytes[] = {uint8_t(value >> 8), uint8_t(value)};
            ASSERT_EQ(api->write_memory(core, PKC_SPACE_CPU, addr, bytes, 2, 0), PKC_OK)
                << api->last_error();
        };
        const std::vector<uint8_t> mark = {'P', 'K', 'M', '1'};
        RunFrames(1); // there is no memory to read before the first
        for (int frame = 0; frame < 1000 && peek(0x300, 4) != mark; ++frame)
            RunFrames(1);
        ASSERT_EQ(peek(0x300, 4), mark) << "the probe never ran";
        RunFrames(2);
        ASSERT_TRUE(adm::test::FakeMidiInputStarted());
        const auto at = peek(0x304, 4);
        const uint32_t log =
            uint32_t(at[0]) << 24 | uint32_t(at[1]) << 16 | uint32_t(at[2]) << 8 | at[3];

        const std::vector<std::vector<uint32_t>> sends = {
            {0x645190},                     // a note
            {0x403CB0},                     // a controller
            {0x643C90, 0x644090, 0x644390}, // a chord
        };
        for (const int work : {0, 20, 150}) { // times ten CPU cycles; a byte is 2280 of them
            poke(0x308, uint16_t(work));
            for (const int line : {40, 130, 200}) {
                for (const auto& messages : sends) {
                    SCOPED_TRACE("work " + std::to_string(work) + ", line " + std::to_string(line) +
                                 ", " + std::to_string(messages.size()) + " message(s)");
                    poke(log, 0);
                    PkcStopCond beam{};
                    beam.size = sizeof(beam);
                    beam.kind = PKC_COND_BEAM;
                    beam.flags = PKC_COND_ONE_SHOT;
                    beam.slot = beam.cond_slot = PKC_SLOT_ANY;
                    beam.vpos = line;
                    beam.hpos = 20;
                    uint32_t id = 0;
                    ASSERT_EQ(api->stop_add(core, &beam, &id), PKC_OK) << api->last_error();
                    ASSERT_NE(RunFrames(3).cond_kind, 0u);
                    std::vector<int> sent;
                    for (const uint32_t message : messages) {
                        adm::test::SendFakeMidi(message);
                        for (int byte = 0; byte < 3; ++byte)
                            sent.push_back(int(message >> (8 * byte) & 0xFF));
                    }
                    RunFrames(2);
                    const auto words = peek(log, 2 + 64);
                    const int count = (words[0] << 8 | words[1]) / 4;
                    std::vector<int> got, lines;
                    for (int i = 0; i < count; ++i) {
                        EXPECT_EQ(words[2 + i * 4] & 0x80, 0) << "an overrun at byte " << i;
                        got.push_back(words[3 + i * 4]);
                        lines.push_back(words[4 + i * 4]);
                    }
                    EXPECT_EQ(got, sent);
                    // 1140 colour clocks a byte: five lines, and the handler's latency.
                    for (size_t i = 1; paced && work == 0 && i < lines.size(); ++i) {
                        EXPECT_GE(lines[i] - lines[i - 1], 4) << "before byte " << i;
                        EXPECT_LE(lines[i] - lines[i - 1], 7) << "before byte " << i;
                    }
                }
            }
        }
    }
};

TEST_F(NativeCoreMidiIn, EveryByteReachesACycleExactMachine) { Run("exact", true); }

TEST_F(NativeCoreMidiIn, EveryByteReachesAMachineThatIsNot) { Run("memory", false); }
