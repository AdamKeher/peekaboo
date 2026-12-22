#include "HostMountService.h"

#include "Cd32Fmv.h"
#include "CdMedia.h"
#include "HardfileInspector.h"
#include "Logger.h"
#include "PathUtf8.h"

#include <fmt/format.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <fstream>
#include <iterator>
#include <sstream>
#include <system_error>

#ifdef _WIN32
#include <windows.h>
#endif

namespace adm::core {
namespace {

constexpr int kMinBootPriority = -128;
constexpr int kMaxBootPriority = 127;
constexpr auto kMountConfirmationTimeout = std::chrono::seconds(10);
constexpr auto kActivityDisplayDuration = std::chrono::milliseconds(180);

bool HasUnsafeConfigCharacters(const std::string& value, bool mountField)
{
    for (unsigned char ch : value) {
        if (ch < 0x20 || ch == 0x7f || ch == '"')
            return true;
        if (mountField && (ch == ',' || ch == ':'))
            return true;
    }
    return false;
}

std::string LowerAscii(std::string value)
{
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    return value;
}

bool IsSinglePathKey(const std::string& key)
{
    static constexpr const char* kKeys[] = {"kickstart_rom_file",
                                            "kickstart_ext_rom_file",
                                            "flash_file",
                                            "cart_file",
                                            "rtc_file",
                                            "floppy0",
                                            "floppy1",
                                            "floppy2",
                                            "floppy3",
                                            "statefile",
                                            "win32.rom_path",
                                            "win32.floppy_path",
                                            "win32.hardfile_path"};
    return std::find(std::begin(kKeys), std::end(kKeys), key) != std::end(kKeys);
}

std::string Trim(std::string value)
{
    const auto first = value.find_first_not_of(" \t");
    if (first == std::string::npos)
        return {};
    const auto last = value.find_last_not_of(" \t");
    return value.substr(first, last - first + 1);
}

std::string MakeAbsoluteConfigPath(const std::string& raw,
                                   const std::filesystem::path& baseDirectory)
{
    bool quoted = raw.size() >= 2 && raw.front() == '"' && raw.back() == '"';
    std::string value = quoted ? raw.substr(1, raw.size() - 2) : raw;
    if (value.empty())
        return raw;
    // Another emulator's configuration can hold ANSI text: a path that is not UTF-8 is passed on
    // as it was written.
    const auto parsed = PathFromUtf8(value);
    if (!parsed)
        return raw;
    const std::filesystem::path& path = *parsed;
    if (path.is_absolute())
        return raw;
    const std::string absolute = GenericPathToUtf8((baseDirectory / path).lexically_normal());
    return quoted ? '"' + absolute + '"' : absolute;
}

std::string RebaseConfigLine(const std::string& line, const std::filesystem::path& baseDirectory)
{
    const auto equals = line.find('=');
    if (equals == std::string::npos)
        return line;
    const std::string key = LowerAscii(Trim(line.substr(0, equals)));
    const std::string rawValue = Trim(line.substr(equals + 1));
    if (IsSinglePathKey(key))
        return line.substr(0, equals + 1) + MakeAbsoluteConfigPath(rawValue, baseDirectory);

    // UAE compound storage entries quote their host path. Rebase that quoted component while
    // leaving all controller, geometry, access, and priority fields byte-for-byte intact.
    if (key == "filesystem2" || key == "hardfile2") {
        const auto firstQuote = rawValue.find('"');
        const auto lastQuote = rawValue.find_last_of('"');
        if (firstQuote != std::string::npos && lastQuote > firstQuote) {
            const std::string hostPath =
                rawValue.substr(firstQuote + 1, lastQuote - firstQuote - 1);
            const std::string rebased = MakeAbsoluteConfigPath('"' + hostPath + '"', baseDirectory);
            return line.substr(0, equals + 1) + rawValue.substr(0, firstQuote) + rebased +
                   rawValue.substr(lastQuote + 1);
        }
    }
    return line;
}

bool CheckWritableDirectory(const std::filesystem::path& directory, std::string& outError)
{
    const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto probe = directory / (".peekaboo_write_probe_" + std::to_string(nonce));
    {
        std::ofstream stream(probe, std::ios::binary | std::ios::trunc);
        if (!stream) {
            outError = "directory is not writable: " + GenericPathToUtf8(directory);
            return false;
        }
    }
    std::error_code ec;
    std::filesystem::remove(probe, ec);
    if (ec) {
        outError = "directory write probe could not be removed: " + ec.message();
        return false;
    }
    return true;
}

const char* SourceName(HostMountSource source)
{
    switch (source) {
        case HostMountSource::Preferences:
            return "preferences";
        case HostMountSource::RestoredSession:
            return "restored session";
        case HostMountSource::TransientBartman:
            return "Bartman transient override";
        case HostMountSource::TransientWhdload:
            return "WHDLoad transient override";
        case HostMountSource::TransientDocument:
            return "hardfile document transient override";
    }
    return "unknown";
}

void LogMount(const char* prefix, const HostDirectoryMount& mount)
{
    if (!mount.enabled) {
        Logger::Info("Host mounts: {} {} disabled", prefix, HostMountDeviceName(mount.device));
        return;
    }
    if (mount.IsHardfile()) {
        Logger::Info("Host mounts: {} {} hardfile='{}' controller={} unit={} geometry={} mode={} "
                     "priority={} source={}",
                     prefix, HostMountDeviceName(mount.device),
                     GenericPathToUtf8(mount.hardfilePath), HardDriveControllerId(mount.controller),
                     mount.controllerUnit, HardfileGeometryModeId(mount.geometry.mode),
                     mount.readOnly ? "read-only" : "read-write", mount.bootPriority,
                     SourceName(mount.source));
        return;
    }
    Logger::Info("Host mounts: {} {} label='{}' path='{}' mode={} priority={} source={}", prefix,
                 HostMountDeviceName(mount.device), mount.volumeLabel,
                 GenericPathToUtf8(mount.hostDirectory),
                 mount.readOnly ? "read-only" : "read-write", mount.bootPriority,
                 SourceName(mount.source));
}

bool CheckWritableFile(const std::filesystem::path& file, std::string& outError)
{
    // Opened for update and never truncated: this only asks whether the OS would let the core
    // write to it.
    std::fstream stream(file, std::ios::binary | std::ios::in | std::ios::out);
    if (!stream) {
        outError = "hardfile is not writable (read-only attribute or no permission): " +
                   GenericPathToUtf8(file);
        return false;
    }
    return true;
}

bool IsCompressedHardfile(const std::filesystem::path& path)
{
    return LowerAscii(path.extension().string()) == ".hdz";
}

bool ModelIs(const std::string& modelId, std::initializer_list<const char*> ids)
{
    return std::any_of(ids.begin(), ids.end(), [&](const char* id) { return modelId == id; });
}

} // namespace

const char* HostMountDeviceName(HostMountDevice device)
{
    static constexpr const char* kNames[kMaxHostMounts] = {
        "DH0", "DH1", "DH2",  "DH3",  "DH4",  "DH5",  "DH6",  "DH7",
        "DH8", "DH9", "DH10", "DH11", "DH12", "DH13", "DH14", "DH15"};
    const size_t index = static_cast<size_t>(device);
    return index < kMaxHostMounts ? kNames[index] : "DH?";
}

std::optional<HostMountDevice> ParseHostMountDevice(const std::string& text)
{
    std::string upper = Trim(text);
    std::transform(upper.begin(), upper.end(), upper.begin(),
                   [](unsigned char ch) { return static_cast<char>(std::toupper(ch)); });
    if (!upper.empty() && upper.back() == ':')
        upper.pop_back();
    if (upper.size() < 3 || upper.size() > 4 || !upper.starts_with("DH"))
        return std::nullopt;
    size_t number = 0;
    for (size_t i = 2; i < upper.size(); ++i) {
        if (!std::isdigit(static_cast<unsigned char>(upper[i])))
            return std::nullopt;
        number = number * 10 + static_cast<size_t>(upper[i] - '0');
    }
    // "DH01" is not a name AmigaDOS would print.
    if (upper.size() == 4 && upper[2] == '0')
        return std::nullopt;
    if (number >= kMaxHostMounts)
        return std::nullopt;
    return static_cast<HostMountDevice>(number);
}

HostDirectoryMount DefaultHostMount(HostMountDevice device)
{
    HostDirectoryMount mount;
    mount.device = device;
    mount.volumeLabel = HostMountDeviceName(device);
    return mount;
}

const HostDirectoryMount* FindHostMount(const HostMountList& mounts, HostMountDevice device)
{
    const auto found = std::find_if(mounts.begin(), mounts.end(),
                                    [&](const auto& mount) { return mount.device == device; });
    return found == mounts.end() ? nullptr : &*found;
}

HostDirectoryMount* FindHostMount(HostMountList& mounts, HostMountDevice device)
{
    const auto found = std::find_if(mounts.begin(), mounts.end(),
                                    [&](const auto& mount) { return mount.device == device; });
    return found == mounts.end() ? nullptr : &*found;
}

HostDirectoryMount& EnsureHostMount(HostMountList& mounts, HostMountDevice device)
{
    if (auto* existing = FindHostMount(mounts, device))
        return *existing;
    const auto position = std::find_if(mounts.begin(), mounts.end(),
                                       [&](const auto& mount) { return mount.device > device; });
    return *mounts.insert(position, DefaultHostMount(device));
}

bool RemoveHostMount(HostMountList& mounts, HostMountDevice device)
{
    const auto before = mounts.size();
    std::erase_if(mounts, [&](const auto& mount) { return mount.device == device; });
    return mounts.size() != before;
}

std::optional<HostMountDevice> NextFreeHostMountDevice(const HostMountList& mounts)
{
    for (size_t index = 0; index < kMaxHostMounts; ++index) {
        const auto device = static_cast<HostMountDevice>(index);
        if (!FindHostMount(mounts, device))
            return device;
    }
    return std::nullopt;
}

void NormalizeHostMounts(HostMountList& mounts)
{
    HostMountList ordered;
    ordered.reserve(mounts.size());
    for (auto& mount : mounts) {
        if (static_cast<size_t>(mount.device) >= kMaxHostMounts ||
            FindHostMount(ordered, mount.device))
            continue;
        ordered.push_back(std::move(mount));
    }
    std::stable_sort(ordered.begin(), ordered.end(),
                     [](const auto& a, const auto& b) { return a.device < b.device; });
    mounts = std::move(ordered);
}

const char* HardDriveControllerName(HardDriveController controller)
{
    switch (controller) {
        case HardDriveController::Uae:
            return "UAE hardfile";
        case HardDriveController::IdeMainboard:
            return "Built-in IDE";
        case HardDriveController::ScsiA590A2091:
            return "A590/A2091 SCSI";
        case HardDriveController::ScsiA4091:
            return "A4091 SCSI";
    }
    return "unknown";
}

const char* HardDriveControllerId(HardDriveController controller)
{
    switch (controller) {
        case HardDriveController::Uae:
            return "uae";
        case HardDriveController::IdeMainboard:
            return "ide";
        case HardDriveController::ScsiA590A2091:
            return "a2091";
        case HardDriveController::ScsiA4091:
            return "a4091";
    }
    return "uae";
}

std::optional<HardDriveController> ParseHardDriveController(const std::string& value)
{
    const std::string lowered = LowerAscii(Trim(value));
    if (lowered == "uae")
        return HardDriveController::Uae;
    if (lowered == "ide")
        return HardDriveController::IdeMainboard;
    if (lowered == "a590" || lowered == "a2091" || lowered == "a590/a2091")
        return HardDriveController::ScsiA590A2091;
    if (lowered == "a4091")
        return HardDriveController::ScsiA4091;
    return std::nullopt;
}

const char* HardfileGeometryModeId(HardfileGeometryMode mode)
{
    switch (mode) {
        case HardfileGeometryMode::Auto:
            return "auto";
        case HardfileGeometryMode::Rdb:
            return "rdb";
        case HardfileGeometryMode::Manual:
            return "manual";
    }
    return "auto";
}

std::optional<HardfileGeometryMode> ParseHardfileGeometryMode(const std::string& value)
{
    const std::string lowered = LowerAscii(Trim(value));
    if (lowered == "auto")
        return HardfileGeometryMode::Auto;
    if (lowered == "rdb")
        return HardfileGeometryMode::Rdb;
    if (lowered == "manual")
        return HardfileGeometryMode::Manual;
    return std::nullopt;
}

std::string UaeConfigBuilder::ControllerToken(HardDriveController controller, int unit)
{
    switch (controller) {
        case HardDriveController::Uae:
            return fmt::format("uae{}", unit);
        case HardDriveController::IdeMainboard:
            return fmt::format("ide{}_mainboard", unit);
        case HardDriveController::ScsiA590A2091:
            return fmt::format("scsi{}_a2091", unit);
        case HardDriveController::ScsiA4091:
            return fmt::format("scsi{}_a4091", unit);
    }
    return "uae0";
}

int UaeConfigBuilder::MaxControllerUnit(HardDriveController controller)
{
    switch (controller) {
        case HardDriveController::Uae:
            return 0;
        case HardDriveController::IdeMainboard:
            return 1; // master and slave on the one built-in channel
        case HardDriveController::ScsiA590A2091:
        case HardDriveController::ScsiA4091:
            return 6; // SCSI IDs 0-6; 7 is the host adapter
    }
    return 0;
}

std::string UaeConfigBuilder::ControllerUnavailableReason(HardDriveController controller,
                                                          const std::string& modelId)
{
    switch (controller) {
        case HardDriveController::Uae:
        case HardDriveController::ScsiA590A2091:
            return {};
        case HardDriveController::IdeMainboard:
            if (ModelIs(modelId, {"A600", "A1200OG", "A1200", "A4030", "A4040"}))
                return {};
            return "only the A600, A1200 and A4000 have a built-in IDE controller";
        case HardDriveController::ScsiA4091:
            if (ModelIs(modelId, {"A4030", "A4040"}))
                return {};
            return "the A4091 is a Zorro III card and needs an A4000";
    }
    return {};
}

std::optional<std::string> UaeConfigBuilder::HardfileGeometryFields(const HostDirectoryMount& mount,
                                                                    std::string& outError)
{
    constexpr const char* kRdbFields = "0,0,0,512";
    switch (mount.geometry.mode) {
        case HardfileGeometryMode::Rdb:
            return std::string(kRdbFields);
        case HardfileGeometryMode::Manual: {
            const auto& g = mount.geometry;
            const bool blockSizeValid = g.blockSize >= 512 && g.blockSize <= 32768 &&
                                        (g.blockSize & (g.blockSize - 1)) == 0;
            if (g.sectors < 1 || g.sectors > 65535 || g.surfaces < 1 || g.surfaces > 255 ||
                g.reserved < 0 || g.reserved > 1024 || !blockSizeValid) {
                outError = std::string(HostMountDeviceName(mount.device)) +
                           ": manual geometry needs sectors 1-65535, surfaces 1-255, reserved "
                           "0-1024 and a power-of-two block size from 512";
                return std::nullopt;
            }
            return fmt::format("{},{},{},{}", g.sectors, g.surfaces, g.reserved, g.blockSize);
        }
        case HardfileGeometryMode::Auto: {
            std::string inspectError;
            const auto info = HardfileInspector::Inspect(mount.hardfilePath, inspectError);
            if (!info) {
                outError = std::string(HostMountDeviceName(mount.device)) +
                           ": cannot read the hardfile: " + inspectError;
                return std::nullopt;
            }
            if (info->hasRdb)
                return std::string(kRdbFields);
            return fmt::format("{},{},{},{}", info->guessSectors, info->guessSurfaces,
                               info->guessReserved, info->guessBlockSize);
        }
    }
    return std::string(kRdbFields);
}

bool UaeConfigBuilder::ValidateControllerRoms(const HostMountList& mounts,
                                              const HardDriveControllerRoms& roms,
                                              std::string& outError)
{
    for (const auto& mount : mounts) {
        if (!mount.enabled || !mount.IsHardfile())
            continue;
        const std::filesystem::path* rom = nullptr;
        if (mount.controller == HardDriveController::ScsiA590A2091)
            rom = &roms.a590A2091;
        else if (mount.controller == HardDriveController::ScsiA4091)
            rom = &roms.a4091;
        if (!rom)
            continue;
        std::error_code ec;
        if (rom->empty() || !std::filesystem::is_regular_file(*rom, ec)) {
            outError = fmt::format("{}: the {} card needs its boot ROM file",
                                   HostMountDeviceName(mount.device),
                                   HardDriveControllerName(mount.controller));
            return false;
        }
        if (HasUnsafeConfigCharacters(GenericPathToUtf8(*rom), false)) {
            outError = fmt::format("{}: the {} ROM path contains an unsafe character",
                                   HostMountDeviceName(mount.device),
                                   HardDriveControllerName(mount.controller));
            return false;
        }
    }
    return true;
}

bool UaeConfigBuilder::ValidateMounts(HostMountList& mounts, std::string& outError,
                                      bool testWritable)
{
    outError.clear();
    for (size_t index = 0; index < mounts.size(); ++index) {
        if (static_cast<size_t>(mounts[index].device) >= kMaxHostMounts) {
            outError = fmt::format("hard drives go up to DH{}", kMaxHostMounts - 1);
            return false;
        }
        for (size_t other = 0; other < index; ++other) {
            if (mounts[other].device == mounts[index].device) {
                outError =
                    std::string(HostMountDeviceName(mounts[index].device)) + " is assigned twice";
                return false;
            }
        }
    }
    std::stable_sort(mounts.begin(), mounts.end(),
                     [](const auto& a, const auto& b) { return a.device < b.device; });
    std::vector<std::string> canonicalPaths(mounts.size());
    std::vector<std::string> labels(mounts.size());

    for (size_t index = 0; index < mounts.size(); ++index) {
        auto& mount = mounts[index];
        if (!mount.enabled)
            continue;
        if (mount.bootPriority < kMinBootPriority || mount.bootPriority > kMaxBootPriority) {
            outError = std::string(HostMountDeviceName(mount.device)) +
                       ": boot priority must be between -128 and 127";
            return false;
        }
        if (mount.backingType == HostMountBackingType::Archive) {
            std::error_code ec;
            auto canonical = std::filesystem::weakly_canonical(mount.hostDirectory, ec);
            if (mount.hostDirectory.empty() || ec ||
                !std::filesystem::is_regular_file(canonical, ec) || ec) {
                outError = std::string(HostMountDeviceName(mount.device)) +
                           ": archive is missing or is not a regular file";
                return false;
            }
            mount.hostDirectory = canonical;
            const std::string path = GenericPathToUtf8(canonical);
            if (HasUnsafeConfigCharacters(path, false) || mount.volumeLabel.empty() ||
                HasUnsafeConfigCharacters(mount.volumeLabel, true)) {
                outError = std::string(HostMountDeviceName(mount.device)) +
                           ": archive path or volume label contains an unsafe character";
                return false;
            }
            // An archive filesystem cannot be written.
            mount.readOnly = true;
            canonicalPaths[index] = LowerAscii(path);
            labels[index] = LowerAscii(mount.volumeLabel);
            continue;
        }
        if (mount.IsHardfile()) {
            std::error_code ec;
            auto canonical = std::filesystem::weakly_canonical(mount.hardfilePath, ec);
            if (mount.hardfilePath.empty() || ec ||
                !std::filesystem::is_regular_file(canonical, ec) || ec) {
                outError = std::string(HostMountDeviceName(mount.device)) +
                           ": hardfile is missing or is not a regular file";
                return false;
            }
            mount.hardfilePath = canonical;
            std::string path;
            try {
                path = GenericPathToUtf8(canonical);
            } catch (...) {
                outError = std::string(HostMountDeviceName(mount.device)) +
                           ": hardfile path cannot be encoded as UTF-8";
                return false;
            }
            if (path.empty() || HasUnsafeConfigCharacters(path, false)) {
                outError = std::string(HostMountDeviceName(mount.device)) +
                           ": hardfile path contains quotes, newlines, or control characters";
                return false;
            }
            if (mount.controllerUnit < 0 ||
                mount.controllerUnit > MaxControllerUnit(mount.controller)) {
                outError = fmt::format(
                    "{}: {} unit must be 0-{}", HostMountDeviceName(mount.device),
                    HardDriveControllerName(mount.controller), MaxControllerUnit(mount.controller));
                return false;
            }
            // UAE decompresses a .hdz into memory, so a guest write could never reach the file.
            if (IsCompressedHardfile(canonical))
                mount.readOnly = true;
            if (mount.geometry.mode == HardfileGeometryMode::Manual &&
                !HardfileGeometryFields(mount, outError))
                return false;
            if (!mount.readOnly && testWritable && !CheckWritableFile(canonical, outError))
                return false;
            canonicalPaths[index] = LowerAscii(path);
            continue;
        }

        std::error_code ec;
        auto canonical = std::filesystem::weakly_canonical(mount.hostDirectory, ec);
        if (ec || !std::filesystem::is_directory(canonical, ec) || ec) {
            outError = std::string(HostMountDeviceName(mount.device)) +
                       ": host path is missing or is not a directory";
            return false;
        }
        mount.hostDirectory = canonical;

        std::string path;
        try {
            path = GenericPathToUtf8(canonical);
        } catch (...) {
            outError = std::string(HostMountDeviceName(mount.device)) +
                       ": host path cannot be encoded as UTF-8";
            return false;
        }
        if (path.empty() || HasUnsafeConfigCharacters(path, false)) {
            outError = std::string(HostMountDeviceName(mount.device)) +
                       ": host path contains quotes, newlines, or control characters";
            return false;
        }
        if (mount.volumeLabel.empty() || HasUnsafeConfigCharacters(mount.volumeLabel, true)) {
            outError = std::string(HostMountDeviceName(mount.device)) +
                       ": volume label is empty or contains an unsafe character";
            return false;
        }
        if (!mount.readOnly && testWritable && !CheckWritableDirectory(canonical, outError))
            return false;

        canonicalPaths[index] = LowerAscii(path);
        labels[index] = LowerAscii(mount.volumeLabel);
    }

    for (size_t second = 1; second < mounts.size(); ++second) {
        for (size_t first = 0; first < second; ++first) {
            const auto& a = mounts[first];
            const auto& b = mounts[second];
            if (!a.enabled || !b.enabled)
                continue;
            const char* nameA = HostMountDeviceName(a.device);
            const char* nameB = HostMountDeviceName(b.device);
            if (canonicalPaths[first] == canonicalPaths[second]) {
                outError = fmt::format("{} and {} cannot use the same {}", nameA, nameB,
                                       a.IsHardfile() ? "hardfile" : "canonical host directory");
                return false;
            }
            // UAE's own hardfile device numbers its units itself; a real controller has one
            // drive per unit.
            if (a.IsHardfile() && b.IsHardfile() && a.controller == b.controller &&
                a.controller != HardDriveController::Uae && a.controllerUnit == b.controllerUnit) {
                outError = fmt::format("{} and {} are both on {} unit {}", nameA, nameB,
                                       HardDriveControllerName(a.controller), a.controllerUnit);
                return false;
            }
            if (!a.IsHardfile() && !b.IsHardfile() && !labels[first].empty() &&
                labels[first] == labels[second]) {
                outError =
                    fmt::format("{} and {} cannot use the same Amiga volume label", nameA, nameB);
                return false;
            }
        }
    }
    return true;
}

std::optional<std::string> UaeConfigBuilder::SerializeMount(const HostDirectoryMount& mount,
                                                            std::string& outError)
{
    if (!mount.enabled)
        return std::string{};
    if (mount.IsHardfile()) {
        const std::string path = GenericPathToUtf8(mount.hardfilePath);
        if (HasUnsafeConfigCharacters(path, false)) {
            outError = std::string(HostMountDeviceName(mount.device)) +
                       ": hardfile path is unsafe for UAE configuration";
            return std::nullopt;
        }
        auto geometry = HardfileGeometryFields(mount, outError);
        if (!geometry)
            return std::nullopt;
        // hardfile2=access,DEV:"path",sectors,surfaces,reserved,blocksize,bootpri,filesys,controller
        return fmt::format("hardfile2={},{}:\"{}\",{},{},,{}\n", mount.readOnly ? "ro" : "rw",
                           HostMountDeviceName(mount.device), path, *geometry, mount.bootPriority,
                           ControllerToken(mount.controller, mount.controllerUnit));
    }
    const std::string path = GenericPathToUtf8(mount.hostDirectory);
    if (HasUnsafeConfigCharacters(path, false) ||
        HasUnsafeConfigCharacters(mount.volumeLabel, true)) {
        outError = std::string(HostMountDeviceName(mount.device)) +
                   ": mount contains a value unsafe for UAE configuration";
        return std::nullopt;
    }
    return std::string("filesystem2=") + (mount.readOnly ? "ro," : "rw,") +
           HostMountDeviceName(mount.device) + ":" + mount.volumeLabel + ":\"" + path + "\"," +
           std::to_string(mount.bootPriority) + "\n";
}

std::optional<std::string> UaeConfigBuilder::Build(const EmulatorLaunchProfile& sourceProfile,
                                                   std::string& outError)
{
    EmulatorLaunchProfile profile = sourceProfile;
    if (!ValidateMounts(profile.mounts, outError))
        return std::nullopt;

    std::string config;
    if (profile.baseUaeConfig) {
        std::error_code ec;
        const auto basePath = std::filesystem::weakly_canonical(*profile.baseUaeConfig, ec);
        if (ec || !std::filesystem::is_regular_file(basePath, ec) || ec) {
            outError = "base UAE configuration is missing or is not a regular file";
            return std::nullopt;
        }
        std::ifstream stream(basePath, std::ios::binary);
        if (!stream) {
            outError = "unable to open base UAE configuration";
            return std::nullopt;
        }
        std::string line;
        while (std::getline(stream, line)) {
            if (!line.empty() && line.back() == '\r')
                line.pop_back();
            config += RebaseConfigLine(line, basePath.parent_path()) + "\n";
        }
        config += "\n; PEEKaboo directory-backed launch profile\n";
    } else {
        config = "config_description=PEEKaboo directory-backed launch\nuse_gui=no\n";
    }

    if (profile.minimalBootRom)
        config += "boot_rom_uae=min\n";
    if (!ValidateControllerRoms(profile.mounts, profile.controllerRoms, outError))
        return std::nullopt;
    const auto usesController = [&](HardDriveController controller) {
        return std::any_of(profile.mounts.begin(), profile.mounts.end(), [&](const auto& mount) {
            return mount.enabled && mount.IsHardfile() && mount.controller == controller;
        });
    };
    // A card is in the machine because its ROM line is in the config. Emit it only when a drive
    // is attached, so a remembered ROM path never adds a board nobody asked for.
    if (usesController(HardDriveController::ScsiA590A2091))
        config += "a2091_rom_file=" + GenericPathToUtf8(profile.controllerRoms.a590A2091) + "\n";
    if (usesController(HardDriveController::ScsiA4091))
        config += "a4091_rom_file=" + GenericPathToUtf8(profile.controllerRoms.a4091) + "\n";
    const auto serializeExtra = [&](const ExtraVolume& volume) -> bool {
        const std::string path = GenericPathToUtf8(volume.hostDirectory);
        if (volume.device.empty() || HasUnsafeConfigCharacters(volume.device, true) ||
            HasUnsafeConfigCharacters(volume.volumeLabel, true) ||
            HasUnsafeConfigCharacters(path, false) || path.empty()) {
            outError = "volume " + volume.device + " is unsafe for UAE configuration";
            return false;
        }
        config += std::string("filesystem2=") + (volume.readOnly ? "ro," : "rw,") + volume.device +
                  ":" + volume.volumeLabel + ":\"" + path + "\"," +
                  std::to_string(volume.bootPriority) + "\n";
        return true;
    };
    for (const auto& volume : profile.volumesBefore) {
        if (!serializeExtra(volume))
            return std::nullopt;
    }
    for (const auto& mount : profile.mounts) {
        auto line = SerializeMount(mount, outError);
        if (!line)
            return std::nullopt;
        config += *line;
    }
    for (const auto& volume : profile.volumesAfter) {
        if (!serializeExtra(volume))
            return std::nullopt;
    }
    if (!profile.cdImage.empty()) {
        const std::string image = GenericPathToUtf8(profile.cdImage);
        if (HasUnsafeConfigCharacters(image, false)) {
            outError = "the CD image path contains an unsafe character";
            return std::nullopt;
        }
        if (!MachineRoms::IsCdMachine(profile.modelId))
            config += "scsi=true\n";
        config += "cdimage0=\"" + image + "\",\n";
    }
    if (!profile.cd32FmvRom.empty() && TakesCd32Fmv(profile.modelId)) {
        const std::string rom = GenericPathToUtf8(profile.cd32FmvRom);
        if (HasUnsafeConfigCharacters(rom, false)) {
            outError = "the CD32 FMV ROM path contains an unsafe character";
            return std::nullopt;
        }
        config += Cd32FmvConfigRows(rom);
    }
    return config;
}

bool UaeConfigBuilder::WriteAtomic(const std::filesystem::path& path, const std::string& contents,
                                   std::string& outError)
{
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    if (ec) {
        outError = "unable to create generated-config directory: " + ec.message();
        return false;
    }
    const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto temporary =
        path.parent_path() / (path.filename().string() + ".tmp." + std::to_string(nonce));
    {
        std::ofstream stream(temporary, std::ios::binary | std::ios::trunc);
        if (!stream ||
            !stream.write(contents.data(), static_cast<std::streamsize>(contents.size()))) {
            outError = "unable to write temporary UAE configuration";
            std::filesystem::remove(temporary, ec);
            return false;
        }
        stream.flush();
        if (!stream) {
            outError = "unable to flush temporary UAE configuration";
            std::filesystem::remove(temporary, ec);
            return false;
        }
    }
#ifdef _WIN32
    if (!MoveFileExW(temporary.c_str(), path.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        outError = "unable to replace generated UAE configuration (Windows error " +
                   std::to_string(GetLastError()) + ")";
        std::filesystem::remove(temporary, ec);
        return false;
    }
#else
    std::filesystem::rename(temporary, path, ec);
    if (ec) {
        outError = "unable to replace generated UAE configuration: " + ec.message();
        std::filesystem::remove(temporary, ec);
        return false;
    }
#endif
    return true;
}

HostMountService::HostMountService() = default;

void HostMountService::SetConfiguredMount(HostMountDevice device, const HostDirectoryMount& mount)
{
    if (static_cast<size_t>(device) >= kMaxHostMounts)
        return;
    const auto* existing = FindHostMount(m_configured, device);
    const auto previous = existing ? *existing : DefaultHostMount(device);
    auto& slot = EnsureHostMount(m_configured, device);
    slot = mount;
    slot.device = device;
    slot.source = HostMountSource::Preferences;
    m_lastError.clear();
    if (!existing) {
        Logger::Info("Host mounts: {} added", HostMountDeviceName(device));
        LogMount("requested", slot);
    } else if (previous != slot) {
        if (previous.enabled && !slot.enabled)
            Logger::Info("Host mounts: {} unmount requested; restart pending",
                         HostMountDeviceName(device));
        else if (previous.enabled)
            Logger::Info("Host mounts: {} replacement requested; restart pending",
                         HostMountDeviceName(device));
        LogMount("requested", slot);
    }
}

void HostMountService::RemoveConfiguredMount(HostMountDevice device)
{
    const auto* existing = FindHostMount(m_configured, device);
    if (!existing)
        return;
    const bool wasEnabled = existing->enabled;
    RemoveHostMount(m_configured, device);
    m_lastError.clear();
    Logger::Info("Host mounts: {} removed{}", HostMountDeviceName(device),
                 wasEnabled ? "; restart pending" : "");
}

void HostMountService::SetConfiguredMounts(const HostMountList& mounts)
{
    HostMountList ordered = mounts;
    NormalizeHostMounts(ordered);
    for (size_t index = 0; index < kMaxHostMounts; ++index) {
        const auto device = static_cast<HostMountDevice>(index);
        if (FindHostMount(m_configured, device) && !FindHostMount(ordered, device))
            RemoveConfiguredMount(device);
    }
    for (const auto& mount : ordered)
        SetConfiguredMount(mount.device, mount);
}

void HostMountService::SetControllerRoms(const HardDriveControllerRoms& roms)
{
    if (m_controllerRoms == roms)
        return;
    m_controllerRoms = roms;
    Logger::Info("Host mounts: controller ROMs set (A590/A2091 '{}', A4091 '{}')",
                 GenericPathToUtf8(roms.a590A2091), GenericPathToUtf8(roms.a4091));
}

bool HostMountService::IsGuestConfirmable(const HostDirectoryMount& mount)
{
    return !mount.IsHardfile() || mount.controller == HardDriveController::Uae;
}

EmulatorLaunchProfile HostMountService::CreateConfiguredProfile(
    const std::optional<std::filesystem::path>& baseConfig) const
{
    EmulatorLaunchProfile profile;
    profile.baseUaeConfig = baseConfig;
    profile.mounts = m_configured;
    profile.controllerRoms = m_controllerRoms;
    const bool directoryBoot =
        std::any_of(profile.mounts.begin(), profile.mounts.end(),
                    [](const auto& mount) { return mount.enabled && mount.bootPriority > -128; });
    profile.bootIntent = directoryBoot ? EmulatorBootIntent::Directory : EmulatorBootIntent::Floppy;
    return profile;
}

bool HostMountService::PrepareLaunch(const EmulatorLaunchProfile& profile,
                                     const std::filesystem::path& workspace,
                                     std::filesystem::path& outConfig, std::string& outError,
                                     EmulatorLaunchProfile* outEffectiveProfile)
{
    for (const auto& mount : profile.mounts)
        LogMount("requested", mount);
    EmulatorLaunchProfile effectiveProfile = profile;
    if (!UaeConfigBuilder::ValidateMounts(effectiveProfile.mounts, outError)) {
        Logger::Error("Host mounts: generated-config validation failed: {}", outError);
        MarkFailed(outError, false);
        return false;
    }
    auto config = UaeConfigBuilder::Build(effectiveProfile, outError);
    if (!config) {
        Logger::Error("Host mounts: generated-config build failed: {}", outError);
        MarkFailed(outError, false);
        return false;
    }
    outConfig = workspace / "launch.uae";
    if (!UaeConfigBuilder::WriteAtomic(outConfig, *config, outError)) {
        Logger::Error("Host mounts: generated-config write failed: {}", outError);
        MarkFailed(outError, false);
        return false;
    }
    if (outEffectiveProfile)
        *outEffectiveProfile = std::move(effectiveProfile);
    return true;
}

void HostMountService::MarkEffective(const EmulatorLaunchProfile& profile)
{
    const bool wasTransient = m_transientOverride;
    m_effectiveProfile = profile;
    m_effective = profile.mounts;
    // The order UaeConfigBuilder::Build wrote them in, which the unit numbers below follow.
    NormalizeHostMounts(m_effective);
    ++m_effectiveGeneration;
    const bool preferenceProfile =
        !profile.transient &&
        std::all_of(profile.mounts.begin(), profile.mounts.end(),
                    [](const auto& mount) { return mount.source == HostMountSource::Preferences; });
    if (preferenceProfile)
        m_configured = m_effective;
    m_transientOverride = profile.transient;
    m_lastError.clear();
    m_activity = {};
    m_confirmed = {};
    m_effectiveControllerRoms = profile.controllerRoms;
    if (!profile.transient)
        m_controllerRoms = profile.controllerRoms;
    // Unit numbers follow config order: whatever the base config mounts, then the generated
    // lines in the order UaeConfigBuilder::Build writes them.
    m_unitDevices.clear();
    if (profile.baseUaeConfig) {
        std::ifstream stream(*profile.baseUaeConfig, std::ios::binary);
        std::string line;
        while (std::getline(stream, line)) {
            const std::string lowered = LowerAscii(Trim(line));
            if (lowered.starts_with("filesystem2=") || lowered.starts_with("hardfile2="))
                m_unitDevices.push_back(std::nullopt);
        }
    }
    m_unitDevices.insert(m_unitDevices.end(), profile.volumesBefore.size(), std::nullopt);
    for (const auto& mount : m_effective) {
        if (mount.enabled)
            m_unitDevices.push_back(mount.device);
    }
    m_unitDevices.insert(m_unitDevices.end(), profile.volumesAfter.size(), std::nullopt);
    for (const auto& mount : m_effective)
        LogMount("effective", mount);
    for (const auto& volume : profile.volumesBefore)
        Logger::Info("Host mounts: effective {} '{}' path='{}' priority={}", volume.device,
                     volume.volumeLabel, GenericPathToUtf8(volume.hostDirectory),
                     volume.bootPriority);
    for (const auto& volume : profile.volumesAfter)
        Logger::Info("Host mounts: effective {} '{}' path='{}' priority={}", volume.device,
                     volume.volumeLabel, GenericPathToUtf8(volume.hostDirectory),
                     volume.bootPriority);
    if (!wasTransient && m_transientOverride)
        Logger::Info("Host mounts: transient override activated");
    else if (wasTransient && !m_transientOverride)
        Logger::Info("Host mounts: transient override restored saved configuration");
    m_waitingForConfirmation =
        std::any_of(m_effective.begin(), m_effective.end(),
                    [](const auto& mount) { return mount.enabled && IsGuestConfirmable(mount); });
    m_confirmationDeadline = std::chrono::steady_clock::now() + kMountConfirmationTimeout;
    m_confirmationTimeoutReported = false;
}

void HostMountService::MarkFailed(const std::string& error, bool logError)
{
    if (logError && m_lastError != error)
        Logger::Error("Host mounts: launch failed: {}", error);
    m_lastError = error;
    m_waitingForConfirmation = false;
}

void HostMountService::ClearEffective()
{
    const bool hadEffective = std::any_of(m_effective.begin(), m_effective.end(),
                                          [](const auto& mount) { return mount.enabled; });
    const bool wasTransient = m_transientOverride;
    m_effectiveProfile.reset();
    m_effective.clear();
    ++m_effectiveGeneration;
    m_transientOverride = false;
    m_activity = {};
    m_confirmed = {};
    m_unitDevices.clear();
    m_effectiveControllerRoms = {};
    m_waitingForConfirmation = false;
    m_confirmationTimeoutReported = false;
    if (hadEffective)
        Logger::Info("Host mounts: effective hard drives unmounted");
    if (wasTransient)
        Logger::Info("Host mounts: transient override ended; saved configuration restored");
}

bool HostMountService::HasPendingRestart() const
{
    if (m_transientOverride)
        return std::any_of(m_configured.begin(), m_configured.end(),
                           [](const auto& mount) { return mount.enabled; });
    // A drive that is switched off, or added and not yet given anything, changes nothing in
    // the machine, so adding or removing one is not a reason to restart.
    const auto enabledOnly = [](const HostMountList& mounts) {
        HostMountList enabled;
        std::copy_if(mounts.begin(), mounts.end(), std::back_inserter(enabled),
                     [](const auto& mount) { return mount.enabled; });
        return enabled;
    };
    if (enabledOnly(m_configured) != enabledOnly(m_effective))
        return true;
    // A ROM change only matters to a running machine that has a drive on that card.
    const auto onCard = [&](HardDriveController controller) {
        return std::any_of(m_effective.begin(), m_effective.end(), [&](const auto& mount) {
            return mount.enabled && mount.IsHardfile() && mount.controller == controller;
        });
    };
    return (onCard(HardDriveController::ScsiA590A2091) &&
            m_controllerRoms.a590A2091 != m_effectiveControllerRoms.a590A2091) ||
           (onCard(HardDriveController::ScsiA4091) &&
            m_controllerRoms.a4091 != m_effectiveControllerRoms.a4091);
}

std::optional<HostMountDevice> HostMountService::DropTargetDevice() const
{
    // In device order, DH0 first: a file dropped on the machine belongs on the boot volume unless
    // that one cannot take it.
    for (const auto& mount : m_effective) {
        if (!mount.enabled || mount.readOnly)
            continue;
        // Only a plain directory. A hardfile is an image whose filesystem the host has no
        // business writing into behind the guest's back, and an archive is read-only by nature.
        if (mount.backingType != HostMountBackingType::Directory)
            continue;
        std::error_code ec;
        if (!std::filesystem::is_directory(mount.hostDirectory, ec))
            continue;
        return mount.device;
    }
    return std::nullopt;
}

std::optional<std::string> HostMountService::CopyFileToGuest(const std::filesystem::path& file,
                                                             std::string& outError) const
{
    outError.clear();

    std::error_code ec;
    if (file.empty() || !std::filesystem::is_regular_file(file, ec)) {
        outError = "that is not a file on this machine";
        return std::nullopt;
    }

    const auto device = DropTargetDevice();
    if (!device) {
        outError = "no writable directory is mounted - give a hard drive a host directory and "
                   "turn off read-only in Hard Drives";
        return std::nullopt;
    }
    const auto& mount = *FindHostMount(m_effective, *device);

    // AmigaDOS has no use for a host path's directory part, and a name with a colon or a slash
    // in it would be read as a path by the guest.
    std::string name = file.filename().string();
    if (name.empty() || name.find_first_of(":/\\") != std::string::npos) {
        outError = "'" + name + "' is not a name AmigaDOS can hold";
        return std::nullopt;
    }

    // Never overwrite. A file the guest has open, or one the user forgot about, is worse to lose
    // than to end up with "picture.1.iff" beside the original.
    std::filesystem::path destination = mount.hostDirectory / name;
    if (std::filesystem::exists(destination, ec)) {
        const std::string stem = file.stem().string();
        const std::string extension = file.extension().string();
        for (int suffix = 1; suffix < 1000; ++suffix) {
            name = stem + "." + std::to_string(suffix) + extension;
            destination = mount.hostDirectory / name;
            if (!std::filesystem::exists(destination, ec))
                break;
        }
        if (std::filesystem::exists(destination, ec)) {
            outError = "there are already too many files by that name on " +
                       std::string(HostMountDeviceName(*device));
            return std::nullopt;
        }
    }

    std::filesystem::copy_file(file, destination, ec);
    if (ec) {
        outError = "could not copy onto " + std::string(HostMountDeviceName(*device)) + ": " +
                   ec.message();
        return std::nullopt;
    }

    const std::string guestPath = std::string(HostMountDeviceName(*device)) + ":" + name;
    Logger::Info("Host mounts: copied '{}' to {}", file.string(), guestPath);
    return guestPath;
}

std::optional<HostMountDevice> HostMountService::DeviceForUnit(int unit) const
{
    if (unit < 0 || static_cast<size_t>(unit) >= m_unitDevices.size())
        return std::nullopt;
    return m_unitDevices[static_cast<size_t>(unit)];
}

void HostMountService::RecordActivity(int unit, int status, uint32_t count)
{
    if (status != 1 && status != 2)
        return;
    auto device = DeviceForUnit(unit);
    if (!device)
        return;
    const auto* mount = FindHostMount(m_effective, *device);
    if (!mount)
        return;
    auto& activity = m_activity[static_cast<size_t>(*device)];
    if (status == 2 && mount->readOnly && !activity.readOnlyViolationReported) {
        Logger::Warn("Host mounts: guest write reported for read-only {} ('{}')",
                     HostMountDeviceName(*device), mount->volumeLabel);
        activity.readOnlyViolationReported = true;
    }
    if (status == 1)
        activity.reads += count;
    else
        activity.writes += count;
    activity.latchedStatus = std::max(activity.latchedStatus, status);
    activity.recentStatus = status;
    activity.recentUntil = std::chrono::steady_clock::now() + kActivityDisplayDuration;
}

int HostMountService::ConsumeActivity(HostMountDevice device)
{
    if (static_cast<size_t>(device) >= kMaxHostMounts)
        return 0;
    auto& activity = m_activity[static_cast<size_t>(device)];
    const int status = activity.latchedStatus;
    activity.latchedStatus = 0;
    return status;
}

int HostMountService::GetRecentActivityStatus(HostMountDevice device,
                                              std::chrono::steady_clock::time_point now) const
{
    if (static_cast<size_t>(device) >= kMaxHostMounts)
        return 0;
    const auto& activity = m_activity[static_cast<size_t>(device)];
    return now < activity.recentUntil ? activity.recentStatus : 0;
}

void HostMountService::ConfirmActiveUnits(const std::vector<int>& units)
{
    for (int unit : units) {
        const auto device = DeviceForUnit(unit);
        if (!device)
            continue;
        const auto* mount = FindHostMount(m_effective, *device);
        const size_t index = static_cast<size_t>(*device);
        if (mount && !m_confirmed[index]) {
            m_confirmed[index] = true;
            Logger::Info("Host mounts: guest confirmed {} mounted as '{}'",
                         HostMountDeviceName(*device), mount->volumeLabel);
        }
    }
    m_waitingForConfirmation =
        std::any_of(m_effective.begin(), m_effective.end(), [&](const auto& m) {
            return m.enabled && IsGuestConfirmable(m) &&
                   !m_confirmed[static_cast<size_t>(m.device)];
        });
}

bool HostMountService::CheckConfirmationTimeout(std::chrono::steady_clock::time_point now)
{
    if (!m_waitingForConfirmation || m_confirmationTimeoutReported || now < m_confirmationDeadline)
        return false;
    m_confirmationTimeoutReported = true;
    for (const auto& mount : m_effective) {
        if (mount.enabled && IsGuestConfirmable(mount) &&
            !m_confirmed[static_cast<size_t>(mount.device)])
            Logger::Warn("Host mounts: timed out waiting for guest confirmation of {} ('{}')",
                         HostMountDeviceName(mount.device), mount.volumeLabel);
    }
    return true;
}

HostMountRuntimeState HostMountService::GetRuntimeState(HostMountDevice device) const
{
    const size_t index = static_cast<size_t>(device);
    if (index >= kMaxHostMounts)
        return HostMountRuntimeState::Disabled;
    const auto* configured = FindHostMount(m_configured, device);
    const auto* effective = FindHostMount(m_effective, device);
    const bool configuredOn = configured && configured->enabled;
    if (!m_lastError.empty() && configuredOn)
        return HostMountRuntimeState::Failed;
    if (m_confirmed[index])
        return HostMountRuntimeState::Confirmed;
    if (effective && effective->enabled)
        return configured && *configured == *effective ? HostMountRuntimeState::Effective
                                                       : HostMountRuntimeState::PendingRestart;
    if (configuredOn)
        return m_effectiveProfile ? HostMountRuntimeState::PendingRestart
                                  : HostMountRuntimeState::Configured;
    return HostMountRuntimeState::Disabled;
}

} // namespace adm::core
