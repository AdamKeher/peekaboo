// An ADF in the disk browser: mount, walk the tree, read every file, analyse the blocks.
// Input: the sparse block format of fuzz/AdfImage.h.

#include "../AdfImage.h"
#include "../FuzzTarget.h"
#include "VolumeWalk.h"

PEEKABOO_FUZZ_TARGET(adf_volume)
{
    auto sparse = adm::fuzz::BuildSparseAdf(data, size);
    adm::core::AdfHandler adf;
    if (!adf.Mount(std::move(sparse.image)))
        return 0;
    adm::fuzz::WalkVolume(adf, sparse.blocks);
    return 0;
}
