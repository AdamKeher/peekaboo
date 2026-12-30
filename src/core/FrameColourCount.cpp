#include "FrameColourCount.h"

#include <cstring>

namespace adm::core {

namespace {

constexpr size_t kColourSpace = size_t{1} << 24;
constexpr size_t kWords = kColourSpace / 64;

} // namespace

int DistinctColourCounter::Count(const void* data, unsigned width, unsigned height, size_t pitch,
                                 unsigned bytesPerPixel)
{
    m_sawBlack = false;
    if (!data || width == 0 || height == 0 || (bytesPerPixel != 2 && bytesPerPixel != 4))
        return 0;
    // A pitch narrower than a row means the caller has the geometry wrong. The buffer is then
    // height * pitch bytes, so reading a whole row from each pitch would run past its end.
    if (pitch < static_cast<size_t>(width) * bytesPerPixel)
        return 0;
    if (m_seen.size() != kWords)
        m_seen.assign(kWords, 0);

    int count = 0;
    const auto mark = [&](uint32_t colour) {
        uint64_t& word = m_seen[colour >> 6];
        const uint64_t bit = uint64_t{1} << (colour & 63);
        if ((word & bit) != 0)
            return;
        if (word == 0)
            m_touched.push_back(colour >> 6);
        word |= bit;
        ++count;
    };

    const auto* base = static_cast<const uint8_t*>(data);
    for (unsigned y = 0; y < height; ++y) {
        const uint8_t* row = base + static_cast<size_t>(y) * pitch;
        // Runs of one colour are the rule on an Amiga picture, so a pixel like the one before it
        // is not looked up at all. Every row starts afresh: ~0u is not a value either mask makes.
        uint32_t previous = ~0u;
        if (bytesPerPixel == 4) {
            for (unsigned x = 0; x < width; ++x) {
                uint32_t pixel;
                std::memcpy(&pixel, row + static_cast<size_t>(x) * 4, 4);
                pixel &= 0x00FFFFFFu;
                if (pixel != previous) {
                    mark(pixel);
                    previous = pixel;
                }
            }
        } else {
            for (unsigned x = 0; x < width; ++x) {
                uint16_t pixel;
                std::memcpy(&pixel, row + static_cast<size_t>(x) * 2, 2);
                if (pixel != previous) {
                    mark(pixel);
                    previous = pixel;
                }
            }
        }
    }

    m_sawBlack = (m_seen[0] & 1u) != 0;
    for (const uint32_t word : m_touched)
        m_seen[word] = 0;
    m_touched.clear();
    return count;
}

void DistinctColourCounter::Release()
{
    m_seen = {};
    m_touched = {};
}

} // namespace adm::core
