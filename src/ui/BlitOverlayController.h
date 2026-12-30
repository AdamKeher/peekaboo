#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <optional>
#include <vector>

#include <imgui.h>

#include "../core/BlitProfiler.h"
#include "BlitOverlaySettings.h"
#include "views/BlitterVisOverlay.h"

namespace adm::core {
class UserPreferences;
} // namespace adm::core

namespace adm::ui {

class BlitterView;
class DebuggerView;
class EmulatorView;

/**
 * @brief The one thing the overlay cannot do for itself.
 *
 * Pinning a blit also pushes it at the Blitter Minterm window, which is resolved through the
 * profiler and that window - neither of which this overlay otherwise touches.
 */
struct BlitOverlayOps
{
    std::function<void(uint32_t lRef)> syncMintermToBlit;
};

/**
 * @brief Draws the blit overlay on the emulator display, picks blits back out of it, and decides
 *        which blit the other views highlight.
 *
 * The overlay is the core's provenance fill - every pixel the display fetched, tagged with the
 * blit that last wrote it; see the comment above Draw() in the .cpp. Owns that overlay, a short
 * history of recent frames' blits so a pixel blitted a few frames back still names its blit, and
 * the references that decide what is emphasised and what the scrubber is told.
 *
 * Extracted from Application.
 */
class BlitOverlayController
{
public:
    /// All four are owned by Application and outlive this object; any may be null.
    void Init(EmulatorView* emulatorView, DebuggerView* debuggerView, BlitterView* blitterView,
              core::BlitProfiler* blitProfiler, core::UserPreferences* userPrefs,
              BlitOverlayOps ops);

    // Applies the debugger panel's settings to the core (allocating/freeing its ~50 MB of
    // tables), to the overlay's texture, and to its opacity/decay.
    void SetSettings(const BlitOverlaySettings& settings);

    // Arms/disarms the core's capture of the words each blit writes, which is what the
    // Blitter window's Data column and the scrubber's blit tooltip render.
    void SetDestCaptureEnabled(bool enabled);

    // Reconciles that arming with the checkbox and the saved preference; called each frame.
    void SyncDestCapture();

    // Same, for the overlay's provenance map: a core reload drops the arming silently.
    void SyncProvenance();

    /// Repaint the provenance overlay from this frame's spans, and remember this frame's blits
    /// for the pick. Call after the blit profiler has taken the frame.
    void UpdateProvenance(AmigaEmulator& emu);

    void Draw(ImDrawList* dl, ImVec2 imgMin, ImVec2 imgMax);

    /// Which blit the scrubber has hovered or pinned (UINT32_MAX = none).
    void SetActiveBlitLRef(uint32_t lRef) { m_activeBlitLRef = lRef; }

    /// The row under the mouse in the Blitter Operations window (UINT32_MAX = none). The
    /// scrubber relays that hover too, but only while the scrubber is on screen; this is what
    /// keeps the highlight working when it is closed or behind another tab.
    void SetBlitterRowHover(uint32_t lRef) { m_blitterRowLRef = lRef; }

    /// The blit the other views highlight (Memory Map, Bitplanes), or null: the scrubber's
    /// hovered or pinned blit, else the Blitter Operations row under the mouse, else an earlier
    /// frame's blit whose pixels the mouse is over on the picture. Valid for the rest of the UI
    /// frame.
    const core::BlitRecord* ResolveActiveBlit() const;

    /// Whether the overlay showed this blit's pixels in the frame just run; nullopt while the
    /// overlay is off, when it knows nothing.
    std::optional<bool> IsBlitOnScreen(uint32_t blitId) const;

private:
    // One frame's blits as they ran. Copied without their captured words: nothing here reads
    // them, and holding them would pin the profiler's reusable buffers.
    struct RecentFrame
    {
        uint64_t frame = 0;
        std::vector<core::BlitRecord> blits; // ascending blitId
    };

    // A blit found in the history, and how many frames before the current one it ran.
    struct RecentHit
    {
        const core::BlitRecord* rec = nullptr;
        uint64_t framesAgo = 0;
    };

    void RememberBlits(uint64_t frame);
    RecentHit FindRecentBlit(uint32_t blitId) const;
    const core::BlitRecord* FindInCurrentFrame(uint32_t lRef) const;

    // Reverse of the overlay: turns the point under the cursor back into the blit that wrote it,
    // highlighting it in the scrubber on hover and pinning it on Alt+click.
    void PickBlit(ImVec2 imgMin, ImVec2 imgMax);

    // Lets go of everything the pick holds: the scrubber's highlight, if the pick set it, and
    // an earlier frame's blit.
    void ReleasePick();

    EmulatorView* m_emulatorView = nullptr;
    DebuggerView* m_debuggerView = nullptr;
    BlitterView* m_blitterView = nullptr;
    core::BlitProfiler* m_blitProfiler = nullptr;
    core::UserPreferences* m_userPrefs = nullptr;
    BlitOverlayOps m_ops;

    // The scrubber's hovered or pinned blit, and the Blitter Operations row under the mouse
    // (UINT32_MAX = none). See ResolveActiveBlit for which wins.
    uint32_t m_activeBlitLRef = UINT32_MAX;
    uint32_t m_blitterRowLRef = UINT32_MAX;

    // Fetch-time blit provenance overlay: the core tags pixels as the display fetches them, so
    // no coordinate reconstruction is involved.
    BlitterVisOverlay m_blitVisOverlay;

    // The last second's blits, newest at the back. A double- or triple-buffered screen shows a
    // blit a frame or two after it ran, and a pixel keeps its id while it decays, so the
    // current frame's records alone would leave most of the fill unpickable.
    static constexpr size_t kRecentFrames = 50;
    std::deque<RecentFrame> m_recent;

    // Blit last pushed into the scrubber's highlight channel by the pick (UINT32_MAX = none).
    // Tracked so the pick only writes that shared channel while it actually owns it, instead
    // of clearing a highlight the Blitter Operations window set.
    uint32_t m_provenancePickLRef = UINT32_MAX;

    // An earlier frame's blit under the mouse (id 0 = none), copied so it outlives the history
    // moving on, and the UI frame it was last seen in: the pick does not run while the picture
    // is not drawn, and a stale pick must not keep the other views highlighting.
    uint32_t m_olderPickId = 0;
    int m_olderPickUiFrame = -1;
    core::BlitRecord m_olderPick{};
};

} // namespace adm::ui
