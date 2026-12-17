#pragma once

#include <cstdint>

namespace adm::core {

// What the last Copper single-step did (MachineRunControl::StepCopper). Plain data so the console
// and the MCP handler can report it without the emulator's types. `seq` rises with every
// completed or abandoned step; a reader remembers the last one it reported.
struct CopperStepReport
{
    uint64_t seq = 0;
    bool gaveUp = false; // the Copper executed nothing within the step's frame budget
    uint32_t ip = 0;     // the stepped instruction's address
    uint16_t ir0 = 0, ir1 = 0;
    uint16_t vpos = 0, hpos = 0;
};

} // namespace adm::core
