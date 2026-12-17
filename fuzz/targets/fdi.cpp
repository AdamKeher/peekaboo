// An FDI image (1.x / 2.x): the decode to an ADF the disk browser shows, with the track list.

#include "../../src/core/FdiConverter.h"
#include "../FuzzTarget.h"

#include <vector>

PEEKABOO_FUZZ_TARGET(fdi)
{
    using adm::core::FdiConverter;
    const std::vector<uint8_t> bytes(data, data + size);
    if (!FdiConverter::IsFdi(bytes))
        return 0;
    std::vector<adm::core::IpfTrackInfo> tracks;
    (void)FdiConverter::ConvertToBuffer(bytes, &tracks);
    return 0;
}
