#include "core/AmigaEmulator.h"
#include "core/EmulatorOptions.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <memory>
#include <string>

// The built-in Action Replay 5 (assets/cartridges/action-replay-5.rom): Peekaboo's own
// puae_cartridge value "ar5". The core knows nothing of it - it plugs an Action Replay in from a
// ROM image file - so the host hands it "file" and the shipped image, and names the Action
// Replay 3 board the core then reports.
namespace {

#if defined(_WIN32)
constexpr const char* kCoreName = "puae_libretro.dll";
#elif defined(__APPLE__)
constexpr const char* kCoreName = "puae_libretro.dylib";
#else
constexpr const char* kCoreName = "puae_libretro.so";
#endif

// An Action Replay 2/3 board: its ROM at $400000 (256 KB for an AR3), its RAM after it at
// $440000 (64 KB). ar.c action_replay_load().
constexpr uint32_t kArBoardStart = 0x400000;
constexpr uint32_t kArBoardEnd = 0x450000;

std::unique_ptr<adm::AmigaEmulator> BootA500WithCartridge(const std::string& cartridge)
{
    const auto systemDirectory = std::filesystem::absolute("emulation");
    const auto corePath = systemDirectory / kCoreName;
    if (!std::filesystem::is_regular_file(corePath))
        return nullptr;
    auto emulator = std::make_unique<adm::AmigaEmulator>();
    emulator->SetMuted(true); // StartEmpty() opens a real playback device
    emulator->SetSystemDirectory(systemDirectory.string());
    if (!emulator->SelectModelPreset(adm::AmigaModel::A500))
        return nullptr;
    emulator->SetUserVariable("puae_cartridge", cartridge);
    if (!emulator->LoadCore(corePath.string()) || !emulator->StartEmpty())
        return nullptr;
    return emulator;
}

void RunFrames(adm::AmigaEmulator& emu, int frames)
{
    for (int i = 0; i < frames; ++i)
        emu.StepOneFrame(false);
}

} // namespace

TEST(FreezerCartridge, TheBuiltInActionReplay5IsAChoiceInPreferences)
{
    EXPECT_TRUE(adm::core::IsEmulatorOptionValue("puae_cartridge", "ar5"));
}

TEST(FreezerCartridge, TheShippedRomIsFound)
{
    const std::string rom = adm::AmigaEmulator::BuiltinCartridgeRomPath();
    ASSERT_FALSE(rom.empty())
        << "assets/cartridges/action-replay-5.rom is neither next to the tests nor in the "
           "source tree";
    EXPECT_TRUE(std::filesystem::path(rom).is_absolute()) << rom;
    // The core takes a 256 KB image as an Action Replay 3; any other size is not an AR3 board.
    EXPECT_EQ(std::filesystem::file_size(rom), 262144u) << rom;
}

TEST(FreezerCartridge, TheCoreIsHandedTheShippedRomAsAFile)
{
    auto emulator = std::make_unique<adm::AmigaEmulator>();
    emulator->SetUserVariable("puae_cartridge", "ar5");
    // A ROM chosen earlier for "ROM image file" stays in the settings; "ar5" does not use it.
    emulator->SetUserVariable("puae_cartridge_file", "C:/roms/some-other-cartridge.rom");

    EXPECT_EQ(emulator->AnswerCoreVariable("puae_cartridge"), "file");
    EXPECT_EQ(emulator->AnswerCoreVariable("puae_cartridge_file"),
              adm::AmigaEmulator::BuiltinCartridgeRomPath());
    // The setting reads back as chosen: set_core_option and the dialog report "ar5".
    EXPECT_EQ(emulator->ResolveCoreVariable("puae_cartridge"), "ar5");
}

TEST(FreezerCartridge, OtherChoicesReachTheCoreUnchanged)
{
    auto emulator = std::make_unique<adm::AmigaEmulator>();
    emulator->SetUserVariable("puae_cartridge", "file");
    emulator->SetUserVariable("puae_cartridge_file", "C:/roms/ar3.rom");
    EXPECT_EQ(emulator->AnswerCoreVariable("puae_cartridge"), "file");
    EXPECT_EQ(emulator->AnswerCoreVariable("puae_cartridge_file"), "C:/roms/ar3.rom");

    emulator->SetUserVariable("puae_cartridge", "hrtmon");
    EXPECT_EQ(emulator->AnswerCoreVariable("puae_cartridge"), "hrtmon");
    EXPECT_EQ(emulator->AnswerCoreVariable("puae_cartridge_file"), "C:/roms/ar3.rom");
}

// The whole way: the board is mapped from the shipped ROM, is named for what it is, and its
// button hands the machine to it.
TEST(FreezerCartridge, AnA500StartedWithActionReplay5FreezesIntoIt)
{
    auto emulator = BootA500WithCartridge("ar5");
    if (!emulator)
        GTEST_SKIP() << "Bundled PuAE core is not present in emulation/";
    if (!emulator->HasCartridgeButton())
        GTEST_SKIP() << "core is older than 1.124.0";

    ASSERT_EQ(emulator->GetCartridgeKind(), 3) << "no Action Replay 3 board was mapped";
    EXPECT_EQ(emulator->GetCartridgeName(), "Action Replay 5");

    RunFrames(*emulator, 50);
    adm::AmigaEmulator::CpuState before{};
    ASSERT_TRUE(emulator->GetCpuState(before));
    EXPECT_FALSE(before.pc >= kArBoardStart && before.pc < kArBoardEnd)
        << "the cartridge already has the machine before its button is pressed";

    std::string why;
    ASSERT_TRUE(emulator->FreezeCartridge(&why)) << why;
    RunFrames(*emulator, 10);
    adm::AmigaEmulator::CpuState after{};
    ASSERT_TRUE(emulator->GetCpuState(after));
    EXPECT_GE(after.pc, kArBoardStart) << std::hex << "PC $" << after.pc;
    EXPECT_LT(after.pc, kArBoardEnd) << std::hex << "PC $" << after.pc;
}

// A machine started with another cartridge keeps that board's name, whatever Preferences says
// now: the board is mapped at power-on.
TEST(FreezerCartridge, TheNameIsTheBoardThatWasPluggedInAtPowerOn)
{
    auto emulator = BootA500WithCartridge("hrtmon");
    if (!emulator)
        GTEST_SKIP() << "Bundled PuAE core is not present in emulation/";
    if (!emulator->HasCartridgeButton())
        GTEST_SKIP() << "core is older than 1.124.0";

    ASSERT_EQ(emulator->GetCartridgeKind(), 4);
    emulator->SetUserVariable("puae_cartridge", "ar5");
    RunFrames(*emulator, 5); // the core rereads its variables
    EXPECT_EQ(emulator->GetCartridgeName(), "HRTMon");
}
