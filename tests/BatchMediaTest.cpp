#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "../src/core/ApngWriter.h"
#include "../src/core/PaulaStems.h"

using adm::core::ApngWriter;
using adm::core::ParseClockTime;
using adm::core::PaulaStemRecorder;
using adm::core::PaulaVoiceRenderer;
using adm::core::WavWriter;

namespace {

std::vector<uint8_t> ReadAll(const std::filesystem::path& p)
{
    std::ifstream in(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

uint32_t Be32(const uint8_t* p)
{
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | p[3];
}

uint32_t Le32(const uint8_t* p)
{
    return p[0] | (static_cast<uint32_t>(p[1]) << 8) | (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

uint32_t Crc(const uint8_t* d, size_t n)
{
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; ++i) {
        c ^= d[i];
        for (int k = 0; k < 8; ++k)
            c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
    }
    return c ^ 0xFFFFFFFFu;
}

std::filesystem::path TempDir(const char* name)
{
    auto dir = std::filesystem::temp_directory_path() / name;
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    return dir;
}

} // namespace

TEST(BatchMedia, ClockTimes)
{
    int64_t s = 0;
    ASSERT_TRUE(ParseClockTime("2001-02-03T04:05:06", s));
    EXPECT_EQ(s, 981173106);
    ASSERT_TRUE(ParseClockTime("2026-12-14", s));
    EXPECT_EQ(s, 1797206400);
    ASSERT_TRUE(ParseClockTime("2024-02-29 23:59", s)); // a leap day, a space, no seconds
    EXPECT_EQ(s, 1709251140);
    ASSERT_TRUE(ParseClockTime("490924800", s));
    EXPECT_EQ(s, 490924800);
    for (const char* bad : {"", "2026-13-01", "2026-12-14T25:00", "1969-12-31", "abc",
                            "2026-12-14T10", "2026-12-14T10:00:00Z", "12345678901234"})
        EXPECT_FALSE(ParseClockTime(bad, s)) << bad;
}

TEST(BatchMedia, AVoiceHoldsEachSampleAtItsVolume)
{
    PaulaVoiceRenderer v;
    std::vector<int16_t> out;
    v.Add(10, 64, 2.5, out); // silence until it, then 10 x 64 x 4
    EXPECT_EQ(out, (std::vector<int16_t>{0, 0, 0}));
    v.RunTo(6.0, out);
    EXPECT_EQ(out, (std::vector<int16_t>{0, 0, 0, 2560, 2560, 2560}));
    v.Add(-128, 64, 6.5, out); // sample 6 is still the old value
    v.RunTo(8.0, out);
    ASSERT_EQ(out.size(), 8u);
    EXPECT_EQ(out[6], 2560);
    EXPECT_EQ(out[7], -32768);
    v.Add(127, 32, 8.0, out); // half volume, from sample 8 itself
    v.RunTo(9.0, out);
    EXPECT_EQ(out.back(), 127 * 32 * 4);
    v.Add(1, 64, 3.0, out); // a position already written does not go back
    EXPECT_EQ(out.size(), 9u);
}

TEST(BatchMedia, StemsCrossTheCycleCounterWrap)
{
    const auto dir = TempDir("peekaboo_stems_wrap_test");
    PaulaStemRecorder rec;
    std::string error;
    ASSERT_TRUE(rec.Open(dir / "w", 44100, 100.0, error)) << error;
    std::array<std::vector<PaulaStemRecorder::Event>, 4> voices;
    // A 1000-clock frame across the wrap; the sample half way through it.
    voices[0].push_back({1, 64, 0xFFFFFE0Cu + 500});
    rec.AddFrame(voices, 0xFFFFFE0Cu, 0x000001F4u);
    EXPECT_EQ(rec.Frames(), 100u);
    ASSERT_TRUE(rec.Close());
    const auto b = ReadAll(dir / "w_ch0.wav");
    ASSERT_EQ(b.size(), 44u + 200);
    const auto sample = [&](size_t i) {
        return static_cast<int16_t>(b[44 + 2 * i] | (b[45 + 2 * i] << 8));
    };
    EXPECT_EQ(sample(49), 0);   // before it
    EXPECT_EQ(sample(50), 256); // 1 x 64 x 4, from sample 50
    std::filesystem::remove_all(dir);
}

TEST(BatchMedia, AWavHeaderCountsItsSamples)
{
    const auto dir = TempDir("peekaboo_wav_test");
    WavWriter w;
    std::string error;
    ASSERT_TRUE(w.Open(dir / "t.wav", 22050, 2, error)) << error;
    const int16_t s[6] = {1, -1, 2, -2, 3, -3};
    w.Write(s, 6);
    EXPECT_EQ(w.Frames(), 3u);
    ASSERT_TRUE(w.Close());
    const auto b = ReadAll(dir / "t.wav");
    ASSERT_EQ(b.size(), 44u + 12);
    EXPECT_EQ(std::memcmp(b.data(), "RIFF", 4), 0);
    EXPECT_EQ(Le32(&b[4]), 36u + 12);
    EXPECT_EQ(Le32(&b[24]), 22050u);
    EXPECT_EQ(Le32(&b[40]), 12u);
    EXPECT_EQ(static_cast<int16_t>(b[46] | (b[47] << 8)), -1);
    std::filesystem::remove_all(dir);
}

TEST(BatchMedia, StemsAreFourAlignedVoicesOnTheMixClock)
{
    const auto dir = TempDir("peekaboo_stems_test");
    PaulaStemRecorder rec;
    std::string error;
    ASSERT_TRUE(rec.Open(dir / "song", 44100, 882.0, error)) << error;
    ASSERT_EQ(rec.Paths().size(), 4u);
    std::array<std::vector<PaulaStemRecorder::Event>, 4> voices;
    // Two PAL frames of 313 lines (71051 clocks, 49.92 a second): 882 samples each all the same.
    voices[1].push_back({50, 64, 100000 + 71051 / 2});
    rec.AddFrame(voices, 100000, 100000 + 71051);
    voices[1].clear();
    voices[1].push_back({-50, 64, 100000 + 71051 + 71051 / 4});
    rec.AddFrame(voices, 100000 + 71051, 100000 + 2 * 71051);
    ASSERT_TRUE(rec.Close());
    for (int ch = 0; ch < 4; ++ch) {
        const auto p = dir / ("song_ch" + std::to_string(ch) + ".wav");
        ASSERT_TRUE(std::filesystem::exists(p));
        EXPECT_EQ((std::filesystem::file_size(p) - 44) / 2, 2u * 882) << "voice " << ch;
    }
    const auto b = ReadAll(dir / "song_ch1.wav");
    const auto sample = [&](size_t i) {
        return static_cast<int16_t>(b[44 + 2 * i] | (b[45 + 2 * i] << 8));
    };
    EXPECT_EQ(sample(440), 0);
    EXPECT_EQ(sample(441), 50 * 64 * 4); // half way through the first frame
    EXPECT_EQ(sample(882 + 220), 50 * 64 * 4);
    EXPECT_EQ(sample(882 + 221), -50 * 64 * 4); // a quarter into the second
    std::filesystem::remove_all(dir);
}

// Phase 4, E2: the stems keep to the core's mix, on the colour clock: rate / the frame rate.
// (PuAE's rate / 50 a PAL frame went at the phase 5 cutover.)
TEST(BatchMedia, TheStemsFrameIsTheCoresMixFrame)
{
    using adm::core::StemsSamplesPerFrame;
    EXPECT_NEAR(StemsSamplesPerFrame(44100, 49.920410), 883.4, 0.01);
    EXPECT_NEAR(StemsSamplesPerFrame(44100, 59.826), 737.14, 0.01);
    EXPECT_EQ(StemsSamplesPerFrame(44100, 0.0), 882.0); // no rate yet: a PAL frame
    EXPECT_EQ(adm::core::StemsColourClockHz(49.92), 3546895.0);
    EXPECT_EQ(adm::core::StemsColourClockHz(59.94), 3579545.0);
}

// On the colour clock each frame is its own clocks' worth: a 313-line PAL frame 883.4 samples,
// a 312-line one (an interlaced field) 880.6, and the stems end where the mix does.
TEST(BatchMedia, OnTheColourClockAFrameIsItsOwnLength)
{
    const auto dir = TempDir("peekaboo_stems_cck_test");
    PaulaStemRecorder rec;
    std::string error;
    ASSERT_TRUE(rec.Open(dir / "c", 44100, 44100 / 49.920410, error, 3546895.0)) << error;
    std::array<std::vector<PaulaStemRecorder::Event>, 4> voices;
    // The native core's first stop after power-on: a few lines into a frame starting at 0, no
    // clocks between the frame starts, no sound yet.
    rec.AddFrame(voices, 0, 0);
    EXPECT_EQ(rec.Frames(), 0u);
    uint32_t at = 5000;
    for (int i = 0; i < 100; ++i) {
        const uint32_t length = 227u * (i % 2 ? 312u : 313u);
        rec.AddFrame(voices, at, at + length);
        at += length;
    }
    // 50 x (71051 + 70824) clocks at 44100 / 3546895 a clock: 88,205.4 samples.
    EXPECT_NEAR(double(rec.Frames()), 50.0 * (71051 + 70824) * 44100 / 3546895.0, 1.0);
    // A frame start the core didn't give (0 after a reset) is a frame of the usual length.
    const uint64_t before = rec.Frames();
    rec.AddFrame(voices, 0, at);
    EXPECT_NEAR(double(rec.Frames() - before), 44100 / 49.920410, 1.0);
    ASSERT_TRUE(rec.Close());
    std::filesystem::remove_all(dir);
}

TEST(BatchMedia, AnApngIsWellFormed)
{
    const auto dir = TempDir("peekaboo_apng_test");
    ApngWriter a;
    ASSERT_TRUE(a.Begin(dir / "clip.png", 4, 2, 2, 50));
    std::vector<uint8_t> frame(4 * 2 * 4, 255);
    for (int i = 0; i < 3; ++i) {
        frame[0] = static_cast<uint8_t>(i * 80); // a different first pixel each frame
        ASSERT_TRUE(a.WriteFrame(frame.data(), 4, 2));
    }
    std::vector<uint8_t> big(5 * 5 * 4, 128); // another size: cropped to 4x2
    ASSERT_TRUE(a.WriteFrame(big.data(), 5, 5));
    EXPECT_EQ(a.Frames(), 4u);
    std::string error;
    ASSERT_TRUE(a.End(error)) << error;

    const auto b = ReadAll(dir / "clip.png");
    ASSERT_GT(b.size(), 8u);
    const uint8_t sig[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
    ASSERT_EQ(std::memcmp(b.data(), sig, 8), 0);
    std::vector<std::string> types;
    std::vector<uint32_t> seqs;
    for (size_t p = 8; p + 12 <= b.size();) {
        const uint32_t n = Be32(&b[p]);
        ASSERT_LE(p + 12 + n, b.size());
        const std::string type(reinterpret_cast<const char*>(&b[p + 4]), 4);
        EXPECT_EQ(Be32(&b[p + 8 + n]), Crc(&b[p + 4], 4 + n)) << type;
        if (type == "IHDR") {
            EXPECT_EQ(Be32(&b[p + 8]), 4u);
            EXPECT_EQ(Be32(&b[p + 12]), 2u);
        } else if (type == "acTL") {
            EXPECT_EQ(Be32(&b[p + 8]), 4u); // frames
        } else if (type == "fcTL" || type == "fdAT") {
            seqs.push_back(Be32(&b[p + 8]));
        }
        if (type == "fcTL") {
            EXPECT_EQ(b[p + 8 + 20], 0);
            EXPECT_EQ(b[p + 8 + 21], 2); // delay 2/50 s
            EXPECT_EQ(b[p + 8 + 23], 50);
        }
        types.push_back(type);
        p += 12 + n;
    }
    EXPECT_EQ(types, (std::vector<std::string>{"IHDR", "acTL", "fcTL", "IDAT", "fcTL", "fdAT",
                                               "fcTL", "fdAT", "fcTL", "fdAT", "IEND"}));
    EXPECT_EQ(seqs, (std::vector<uint32_t>{0, 1, 2, 3, 4, 5, 6}));
    std::filesystem::remove_all(dir);
}
