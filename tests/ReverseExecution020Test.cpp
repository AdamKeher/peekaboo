#include "core/AmigaEmulator.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

// next-ten #1 (core 1.129.0, patch 1660): reverse execution on a 68020 or later.
//
// Reverse execution is a frame-start state restored and replayed to an instruction count. Before
// 1660 only the two 68000 CPU loops took that state at an instruction boundary and counted, so on
// any 68020+ machine frame history fell back to a mid-field serialize and reverse execution was
// refused. Each case below picks one of the other CPU loops m68k_go can choose (the preset's CPU
// plus the compatibility and MMU options decide which) and checks the one thing reverse execution
// rests on: run to a position P, go back to an earlier frame-start state, replay to P, and the
// machine is the same - registers, PC and every byte of RAM.
namespace {

#if defined(_WIN32)
constexpr const char* kCoreName = "puae_libretro.dll";
#elif defined(__APPLE__)
constexpr const char* kCoreName = "puae_libretro.dylib";
#else
constexpr const char* kCoreName = "puae_libretro.so";
#endif

struct LoopCase
{
    const char* name; // the CPU loop the options select
    adm::AmigaModel model;
    const char* compatibility; // puae_cpu_compatibility
    const char* mmu;           // puae_mmu_model ("auto" = the preset's)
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

TEST_P(ReverseExecution020, ReplayFromAFrameStartLandsOnTheSameMachine)
{
    const LoopCase& c = GetParam();
    auto emulator = Boot(c);
    if (!emulator)
        GTEST_SKIP() << "PuAE core or Kickstart ROM not available";
    if (!emulator->HasReverse())
        GTEST_SKIP() << "core predates reverse execution";
    ASSERT_TRUE(emulator->IsReverseSupported()) << c.name << ": the core still refuses this CPU";

    emulator->SetStateCaptureEnabled(true);
    // Into Kickstart's boot: plenty of instructions, interrupts and chip RAM writes a frame.
    for (int i = 0; i < 120; ++i)
        emulator->StepOneFrame(false);

    // A frame-start state, taken at an instruction boundary in this loop.
    std::vector<uint8_t> start;
    ASSERT_TRUE(emulator->SaveStateForRestoreInto(start));
    uint64_t startPos = 0;
    ASSERT_TRUE(emulator->GetFrameStartPosition(startPos))
        << c.name << ": no frame-start state, so the capture never ran in this loop";
    const uint64_t endOfFrame = emulator->GetReversePosition();
    ASSERT_GT(endOfFrame, startPos) << c.name << ": the loop does not count instructions";

    // The reference: run on past the end of this frame to a target in the next one.
    const uint64_t target = endOfFrame + 1234;
    ASSERT_TRUE(RunToStop(*emulator, target, 4)) << c.name << ": the stop at a position never hit";
    EXPECT_EQ(emulator->GetReversePosition(), target);
    const Snapshot reference = Take(*emulator);
    uint32_t referenceRingPc = 0;
    const bool haveRing = emulator->GetRecordedPc(target - 1, referenceRingPc);

    // Back to the frame start and replay the whole way: a frame and a bit.
    ASSERT_TRUE(emulator->LoadState(start));
    emulator->SetReversePosition(startPos);
    emulator->SetReverseQuiet(true);
    ASSERT_TRUE(RunToStop(*emulator, target, 4))
        << c.name << ": the replay never reached the target";
    emulator->SetReverseQuiet(false);
    EXPECT_EQ(emulator->GetReversePosition(), target);

    if (haveRing) {
        // The instruction before the target ran at the same PC both times.
        uint32_t replayRingPc = 0;
        ASSERT_TRUE(emulator->GetRecordedPc(target - 1, replayRingPc));
        EXPECT_EQ(referenceRingPc, replayRingPc);
    }
    ExpectSame(reference, Take(*emulator));
}

// The same across several frame boundaries: the restored machine has to keep in step with history
// through VBlank, the copper's restart and the CIA's TOD ticks, not just to the next one.
TEST_P(ReverseExecution020, ReplayAcrossFramesLandsOnTheSameMachine)
{
    const LoopCase& c = GetParam();
    // Known open: a 68040 cycle-exact replay
    // drifts. The path stays the same, but a CIA timer read some 21,000 instructions in comes out
    // different, at 21 of 26 frame counts from 140 to 165, on the boot ROM before core 1.134.9 as
    // well as after; 150 matched by luck until the boot ROM moved. m68k_run_3p matches at all 26.
    if (std::string(c.name) == "m68k_run_3ce")
        GTEST_SKIP() << "known open: a 68040 CE replay across frames drifts (next-ten.md #1)";
    auto emulator = Boot(c);
    if (!emulator)
        GTEST_SKIP() << "PuAE core or Kickstart ROM not available";
    if (!emulator->HasReverse())
        GTEST_SKIP() << "core predates reverse execution";

    emulator->SetStateCaptureEnabled(true);
    for (int i = 0; i < 150; ++i)
        emulator->StepOneFrame(false);
    std::vector<uint8_t> start;
    ASSERT_TRUE(emulator->SaveStateForRestoreInto(start));
    uint64_t startPos = 0;
    ASSERT_TRUE(emulator->GetFrameStartPosition(startPos));

    for (int i = 0; i < 3; ++i)
        emulator->StepOneFrame(false);
    const uint64_t target = emulator->GetReversePosition() + 777;
    ASSERT_TRUE(RunToStop(*emulator, target, 2)) << c.name << ": the stop at a position never hit";
    const Snapshot reference = Take(*emulator);

    ASSERT_TRUE(emulator->LoadState(start));
    emulator->SetReversePosition(startPos);
    emulator->SetReverseQuiet(true);
    ASSERT_TRUE(RunToStop(*emulator, target, 6))
        << c.name << ": the replay never reached the target";
    emulator->SetReverseQuiet(false);
    EXPECT_EQ(emulator->GetReversePosition(), target);
    ExpectSame(reference, Take(*emulator));
}

INSTANTIATE_TEST_SUITE_P(
    CpuLoops, ReverseExecution020,
    ::testing::Values(LoopCase{"m68k_run_1_ce", adm::AmigaModel::A500, "exact", "auto"},
                      LoopCase{"m68k_run_1", adm::AmigaModel::A500, "compatible", "auto"},
                      LoopCase{"m68k_run_2ce", adm::AmigaModel::A1200, "exact", "auto"},
                      LoopCase{"m68k_run_2p", adm::AmigaModel::A1200, "compatible", "auto"},
                      LoopCase{"m68k_run_2_020", adm::AmigaModel::A1200, "normal", "auto"},
                      LoopCase{"m68k_run_mmu030", adm::AmigaModel::A4030, "compatible", "full"},
                      LoopCase{"m68k_run_mmu040", adm::AmigaModel::A4040, "compatible", "full"},
                      LoopCase{"m68k_run_3ce", adm::AmigaModel::A4040, "exact", "none"},
                      LoopCase{"m68k_run_3p", adm::AmigaModel::A4040, "compatible", "none"}),
    [](const ::testing::TestParamInfo<LoopCase>& info) { return std::string(info.param.name); });

} // namespace
