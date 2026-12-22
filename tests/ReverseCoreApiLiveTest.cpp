#include "core/AmigaEmulator.h"
#include "core/TimeTravel.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <memory>
#include <vector>

namespace {

#ifdef _WIN32
constexpr const char* kCoreName = "peekaboo_core.dll";
#elif defined(__APPLE__)
constexpr const char* kCoreName = "peekaboo_core.dylib";
#else
constexpr const char* kCoreName = "peekaboo_core.so";
#endif

} // namespace

// Group 8: reverse execution goes through rev_get_icount / rev_set_icount / rev_ring_pc /
// rev_ring_find, the stop at a position is PKC_COND_ICOUNT, the ring and the write log's window
// are knobs and the writes are PKC_STREAM_REV_WRITES. The replay tests (ReverseExecution020) cover
// the stop and the frame-start position; this covers the ring search and the write log, which
// only ReverseSession uses, each through the host's call.
TEST(ReverseCoreApiLive, TheRingAndTheWriteLogAnswerThroughTheHost)
{
    const auto systemDirectory = std::filesystem::absolute("emulation");
    const auto corePath = systemDirectory / kCoreName;
    if (!std::filesystem::is_regular_file(corePath))
        GTEST_SKIP() << "The bundled core is not present at " << corePath;

    // Heap, not stack: AmigaEmulator is ~5 MB (see EmulatorWarmResetTest).
    auto emulator = std::make_unique<adm::AmigaEmulator>();
    auto& emu = *emulator;
    emu.SetMuted(true);
    emu.SetSystemDirectory(systemDirectory.string());
    ASSERT_TRUE(emu.SelectModelPreset(adm::AmigaModel::A500));
    ASSERT_TRUE(emu.LoadCore(corePath.string()));
    ASSERT_TRUE(emu.HasReverse());
    EXPECT_FALSE(emu.IsReverseSupported()); // no machine yet

    ASSERT_TRUE(emu.StartEmpty());
    ASSERT_TRUE(emu.IsReverseSupported());
    // Past the ROM checksum (reads only) to the insert-disk screen, where the VBlank interrupt
    // writes the stack and ExecBase every frame.
    for (int i = 0; i < 200; ++i)
        emu.StepOneFrame(false);

    // The ring is off until the frame-start capture is: nothing recorded.
    uint64_t pos = emu.GetReversePosition();
    ASSERT_GT(pos, 0u);
    uint32_t pc = 0;
    EXPECT_FALSE(emu.GetRecordedPc(pos - 1, pc));

    // On (PKC_KNOB_REV_RING); a frame later the last instructions are in it.
    emu.SetStateCaptureEnabled(true);
    emu.StepOneFrame(false);
    pos = emu.GetReversePosition();
    ASSERT_TRUE(emu.GetRecordedPc(pos - 1, pc));
    EXPECT_NE(pc, 0u);
    EXPECT_FALSE(emu.GetRecordedPc(pos + 100, pc)); // not run yet
    ASSERT_TRUE(emu.GetRecordedPc(pos - 1, pc));

    // rev_ring_find: the newest position below `from` with one of the PCs.
    uint64_t found = 0, covered = 0;
    ASSERT_TRUE(emu.FindRecordedPc(pos, pos - 5000, {0xFFFFFFF0u, pc}, found, covered));
    EXPECT_EQ(found, pos - 1);
    // A PC it never ran: no hit, and how far back the search got - all of it, here.
    EXPECT_FALSE(emu.FindRecordedPc(pos, pos - 10, {0xFFFFFFF0u}, found, covered));
    EXPECT_EQ(covered, pos - 10);

    // PKC_COND_ICOUNT: stop before the instruction 500 on.
    const uint64_t target = pos + 500;
    emu.ArmReverseStop(target);
    emu.StepOneFrame(false);
    EXPECT_TRUE(emu.TakeReverseStopHit());
    EXPECT_EQ(emu.GetReversePosition(), target);
    EXPECT_FALSE(emu.TakeReverseStopHit()); // taken
    // Armed and taken before it was reached: it never fires.
    emu.ArmReverseStop(emu.GetReversePosition() + 50'000'000);
    EXPECT_FALSE(emu.TakeReverseStopHit());
    emu.StepOneFrame(false);
    EXPECT_FALSE(emu.TakeReverseStopHit());

    // rev_set_icount: a position put back is the one read.
    const uint64_t now = emu.GetReversePosition();
    emu.SetReversePosition(now + 12345);
    EXPECT_EQ(emu.GetReversePosition(), now + 12345);
    emu.SetReversePosition(now);

    // The write log (PKC_KNOB_REV_WLOG, PKC_STREAM_REV_WRITES), over chip and slow RAM.
    emu.SetWriteWatch(0x000000, 0xE00000);
    EXPECT_TRUE(emu.TakeWrites().empty()); // a new window starts empty
    const uint64_t before = emu.GetReversePosition();
    emu.StepOneFrame(false);
    const uint64_t after = emu.GetReversePosition();
    const std::vector<adm::core::WriteRecord> writes = emu.TakeWrites();
    ASSERT_FALSE(writes.empty());
    EXPECT_LE(writes.size(), 4096u);
    uint64_t last = 0;
    for (const auto& w : writes) {
        EXPECT_LT(w.addr, 0xE00000u) << std::hex << w.addr;
        EXPECT_TRUE(w.size == 1 || w.size == 2 || w.size == 4) << int(w.size);
        EXPECT_LE(w.source, 3u);
        EXPECT_GE(w.pos, before);
        EXPECT_LE(w.pos, after);
        EXPECT_GE(w.pos, last); // oldest first
        last = w.pos;
    }
    // Taking them doesn't drop them: the core keeps its newest 4096 until the window moves.
    EXPECT_EQ(emu.TakeWrites().size(), writes.size());
    emu.SetWriteWatch(0, 0); // off
    emu.StepOneFrame(false);
    EXPECT_TRUE(emu.TakeWrites().empty());

    // Quiet mode is a knob with nothing to read back; it must be accepted on and off.
    emu.SetReverseQuiet(true);
    emu.SetReverseQuiet(false);
    emu.SetStateCaptureEnabled(false);
}
