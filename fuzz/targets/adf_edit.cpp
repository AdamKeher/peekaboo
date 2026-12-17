// Editing an ADF that may be damaged: what the disk browser lets a user do to any volume it
// mounted - make a directory, import a file, rename, move, protect, delete, restore, scrub -
// all in memory, then the tree again. Input: the sparse block format of fuzz/AdfImage.h.

#include "../AdfImage.h"
#include "../FuzzTarget.h"
#include "VolumeWalk.h"

#include <string>

namespace {

const adm::core::FileNode* FirstFile(const adm::core::FileNode& node, int depth = 0)
{
    if (depth > 64)
        return nullptr;
    for (const auto& child : node.children) {
        if (!child.isDir)
            return &child;
        if (const auto* f = FirstFile(child, depth + 1))
            return f;
    }
    return nullptr;
}

} // namespace

PEEKABOO_FUZZ_TARGET(adf_edit)
{
    auto sparse = adm::fuzz::BuildSparseAdf(data, size);
    adm::core::AdfHandler adf;
    if (!adf.Mount(std::move(sparse.image)) || !adf.HasFileSystem())
        return 0;
    adf.SetWriteProtected(false); // images mount locked; the user unlocks before editing

    const auto info = adf.GetRootBlockInfo();
    const uint32_t root = info.rootPtr;

    adf.CreateDirectory(root, "fuzzdir");
    const uint32_t dir = adf.FindFile(root, "fuzzdir");
    std::vector<uint8_t> payload(3000);
    for (size_t i = 0; i < payload.size(); ++i)
        payload[i] = static_cast<uint8_t>(i * 7);
    adf.ImportFile(root, "fuzz.bin", payload);

    const auto tree = adf.GetFileTree();
    if (const auto* file = FirstFile(tree)) {
        const auto parent = static_cast<uint32_t>(file->parentSector);
        const auto header = static_cast<uint32_t>(file->startSector);
        const std::string name = file->name;
        adf.SetPermissions(header, 0x0F);
        if (adf.RenameFile(parent, header, name, "renamed")) {
            if (dir != 0)
                adf.MoveFile(parent, "renamed", dir);
        }
    }
    adf.DeleteFile(root, "fuzz.bin");
    for (const auto& deleted : adf.GetDeletedFiles()) {
        const auto header = static_cast<uint32_t>(deleted.startSector);
        if (!adf.RestoreDeletedFile(header))
            adf.ScrubFile(header);
    }
    adm::fuzz::WalkVolume(adf, sparse.blocks);
    return 0;
}
