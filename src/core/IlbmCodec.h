#pragma once

// IFF ILBM pictures to and from plain RGB, for clipboard sharing (next-ten #7, core 1.134.9):
// the Amiga's clipboard holds a picture as a FORM ILBM, the host's as a bitmap.

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace adm::core {

struct IlbmImage
{
    int width = 0;
    int height = 0;
    std::vector<uint8_t> rgb; // width * height * 3, top row first
    int planes = 0;           // the ILBM's depth (decode) or the one written (encode)
    bool ham = false;         // decode: HAM6 / HAM8
    bool halfBrite = false;   // decode: extra half-brite
};

// Decodes a FORM ILBM: 1-8 planes with a CMAP (extra half-brite with the CAMG flag, or six
// planes and no more than 32 colours), HAM6 and HAM8, 24-bit and 32-bit (alpha dropped),
// uncompressed or ByteRun1, with or without a mask plane. A CMAP of 4-bit colours (every low
// nibble clear) is widened to 8 bits; without a CMAP the indices are a grey ramp. False with
// the reason on anything else, or on a truncated or inconsistent file.
bool DecodeIlbm(const uint8_t* data, size_t size, IlbmImage& out, std::string& error);

// Encodes RGB as a FORM ILBM, ByteRun1 compressed: up to 256 colours as the fewest planes that
// hold them, with a CMAP; more as 24 planes. Square pixels (aspect 1:1); no CAMG, so it opens
// as a low-resolution screen where a program asks. Empty on a bad size.
std::vector<uint8_t> EncodeIlbm(const uint8_t* rgb, int width, int height);

// ByteRun1, as ILBM uses it: exposed for tests.
std::vector<uint8_t> PackByteRun1(const uint8_t* data, size_t size);
// Unpacks exactly outSize bytes from data at pos, advancing pos; false if the data runs out.
bool UnpackByteRun1(const uint8_t* data, size_t size, size_t& pos, uint8_t* out, size_t outSize);

} // namespace adm::core
