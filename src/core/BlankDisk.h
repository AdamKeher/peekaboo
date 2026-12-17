#pragma once

#include <cstdint>
#include <optional>
#include <vector>

namespace adm::core::blank_disk {

/// The flags byte of an image's "DOS\x" boot block signature, or nullopt when it has none.
std::optional<uint8_t> DosFlags(const std::vector<uint8_t>& image);

/// Whether MakeHd can follow `ddTemplate`: an AdfDOS type ADFlib formats (DOS\0 to DOS\5 -
/// not the long-name DOS\6 and DOS\7).
bool CanMakeHd(const std::vector<uint8_t>& ddTemplate);

/// A blank HD disk (1760 KB, 3520 blocks) with the filesystem type and volume label of a DD
/// template - the New Disk templates are DD images. nullopt when CanMakeHd is false.
std::optional<std::vector<uint8_t>> MakeHd(const std::vector<uint8_t>& ddTemplate);

} // namespace adm::core::blank_disk
