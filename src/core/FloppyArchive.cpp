#include "FloppyArchive.h"

#include "DiskSwapper.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <fstream>
#include <iterator>
#include <system_error>

#ifdef _WIN32
#include <process.h>
#define ADM_GETPID _getpid
#else
#include <unistd.h>
#define ADM_GETPID getpid
#endif

namespace adm::core::floppy_archive {

namespace {

// Best first. ".gz" covers "name.adf.gz"; ".exe" is a program the pipeline wraps in a
// bootable disk, as it does for a ZIP.
const char* const kMemberExts[] = {".adf", ".adz", ".ipf", ".dms", ".scp", ".fdi", ".gz", ".exe"};

std::string ToUtf8(const std::filesystem::path& p)
{
    const auto u8 = p.u8string();
    return std::string(u8.begin(), u8.end());
}

std::string LowerExt(const std::string& name)
{
    std::string ext = ToUtf8(std::filesystem::u8path(name).extension());
    std::transform(ext.begin(), ext.end(), ext.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return ext;
}

int Rank(const std::string& name)
{
    const std::string ext = LowerExt(name);
    for (size_t i = 0; i < std::size(kMemberExts); ++i)
        if (ext == kMemberExts[i])
            return static_cast<int>(i);
    return -1;
}

std::filesystem::path ScratchDirectory()
{
    static std::atomic<unsigned> counter{0};
    std::error_code ec;
    auto base = std::filesystem::temp_directory_path(ec);
    if (ec)
        base = std::filesystem::current_path(ec);
    return base / ("peekaboo_7z_" + std::to_string(ADM_GETPID()) + "_" +
                   std::to_string(counter.fetch_add(1)));
}

bool ReadFile(const std::filesystem::path& path, std::vector<uint8_t>& out)
{
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return false;
    out.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    return !in.bad();
}

} // namespace

bool IsSevenZip(const std::vector<uint8_t>& data)
{
    static const uint8_t kMagic[] = {'7', 'z', 0xBC, 0xAF, 0x27, 0x1C};
    return data.size() >= sizeof kMagic &&
           std::equal(std::begin(kMagic), std::end(kMagic), data.begin());
}

bool IsFloppyMemberName(const std::string& name) { return Rank(name) >= 0; }

std::optional<std::filesystem::path> FindFloppyImage(const std::filesystem::path& directory)
{
    std::optional<std::filesystem::path> best;
    int bestRank = 0;
    std::error_code ec;
    for (std::filesystem::recursive_directory_iterator it(directory, ec), end; !ec && it != end;
         it.increment(ec)) {
        if (!it->is_regular_file(ec))
            continue;
        const std::string name = ToUtf8(it->path().filename());
        const int rank = Rank(name);
        if (rank < 0)
            continue;
        if (!best || rank < bestRank ||
            (rank == bestRank && DiskSwapper::NaturalLess(ToUtf8(it->path()), ToUtf8(*best)))) {
            best = it->path();
            bestRank = rank;
        }
    }
    return best;
}

bool HoldsFloppy(const std::filesystem::path& archive, const Lister& list)
{
    std::error_code ec;
    const auto size = std::filesystem::file_size(archive, ec);
    if (ec || size > kMaxFloppyArchiveBytes || !list)
        return false;
    std::vector<std::string> paths;
    if (!list(archive, paths))
        return false;
    return std::any_of(paths.begin(), paths.end(), IsFloppyMemberName);
}

bool ExtractFloppy(const std::filesystem::path& archive, const Extractor& extract, Member& out,
                   std::string& error)
{
    out = {};
    error.clear();
    std::error_code ec;
    const auto size = std::filesystem::file_size(archive, ec);
    if (ec) {
        error = "cannot read the archive";
        return false;
    }
    if (size > kMaxFloppyArchiveBytes) {
        error = "the archive is too large to hold a floppy image";
        return false;
    }
    if (!extract) {
        error = "7-Zip archives are opened by the emulator core, which is not available";
        return false;
    }

    const auto scratch = ScratchDirectory();
    std::filesystem::remove_all(scratch, ec);
    std::filesystem::create_directories(scratch, ec);
    bool ok = false;
    std::string extractError;
    std::optional<std::filesystem::path> image;
    uintmax_t imageBytes = 0;
    if (ec) {
        error = "cannot create a scratch directory";
    } else if (!extract(archive, scratch, kMaxFloppyArchiveUnpackedBytes, extractError)) {
        error = "the archive could not be extracted";
        if (!extractError.empty())
            error += " (" + extractError + ")";
    } else if (image = FindFloppyImage(scratch); !image) {
        error = "the archive holds no floppy image (.adf, .adz, .ipf, .dms, .scp or .fdi)";
    } else if (imageBytes = std::filesystem::file_size(*image, ec); ec) {
        error = "the floppy image in the archive could not be read";
    } else if (imageBytes > kMaxFloppyImageBytes) {
        // Read whole into memory, so refused before it is read (December review EMU-05).
        error = "the floppy image in the archive is too large (" +
                std::to_string(imageBytes / (1024 * 1024)) + " MB; a floppy image is at most " +
                std::to_string(kMaxFloppyImageBytes / (1024 * 1024)) + " MB)";
    } else if (!ReadFile(*image, out.bytes)) {
        error = "the floppy image in the archive could not be read";
    } else {
        const auto relative = image->lexically_relative(scratch).generic_u8string();
        out.name.assign(relative.begin(), relative.end());
        ok = true;
    }
    std::filesystem::remove_all(scratch, ec);
    if (!ok)
        out = {};
    return ok;
}

bool ExtractFloppy(const std::vector<uint8_t>& archiveBytes, const Extractor& extract, Member& out,
                   std::string& error)
{
    if (archiveBytes.size() > kMaxFloppyArchiveBytes) {
        error = "the archive is too large to hold a floppy image";
        return false;
    }
    const auto scratch = ScratchDirectory();
    std::error_code ec;
    std::filesystem::create_directories(scratch, ec);
    const auto file = scratch / "archive.7z";
    bool written = false;
    {
        std::ofstream o(file, std::ios::binary);
        written = o && o.write(reinterpret_cast<const char*>(archiveBytes.data()),
                               static_cast<std::streamsize>(archiveBytes.size()));
    }
    const bool ok = written ? ExtractFloppy(file, extract, out, error) : false;
    if (!written)
        error = "cannot write the archive to a scratch file";
    std::filesystem::remove_all(scratch, ec);
    return ok;
}

} // namespace adm::core::floppy_archive
