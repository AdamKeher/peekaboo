#pragma once

// Pure, header-only builders for the forked-UAE debugger breakpoint console commands.
//
// Kept free of ImGui / view dependencies (like BlitScreenMapper.h) so the syntax-sensitive
// command strings can be unit-tested against adm_core without linking the executable target.
//
// Conditional / counted PC breakpoints are driven through UAE's native explicit-node command
// `fo <idx> <reg> <oper> <value1> [<mask> [<value2>]] [N<count>] [H<chain>]`
// (instruction_breakpoint() / check_breakpoint_extra() in debug.c). The optional N/H tokens are
// parsed only AFTER the positional mask/value2 reads, so a PC head node that wants N=/H= must
// supply an explicit mask + value2 first — UAE ignores them for a PC-type node (it compares
// value1 == pc directly), but their presence keeps the greedy positional parser from swallowing
// the N/H tokens. The count/chain are read with readint() (decimal); value1/mask are readhex().

#include <cctype>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include <fmt/format.h>

namespace adm::core {

// The left side of a breakpoint condition as UAE's "fo" takes it: a register name, upper-cased,
// or memory (core 1.119.0) in its canonical form "M<8 hex digits>.<B|W|L>". Memory is accepted
// as M<hex>, M$<hex>, [<hex>] or [$<hex>], each with an optional .B, .W or .L - a word when
// unsized, the 68000's default size. nullopt for a memory operand that does not parse.
inline std::optional<std::string> NormalizeConditionOperand(const std::string& text)
{
    std::string t;
    for (char c : text)
        if (!std::isspace(static_cast<unsigned char>(c)))
            t.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
    if (t.empty())
        return std::nullopt;
    const bool bracket = t[0] == '[';
    const bool mprefix = t[0] == 'M' && t.size() > 1 &&
                         (t[1] == '$' || std::isxdigit(static_cast<unsigned char>(t[1])) != 0);
    if (!bracket && !mprefix)
        return t; // a register: UAE's parser judges the name
    size_t i = 1;
    if (i < t.size() && t[i] == '$')
        ++i;
    uint32_t addr = 0;
    size_t digits = 0;
    while (i < t.size() && std::isxdigit(static_cast<unsigned char>(t[i]))) {
        if (++digits > 8)
            return std::nullopt;
        const char c = t[i++];
        addr = (addr << 4) | static_cast<uint32_t>(c >= 'A' ? c - 'A' + 10 : c - '0');
    }
    if (digits == 0)
        return std::nullopt;
    if (bracket) {
        if (i >= t.size() || t[i] != ']')
            return std::nullopt;
        ++i;
    }
    char size = 'W';
    if (i < t.size()) {
        if (t[i] != '.' || i + 2 != t.size() ||
            (t[i + 1] != 'B' && t[i + 1] != 'W' && t[i + 1] != 'L'))
            return std::nullopt;
        size = t[i + 1];
    }
    return fmt::format("M{:08X}.{}", addr, size);
}

// True for NormalizeConditionOperand's memory form.
inline bool IsMemoryConditionOperand(const std::string& canonical)
{
    return canonical.size() == 11 && canonical[0] == 'M' && canonical[9] == '.';
}

// The compare width of a canonical memory operand as a mask: FF, FFFF or FFFFFFFF.
inline uint32_t MemoryOperandWidthMask(const std::string& canonical)
{
    const char s = canonical.empty() ? 'L' : canonical.back();
    return s == 'B' ? 0xFFu : (s == 'W' ? 0xFFFFu : 0xFFFFFFFFu);
}

// Build the bpnode command(s) for a conditional and/or counted PC breakpoint.
//
//  addr8       : normalised 8-hex-digit PC address (e.g. "00FC00A0").
//  bpSlot      : bpnode index for the PC head node (0..BREAKPOINT_TOTAL-1).
//  condEnabled : attach a register-compare condition (chained node).
//  condReg     : UAE register token (D0..D7, A0..A7, PC, SR, USP, ...).
//  condOper    : UAE operator token (==, !=, <, >, <=, >=).
//  condValue   : compared value (hex).
//  condMask    : AND-mask applied before compare, i.e. (reg & mask) <oper> value.
//  condSlot    : bpnode index for the chained condition node (used iff condEnabled).
//  ignoreCount : skip this many hits before breaking (UAE N=, 0 = break immediately).
//
// Returns the commands in apply order: condition node first (so the chain target exists), then
// the chained PC head node. Returns an empty vector when no explicit node is needed (caller
// should fall back to the plain "f <addr>" toggle in that case).
inline std::vector<std::string>
BuildSmartBreakpointAddCommands(const std::string& addr8, int bpSlot, bool condEnabled,
                                const std::string& condReg, const std::string& condOper,
                                uint32_t condValue, uint32_t condMask, int condSlot,
                                int ignoreCount)
{
    std::vector<std::string> cmds;
    if (!condEnabled && ignoreCount <= 0)
        return cmds; // plain breakpoint: caller uses "f <addr>"

    if (condEnabled && condSlot >= 0) {
        // A memory operand with no mask of its own compares its own width, so a signed
        // compare reads a word as a word.
        if (IsMemoryConditionOperand(condReg) && condMask == 0xFFFFFFFFu)
            condMask = MemoryOperandWidthMask(condReg);
        // fo <condSlot> <reg> <oper> <value> <mask>
        cmds.push_back(
            fmt::format("fo {} {} {} {:X} {:X}", condSlot, condReg, condOper, condValue, condMask));
    }

    // fo <bpSlot> PC == <addr> <mask=FFFFFFFF> <value2=0> [N<count>] [H<condSlot>]
    std::string head = fmt::format("fo {} PC == {} FFFFFFFF 0", bpSlot, addr8);
    if (ignoreCount > 0)
        head += fmt::format(" N{}", ignoreCount);
    if (condEnabled && condSlot >= 0)
        head += fmt::format(" H{}", condSlot);
    cmds.push_back(std::move(head));
    return cmds;
}

// The same for ANY PC breakpoint, a plain one included: always at least the PC head node, in
// `bpSlot`. The Breakpoints window sets every PC breakpoint this way rather than with UAE's
// "f <addr>", which is a toggle - it removes the first enabled node of ANY kind whose value
// equals the address, takes the lowest free slot (one the host may have handed to a disabled
// smart breakpoint), and zeroes trace_mode as a side effect, so other breakpoints stop being
// checked until the next re-arm.
inline std::vector<std::string>
BuildPcBreakpointAddCommands(const std::string& addr8, int bpSlot, bool condEnabled,
                             const std::string& condReg, const std::string& condOper,
                             uint32_t condValue, uint32_t condMask, int condSlot, int ignoreCount)
{
    if (condEnabled || ignoreCount > 0)
        return BuildSmartBreakpointAddCommands(addr8, bpSlot, condEnabled, condReg, condOper,
                                               condValue, condMask, condSlot, ignoreCount);
    return {fmt::format("fo {} PC == {} FFFFFFFF 0", bpSlot, addr8)};
}

// Build the bpnode removal command(s) for a smart PC breakpoint: `fr <idx>` disables a node.
// Removes the chained condition node (if any) and the PC head node.
inline std::vector<std::string> BuildSmartBreakpointRemoveCommands(int bpSlot, bool condEnabled,
                                                                   int condSlot)
{
    std::vector<std::string> cmds;
    if (condEnabled && condSlot >= 0)
        cmds.push_back(fmt::format("fr {}", condSlot));
    if (bpSlot >= 0)
        cmds.push_back(fmt::format("fr {}", bpSlot));
    return cmds;
}

} // namespace adm::core
