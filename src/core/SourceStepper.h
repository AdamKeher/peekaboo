#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <utility>

namespace adm::core {

enum class SourceStepKind {
    Into, // step: stop at the next line, entering functions that have line info
    Over, // next: stop at the next line in this function, running over calls
    Out,  // finish: run until this function returns to its caller
};

[[nodiscard]] const char* SourceStepKindName(SourceStepKind kind);

/// Where a source-level step ended up, and why it stopped there.
enum class SourceStepStop {
    NewLine,         // reached the start of another line's statement
    EnteredFunction, // stepped into a function that has line info
    Returned,        // stepped off the end of the function it started in
    Finished,        // Out: back in the caller, just after the call
    Breakpoint,      // a breakpoint or watchpoint stopped it on the way
    NoLineInfo,      // ran into code without line information
    Budget,          // still going after the instruction budget
    Cancelled,       // someone else resumed or stopped the machine
    Failed,          // the machine could not be stepped
};

[[nodiscard]] const char* SourceStepStopName(SourceStepStop stop);

/// A source position as the stepper compares them.
struct SourcePosition
{
    std::string file;
    uint32_t fileId = 0;
    uint32_t line = 0;      // 0: the compiler gave this code no line
    bool stmtStart = false; // the pc starts an is_stmt row
};

/**
 * @brief Everything the stepper needs from the machine, as callbacks: a pure state machine
 *        that tests against a fake CPU, and runs against the emulator in the app.
 *
 * Two ways to move the machine. stepInstruction is synchronous: one instruction (or exception
 * entry) and back. runTo and runToReturn resume the machine and return at once; the stop they
 * arranged arrives later as a debug break, which the owner hands to OnBreak.
 */
struct SourceStepMachine
{
    std::function<uint32_t()> pc;
    std::function<uint32_t()> sp;     // a7, whichever stack is active
    std::function<bool()> supervisor; // SR's S bit
    std::function<bool(uint32_t addr, uint32_t& out)> readLong;

    std::function<bool()> stepInstruction;     // false: the machine cannot be stepped
    std::function<bool()> stoppedByBreakpoint; // after a step: a breakpoint or watchpoint fired too
    std::function<bool(uint32_t addr)> runTo;  // resume until the pc reaches addr
    std::function<bool()> runToReturn;         // resume until the next RTS, RTR or RTE

    /// A JSR or BSR at pc: the address the call returns to.
    std::function<std::optional<uint32_t>(uint32_t pc)> callReturn;
    /// RTS, RTD or RTR at pc (not RTE: an exception's return is not a function's).
    std::function<bool(uint32_t pc)> isReturn;
    /// RTE at pc.
    std::function<bool(uint32_t pc)> isExceptionReturn;

    /// The line a runtime pc belongs to; nullopt where there is no line information.
    std::function<std::optional<SourcePosition>(uint32_t pc)> lineAt;
    /// From call-frame information: where the current function returns to, and a7 once it
    /// has (its CFA). nullopt when the frame cannot be unwound.
    std::function<std::optional<std::pair<uint32_t, uint32_t>>()> callerFrame;
};

/// The outcome of one finished step.
struct SourceStepResult
{
    SourceStepKind kind = SourceStepKind::Into;
    SourceStepStop stop = SourceStepStop::NewLine;
    std::optional<SourcePosition> where;
    uint32_t pc = 0;
    uint64_t instructions = 0; // single-stepped; runs over calls are not counted
    std::string message;
};

/**
 * @brief Source-level step, next and finish over an instruction-level debugger.
 *
 * Follows GDB's rules. A step stops where a *different* line's statement starts; landing in
 * the middle of another line makes that the line being stepped, so a jump back to the start
 * of the same line (a loop) carries on. `next` runs over calls; `step` enters them, and comes
 * straight back out of one with no line information (a library or ROM call). Stepping off the
 * end of a function stops in the caller, just after the call. `finish` runs to the return
 * address the call-frame information gives, checked against a7 so a recursive activation
 * passing through the same address does not count; without CFI it runs from return
 * instruction to return instruction until one pops this frame.
 *
 * An interrupt taken during a single step lands in its handler; the stepper runs to the
 * address the exception frame will return to and carries on from there.
 */
class SourceStepper
{
public:
    enum class State { Idle, Stepping, RunningToAddress, RunningToReturn };

    /// What the owner should do with a debug break that arrived while this is active.
    enum class BreakVerdict {
        NotMine,     // not ours: report the stop as usual (the step is over)
        KeepRunning, // ours, and the run goes on (already re-armed)
        PauseHere,   // ours: pause without reporting; Pump carries on from here
        Done,        // ours, and the step is finished here: report the stop as usual
    };

    /// The most single steps one source step takes before giving up.
    static constexpr uint64_t kMaxInstructions = 2'000'000;

    bool Begin(SourceStepKind kind, SourceStepMachine machine, std::string& outError);

    /// Single-steps up to maxInstructions while Stepping. True when the step has finished;
    /// TakeResult() then says how.
    bool Pump(size_t maxInstructions);

    /// The machine stopped (a debug break) while one of our runs was going.
    BreakVerdict OnBreak();

    /// Someone else's stop ended one of our runs and let the machine carry on (a log-mode
    /// watchpoint): the emulator forgets the run on every stop, so ask for it again.
    bool Rearm();

    /// Abandon the step, e.g. because the user resumed the machine.
    void Cancel(const std::string& why);

    [[nodiscard]] State GetState() const { return m_state; }
    [[nodiscard]] bool Active() const { return m_state != State::Idle; }
    /// Ended, and TakeResult() has not collected the result yet.
    [[nodiscard]] bool HasResult() const { return m_result.has_value(); }
    [[nodiscard]] bool Running() const
    {
        return m_state == State::RunningToAddress || m_state == State::RunningToReturn;
    }
    [[nodiscard]] SourceStepKind Kind() const { return m_kind; }

    /// The result of the last finished step, once; nullopt until there is a new one.
    std::optional<SourceStepResult> TakeResult();

private:
    void Finish(SourceStepStop stop, std::string message = {});
    bool RunBackTo(uint32_t addr, uint32_t sp);
    /// Decide on the line at `now`. True when the step finished there.
    bool CheckPosition(uint32_t now);

    SourceStepMachine m_m;
    State m_state = State::Idle;
    SourceStepKind m_kind = SourceStepKind::Into;
    uint32_t m_line = 0;
    uint32_t m_fileId = 0;
    uint32_t m_startSp = 0;
    bool m_startSupervisor = false;
    uint64_t m_count = 0;

    // RunningToAddress: the address, and the lowest a7 that counts as arriving (0: any).
    uint32_t m_target = 0;
    uint32_t m_targetSp = 0;
    bool m_finishOnArrival = false;
    // RunningToReturn, then one more step over the return itself.
    bool m_stepOverReturn = false;
    // Back from a run: judge where it arrived before stepping on.
    bool m_checkArrival = false;

    std::optional<SourceStepResult> m_result;
};

} // namespace adm::core
