#pragma once

#include "../../core/BreakpointModel.h"
#include "../../core/EmulatorMemoryAccess.h"
#include "../../core/MachineRunControl.h"
#include "BreakpointsView.h"
#include "EmulatorView.h"

namespace adm::ui {

// Every consumer of ArMemoryAccess wires it to the emulator the same way; the function lives in
// core, where a build without the ui layer needs it too.
using core::BuildEmulatorMemoryAccess;

// Fills the execution-control and breakpoint/watchpoint hooks that the AR console's
// ArHost and the MCP server's McpHost wire identically. They are unrelated structs
// that happen to share these field names, so this is templated on the host type.
// Host-specific hooks (annotations, documents, console-only commands, etc.) are left
// untouched for the caller to set.
//
// The hooks themselves are core's (MachineRunControl.h, BreakpointModel.h), the same ones
// peekaboo-headless wires to its machine.
template <typename Host>
void WireEmulatorHostHooks(Host& host, EmulatorView* view, BreakpointsView* bps)
{
    core::WireRunControlHostHooks(host, view ? &view->GetRunControl() : nullptr);
    core::WireBreakpointHostHooks(host, bps);
}

} // namespace adm::ui
