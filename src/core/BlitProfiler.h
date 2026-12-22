#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <vector>

#include "AmigaEmulator.h"
#include "Constants.h"

namespace adm::core {

// Enriched blit record computed from a raw BlitEvent.
struct BlitRecord
{
    AmigaEmulator::BlitEvent raw; // Raw hardware capture

    // L-reference: beam-relative timestamp (Hardware Cycle Offset) in CCK units.
    // Formula: vpos * 228 + hpos  (hpos is in CCK units 0-226, or 0-227 on long-frame lines)
    // PAL range: 0 .. 71363  (313 lines × 228 CCK/line)
    uint32_t lRef;

    // Decoded size (from blt_info.vblitsize / hblitsize or bltsize OCS format)
    uint16_t rows;        // Height in rows
    uint16_t wordsPerRow; // Width in words

    // Channel usage decoded from BLTCON0[11:8]
    bool useA, useB, useC, useD;
    uint8_t minterm; // Logical function (BLTCON0[7:0])
    bool lineMode;   // BLTCON1 bit 0 = line-draw mode

    // Predicted DMA cycle count
    uint32_t dmaCycles;

    // Provenance id allocated by the core at BLTSIZE; joins onto
    // AmigaEmulator::BlitVisSpan::blitId so the fetch-time overlay can isolate this blit.
    // 0 when the loaded DLL predates the blitter-vis patch.
    uint32_t blitId;

    // Timing details
    uint16_t startLine, startClock;
    uint32_t startCycle;
    uint16_t endLine, endClock;
    uint32_t endCycle;

    // The words this blit actually wrote through its D channel, oldest first, each with its
    // own destination address. Null unless destination capture was on when the blit ran;
    // shared rather than copied because records are handed around by value (scrubber, MCP
    // snapshots) and a full-screen clear is 20 KB of words.
    std::shared_ptr<const std::vector<AmigaEmulator::BlitWord>> destWords;

    // The core recorded more D writes than came back — either the per-blit capture cap or the
    // ring recycling the window before the frame ended. What did arrive is still the truth,
    // it is just the start of the blit rather than all of it.
    bool destTruncated = false;

    // What each channel moved, taken from the frame's DMA record (BlitSources.h): [0] A, [1] B,
    // [2] C reads and [3] D writes, each word with its own address. Null for a channel with
    // nothing recorded - and for all of them unless the DMA record was on for the frame and
    // the blitter is cycle-exact (it records no blitter slots otherwise). Shared for the same
    // reason as destWords.
    std::array<std::shared_ptr<const std::vector<AmigaEmulator::BlitWord>>, 4> channelWords;

    const std::vector<AmigaEmulator::BlitWord>* Channel(int idx) const
    {
        return idx >= 0 && idx < 4 && channelWords[idx] && !channelWords[idx]->empty()
                   ? channelWords[idx].get()
                   : nullptr;
    }
    bool HasChannelWords() const { return Channel(0) || Channel(1) || Channel(2) || Channel(3); }
};

// Bytes from the start of one row of a blit channel to the start of the next: the row's words
// plus the channel's modulo, a signed word with bit 0 ignored ($FFB0 steps back 80 bytes).
// Unsigned so that it adds onto a pointer with the usual 32-bit wrap.
inline uint32_t BlitRowStep(uint16_t wordsPerRow, uint16_t modulo)
{
    return static_cast<uint32_t>(static_cast<int32_t>(wordsPerRow) * 2 +
                                 static_cast<int16_t>(modulo & 0xFFFE));
}

class BlitProfiler
{
public:
    // Call after each EmulatorView::Draw() (which calls retro_run() internally).
    // emu may be null (emulator not running) — the frame is then cleared.
    void Update(AmigaEmulator* emu);
    void Clear();

    const std::vector<BlitRecord>& GetCurrentFrame() const { return m_currentFrame; }

    // Splits a DMA record's blitter slots between the current frame's blits and hangs each
    // channel's words on its record (BlitRecord::channelWords). Update() calls it whenever the
    // core's DMA record was on for the frame; public so it can be tested without a core.
    // Returns the number of blitter slots found - 0 with blits present means the blitter is not
    // cycle-exact, so the record has nothing to give.
    int AttachChannelWords(const AmigaEmulator::DmaSlotRecord* records, int hposCount,
                           int vposCount);

    // How the last Update() went for the channel words.
    enum class SourceState {
        Off,       // the DMA record was not on for the whole of the frame
        NoBlitter, // it was, but held no blitter slots (blitter not cycle-exact)
        Captured,  // channelWords are filled in
    };
    SourceState GetSourceState() const { return m_sourceState; }

    // Returns a monotonically-increasing counter incremented each time new data arrives.
    uint32_t GetFrameVersion() const { return m_frameVersion; }

    struct FrameStats
    {
        int totalBlits;
        int cpuBlits;
        int copperBlits;
        uint32_t totalDmaCycles;
        float busPercent; // totalDmaCycles as a share of the last frame's colour clocks
    };
    FrameStats ComputeStats() const;

private:
    std::vector<BlitRecord> m_currentFrame;
    AmigaEmulator::BlitEvent m_rawBuf[AmigaEmulator::kMaxBlitEvents];
    uint32_t m_frameVersion = 0;
    SourceState m_sourceState = SourceState::Off;
    // How long the last whole frame lasted, colour clocks; a PAL frame until one is measured.
    uint32_t m_frameCck = constants::beam::PalFrameCCK;
    // Reused destination-word buffers (see AcquireWordBuffer).
    std::vector<std::shared_ptr<std::vector<AmigaEmulator::BlitWord>>> m_wordPool;

    std::shared_ptr<std::vector<AmigaEmulator::BlitWord>> AcquireWordBuffer(size_t words);

    static BlitRecord Enrich(const AmigaEmulator::BlitEvent& ev);
};

} // namespace adm::core
