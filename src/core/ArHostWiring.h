#pragma once

#include <functional>

#include "ArCommandInterpreter.h"

namespace adm {
class AmigaEmulator;
}

namespace adm::core {

class BreakpointModel;
class EmulatorStateStore;

// The AR console's hooks that reach nothing but the emulator - CPU state and registers, the UAE
// debugger, the Copper lists, the display masks, raw disk tracks, the assembler, the
// bootblock / watchpoint / KPrintF / exception / beam / disk break consumers - wired once for the
// application's console window (ui::ARConsoleView) and peekaboo-headless's console
// (headless::HeadlessConsole). `emulator` may answer null; every hook then answers "nothing".
void WireArEmulatorHooks(ArHost& host, std::function<adm::AmigaEmulator*()> emulator);

// The console's breakpoint hooks beyond the ones it shares with MCP (WireBreakpointHostHooks):
// the full watchpoint API, TRAIN IGNORE, and the exception, beam, disk and Copper breaks, which
// all go through the breakpoint model so they persist and are re-armed on a new machine.
void WireArBreakpointHooks(ArHost& host, BreakpointModel* bps,
                           std::function<adm::AmigaEmulator*()> emulator);

// STATE's list and delete, on the machine's store (Machine::States). Saving and restoring are
// the machine's own and come with core::WireMachineHostHooks. Null leaves both unset.
void WireArStateStoreHooks(ArHost& host, EmulatorStateStore* states);

} // namespace adm::core
