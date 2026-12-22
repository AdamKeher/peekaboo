#pragma once

namespace adm::ui {

// User-facing settings for the blit overlay drawn on the emulator picture.
//
// The core tags pixels as the display fetches them with the blit that last wrote them, so the
// overlay is exact and needs no geometry: it describes only pixels that were actually shown. A
// blit into a buffer that is not on screen this frame appears when that buffer is.
//
// Lives in its own header because ownership is split, exactly as RasterOverlaySettings does: the
// controls are on DebuggerDisplayView, but Application owns the overlay itself (it owns the
// emulator the spans come from) and DebuggerView passes the settings between them.
struct BlitOverlaySettings
{
    // Master: draw the overlay, which arms the core-side provenance map - roughly 50 MB of
    // tables plus a per-fetch lookup while it is on.
    bool enabled = false;

    float opacity = 0.65f; // fill opacity
    int decayFrames = 5;   // frames a span stays visible; 1 makes a one-shot blit a flicker
};

} // namespace adm::ui
