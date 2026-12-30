#include "DiskSwapper.h"

#include "PathUtf8.h"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <iterator>

namespace adm::core {

namespace {

const DiskSwapper::List kEmpty{};

std::string Lower(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

std::string Trim(std::string_view s)
{
    size_t a = 0, b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a])))
        ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1])))
        --b;
    return std::string(s.substr(a, b - a));
}

// Windows-1252's 0x80-0x9F; the five it leaves undefined stand for themselves, as Windows reads
// them. The rest of the bytes are Latin-1.
constexpr char16_t kCp1252High[32] = {
    0x20AC, 0x0081, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021, 0x02C6, 0x2030, 0x0160,
    0x2039, 0x0152, 0x008D, 0x017D, 0x008F, 0x0090, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022,
    0x2013, 0x2014, 0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0x009D, 0x017E, 0x0178};

// ANSI text as UTF-8, read as Windows-1252 (Notepad's "ANSI" on a western Windows, and a superset
// of Latin-1's printable characters). Always UTF-8.
std::string AnsiToUtf8(std::string_view text)
{
    std::string out;
    out.reserve(text.size() + text.size() / 2);
    for (const char ch : text) {
        const auto c = static_cast<unsigned char>(ch);
        AppendUtf8(out, c >= 0x80 && c < 0xA0 ? kCp1252High[c - 0x80] : char32_t{c});
    }
    return out;
}

// A path from a list's text. The lists hold UTF-8 (a playlist's ANSI lines are converted as they
// are read), but text that is not - a SWAP typed at a console in the ANSI code page - is read as
// Windows-1252 rather than thrown on (EMU-10).
std::filesystem::path FsPath(const std::string& text)
{
    if (auto path = PathFromUtf8(text))
        return std::move(*path);
    return PathFromUtf8(AnsiToUtf8(text)).value_or(std::filesystem::path{});
}

// Paths compare as the same file however they were written: separators and case (the host
// file systems this runs on are case-insensitive where it matters).
std::string Key(const std::string& path)
{
    std::string k = PathToUtf8(FsPath(path).lexically_normal());
    std::replace(k.begin(), k.end(), '\\', '/');
    return Lower(k);
}

} // namespace

const DiskSwapper::List& DiskSwapper::Get(int drive) const
{
    return Valid(drive) ? m_lists[static_cast<size_t>(drive)] : kEmpty;
}

void DiskSwapper::Set(int drive, std::vector<std::string> disks, int current)
{
    if (!Valid(drive))
        return;
    List& l = m_lists[static_cast<size_t>(drive)];
    l.disks = std::move(disks);
    l.current = (current >= 0 && current < static_cast<int>(l.disks.size())) ? current : -1;
}

void DiskSwapper::Add(int drive, const std::string& path)
{
    if (Valid(drive))
        m_lists[static_cast<size_t>(drive)].disks.push_back(path);
}

void DiskSwapper::Clear(int drive)
{
    if (Valid(drive))
        m_lists[static_cast<size_t>(drive)] = List{};
}

std::optional<int> DiskSwapper::IndexAfter(int drive, int delta) const
{
    const List& l = Get(drive);
    const int n = static_cast<int>(l.disks.size());
    if (n == 0)
        return std::nullopt;
    if (l.current < 0)
        return delta < 0 ? n - 1 : 0;
    return ((l.current + delta) % n + n) % n;
}

void DiskSwapper::SetCurrent(int drive, int index)
{
    if (!Valid(drive))
        return;
    List& l = m_lists[static_cast<size_t>(drive)];
    if (index >= 0 && index < static_cast<int>(l.disks.size()))
        l.current = index;
}

void DiskSwapper::NoteInserted(int drive, const std::string& path)
{
    if (!Valid(drive))
        return;
    List& l = m_lists[static_cast<size_t>(drive)];
    const std::string key = Key(path);
    for (size_t i = 0; i < l.disks.size(); ++i)
        if (Key(l.disks[i]) == key) {
            l.current = static_cast<int>(i);
            return;
        }
}

int DiskSwapper::DefaultDrive() const
{
    for (int d = 0; d < kDrives; ++d)
        if (!m_lists[static_cast<size_t>(d)].disks.empty())
            return d;
    return -1;
}

bool DiskSwapper::IsFloppyPath(const std::string& path)
{
    const std::string ext = Lower(PathToUtf8(FsPath(path).extension()));
    // Not ".7z": that extension is a CD set as often as a floppy one, and only opening
    // it says which (Application::SevenZipHoldsFloppy).
    return ext == ".adf" || ext == ".adz" || ext == ".dms" || ext == ".ipf" || ext == ".scp" ||
           ext == ".fdi" || ext == ".zip" || IsPlaylist(path);
}

bool DiskSwapper::NaturalLess(const std::string& a, const std::string& b)
{
    const std::string x = Lower(PathToUtf8(FsPath(a).filename()));
    const std::string y = Lower(PathToUtf8(FsPath(b).filename()));
    size_t i = 0, j = 0;
    while (i < x.size() && j < y.size()) {
        const bool dx = std::isdigit(static_cast<unsigned char>(x[i])) != 0;
        const bool dy = std::isdigit(static_cast<unsigned char>(y[j])) != 0;
        if (dx && dy) {
            size_t ie = i, je = j;
            while (ie < x.size() && std::isdigit(static_cast<unsigned char>(x[ie])))
                ++ie;
            while (je < y.size() && std::isdigit(static_cast<unsigned char>(y[je])))
                ++je;
            // Compare the runs as numbers without parsing them: leading zeros off, then the
            // longer run is the bigger number, then digit by digit.
            size_t is = i, js = j;
            while (is + 1 < ie && x[is] == '0')
                ++is;
            while (js + 1 < je && y[js] == '0')
                ++js;
            if (ie - is != je - js)
                return ie - is < je - js;
            const int cmp = x.compare(is, ie - is, y, js, je - js);
            if (cmp != 0)
                return cmp < 0;
            i = ie;
            j = je;
            continue;
        }
        if (x[i] != y[j])
            return x[i] < y[j];
        ++i;
        ++j;
    }
    if (x.size() - i != y.size() - j)
        return x.size() - i < y.size() - j;
    return a < b; // same name in different folders: any fixed order
}

bool DiskSwapper::IsPlaylist(const std::string& path)
{
    const std::string ext = Lower(PathToUtf8(FsPath(path).extension()));
    return ext == ".m3u" || ext == ".m3u8";
}

std::vector<std::string> DiskSwapper::ParseM3u(std::string_view text,
                                               const std::filesystem::path& dir)
{
    // A playlist is UTF-8 or it is ANSI: only .m3u8 is defined as UTF-8, and Notepad saves an
    // .m3u in the ANSI code page. One that is not UTF-8 throughout is read as Windows-1252.
    const bool utf8 = IsUtf8(text);
    std::vector<std::string> out;
    size_t pos = 0;
    while (pos <= text.size()) {
        size_t end = text.find_first_of("\r\n", pos);
        if (end == std::string_view::npos)
            end = text.size();
        std::string line = Trim(text.substr(pos, end - pos));
        pos = end + 1;
        if (line.size() >= 3 && static_cast<unsigned char>(line[0]) == 0xEF &&
            static_cast<unsigned char>(line[1]) == 0xBB &&
            static_cast<unsigned char>(line[2]) == 0xBF)
            line = Trim(line.substr(3)); // a UTF-8 byte order mark
        if (line.empty() || line[0] == '#')
            continue;
        if (const size_t bar = line.find('|'); bar != std::string::npos)
            line = Trim(line.substr(0, bar)); // RetroArch's "disk.adf|Label"
        if (line.empty())
            continue;
        auto parsed = PathFromUtf8(utf8 ? line : AnsiToUtf8(line));
        if (!parsed)
            continue;
        std::filesystem::path p = std::move(*parsed);
        if (p.is_relative())
            p = dir / p;
        out.push_back(PathToUtf8(p.lexically_normal()));
    }
    return out;
}

std::vector<std::string> DiskSwapper::ExpandPlaylists(const std::vector<std::string>& paths,
                                                      std::string* error)
{
    std::vector<std::string> out;
    std::vector<std::string> loose;
    for (const auto& path : paths) {
        if (!IsPlaylist(path)) {
            loose.push_back(path);
            continue;
        }
        const auto fsPath = FsPath(path);
        try {
            std::ifstream in(fsPath, std::ios::binary);
            if (!in) {
                if (error)
                    *error = "cannot read " + PathToUtf8(fsPath);
                continue;
            }
            const std::string text((std::istreambuf_iterator<char>(in)),
                                   std::istreambuf_iterator<char>());
            for (auto& disk : ParseM3u(text, fsPath.parent_path()))
                if (!IsPlaylist(disk))
                    out.push_back(std::move(disk));
        } catch (const std::filesystem::filesystem_error&) {
            // A backstop: nothing above makes a path from text that can throw.
            if (error)
                *error = "cannot read playlist " + PathToUtf8(fsPath);
        }
    }
    std::stable_sort(loose.begin(), loose.end(), NaturalLess);
    out.insert(out.end(), loose.begin(), loose.end());
    return out;
}

nlohmann::json DiskSwapper::ToJson() const
{
    nlohmann::json drives = nlohmann::json::array();
    for (int d = 0; d < kDrives; ++d) {
        const List& l = m_lists[static_cast<size_t>(d)];
        nlohmann::json j{{"drive", d}, {"disks", l.disks}};
        if (l.current >= 0)
            j["current"] = l.current;
        drives.push_back(std::move(j));
    }
    return drives;
}

} // namespace adm::core
