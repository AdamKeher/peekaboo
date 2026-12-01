#pragma once

namespace adm::ui {

// What the Exocet video draws on and around the Amiga's picture, chosen in the capture window
// before a film starts and fixed for the film. This session's choice; not saved.
struct ExocetVideoLayers
{
    // In the Amiga's own border, so they cover what the display window does not
    bool palette = true;     // COLOR00-31 as each scanline showed them, down the left edge
    bool spriteLines = true; // the eight sprites' scanlines down the right edge

    // A column of its own between the picture and the grid: each bitplane as a thumbnail
    bool bitplanes = true;
    // Under the grid: the Frame Scrubber's timeline of the whole frame - free bus slots, DMA,
    // Bartman idle regions, the blits and the copper's instructions - and the frame's totals
    bool scrubber = true;

    // Over the picture, as the Display window's overlays draw them
    bool spriteBoxes = false;  // each sprite's bounding box
    bool blitFill = false;     // the pixels the blitter wrote, coloured by blit - no boxes
    bool geometry = false;     // DIW and DDF, the window untinted, its size under it
    bool copperRaster = false; // the copper's instructions where the beam was, the raster overlay
};

} // namespace adm::ui
