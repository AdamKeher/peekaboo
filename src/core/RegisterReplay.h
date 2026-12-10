#pragma once

#include <array>
#include <cstdint>
#include <vector>

#include "DmaSlotCount.h"
#include "RegLogSnapshot.h"

namespace adm::core {

/**
 * @brief Replays a frame's register writes onto the write shadow from the frame's start
 * (get_register_state).
 *
 * `state` starts as the shadow the core copied at vpos 0 and ends as what the registers held
 * at `at`: every write before it, in beam order, applied. A write AT `at` is not yet in
 * effect. DMACON, INTENA, INTREQ and ADKCON are set/clear registers - bit 15 says whether the
 * other set bits are set or cleared - and the shadow holds their state, so those writes are
 * applied as such. `last`, when given, receives the write each register's value came from
 * (null for one not written before `at`). Writes must be in beam order, as the log is.
 */
inline bool IsSetClearRegister(uint16_t offset)
{
    switch (offset & 0x1FE) {
        case 0x096: // DMACON
        case 0x09A: // INTENA
        case 0x09C: // INTREQ
        case 0x09E: // ADKCON
            return true;
        default:
            return false;
    }
}

inline void ReplayRegisterWrites(uint16_t (&state)[256], const std::vector<RegLogEntry>& writes,
                                 BeamPoint at, std::array<const RegLogEntry*, 256>* last = nullptr)
{
    if (last)
        last->fill(nullptr);
    for (const RegLogEntry& w : writes) {
        if (!(BeamPoint{w.line, w.clock} < at))
            break;
        const int i = (w.reg & 0x1FE) >> 1;
        if (IsSetClearRegister(w.reg))
            state[i] = (w.value & 0x8000) ? static_cast<uint16_t>(state[i] | (w.value & 0x7FFF))
                                          : static_cast<uint16_t>(state[i] & ~w.value);
        else
            state[i] = w.value;
        if (last)
            (*last)[i] = &w;
    }
}

} // namespace adm::core
