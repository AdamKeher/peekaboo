#include "UaeSavestate.h"
#include "BigEndian.h"

#include <algorithm>
#include <cstring>
#include <map>
#include <string_view>
#include <utility>

namespace adm::core {

namespace {

uint32_t ReadU32(const uint8_t* p) { return be::U32(p); }

// One located chunk: name and payload. Payload is empty for chunks we cannot read
// (compressed, or the zero-length END marker).
struct Chunk
{
    std::string_view name;
    const uint8_t* data = nullptr;
    size_t len = 0;
};

/**
 * Walks the ASF chunk list.
 *
 * UAE writes each chunk (savestate.c:save_chunk) as a 4-byte name, a big-endian total
 * length of payload + 12, a 4-byte flags word, the payload, then 1-4 bytes of alignment
 * padding. A total of 12 or less means the reader stops after the length without ever
 * consuming a flags word - that is how the 8-byte `END ` marker is encoded - so it is
 * matched exactly rather than treated as an empty payload of the normal shape.
 *
 * Compressed chunks (flags bit 0) prefix the payload with its uncompressed length. We do
 * not inflate them. They are stepped over with the same arithmetic UAE uses so the walk
 * stays aligned regardless.
 */
template <typename Fn> void ForEachChunk(const uint8_t* data, size_t size, Fn&& fn)
{
    size_t pos = 0;
    while (pos + 8 <= size) {
        const std::string_view name(reinterpret_cast<const char*>(data + pos), 4);
        const uint32_t total = ReadU32(data + pos + 4);
        pos += 8;

        if (name == "END ")
            return;
        if (total <= 12)
            continue; // header-only chunk: no flags word, no payload, no padding

        if (pos + 4 > size)
            return;
        const uint32_t flags = ReadU32(data + pos);
        pos += 4;

        // `body` is everything after the flags word; for a compressed chunk its first 4
        // bytes are the uncompressed length and the alignment is computed from what
        // remains, exactly as restore_chunk() does.
        const size_t body = total - 12;
        size_t payload = body;
        const uint8_t* payloadStart = data + pos;
        const bool compressed = (flags & 1) != 0;
        if (compressed) {
            if (body < 4)
                return;
            payload = body - 4;
            payloadStart += 4;
        }
        if (pos + body > size)
            return;

        if (!fn(Chunk{name, compressed ? nullptr : payloadStart, compressed ? 0 : payload}))
            return;

        pos += body;
        pos += 4 - (payload & 3); // UAE always writes 1-4 padding bytes, never 0
    }
}

// WinUAE's stream inside a blob: the whole blob when it starts "ASF "; in the core's own state
// (od-peekaboo/state.cpp) it follows the "PKWS" header. The header's size goes with its version,
// so the stream is found where it starts: an "ASF " chunk on a 4-byte boundary, as long as the
// stream length the header holds (offset 8, little-endian) fits after it, and with a length of
// its own that fits in the stream.
std::pair<const uint8_t*, size_t> WinuaeStream(const uint8_t* data, size_t size)
{
    if (!data || size < 8)
        return {nullptr, 0};
    if (std::memcmp(data, "ASF ", 4) == 0)
        return {data, size};
    if (size < 16 || std::memcmp(data, "PKWS", 4) != 0)
        return {nullptr, 0};
    uint64_t stream = 0;
    for (int i = 7; i >= 0; --i)
        stream = (stream << 8) | data[8 + i];
    if (stream < 8)
        return {nullptr, 0};
    const size_t limit = std::min<size_t>(size, size_t{64} << 10);
    for (size_t o = 16; o + 8 <= limit; o += 4) {
        if (std::memcmp(data + o, "ASF ", 4) != 0 || stream > size - o)
            continue;
        const uint32_t total = ReadU32(data + o + 4);
        if (total >= 12 && total <= stream)
            return {data + o, static_cast<size_t>(stream)};
    }
    return {nullptr, 0};
}

} // namespace

std::vector<SavestateRamRegion> ExtractRamRegions(const uint8_t* data, size_t size)
{
    std::vector<SavestateRamRegion> out;
    const auto [stream, streamSize] = WinuaeStream(data, size);
    if (!stream)
        return out;

    std::map<std::string, int> boards; // FRAM/ZRAM repeat, one chunk per RAM board

    ForEachChunk(stream, streamSize, [&](const Chunk& c) {
        if (!c.data || c.len == 0)
            return true; // compressed or empty: nothing addressable here

        const bool isRam = c.name == "CRAM" || c.name == "BRAM" || c.name == "FRAM" ||
                           c.name == "ZRAM" || c.name == "A3K1" || c.name == "A3K2";
        if (!isRam)
            return true;

        SavestateRamRegion r;
        r.chunk = std::string(c.name);
        r.blobOffset = static_cast<size_t>(c.data - data);
        r.size = c.len;
        r.board = boards[r.chunk]++;
        out.push_back(std::move(r));
        return true;
    });

    return out;
}

} // namespace adm::core
