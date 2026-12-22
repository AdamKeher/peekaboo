// Group 8 on the WinUAE fork's core: reverse execution through the host, as the app drives it.
// The fork's variant of ReverseCoreApiLive (the ring, the stop at a position, the write log) and of
// ReverseExecution020's 68000 cases (a replay from a frame-start state lands on the same machine),
// plus the reverse-execution memory's exact check: a step back then a step forward is the machine
// it left, byte for byte, and two frames on it is not. Each test skips unless
// PEEKABOO_TEST_WINUAE_CORE names the fork's peekaboo_core.dll. Run from the worktree root: the
// ROMs are read from ./emulation.
//
// The fork's frame-start capture is taken at line 0 and its load runs on to the frame end, line 4
// (core-api.md F31), so a capture's position is the count at that frame end: where the machine
// stands when the host records it, not before it as on PuAE.

#include "core/AmigaEmulator.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace {

namespace fs = std::filesystem;

std::unique_ptr<adm::AmigaEmulator> BootFork(adm::AmigaModel model = adm::AmigaModel::A500)
{
    const char* path = std::getenv("PEEKABOO_TEST_WINUAE_CORE");
    if (!path || !*path)
        return nullptr;
    // Heap, not stack: AmigaEmulator is ~5 MB (see EmulatorWarmResetTest).
    auto emulator = std::make_unique<adm::AmigaEmulator>();
    emulator->SetMuted(true); // StartEmpty() opens a real host playback device
    emulator->SetSystemDirectory(fs::absolute("emulation").string());
    if (!emulator->SelectModelPreset(model))
        return nullptr;
    if (!emulator->LoadCore(path) || !emulator->StartEmpty())
        return nullptr;
    return emulator;
}

// Everything the CPU can see: registers, PC, SR and every RAM region's bytes.
struct Snapshot
{
    adm::AmigaEmulator::CpuState cpu{};
    std::vector<std::vector<uint8_t>> ram;
    std::vector<std::string> names;
};

Snapshot Take(const adm::AmigaEmulator& emulator)
{
    Snapshot s;
    emulator.GetCpuState(s.cpu);
    for (const auto& region : emulator.GetMemoryRegions()) {
        if (!region.hostPtr || !region.writable)
            continue;
        s.names.push_back(region.name);
        s.ram.emplace_back(region.hostPtr, region.hostPtr + region.size);
    }
    return s;
}

bool Same(const Snapshot& a, const Snapshot& b)
{
    for (int i = 0; i < 8; ++i) {
        if (a.cpu.d[i] != b.cpu.d[i] || a.cpu.a[i] != b.cpu.a[i])
            return false;
    }
    return a.cpu.pc == b.cpu.pc && a.cpu.sr == b.cpu.sr && a.ram == b.ram;
}

void ExpectSame(const Snapshot& a, const Snapshot& b)
{
    for (int i = 0; i < 8; ++i) {
        EXPECT_EQ(a.cpu.d[i], b.cpu.d[i]) << "D" << i;
        EXPECT_EQ(a.cpu.a[i], b.cpu.a[i]) << "A" << i;
    }
    EXPECT_EQ(a.cpu.pc, b.cpu.pc);
    EXPECT_EQ(a.cpu.sr, b.cpu.sr);
    ASSERT_EQ(a.ram.size(), b.ram.size());
    for (size_t r = 0; r < a.ram.size(); ++r) {
        ASSERT_EQ(a.ram[r].size(), b.ram[r].size()) << a.names[r];
        size_t firstDiff = a.ram[r].size(), diffs = 0;
        std::string listed;
        for (size_t i = 0; i < a.ram[r].size(); ++i) {
            if (a.ram[r][i] != b.ram[r][i]) {
                if (firstDiff == a.ram[r].size())
                    firstDiff = i;
                if (++diffs <= 24) {
                    char text[48];
                    std::snprintf(text, sizeof(text), " $%zX:%02X/%02X", i, a.ram[r][i],
                                  b.ram[r][i]);
                    listed += text;
                }
            }
        }
        EXPECT_EQ(firstDiff, a.ram[r].size())
            << a.names[r] << " differs at " << diffs << " bytes (offset:run/replay)" << listed;
    }
}

// Steps frames until the reverse stop at `target` is hit; false if it never was. Taking the hit
// also cancels the stop, so it is armed again for each frame.
bool RunToStop(adm::AmigaEmulator& emulator, uint64_t target, int maxFrames)
{
    for (int i = 0; i < maxFrames; ++i) {
        emulator.ArmReverseStop(target);
        emulator.StepOneFrame(false);
        if (emulator.TakeReverseStopHit())
            return true;
    }
    return false;
}

} // namespace

// ReverseCoreApiLive on the fork: the ring, rev_ring_find, the ICOUNT stop, rev_set_icount, the
// write log and quiet mode, each through the host's call.
TEST(NativeCoreReverse, TheRingAndTheWriteLogAnswerThroughTheHost)
{
    auto emulator = BootFork();
    if (!emulator)
        GTEST_SKIP() << "PEEKABOO_TEST_WINUAE_CORE is not set, or the fork didn't start";
    auto& emu = *emulator;
    ASSERT_TRUE(emu.HasReverse());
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

    uint64_t found = 0, covered = 0;
    ASSERT_TRUE(emu.FindRecordedPc(pos, pos - 5000, {0xFFFFFFF0u, pc}, found, covered));
    EXPECT_EQ(found, pos - 1);
    EXPECT_FALSE(emu.FindRecordedPc(pos, pos - 10, {0xFFFFFFF0u}, found, covered));
    EXPECT_EQ(covered, pos - 10);

    // PKC_COND_ICOUNT: stop before the instruction 500 on, the PC the ring then holds for it.
    const uint64_t target = pos + 500;
    emu.ArmReverseStop(target);
    emu.StepOneFrame(false);
    EXPECT_TRUE(emu.TakeReverseStopHit());
    EXPECT_EQ(emu.GetReversePosition(), target);
    EXPECT_FALSE(emu.TakeReverseStopHit()); // taken
    uint32_t stopPc = 0, lastPc = 0;
    {
        adm::AmigaEmulator::CpuState cpu{};
        emu.GetCpuState(cpu);
        stopPc = cpu.pc;
    }
    ASSERT_TRUE(emu.GetRecordedPc(target - 1, lastPc)); // the instruction before ran
    EXPECT_FALSE(emu.GetRecordedPc(target, pc));        // the one at the stop hasn't
    emu.ArmReverseStop(target + 1);
    emu.StepOneFrame(false);
    ASSERT_TRUE(emu.TakeReverseStopHit());
    ASSERT_TRUE(emu.GetRecordedPc(target, pc));
    EXPECT_EQ(pc, stopPc) << "the ring's PC at a position is where the stop before it stood";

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
    EXPECT_EQ(emu.TakeWrites().size(), writes.size());
    emu.SetWriteWatch(0, 0); // off
    emu.StepOneFrame(false);
    EXPECT_TRUE(emu.TakeWrites().empty());

    emu.SetReverseQuiet(true);
    emu.SetReverseQuiet(false);
    emu.SetStateCaptureEnabled(false);
}

// From a frame-start state, a replay to a position P lands on the same machine every time
// (registers, PC and every RAM byte), and on the live run's: since F24's fix (the finishing
// run's part B4: the beam put back beside the CPU after a restore, Paula's sampler phase carried)
// every RAM byte too, where before a read near a CIA TOD tick or a blit in flight could differ.
static void ReplayCase(int framesBefore, int framesOn, uint64_t ahead,
                       adm::AmigaModel model = adm::AmigaModel::A500)
{
    auto emulator = BootFork(model);
    if (!emulator)
        GTEST_SKIP() << "PEEKABOO_TEST_WINUAE_CORE is not set, or the fork didn't start";
    emulator->SetStateCaptureEnabled(true);
    for (int i = 0; i < framesBefore; ++i)
        emulator->StepOneFrame(false);
    ASSERT_TRUE(emulator->IsReverseSupported()) << "the core refuses this CPU";

    std::vector<uint8_t> start;
    ASSERT_TRUE(emulator->SaveStateForRestoreInto(start));
    uint64_t startPos = 0;
    ASSERT_TRUE(emulator->GetFrameStartPosition(startPos)) << "no frame-start state";
    // The fork's capture loads to the frame end the machine stands at (F31): its position.
    ASSERT_EQ(emulator->GetReversePosition(), startPos);

    for (int i = 0; i < framesOn; ++i)
        emulator->StepOneFrame(false);
    const uint64_t target = emulator->GetReversePosition() + ahead;
    ASSERT_TRUE(RunToStop(*emulator, target, 4)) << "the stop at a position never hit";
    EXPECT_EQ(emulator->GetReversePosition(), target);
    const Snapshot live = Take(*emulator);
    uint32_t liveRingPc = 0;
    ASSERT_TRUE(emulator->GetRecordedPc(target - 1, liveRingPc));

    Snapshot replays[2];
    for (Snapshot& replay : replays) {
        ASSERT_TRUE(emulator->LoadState(start));
        emulator->SetReversePosition(startPos);
        emulator->SetReverseQuiet(true);
        ASSERT_TRUE(RunToStop(*emulator, target, framesOn + 4))
            << "the replay never reached the target";
        emulator->SetReverseQuiet(false);
        EXPECT_EQ(emulator->GetReversePosition(), target);
        uint32_t replayRingPc = 0;
        ASSERT_TRUE(emulator->GetRecordedPc(target - 1, replayRingPc));
        EXPECT_EQ(replayRingPc, liveRingPc) << "the instruction before ran at another PC";
        replay = Take(*emulator);
    }
    {
        SCOPED_TRACE("one replay against another");
        ExpectSame(replays[0], replays[1]);
    }
    for (int i = 0; i < 8; ++i) {
        EXPECT_EQ(replays[0].cpu.d[i], live.cpu.d[i]) << "D" << i;
        EXPECT_EQ(replays[0].cpu.a[i], live.cpu.a[i]) << "A" << i;
    }
    EXPECT_EQ(replays[0].cpu.pc, live.cpu.pc);
    EXPECT_EQ(replays[0].cpu.sr, live.cpu.sr);
    {
        SCOPED_TRACE("a replay against the live run (F24)");
        ExpectSame(live, replays[0]);
    }
}

// ReverseExecution020's 68000 cycle-exact case (m68k_run_1_ce), within the frame after the state.
TEST(NativeCoreReverse, ReplayFromAFrameStartLandsOnTheSameMachine) { ReplayCase(120, 0, 1234); }

// The same across several frame boundaries: VBlank, the copper's restart and the CIAs' ticks.
TEST(NativeCoreReverse, ReplayAcrossFramesLandsOnTheSameMachine) { ReplayCase(150, 3, 777); }

// The two on the A1200's cycle-exact 68020 (m68k_run_2ce; core-api.md F51, phase 5's B1): the
// state carries do_cycles_ce020()'s leftover, a restore keeps the prefetch pipeline, and F24's
// correction holds the CPU past the tracer's playback.
TEST(NativeCoreReverse, AnA1200ReplayFromAFrameStartLandsOnTheSameMachine)
{
    ReplayCase(120, 0, 1234, adm::AmigaModel::A1200);
}

TEST(NativeCoreReverse, AnA1200ReplayAcrossFramesLandsOnTheSameMachine)
{
    ReplayCase(150, 3, 777, adm::AmigaModel::A1200);
}

// The reverse-execution memory's exact check: snapshot at P; a step back (restore the frame-start
// state before P - 1 and replay to it, quiet), then a step forward (to P); snapshot again: no
// differences. P is itself a replay's (the memory: compare two replays, never a replay with a live
// run). And the positive control: two frames on, the machine is not the one at P.
TEST(NativeCoreReverse, AStepBackThenAStepForwardIsTheSameMachine)
{
    auto emulator = BootFork();
    if (!emulator)
        GTEST_SKIP() << "PEEKABOO_TEST_WINUAE_CORE is not set, or the fork didn't start";
    emulator->SetStateCaptureEnabled(true);
    for (int i = 0; i < 180; ++i)
        emulator->StepOneFrame(false);
    std::vector<uint8_t> start;
    ASSERT_TRUE(emulator->SaveStateForRestoreInto(start));
    uint64_t startPos = 0;
    ASSERT_TRUE(emulator->GetFrameStartPosition(startPos));
    const uint64_t p = startPos + 5000;

    const auto replayTo = [&](uint64_t pos) {
        ASSERT_TRUE(emulator->LoadState(start));
        emulator->SetReversePosition(startPos);
        emulator->SetReverseQuiet(true);
        ASSERT_TRUE(RunToStop(*emulator, pos, 2));
        emulator->SetReverseQuiet(false);
        EXPECT_EQ(emulator->GetReversePosition(), pos);
    };
    replayTo(p);
    const Snapshot atP = Take(*emulator);

    replayTo(p - 1); // reverse_step 1
    uint32_t ringPc = 0;
    ASSERT_TRUE(emulator->GetRecordedPc(p - 1, ringPc));
    EXPECT_EQ(Take(*emulator).cpu.pc, ringPc) << "a step back lands on the instruction before";
    ASSERT_TRUE(RunToStop(*emulator, p, 1)); // step
    EXPECT_EQ(emulator->GetReversePosition(), p);
    ExpectSame(atP, Take(*emulator));

    // The positive control: two frames on is another machine.
    emulator->StepOneFrame(false);
    emulator->StepOneFrame(false);
    EXPECT_FALSE(Same(atP, Take(*emulator)));
}

// The fork's 030+ machines (the third run's part B, Q2; core-api.md F51): the A4030 (m68k_run_2ce
// on a 68030, no CPU tracer) and the A4040 (m68k_run_3ce, which counts after do_specialties()).
// The core refuses the position, and the host says so. The A1200 is no longer refused (phase 5's
// B1): its cases are above.
TEST(NativeCoreReverse, The030AndLaterMachinesAreRefused)
{
    for (const adm::AmigaModel model : {adm::AmigaModel::A4030, adm::AmigaModel::A4040}) {
        SCOPED_TRACE(static_cast<int>(model));
        auto emulator = BootFork(model);
        if (!emulator)
            GTEST_SKIP() << "PEEKABOO_TEST_WINUAE_CORE is not set, or the fork didn't start";
        for (int i = 0; i < 20; ++i)
            emulator->StepOneFrame(false);
        EXPECT_TRUE(emulator->HasReverse()); // the core can, on another machine
        EXPECT_FALSE(emulator->IsReverseSupported());
        EXPECT_EQ(emulator->GetReversePosition(), 0u);
        emulator->ArmReverseStop(1000);
        emulator->StepOneFrame(false);
        EXPECT_FALSE(emulator->TakeReverseStopHit());
    }
}
