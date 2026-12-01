#pragma once

#include <imgui.h>

namespace adm::core {
struct AmigaScreenMap;
struct Custom;
} // namespace adm::core

namespace adm::ui {

// How the display window and the data fetch are drawn over a picture of the emulator's frame
struct GeometryOverlayStyle
{
    // The display window filled with a tint as well as outlined
    bool tint = true;
    // Its size and mode ("DIW: 320x256 lores") under the window, in the border, rather than in
    // its middle over the picture
    bool sizeBelow = false;
};

// The Display window's Geometry overlay: the DIW outlined, its corners labelled with their
// positions and its size and mode written on it, and the DDF fetch as dashed lines down the
// picture at its start and stop, the fetch width over the window. `map` places Amiga
// coordinates on the picture between `screenMin` and `screenMax`; the text is in the current
// font.
void DrawDisplayGeometry(ImDrawList* dl, ImVec2 screenMin, ImVec2 screenMax,
                         const core::Custom& regs, const core::AmigaScreenMap& map,
                         const GeometryOverlayStyle& style = {});

} // namespace adm::ui
