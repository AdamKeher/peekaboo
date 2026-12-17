#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <string>
#include <vector>

#include "core/TimeTravel.h"

using adm::core::TimeTravel;
using adm::core::WriteRecord;

namespace {

/**
 * A deterministic toy machine. Position p always runs at PcAt(p); a frame-start state exists
 * every kFrame instructions from `oldestEntry` to `newestEntry`; history wrote `writes`. The
 * ring covers positions at or after `ringFloor`. That makes "did the replay land where
 * history says" checkable exactly, which is what TimeTravel exists to guarantee.
 */
struct FakeMachine
{
    static constexpr uint64_t kFrame = 1000;

    uint64_t pos = 0;
    uint64_t oldestEntry = 0;
    uint64_t newestEntry = 0;
    uint64_t ringFloor = 0;
    bool diverge = false; // replay reaches each position at a different PC than history
    bool quiet = false;
    bool ranLoud = false; // a replay ran while not quiet
    int restores = 0;
    int runs = 0;
    std::vector<WriteRecord> writes; // what history wrote, in position order
    uint32_t watchLo = 0, watchHi = 0;
    std::vector<WriteRecord> logged;

    static uint32_t PcAt(uint64_t p) { return 0x00010000u + static_cast<uint32_t>(p % 4096) * 2; }

    TimeTravel::Deps Deps()
    {
        TimeTravel::Deps d;
        d.position = [this] { return pos; };
        d.restoreBefore = [this](uint64_t target, uint64_t& landed, std::string& err) {
            if (target < oldestEntry) {
                err = "before history";
                return false;
            }
            landed = std::min(newestEntry, target - (target - oldestEntry) % kFrame);
            pos = landed;
            ++restores;
            return true;
        };
        d.runToward = [this](uint64_t target, std::string&) {
            ++runs;
            if (!quiet)
                ranLoud = true;
            const uint64_t frameEnd = (pos / kFrame + 1) * kFrame;
            const uint64_t stop = std::min(target, frameEnd);
            for (const auto& w : writes) {
                if (w.pos >= pos && w.pos < stop && w.addr < watchHi && w.addr + w.size > watchLo)
                    logged.push_back(w);
            }
            pos = stop;
            return pos == target ? 1 : 0;
        };
        d.currentPc = [this] { return PcAt(pos) + (diverge ? 0x2000u : 0u); };
        d.recordedPc = [this](uint64_t p, uint32_t& pc) {
            if (p < ringFloor)
                return false;
            pc = PcAt(p);
            return true;
        };
        d.findPc = [this](uint64_t from, uint64_t lo, const std::vector<uint32_t>& pcs,
                          uint64_t& found, uint64_t& covered) {
            covered = from;
            for (uint64_t p = from; p > lo && p > ringFloor;) {
                --p;
                covered = p;
                if (std::find(pcs.begin(), pcs.end(), PcAt(p)) != pcs.end()) {
                    found = p;
                    return true;
                }
            }
            return false;
        };
        d.oldestPosition = [this](uint64_t& o) {
            o = oldestEntry;
            return true;
        };
        d.setQuiet = [this](bool q) { quiet = q; };
        d.setWriteWatch = [this](uint32_t lo, uint32_t hi) {
            watchLo = lo;
            watchHi = hi;
            logged.clear();
        };
        d.takeWrites = [this] { return logged; };
        return d;
    }
};

WriteRecord Write(uint64_t pos, uint32_t addr, uint32_t value = 0, uint8_t source = 0)
{
    WriteRecord w;
    w.pos = pos;
    w.pc = FakeMachine::PcAt(pos);
    w.addr = addr;
    w.value = value;
    w.size = 2;
    w.source = source;
    return w;
}

} // namespace

// The core copies adm_wlog_entry_t out byte for byte.
TEST(TimeTravelTest, WriteRecordLayoutMatchesTheCore)
{
    EXPECT_EQ(offsetof(WriteRecord, pos), 0u);
    EXPECT_EQ(offsetof(WriteRecord, pc), 8u);
    EXPECT_EQ(offsetof(WriteRecord, addr), 12u);
    EXPECT_EQ(offsetof(WriteRecord, value), 16u);
    EXPECT_EQ(offsetof(WriteRecord, size), 20u);
    EXPECT_EQ(offsetof(WriteRecord, source), 21u);
}

TEST(TimeTravelTest, SeeksToAnExactPositionAndVerifiesIt)
{
    FakeMachine m;
    m.pos = 5200;
    m.newestEntry = 5000;
    TimeTravel tt;
    tt.SetDeps(m.Deps());

    std::string err;
    ASSERT_TRUE(tt.SeekTo(3456, err)) << err;
    EXPECT_EQ(m.pos, 3456u);
    EXPECT_TRUE(tt.LastSeekVerified());
    EXPECT_EQ(m.restores, 1); // from the frame start at 3000, never from further back
    EXPECT_FALSE(m.ranLoud);
    EXPECT_FALSE(m.quiet); // quiet only while it drove the machine
}

// The bug the old binding had: replaying from a frame boundary must start at that boundary, so
// one step back lands exactly one instruction earlier - also from the first instruction of a
// frame, which needs the previous frame's state.
TEST(TimeTravelTest, StepBackMovesExactlyOneInstruction)
{
    FakeMachine m;
    m.pos = 4002;
    m.newestEntry = 4000;
    TimeTravel tt;
    tt.SetDeps(m.Deps());

    std::string err;
    for (uint64_t expected = 4001; expected >= 3998; --expected) {
        ASSERT_TRUE(tt.StepBack(1, err)) << err;
        EXPECT_EQ(m.pos, expected);
        EXPECT_EQ(m.Deps().currentPc(), FakeMachine::PcAt(expected));
    }
    ASSERT_TRUE(tt.StepBack(500, err)) << err;
    EXPECT_EQ(m.pos, 3498u);
}

TEST(TimeTravelTest, RefusesToPresentADivergentReplayAsHistory)
{
    FakeMachine m;
    m.pos = 2500;
    m.newestEntry = 2000;
    m.diverge = true;
    TimeTravel tt;
    tt.SetDeps(m.Deps());

    std::string err;
    EXPECT_FALSE(tt.StepBack(1, err));
    EXPECT_NE(err.find("diverged"), std::string::npos) << err;
}

TEST(TimeTravelTest, ATargetOlderThanTheRingLandsUnverified)
{
    FakeMachine m;
    m.pos = 9000;
    m.newestEntry = 9000;
    m.ringFloor = 5000;
    TimeTravel tt;
    tt.SetDeps(m.Deps());

    std::string err;
    ASSERT_TRUE(tt.SeekTo(1234, err)) << err;
    EXPECT_EQ(m.pos, 1234u);
    EXPECT_FALSE(tt.LastSeekVerified());
}

TEST(TimeTravelTest, StepBackPastTheStartOfHistoryFails)
{
    FakeMachine m;
    m.pos = 2100;
    m.oldestEntry = 2000;
    m.newestEntry = 2000;
    TimeTravel tt;
    tt.SetDeps(m.Deps());

    std::string err;
    EXPECT_FALSE(tt.StepBack(200, err));
    EXPECT_EQ(m.pos, 2100u);
}

TEST(TimeTravelTest, ReverseContinueStopsAtTheNewestEarlierBreakpoint)
{
    FakeMachine m;
    m.pos = 7000;
    m.newestEntry = 7000;
    TimeTravel tt;
    tt.SetDeps(m.Deps());

    // PcAt repeats every 4096 positions: 6100 and 2004 share a PC, as do 6000 and 1904.
    const std::vector<uint32_t> bps{FakeMachine::PcAt(6000), FakeMachine::PcAt(6100)};
    std::string err;
    ASSERT_TRUE(tt.ReverseContinue(bps, err)) << err;
    EXPECT_EQ(m.pos, 6100u);
    // From a breakpoint, the next reverse-continue finds the one before it, not itself.
    ASSERT_TRUE(tt.ReverseContinue(bps, err)) << err;
    EXPECT_EQ(m.pos, 6000u);
}

TEST(TimeTravelTest, ReverseContinueWithNothingInReachStaysPut)
{
    FakeMachine m;
    m.pos = 7000;
    m.oldestEntry = 3000;
    m.newestEntry = 7000;
    TimeTravel tt;
    tt.SetDeps(m.Deps());

    std::string err;
    EXPECT_FALSE(tt.ReverseContinue({0x00FC0000u}, err));
    EXPECT_EQ(m.pos, 7000u);
    EXPECT_NE(err.find("4000 instructions"), std::string::npos) << err;
    EXPECT_FALSE(tt.ReverseContinue({}, err));
}

TEST(TimeTravelTest, LastWriterFindsTheNewestWriteAndPutsTheMachineBack)
{
    FakeMachine m;
    m.pos = 5200;
    m.newestEntry = 5000;
    m.writes = {Write(1500, 0x100, 0x1111), Write(3500, 0x100, 0x3333), Write(4500, 0x200)};
    TimeTravel tt;
    tt.SetDeps(m.Deps());

    TimeTravel::WriterResult r;
    std::string err;
    ASSERT_TRUE(tt.LastWriter(0x100, 2, /*seek=*/false, r, err)) << err;
    ASSERT_TRUE(r.found);
    EXPECT_EQ(r.write.pos, 3500u);
    EXPECT_EQ(r.write.value, 0x3333u);
    EXPECT_EQ(r.frames, 3u); // [5000,5200), [4000,5000), [3000,4000)
    EXPECT_EQ(r.from, 5200u);
    EXPECT_FALSE(r.moved);
    EXPECT_EQ(m.pos, 5200u);
    EXPECT_EQ(m.watchHi, 0u); // the log is off again
    EXPECT_FALSE(m.ranLoud);
}

TEST(TimeTravelTest, LastWriterCanLeaveTheMachineBeforeTheWriter)
{
    FakeMachine m;
    m.pos = 5200;
    m.newestEntry = 5000;
    m.writes = {Write(3500, 0x101)}; // a byte inside the watched word
    TimeTravel tt;
    tt.SetDeps(m.Deps());

    TimeTravel::WriterResult r;
    std::string err;
    ASSERT_TRUE(tt.LastWriter(0x100, 2, /*seek=*/true, r, err)) << err;
    ASSERT_TRUE(r.found);
    EXPECT_TRUE(r.moved);
    EXPECT_EQ(m.pos, 3500u);
}

TEST(TimeTravelTest, LastWriterReportsNothingWhenHistoryHasNoWrite)
{
    FakeMachine m;
    m.pos = 3300;
    m.oldestEntry = 1000;
    m.newestEntry = 3000;
    TimeTravel tt;
    tt.SetDeps(m.Deps());

    TimeTravel::WriterResult r;
    std::string err;
    ASSERT_TRUE(tt.LastWriter(0x100, 2, true, r, err)) << err;
    EXPECT_FALSE(r.found);
    EXPECT_EQ(r.searchedTo, 1000u);
    EXPECT_EQ(m.pos, 3300u);
}
