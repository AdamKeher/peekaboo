#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace adm::core {

// A ROM a UAE state was taken with: its "ROM " chunk.
struct UssRom
{
    uint32_t type = 0; // 0 Kickstart, 1 extended ROM
    uint32_t crc32 = 0;
    uint32_t version = 0; // major << 16 | minor, 34.5 for Kickstart 1.3
    std::string name;     // "Kickstart 34.5"
    std::string path;     // the file on the PC that saved the state
    size_t chunkOffset = 0;
};

// What a UAE state file says about the machine it was taken on. WinUAE, FS-UAE and this core
// write the same format (savestate.c): an "ASF " header chunk, then named chunks - a 4-byte
// name, a big-endian length that counts the 12-byte header, flags (bit 0: zlib-packed, the
// unpacked size first) and the data, padded with 1-4 zero bytes - up to "END ". WinUAE appends
// its configuration after that.
struct UssInfo
{
    std::string emulator; // "UAE"
    std::string version;  // the writer's version string, "6.0.0" for WinUAE 6.0.0
    uint32_t cpuModel = 0;
    size_t chipBytes = 0, slowBytes = 0, fastBytes = 0, z3Bytes = 0;
    std::vector<std::string> chunks; // names in file order
    std::vector<UssRom> roms;
    std::array<std::string, 4> disks; // DF0-DF3 image paths, empty when a drive was empty
    // FSYS units: directories or hardfiles of the PC that saved the state.
    bool hasFilesystems = false;
};

// Whether the bytes start like a UAE state file.
bool LooksLikeUssState(const std::vector<uint8_t>& data);

// Reads the chunk list. nullopt with the reason in `error` when the data is not a UAE state or
// a chunk runs past the end.
std::optional<UssInfo> ParseUssState(const std::vector<uint8_t>& data, std::string& error);

// The same state with each ROM chunk's path replaced by resolve(rom), where that returns a
// non-empty path; every other byte is kept. The chunk's length and padding follow the new path.
std::vector<uint8_t> RewriteUssRomPaths(const std::vector<uint8_t>& data, const UssInfo& info,
                                        const std::function<std::string(const UssRom&)>& resolve);

} // namespace adm::core
