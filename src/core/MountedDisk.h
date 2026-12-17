#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "AdfWrapper.h"
#include "DiskSearcher.h"
#include "DocumentPackers.h"
#include "RipHost.h"

namespace adm::core {

// "Workbench:c/dir", "df0:c/dir", "/c/dir" or "c/dir" -> that file or drawer, matched without
// case; deleted files are not found. Null for none (and for the root itself).
const FileNode* FindDiskNode(const FileNode& root, const std::string& path);
// The tree under `node` into a DIR listing; deleted files (and their drawer) are left out.
void ListDiskTree(const FileNode& node, const std::string& prefix, int depth, ArDiskListing& out);
// The whole image a block at a time, up to 64 MB: what RIP DISK scans.
std::vector<uint8_t> ReadDiskImage(const AdfHandler& volume);

/**
 * @brief A disk image's filesystem mounted from its bytes, with nothing on screen: what the disk
 * tools and the console's DIR, XFD and RIP read in peekaboo-headless, where there is no document
 * window. Nothing here writes the image.
 */
class MountedDisk
{
public:
    // An .adf, .adz, .dms or .hdf image: decoded, mounted, its tree read. False, and unmounted,
    // for anything else or an image that does not mount.
    bool Mount(const std::string& path, const std::vector<uint8_t>& bytes, const std::string& ext);
    void Unmount();

    [[nodiscard]] bool IsMounted() const { return m_volume.IsMounted(); }
    AdfHandler& Volume() { return m_volume; }
    DiskSearcher& Searcher() { return m_searcher; }
    [[nodiscard]] const PackerCache& Packers() const { return m_packers; }
    [[nodiscard]] const FileNode& Tree() const { return m_tree; }
    [[nodiscard]] const std::string& Path() const { return m_path; }
    [[nodiscard]] std::string VolumeName() const;

    // DIR, XFD and RIP over this disk. `service` may answer null (the tools were not found).
    // XFD R has nothing to write to and says so.
    ArRipHost MakeRipHost(std::function<RipToolsService*()> service);

private:
    AdfHandler m_volume;
    DiskSearcher m_searcher;
    PackerCache m_packers;
    FileNode m_tree;
    std::string m_path;
};

} // namespace adm::core
