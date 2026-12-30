#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace adm::core {

/**
 * @brief Counts the distinct colours in a framebuffer.
 *
 * A palette of 32 pens can put more than 32 colours on one frame when the Copper, the CPU or an
 * interrupt rewrites a colour register while the frame is drawn, and the count is how that shows.
 * ENGINE9000 shows the same figure; this is the same measure (distinct RGB values in the frame the
 * core delivered) with a bitmap in place of its hash set.
 *
 * One bit per colour of the 24-bit space - 2 MiB, taken on the first count and kept - and only
 * the words a count touched are cleared after it, so a frame of a few dozen colours clears a few
 * dozen words rather than the whole bitmap.
 */
class DistinctColourCounter
{
public:
    // Four bytes a pixel are XRGB8888 or RGBA8888 in memory order, the top byte ignored; two are
    // RGB565 or 0RGB1555, taken whole. Returns 0 for no pixels or another pixel size.
    int Count(const void* data, unsigned width, unsigned height, size_t pitch,
              unsigned bytesPerPixel);

    // Whether the last count met pure black (0 in every channel): a pen, or the blanking that
    // surrounds the picture in the frame the core delivers.
    bool SawBlack() const { return m_sawBlack; }

    // Gives the bitmap back. The next count takes it again.
    void Release();

private:
    std::vector<uint64_t> m_seen;
    std::vector<uint32_t> m_touched;
    bool m_sawBlack = false;
};

} // namespace adm::core
