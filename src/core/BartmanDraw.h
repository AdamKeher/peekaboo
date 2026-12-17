#pragma once

#include <cstdint>
#include <vector>

#include <nlohmann/json.hpp>

namespace adm::core::bartdraw {

// One drawing command as the core keeps it (patch 1520, adm_dd_entry_t): what a program built
// with Bartman's vscode-amiga-debug support drew with debug_rect(), debug_filled_rect() or
// debug_text() since its last debug_clear(). Must match the core's layout exactly.
struct RawCmd
{
    int16_t x0, y0, x1, y1; // text: x1/y1 = x0/y0
    uint32_t rgb;           // 0x00RRGGBB
    uint8_t cmd;            // Cmd
    uint8_t pad[3];
    char text[64]; // NUL-terminated
};
static_assert(sizeof(RawCmd) == 80, "RawCmd must match adm_dd_entry_t (80 bytes)");

inline constexpr int kMaxCmds = 1024; // the core's list size

enum Cmd : uint8_t { Rect = 1, FilledRect = 2, Text = 3 };

const char* CmdKey(int cmd); // "rect", "filledRect", "text"

struct Snapshot
{
    std::vector<RawCmd> cmds;
    uint32_t generation = 0; // moves on every change
    uint32_t dropped = 0;    // commands past the list's end since the last clear
    uint32_t calls = 0;      // every drawing call ever made, clears included
};

// Bartman's coordinates are hires pixels by interlaced lines (a lores pixel is 2 units each
// way). The core's picture may be lores, hires or super-hires wide, line-doubled or not, so a
// unit becomes this many framebuffer pixels: x 0.5/1/2 by width, y 0.5/1 by height.
struct Scale
{
    float x = 1.0f;
    float y = 1.0f;
};
Scale ScaleFor(int frameWidth, int frameHeight);

// The text height in Bartman units (a lores 8-line font).
inline constexpr float kTextUnits = 16.0f;

// The MCP shape: counts, the coordinate convention, the scale for this frame size, and every
// command with its colour as "#RRGGBB" and its corners in framebuffer pixels.
nlohmann::json ToJson(const Snapshot& s, int frameWidth, int frameHeight);

} // namespace adm::core::bartdraw
