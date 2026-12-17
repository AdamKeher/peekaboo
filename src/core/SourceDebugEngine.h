#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "DebugVariables.h"
#include "SourceDebugHooks.h"
#include "SourceStepper.h"

namespace adm {
class AmigaEmulator;
}

namespace adm::core {

class BreakpointModel;
class MachineRunControl;
struct ProgramSymbol;
struct SourceDebugContext;

/**
 * @brief The source-level debugger: step/next/finish, breakpoint locations in source terms,
 * print and locals, over a running machine.
 *
 * core/SourceStepper is the state machine, core/DebugVariables the DWARF variables and
 * core/CodeLocation the location parser; this connects them to the machine's run control and
 * breakpoints, the program's debug context and whoever reports a finished step. The
 * application (console, GDB, DAP, the Source window) and peekaboo-headless (MCP) each own one.
 */
class SourceDebugEngine
{
public:
    struct Deps
    {
        std::function<AmigaEmulator*()> emulator;
        MachineRunControl* run = nullptr;
        BreakpointModel* breakpoints = nullptr;
        // Bring the context up to date (the program's readers may have changed), then read it.
        std::function<void()> syncContext;
        std::function<const SourceDebugContext&()> context;
        // Every symbol the program has, for `symbol` and `symbol+offset` locations.
        std::function<const std::vector<ProgramSymbol>&()> programSymbols;
        // A source line's text, for the step's console line. Optional.
        std::function<std::optional<std::string>(const std::string& file, uint32_t line)>
            sourceLine;
        // A step ended. `stopped`: it stopped somewhere (not cancelled or failed);
        // `unreported`: nothing else has announced that stop (the break pipeline does when a
        // breakpoint ended it). Optional.
        std::function<void(const SourceStepReport& report, bool stopped, bool unreported)>
            onStepEnded;
    };

    void Init(Deps deps) { m_deps = std::move(deps); }

    // Whether the program here has a line table.
    bool HasSourceLines() const;

    // Begin a step, next or finish. False, with the reason, when it cannot start.
    bool BeginStep(SourceStepKind kind, std::string& error);
    // From the break filter, while a step is running the machine: true swallows the stop.
    bool FilterBreak();
    // Another filter swallowed a stop during a step's run, which ends the run in the core.
    void Rearm();
    // Abandon the step; one that is running the machine has its core trace disarmed too.
    void Cancel(const std::string& why);
    // Every frame: single-step the line on, notice a cancel, report a finished step.
    void Service();

    bool Active() const { return m_stepper.Active(); }
    const std::optional<SourceStepReport>& LastStep() const { return m_lastStep; }

    // The halted frame, for print and locals. Null, with the reason, when there is none.
    std::optional<VariableFrame> MakeVariableFrame(std::string& error) const;

    // The console's and the MCP server's hooks.
    SourceDebugHooks MakeHooks();

private:
    AmigaEmulator* Emu() const { return m_deps.emulator ? m_deps.emulator() : nullptr; }
    bool Running() const;
    bool Paused() const;
    const SourceDebugContext& Context() const;
    SourceStepMachine MakeStepMachine();
    std::string Describe(const SourceStepResult& r) const;

    Deps m_deps;
    SourceStepper m_stepper;
    bool m_endedByBreak = false; // the break pipeline already reported the stop
    uint64_t m_seq = 0;
    std::optional<SourceStepReport> m_lastStep;
};

} // namespace adm::core
