#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

namespace adm::core {

// The CPU conformance corpus (next-ten #6): single-instruction 68000 tests (SingleStepTests'
// 680x0 set: registers, the prefetch queue and RAM bytes before; the same after) run through the
// core's CPU test mode (core 1.133.0, patches/adm_cputest.inc), and a gate that fails a corpus
// file passing fewer tests than its stored baseline. Plain data and arithmetic: the runner
// (tests/cpu/CpuConformanceMain.cpp) does the files and the core.

struct CpuTestState // wire format of adm_cputest_state_t
{
    uint32_t d[8] = {};
    uint32_t a[7] = {};
    uint32_t usp = 0;
    uint32_t ssp = 0;
    uint32_t pc = 0; // the instruction's address before; the next one's after
    uint16_t sr = 0;
    uint16_t pad = 0;
    uint16_t prefetch[2] = {}; // IR, IRC
    uint32_t cycles = 0;       // out: 68000 clocks the opcode handler reports
    uint32_t flags = 0;        // out: CpuTestFlag
};
static_assert(sizeof(CpuTestState) == 88, "CpuTestState must match adm_cputest_state_t");

enum CpuTestFlag : uint32_t {
    kCpuTestHalted = 1, // the CPU halted (a double bus fault)
    kCpuTestReset = 2,  // the RESET instruction ran
    kCpuTestThrown = 4, // the handler threw a bus/address error to the run loop
};

struct CpuTestCase
{
    std::string name;
    CpuTestState initial;
    CpuTestState expected;
    std::vector<std::pair<uint32_t, uint8_t>> ramIn;
    std::vector<std::pair<uint32_t, uint8_t>> ramOut;
    uint32_t length = 0; // 68000 clocks, exception processing included
};

// One corpus file: a JSON array of tests. false with `error` on a malformed test.
bool ParseCpuTestFile(const nlohmann::json& tests, std::vector<CpuTestCase>& out,
                      std::string& error);

struct CpuTestOutcome
{
    bool passed = false;             // every register, the prefetch and every listed byte
    bool cyclesMatch = false;        // the handler's cycles equal the test's length
    std::vector<std::string> fields; // the fields that differ: "d3", "sr", "pc", "prefetch", "ram"
    std::string detail;              // "sr $2704 want $2700; ram $001234 $00 want $FF"
};

// What ran (the state after, and the bytes read back at the test's ramOut addresses, in order)
// against what the test expects.
CpuTestOutcome CompareCpuTest(const CpuTestCase& test, const CpuTestState& got,
                              const std::vector<uint8_t>& ramGot);

// One corpus file's results. `file` is its name without .json.gz ("ADD.b").
struct CpuFileResult
{
    std::string file;
    int tests = 0;
    int passed = 0;
    int cyclesMatched = 0;
    std::map<std::string, int> failedFields; // field -> failing tests
    std::vector<std::string> examples;       // the first few failures, "name: detail"
};

struct CpuBaselineEntry
{
    int tests = 0;
    int passed = 0;
};

struct CpuBaseline
{
    std::map<std::string, CpuBaselineEntry> files;
    std::string core; // the core's version when it was recorded
    std::string corpus;
};

bool ParseCpuBaseline(const nlohmann::json& j, CpuBaseline& out, std::string& error);
// The baseline from `results`, keeping entries of `previous` for files not run this time.
nlohmann::json CpuBaselineToJson(const std::vector<CpuFileResult>& results,
                                 const CpuBaseline& previous, const std::string& core,
                                 const std::string& corpus);

struct CpuGateVerdict
{
    bool ok = true;
    std::vector<std::string> regressed; // "ADD.b: 7990 of 8065 pass, the baseline 8000"
    std::vector<std::string> improved;
    std::vector<std::string> unknown; // files with no baseline entry
};

// A file regresses when it passes fewer tests than its baseline, or has a different number of
// tests (the corpus changed under it). A file with no entry is reported, and fails only with
// `strict`.
CpuGateVerdict JudgeCpuConformance(const std::vector<CpuFileResult>& results,
                                   const CpuBaseline& baseline, bool strict);

} // namespace adm::core
