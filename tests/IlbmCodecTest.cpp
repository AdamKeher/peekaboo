// next-ten #7 (core 1.134.9): IFF ILBM to and from RGB, for clipboard pictures.
#include "core/IlbmCodec.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <string>
#include <vector>

using namespace adm::core;

namespace {

// An ILBM built by hand: `index` holds one colour index a pixel, top row first; planes are
// written uncompressed or ByteRun1, with an optional mask plane after each row's planes.
std::vector<uint8_t> MakeIlbm(int width, int height, int planes, const std::vector<uint32_t>& index,
                              const std::vector<uint8_t>& cmap, uint32_t camg = 0,
                              int compression = 0, bool mask = false)
{
    auto be32 = [](std::vector<uint8_t>& v, uint32_t x) {
        for (int s = 24; s >= 0; s -= 8)
            v.push_back(static_cast<uint8_t>(x >> s));
    };
    auto chunk = [&](std::vector<uint8_t>& v, const char* id, const std::vector<uint8_t>& b) {
        v.insert(v.end(), id, id + 4);
        be32(v, static_cast<uint32_t>(b.size()));
        v.insert(v.end(), b.begin(), b.end());
        if (b.size() & 1)
            v.push_back(0);
    };
    std::vector<uint8_t> bmhd = {static_cast<uint8_t>(width >> 8),
                                 static_cast<uint8_t>(width),
                                 static_cast<uint8_t>(height >> 8),
                                 static_cast<uint8_t>(height),
                                 0,
                                 0,
                                 0,
                                 0,
                                 static_cast<uint8_t>(planes),
                                 static_cast<uint8_t>(mask ? 1 : 0),
                                 static_cast<uint8_t>(compression),
                                 0,
                                 0,
                                 0,
                                 10,
                                 11,
                                 1,
                                 64,
                                 1,
                                 0};
    std::vector<uint8_t> body;
    const size_t rowBytes = ((static_cast<size_t>(width) + 15) / 16) * 2;
    for (int y = 0; y < height; ++y) {
        for (int p = 0; p < planes + (mask ? 1 : 0); ++p) {
            std::vector<uint8_t> row(rowBytes, 0);
            for (int x = 0; x < width; ++x) {
                const uint32_t v = p < planes ? index[y * width + x] >> p : 0xFFFFFFFF;
                if (v & 1)
                    row[x >> 3] |= static_cast<uint8_t>(0x80 >> (x & 7));
            }
            if (compression == 1)
                row = PackByteRun1(row.data(), row.size());
            body.insert(body.end(), row.begin(), row.end());
        }
    }
    std::vector<uint8_t> form = {'F', 'O', 'R', 'M', 0, 0, 0, 0, 'I', 'L', 'B', 'M'};
    chunk(form, "BMHD", bmhd);
    if (!cmap.empty())
        chunk(form, "CMAP", cmap);
    if (camg) {
        std::vector<uint8_t> c;
        be32(c, camg);
        chunk(form, "CAMG", c);
    }
    chunk(form, "BODY", body);
    const auto size = static_cast<uint32_t>(form.size() - 8);
    for (int i = 0; i < 4; ++i)
        form[4 + i] = static_cast<uint8_t>(size >> (24 - 8 * i));
    return form;
}

std::vector<uint8_t> Pixel(const IlbmImage& img, int x, int y)
{
    const size_t at = (static_cast<size_t>(y) * img.width + x) * 3;
    return {img.rgb[at], img.rgb[at + 1], img.rgb[at + 2]};
}

std::vector<uint8_t> Rgb(uint8_t r, uint8_t g, uint8_t b) { return {r, g, b}; }

} // namespace

TEST(IlbmCodec, ByteRun1RoundTripsAndReadsTheSpecsExample)
{
    std::vector<uint8_t> data = {1, 2, 3, 3, 3, 3, 3, 4, 5, 5, 6};
    for (int i = 0; i < 300; ++i)
        data.push_back(static_cast<uint8_t>(i % 7 == 0 ? 9 : i));
    data.insert(data.end(), 200, 0xAA);
    const auto packed = PackByteRun1(data.data(), data.size());
    std::vector<uint8_t> back(data.size());
    size_t pos = 0;
    ASSERT_TRUE(UnpackByteRun1(packed.data(), packed.size(), pos, back.data(), back.size()));
    EXPECT_EQ(back, data);
    EXPECT_EQ(pos, packed.size());
    EXPECT_LT(packed.size(), data.size());

    // Two literals, a run of three, the -128 no-op, one literal.
    const std::vector<uint8_t> spec = {0x01, 'a', 'b', 0xFE, 'x', 0x80, 0x00, 'z'};
    std::vector<uint8_t> out(6);
    pos = 0;
    ASSERT_TRUE(UnpackByteRun1(spec.data(), spec.size(), pos, out.data(), out.size()));
    EXPECT_EQ(std::string(out.begin(), out.end()), "abxxxz");
    pos = 0;
    std::vector<uint8_t> tooMuch(7);
    EXPECT_FALSE(UnpackByteRun1(spec.data(), spec.size(), pos, tooMuch.data(), tooMuch.size()));
}

TEST(IlbmCodec, EncodesInTheFewestPlanesAndDecodesBack)
{
    for (const int colours : {2, 5, 16, 200, 256, 300}) {
        const int w = 37, h = 11; // not a multiple of 16: the row padding
        std::vector<uint8_t> rgb(static_cast<size_t>(w) * h * 3);
        for (int i = 0; i < w * h; ++i) {
            const int c = (i * 7) % colours;
            rgb[i * 3 + 0] = static_cast<uint8_t>(c); // distinct for c < 65536
            rgb[i * 3 + 1] = static_cast<uint8_t>(c >> 8);
            rgb[i * 3 + 2] = static_cast<uint8_t>(255 - (c & 0xFF));
        }
        const auto form = EncodeIlbm(rgb.data(), w, h);
        ASSERT_FALSE(form.empty());
        IlbmImage img;
        std::string error;
        ASSERT_TRUE(DecodeIlbm(form.data(), form.size(), img, error)) << colours << ": " << error;
        EXPECT_EQ(img.width, w);
        EXPECT_EQ(img.height, h);
        const int planes = colours <= 2     ? 1
                           : colours <= 8   ? 3
                           : colours <= 16  ? 4
                           : colours <= 256 ? 8
                                            : 24;
        EXPECT_EQ(img.planes, planes) << colours;
        EXPECT_EQ(img.rgb, rgb) << colours << " colours";
        EXPECT_EQ(form.size() % 2, 0u);
    }
    EXPECT_TRUE(EncodeIlbm(nullptr, 4, 4).empty());
    const uint8_t px[3] = {1, 2, 3};
    EXPECT_TRUE(EncodeIlbm(px, 0, 1).empty());
}

TEST(IlbmCodec, WidensFourBitPalettesAndReadsMaskedAndCompressedBodies)
{
    // An OCS palette (every low nibble clear) is widened; a mask plane is skipped.
    const std::vector<uint8_t> ocs = {0x00, 0x00, 0x00, 0xF0, 0x00, 0x00,
                                      0x00, 0xF0, 0x00, 0x00, 0x00, 0xF0};
    const std::vector<uint32_t> idx = {0, 1, 2, 3, 3, 2, 1, 0};
    for (const int compression : {0, 1})
        for (const bool mask : {false, true}) {
            const auto form = MakeIlbm(4, 2, 2, idx, ocs, 0, compression, mask);
            IlbmImage img;
            std::string error;
            ASSERT_TRUE(DecodeIlbm(form.data(), form.size(), img, error)) << error;
            EXPECT_EQ(Pixel(img, 1, 0), Rgb(0xFF, 0, 0));
            EXPECT_EQ(Pixel(img, 2, 0), Rgb(0, 0xFF, 0));
            EXPECT_EQ(Pixel(img, 0, 1), Rgb(0, 0, 0xFF));
            EXPECT_EQ(Pixel(img, 3, 1), Rgb(0, 0, 0));
        }
    // A 24-bit palette entry is not touched.
    const std::vector<uint8_t> full = {0x00, 0x00, 0x00, 0xF1, 0x20, 0x00};
    const auto form = MakeIlbm(2, 1, 1, {0, 1}, full);
    IlbmImage img;
    std::string error;
    ASSERT_TRUE(DecodeIlbm(form.data(), form.size(), img, error)) << error;
    EXPECT_EQ(Pixel(img, 1, 0), Rgb(0xF1, 0x20, 0x00));
}

TEST(IlbmCodec, ExtraHalfBriteAndHoldAndModify)
{
    std::vector<uint8_t> pal32(32 * 3, 0);
    pal32[3] = 0xFE, pal32[4] = 0x80, pal32[5] = 0x40; // colour 1
    IlbmImage img;
    std::string error;
    // EHB from six planes and 32 colours; the flag says the same.
    for (const uint32_t camg : {0u, 0x80u}) {
        const auto form = MakeIlbm(2, 1, 6, {1, 33}, pal32, camg);
        ASSERT_TRUE(DecodeIlbm(form.data(), form.size(), img, error)) << error;
        EXPECT_TRUE(img.halfBrite);
        EXPECT_EQ(Pixel(img, 0, 0), Rgb(0xFE, 0x80, 0x40));
        EXPECT_EQ(Pixel(img, 1, 0), Rgb(0x7F, 0x40, 0x20));
    }

    // HAM6: set from the palette, then modify red, green, blue (4 bits each, widened).
    std::vector<uint8_t> pal16(16 * 3, 0);
    pal16[0] = 0x10, pal16[1] = 0x20, pal16[2] = 0x30; // the row starts from colour 0
    pal16[6] = 0x88, pal16[7] = 0x88, pal16[8] = 0x88; // colour 2
    const std::vector<uint32_t> ham6 = {(2u << 4) | 0xF, 2, (1u << 4) | 0xA, (3u << 4) | 0x1,
                                        (2u << 4) | 0x0};
    auto form = MakeIlbm(5, 1, 6, ham6, pal16, 0x800);
    ASSERT_TRUE(DecodeIlbm(form.data(), form.size(), img, error)) << error;
    EXPECT_TRUE(img.ham);
    EXPECT_EQ(Pixel(img, 0, 0), Rgb(0xFF, 0x20, 0x30)) << "red modified from colour 0";
    EXPECT_EQ(Pixel(img, 1, 0), Rgb(0x88, 0x88, 0x88));
    EXPECT_EQ(Pixel(img, 2, 0), Rgb(0x88, 0x88, 0xAA)) << "blue";
    EXPECT_EQ(Pixel(img, 3, 0), Rgb(0x88, 0x11, 0xAA)) << "green";
    EXPECT_EQ(Pixel(img, 4, 0), Rgb(0x00, 0x11, 0xAA)) << "red";

    // HAM8: 6 bits replace the top of a channel and keep its low two.
    std::vector<uint8_t> pal64(64 * 3, 0);
    pal64[3] = 0x03, pal64[4] = 0x02, pal64[5] = 0x01; // colour 1
    form = MakeIlbm(2, 1, 8, {1, (2u << 6) | 0x3F}, pal64, 0x800);
    ASSERT_TRUE(DecodeIlbm(form.data(), form.size(), img, error)) << error;
    EXPECT_EQ(Pixel(img, 1, 0), Rgb(0xFF, 0x02, 0x01));
}

TEST(IlbmCodec, RefusesWhatItCannotRead)
{
    IlbmImage img;
    std::string error;
    const std::vector<uint8_t> text = {'F', 'O', 'R', 'M', 0, 0, 0, 4, 'F', 'T', 'X', 'T'};
    EXPECT_FALSE(DecodeIlbm(text.data(), text.size(), img, error));
    EXPECT_EQ(error, "not an IFF ILBM");

    auto form = MakeIlbm(2, 1, 1, {0, 1}, {});
    EXPECT_TRUE(DecodeIlbm(form.data(), form.size(), img, error)) << "no CMAP: a grey ramp";
    EXPECT_EQ(Pixel(img, 1, 0), Rgb(255, 255, 255));

    form[12 + 8 + 8] = 9; // nine planes
    EXPECT_FALSE(DecodeIlbm(form.data(), form.size(), img, error));
    EXPECT_NE(error.find("9 planes"), std::string::npos) << error;

    form = MakeIlbm(2, 1, 1, {0, 1}, {});
    form[12 + 8 + 10] = 2; // compression 2
    EXPECT_FALSE(DecodeIlbm(form.data(), form.size(), img, error));

    // A BODY cut short decodes as far as it goes; the rest is black.
    form = MakeIlbm(16, 4, 1, std::vector<uint32_t>(64, 1), {0, 0, 0, 255, 255, 255});
    form.resize(form.size() - 4);
    ASSERT_TRUE(DecodeIlbm(form.data(), form.size(), img, error)) << error;
    EXPECT_EQ(Pixel(img, 0, 0), Rgb(255, 255, 255));
    EXPECT_EQ(Pixel(img, 0, 3), Rgb(0, 0, 0));

    const std::vector<uint8_t> noBody = {
        'F', 'O', 'R', 'M', 0, 0, 0, 32, 'I', 'L', 'B', 'M', 'B', 'M', 'H', 'D', 0, 0, 0, 20,
        0,   2,   0,   1,   0, 0, 0, 0,  1,   0,   0,   0,   0,   0,   1,   1,   0, 2, 0, 1};
    EXPECT_FALSE(DecodeIlbm(noBody.data(), noBody.size(), img, error));
    EXPECT_EQ(error, "no BODY");
}
