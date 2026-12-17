#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "CodeLocation.h"
#include "DebugVariables.h"
#include "GdbTargetOps.h"
#include "SourceStepper.h"

namespace adm::core {

/// One frame of the live call stack, innermost first, as the Debug Adapter Protocol shows it.
struct DapFrame
{
    uint32_t pc = 0; // runtime; for callers, the return address
    uint32_t sp = 0;
    std::string name; // empty when no symbol covers the pc
    std::string file; // source path, empty when unknown
    uint32_t line = 0;
    bool inlined = false; // synthesized from DWARF inline info, shares its caller's frame
};

/// Where a pc is in the source.
struct DapSourcePos
{
    std::string file;
    uint32_t line = 0;
};

/// A breakpoint's condition in the terms UAE's bpnodes can test: `(operand & mask) oper value`,
/// where the operand is a register (`D0`, `A6`, `SR` ...) or memory (`M00C00000.W`).
struct DapBreakCondition
{
    bool enabled = false;
    std::string operand;
    std::string oper = "==";
    uint32_t value = 0;
    uint32_t mask = 0xFFFFFFFFu;
    int ignoreCount = 0; // hits skipped before the first stop (DAP's hitCondition - 1)
};

/// What adding a PC breakpoint did.
enum class DapBreakAdd {
    Added,        // a new breakpoint, ours to remove later
    AlreadyThere, // one the user (or GDB) set already covers the address: leave it alone
    Failed,
};

/// One disassembled instruction.
struct DapInstruction
{
    std::string text;  // "MOVE.L D0,(A0)+"
    std::string bytes; // "20C0"
    uint32_t next = 0; // address of the next instruction
};

/**
 * @brief Everything DapRequestHandler is allowed to do to the machine.
 *
 * The same pattern as GdbTargetOps: a bag of optional hooks, where a null hook means "this
 * target cannot do that" and the handler answers with an error rather than crashing. That is
 * what keeps the handler pure and unit-testable against a fake target with no emulator, no
 * sockets and no threads.
 *
 * Every hook is called on the main thread (DapServer::Pump), the only thread allowed to touch
 * the emulator. Unlike GDB, a DAP client sends a handful of requests per stop rather than
 * hundreds, so nothing is answered from the socket thread.
 */
struct DapTargetOps
{
    // --- state -----------------------------------------------------------------------------
    std::function<bool()> isRunning;      // a core is loaded and a machine is running
    std::function<bool()> isHalted;       // the machine is paused (DAP's "stopped")
    std::function<std::string()> cpuName; // "68000", for the one thread's name

    // --- registers and memory ----------------------------------------------------------------
    std::function<bool(GdbRegs&)> readRegs;
    // 0-7 = d0-d7, 8-14 = a0-a6, 15 = sp, 16 = sr, 17 = pc (GDB's numbering).
    std::function<bool(int regIndex, uint32_t value)> writeReg;
    // As GdbTargetOps::readMem: `valid` marks the bytes backed by real memory.
    std::function<size_t(uint32_t addr, uint8_t* out, size_t len, std::vector<bool>* valid)>
        readMem;
    std::function<bool(uint32_t addr, const uint8_t* data, size_t len, std::string& err)> writeMem;
    /// The vector base register (0 on a 68000).
    std::function<uint32_t()> vectorBase;

    // --- breakpoints ---------------------------------------------------------------------------
    std::function<DapBreakAdd(uint32_t addr, const DapBreakCondition& cond, std::string& err)>
        addBreakpoint;
    std::function<bool(uint32_t addr)> removeBreakpoint;
    /// True when any enabled PC breakpoint (the Breakpoints window's, whoever set it) sits here.
    std::function<bool(uint32_t addr)> isPcBreakpoint;
    /// The CPU exception break mask (bit n = vector n). Shared with the console's EB.
    std::function<uint64_t()> exceptionMask;
    std::function<void(uint64_t mask)> setExceptionMask;

    // --- source-level information --------------------------------------------------------------
    /// `file:line`, `symbol` or `symbol+offset` to runtime addresses.
    std::function<CodeLocation(const std::string& spec)> resolveLocation;
    std::function<std::optional<DapSourcePos>(uint32_t pc)> lineAt;
    /// The halted CPU's call stack, innermost first. False (with why) when none can be had.
    std::function<bool(std::vector<DapFrame>& out, std::string& why)> callStack;
    /// The halted function's parameters and locals.
    std::function<bool(std::string& function, std::vector<LocalVariable>& out, std::string& err)>
        locals;
    /// A C expression against the halted frame.
    std::function<VariableValue(const std::string& expr, ValueFormat format)> evaluate;
    /// One instruction at addr. False when the address cannot be disassembled.
    std::function<bool(uint32_t addr, DapInstruction& out)> disassemble;
    /// The program symbol an address belongs to and the distance into it: names frames that
    /// have no debug info (assembly, a stripped build) and labels the disassembly.
    std::function<bool(uint32_t addr, std::string& name, uint32_t& offset)> symbolAt;
    /// A line of the AR debug console; returns what it printed.
    std::function<std::string(const std::string& command)> consoleCommand;
    /// Serial / KPrintF lines with a sequence number above `after`; returns the newest number.
    std::function<uint64_t(uint64_t after, std::vector<std::string>& out)> outputLinesAfter;

    // --- execution ------------------------------------------------------------------------------
    std::function<void()> cont;            // resume; the stop arrives later through NotifyStopped
    std::function<void()> interrupt;       // pause a running machine (synchronous)
    std::function<void()> stepInstruction; // one instruction, synchronous
    /// Over one instruction: true when it runs asynchronously (a call is being run to its
    /// return), false when it completed as a single step.
    std::function<bool()> stepOverInstruction;
    /// Out of the current subroutine at CPU level. Empty on success (asynchronous), else why not.
    std::function<std::string()> stepOutInstruction;
    /// A source-level step (the console's step / next / finish). False with why when it cannot
    /// start. Its end arrives through NotifyStopped.
    std::function<bool(SourceStepKind kind, std::string& err)> sourceStep;
    /// True while a source step (anyone's) is still running.
    std::function<bool()> stepActive;
    /// Whether the machine has a line table at all (no: steps fall back to instructions).
    std::function<bool()> hasLineInfo;

    std::function<bool()> canReverse;
    std::function<bool(std::string& err)> reverseStep;
    std::function<bool(std::string& err)> reverseContinue;

    // --- program --------------------------------------------------------------------------------
    /// Run a host executable the way POST /api/run does, always armed to stop at its entry point
    /// (the handler decides whether to stay stopped there). False with why when it cannot start.
    std::function<bool(const std::string& program, bool focus, std::string& err)> launch;
    /// Whether a host file exists (launch checks the path before configurationDone).
    std::function<bool(const std::string& path)> fileExists;
};

} // namespace adm::core
