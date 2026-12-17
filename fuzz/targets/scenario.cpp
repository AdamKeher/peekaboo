// A smoke-harness scenario (.pkscn): the container, the manifest, the input stream and the
// goldens, as peekaboo_smoke and the Replay tools read one.

#include "../../src/core/ScenarioFile.h"
#include "../FuzzTarget.h"

#include <string>

PEEKABOO_FUZZ_TARGET(scenario)
{
    adm::core::ScenarioFile file;
    std::string error;
    if (file.Deserialize(data, size, error))
        (void)file.Serialize();
    return 0;
}
