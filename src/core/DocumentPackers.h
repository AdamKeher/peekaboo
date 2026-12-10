#pragma once

#include "RipTools.h"

#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

namespace adm::core {

struct FileNode;

// What xfd-native said about one file of a document, kept so a tree rebuilt after an edit does
// not run the tool again for files that did not change.
struct FilePackerInfo
{
    uint64_t hash = 0; // ContentHash of the bytes it was identified from
    uint32_t size = 0;
    PackerResult identify;
    // The background decrunch (crunched files only): tried once; on success the bytes and the
    // data type of what came out
    bool decrunchTried = false;
    std::shared_ptr<const std::vector<uint8_t>> source; // a crunched file's bytes, until then
    PackerResult decrunch;
    std::shared_ptr<const std::vector<uint8_t>> decrunched;
    std::string decrunchedType;
    std::string decrunchedGroup;

    [[nodiscard]] bool Crunched() const { return identify.Crunched(); }
};

// A file waiting to be identified, from the last tree build.
struct PendingPackerFile
{
    uint32_t header = 0;
    uint64_t hash = 0;
    std::shared_ptr<const std::vector<uint8_t>> bytes;
};

// One document's packers, by file header block (or host-directory entry number).
struct PackerCache
{
    uint32_t generation = 0; // RipToolsService::Status::generation the entries came from
    std::unordered_map<uint32_t, FilePackerInfo> files;
    std::vector<PendingPackerFile> pending;
    bool identifying = false; // an identify job for this document is in flight
    bool decrunching = false; // likewise a decrunch job

    // The entry for a file, if it was identified from these bytes (any bytes: hash 0).
    [[nodiscard]] const FilePackerInfo* Find(uint32_t header, uint64_t hash = 0) const;
    // The decrunched bytes of a file, if it is crunched and the background decrunch worked
    // for these bytes.
    [[nodiscard]] std::shared_ptr<const std::vector<uint8_t>> Decrunched(uint32_t header,
                                                                         uint64_t hash) const;
};

// FNV-1a over the bytes and their length.
uint64_t ContentHash(std::span<const uint8_t> bytes);

// For a tree being built: applies what the cache knows about this file to the node, or adds the
// file to cache.pending. Empty files are never crunched and are skipped. A cache from an older
// generation (the tools changed) is emptied first.
void VisitPackerNode(PackerCache& cache, uint32_t generation, FileNode& node,
                     std::span<const uint8_t> content);

// Sets node.packer / node.linker (and the decrunched data type) from an entry.
void ApplyPackerInfo(const FilePackerInfo& info, FileNode& node);

// Which crunched files are worth decrunching in the background: not tried yet, small enough.
// Bounded so a hard disk full of crunched files does not hold hundreds of megabytes.
std::vector<uint32_t> FilesToDecrunch(const PackerCache& cache);

} // namespace adm::core
