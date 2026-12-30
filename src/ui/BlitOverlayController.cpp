#include "BlitOverlayController.h"

#include <algorithm>

#include "../core/UserPreferences.h"
#include "views/BlitterView.h"
#include "views/DebuggerView.h"
#include "views/EmulatorView.h"

namespace adm::ui {

void BlitOverlayController::Init(EmulatorView* emulatorView, DebuggerView* debuggerView,
                                 BlitterView* blitterView, core::BlitProfiler* blitProfiler,
                                 core::UserPreferences* userPrefs, BlitOverlayOps ops)
{
    m_emulatorView = emulatorView;
    m_debuggerView = debuggerView;
    m_blitterView = blitterView;
    m_blitProfiler = blitProfiler;
    m_userPrefs = userPrefs;
    m_ops = std::move(ops);
}

const core::BlitRecord* BlitOverlayController::FindInCurrentFrame(uint32_t lRef) const
{
    if (lRef == UINT32_MAX || !m_blitProfiler)
        return nullptr;
    for (const auto& r : m_blitProfiler->GetCurrentFrame()) {
        if (r.lRef == lRef)
            return &r;
    }
    return nullptr;
}

// The scrubber's channel already carries a Blitter Operations hover while the scrubber is drawn,
// so the row hover only decides anything when it is not. The overlay's own pick of an earlier
// frame's blit comes last: this frame's blits all have bars in the scrubber, and a hover over one
// of those reaches here through the scrubber's channel.
const core::BlitRecord* BlitOverlayController::ResolveActiveBlit() const
{
    if (const core::BlitRecord* r = FindInCurrentFrame(m_activeBlitLRef))
        return r;
    if (const core::BlitRecord* r = FindInCurrentFrame(m_blitterRowLRef))
        return r;
    if (m_olderPickId != 0 && m_olderPickUiFrame >= ImGui::GetFrameCount() - 1)
        return &m_olderPick;
    return nullptr;
}

std::optional<bool> BlitOverlayController::IsBlitOnScreen(uint32_t blitId) const
{
    auto* emu = m_emulatorView ? m_emulatorView->GetEmulator() : nullptr;
    if (!emu || !m_debuggerView || !m_debuggerView->GetBlitOverlaySettings().enabled ||
        !emu->IsBlitterVisEnabled())
        return std::nullopt;
    return m_blitVisOverlay.HasSpansThisFrame(blitId);
}

void BlitOverlayController::UpdateProvenance(AmigaEmulator& emu)
{
    m_blitVisOverlay.Update(emu);
    RememberBlits(emu.GetTotalFrameCount());
}

void BlitOverlayController::RememberBlits(uint64_t frame)
{
    if (!m_blitProfiler)
        return;

    // The timeline went back (a rewind, a loaded state): what was remembered is from a future
    // that no longer happens.
    if (!m_recent.empty() && frame < m_recent.back().frame)
        m_recent.clear();
    while (!m_recent.empty() && frame - m_recent.front().frame >= kRecentFrames)
        m_recent.pop_front();

    // Paused, the profiler can hand over the same frame again as it grows; it replaces the
    // frame's entry rather than adding another.
    if (m_recent.empty() || m_recent.back().frame != frame) {
        RecentFrame f;
        if (m_recent.size() >= kRecentFrames) {
            f = std::move(m_recent.front()); // keep its capacity
            m_recent.pop_front();
        }
        f.frame = frame;
        m_recent.push_back(std::move(f));
    }

    auto& blits = m_recent.back().blits;
    blits.clear();
    for (const auto& r : m_blitProfiler->GetCurrentFrame()) {
        if (r.blitId == 0)
            continue; // a core without ids: no pixel could name it
        blits.push_back(r);
        blits.back().destWords.reset();
        for (auto& words : blits.back().channelWords)
            words.reset();
    }
    std::sort(blits.begin(), blits.end(), [](const core::BlitRecord& x, const core::BlitRecord& y) {
        return x.blitId < y.blitId;
    });
}

BlitOverlayController::RecentHit BlitOverlayController::FindRecentBlit(uint32_t blitId) const
{
    if (blitId == 0 || m_recent.empty())
        return {};
    const uint64_t now = m_recent.back().frame;
    for (auto it = m_recent.rbegin(); it != m_recent.rend(); ++it) {
        const auto& blits = it->blits;
        auto found =
            std::lower_bound(blits.begin(), blits.end(), blitId,
                             [](const core::BlitRecord& r, uint32_t id) { return r.blitId < id; });
        if (found != blits.end() && found->blitId == blitId)
            return {&*found, now - it->frame};
    }
    return {};
}

void BlitOverlayController::SetSettings(const BlitOverlaySettings& settings)
{
    auto* emu = m_emulatorView ? m_emulatorView->GetEmulator() : nullptr;

    if (emu)
        emu->SetBlitterVisEnabled(settings.enabled);
    if (!settings.enabled) {
        m_blitVisOverlay.Reset(); // don't hold a frame-sized RGBA buffer while switched off
        m_recent.clear();
    }

    m_blitVisOverlay.SetOpacity(settings.opacity);
    m_blitVisOverlay.SetDecayFrames(settings.decayFrames);
}

void BlitOverlayController::SetDestCaptureEnabled(bool enabled)
{
    auto* emu = m_emulatorView ? m_emulatorView->GetEmulator() : nullptr;
    if (emu)
        emu->SetBlitDataCaptureEnabled(enabled);
    SyncDestCapture();
}

// Keeps the core's capture arming, the Blitter window's checkbox and the saved preference in
// agreement. Runs every frame because the core is loaded long after preferences are restored,
// and a core reload drops the arming without telling anyone.
void BlitOverlayController::SyncDestCapture()
{
    if (!m_blitterView || !m_debuggerView)
        return;
    auto* emu = m_emulatorView ? m_emulatorView->GetEmulator() : nullptr;
    const bool supported = emu && emu->HasBlitDataCapture();

    // Two mirrors: the Display panel owns the control, the Blitter window still needs the state
    // to decide whether to show (and make room for) its Data column.
    m_debuggerView->SetBlitCaptureDestDataSupported(supported);
    m_blitterView->SetCaptureDestDataSupported(supported);
    if (!supported) {
        m_debuggerView->SetBlitCaptureDestData(false);
        m_blitterView->SetCaptureDestData(false);
        return;
    }

    const bool want = m_userPrefs->Get().captureBlitDestData;
    if (emu->IsBlitDataCaptureEnabled() != want)
        emu->SetBlitDataCaptureEnabled(want);
    const bool on = emu->IsBlitDataCaptureEnabled();
    m_debuggerView->SetBlitCaptureDestData(on);
    m_blitterView->SetCaptureDestData(on);
}

// Keeps the core's provenance arming in agreement with the overlay's settings.
//
// The same reason SyncBlitDestCapture exists: retro_load_game resets the core's debug toggles
// without telling anyone, so an overlay left switched on goes quietly dead after a disk swap and
// the panel keeps claiming it is showing something. One bool compare a frame buys that back.
void BlitOverlayController::SyncProvenance()
{
    auto* emu = m_emulatorView ? m_emulatorView->GetEmulator() : nullptr;
    if (!emu || !m_debuggerView)
        return;

    const bool want = m_debuggerView->GetBlitOverlaySettings().enabled;
    if (emu->IsBlitterVisEnabled() != want)
        emu->SetBlitterVisEnabled(want);
}

// The blit overlay: the provenance fill.
//
// The core tags each pixel with the blit that last wrote it as the display fetches it, so the
// fill is the ground truth of what the blitter put on screen, with no geometry to reconstruct and
// so nothing for scrolling, modulos, fetch mode or dual playfield to get wrong. It shows a blit
// when its pixels are shown: one into a buffer that is not on screen this frame appears a frame or
// two later on a double- or triple-buffered screen, when its buffer comes on, and the pick names
// it then from the recent-frame history.
void BlitOverlayController::Draw(ImDrawList* dl, ImVec2 imgMin, ImVec2 imgMax)
{
    if (!m_emulatorView->IsRunning())
        return;

    auto* emu = m_emulatorView->GetEmulator();
    if (!emu)
        return;

    if (!m_debuggerView->GetBlitOverlaySettings().enabled || !emu->IsBlitterVisEnabled()) {
        ReleasePick();
        m_debuggerView->SetBlitOverlayStats(0, 0, 0, 0);
        return;
    }

    // Keep the blit the other views are highlighting bright while the rest dim.
    const core::BlitRecord* active = ResolveActiveBlit();
    m_blitVisOverlay.SetIsolatedBlitId(active ? active->blitId : 0);
    m_blitVisOverlay.Draw(dl, imgMin, imgMax);

    // How many of this frame's blits the display showed this frame, and how many earlier ones
    // it showed besides - on a double-buffered screen, most of what is on show.
    const auto& records = m_blitProfiler->GetCurrentFrame();
    int shown = 0;
    for (const auto& r : records) {
        if (m_blitVisOverlay.HasSpansThisFrame(r.blitId))
            ++shown;
    }
    const int earlier = std::max(0, m_blitVisOverlay.GetPaintedBlitCount() - shown);
    m_debuggerView->SetBlitOverlayStats(m_blitVisOverlay.GetLastSpanCount(), shown,
                                        static_cast<int>(records.size()), earlier);

    PickBlit(imgMin, imgMax);
}

void BlitOverlayController::ReleasePick()
{
    // Release the scrubber's highlight if the pick still owns it, or a stale highlight would
    // outlive the overlay that set it.
    if (m_provenancePickLRef != UINT32_MAX) {
        m_provenancePickLRef = UINT32_MAX;
        m_debuggerView->SetHighlightedBlit(UINT32_MAX);
    }
    m_olderPickId = 0;
}

// The overlay read backwards: a point on the picture resolves to the blit that wrote it. The id
// map is exact -- every pixel carries the id of the blit it was fetched from, so there is no
// geometry and no guessing which plane or buffer it came from.
//
// A blit from this frame is highlighted in the frame scrubber on hover, and Alt+click pins its
// detail panel and syncs the other time-aware windows to it. Alt is the modifier because a plain
// left click over the picture grabs the Amiga mouse; the capture blocker (see
// SetMouseCaptureBlocker) stands the capture down while Alt is held and the overlay is on. A blit
// from an earlier frame has no bar in the scrubber, so it is held here for ResolveActiveBlit
// instead, which still lights it up in the Memory Map and the Bitplanes tiles.
void BlitOverlayController::PickBlit(ImVec2 imgMin, ImVec2 imgMax)
{
    const float spanX = imgMax.x - imgMin.x;
    const float spanY = imgMax.y - imgMin.y;

    const bool overPicture = ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows) &&
                             ImGui::IsMouseHoveringRect(imgMin, imgMax) && spanX > 0.0f &&
                             spanY > 0.0f;

    uint32_t blitId = 0;
    const int texW = m_blitVisOverlay.GetTexWidth();
    const int texH = m_blitVisOverlay.GetTexHeight();
    if (overPicture && texW > 0 && texH > 0) {
        const ImVec2 mouse = ImGui::GetIO().MousePos;
        const int px = static_cast<int>((mouse.x - imgMin.x) / spanX * static_cast<float>(texW));
        const int py = static_cast<int>((mouse.y - imgMin.y) / spanY * static_cast<float>(texH));
        blitId = m_blitVisOverlay.BlitIdAt(px, py);
    }

    const core::BlitRecord* hit = nullptr;
    bool current = false;
    uint64_t framesAgo = 0;
    if (blitId != 0) {
        for (const auto& r : m_blitProfiler->GetCurrentFrame()) {
            if (r.blitId == blitId) {
                hit = &r;
                current = true;
                break;
            }
        }
        if (!hit) {
            const RecentHit older = FindRecentBlit(blitId);
            hit = older.rec;
            framesAgo = older.framesAgo;
        }
    }

    if (hit && !current) {
        if (m_olderPickId != blitId) {
            m_olderPick = *hit;
            m_olderPickId = blitId;
        }
        m_olderPickUiFrame = ImGui::GetFrameCount();
    } else {
        m_olderPickId = 0;
    }

    if (blitId != 0) {
        ImGui::BeginTooltip();
        ImGui::TextColored(ImVec4(0.55f, 1.0f, 0.65f, 1.0f), "Blit #%u", blitId);
        ImGui::Separator();
        if (hit) {
            if (current)
                ImGui::Text("L-Ref:  %u  (line %u, clock %u)", hit->lRef, hit->startLine,
                            hit->startClock);
            else
                ImGui::Text("Ran:    %llu frame%s ago  (line %u, clock %u)",
                            static_cast<unsigned long long>(framesAgo), framesAgo == 1 ? "" : "s",
                            hit->startLine, hit->startClock);
            ImGui::Text("Size:   %u x %u words", hit->rows, hit->wordsPerRow);
            ImGui::Text("Dest:   $%08X", hit->raw.bltdpt);
            ImGui::Text("Source: %s%s", hit->raw.fromCopper ? "Copper" : "CPU",
                        hit->lineMode ? " (line draw)" : "");
            ImGui::Text("Minterm: $%02X", hit->minterm);
            ImGui::Separator();
            if (current)
                ImGui::TextDisabled("Alt+click to pin this blit in the Frame Scrubber");
            else
                ImGui::TextDisabled("Not in the Frame Scrubber, which holds this frame's blits");
        } else {
            ImGui::TextDisabled("Ran more than %d frames ago: no record kept",
                                static_cast<int>(kRecentFrames));
        }
        ImGui::EndTooltip();
    }

    // Only touch the scrubber's highlight channel while the pick owns it: writing every frame
    // would stomp a highlight coming from a Blitter Operations row hover.
    const uint32_t lRef = current ? hit->lRef : UINT32_MAX;
    if (lRef != m_provenancePickLRef) {
        m_provenancePickLRef = lRef;
        m_debuggerView->SetHighlightedBlit(lRef);
    }

    if (current && ImGui::GetIO().KeyAlt && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
        m_debuggerView->PinBlit(lRef);
        m_debuggerView->JumpToLRef(lRef);
        if (m_ops.syncMintermToBlit)
            m_ops.syncMintermToBlit(lRef);
    }
}

} // namespace adm::ui
