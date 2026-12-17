// A libretro / UAE save state blob (from a .peek session, frame history or a slot): the custom
// registers rebuilt after a restore, and the RAM regions the memory views and diffs read.

#include "../../src/core/UaeSavestate.h"
#include "../FuzzTarget.h"

#include <cstdlib>

PEEKABOO_FUZZ_TARGET(uae_savestate)
{
    using namespace adm::core;
    (void)ExtractCustomRegisters(data, size);
    for (const auto& region : ExtractRamRegions(data, size)) {
        // Every region must lie inside the blob: callers read it without checking again.
        if (region.blobOffset > size || region.size > size - region.blobOffset)
            std::abort();
    }
    return 0;
}
