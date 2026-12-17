#include "CpuConformance.h"

#include <fmt/format.h>

namespace adm::core {

using nlohmann::json;

namespace {

bool ReadState(const json& j, CpuTestState& s, std::vector<std::pair<uint32_t, uint8_t>>& ram,
               std::string& error)
{
    if (!j.is_object()) {
        error = "a state is not an object";
        return false;
    }
    auto u32 = [&](const char* key, uint32_t& out) {
        if (!j.contains(key) || !j[key].is_number_unsigned()) {
            error = fmt::format("no {}", key);
            return false;
        }
        out = j[key].get<uint32_t>();
        return true;
    };
    for (int i = 0; i < 8; ++i)
        if (!u32(fmt::format("d{}", i).c_str(), s.d[i]))
            return false;
    for (int i = 0; i < 7; ++i)
        if (!u32(fmt::format("a{}", i).c_str(), s.a[i]))
            return false;
    uint32_t sr = 0;
    if (!u32("usp", s.usp) || !u32("ssp", s.ssp) || !u32("pc", s.pc) || !u32("sr", sr))
        return false;
    s.sr = static_cast<uint16_t>(sr);
    const json& pf = j.value("prefetch", json());
    if (!pf.is_array() || pf.size() != 2) {
        error = "no prefetch";
        return false;
    }
    s.prefetch[0] = pf[0].get<uint16_t>();
    s.prefetch[1] = pf[1].get<uint16_t>();
    const json& r = j.value("ram", json::array());
    if (!r.is_array()) {
        error = "ram is not an array";
        return false;
    }
    ram.clear();
    ram.reserve(r.size());
    for (const auto& e : r) {
        if (!e.is_array() || e.size() != 2) {
            error = "a ram entry is not [address, byte]";
            return false;
        }
        ram.emplace_back(e[0].get<uint32_t>(), static_cast<uint8_t>(e[1].get<uint32_t>()));
    }
    return true;
}

void Differ(CpuTestOutcome& o, const std::string& field, uint32_t got, uint32_t want, int digits)
{
    o.fields.push_back(field);
    if (!o.detail.empty())
        o.detail += "; ";
    o.detail += fmt::format("{} ${:0{}X} want ${:0{}X}", field, got, digits, want, digits);
}

} // namespace

bool ParseCpuTestFile(const json& tests, std::vector<CpuTestCase>& out, std::string& error)
{
    if (!tests.is_array()) {
        error = "the file is not a JSON array of tests";
        return false;
    }
    out.clear();
    out.reserve(tests.size());
    for (const auto& t : tests) {
        CpuTestCase c;
        c.name = t.value("name", std::string());
        std::string e;
        if (!t.contains("initial") || !t.contains("final") ||
            !ReadState(t["initial"], c.initial, c.ramIn, e) ||
            !ReadState(t["final"], c.expected, c.ramOut, e)) {
            error = fmt::format("test \"{}\": {}", c.name, e.empty() ? "no initial/final" : e);
            return false;
        }
        c.length = t.value("length", 0u);
        out.push_back(std::move(c));
    }
    return true;
}

CpuTestOutcome CompareCpuTest(const CpuTestCase& test, const CpuTestState& got,
                              const std::vector<uint8_t>& ramGot)
{
    CpuTestOutcome o;
    const CpuTestState& w = test.expected;
    for (int i = 0; i < 8; ++i)
        if (got.d[i] != w.d[i])
            Differ(o, fmt::format("d{}", i), got.d[i], w.d[i], 8);
    for (int i = 0; i < 7; ++i)
        if (got.a[i] != w.a[i])
            Differ(o, fmt::format("a{}", i), got.a[i], w.a[i], 8);
    if (got.usp != w.usp)
        Differ(o, "usp", got.usp, w.usp, 8);
    if (got.ssp != w.ssp)
        Differ(o, "ssp", got.ssp, w.ssp, 8);
    if (got.sr != w.sr)
        Differ(o, "sr", got.sr, w.sr, 4);
    if (got.pc != w.pc)
        Differ(o, "pc", got.pc, w.pc, 6);
    if (got.prefetch[0] != w.prefetch[0] || got.prefetch[1] != w.prefetch[1])
        Differ(o, "prefetch", (uint32_t{got.prefetch[0]} << 16) | got.prefetch[1],
               (uint32_t{w.prefetch[0]} << 16) | w.prefetch[1], 8);
    int ramDiffers = 0;
    for (size_t i = 0; i < test.ramOut.size(); ++i) {
        const uint8_t have = i < ramGot.size() ? ramGot[i] : 0;
        if (have == test.ramOut[i].second)
            continue;
        if (!ramDiffers)
            o.fields.push_back("ram");
        if (++ramDiffers > 8)
            continue; // enough to see the shape of it
        if (!o.detail.empty())
            o.detail += "; ";
        o.detail += fmt::format("ram ${:06X} ${:02X} want ${:02X}", test.ramOut[i].first, have,
                                test.ramOut[i].second);
    }
    if (ramDiffers > 8)
        o.detail += fmt::format("; {} more bytes", ramDiffers - 8);
    o.passed = o.fields.empty(); // a halt (got.flags) is the runner's to count, not a field
    o.cyclesMatch = got.cycles == test.length;
    return o;
}

bool ParseCpuBaseline(const json& j, CpuBaseline& out, std::string& error)
{
    if (!j.is_object() || !j.contains("files") || !j["files"].is_object()) {
        error = "the baseline has no files object";
        return false;
    }
    out = CpuBaseline{};
    out.core = j.value("core", std::string());
    out.corpus = j.value("corpus", std::string());
    for (const auto& [name, e] : j["files"].items()) {
        if (!e.is_object() || !e.contains("tests") || !e.contains("passed") ||
            !e["tests"].is_number_integer() || !e["passed"].is_number_integer()) {
            error = fmt::format("baseline entry {} needs tests and passed", name);
            return false;
        }
        out.files[name] = {e["tests"].get<int>(), e["passed"].get<int>()};
    }
    return true;
}

json CpuBaselineToJson(const std::vector<CpuFileResult>& results, const CpuBaseline& previous,
                       const std::string& core, const std::string& corpus)
{
    std::map<std::string, CpuBaselineEntry> files = previous.files;
    for (const auto& r : results)
        files[r.file] = {r.tests, r.passed};
    json f = json::object();
    int tests = 0, passed = 0;
    for (const auto& [name, e] : files) {
        f[name] = {{"tests", e.tests}, {"passed", e.passed}};
        tests += e.tests;
        passed += e.passed;
    }
    return {{"core", core}, {"corpus", corpus}, {"tests", tests}, {"passed", passed}, {"files", f}};
}

CpuGateVerdict JudgeCpuConformance(const std::vector<CpuFileResult>& results,
                                   const CpuBaseline& baseline, bool strict)
{
    CpuGateVerdict v;
    for (const auto& r : results) {
        const auto it = baseline.files.find(r.file);
        if (it == baseline.files.end()) {
            v.unknown.push_back(
                fmt::format("{}: {} of {} pass, not in the baseline", r.file, r.passed, r.tests));
            if (strict)
                v.ok = false;
            continue;
        }
        const CpuBaselineEntry& b = it->second;
        if (r.tests != b.tests) {
            v.regressed.push_back(fmt::format("{}: {} tests, the baseline has {} - the corpus "
                                              "changed; record again",
                                              r.file, r.tests, b.tests));
            v.ok = false;
        } else if (r.passed < b.passed) {
            v.regressed.push_back(fmt::format("{}: {} of {} pass, the baseline {}", r.file,
                                              r.passed, r.tests, b.passed));
            v.ok = false;
        } else if (r.passed > b.passed) {
            v.improved.push_back(fmt::format("{}: {} of {} pass, the baseline {}", r.file, r.passed,
                                             r.tests, b.passed));
        }
    }
    return v;
}

} // namespace adm::core
