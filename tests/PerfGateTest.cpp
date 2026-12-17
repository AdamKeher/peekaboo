#include <gtest/gtest.h>

#include <map>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "../src/core/PerfGate.h"

using namespace adm::core::perf;
using nlohmann::json;

namespace {

Suite TwoBenchmarks()
{
    Suite s;
    s.benchmarks.push_back({"a500-boot", "A500", "", 1000, false, {}});
    s.benchmarks.push_back({"a1200-boot", "A1200", "", 500, false, {}});
    return s;
}

Baseline BaselineOf(double a500, double a1200)
{
    Baseline b;
    b.entries["a500-boot"] = {a500, "A500", "", 1000};
    b.entries["a1200-boot"] = {a1200, "A1200", "", 500};
    return b;
}

// A benchmark whose runs all finished, at these frames a second.
Measurement Runs(std::vector<double> fps)
{
    Measurement m;
    m.fps = std::move(fps);
    return m;
}

GateOptions Threshold(double percent, bool strict = false)
{
    GateOptions o;
    o.thresholdPercent = percent;
    o.strict = strict;
    return o;
}

const Result& Find(const Report& r, const std::string& name)
{
    for (const auto& e : r.results)
        if (e.name == name)
            return e;
    static Result none;
    ADD_FAILURE() << "no result for " << name;
    return none;
}

} // namespace

TEST(PerfGate, SummariseBestIsTheFastestRun)
{
    EXPECT_DOUBLE_EQ(Summarise({300, 320, 310}, Statistic::Best), 320.0);
    EXPECT_DOUBLE_EQ(Summarise({}, Statistic::Best), 0.0);
}

TEST(PerfGate, SummariseMedianOddAndEven)
{
    EXPECT_DOUBLE_EQ(Summarise({300, 100, 200}, Statistic::Median), 200.0);
    EXPECT_DOUBLE_EQ(Summarise({400, 100, 300, 200}, Statistic::Median), 250.0);
    EXPECT_DOUBLE_EQ(Summarise({}, Statistic::Median), 0.0);
}

TEST(PerfGate, StatisticNamesRoundTrip)
{
    Statistic s = Statistic::Best;
    EXPECT_TRUE(ParseStatistic("median", s));
    EXPECT_EQ(s, Statistic::Median);
    EXPECT_TRUE(ParseStatistic(StatisticName(Statistic::Best), s));
    EXPECT_EQ(s, Statistic::Best);
    EXPECT_FALSE(ParseStatistic("mean", s));
}

TEST(PerfGate, WithinTheThresholdPasses)
{
    // 10% slower against a 15% threshold.
    const auto report =
        Evaluate(TwoBenchmarks(), BaselineOf(300, 150),
                 {{"a500-boot", Runs({270})}, {"a1200-boot", Runs({150})}}, Threshold(15));
    EXPECT_TRUE(report.Passed());
    EXPECT_EQ(Find(report, "a500-boot").verdict, Verdict::Pass);
    EXPECT_NEAR(Find(report, "a500-boot").change, -0.10, 1e-9);
}

TEST(PerfGate, SlowerThanTheThresholdFails)
{
    // 20% slower against a 15% threshold; the other benchmark is fine.
    const auto report =
        Evaluate(TwoBenchmarks(), BaselineOf(300, 150),
                 {{"a500-boot", Runs({240})}, {"a1200-boot", Runs({151})}}, Threshold(15));
    EXPECT_FALSE(report.Passed());
    EXPECT_EQ(Find(report, "a500-boot").verdict, Verdict::Slower);
    EXPECT_TRUE(Find(report, "a500-boot").fails);
    EXPECT_FALSE(Find(report, "a1200-boot").fails);
    // The same numbers pass a looser gate.
    EXPECT_TRUE(Evaluate(TwoBenchmarks(), BaselineOf(300, 150),
                         {{"a500-boot", Runs({240})}, {"a1200-boot", Runs({151})}}, Threshold(25))
                    .Passed());
}

TEST(PerfGate, ExactlyAtTheThresholdPasses)
{
    // "More than the threshold" fails: 25% of 400 is exactly 100.
    const auto report =
        Evaluate(TwoBenchmarks(), BaselineOf(400, 200),
                 {{"a500-boot", Runs({300})}, {"a1200-boot", Runs({200})}}, Threshold(25));
    EXPECT_TRUE(report.Passed());
    EXPECT_EQ(Find(report, "a500-boot").verdict, Verdict::Pass);
}

TEST(PerfGate, TheStatisticChoosesFromTheRuns)
{
    // One run held up by something else: the fastest is within the threshold, the median not.
    const std::map<std::string, Measurement> runs{{"a500-boot", Runs({200, 290, 210})},
                                                  {"a1200-boot", Runs({150, 150, 150})}};
    GateOptions best = Threshold(15);
    EXPECT_TRUE(Evaluate(TwoBenchmarks(), BaselineOf(300, 150), runs, best).Passed());
    GateOptions median = Threshold(15);
    median.statistic = Statistic::Median;
    const auto report = Evaluate(TwoBenchmarks(), BaselineOf(300, 150), runs, median);
    EXPECT_FALSE(report.Passed());
    EXPECT_DOUBLE_EQ(Find(report, "a500-boot").fps, 210.0);
}

TEST(PerfGate, FasterThanTheThresholdPassesWithANote)
{
    const auto report =
        Evaluate(TwoBenchmarks(), BaselineOf(300, 150),
                 {{"a500-boot", Runs({400})}, {"a1200-boot", Runs({150})}}, Threshold(15));
    EXPECT_TRUE(report.Passed());
    EXPECT_EQ(Find(report, "a500-boot").verdict, Verdict::Faster);
    EXPECT_FALSE(Find(report, "a500-boot").note.empty());
}

TEST(PerfGate, AFailedRunFailsTheGate)
{
    Measurement broken;
    broken.fps = {320, 330};
    broken.error = "peekaboo-headless ended with status 1: the emulator did not start";
    const auto report =
        Evaluate(TwoBenchmarks(), BaselineOf(300, 150),
                 {{"a500-boot", broken}, {"a1200-boot", Runs({150})}}, Threshold(15));
    EXPECT_FALSE(report.Passed());
    EXPECT_EQ(Find(report, "a500-boot").verdict, Verdict::Failed);
}

TEST(PerfGate, MissingBaselineEntryIsNotComparedUnlessStrict)
{
    Baseline b = BaselineOf(300, 150);
    b.entries.erase("a1200-boot");
    const std::map<std::string, Measurement> runs{{"a500-boot", Runs({300})},
                                                  {"a1200-boot", Runs({10})}};
    const auto report = Evaluate(TwoBenchmarks(), b, runs, Threshold(15));
    EXPECT_TRUE(report.Passed());
    EXPECT_EQ(Find(report, "a1200-boot").verdict, Verdict::NoBaseline);
    EXPECT_FALSE(Evaluate(TwoBenchmarks(), b, runs, Threshold(15, /*strict=*/true)).Passed());
}

TEST(PerfGate, ABaselineOfAnotherRunIsStale)
{
    // The suite now runs 1000 frames on the A500; the baseline measured 500.
    Baseline b = BaselineOf(300, 150);
    b.entries["a500-boot"].frames = 500;
    const std::map<std::string, Measurement> runs{{"a500-boot", Runs({100})},
                                                  {"a1200-boot", Runs({150})}};
    const auto report = Evaluate(TwoBenchmarks(), b, runs, Threshold(15));
    EXPECT_TRUE(report.Passed());
    EXPECT_EQ(Find(report, "a500-boot").verdict, Verdict::Stale);
    EXPECT_NE(Find(report, "a500-boot").note.find("500 frames"), std::string::npos);
    EXPECT_FALSE(Evaluate(TwoBenchmarks(), b, runs, Threshold(15, /*strict=*/true)).Passed());
}

TEST(PerfGate, SkippedAndUnmeasuredBenchmarksPass)
{
    Measurement skipped;
    skipped.skipped = "tests/smoke/fixtures/local/demo.adf is not here";
    const auto report =
        Evaluate(TwoBenchmarks(), BaselineOf(300, 150), {{"a500-boot", skipped}}, Threshold(15));
    EXPECT_TRUE(report.Passed());
    EXPECT_EQ(Find(report, "a500-boot").verdict, Verdict::Skipped);
    EXPECT_EQ(Find(report, "a1200-boot").verdict, Verdict::Skipped);
}

TEST(PerfGate, BaselineEntriesOutsideTheSuiteAreNoted)
{
    Baseline b = BaselineOf(300, 150);
    b.entries["retired"] = {100, "A4040", "", 200};
    const auto report =
        Evaluate(TwoBenchmarks(), b, {{"a500-boot", Runs({300})}, {"a1200-boot", Runs({150})}},
                 Threshold(15));
    EXPECT_TRUE(report.Passed());
    ASSERT_EQ(report.notes.size(), 1u);
    EXPECT_NE(report.notes[0].find("retired"), std::string::npos);
}

TEST(PerfGate, BaselineRoundTrips)
{
    Baseline b = BaselineOf(312.345, 150);
    b.entries["a500-boot"].media = "tests/amiga_validation/fixtures/peekaboo_validation.adf";
    b.statistic = Statistic::Median;
    b.thresholdPercent = 20;
    b.recorded = {{"os", "windows"}, {"runs", 5}};
    Baseline back;
    std::string error;
    ASSERT_TRUE(ParseBaseline(BaselineToJson(b), back, error)) << error;
    EXPECT_EQ(back.statistic, Statistic::Median);
    EXPECT_DOUBLE_EQ(back.thresholdPercent, 20.0);
    EXPECT_DOUBLE_EQ(back.entries.at("a500-boot").fps, 312.3); // a tenth of a frame
    EXPECT_EQ(back.entries.at("a500-boot").media, b.entries["a500-boot"].media);
    EXPECT_EQ(back.entries.at("a1200-boot").frames, 500u);
    EXPECT_EQ(back.recorded.value("os", ""), "windows");
}

TEST(PerfGate, MalformedBaselinesAreRefused)
{
    Baseline b;
    std::string error;
    EXPECT_FALSE(ParseBaselineText("{ \"version\": 1, ", b, error));
    EXPECT_FALSE(error.empty());
    EXPECT_FALSE(ParseBaselineText("[1, 2]", b, error));

    const json good = BaselineToJson(BaselineOf(300, 150));
    ASSERT_TRUE(ParseBaseline(good, b, error)) << error;

    auto broken = [&](auto&& edit) {
        json j = good;
        edit(j);
        Baseline out;
        std::string why;
        const bool ok = ParseBaseline(j, out, why);
        EXPECT_FALSE(why.empty() && !ok);
        return ok;
    };
    EXPECT_FALSE(broken([](json& j) { j["version"] = 2; }));
    EXPECT_FALSE(broken([](json& j) { j.erase("version"); }));
    EXPECT_FALSE(broken([](json& j) { j["statistic"] = "mean"; }));
    EXPECT_FALSE(broken([](json& j) { j["thresholdPercent"] = 0; }));
    EXPECT_FALSE(broken([](json& j) { j["thresholdPercent"] = "15"; }));
    EXPECT_FALSE(broken([](json& j) { j.erase("benchmarks"); }));
    EXPECT_FALSE(broken([](json& j) { j["benchmarks"] = json::array(); }));
    EXPECT_FALSE(broken([](json& j) { j["benchmarks"]["a500-boot"]["fps"] = -1; }));
    EXPECT_FALSE(broken([](json& j) { j["benchmarks"]["a500-boot"]["fps"] = "fast"; }));
    EXPECT_FALSE(broken([](json& j) { j["benchmarks"]["a500-boot"].erase("frames"); }));
    EXPECT_FALSE(broken([](json& j) { j["benchmarks"]["a500-boot"].erase("model"); }));
    EXPECT_FALSE(broken([](json& j) { j["benchmarks"]["a500-boot"] = 300; }));
    EXPECT_FALSE(broken([](json& j) { j["recorded"] = "today"; }));
    // What may be left out.
    EXPECT_TRUE(broken([](json& j) { j.erase("statistic"); }));
    EXPECT_TRUE(broken([](json& j) { j.erase("recorded"); }));
    EXPECT_TRUE(broken([](json& j) { j["benchmarks"] = json::object(); }));
}

TEST(PerfGate, SuiteParses)
{
    const json j = json::parse(R"({
        "args": ["--rtc", "2026-01-01"],
        "benchmarks": [
            {"name": "a500-boot", "model": "A500", "frames": 1000},
            {"name": "demo", "model": "A500", "frames": 2000,
             "media": "tests/smoke/fixtures/local/demo.adf", "optional": true,
             "args": ["--black-palette"]}
        ]})");
    Suite s;
    std::string error;
    ASSERT_TRUE(ParseSuite(j, s, error)) << error;
    ASSERT_EQ(s.benchmarks.size(), 2u);
    EXPECT_EQ(s.args, (std::vector<std::string>{"--rtc", "2026-01-01"}));
    EXPECT_EQ(s.benchmarks[0].media, "");
    EXPECT_FALSE(s.benchmarks[0].optional);
    EXPECT_TRUE(s.benchmarks[1].optional);
    EXPECT_EQ(s.benchmarks[1].args, (std::vector<std::string>{"--black-palette"}));
}

TEST(PerfGate, MalformedSuitesAreRefused)
{
    auto refused = [](const char* text) {
        Suite s;
        std::string error;
        const bool ok = ParseSuite(json::parse(text), s, error);
        EXPECT_TRUE(ok || !error.empty());
        return !ok;
    };
    EXPECT_TRUE(refused(R"([])"));
    EXPECT_TRUE(refused(R"({"benchmarks": []})"));
    EXPECT_TRUE(refused(R"({"benchmarks": [{"model": "A500", "frames": 10}]})"));
    EXPECT_TRUE(refused(R"({"benchmarks": [{"name": "x", "frames": 10}]})"));
    EXPECT_TRUE(refused(R"({"benchmarks": [{"name": "x", "model": "A500", "frames": 0}]})"));
    EXPECT_TRUE(refused(R"({"benchmarks": [{"name": "x", "model": "A500", "frames": 10},
                                            {"name": "x", "model": "A500", "frames": 10}]})"));
    EXPECT_TRUE(refused(R"({"benchmarks": [{"name": "x", "model": "A500", "frames": 10,
                                             "args": "--turbo"}]})"));
    // A path on somebody's machine, in either spelling.
    EXPECT_TRUE(refused(R"({"benchmarks": [{"name": "x", "model": "A500", "frames": 10,
                                             "media": "/home/someone/demo.adf"}]})"));
    EXPECT_TRUE(refused(R"({"benchmarks": [{"name": "x", "model": "A500", "frames": 10,
                                             "media": "C:\\demos\\demo.adf"}]})"));
}

TEST(PerfGate, ReadsTheBatchLine)
{
    double fps = 0;
    std::string core, error;
    ASSERT_TRUE(ReadBenchmarkLine(
        R"({"benchmark":{"fps":326.9,"frames":500,"core":"1.130.0+abc1234"},"status":0})", fps,
        core, error))
        << error;
    EXPECT_DOUBLE_EQ(fps, 326.9);
    EXPECT_EQ(core, "1.130.0+abc1234");

    EXPECT_FALSE(ReadBenchmarkLine(R"({"error":"the emulator did not start","status":1})", fps,
                                   core, error));
    EXPECT_NE(error.find("did not start"), std::string::npos);
    EXPECT_FALSE(ReadBenchmarkLine(R"({"frames":500,"status":0})", fps, core, error));
    EXPECT_FALSE(ReadBenchmarkLine(R"({"benchmark":{"fps":0},"status":0})", fps, core, error));
    EXPECT_FALSE(ReadBenchmarkLine("Startup: Working directory set to x", fps, core, error));
}

TEST(PerfGate, RecordKeepsWhatWasNotMeasured)
{
    Suite suite = TwoBenchmarks();
    const Baseline previous = BaselineOf(300, 150);
    Measurement skipped;
    skipped.skipped = "not here";
    const Baseline b =
        Record(suite, {{"a500-boot", Runs({310, 330, 320})}, {"a1200-boot", skipped}},
               Statistic::Best, 20.0, &previous, {{"runs", 3}});
    EXPECT_DOUBLE_EQ(b.entries.at("a500-boot").fps, 330.0);
    EXPECT_DOUBLE_EQ(b.entries.at("a1200-boot").fps, 150.0); // carried over
    EXPECT_DOUBLE_EQ(b.thresholdPercent, 20.0);

    // Carried over only while it still describes the same run.
    suite.benchmarks[1].frames = 900;
    const Baseline c = Record(suite, {{"a500-boot", Runs({310})}, {"a1200-boot", skipped}},
                              Statistic::Best, 15.0, &previous, json::object());
    EXPECT_EQ(c.entries.count("a1200-boot"), 0u);

    // A failed benchmark is not recorded.
    Measurement failed;
    failed.error = "crashed";
    const Baseline d =
        Record(suite, {{"a500-boot", failed}}, Statistic::Best, 15.0, nullptr, json::object());
    EXPECT_TRUE(d.entries.empty());
}

TEST(PerfGate, ReportSaysWhatFailed)
{
    const auto report =
        Evaluate(TwoBenchmarks(), BaselineOf(300, 150),
                 {{"a500-boot", Runs({240})}, {"a1200-boot", Runs({150})}}, Threshold(15));
    const std::string text = FormatReport(report, 15);
    EXPECT_NE(text.find("SLOWER"), std::string::npos);
    EXPECT_NE(text.find("-20.0%"), std::string::npos);
    EXPECT_NE(text.find("FAIL"), std::string::npos);
    const json j = ReportToJson(report, 15);
    EXPECT_FALSE(j.value("passed", true));
    EXPECT_EQ(j["results"][0].value("verdict", ""), "SLOWER");
    EXPECT_NEAR(j["results"][0].value("changePercent", 0.0), -20.0, 1e-9);
}
