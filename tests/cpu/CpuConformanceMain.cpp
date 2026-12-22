// peekaboo_cpu_conformance - the 68000 conformance corpus through the core's CPU test mode
// (next-ten #6, core 1.133.0; core/CpuConformance.h).
//
// Runs every file of SingleStepTests' 680x0 corpus (68000/v1/*.json.gz: one instruction per
// test, the registers, prefetch and RAM before and after) against PuAE's 68000 prefetch CPU
// table, and compares each file's passes with tests/cpu/baseline.json: a file passing fewer
// tests than its baseline fails the run. The corpus is not in the repository (it carries no
// licence); scripts/fetch_cpu_corpus.ps1 / .sh clone it, pinned, into external/680x0.
//
//   peekaboo_cpu_conformance [--root DIR] [--corpus DIR] [--system DIR] [--only A,B]
//                            [--record] [--strict] [--report FILE] [--examples N] [--core FILE]
//
// --core runs another core library than the system folder's PuAE (the WinUAE core, the finishing
// run's part D3), against the same baseline.
//
// Exit: 0 pass, 1 a file regressed, 2 a bad command line / baseline / corpus file, 3 skipped
// (no corpus, no core, no Kickstart) - ctest reports 3 as skipped.

#include "core/AmigaEmulator.h"
#include "core/CpuConformance.h"
#include "core/GzipUtils.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include <fmt/format.h>
#include <nlohmann/json.hpp>

namespace fs = std::filesystem;
using nlohmann::json;
using namespace adm::core;

namespace {

#if defined(_WIN32)
constexpr const char* kCoreName = "peekaboo_core.dll";
#elif defined(__APPLE__)
constexpr const char* kCoreName = "peekaboo_core.dylib";
#else
constexpr const char* kCoreName = "peekaboo_core.so";
#endif

constexpr const char* kCorpusPin = "SingleStepTests/680x0@e0d5ece9670205cc84a0101081837deb446f86a3";

struct Options
{
    fs::path root = fs::current_path();
    fs::path corpus;
    fs::path system;
    std::set<std::string> only;
    bool record = false;
    bool strict = false;
    fs::path report;
    int examples = 5;
    fs::path core; // empty: the system folder's PuAE
};

int Usage(const std::string& why)
{
    std::fprintf(stderr,
                 "%s\nusage: peekaboo_cpu_conformance [--root DIR] [--corpus DIR] [--system DIR] "
                 "[--only A,B] [--record] [--strict] [--report FILE] [--examples N] "
                 "[--core FILE]\n",
                 why.c_str());
    return 2;
}

bool ReadFile(const fs::path& p, std::vector<uint8_t>& out)
{
    std::ifstream in(p, std::ios::binary);
    if (!in)
        return false;
    out.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    return true;
}

std::string FileStem(const fs::path& p) // "ADD.b.json.gz" -> "ADD.b"
{
    std::string name = p.filename().string();
    const std::string ext = ".json.gz";
    if (name.size() > ext.size() && name.compare(name.size() - ext.size(), ext.size(), ext) == 0)
        name.resize(name.size() - ext.size());
    return name;
}

} // namespace

int main(int argc, char** argv)
{
    Options o;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto next = [&]() -> const char* { return i + 1 < argc ? argv[++i] : nullptr; };
        if (a == "--root") {
            const char* v = next();
            if (!v)
                return Usage("--root needs a folder");
            o.root = v;
        } else if (a == "--corpus") {
            const char* v = next();
            if (!v)
                return Usage("--corpus needs a folder");
            o.corpus = v;
        } else if (a == "--system") {
            const char* v = next();
            if (!v)
                return Usage("--system needs a folder");
            o.system = v;
        } else if (a == "--only") {
            const char* v = next();
            if (!v)
                return Usage("--only needs names");
            std::stringstream ss(v);
            for (std::string n; std::getline(ss, n, ',');)
                if (!n.empty())
                    o.only.insert(n);
        } else if (a == "--core") {
            const char* v = next();
            if (!v)
                return Usage("--core needs a library");
            o.core = v;
        } else if (a == "--record") {
            o.record = true;
        } else if (a == "--strict") {
            o.strict = true;
        } else if (a == "--report") {
            const char* v = next();
            if (!v)
                return Usage("--report needs a file");
            o.report = v;
        } else if (a == "--examples") {
            const char* v = next();
            if (!v)
                return Usage("--examples needs a number");
            o.examples = std::max(0, std::atoi(v));
        } else {
            return Usage("unknown option " + a);
        }
    }
    if (o.corpus.empty()) {
        if (const char* env = std::getenv("PEEKABOO_CPU_CORPUS"); env && *env)
            o.corpus = env;
        else
            o.corpus = o.root / "external" / "680x0" / "68000" / "v1";
    }
    if (o.system.empty())
        o.system = o.root / "emulation";

    std::vector<fs::path> files;
    std::error_code ec;
    if (fs::is_directory(o.corpus, ec))
        for (const auto& e : fs::directory_iterator(o.corpus, ec))
            if (e.is_regular_file() && e.path().filename().string().ends_with(".json.gz") &&
                (o.only.empty() || o.only.count(FileStem(e.path()))))
                files.push_back(e.path());
    std::sort(files.begin(), files.end());
    if (files.empty()) {
        std::printf("SKIP: no corpus at %s - fetch it with scripts/fetch_cpu_corpus.ps1 (or .sh), "
                    "or point PEEKABOO_CPU_CORPUS at 68000/v1\n",
                    o.corpus.string().c_str());
        return 3;
    }

    const fs::path baselinePath = o.root / "tests" / "cpu" / "baseline.json";
    CpuBaseline baseline;
    {
        std::ifstream in(baselinePath);
        if (in) {
            std::string error;
            json j;
            try {
                j = json::parse(in);
            } catch (const std::exception& e) {
                return Usage(fmt::format("{}: {}", baselinePath.string(), e.what()));
            }
            if (!ParseCpuBaseline(j, baseline, error))
                return Usage(fmt::format("{}: {}", baselinePath.string(), error));
        } else if (!o.record) {
            return Usage(
                fmt::format("no baseline at {}: run with --record first", baselinePath.string()));
        }
    }

    // A 68000 with the prefetch table: "compatible", not cycle-exact.
    const fs::path corePath = o.core.empty() ? o.system / kCoreName : o.core;
    if (!fs::is_regular_file(corePath)) {
        std::printf("SKIP: no core at %s\n", corePath.string().c_str());
        return 3;
    }
    auto emu = std::make_unique<adm::AmigaEmulator>(); // ~5 MB: not on the stack
    emu->SetMuted(true);
    emu->SetSystemDirectory(fs::absolute(o.system).string());
    if (!emu->SelectModelPreset(adm::AmigaModel::A500)) {
        std::printf("SKIP: the A500 preset needs its Kickstart in %s\n", o.system.string().c_str());
        return 3;
    }
    emu->SetUserVariable("puae_cpu_compatibility", "compatible");
    if (!emu->LoadCore(corePath.string()) || !emu->StartEmpty()) {
        std::printf("SKIP: the core would not start an A500\n");
        return 3;
    }
    for (int i = 0; i < 5; ++i)
        emu->StepOneFrame(false);
    const std::string coreVersion = emu->GetCoreVersion();
    if (!emu->HasCpuTestMode()) {
        std::printf("SKIP: core %s has no CPU test mode (1.133.0 or later)\n", coreVersion.c_str());
        return 3;
    }
    const int begun = emu->BeginCpuTest();
    if (begun != 1) {
        std::fprintf(stderr, "the CPU test mode would not start (%d)\n", begun);
        return 2;
    }

    const auto t0 = std::chrono::steady_clock::now();
    std::vector<CpuFileResult> results;
    int tests = 0, passed = 0, cycles = 0, halts = 0;
    std::vector<uint32_t> addrs;
    std::vector<uint8_t> ramGot;
    for (const auto& path : files) {
        std::vector<uint8_t> packed, raw;
        std::string error;
        if (!ReadFile(path, packed) || !gzip::Decompress(packed, size_t{512} << 20, raw, error)) {
            emu->EndCpuTest();
            return Usage(
                fmt::format("{}: {}", path.string(), error.empty() ? "unreadable" : error));
        }
        std::vector<CpuTestCase> cases;
        try {
            const json j = json::parse(raw.begin(), raw.end());
            if (!ParseCpuTestFile(j, cases, error)) {
                emu->EndCpuTest();
                return Usage(fmt::format("{}: {}", path.string(), error));
            }
        } catch (const std::exception& e) {
            emu->EndCpuTest();
            return Usage(fmt::format("{}: {}", path.string(), e.what()));
        }
        CpuFileResult r;
        r.file = FileStem(path);
        for (const auto& c : cases) {
            CpuTestState st = c.initial;
            addrs.clear();
            for (const auto& [addr, value] : c.ramOut)
                addrs.push_back(addr);
            if (!emu->RunCpuTest(st, c.ramIn, addrs, ramGot)) {
                emu->EndCpuTest();
                std::fprintf(stderr, "the CPU test mode stopped in %s\n", r.file.c_str());
                return 2;
            }
            const CpuTestOutcome out = CompareCpuTest(c, st, ramGot);
            ++r.tests;
            if (out.passed)
                ++r.passed;
            if (out.cyclesMatch)
                ++r.cyclesMatched;
            if (st.flags & kCpuTestHalted)
                ++halts;
            for (const auto& f : out.fields)
                ++r.failedFields[f];
            if (!out.passed && static_cast<int>(r.examples.size()) < o.examples)
                r.examples.push_back(c.name + ": " + out.detail);
        }
        tests += r.tests;
        passed += r.passed;
        cycles += r.cyclesMatched;
        std::printf("%-14s %5d tests %5d pass %6.2f%%  cycles %5d\n", r.file.c_str(), r.tests,
                    r.passed, r.tests ? 100.0 * r.passed / r.tests : 0.0, r.cyclesMatched);
        results.push_back(std::move(r));
    }
    emu->EndCpuTest();
    emu->UnloadCore();
    const double secs =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    std::printf("\n%d files, %d tests: %d pass (%.2f%%), cycles match %d (%.2f%%), %d halts, "
                "%.1f s; core %s\n",
                static_cast<int>(results.size()), tests, passed,
                tests ? 100.0 * passed / tests : 0.0, cycles, tests ? 100.0 * cycles / tests : 0.0,
                halts, secs, coreVersion.c_str());

    if (!o.report.empty()) {
        json rep = json::array();
        for (const auto& r : results) {
            json fields = json::object();
            for (const auto& [f, n] : r.failedFields)
                fields[f] = n;
            rep.push_back({{"file", r.file},
                           {"tests", r.tests},
                           {"passed", r.passed},
                           {"cyclesMatched", r.cyclesMatched},
                           {"failedFields", fields},
                           {"examples", r.examples}});
        }
        std::ofstream(o.report, std::ios::binary)
            << json{{"core", coreVersion}, {"corpus", kCorpusPin}, {"files", rep}}.dump(1);
    }

    if (o.record) {
        std::ofstream(baselinePath, std::ios::binary) // LF everywhere
            << CpuBaselineToJson(results, baseline, coreVersion, kCorpusPin).dump(1) << "\n";
        std::printf("recorded %s\n", baselinePath.string().c_str());
        return 0;
    }
    const CpuGateVerdict v = JudgeCpuConformance(results, baseline, o.strict);
    for (const auto& s : v.improved)
        std::printf("better: %s (record the baseline again to keep it)\n", s.c_str());
    for (const auto& s : v.unknown)
        std::printf("new: %s\n", s.c_str());
    for (const auto& s : v.regressed)
        std::printf("WORSE: %s\n", s.c_str());
    std::printf("%s\n", v.ok ? "PASS" : "FAIL");
    return v.ok ? 0 : 1;
}
