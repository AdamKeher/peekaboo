#include "PictureCompare.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>

#include <stb_image.h>
#include <stb_image_write.h>

namespace adm::core::picture {

namespace {

constexpr int kVamigaWidth = 716;
constexpr int kVamigaHeight = 285;

bool SamePixel(const uint8_t* a, const uint8_t* b, int tolerance)
{
    for (int c = 0; c < 3; ++c)
        if (std::abs(static_cast<int>(a[c]) - static_cast<int>(b[c])) > tolerance)
            return false;
    return true;
}

// The capture pixel under reference pixel (x, y) at an offset, or null off the capture.
const uint8_t* Under(const Image& capture, int x, int y, int dx, int dy, int sx, int sy)
{
    const int cx = (x + dx) * sx;
    const int cy = (y + dy) * sy;
    if (cx < 0 || cy < 0 || cx >= capture.width || cy >= capture.height)
        return nullptr;
    return capture.At(cx, cy);
}

struct Counts
{
    uint64_t differing = 0;
    uint64_t uncovered = 0;
};

// The compared rectangle of the reference, clipped to it.
struct Rect
{
    int x0, y0, x1, y1;
    uint64_t Area() const
    {
        return x1 > x0 && y1 > y0 ? static_cast<uint64_t>(x1 - x0) * static_cast<uint64_t>(y1 - y0)
                                  : 0;
    }
    bool Contains(int x, int y) const { return x >= x0 && x < x1 && y >= y0 && y < y1; }
};

Rect Region(const Image& reference, const CompareOptions& o)
{
    if (o.regionW <= 0 || o.regionH <= 0)
        return {0, 0, reference.width, reference.height};
    return {std::clamp(o.regionX, 0, reference.width), std::clamp(o.regionY, 0, reference.height),
            std::clamp(o.regionX + o.regionW, 0, reference.width),
            std::clamp(o.regionY + o.regionH, 0, reference.height)};
}

Counts Count(const Image& capture, const Image& reference, const Rect& region, int dx, int dy,
             int sx, int sy, int tolerance, int step)
{
    Counts n;
    for (int y = region.y0; y < region.y1; y += step)
        for (int x = region.x0; x < region.x1; x += step) {
            const uint8_t* c = Under(capture, x, y, dx, dy, sx, sy);
            if (!c)
                ++n.uncovered;
            else if (!SamePixel(c, reference.At(x, y), tolerance))
                ++n.differing;
        }
    return n;
}

// Capture pixels per reference pixel along one axis: a whole multiple when the sizes are near
// one (doubled lines: 576 against 285), else 1 (two crops of the same scale: 720 against 716).
int AutoScale(int capture, int reference)
{
    const double ratio = static_cast<double>(capture) / reference;
    const long s = std::lround(ratio);
    return s >= 2 && std::abs(ratio - static_cast<double>(s)) <= 0.1 * static_cast<double>(s)
               ? static_cast<int>(s)
               : 1;
}

} // namespace

Image FromRgba(const std::vector<uint8_t>& rgba, int width, int height)
{
    Image img;
    if (width <= 0 || height <= 0 ||
        rgba.size() < static_cast<size_t>(width) * static_cast<size_t>(height) * 4)
        return img;
    img.width = width;
    img.height = height;
    const size_t n = static_cast<size_t>(width) * static_cast<size_t>(height);
    img.rgb.resize(n * 3);
    for (size_t i = 0; i < n; ++i)
        std::copy_n(&rgba[i * 4], 3, &img.rgb[i * 3]);
    return img;
}

bool LoadImageFile(const std::string& path, Image& out, std::string& error, int rawWidth,
                   int rawHeight)
{
    out = Image{};
    std::ifstream f(std::filesystem::u8path(path), std::ios::binary);
    if (!f) {
        error = "cannot open " + path;
        return false;
    }
    const std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(f)),
                                     std::istreambuf_iterator<char>());
    const bool png = bytes.size() >= 8 && bytes[0] == 0x89 && bytes[1] == 'P' && bytes[2] == 'N';
    if (png ||
        (rawWidth == 0 && bytes.size() != static_cast<size_t>(kVamigaWidth) * kVamigaHeight * 3)) {
        int w = 0, h = 0, n = 0;
        stbi_uc* data =
            stbi_load_from_memory(bytes.data(), static_cast<int>(bytes.size()), &w, &h, &n, 3);
        if (!data) {
            error = path + ": not a picture stb_image reads, and not a " +
                    std::to_string(kVamigaWidth) + "x" + std::to_string(kVamigaHeight) +
                    " raw RGB file (give its size)";
            return false;
        }
        out.width = w;
        out.height = h;
        out.rgb.assign(data, data + static_cast<size_t>(w) * h * 3);
        stbi_image_free(data);
        return true;
    }
    const int w = rawWidth > 0 ? rawWidth : kVamigaWidth;
    const int h = rawHeight > 0 ? rawHeight : kVamigaHeight;
    const size_t need = static_cast<size_t>(w) * static_cast<size_t>(h) * 3;
    if (bytes.size() != need) {
        error = path + ": " + std::to_string(bytes.size()) + " bytes is not " + std::to_string(w) +
                "x" + std::to_string(h) + " RGB";
        return false;
    }
    out.width = w;
    out.height = h;
    out.rgb = bytes;
    return true;
}

bool SavePng(const std::string& path, const Image& image)
{
    if (image.Empty())
        return false;
    return stbi_write_png(path.c_str(), image.width, image.height, 3, image.rgb.data(),
                          image.width * 3) != 0;
}

CompareResult Compare(const Image& capture, const Image& reference, const CompareOptions& options)
{
    CompareResult r;
    if (capture.Empty() || reference.Empty())
        return r;
    r.scaleX = options.scaleX > 0 ? options.scaleX : AutoScale(capture.width, reference.width);
    r.scaleY = options.scaleY > 0 ? options.scaleY : AutoScale(capture.height, reference.height);
    const Rect region = Region(reference, options);
    const uint64_t total = region.Area();
    if (total == 0)
        return r;
    const int tol = std::max(0, options.channelTolerance);

    // A coarse pass over every offset on a sparse grid, then the few best in full.
    // An uncovered pixel scores as a differing one here, so the search prefers the offset that
    // lines the pictures up over one that slides most of the reference off the edge.
    struct Candidate
    {
        uint64_t score;
        int dx, dy;
    };
    std::vector<Candidate> candidates;
    const bool searching = options.searchX > 0 || options.searchY > 0;
    const int step = searching && total > 20000 ? 3 : 1;
    for (int dy = options.offsetY - options.searchY; dy <= options.offsetY + options.searchY; ++dy)
        for (int dx = options.offsetX - options.searchX; dx <= options.offsetX + options.searchX;
             ++dx) {
            const Counts n =
                Count(capture, reference, region, dx, dy, r.scaleX, r.scaleY, tol, step);
            candidates.push_back({n.differing + n.uncovered, dx, dy});
        }
    // Ties go to the offset nearest the centre.
    const int ox = options.offsetX, oy = options.offsetY;
    std::sort(candidates.begin(), candidates.end(),
              [ox, oy](const Candidate& a, const Candidate& b) {
                  if (a.score != b.score)
                      return a.score < b.score;
                  return std::abs(a.dx - ox) + std::abs(a.dy - oy) <
                         std::abs(b.dx - ox) + std::abs(b.dy - oy);
              });
    if (step > 1)
        candidates.resize(std::min<size_t>(candidates.size(), 4));
    else
        candidates.resize(1);

    uint64_t best = std::numeric_limits<uint64_t>::max();
    Counts bestCounts;
    for (const auto& c : candidates) {
        const Counts n = Count(capture, reference, region, c.dx, c.dy, r.scaleX, r.scaleY, tol, 1);
        if (n.differing + n.uncovered < best) {
            best = n.differing + n.uncovered;
            bestCounts = n;
            r.dx = c.dx;
            r.dy = c.dy;
        }
    }
    r.differing = bestCounts.differing;
    r.uncovered = bestCounts.uncovered;
    r.pixels = total - r.uncovered;
    r.coverage = static_cast<double>(r.pixels) / static_cast<double>(total);
    r.fraction = r.pixels ? static_cast<double>(r.differing) / static_cast<double>(r.pixels) : 1.0;
    r.match =
        r.pixels > 0 && r.coverage >= options.minCoverage && r.fraction <= options.maxDiffFraction;
    return r;
}

Image DiffImage(const Image& capture, const Image& reference, const CompareResult& result,
                const CompareOptions& options)
{
    Image out;
    if (reference.Empty())
        return out;
    const Rect region = Region(reference, options);
    const int channelTolerance = std::max(0, options.channelTolerance);
    out.width = reference.width;
    out.height = reference.height;
    out.rgb.resize(reference.rgb.size());
    for (int y = 0; y < reference.height; ++y)
        for (int x = 0; x < reference.width; ++x) {
            const uint8_t* ref = reference.At(x, y);
            const uint8_t* c =
                Under(capture, x, y, result.dx, result.dy, result.scaleX, result.scaleY);
            uint8_t* o = &out.rgb[(static_cast<size_t>(y) * out.width + x) * 3];
            if (!region.Contains(x, y)) {
                o[0] = o[1] = o[2] = 0;
            } else if (!c) {
                o[0] = 0;
                o[1] = 0;
                o[2] = 160;
            } else if (SamePixel(c, ref, channelTolerance)) {
                for (int k = 0; k < 3; ++k)
                    o[k] = static_cast<uint8_t>(ref[k] / 4);
            } else {
                o[0] = 255;
                o[1] = 0;
                o[2] = 0;
            }
        }
    return out;
}

} // namespace adm::core::picture
