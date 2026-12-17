// A hard-disk image: the RDB decode (HardfileInspector) as the Hard Drives settings show it,
// and the disk browser's mount, partition list and walk of each partition's volume.
//
// Input: a 32-bit claimed image size (what the no-RDB geometry guess sees), then the records of
// fuzz/AdfImage.h over an image of that size - capped at 2 MB so a claim of 4 GB costs
// nothing. The seeds are an RDB with an FFS and an OFS partition, made by fuzz_make_seeds.

#include "../../src/core/HardfileInspector.h"
#include "../AdfImage.h"
#include "../FuzzTarget.h"
#include "VolumeWalk.h"

#include <algorithm>

PEEKABOO_FUZZ_TARGET(hardfile)
{
    using adm::core::HardfileInspector;
    constexpr uint64_t kMaxBlocks = 4096; // 2 MB

    adm::fuzz::FuzzInput in(data, size);
    const uint32_t claimed = in.U32();
    const auto blocks = static_cast<uint32_t>(
        std::clamp<uint64_t>((static_cast<uint64_t>(claimed) + 511) / 512, 1, kMaxBlocks));
    auto sparse = adm::fuzz::BuildSparseImage(in, blocks);

    const auto info = HardfileInspector::InspectBytes(sparse.image, claimed);
    for (const auto& part : info.partitions) {
        (void)HardfileInspector::DosTypeText(part.dosType);
        (void)HardfileInspector::DosTypeDescription(part.dosType);
    }
    for (const auto& fs : info.filesystems)
        (void)HardfileInspector::DosTypeText(fs.dosType);

    adm::core::AdfHandler adf;
    if (!adf.Mount(std::move(sparse.image)))
        return 0;
    if (!adf.IsPartitionedDevice()) {
        adm::fuzz::WalkVolume(adf, sparse.blocks);
        return 0;
    }
    const auto partitions = adf.GetPartitions();
    for (const auto& part : partitions) {
        if (part.index > 16)
            break;
        if (adf.SelectPartition(part.index))
            adm::fuzz::WalkVolume(adf, {});
    }
    adf.SelectPartition(-1);
    return 0;
}
