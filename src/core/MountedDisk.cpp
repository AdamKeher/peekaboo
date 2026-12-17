// A disk image's filesystem with nothing on screen, and the disk-path helpers the application's
// DIR / XFD / RIP share with it.
#include "MountedDisk.h"

#include <cctype>

#include "DmsConverter.h"
#include "GzipUtils.h"

namespace adm::core {

namespace {

constexpr size_t kMaxImageScan = 64u * 1024 * 1024;
// The largest decoded floppy or hardfile this mounts from memory.
constexpr size_t kMaxDecodedImage = 512u * 1024 * 1024;

std::string Lower(std::string s)
{
    for (auto& c : s)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

// "Workbench:c/dir", "df0:c/dir", "/c/dir" or "c/dir" -> {"c", "dir"}
std::vector<std::string> SplitDiskPath(std::string path)
{
    if (const auto colon = path.find(':'); colon != std::string::npos)
        path = path.substr(colon + 1);
    std::vector<std::string> parts;
    size_t pos = 0;
    while (pos <= path.size()) {
        const auto next = path.find('/', pos);
        auto part = path.substr(pos, next == std::string::npos ? std::string::npos : next - pos);
        if (!part.empty())
            parts.push_back(Lower(part));
        if (next == std::string::npos)
            break;
        pos = next + 1;
    }
    return parts;
}

} // namespace

const FileNode* FindDiskNode(const FileNode& root, const std::string& path)
{
    const FileNode* node = &root;
    for (const auto& part : SplitDiskPath(path)) {
        const FileNode* next = nullptr;
        for (const auto& child : node->children) {
            if (!child.isDeleted && Lower(child.name) == part) {
                next = &child;
                break;
            }
        }
        if (!next)
            return nullptr;
        node = next;
    }
    return node == &root ? nullptr : node;
}

void ListDiskTree(const FileNode& node, const std::string& prefix, int depth, ArDiskListing& out)
{
    for (const auto& child : node.children) {
        if (child.isDeleted)
            continue; // and the [Deleted Files] folder with them
        ArDiskEntry e;
        e.path = prefix.empty() ? child.name : prefix + "/" + child.name;
        e.depth = depth;
        e.isDir = child.isDir;
        e.size = child.size;
        e.dataType = child.dataType;
        e.packer = child.packer;
        e.linker = child.linker;
        out.entries.push_back(e);
        if (child.isDir)
            ListDiskTree(child, e.path, depth + 1, out);
    }
}

std::vector<uint8_t> ReadDiskImage(const AdfHandler& volume)
{
    std::vector<uint8_t> image;
    if (!volume.IsMounted())
        return image;
    const uint32_t blocks = volume.GetTotalBlocks();
    for (uint32_t b = 0; b < blocks && image.size() < kMaxImageScan; ++b) {
        const auto block = volume.ReadBlock(b);
        image.insert(image.end(), block.begin(), block.end());
    }
    return image;
}

bool MountedDisk::Mount(const std::string& path, const std::vector<uint8_t>& bytes,
                        const std::string& ext)
{
    Unmount();
    std::vector<uint8_t> image;
    if (ext == "adz" || (ext == "adf" && gzip::IsGzip(bytes))) {
        std::string error;
        if (!gzip::Decompress(bytes, kMaxDecodedImage, image, error))
            return false;
    } else if (ext == "dms") {
        auto adf = DmsConverter::ConvertToBuffer(bytes);
        if (!adf)
            return false;
        image = std::move(*adf);
    } else if (ext == "adf" || ext == "hdf") {
        image = bytes;
    } else {
        return false;
    }
    if (!m_volume.Mount(std::move(image)))
        return false;
    m_path = path;
    m_tree = m_volume.GetFileTree();

    m_searcher.SetDiskInfo(m_volume.GetTotalBlocks(),
                           [this](uint32_t block) { return m_volume.ReadBlock(block); });
    if (m_volume.HasFileSystem()) {
        // The MOD searcher reads files through the filesystem (non-contiguous blocks, OFS/FFS
        // block headers), as the application's document search does.
        std::vector<DiskSearcher::FilesystemFileInfo> files;
        std::function<void(const FileNode&)> flatten = [&](const FileNode& node) {
            if (!node.isDir && !node.isDeleted)
                files.push_back({node.name, static_cast<uint32_t>(node.startSector), node.size});
            for (const auto& child : node.children)
                flatten(child);
        };
        flatten(m_tree);
        m_searcher.SetFilesystemInfo(
            std::move(files), [this](uint32_t headerBlock) -> std::vector<uint8_t> {
                const std::string content = m_volume.ReadFileContent(headerBlock);
                return {content.begin(), content.end()};
            });
    } else {
        m_searcher.SetFilesystemInfo({}, nullptr);
    }
    return true;
}

void MountedDisk::Unmount()
{
    if (m_volume.IsMounted())
        m_volume.Unmount();
    m_tree = FileNode{};
    m_path.clear();
    m_packers = PackerCache{};
    m_searcher.SetDiskInfo(0, nullptr);
    m_searcher.SetFilesystemInfo({}, nullptr);
}

std::string MountedDisk::VolumeName() const
{
    return m_volume.IsMounted() ? m_volume.GetDiskInfo().name : std::string{};
}

ArRipHost MountedDisk::MakeRipHost(std::function<RipToolsService*()> service)
{
    ArRipHost host;
    host.service = std::move(service);
    host.listDisk = [this](ArDiskListing& out, std::string& error) {
        if (!IsMounted()) {
            error = "No disk document is open";
            return false;
        }
        out.volume = VolumeName();
        ListDiskTree(m_tree, std::string(), 0, out);
        // Nothing names the packers here: no identify jobs run over a headless document.
        out.packersKnown = false;
        out.waiting = 0;
        return true;
    };
    host.readDiskFile = [this](const std::string& path, std::vector<uint8_t>& out,
                               std::string& error) {
        if (!IsMounted()) {
            error = "No disk document is open";
            return false;
        }
        const FileNode* node = FindDiskNode(m_tree, path);
        if (!node || node->isDir) {
            error = node ? "'" + path + "' is a directory" : "No file '" + path + "' on the disk";
            return false;
        }
        const std::string content =
            m_volume.ReadFileContent(static_cast<uint32_t>(node->startSector));
        out.assign(content.begin(), content.end());
        if (out.empty() && node->size > 0) {
            error = "Could not read '" + path + "'";
            return false;
        }
        return true;
    };
    host.readDiskImage = [this](std::vector<uint8_t>& out, std::string& error) {
        out = ReadDiskImage(m_volume);
        if (out.empty())
            error = "No disk image is open";
        return !out.empty();
    };
    return host;
}

} // namespace adm::core
