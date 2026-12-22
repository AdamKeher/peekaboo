#pragma once

#include <imgui.h>
#include <algorithm>
#include <cstdint>
#include <string>

#include <fmt/format.h>

namespace adm::ui {

// One horizontal bar of the DMA Stats and CPU Waits windows: `value` of `max` filled in
// `colour`, the label at the left, the count at the right, and a tick at `peak` (0: none).
inline void DrawDmaBar(ImDrawList* dl, const char* label, uint32_t value, uint32_t max,
                       ImU32 colour, float peak, ImVec2 pos, float width, float height)
{
    dl->AddRectFilled(pos, {pos.x + width, pos.y + height}, IM_COL32(30, 30, 30, 255));

    if (max > 0 && value > 0) {
        const float fill =
            std::min(width, static_cast<float>(value) / static_cast<float>(max) * width);
        dl->AddRectFilled(pos, {pos.x + fill, pos.y + height}, colour);
    }

    if (max > 0 && peak > 0.0f) {
        const float x = pos.x + std::min(width, peak / static_cast<float>(max) * width);
        dl->AddLine({x, pos.y + 1.0f}, {x, pos.y + height - 1.0f}, IM_COL32(255, 255, 255, 140),
                    1.5f);
    }

    const float fontSize = ImGui::GetFontSize() * 0.85f;
    const float textY = pos.y + (height - fontSize) * 0.5f;
    dl->AddText(ImGui::GetFont(), fontSize, {pos.x + 4.0f, textY}, IM_COL32(255, 255, 255, 220),
                label);

    const std::string count = fmt::format("{}", value);
    const float countW = ImGui::CalcTextSize(count.c_str()).x * 0.85f;
    dl->AddText(ImGui::GetFont(), fontSize, {pos.x + width - countW - 4.0f, textY},
                IM_COL32(255, 255, 255, 180), count.c_str());
}

} // namespace adm::ui
