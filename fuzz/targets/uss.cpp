// A WinUAE / FS-UAE state file (.uss) as File > Open reads it: the machine description, and the
// copy with its ROM paths rewritten to this PC's ROMs.

#include "../../src/core/UssState.h"
#include "../FuzzTarget.h"

#include <string>
#include <vector>

PEEKABOO_FUZZ_TARGET(uss)
{
    using namespace adm::core;
    const std::vector<uint8_t> bytes(data, data + size);
    (void)LooksLikeUssState(bytes);
    std::string error;
    const auto info = ParseUssState(bytes, error);
    if (!info)
        return 0;
    (void)RewriteUssRomPaths(bytes, *info, [](const UssRom& rom) {
        return rom.type == 0 ? std::string("C:/roms/kick.rom") : std::string();
    });
    return 0;
}
