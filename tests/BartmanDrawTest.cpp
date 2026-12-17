#include <gtest/gtest.h>

#include <cstddef>
#include <cstring>

#include <nlohmann/json.hpp>

#include "core/BartmanDraw.h"

using namespace adm::core::bartdraw;

namespace {

RawCmd MakeCmd(uint8_t cmd, int16_t x0, int16_t y0, int16_t x1, int16_t y1, uint32_t rgb,
               const char* text = nullptr)
{
    RawCmd c{};
    c.cmd = cmd;
    c.x0 = x0;
    c.y0 = y0;
    c.x1 = x1;
    c.y1 = y1;
    c.rgb = rgb;
    if (text)
        std::strncpy(c.text, text, sizeof c.text - 1);
    return c;
}

} // namespace

// The core copies adm_dd_entry_t out byte for byte: the offsets are part of the contract.
TEST(BartmanDraw, RawCmdLayoutMatchesTheCore)
{
    EXPECT_EQ(offsetof(RawCmd, x0), 0u);
    EXPECT_EQ(offsetof(RawCmd, y0), 2u);
    EXPECT_EQ(offsetof(RawCmd, x1), 4u);
    EXPECT_EQ(offsetof(RawCmd, y1), 6u);
    EXPECT_EQ(offsetof(RawCmd, rgb), 8u);
    EXPECT_EQ(offsetof(RawCmd, cmd), 12u);
    EXPECT_EQ(offsetof(RawCmd, text), 16u);
}

// Bartman units are hires pixels by interlaced lines; the framebuffer's own resolution decides
// how many of its pixels one unit is.
TEST(BartmanDraw, ScaleFollowsTheFramebufferResolution)
{
    EXPECT_FLOAT_EQ(ScaleFor(720, 568).x, 1.0f); // PuAE's default: hires, line-doubled
    EXPECT_FLOAT_EQ(ScaleFor(720, 568).y, 1.0f);
    EXPECT_FLOAT_EQ(ScaleFor(360, 284).x, 0.5f); // lores, single lines
    EXPECT_FLOAT_EQ(ScaleFor(360, 284).y, 0.5f);
    EXPECT_FLOAT_EQ(ScaleFor(1440, 568).x, 2.0f); // super-hires
    EXPECT_FLOAT_EQ(ScaleFor(768, 288).y, 0.5f);  // hires, single lines
}

TEST(BartmanDraw, JsonListsEveryCommandInBothSpaces)
{
    Snapshot s;
    s.generation = 7;
    s.calls = 12;
    s.cmds = {MakeCmd(FilledRect, 400, 400, 800, 440, 0x00FF00),
              MakeCmd(Rect, 180, 380, 800, 440, 0x0000FF),
              MakeCmd(Text, 260, 418, 0, 0, 0xFF00FF, "This is a debug overlay")};
    const nlohmann::json j = ToJson(s, 360, 284); // a lores, single-line picture
    EXPECT_EQ(j["count"], 3);
    EXPECT_EQ(j["rects"], 2);
    EXPECT_EQ(j["texts"], 1);
    EXPECT_EQ(j["calls"], 12);
    EXPECT_EQ(j["generation"], 7);
    ASSERT_EQ(j["items"].size(), 3u);
    EXPECT_EQ(j["items"][0]["kind"], "filledRect");
    EXPECT_EQ(j["items"][0]["color"], "#00FF00");
    EXPECT_EQ(j["items"][0]["framebuffer"]["x0"], 200); // 400 units at half scale
    EXPECT_EQ(j["items"][0]["framebuffer"]["y1"], 220);
    EXPECT_EQ(j["items"][2]["kind"], "text");
    EXPECT_EQ(j["items"][2]["text"], "This is a debug overlay");
    EXPECT_FALSE(j["items"][2].contains("x1"));
    EXPECT_EQ(j["items"][2]["framebuffer"]["x"], 130);
}
