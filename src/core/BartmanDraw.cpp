#include "BartmanDraw.h"

#include <cmath>
#include <cstring>
#include <string>

#include <fmt/format.h>

namespace adm::core::bartdraw {

const char* CmdKey(int cmd)
{
    switch (cmd) {
        case Rect:
            return "rect";
        case FilledRect:
            return "filledRect";
        case Text:
            return "text";
        default:
            return "unknown";
    }
}

Scale ScaleFor(int frameWidth, int frameHeight)
{
    Scale s;
    // PAL/NTSC widths: lores ~320-400, hires ~640-800, super-hires ~1280-1600.
    s.x = frameWidth >= 1100 ? 2.0f : frameWidth >= 560 ? 1.0f : 0.5f;
    // Line-doubled or interlaced pictures are ~400-600 tall, single-line ones ~200-300.
    s.y = frameHeight >= 380 ? 1.0f : 0.5f;
    return s;
}

nlohmann::json ToJson(const Snapshot& s, int frameWidth, int frameHeight)
{
    using nlohmann::json;
    const Scale sc = ScaleFor(frameWidth, frameHeight);
    json items = json::array();
    int rects = 0, texts = 0;
    for (const RawCmd& c : s.cmds) {
        json j{{"kind", CmdKey(c.cmd)},
               {"x0", c.x0},
               {"y0", c.y0},
               {"color", fmt::format("#{:06X}", c.rgb & 0xFFFFFFu)}};
        const auto fx = [&](int v) { return static_cast<int>(std::lround(v * sc.x)); };
        const auto fy = [&](int v) { return static_cast<int>(std::lround(v * sc.y)); };
        if (c.cmd == Text) {
            ++texts;
            j["text"] = std::string(c.text, strnlen(c.text, sizeof c.text));
            j["framebuffer"] = json{{"x", fx(c.x0)}, {"y", fy(c.y0)}};
        } else {
            ++rects;
            j["x1"] = c.x1;
            j["y1"] = c.y1;
            j["framebuffer"] =
                json{{"x0", fx(c.x0)}, {"y0", fy(c.y0)}, {"x1", fx(c.x1)}, {"y1", fy(c.y1)}};
        }
        items.push_back(std::move(j));
    }
    return json{{"count", s.cmds.size()},
                {"rects", rects},
                {"texts", texts},
                {"dropped", s.dropped},
                {"calls", s.calls},
                {"generation", s.generation},
                {"units", "hires pixels x interlaced lines (a lores pixel is 2 x 2)"},
                {"frame", json{{"width", frameWidth}, {"height", frameHeight}}},
                {"scale", json{{"x", sc.x}, {"y", sc.y}}},
                {"items", std::move(items)}};
}

} // namespace adm::core::bartdraw
