#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace adm::core {

// A floppy image inside a `.7z`. The host has no 7-Zip decoder of its own; the core's
// archivers do the extraction (AmigaEmulator::ExtractArchive, the same export the CD drive
// uses for TOSEC disc sets), so the caller hands one in. Kept apart from Application so the
// member choice can be tested with a fake extractor.
namespace floppy_archive {

// Extract `archive` into the (existing, empty) directory `destination`. False, with nothing
// written, when its files come to more than `maxBytes` (the core goes by the sizes the archive
// gives them, which are what it unpacks and writes); `error` gets the reason.
using Extractor = std::function<bool(const std::filesystem::path& archive,
                                     const std::filesystem::path& destination, uintmax_t maxBytes,
                                     std::string& error)>;

// The paths of the files in `archive`, unpacking nothing. False when it can't be listed.
using Lister =
    std::function<bool(const std::filesystem::path& archive, std::vector<std::string>& paths)>;

// The 7-Zip signature: '7' 'z' BC AF 27 1C.
bool IsSevenZip(const std::vector<uint8_t>& data);

// A `.7z` bigger than this is a disc set, never a floppy one: CD32/CDTV images are hundreds
// of megabytes, and the largest floppy format (a multi-revolution flux dump) is tens.
constexpr uintmax_t kMaxFloppyArchiveBytes = 64ull * 1024 * 1024;

// What one floppy image may be, read whole into memory: the largest format (a multi-revolution
// flux dump) is tens of MB; a gzipped image's cap is the same.
constexpr uintmax_t kMaxFloppyImageBytes = 64ull * 1024 * 1024;

// What a floppy archive may unpack to in all: a set of four of the largest images. A small .7z of
// zeros can unpack to tens of GB (December review EMU-05), so the extraction is given this budget
// and writes nothing when the archive's files come to more.
constexpr uintmax_t kMaxFloppyArchiveUnpackedBytes = 4 * kMaxFloppyImageBytes;

// Members the decode pipeline can turn into a document, best first. A disc image
// (.cue/.iso/...) is not one of them, so a CD set is found to hold no floppy.
bool IsFloppyMemberName(const std::string& name);

// The floppy image in an extracted tree: the best-ranked extension, and among equals the
// first in natural file-name order (Disk 1 before Disk 2). Empty when there is none.
std::optional<std::filesystem::path> FindFloppyImage(const std::filesystem::path& directory);

// Whether the archive at `archive` is a floppy set (it names a floppy member) rather than a disc
// set, by its listing alone: nothing is unpacked to tell. False when it is too large to be one
// (kMaxFloppyArchiveBytes) or can't be listed.
bool HoldsFloppy(const std::filesystem::path& archive, const Lister& list);

struct Member
{
    std::string name; // its path inside the archive, '/'-separated
    std::vector<uint8_t> bytes;
};

// Extract the archive at `archive` into a scratch directory and read its floppy image. The
// extraction may write kMaxFloppyArchiveUnpackedBytes; an image over kMaxFloppyImageBytes is
// refused unread. The scratch directory is always removed again.
bool ExtractFloppy(const std::filesystem::path& archive, const Extractor& extract, Member& out,
                   std::string& error);

// The same for an archive already in memory (a download, a member of another archive).
bool ExtractFloppy(const std::vector<uint8_t>& archiveBytes, const Extractor& extract, Member& out,
                   std::string& error);

} // namespace floppy_archive
} // namespace adm::core
