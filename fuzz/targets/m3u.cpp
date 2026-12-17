// An .m3u disk playlist as the disk swapper reads one dropped on a drive.

#include "../../src/core/DiskSwapper.h"
#include "../FuzzTarget.h"

#include <filesystem>
#include <string_view>

PEEKABOO_FUZZ_TARGET(m3u)
{
    const std::string_view text(reinterpret_cast<const char*>(data), size);
    for (const auto& path : adm::core::DiskSwapper::ParseM3u(text, "/disks/set")) {
        (void)adm::core::DiskSwapper::IsFloppyPath(path);
        (void)adm::core::DiskSwapper::IsPlaylist(path);
    }
    return 0;
}
