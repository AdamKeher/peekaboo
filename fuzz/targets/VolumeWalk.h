#pragma once

// What the disk browser does with a mounted volume, in one place for the floppy and hardfile
// targets: the tree, every file's blocks and content, the deleted files, the bitmap views and
// the block analysis of the blocks the input wrote.

#include "../../src/core/AdfWrapper.h"

#include <cstdint>
#include <vector>

namespace adm::fuzz {

inline void WalkNode(const adm::core::AdfHandler& adf, const adm::core::FileNode& node, int depth)
{
    if (depth > 64)
        return;
    for (const auto& child : node.children) {
        if (child.isDir) {
            WalkNode(adf, child, depth + 1);
            continue;
        }
        const auto header = static_cast<uint32_t>(child.startSector);
        (void)adf.GetFileBlocks(header);
        (void)adf.ReadFileContent(header);
        (void)adf.FindFile(static_cast<uint32_t>(child.parentSector), child.name);
    }
}

inline void WalkVolume(adm::core::AdfHandler& adf, const std::vector<uint32_t>& blocks)
{
    (void)adf.GetDiskInfo();
    (void)adf.GetRootBlockInfo();
    (void)adf.GetTotalBlocks();
    (void)adf.GetFreeBlocks();
    if (adf.HasFileSystem()) {
        WalkNode(adf, adf.GetFileTree(), 0);
        for (const auto& deleted : adf.GetDeletedFiles())
            (void)adf.GetFileBlocks(static_cast<uint32_t>(deleted.startSector));
    }
    (void)adf.GetBlockUsage();
    (void)adf.GetZeroFilledBlocks();
    (void)adf.GetAllBlockTypes();
    for (const uint32_t block : blocks) {
        const auto bytes = adf.ReadBlock(block);
        (void)adf.AnalyzeBlock(block, bytes);
        (void)adf.IsBlockFree(block);
    }
}

} // namespace adm::fuzz
