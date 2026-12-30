#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace adm::core {

// One RAM image located inside a savestate blob.
struct SavestateRamRegion
{
    std::string chunk;     // ASF chunk name: "CRAM", "BRAM", "FRAM", "ZRAM", ...
    size_t blobOffset = 0; // byte offset of the image within the savestate blob
    size_t size = 0;
    int board = 0; // index among same-named chunks (FRAM/ZRAM can repeat per RAM board)
};

/**
 * @brief Locates the RAM images inside a savestate blob.
 *
 * Needed to turn a byte-level difference between two recorded frames back into an Amiga
 * address. The blob is the core's state (od-peekaboo/state.cpp): a "PKWS" header, then WinUAE's
 * own stream ("ASF " first), which the core writes uncompressed (peekaboo_savestate_save passes
 * comp = 0), so a RAM chunk's payload is the raw bank contents and blobOffset + n is simply the
 * byte at bank address n. A bare WinUAE or PuAE stream is read the same way. A desktop UAE state
 * (comp = 1) zlibs each RAM chunk, and those chunks are skipped.
 *
 * The caller supplies the base address for each chunk - the blob does not record where a
 * bank lives, and the running machine already knows.
 *
 * Returns an empty vector if the blob holds no WinUAE stream.
 */
std::vector<SavestateRamRegion> ExtractRamRegions(const uint8_t* data, size_t size);

} // namespace adm::core
