#include "ApngWriter.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>

// stb_image_write's encoder (implemented in external/stb), declared here because its header
// only declares the file and callback writers.
extern "C" unsigned char* stbi_write_png_to_mem(const unsigned char* pixels, int stride_bytes,
                                                int x, int y, int n, int* out_len);

namespace adm::core {

namespace {

uint32_t Crc32(const uint8_t* data, size_t n, uint32_t crc = 0xFFFFFFFFu)
{
    static const auto table = [] {
        std::array<uint32_t, 256> t{};
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k)
                c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            t[i] = c;
        }
        return t;
    }();
    for (size_t i = 0; i < n; ++i)
        crc = table[(crc ^ data[i]) & 0xFF] ^ (crc >> 8);
    return crc;
}

void Be32(std::vector<uint8_t>& v, uint32_t x)
{
    v.push_back(static_cast<uint8_t>(x >> 24));
    v.push_back(static_cast<uint8_t>(x >> 16));
    v.push_back(static_cast<uint8_t>(x >> 8));
    v.push_back(static_cast<uint8_t>(x));
}

void Be16(std::vector<uint8_t>& v, uint16_t x)
{
    v.push_back(static_cast<uint8_t>(x >> 8));
    v.push_back(static_cast<uint8_t>(x));
}

void Chunk(std::vector<uint8_t>& out, const char* type, const std::vector<uint8_t>& data)
{
    Be32(out, static_cast<uint32_t>(data.size()));
    const size_t typeAt = out.size();
    out.insert(out.end(), type, type + 4);
    out.insert(out.end(), data.begin(), data.end());
    Be32(out, Crc32(&out[typeAt], 4 + data.size()) ^ 0xFFFFFFFFu);
}

uint32_t ReadBe32(const uint8_t* p)
{
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | p[3];
}

} // namespace

bool ApngWriter::Begin(const std::filesystem::path& path, int width, int height, uint16_t delayNum,
                       uint16_t delayDen)
{
    if (width <= 0 || height <= 0)
        return false;
    m_path = path;
    m_width = width;
    m_height = height;
    m_delayNum = delayNum;
    m_delayDen = delayDen ? delayDen : 100;
    m_frames.clear();
    m_canvas.assign(static_cast<size_t>(width) * height * 3, 0);
    m_active = true;
    return true;
}

bool ApngWriter::WriteFrame(const uint8_t* rgba, int width, int height)
{
    if (!m_active || !rgba || width <= 0 || height <= 0)
        return false;
    std::fill(m_canvas.begin(), m_canvas.end(), uint8_t{0});
    const int w = std::min(width, m_width);
    const int h = std::min(height, m_height);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const uint8_t* s = rgba + (static_cast<size_t>(y) * width + x) * 4;
            uint8_t* d = &m_canvas[(static_cast<size_t>(y) * m_width + x) * 3];
            d[0] = s[0];
            d[1] = s[1];
            d[2] = s[2];
        }
    int len = 0;
    unsigned char* png =
        stbi_write_png_to_mem(m_canvas.data(), m_width * 3, m_width, m_height, 3, &len);
    if (!png)
        return false;
    // The PNG's IDAT data is the frame: the encoder already picked each row's filter.
    std::vector<uint8_t> z;
    for (int p = 8; p + 12 <= len;) {
        const uint32_t n = ReadBe32(png + p);
        if (p + 12 + static_cast<int64_t>(n) > len)
            break;
        if (std::memcmp(png + p + 4, "IDAT", 4) == 0)
            z.insert(z.end(), png + p + 8, png + p + 8 + n);
        p += 12 + static_cast<int>(n);
    }
    std::free(png);
    if (z.empty())
        return false;
    m_frames.push_back(std::move(z));
    return true;
}

bool ApngWriter::End(std::string& error)
{
    if (!m_active) {
        error = "no animation was started";
        return false;
    }
    m_active = false;
    if (m_frames.empty()) {
        error = "no frames";
        return false;
    }
    std::vector<uint8_t> out = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
    std::vector<uint8_t> d;
    Be32(d, static_cast<uint32_t>(m_width));
    Be32(d, static_cast<uint32_t>(m_height));
    d.insert(d.end(), {8, 2, 0, 0, 0}); // 8-bit RGB
    Chunk(out, "IHDR", d);
    d.clear();
    Be32(d, static_cast<uint32_t>(m_frames.size()));
    Be32(d, 0); // loop forever
    Chunk(out, "acTL", d);
    uint32_t seq = 0;
    for (size_t i = 0; i < m_frames.size(); ++i) {
        d.clear();
        Be32(d, seq++);
        Be32(d, static_cast<uint32_t>(m_width));
        Be32(d, static_cast<uint32_t>(m_height));
        Be32(d, 0);
        Be32(d, 0);
        Be16(d, m_delayNum);
        Be16(d, m_delayDen);
        d.push_back(0); // dispose: none
        d.push_back(0); // blend: source
        Chunk(out, "fcTL", d);
        if (i == 0) {
            Chunk(out, "IDAT", m_frames[i]); // the default image is the first frame
        } else {
            d.clear();
            Be32(d, seq++);
            d.insert(d.end(), m_frames[i].begin(), m_frames[i].end());
            Chunk(out, "fdAT", d);
        }
    }
    Chunk(out, "IEND", {});
    m_frames.clear();

    std::ofstream f(m_path, std::ios::binary | std::ios::trunc);
    if (!f) {
        error =
            "cannot write " + std::string(reinterpret_cast<const char*>(m_path.u8string().c_str()));
        return false;
    }
    f.write(reinterpret_cast<const char*>(out.data()), static_cast<std::streamsize>(out.size()));
    if (!f) {
        error = "writing the animation failed";
        return false;
    }
    return true;
}

bool ParseClockTime(const std::string& text, int64_t& seconds)
{
    if (text.empty())
        return false;
    if (std::all_of(text.begin(), text.end(), [](char c) { return c >= '0' && c <= '9'; })) {
        if (text.size() > 12)
            return false;
        seconds = std::strtoll(text.c_str(), nullptr, 10);
        return true;
    }
    int y = 0, mo = 0, d = 0, h = 0, mi = 0, s = 0;
    char sep = 0;
    int consumed = 0;
    if (std::sscanf(text.c_str(), "%4d-%2d-%2d%n", &y, &mo, &d, &consumed) != 3)
        return false;
    if (static_cast<size_t>(consumed) < text.size()) {
        const char* rest = text.c_str() + consumed;
        int more = 0;
        const int n = std::sscanf(rest, "%c%2d:%2d%n:%2d%n", &sep, &h, &mi, &more, &s, &more);
        if (n < 3 || (sep != 'T' && sep != ' ') ||
            static_cast<size_t>(consumed + more) != text.size())
            return false;
    }
    if (y < 1970 || mo < 1 || mo > 12 || d < 1 || d > 31 || h > 23 || mi > 59 || s > 59 || h < 0 ||
        mi < 0 || s < 0)
        return false;
    // Days since 1970-01-01 (H. Hinnant's days_from_civil).
    const int yy = y - (mo <= 2 ? 1 : 0);
    const int era = yy / 400;
    const int yoe = yy - era * 400;
    const int doy = (153 * (mo + (mo > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const int doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    const int64_t days = static_cast<int64_t>(era) * 146097 + doe - 719468;
    seconds = days * 86400 + h * 3600 + mi * 60 + s;
    return seconds > 0;
}

} // namespace adm::core
