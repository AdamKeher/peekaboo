#include "IlbmCodec.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <unordered_map>

namespace adm::core {

namespace {

constexpr uint32_t kCamgHalfBrite = 0x80;
constexpr uint32_t kCamgHam = 0x800;
constexpr size_t kMaxPixels = size_t{16384} * 16384;

uint32_t Be32(const uint8_t* p)
{
    return (uint32_t{p[0]} << 24) | (uint32_t{p[1]} << 16) | (uint32_t{p[2]} << 8) | p[3];
}

uint16_t Be16(const uint8_t* p) { return static_cast<uint16_t>((p[0] << 8) | p[1]); }

void PutBe32(std::vector<uint8_t>& v, uint32_t x)
{
    v.push_back(static_cast<uint8_t>(x >> 24));
    v.push_back(static_cast<uint8_t>(x >> 16));
    v.push_back(static_cast<uint8_t>(x >> 8));
    v.push_back(static_cast<uint8_t>(x));
}

void PutBe16(std::vector<uint8_t>& v, uint16_t x)
{
    v.push_back(static_cast<uint8_t>(x >> 8));
    v.push_back(static_cast<uint8_t>(x));
}

void PutChunk(std::vector<uint8_t>& v, const char* id, const std::vector<uint8_t>& body)
{
    v.insert(v.end(), id, id + 4);
    PutBe32(v, static_cast<uint32_t>(body.size()));
    v.insert(v.end(), body.begin(), body.end());
    if (body.size() & 1)
        v.push_back(0);
}

} // namespace

std::vector<uint8_t> PackByteRun1(const uint8_t* data, size_t size)
{
    std::vector<uint8_t> out;
    size_t i = 0;
    while (i < size) {
        // A run of three or more equal bytes is worth a repeat.
        size_t run = 1;
        while (i + run < size && run < 128 && data[i + run] == data[i])
            ++run;
        if (run >= 3) {
            out.push_back(static_cast<uint8_t>(257 - run)); // -(run - 1)
            out.push_back(data[i]);
            i += run;
            continue;
        }
        // Otherwise literals, up to the next run of three.
        size_t lit = 0;
        while (i + lit < size && lit < 128) {
            if (i + lit + 2 < size && data[i + lit] == data[i + lit + 1] &&
                data[i + lit] == data[i + lit + 2])
                break;
            ++lit;
        }
        out.push_back(static_cast<uint8_t>(lit - 1));
        out.insert(out.end(), data + i, data + i + lit);
        i += lit;
    }
    return out;
}

bool UnpackByteRun1(const uint8_t* data, size_t size, size_t& pos, uint8_t* out, size_t outSize)
{
    size_t n = 0;
    while (n < outSize) {
        if (pos >= size)
            return false;
        const int8_t c = static_cast<int8_t>(data[pos++]);
        if (c >= 0) {
            const size_t len = static_cast<size_t>(c) + 1;
            if (pos + len > size)
                return false;
            const size_t take = std::min(len, outSize - n); // a run across rows: keep the rest
            std::memcpy(out + n, data + pos, take);
            n += take;
            pos += len;
        } else if (c != -128) {
            if (pos >= size)
                return false;
            const size_t len = static_cast<size_t>(-c) + 1;
            const size_t take = std::min(len, outSize - n);
            std::memset(out + n, data[pos++], take);
            n += take;
        }
    }
    return true;
}

bool DecodeIlbm(const uint8_t* data, size_t size, IlbmImage& out, std::string& error)
{
    out = IlbmImage{};
    if (!data || size < 12 || std::memcmp(data, "FORM", 4) != 0 ||
        std::memcmp(data + 8, "ILBM", 4) != 0) {
        error = "not an IFF ILBM";
        return false;
    }
    const size_t formEnd = std::min(size, size_t{Be32(data + 4)} + 8);
    const uint8_t* bmhd = nullptr;
    const uint8_t* cmap = nullptr;
    size_t cmapSize = 0;
    const uint8_t* body = nullptr;
    size_t bodySize = 0;
    uint32_t camg = 0;
    for (size_t pos = 12; pos + 8 <= formEnd;) {
        const uint8_t* id = data + pos;
        const size_t len = Be32(data + pos + 4);
        const size_t start = pos + 8;
        if (len > formEnd - start) {
            if (std::memcmp(id, "BODY", 4) != 0) {
                error = "a chunk runs past the end of the file";
                return false;
            }
            bodySize = formEnd - start; // a short BODY: decoded as far as it goes
            body = data + start;
            break;
        }
        if (std::memcmp(id, "BMHD", 4) == 0 && len >= 20)
            bmhd = data + start;
        else if (std::memcmp(id, "CMAP", 4) == 0)
            cmap = data + start, cmapSize = len / 3;
        else if (std::memcmp(id, "CAMG", 4) == 0 && len >= 4)
            camg = Be32(data + start);
        else if (std::memcmp(id, "BODY", 4) == 0)
            body = data + start, bodySize = len;
        pos = start + len + (len & 1);
    }
    if (!bmhd) {
        error = "no BMHD";
        return false;
    }
    if (!body) {
        error = "no BODY";
        return false;
    }
    const int width = Be16(bmhd);
    const int height = Be16(bmhd + 2);
    const int planes = bmhd[8];
    const int masking = bmhd[9];
    const int compression = bmhd[10];
    if (width == 0 || height == 0 || static_cast<size_t>(width) * height > kMaxPixels) {
        error = "a bad size";
        return false;
    }
    if (compression > 1) {
        error = "an unknown compression";
        return false;
    }
    const bool deep = planes == 24 || planes == 32;
    if (planes < 1 || (planes > 8 && !deep)) {
        error = "an unsupported depth (" + std::to_string(planes) + " planes)";
        return false;
    }

    // The palette, widened from 4 bits a component where that is all it has.
    std::vector<std::array<uint8_t, 3>> pal;
    if (cmap) {
        pal.resize(cmapSize);
        bool fourBit = cmapSize > 0;
        for (size_t i = 0; i < cmapSize; ++i)
            for (int c = 0; c < 3; ++c) {
                pal[i][c] = cmap[i * 3 + c];
                if (pal[i][c] & 0x0F)
                    fourBit = false;
            }
        if (fourBit)
            for (auto& e : pal)
                for (auto& c : e)
                    c = static_cast<uint8_t>(c | (c >> 4));
    } else if (!deep) {
        const int n = 1 << planes;
        pal.resize(n);
        for (int i = 0; i < n; ++i) {
            const auto g = static_cast<uint8_t>(n > 1 ? i * 255 / (n - 1) : 0);
            pal[i] = {g, g, g};
        }
    }
    const bool ham = !deep && (camg & kCamgHam) && (planes == 6 || planes == 8);
    const bool ehb =
        !deep && !ham && planes == 6 && ((camg & kCamgHalfBrite) || (cmap && cmapSize <= 32));
    if (ehb) {
        pal.resize(64);
        for (int i = 0; i < 32; ++i)
            for (int c = 0; c < 3; ++c)
                pal[32 + i][c] = static_cast<uint8_t>(pal[i][c] >> 1);
    }
    if (!deep && pal.size() < (size_t{1} << planes))
        pal.resize(size_t{1} << planes, {0, 0, 0});

    const size_t rowBytes = ((static_cast<size_t>(width) + 15) / 16) * 2;
    const int rowPlanes = planes + (masking == 1 ? 1 : 0);
    std::vector<uint8_t> row(rowBytes * rowPlanes);
    out.width = width;
    out.height = height;
    out.planes = planes;
    out.ham = ham;
    out.halfBrite = ehb;
    out.rgb.assign(static_cast<size_t>(width) * height * 3, 0);
    size_t pos = 0;
    for (int y = 0; y < height; ++y) {
        bool ok = true;
        if (compression == 1) {
            ok = UnpackByteRun1(body, bodySize, pos, row.data(), row.size());
        } else if (pos + row.size() <= bodySize) {
            std::memcpy(row.data(), body + pos, row.size());
            pos += row.size();
        } else {
            ok = false;
        }
        if (!ok)
            break; // a short BODY: the rest stays black
        uint8_t* dst = out.rgb.data() + static_cast<size_t>(y) * width * 3;
        std::array<uint8_t, 3> prev = pal.empty() ? std::array<uint8_t, 3>{0, 0, 0} : pal[0];
        for (int x = 0; x < width; ++x) {
            const size_t byte = static_cast<size_t>(x) >> 3;
            const int bit = 7 - (x & 7);
            uint32_t v = 0;
            for (int p = 0; p < planes; ++p)
                v |= static_cast<uint32_t>((row[p * rowBytes + byte] >> bit) & 1) << p;
            std::array<uint8_t, 3> c;
            if (deep) {
                c = {static_cast<uint8_t>(v), static_cast<uint8_t>(v >> 8),
                     static_cast<uint8_t>(v >> 16)};
            } else if (ham) {
                const int dataBits = planes - 2;
                const uint32_t mod = v >> dataBits;
                const uint32_t val = v & ((1u << dataBits) - 1);
                c = prev;
                if (mod == 0) {
                    c = pal[val];
                } else {
                    const int ch = mod == 1 ? 2 : mod == 2 ? 0 : 1; // blue, red, green
                    c[ch] = dataBits == 4 ? static_cast<uint8_t>(val * 17)
                                          : static_cast<uint8_t>((val << 2) | (prev[ch] & 3));
                }
            } else {
                c = pal[v];
            }
            prev = c;
            dst[x * 3 + 0] = c[0];
            dst[x * 3 + 1] = c[1];
            dst[x * 3 + 2] = c[2];
        }
    }
    return true;
}

std::vector<uint8_t> EncodeIlbm(const uint8_t* rgb, int width, int height)
{
    if (!rgb || width <= 0 || height <= 0 || width > 0xFFFF || height > 0xFFFF)
        return {};
    const size_t pixels = static_cast<size_t>(width) * height;

    // Up to 256 colours: indexed.
    std::unordered_map<uint32_t, uint8_t> index;
    std::vector<uint32_t> colours;
    for (size_t i = 0; i < pixels && colours.size() <= 256; ++i) {
        const uint32_t c =
            (uint32_t{rgb[i * 3]} << 16) | (uint32_t{rgb[i * 3 + 1]} << 8) | rgb[i * 3 + 2];
        if (index.find(c) == index.end()) {
            if (colours.size() < 256)
                index.emplace(c, static_cast<uint8_t>(colours.size()));
            colours.push_back(c);
        }
    }
    const bool indexed = colours.size() <= 256;
    int planes = 24;
    if (indexed) {
        planes = 1;
        while ((size_t{1} << planes) < colours.size())
            ++planes;
    }

    std::vector<uint8_t> bmhd;
    PutBe16(bmhd, static_cast<uint16_t>(width));
    PutBe16(bmhd, static_cast<uint16_t>(height));
    PutBe16(bmhd, 0); // x
    PutBe16(bmhd, 0); // y
    bmhd.push_back(static_cast<uint8_t>(planes));
    bmhd.push_back(0); // no mask
    bmhd.push_back(1); // ByteRun1
    bmhd.push_back(0);
    PutBe16(bmhd, 0);  // transparent colour
    bmhd.push_back(1); // aspect 1:1
    bmhd.push_back(1);
    PutBe16(bmhd, static_cast<uint16_t>(width));
    PutBe16(bmhd, static_cast<uint16_t>(height));

    std::vector<uint8_t> form = {'F', 'O', 'R', 'M', 0, 0, 0, 0, 'I', 'L', 'B', 'M'};
    PutChunk(form, "BMHD", bmhd);
    if (indexed) {
        std::vector<uint8_t> cmap;
        for (size_t i = 0; i < (size_t{1} << planes); ++i) {
            const uint32_t c = i < colours.size() ? colours[i] : 0;
            cmap.push_back(static_cast<uint8_t>(c >> 16));
            cmap.push_back(static_cast<uint8_t>(c >> 8));
            cmap.push_back(static_cast<uint8_t>(c));
        }
        PutChunk(form, "CMAP", cmap);
    }

    const size_t rowBytes = ((static_cast<size_t>(width) + 15) / 16) * 2;
    std::vector<uint8_t> plane(rowBytes);
    std::vector<uint32_t> values(width);
    std::vector<uint8_t> body;
    for (int y = 0; y < height; ++y) {
        const uint8_t* src = rgb + static_cast<size_t>(y) * width * 3;
        for (int x = 0; x < width; ++x) {
            const uint32_t c =
                (uint32_t{src[x * 3]} << 16) | (uint32_t{src[x * 3 + 1]} << 8) | src[x * 3 + 2];
            // 24 planes hold R in 0-7, G in 8-15, B in 16-23.
            values[x] = indexed ? index[c]
                                : (uint32_t{src[x * 3]} | (uint32_t{src[x * 3 + 1]} << 8) |
                                   (uint32_t{src[x * 3 + 2]} << 16));
        }
        for (int p = 0; p < planes; ++p) {
            std::fill(plane.begin(), plane.end(), 0);
            for (int x = 0; x < width; ++x)
                if ((values[x] >> p) & 1)
                    plane[static_cast<size_t>(x) >> 3] |= static_cast<uint8_t>(0x80 >> (x & 7));
            const auto packed = PackByteRun1(plane.data(), plane.size());
            body.insert(body.end(), packed.begin(), packed.end());
        }
    }
    PutChunk(form, "BODY", body);
    const auto formSize = static_cast<uint32_t>(form.size() - 8);
    form[4] = static_cast<uint8_t>(formSize >> 24);
    form[5] = static_cast<uint8_t>(formSize >> 16);
    form[6] = static_cast<uint8_t>(formSize >> 8);
    form[7] = static_cast<uint8_t>(formSize);
    return form;
}

} // namespace adm::core
