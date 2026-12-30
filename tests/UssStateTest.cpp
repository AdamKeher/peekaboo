#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

#include "../src/core/AmigaEmulator.h"
#include "../src/core/EmulatorStateOps.h"
#include "../src/core/EmulatorStateStore.h"
#include "../src/core/PathUtf8.h"
#include "../src/core/UssState.h"

using adm::core::ParseUssState;
using adm::core::RewriteUssRomPaths;
using adm::core::UssInfo;
using adm::core::UssRom;

namespace {

void Be32(std::vector<uint8_t>& v, uint32_t x)
{
    v.push_back(static_cast<uint8_t>(x >> 24));
    v.push_back(static_cast<uint8_t>(x >> 16));
    v.push_back(static_cast<uint8_t>(x >> 8));
    v.push_back(static_cast<uint8_t>(x));
}

void Str(std::vector<uint8_t>& v, const std::string& s)
{
    v.insert(v.end(), s.begin(), s.end());
    v.push_back(0);
}

// A chunk as savestate.c's save_chunk writes it: the length counts the 12-byte header (and the
// unpacked size of a packed chunk), and 1-4 zero bytes always follow the data.
void Chunk(std::vector<uint8_t>& f, const char* name, const std::vector<uint8_t>& body,
           uint32_t packedFrom = 0)
{
    f.insert(f.end(), name, name + 4);
    Be32(f, static_cast<uint32_t>(body.size() + 12 + (packedFrom ? 4 : 0)));
    Be32(f, packedFrom ? 1 : 0);
    if (packedFrom)
        Be32(f, packedFrom);
    f.insert(f.end(), body.begin(), body.end());
    f.insert(f.end(), 4 - (body.size() & 3), uint8_t{0});
}

std::vector<uint8_t> RomBody(uint32_t crc, const std::string& name, const std::string& path)
{
    std::vector<uint8_t> b;
    Be32(b, 0xF80000); // start
    Be32(b, 0x80000);  // size
    Be32(b, 0);        // Kickstart
    Be32(b, 0x220005); // 34.5
    Be32(b, crc);
    Str(b, name);
    Str(b, path);
    return b;
}

// A WinUAE-shaped A500 state: 68000, 512K chip (packed) + 512K slow, Kickstart 1.3, a disk in
// DF0, the configuration WinUAE appends after END.
std::vector<uint8_t> A500State(const std::string& romPath,
                               const std::string& df0 = "C:\\disks\\paradise.adf")
{
    std::vector<uint8_t> f;
    std::vector<uint8_t> asf;
    Be32(asf, 0);
    Str(asf, "UAE");
    Str(asf, "6.0.0");
    Chunk(f, "ASF ", asf);
    std::vector<uint8_t> cpu;
    Be32(cpu, 68000);
    Be32(cpu, 0xfe000001);
    Chunk(f, "CPU ", cpu);
    std::vector<uint8_t> dsk;
    Be32(dsk, 0xffffffff);
    dsk.insert(dsk.end(), {0x21, 0x2a, 0x01, 0x0e});
    Be32(dsk, 0x1054b);    // MFM position
    Be32(dsk, 0xd2dc8d91); // image CRC
    Str(dsk, df0);
    dsk.insert(dsk.end(), {0, 0, 0, 0});
    Chunk(f, "DSK0", dsk);
    Chunk(f, "CRAM", std::vector<uint8_t>(37, 0xAA), 512 * 1024);
    Chunk(f, "BRAM", std::vector<uint8_t>(512 * 1024 / 1024, 0x55)); // stored unpacked
    Chunk(f, "ROM ", RomBody(0xc4f0f55f, "Kickstart 34.5", romPath));
    std::vector<uint8_t> after{1, 2, 3, 4, 5};
    Chunk(f, "CIAA", after);
    f.insert(f.end(), {'E', 'N', 'D', ' ', 0, 0, 0, 8});
    const std::string conf = "CONF....config_description=x\n";
    f.insert(f.end(), conf.begin(), conf.end());
    return f;
}

} // namespace

TEST(UssState, ReadsTheMachineItWasTakenOn)
{
    std::string error;
    const auto info = ParseUssState(A500State("C:\\roms\\kick13.rom"), error);
    ASSERT_TRUE(info) << error;
    EXPECT_EQ(info->emulator, "UAE");
    EXPECT_EQ(info->version, "6.0.0");
    EXPECT_EQ(info->cpuModel, 68000u);
    EXPECT_EQ(info->chipBytes, 512u * 1024); // the unpacked size of a packed chunk
    EXPECT_EQ(info->slowBytes, 512u);        // the data's own size of an unpacked one
    ASSERT_EQ(info->roms.size(), 1u);
    EXPECT_EQ(info->roms[0].crc32, 0xc4f0f55fu);
    EXPECT_EQ(info->roms[0].name, "Kickstart 34.5");
    EXPECT_EQ(info->roms[0].path, "C:\\roms\\kick13.rom");
    EXPECT_EQ(info->roms[0].version, 0x220005u);
    EXPECT_EQ(info->disks[0], "C:\\disks\\paradise.adf");
    EXPECT_TRUE(info->disks[1].empty());
    EXPECT_FALSE(info->hasFilesystems);
    ASSERT_FALSE(info->chunks.empty());
    EXPECT_EQ(info->chunks.back(), "END ");
}

TEST(UssState, RefusesWhatIsNotAState)
{
    std::string error;
    EXPECT_FALSE(
        ParseUssState(std::vector<uint8_t>{'D', 'O', 'S', 0, 0, 0, 0, 0, 0, 0, 0, 0}, error));
    EXPECT_FALSE(error.empty());

    auto cut = A500State("x");
    cut.resize(cut.size() / 2); // a chunk now runs past the end
    error.clear();
    EXPECT_FALSE(ParseUssState(cut, error));
    EXPECT_FALSE(error.empty());
}

TEST(UssState, ARomPathRewriteKeepsEveryOtherByte)
{
    const auto original = A500State("C:\\Amiga\\Kickstarts\\amiga-os-130.rom");
    std::string error;
    const auto info = ParseUssState(original, error);
    ASSERT_TRUE(info) << error;

    const std::string local = "D:\\kick.rom"; // shorter: the chunk shrinks
    const auto rewritten =
        RewriteUssRomPaths(original, *info, [&](const UssRom&) { return local; });
    const auto again = ParseUssState(rewritten, error);
    ASSERT_TRUE(again) << error;
    ASSERT_EQ(again->roms.size(), 1u);
    EXPECT_EQ(again->roms[0].path, local);
    EXPECT_EQ(again->roms[0].crc32, 0xc4f0f55fu);
    EXPECT_EQ(again->chunks, info->chunks);
    EXPECT_EQ(again->disks[0], info->disks[0]);

    // Before the ROM chunk and from the chunk after it on, the bytes are the original's.
    const size_t romAt = info->roms[0].chunkOffset;
    EXPECT_TRUE(std::equal(original.begin(), original.begin() + static_cast<std::ptrdiff_t>(romAt),
                           rewritten.begin()));
    const std::string tail = "CIAA";
    const auto at = [&](const std::vector<uint8_t>& v) {
        return std::search(v.begin(), v.end(), tail.begin(), tail.end());
    };
    EXPECT_TRUE(std::equal(at(original), original.end(), at(rewritten), rewritten.end()));
}

TEST(UssState, NothingToResolveLeavesTheStateAlone)
{
    const auto original = A500State("C:\\roms\\kick13.rom");
    std::string error;
    const auto info = ParseUssState(original, error);
    ASSERT_TRUE(info) << error;
    EXPECT_EQ(RewriteUssRomPaths(original, *info, [](const UssRom&) { return std::string{}; }),
              original);
}

TEST(UssState, ASnapshotNameComesFromTheFileName)
{
    EXPECT_EQ(adm::core::UssSnapshotName("C:/states/paradise.uss"), "paradise");
    EXPECT_EQ(adm::core::UssSnapshotName("C:/states/Turrican II (1).uss"), "Turrican_II__1_");
    EXPECT_EQ(adm::core::UssSnapshotName("C:/states/....uss"), "imported"); // only dots
}

// EMU-10: older UAE builds wrote a state's paths in the ANSI code page. A Kickstart or disk path
// that is not UTF-8 is one that is not on this PC - a note, in UTF-8 - not an exception out of
// the import.
TEST(EmulatorStateOpsTest, ImportUssLatin1RomPathIsANote)
{
    const char* corePath = std::getenv("PEEKABOO_TEST_WINUAE_CORE");
    if (!corePath || !*corePath)
        GTEST_SKIP() << "PEEKABOO_TEST_WINUAE_CORE is not set";
    namespace fs = std::filesystem;
    auto emulator = std::make_unique<adm::AmigaEmulator>();
    auto& emu = *emulator;
    emu.SetMuted(true);
    emu.SetSystemDirectory(fs::absolute("emulation").string());
    ASSERT_TRUE(emu.SelectModelPreset(adm::AmigaModel::A500));
    ASSERT_TRUE(emu.LoadCore(corePath));
    ASSERT_TRUE(emu.StartEmpty()) << emu.GetStartError();
    emu.StepOneFrame(false);

    const fs::path dir = fs::temp_directory_path() / "peekaboo-uss-latin1";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir);
    const fs::path file = dir / "latin1.uss";
    {
        const auto state = A500State("C:\\J\xFCrgen\\kick.rom", "C:\\J\xFCrgen\\paradise.adf");
        std::ofstream out(file, std::ios::binary);
        out.write(reinterpret_cast<const char*>(state.data()),
                  static_cast<std::streamsize>(state.size()));
    }
    adm::core::EmulatorStateStore store(dir / "states");
    adm::core::UssImportResult r;
    ASSERT_NO_THROW(r = adm::core::ImportUssState(emu, store, file, "latin1"));
    bool rom = false;
    bool disk = false;
    for (const auto& note : r.notes) {
        EXPECT_TRUE(adm::core::IsUtf8(note)) << note;
        // Never "found" at the path the state names: by CRC from the ROM folder, or not at all.
        if (note.find("(CRC C4F0F55F)") != std::string::npos) {
            rom = true;
            EXPECT_EQ(note.find("J\xC3\xBCrgen"), std::string::npos) << note;
        }
        if (note.rfind("DF0: ", 0) == 0) {
            disk = true;
            EXPECT_NE(note.find("C:\\J\xC3\xBCrgen\\paradise.adf is not on this PC"),
                      std::string::npos)
                << note;
        }
    }
    EXPECT_TRUE(rom);
    EXPECT_TRUE(disk);
    emu.UnloadCore();
    fs::remove_all(dir, ec);
}

// F76: a WinUAE .uss is restored on the fork. The machine's own state cut to WinUAE's stream ("ASF
// " on, what WinUAE writes to a .uss) imports as a .uss does, and is kept as a snapshot.
TEST(EmulatorStateOpsTest, ImportsAWinuaeUss)
{
    const char* corePath = std::getenv("PEEKABOO_TEST_WINUAE_CORE");
    if (!corePath || !*corePath)
        GTEST_SKIP() << "PEEKABOO_TEST_WINUAE_CORE is not set";
    namespace fs = std::filesystem;
    auto emulator = std::make_unique<adm::AmigaEmulator>();
    auto& emu = *emulator;
    emu.SetMuted(true);
    emu.SetSystemDirectory(fs::absolute("emulation").string());
    ASSERT_TRUE(emu.SelectModelPreset(adm::AmigaModel::A500));
    ASSERT_TRUE(emu.LoadCore(corePath));
    ASSERT_TRUE(emu.StartEmpty()) << emu.GetStartError();
    for (int i = 0; i < 100; ++i)
        emu.StepOneFrame(false);
    const std::vector<uint8_t> saved = emu.SaveState();
    const uint8_t asf[4] = {'A', 'S', 'F', ' '};
    const auto at = std::search(saved.begin(), saved.end(), std::begin(asf), std::end(asf));
    ASSERT_NE(at, saved.end());

    const fs::path dir = fs::temp_directory_path() / "peekaboo-uss-bare";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir);
    const fs::path file = dir / "bare.uss";
    {
        std::ofstream out(file, std::ios::binary);
        out.write(reinterpret_cast<const char*>(&*at),
                  static_cast<std::streamsize>(saved.end() - at));
    }
    // Onto a machine that has run no frame yet, as a .uss opened with none running is: the
    // import runs its first frame, where the core builds it.
    emu.UnloadCore();
    ASSERT_TRUE(emu.LoadCore(corePath));
    ASSERT_TRUE(emu.StartEmpty()) << emu.GetStartError();
    ASSERT_EQ(emu.GetTotalFrameCount(), 0u);
    adm::core::EmulatorStateStore store(dir / "states");
    const auto r = adm::core::ImportUssState(emu, store, file, "bare");
    EXPECT_TRUE(r.ok) << r.error;
    EXPECT_EQ(r.error, "");
    bool written = false;
    for (const auto& note : r.notes)
        written = written || note.rfind("written by UAE", 0) == 0;
    EXPECT_TRUE(written);
    EXPECT_TRUE(store.Info("bare").has_value());
    emu.StepOneFrame(false); // the restored machine runs on
    emu.UnloadCore();
    fs::remove_all(dir, ec);
}
