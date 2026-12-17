#include "DiskSwapper.h"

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

std::string ToUtf8(const std::filesystem::path& p)
{
    const std::u8string u = p.u8string();
    return std::string(u.begin(), u.end());
}

// Paths compare as the same file however they were written: separators and case (the host
// file systems this runs on are case-insensitive where it matters).
std::string Key(const std::string& path)
{
    std::string k = ToUtf8(std::filesystem::u8path(path).lexically_normal());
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
    const std::string ext = Lower(ToUtf8(std::filesystem::u8path(path).extension()));
    // Not ".7z": that extension is a CD set as often as a floppy one, and only opening
    // it says which (Application::SevenZipHoldsFloppy).
    return ext == ".adf" || ext == ".adz" || ext == ".dms" || ext == ".ipf" || ext == ".scp" ||
           ext == ".fdi" || ext == ".zip" || IsPlaylist(path);
}

bool DiskSwapper::NaturalLess(const std::string& a, const std::string& b)
{
    const std::string x = Lower(ToUtf8(std::filesystem::u8path(a).filename()));
    const std::string y = Lower(ToUtf8(std::filesystem::u8path(b).filename()));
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
    const std::string ext = Lower(ToUtf8(std::filesystem::u8path(path).extension()));
    return ext == ".m3u" || ext == ".m3u8";
}

std::vector<std::string> DiskSwapper::ParseM3u(std::string_view text,
                                               const std::filesystem::path& dir)
{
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
        std::filesystem::path p = std::filesystem::u8path(line);
        if (p.is_relative())
            p = dir / p;
        out.push_back(ToUtf8(p.lexically_normal()));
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
        const auto fsPath = std::filesystem::u8path(path);
        std::ifstream in(fsPath, std::ios::binary);
        if (!in) {
            if (error)
                *error = "cannot read " + path;
            continue;
        }
        const std::string text((std::istreambuf_iterator<char>(in)),
                               std::istreambuf_iterator<char>());
        for (auto& disk : ParseM3u(text, fsPath.parent_path()))
            if (!IsPlaylist(disk))
                out.push_back(std::move(disk));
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
