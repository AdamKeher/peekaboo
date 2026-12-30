#include "core/Cd32Fmv.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "core/AmigaEmulator.h"
#include "core/EmulatorMemoryAccess.h"
#include "core/ExecIntrospect.h"
#include "core/HostMountService.h"
#include "core/KickstartRoms.h"
#include "core/SystemFiles.h"

// The CD32 FMV module (core/Cd32Fmv.h): which machines take it, finding its ROM by content, the
// rows the generated .uae gets, and - where the ROM is on this machine - a CD32 that boots with
// the board in it. The ROM does not ship with Peekaboo; the boot tests look for it in
// PEEKABOO_TEST_CD32_FMV_ROM (a file, or a folder holding one) and then in emulation/, and skip
// without it.
namespace {

namespace fs = std::filesystem;
using adm::core::Cd32FmvConfigRows;
using adm::core::FindCd32FmvRom;
using adm::core::FindCd32FmvRomBank;
using adm::core::RomIdentity;
using adm::core::TakesCd32Fmv;

#if defined(_WIN32)
constexpr const char* kCoreName = "peekaboo_core.dll";
#elif defined(__APPLE__)
constexpr const char* kCoreName = "peekaboo_core.dylib";
#else
constexpr const char* kCoreName = "peekaboo_core.so";
#endif

constexpr uint32_t kRomTypeKick = 0x00000100;

class TempDir
{
public:
    TempDir()
    {
        static int n = 0;
        m_path =
            fs::temp_directory_path() /
            ("adm-cd32fmv-" + std::to_string(::testing::UnitTest::GetInstance()->random_seed()) +
             "-" + std::to_string(++n));
        fs::remove_all(m_path);
        fs::create_directories(m_path);
    }
    ~TempDir()
    {
        std::error_code ec;
        fs::remove_all(m_path, ec);
    }
    const fs::path& Path() const { return m_path; }

private:
    fs::path m_path;
};

void WriteFile(const fs::path& path, size_t size, uint8_t fill)
{
    fs::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary);
    const std::vector<char> bytes(size, static_cast<char>(fill));
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

// A fake ROM database keyed on the first byte of the file: 0xF0 is the FMV ROM, 0x13 a Kickstart,
// anything else unknown. Records every file it was asked about.
struct FakeDatabase
{
    std::vector<fs::path> asked;

    adm::core::RomIdentifier Identifier()
    {
        return [this](const fs::path& file, const fs::path&) -> std::optional<RomIdentity> {
            asked.push_back(file);
            std::ifstream in(file, std::ios::binary);
            char first = 0;
            if (!in.read(&first, 1))
                return std::nullopt;
            RomIdentity rom;
            rom.path = file;
            rom.size = static_cast<uint32_t>(fs::file_size(file));
            if (static_cast<uint8_t>(first) == 0xF0) {
                rom.identified = true;
                rom.name = "CD32 Full Motion Video Cartridge ROM";
                rom.crc32 = 0xC35C37BF;
                rom.type = adm::core::kRomTypeCd32Cart;
                rom.version = 3;
                rom.revision = 1;
                rom.romVersion = 40;
                rom.romRevision = 30;
            } else if (static_cast<uint8_t>(first) == 0x13) {
                rom.identified = true;
                rom.name = "KS ROM v1.3 (A500,A1000,A2000)";
                rom.crc32 = 0xC4F0F55F;
                rom.type = kRomTypeKick;
            }
            return rom;
        };
    }
};

// The FMV ROM for the boot tests: PEEKABOO_TEST_CD32_FMV_ROM (a file or a folder), else whatever
// in emulation/ identifies as one. Empty when there is none.
fs::path FmvRomForBootTests(const adm::AmigaEmulator& emulator)
{
    const auto identify = [&emulator](const fs::path& file, const fs::path& keyDir) {
        return adm::core::KickstartRoms::Identify(emulator, file, keyDir);
    };
    if (const char* env = std::getenv("PEEKABOO_TEST_CD32_FMV_ROM"); env && *env) {
        const fs::path given = fs::u8path(env);
        std::error_code ec;
        const bool folder = fs::is_directory(given, ec);
        const auto lookup =
            FindCd32FmvRom(folder ? fs::path() : given, folder ? given : fs::path(), identify);
        if (lookup.rom)
            return lookup.rom->path;
    }
    const auto lookup = FindCd32FmvRom({}, fs::absolute("emulation"), identify);
    return lookup.rom ? lookup.rom->path : fs::path();
}

} // namespace

TEST(Cd32Fmv, OnlyTheCd32sTakeTheModule)
{
    EXPECT_TRUE(TakesCd32Fmv("CD32"));
    EXPECT_TRUE(TakesCd32Fmv("CD32FR"));
    EXPECT_FALSE(TakesCd32Fmv("CDTV")) << "the CDTV's FMV is a different card";
    EXPECT_FALSE(TakesCd32Fmv("A1200"));
    EXPECT_FALSE(TakesCd32Fmv(""));
}

TEST(Cd32Fmv, TheRowsPutTheRomInTheCartridgeSlotAndTheBoard)
{
    EXPECT_EQ(Cd32FmvConfigRows("C:/roms/fmv.rom"), "cart_file=C:/roms/fmv.rom\n"
                                                    "cd32fmv=true\n"
                                                    "cd32fmv_rom_file=C:/roms/fmv.rom\n");
}

TEST(Cd32Fmv, TheGeneratedConfigCarriesTheModuleOnACd32Only)
{
    TempDir temp;
    const fs::path rom = temp.Path() / "FMV ROM" / "amiga-crt-310-cd32-fmv.rom";
    const auto u8 = rom.generic_u8string(); // the config's paths use forward slashes
    const std::string romUtf8(reinterpret_cast<const char*>(u8.data()), u8.size());

    adm::core::EmulatorLaunchProfile profile;
    profile.modelId = "CD32";
    profile.cd32FmvRom = rom;
    std::string error;
    auto config = adm::core::UaeConfigBuilder::Build(profile, error);
    ASSERT_TRUE(config.has_value()) << error;
    EXPECT_NE(config->find(Cd32FmvConfigRows(romUtf8)), std::string::npos) << *config;

    profile.modelId = "CD32FR";
    config = adm::core::UaeConfigBuilder::Build(profile, error);
    ASSERT_TRUE(config.has_value()) << error;
    EXPECT_NE(config->find("cd32fmv=true\n"), std::string::npos) << *config;

    // Every other machine ignores the setting rather than getting a board it cannot use.
    profile.modelId = "A1200";
    config = adm::core::UaeConfigBuilder::Build(profile, error);
    ASSERT_TRUE(config.has_value()) << error;
    EXPECT_EQ(config->find("cd32fmv"), std::string::npos) << *config;
    EXPECT_EQ(config->find("cart_file"), std::string::npos) << *config;

    // No ROM, no module.
    profile.modelId = "CD32";
    profile.cd32FmvRom.clear();
    config = adm::core::UaeConfigBuilder::Build(profile, error);
    ASSERT_TRUE(config.has_value()) << error;
    EXPECT_EQ(config->find("cd32fmv"), std::string::npos) << *config;
}

TEST(Cd32Fmv, APathTheConfigCannotCarryIsRefused)
{
    adm::core::EmulatorLaunchProfile profile;
    profile.modelId = "CD32";
    profile.cd32FmvRom = fs::u8path("C:/roms/\"fmv\".rom");
    std::string error;
    EXPECT_FALSE(adm::core::UaeConfigBuilder::Build(profile, error).has_value());
    EXPECT_NE(error.find("FMV"), std::string::npos) << error;
}

TEST(Cd32Fmv, AConfiguredRomIsUsedWhenItIsTheFmvRom)
{
    TempDir temp;
    const auto rom = temp.Path() / "elsewhere" / "anything.bin";
    WriteFile(rom, 262144, 0xF0);
    FakeDatabase db;
    const auto lookup = FindCd32FmvRom(rom, temp.Path() / "roms", db.Identifier());
    ASSERT_TRUE(lookup.rom.has_value()) << lookup.problem;
    EXPECT_EQ(lookup.rom->path, rom);
    EXPECT_TRUE(lookup.rom->IsCd32Fmv());
}

TEST(Cd32Fmv, AConfiguredRomThatIsSomethingElseIsReportedNotUsed)
{
    TempDir temp;
    const auto kickstart = temp.Path() / "amiga-crt-310-cd32-fmv.rom"; // the name lies
    WriteFile(kickstart, 262144, 0x13);
    // Even with the real FMV ROM in the folder: a file the user picked is not second-guessed.
    WriteFile(temp.Path() / "real.rom", 262144, 0xF0);
    FakeDatabase db;
    auto lookup = FindCd32FmvRom(kickstart, temp.Path(), db.Identifier());
    EXPECT_FALSE(lookup.rom.has_value());
    EXPECT_NE(lookup.problem.find("KS ROM v1.3"), std::string::npos) << lookup.problem;
    EXPECT_NE(lookup.problem.find("not the CD32 FMV ROM"), std::string::npos) << lookup.problem;

    const auto unknown = temp.Path() / "unknown.rom";
    WriteFile(unknown, 262144, 0x00);
    lookup = FindCd32FmvRom(unknown, temp.Path(), db.Identifier());
    EXPECT_FALSE(lookup.rom.has_value());
    EXPECT_NE(lookup.problem.find("not the CD32 FMV ROM"), std::string::npos) << lookup.problem;

    lookup = FindCd32FmvRom(temp.Path() / "missing.rom", temp.Path(), db.Identifier());
    EXPECT_FALSE(lookup.rom.has_value());
    EXPECT_NE(lookup.problem.find("is not there"), std::string::npos) << lookup.problem;
}

TEST(Cd32Fmv, TheRomFolderIsSearchedByContentNotByName)
{
    TempDir temp;
    const auto& dir = temp.Path();
    WriteFile(dir / "kick34005.A500", 262144, 0x13);
    WriteFile(dir / "kick40068.A1200", 524288, 0xF0); // the wrong size is never read
    WriteFile(dir / "zz-unknown.rom", 262144, 0x00);
    WriteFile(dir / "m-fmv-dump.bin", 262144, 0xF0);
    WriteFile(dir / "x-fmv-encrypted.rom", 262144 + 11, 0xF0); // Amiga Forever's form
    WriteFile(dir / "sub" / "a-fmv.rom", 262144, 0xF0);        // not recursive
    FakeDatabase db;
    const auto lookup = FindCd32FmvRom({}, dir, db.Identifier());
    ASSERT_TRUE(lookup.rom.has_value()) << lookup.problem;
    EXPECT_EQ(lookup.rom->path.filename(), "m-fmv-dump.bin") << "the first by name";
    for (const auto& file : db.asked)
        EXPECT_NE(file.filename(), "kick40068.A1200") << "a 512 KB file cannot be the FMV ROM";
}

TEST(Cd32Fmv, TheEncryptedFormIsAskedAbout)
{
    TempDir temp;
    WriteFile(temp.Path() / "amiga-crt-310-cd32-fmv.rom", 262144 + 11, 0xF0);
    FakeDatabase db;
    const auto lookup = FindCd32FmvRom({}, temp.Path(), db.Identifier());
    ASSERT_TRUE(lookup.rom.has_value()) << lookup.problem;
}

TEST(Cd32Fmv, NoRomIsSaidSo)
{
    TempDir temp;
    WriteFile(temp.Path() / "kick34005.A500", 262144, 0x13);
    FakeDatabase db;
    auto lookup = FindCd32FmvRom({}, temp.Path(), db.Identifier());
    EXPECT_FALSE(lookup.rom.has_value());
    EXPECT_NE(lookup.problem.find("no CD32 FMV ROM in"), std::string::npos) << lookup.problem;

    lookup = FindCd32FmvRom({}, temp.Path() / "nowhere", db.Identifier());
    EXPECT_FALSE(lookup.rom.has_value());
    EXPECT_FALSE(lookup.problem.empty());

    lookup = FindCd32FmvRom({}, temp.Path(), {});
    EXPECT_FALSE(lookup.rom.has_value());
    EXPECT_NE(lookup.problem.find("core"), std::string::npos) << lookup.problem;
}

TEST(Cd32Fmv, TheRomBankIsReadFromTheMemoryMap)
{
    // debug.c memory_map_dump_3's shape.
    const std::string map = "00000000    2048K/1 =    2048K Chip memory\n"
                            "00200000     256K/1 =     256K CD32 FMV ROM\n"
                            "00280000     256K/1 =     256K CD32 FMV RAM\n"
                            "00B80000      64K/1 =      64K CD32 Akiko\n";
    const auto bank = FindCd32FmvRomBank(map);
    ASSERT_TRUE(bank.has_value());
    EXPECT_EQ(*bank, 0x200000u);
    EXPECT_FALSE(FindCd32FmvRomBank("00000000    2048K/1 =    2048K Chip memory\n").has_value());
    EXPECT_FALSE(FindCd32FmvRomBank("").has_value());
}

TEST(Cd32Fmv, TheRomNamesItselfAsTheModule)
{
    RomIdentity rom;
    rom.identified = true;
    rom.name = "CD32 Full Motion Video Cartridge ROM";
    rom.type = adm::core::kRomTypeCd32Cart;
    rom.version = 3;
    rom.revision = 1;
    rom.romVersion = 40;
    rom.romRevision = 30;
    EXPECT_TRUE(rom.IsCd32Fmv());
    EXPECT_FALSE(rom.IsKickstart());
    EXPECT_FALSE(rom.IsExtended());
    EXPECT_EQ(rom.VersionLabel(), "CD32 FMV module (rev 40.30)") << "not \"Kickstart 3.1\"";
    // What the System Files finder copies it in as.
    EXPECT_EQ(adm::core::CanonicalRomName(rom), "amiga-crt-310-cd32-fmv.rom");
}

TEST(Cd32Fmv, FindSystemFilesKeepsTheFmvRom)
{
    TempDir temp;
    WriteFile(temp.Path() / "Amiga Files" / "Shared" / "rom" / "amiga-crt-310-cd32-fmv.rom", 262144,
              0xF0);
    WriteFile(temp.Path() / "Amiga Files" / "Shared" / "rom" / "amiga-os-130.rom", 262144, 0x13);
    FakeDatabase db;
    const auto scan = adm::core::ScanForSystemFiles(temp.Path(), db.Identifier());
    ASSERT_EQ(scan.roms.size(), 2u);
    EXPECT_EQ(std::count_if(scan.roms.begin(), scan.roms.end(),
                            [](const RomIdentity& rom) { return rom.IsCd32Fmv(); }),
              1);
}

// ---------------------------------------------------------------------------
// Against the real core and the real ROM, where it is on this machine
// ---------------------------------------------------------------------------

namespace {

struct Cd32Boot
{
    std::unique_ptr<adm::AmigaEmulator> emulator;
    std::string skip; // why the test cannot run here
};

Cd32Boot LoadCd32Core(const fs::path& corePath = fs::absolute("emulation") / kCoreName)
{
    Cd32Boot boot;
    const auto systemDirectory = fs::absolute("emulation");
    if (!fs::is_regular_file(corePath)) {
        boot.skip = "no core at " + corePath.string();
        return boot;
    }
    if (!fs::is_regular_file(systemDirectory / "kick40060.CD32") ||
        !fs::is_regular_file(systemDirectory / "kick40060.CD32.ext")) {
        boot.skip = "the CD32 ROMs are not in emulation/";
        return boot;
    }
    auto emulator = std::make_unique<adm::AmigaEmulator>();
    emulator->SetMuted(true); // a machine start opens a real playback device
    emulator->SetSystemDirectory(systemDirectory.string());
    if (!emulator->SelectModelPreset(adm::AmigaModel::CD32) ||
        !emulator->LoadCore(corePath.string())) {
        boot.skip = "the core would not load";
        return boot;
    }
    if (!adm::core::KickstartRoms::Available(*emulator)) {
        boot.skip = "this core cannot identify ROMs (core 1.96.0)";
        return boot;
    }
    boot.emulator = std::move(emulator);
    return boot;
}

// The core the boot tests run on: PEEKABOO_TEST_WINUAE_CORE's, else the bundled one (the WinUAE
// core's CD32 takes the module, with its MPEG decode: the finishing run's part E1).
std::vector<std::pair<std::string, fs::path>> Cd32Cores()
{
    if (const char* env = std::getenv("PEEKABOO_TEST_WINUAE_CORE"); env && *env)
        return {{"the core", fs::u8path(env)}};
    return {{"the core", fs::absolute("emulation") / kCoreName}};
}

// Runs the machine until the module's ROM is in the memory map, up to `frames` frames - the
// Kickstart configures the board early in its boot.
std::optional<uint32_t> RunUntilTheBoardIsMapped(adm::AmigaEmulator& emulator, int frames)
{
    for (int i = 0; i < frames; i += 10) {
        for (int j = 0; j < 10; ++j)
            emulator.StepOneFrame(false);
        if (const auto at = emulator.GetCd32FmvRomAddress())
            return at;
    }
    return std::nullopt;
}

// A device the module's own ROM software put in exec's device list: one whose name lives in the
// module's ROM (cd32mpeg.device, and the module's cd.device). The name itself is not read - the
// host's memory readers only see RAM and the system ROMs - its address is enough.
int DevicesNamedFromTheFmvRom(adm::AmigaEmulator& emulator, uint32_t romBank, size_t* devices)
{
    namespace exec = adm::core::exec;
    const auto readers = adm::core::MakeEmulatorExecReaders(&emulator);
    const auto execBase = exec::ExecBase(readers);
    if (!execBase)
        return 0;
    int found = 0;
    const auto nodes = exec::ListLibraryNodes(readers, *execBase + exec::EB_DEVICELIST);
    if (devices)
        *devices = nodes.size();
    for (const auto& node : nodes) {
        const uint32_t name = readers.Long(node.node + exec::LN_NAME);
        if (name >= romBank && name < romBank + 0x40000)
            ++found;
    }
    return found;
}

std::vector<uint8_t> ReadFileBytes(const fs::path& path, size_t count)
{
    std::ifstream in(path, std::ios::binary);
    std::vector<uint8_t> bytes(count);
    in.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(count));
    bytes.resize(static_cast<size_t>(in.gcount()));
    return bytes;
}

} // namespace

TEST(Cd32Fmv, TheCoreIdentifiesTheFmvRom)
{
    auto boot = LoadCd32Core();
    if (!boot.emulator)
        GTEST_SKIP() << boot.skip;
    const auto rom = FmvRomForBootTests(*boot.emulator);
    if (rom.empty())
        GTEST_SKIP() << "no CD32 FMV ROM (set PEEKABOO_TEST_CD32_FMV_ROM)";
    const auto identity =
        adm::core::KickstartRoms::Identify(*boot.emulator, rom, rom.parent_path());
    ASSERT_TRUE(identity.has_value());
    EXPECT_TRUE(identity->identified);
    EXPECT_TRUE(identity->IsCd32Fmv());
    EXPECT_FALSE(identity->IsKickstart());
    EXPECT_EQ(identity->name, "CD32 Full Motion Video Cartridge ROM");
    EXPECT_EQ(identity->size, 262144u);
}

// The whole path: the setting, the ROM found, the rows written, and the board configured by the
// CD32's Kickstart - its ROM bank in UAE's memory map, holding the ROM's bytes. On each core.
static void BootsWithTheModuleInIt(const fs::path& core)
{
    auto boot = LoadCd32Core(core);
    if (!boot.emulator)
        GTEST_SKIP() << boot.skip;
    auto& emulator = *boot.emulator;
    const auto rom = FmvRomForBootTests(emulator);
    if (rom.empty())
        GTEST_SKIP() << "no CD32 FMV ROM (set PEEKABOO_TEST_CD32_FMV_ROM)";

    emulator.SetCd32Fmv({true, rom});
    std::string error;
    ASSERT_TRUE(emulator.StartConfiguredHostMounts(error)) << error;
    const auto& effective = emulator.GetHostMountService().GetEffectiveProfile();
    ASSERT_TRUE(effective.has_value());
    EXPECT_EQ(effective->cd32FmvRom, rom);

    const auto at = RunUntilTheBoardIsMapped(emulator, 400);
    ASSERT_TRUE(at.has_value()) << "the CD32 FMV ROM never appeared in the memory map";
    // Zorro II space: the board sits where the Kickstart put it, above 2 MB of Chip RAM.
    EXPECT_GE(*at, 0x200000u);
    EXPECT_LT(*at, 0xA00000u);

    // The CPU reads the ROM file's bytes there. Disassemble reads through the core, so it sees
    // whatever bank is mapped.
    const auto bytes = ReadFileBytes(rom, 2);
    ASSERT_EQ(bytes.size(), 2u);
    char mnemonic[128] = {};
    char hex[64] = {};
    uint32_t next = 0;
    ASSERT_TRUE(emulator.Disassemble(*at, mnemonic, static_cast<int>(sizeof(mnemonic)), hex,
                                     static_cast<int>(sizeof(hex)), next));
    char expected[8];
    snprintf(expected, sizeof(expected), "%02X%02X", bytes[0], bytes[1]);
    std::string shown(hex);
    shown.erase(std::remove(shown.begin(), shown.end(), ' '), shown.end());
    for (auto& c : shown)
        c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    EXPECT_EQ(shown.substr(0, 4), expected) << "hex at the bank: " << hex;

    // And the ROM's software ran: the Kickstart initialised the module's residents, which put
    // their devices in exec's list.
    int fromRom = 0;
    for (int i = 0; i < 100 && fromRom == 0; ++i) {
        for (int j = 0; j < 10; ++j)
            emulator.StepOneFrame(false);
        fromRom = DevicesNamedFromTheFmvRom(emulator, *at, nullptr);
    }
    EXPECT_GT(fromRom, 0) << "no device in exec's list is named from the FMV ROM";
}

TEST(Cd32Fmv, ACd32BootsWithTheModuleInIt)
{
    for (const auto& [name, core] : Cd32Cores()) {
        SCOPED_TRACE(name);
        BootsWithTheModuleInIt(core);
        if (HasFatalFailure() || IsSkipped())
            return;
    }
}

// The control: the same CD32 without the setting has no such board, so the test above is not
// passing on something every CD32 has.
static void HasNoModuleWithoutTheSetting(const fs::path& core)
{
    auto boot = LoadCd32Core(core);
    if (!boot.emulator)
        GTEST_SKIP() << boot.skip;
    auto& emulator = *boot.emulator;
    const auto rom = FmvRomForBootTests(emulator);
    if (rom.empty())
        GTEST_SKIP() << "no CD32 FMV ROM (set PEEKABOO_TEST_CD32_FMV_ROM)";

    // A profile copied from a launch that had the module (as RecoverRestoredHostMount copies the
    // effective one) does not bring it back once the setting is off.
    emulator.SetCd32Fmv({false, rom});
    auto profile = emulator.CreateLaunchProfile();
    profile.cd32FmvRom = rom;
    std::string error;
    ASSERT_TRUE(emulator.StartHostMountProfile(profile, error)) << error;
    const auto& effective = emulator.GetHostMountService().GetEffectiveProfile();
    ASSERT_TRUE(effective.has_value());
    EXPECT_TRUE(effective->cd32FmvRom.empty());
    EXPECT_FALSE(RunUntilTheBoardIsMapped(emulator, 200).has_value());
    // The memory map itself was readable - an empty answer is "no board", not "no map".
    std::string map;
    ASSERT_TRUE(emulator.ExecuteDebugCommand("dm", map));
    EXPECT_NE(map.find("CD32"), std::string::npos) << map;
    // And exec's device list was there to look in, without a device from the module's ROM.
    size_t devices = 0;
    EXPECT_EQ(DevicesNamedFromTheFmvRom(emulator, 0x200000, &devices), 0);
    EXPECT_GT(devices, 0u);
}

TEST(Cd32Fmv, ACd32WithoutTheSettingHasNoModule)
{
    for (const auto& [name, core] : Cd32Cores()) {
        SCOPED_TRACE(name);
        HasNoModuleWithoutTheSetting(core);
        if (HasFatalFailure() || IsSkipped())
            return;
    }
}
