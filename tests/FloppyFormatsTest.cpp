// The floppy formats the decode pipeline gained in the Dec 2026 todo sweep: gzip (.adz),
// FDI, a .7z's member choice - and an HD (3520-block) ADF through the disk manager's own
// volume code.

#include <gtest/gtest.h>

#include "core/AdfWrapper.h"
#include "core/BlankDisk.h"
#include "core/FdiConverter.h"
#include "core/FloppyArchive.h"
#include "core/GzipUtils.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <random>
#include <span>

using namespace adm::core;

namespace {

constexpr size_t kDdBytes = 901120;
constexpr size_t kHdBytes = 1802240;

std::vector<uint8_t> Pattern(size_t size, uint32_t seed)
{
    std::vector<uint8_t> v(size);
    std::mt19937 rng(seed);
    for (auto& b : v)
        b = static_cast<uint8_t>(rng());
    return v;
}

// A formatted, writable volume of the given size with one file in the root.
bool MakeVolume(AdfHandler& vol, size_t bytes, const std::vector<uint8_t>& file)
{
    vol.SetWriteProtected(false);
    if (!vol.Mount(std::vector<uint8_t>(bytes, 0)))
        return false;
    if (!vol.Format("Formats", false))
        return false;
    return vol.ImportFile(0, "payload.bin", file);
}

} // namespace

// ---------------------------------------------------------------------------
// gzip
// ---------------------------------------------------------------------------

TEST(GzipUtils, RoundTripsAnImage)
{
    const auto adf = Pattern(kDdBytes, 1);
    std::vector<uint8_t> packed, unpacked;
    std::string error;
    ASSERT_TRUE(gzip::Compress(adf, packed, error)) << error;
    EXPECT_TRUE(gzip::IsGzip(packed));
    ASSERT_TRUE(gzip::Decompress(packed, 4 * 1024 * 1024, unpacked, error)) << error;
    EXPECT_EQ(unpacked, adf);
}

TEST(GzipUtils, ReadsConcatenatedMembers)
{
    const auto a = Pattern(1000, 2), b = Pattern(3000, 3);
    std::vector<uint8_t> pa, pb, out;
    std::string error;
    ASSERT_TRUE(gzip::Compress(a, pa, error));
    ASSERT_TRUE(gzip::Compress(b, pb, error));
    pa.insert(pa.end(), pb.begin(), pb.end());
    ASSERT_TRUE(gzip::Decompress(pa, 1 << 20, out, error)) << error;
    auto both = a;
    both.insert(both.end(), b.begin(), b.end());
    EXPECT_EQ(out, both);
}

TEST(GzipUtils, RefusesACutStreamACorruptOneAndAnOversizedOne)
{
    const auto adf = Pattern(kDdBytes, 4);
    std::vector<uint8_t> packed, out;
    std::string error;
    ASSERT_TRUE(gzip::Compress(adf, packed, error));

    auto cut = packed;
    cut.resize(cut.size() / 2);
    EXPECT_FALSE(gzip::Decompress(cut, 4 << 20, out, error));
    EXPECT_FALSE(error.empty());
    EXPECT_TRUE(out.empty());

    auto corrupt = packed;
    corrupt[corrupt.size() - 6] ^= 0xFF; // the trailer's CRC-32
    EXPECT_FALSE(gzip::Decompress(corrupt, 4 << 20, out, error));

    EXPECT_FALSE(gzip::Decompress(packed, kDdBytes - 1, out, error));
    EXPECT_FALSE(gzip::Decompress(adf, 4 << 20, out, error)); // not gzip at all
}

TEST(GzipUtils, InnerNameUndoesTheCompressedExtension)
{
    EXPECT_EQ(gzip::InnerName("Game.adz"), "Game.adf");
    EXPECT_EQ(gzip::InnerName("GAME.ADZ"), "GAME.adf");
    EXPECT_EQ(gzip::InnerName("Game.adf.gz"), "Game.adf");
    EXPECT_EQ(gzip::InnerName("Game.ipf.gz"), "Game.ipf");
    EXPECT_EQ(gzip::InnerName("Game.adf"), "Game.adf");
}

// ---------------------------------------------------------------------------
// FDI
// ---------------------------------------------------------------------------

TEST(FdiConverter, SectorTracksRoundTripADdDisk)
{
    const auto adf = Pattern(kDdBytes, 5);
    const auto fdi = FdiConverter::BuildFromAdf(adf);
    ASSERT_TRUE(FdiConverter::IsFdi(fdi));
    std::vector<IpfTrackInfo> tracks;
    auto decoded = FdiConverter::ConvertToBuffer(fdi, &tracks);
    ASSERT_TRUE(decoded);
    EXPECT_EQ(*decoded, adf);
    ASSERT_EQ(tracks.size(), 160u);
    EXPECT_TRUE(tracks[0].isStandard);
    EXPECT_EQ(tracks[159].sectorCount, 11u);
    EXPECT_EQ(tracks[159].cylinder, 79u);
    EXPECT_EQ(tracks[159].head, 1u);
}

TEST(FdiConverter, RawMfmTracksDecodeThroughTheMfmDecoder)
{
    const auto adf = Pattern(kDdBytes, 6);
    const auto fdi = FdiConverter::BuildFromAdf(adf, /*rawMfm*/ true);
    EXPECT_EQ(fdi[152], 0xF2); // track 0 stored raw
    std::vector<IpfTrackInfo> tracks;
    auto decoded = FdiConverter::ConvertToBuffer(fdi, &tracks);
    ASSERT_TRUE(decoded);
    EXPECT_EQ(*decoded, adf);
    EXPECT_TRUE(std::all_of(tracks.begin(), tracks.end(),
                            [](const IpfTrackInfo& t) { return t.isStandard; }));
}

TEST(FdiConverter, AmigaHdTracksMakeAnHdSizedImage)
{
    const auto adf = Pattern(kHdBytes, 7);
    const auto fdi = FdiConverter::BuildFromAdf(adf);
    EXPECT_EQ(fdi[152], 0x02);
    auto decoded = FdiConverter::ConvertToBuffer(fdi);
    ASSERT_TRUE(decoded);
    EXPECT_EQ(decoded->size(), kHdBytes);
    EXPECT_EQ(*decoded, adf);
}

TEST(FdiConverter, HdRawMfmTracksMakeAnHdSizedImage)
{
    // The decoder used to keep sector numbers 0-10 only: an HD disk stored as raw MFM came out
    // a DD image with half of every track missing.
    const auto adf = Pattern(kHdBytes, 13);
    const auto fdi = FdiConverter::BuildFromAdf(adf, FdiConverter::Encoding::RawMfm);
    EXPECT_EQ(fdi[152], 0xF4); // raw, 500 kbit/s
    std::vector<IpfTrackInfo> tracks;
    auto decoded = FdiConverter::ConvertToBuffer(fdi, &tracks);
    ASSERT_TRUE(decoded);
    EXPECT_EQ(decoded->size(), kHdBytes);
    EXPECT_EQ(*decoded, adf);
    ASSERT_EQ(tracks.size(), 160u);
    EXPECT_EQ(tracks[0].sectorCount, 22u);
    EXPECT_TRUE(tracks[0].isStandard);
}

TEST(FdiConverter, SectorsDescribedTracksDecodeThroughFdi2raw)
{
    const auto adf = Pattern(kDdBytes, 14);
    const auto fdi = FdiConverter::BuildFromAdf(adf, FdiConverter::Encoding::SectorsDescribed);
    EXPECT_EQ(fdi[152], 0xE2);
    std::vector<IpfTrackInfo> tracks;
    auto decoded = FdiConverter::ConvertToBuffer(fdi, &tracks);
    ASSERT_TRUE(decoded);
    EXPECT_EQ(*decoded, adf);
    EXPECT_TRUE(std::all_of(tracks.begin(), tracks.end(), [](const IpfTrackInfo& t) {
        return t.isStandard && t.formatName == "AmigaDOS";
    }));
}

TEST(FdiConverter, AnHdDiskIsNeverWrittenAsSectorsDescribed)
{
    // fdi2raw keeps a slot for every MFM data cell of a described track in a 60000-entry
    // buffer: 13 Amiga sectors fill it, so neither the core nor the browser could read one.
    const auto adf = Pattern(kHdBytes, 15);
    const auto fdi = FdiConverter::BuildFromAdf(adf, FdiConverter::Encoding::SectorsDescribed);
    EXPECT_EQ(fdi[152], 0x02);
    auto decoded = FdiConverter::ConvertToBuffer(fdi);
    ASSERT_TRUE(decoded);
    EXPECT_EQ(decoded->size(), kHdBytes);
    EXPECT_EQ(*decoded, adf);
}

namespace {

constexpr uint32_t kFluxTracks[] = {0, 1, 80, 159};

// The pulse count and average stream of an FDI's track 0 - a pulse-stream track BuildFromAdf
// wrote uncompressed - and where that track's bytes end.
struct FluxTrack0
{
    std::vector<uint32_t> pulses;
    size_t end = 0;
};

FluxTrack0 ReadFluxTrack0(const std::vector<uint8_t>& fdi)
{
    FluxTrack0 out;
    const size_t units = (static_cast<size_t>(fdi[152] & 0x3F) << 8) | fdi[153];
    out.end = 512 + units * 256;
    const uint8_t* p = fdi.data() + 512;
    const uint32_t n = (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (p[2] << 8) | p[3];
    for (uint32_t i = 0; i < n; ++i) {
        const uint8_t* v = p + 16 + i * 4;
        out.pulses.push_back((uint32_t(v[0]) << 24) | (uint32_t(v[1]) << 16) | (v[2] << 8) | v[3]);
    }
    return out;
}

// `fdi` with track 0 replaced by `blob` (padded to whole pages) and the track table entry
// to match; every later track's data moves with it.
std::vector<uint8_t> ReplaceTrack0(const std::vector<uint8_t>& fdi, size_t oldEnd,
                                   std::vector<uint8_t> blob)
{
    blob.resize((blob.size() + 255) / 256 * 256, 0);
    const size_t units = blob.size() / 256;
    std::vector<uint8_t> out(fdi.begin(), fdi.begin() + 512);
    out[152] = static_cast<uint8_t>(0x80 | (units >> 8));
    out[153] = static_cast<uint8_t>(units);
    out.insert(out.end(), blob.begin(), blob.end());
    out.insert(out.end(), fdi.begin() + static_cast<long>(oldEnd), fdi.end());
    return out;
}

// A pulse-stream header: the count, then the four stream sizes (mode in the top two bits).
std::vector<uint8_t> FluxHeader(uint32_t pulses, uint32_t avgSize)
{
    std::vector<uint8_t> h(16, 0);
    h[0] = static_cast<uint8_t>(pulses >> 24);
    h[1] = static_cast<uint8_t>(pulses >> 16);
    h[2] = static_cast<uint8_t>(pulses >> 8);
    h[3] = static_cast<uint8_t>(pulses);
    h[4] = static_cast<uint8_t>(avgSize >> 16);
    h[5] = static_cast<uint8_t>(avgSize >> 8);
    h[6] = static_cast<uint8_t>(avgSize);
    return h;
}

class BitWriter
{
public:
    void Bit(bool b)
    {
        if (m_bit == 0)
            bytes.push_back(0);
        if (b)
            bytes.back() |= static_cast<uint8_t>(0x80 >> m_bit);
        m_bit = (m_bit + 1) & 7;
    }
    std::vector<uint8_t> bytes;

private:
    int m_bit = 0;
};

// `values` as one Huffman sub-stream the way FDI 2.0 stores it (mode 1): a balanced tree over
// the distinct values, its shape as bits (1 = leaf), the leaves' 16-bit values, then the codes.
std::vector<uint8_t> HuffmanStream(const std::vector<uint32_t>& values)
{
    std::vector<uint32_t> distinct(values);
    std::sort(distinct.begin(), distinct.end());
    distinct.erase(std::unique(distinct.begin(), distinct.end()), distinct.end());
    std::map<uint32_t, std::vector<bool>> codes;
    BitWriter shape;
    std::function<void(size_t, size_t, std::vector<bool>)> build = [&](size_t lo, size_t hi,
                                                                       std::vector<bool> path) {
        if (hi - lo == 1) {
            shape.Bit(true);
            codes[distinct[lo]] = path;
            return;
        }
        shape.Bit(false);
        const size_t mid = (lo + hi) / 2;
        auto left = path;
        left.push_back(false);
        build(lo, mid, left);
        path.push_back(true);
        build(mid, hi, path);
    };
    build(0, distinct.size(), {});

    std::vector<uint8_t> out = {0x00, 0x80}; // last sub-stream (shift 0), 16-bit values
    out.insert(out.end(), shape.bytes.begin(), shape.bytes.end());
    for (const uint32_t v : distinct) {
        out.push_back(static_cast<uint8_t>(v >> 8));
        out.push_back(static_cast<uint8_t>(v));
    }
    BitWriter data;
    for (const uint32_t v : values)
        for (const bool b : codes[v])
            data.Bit(b);
    out.insert(out.end(), data.bytes.begin(), data.bytes.end());
    return out;
}

} // namespace

TEST(FdiConverter, FluxTracksDecodeThroughFdi2raw)
{
    // Each flux revolution starts inside sector 5: the decode reads round the index.
    const auto adf = Pattern(kDdBytes, 16);
    const auto fdi =
        FdiConverter::BuildFromAdf(adf, FdiConverter::Encoding::Flux, std::span(kFluxTracks));
    EXPECT_EQ(fdi[152] & 0xC0, 0x80);
    EXPECT_EQ(fdi[152 + 2 * 2], 0x01); // track 2: sector data
    std::vector<IpfTrackInfo> tracks;
    auto decoded = FdiConverter::ConvertToBuffer(fdi, &tracks);
    ASSERT_TRUE(decoded);
    EXPECT_EQ(*decoded, adf);
    for (const uint32_t t : kFluxTracks) {
        EXPECT_TRUE(tracks[t].isStandard) << "track " << t;
        EXPECT_EQ(tracks[t].sectorCount, 11u) << "track " << t;
        EXPECT_EQ(tracks[t].formatName, "AmigaDOS") << "track " << t;
        EXPECT_GT(tracks[t].mfmLengthBits, 95000u) << "track " << t;
    }
}

TEST(FdiConverter, AHuffmanCodedPulseStreamDecodesLikeAnUncompressedOne)
{
    const auto adf = Pattern(kDdBytes, 17);
    const uint32_t first[] = {0};
    const auto fdi = FdiConverter::BuildFromAdf(adf, FdiConverter::Encoding::Flux, first);
    const auto track0 = ReadFluxTrack0(fdi);
    ASSERT_GT(track0.pulses.size(), 30000u);
    const auto stream = HuffmanStream(track0.pulses);
    auto blob = FluxHeader(static_cast<uint32_t>(track0.pulses.size()),
                           (1u << 22) | static_cast<uint32_t>(stream.size()));
    blob.insert(blob.end(), stream.begin(), stream.end());
    const auto packed = ReplaceTrack0(fdi, track0.end, blob);
    ASSERT_LT(packed.size(), fdi.size()); // it did compress

    std::vector<IpfTrackInfo> tracks;
    auto decoded = FdiConverter::ConvertToBuffer(packed, &tracks);
    ASSERT_TRUE(decoded);
    EXPECT_EQ(*decoded, adf);
    EXPECT_TRUE(tracks[0].isStandard);
}

TEST(FdiConverter, MalformedPulseStreamsAreRefusedNotRun)
{
    // fdi2raw trusts a pulse stream: its Huffman decoder recurses on the file's bits and its
    // PLL writes cells without a bound. None of these may reach it as the file has them.
    const auto adf = Pattern(kDdBytes, 18);
    const uint32_t first[] = {0};
    const auto fdi = FdiConverter::BuildFromAdf(adf, FdiConverter::Encoding::Flux, first);
    const auto track0 = ReadFluxTrack0(fdi);
    const uint32_t n = static_cast<uint32_t>(track0.pulses.size());

    std::vector<std::pair<const char*, std::vector<uint8_t>>> cases;
    // A Huffman tree that never ends: every shape bit says "inner node".
    {
        auto blob = FluxHeader(n, (1u << 22) | 4000);
        blob.insert(blob.end(), {0x00, 0x80});
        blob.insert(blob.end(), 3998, 0x00);
        cases.emplace_back("endless tree", blob);
    }
    // A Huffman stream that ends before its pulses do.
    {
        auto stream = HuffmanStream(track0.pulses);
        stream.resize(stream.size() / 2);
        auto blob = FluxHeader(n, (1u << 22) | static_cast<uint32_t>(stream.size()));
        blob.insert(blob.end(), stream.begin(), stream.end());
        cases.emplace_back("short stream", blob);
    }
    auto uncompressed = [](const std::vector<uint32_t>& pulses) {
        auto blob = FluxHeader(static_cast<uint32_t>(pulses.size()),
                               static_cast<uint32_t>(pulses.size() * 4));
        for (const uint32_t v : pulses)
            blob.insert(blob.end(), {static_cast<uint8_t>(v >> 24), static_cast<uint8_t>(v >> 16),
                                     static_cast<uint8_t>(v >> 8), static_cast<uint8_t>(v)});
        return blob;
    };
    // More pulses than any revolution has.
    {
        auto blob = FluxHeader(0x100000, 0x100000);
        blob.resize(blob.size() + 0x100000, 0x01);
        cases.emplace_back("too many pulses", blob);
    }
    // A stream the size field says is bigger than the track.
    {
        auto blob = FluxHeader(n, 0x3FFFFF);
        blob.resize(blob.size() + 4096, 0x10);
        cases.emplace_back("oversized stream", blob);
    }
    // Pulses that add up to almost nothing: fdi2raw's cell size would be zero.
    cases.emplace_back("zero cell size", uncompressed(std::vector<uint32_t>(n, 1)));
    // One pulse nearly the whole 32-bit total long among short ones.
    {
        std::vector<uint32_t> pulses(50000, 300);
        pulses[2] = 0xF0000000u;
        cases.emplace_back("one long pulse", uncompressed(pulses));
    }
    // A revolution's worth of time cut into so many pulses that fdi2raw, which makes every
    // pulse at least two cells, would write past its track and timing buffers.
    {
        std::vector<uint32_t> pulses(0x40000, 100);
        pulses[1] = 10000;
        cases.emplace_back("pulse flood", uncompressed(pulses));
    }

    for (const auto& [name, blob] : cases) {
        const auto image = ReplaceTrack0(fdi, track0.end, blob);
        std::vector<IpfTrackInfo> tracks;
        auto decoded = FdiConverter::ConvertToBuffer(image, &tracks);
        ASSERT_TRUE(decoded) << name;
        EXPECT_FALSE(tracks[0].isStandard) << name;
        // The rest of the disk is untouched.
        constexpr size_t kTrack = 11 * 512;
        EXPECT_TRUE(std::equal(decoded->begin() + kTrack, decoded->end(), adf.begin() + kTrack))
            << name;
    }
}

TEST(FdiConverter, AReversedSideImageSwapsTheHeads)
{
    const auto adf = Pattern(kDdBytes, 8);
    auto fdi = FdiConverter::BuildFromAdf(adf);
    fdi[147] |= 4;
    auto decoded = FdiConverter::ConvertToBuffer(fdi);
    ASSERT_TRUE(decoded);
    constexpr size_t kTrack = 11 * 512;
    // ADF track 0 now comes from the file's track 1, and track 1 from its track 0.
    EXPECT_TRUE(std::equal(decoded->begin(), decoded->begin() + kTrack, adf.begin() + kTrack));
    EXPECT_TRUE(std::equal(decoded->begin() + kTrack, decoded->begin() + 2 * kTrack, adf.begin()));
}

TEST(FdiConverter, TracksItCannotDecodeAreBlankAndNamed)
{
    const auto adf = Pattern(kDdBytes, 9);
    auto fdi = FdiConverter::BuildFromAdf(adf);
    // Track 2 becomes blank (type 0, no data) and track 3 a 1-page pulse stream; every
    // later track's data has to move to match the new sizes.
    std::vector<uint8_t> rebuilt(fdi.begin(), fdi.begin() + 512);
    constexpr size_t kTrack = 11 * 512;
    for (size_t t = 0; t < 160; ++t) {
        const auto* src = adf.data() + t * kTrack;
        if (t == 2) {
            rebuilt[152 + t * 2] = 0x00;
            rebuilt[152 + t * 2 + 1] = 0;
        } else if (t == 3) {
            rebuilt[152 + t * 2] = 0x80;
            rebuilt[152 + t * 2 + 1] = 1;
            rebuilt.insert(rebuilt.end(), 256, 0xAB);
        } else {
            rebuilt.insert(rebuilt.end(), src, src + kTrack);
        }
    }
    std::vector<IpfTrackInfo> tracks;
    auto decoded = FdiConverter::ConvertToBuffer(rebuilt, &tracks);
    ASSERT_TRUE(decoded);
    EXPECT_EQ(tracks[2].formatName, "Blank");
    EXPECT_EQ(tracks[3].formatName, "Flux (unreadable)");
    EXPECT_FALSE(tracks[3].isStandard);
    EXPECT_TRUE(std::all_of(decoded->begin() + 2 * kTrack, decoded->begin() + 4 * kTrack,
                            [](uint8_t b) { return b == 0; }));
    // Everything after the odd tracks is still in its place.
    EXPECT_TRUE(
        std::equal(decoded->begin() + 4 * kTrack, decoded->end(), adf.begin() + 4 * kTrack));
}

TEST(FdiConverter, RefusesWhatIsNotAnFdi)
{
    EXPECT_FALSE(FdiConverter::IsFdi(Pattern(kDdBytes, 10)));
    auto fdi = FdiConverter::BuildFromAdf(Pattern(kDdBytes, 11));
    fdi[140] = 3; // a version the core does not read
    EXPECT_FALSE(FdiConverter::IsFdi(fdi));
    auto truncated = FdiConverter::BuildFromAdf(Pattern(kDdBytes, 12));
    truncated.resize(400);
    EXPECT_FALSE(FdiConverter::ConvertToBuffer(truncated));
}

// ---------------------------------------------------------------------------
// A .7z's member
// ---------------------------------------------------------------------------

namespace {

class FloppyArchiveTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        m_dir = std::filesystem::temp_directory_path() /
                ("floppy_archive_test_" +
                 std::to_string(::testing::UnitTest::GetInstance()->random_seed()) + "_" +
                 ::testing::UnitTest::GetInstance()->current_test_info()->name());
        std::filesystem::remove_all(m_dir);
        std::filesystem::create_directories(m_dir / "src");
    }
    void TearDown() override { std::filesystem::remove_all(m_dir); }

    void Put(const std::string& relative, const std::vector<uint8_t>& bytes)
    {
        const auto p = m_dir / "src" / relative;
        std::filesystem::create_directories(p.parent_path());
        std::ofstream(p, std::ios::binary)
            .write(reinterpret_cast<const char*>(bytes.data()),
                   static_cast<std::streamsize>(bytes.size()));
    }

    // Stands in for the core's archiver: copies the "archive's" contents (the src tree), and
    // keeps the budget it was given.
    floppy_archive::Extractor FakeExtractor()
    {
        return [this](const std::filesystem::path&, const std::filesystem::path& destination,
                      uintmax_t maxBytes, std::string&) {
            m_budget = maxBytes;
            std::filesystem::copy(m_dir / "src", destination,
                                  std::filesystem::copy_options::recursive);
            return true;
        };
    }

    // Stands in for the core's lister: the src tree's files, unpacking nothing.
    floppy_archive::Lister FakeLister()
    {
        return [this](const std::filesystem::path&, std::vector<std::string>& paths) {
            ++m_listed;
            for (const auto& e : std::filesystem::recursive_directory_iterator(m_dir / "src"))
                if (e.is_regular_file())
                    paths.push_back(e.path().lexically_relative(m_dir / "src").generic_string());
            return true;
        };
    }

    std::filesystem::path Archive()
    {
        const auto p = m_dir / "set.7z";
        std::ofstream(p, std::ios::binary) << "7z";
        return p;
    }

    std::filesystem::path m_dir;
    uintmax_t m_budget = 0;
    int m_listed = 0;
};

} // namespace

TEST_F(FloppyArchiveTest, PicksTheBestFormatThenTheFirstDisk)
{
    Put("readme.txt", {1, 2, 3});
    Put("Game (Disk 2 of 2).adf", {2});
    Put("Game (Disk 1 of 2).adf", {1});
    Put("Game.dms", {9});
    floppy_archive::Member member;
    std::string error;
    ASSERT_TRUE(floppy_archive::ExtractFloppy(Archive(), FakeExtractor(), member, error)) << error;
    EXPECT_EQ(member.name, "Game (Disk 1 of 2).adf");
    EXPECT_EQ(member.bytes, std::vector<uint8_t>{1});
    // December review EMU-05: the extraction is held to the floppy set's budget.
    EXPECT_EQ(m_budget, floppy_archive::kMaxFloppyArchiveUnpackedBytes);
}

TEST_F(FloppyArchiveTest, FindsAnImageInASubdirectoryAndNamesItsPath)
{
    Put("Set/Disk.adz", {7, 7});
    floppy_archive::Member member;
    std::string error;
    ASSERT_TRUE(floppy_archive::ExtractFloppy(Archive(), FakeExtractor(), member, error)) << error;
    EXPECT_EQ(member.name, "Set/Disk.adz");
}

TEST_F(FloppyArchiveTest, ADiscSetHoldsNoFloppy)
{
    Put("Game.cue", {1});
    Put("Game.iso", {2});
    floppy_archive::Member member;
    std::string error;
    EXPECT_FALSE(floppy_archive::ExtractFloppy(Archive(), FakeExtractor(), member, error));
    EXPECT_NE(error.find("no floppy image"), std::string::npos);
}

TEST_F(FloppyArchiveTest, NoExtractorIsAnErrorNotACrash)
{
    floppy_archive::Member member;
    std::string error;
    EXPECT_FALSE(floppy_archive::ExtractFloppy(Archive(), {}, member, error));
    EXPECT_FALSE(error.empty());
}

// December review EMU-05: the image is read whole into memory, so its size is checked first. A
// 200 MB "floppy" (a sparse file: nothing is written to make it) is refused with a size error,
// unread.
TEST_F(FloppyArchiveTest, AnImageTooLargeForAFloppyIsRefusedUnread)
{
    const floppy_archive::Extractor bloated = [](const std::filesystem::path&,
                                                 const std::filesystem::path& destination,
                                                 uintmax_t, std::string&) {
        const auto image = destination / "Huge.adf";
        std::ofstream(image, std::ios::binary).put(0);
        std::filesystem::resize_file(image, 200ull * 1024 * 1024);
        return true;
    };
    floppy_archive::Member member;
    std::string error;
    EXPECT_FALSE(floppy_archive::ExtractFloppy(Archive(), bloated, member, error));
    EXPECT_NE(error.find("too large"), std::string::npos) << error;
    EXPECT_TRUE(member.bytes.empty());
    EXPECT_TRUE(member.name.empty());
}

// EMU-05: an archive whose files come to more than the budget is refused by the core with nothing
// written; its reason reaches the caller's error.
TEST_F(FloppyArchiveTest, AnArchiveOverItsBudgetIsAnErrorThatSaysWhy)
{
    const floppy_archive::Extractor refusing = [](const std::filesystem::path&,
                                                  const std::filesystem::path&, uintmax_t,
                                                  std::string& error) {
        error = "its files come to 21474836480 bytes, more than the 268435456 allowed";
        return false;
    };
    floppy_archive::Member member;
    std::string error;
    EXPECT_FALSE(floppy_archive::ExtractFloppy(Archive(), refusing, member, error));
    EXPECT_NE(error.find("could not be extracted"), std::string::npos) << error;
    EXPECT_NE(error.find("more than the 268435456 allowed"), std::string::npos) << error;
    EXPECT_TRUE(member.bytes.empty());
}

// EMU-05: a .7z is told apart as a floppy set or a disc set by its listing alone. One too large to
// be a floppy set isn't listed at all; no lister, or one that fails, says no floppy.
TEST_F(FloppyArchiveTest, ASetIsClassifiedByItsListing)
{
    Put("Set/Game (Disk 1 of 2).adf", {1});
    Put("readme.txt", {2});
    EXPECT_TRUE(floppy_archive::HoldsFloppy(Archive(), FakeLister()));
    EXPECT_EQ(m_listed, 1);

    std::filesystem::remove_all(m_dir / "src");
    Put("Game.cue", {1});
    Put("Game.iso", {2});
    EXPECT_FALSE(floppy_archive::HoldsFloppy(Archive(), FakeLister()));

    EXPECT_FALSE(floppy_archive::HoldsFloppy(Archive(), {}));
    const floppy_archive::Lister failing = [](const std::filesystem::path&,
                                              std::vector<std::string>& paths) {
        paths = {"Game.adf"};
        return false;
    };
    EXPECT_FALSE(floppy_archive::HoldsFloppy(Archive(), failing));

    const auto large = Archive();
    std::filesystem::resize_file(large, floppy_archive::kMaxFloppyArchiveBytes + 1);
    m_listed = 0;
    EXPECT_FALSE(floppy_archive::HoldsFloppy(large, FakeLister()));
    EXPECT_EQ(m_listed, 0);
}

TEST(FloppyArchive, RecognisesTheSignatureAndTheMemberNames)
{
    EXPECT_TRUE(floppy_archive::IsSevenZip({'7', 'z', 0xBC, 0xAF, 0x27, 0x1C, 0, 4}));
    EXPECT_FALSE(floppy_archive::IsSevenZip({'P', 'K', 3, 4, 0, 0}));
    EXPECT_TRUE(floppy_archive::IsFloppyMemberName("A.ADF"));
    EXPECT_TRUE(floppy_archive::IsFloppyMemberName("a.fdi"));
    EXPECT_TRUE(floppy_archive::IsFloppyMemberName("a.adf.gz"));
    EXPECT_FALSE(floppy_archive::IsFloppyMemberName("a.cue"));
    EXPECT_FALSE(floppy_archive::IsFloppyMemberName("a.iso"));
}

// ---------------------------------------------------------------------------
// HD ADF in the disk manager's volume code
// ---------------------------------------------------------------------------

TEST(HdAdf, FormatsMountsAndHoldsAFileOnA3520BlockVolume)
{
    AdfHandler vol;
    const auto file = Pattern(1200 * 1024, 13); // more than a DD disk could hold
    ASSERT_TRUE(MakeVolume(vol, kHdBytes, file));

    EXPECT_TRUE(vol.HasFileSystem());
    const auto info = vol.GetDiskInfo();
    EXPECT_EQ(info.sizeBytes, kHdBytes);
    EXPECT_EQ(info.cylinders, 80u);
    EXPECT_EQ(info.heads, 2u);
    EXPECT_EQ(info.sectors, 22u);

    // The root block is mid-disk: 1760 on an HD disk, where a DD one has it at 880.
    const auto root = vol.GetRootBlockInfo();
    EXPECT_TRUE(root.hasRoot);
    EXPECT_EQ(vol.GetAllBlockTypes().size(), 3520u);
    EXPECT_EQ(vol.GetBlockUsage().size(), 3520u);
    EXPECT_FALSE(vol.IsBlockFree(1760));

    const auto tree = vol.GetFileTree();
    ASSERT_EQ(tree.children.size(), 1u);
    EXPECT_EQ(tree.children[0].name, "payload.bin");
    EXPECT_EQ(static_cast<size_t>(tree.children[0].size), file.size());
    const std::string read =
        vol.ReadFileContent(static_cast<uint32_t>(tree.children[0].startSector));
    ASSERT_EQ(read.size(), file.size());
    EXPECT_TRUE(
        std::equal(file.begin(), file.end(), reinterpret_cast<const uint8_t*>(read.data())));

    // The whole image saves at HD size and mounts again with the file intact.
    const auto saved = vol.GetFileContent();
    EXPECT_EQ(saved.size(), kHdBytes);
    AdfHandler again;
    ASSERT_TRUE(again.Mount(saved));
    EXPECT_EQ(again.GetDiskInfo().sectors, 22u);
    ASSERT_EQ(again.GetFileTree().children.size(), 1u);
    EXPECT_EQ(static_cast<size_t>(again.GetFileTree().children[0].size), file.size());
}

TEST(HdAdf, BlocksPastTheDdEndAreReadAndWritten)
{
    AdfHandler vol;
    ASSERT_TRUE(MakeVolume(vol, kHdBytes, Pattern(1000, 14)));
    std::vector<uint8_t> block(512, 0x5C);
    ASSERT_TRUE(vol.WriteBlock(3519, block));
    EXPECT_EQ(vol.ReadBlock(3519), block);
    EXPECT_TRUE(vol.IsBlockModified(3519));
    EXPECT_EQ(vol.GetBlockModificationStatus().size(), 3520u);
    // The last block is at the image's end: what was written is in the saved bytes.
    const auto& image = vol.GetFileContent();
    ASSERT_EQ(image.size(), kHdBytes);
    EXPECT_TRUE(std::equal(block.begin(), block.end(), image.end() - 512));
}

TEST(HdAdf, AnHdImageSurvivesGzipAndFdi)
{
    AdfHandler vol;
    const auto file = Pattern(900 * 1024, 15);
    ASSERT_TRUE(MakeVolume(vol, kHdBytes, file));
    const auto adf = vol.GetFileContent();

    std::vector<uint8_t> adz, back;
    std::string error;
    ASSERT_TRUE(gzip::Compress(adf, adz, error));
    ASSERT_TRUE(gzip::Decompress(adz, 4 << 20, back, error));
    EXPECT_EQ(back, adf);

    auto viaFdi = FdiConverter::ConvertToBuffer(FdiConverter::BuildFromAdf(adf));
    ASSERT_TRUE(viaFdi);
    AdfHandler mounted;
    ASSERT_TRUE(mounted.Mount(*viaFdi));
    ASSERT_EQ(mounted.GetFileTree().children.size(), 1u);
    EXPECT_EQ(static_cast<size_t>(mounted.GetFileTree().children[0].size), file.size());
}

// ---------------------------------------------------------------------------
// New Disk: HD from the DD templates
// ---------------------------------------------------------------------------

TEST(BlankDisk, EveryTemplateADFlibCanFormatMakesAnHdDisk)
{
    namespace fs = std::filesystem;
    if (!fs::is_directory("images"))
        GTEST_SKIP() << "images/ (the New Disk templates) is not beside the test";
    int made = 0;
    for (const auto& entry : fs::directory_iterator("images")) {
        if (entry.path().extension() != ".adf")
            continue;
        std::ifstream in(entry.path(), std::ios::binary);
        const std::vector<uint8_t> dd((std::istreambuf_iterator<char>(in)),
                                      std::istreambuf_iterator<char>());
        const std::string name = entry.path().filename().string();
        const auto flags = blank_disk::DosFlags(dd);
        ASSERT_TRUE(flags) << name;
        if (*flags > 5) {
            // DOS\6 and DOS\7 store long names, which ADFlib cannot format.
            EXPECT_FALSE(blank_disk::CanMakeHd(dd)) << name;
            EXPECT_FALSE(blank_disk::MakeHd(dd)) << name;
            continue;
        }
        ASSERT_TRUE(blank_disk::CanMakeHd(dd)) << name;
        const auto hd = blank_disk::MakeHd(dd);
        ASSERT_TRUE(hd) << name;
        EXPECT_EQ(hd->size(), kHdBytes) << name;
        EXPECT_EQ(blank_disk::DosFlags(*hd), flags) << name;

        AdfHandler ddVol, hdVol;
        ASSERT_TRUE(ddVol.Mount(dd)) << name;
        hdVol.SetWriteProtected(false);
        ASSERT_TRUE(hdVol.Mount(*hd)) << name;
        EXPECT_EQ(hdVol.GetDiskInfo().name, ddVol.GetDiskInfo().name) << name;
        EXPECT_GT(hdVol.GetDiskInfo().freeBytes, 1700000u) << name;
        // A file bigger than a DD disk fits.
        EXPECT_TRUE(hdVol.ImportFile(0, "big.bin", Pattern(1000000, 19))) << name;
        ++made;
    }
    EXPECT_GE(made, 6);
}
