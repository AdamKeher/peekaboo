#include "DisplayPlanes.h"

#include <algorithm>
#include <cmath>

#include "Constants.h"
#include "IndexFrame.h"

namespace adm::core {

namespace {

constexpr uint16_t kDdfstrt = 0x092;
constexpr uint16_t kBplpt = 0x0E0; // BPL1PTH; BPLxPTH is $0E0 + 4x and its PTL 2 on
constexpr uint16_t kBplcon2 = 0x104;
constexpr uint16_t kColor00 = 0x180;
constexpr uint16_t kColor31 = 0x1BE;
constexpr uint32_t kPointerMask = 0x1FFFFE; // Agnus's: 2 MB of Chip RAM, word aligned

constexpr uint16_t kPf2Pri = 0x0040;  // BPLCON2: playfield 2 in front
constexpr uint16_t kKillEhb = 0x0200; // BPLCON2 (AGA): six planes are six, not Extra Half-Brite

constexpr uint8_t kFlagHam = 2;
constexpr uint8_t kFlagDualPlayfield = 4;

size_t Slot(uint16_t reg) { return static_cast<size_t>((reg & 0x1FE) >> 1); }

uint32_t PointerOf(const std::array<uint16_t, 256>& regs, int plane)
{
    const size_t high = Slot(static_cast<uint16_t>(kBplpt + plane * 4));
    return ((static_cast<uint32_t>(regs[high]) << 16) | regs[high + 1]) & kPointerMask;
}

bool IsPointerOf(uint16_t reg, int plane)
{
    const uint16_t high = static_cast<uint16_t>(kBplpt + plane * 4);
    return (reg & 0x1FE) == high || (reg & 0x1FE) == high + 2;
}

bool Drawn(uint16_t reg)
{
    reg &= 0x1FE;
    return (reg >= kColor00 && reg <= kColor31) || reg == kBplcon2;
}

// The lores pixel (DIW x) a register written at `hpos` changes the picture from: Denise trails
// the beam (constants::beam::DeniseLagCCK).
int LoresOfWrite(int hpos) { return 2 * (hpos - static_cast<int>(constants::beam::DeniseLagCCK)); }

// A pen on a grey ramp of `pens` steps, as $0RGB.
uint16_t Grey(int pen, int pens)
{
    const int n = pens > 1 ? std::clamp(pen * 15 / (pens - 1), 0, 15) : 0;
    return static_cast<uint16_t>((n << 8) | (n << 4) | n);
}

// The registers a row is drawn with, changing along it.
struct Pens
{
    ColourRegisters colours{};
    uint16_t bplcon2 = 0;

    void Write(uint16_t reg, uint16_t value)
    {
        reg &= 0x1FE;
        if (reg >= kColor00 && reg <= kColor31)
            colours[static_cast<size_t>((reg - kColor00) / 2)] = value & 0x0FFF;
        else if (reg == kBplcon2)
            bplcon2 = value;
    }
};

// The $0RGB colour Denise makes of `pen` on a row drawn in `row`'s mode. `hold` is HAM's colour
// carried along the line.
uint16_t Resolve(int pen, const DisplayPlanesRow& row, const Pens& pens, bool aga, uint16_t& hold)
{
    const int planes = row.planes;
    const auto lookup = [&](int index) -> uint16_t {
        return index < kColourRegisters ? pens.colours[static_cast<size_t>(index)]
                                        : Grey(index, 1 << std::max(planes, 1));
    };

    if (row.flags & kFlagHam) {
        if (aga && planes >= 7) { // HAM8: two control bits under six of colour
            const int data = pen >> 2;
            switch (pen & 3) {
                case 0:
                    hold = lookup(data);
                    break;
                case 1:
                    hold = static_cast<uint16_t>((hold & 0xFF0) | (data >> 2));
                    break;
                case 2:
                    hold = static_cast<uint16_t>((hold & 0x0FF) | ((data >> 2) << 8));
                    break;
                default:
                    hold = static_cast<uint16_t>((hold & 0xF0F) | ((data >> 2) << 4));
                    break;
            }
            return hold;
        }
        const int data = pen & 15; // HAM6: planes 5 and 6 say what the low four do
        switch ((pen >> 4) & 3) {
            case 0:
                hold = pens.colours[static_cast<size_t>(data)];
                break;
            case 1:
                hold = static_cast<uint16_t>((hold & 0xFF0) | data);
                break;
            case 2:
                hold = static_cast<uint16_t>((hold & 0x0FF) | (data << 8));
                break;
            default:
                hold = static_cast<uint16_t>((hold & 0xF0F) | (data << 4));
                break;
        }
        return hold;
    }

    if (row.flags & kFlagDualPlayfield) {
        // Odd planes (1, 3, 5, 7) make playfield 1's pen, even ones playfield 2's; playfield 2's
        // colours start at COLOR08.
        const int pf1 = (pen & 1) | ((pen >> 1) & 2) | ((pen >> 2) & 4) | ((pen >> 3) & 8);
        const int pf2 = ((pen >> 1) & 1) | ((pen >> 2) & 2) | ((pen >> 3) & 4) | ((pen >> 4) & 8);
        const bool pf2Front = (pens.bplcon2 & kPf2Pri) != 0;
        if (pf2Front ? pf2 : pf1)
            return pf2Front ? lookup(8 + pf2) : lookup(pf1);
        if (pf2Front ? pf1 : pf2)
            return pf2Front ? lookup(pf1) : lookup(8 + pf2);
        return pens.colours[0];
    }

    // A row's planes are its first fetch's; a later fetch can still bring planes 7 and 8, whose
    // pens (64 and up) are past Extra Half-Brite's 32 and go to lookup() like any other.
    const bool halfBrite = planes == 6 && !(aga && (pens.bplcon2 & kKillEhb));
    if (halfBrite && pen >= 32 && pen < 64)
        return static_cast<uint16_t>((pens.colours[static_cast<size_t>(pen - 32)] >> 1) & 0x777);
    return lookup(pen);
}

// The COLOR00 most rows have at their left edge (writes from before it included); the first
// row's of those that tie.
uint16_t MostCommonRowColour0(const DisplayPlanesFrame& f)
{
    std::vector<uint16_t> starts;
    starts.reserve(f.rows.size());
    for (const DisplayPlanesRow& row : f.rows) {
        uint16_t c = row.colours[0];
        for (uint32_t i = row.firstChange; i < row.firstChange + row.changeCount; ++i) {
            const DisplayPlanesChange& change = f.changes[i];
            if (change.column > 0)
                break;
            if (change.reg == kColor00)
                c = change.value & 0x0FFF;
        }
        starts.push_back(c);
    }
    std::vector<uint16_t> counts(0x1000, 0);
    uint16_t most = 0;
    for (uint16_t c : starts)
        most = std::max(most, ++counts[c]);
    for (uint16_t c : starts)
        if (counts[c] == most)
            return c;
    return 0;
}

// Calls `emit(x, colour)` for each pixel of row `y` up to and including `lastX`, colours as the
// frame drew them.
template <typename Emit>
void DecodeRow(const DisplayPlanesFrame& f, int y, int plane, int lastX, Emit&& emit)
{
    const DisplayPlanesRow& row = f.rows[static_cast<size_t>(y)];
    Pens pens;
    pens.colours = row.colours;
    pens.bplcon2 = row.bplcon2;
    size_t change = row.firstChange;
    const size_t changesEnd = change + row.changeCount;
    uint16_t hold = pens.colours[0];
    const uint8_t* index = f.index.data() + static_cast<size_t>(y) * static_cast<size_t>(f.width);
    for (int x = 0; x <= lastX; ++x) {
        for (; change < changesEnd && f.changes[change].column <= x; ++change)
            pens.Write(f.changes[change].reg, f.changes[change].value);
        const uint8_t value = index[x];
        uint16_t colour;
        if (value == kIndexNoPlayfield) {
            colour = pens.colours[0];
            hold = colour;
            if (plane >= 0)
                colour = f.background;
        } else {
            const int pen = plane >= 0 ? (value & (1 << plane)) : value;
            colour = Resolve(pen, row, pens, f.aga, hold); // a 0 bit still sets HAM's hold
            if (plane >= 0 && pen == 0)
                colour = f.background;
        }
        emit(x, colour);
    }
}

void Put(uint8_t* dst, uint8_t r, uint8_t g, uint8_t b)
{
    dst[0] = r;
    dst[1] = g;
    dst[2] = b;
    dst[3] = 255;
}

void PutOcs(uint8_t* dst, uint16_t colour)
{
    Put(dst, static_cast<uint8_t>(((colour >> 8) & 15) * 17),
        static_cast<uint8_t>(((colour >> 4) & 15) * 17), static_cast<uint8_t>((colour & 15) * 17));
}

} // namespace

DisplayPlanesFrame BuildDisplayPlanes(const DisplayPlanesInput& in)
{
    DisplayPlanesFrame f;
    f.aga = in.aga;
    f.planeCount = in.aga ? 8 : 6;
    if (!in.headers || !in.pixels || in.lineCount <= 0 || in.lineBytes <= 0)
        return f;

    // The lines that showed a playfield.
    std::vector<IndexLine> lines;
    int boxLeft = INT32_MAX, boxRight = INT32_MIN, boxTop = INT32_MAX, boxBottom = INT32_MIN;
    for (int r = 0; r < in.lineCount; ++r) {
        const auto& h = in.headers[r];
        if (!(h.flags & 8) || h.count == 0 || h.pxShres == 0)
            continue;
        const int count = std::min<int>(h.count, in.lineBytes);
        lines.push_back({r, h.x0Shres, count, h.pxShres,
                         in.pixels + static_cast<size_t>(r) * static_cast<size_t>(in.lineBytes)});
        const int planes = std::min<int>(h.planes, kDisplayPlanesMax);
        f.maxPlanes = std::max(f.maxPlanes, planes);
        for (int p = 0; p < planes; ++p) {
            auto& info = f.planes[static_cast<size_t>(p)];
            if (!info.active)
                info.firstLine = r;
            info.active = true;
            info.lastLine = r;
        }
        boxLeft = std::min(boxLeft, static_cast<int>(h.x0Shres));
        boxRight = std::max(boxRight, h.x0Shres + count * h.pxShres);
        boxTop = std::min(boxTop, r);
        boxBottom = std::max(boxBottom, r + 1);
    }

    f.pixelsPerLores = FinestIndexResolution(lines);
    const int ppl = f.pixelsPerLores;
    if (in.crop.valid && in.crop.widthLores > 0.0f && in.crop.lines > 0) {
        f.leftLores = in.crop.leftLores;
        f.topLine = in.crop.topLine;
        f.width = static_cast<int>(std::lround(in.crop.widthLores * static_cast<float>(ppl)));
        f.height = in.crop.lines;
    } else if (!lines.empty()) {
        f.leftLores = static_cast<float>(boxLeft) / 4.0f;
        f.topLine = boxTop;
        f.width = ((boxRight - boxLeft) * ppl + 3) / 4;
        f.height = boxBottom - boxTop;
    }
    f.width = std::clamp(f.width, 0, 4096);
    f.height = std::clamp(f.height, 0, AmigaEmulator::kIndexMaxLines);
    if (f.Empty()) {
        f.width = f.height = 0;
        return f;
    }

    // Each line's pixels where they land on the picture (BuildIndexCanvas's placement, offset by
    // the crop).
    f.index.assign(static_cast<size_t>(f.width) * static_cast<size_t>(f.height), kIndexNoPlayfield);
    const int leftColumn = static_cast<int>(std::lround(f.leftLores * static_cast<float>(ppl)));
    for (const auto& l : lines) {
        const int y = l.row - f.topLine;
        if (y < 0 || y >= f.height)
            continue;
        uint8_t* row = f.index.data() + static_cast<size_t>(y) * static_cast<size_t>(f.width);
        for (int i = 0; i < l.count; ++i) {
            const int s0 = l.x0Shres + i * l.pxShres;
            const int cx0 = ((s0 * ppl) >> 2) - leftColumn;
            const int cx1 = std::max(cx0 + 1, (((s0 + l.pxShres) * ppl) >> 2) - leftColumn);
            for (int cx = std::max(0, cx0); cx < std::min(f.width, cx1); ++cx)
                row[cx] = l.pixels[i];
        }
    }

    // How each row was drawn, and the colour registers along it: the frame start's, then every
    // write of the frame in order - before the row, into the row's starting state; on its line,
    // as a change from the pixel it reaches.
    std::array<uint16_t, 256> regs = in.start;
    const auto apply = [&regs](const AmigaEmulator::RegWriteEvent& w) {
        regs[Slot(w.reg)] = w.value;
    };
    const auto colours = [&regs]() {
        ColourRegisters c{};
        for (int i = 0; i < kColourRegisters; ++i)
            c[static_cast<size_t>(i)] =
                regs[Slot(static_cast<uint16_t>(kColor00 + i * 2))] & 0x0FFF;
        return c;
    };
    f.rows.resize(static_cast<size_t>(f.height));
    int next = 0;
    for (int y = 0; y < f.height; ++y) {
        DisplayPlanesRow& row = f.rows[static_cast<size_t>(y)];
        row.line = f.topLine + y;
        for (; next < in.writeCount && in.writes[next].vpos < row.line; ++next)
            apply(in.writes[next]);
        row.colours = colours();
        row.bplcon2 = regs[Slot(kBplcon2)];
        if (row.line >= 0 && row.line < in.lineCount) {
            const auto& h = in.headers[row.line];
            if ((h.flags & 8) && h.count > 0 && h.pxShres > 0) {
                row.bplcon0 = h.bplcon0;
                row.flags = static_cast<uint8_t>(h.flags & 7);
                row.planes = static_cast<uint8_t>(std::min<int>(h.planes, kDisplayPlanesMax));
                row.pxShres = h.pxShres;
            }
        }
        row.firstChange = static_cast<uint32_t>(f.changes.size());
        for (; next < in.writeCount && in.writes[next].vpos == row.line; ++next) {
            const auto& w = in.writes[next];
            apply(w);
            if (!Drawn(w.reg))
                continue;
            const float lores = static_cast<float>(LoresOfWrite(w.hpos));
            const int column = static_cast<int>(
                std::floor((lores - f.leftLores) * static_cast<float>(ppl) + 0.5f));
            f.changes.push_back({column, static_cast<uint16_t>(w.reg & 0x1FE), w.value});
        }
        row.changeCount = static_cast<uint32_t>(f.changes.size()) - row.firstChange;
    }
    f.background = MostCommonRowColour0(f);

    // Each plane's pointer as its first line's fetch began (or, for a plane no line fetched, as
    // the frame's first playfield line began), and every time it was written again while shown.
    int firstPlayfield = -1;
    for (const auto& info : f.planes)
        if (info.active && (firstPlayfield < 0 || info.firstLine < firstPlayfield))
            firstPlayfield = info.firstLine;
    for (int p = 0; p < f.planeCount; ++p) {
        auto& info = f.planes[static_cast<size_t>(p)];
        const int from = info.active ? info.firstLine : firstPlayfield;
        regs = in.start;
        int w = 0;
        if (from < 0) {
            for (; w < in.writeCount; ++w)
                apply(in.writes[w]);
            info.pointer = PointerOf(regs, p);
            continue;
        }
        for (; w < in.writeCount; ++w) {
            const auto& ev = in.writes[w];
            const int ddfstrt = regs[Slot(kDdfstrt)] & 0xFE;
            if (ev.vpos > from || (ev.vpos == from && ev.hpos >= ddfstrt))
                break;
            apply(ev);
        }
        info.pointer = PointerOf(regs, p);
        if (!info.active)
            continue;
        for (; w < in.writeCount && in.writes[w].vpos <= info.lastLine; ++w) {
            const auto& ev = in.writes[w];
            apply(ev);
            if (!IsPointerOf(ev.reg, p))
                continue;
            const uint32_t pointer = PointerOf(regs, p);
            if (!info.reloads.empty() && info.reloads.back().line == ev.vpos)
                info.reloads.back().pointer = pointer;
            else
                info.reloads.push_back({ev.vpos, pointer});
        }
    }
    return f;
}

void RenderDisplayPlanes(const DisplayPlanesFrame& f, int plane, bool palette,
                         std::vector<uint8_t>& rgba)
{
    rgba.resize(static_cast<size_t>(f.width) * static_cast<size_t>(f.height) * 4);
    if (f.Empty())
        return;
    constexpr uint8_t kBorder = 36; // no playfield, without the palette
    const int pens = 1 << std::max(f.maxPlanes, 1);
    for (int y = 0; y < f.height; ++y) {
        uint8_t* out = rgba.data() + static_cast<size_t>(y) * static_cast<size_t>(f.width) * 4;
        if (palette) {
            DecodeRow(f, y, plane, f.width - 1,
                      [out](int x, uint16_t colour) { PutOcs(out + x * 4, colour); });
            continue;
        }
        for (int x = 0; x < f.width; ++x) {
            const uint8_t value = f.At(x, y);
            uint8_t level;
            if (value == kIndexNoPlayfield)
                level = kBorder;
            else if (plane >= 0)
                level = (value >> plane) & 1 ? 255 : 0;
            else
                level = static_cast<uint8_t>(std::min(255, value * 255 / std::max(1, pens - 1)));
            Put(out + x * 4, level, level, level);
        }
    }
}

bool DisplayPlanesColourAt(const DisplayPlanesFrame& f, int plane, int x, int y, uint16_t& colour)
{
    if (x < 0 || y < 0 || x >= f.width || y >= f.height)
        return false;
    DecodeRow(f, y, plane, x, [&colour, x](int at, uint16_t c) {
        if (at == x)
            colour = c;
    });
    return true;
}

} // namespace adm::core
