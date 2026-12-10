#include "FrameDigest.h"

#include <algorithm>
#include <cstdlib>

namespace adm::core {

bool DigestExclusions::ParseSpans(const std::string& text, std::vector<Span>& out,
                                  std::string& error)
{
    std::string t;
    for (char c : text)
        if (c != ' ' && c != '\t')
            t += c;
    if (t.empty() || t == "none" || t == "NONE") {
        out.clear();
        return true;
    }
    std::vector<uint32_t> numbers;
    size_t pos = 0;
    while (pos <= t.size()) {
        const size_t comma = t.find(',', pos);
        const std::string token =
            t.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
        char* end = nullptr;
        const unsigned long v = token.empty() ? 0 : std::strtoul(token.c_str(), &end, 10);
        if (token.empty() || !end || *end != '\0' || v > 0xFFFFu) {
            error = "\"" + token + "\" is not a pixel index (0-65535)";
            return false;
        }
        numbers.push_back(static_cast<uint32_t>(v));
        if (comma == std::string::npos)
            break;
        pos = comma + 1;
    }
    if (numbers.size() % 2 != 0) {
        error = "expected START,END pairs";
        return false;
    }
    std::vector<Span> spans;
    for (size_t i = 0; i < numbers.size(); i += 2) {
        if (numbers[i + 1] < numbers[i]) {
            error = "span " + std::to_string(numbers[i]) + "," + std::to_string(numbers[i + 1]) +
                    " ends before it starts";
            return false;
        }
        spans.push_back({numbers[i], numbers[i + 1]});
    }
    out = std::move(spans);
    return true;
}

std::string DigestExclusions::FormatSpans(const std::vector<Span>& spans)
{
    std::string s;
    for (const auto& span : spans) {
        if (!s.empty())
            s += ',';
        s += std::to_string(span.first);
        if (span.last != span.first)
            s += "-" + std::to_string(span.last);
    }
    return s;
}

std::string DigestExclusions::Describe() const
{
    if (Empty())
        return "none";
    std::string s;
    if (!rows.empty())
        s = "rows " + FormatSpans(rows);
    if (!columns.empty())
        s += (s.empty() ? "" : ", ") + std::string("columns ") + FormatSpans(columns);
    return s;
}

uint64_t HashFramebuffer(const void* data, unsigned width, unsigned height, size_t pitch,
                         unsigned bytesPerPixel, uint32_t pixelFormat)
{
    if (!data || width == 0 || height == 0 || bytesPerPixel == 0)
        return 0;

    uint64_t hash = kFnvOffsetBasis;
    hash = Fnv1a64Value(width, hash);
    hash = Fnv1a64Value(height, hash);
    hash = Fnv1a64Value(bytesPerPixel, hash);
    hash = Fnv1a64Value(pixelFormat, hash);

    const auto* rows = static_cast<const uint8_t*>(data);
    const size_t rowBytes = static_cast<size_t>(width) * bytesPerPixel;
    // A pitch narrower than a row would mean the caller has the geometry wrong; hashing off
    // the end of the buffer is not the way to find that out.
    const size_t stride = pitch >= rowBytes ? pitch : rowBytes;
    for (unsigned y = 0; y < height; ++y)
        hash = Fnv1a64(rows + static_cast<size_t>(y) * stride, rowBytes, hash);

    return hash;
}

uint64_t HashFramebuffer(const void* data, unsigned width, unsigned height, size_t pitch,
                         unsigned bytesPerPixel, uint32_t pixelFormat,
                         const DigestExclusions& exclusions)
{
    if (exclusions.Empty())
        return HashFramebuffer(data, width, height, pitch, bytesPerPixel, pixelFormat);
    if (!data || width == 0 || height == 0 || bytesPerPixel == 0)
        return 0;

    uint64_t hash = kFnvOffsetBasis;
    hash = Fnv1a64Value(width, hash);
    hash = Fnv1a64Value(height, hash);
    hash = Fnv1a64Value(bytesPerPixel, hash);
    hash = Fnv1a64Value(pixelFormat, hash);
    // The exclusions are part of what was compared: tag, then each axis with its count.
    hash = Fnv1a64Value(0x4C435845ull /* "EXCL" */, hash);
    for (const auto* axis : {&exclusions.rows, &exclusions.columns}) {
        hash = Fnv1a64Value(axis->size(), hash);
        for (const auto& s : *axis) {
            hash = Fnv1a64Value(s.first, hash);
            hash = Fnv1a64Value(s.last, hash);
        }
    }

    // The columns that are kept, as [x0, x1) runs, so each row is a handful of spans rather
    // than a per-pixel test.
    std::vector<std::pair<unsigned, unsigned>> runs;
    for (unsigned x = 0; x < width;) {
        if (exclusions.ExcludesColumn(x)) {
            ++x;
            continue;
        }
        unsigned end = x;
        while (end < width && !exclusions.ExcludesColumn(end))
            ++end;
        runs.emplace_back(x, end);
        x = end;
    }

    const auto* rowsPtr = static_cast<const uint8_t*>(data);
    const size_t rowBytes = static_cast<size_t>(width) * bytesPerPixel;
    const size_t stride = pitch >= rowBytes ? pitch : rowBytes;
    for (unsigned y = 0; y < height; ++y) {
        if (exclusions.ExcludesRow(y))
            continue;
        const uint8_t* row = rowsPtr + static_cast<size_t>(y) * stride;
        for (const auto& [x0, x1] : runs)
            hash = Fnv1a64(row + static_cast<size_t>(x0) * bytesPerPixel,
                           static_cast<size_t>(x1 - x0) * bytesPerPixel, hash);
    }
    return hash;
}

} // namespace adm::core
