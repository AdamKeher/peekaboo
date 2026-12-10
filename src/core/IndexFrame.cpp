#include "IndexFrame.h"

#include <algorithm>

namespace adm::core {

int FinestIndexResolution(const std::vector<IndexLine>& lines)
{
    int ppl = 1;
    for (const auto& l : lines)
        if (l.count > 0 && l.pxShres > 0)
            ppl = std::max(ppl, 4 / l.pxShres);
    return ppl;
}

IndexCanvas BuildIndexCanvas(const std::vector<IndexLine>& lines, int pixelsPerLores, int height,
                             int widthLores)
{
    IndexCanvas c;
    c.pixelsPerLores = std::max(1, pixelsPerLores);
    c.width = widthLores * c.pixelsPerLores;
    c.height = std::max(0, height);
    c.data.assign(static_cast<size_t>(c.width) * c.height, kIndexNoPlayfield);
    for (const auto& l : lines) {
        if (l.row < 0 || l.row >= c.height || l.count <= 0 || !l.pixels || l.pxShres <= 0)
            continue;
        uint8_t* row = c.data.data() + static_cast<size_t>(l.row) * c.width;
        for (int i = 0; i < l.count; ++i) {
            // Pixel i covers [x0 + i*px, x0 + (i+1)*px) quarter-lores units.
            const int s0 = l.x0Shres + i * l.pxShres;
            const int cx0 = (s0 * c.pixelsPerLores) >> 2;
            const int cx1 = std::max(cx0 + 1, ((s0 + l.pxShres) * c.pixelsPerLores) >> 2);
            for (int cx = std::max(0, cx0); cx < std::min(c.width, cx1); ++cx)
                row[cx] = l.pixels[i];
        }
    }
    return c;
}

} // namespace adm::core
