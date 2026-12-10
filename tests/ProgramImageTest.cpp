#include "core/ProgramImage.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <string>
#include <vector>

using adm::core::BuildProgramImage;
using adm::core::ProgramFormat;

namespace {

// Builds a hunk file the way a linker writes one.
struct HunkFile
{
    std::vector<uint8_t> b;
    HunkFile& L(uint32_t v)
    {
        b.push_back(uint8_t(v >> 24));
        b.push_back(uint8_t(v >> 16));
        b.push_back(uint8_t(v >> 8));
        b.push_back(uint8_t(v));
        return *this;
    }
    HunkFile& W(uint16_t v)
    {
        b.push_back(uint8_t(v >> 8));
        b.push_back(uint8_t(v));
        return *this;
    }
};

uint32_t BE32(const std::vector<uint8_t>& b, size_t off)
{
    return (uint32_t(b[off]) << 24) | (uint32_t(b[off + 1]) << 16) | (uint32_t(b[off + 2]) << 8) |
           uint32_t(b[off + 3]);
}

// Three hunks: code (2 longs) that points at the data hunk and at itself, chip data (1 long)
// that points at the BSS, and 3 longs of BSS.
HunkFile ThreeHunks()
{
    HunkFile f;
    f.L(0x3F3).L(0).L(3).L(0).L(2); // header: no names, 3 hunks 0..2
    f.L(2).L(1 | (1u << 30)).L(3);  // sizes in longs; hunk 1 wants chip
    // hunk 0: code
    f.L(0x3E9).L(2).L(0x00000004).L(0x00000000);
    f.L(0x3EC).L(1).L(1).L(0); // one site in hunk 0 -> hunk 1, at +0
    f.L(1).L(0).L(4);          // one site in hunk 0 -> hunk 0, at +4
    f.L(0);
    f.L(0x3F2);
    // hunk 1: data
    f.L(0x3EA).L(1).L(0x00000008);
    f.L(0x3EC).L(1).L(2).L(0).L(0);
    f.L(0x3F2);
    // hunk 2: bss
    f.L(0x3EB).L(3).L(0x3F2);
    return f;
}

} // namespace

TEST(ProgramImageTest, RawBinaryGoesInByteForByte)
{
    const std::vector<uint8_t> file{0x60, 0xFE, 0x4E, 0x75};
    std::string err;
    const auto img = BuildProgramImage(file, 0x10000, ProgramFormat::Auto, err);
    ASSERT_TRUE(img) << err;
    EXPECT_FALSE(img->hunk);
    EXPECT_EQ(img->bytes, file);
    EXPECT_EQ(img->entry, 0x10000u);
    EXPECT_EQ(img->End(), 0x10004u);
    ASSERT_EQ(img->sections.size(), 1u);
    EXPECT_EQ(img->sections[0].kind, "raw");
}

TEST(ProgramImageTest, HunksArePlacedBackToBackAndRelocated)
{
    std::string err;
    const auto img = BuildProgramImage(ThreeHunks().b, 0x10000, ProgramFormat::Auto, err);
    ASSERT_TRUE(img) << err;
    EXPECT_TRUE(img->hunk);
    ASSERT_EQ(img->sections.size(), 3u);
    // Code at the base; each later hunk on an 8-byte boundary after the one before.
    EXPECT_EQ(img->sections[0].addr, 0x10000u);
    EXPECT_EQ(img->sections[1].addr, 0x10008u);
    EXPECT_EQ(img->sections[2].addr, 0x10010u);
    EXPECT_EQ(img->sections[0].kind, "code");
    EXPECT_EQ(img->sections[1].kind, "data");
    EXPECT_EQ(img->sections[2].kind, "bss");
    EXPECT_EQ(img->sections[1].memory, "chip");
    EXPECT_EQ(img->sections[0].memory, "any");
    EXPECT_EQ(img->entry, 0x10000u);
    EXPECT_EQ(img->relocations, 3u);
    EXPECT_EQ(img->End(), 0x1001Cu);

    // Code +0 held 4 and points at hunk 1; code +4 held 0 and points at hunk 0.
    EXPECT_EQ(BE32(img->bytes, 0), 0x10008u + 4);
    EXPECT_EQ(BE32(img->bytes, 4), 0x10000u);
    // Data +0 held 8 and points at the BSS.
    EXPECT_EQ(BE32(img->bytes, 8), 0x10010u + 8);
    // The BSS is zeroed.
    for (size_t i = 0x10; i < img->bytes.size(); ++i)
        EXPECT_EQ(img->bytes[i], 0) << i;
}

TEST(ProgramImageTest, ShortRelocationsAndTheirPaddingAreRead)
{
    HunkFile f;
    f.L(0x3F3).L(0).L(2).L(0).L(1).L(2).L(1);
    f.L(0x3E9).L(2).L(0).L(0x11111111);
    // RELOC32SHORT: count 1, hunk 1, offset 0, terminator = 4 words, so no pad.
    f.L(0x3FC).W(1).W(1).W(0).W(0);
    // DREL32 (read as RELOC32SHORT in an executable): count 2, hunk 0, offsets 4 and 0,
    // terminator = 5 words, so one pad word follows. Misreading the pad derails HUNK_END.
    f.L(0x3F7).W(2).W(0).W(4).W(0).W(0).W(0);
    f.L(0x3F2);
    f.L(0x3EA).L(1).L(0x00000010).L(0x3F2);
    std::string err;
    const auto img = BuildProgramImage(f.b, 0x20000, ProgramFormat::Auto, err);
    ASSERT_TRUE(img) << err;
    EXPECT_EQ(img->relocations, 3u);
    // +0 was relocated twice: against hunk 1 by the first block, hunk 0 by the second.
    EXPECT_EQ(BE32(img->bytes, 0), 0x20008u + 0x20000u);
    EXPECT_EQ(BE32(img->bytes, 4), 0x11111111u + 0x20000u);
    EXPECT_EQ(BE32(img->bytes, 8), 0x10u);
}

TEST(ProgramImageTest, SymbolsDebugAndNameHunksAreSkipped)
{
    HunkFile f;
    f.L(0x3F3).L(0).L(1).L(0).L(0).L(1);
    f.L(0x3E8).L(1).L(0x41424300);           // HUNK_NAME "ABC"
    f.L(0x3E9).L(1).L(0x4E754E75);           // rts rts
    f.L(0x3F0).L(1).L(0x6D61696E).L(0).L(0); // HUNK_SYMBOL "main" = 0, end
    f.L(0x3F1).L(2).L(0xDEADBEEF).L(0xCAFEF00D);
    f.L(0x3F2);
    std::string err;
    const auto img = BuildProgramImage(f.b, 0x30000, ProgramFormat::Auto, err);
    ASSERT_TRUE(img) << err;
    EXPECT_EQ(BE32(img->bytes, 0), 0x4E754E75u);
    EXPECT_EQ(img->bytes.size(), 4u);
}

TEST(ProgramImageTest, UnsupportedHunksAreRefusedByName)
{
    HunkFile f;
    f.L(0x3F3).L(0).L(1).L(0).L(0).L(1);
    f.L(0x3E9).L(1).L(0);
    f.L(0x3ED).L(0); // HUNK_RELOC16
    std::string err;
    EXPECT_FALSE(BuildProgramImage(f.b, 0x10000, ProgramFormat::Auto, err));
    EXPECT_NE(err.find("HUNK_RELOC16"), std::string::npos) << err;
}

TEST(ProgramImageTest, TruncatedFilesAreRefused)
{
    auto b = ThreeHunks().b;
    b.resize(b.size() - 20);
    std::string err;
    EXPECT_FALSE(BuildProgramImage(b, 0x10000, ProgramFormat::Auto, err));
    EXPECT_FALSE(err.empty());
}

TEST(ProgramImageTest, ARelocationOutsideItsHunkIsRefused)
{
    HunkFile f;
    f.L(0x3F3).L(0).L(1).L(0).L(0).L(1);
    f.L(0x3E9).L(1).L(0);
    f.L(0x3EC).L(1).L(0).L(4).L(0); // +4 in a 4-byte hunk
    f.L(0x3F2);
    std::string err;
    EXPECT_FALSE(BuildProgramImage(f.b, 0x10000, ProgramFormat::Auto, err));
    EXPECT_NE(err.find("outside hunk 0"), std::string::npos) << err;
}

TEST(ProgramImageTest, FormatRawLoadsAHunkFileVerbatim)
{
    const auto file = ThreeHunks().b;
    std::string err;
    const auto img = BuildProgramImage(file, 0x10000, ProgramFormat::Raw, err);
    ASSERT_TRUE(img) << err;
    EXPECT_FALSE(img->hunk);
    EXPECT_EQ(img->bytes, file);
}

TEST(ProgramImageTest, FormatHunkRefusesARawFile)
{
    std::string err;
    EXPECT_FALSE(BuildProgramImage({0x4E, 0x75}, 0x10000, ProgramFormat::Hunk, err));
    EXPECT_NE(err.find("HUNK_HEADER"), std::string::npos) << err;
}
