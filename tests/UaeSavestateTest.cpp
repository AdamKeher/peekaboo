#include "core/UaeSavestate.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <vector>

using adm::core::ExtractRamRegions;
using adm::core::SavestateRamRegion;

namespace {

// Builds savestate blobs in exactly the shape savestate.c:save_chunk() writes them, so the
// parser is tested against the real container rather than a convenient approximation.
class StateBuilder
{
public:
    StateBuilder() { AddChunk("ASF ", std::vector<uint8_t>(16, 0)); }

    void AddChunk(const char* name, const std::vector<uint8_t>& payload)
    {
        for (int i = 0; i < 4; ++i)
            m_data.push_back(static_cast<uint8_t>(name[i]));
        PushU32(static_cast<uint32_t>(payload.size()) + 12); // total = payload + name/len/flags
        PushU32(0);                                          // flags: uncompressed
        m_data.insert(m_data.end(), payload.begin(), payload.end());
        // UAE always emits 1-4 alignment bytes, never zero.
        for (size_t i = 0, n = 4 - (payload.size() & 3); i < n; ++i)
            m_data.push_back(0);
    }

    // A compressed chunk: flags bit 0 set, payload prefixed by its uncompressed length. The
    // parser must step over these without trying to inflate them.
    void AddCompressedChunk(const char* name, const std::vector<uint8_t>& blob)
    {
        for (int i = 0; i < 4; ++i)
            m_data.push_back(static_cast<uint8_t>(name[i]));
        PushU32(static_cast<uint32_t>(blob.size()) + 4 + 12);
        PushU32(1);
        PushU32(0xDEADBEEF); // uncompressed length
        m_data.insert(m_data.end(), blob.begin(), blob.end());
        for (size_t i = 0, n = 4 - (blob.size() & 3); i < n; ++i)
            m_data.push_back(0);
    }

    void AddEnd()
    {
        const uint8_t end[] = {'E', 'N', 'D', ' ', 0, 0, 0, 8};
        m_data.insert(m_data.end(), std::begin(end), std::end(end));
    }

    const std::vector<uint8_t>& Data() const { return m_data; }

private:
    void PushU32(uint32_t v)
    {
        m_data.push_back(static_cast<uint8_t>(v >> 24));
        m_data.push_back(static_cast<uint8_t>(v >> 16));
        m_data.push_back(static_cast<uint8_t>(v >> 8));
        m_data.push_back(static_cast<uint8_t>(v));
    }

    std::vector<uint8_t> m_data;
};

// A WinUAE stream with three RAM chunks between two chipset chunks, a compressed RAM chunk (not
// addressable) and END. Each RAM payload is filled with its own byte.
StateBuilder ThreeBanks()
{
    StateBuilder b;
    b.AddChunk("CPU ", std::vector<uint8_t>(40, 0x01));
    b.AddChunk("CRAM", std::vector<uint8_t>(64, 0xC0));
    b.AddChunk("FRAM", std::vector<uint8_t>(32, 0xF0));
    b.AddChunk("FRAM", std::vector<uint8_t>(16, 0xF1));
    b.AddCompressedChunk("BRAM", std::vector<uint8_t>(10, 0xB0));
    b.AddChunk("CHIP", std::vector<uint8_t>(20, 0x02));
    b.AddEnd();
    return b;
}

// The core's state (od-peekaboo/state.cpp): the "PKWS" header (magic, version, the stream's
// length at offset 8, little-endian, and the rest), the stream, then the audio not yet handed
// over.
std::vector<uint8_t> Pkws(const std::vector<uint8_t>& stream, size_t headerSize, uint64_t length)
{
    std::vector<uint8_t> out(headerSize, 0);
    const uint8_t magic[] = {'P', 'K', 'W', 'S', 6, 0, 0, 0};
    std::copy(std::begin(magic), std::end(magic), out.begin());
    for (int i = 0; i < 8; ++i)
        out[8 + i] = static_cast<uint8_t>(length >> (8 * i));
    out.insert(out.end(), stream.begin(), stream.end());
    out.insert(out.end(), 100, 0x5A);
    return out;
}

void ExpectThreeBanks(const std::vector<uint8_t>& blob, const std::vector<SavestateRamRegion>& r)
{
    ASSERT_EQ(r.size(), 3u);
    EXPECT_EQ(r[0].chunk, "CRAM");
    EXPECT_EQ(r[0].size, 64u);
    EXPECT_EQ(r[0].board, 0);
    EXPECT_EQ(r[1].chunk, "FRAM");
    EXPECT_EQ(r[1].size, 32u);
    EXPECT_EQ(r[1].board, 0);
    EXPECT_EQ(r[2].chunk, "FRAM");
    EXPECT_EQ(r[2].size, 16u);
    EXPECT_EQ(r[2].board, 1);
    // Each offset is the payload's own, in the blob the caller holds.
    const uint8_t fill[] = {0xC0, 0xF0, 0xF1};
    for (size_t i = 0; i < r.size(); ++i) {
        ASSERT_LE(r[i].blobOffset + r[i].size, blob.size());
        for (size_t n = 0; n < r[i].size; ++n)
            ASSERT_EQ(blob[r[i].blobOffset + n], fill[i]) << r[i].chunk << " byte " << n;
    }
}

} // namespace

TEST(UaeSavestateTest, ABlobThatIsNoStateHasNoRam)
{
    const std::vector<uint8_t> junk(64, 0x41);
    EXPECT_TRUE(ExtractRamRegions(junk.data(), junk.size()).empty());
    EXPECT_TRUE(ExtractRamRegions(nullptr, 0).empty());
}

TEST(UaeSavestateTest, AWinuaeStreamsRamChunksAreFound)
{
    const auto b = ThreeBanks();
    ExpectThreeBanks(b.Data(), ExtractRamRegions(b.Data().data(), b.Data().size()));
}

// Phase 5 F5: the frame history's RAM diff read nothing on the WinUAE core, whose states start
// with its own header.
TEST(UaeSavestateTest, TheCoresStateIsReadBehindItsHeader)
{
    const auto stream = ThreeBanks().Data();
    for (size_t header : {48u, 1600u, 1604u}) {
        const auto blob = Pkws(stream, header, stream.size());
        const auto r = ExtractRamRegions(blob.data(), blob.size());
        ExpectThreeBanks(blob, r);
        ASSERT_FALSE(r.empty());
        EXPECT_GT(r[0].blobOffset, header) << header;
    }
}

TEST(UaeSavestateTest, AHeaderWhoseStreamDoesntFitHasNoRam)
{
    const auto stream = ThreeBanks().Data();
    const auto blob = Pkws(stream, 1600, stream.size() + 4096);
    EXPECT_TRUE(ExtractRamRegions(blob.data(), blob.size()).empty());
    const auto none = Pkws(stream, 1600, 0);
    EXPECT_TRUE(ExtractRamRegions(none.data(), none.size()).empty());
}
