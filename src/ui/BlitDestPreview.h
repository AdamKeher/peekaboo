#pragma once

#include <cstdint>
#include <memory>
#include <unordered_map>
#include <vector>

#include <imgui.h>

#include "../core/BlitDestImage.h"
#include "../core/BlitProfiler.h"

namespace adm::ui {

// Renders "what the blit actually wrote" as a picture: a per-blit thumbnail for a table cell,
// and a full-size version for a tooltip.
//
// A blit writes one bitplane's worth of bits, so there is no palette to apply. Set bits, clear
// bits and never-written pixels get three fixed colours instead, which keeps the modulo gap and
// any rows the blit skipped visible rather than silently reading as background.
//
// Textures are cached by the identity of each captured word buffer, so a row redrawn every frame
// with unchanged data uploads nothing. An entry holds its buffer: the profiler hands a buffer
// nothing else holds to the next frame's blit, and a freed one's address is the heap's to reuse,
// so the address alone names no frame. Entries not touched for a few draws are released, which
// bounds the cache to roughly the number of rows on screen.
class BlitDestPreview
{
public:
    ~BlitDestPreview();

    // Releases every cached texture. Call when the GL context is going away.
    void Clear();

    // Call once per frame, before any Thumbnail()/Tooltip() call, so unused entries age out.
    void BeginFrame();

    // Draws a thumbnail scaled to fit within maxW x maxH, preserving aspect: the destination,
    // or with no D words the first source channel recorded. Returns false (drawing nothing)
    // when the blit has no data at all.
    bool Thumbnail(const adm::core::BlitRecord& rec, float maxW, float maxH);

    // Draws the full destination bitmap plus a line of geometry, then - when the DMA record
    // carried them - the A, B and C source bitmaps side by side under it. The destination is
    // sized to fit within maxW x maxH. Intended for use inside a tooltip or a detail panel.
    void Detail(const adm::core::BlitRecord& rec, float maxW, float maxH);

    // True when this blit has destination or source words to show.
    static bool HasData(const adm::core::BlitRecord& rec)
    {
        return (rec.destWords && !rec.destWords->empty()) || rec.HasChannelWords();
    }

    // The D words to draw: the core's capture ring when it has them, else the DMA record's.
    static const std::vector<adm::AmigaEmulator::BlitWord>*
    DestWords(const adm::core::BlitRecord& rec);

private:
    using WordBuffer = std::shared_ptr<const std::vector<adm::AmigaEmulator::BlitWord>>;

    struct Entry
    {
        unsigned int texId = 0;
        int width = 0, height = 0;
        uint32_t baseAddr = 0;
        uint32_t rowStride = 0;
        uint64_t lastUsedFrame = 0;
        // The buffer the texture was built from, held so its address (the key) stays its own
        // while the entry lives.
        WordBuffer words;
    };

    // The buffer behind one channel's words ('A'..'D'; 'D' as DestWords() picks it), or a null
    // one when the channel has none.
    static const WordBuffer& BufferOf(const adm::core::BlitRecord& rec, char channel);

    // Builds (or returns the cached) texture for one channel's words ('A'..'D').
    const Entry* Acquire(const adm::core::BlitRecord& rec, char channel, const WordBuffer& words);

    // Draws an entry over a checkerboard, so never-written pixels read as a hole.
    static void DrawChecked(const Entry& entry, const ImVec2& size);

    std::unordered_map<const void*, Entry> m_cache;
    std::vector<uint8_t> m_rgbaScratch;
    uint64_t m_frame = 0;

    // Entries untouched for this many BeginFrame() calls are released. Small enough to keep
    // the cache near the visible row count, large enough that scrolling back a row or two
    // does not re-upload.
    static constexpr uint64_t kEvictAfterFrames = 8;
};

} // namespace adm::ui
