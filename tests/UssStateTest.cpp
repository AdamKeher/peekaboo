#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

#include "../src/core/EmulatorStateOps.h"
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
std::vector<uint8_t> A500State(const std::string& romPath)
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
    Str(dsk, "C:\\disks\\paradise.adf");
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
