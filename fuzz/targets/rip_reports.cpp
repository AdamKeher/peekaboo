// The JSON reports of the bundled xfd-native and prowiz, as Peekaboo reads their stdout. The
// tools are pinned, but their reports describe arbitrary files, and a crash in a tool can cut
// one short. Input: one byte choosing the reader, then the text.

#include "../../src/core/RipTools.h"
#include "../FuzzTarget.h"

#include <string>
#include <vector>

PEEKABOO_FUZZ_TARGET(rip_reports)
{
    using namespace adm::core;
    if (size == 0)
        return 0;
    const std::string json(reinterpret_cast<const char*>(data + 1), size - 1);
    std::string error;
    switch (data[0] % 5) {
        case 0: {
            std::vector<PackerResult> out;
            (void)ParseXfdReport(json, out, error);
            break;
        }
        case 1: {
            UnlinkResult out;
            (void)ParseXfdUnlinkReport(json, out, error);
            break;
        }
        case 2: {
            std::vector<XfdSlave> out;
            (void)ParseXfdSlaveList(json, out, error);
            break;
        }
        case 3: {
            std::vector<RipFinding> out;
            (void)ParseProwizReport(json, out, error);
            break;
        }
        default:
            (void)ParseRipToolVersion(json);
            break;
    }
    return 0;
}
