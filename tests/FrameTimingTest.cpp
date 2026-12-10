#include <gtest/gtest.h>

#include "core/FrameTiming.h"

using namespace adm::core;

namespace {

FrameTimingRecord Rec(uint32_t frame, int phase, uint32_t cck, uint32_t pollCck = 0,
                      uint32_t polls = 0, uint16_t firstLine = 40)
{
    FrameTimingRecord r;
    r.frame = frame;
    r.phase = phase;
    r.phaseCck = cck;
    r.pollCck = pollCck;
    r.polls = polls;
    r.firstLine = firstLine;
    r.startLine = 30;
    r.presentLine = 250;
    return r;
}

} // namespace

TEST(FrameTimingTest, ParsesModes)
{
    EXPECT_EQ(ParseFrameTimingMode("on"), FrameTimingMode::On);
    EXPECT_EQ(ParseFrameTimingMode("START"), FrameTimingMode::FollowStart);
    EXPECT_EQ(ParseFrameTimingMode("Off"), FrameTimingMode::Off);
    EXPECT_FALSE(ParseFrameTimingMode("maybe"));
    EXPECT_STREQ(FrameTimingModeName(FrameTimingMode::FollowStart), "start");
}

TEST(FrameTimingTest, TotalsPhasesPerFrame)
{
    FrameTimingLog log;
    log.Add(Rec(1, 1, 1000, 200, 2, 40));
    log.Add(Rec(1, 2, 5000));
    log.Add(Rec(2, 1, 3000, 600, 4, 44));
    log.Add(Rec(2, 2, 7000));
    EXPECT_EQ(log.Frames(), 2u);
    EXPECT_EQ(log.Records(), 4u);
    const FrameTimingPhase& p1 = log.Phases()[1];
    EXPECT_TRUE(p1.seen);
    EXPECT_EQ(p1.frames, 2u);
    EXPECT_DOUBLE_EQ(p1.PerFrame(p1.phaseCck), 2000.0);
    EXPECT_DOUBLE_EQ(p1.PerFrame(p1.pollCck), 400.0);
    EXPECT_DOUBLE_EQ(p1.PerFrame(p1.polls), 3.0);
    EXPECT_EQ(p1.minPhaseCck, 1000u);
    EXPECT_EQ(p1.maxPhaseCck, 3000u);
    EXPECT_EQ(p1.firstLineMin, 40u);
    EXPECT_EQ(p1.firstLineMax, 44u);
    EXPECT_FALSE(log.Phases()[3].seen);

    // A capture that starts again numbers its frames from 1: still new frames.
    log.Add(Rec(1, 1, 1000));
    EXPECT_EQ(log.Frames(), 3u);

    log.Reset();
    EXPECT_TRUE(log.Empty());
    EXPECT_EQ(log.Frames(), 0u);
}

TEST(FrameTimingTest, CsvMatchesEngine9000sLayout)
{
    FrameTimingRecord r = Rec(7, 2, 1234, 56, 3, 41);
    r.flags = 1;
    r.blits = 4;
    r.blitCck = 900;
    r.stallCck = 77;
    r.pollStallCck = 11;
    r.nastyCck = 5;
    r.pollNastyCck = 2;
    EXPECT_EQ(FrameTimingCsvLine(r), "E9K-PHASE,7,1,30,41,250,2,1234,3,56,4,900,77,11,5,2");
    EXPECT_EQ(FrameTimingSiteCsvLine({0xC0CBE4, 2, 10, 5000, 900}),
              "E9K-SITE,2,c0cbe4,10,5000,900");
    EXPECT_EQ(FrameTimingCsvHeader().rfind("E9K-TIMING,1,", 0), 0u);
}

TEST(FrameTimingTest, JsonHasPhasesSitesByTimeAndRecentFrames)
{
    FrameTimingLog log;
    for (uint32_t f = 1; f <= 5; ++f) {
        log.Add(Rec(f, 0, 100));
        log.Add(Rec(f, 1, 2000, 500, 1));
    }
    const std::vector<FrameTimingSite> sites = {{0x1000, 1, 5, 100, 30}, {0x2000, 1, 5, 2400, 600}};
    const nlohmann::json j = FrameTimingToJson(
        log, sites, [](int phase) { return phase == 1 ? std::string("draw") : std::string("top"); },
        [](uint32_t pc) { return pc == 0x2000 ? std::string("WaitBlit+$4") : std::string{}; }, 2);
    EXPECT_EQ(j["frames"], 5);
    ASSERT_EQ(j["phases"].size(), 2u);
    EXPECT_EQ(j["phases"][1]["name"], "draw");
    EXPECT_DOUBLE_EQ(j["phases"][1]["cck"]["avg"].get<double>(), 2000.0);
    EXPECT_DOUBLE_EQ(j["phases"][1]["blitterPolls"]["share"].get<double>(), 25.0);
    ASSERT_EQ(j["pollSites"].size(), 2u);
    EXPECT_EQ(j["pollSites"][0]["pc"], "00002000"); // most time first
    EXPECT_EQ(j["pollSites"][0]["where"], "WaitBlit+$4");
    EXPECT_FALSE(j["pollSites"][1].contains("where"));
    ASSERT_EQ(j["recent"].size(), 4u); // two frames of two phases
    EXPECT_EQ(j["recent"][0]["frame"], 4);
    EXPECT_EQ(j["recent"][3]["frame"], 5);
}
