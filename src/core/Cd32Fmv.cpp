#include "Cd32Fmv.h"

#include <algorithm>
#include <cctype>
#include <sstream>
#include <system_error>
#include <utility>
#include <vector>

namespace adm::core {
namespace {

constexpr uintmax_t kFmvRomSize = 262144;
constexpr uintmax_t kCloantoHeader = 11; // Amiga Forever's "AMIROMTYPE1" in front of the image

std::string Utf8(const std::filesystem::path& path)
{
    const auto value = path.u8string();
    return {reinterpret_cast<const char*>(value.data()), value.size()};
}

bool IsFmvRom(const std::optional<RomIdentity>& identity)
{
    return identity && identity->identified && identity->IsCd32Fmv();
}

} // namespace

bool TakesCd32Fmv(const std::string& modelId) { return modelId == "CD32" || modelId == "CD32FR"; }

Cd32FmvRomLookup FindCd32FmvRom(const std::filesystem::path& configured,
                                const std::filesystem::path& romDirectory,
                                const RomIdentifier& identify)
{
    Cd32FmvRomLookup lookup;
    if (!identify) {
        lookup.problem = "ROMs cannot be identified without the PuAE core";
        return lookup;
    }
    std::error_code ec;

    if (!configured.empty()) {
        if (!std::filesystem::is_regular_file(configured, ec)) {
            lookup.problem = Utf8(configured) + " is not there";
            return lookup;
        }
        auto identity = identify(configured, configured.parent_path());
        if (IsFmvRom(identity)) {
            lookup.rom = std::move(identity);
            return lookup;
        }
        lookup.problem =
            Utf8(configured) + (identity && identity->identified
                                    ? " is " + identity->DisplayName() + ", not the CD32 FMV ROM"
                                    : " is not the CD32 FMV ROM");
        return lookup;
    }

    if (romDirectory.empty() || !std::filesystem::is_directory(romDirectory, ec)) {
        lookup.problem = "there is no ROM folder to look in";
        return lookup;
    }
    // Only files of the ROM's size are read: the ROM folder is the core's system folder, which
    // also holds save states, NVRAM and the WHDLoad cache.
    std::vector<std::filesystem::path> candidates;
    for (const auto& entry : std::filesystem::directory_iterator(
             romDirectory, std::filesystem::directory_options::skip_permission_denied, ec)) {
        std::error_code entryEc;
        if (!entry.is_regular_file(entryEc))
            continue;
        const auto size = entry.file_size(entryEc);
        if (!entryEc && (size == kFmvRomSize || size == kFmvRomSize + kCloantoHeader))
            candidates.push_back(entry.path());
    }
    std::sort(candidates.begin(), candidates.end());
    for (const auto& candidate : candidates) {
        auto identity = identify(candidate, romDirectory);
        if (IsFmvRom(identity)) {
            lookup.rom = std::move(identity);
            return lookup;
        }
    }
    lookup.problem = "no CD32 FMV ROM in " + Utf8(romDirectory);
    return lookup;
}

std::string Cd32FmvConfigRows(const std::string& romUtf8)
{
    return "cart_file=" + romUtf8 + "\ncd32fmv=true\ncd32fmv_rom_file=" + romUtf8 + "\n";
}

std::optional<uint32_t> FindCd32FmvRomBank(const std::string& memoryMap)
{
    std::istringstream lines(memoryMap);
    std::string line;
    while (std::getline(lines, line)) {
        if (line.find("CD32 FMV ROM") == std::string::npos)
            continue;
        // "00200000     256K/1 =     256K CD32 FMV ROM ..." (debug.c memory_map_dump_3): the
        // bank's address leads the line, eight hex digits.
        const auto start = line.find_first_not_of(" \t");
        if (start == std::string::npos)
            continue;
        auto end = start;
        while (end < line.size() && std::isxdigit(static_cast<unsigned char>(line[end])))
            ++end;
        if (end - start != 8)
            continue;
        return static_cast<uint32_t>(std::stoul(line.substr(start, 8), nullptr, 16));
    }
    return std::nullopt;
}

} // namespace adm::core
