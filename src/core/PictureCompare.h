#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace adm::core::picture {

// An 8-bit RGB picture, rows top first.
struct Image
{
    int width = 0;
    int height = 0;
    std::vector<uint8_t> rgb; // width * height * 3

    bool Empty() const { return width <= 0 || height <= 0; }
    const uint8_t* At(int x, int y) const
    {
        return &rgb[(static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x)) *
                    3];
    }
};

Image FromRgba(const std::vector<uint8_t>& rgba, int width, int height);

// A PNG (or anything stb_image reads), or raw 8-bit RGB. A raw file's size is given, or
// inferred: vAmiga's regression pictures are 716 x 285 RGB (612,180 bytes).
bool LoadImageFile(const std::string& path, Image& out, std::string& error, int rawWidth = 0,
                   int rawHeight = 0);
bool SavePng(const std::string& path, const Image& image);

struct CompareOptions
{
    // How far the reference may sit from the capture, in reference pixels. Two emulators crop
    // the picture differently, so a reference from elsewhere needs a search.
    int searchX = 0;
    int searchY = 0;
    // Where the search is centred: a known offset (for one emulator's crop against another's),
    // with a small search around it, is steadier than a wide search over a picture that repeats
    // across the screen.
    int offsetX = 0;
    int offsetY = 0;
    // Only this rectangle of the reference is compared (width 0: all of it). vAmiga marks the
    // part of a picture outside a test's cutout with a checkerboard that means "not part of the
    // test".
    int regionX = 0;
    int regionY = 0;
    int regionW = 0;
    int regionH = 0;
    // A channel that differs by no more than this counts as equal. vAmiga's palette is not
    // PuAE's 4-bit x 17, so a reference from it needs a couple of dozen.
    int channelTolerance = 0;
    // The share of the compared pixels that may differ and still match, 0..1.
    double maxDiffFraction = 0.0;
    // The share of the reference the capture must cover. Reference pixels past the capture's
    // edge (the other emulator showed more border) are not compared, but a match on a sliver is
    // no match.
    double minCoverage = 0.9;
    // Capture pixels per reference pixel; 0 works it out from the sizes (a capture with doubled
    // lines against a reference with one line per scanline is scale 1 x 2).
    int scaleX = 0;
    int scaleY = 0;
};

struct CompareResult
{
    bool match = false;
    int dx = 0; // reference (0,0) is capture (dx,dy), in reference pixels
    int dy = 0;
    int scaleX = 1;
    int scaleY = 1;
    uint64_t pixels = 0;    // reference pixels with capture under them: the ones compared
    uint64_t differing = 0; // ... that differ
    uint64_t uncovered = 0; // reference pixels past the capture's edge
    double fraction = 1.0;  // differing / pixels
    double coverage = 0.0;  // pixels / the reference's
};

// Compares every reference pixel with the capture under it at the best offset within the search
// window.
CompareResult Compare(const Image& capture, const Image& reference, const CompareOptions& options);

// The reference's size: pixels that match are the reference dimmed to a quarter, differing ones
// red, uncovered ones blue; outside the compared region, black.
Image DiffImage(const Image& capture, const Image& reference, const CompareResult& result,
                const CompareOptions& options);

} // namespace adm::core::picture
