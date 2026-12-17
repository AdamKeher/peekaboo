#pragma once

#include <cstdint>
#include <string>

namespace adm::core::guru {

// An exec Alert() number taken apart, as the Guru Meditation box shows it. The format, from
// exec/alerts.h:
//
//   bit 31      dead end (the machine resets after the box) or recoverable
//   bits 30-24  the subsystem that raised it (exec, graphics, dos, trackdisk, ...)
//   bits 23-16  a general error (no memory, could not open a library, ...), or 0
//   bits 15-0   the subsystem's own error, or for a general error the object it concerns
//
// A CPU exception the OS did not handle is raised as its vector number: $80000003 is an
// address error.
struct Decoded
{
    uint32_t code = 0;
    bool deadEnd = false;
    bool cpu = false;        // a CPU exception (ACPU_*)
    std::string subsystem;   // "dos.library", "CPU", or "" when unknown
    std::string general;     // "out of memory" ... for a general error, else ""
    std::string object;      // what a general error concerns: "dos.library", or ""
    std::string name;        // AN_* / ACPU_* when the number is a known one, else ""
    std::string description; // what alerts.h says about it, else ""

    // "$80000003 dead end - CPU: illegal address access (ie: odd) (ACPU_AddressErr)"
    std::string Summary() const;
};

Decoded Decode(uint32_t code);

} // namespace adm::core::guru
