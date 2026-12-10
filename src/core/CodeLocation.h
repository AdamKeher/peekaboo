#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "ProgramSymbols.h"

namespace adm::core {

struct SourceDebugContext;

/// What a breakpoint location named in source terms comes to in this run.
struct CodeLocation
{
    bool ok = false;
    std::string error;
    std::vector<uint32_t> addresses; // runtime, ascending, no repeats
    std::string description;         // what it resolved to, for the reply
};

/**
 * @brief Resolve `file:line`, `symbol` or `symbol+offset` to runtime addresses.
 *
 * A line can come to several addresses - inlined into several callers, or split by the
 * optimiser - and every one is returned, so a breakpoint on it stops wherever the line runs.
 * A line with no code moves forward to the next one that has some, and says so; a file the
 * line table does not know, or a symbol the running program has not placed, is an error that
 * says which.
 *
 * Plain numbers are not this function's business: callers try their own address parser for
 * those (see LooksLikeCodeLocation).
 */
CodeLocation ResolveCodeLocation(std::string_view spec, const SourceDebugContext& ctx,
                                 const std::vector<ProgramSymbol>& symbols);

/// True for a spec that is a source location rather than a number: it has a `file:line` colon,
/// or starts with a letter or underscore. (`add` is both a symbol and hex: try the symbol
/// first, and the number when no symbol has that name.)
bool LooksLikeCodeLocation(std::string_view spec);

} // namespace adm::core
