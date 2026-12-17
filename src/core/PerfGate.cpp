#include "PerfGate.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <filesystem>
#include <set>

#include <fmt/core.h>

#include "JsonRead.h"

namespace adm::core::perf {

using nlohmann::json;

const char* StatisticName(Statistic s) { return s == Statistic::Median ? "median" : "best"; }

bool ParseStatistic(const std::string& text, Statistic& out)
{
    if (text == "best") {
        out = Statistic::Best;
        return true;
    }
    if (text == "median") {
        out = Statistic::Median;
        return true;
    }
    return false;
}

double Summarise(std::vector<double> samples, Statistic s)
{
    if (samples.empty())
        return 0.0;
    std::sort(samples.begin(), samples.end());
    if (s == Statistic::Best)
        return samples.back();
    const size_t mid = samples.size() / 2;
    return samples.size() % 2 ? samples[mid] : (samples[mid - 1] + samples[mid]) / 2.0;
}

const char* VerdictName(Verdict v)
{
    switch (v) {
        case Verdict::Pass:
            return "pass";
        case Verdict::Faster:
            return "faster";
        case Verdict::Slower:
            return "SLOWER";
        case Verdict::Failed:
            return "FAILED";
        case Verdict::NoBaseline:
            return "no baseline";
        case Verdict::Stale:
            return "stale";
        case Verdict::Skipped:
            return "skipped";
    }
    return "?";
}

namespace {

bool ReadStrings(const json& j, const char* key, std::vector<std::string>& out, std::string& error,
                 const std::string& where)
{
    const auto it = j.find(key);
    if (it == j.end())
        return true;
    if (!it->is_array()) {
        error = fmt::format("{}: \"{}\" is not an array", where, key);
        return false;
    }
    for (const auto& v : *it) {
        std::string s;
        if (!jsonread::Get(v, s)) {
            error = fmt::format("{}: \"{}\" holds something that is not a string", where, key);
            return false;
        }
        out.push_back(std::move(s));
    }
    return true;
}

bool IsRelative(const std::string& path)
{
    const std::filesystem::path p = std::filesystem::u8path(path);
    // Spelled out as well, so a Windows path is refused on Linux and a POSIX one on Windows.
    const bool drive =
        path.size() >= 2 && path[1] == ':' && std::isalpha(static_cast<unsigned char>(path[0]));
    return !p.is_absolute() && !p.has_root_name() && !p.has_root_directory() && !drive &&
           path.front() != '/' && path.front() != '\\';
}

// Whether the run was held against a baseline number, so its change means something.
bool Compared(Verdict v)
{
    return v == Verdict::Pass || v == Verdict::Faster || v == Verdict::Slower;
}

// "A500, 900 frames, tests/x.adf": what a run measures, for the stale note.
std::string Describe(const std::string& model, uint64_t frames, const std::string& media)
{
    std::string text = fmt::format("{}, {} frames", model, frames);
    if (!media.empty())
        text += ", " + media;
    return text;
}

} // namespace

bool ParseSuite(const json& j, Suite& out, std::string& error)
{
    out = {};
    if (!j.is_object()) {
        error = "the suite is not a JSON object";
        return false;
    }
    if (!ReadStrings(j, "args", out.args, error, "the suite"))
        return false;
    const auto list = j.find("benchmarks");
    if (list == j.end() || !list->is_array() || list->empty()) {
        error = "the suite has no \"benchmarks\" array";
        return false;
    }
    std::set<std::string> names;
    for (const auto& e : *list) {
        Benchmark b;
        const std::string where = fmt::format("benchmark {}", out.benchmarks.size() + 1);
        if (!e.is_object()) {
            error = where + " is not an object";
            return false;
        }
        if (!jsonread::ReadIf(e, "name", b.name) || b.name.empty()) {
            error = where + " has no name";
            return false;
        }
        if (!names.insert(b.name).second) {
            error = fmt::format("benchmark '{}' is named twice", b.name);
            return false;
        }
        const std::string at = fmt::format("benchmark '{}'", b.name);
        if (!jsonread::ReadIf(e, "model", b.model) || b.model.empty()) {
            error = at + " has no model";
            return false;
        }
        if (!jsonread::ReadIf(e, "frames", b.frames) || b.frames == 0) {
            error = at + " needs \"frames\", a whole number above 0";
            return false;
        }
        if (e.contains("media") && !jsonread::ReadIf(e, "media", b.media)) {
            error = at + ": \"media\" is not a string";
            return false;
        }
        // Relative to the repository, so the suite - and the baseline that copies it - names no
        // directory on anybody's machine.
        if (!b.media.empty() && !IsRelative(b.media)) {
            error = at + ": \"media\" must be relative to the repository root";
            return false;
        }
        if (e.contains("optional") && !jsonread::ReadIf(e, "optional", b.optional)) {
            error = at + ": \"optional\" is not true or false";
            return false;
        }
        if (!ReadStrings(e, "args", b.args, error, at))
            return false;
        out.benchmarks.push_back(std::move(b));
    }
    return true;
}

bool ParseBaseline(const json& j, Baseline& out, std::string& error)
{
    out = {};
    if (!j.is_object()) {
        error = "the baseline is not a JSON object";
        return false;
    }
    int version = 0;
    if (!jsonread::ReadIf(j, "version", version) || version != Baseline::kVersion) {
        error = fmt::format("the baseline is not version {}", Baseline::kVersion);
        return false;
    }
    if (j.contains("statistic")) {
        std::string s;
        if (!jsonread::ReadIf(j, "statistic", s) || !ParseStatistic(s, out.statistic)) {
            error = "the baseline's \"statistic\" is neither \"best\" nor \"median\"";
            return false;
        }
    }
    if (j.contains("thresholdPercent") &&
        (!jsonread::ReadIf(j, "thresholdPercent", out.thresholdPercent) ||
         !(out.thresholdPercent > 0.0 && out.thresholdPercent < 100.0))) {
        error = "the baseline's \"thresholdPercent\" is not a number between 0 and 100";
        return false;
    }
    if (const auto r = j.find("recorded"); r != j.end()) {
        if (!r->is_object()) {
            error = "the baseline's \"recorded\" is not an object";
            return false;
        }
        out.recorded = *r;
    }
    const auto list = j.find("benchmarks");
    if (list == j.end() || !list->is_object()) {
        error = "the baseline has no \"benchmarks\" object";
        return false;
    }
    for (const auto& [name, e] : list->items()) {
        BaselineEntry entry;
        const std::string at = fmt::format("baseline entry '{}'", name);
        if (!e.is_object()) {
            error = at + " is not an object";
            return false;
        }
        if (!jsonread::ReadIf(e, "fps", entry.fps) || !std::isfinite(entry.fps) ||
            entry.fps <= 0.0) {
            error = at + " has no \"fps\" above 0";
            return false;
        }
        if (!jsonread::ReadIf(e, "model", entry.model) || entry.model.empty()) {
            error = at + " has no model";
            return false;
        }
        if (!jsonread::ReadIf(e, "frames", entry.frames) || entry.frames == 0) {
            error = at + " has no \"frames\" above 0";
            return false;
        }
        if (e.contains("media") && !jsonread::ReadIf(e, "media", entry.media)) {
            error = at + ": \"media\" is not a string";
            return false;
        }
        out.entries.emplace(name, std::move(entry));
    }
    return true;
}

bool ParseBaselineText(const std::string& text, Baseline& out, std::string& error)
{
    const json j = json::parse(text, nullptr, /*allow_exceptions=*/false);
    if (j.is_discarded()) {
        out = {};
        error = "the baseline is not valid JSON";
        return false;
    }
    return ParseBaseline(j, out, error);
}

json BaselineToJson(const Baseline& b)
{
    json list = json::object();
    for (const auto& [name, e] : b.entries) {
        // A tenth of a frame a second is far inside the noise; more digits only make diffs.
        json entry{
            {"fps", std::round(e.fps * 10.0) / 10.0}, {"model", e.model}, {"frames", e.frames}};
        if (!e.media.empty())
            entry["media"] = e.media;
        list[name] = entry;
    }
    return {{"version", Baseline::kVersion},
            {"statistic", StatisticName(b.statistic)},
            {"thresholdPercent", b.thresholdPercent},
            {"recorded", b.recorded},
            {"benchmarks", list}};
}

bool ReadBenchmarkLine(const std::string& line, double& fps, std::string& core, std::string& error)
{
    const json j = json::parse(line, nullptr, /*allow_exceptions=*/false);
    if (j.is_discarded() || !j.is_object()) {
        error = "peekaboo-headless printed no JSON";
        return false;
    }
    int status = 0;
    if (jsonread::ReadIf(j, "status", status) && status != 0) {
        std::string why = jsonread::ReadOr(j, "error", "");
        error = fmt::format("peekaboo-headless ended with status {}{}", status,
                            why.empty() ? "" : ": " + why);
        return false;
    }
    const auto b = j.find("benchmark");
    if (b == j.end() || !jsonread::ReadIf(*b, "fps", fps) || !std::isfinite(fps) || fps <= 0.0) {
        error = "peekaboo-headless reported no frames a second (was --benchmark given?)";
        return false;
    }
    core = jsonread::ReadOr(*b, "core", "");
    return true;
}

bool Report::Passed() const
{
    return std::none_of(results.begin(), results.end(), [](const Result& r) { return r.fails; });
}

Report Evaluate(const Suite& suite, const Baseline& baseline,
                const std::map<std::string, Measurement>& measured, const GateOptions& options)
{
    Report report;
    std::set<std::string> inSuite;
    for (const auto& b : suite.benchmarks) {
        inSuite.insert(b.name);
        Result r;
        r.name = b.name;
        const auto m = measured.find(b.name);
        if (m == measured.end() || !m->second.skipped.empty()) {
            r.verdict = Verdict::Skipped;
            r.note = m == measured.end() ? "not run" : m->second.skipped;
            report.results.push_back(std::move(r));
            continue;
        }
        r.samples = m->second.fps;
        r.fps = Summarise(r.samples, options.statistic);
        // One run that does not finish fails the gate, however fast the others were.
        if (!m->second.error.empty() || r.samples.empty()) {
            r.verdict = Verdict::Failed;
            r.fails = true;
            r.note = m->second.error.empty() ? "no run finished" : m->second.error;
            report.results.push_back(std::move(r));
            continue;
        }
        const auto e = baseline.entries.find(b.name);
        if (e == baseline.entries.end()) {
            r.verdict = Verdict::NoBaseline;
            r.fails = options.strict;
            r.note = "not in the baseline: record it (--record)";
        } else if (e->second.model != b.model || e->second.media != b.media ||
                   e->second.frames != b.frames) {
            r.verdict = Verdict::Stale;
            r.fails = options.strict;
            r.baselineFps = e->second.fps;
            r.note = fmt::format("the baseline measured {}: record it again (--record)",
                                 Describe(e->second.model, e->second.frames, e->second.media));
        } else {
            r.baselineFps = e->second.fps;
            r.change = r.fps / r.baselineFps - 1.0;
            const double percent = r.change * 100.0;
            if (percent < -options.thresholdPercent) {
                r.verdict = Verdict::Slower;
                r.fails = true;
            } else if (percent > options.thresholdPercent) {
                r.verdict = Verdict::Faster;
                r.note = "faster than the threshold: record the baseline again if this is real";
            }
        }
        report.results.push_back(std::move(r));
    }
    for (const auto& [name, e] : baseline.entries)
        if (!inSuite.count(name))
            report.notes.push_back(
                fmt::format("baseline entry '{}' is not in the suite (ignored)", name));
    return report;
}

Baseline Record(const Suite& suite, const std::map<std::string, Measurement>& measured,
                Statistic statistic, double thresholdPercent, const Baseline* previous,
                json recorded)
{
    Baseline out;
    out.statistic = statistic;
    out.thresholdPercent = thresholdPercent;
    out.recorded = std::move(recorded);
    for (const auto& b : suite.benchmarks) {
        const auto m = measured.find(b.name);
        if (m != measured.end() && m->second.skipped.empty() && m->second.error.empty() &&
            !m->second.fps.empty()) {
            out.entries[b.name] = {Summarise(m->second.fps, statistic), b.model, b.media, b.frames};
            continue;
        }
        if (!previous)
            continue;
        const auto e = previous->entries.find(b.name);
        if (e != previous->entries.end() && e->second.model == b.model &&
            e->second.media == b.media && e->second.frames == b.frames)
            out.entries[b.name] = e->second;
    }
    return out;
}

std::string FormatReport(const Report& report, double thresholdPercent)
{
    std::string text = fmt::format("{:<18} {:>10} {:>10} {:>8}  {:<11}  {}\n", "benchmark",
                                   "baseline", "now", "change", "verdict", "runs (fps)");
    for (const auto& r : report.results) {
        std::string runs;
        for (double v : r.samples)
            runs += fmt::format("{}{:.1f}", runs.empty() ? "" : " ", v);
        const std::string base = r.baselineFps > 0 ? fmt::format("{:.1f}", r.baselineFps) : "-";
        const std::string now = r.fps > 0 ? fmt::format("{:.1f}", r.fps) : "-";
        const std::string change =
            Compared(r.verdict) ? fmt::format("{:+.1f}%", r.change * 100.0) : "-";
        std::string line = fmt::format("{:<18} {:>10} {:>10} {:>8}  {:<11}  {}", r.name, base, now,
                                       change, VerdictName(r.verdict), runs);
        line.erase(line.find_last_not_of(' ') + 1);
        text += line + "\n";
        if (!r.note.empty())
            text += fmt::format("{:<18} {}\n", "", r.note);
    }
    for (const auto& n : report.notes)
        text += "note: " + n + "\n";
    const auto failing = std::count_if(report.results.begin(), report.results.end(),
                                       [](const Result& r) { return r.fails; });
    text += report.Passed() ? fmt::format("perf gate: PASS (threshold {:.0f}%)\n", thresholdPercent)
                            : fmt::format("perf gate: FAIL - {} of {} (threshold {:.0f}%)\n",
                                          failing, report.results.size(), thresholdPercent);
    return text;
}

json ReportToJson(const Report& report, double thresholdPercent)
{
    json results = json::array();
    for (const auto& r : report.results) {
        json e{{"name", r.name},
               {"verdict", VerdictName(r.verdict)},
               {"fails", r.fails},
               {"fps", r.fps},
               {"samples", r.samples}};
        if (r.baselineFps > 0)
            e["baselineFps"] = r.baselineFps;
        if (Compared(r.verdict))
            e["changePercent"] = r.change * 100.0;
        if (!r.note.empty())
            e["note"] = r.note;
        results.push_back(e);
    }
    return {{"passed", report.Passed()},
            {"thresholdPercent", thresholdPercent},
            {"results", results},
            {"notes", report.notes}};
}

} // namespace adm::core::perf
