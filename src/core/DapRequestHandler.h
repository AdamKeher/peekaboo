#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "DapTargetOps.h"

namespace adm::core {

/**
 * @brief Pure Debug Adapter Protocol request handler.
 *
 * Takes one DAP request (already parsed from its Content-Length frame) and produces the
 * messages to send back: the response, and any events that follow it (`initialized` after
 * `initialize`, `stopped` after a synchronous step). It owns no sockets and no threads and
 * touches the machine only through DapTargetOps, so the whole protocol surface is unit-tested
 * against a fake target - the same split as GdbPacketHandler.
 *
 * The messages carry no `seq`: DapServer numbers them as it sends them, so responses and
 * events from different call sites share one sequence.
 *
 * Asynchronous stops do not come through Handle(). The host reports them with OnStopped (a
 * breakpoint, a watchpoint, the end of a source step) and OnEntry (a launched program reached
 * its first instruction), and calls Poll once a frame for target output and for the machine
 * changing state behind the debugger's back (paused or resumed from Peekaboo's own toolbar).
 */
class DapRequestHandler
{
public:
    using json = nlohmann::json;

    /// The single thread every response names: the 680x0.
    static constexpr int kThreadId = 1;

    struct Result
    {
        std::vector<json> messages; // in send order, without seq
        bool closeConnection = false;
    };

    /// Why the host says the machine stopped.
    enum class StopCause {
        Break,     // a PC breakpoint, an exception break, a step over a call, a plain halt
        ReadWatch, // a watchpoint, by the access that fired it
        WriteWatch,
        AccessWatch,
        StepEnd, // a source-level step ended in a pause of its own
    };

    /// Handle one request.
    Result Handle(const json& request, const DapTargetOps& ops);

    /// The machine stopped. `addr` is the watched address for a watchpoint stop.
    Result OnStopped(StopCause cause, uint32_t addr, const DapTargetOps& ops);

    /// A stop-on-entry launch ended: the program is at its first instruction (ok) or the wait
    /// was abandoned (why says what went wrong).
    Result OnEntry(bool ok, uint32_t pc, const std::string& why, const DapTargetOps& ops);

    /// Once a frame: target output, and state changes the debugger did not cause.
    Result Poll(const DapTargetOps& ops);

    /// The client went away without a disconnect request: take our breakpoints out.
    void ClientGone(const DapTargetOps& ops);

    /// Forget the session. Call when a client connects.
    void Reset();

    [[nodiscard]] bool Initialized() const { return m_initialized; }
    /// True while the debugger believes the target is running.
    [[nodiscard]] bool TargetRunning() const { return m_knownRunning; }

    // --- helpers, exposed for testing ------------------------------------------------------
    static std::string Base64Encode(const uint8_t* data, size_t len);
    static bool Base64Decode(const std::string& text, std::vector<uint8_t>& out);
    /// `$hex`, `0xhex` or decimal.
    static bool ParseNumber(const std::string& text, uint32_t& out);
    /// A DAP condition `<operand> <op> <value>` in UAE's terms, or why it cannot be one.
    static bool ParseCondition(const std::string& text, DapBreakCondition& out, std::string& err);
    /// The exception-breakpoint filters offered, as `initialize` lists them.
    static json ExceptionFilters();

private:
    enum class Pending { None, Continue, Step };

    struct Breakpoint
    {
        int id = 0;
        enum class Kind { Source, Function, Instruction } kind = Kind::Source;
        std::string path;  // Source: the client's path
        uint32_t line = 0; // Source: the line asked for (protocol numbering converted to 1-based)
        std::string name;  // Function
        uint32_t address = 0; // Instruction
        std::string condition;
        std::string hitCondition;
        DapBreakCondition cond;
        bool verified = false;
        std::string message;
        uint32_t resolvedLine = 0;
        std::vector<uint32_t> addresses;
    };

    json Response(const json& req, bool success, json body = json::object(),
                  const std::string& message = {}) const;
    json Event(const std::string& name, json body = json::object()) const;
    json Capabilities(const DapTargetOps& ops) const;
    json StoppedEvent(const std::string& reason, const std::string& description = {},
                      const std::vector<int>& hitIds = {}) const;
    json SourceJson(const std::string& path) const;
    json BreakpointJson(const Breakpoint& bp) const;

    // Breakpoints.
    void Resolve(Breakpoint& bp, const DapTargetOps& ops);
    void Install(Breakpoint& bp, const DapTargetOps& ops);
    void Uninstall(Breakpoint& bp, const DapTargetOps& ops);
    void RemoveAll(const DapTargetOps& ops);
    std::vector<json> ReresolvePending(const DapTargetOps& ops, bool all);
    std::vector<int> BreakpointsAt(uint32_t pc) const;
    bool PrepareCondition(Breakpoint& bp);

    // Requests.
    Result Initialize(const json& req, const DapTargetOps& ops);
    Result Launch(const json& req, const DapTargetOps& ops);
    Result Attach(const json& req, const DapTargetOps& ops);
    Result ConfigurationDone(const json& req, const DapTargetOps& ops);
    Result SetBreakpoints(const json& req, const DapTargetOps& ops);
    Result SetFunctionBreakpoints(const json& req, const DapTargetOps& ops);
    Result SetInstructionBreakpoints(const json& req, const DapTargetOps& ops);
    Result SetExceptionBreakpoints(const json& req, const DapTargetOps& ops);
    Result StackTrace(const json& req, const DapTargetOps& ops);
    Result Scopes(const json& req, const DapTargetOps& ops);
    Result Variables(const json& req, const DapTargetOps& ops);
    Result SetVariable(const json& req, const DapTargetOps& ops);
    Result Continue(const json& req, const DapTargetOps& ops);
    Result Pause(const json& req, const DapTargetOps& ops);
    Result Step(const json& req, const DapTargetOps& ops, SourceStepKind kind);
    Result StepBack(const json& req, const DapTargetOps& ops, bool toBreakpoint);
    Result Evaluate(const json& req, const DapTargetOps& ops);
    Result ReadMemory(const json& req, const DapTargetOps& ops);
    Result WriteMemory(const json& req, const DapTargetOps& ops);
    Result Disassemble(const json& req, const DapTargetOps& ops);
    Result Disconnect(const json& req, const DapTargetOps& ops);

    bool StartLaunch(const DapTargetOps& ops, std::string& err);
    bool Halted(const DapTargetOps& ops) const;
    void WentRunning(Pending why);
    void WentStopped();
    std::string ExceptionAt(uint32_t pc, const DapTargetOps& ops) const;
    std::string MapSourcePath(const std::string& file, const DapTargetOps& ops) const;
    std::vector<DapFrame> Frames(const DapTargetOps& ops, std::string& why);
    std::optional<json> EvaluateBuiltin(const std::string& expr, const DapTargetOps& ops, bool hex,
                                        std::string& err) const;
    uint32_t ToClientLine(uint32_t line) const;
    uint32_t FromClientLine(uint32_t line) const;

    // Session.
    bool m_initialized = false;
    bool m_configured = false;
    bool m_linesStartAt1 = true;
    bool m_launchRequested = false;
    bool m_attached = false;
    std::string m_program;
    std::string m_programDir;
    std::string m_sourceRoot;
    bool m_stopOnEntry = false;
    bool m_focus = true;
    bool m_awaitingEntry = false;
    bool m_heldStop = false;    // a stop that arrived while waiting for the entry point
    bool m_sessionLive = false; // a machine has run since launch/attach (for `terminated`)
    int m_notRunningPolls = 0;
    bool m_terminatedSent = false;

    // Run state as the client was told it.
    bool m_knownRunning = false;
    Pending m_pending = Pending::None;
    std::optional<bool> m_reverseAdvertised;

    // Breakpoints.
    int m_nextBreakpointId = 1;
    std::map<int, Breakpoint> m_breakpoints;
    std::map<std::string, std::vector<int>> m_bySource; // client path -> ids
    std::vector<int> m_functionIds;
    std::vector<int> m_instructionIds;
    std::map<uint32_t, int> m_owned; // address -> how many of our breakpoints added it
    std::set<uint32_t> m_borrowed;   // addresses another owner's breakpoint already covered
    uint64_t m_ourExceptionMask = 0;

    // Per stop.
    std::vector<DapFrame> m_frames;
    bool m_framesValid = false;

    uint64_t m_outputSeq = 0;
};

} // namespace adm::core
