#include "core/RegisterReplay.h"

#include <gtest/gtest.h>

using namespace adm::core;

namespace {

RegLogEntry W(uint16_t line, uint16_t clock, uint16_t reg, uint16_t value)
{
    RegLogEntry e;
    e.line = line;
    e.clock = clock;
    e.reg = reg;
    e.value = value;
    return e;
}

} // namespace

TEST(RegisterReplayTest, WritesBeforeThePointApplyAndTheOneAtItDoesNot)
{
    uint16_t state[256] = {};
    state[0x102 >> 1] = 0x0011; // BPLCON1 at the frame's start
    const std::vector<RegLogEntry> log{W(20, 8, 0x102, 0x0022), W(40, 8, 0x102, 0x0033),
                                       W(60, 8, 0x102, 0x0044)};
    std::array<const RegLogEntry*, 256> last{};
    ReplayRegisterWrites(state, log, {40, 8}, &last);
    EXPECT_EQ(state[0x102 >> 1], 0x0022); // the line-40 write is AT the point: not yet
    ASSERT_NE(last[0x102 >> 1], nullptr);
    EXPECT_EQ(last[0x102 >> 1]->line, 20);

    uint16_t fresh[256] = {};
    fresh[0x102 >> 1] = 0x0011;
    ReplayRegisterWrites(fresh, log, {10, 0}, &last);
    EXPECT_EQ(fresh[0x102 >> 1], 0x0011); // nothing yet: the frame-start value
    EXPECT_EQ(last[0x102 >> 1], nullptr);
}

TEST(RegisterReplayTest, SetClearRegistersApplyAsSetAndClear)
{
    uint16_t state[256] = {};
    state[0x096 >> 1] = 0x03F0;                                 // DMACON state at the frame start
    state[0x09A >> 1] = 0x4020;                                 // INTENA
    const std::vector<RegLogEntry> log{W(1, 0, 0x096, 0x0100),  // clear BPLEN
                                       W(2, 0, 0x096, 0x8400),  // set BLTPRI
                                       W(3, 0, 0x09A, 0xC008),  // set INTEN-bit + PORTS
                                       W(4, 0, 0x09A, 0x0020)}; // clear VERTB
    ReplayRegisterWrites(state, log, {1000, 0});
    EXPECT_EQ(state[0x096 >> 1], 0x06F0);
    EXPECT_EQ(state[0x09A >> 1], 0x4008);
}
