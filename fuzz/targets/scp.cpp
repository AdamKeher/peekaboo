// A SuperCard Pro flux image: the PLL and decode to an ADF the disk browser shows, and one
// track's MFM as the Track Map reads it.

#include "../../src/core/ScpConverter.h"
#include "../FuzzTarget.h"

#include <vector>

PEEKABOO_FUZZ_TARGET(scp)
{
    using adm::core::ScpConverter;
    const std::vector<uint8_t> bytes(data, data + size);
    if (!ScpConverter::IsScp(bytes))
        return 0;
    std::vector<adm::core::IpfTrackInfo> tracks;
    (void)ScpConverter::ConvertToBuffer(bytes, &tracks);
    (void)ScpConverter::DecodeTrackMfm(bytes, size > 4 ? bytes[4] : 0, 1);
    return 0;
}
