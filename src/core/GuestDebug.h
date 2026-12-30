#pragma once

#include <cstdint>
#include <optional>
#include <string_view>

namespace adm::core {

/**
 * @brief ENGINE9000's guest debug registers (the fork's od-peekaboo/guestdbg.cpp).
 *
 * A program instrumented for ENGINE9000 talks to its debugger through writes to the ROM at
 * $FC0000 and reads from $B7E900. The core answers the same registers, so such a program runs
 * in either debugger. Debug text written to $FC0000 joins the serial stream KPrintF output
 * uses; everything else arrives here as an event, drained by AmigaEmulator once a frame.
 *
 *   $FC0004/8/C   SetBase      index = section kind, value = base
 *   $FC0010       Breakpoint   value = address
 *   $FC0014-1F    PushBase     index = section kind, value = base, value2 = size
 *   $FC0020       Checkpoint   index = slot 0-63
 *   $FC0024       Exit         the word $DEAD
 *   $FC0028       Start        value: nonzero starts smoke capture / profiling, zero pauses it
 *   $FC002C       Present      value = flags; nextFrame as below
 *   $FC0100+n*4   CheckpointName  index = n (the name: AmigaEmulator::GuestDebugName)
 *   $FC0200+n*4   CounterName     index = n
 *   $FC0300+n*4   Counter         index = n, value
 *   $B7E900+n*4   read: argument n (0-9), AmigaEmulator::SetGuestDebugArgs
 *   $B7E928       read: colour clocks since power-on / 4
 */
enum class GuestDebugEventType : uint8_t {
    SetBase = 1,
    PushBase = 2,
    Breakpoint = 3,
    Exit = 4,
    Present = 5,
    Start = 6,
    Checkpoint = 7,
    CheckpointName = 8,
    Counter = 9,
    CounterName = 10,
};

struct GuestDebugEvent
{
    GuestDebugEventType type = GuestDebugEventType::Start;
    int index = 0;       // checkpoint / counter slot; section kind (0 text, 1 data, 2 bss)
    uint32_t value = 0;  // the register's value
    uint32_t value2 = 0; // PushBase: the section's size
    uint32_t pc = 0;     // the instruction that wrote it
    uint64_t cycle = 0;  // colour clocks since power-on
    uint64_t frame = 0;  // host frame count when it was drained (GetTotalFrameCount())
    int vpos = 0;
    int hpos = 0;
    // Present: the picture the program just finished is not in the frame being output (the
    // beam was already showing the old one) but in the one after it. ENGINE9000's rule.
    bool nextFrame = false;
};

inline constexpr int kGuestDebugArgCount = 10;
inline constexpr int kGuestDebugSlots = 64;
inline constexpr int kGuestSectionKinds = 3;

/// "text", "data" or "bss" for a section kind; "?" for anything else.
const char* GuestSectionKindName(int kind);

/// One argument register's value as typed: decimal (a negative one wraps to its two's
/// complement), 0x or $ hex. nullopt when it is not a 32-bit integer.
std::optional<uint32_t> ParseGuestDebugArg(std::string_view text);

} // namespace adm::core
