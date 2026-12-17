#include "UssState.h"

#include <cstring>

namespace adm::core {

namespace {

constexpr size_t kHeader = 12; // name, length, flags

uint32_t Be32(const uint8_t* p)
{
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | p[3];
}

void PutBe32(uint8_t* p, uint32_t v)
{
    p[0] = static_cast<uint8_t>(v >> 24);
    p[1] = static_cast<uint8_t>(v >> 16);
    p[2] = static_cast<uint8_t>(v >> 8);
    p[3] = static_cast<uint8_t>(v);
}

// A NUL-terminated string at `pos` within [pos, end); `pos` moves past the NUL. An unterminated
// string runs to `end`.
std::string ReadString(const std::vector<uint8_t>& data, size_t& pos, size_t end)
{
    std::string s;
    while (pos < end && data[pos] != 0)
        s.push_back(static_cast<char>(data[pos++]));
    if (pos < end)
        ++pos;
    return s;
}

struct Chunk
{
    std::string name;
    size_t offset = 0; // of the name
    size_t length = 0; // the length field: header + data (+4 when packed)
    uint32_t flags = 0;
    size_t body = 0;    // first data byte (after the unpacked size when packed)
    size_t bodyEnd = 0; // one past the last data byte
    size_t next = 0;    // where the next chunk starts
    bool end = false;   // "END "
};

// The chunk at `pos`; false when it does not fit.
bool ReadChunk(const std::vector<uint8_t>& data, size_t pos, Chunk& c)
{
    if (pos + 8 > data.size())
        return false;
    c.name.assign(reinterpret_cast<const char*>(&data[pos]), 4);
    c.offset = pos;
    c.length = Be32(&data[pos + 4]);
    if (c.name == "END ") {
        c.end = true;
        c.next = pos + 8;
        return true;
    }
    if (c.length < kHeader || pos + c.length > data.size())
        return false;
    c.flags = Be32(&data[pos + 8]);
    const size_t packedSize = (c.flags & 1) ? 4 : 0;
    if (c.length < kHeader + packedSize)
        return false;
    c.body = pos + kHeader + packedSize;
    c.bodyEnd = pos + c.length;
    const size_t dataLen = c.bodyEnd - c.body;
    c.next = c.bodyEnd + (4 - (dataLen & 3)); // save_chunk always pads, 1-4 bytes
    return true;
}

// The unpacked size of a RAM chunk.
size_t RamSize(const std::vector<uint8_t>& data, const Chunk& c)
{
    if (c.flags & 1)
        return Be32(&data[c.offset + kHeader]);
    return c.bodyEnd - c.body;
}

} // namespace

bool LooksLikeUssState(const std::vector<uint8_t>& data)
{
    return data.size() >= kHeader && std::memcmp(data.data(), "ASF ", 4) == 0;
}

std::optional<UssInfo> ParseUssState(const std::vector<uint8_t>& data, std::string& error)
{
    if (!LooksLikeUssState(data)) {
        error = "not a UAE state file (no \"ASF \" header)";
        return std::nullopt;
    }
    UssInfo info;
    size_t pos = 0;
    bool ended = false;
    while (pos < data.size()) {
        Chunk c;
        if (!ReadChunk(data, pos, c)) {
            error = "chunk at offset " + std::to_string(pos) + " runs past the end of the file";
            return std::nullopt;
        }
        info.chunks.push_back(c.name);
        if (c.end) {
            ended = true;
            break;
        }
        const bool packed = (c.flags & 1) != 0;
        if (c.name == "ASF " && !packed && c.bodyEnd - c.body >= 4) {
            size_t p = c.body + 4; // the format version
            info.emulator = ReadString(data, p, c.bodyEnd);
            info.version = ReadString(data, p, c.bodyEnd);
        } else if (c.name == "CPU " && !packed && c.bodyEnd - c.body >= 4) {
            info.cpuModel = Be32(&data[c.body]);
        } else if (c.name == "CRAM") {
            info.chipBytes = RamSize(data, c);
        } else if (c.name == "BRAM") {
            info.slowBytes = RamSize(data, c);
        } else if (c.name == "FRAM") {
            info.fastBytes = RamSize(data, c);
        } else if (c.name == "ZRAM") {
            info.z3Bytes = RamSize(data, c);
        } else if (c.name == "ROM " && !packed && c.bodyEnd - c.body >= 20) {
            UssRom rom;
            rom.type = Be32(&data[c.body + 8]);
            rom.version = Be32(&data[c.body + 12]);
            rom.crc32 = Be32(&data[c.body + 16]);
            size_t p = c.body + 20;
            rom.name = ReadString(data, p, c.bodyEnd);
            rom.path = ReadString(data, p, c.bodyEnd);
            rom.chunkOffset = c.offset;
            info.roms.push_back(std::move(rom));
        } else if (c.name.size() == 4 && c.name.compare(0, 3, "DSK") == 0 && c.name[3] >= '0' &&
                   c.name[3] <= '3' && !packed && c.bodyEnd - c.body > 16) {
            // drive id, state, cylinder, ready, id position, MFM position, image CRC, path
            size_t p = c.body + 16;
            info.disks[static_cast<size_t>(c.name[3] - '0')] = ReadString(data, p, c.bodyEnd);
        } else if (c.name == "FSYS") {
            info.hasFilesystems = true;
        }
        pos = c.next;
    }
    if (!ended) {
        error = "no END chunk";
        return std::nullopt;
    }
    return info;
}

std::vector<uint8_t> RewriteUssRomPaths(const std::vector<uint8_t>& data, const UssInfo& info,
                                        const std::function<std::string(const UssRom&)>& resolve)
{
    std::vector<uint8_t> out;
    out.reserve(data.size() + 1024);
    size_t copied = 0;
    for (const auto& rom : info.roms) {
        const std::string path = resolve ? resolve(rom) : std::string{};
        if (path.empty() || path == rom.path)
            continue;
        Chunk c;
        if (!ReadChunk(data, rom.chunkOffset, c) || (c.flags & 1))
            continue;
        // Up to the path, then the new path, then whatever followed the old one (the ROM's own
        // bytes, for a ROM UAE could not identify).
        size_t p = c.body + 20;
        ReadString(data, p, c.bodyEnd); // name
        const size_t pathStart = p;
        ReadString(data, p, c.bodyEnd); // old path
        const size_t pathEnd = p;

        std::vector<uint8_t> body(data.begin() + static_cast<std::ptrdiff_t>(c.body),
                                  data.begin() + static_cast<std::ptrdiff_t>(pathStart));
        body.insert(body.end(), path.begin(), path.end());
        body.push_back(0);
        body.insert(body.end(), data.begin() + static_cast<std::ptrdiff_t>(pathEnd),
                    data.begin() + static_cast<std::ptrdiff_t>(c.bodyEnd));

        out.insert(out.end(), data.begin() + static_cast<std::ptrdiff_t>(copied),
                   data.begin() + static_cast<std::ptrdiff_t>(c.offset));
        uint8_t header[kHeader];
        std::memcpy(header, &data[c.offset], 4);
        PutBe32(header + 4, static_cast<uint32_t>(body.size() + kHeader));
        PutBe32(header + 8, c.flags);
        out.insert(out.end(), header, header + kHeader);
        out.insert(out.end(), body.begin(), body.end());
        out.insert(out.end(), 4 - (body.size() & 3), uint8_t{0});
        copied = c.next;
    }
    if (copied == 0)
        return data;
    out.insert(out.end(), data.begin() + static_cast<std::ptrdiff_t>(copied), data.end());
    return out;
}

} // namespace adm::core
