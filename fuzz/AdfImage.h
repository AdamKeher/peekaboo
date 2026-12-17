#pragma once

// A whole floppy image from a small fuzz input, so the fuzzer mutates the blocks that matter
// instead of 880 KB of zeros:
//
//   byte 0       flags: bit 0 = HD (3520 blocks), otherwise DD (1760)
//   then records [u16 block number, big-endian, taken modulo the block count][512 bytes]
//
// Blocks no record names are zero. The last record may be short; it is zero-padded. The
// seeds are real volumes written this way (fuzz/tools/fuzz_make_seeds.cpp). The hardfile target
// uses the same records over an image of its own size (BuildSparseImage).

#include "FuzzInput.h"

#include <cstring>
#include <vector>

namespace adm::fuzz {

constexpr size_t kAdfBlockBytes = 512;
constexpr uint32_t kDdBlocks = 1760;
constexpr uint32_t kHdBlocks = 3520;

struct SparseAdf
{
    std::vector<uint8_t> image;
    std::vector<uint32_t> blocks; // the blocks the input wrote, in order
};

// The records from `in`'s position on, over an image of `blockCount` blocks.
inline SparseAdf BuildSparseImage(FuzzInput& in, uint32_t blockCount)
{
    SparseAdf out;
    out.image.assign(static_cast<size_t>(blockCount) * kAdfBlockBytes, 0);
    while (in.Remaining() > 0) {
        const uint32_t block = in.U16() % blockCount;
        const auto bytes = in.Bytes(kAdfBlockBytes);
        std::memcpy(out.image.data() + static_cast<size_t>(block) * kAdfBlockBytes, bytes.data(),
                    bytes.size());
        out.blocks.push_back(block);
    }
    return out;
}

inline SparseAdf BuildSparseAdf(const uint8_t* data, size_t size)
{
    FuzzInput in(data, size);
    const bool hd = (in.U8() & 1) != 0;
    return BuildSparseImage(in, hd ? kHdBlocks : kDdBlocks);
}

} // namespace adm::fuzz
