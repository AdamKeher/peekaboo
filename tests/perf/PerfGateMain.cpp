// peekaboo_perf_gate - the performance gate over peekaboo-headless --benchmark.
//
// Runs each benchmark of a fixed suite (tests/perf/suite.json) several times, flat out, takes
// the fastest run (or the median) and fails when that is slower than the stored baseline
// (tests/perf/baseline.json) by more than a threshold. --record measures the suite and writes
// the baseline instead. The arithmetic is core/PerfGate.h; this is the part that starts
// processes.
//
// Every run is its own peekaboo-headless process, so each starts from the same cold machine.
// peekaboo-headless never opens a sound device and keeps the machine muted (HeadlessHost),
// so a benchmark plays nothing through the speakers.
//
// Timing is a property of the machine it runs on, and of whatever else that machine is doing:
// the baseline in the repository was recorded on one computer, and the gate means something
// only there, or after --record on another. ctest runs it only when asked:
//
//   ctest --test-dir build/default -C perf -L perf --output-on-failure

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <fmt/core.h>
#include <nlohmann/json.hpp>

#include "core/Constants.h"
#include "core/PerfGate.h"
#include "core/Subprocess.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

namespace {

namespace fs = std::filesystem;
namespace perf = adm::core::perf;
using nlohmann::json;

void Usage()
{
    fmt::print(
        "Usage: peekaboo_perf_gate [options]\n\n"
        "Runs peekaboo-headless --benchmark over the suite, several times each, and fails when\n"
        "a benchmark is slower than the baseline by more than the threshold.\n\n"
        "  --root DIR        The repository: the suite's media paths are relative to it\n"
        "                    (default: the current directory).\n"
        "  --suite F         The suite (default ROOT/tests/perf/suite.json).\n"
        "  --baseline F      The baseline (default ROOT/tests/perf/baseline.json).\n"
        "  --headless EXE    peekaboo-headless (default: the one next to this program).\n"
        "  --runs N          Runs of each benchmark (default 5), taken in turn.\n"
        "  --threshold P     Fail a benchmark more than P percent slower (default: the\n"
        "                    baseline's, else 15).\n"
        "  --statistic S     best (the fastest run, the default) or median. A check uses the\n"
        "                    baseline's unless this is given.\n"
        "  --only A,B        Only these benchmarks.\n"
        "  --strict          A benchmark missing from the baseline, or measured differently\n"
        "                    there, fails instead of being passed over.\n"
        "  --timeout S       Give up on a run after S seconds (default 300).\n"
        "  --report F        Write the verdict as JSON.\n"
        "  --record          Measure the suite and write the baseline instead of checking it.\n"
        "  --force           Record even though other programs kept the computer busy.\n\n"
        "Exit status: 0 passed (or recorded), 1 a benchmark slower than the threshold or a run\n"
        "that failed, 2 a bad command line, suite or baseline, 3 inconclusive: slower, but other\n"
        "programs kept the computer busy (more than 10%) - or, with --record, not recorded for\n"
        "that reason.\n");
}

struct Options
{
    fs::path root;
    fs::path suite;
    fs::path baseline;
    fs::path headless;
    int runs = 5;
    double threshold = 0.0; // 0: the baseline's
    std::string statistic;  // empty: the baseline's, else best
    std::set<std::string> only;
    bool strict = false;
    int timeoutSeconds = 300;
    fs::path report;
    bool record = false;
    bool force = false;
};

// Other programs' share of the computer above which a measurement says more about them than
// about Peekaboo. Measured on a 24-thread Ryzen while the gate was written: other programs at
// ~60% took 34-41% off every benchmark, and even ~11% took 16-22% off a whole gate run.
constexpr double kBusyPercent = 10.0;

// The exit status of a verdict the load spoilt; ctest's SKIP_RETURN_CODE.
constexpr int kInconclusive = 3;

bool ParseOptions(int argc, char** argv, Options& o)
{
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        const bool hasValue = i + 1 < argc;
        auto number = [&](double& out, double min, double max) {
            char* end = nullptr;
            const double v = std::strtod(argv[++i], &end);
            if (end == argv[i] || *end != '\0' || !(v >= min && v <= max)) {
                fmt::print(stderr, "peekaboo_perf_gate: bad {} '{}'\n", arg, argv[i]);
                return false;
            }
            out = v;
            return true;
        };
        if (arg == "--root" && hasValue) {
            o.root = fs::u8path(argv[++i]);
        } else if (arg == "--suite" && hasValue) {
            o.suite = fs::u8path(argv[++i]);
        } else if (arg == "--baseline" && hasValue) {
            o.baseline = fs::u8path(argv[++i]);
        } else if (arg == "--headless" && hasValue) {
            o.headless = fs::u8path(argv[++i]);
        } else if (arg == "--runs" && hasValue) {
            double v = 0;
            if (!number(v, 1, 100))
                return false;
            o.runs = static_cast<int>(v);
        } else if (arg == "--threshold" && hasValue) {
            if (!number(o.threshold, 0.1, 99))
                return false;
        } else if (arg == "--timeout" && hasValue) {
            double v = 0;
            if (!number(v, 1, 86400))
                return false;
            o.timeoutSeconds = static_cast<int>(v);
        } else if (arg == "--statistic" && hasValue) {
            o.statistic = argv[++i];
            perf::Statistic s;
            if (!perf::ParseStatistic(o.statistic, s)) {
                fmt::print(stderr, "peekaboo_perf_gate: --statistic is best or median\n");
                return false;
            }
        } else if (arg == "--only" && hasValue) {
            std::stringstream names(argv[++i]);
            for (std::string name; std::getline(names, name, ',');)
                if (!name.empty())
                    o.only.insert(name);
        } else if (arg == "--strict") {
            o.strict = true;
        } else if (arg == "--report" && hasValue) {
            o.report = fs::u8path(argv[++i]);
        } else if (arg == "--record") {
            o.record = true;
        } else if (arg == "--force") {
            o.force = true;
        } else {
            fmt::print(stderr, "peekaboo_perf_gate: unknown or incomplete option '{}'\n", arg);
            return false;
        }
    }
    std::error_code ec;
    if (o.root.empty())
        o.root = fs::current_path(ec);
    if (o.suite.empty())
        o.suite = o.root / "tests" / "perf" / "suite.json";
    if (o.baseline.empty())
        o.baseline = o.root / "tests" / "perf" / "baseline.json";
    if (o.headless.empty()) {
#ifdef _WIN32
        const char* exe = "peekaboo-headless.exe";
#else
        const char* exe = "peekaboo-headless";
#endif
        const fs::path self = fs::absolute(fs::u8path(argv[0]), ec);
        o.headless = self.parent_path() / exe;
    }
    return true;
}

std::string Utf8(const fs::path& p)
{
    const std::u8string u = p.u8string();
    return std::string(u.begin(), u.end());
}

bool ReadFile(const fs::path& path, std::string& out)
{
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return false;
    out.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    return true;
}

bool WriteFile(const fs::path& path, const std::string& text)
{
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << text;
    return static_cast<bool>(out);
}

// The last few lines of the run's log, for a run that failed.
std::string LogTail(const fs::path& log, size_t lines)
{
    std::string text;
    if (!ReadFile(log, text))
        return {};
    std::vector<std::string> all;
    std::stringstream in(text);
    for (std::string line; std::getline(in, line);) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (!line.empty())
            all.push_back(line);
    }
    std::string tail;
    for (size_t i = all.size() > lines ? all.size() - lines : 0; i < all.size(); ++i)
        tail += "    " + all[i] + "\n";
    return tail;
}

// One run of one benchmark: peekaboo-headless in batch mode, its stdout JSON line read back.
bool RunOnce(const Options& o, const perf::Suite& suite, const perf::Benchmark& b,
             const fs::path& log, double& fps, std::string& core, std::string& error)
{
    std::vector<std::string> args{Utf8(o.headless), "--benchmark"};
    args.insert(args.end(), {"--model", b.model, "--frames", std::to_string(b.frames)});
    args.insert(args.end(), suite.args.begin(), suite.args.end());
    args.insert(args.end(), b.args.begin(), b.args.end());
    if (!b.media.empty())
        args.push_back(Utf8(o.root / fs::u8path(b.media)));

    adm::core::Subprocess child;
    adm::core::SubprocessOptions options;
    // The log goes to stderr; stdout is the one JSON line.
    options.stderrFile = log;

    // A run that hangs is cancelled, which ends peekaboo-headless and anything it started.
    std::mutex mutex;
    std::condition_variable done;
    bool finished = false;
    bool timedOut = false;
    std::thread watchdog([&]() {
        std::unique_lock<std::mutex> lock(mutex);
        if (!done.wait_for(lock, std::chrono::seconds(o.timeoutSeconds),
                           [&]() { return finished; })) {
            timedOut = true;
            child.Cancel();
        }
    });
    std::string line;
    const int status = child.Run(
        args,
        [&](const std::string& text) {
            if (!text.empty() && text.front() == '{')
                line = text;
        },
        options);
    {
        std::lock_guard<std::mutex> lock(mutex);
        finished = true;
    }
    done.notify_all();
    watchdog.join();

    if (timedOut) {
        error = fmt::format("timed out after {} s", o.timeoutSeconds);
        return false;
    }
    if (status < 0) {
        error = "could not start " + Utf8(o.headless);
        return false;
    }
    if (perf::ReadBenchmarkLine(line, fps, core, error))
        return true;
    if (const std::string tail = LogTail(log, 6); !tail.empty())
        error += fmt::format(" (exit {}); the log ends:\n{}", status, tail);
    return false;
}

// UTC date, YYYY-MM-DD.
std::string Today()
{
    const std::time_t now = std::time(nullptr);
    std::tm tm{};
#ifdef _WIN32
    gmtime_s(&tm, &now);
#else
    gmtime_r(&now, &tm);
#endif
    char text[16];
    std::strftime(text, sizeof text, "%Y-%m-%d", &tm);
    return text;
}

// Where a baseline was measured, with nothing that names the computer or its user.
json Provenance(int runs, const std::string& core)
{
#if defined(_WIN32)
    const char* os = "windows";
#elif defined(__APPLE__)
    const char* os = "macos";
#elif defined(__linux__)
    const char* os = "linux";
#else
    const char* os = "other";
#endif
#if defined(__x86_64__) || defined(_M_X64)
    const char* arch = "x86_64";
#elif defined(__aarch64__) || defined(_M_ARM64)
    const char* arch = "arm64";
#else
    const char* arch = "other";
#endif
    return {{"date", Today()}, {"peekaboo", std::string(adm::core::constants::AppVersion)},
            {"core", core},    {"os", os},
            {"arch", arch},    {"threads", std::thread::hardware_concurrency()},
            {"runs", runs}};
}

// The whole computer's processor time so far, busy and in all; between two readings,
// busy / all is how busy it was. Not read on macOS (ok stays false).
struct CpuTimes
{
    uint64_t busy = 0;
    uint64_t all = 0;
    bool ok = false;
};

CpuTimes ReadCpuTimes()
{
    CpuTimes t;
#ifdef _WIN32
    FILETIME idle, kernel, user;
    if (GetSystemTimes(&idle, &kernel, &user)) {
        auto ticks = [](const FILETIME& f) {
            return (static_cast<uint64_t>(f.dwHighDateTime) << 32) | f.dwLowDateTime;
        };
        t.all = ticks(kernel) + ticks(user); // kernel time counts the idle time too
        t.busy = t.all - ticks(idle);
        t.ok = true;
    }
#elif defined(__linux__)
    // cpu  user nice system idle iowait irq softirq steal ...
    std::ifstream in("/proc/stat");
    std::string label;
    uint64_t v[8] = {};
    if (in >> label && label == "cpu") {
        for (auto& x : v)
            in >> x;
        for (auto x : v)
            t.all += x;
        t.busy = t.all - v[3] - v[4];
        t.ok = static_cast<bool>(in);
    }
#endif
    return t;
}

// How much of the computer other programs used between two readings, in percent: the busy
// share less this gate's own, one thread at a time. -1 where it cannot be read.
double OtherLoad(const CpuTimes& from, const CpuTimes& to)
{
    if (!from.ok || !to.ok || to.all <= from.all)
        return -1.0;
    const double busy =
        100.0 * static_cast<double>(to.busy - from.busy) / static_cast<double>(to.all - from.all);
    const unsigned threads = std::max(1u, std::thread::hardware_concurrency());
    return std::max(0.0, busy - 100.0 / threads);
}

// How far apart one benchmark's runs were: the noise the threshold has to clear.
void PrintSpread(const perf::Suite& suite, const std::map<std::string, perf::Measurement>& m)
{
    std::string rows;
    for (const auto& b : suite.benchmarks) {
        const auto it = m.find(b.name);
        if (it == m.end() || it->second.fps.size() < 2)
            continue;
        const auto& fps = it->second.fps;
        const double lo = *std::min_element(fps.begin(), fps.end());
        const double hi = *std::max_element(fps.begin(), fps.end());
        rows +=
            fmt::format("{:<18} {:>8.1f} {:>8.1f} {:>8.1f} {:>7.1f}%\n", b.name, lo,
                        perf::Summarise(fps, perf::Statistic::Median), hi, (hi - lo) / hi * 100.0);
    }
    if (!rows.empty())
        fmt::print("\n{:<18} {:>8} {:>8} {:>8} {:>8}\n{}", "spread", "slowest", "median", "fastest",
                   "range", rows);
}

} // namespace

int main(int argc, char** argv)
{
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "-h" || arg == "--help" || arg == "/?") {
            Usage();
            return 0;
        }
    }
    Options o;
    if (!ParseOptions(argc, argv, o))
        return 2;

    // The suite.
    perf::Suite suite;
    {
        std::string text, error;
        if (!ReadFile(o.suite, text)) {
            fmt::print(stderr, "peekaboo_perf_gate: cannot read the suite {}\n", Utf8(o.suite));
            return 2;
        }
        const json j = json::parse(text, nullptr, /*allow_exceptions=*/false);
        if (j.is_discarded() || !perf::ParseSuite(j, suite, error)) {
            fmt::print(stderr, "peekaboo_perf_gate: {}: {}\n", Utf8(o.suite),
                       j.is_discarded() ? "not valid JSON" : error);
            return 2;
        }
    }
    // Recording some of the suite keeps the baseline's entries for the rest.
    const perf::Suite wholeSuite = suite;
    if (!o.only.empty()) {
        std::vector<perf::Benchmark> kept;
        for (auto& b : suite.benchmarks)
            if (o.only.count(b.name))
                kept.push_back(std::move(b));
        if (kept.size() != o.only.size()) {
            fmt::print(stderr, "peekaboo_perf_gate: --only names a benchmark the suite has not\n");
            return 2;
        }
        suite.benchmarks = std::move(kept);
    }

    // The baseline: needed to check, kept for what is not measured when recording.
    perf::Baseline baseline;
    bool haveBaseline = false;
    {
        std::string text, error;
        if (ReadFile(o.baseline, text)) {
            haveBaseline = perf::ParseBaselineText(text, baseline, error);
            if (!haveBaseline && !o.record) {
                fmt::print(stderr, "peekaboo_perf_gate: {}: {}\n", Utf8(o.baseline), error);
                return 2;
            }
            if (!haveBaseline)
                fmt::print("note: the old baseline is unreadable ({}); recording a new one\n",
                           error);
        } else if (!o.record) {
            fmt::print(stderr, "peekaboo_perf_gate: no baseline at {} - record one with --record\n",
                       Utf8(o.baseline));
            return 2;
        }
    }
    perf::Statistic statistic = haveBaseline ? baseline.statistic : perf::Statistic::Best;
    if (!o.statistic.empty())
        perf::ParseStatistic(o.statistic, statistic);
    const double threshold =
        o.threshold > 0 ? o.threshold : (haveBaseline ? baseline.thresholdPercent : 15.0);
    if (!o.record && haveBaseline && statistic != baseline.statistic)
        fmt::print("note: the baseline holds the {} run; comparing the {} with it\n",
                   perf::StatisticName(baseline.statistic), perf::StatisticName(statistic));

    std::error_code ec;
    if (!fs::exists(o.headless, ec)) {
        fmt::print(stderr, "peekaboo_perf_gate: no peekaboo-headless at {} (--headless)\n",
                   Utf8(o.headless));
        return 2;
    }

    // Which benchmarks run: an optional one whose media is not here is skipped.
    std::map<std::string, perf::Measurement> measured;
    std::vector<const perf::Benchmark*> toRun;
    for (const auto& b : suite.benchmarks) {
        auto& m = measured[b.name];
        if (!b.media.empty() && !fs::exists(o.root / fs::u8path(b.media), ec)) {
            if (b.optional)
                m.skipped = b.media + " is not here";
            else
                m.error = b.media + " is missing";
            continue;
        }
        toRun.push_back(&b);
    }

    const fs::path log = fs::temp_directory_path(ec) /
                         fmt::format("peekaboo_perf_gate_{}.log",
                                     std::chrono::steady_clock::now().time_since_epoch().count());
    fmt::print("peekaboo_perf_gate: {} benchmark(s), {} run(s) each, {} of the runs; {}\n",
               toRun.size(), o.runs, perf::StatisticName(statistic),
               o.record ? "recording the baseline" : fmt::format("threshold {:g}%", threshold));
    std::fflush(stdout);

    // In turns - every benchmark once, then again - so that a spell of something else running
    // slows one run of each rather than every run of one.
    std::string core;
    const CpuTimes loadFrom = ReadCpuTimes();
    for (int round = 1; round <= o.runs; ++round) {
        for (const auto* b : toRun) {
            auto& m = measured[b->name];
            if (!m.error.empty())
                continue;
            double fps = 0;
            std::string runCore, error;
            if (RunOnce(o, suite, *b, log, fps, runCore, error)) {
                m.fps.push_back(fps);
                if (core.empty())
                    core = runCore;
                fmt::print("  [{}/{}] {:<18} {:8.1f} fps\n", round, o.runs, b->name, fps);
            } else {
                m.error = error;
                fmt::print("  [{}/{}] {:<18} failed: {}\n", round, o.runs, b->name, error);
            }
            std::fflush(stdout);
        }
    }
    const double otherLoad = OtherLoad(loadFrom, ReadCpuTimes());
    fs::remove(log, ec);
    PrintSpread(suite, measured);
    if (otherLoad >= 0)
        fmt::print("\nother programs used {:.0f}% of the computer while the gate ran\n", otherLoad);
    const bool busy = otherLoad > kBusyPercent;

    if (o.record) {
        for (const auto& [name, m] : measured)
            if (!m.error.empty()) {
                fmt::print(stderr, "peekaboo_perf_gate: {} failed; the baseline is unchanged\n",
                           name);
                return 1;
            }
        if (busy && !o.force) {
            fmt::print(stderr,
                       "peekaboo_perf_gate: other programs kept the computer {:.0f}% busy, so "
                       "these numbers are too slow to hold Peekaboo to; the baseline is "
                       "unchanged. Record on a quiet computer, or pass --force.\n",
                       otherLoad);
            return kInconclusive;
        }
        json provenance = Provenance(o.runs, core);
        if (otherLoad >= 0)
            provenance["otherLoadPercent"] = static_cast<int>(otherLoad + 0.5);
        const perf::Baseline fresh =
            perf::Record(wholeSuite, measured, statistic, threshold,
                         haveBaseline ? &baseline : nullptr, std::move(provenance));
        if (!WriteFile(o.baseline, perf::BaselineToJson(fresh).dump(2) + "\n")) {
            fmt::print(stderr, "peekaboo_perf_gate: cannot write {}\n", Utf8(o.baseline));
            return 1;
        }
        fmt::print("\nrecorded {} benchmark(s) in {}\n", fresh.entries.size(), Utf8(o.baseline));
        for (const auto& [name, m] : measured)
            if (!m.skipped.empty())
                fmt::print("  {} skipped ({}){}\n", name, m.skipped,
                           fresh.entries.count(name) ? ": its old entry is kept" : "");
        return 0;
    }

    perf::GateOptions gate;
    gate.thresholdPercent = threshold;
    gate.statistic = statistic;
    gate.strict = o.strict;
    // With --only, the rest of the baseline is not news.
    if (!o.only.empty())
        for (auto it = baseline.entries.begin(); it != baseline.entries.end();)
            it = o.only.count(it->first) ? std::next(it) : baseline.entries.erase(it);
    const perf::Report report = perf::Evaluate(suite, baseline, measured, gate);
    fmt::print("\n{}", perf::FormatReport(report, threshold));
    fmt::print("baseline: {}\n", baseline.recorded.dump());
    if (!core.empty())
        fmt::print("this run: core {}\n", core);
    // Slower while the computer was busy says nothing either way; a run that did not finish, or
    // a stale baseline under --strict, is not the load's doing and still fails.
    const bool onlySlower =
        std::all_of(report.results.begin(), report.results.end(), [](const perf::Result& r) {
            return !r.fails || r.verdict == perf::Verdict::Slower;
        });
    const bool inconclusive = !report.Passed() && busy && onlySlower;
    if (inconclusive)
        fmt::print("INCONCLUSIVE: other programs kept the computer {:.0f}% busy while the gate "
                   "ran, and that alone slows every benchmark down by up to 40%. Run the gate "
                   "again on a quiet computer.\n",
                   otherLoad);
    else if (!report.Passed())
        fmt::print("Anything else running - a build, another emulator - slows every benchmark "
                   "down. Run the gate again on a quiet computer before looking for a "
                   "regression.\n");
    json verdict = perf::ReportToJson(report, threshold);
    if (otherLoad >= 0)
        verdict["otherLoadPercent"] = otherLoad;
    verdict["inconclusive"] = inconclusive;
    if (!o.report.empty() && !WriteFile(o.report, verdict.dump(2) + "\n"))
        fmt::print(stderr, "peekaboo_perf_gate: cannot write {}\n", Utf8(o.report));
    return report.Passed() ? 0 : inconclusive ? kInconclusive : 1;
}
