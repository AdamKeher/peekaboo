#include "DisplayGeometryOverlay.h"

#include <algorithm>
#include <cstdio>

#include "../core/AmigaCustom.h"
#include "../core/AmigaScreenMap.h"
#include "../core/BitplaneLayout.h"

namespace adm::ui {

void DrawDisplayGeometry(ImDrawList* dl, ImVec2 screenMin, ImVec2 screenMax,
                         const core::Custom& regs, const core::AmigaScreenMap& map,
                         const GeometryOverlayStyle& style)
{
    if (!dl || !map.valid || map.loresTexW <= 0.0f || map.scanTexH <= 0.0f)
        return;
    const float loresToScreen = (screenMax.x - screenMin.x) / map.loresTexW;
    const float scanToScreen = (screenMax.y - screenMin.y) / map.scanTexH;
    auto amigaToScreen = [&](int hpix, int vscan) -> ImVec2 {
        return {screenMin.x + (static_cast<float>(hpix) - map.HOrigin()) * loresToScreen,
                screenMin.y + static_cast<float>(vscan - map.vbase) * scanToScreen};
    };
    const ImU32 white = IM_COL32(255, 255, 255, 230);
    const float lineH = ImGui::GetTextLineHeight();

    // DIW/DDF register positions are always expressed in lores pixels, but the screen the program
    // actually draws is in its own resolution: a hires screen fits 2 pixels, a super-hires screen
    // 4, into each lores position. Report sizes and pixel coordinates in those native pixels so a
    // 640x256 hires screen reads as 640x256 and not 320x256.
    //
    // This is the DISPLAY's resolution (BPLCON0), which is independent of the emulator texture's
    // resolution (AmigaScreenMap::loresScale) — PuAE can render a hires screen into a lores
    // framebuffer and vice versa.
    const core::BitplaneResolution res = core::ResolutionFromBplcon0(regs.bplcon0);
    const int pxPerLores = core::ResolutionPixelsPerLores(res);
    const bool interlaced = (regs.bplcon0 & 0x0004) != 0;
    const int linesPerScan = interlaced ? 2 : 1;

    // --- Decode DIW ---
    int diw_h_start = regs.diwstrt & 0xFF;
    int diw_v_start = (regs.diwstrt >> 8) & 0xFF;
    int diw_h_stop = (regs.diwstop & 0xFF) | 0x100; // OCS: implicit bit-8 on h-stop
    int diw_v_stop_raw = (regs.diwstop >> 8) & 0xFF;
    // OCS hardware rule (matches UAE calcdiw): if bit 7 of the 8-bit vstop value
    // is 0, the actual stop line is in the 256-511 range (add 0x100).
    // e.g. PAL 256-line: raw=44 (0x2C, bit7=0) → actual 300
    //      screenshot:   raw=64 (0x40, bit7=0) → actual 320
    //      NTSC 200-line: raw=244 (0xF4, bit7=1) → stays at 244
    int diw_v_stop = diw_v_stop_raw;
    if ((diw_v_stop_raw & 0x80) == 0)
        diw_v_stop |= 0x100;

    // --- Decode DDF: registers store position in increments of 2 CCKs; multiply by 2 to get
    // CCK position ---
    int ddf_start_px = (regs.ddfstrt & 0xFE) * 2;
    int ddf_stop_px = (regs.ddfstop & 0xFE) * 2;

    // --- Draw DIW, filled or not, and its border ---
    ImVec2 diwTL = amigaToScreen(diw_h_start, diw_v_start);
    ImVec2 diwBR = amigaToScreen(diw_h_stop, diw_v_stop);

    const ImU32 diwFill = IM_COL32(60, 120, 255, 60);
    const ImU32 diwBorder = IM_COL32(60, 120, 255, 220);
    if (style.tint)
        dl->AddRectFilled(diwTL, diwBR, diwFill);
    dl->AddRect(diwTL, diwBR, diwBorder, 0.0f, 0, 1.5f);

    // --- DIW labels ---
    {
        char buf[48];
        // Top-left corner label
        snprintf(buf, sizeof(buf), "(%d,%d)", diw_h_start, diw_v_start);
        dl->AddText({diwTL.x + 3.0f, diwTL.y + 2.0f}, white, buf);

        // Bottom-right corner label (offset inward)
        snprintf(buf, sizeof(buf), "(%d,%d)", diw_h_stop, diw_v_stop);
        ImVec2 brTextPos = {diwBR.x - ImGui::CalcTextSize(buf).x - 3.0f, diwBR.y - lineH - 2.0f};
        dl->AddText(brTextPos, white, buf);

        // DIW dimensions in the screen's own pixels: in the window's middle, or under it -
        // kept on the picture where the window reaches its bottom
        int diwW = (diw_h_stop - diw_h_start) * pxPerLores;
        int diwH = (diw_v_stop - diw_v_start) * linesPerScan;
        snprintf(buf, sizeof(buf), "DIW: %dx%d %s%s", diwW, diwH, core::ResolutionName(res),
                 interlaced ? " lace" : "");
        const float x = (diwTL.x + diwBR.x) * 0.5f - ImGui::CalcTextSize(buf).x * 0.5f;
        const float y = style.sizeBelow ? std::min(diwBR.y + 3.0f, screenMax.y - lineH - 3.0f)
                                        : (diwTL.y + diwBR.y) * 0.5f - lineH * 0.5f;
        dl->AddText({x, y}, white, buf);
    }

    // --- Draw DDF dashed vertical lines ---
    const ImU32 orange = IM_COL32(255, 165, 0, 220);
    const float dashLen = 6.0f;
    const float gapLen = 4.0f;

    auto drawDashedVertical = [&](float x, ImU32 col) {
        float y = screenMin.y;
        while (y < screenMax.y) {
            float yEnd = std::min(y + dashLen, screenMax.y);
            dl->AddLine({x, y}, {x, yEnd}, col, 1.5f);
            y += dashLen + gapLen;
        }
    };

    ImVec2 ddfStartScreen = amigaToScreen(ddf_start_px, 0);
    ImVec2 ddfStopScreen = amigaToScreen(ddf_stop_px, 0);
    drawDashedVertical(ddfStartScreen.x, orange);
    drawDashedVertical(ddfStopScreen.x, orange);

    // --- DDF labels ---
    {
        char buf[32];
        // Below DDF start line (show CCK position = raw register × 2)
        snprintf(buf, sizeof(buf), "DDFSTRT: %d", ddf_start_px);
        dl->AddText({ddfStartScreen.x + 3.0f, screenMax.y - lineH - 3.0f}, orange, buf);

        // Above DDF stop line (show CCK position = raw register × 2)
        snprintf(buf, sizeof(buf), "DDFSTOP: %d", ddf_stop_px);
        dl->AddText({ddfStopScreen.x + 3.0f, screenMin.y + 3.0f}, orange, buf);

        // Above DIW box: DDF fetch width, in the screen's own pixels.
        // DDFSTOP marks the START of the last fetch word, so the span covers 16 extra lores
        // pixels. That +16 holds in lores units for every resolution: hires/super-hires fetch
        // more words over the same span rather than covering more lores pixels, so scaling
        // the lores span by pxPerLores yields the native width (e.g. $3C/$D4 → 640 hires px).
        int ddfW = (ddf_stop_px - ddf_start_px + 16) * pxPerLores;
        snprintf(buf, sizeof(buf), "DDF: %dpx", ddfW);
        float ddfLabelX =
            (ddfStartScreen.x + ddfStopScreen.x) * 0.5f - ImGui::CalcTextSize(buf).x * 0.5f;
        dl->AddText({ddfLabelX, diwTL.y - lineH - 3.0f}, orange, buf);
    }
}

} // namespace adm::ui
