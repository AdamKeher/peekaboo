#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

// The performance gate's arithmetic: what the suite asks for, what the baseline holds, and the
// verdict on a set of measurements. No process is started here - peekaboo_perf_gate
// (tests/perf/PerfGateMain.cpp) runs peekaboo-headless --benchmark and hands the frames a second
// it read to Evaluate() or Record().
//
// The suite (tests/perf/suite.json) names the runs: a machine preset, what it boots, how many
// frames. The baseline (tests/perf/baseline.json) holds one number a run - emulated frames a
// second, the best or the median of several runs - and the threshold a slowdown must pass to
// fail the gate.

namespace adm::core::perf {

// One run of the suite: peekaboo-headless --model <model> --frames <frames> [args] [media].
struct Benchmark
{
    std::string name;
    std::string model;
    std::string media; // relative to the repository root; empty: no disk
    uint64_t frames = 0;
    // Media that is not in the repository (a demo that is not ours to publish): the run is
    // skipped, not failed, where the file is missing.
    bool optional = false;
    std::vector<std::string> args; // further peekaboo-headless options for this run
};

struct Suite
{
    std::vector<Benchmark> benchmarks;
    std::vector<std::string> args; // peekaboo-headless options for every run
};

// How the runs of one benchmark become its one number. Another process only ever slows a run
// down, so the fastest run is the closest to the machine's own speed; the median is there for a
// machine where the fastest run is itself a fluke.
enum class Statistic { Best, Median };

const char* StatisticName(Statistic s);
bool ParseStatistic(const std::string& text, Statistic& out);
// The statistic of `samples`; 0 when there are none.
double Summarise(std::vector<double> samples, Statistic s);

struct BaselineEntry
{
    double fps = 0.0;
    // What was measured, so that a changed suite is not held against another run's number.
    std::string model;
    std::string media;
    uint64_t frames = 0;
};

struct Baseline
{
    static constexpr int kVersion = 1;
    Statistic statistic = Statistic::Best;
    double thresholdPercent = 15.0; // a slowdown past this fails
    std::map<std::string, BaselineEntry> entries;
    // Where the numbers came from: date, versions, OS, CPU architecture, threads. Free-form,
    // shown when the gate fails; never a host or a user name.
    nlohmann::json recorded = nlohmann::json::object();
};

// False with `error` set on anything that is not a well-formed file of its kind.
bool ParseSuite(const nlohmann::json& j, Suite& out, std::string& error);
bool ParseBaseline(const nlohmann::json& j, Baseline& out, std::string& error);
bool ParseBaselineText(const std::string& text, Baseline& out, std::string& error);
nlohmann::json BaselineToJson(const Baseline& b);

// The frames a second from one line of peekaboo-headless batch output (its stdout JSON), and
// the core version it reports. False with `error` set when the run failed or said nothing.
bool ReadBenchmarkLine(const std::string& line, double& fps, std::string& core, std::string& error);

// What the gate learnt of one benchmark.
struct Measurement
{
    std::vector<double> fps; // one a run that finished
    std::string error;       // a run that failed: the gate fails
    std::string skipped;     // why it was not run (optional media missing)
};

enum class Verdict {
    Pass,       // within the threshold
    Faster,     // faster than the threshold: passes; the baseline may want recording again
    Slower,     // slower than the threshold: fails
    Failed,     // a run did not finish: fails
    NoBaseline, // not in the baseline: not compared
    Stale,      // the baseline measured something else (model, media or frames changed)
    Skipped     // not run
};

const char* VerdictName(Verdict v);

struct Result
{
    std::string name;
    Verdict verdict = Verdict::Pass;
    bool fails = false;
    double baselineFps = 0.0;
    double fps = 0.0;    // the statistic of the samples
    double change = 0.0; // fps / baselineFps - 1: -0.2 is 20% slower
    std::vector<double> samples;
    std::string note;
};

struct GateOptions
{
    double thresholdPercent = 15.0;
    Statistic statistic = Statistic::Best;
    // A benchmark not in the baseline, or measured differently there, fails instead of being
    // passed over.
    bool strict = false;
};

struct Report
{
    std::vector<Result> results;
    std::vector<std::string> notes;
    bool Passed() const;
};

// Each benchmark of the suite against the baseline. A suite benchmark with no measurement at all
// counts as skipped.
Report Evaluate(const Suite& suite, const Baseline& baseline,
                const std::map<std::string, Measurement>& measured, const GateOptions& options);

// A new baseline from the measurements. A benchmark that was not measured keeps its entry from
// `previous` (when there is one and it still describes the same run).
Baseline Record(const Suite& suite, const std::map<std::string, Measurement>& measured,
                Statistic statistic, double thresholdPercent, const Baseline* previous,
                nlohmann::json recorded);

std::string FormatReport(const Report& report, double thresholdPercent);
nlohmann::json ReportToJson(const Report& report, double thresholdPercent);

} // namespace adm::core::perf
