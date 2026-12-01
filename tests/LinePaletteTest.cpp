#include <gtest/gtest.h>

#include <vector>

#include "../src/core/LinePalette.h"

using adm::AmigaEmulator;
using adm::core::ColourRegisters;
using adm::core::PaletteByLine;

namespace {

AmigaEmulator::RegWriteEvent Write(uint16_t vpos, uint16_t hpos, uint16_t reg, uint16_t value)
{
    AmigaEmulator::RegWriteEvent ev{};
    ev.vpos = vpos;
    ev.hpos = hpos;
    ev.reg = reg;
    ev.value = value;
    ev.fromCopper = true;
    ev.absolute_cycle = vpos * 228u + hpos;
    return ev;
}

ColourRegisters Start()
{
    ColourRegisters p{};
    for (int i = 0; i < adm::core::kColourRegisters; ++i)
        p[static_cast<size_t>(i)] = static_cast<uint16_t>(i);
    return p;
}

} // namespace

TEST(LinePalette, NoWritesHoldsTheStartingPaletteOnEveryLine)
{
    std::vector<ColourRegisters> lines;
    PaletteByLine(Start(), nullptr, 0, 100, 4, lines);
    ASSERT_EQ(lines.size(), 4u);
    for (const auto& l : lines)
        EXPECT_EQ(l, Start());
}

TEST(LinePalette, AWriteBeforeTheSamplePointCountsForItsOwnLine)
{
    // A copper WAIT $3207 then MOVE COLOR00: the line it is on shows it
    const std::vector<AmigaEmulator::RegWriteEvent> w = {Write(2, 7, 0x180, 0x0F00)};
    std::vector<ColourRegisters> lines;
    PaletteByLine(Start(), w.data(), static_cast<int>(w.size()), 100, 4, lines);
    EXPECT_EQ(lines[1][0], 0);
    EXPECT_EQ(lines[2][0], 0x0F00);
    EXPECT_EQ(lines[3][0], 0x0F00);
}

TEST(LinePalette, AWriteAtTheLinesEndCountsFromTheNextLine)
{
    // WAIT $31E1 then MOVE: set at the end of line 1 for line 2
    const std::vector<AmigaEmulator::RegWriteEvent> w = {Write(1, 0xE1, 0x182, 0x00F0)};
    std::vector<ColourRegisters> lines;
    PaletteByLine(Start(), w.data(), static_cast<int>(w.size()), 100, 3, lines);
    EXPECT_EQ(lines[1][1], 1);
    EXPECT_EQ(lines[2][1], 0x00F0);
}

TEST(LinePalette, OnlyTheColourRegistersAreRead)
{
    const std::vector<AmigaEmulator::RegWriteEvent> w = {
        Write(0, 10, 0x100, 0x5200), // BPLCON0
        Write(0, 12, 0x17E, 0x1234), // just below COLOR00
        Write(0, 14, 0x1BE, 0x0ABC), // COLOR31
        Write(0, 16, 0x1C0, 0x0FFF), // just above it
    };
    std::vector<ColourRegisters> lines;
    PaletteByLine(Start(), w.data(), static_cast<int>(w.size()), 100, 1, lines);
    ColourRegisters want = Start();
    want[31] = 0x0ABC;
    EXPECT_EQ(lines[0], want);
}

TEST(LinePalette, TheLastWriteBeforeTheSampleWins)
{
    const std::vector<AmigaEmulator::RegWriteEvent> w = {
        Write(5, 10, 0x180, 0x0111), Write(5, 20, 0x180, 0x0222),
        Write(5, 150, 0x180, 0x0333), // after the sample point: line 6's
    };
    std::vector<ColourRegisters> lines;
    PaletteByLine(Start(), w.data(), static_cast<int>(w.size()), 100, 7, lines);
    EXPECT_EQ(lines[4][0], 0);
    EXPECT_EQ(lines[5][0], 0x0222);
    EXPECT_EQ(lines[6][0], 0x0333);
}

TEST(LinePalette, ValuesKeepTwelveBits)
{
    const std::vector<AmigaEmulator::RegWriteEvent> w = {Write(0, 0, 0x184, 0xFABC)};
    std::vector<ColourRegisters> lines;
    PaletteByLine(Start(), w.data(), static_cast<int>(w.size()), 100, 1, lines);
    EXPECT_EQ(lines[0][2], 0x0ABC);
}
