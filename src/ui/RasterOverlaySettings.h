#pragma once

#include <cstdint>

namespace adm::ui {

// User-facing settings for the Copper / DMA raster ("beam view") overlay.
//
// Lives in its own header because ownership is split: the controls are on DebuggerDisplayView,
// but Application owns the overlay itself (it owns the emulator the DMA record comes from) and
// DebuggerView passes the settings between them through a forward declaration.
//
// Adapted from the ENGINE9000 debugger by alpine9000 -- see core/CopperRaster.h and PATCHES.md.
struct RasterSettings
{
    bool enabled = false;
    // ENGINE9000's Copper visualiser: the beam view's layout (the picture inset in the whole
    // beam, blanking included) with the Copper layer alone, opaque, and a legend beside or under
    // it. One or the other with `enabled` (they share the raster); `enabled` wins if both are set.
    // Not saved, like the other picture overlays (Geometry, Sprite BBoxes).
    bool copperOverlay = false;
    bool showCopper = true;
    bool showWaitSpans = false; // dense: a WAIT can span most of a line
    bool showCopperWanted = true;
    bool showBlanking = true;
    bool showGeometryEvents = true;
    bool showCpuWaits = false; // where the CPU waited for the bus (core 1.113.0)
    // The scanline each checkpoint ($FC0020) was written on, named, with its phase's length.
    bool showCheckpoints = false;
    // Bit per DMARECORD_*; bit 0 (idle) unused. Zero = draw no DMA at all, which is the
    // default: a slot lands on nearly every colour clock and buries the picture underneath.
    uint16_t channelMask = 0;
    float opacity = 0.6f;
};

} // namespace adm::ui
