// A gzip stream (.adz, .adf.gz) through GzipUtils, with the cap the floppy loader uses.

#include "../../src/core/GzipUtils.h"
#include "../FuzzTarget.h"

#include <string>
#include <vector>

PEEKABOO_FUZZ_TARGET(gzip)
{
    namespace gz = adm::core::gzip;
    const std::vector<uint8_t> bytes(data, data + size);
    if (!gz::IsGzip(bytes))
        return 0;
    std::vector<uint8_t> out;
    std::string error;
    (void)gz::Decompress(bytes, 4u << 20, out, error);
    return 0;
}
