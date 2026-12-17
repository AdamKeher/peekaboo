// An Amiga hunk executable (or object, or library) through the parser the disk browser's file
// info, the resident scan and the launcher use.

#include "../../src/core/HunkParser.h"
#include "../FuzzTarget.h"

#include <vector>

PEEKABOO_FUZZ_TARGET(hunk)
{
    using adm::core::HunkParser;
    const std::vector<uint8_t> bytes(data, data + size);
    (void)HunkParser::IsAmigaExecutable(bytes);
    (void)HunkParser::GetExecutableType(bytes);
    (void)HunkParser::DetectResidentType(bytes);
    const auto result = HunkParser::Parse(bytes);
    for (const auto& h : result.hunks)
        (void)HunkParser::GetHunkTypeName(h.type);
    return 0;
}
