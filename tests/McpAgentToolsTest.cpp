#include <gtest/gtest.h>

#include <cmath>
#include <limits>
#include <vector>

#include "core/McpAgentTools.h"

using adm::core::CollectCall;
using adm::core::HashRgbaRegion;
using adm::core::McpEventQueue;
using adm::core::ParseCollect;
using adm::core::ParseRunUntil;
using adm::core::PointerSteer;
using adm::core::RunUntilFrameTarget;
using adm::core::RunUntilPlan;
using adm::core::RunUntilReason;
using adm::core::RunUntilStop;
using nlohmann::json;

namespace {

const std::set<std::string> kKnown{"get_registers", "read_memory", "screenshot", "step"};

bool HexAddr(const json& v, uint32_t& out)
{
    if (v.is_number_unsigned()) {
        out = v.get<uint32_t>();
        return true;
    }
    if (!v.is_string())
        return false;
    std::string s = v.get<std::string>();
    if (!s.empty() && s[0] == '$')
        s = s.substr(1);
    try {
        out = static_cast<uint32_t>(std::stoul(s, nullptr, 16));
        return true;
    } catch (...) {
        return false;
    }
}

RunUntilPlan Plan(const json& args, std::string* err = nullptr)
{
    RunUntilPlan p;
    const std::string e = ParseRunUntil(args, HexAddr, 60000, 600000, p);
    if (err)
        *err = e;
    return p;
}

} // namespace

TEST(McpAgentToolsTest, CollectTakesNamesAndCallsAndRefusesRunVerbs)
{
    std::vector<CollectCall> calls;
    EXPECT_EQ(ParseCollect(json::array({"get_registers",
                                        {{"tool", "read_memory"},
                                         {"args", {{"addr", "$100"}, {"len", 4}}}}}),
                           kKnown, calls),
              "");
    ASSERT_EQ(calls.size(), 2u);
    EXPECT_EQ(calls[0].tool, "get_registers");
    EXPECT_TRUE(calls[0].args.is_object());
    EXPECT_EQ(calls[1].args["len"], 4);

    EXPECT_NE(ParseCollect(json::array({"step"}), kKnown, calls).find("runs the machine"),
              std::string::npos);
    EXPECT_NE(ParseCollect(json::array({"nope"}), kKnown, calls).find("unknown tool"),
              std::string::npos);
    EXPECT_NE(ParseCollect(json{{"tool", "get_registers"}}, kKnown, calls), "");
    EXPECT_NE(ParseCollect(json::array({{{"tool", "screenshot"}, {"extra", 1}}}), kKnown, calls),
              "");
}

TEST(McpAgentToolsTest, RunUntilNeedsAConditionAndValidatesThem)
{
    std::string err;
    Plan(json::object(), &err);
    EXPECT_NE(err.find("at least one condition"), std::string::npos);

    Plan(json{{"pc", "$70000"}, {"pcOutside", {"$70000", "$70010"}}}, &err);
    EXPECT_NE(err.find("cannot be combined"), std::string::npos);
    Plan(json{{"pcOutside", {{"start", "$70010"}, {"end", "$70000"}}}}, &err);
    EXPECT_NE(err.find("above start"), std::string::npos);
    Plan(json{{"stableFrames", 1}}, &err);
    EXPECT_NE(err, "");
    Plan(json{{"seconds", 0}}, &err);
    EXPECT_NE(err, "");
    Plan(json{{"hpos", 40}}, &err);
    EXPECT_NE(err.find("needs line"), std::string::npos);
    Plan(json{{"line", 100}, {"hpos", 228}}, &err);
    EXPECT_NE(err.find("between 0 and 227"), std::string::npos);
    const RunUntilPlan beam = Plan(json{{"line", 100}, {"hpos", 40}}, &err);
    EXPECT_EQ(err, "");
    EXPECT_EQ(*beam.hpos, 40);

    const RunUntilPlan p = Plan(json{{"pcOutside", {{"start", "$70000"}, {"end", "$70010"}}},
                                     {"line", 100},
                                     {"stableFrames", 25},
                                     {"turbo", true}},
                                &err);
    EXPECT_EQ(err, "");
    EXPECT_EQ(*p.outsideLo, 0x70000u);
    EXPECT_EQ(*p.outsideHi, 0x70010u);
    EXPECT_EQ(*p.line, 100);
    EXPECT_EQ(p.stableFrames, 25);
    EXPECT_TRUE(p.turbo);
    EXPECT_EQ(p.maxFrames, adm::core::kRunUntilDefaultMaxFrames);
    EXPECT_EQ(p.timeoutMs, 60000);
}

TEST(McpAgentToolsTest, FrameTargetIsTheNearestOfFrameSecondsAndTheGuard)
{
    std::string which;
    RunUntilPlan p = Plan(json{{"stableFrames", 10}});
    EXPECT_EQ(RunUntilFrameTarget(p, 100, 50.0, which), 100 + p.maxFrames);
    EXPECT_EQ(which, "maxFrames");

    p = Plan(json{{"seconds", 2.0}, {"frame", 500}});
    EXPECT_EQ(RunUntilFrameTarget(p, 100, 50.0, which), 200u);
    EXPECT_EQ(which, "seconds");
    p = Plan(json{{"seconds", 10.0}, {"frame", 150}});
    EXPECT_EQ(RunUntilFrameTarget(p, 100, 50.0, which), 150u);
    EXPECT_EQ(which, "frame");
    // NTSC: two seconds is 120 frames.
    p = Plan(json{{"seconds", 2.0}});
    EXPECT_EQ(RunUntilFrameTarget(p, 0, 59.94, which), 120u);
    // A frame already passed leaves the guard.
    p = Plan(json{{"frame", 50}, {"maxFrames", 30}});
    EXPECT_EQ(RunUntilFrameTarget(p, 100, 50.0, which), 130u);
    EXPECT_EQ(which, "maxFrames");
}

TEST(McpAgentToolsTest, InterruptCausesAreThePendingBitsOfThatLevel)
{
    using adm::core::InterruptCauses;
    // VERTB + COPER pending and enabled, BLIT pending but masked.
    const uint16_t intena = 0x4000 | 0x0020 | 0x0010 | 0x0008;
    const uint16_t intreq = 0x0020 | 0x0010 | 0x0040 | 0x0008;
    EXPECT_EQ(InterruptCauses(3, intreq, intena), (std::vector<std::string>{"COPER", "VERTB"}));
    EXPECT_EQ(InterruptCauses(2, intreq, intena), (std::vector<std::string>{"PORTS"}));
    EXPECT_TRUE(InterruptCauses(4, intreq, intena).empty());
    EXPECT_TRUE(InterruptCauses(3, intreq, intena & ~0x4000).empty()); // INTEN off
    EXPECT_EQ(InterruptCauses(6, 0x2000, 0x6000), (std::vector<std::string>{"EXTER"}));
    EXPECT_TRUE(InterruptCauses(7, 0x3FFF, 0x7FFF).empty()); // NMI: nothing in Paula
    EXPECT_EQ(adm::core::EventKindFromName("interrupt"), adm::core::kEventInterrupt);
    EXPECT_EQ(adm::core::EventKindFromName("register"), adm::core::kEventRegister);
}

TEST(McpAgentToolsTest, RegisterFilterTakesNamesAndOffsets)
{
    auto byName = [](const std::string& n) -> std::optional<uint16_t> {
        if (n == "COLOR00")
            return 0x180;
        return std::nullopt;
    };
    std::set<uint16_t> out;
    EXPECT_EQ(adm::core::ParseRegisterFilter(
                  json::array({"COLOR00", "$09A", "$DFF096", "0x100", 384}), byName, out),
              "");
    EXPECT_EQ(out, (std::set<uint16_t>{0x180, 0x09A, 0x096, 0x100}));
    EXPECT_NE(adm::core::ParseRegisterFilter(json::array({"$181"}), byName, out), "");
    EXPECT_NE(adm::core::ParseRegisterFilter(json::array({"$200"}), byName, out), "");
    EXPECT_NE(adm::core::ParseRegisterFilter(json::array({"NOTAREG"}), byName, out), "");
    EXPECT_NE(adm::core::ParseRegisterFilter(json::array(), byName, out), "");
}

TEST(McpAgentToolsTest, InputTimeIsAnAbsoluteFrame)
{
    std::optional<uint64_t> at;
    EXPECT_EQ(adm::core::ParseInputTime(json::object(), 100, 50.0, at), "");
    EXPECT_FALSE(at.has_value());

    EXPECT_EQ(adm::core::ParseInputTime(json{{"atFrame", 250}}, 100, 50.0, at), "");
    EXPECT_EQ(*at, 250u);
    EXPECT_EQ(adm::core::ParseInputTime(json{{"atFrame", 100}}, 100, 50.0, at), ""); // now
    EXPECT_EQ(*at, 100u);
    EXPECT_NE(adm::core::ParseInputTime(json{{"atFrame", 99}}, 100, 50.0, at).find("passed"),
              std::string::npos);
    EXPECT_FALSE(at.has_value());

    // Seconds count from frame 0 at the machine's rate.
    EXPECT_EQ(adm::core::ParseInputTime(json{{"atSeconds", 4.5}}, 100, 50.0, at), "");
    EXPECT_EQ(*at, 225u);
    EXPECT_EQ(adm::core::ParseInputTime(json{{"atSeconds", 2}}, 0, 59.94, at), "");
    EXPECT_EQ(*at, 120u);

    EXPECT_NE(adm::core::ParseInputTime(json{{"atFrame", 5}, {"atSeconds", 1}}, 0, 50.0, at)
                  .find("not both"),
              std::string::npos);
    EXPECT_NE(adm::core::ParseInputTime(json{{"atFrame", -1}}, 0, 50.0, at), "");
    EXPECT_NE(adm::core::ParseInputTime(json{{"atSeconds", "1"}}, 0, 50.0, at), "");
}

TEST(McpAgentToolsTest, BeamStopHitHonoursHpos)
{
    const RunUntilPlan line = Plan(json{{"line", 100}});
    EXPECT_TRUE(BeamStopHit(line, 100, 2));
    EXPECT_TRUE(BeamStopHit(line, 101, 0));
    EXPECT_FALSE(BeamStopHit(line, 99, 200));

    const RunUntilPlan h = Plan(json{{"line", 100}, {"hpos", 120}});
    EXPECT_FALSE(BeamStopHit(h, 100, 30));
    EXPECT_TRUE(BeamStopHit(h, 100, 120));
    EXPECT_TRUE(BeamStopHit(h, 100, 126));
    EXPECT_TRUE(BeamStopHit(h, 101, 1)); // the instruction that crossed hpos ran off the line

    EXPECT_FALSE(BeamStopHit(Plan(json{{"frame", 5}}), 100, 0));
}

TEST(McpAgentToolsTest, ReasonNamesTheConditionThatEndedTheRun)
{
    const RunUntilPlan p =
        Plan(json{{"pcOutside", {"$70000", "$70010"}}, {"line", 100}, {"stableFrames", 5}});
    RunUntilStop s;
    s.pc = 0x70004;
    s.frame = 10;
    EXPECT_EQ(RunUntilReason(p, s, 20, "maxFrames"), "break");
    s.pc = 0x70010; // end is exclusive
    EXPECT_EQ(RunUntilReason(p, s, 20, "maxFrames"), "pcOutside");
    s.pc = 0x70004;
    s.beamHit = true;
    EXPECT_EQ(RunUntilReason(p, s, 20, "maxFrames"), "line");
    s.stableHit = true;
    EXPECT_EQ(RunUntilReason(p, s, 20, "maxFrames"), "stableFrames");
    s = RunUntilStop{};
    s.pc = 0x70004;
    s.frame = 20;
    EXPECT_EQ(RunUntilReason(p, s, 20, "seconds"), "seconds");
    s.timedOut = true;
    EXPECT_EQ(RunUntilReason(p, s, 20, "seconds"), "timeout");

    const RunUntilPlan q = Plan(json{{"pc", "$70008"}});
    RunUntilStop t;
    t.pc = 0x70008;
    EXPECT_EQ(RunUntilReason(q, t, 0, ""), "pc");
}

// A pointer whose counts move it by `gain` pixels, with Intuition-style acceleration above a
// threshold, clamped to the screen.
struct FakePointer
{
    double x = 0, y = 0, gain = 1.0;
    int accelOver = 0; // counts above this move twice as far
    int minX = 0, maxX = 1000;

    void Apply(int dx, int dy)
    {
        auto f = [&](int c) {
            double d = c * gain;
            if (accelOver > 0 && std::abs(c) > accelOver)
                d *= 2;
            return d;
        };
        x = std::clamp(x + f(dx), static_cast<double>(minX), static_cast<double>(maxX));
        y = std::clamp(y + f(dy), 0.0, 1000.0);
    }
};

static int Steer(FakePointer& fp, int tx, int ty, PointerSteer::Move& last, int tol = 0)
{
    PointerSteer steer(tol);
    for (int i = 0; i < 100; ++i) {
        last = steer.Next(static_cast<int>(std::lround(fp.x)), static_cast<int>(std::lround(fp.y)),
                          tx, ty);
        if (last.done || last.stalled)
            return i;
        fp.Apply(last.dx, last.dy);
    }
    return 100;
}

TEST(McpAgentToolsTest, PointerSteerLearnsTheGainAndLands)
{
    PointerSteer::Move m;
    FakePointer half;
    half.x = 300;
    half.y = 200;
    half.gain = 0.5; // a hires pointer: two counts a lores pixel
    EXPECT_LT(Steer(half, 40, 30, m), 20);
    EXPECT_TRUE(m.done);
    EXPECT_EQ(std::lround(half.x), 40);
    EXPECT_EQ(std::lround(half.y), 30);

    FakePointer accel;
    accel.x = 10;
    accel.y = 10;
    accel.accelOver = 4;
    EXPECT_LT(Steer(accel, 290, 180, m), 30);
    EXPECT_TRUE(m.done);
    EXPECT_EQ(std::lround(accel.x), 290);
    EXPECT_EQ(std::lround(accel.y), 180);
}

TEST(McpAgentToolsTest, PointerSteerStallsAtAnEdge)
{
    PointerSteer::Move m;
    FakePointer fp;
    fp.x = 100;
    fp.y = 100;
    fp.minX = 50;
    Steer(fp, 10, 100, m);
    EXPECT_TRUE(m.stalled);
    EXPECT_FALSE(m.done);
    EXPECT_EQ(std::lround(fp.x), 50);
}

TEST(McpAgentToolsTest, EventQueueFiltersNumbersAndReportsMissed)
{
    McpEventQueue q(4);
    EXPECT_EQ(q.Push(adm::core::kEventFrame, json{{"frame", 1}}), 0u); // not subscribed
    q.Subscribe(adm::core::kEventStop | adm::core::kEventSerial, 0, false);
    EXPECT_EQ(q.FrameEvery(), 1u);
    EXPECT_EQ(q.Push(adm::core::kEventStop, json{{"pc", "$70000"}}), 1u);
    EXPECT_EQ(q.Push(adm::core::kEventFrame, json{{"frame", 2}}), 0u);
    EXPECT_EQ(q.Push(adm::core::kEventSerial, json{{"text", "hello"}}), 2u);

    auto r = q.Poll(0, 10);
    ASSERT_EQ(r.events.size(), 2u);
    EXPECT_EQ(r.events[0]["kind"], "stop");
    EXPECT_EQ(r.events[0]["seq"], 1);
    EXPECT_EQ(r.events[1]["text"], "hello");
    EXPECT_EQ(r.next, 2u);
    EXPECT_EQ(r.missed, 0u);
    EXPECT_TRUE(q.Poll(r.next, 10).events.empty());

    for (int i = 0; i < 6; ++i)
        q.Push(adm::core::kEventSerial, json{{"text", i}});
    // Eight pushed, four held (5..8): a poller at 2 missed 3 and 4.
    r = q.Poll(2, 2);
    EXPECT_EQ(r.missed, 2u);
    ASSERT_EQ(r.events.size(), 2u);
    EXPECT_EQ(r.events[0]["seq"], 5);
    EXPECT_EQ(r.next, 6u);
    r = q.Poll(r.next, 10);
    EXPECT_EQ(r.events.size(), 2u);
    EXPECT_EQ(r.next, 8u);
}

TEST(McpAgentToolsTest, CoreVersionCompare)
{
    EXPECT_TRUE(adm::core::CoreVersionAtLeast("1.118.0+2b0ed42", 1, 118));
    EXPECT_TRUE(adm::core::CoreVersionAtLeast("2.0.0", 1, 118));
    EXPECT_FALSE(adm::core::CoreVersionAtLeast("1.117.9", 1, 118));
    EXPECT_FALSE(adm::core::CoreVersionAtLeast("", 1, 0));
}

TEST(McpAgentToolsTest, RegionHashSeesOnlyItsRectangle)
{
    std::vector<uint8_t> img(8 * 4 * 4, 0);
    const uint64_t a = HashRgbaRegion(img.data(), 8, 4, 2, 1, 3, 2);
    img[(0 * 8 + 0) * 4] = 0xFF; // outside the rectangle
    EXPECT_EQ(HashRgbaRegion(img.data(), 8, 4, 2, 1, 3, 2), a);
    img[(2 * 8 + 4) * 4 + 1] = 0x10; // inside it
    EXPECT_NE(HashRgbaRegion(img.data(), 8, 4, 2, 1, 3, 2), a);
    // Same bytes, different shape, different digest.
    std::vector<uint8_t> flat(6 * 4, 0);
    EXPECT_NE(HashRgbaRegion(flat.data(), 6, 1, 0, 0, 6, 1),
              HashRgbaRegion(flat.data(), 3, 2, 0, 0, 3, 2));
}

// DBG-12: x + w and y + h were int sums, so a corner near INT_MAX wrapped negative, passed the
// bounds check and read gigabytes past the picture. A region not inside it hashes its size only,
// as one just past the edge does.
TEST(McpAgentToolsTest, HashRgbaRegionRejectsOverflow)
{
    const std::vector<uint8_t> img(4 * 4 * 4, 0x55);
    constexpr int kMax = std::numeric_limits<int>::max();
    const uint64_t outside = HashRgbaRegion(img.data(), 4, 4, 4, 0, 1, 1);
    EXPECT_EQ(HashRgbaRegion(img.data(), 4, 4, kMax, 0, 1, 1), outside);
    EXPECT_EQ(HashRgbaRegion(img.data(), 4, 4, 0, kMax, 1, 1), outside);
    EXPECT_EQ(HashRgbaRegion(img.data(), 4, 4, 1, 0, kMax, 1),
              HashRgbaRegion(img.data(), 4, 4, 4, 0, kMax, 1));
    EXPECT_EQ(HashRgbaRegion(img.data(), 4, 4, 0, 1, 1, kMax),
              HashRgbaRegion(img.data(), 4, 4, 0, 4, 1, kMax));
    // The whole picture is still hashed.
    EXPECT_NE(HashRgbaRegion(img.data(), 4, 4, 0, 0, 4, 4),
              HashRgbaRegion(img.data(), 4, 4, 4, 4, 4, 4));
}
