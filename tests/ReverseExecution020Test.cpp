#include "core/AmigaEmulator.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

// Reverse execution on each CPU loop m68k_go can choose (the preset's CPU plus the
// compatibility and MMU options decide which). Reverse execution is a frame-start state
// restored and replayed to an instruction count: run to a position P, go back to the state,
// replay to P, and the machine is the same - registers, PC and every byte of RAM. The WinUAE core
// counts on the cycle-exact 68000 and the A1200's cycle-exact 68020 (core-api.md F51, phase 5's
// B1) and refuses the rest, which the host reports as unsupported; the compatible 68000 since
// its replays were found to part (F69).
namespace {

#if defined(_WIN32)
constexpr const char* kCoreName = "peekaboo_core.dll";
#elif defined(__APPLE__)
constexpr const char* kCoreName = "peekaboo_core.dylib";
#else
constexpr const char* kCoreName = "peekaboo_core.so";
#endif

struct LoopCase
{
    const char* name; // the CPU loop the options select
    adm::AmigaModel model;
    const char* compatibility; // puae_cpu_compatibility
    const char* mmu;           // puae_mmu_model ("auto" = the preset's)
    bool reversible;           // the core counts instructions in it
};

std::unique_ptr<adm::AmigaEmulator> Boot(const LoopCase& c)
{
    const auto systemDirectory = std::filesystem::absolute("emulation");
    const auto corePath = systemDirectory / kCoreName;
    if (!std::filesystem::is_regular_file(corePath))
        return nullptr;
    auto emulator = std::make_unique<adm::AmigaEmulator>();
    emulator->SetMuted(true); // StartEmpty() opens a real host playback device
    emulator->SetSystemDirectory(systemDirectory.string());
    if (!emulator->SelectModelPreset(c.model))
        return nullptr;
    emulator->SetUserVariable("puae_cpu_compatibility", c.compatibility);
    emulator->SetUserVariable("puae_mmu_model", c.mmu);
    if (!emulator->LoadCore(corePath.string()) || !emulator->StartEmpty())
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
        size_t firstDiff = a.ram[r].size();
        for (size_t i = 0; i < a.ram[r].size(); ++i) {
            if (a.ram[r][i] != b.ram[r][i]) {
                firstDiff = i;
                break;
            }
        }
        EXPECT_EQ(firstDiff, a.ram[r].size())
            << a.names[r] << " differs first at offset $" << std::hex << firstDiff;
    }
}

class ReverseExecution020 : public ::testing::TestWithParam<LoopCase>
{
};

void ReplayCase(const LoopCase& c, int framesBefore, int framesOn, uint64_t ahead)
{
    auto emulator = Boot(c);
    if (!emulator)
        GTEST_SKIP() << "The core or Kickstart ROM is not available";
    ASSERT_TRUE(emulator->HasReverse());
    emulator->SetStateCaptureEnabled(true);
    // Into Kickstart's boot: plenty of instructions, interrupts and chip RAM writes a frame.
    for (int i = 0; i < framesBefore; ++i)
        emulator->StepOneFrame(false);
    if (!c.reversible) {
        EXPECT_FALSE(emulator->IsReverseSupported()) << c.name << " counts now: update the table";
        EXPECT_EQ(emulator->GetReversePosition(), 0u);
        return;
    }
    ASSERT_TRUE(emulator->IsReverseSupported()) << c.name << ": the core refuses this CPU";

    std::vector<uint8_t> start;
    ASSERT_TRUE(emulator->SaveStateForRestoreInto(start));
    uint64_t startPos = 0;
    ASSERT_TRUE(emulator->GetFrameStartPosition(startPos))
        << c.name << ": no frame-start state, so the capture never ran in this loop";
    // The capture loads to the frame end the machine stands at (F31): its position.
    ASSERT_EQ(emulator->GetReversePosition(), startPos);

    // The reference: run on to a target past `framesOn` frame ends.
    for (int i = 0; i < framesOn; ++i)
        emulator->StepOneFrame(false);
    const uint64_t target = emulator->GetReversePosition() + ahead;
    ASSERT_TRUE(RunToStop(*emulator, target, 4)) << c.name << ": the stop at a position never hit";
    EXPECT_EQ(emulator->GetReversePosition(), target);
    const Snapshot reference = Take(*emulator);
    uint32_t referenceRingPc = 0;
    ASSERT_TRUE(emulator->GetRecordedPc(target - 1, referenceRingPc));

    // Back to the state and replay the whole way, twice.
    Snapshot replays[2];
    for (Snapshot& replay : replays) {
        ASSERT_TRUE(emulator->LoadState(start));
        emulator->SetReversePosition(startPos);
        emulator->SetReverseQuiet(true);
        ASSERT_TRUE(RunToStop(*emulator, target, framesOn + 4))
            << c.name << ": the replay never reached the target";
        emulator->SetReverseQuiet(false);
        EXPECT_EQ(emulator->GetReversePosition(), target);
        // The instruction before the target ran at the same PC each time.
        uint32_t replayRingPc = 0;
        ASSERT_TRUE(emulator->GetRecordedPc(target - 1, replayRingPc));
        EXPECT_EQ(referenceRingPc, replayRingPc);
        replay = Take(*emulator);
    }
    {
        SCOPED_TRACE("one replay against another");
        ExpectSame(replays[0], replays[1]);
    }
    SCOPED_TRACE("a replay against the live run");
    ExpectSame(reference, replays[0]);
}

TEST_P(ReverseExecution020, ReplayFromAFrameStartLandsOnTheSameMachine)
{
    ReplayCase(GetParam(), 120, 0, 1234);
}

// The same across several frame boundaries: the restored machine has to keep in step with history
// through VBlank, the copper's restart and the CIA's TOD ticks, not just to the next one.
TEST_P(ReverseExecution020, ReplayAcrossFramesLandsOnTheSameMachine)
{
    ReplayCase(GetParam(), 150, 3, 777);
}

INSTANTIATE_TEST_SUITE_P(
    CpuLoops, ReverseExecution020,
    ::testing::Values(
        LoopCase{"m68k_run_1_ce", adm::AmigaModel::A500, "exact", "auto", true},
        LoopCase{"m68k_run_1", adm::AmigaModel::A500, "compatible", "auto", false},
        LoopCase{"m68k_run_2ce", adm::AmigaModel::A1200, "exact", "auto", true},
        LoopCase{"m68k_run_2p", adm::AmigaModel::A1200, "compatible", "auto", false},
        LoopCase{"m68k_run_2_020", adm::AmigaModel::A1200, "normal", "auto", false},
        LoopCase{"m68k_run_mmu030", adm::AmigaModel::A4030, "compatible", "full", false},
        LoopCase{"m68k_run_mmu040", adm::AmigaModel::A4040, "compatible", "full", false},
        LoopCase{"m68k_run_3ce", adm::AmigaModel::A4040, "exact", "none", false},
        LoopCase{"m68k_run_3p", adm::AmigaModel::A4040, "compatible", "none", false}),
    [](const ::testing::TestParamInfo<LoopCase>& info) { return std::string(info.param.name); });

} // namespace
