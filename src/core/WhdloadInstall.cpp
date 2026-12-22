#include "WhdloadInstall.h"

#include "Logger.h"
#include "PathUtf8.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <sstream>
#include <vector>

namespace adm::core {
namespace {

namespace fs = std::filesystem;

bool Exists(const fs::path& path)
{
    std::error_code ec;
    return fs::exists(path, ec);
}

bool IsDirectory(const fs::path& path)
{
    std::error_code ec;
    return fs::is_directory(path, ec);
}

void MakeDirectory(const fs::path& path)
{
    std::error_code ec;
    fs::create_directories(path, ec);
}

void RemoveFile(const fs::path& path)
{
    std::error_code ec;
    fs::remove(path, ec);
}

bool ReadBytes(const fs::path& path, std::string& out)
{
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return false;
    std::ostringstream buffer;
    buffer << in.rdbuf();
    out = buffer.str();
    return true;
}

bool WriteBytes(const fs::path& path, std::string_view bytes)
{
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out)
        return false;
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    return static_cast<bool>(out);
}

uint64_t Fnv1a64(std::string_view bytes)
{
    uint64_t hash = 0xCBF29CE484222325ull;
    for (const unsigned char byte : bytes) {
        hash ^= byte;
        hash *= 0x100000001B3ull;
    }
    return hash;
}

// libretro-glue.c's fcopy: makes the destination's folder, opens both, and copies. The
// destination is opened (and so truncated) even when the source can't be.
int FileCopy(const fs::path& source, const fs::path& destination)
{
    if (!IsDirectory(destination.parent_path()))
        MakeDirectory(destination.parent_path());
    std::ifstream in(source, std::ios::binary);
    std::ofstream out(destination, std::ios::binary | std::ios::trunc);
    if (!out)
        return -2;
    if (!in)
        return -1;
    out << in.rdbuf();
    return out ? 0 : -1;
}

// libretro-glue.c's fcmp, kept as it is: it compares whole 256-byte buffers, so a short last
// block compares stale bytes too, and only as many blocks as the first file has. Non-zero means
// "differs" (or a file that can't be opened).
int FileCompare(const fs::path& first, const fs::path& second)
{
    std::ifstream a(first, std::ios::binary);
    std::ifstream b(second, std::ios::binary);
    int ret = 0;
    if (!a)
        ret = -1;
    if (!b)
        ret = -2;
    if (ret < 0)
        return ret;
    char bufA[256] = {};
    char bufB[256] = {};
    while (ret == 0) {
        a.read(bufA, sizeof(bufA));
        if (a.gcount() <= 0)
            break;
        b.read(bufB, sizeof(bufB));
        ret = std::memcmp(bufA, bufB, sizeof(bufA));
    }
    return ret;
}

struct ManifestEntry
{
    bool directory = false;
    std::string path; // under WHDLoad_files/ for directories, under whdload/ for files
    uint64_t hash = 0;
    uintmax_t size = 0;
};

bool ReadManifest(const fs::path& payload, std::vector<ManifestEntry>& out, std::string& error)
{
    std::string text;
    if (!ReadBytes(payload / "MANIFEST.txt", text)) {
        error = "cannot read '" + PathToUtf8(payload / "MANIFEST.txt") + "'";
        return false;
    }
    std::istringstream lines(text);
    std::string line;
    while (std::getline(lines, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line.empty() || line[0] == '#')
            continue;
        ManifestEntry entry;
        if (line.rfind("D ", 0) == 0) {
            entry.directory = true;
            entry.path = line.substr(2);
        } else if (line.rfind("F ", 0) == 0) {
            std::istringstream fields(line.substr(2));
            std::string hash;
            fields >> hash >> entry.size;
            fields.get(); // the space before the path, which may hold spaces itself
            std::getline(fields, entry.path);
            try {
                entry.hash = std::stoull(hash, nullptr, 16);
            } catch (...) {
                entry.path.clear();
            }
        }
        // A path that is not UTF-8 text cannot name a file here: refused like a ".." one.
        if (entry.path.empty() || entry.path.find("..") != std::string::npos ||
            !IsUtf8(entry.path)) {
            error =
                "'" + PathToUtf8(payload / "MANIFEST.txt") + "' has a line it can't use: " + line;
            return false;
        }
        out.push_back(std::move(entry));
    }
    return true;
}

// A payload file with the bytes the manifest names: a checkout that turned the AmigaDOS
// scripts' line ends into CRLF would break them on the Amiga.
bool ReadPayloadFile(const fs::path& payload, const ManifestEntry& entry, std::string& bytes,
                     std::string& error)
{
    const auto path = payload / PathFromUtf8(entry.path).value_or(fs::path{});
    if (!ReadBytes(path, bytes)) {
        error = "the WHDLoad files are incomplete: '" + PathToUtf8(path) + "' is missing";
        return false;
    }
    if (bytes.size() != entry.size || Fnv1a64(bytes) != entry.hash) {
        error = "'" + PathToUtf8(path) +
                "' is not the file Peekaboo shipped (were its line ends changed?)";
        return false;
    }
    return true;
}

const ManifestEntry* FindEntry(const std::vector<ManifestEntry>& manifest, std::string_view path)
{
    for (const auto& entry : manifest)
        if (!entry.directory && entry.path == path)
            return &entry;
    return nullptr;
}

// whdload_kscopy(false): the Kickstarts slaves ask for by name, from the system folder under that
// name, the Amiga Forever one (which may be 11 bytes longer: encrypted) or a TOSEC one, into
// WHDLoad/Devs/Kickstarts when not there yet.
void CopyKickstarts(const fs::path& system, const fs::path& whdload)
{
    struct Kickstart
    {
        const char* normal;
        const char* amigaForever;
        const char* tosecModified;
        const char* tosec;
        uintmax_t size;
    };
    static constexpr Kickstart kKickstarts[] = {
        {"kick33180.A500", "amiga-os-120.rom",
         "Kickstart v1.2 rev 33.180 (1986)(Commodore)(A500-A2000)[!].rom",
         "Kickstart v1.2 rev 33.180 (1986)(Commodore)(A500-A1000-A2000).rom", 262144},
        {"kick34005.A500", "amiga-os-130.rom",
         "Kickstart v1.3 rev 34.5 (1987)(Commodore)(A500-A1000-A2000-CDTV)[!].rom",
         "Kickstart v1.3 rev 34.5 (1987)(Commodore)(A500-A1000-A2000-CDTV).rom", 262144},
        {"kick40063.A600", "amiga-os-310-a600.rom",
         "Kickstart v3.1 rev 40.63 (1993)(Commodore)(A500-A600-A2000)[!].rom",
         "Kickstart v3.1 rev 40.63 (1993)(Commodore)(A500-A600-A2000).rom", 524288},
        {"kick40068.A1200", "amiga-os-310-a1200.rom",
         "Kickstart v3.1 rev 40.68 (1993)(Commodore)(A1200)[!].rom",
         "Kickstart v3.1 rev 40.68 (1993)(Commodore)(A1200).rom", 524288},
    };
    for (const auto& kickstart : kKickstarts) {
        uintmax_t keyExtra = 0;
        fs::path source = system / kickstart.normal;
        bool valid = Exists(source);
        if (!valid) {
            source = system / kickstart.amigaForever;
            valid = Exists(source);
            if (valid)
                keyExtra = 11; // Amiga Forever's encryption header
            if (!valid) {
                source = system / kickstart.tosecModified;
                valid = Exists(source);
                if (!valid) {
                    source = system / kickstart.tosec;
                    valid = Exists(source);
                }
            }
        }
        const auto destination = whdload / "Devs" / "Kickstarts" / kickstart.normal;
        if (!valid || Exists(destination))
            continue;
        std::error_code ec;
        const uintmax_t size = fs::file_size(source, ec);
        if (ec || (size != kickstart.size && size - keyExtra != kickstart.size))
            Logger::Info("WHDLoad: not installing Kickstart '{}': {} bytes, not {}",
                         PathToUtf8(source.filename()), ec ? 0 : size, kickstart.size);
        else if (FileCopy(source, destination) < 0)
            Logger::Info("WHDLoad: failed to install '{}' to '{}'", PathToUtf8(source.filename()),
                         PathToUtf8(destination));
        else
            Logger::Info("WHDLoad: installed '{}' to '{}'", PathToUtf8(source.filename()),
                         PathToUtf8(destination));
    }
}

// whdload_prefs_copy: rom.key and WHDLoad.key when missing, WHDLoad.prefs when it differs.
void CopyPrefs(const fs::path& system, const fs::path& whdload)
{
    const struct
    {
        const char* name;
        fs::path destination;
    } keys[] = {
        {"rom.key", whdload / "Devs" / "Kickstarts" / "rom.key"},
        {"WHDLoad.key", whdload / "L" / "WHDLoad.key"},
    };
    for (const auto& key : keys) {
        const auto source = system / key.name;
        if (Exists(key.destination) || !Exists(source))
            continue;
        if (FileCopy(source, key.destination) < 0)
            Logger::Info("WHDLoad: failed to install '{}'", key.name);
        else
            Logger::Info("WHDLoad: installed '{}'", key.name);
    }

    const auto source = system / "WHDLoad.prefs";
    const auto destination = whdload / "S" / "WHDLoad.prefs";
    if (!Exists(source))
        return;
    if (Exists(destination)) {
        if (FileCompare(source, destination) == 0)
            return;
        RemoveFile(destination);
    }
    if (FileCopy(source, destination) < 0)
        Logger::Info("WHDLoad: failed to update WHDLoad.prefs");
    else
        Logger::Info("WHDLoad: updated WHDLoad.prefs");
}

// The theme: Devs/system-configuration becomes the -default (black) or -native (grey) copy.
void SetTheme(const fs::path& whdload, int theme)
{
    const auto devs = whdload / "Devs";
    const auto current = devs / "system-configuration";
    const auto defaultTheme = devs / "system-configuration-default";
    const auto nativeTheme = devs / "system-configuration-native";
    const fs::path& wanted = theme == 0 ? defaultTheme : nativeTheme;
    const char* name = theme == 0 ? "Default" : "Native";
    if (Exists(current) && Exists(wanted)) {
        if (FileCompare(current, wanted) != 0) {
            if (FileCopy(wanted, current) < 0)
                Logger::Info("WHDLoad: failed to change the theme to '{}'", name);
            else
                Logger::Info("WHDLoad: changed the theme to '{}'", name);
        }
    } else if (theme == 0 && !Exists(defaultTheme) && !Exists(nativeTheme)) {
        // PuAE's no-op: an install without the theme files.
    } else {
        Logger::Info("WHDLoad: theme '{}' not found; delete the WHDLoad folder to reinstall", name);
    }
}

// whdload_prepare_prefs: <system>/WHDLoad.prefs from the payload when missing, then edited, with
// the old one kept as WHDLoad.prefs_backup when anything changed.
void PreparePrefs(const fs::path& payload, const std::vector<ManifestEntry>& manifest,
                  const fs::path& system, const WhdloadSettings& settings)
{
    const auto prefsPath = system / "WHDLoad.prefs";
    if (!Exists(prefsPath)) {
        Logger::Info("WHDLoad: '{}' not found, creating it", PathToUtf8(prefsPath));
        std::string bytes;
        std::string error;
        const auto* entry = FindEntry(manifest, "WHDLoad.prefs");
        if (!entry || !ReadPayloadFile(payload, *entry, bytes, error) ||
            !WriteBytes(prefsPath, bytes))
            Logger::Error("WHDLoad: unable to create '{}'{}", PathToUtf8(prefsPath),
                          error.empty() ? std::string() : ": " + error);
    }

    std::string text;
    if (!ReadBytes(prefsPath, text))
        return;
    bool changed = false;
    const std::string edited = WhdloadInstall::EditPrefs(text, settings, &changed);
    if (!changed)
        return;
    const auto newPath = system / "WHDLoad.prefs_new";
    const auto backupPath = system / "WHDLoad.prefs_backup";
    if (!WriteBytes(newPath, edited))
        Logger::Error("WHDLoad: unable to write '{}'", PathToUtf8(newPath));
    RemoveFile(backupPath);
    std::error_code ec;
    fs::rename(prefsPath, backupPath, ec);
    ec.clear();
    fs::rename(newPath, prefsPath, ec);
}

} // namespace

fs::path WhdloadInstall::FindPayloadDirectory()
{
    std::error_code ec;
    const auto here = fs::current_path(ec);
    if (ec)
        return {};
    for (const auto& candidate : {here / "whdload", here / ".." / "whdload"})
        if (IsPayloadDirectory(candidate))
            return candidate.lexically_normal();
    return {};
}

bool WhdloadInstall::IsPayloadDirectory(const fs::path& directory)
{
    std::error_code ec;
    return fs::is_regular_file(directory / "MANIFEST.txt", ec) &&
           fs::is_regular_file(directory / "WHDLoad.prefs", ec) &&
           fs::is_directory(directory / "WHDLoad_files", ec);
}

std::string WhdloadInstall::EditPrefs(std::string_view prefs, const WhdloadSettings& settings,
                                      bool* changed)
{
    // The export clamps these as it takes them.
    const bool buttonWait = settings.buttonWait;
    const bool noWriteCache = settings.noWriteCache;
    const int prefsMode =
        settings.prefsMode >= 0 && settings.prefsMode <= 3 ? settings.prefsMode : 0;
    int configDelay = 0;
    int splashDelay = 0;
    const int writeDelay = 0; // file mode (opt_use_whdload 1): 50 is the HDF mode's
    switch (prefsMode) {
        case 1:
            configDelay = -1;
            break;
        case 2:
            splashDelay = 200;
            break;
        case 3:
            configDelay = -1;
            splashDelay = -1;
            break;
        default:
            break;
    }

    // PuAE's buffers, as they are: fgets into a 256-byte line, snprintf into a 256-byte row,
    // memcmp of all 256 bytes (stale tails included), strlcat into 4096 bytes.
    char line[256] = {};
    char row[256] = {};
    constexpr size_t kOutMax = 4096 - 1;
    std::string out;
    bool changes = false;
    bool quitKeySet = false;
    const std::string quitKeyRow = "QuitKey=$2b\n"; // AK_NUMBERSIGN

    size_t pos = 0;
    const auto getLine = [&]() {
        if (pos >= prefs.size())
            return false;
        char* p = line;
        for (size_t left = sizeof(line) - 1; left > 0 && pos < prefs.size(); --left) {
            const char c = prefs[pos++];
            *p++ = c;
            if (c == '\n')
                break;
        }
        *p = 0;
        return true;
    };
    const auto setRow = [&](const std::string& text) {
        const size_t n = std::min(text.size(), sizeof(row) - 1);
        std::memcpy(row, text.data(), n);
        row[n] = 0;
    };
    const auto append = [&](const char* text) {
        const size_t n = std::min(std::strlen(text), kOutMax - std::min(out.size(), kOutMax));
        out.append(text, n);
    };

    while (getLine()) {
        const std::string_view text(line);
        const auto has = [&](const char* key) { return text.find(key) != std::string_view::npos; };
        if (buttonWait && has("ButtonWait") && line[0] == ';')
            setRow(std::string(line + 1));
        else if (!buttonWait && has("ButtonWait") && line[0] == 'B')
            setRow(";" + std::string(line));
        else if (noWriteCache && has("NoWriteCache") && line[0] == ';')
            setRow(std::string(line + 1));
        else if (!noWriteCache && has("NoWriteCache") && line[0] == 'N')
            setRow(";" + std::string(line));
        else if (!noWriteCache && has("QuitKey=") && line[0] == 'Q') {
            // WHDLoad writes cached saves only on quitting, which needs a known quit key.
            setRow(quitKeyRow);
            quitKeySet = true;
        } else if (has("ConfigDelay=") && line[0] == 'C')
            setRow("ConfigDelay=" + std::to_string(configDelay) + "\n");
        else if (has("SplashDelay=") && line[0] == 'S')
            setRow("SplashDelay=" + std::to_string(splashDelay) + "\n");
        else if (has("WriteDelay=") && line[0] == 'W')
            setRow("WriteDelay=" + std::to_string(writeDelay) + "\n");
        else
            setRow(std::string(line));

        if (std::memcmp(line, row, sizeof(line)) != 0)
            changes = true;
        append(row);
    }
    if (!noWriteCache && !quitKeySet) {
        setRow(quitKeyRow);
        append(row);
        changes = true;
    }
    if (changed)
        *changed = changes;
    return out;
}

bool WhdloadInstall::Install(const fs::path& payloadDirectory, const fs::path& systemDirectory,
                             const fs::path& saveDirectory, const WhdloadSettings& settings,
                             Result& out, std::string& outError)
{
    outError.clear();
    out = {};
    if (systemDirectory.empty() || saveDirectory.empty()) {
        outError = "WHDLoad needs a system folder and a save folder";
        return false;
    }
    if (payloadDirectory.empty() || !IsPayloadDirectory(payloadDirectory)) {
        outError = "the WHDLoad files Peekaboo installs are missing: no whdload folder" +
                   (payloadDirectory.empty() ? std::string(" beside the program")
                                             : " at '" + PathToUtf8(payloadDirectory) + "'");
        return false;
    }
    std::vector<ManifestEntry> manifest;
    if (!ReadManifest(payloadDirectory, manifest, outError))
        return false;

    MakeDirectory(saveDirectory);
    PreparePrefs(payloadDirectory, manifest, systemDirectory, settings);

    const auto whdload = saveDirectory / "WHDLoad";
    const auto whdloadC = whdload / "C";
    out.whdloadDirectory = whdload;
    if (!IsDirectory(whdload) || !IsDirectory(whdloadC)) {
        Logger::Info("WHDLoad: '{}' not found, installing it", PathToUtf8(whdload));
        // Every file checked against the manifest first, so a damaged payload installs nothing.
        static constexpr std::string_view kFiles = "WHDLoad_files/";
        std::vector<std::pair<const ManifestEntry*, std::string>> files;
        for (const auto& entry : manifest) {
            if (entry.directory || entry.path.rfind(kFiles, 0) != 0)
                continue;
            std::string bytes;
            if (!ReadPayloadFile(payloadDirectory, entry, bytes, outError))
                return false;
            files.emplace_back(&entry, std::move(bytes));
        }
        MakeDirectory(whdload);
        for (const auto& entry : manifest)
            if (entry.directory)
                MakeDirectory(whdload / PathFromUtf8(entry.path).value_or(fs::path{}));
        // A file already there is left as it is, as PuAE's unzip leaves it.
        for (const auto& [entry, bytes] : files) {
            const auto destination =
                whdload / PathFromUtf8(entry->path.substr(kFiles.size())).value_or(fs::path{});
            if (Exists(destination))
                continue;
            if (!IsDirectory(destination.parent_path()))
                MakeDirectory(destination.parent_path());
            if (!WriteBytes(destination, bytes))
                Logger::Error("WHDLoad: cannot write '{}'", PathToUtf8(destination));
        }
        if (!IsDirectory(whdloadC))
            Logger::Error("WHDLoad: unable to install '{}'", PathToUtf8(whdload));
    }
    if (IsDirectory(whdload) && IsDirectory(whdloadC)) {
        CopyKickstarts(systemDirectory, whdload);
        if (Exists(systemDirectory / "WHDLoad.prefs"))
            CopyPrefs(systemDirectory, whdload);
        SetTheme(whdload, settings.theme ? 1 : 0);
    }

    out.savesDirectory = saveDirectory / "WHDSaves";
    if (!IsDirectory(out.savesDirectory))
        MakeDirectory(out.savesDirectory);

    const bool ok =
        IsDirectory(whdload) && IsDirectory(whdloadC) && IsDirectory(out.savesDirectory);
    if (!ok && outError.empty())
        outError = "could not install WHDLoad into '" + PathToUtf8(whdload) + "'";
    return ok;
}

} // namespace adm::core
