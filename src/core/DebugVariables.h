#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace adm::core {

/// What evaluating a variable needs from the stopped machine: the innermost frame only.
struct VariableFrame
{
    uint32_t linkPc = 0;             // the pc, link-time
    std::array<uint32_t, 16> regs{}; // d0-d7, a0-a7, in DWARF numbering (0-15)
    std::optional<uint32_t> cfa;     // canonical frame address (runtime), from .debug_frame
    /// Read n bytes of emulated memory at a runtime address. False when unmapped.
    std::function<bool(uint32_t addr, uint8_t* out, size_t n)> readMemory;
    /// A link-time data address (DW_OP_addr) -> runtime. Identity when not given.
    std::function<std::optional<uint32_t>(uint32_t linkAddr)> toRuntime;
};

enum class ValueFormat { Natural, Hex, Decimal };

/// The answer to `print <expression>`.
struct VariableValue
{
    bool ok = false;
    std::string error;    // set when !ok
    std::string type;     // the C spelling of its type
    std::string value;    // gdb-style rendering: 5, {x = 1, y = 2}, 0x0001508c "text", ...
    std::string location; // "$0001508C", "d0", "computed", "optimized out"
    std::optional<uint32_t> address; // runtime address, when the object is in memory
};

/// One name visible at a pc.
struct LocalVariable
{
    std::string name;
    std::string type;
    bool parameter = false;
    bool available = true; // has a location at this pc (false: optimized out here)
    std::string scope;     // the (possibly inlined) function it belongs to
};

/**
 * @brief Reads C variables and their types from DWARF 5 .debug_info, and evaluates simple
 *        expressions over them against a stopped machine.
 *
 * The subset the m68k-amiga-elf toolchain emits at -Ofast -flto: concrete DIEs pointing at
 * abstract ones (across units, by DW_FORM_ref_addr) for name and type; locations as exprlocs or
 * .debug_loclists entries; a DWARF expression stack machine for both; frame bases by
 * DW_OP_call_frame_cfa. Types: base, pointer, struct/union (bit fields included), array
 * (several dimensions), enum, typedef, const/volatile/restrict/atomic, function types.
 *
 * The expression language is what a debugger's print needs and no more: a name, then any of
 * `.member`, `->member`, `[index]`, with prefix `*` and `&`, and parentheses. Names resolve
 * innermost scope first (lexical blocks, inlined functions, the function), then globals, then
 * any static variable by that name.
 *
 * Pure: the machine comes in as a VariableFrame, so this tests without an emulator.
 */
class DebugVariables
{
public:
    bool LoadFromElf(const std::string& path);
    bool LoadFromElf(std::span<const uint8_t> data);
    void Clear();
    [[nodiscard]] bool IsLoaded() const { return !m_dies.empty(); }
    [[nodiscard]] size_t DieCount() const { return m_dies.size(); }
    [[nodiscard]] size_t GlobalCount() const { return m_globals.size(); }

    /// Variables and parameters in scope at a link-time pc, innermost scope first. A name an
    /// inner scope shadows is listed once, for the inner scope.
    [[nodiscard]] std::vector<LocalVariable> LocalsAt(uint32_t linkPc) const;

    /// The innermost function (inlined or not) covering a link-time pc; empty when none.
    [[nodiscard]] std::string FunctionAt(uint32_t linkPc) const;

    /// Every global and static variable name, sorted.
    [[nodiscard]] std::vector<std::string> GlobalNames() const;

    [[nodiscard]] VariableValue Evaluate(std::string_view expression, const VariableFrame& frame,
                                         ValueFormat format = ValueFormat::Natural) const;

    static constexpr uint32_t kNone = 0xFFFFFFFFu;

    // Internal representation, public so the .cpp's helpers can name it.
    struct Unit
    {
        uint32_t offset = 0;
        uint32_t lowPc = 0;
        uint32_t loclistsBase = 0;
        uint32_t addrSize = 4;
    };

    enum class LocKind : uint8_t { None, Expr, LocList, LocListIndex, Const, ConstBlock };

    struct Die
    {
        uint32_t offset = 0;
        uint32_t end = 0; // index one past this DIE's last descendant
        uint32_t parent = kNone;
        uint32_t unit = 0;
        uint16_t tag = 0;
        bool declaration = false;
        bool external = false;
        std::string name;
        uint32_t type = kNone;   // DIE index once resolved (an offset while parsing)
        uint32_t origin = kNone; // abstract_origin or specification, likewise
        uint32_t byteSize = 0;
        bool haveByteSize = false;
        uint32_t encoding = 0;
        LocKind locKind = LocKind::None;
        std::span<const uint8_t> expr; // exprloc location, or a const_value block
        uint64_t locValue = 0;         // loclist offset / index, or const_value
        std::span<const uint8_t> frameBase;
        int64_t memberOffset = 0;
        uint32_t bitSize = 0;
        uint32_t dataBitOffset = 0;
        int64_t upperBound = -1;
        int64_t count = -1;
    };

    struct Scope
    {
        uint32_t lo;
        uint32_t hi;
        uint32_t die;
        uint32_t depth;
    };

private:
    [[nodiscard]] std::vector<const Scope*> ScopesAt(uint32_t linkPc) const;

    std::vector<uint8_t> m_elf; // the DIEs' spans point into this
    std::vector<Unit> m_units;
    std::vector<Die> m_dies;
    std::vector<Scope> m_scopes;
    std::unordered_multimap<std::string, uint32_t> m_globals; // name -> variable DIE
    std::span<const uint8_t> m_loclists;
};

} // namespace adm::core
