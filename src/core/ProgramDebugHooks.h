#pragma once

#include <functional>
#include <optional>

#include "CompiledProgram.h"
#include "SourceDebugContext.h"

namespace adm {
class AmigaEmulator;
}

namespace adm::core {

class CpuTraceHistory;
struct McpHost;

/**
 * @brief The source debug context for the program that is running: its debug readers, where
 * the compiled program's sections were relocated to, and its process's seglist (the load base),
 * read off the machine. `runningEmulator` is null when there is no running machine; the context
 * then carries the readers and no segments. The epoch is the caller's to set.
 */
SourceDebugContext BuildSourceDebugContext(const ActiveDebugInfo& info,
                                           const CompiledProgram& program,
                                           AmigaEmulator* runningEmulator);

/// What the program-level MCP tools read: the compiled program, the debug readers in force, the
/// machine and the CPU trace history.
struct ProgramDebugSources
{
    CompiledProgram* program = nullptr;
    std::function<ActiveDebugInfo()> debugInfo;
    std::function<AmigaEmulator*()> emulator;
    CpuTraceHistory* history = nullptr;
    /// The source views' context, for placing a document's program the compiled program's hunk
    /// map does not cover. Optional.
    std::function<SourceDebugContext()> placedContext;
};

/// attach_symbols, resolve_symbol, resolve_source_line, load_binary's hunk debug info, the
/// profile export's line sources, line_coverage and debug_symbols_info - the application and
/// peekaboo-headless answer them with the same code.
void WireProgramDebugHostHooks(McpHost& host, ProgramDebugSources sources);

} // namespace adm::core
