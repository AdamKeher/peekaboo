#pragma once

#include <cstdint>
#include <vector>

namespace adm::core {

/**
 * @brief The index frame (get_index_frame): each drawn pixel's raw bitplane bits on a canvas
 * with a fixed hardware origin.
 *
 * The core captures, per line, the pixels pfield_doline() decoded - after scrolling and the
 * display window, before HAM, sprites and the palette - with the DIW x of the first one in
 * quarter-lores units (core 1.107.0). The RGB screenshot is centred and cropped around the
 * display window, so its pixel (0,0) moves whenever DIWSTRT does; this canvas does not: column
 * 0 is DIW x 0 and row r is line index r, whatever the program does to its window.
 */
constexpr uint8_t kIndexNoPlayfield = 0xFF;

struct IndexLine
{
    int row = 0;     // line index (scanline << doubling shift)
    int x0Shres = 0; // DIW x of the first pixel, in 1/4 lores pixels
    int count = 0;   // pixels; 0 for a line drawn as border
    int pxShres = 4; // 1/4 lores pixels per pixel: 4 lores, 2 hires, 1 superhires
    const uint8_t* pixels = nullptr;
};

struct IndexCanvas
{
    int width = 0;  // pixels
    int height = 0; // rows
    int pixelsPerLores = 1;
    std::vector<uint8_t> data; // width * height, kIndexNoPlayfield where nothing was drawn
};

// The finest resolution any line uses, in pixels per lores pixel (1, 2 or 4).
int FinestIndexResolution(const std::vector<IndexLine>& lines);

// Lays the lines out on a canvas `widthLores` lores pixels wide (DIW x 0 at column 0) at
// `pixelsPerLores`, `height` rows. A pixel coarser than the canvas fills several columns; a
// finer one shares a column with its neighbours and the last of them wins.
IndexCanvas BuildIndexCanvas(const std::vector<IndexLine>& lines, int pixelsPerLores, int height,
                             int widthLores = 512);

} // namespace adm::core
