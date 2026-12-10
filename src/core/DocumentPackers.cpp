#include "DocumentPackers.h"

#include "AdfWrapper.h"

namespace adm::core {

namespace {
constexpr uint32_t kMaxDecrunchInput = 4u * 1024 * 1024; // one file
constexpr size_t kMaxDecrunchFiles = 256;                // one document
// Every file waiting for xfd-native is a copy of its bytes: a big hardfile's files are not
// all held at once. Those left out are named the next time the document is read.
constexpr size_t kMaxIdentifyFile = 16u * 1024 * 1024;
constexpr size_t kMaxPendingBytes = 256u * 1024 * 1024;
} // namespace

const FilePackerInfo* PackerCache::Find(uint32_t header, uint64_t hash) const
{
    auto it = files.find(header);
    if (it == files.end() || (hash != 0 && it->second.hash != hash))
        return nullptr;
    return &it->second;
}

std::shared_ptr<const std::vector<uint8_t>> PackerCache::Decrunched(uint32_t header,
                                                                    uint64_t hash) const
{
    const auto* info = Find(header, hash);
    return info && info->Crunched() ? info->decrunched : nullptr;
}

uint64_t ContentHash(std::span<const uint8_t> bytes)
{
    uint64_t h = 1469598103934665603ull;
    for (uint8_t b : bytes) {
        h ^= b;
        h *= 1099511628211ull;
    }
    h ^= bytes.size();
    h *= 1099511628211ull;
    return h == 0 ? 1 : h; // 0 means "any" to Find
}

void ApplyPackerInfo(const FilePackerInfo& info, FileNode& node)
{
    node.packer = info.identify.PackerChain();
    // the linker of an uncrunched file, or of what decrunching it gave
    node.linker = info.identify.linker.empty() ? info.decrunch.linker : info.identify.linker;
    if (info.decrunched && !info.decrunchedType.empty()) {
        node.dataType = info.decrunchedType;
        node.dataTypeGroup = info.decrunchedGroup;
    }
}

void VisitPackerNode(PackerCache& cache, uint32_t generation, FileNode& node,
                     std::span<const uint8_t> content)
{
    if (cache.generation != generation) {
        cache.files.clear();
        cache.generation = generation;
    }
    node.packer.clear();
    node.linker.clear();
    if (node.isDir || content.empty() || node.startSector < 0 || content.size() > kMaxIdentifyFile)
        return;
    const auto header = static_cast<uint32_t>(node.startSector);
    const uint64_t hash = ContentHash(content);
    if (const auto* info = cache.Find(header, hash)) {
        ApplyPackerInfo(*info, node);
        return;
    }
    size_t pendingBytes = 0;
    for (const auto& p : cache.pending) {
        if (p.header == header && p.hash == hash)
            return;
        pendingBytes += p.bytes->size();
    }
    if (pendingBytes + content.size() > kMaxPendingBytes)
        return;
    cache.pending.push_back(
        {header, hash,
         std::make_shared<const std::vector<uint8_t>>(content.begin(), content.end())});
}

std::vector<uint32_t> FilesToDecrunch(const PackerCache& cache)
{
    std::vector<uint32_t> out;
    for (const auto& [header, info] : cache.files) {
        if (out.size() >= kMaxDecrunchFiles)
            break;
        if (info.Crunched() && !info.decrunchTried && info.size <= kMaxDecrunchInput &&
            info.identify.protection.empty())
            out.push_back(header);
    }
    return out;
}

} // namespace adm::core
