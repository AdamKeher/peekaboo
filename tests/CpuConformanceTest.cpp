// next-ten #6 (core 1.133.0, patch 1700): the CPU test mode and the conformance gate's logic.
//
// The corpus itself (SingleStepTests' 680x0 tests) is not in the repository: the
// cpu_conformance ctest runs it when scripts/fetch_cpu_corpus has fetched it. These run
// everywhere: the parsing, comparison and baseline arithmetic, and a handful of hand-written
// instructions through the real core's test mode - a move, a store, an address error, RESET -
// and the machine running on afterwards.
#include "core/AmigaEmulator.h"
#include "core/CpuConformance.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using adm::AmigaEmulator;
using namespace adm::core;
using nlohmann::json;

namespace {

#if defined(_WIN32)
constexpr const char* kCoreName = "peekaboo_core.dll";
#elif defined(__APPLE__)
constexpr const char* kCoreName = "peekaboo_core.dylib";
#else
constexpr const char* kCoreName = "peekaboo_core.so";
#endif

static_assert(offsetof(CpuTestState, usp) == 60);
static_assert(offsetof(CpuTestState, pc) == 68);
static_assert(offsetof(CpuTestState, sr) == 72);
static_assert(offsetof(CpuTestState, prefetch) == 76);
static_assert(offsetof(CpuTestState, cycles) == 80);

// The corpus README's sample test: LSL.l D1,D6.
json SampleTest()
{
    return json::parse(R"({
        "name": "e3ae [LSL.l D1, D6] 5",
        "initial": {"d0": 727447539, "d1": 123414203, "d2": 2116184600, "d3": 613751030,
                    "d4": 3491619782, "d5": 3327815506, "d6": 2480544920, "d7": 2492542949,
                    "a0": 2379291595, "a1": 1170063127, "a2": 3877821425, "a3": 480834161,
                    "a4": 998208767, "a5": 2493287663, "a6": 1026412676, "usp": 1546990282,
                    "ssp": 2048, "sr": 9994, "pc": 3072, "prefetch": [58286, 50941],
                    "ram": [[3077, 34], [3076, 42]]},
        "final": {"d0": 727447539, "d1": 123414203, "d2": 2116184600, "d3": 613751030,
                  "d4": 3491619782, "d5": 3327815506, "d6": 0, "d7": 2492542949,
                  "a0": 2379291595, "a1": 1170063127, "a2": 3877821425, "a3": 480834161,
                  "a4": 998208767, "a5": 2493287663, "a6": 1026412676, "usp": 1546990282,
                  "ssp": 2048, "sr": 9988, "pc": 3074, "prefetch": [50941, 10786],
                  "ram": [[3077, 34], [3076, 42]]},
        "length": 126,
        "transactions": [["r", 4, 6, 3076, ".w", 10786], ["n", 122]]
    })");
}

// --- Parsing, comparing, the baseline ---------------------------------------------------------

TEST(CpuConformanceText, ReadsACorpusTest)
{
    std::vector<CpuTestCase> cases;
    std::string error;
    ASSERT_TRUE(ParseCpuTestFile(json::array({SampleTest()}), cases, error)) << error;
    ASSERT_EQ(cases.size(), 1u);
    const CpuTestCase& c = cases[0];
    EXPECT_EQ(c.name, "e3ae [LSL.l D1, D6] 5");
    EXPECT_EQ(c.initial.d[6], 2480544920u);
    EXPECT_EQ(c.initial.pc, 3072u);
    EXPECT_EQ(c.initial.sr, 9994);
    EXPECT_EQ(c.initial.prefetch[0], 0xE3AE);
    EXPECT_EQ(c.expected.d[6], 0u);
    EXPECT_EQ(c.expected.prefetch[1], 10786);
    ASSERT_EQ(c.ramIn.size(), 2u);
    EXPECT_EQ(c.ramIn[0].first, 3077u);
    EXPECT_EQ(c.ramIn[0].second, 34);
    EXPECT_EQ(c.length, 126u);

    json broken = SampleTest();
    broken["final"].erase("sr");
    EXPECT_FALSE(ParseCpuTestFile(json::array({broken}), cases, error));
    EXPECT_NE(error.find("sr"), std::string::npos) << error;
    EXPECT_FALSE(ParseCpuTestFile(json::object(), cases, error));
}

TEST(CpuConformanceText, ComparesEveryRegisterThePrefetchAndTheBytes)
{
    std::vector<CpuTestCase> cases;
    std::string error;
    ASSERT_TRUE(ParseCpuTestFile(json::array({SampleTest()}), cases, error)) << error;
    const CpuTestCase& c = cases[0];
    CpuTestState got = c.expected;
    got.cycles = 126;
    const std::vector<uint8_t> ram = {34, 42};
    auto o = CompareCpuTest(c, got, ram);
    EXPECT_TRUE(o.passed) << o.detail;
    EXPECT_TRUE(o.cyclesMatch);

    got.sr = 9984;
    got.cycles = 8;
    o = CompareCpuTest(c, got, {34, 43});
    EXPECT_FALSE(o.passed);
    EXPECT_FALSE(o.cyclesMatch);
    EXPECT_EQ(o.fields, (std::vector<std::string>{"sr", "ram"}));
    EXPECT_NE(o.detail.find("sr $2700 want $2704"), std::string::npos) << o.detail;
    EXPECT_NE(o.detail.find("ram $000C04 $2B want $2A"), std::string::npos) << o.detail;
}

TEST(CpuConformanceText, TheGateWantsNoFileWorse)
{
    CpuBaseline base;
    std::string error;
    ASSERT_TRUE(ParseCpuBaseline(json::parse(R"({"core": "1.133.0", "files": {
        "ABCD": {"tests": 100, "passed": 90}, "NOP": {"tests": 100, "passed": 100},
        "TAS": {"tests": 100, "passed": 50}}})"),
                                 base, error))
        << error;
    EXPECT_EQ(base.core, "1.133.0");

    std::vector<CpuFileResult> r(4);
    r[0].file = "ABCD", r[0].tests = 100, r[0].passed = 90;
    r[1].file = "NOP", r[1].tests = 100, r[1].passed = 100;
    r[2].file = "TAS", r[2].tests = 100, r[2].passed = 60; // better
    r[3].file = "NEW", r[3].tests = 10, r[3].passed = 10;  // not in the baseline
    auto v = JudgeCpuConformance(r, base, false);
    EXPECT_TRUE(v.ok);
    EXPECT_EQ(v.improved.size(), 1u);
    EXPECT_EQ(v.unknown.size(), 1u);
    EXPECT_FALSE(JudgeCpuConformance(r, base, true).ok) << "strict: a file with no baseline";

    r[0].passed = 89;
    v = JudgeCpuConformance(r, base, false);
    EXPECT_FALSE(v.ok);
    ASSERT_EQ(v.regressed.size(), 1u);
    EXPECT_NE(v.regressed[0].find("ABCD: 89 of 100 pass, the baseline 90"), std::string::npos);

    r[0].passed = 90;
    r[1].tests = 101; // the corpus changed under the baseline
    EXPECT_FALSE(JudgeCpuConformance(r, base, false).ok);

    // Recording keeps the entries of files not run this time.
    const json rec = CpuBaselineToJson({r[2]}, base, "1.133.0+x", "pin");
    EXPECT_EQ(rec["files"]["TAS"]["passed"], 60);
    EXPECT_EQ(rec["files"]["ABCD"]["passed"], 90);
    EXPECT_EQ(rec["tests"], 300);
    EXPECT_FALSE(ParseCpuBaseline(json::parse(R"({"files": {"X": {"tests": 1}}})"), base, error));
}

// --- The core's test mode ---------------------------------------------------------------------

// The core to run the mode on: PEEKABOO_TEST_WINUAE_CORE's, else the bundled one.
std::vector<std::pair<std::string, std::filesystem::path>> Cores()
{
    if (const char* env = std::getenv("PEEKABOO_TEST_WINUAE_CORE"); env && *env)
        return {{"the core", env}};
    const auto bundled = std::filesystem::absolute("emulation") / kCoreName;
    if (std::filesystem::is_regular_file(bundled))
        return {{"the core", bundled}};
    return {};
}

std::unique_ptr<AmigaEmulator> BootA500(const std::filesystem::path& corePath,
                                        const char* compatibility)
{
    const auto systemDirectory = std::filesystem::absolute("emulation");
    if (!std::filesystem::is_regular_file(corePath))
        return nullptr;
    auto emu = std::make_unique<AmigaEmulator>(); // ~5 MB: not on the stack
    emu->SetMuted(true);                          // StartEmpty() opens a playback device
    emu->SetSystemDirectory(systemDirectory.string());
    if (!emu->SelectModelPreset(adm::AmigaModel::A500))
        return nullptr;
    emu->SetUserVariable("puae_cpu_compatibility", compatibility);
    if (!emu->LoadCore(corePath.string()) || !emu->StartEmpty())
        return nullptr;
    return emu;
}

CpuTestState Supervisor(uint32_t pc, uint16_t ir, uint16_t irc)
{
    CpuTestState s;
    s.sr = 0x2700;
    s.ssp = 0x00008000;
    s.usp = 0x00004000;
    s.pc = pc;
    s.prefetch[0] = ir;
    s.prefetch[1] = irc;
    return s;
}

void RunsInstructionsOn(const std::filesystem::path& corePath)
{
    auto emu = BootA500(corePath, "compatible");
    if (!emu)
        GTEST_SKIP() << "the core or the A500's ROM is not in emulation/";
    if (!emu->HasCpuTestMode())
        GTEST_SKIP() << "the core has no CPU test mode (1.133.0)";
    for (int i = 0; i < 100; ++i)
        emu->StepOneFrame(false);
    const uint32_t frames = static_cast<uint32_t>(emu->GetTotalFrameCount());
    const uint8_t* chip = nullptr;
    for (const auto& region : emu->GetMemoryRegions())
        if (region.name == "Chip RAM" && region.hostPtr && region.amigaAddr == 0)
            chip = region.hostPtr;
    ASSERT_NE(chip, nullptr);
    const std::vector<uint8_t> vectors(chip, chip + 0x40);
    AmigaEmulator::CpuState before{};
    ASSERT_TRUE(emu->GetCpuState(before));
    ASSERT_EQ(emu->BeginCpuTest(), 1);
    std::vector<uint8_t> out;

    // MOVEQ #5,D0: the next two words come into the prefetch queue.
    CpuTestState s = Supervisor(0x1000, 0x7005, 0x4E71);
    s.d[0] = 0xFFFFFFFF;
    ASSERT_TRUE(emu->RunCpuTest(s, {{0x1004, 0x4E}, {0x1005, 0x75}}, {}, out));
    EXPECT_EQ(s.d[0], 5u);
    EXPECT_EQ(s.pc, 0x1002u);
    EXPECT_EQ(s.prefetch[0], 0x4E71);
    EXPECT_EQ(s.prefetch[1], 0x4E75);
    EXPECT_EQ(s.sr, 0x2700) << "N and Z clear";
    EXPECT_EQ(s.cycles, 4u);
    EXPECT_EQ(s.flags, 0u);

    // MOVE.W D1,(A0) at the top of the 16 MB space: the bytes land in the test memory.
    s = Supervisor(0x2000, 0x3081, 0x4E71);
    s.d[1] = 0x00001234;
    s.a[0] = 0x00FFFF00;
    ASSERT_TRUE(emu->RunCpuTest(s, {}, {0xFFFF00, 0xFFFF01}, out));
    ASSERT_EQ(out.size(), 2u);
    EXPECT_EQ(out[0], 0x12);
    EXPECT_EQ(out[1], 0x34);
    EXPECT_EQ(s.pc, 0x2002u);
    EXPECT_EQ(s.cycles, 8u);

    // The previous test's bytes are gone: each test starts on zeroed memory.
    s = Supervisor(0x2000, 0x3010, 0x4E71); // MOVE.W (A0),D0
    s.a[0] = 0x00FFFF00;
    s.d[0] = 0xFFFFFFFF;
    ASSERT_TRUE(emu->RunCpuTest(s, {}, {}, out));
    EXPECT_EQ(s.d[0], 0xFFFF0000u);

    // A word write to an odd address: an address error through vector 3.
    s = Supervisor(0x3000, 0x3081, 0x4E71);
    s.a[0] = 0x00005001;
    ASSERT_TRUE(emu->RunCpuTest(
        s, {{0x0C, 0x00}, {0x0D, 0x00}, {0x0E, 0x40}, {0x0F, 0x00}, {0x4000, 0x4E}, {0x4001, 0x71}},
        {}, out));
    EXPECT_EQ(s.pc, 0x4000u) << "the vector's handler";
    EXPECT_EQ(s.ssp, 0x8000u - 14) << "a 68000 group 0 frame is 14 bytes";
    EXPECT_EQ(s.sr & 0x2000, 0x2000);

    // RESET: recorded, the machine not reset.
    s = Supervisor(0x5000, 0x4E70, 0x4E71);
    ASSERT_TRUE(emu->RunCpuTest(s, {}, {}, out));
    EXPECT_EQ(s.flags & kCpuTestReset, kCpuTestReset);
    EXPECT_EQ(s.pc, 0x5002u);

    // No frame runs while the mode is on.
    emu->StepOneFrame(false);
    EXPECT_EQ(static_cast<uint32_t>(emu->GetTotalFrameCount()), frames);

    // Off again: the machine's registers are back, its own memory never saw the tests (the
    // address error test wrote its own vector 3 at $0C), and it runs on.
    emu->EndCpuTest();
    EXPECT_FALSE(emu->IsCpuTestOn());
    AmigaEmulator::CpuState after{};
    ASSERT_TRUE(emu->GetCpuState(after));
    EXPECT_EQ(after.pc, before.pc);
    EXPECT_EQ(after.sr, before.sr);
    for (int i = 0; i < 8; ++i) {
        EXPECT_EQ(after.d[i], before.d[i]) << "d" << i;
        EXPECT_EQ(after.a[i], before.a[i]) << "a" << i;
    }
    EXPECT_EQ(std::vector<uint8_t>(chip, chip + 0x40), vectors) << "chip RAM's vectors";
    for (int i = 0; i < 50; ++i)
        emu->StepOneFrame(false);
    EXPECT_EQ(static_cast<uint32_t>(emu->GetTotalFrameCount()), frames + 50);
    emu->UnloadCore();
}

TEST(CpuTestMode, RunsInstructionsAgainstTheTestMemory)
{
    const auto cores = Cores();
    if (cores.empty())
        GTEST_SKIP() << "no core in emulation/";
    for (const auto& [name, path] : cores) {
        SCOPED_TRACE(name);
        RunsInstructionsOn(path);
    }
}

TEST(CpuTestMode, OnlyThePrefetchTableCanBeTested)
{
    const auto cores = Cores();
    if (cores.empty())
        GTEST_SKIP() << "no core in emulation/";
    for (const auto& [name, path] : cores) {
        SCOPED_TRACE(name);
        auto emu = BootA500(path, "exact");
        if (!emu || !emu->HasCpuTestMode())
            continue;
        for (int i = 0; i < 5; ++i) // the WinUAE core builds its machine at the first run
            emu->StepOneFrame(false);
        EXPECT_EQ(emu->BeginCpuTest(), 0) << "the cycle-exact table waits for the chip bus";
        EXPECT_FALSE(emu->IsCpuTestOn());
        CpuTestState s;
        std::vector<uint8_t> out;
        EXPECT_FALSE(emu->RunCpuTest(s, {}, {}, out));
        emu->UnloadCore();
    }
}

} // namespace
