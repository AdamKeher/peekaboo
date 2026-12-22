#pragma once

#include <cstdint>
#include <functional>
#include <vector>

#include "../../core/DisplayPlanes.h"
#include "../../core/UserPreferences.h"
#include "AddressActions.h"

typedef unsigned int GLuint;

namespace adm::ui {

class EmulatorView;

// The Bitplanes window's Display tab: the planes the emulator window's picture was drawn from,
// each as the picture shows it with that plane soloed, then all of them together. Made from the
// core's index frame (core/DisplayPlanes.h), so it is the last whole frame exactly as drawn and
// cropped as the emulator window crops it - not a decode of memory from the registers, which is
// the Decoder tab (BitplanesView).
//
// The index capture costs the core a little per bitplane fetch and turns WinUAE's display
// optimisations off, so it is on only while the Bitplanes window is on screen (HoldCapture each
// frame it is, ReleaseCapture each frame it isn't) - and left alone if something else had it on.
// Switching it off drops the core's frame; the one built here stays until the machine runs.
class BitplaneDisplayView
{
public:
    explicit BitplaneDisplayView(EmulatorView* emulatorView);
    ~BitplaneDisplayView();

    void Draw();
    void Clear();
    // The core's index capture: on while the window shows, given back (if this view switched it
    // on) while it doesn't.
    void HoldCapture();
    void ReleaseCapture();

    void SetOnJumpToMemory(std::function<void(uint32_t)> cb) { m_onJumpToMemory = std::move(cb); }
    void SetAddressContext(const AddressActionContext* ctx) { m_addrCtx = ctx; }
    void SetUserPreferences(core::UserPreferences* preferences);

private:
    enum class State {
        NotRunning,  // no machine
        Unsupported, // the core has no index frame
        Waiting,     // capture on, no whole frame since
        Ready,
    };

    EmulatorView* m_emulatorView;
    core::UserPreferences* m_userPreferences = nullptr;
    std::function<void(uint32_t)> m_onJumpToMemory;
    const AddressActionContext* m_addrCtx = nullptr;

    // ---- settings (persisted: UserPreferences::BitplaneDisplayPrefs) ----
    bool m_palette = true;
    bool m_fitToWindow = true;
    float m_zoom = 1.0f;
    bool m_lockAspect = false;
    bool m_magnifier = true;

    // ---- capture ----
    bool m_ownsCapture = false; // this tab switched the core's index capture on

    // ---- the frame ----
    State m_state = State::NotRunning;
    core::DisplayPlanesFrame m_frame;
    bool m_partial = false; // the machine stopped mid-frame: no register writes to replay
    uint64_t m_frameNumber = 0;
    uint64_t m_frameSession = 0;
    uint8_t m_bitplaneMask = 0xFF; // the Display window's mask, as the frame was taken
    uint64_t m_builtSignature = 0;
    bool m_builtValid = false;
    bool m_texturesPalette = true; // what the textures were painted with

    // Scratch, kept to avoid reallocating 2.3 MB a frame.
    std::vector<adm::AmigaEmulator::IndexLineHeader> m_headers;
    std::vector<uint8_t> m_pixels;
    std::vector<adm::AmigaEmulator::RegWriteEvent> m_writes;
    std::vector<uint8_t> m_rgba;

    // ---- textures: one a plane, then the composite ----
    static constexpr int kTiles = core::kDisplayPlanesMax + 1;
    GLuint m_tex[kTiles] = {};
    int m_texW[kTiles] = {};
    int m_texH[kTiles] = {};

    // ---- hover: the pixel under the mouse on any tile, drawn as a crosshair on every tile ----
    int m_hoverX = -1, m_hoverY = -1;         // this frame's, as the tiles are drawn
    int m_lastHoverX = -1, m_lastHoverY = -1; // last frame's, which the tiles draw

    void Refresh();
    uint64_t Signature() const;
    void UploadTextures();
    void FreeTextures();

    void DrawToolbar();
    void DrawStatus();
    void DrawTiles();
    void DrawTileHeader(int tile);
    void DrawPixelTooltip(int tile, int x, int y);
    void DrawPtrLink(const char* idSuffix, uint32_t addr);

    core::UserPreferences::Preferences::BitplaneDisplayPrefs CurrentPreferences() const;
    void ApplyPreferences(const core::UserPreferences::Preferences::BitplaneDisplayPrefs& p);
};

} // namespace adm::ui
