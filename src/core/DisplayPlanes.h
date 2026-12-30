#pragma once

#include <array>
#include <cstdint>
#include <vector>

#include "AmigaEmulator.h"
#include "LinePalette.h"

namespace adm::core {

/**
 * @brief The bitplanes as the display drew them: what the picture shows with one plane soloed.
 *
 * Made from the core's index frame (each drawn pixel's raw bitplane bits, placed where Denise put
 * them: after the scroll, the display window and the bitplane mask - see IndexFrame.h), cropped
 * to the part of the frame the emulator window shows. Unlike the Decoder tab, which reads memory
 * from the bitplane pointers by the registers' geometry, nothing here is inferred: a copper split,
 * a mid-screen pointer reload, a scroll or a mode change down the screen are in the picture as
 * they were drawn.
 *
 * The colours are the frame's: the custom registers as the frame began, played forward through
 * the frame's register writes (the copper's and the CPU's) to the pixel each one reaches, so a
 * copper colour split, a raster bar or a fade down the screen shows where it does on screen.
 * OCS/ECS's 32 colour registers: an AGA bank (BPLCON3) or low nibble (LOCT) isn't followed, and an
 * AGA pen past 31 that isn't Extra Half-Brite's draws on the grey ramp.
 */
inline constexpr int kDisplayPlanesMax = 8;

// Where a frame's picture is, in the display's own coordinates: DIW x in lores pixels and the
// scanline (AmigaScreenMap: HOrigin(), loresTexW, vbase, scanTexH).
struct DisplayPlanesCrop
{
    float leftLores = 0.0f;
    float widthLores = 0.0f;
    int topLine = 0;
    int lines = 0;
    bool valid = false;
};

struct DisplayPlanesInput
{
    // The index frame as AmigaEmulator::GetIndexFrame gives it: `lineCount` headers, and as many
    // rows of `lineBytes` pixels.
    const AmigaEmulator::IndexLineHeader* headers = nullptr;
    const uint8_t* pixels = nullptr;
    int lineCount = 0;
    int lineBytes = 0;

    // The picture to cut out. Invalid: the bounding box of every line that showed a playfield.
    DisplayPlanesCrop crop;

    // The custom registers as the frame began, every one as last written (the core's frame-start
    // write shadow, indexed by register offset / 2), and the frame's writes in the order they
    // happened. Only the colour registers, BPLCON2, DDFSTRT and the bitplane pointers are read.
    std::array<uint16_t, 256> start{};
    const AmigaEmulator::RegWriteEvent* writes = nullptr;
    int writeCount = 0;

    bool aga = false; // eight planes, BPLCON2's KILLEHB, HAM8
};

struct DisplayPlaneInfo
{
    bool active = false; // some line of the frame fetched it
    int firstLine = -1;  // the first and last such line
    int lastLine = -1;
    uint32_t pointer = 0; // BPLxPT as its first line's fetch began
    struct Reload
    {
        int line = 0;
        uint32_t pointer = 0;
    };
    std::vector<Reload> reloads; // written again while it was being shown, a line each
};

// One row of the picture: the line it is and how that line was drawn.
struct DisplayPlanesRow
{
    int line = 0;
    uint16_t bplcon0 = 0; // as the line's first fetch had it; 0 for a border line
    uint8_t flags = 0;    // the index header's: 1 playfield, 2 HAM, 4 dual playfield
    uint8_t planes = 0;
    uint8_t pxShres = 0;       // quarter lores pixels a pixel of this line (0: no playfield)
    ColourRegisters colours{}; // as the row began
    uint16_t bplcon2 = 0;
    uint32_t firstChange = 0; // into DisplayPlanesFrame::changes
    uint32_t changeCount = 0;
};

// A register written while the row was drawn, from the column its write reaches on.
struct DisplayPlanesChange
{
    int column = 0;
    uint16_t reg = 0;
    uint16_t value = 0;
};

struct DisplayPlanesFrame
{
    int width = 0; // pixels
    int height = 0;
    int pixelsPerLores = 1; // the finest line's resolution: 1, 2 or 4
    float leftLores = 0.0f; // DIW x of column 0
    int topLine = 0;        // scanline of row 0
    int planeCount = 6;     // tiles: 6, or 8 on AGA
    int maxPlanes = 0;      // the most planes a line fetched
    bool aga = false;
    // A plane tile's 0 bits and border with the palette: the COLOR00 most rows begin with, so the
    // copper's bars and splits stay in the composite and out of the planes.
    uint16_t background = 0;

    // width * height raw bitplane bits; kIndexNoPlayfield where no playfield was drawn.
    std::vector<uint8_t> index;
    std::vector<DisplayPlanesRow> rows; // height
    std::vector<DisplayPlanesChange> changes;
    std::array<DisplayPlaneInfo, kDisplayPlanesMax> planes;

    bool Empty() const { return width <= 0 || height <= 0; }
    uint8_t At(int x, int y) const
    {
        return index[static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x)];
    }
    // DIW x (lores) and scanline of a pixel.
    float LoresAt(int x) const
    {
        return leftLores + static_cast<float>(x) / static_cast<float>(pixelsPerLores);
    }
    int LineAt(int y) const { return topLine + y; }
};

DisplayPlanesFrame BuildDisplayPlanes(const DisplayPlanesInput& in);

// RGBA8, width * height * 4 bytes. `plane` 0-7: that plane alone; -1: every plane, the
// composite. With `palette` the composite takes the frame's colours as they were where each pixel
// was drawn (the border its COLOR00), and a plane its set bits' colour likewise, on the frame's
// one `background`; without, a plane is white on black and the composite a grey ramp of the pen,
// and the border is dark grey.
void RenderDisplayPlanes(const DisplayPlanesFrame& frame, int plane, bool palette,
                         std::vector<uint8_t>& rgba);

// The $0RGB colour a pixel was drawn in (with every plane: plane -1, or one alone); false with no
// pixel there. What RenderDisplayPlanes paints with `palette`, for one pixel.
bool DisplayPlanesColourAt(const DisplayPlanesFrame& frame, int plane, int x, int y,
                           uint16_t& colour);

} // namespace adm::core
