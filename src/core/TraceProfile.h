#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "AmigaEmulator.h"     // CpuTraceEntry
#include "CallStackProfiler.h" // CallFrame
#include "CpuProfiler.h"
#include "FunctionProfiler.h"
#include "ProfileSnapshot.h"
#include "SegListResolver.h" // AmigaSegment
#include "StackUnwinder.h"

namespace adm::core {

class DebugInline;
class DebugSymbols;
struct SourceDebugContext;

// One traced instruction's stretch of the frame: from the colour clock it started on to the
// next instruction's. The last one, or one whose successor is not later, gets a nominal 2 CCK
// (one bus access).
struct TraceSpan
{
    uint32_t startLRef;
    uint32_t endLRef;
    uint32_t pc; // instruction address (for source-level + inline resolution)
    uint32_t sp; // stack pointer (A7) - drives the real-call stack depth
    int index;   // sequential trace index (the disassembly's "#")
};

TraceSpan TraceSpanAt(const AmigaEmulator::CpuTraceEntry* entries, int count, int i);
std::vector<TraceSpan> BuildTraceSpans(const AmigaEmulator::CpuTraceEntry* entries, int count);

// The code hunk only (segments[0]).
ProgramPcToLink CodeHunkToLink(const std::vector<AmigaSegment>& segments);
// The program's placement as the source views have it (SourceDebugContext::ToLink): its placed
// sections - attach_symbols, a host build's relocated hunk map - else the running process's code
// hunk. A bare-metal program has no SegList, so this is the only way its functions resolve.
ProgramPcToLink ContextToLink(const SourceDebugContext& ctx);
// The context places the program somewhere: a relocated hunk map, or a SegList.
bool ContextPlacesProgram(const SourceDebugContext& ctx);

// The Scrubber's function bands: flat (leaf function, depth 0) and flame (the real call stack
// from A7 and DWARF function identity, with the inlined functions at each PC on top).
struct FunctionBands
{
    std::vector<CallFrame> flat;
    std::vector<CallFrame> flame;
    int maxDepth = 0;
};
FunctionBands BuildFunctionBands(const std::vector<TraceSpan>& spans, const DebugSymbols& syms,
                                 const DebugInline* inlines, const ProgramPcToLink& toLink);
// The flame frames covering `lRef`, outermost first.
std::vector<CallFrame> CallStackAt(const std::vector<CallFrame>& flame, uint32_t lRef);

// The rows get_profile returns: PCs in [pcLo, pcHi) (0/0 = all), then at most maxRows (<= 0 =
// all), with how many there were and the cycles the limit left out.
std::vector<InstructionStats> SelectInstructionRows(std::vector<InstructionStats> rows, int maxRows,
                                                    uint32_t pcLo, uint32_t pcHi, size_t* totalRows,
                                                    uint64_t* droppedCycles);
std::vector<FunctionStats> SelectFunctionRows(std::vector<FunctionStats> rows, int maxRows,
                                              size_t* totalRows, uint64_t* droppedCycles);

// A DWARF unwind of the halted CPU, and the memory region the walk stopped in. The caller
// knows the machine is stopped: on a running one the registers and the stack move under the
// read. False when the CPU cannot be read.
bool UnwindLiveCallStack(AmigaEmulator& emu, const SourceDebugContext& ctx, UnwindResult& out,
                         std::string& region);

/**
 * @brief get_profile for a machine with no Disassembly or Scrubber window: the last traced run,
 * profiled on demand against the program's debug context.
 */
class TraceProfile
{
public:
    // `halted`: the machine is stopped, so the live unwind means something. `playheadLRef`:
    // where the call-stack view slices the flame; nullopt = the last traced instruction.
    ProfileSnapshot Snapshot(const ProfileQuery& q, AmigaEmulator& emu, bool halted,
                             const SourceDebugContext& ctx, std::optional<uint32_t> playheadLRef);

private:
    CpuProfiler m_cpu;
    FunctionProfiler m_functions;
};

} // namespace adm::core
