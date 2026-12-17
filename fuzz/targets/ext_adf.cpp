// An extended ADF (UAE-1ADF): the decode to an ADF the disk browser shows, with the track list.

#include "../../src/core/ExtAdfConverter.h"
#include "../FuzzTarget.h"

#include <vector>

PEEKABOO_FUZZ_TARGET(ext_adf)
{
    using adm::core::ExtAdfConverter;
    const std::vector<uint8_t> bytes(data, data + size);
    if (!ExtAdfConverter::IsExtAdf(bytes))
        return 0;
    std::vector<adm::core::IpfTrackInfo> tracks;
    (void)ExtAdfConverter::ConvertToBuffer(bytes, &tracks);
    return 0;
}
