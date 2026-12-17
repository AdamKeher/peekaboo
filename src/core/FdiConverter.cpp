#include "FdiConverter.h"
#include "BigEndian.h"

#include "AmigaMfmDecoder.h"
#include "Logger.h"

#include "fdi2raw_mem.h"

#include <algorithm>
#include <cstring>
#include <memory>
#include <mutex>

namespace adm::core {

namespace {

constexpr int kSectorSize = AmigaMfmDecoder::kSectorSize; // 512
constexpr int kDdSectors = AmigaMfmDecoder::kSectorsPerTrack;
constexpr int kHdSectors = kDdSectors * 2;
constexpr uint32_t kAdfTracks = 160; // 80 cylinders x 2 heads

// What fdi2raw_header() compares: the signature without its CR LF.
constexpr char kSignature[] = "Formatted Disk Image file";
constexpr size_t kSignatureLen = sizeof(kSignature) - 1;

// Header offsets (fdi2raw.c, fdi2raw_header).
constexpr size_t kVersionMajor = 140;
constexpr size_t kLastTrack = 142; // big-endian 16: cylinders - 1
constexpr size_t kLastHead = 144;
constexpr size_t kFlags = 147;
constexpr size_t kTrackTable = 152;
// The core keeps at most this many tracks (fdi2raw.c MAX_TRACKS, less the one it drops).
constexpr uint32_t kMaxTracks = 167;

// Where the track data starts: one 512-byte header, a second when the track table runs
// past it, then one more for every further 256 tracks - fdi2raw_header's own arithmetic.
size_t FirstTrackOffset(uint32_t tracks)
{
    size_t offset = 512;
    if (tracks > 180) {
        offset += 512;
        tracks -= 180;
        while (tracks > 256) {
            offset += 512;
            tracks -= 256;
        }
    }
    return offset;
}

void PutBe32(uint8_t* p, uint32_t v)
{
    p[0] = static_cast<uint8_t>(v >> 24);
    p[1] = static_cast<uint8_t>(v >> 16);
    p[2] = static_cast<uint8_t>(v >> 8);
    p[3] = static_cast<uint8_t>(v);
}

size_t TrackBytes(uint8_t type, uint8_t size)
{
    if (type == 0x01)
        return static_cast<size_t>(size & 15) * 512;
    if ((type & 0xC0) == 0x80)
        return ((static_cast<size_t>(type & 0x3F) << 8) | size) * 256;
    return static_cast<size_t>(size) * 256;
}

const char* TrackTypeName(uint8_t type)
{
    if (type >= 0x03 && type <= 0x04)
        return "Atari ST";
    if (type >= 0x05 && type <= 0x09)
        return "PC";
    if ((type & 0xC0) == 0x80)
        return "Flux (pulse stream)";
    if ((type & 0xF0) == 0xE0)
        return "Sectors described";
    return "Unknown";
}

// A track read once round, decoded twice round: the copy appended at the end gives back the
// sector the index cut in two. The first checksum-valid copy of each sector number wins, so
// the doubling never counts a sector twice.
AmigaMfmDecoder::Track DecodeBitstream(const uint8_t* cells, size_t bits)
{
    if (bits == 0)
        return {};
    std::vector<uint8_t> twice((bits * 2 + 7) / 8, 0);
    for (size_t pass = 0; pass < 2; ++pass) {
        for (size_t i = 0; i < bits; ++i) {
            if (cells[i >> 3] & (0x80 >> (i & 7))) {
                const size_t o = pass * bits + i;
                twice[o >> 3] |= static_cast<uint8_t>(0x80 >> (o & 7));
            }
        }
    }
    return AmigaMfmDecoder::DecodeTrack(twice.data(), twice.size(), kHdSectors);
}

// fdi2raw keeps decoder state in file-scope statics: hold this while any Fdi2Raw is open.
std::mutex g_fdi2rawMutex;

// The core's own FDI track decoder (external/fdi2raw), over the image in memory.
class Fdi2Raw
{
public:
    struct Cells
    {
        std::vector<uint8_t> bytes; // MSB first
        size_t bits = 0;
    };

    static std::unique_ptr<Fdi2Raw> Open(const std::vector<uint8_t>& image)
    {
        auto self = std::unique_ptr<Fdi2Raw>(new Fdi2Raw);
        self->m_file = fdi2raw_mem_open(image.data(), image.size());
        if (!self->m_file)
            return nullptr;
        self->m_fdi = fdi2raw_header(self->m_file);
        if (!self->m_fdi)
            return nullptr;
        return self;
    }

    ~Fdi2Raw()
    {
        if (m_fdi)
            fdi2raw_header_free(m_fdi);
        if (m_file)
            fdi2raw_mem_close(m_file);
    }
    Fdi2Raw(const Fdi2Raw&) = delete;
    Fdi2Raw& operator=(const Fdi2Raw&) = delete;

    /// One revolution of `track` as MFM cells, or nullopt when fdi2raw makes nothing of it.
    std::optional<Cells> LoadTrack(int track)
    {
        if (track < 0 || track >= fdi2raw_get_last_track(m_fdi))
            return std::nullopt;
        // fdi2raw writes at most its 40000-byte track buffer, and a timing word for every
        // eight of its cells; the core's buffers are no bigger.
        std::vector<uae_u16> words(kMaxWords, 0);
        std::vector<uae_u16> timing(kMaxWords, 0);
        int lengthBits = 0;
        int indexOffset = 0;
        int multiRev = 0;
        if (fdi2raw_loadtrack(m_fdi, words.data(), timing.data(), track, &lengthBits, &indexOffset,
                              &multiRev, 1) <= 0 ||
            lengthBits <= 0)
            return std::nullopt;
        Cells cells;
        cells.bits = std::min<size_t>(static_cast<size_t>(lengthBits), kMaxWords * 16);
        cells.bytes.resize((cells.bits + 15) / 16 * 2);
        for (size_t i = 0; i < cells.bytes.size() / 2; ++i) {
            cells.bytes[i * 2] = static_cast<uint8_t>(words[i] >> 8);
            cells.bytes[i * 2 + 1] = static_cast<uint8_t>(words[i]);
        }
        return cells;
    }

private:
    Fdi2Raw() = default;
    static constexpr size_t kMaxWords = 0x10000;
    struct zfile* m_file = nullptr;
    FDI* m_fdi = nullptr;
};

// --- Flux (pulse-stream) tracks ------------------------------------------------------------
//
// A pulse-stream track: the pulse count, four 24-bit stream sizes (the top two bits the
// compression mode) for the average, minimum, maximum and index streams, then the streams.
// Only the averages are needed to read the sectors: without the others fdi2raw takes every
// pulse as stable and the revolution as starting at the first.

constexpr uint32_t kMaxPulses = 0x40000; // a DD revolution is ~40000
constexpr size_t kMaxHuffmanNodes = 2 * 65536;
constexpr int kMaxSubStreams = 32;

class StreamReader
{
public:
    StreamReader(const uint8_t* p, size_t len) : m_p(p), m_len(len) {}
    bool Byte(uint8_t& out)
    {
        if (m_pos >= m_len)
            return false;
        out = m_p[m_pos++];
        return true;
    }
    void Unread() { --m_pos; }

private:
    const uint8_t* m_p;
    size_t m_len;
    size_t m_pos = 0;
};

// fdi2raw's fdi_decode - sub-streams of Huffman-coded values OR-ed in at a shift - with every
// read bounded and the tree built without recursion. nullopt on anything fdi_decode would
// have read past the stream for.
std::optional<std::vector<uint32_t>> HuffmanPulses(const uint8_t* p, size_t len, uint32_t pulses)
{
    struct Node
    {
        int left = -1;
        int right = -1;
        uint16_t v = 0;
    };
    StreamReader in(p, len);
    std::vector<uint32_t> out(pulses, 0);
    uint8_t shift = 1;
    for (int sub = 0; shift; ++sub) {
        if (sub >= kMaxSubStreams)
            return std::nullopt;
        uint8_t signExtend = 0, sixteen = 0, temp = 0;
        if (!in.Byte(signExtend) || !in.Byte(sixteen) || !in.Byte(temp))
            return std::nullopt;
        shift = signExtend & 0x7F;
        signExtend &= 0x80;
        sixteen &= 0x80;
        uint8_t temp2 = 0x80;
        auto nextBit = [&]() -> bool {
            temp2 >>= 1;
            if (!temp2) {
                if (!in.Byte(temp))
                    return false;
                temp2 = 0x80;
            }
            return true;
        };

        // The tree's shape, depth first: a 1 bit is a leaf, a 0 an inner node.
        std::vector<Node> tree(1);
        std::vector<int> pending{0};
        std::vector<int> leaves;
        while (!pending.empty()) {
            const int n = pending.back();
            pending.pop_back();
            const bool leaf = (temp & temp2) != 0;
            if (!nextBit())
                return std::nullopt;
            if (leaf) {
                leaves.push_back(n);
                continue;
            }
            if (tree.size() + 2 > kMaxHuffmanNodes)
                return std::nullopt;
            tree[static_cast<size_t>(n)].left = static_cast<int>(tree.size());
            tree[static_cast<size_t>(n)].right = static_cast<int>(tree.size() + 1);
            tree.emplace_back();
            tree.emplace_back();
            pending.push_back(tree[static_cast<size_t>(n)].right);
            pending.push_back(tree[static_cast<size_t>(n)].left);
        }
        if (temp2 == 0x80)
            in.Unread();

        // The leaves' values, in the same order.
        for (const int n : leaves) {
            uint8_t hi = 0, lo = 0;
            if (!in.Byte(hi) || (sixteen && !in.Byte(lo)))
                return std::nullopt;
            tree[static_cast<size_t>(n)].v = sixteen ? static_cast<uint16_t>((hi << 8) | lo) : hi;
        }

        temp2 = 0;
        for (uint32_t i = 0; i < pulses; ++i) {
            const Node* node = &tree[0];
            while (node->left >= 0) {
                if (!nextBit())
                    return std::nullopt;
                node = &tree[static_cast<size_t>((temp & temp2) ? node->right : node->left)];
            }
            uint32_t v = node->v;
            if (signExtend && sixteen && (v & 0x8000))
                v |= 0xFFFF0000u;
            else if (signExtend && !sixteen && (v & 0x80))
                v |= 0xFFFFFF00u;
            out[i] |= shift < 32 ? v << shift : 0;
        }
    }
    return out;
}

// The average pulse lengths of a pulse-stream track, or nullopt when the track is malformed
// or would send fdi2raw's PLL somewhere it cannot come back from.
std::optional<std::vector<uint32_t>> FluxPulses(const uint8_t* p, size_t len)
{
    if (len < 16)
        return std::nullopt;
    const uint32_t pulses = be::U32(p);
    if (pulses == 0 || pulses > kMaxPulses)
        return std::nullopt;
    const uint32_t avgSize = be::U24(p + 4);
    const size_t avgLen = avgSize & 0x3FFFFF;
    int mode = static_cast<int>(avgSize >> 22);
    if (avgLen > len - 16)
        return std::nullopt;
    // fdi2raw's own rule: an "uncompressed" stream too short to be one is Huffman.
    if (mode == 0 && static_cast<size_t>(pulses) * 2 > avgLen)
        mode = 1;
    std::optional<std::vector<uint32_t>> values;
    if (mode == 0) {
        if (avgLen < static_cast<size_t>(pulses) * 4)
            return std::nullopt;
        values.emplace(pulses);
        for (uint32_t i = 0; i < pulses; ++i)
            (*values)[i] = be::U32(p + 16 + i * 4);
    } else if (mode == 1) {
        values = HuffmanPulses(p + 16, avgLen, pulses);
    }
    if (!values)
        return std::nullopt;

    // fdi2raw takes a revolution as 100000 cells and its PLL's cell size as the total over
    // 12500: too short a total makes that zero and the PLL never leaves its first pulse, and
    // its 32-bit total must not wrap. No MFM pulse is 4096 cells long; one that says so is
    // cut down, or the PLL spends minutes on it.
    uint64_t total = 0;
    for (const uint32_t v : *values)
        total += v;
    if (total < 12500u * 16 || total > 0xFFFFFFFFull)
        return std::nullopt;
    const uint32_t longest = static_cast<uint32_t>(total / 100000 * 4096);
    for (auto& v : *values)
        v = std::min(v, longest);
    return values;
}

// An FDI holding one track: `pulses` as an uncompressed pulse stream and nothing else.
std::vector<uint8_t> SingleFluxTrackImage(const std::vector<uint32_t>& pulses)
{
    std::vector<uint8_t> blob(16 + pulses.size() * 4, 0);
    PutBe32(blob.data(), static_cast<uint32_t>(pulses.size()));
    const uint32_t avgBytes = static_cast<uint32_t>(pulses.size() * 4); // mode 0
    blob[4] = static_cast<uint8_t>(avgBytes >> 16);
    blob[5] = static_cast<uint8_t>(avgBytes >> 8);
    blob[6] = static_cast<uint8_t>(avgBytes);
    for (size_t i = 0; i < pulses.size(); ++i)
        PutBe32(blob.data() + 16 + i * 4, pulses[i]);
    blob.resize((blob.size() + 255) / 256 * 256, 0);
    const size_t units = blob.size() / 256; // <= 0x1000 for kMaxPulses

    std::vector<uint8_t> image(512, 0);
    std::memcpy(image.data(), kSignature, kSignatureLen);
    image[kVersionMajor] = 2; // 2.0: no header CRC
    image[kTrackTable] = static_cast<uint8_t>(0x80 | (units >> 8));
    image[kTrackTable + 1] = static_cast<uint8_t>(units);
    image.insert(image.end(), blob.begin(), blob.end());
    return image;
}

} // namespace

bool FdiConverter::IsFdi(const std::vector<uint8_t>& data)
{
    return data.size() >= 512 && std::memcmp(data.data(), kSignature, kSignatureLen) == 0 &&
           (data[kVersionMajor] == 1 || data[kVersionMajor] == 2);
}

std::optional<std::vector<uint8_t>>
FdiConverter::ConvertToBuffer(const std::vector<uint8_t>& fdiData,
                              std::vector<IpfTrackInfo>* outTracks)
{
    if (!IsFdi(fdiData))
        return std::nullopt;

    uint32_t tracks = (be::U16(fdiData.data() + kLastTrack) + 1u) * (fdiData[kLastHead] + 1u);
    tracks = std::min(tracks, kMaxTracks);
    const bool reversedSide = (fdiData[kFlags] & 4) != 0;

    // The track table must fit in the header area the data offsets skip.
    const size_t dataStart = FirstTrackOffset(tracks);
    if (kTrackTable + static_cast<size_t>(tracks) * 2 > dataStart || dataStart > fdiData.size())
        return std::nullopt;

    struct TrackDesc
    {
        uint8_t type = 0;
        uint8_t size = 0;
        size_t offs = 0;
        size_t len = 0;
    };
    std::vector<TrackDesc> descs(tracks);
    size_t offs = dataStart;
    for (uint32_t i = 0; i < tracks; ++i) {
        TrackDesc& d = descs[i];
        d.type = fdiData[kTrackTable + i * 2];
        d.size = fdiData[kTrackTable + i * 2 + 1];
        d.offs = offs;
        d.len = TrackBytes(d.type, d.size);
        offs += d.len;
    }

    // Pass 1: decode every track, before the image's size is known - an HD disk stored as
    // bitstreams says so only through the sectors it holds.
    struct Decoded
    {
        IpfTrackInfo info;
        const uint8_t* sectorData = nullptr; // types 0x01 / 0x02: the sectors as such
        size_t sectorBytes = 0;
        std::optional<AmigaMfmDecoder::Track> mfm; // bitstream tracks, decoded
        bool counted = false;                      // false: left to the emulator
    };
    std::vector<Decoded> decoded;
    const uint32_t adfTracks = std::min(tracks, kAdfTracks);
    decoded.reserve(adfTracks);
    bool hd = false;
    std::unique_lock<std::mutex> fdi2rawLock(g_fdi2rawMutex, std::defer_lock);
    std::unique_ptr<Fdi2Raw> fdi2raw; // declared after the lock: closed before it is released
    bool fdi2rawTried = false;

    for (uint32_t t = 0; t < adfTracks; ++t) {
        // The core reads cylinder/head track t from the file's track t ^ reversed.
        uint32_t fileTrack = reversedSide ? (t ^ 1u) : t;
        if (fileTrack >= tracks)
            fileTrack = t;
        const TrackDesc& d = descs[fileTrack];
        Decoded& out = decoded.emplace_back();
        out.info.cylinder = t / 2;
        out.info.head = t % 2;

        const bool blobOk = d.offs <= fdiData.size() && d.len <= fdiData.size() - d.offs;
        if (!blobOk) {
            out.info.formatName = "Truncated";
        } else if (d.type == 0x00) {
            out.info.formatName = "Blank";
        } else if (d.type == 0x01 || d.type == 0x02) {
            const int secs = d.type == 0x01 ? std::min(d.size & 15, kDdSectors) : kHdSectors;
            out.sectorData = fdiData.data() + d.offs;
            out.sectorBytes = std::min(static_cast<size_t>(secs) * kSectorSize, d.len);
            out.info.formatName = "AmigaDOS";
            out.counted = true;
            hd = hd || d.type == 0x02;
        } else if ((d.type & 0xF0) == 0xF0 && d.len >= 4) {
            // Raw MFM: a 32-bit bit count, then the cells.
            const uint32_t bits = be::U32(fdiData.data() + d.offs);
            const size_t cellBits = std::min<size_t>(bits, (d.len - 4) * 8);
            out.mfm = DecodeBitstream(fdiData.data() + d.offs + 4, cellBits);
            out.info.mfmLengthBits = bits;
            out.info.formatName = "Raw MFM";
        } else if ((d.type & 0xC0) == 0x80 || (d.type & 0xF0) == 0xE0) {
            // Flux and "sectors described" tracks: fdi2raw turns them into the cells the
            // emulated drive would read.
            out.info.formatName = TrackTypeName(d.type);
            if (!fdi2rawLock.owns_lock())
                fdi2rawLock.lock();
            if ((d.type & 0xC0) == 0x80) {
                // A pulse stream goes to fdi2raw only as a checked, uncompressed copy.
                const auto pulses = FluxPulses(fdiData.data() + d.offs, d.len);
                if (!pulses)
                    out.info.formatName = "Flux (unreadable)";
                const auto image = pulses ? SingleFluxTrackImage(*pulses) : std::vector<uint8_t>{};
                auto one = pulses ? Fdi2Raw::Open(image) : nullptr;
                if (auto cells = one ? one->LoadTrack(0) : std::nullopt) {
                    out.mfm = DecodeBitstream(cells->bytes.data(), cells->bits);
                    out.info.mfmLengthBits = static_cast<uint32_t>(cells->bits);
                }
            } else if (!fdi2rawTried) {
                fdi2rawTried = true;
                fdi2raw = Fdi2Raw::Open(fdiData);
                if (!fdi2raw)
                    Logger::Warn("FDI: fdi2raw refused the header; \"sectors described\" tracks "
                                 "are left to the emulator");
            }
            if (fdi2raw && (d.type & 0xC0) != 0x80) {
                // fdi2raw maps the side itself: hand it the track the file stores at fileTrack.
                const uint32_t asked = reversedSide ? (fileTrack ^ 1u) : fileTrack;
                if (auto cells = fdi2raw->LoadTrack(static_cast<int>(asked))) {
                    out.mfm = DecodeBitstream(cells->bytes.data(), cells->bits);
                    out.info.mfmLengthBits = static_cast<uint32_t>(cells->bits);
                }
            }
        } else {
            out.info.formatName = TrackTypeName(d.type);
        }

        if (out.mfm) {
            for (const auto& sec : out.mfm->sectors)
                hd = hd || (sec.checksumOk && sec.trackNumber == t &&
                            sec.sectorNumber >= kDdSectors && sec.sectorNumber < kHdSectors);
        }
    }

    // Pass 2: lay the sectors into an image of the size the disk turned out to be.
    const int numSecs = hd ? kHdSectors : kDdSectors;
    const size_t trackBytes = static_cast<size_t>(numSecs) * kSectorSize;
    std::vector<uint8_t> adf(static_cast<size_t>(kAdfTracks) * trackBytes, 0);
    int standardTracks = 0;
    int otherTracks = 0;

    for (uint32_t t = 0; t < adfTracks; ++t) {
        Decoded& d = decoded[t];
        IpfTrackInfo& info = d.info;
        const size_t adfOffset = static_cast<size_t>(t) * trackBytes;
        if (d.sectorData) {
            const size_t bytes = std::min(d.sectorBytes, trackBytes);
            std::copy_n(d.sectorData, bytes, adf.begin() + static_cast<long>(adfOffset));
            info.sectorCount = static_cast<uint32_t>(bytes / kSectorSize);
            info.mfmLengthBits = static_cast<uint32_t>(bytes * 8);
            info.isStandard = info.sectorCount == static_cast<uint32_t>(numSecs);
        } else if (d.mfm) {
            for (const auto& sec : d.mfm->sectors) {
                if (!sec.checksumOk || sec.sectorNumber >= numSecs || sec.trackNumber != t)
                    continue;
                std::copy(sec.data.begin(), sec.data.end(),
                          adf.begin() +
                              static_cast<long>(adfOffset + sec.sectorNumber * kSectorSize));
                ++info.sectorCount;
            }
            info.isStandard = info.sectorCount == static_cast<uint32_t>(numSecs);
            if (info.isStandard)
                info.formatName = "AmigaDOS";
            d.counted = info.isStandard;
        }
        if (d.counted)
            ++standardTracks;
        else if (info.formatName != "Blank" && info.formatName != "Truncated")
            ++otherTracks;
        if (outTracks)
            outTracks->push_back(info);
    }

    Logger::Info("FDI: {} tracks, {} decoded as AmigaDOS, {} left to the emulator{}", tracks,
                 standardTracks, otherTracks, hd ? " (HD)" : "");
    return adf;
}

std::vector<uint8_t> FdiConverter::BuildFromAdf(const std::vector<uint8_t>& adf, bool rawMfm)
{
    return BuildFromAdf(adf, rawMfm ? Encoding::RawMfm : Encoding::SectorData);
}

std::vector<uint8_t> FdiConverter::BuildFromAdf(const std::vector<uint8_t>& adf, Encoding encoding,
                                                std::span<const uint32_t> onlyTracks)
{
    const bool hd = adf.size() >= static_cast<size_t>(kAdfTracks) * kHdSectors * kSectorSize;
    const int numSecs = hd ? kHdSectors : kDdSectors;
    const size_t trackBytes = static_cast<size_t>(numSecs) * kSectorSize;
    // fdi2raw's flux decoder expects 100000 cells a revolution, and its sector opcodes keep a
    // slot for every MFM data cell in a buffer 13 Amiga sectors fill: DD only, both.
    if ((encoding == Encoding::Flux || encoding == Encoding::SectorsDescribed) && hd)
        encoding = Encoding::SectorData;

    std::vector<uint8_t> out(512, 0);
    std::memcpy(out.data(), "Formatted Disk Image file\r\n", 27);
    std::memcpy(out.data() + 27, "Peekaboo", 8);
    out[57] = '\r';
    out[58] = '\n';
    out[139] = 0x1A;
    out[kVersionMajor] = 2; // 2.0: no header CRC
    out[141] = 0;
    out[kLastTrack] = 0;
    out[kLastTrack + 1] = 79; // 80 cylinders
    out[kLastHead] = 1;       // 2 heads
    out[145] = 2;             // 3.5"
    out[146] = 300 - 128;     // rpm
    out[148] = 2;             // 96 tpi... as close as the table gets to 135
    out[149] = 2;

    for (uint32_t t = 0; t < kAdfTracks; ++t) {
        const uint8_t* src = adf.data() + static_cast<size_t>(t) * trackBytes;
        uint8_t& type = out[kTrackTable + t * 2];
        uint8_t& size = out[kTrackTable + t * 2 + 1];
        const bool listed = onlyTracks.empty() ||
                            std::find(onlyTracks.begin(), onlyTracks.end(), t) != onlyTracks.end();
        const Encoding enc = listed ? encoding : Encoding::SectorData;
        if (enc == Encoding::SectorData) {
            type = hd ? 0x02 : 0x01;
            size = hd ? static_cast<uint8_t>(trackBytes / 256) : static_cast<uint8_t>(numSecs);
            out.insert(out.end(), src, src + trackBytes);
            continue;
        }
        std::vector<std::array<uint8_t, kSectorSize>> sectors(static_cast<size_t>(numSecs));
        for (int s = 0; s < numSecs; ++s)
            std::memcpy(sectors[static_cast<size_t>(s)].data(), src + s * kSectorSize, kSectorSize);

        std::vector<uint8_t> blob;
        if (enc == Encoding::RawMfm) {
            // A track as trackdisk leaves it: 12668 bytes a revolution (twice that at HD), so
            // the gap is what is left after the sectors. A longer track would not fit the
            // 12800-byte read trackdisk starts at whichever sync comes round first.
            const size_t trackLen = hd ? 2 * 12668 : 12668;
            const auto mfm = AmigaMfmDecoder::EncodeWritableTrack(
                static_cast<uint8_t>(t), sectors,
                trackLen - static_cast<size_t>(numSecs) * AmigaMfmDecoder::kSectorMfmBytes);
            // The bit count, then the cells. (Upstream fdi2raw read neither right - core
            // 1.128.0, patch 1650.)
            blob.resize(4 + mfm.size());
            PutBe32(blob.data(), static_cast<uint32_t>(mfm.size() * 8));
            std::copy(mfm.begin(), mfm.end(), blob.begin() + 4);
            type = hd ? 0xF4 : 0xF2; // raw, 500 / 250 kbit/s
        } else if (enc == Encoding::SectorsDescribed) {
            // Encoding byte, a 24-bit index offset, then fdi2raw's sector opcodes: a gap of
            // MFM-encoded zeroes, each sector as a "standard short Amiga sector" (0x27:
            // number, sectors to the gap, 512 bytes) and the end marker. The track number in
            // each header is the one fdi2raw is reading. 0x27 drops the cell it starts with,
            // so a 0 cell (0x00) goes in front of each, as fdi2raw's own track_amiga does it:
            // without it every sector sits a cell after the last, and trackdisk, which looks
            // for them a word at a time, finds the first one only.
            blob = {0x00, 0x00, 0x00, 0x00};
            blob.insert(blob.end(), {0x09, 0x00, 0x00, 0x09, 0x00, 0x00}); // 2 x 256 bytes
            for (int s = 0; s < numSecs; ++s) {
                blob.push_back(0x00);
                blob.push_back(0x27);
                blob.push_back(static_cast<uint8_t>(s));
                blob.push_back(static_cast<uint8_t>(numSecs - s));
                const auto& data = sectors[static_cast<size_t>(s)];
                blob.insert(blob.end(), data.begin(), data.end());
            }
            blob.push_back(0xFF);
            blob.push_back(0x00); // fdi2raw calls reading up to the last byte an overrun
            type = hd ? 0xE4 : 0xE2;
        } else {
            // Flux: one revolution of 100000 cells as uncompressed pulse lengths, every
            // pulse the gap to the next 1 cell. No min/max or index streams - fdi2raw then
            // takes every pulse as stable and the revolution as starting at the first. The
            // revolution starts inside sector 5, as a read starts wherever the index is.
            constexpr size_t kCells = 100000;
            constexpr uint32_t kCellTime = 100;
            const size_t gap =
                kCells / 8 - static_cast<size_t>(numSecs) * AmigaMfmDecoder::kSectorMfmBytes;
            const auto mfm =
                AmigaMfmDecoder::EncodeWritableTrack(static_cast<uint8_t>(t), sectors, gap);
            const size_t start = (gap + 5 * AmigaMfmDecoder::kSectorMfmBytes + 300) * 8;
            std::vector<uint32_t> ones;
            for (size_t i = 0; i < kCells; ++i) {
                const size_t c = (i + start) % kCells;
                if (mfm[c >> 3] & (0x80 >> (c & 7)))
                    ones.push_back(static_cast<uint32_t>(i));
            }
            const size_t pulses = ones.size();
            blob.resize(16 + pulses * 4, 0);
            PutBe32(blob.data(), static_cast<uint32_t>(pulses));
            const uint32_t avgBytes = static_cast<uint32_t>(pulses * 4); // mode 0: raw
            blob[4] = static_cast<uint8_t>(avgBytes >> 16);
            blob[5] = static_cast<uint8_t>(avgBytes >> 8);
            blob[6] = static_cast<uint8_t>(avgBytes);
            for (size_t k = 0; k < pulses; ++k) {
                const uint32_t prev = k ? ones[k - 1] : ones[pulses - 1];
                const uint32_t cells =
                    k ? ones[k] - prev : ones[0] + static_cast<uint32_t>(kCells) - prev;
                PutBe32(blob.data() + 16 + k * 4, cells * kCellTime);
            }
        }
        blob.resize((blob.size() + 255) / 256 * 256, 0);
        const size_t units = blob.size() / 256;
        if (enc == Encoding::Flux) {
            type = static_cast<uint8_t>(0x80 | (units >> 8));
            size = static_cast<uint8_t>(units);
        } else {
            size = static_cast<uint8_t>(units);
        }
        out.insert(out.end(), blob.begin(), blob.end());
    }
    return out;
}

} // namespace adm::core
