#pragma once

#include "RipTools.h"

#include <cstdint>
#include <functional>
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

// What a host folder's tree build read from one of its files, kept by the file's entry path for
// as long as its size and modification time stay the same.
struct HostFileFacts
{
    uint64_t size = 0;
    int64_t modified = 0; // the scan's last-write time, as a count
    bool typed = false;   // dataType and dataTypeGroup were read from the file's first bytes
    std::string dataType;
    std::string dataTypeGroup;
    uint64_t hash = 0; // ContentHash of the whole file; 0 = not read whole
};

// One document's packers, by file header block (or host-directory entry number).
struct PackerCache
{
    uint32_t generation = 0; // RipToolsService::Status::generation the entries came from
    std::unordered_map<uint32_t, FilePackerInfo> files;
    std::vector<PendingPackerFile> pending;
    bool identifying = false; // an identify job for this document is in flight
    bool decrunching = false; // likewise a decrunch job
    // A host folder's files by entry path (HostPackerPass); a disk image leaves it empty
    std::unordered_map<std::string, HostFileFacts> hostFiles;
    // A host folder's tree is to be built again once no identify job is in flight: the last build
    // left files for later (pending was full, or a job held them)
    bool hostRebuildDue = false;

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

// One build of a host folder's tree (VisitPackerNode is the disk images'). A host folder's tree is
// rebuilt whenever the folder changes and its entries are numbered afresh each time, so one entry
// added shifts the numbers of all after it. A file is found again by its path, size and
// modification time without being read, and its packer by its content under whatever number it
// had: a file is read only when it is new or changed, or its packer is still to be named.
// Starting a pass empties cache.pending; what the cache knew of files no longer listed is gone
// once the pass ends.
class HostPackerPass
{
public:
    HostPackerPass(PackerCache& cache, uint32_t generation);

    // What is known of this file: kept when its size and time are those of the last build, empty
    // (to be read) when it is new or they changed. The reference is into cache.hostFiles.
    HostFileFacts& Facts(const std::string& path, uint64_t size, int64_t modified);

    // Names the file's packer on the node from what the cache knows, or queues it in
    // cache.pending. `read` is called only for bytes the cache has not seen. Files are left for a
    // later build (cache.hostRebuildDue) when pending is full, or when they were read before and
    // an identify job, maybe holding them, is in flight.
    void VisitPacker(FileNode& node, HostFileFacts& facts,
                     const std::function<bool(std::vector<uint8_t>&)>& read);

private:
    const FilePackerInfo* FindKnown(uint32_t header, uint64_t hash) const;
    void Apply(uint32_t header, const FilePackerInfo& info, FileNode& node);

    PackerCache& m_cache;
    bool m_jobInFlight = false;
    size_t m_pendingBytes = 0;
    std::unordered_map<std::string, HostFileFacts> m_lastFacts;
    std::unordered_map<uint32_t, FilePackerInfo> m_lastFiles;
    std::unordered_map<uint64_t, uint32_t> m_lastHeaderByHash;
};

// Sets node.packer / node.linker (and the decrunched data type) from an entry.
void ApplyPackerInfo(const FilePackerInfo& info, FileNode& node);

// Which crunched files are worth decrunching in the background: not tried yet, small enough.
// Bounded so a hard disk full of crunched files does not hold hundreds of megabytes.
std::vector<uint32_t> FilesToDecrunch(const PackerCache& cache);

} // namespace adm::core
