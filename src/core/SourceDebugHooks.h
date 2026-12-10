#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "CodeLocation.h"
#include "DebugVariables.h"
#include "SourceStepper.h"

namespace adm::core {

/// A finished source step, as the console printed it.
struct SourceStepReport
{
    uint64_t seq = 0; // 1 for the first step of the session, then counting
    SourceStepResult result;
    std::string text; // the console line: "main.c:42  x = f(y);" or why it stopped
};

/**
 * @brief The source-level debugger, as the AR console and the MCP server reach it.
 *
 * Application owns the stepper and the debug readers; both hosts carry the same hooks.
 */
struct SourceDebugHooks
{
    /// Begin a step, next or finish. The machine runs on its own afterwards; the step's end is
    /// printed to the console and then reported by lastStep. False, with the reason, when it
    /// cannot start (no machine, no line information here, ...).
    std::function<bool(SourceStepKind kind, std::string& error)> step;
    std::function<bool()> stepActive;
    std::function<std::optional<SourceStepReport>()> lastStep;

    /// `file:line`, `symbol` or `symbol+offset` to runtime addresses.
    std::function<CodeLocation(const std::string& spec)> resolveLocation;

    /// `print`: a C expression against the halted frame.
    std::function<VariableValue(const std::string& expr, ValueFormat format)> evaluate;

    /// The halted function's parameters and locals, innermost scope first.
    std::function<bool(std::string& function, std::vector<LocalVariable>& out, std::string& error)>
        locals;
};

} // namespace adm::core
