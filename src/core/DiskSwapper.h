#pragma once

#include <array>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

namespace adm::core {

/**
 * @brief The disks a multi-disk program wants, one list a floppy drive, stepped through with a
 *        hotkey instead of a file dialog each time "insert disk 2" comes up.
 *
 * Only the lists: inserting is the host's (an open document is mounted as it is, so swapping
 * back to a disk keeps what the machine wrote to it). A list comes from several disks dropped
 * on a drive, an .m3u playlist, or the SWAP command and the disk_swapper tool.
 */
class DiskSwapper
{
public:
    static constexpr int kDrives = 4;

    struct List
    {
        std::vector<std::string> disks;
        int current = -1; // the disk last inserted from the list, -1 none
    };

    [[nodiscard]] const List& Get(int drive) const;
    void Set(int drive, std::vector<std::string> disks, int current = -1);
    void Add(int drive, const std::string& path);
    void Clear(int drive);

    /// The index `delta` steps from the current disk, wrapping; the first disk when none is
    /// current yet. Nullopt for an empty list. Nothing changes until SetCurrent.
    [[nodiscard]] std::optional<int> IndexAfter(int drive, int delta) const;
    void SetCurrent(int drive, int index);
    /// A disk went into the drive some other way: follow it when it is in the list.
    void NoteInserted(int drive, const std::string& path);

    /// The drive the swap hotkeys act on: DF0 when it has a list, else the first that has one,
    /// -1 when none has.
    [[nodiscard]] int DefaultDrive() const;

    [[nodiscard]] static bool IsPlaylist(const std::string& path);
    /// A floppy image by its extension (ADF, DMS, IPF, SCP, or a ZIP holding one), or a playlist
    /// of them: what a drop on the emulator picture puts in DF0.
    [[nodiscard]] static bool IsFloppyPath(const std::string& path);
    /// File-name order with digit runs compared as numbers, so "Disk 10" follows "Disk 9".
    [[nodiscard]] static bool NaturalLess(const std::string& a, const std::string& b);
    /// The disks a drop or a list command names: playlists expanded in their own order, loose
    /// files in natural file-name order (a file manager hands them over in click order). A
    /// playlist inside a playlist is skipped.
    /// An .m3u's disks: one a line, `#` lines skipped, an optional `|label` cut off, relative
    /// paths resolved against `dir`. Text that is not UTF-8 is read as Windows-1252 (an .m3u
    /// saved as ANSI); the disks come back in UTF-8.
    [[nodiscard]] static std::vector<std::string> ParseM3u(std::string_view text,
                                                           const std::filesystem::path& dir);
    [[nodiscard]] static std::vector<std::string>
    ExpandPlaylists(const std::vector<std::string>& paths, std::string* error = nullptr);

    [[nodiscard]] nlohmann::json ToJson() const;

private:
    [[nodiscard]] static bool Valid(int drive) { return drive >= 0 && drive < kDrives; }
    std::array<List, kDrives> m_lists{};
};

} // namespace adm::core
