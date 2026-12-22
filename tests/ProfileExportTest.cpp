// The files other tools read: speedscope and Chrome trace JSON from a frame's call frames, lcov
// from the line table and executed PCs, and the CPU trace as text and JSON lines.

#include "core/ProfileExport.h"

#include "core/CpuTraceHistory.h"
#include "core/DebugLines.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <sstream>

using namespace adm::core;
using nlohmann::json;

namespace {

std::vector<CallFrame> TwoLevels()
{
    // main [0, 1000) calls draw [100, 400) and wait [500, 900); a zero-length frame is dropped.
    return {{0, 1000, 0, 0x1000, "main"},
            {100, 400, 1, 0x1100, "draw"},
            {500, 900, 1, 0x1200, ""},
            {950, 950, 1, 0x1300, "blink"}};
}

} // namespace

TEST(ProfileExport, SpeedscopeEventsNestAndBalance)
{
    const json doc = json::parse(profile_export::Speedscope(TwoLevels(), "frame 7"));
    EXPECT_EQ(doc["shared"]["frames"].size(), 3u);
    EXPECT_EQ(doc["shared"]["frames"][2]["name"], "$00001200");
    const auto& p = doc["profiles"][0];
    EXPECT_EQ(p["type"], "evented");
    EXPECT_EQ(p["unit"], "microseconds");
    const auto& ev = p["events"];
    ASSERT_EQ(ev.size(), 6u);
    // A stack discipline: every close matches the most recent open.
    std::vector<int> stack;
    double last = -1;
    for (const auto& e : ev) {
        EXPECT_GE(e["at"].get<double>(), last);
        last = e["at"].get<double>();
        if (e["type"] == "O") {
            stack.push_back(e["frame"].get<int>());
        } else {
            ASSERT_FALSE(stack.empty());
            EXPECT_EQ(stack.back(), e["frame"].get<int>());
            stack.pop_back();
        }
    }
    EXPECT_TRUE(stack.empty());
    EXPECT_NEAR(p["endValue"].get<double>(), 1000 * profile_export::kCckMicroseconds, 1e-9);
}

TEST(ProfileExport, ChromeTraceHasCompleteEvents)
{
    const json doc = json::parse(profile_export::ChromeTrace(TwoLevels(), "frame 7"));
    int complete = 0;
    for (const auto& e : doc["traceEvents"])
        if (e["ph"] == "X") {
            ++complete;
            EXPECT_GT(e["dur"].get<double>(), 0.0);
        }
    EXPECT_EQ(complete, 3);
}

// DBG-10: a symbol or DWARF name is the program's bytes, which need not be UTF-8. The strict dump
// threw, and the Frame Scrubber's Export menu, which catches nothing, terminated the app.
TEST(ProfileExport, NamesThatAreNotUtf8DoNotThrow)
{
    const std::vector<CallFrame> frames = {{0, 100, 0, 0x1000, "gr\xFC\xDF"}};
    std::string speedscope, chrome;
    ASSERT_NO_THROW(speedscope = profile_export::Speedscope(frames, "frame \xE9"));
    ASSERT_NO_THROW(chrome = profile_export::ChromeTrace(frames, "frame \xE9"));
    // Each byte that is not UTF-8 is U+FFFD, so the file is valid JSON for the tool reading it.
    const json doc = json::parse(speedscope);
    EXPECT_EQ(doc["shared"]["frames"][0]["name"], "gr\xEF\xBF\xBD\xEF\xBF\xBD");
    EXPECT_NO_THROW((void)json::parse(chrome));
}

TEST(ProfileExport, LcovCountsLinesThatRan)
{
    DebugLines lines;
    // foo.c: line 10 at $100-$108, line 11 at $108-$110, line 10 again at $110-$114.
    lines.AddSequence("src/foo.c", {{0x100, 10}, {0x108, 11}, {0x110, 10}}, 0x114);
    lines.AddSequence("src/bar.s", {{0x200, 3}}, 0x204);
    // Loaded at $40000: link $100 is runtime $40100.
    auto toRuntime = [](uint32_t a) -> std::optional<uint32_t> { return a + 0x40000; };
    std::unordered_map<uint32_t, uint64_t> hits{{0x40100, 5}, {0x40104, 5}, {0x40112, 2}};
    profile_export::LcovStats stats;
    const std::string lcov = profile_export::Lcov(lines, toRuntime, hits, stats, "t");
    EXPECT_EQ(stats.files, 2u);
    EXPECT_EQ(stats.lines, 3u);
    EXPECT_EQ(stats.hit, 1u);
    EXPECT_NE(lcov.find("SF:src/foo.c\nDA:10,12\nDA:11,0\nLF:2\nLH:1\nend_of_record\n"),
              std::string::npos)
        << lcov;
    EXPECT_NE(lcov.find("SF:src/bar.s\nDA:3,0\nLF:1\nLH:0\n"), std::string::npos) << lcov;
}

TEST(ProfileExport, TraceTextAndJsonLines)
{
    CpuTraceHistory h;
    h.SetEnabled(true);
    adm::AmigaEmulator::CpuTraceEntry e[2]{};
    e[0].pc = 0x40000;
    e[1].pc = 0x40002;
    h.AppendFrame(e, 2, 12, 0);
    std::ostringstream text, jsonl;
    EXPECT_EQ(profile_export::WriteTrace(h, text, 0, false,
                                         [](uint32_t pc) { return pc == 0x40000 ? "NOP" : ""; }),
              2u);
    EXPECT_NE(text.str().find("00040000"), std::string::npos);
    EXPECT_NE(text.str().find("NOP"), std::string::npos);
    EXPECT_EQ(profile_export::WriteTrace(h, jsonl, 13, true), 0u); // another frame
    EXPECT_EQ(profile_export::WriteTrace(h, jsonl, 12, true), 2u);
    std::istringstream in(jsonl.str());
    std::string line;
    std::getline(in, line);
    EXPECT_EQ(json::parse(line)["pc"], "00040000");
}
