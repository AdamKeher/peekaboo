#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "ExecIntrospect.h"

namespace adm {
class AmigaEmulator;
}

namespace adm::core {

class BreakpointModel;

/**
 * @brief Stops on events rather than addresses: a Guru Meditation, and a task being switched in.
 *
 * CATCHALERT puts a breakpoint on exec's Alert() - the function itself, not its jump-table slot,
 * so a ROM routine that calls it directly is caught too - and the stop's banner takes apart the
 * alert number in D7 (guru::Decode).
 *
 * CATCHTASK watches ExecBase->ThisTask for the task's address being written, which is the
 * dispatcher switching it in. A task that does not exist yet is caught on AddTask() by name
 * first, and its watch goes on then. The watch is on the low word ($116) with that word as its
 * value: a 68000 in cycle-exact mode writes the long as two words, the low one second, so the
 * whole address is in place when it fires; a different task whose low word happens to match is
 * told apart here, from the whole long and the task's name, and resumed.
 *
 * The breakpoints and watches are stops this class holds in the BreakpointModel for itself
 * (AddOwnedBreakpoint / AddOwnedWatchpoint), by handle: the user's lists, BD, BDA, MDA and a
 * session load leave them alone, and a breakpoint or watch of the user's at the same address is a
 * stop of its own beside them. This class says what a stop on one meant.
 */
class Catches
{
public:
    using EmulatorFn = std::function<adm::AmigaEmulator*()>;
    void Bind(EmulatorFn emulator, BreakpointModel* bps);

    struct TaskCatch
    {
        int id = 0;
        std::string name;
        uint32_t task = 0; // the Task structure, once known (0 = waiting for AddTask)
        // The handle of the ThisTask write watch, once the task is known (0 = none). Catches on
        // tasks whose addresses share the low word share one.
        int watch = 0;
        uint64_t switches = 0; // stops: times it was switched in
    };

    // "" on success, else why not.
    std::string CatchAlert(bool on);
    bool AlertArmed() const { return m_alertPc != 0; }
    uint32_t AlertPc() const { return m_alertPc; }
    uint64_t AlertHits() const { return m_alertHits; }

    // Catches the task called `name` (case-insensitive) being switched in. "" on success.
    std::string CatchTask(const std::string& name, int* outId = nullptr);
    bool RemoveTask(int id);
    void ClearTasks();
    const std::vector<TaskCatch>& Tasks() const { return m_tasks; }
    bool Empty() const { return !AlertArmed() && m_tasks.empty(); }

    // The banner of the most recent catch that stopped the machine.
    const std::string& LastBanner() const { return m_lastBanner; }

    // A reset: task addresses mean nothing on the new machine. The Alert breakpoint is on a ROM
    // routine and stays; task catches go back to waiting for AddTask.
    void OnEmulatorReset();

    struct Outcome
    {
        bool ours = false;   // the stop was one of ours
        bool resume = false; // ... and not one to show: run on
        std::string banner;  // the line to report a real stop with
    };
    // From the debug-break filter. An AddTask stop, or a ThisTask write by a task nobody waits
    // for, is resumed - unless the user's own breakpoint or watchpoint covers it too: then the
    // catch does its bookkeeping and the stop is the user's (ours stays false), so it is shown.
    Outcome OnBreak();

    // ExecBase->ThisTask, and the LVOs of the two functions.
    static constexpr uint32_t kThisTaskOffset = 0x114;
    static constexpr int32_t kLvoAlert = -108;
    static constexpr int32_t kLvoAddTask = -282;
    static constexpr uint32_t kLnName = 10; // struct Node ln_Name

    // The address a jump-table slot jumps to ("JMP abs.l"), else the slot itself.
    static uint32_t ResolveJumpSlot(const exec::Readers& r, uint32_t slot);

private:
    adm::AmigaEmulator* Emu() const { return m_emulator ? m_emulator() : nullptr; }
    std::string ArmTaskWatch(TaskCatch& c);
    void DisarmTaskWatch(TaskCatch& c);
    std::string EnsureAddTaskBreakpoint(const exec::Readers& r, uint32_t execBase);
    void DropAddTaskBreakpoint();

    EmulatorFn m_emulator;
    BreakpointModel* m_bps = nullptr;
    uint32_t m_alertPc = 0;
    int m_alertStop = 0; // the owned breakpoint's handle
    uint64_t m_alertHits = 0;
    uint32_t m_addTaskPc = 0;
    int m_addTaskStop = 0;   // the owned breakpoint's handle
    uint32_t m_execBase = 0; // the ExecBase the task watches were set against
    std::vector<TaskCatch> m_tasks;
    int m_nextId = 1;
    std::string m_lastBanner;
};

} // namespace adm::core
