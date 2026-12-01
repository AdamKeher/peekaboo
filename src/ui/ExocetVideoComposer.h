#pragma once

#include <array>
#include <cstdint>
#include <deque>
#include <memory>
#include <string>
#include <vector>

#include <imgui.h>

#include "../core/AmigaScreenMap.h"
#include "../core/LinePalette.h"
#include "../core/RasterFrameMap.h"
#include "ExocetVideoLayers.h"
#include "views/ExocetMemoryView.h"

namespace adm {
class AmigaEmulator;
}

namespace adm::core {
class BlitProfiler;
class ExocetSession;
struct ExocetBlockState;
} // namespace adm::core

namespace adm::ui {

class BitplanesView;
class BlitterVisOverlay;
class CopperRasterOverlay;
class DebuggerFrameScrubberView;
class EmulatorView;
class SpritesView;

// The Exocet video: each emulated frame drawn into a 4K
// picture with what Exocet knows of it - the Amiga's picture top left, the grid top right (the
// song's order row over the row, frame, time, the four channels and every track of the groups the
// demo has enabled), and along the bottom the timeline, the memory map's bars over the drives
// (head, lamp, the tracks being read, the transfers), and Paula's four voices over the frame's DMA
// slots. The recorder hands it the frame at the frame boundary
// (AmigaEmulator::VideoCaptureOptions::compose). The layers chosen for the film
// (ExocetVideoLayers) add to the picture: the palette by scanline down its left edge and the
// sprites' scanlines down its right, in the Amiga's own border; the bitplanes in a column beside
// it; the Frame Scrubber's timeline of the frame under the grid; and over it the sprites' boxes,
// the blitter's pixels, the display geometry and the copper raster.
//
// It draws with a second ImGui context of its own, sharing the application's fonts, into an
// offscreen framebuffer it reads back; so it runs on the main thread with the GL context
// current, as the frame loop is. Made for one recording and destroyed with it, which frees the
// context and the GL objects.
class ExocetVideoComposer
{
public:
    static constexpr int kWidth = 3840;
    static constexpr int kHeight = 2160;

    ExocetVideoComposer(core::ExocetSession* session, EmulatorView* emulatorView,
                        const ExocetVideoLayers& layers);
    ~ExocetVideoComposer();
    ExocetVideoComposer(const ExocetVideoComposer&) = delete;
    ExocetVideoComposer& operator=(const ExocetVideoComposer&) = delete;

    // The frame - RGBA, top row first, `scaleX` x `scaleY` its whole-number enlargement towards
    // the shape it is shown at - composed into `out`, kWidth x kHeight RGBA top row first.
    bool Compose(const uint8_t* rgba, int width, int height, int scaleX, int scaleY,
                 std::vector<uint8_t>& out);
    // Why the last Compose failed.
    const std::string& Error() const { return m_error; }

private:
    bool EnsureResources();
    void UploadFrame(const uint8_t* rgba, int width, int height);
    // One ImGui frame of the four panels, in m_context
    void DrawPanels(int width, int height, int scaleX, int scaleY);
    // The layers on the picture, drawn where it lies in the panel
    void DrawPictureLayers(ImDrawList* dl, ImVec2 imgMin, ImVec2 imgMax);
    void DrawPaletteStrip(ImDrawList* dl, ImVec2 imgMin, ImVec2 imgMax, float stripW);
    void DrawSpriteLines(ImDrawList* dl, ImVec2 imgMin, ImVec2 imgMax, float stripW);
    // The bitplanes' column; `shape` is the width a lores pixel is shown at over a scanline's
    // height, so the thumbnails have the picture's shape
    void DrawBitplanes(float shape);
    void DrawGrid(const core::ExocetBlockState& block);
    void DrawDrives();
    void DrawPaula();
    void DrawDma();
    // The Frame Scrubber's timeline of the whole frame, with a legend
    void DrawScrubber();
    // Its title: the frame's blits, copper instructions and idle time
    std::string ScrubberTitle() const;
    // What the frame just run left in the emulator's taps, taken once a frame before the
    // panels draw - the first frame draws them twice
    void TakeFrame();
    void TakeDiskTransfers(AmigaEmulator& emu);
    void TakeAudio(AmigaEmulator& emu);
    void TakeDmaRecord(AmigaEmulator& emu);
    void TakePalette(AmigaEmulator& emu);
    // The frame's blits, copper instructions and idle markers, for the scrubber and the raster
    void TakeTimeline(AmigaEmulator& emu);
    void TakeCopperRaster();

    core::ExocetSession* m_session;
    EmulatorView* m_emulatorView;
    ExocetVideoLayers m_layers;
    ExocetMemoryView m_memory;
    std::string m_error;

    // Where Amiga coordinates fall on the frame being composed
    core::AmigaScreenMap m_map;
    // The film's own decodes, so what it shows does not hang on a window being open: the
    // sprites (boxes and scanlines), the bitplanes, and the blitter's pixels
    std::unique_ptr<SpritesView> m_sprites;
    std::unique_ptr<BitplanesView> m_bitplanes;
    std::unique_ptr<BlitterVisOverlay> m_blitFill;

    // The palette by scanline: COLOR00-31 as each line showed them, a texture a register wide
    // and a row a line from line 0, and the palette the frame ended on, which the next starts
    // from
    static constexpr int kPaletteLines = 320; // a PAL frame's 313 and to spare
    unsigned m_paletteTexture = 0;
    std::vector<uint32_t> m_palettePixels;
    std::vector<core::ColourRegisters> m_linePalette;
    std::vector<AmigaEmulator::RegWriteEvent> m_regWrites;
    core::ColourRegisters m_paletteCarry{};
    bool m_paletteCarried = false;
    bool m_paletteValid = false;

    ImGuiContext* m_context = nullptr;
    bool m_backend = false; // the OpenGL3 backend is up in m_context
    bool m_warm = false;    // a first frame drawn and thrown away, so every panel has settled
    unsigned m_framebuffer = 0;
    unsigned m_target = 0; // the picture, kWidth x kHeight
    unsigned m_frame = 0;  // the Amiga's frame
    int m_frameWidth = 0, m_frameHeight = 0;
    std::vector<uint8_t> m_readback;

    // The drives: the floppy transfers since the film started, newest last, and how lately each
    // drive's tracks were read or written (1 just now, fading to 0), by side and cylinder
    struct Transfer
    {
        uint64_t frame = 0;
        int drive = 0, cyl = 0, side = 0;
        bool write = false, fromCopper = false, aborted = false;
        uint32_t words = 0, sync = 0, address = 0;
    };
    static constexpr int kCylinders = 80; // one a copy-protected disk steps past counts as 79
    std::deque<Transfer> m_transfers;
    uint32_t m_nextSeq = 0; // the transfer log's next sequence number not yet taken
    bool m_seqSeeded = false;
    struct TrackHeat
    {
        float heat = 0.0f;
        bool write = false;
    };
    std::array<std::array<std::array<TrackHeat, kCylinders>, 2>, 4> m_heat{};
    std::array<int, 4> m_lastSide{}; // the side each drive last moved data on

    // Paula: each voice's last samples, -1..1 after its volume, and what it plays at
    static constexpr int kScopeSamples = 512;
    struct Voice
    {
        std::array<float, kScopeSamples> samples{};
        int writePos = 0;
        uint16_t per = 0, vol = 0;
        bool dmaOn = false;
        float peak = 0.0f;
    };
    std::array<Voice, 4> m_voices{};

    // The frame's DMA slots as a picture, a colour a slot, and their count by kind
    unsigned m_dmaTexture = 0;
    int m_dmaColumns = 0, m_dmaLines = 0;
    std::vector<uint32_t> m_dmaPixels;
    std::array<uint32_t, 10> m_dmaCounts{}; // by DMARECORD_* type, 0 idle
    bool m_dmaValid = false;
    // The record itself, the emulator's, good until the next frame runs
    const AmigaEmulator::DmaSlotRecord* m_dmaRecords = nullptr;
    int m_dmaHposCount = 0, m_dmaVposCount = 0;

    // The Frame Scrubber's timeline, its own view fed the frame's blits (decoded as the
    // window's are), copper instructions, idle markers and DMA record; and the copper raster
    // over the picture, from the same copper instructions and record
    std::unique_ptr<DebuggerFrameScrubberView> m_scrubber;
    std::unique_ptr<core::BlitProfiler> m_blits;
    std::vector<AmigaEmulator::CopperExecEvent> m_copperEvents;
    std::vector<AmigaEmulator::IdleEvent> m_idleEvents;
    // What the emulator's logs are read into, sized once: the copper's holds 16,384
    std::vector<AmigaEmulator::CopperExecEvent> m_copperScratch;
    std::vector<AmigaEmulator::IdleEvent> m_idleScratch;
    std::unique_ptr<CopperRasterOverlay> m_copperRaster;
    core::RasterFrameMap m_rasterMap; // where the picture lies in the raster
    bool m_copperRasterValid = false;
};

} // namespace adm::ui
