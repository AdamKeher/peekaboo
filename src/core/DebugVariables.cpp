#include "DebugVariables.h"

#include "DwarfReader.h"

#include <fmt/format.h>

#include <algorithm>
#include <bit>
#include <cctype>
#include <cstring>
#include <fstream>
#include <stdexcept>
#include <unordered_set>

namespace adm::core {

using namespace dwarf;
using Die = DebugVariables::Die;
using Unit = DebugVariables::Unit;
using LocKind = DebugVariables::LocKind;
constexpr uint32_t kNone = DebugVariables::kNone;

namespace {

// DW_ATE_*
constexpr uint32_t kAteBoolean = 0x02;
constexpr uint32_t kAteFloat = 0x04;
constexpr uint32_t kAteSigned = 0x05;
constexpr uint32_t kAteSignedChar = 0x06;
constexpr uint32_t kAteUnsignedChar = 0x08;
constexpr uint32_t kAteUtf = 0x10;

// DW_OP_*
constexpr uint8_t kOpAddr = 0x03;
constexpr uint8_t kOpCallFrameCfa = 0x9c;

constexpr int kMaxOriginHops = 8;
// Type-graph hops (a pointer's target, an array's element, a qualifier's type, an unnamed
// member's struct) before the walk stops: the graph comes from the file and can loop.
constexpr int kMaxTypeDepth = 64;
// A DWARF expression may branch backwards, so one from the file can loop: what it may run, and
// how deep its stack may grow, before it is an error. GCC's take a handful of operations.
constexpr int kMaxExpressionSteps = 10000;
constexpr size_t kMaxExpressionStack = 1024;
// What a client may ask to evaluate (print, evaluate_expression, DAP evaluate): the parser
// recurses once per `(`, `*` or `&`, and a stack overflow is not an exception.
constexpr size_t kMaxExpressionText = 4096;
constexpr int kMaxParseDepth = 64;
constexpr int kMaxDepth = 4;        // nested structs/arrays printed before "{...}"
constexpr size_t kMaxElements = 64; // array elements / struct members printed
constexpr size_t kMaxString = 200;  // chars of a C string printed

bool IsScopeTag(uint32_t tag)
{
    return tag == kTagSubprogram || tag == kTagInlinedSubroutine || tag == kTagLexicalBlock;
}

bool IsFunctionTag(uint32_t tag) { return tag == kTagSubprogram || tag == kTagInlinedSubroutine; }

bool IsQualifierTag(uint32_t tag)
{
    return tag == kTagTypedef || tag == kTagConstType || tag == kTagVolatileType ||
           tag == kTagRestrictType || tag == kTagAtomicType;
}

bool IsCharEncoding(uint32_t enc)
{
    return enc == kAteSignedChar || enc == kAteUnsignedChar || enc == kAteUtf;
}

std::string ResolveName(const std::vector<Die>& dies, uint32_t i)
{
    for (int hop = 0; hop < kMaxOriginHops && i != kNone; ++hop) {
        if (!dies[i].name.empty())
            return dies[i].name;
        i = dies[i].origin;
    }
    return {};
}

uint32_t ResolveType(const std::vector<Die>& dies, uint32_t i)
{
    for (int hop = 0; hop < kMaxOriginHops && i != kNone; ++hop) {
        if (dies[i].type != kNone)
            return dies[i].type;
        i = dies[i].origin;
    }
    return kNone;
}

/// A type as the evaluator sees it: a DIE, plus pointer levels taken with `&` (which have no
/// DIE of their own), plus how many leading dimensions of an array have been indexed away.
struct TypeRef
{
    uint32_t die = kNone;
    int ptr = 0;
    int dim = 0;
};

class EvalError : public std::runtime_error
{
public:
    using std::runtime_error::runtime_error;
};

// The most bytes a value may take when it is held rather than simply in guest memory (in a
// register, a constant, pieces), and the most one read fetches. Sizes come from the file (a
// piece's ULEB, DW_AT_byte_size, array counts), up to 4 GB, and each was allocated whole; no 68k
// value held that way comes near this.
constexpr uint64_t kMaxValueBytes = 64 * 1024;

void CheckValueSize(uint64_t n)
{
    if (n > kMaxValueBytes)
        throw EvalError(fmt::format("a {}-byte value is too large to show", n));
}

uint64_t SaturatingMul(uint64_t a, uint64_t b)
{
    return (a != 0 && b > UINT64_MAX / a) ? UINT64_MAX : a * b;
}

/// Where a value is, once its location has been evaluated.
struct Value
{
    TypeRef type;
    bool inMemory = false;
    uint32_t address = 0;
    std::vector<uint8_t> bytes; // big-endian contents, when !inMemory
    std::string unavailable;    // non-empty: there is no value ("optimized out")
    std::string where;          // the location as shown to the user
};

std::vector<uint8_t> LowBytes(uint64_t v, uint32_t n)
{
    CheckValueSize(n);
    std::vector<uint8_t> out(n, 0);
    for (uint32_t i = 0; i < n && i < 8; ++i)
        out[n - 1 - i] = static_cast<uint8_t>(v >> (8 * i));
    return out;
}

uint64_t BigEndian(const std::vector<uint8_t>& b, size_t off, size_t n)
{
    uint64_t v = 0;
    for (size_t i = 0; i < n && off + i < b.size(); ++i)
        v = (v << 8) | b[off + i];
    return v;
}

/// A DWARF register number (a ULEB) as an int that keeps its meaning: one past INT_MAX is not
/// cut to a negative or to a small number, it stays out of every register's range.
int RegisterNumber(uint64_t r) { return static_cast<int>(std::min<uint64_t>(r, INT32_MAX)); }

/// Why a value in register `reg`, outside d0-a7, cannot be shown. fp0-fp7 are 16-23.
std::string RegisterUnavailable(int reg)
{
    if (reg >= 16 && reg < 24)
        return "held in an FPU register";
    return fmt::format("in register {}, which is not available", reg);
}

std::string RegName(int reg)
{
    if (reg >= 0 && reg < 8)
        return fmt::format("d{}", reg);
    if (reg >= 8 && reg < 16)
        return fmt::format("a{}", reg - 8);
    return fmt::format("r{}", reg);
}

std::string EscapeChar(uint8_t ch, char quote)
{
    switch (ch) {
        case '\n':
            return "\\n";
        case '\t':
            return "\\t";
        case '\r':
            return "\\r";
        case 0:
            return "\\000";
        case '\\':
            return "\\\\";
        default:
            break;
    }
    if (ch == static_cast<uint8_t>(quote))
        return std::string("\\") + quote;
    if (ch >= 0x20 && ch < 0x7f)
        return std::string(1, static_cast<char>(ch));
    return fmt::format("\\{:03o}", ch);
}

/// The expression at a pc in a location list, or nullopt when the list has none there.
std::optional<std::span<const uint8_t>> FindLocation(std::span<const uint8_t> loclists,
                                                     const Die& d, const Unit& u, uint32_t pc)
{
    if (loclists.empty())
        return std::nullopt;
    size_t off = static_cast<size_t>(d.locValue);
    if (d.locKind == LocKind::LocListIndex) {
        // The index is a ULEB from the file: bound it before `* 4`, which wraps for one of 2^62
        // and up and would read another list's entry.
        if (u.loclistsBase > loclists.size() ||
            d.locValue >= (loclists.size() - u.loclistsBase) / 4)
            return std::nullopt;
        Cursor t(loclists, u.loclistsBase + static_cast<size_t>(d.locValue) * 4, loclists.size());
        off = u.loclistsBase + t.U32();
        if (!t.Ok())
            return std::nullopt;
    }
    Cursor c(loclists, off, loclists.size());
    uint32_t base = u.lowPc;
    std::optional<std::span<const uint8_t>> fallback;
    for (int guard = 0; guard < 100000 && c.Ok(); ++guard) {
        const uint8_t kind = c.U8();
        auto counted = [&c]() { return c.Bytes(static_cast<size_t>(c.Uleb())); };
        switch (kind) {
            case 0x00: // end_of_list
                return fallback;
            case 0x01: // base_addressx: needs .debug_addr, which this toolchain does not emit
                c.Uleb();
                break;
            case 0x02: // startx_endx
            case 0x03: // startx_length
                c.Uleb();
                c.Uleb();
                counted();
                break;
            case 0x04: { // offset_pair
                const uint64_t s = c.Uleb();
                const uint64_t e = c.Uleb();
                auto expr = counted();
                if (pc >= base + s && pc < base + e)
                    return expr;
                break;
            }
            case 0x05: // default_location
                fallback = counted();
                break;
            case 0x06: // base_address
                base = c.U32();
                break;
            case 0x07: { // start_end
                const uint32_t s = c.U32();
                const uint32_t e = c.U32();
                auto expr = counted();
                if (pc >= s && pc < e)
                    return expr;
                break;
            }
            case 0x08: { // start_length
                const uint32_t s = c.U32();
                const uint64_t len = c.Uleb();
                auto expr = counted();
                if (pc >= s && pc < s + len)
                    return expr;
                break;
            }
            case 0x09: // DW_LLE_GNU_view_pair
                c.Uleb();
                c.Uleb();
                break;
            default:
                return std::nullopt;
        }
    }
    return std::nullopt;
}

bool HasLocationAt(std::span<const uint8_t> loclists, const std::vector<Unit>& units, const Die& d,
                   uint32_t pc)
{
    switch (d.locKind) {
        case LocKind::None:
            return false;
        case LocKind::LocList:
        case LocKind::LocListIndex:
            return FindLocation(loclists, d, units[d.unit], pc).has_value();
        default:
            return true;
    }
}

// --- types -----------------------------------------------------------------------------

uint32_t Strip(const std::vector<Die>& dies, uint32_t die)
{
    for (int hop = 0; hop < 32 && die != kNone && IsQualifierTag(dies[die].tag); ++hop)
        die = dies[die].type;
    return die;
}

std::vector<int64_t> Dims(const std::vector<Die>& dies, uint32_t arrayDie)
{
    std::vector<int64_t> dims;
    for (uint32_t j = arrayDie + 1; j < dies[arrayDie].end; j = dies[j].end) {
        if (dies[j].tag != kTagSubrangeType)
            continue;
        const Die& s = dies[j];
        dims.push_back(s.count >= 0 ? s.count : (s.upperBound >= 0 ? s.upperBound + 1 : 0));
    }
    return dims;
}

uint32_t SizeOf(const std::vector<Die>& dies, TypeRef t, int depth = 0)
{
    if (t.ptr > 0)
        return 4;
    const uint32_t die = Strip(dies, t.die);
    if (die == kNone || depth > kMaxTypeDepth)
        return 0;
    const Die& d = dies[die];
    switch (d.tag) {
        case kTagPointerType:
        case kTagReferenceType:
            return d.haveByteSize ? d.byteSize : 4;
        case kTagArrayType: {
            // Saturating, not wrapping: a product past 4 GB that wrapped to a small size passed
            // every size check after it.
            const auto dims = Dims(dies, die);
            uint64_t n = 1;
            for (size_t i = static_cast<size_t>(t.dim); i < dims.size(); ++i)
                n = SaturatingMul(n, static_cast<uint64_t>(std::max<int64_t>(dims[i], 0)));
            n = SaturatingMul(n, SizeOf(dies, TypeRef{d.type}, depth + 1));
            return static_cast<uint32_t>(std::min<uint64_t>(n, UINT32_MAX));
        }
        default:
            return d.byteSize;
    }
}

std::string TypeName(const std::vector<Die>& dies, TypeRef t, int depth = 0);

/// "T *", except that a pointer to an array is spelled "T (*)[N]".
std::string PointerTo(const std::vector<Die>& dies, TypeRef target, int depth)
{
    const uint32_t to = Strip(dies, target.die);
    if (target.ptr == 0 && to != kNone && dies[to].tag == kTagArrayType) {
        std::string s = TypeName(dies, TypeRef{dies[to].type}, depth + 1) + " (*)";
        const auto dims = Dims(dies, to);
        for (size_t i = static_cast<size_t>(target.dim); i < dims.size(); ++i)
            s += dims[i] > 0 ? fmt::format("[{}]", dims[i]) : std::string("[]");
        return s;
    }
    if (target.ptr == 0 && to != kNone && dies[to].tag == kTagSubroutineType)
        return TypeName(dies, TypeRef{dies[to].type}, depth + 1) + " (*)()";
    std::string s = TypeName(dies, target, depth + 1);
    return s.ends_with('*') ? s + "*" : s + " *";
}

std::string TypeName(const std::vector<Die>& dies, TypeRef t, int depth)
{
    if (depth > kMaxTypeDepth)
        return "?";
    if (t.ptr > 0)
        return PointerTo(dies, TypeRef{t.die, t.ptr - 1, t.dim}, depth);
    if (t.die == kNone)
        return "void";
    const Die& d = dies[t.die];
    auto target = [&]() { return TypeName(dies, TypeRef{d.type}, depth + 1); };
    switch (d.tag) {
        case kTagBaseType:
        case kTagTypedef:
            return d.name.empty() ? "?" : d.name;
        case kTagStructureType:
            return "struct " + (d.name.empty() ? std::string("{...}") : d.name);
        case kTagUnionType:
            return "union " + (d.name.empty() ? std::string("{...}") : d.name);
        case kTagEnumerationType:
            return "enum " + (d.name.empty() ? std::string("{...}") : d.name);
        case kTagPointerType:
        case kTagReferenceType:
            return PointerTo(dies, TypeRef{d.type}, depth);
        case kTagConstType:
        case kTagVolatileType:
        case kTagRestrictType:
        case kTagAtomicType: {
            const char* q = d.tag == kTagConstType      ? "const"
                            : d.tag == kTagVolatileType ? "volatile"
                            : d.tag == kTagRestrictType ? "restrict"
                                                        : "_Atomic";
            const uint32_t to = Strip(dies, d.type);
            if (to != kNone && dies[to].tag == kTagPointerType)
                return target() + " " + q;
            // C qualifies an array's elements, and GCC says so on the element type too.
            if (to != kNone && dies[to].tag == kTagArrayType)
                return target();
            return std::string(q) + " " + target();
        }
        case kTagArrayType: {
            std::string s = target() + " ";
            const auto dims = Dims(dies, t.die);
            for (size_t i = static_cast<size_t>(t.dim); i < dims.size(); ++i)
                s += dims[i] > 0 ? fmt::format("[{}]", dims[i]) : std::string("[]");
            return s;
        }
        case kTagSubroutineType:
            return target() + " ()";
        default:
            return d.name.empty() ? "?" : d.name;
    }
}

// --- the evaluator ---------------------------------------------------------------------

class Evaluator
{
public:
    Evaluator(const std::vector<Die>& dies, const std::vector<Unit>& units,
              std::span<const uint8_t> loclists,
              const std::unordered_multimap<std::string, uint32_t>& globals,
              std::vector<const DebugVariables::Scope*> scopes, const VariableFrame& frame,
              ValueFormat format)
        : m_dies(dies), m_units(units), m_loclists(loclists), m_globals(globals),
          m_scopes(std::move(scopes)), m_frame(frame), m_format(format)
    {
    }

    VariableValue Run(std::string_view text)
    {
        VariableValue out;
        try {
            if (text.size() > kMaxExpressionText)
                throw EvalError(fmt::format("expression too long ({} characters, at most {})",
                                            text.size(), kMaxExpressionText));
            m_text = text;
            m_pos = 0;
            m_parseDepth = 0;
            Value v = ParseUnary();
            SkipSpace();
            if (m_pos < m_text.size())
                throw EvalError(fmt::format("unexpected \"{}\"", m_text.substr(m_pos)));
            out.type = TypeName(m_dies, v.type);
            out.value = Format(v, 0);
            out.location = v.unavailable.empty() ? v.where : "optimized out";
            if (v.inMemory && v.unavailable.empty())
                out.address = v.address;
            out.ok = true;
        } catch (const EvalError& e) {
            out.ok = false;
            out.error = e.what();
        }
        return out;
    }

private:
    // --- the expression language ---

    void SkipSpace()
    {
        while (m_pos < m_text.size() && std::isspace(static_cast<unsigned char>(m_text[m_pos])))
            ++m_pos;
    }
    bool Accept(std::string_view tok)
    {
        SkipSpace();
        if (m_text.substr(m_pos, tok.size()) == tok) {
            m_pos += tok.size();
            return true;
        }
        return false;
    }
    std::string Identifier()
    {
        SkipSpace();
        const size_t start = m_pos;
        while (m_pos < m_text.size() &&
               (std::isalnum(static_cast<unsigned char>(m_text[m_pos])) || m_text[m_pos] == '_'))
            ++m_pos;
        if (m_pos == start || std::isdigit(static_cast<unsigned char>(m_text[start])))
            throw EvalError(m_pos < m_text.size()
                                ? fmt::format("expected a name at \"{}\"", m_text.substr(start))
                                : std::string("expected a name"));
        return std::string(m_text.substr(start, m_pos - start));
    }
    int64_t Number()
    {
        SkipSpace();
        bool neg = Accept("-");
        SkipSpace();
        int base = 10;
        if (Accept("$")) {
            base = 16;
        } else if (m_text.substr(m_pos, 2) == "0x" || m_text.substr(m_pos, 2) == "0X") {
            m_pos += 2;
            base = 16;
        }
        const size_t start = m_pos;
        int64_t v = 0;
        while (m_pos < m_text.size() && std::isxdigit(static_cast<unsigned char>(m_text[m_pos]))) {
            const char ch =
                static_cast<char>(std::tolower(static_cast<unsigned char>(m_text[m_pos])));
            const int digit =
                std::isdigit(static_cast<unsigned char>(ch)) ? ch - '0' : ch - 'a' + 10;
            if (digit >= base)
                break;
            if (v > (INT64_MAX - digit) / base)
                throw EvalError("number too large");
            v = v * base + digit;
            ++m_pos;
        }
        if (m_pos == start)
            throw EvalError("expected a number");
        return neg ? -v : v;
    }

    Value ParseUnary()
    {
        if (++m_parseDepth > kMaxParseDepth)
            throw EvalError("expression nested too deeply");
        struct Leave
        {
            int& depth;
            ~Leave() { --depth; }
        } leave{m_parseDepth};
        if (Accept("*"))
            return Deref(ParseUnary());
        if (Accept("&"))
            return AddressOf(ParseUnary());
        return ParsePostfix();
    }

    Value ParsePostfix()
    {
        Value v;
        if (Accept("(")) {
            v = ParseUnary();
            if (!Accept(")"))
                throw EvalError("expected \")\"");
        } else {
            v = Lookup(Identifier());
        }
        for (;;) {
            if (Accept("->")) {
                v = Member(Deref(v), Identifier());
            } else if (Accept(".")) {
                v = Member(v, Identifier());
            } else if (Accept("[")) {
                const int64_t index = Number();
                if (!Accept("]"))
                    throw EvalError("expected \"]\"");
                v = Index(v, index);
            } else {
                return v;
            }
        }
    }

    // --- names and locations ---

    Value Lookup(const std::string& name)
    {
        for (const DebugVariables::Scope* s : m_scopes) {
            for (uint32_t j = s->die + 1; j < m_dies[s->die].end; j = m_dies[j].end) {
                const Die& d = m_dies[j];
                if ((d.tag == kTagVariable || d.tag == kTagFormalParameter) &&
                    ResolveName(m_dies, j) == name)
                    return Locate(j);
            }
        }
        // A global (its parent is the unit) before a function's static of the same name.
        uint32_t best = kNone;
        auto [lo, hi] = m_globals.equal_range(name);
        for (auto it = lo; it != hi; ++it) {
            const uint32_t p = m_dies[it->second].parent;
            const bool atUnit = p == kNone || m_dies[p].tag == kTagCompileUnit;
            if (best == kNone || atUnit)
                best = it->second;
            if (atUnit)
                break;
        }
        if (best == kNone)
            throw EvalError(fmt::format("no symbol \"{}\" in the current context", name));
        return Locate(best);
    }

    Value Locate(uint32_t var)
    {
        const Die& d = m_dies[var];
        Value v;
        v.type = TypeRef{ResolveType(m_dies, var)};
        const uint32_t size = SizeOf(m_dies, v.type);
        switch (d.locKind) {
            case LocKind::None:
                v.unavailable = "optimized out";
                return v;
            case LocKind::Const:
                v.bytes = LowBytes(d.locValue, size);
                v.where = "constant";
                return v;
            case LocKind::ConstBlock:
                CheckValueSize(size);
                v.bytes.assign(d.expr.begin(), d.expr.end());
                v.bytes.resize(size, 0);
                v.where = "constant";
                return v;
            case LocKind::Expr:
                return FromExpression(d.expr, v.type, size);
            case LocKind::LocList:
            case LocKind::LocListIndex: {
                auto expr = FindLocation(m_loclists, d, m_units[d.unit], m_frame.linkPc);
                if (!expr || expr->empty()) {
                    v.unavailable = "optimized out";
                    return v;
                }
                return FromExpression(*expr, v.type, size);
            }
        }
        return v;
    }

    std::optional<uint32_t> FrameBase()
    {
        // The innermost real function's frame base; an inlined body's variables use their
        // host function's.
        for (const DebugVariables::Scope* s : m_scopes) {
            const Die& d = m_dies[s->die];
            if (d.tag != kTagSubprogram || d.frameBase.empty())
                continue;
            if (d.frameBase.size() == 1 && d.frameBase[0] == kOpCallFrameCfa)
                return m_frame.cfa;
            if (m_inFrameBase)
                return std::nullopt;
            m_inFrameBase = true;
            Evaluated e = Evaluate(d.frameBase);
            m_inFrameBase = false;
            if (e.kind == Evaluated::Kind::Memory || e.kind == Evaluated::Kind::Value)
                return e.value;
            if (e.kind == Evaluated::Kind::Register && e.reg >= 0 && e.reg < 16)
                return m_frame.regs[static_cast<size_t>(e.reg)];
            return std::nullopt;
        }
        return std::nullopt;
    }

    struct Evaluated
    {
        enum class Kind { Memory, Register, Value, Bytes, Unavailable } kind = Kind::Unavailable;
        uint32_t value = 0;
        int reg = -1;
        std::vector<uint8_t> bytes;
        std::string why;
    };

    uint32_t ReadU(uint32_t addr, uint32_t n)
    {
        uint8_t buf[4] = {};
        if (n == 0 || n > 4 || !m_frame.readMemory || !m_frame.readMemory(addr, buf, n))
            throw EvalError(fmt::format("cannot read memory at ${:08X}", addr));
        uint32_t v = 0;
        for (uint32_t i = 0; i < n; ++i)
            v = (v << 8) | buf[i];
        return v;
    }

    Evaluated Evaluate(std::span<const uint8_t> expr)
    {
        Evaluated out;
        std::vector<uint32_t> st;
        std::vector<uint8_t> composite;
        bool pieces = false, isReg = false, isValue = false, isImplicit = false;
        int reg = -1;
        std::vector<uint8_t> implicit;

        auto unavailable = [&](std::string why) {
            out.kind = Evaluated::Kind::Unavailable;
            out.why = std::move(why);
            return out;
        };
        auto pop = [&]() -> uint32_t {
            if (st.empty())
                throw EvalError("malformed DWARF expression (stack underflow)");
            const uint32_t v = st.back();
            st.pop_back();
            return v;
        };
        auto regVal = [&](int r) -> uint32_t {
            if (r < 0 || r >= 16)
                throw EvalError(fmt::format("register {} is not available", r));
            return m_frame.regs[static_cast<size_t>(r)];
        };

        Cursor c(expr, 0, expr.size());
        int steps = 0;
        while (!c.AtEnd() && c.Ok()) {
            if (++steps > kMaxExpressionSteps)
                throw EvalError("DWARF expression too long (does it loop?)");
            if (st.size() > kMaxExpressionStack)
                throw EvalError("DWARF expression stack too deep");
            const uint8_t op = c.U8();
            if (op >= 0x30 && op <= 0x4f) {
                st.push_back(op - 0x30u);
                continue;
            }
            if (op >= 0x50 && op <= 0x6f) {
                isReg = true;
                reg = op - 0x50;
                continue;
            }
            if (op >= 0x70 && op <= 0x8f) {
                const int64_t off = c.Sleb();
                st.push_back(regVal(op - 0x70) + static_cast<uint32_t>(off));
                continue;
            }
            switch (op) {
                case kOpAddr: {
                    const uint32_t link = c.U32();
                    std::optional<uint32_t> rt;
                    if (m_frame.toRuntime)
                        rt = m_frame.toRuntime(link);
                    st.push_back(rt.value_or(link));
                    break;
                }
                case 0x06: // deref
                    st.push_back(ReadU(pop(), 4));
                    break;
                case 0x94: { // deref_size
                    const uint8_t n = c.U8();
                    st.push_back(ReadU(pop(), n));
                    break;
                }
                case 0x08:
                    st.push_back(c.U8());
                    break;
                case 0x09:
                    st.push_back(static_cast<uint32_t>(static_cast<int8_t>(c.U8())));
                    break;
                case 0x0a:
                    st.push_back(c.U16());
                    break;
                case 0x0b:
                    st.push_back(static_cast<uint32_t>(static_cast<int16_t>(c.U16())));
                    break;
                case 0x0c:
                case 0x0d:
                    st.push_back(c.U32());
                    break;
                case 0x0e:
                case 0x0f:
                    st.push_back(static_cast<uint32_t>(c.U64()));
                    break;
                case 0x10:
                    st.push_back(static_cast<uint32_t>(c.Uleb()));
                    break;
                case 0x11:
                    st.push_back(static_cast<uint32_t>(c.Sleb()));
                    break;
                case 0x12: { // dup
                    const uint32_t a = pop();
                    st.push_back(a);
                    st.push_back(a);
                    break;
                }
                case 0x13:
                    pop();
                    break;
                case 0x14: { // over
                    if (st.size() < 2)
                        throw EvalError("malformed DWARF expression");
                    st.push_back(st[st.size() - 2]);
                    break;
                }
                case 0x15: { // pick
                    const uint8_t i = c.U8();
                    if (i >= st.size())
                        throw EvalError("malformed DWARF expression");
                    st.push_back(st[st.size() - 1 - i]);
                    break;
                }
                case 0x16: { // swap
                    const uint32_t a = pop(), b = pop();
                    st.push_back(a);
                    st.push_back(b);
                    break;
                }
                case 0x17: { // rot
                    const uint32_t a = pop(), b = pop(), d = pop();
                    st.push_back(a);
                    st.push_back(d);
                    st.push_back(b);
                    break;
                }
                case 0x19: { // abs
                    const int32_t a = static_cast<int32_t>(pop());
                    st.push_back(static_cast<uint32_t>(a < 0 ? -a : a));
                    break;
                }
                case 0x1f: // neg
                    st.push_back(static_cast<uint32_t>(-static_cast<int32_t>(pop())));
                    break;
                case 0x20: // not
                    st.push_back(~pop());
                    break;
                case 0x23: // plus_uconst
                    st.push_back(pop() + static_cast<uint32_t>(c.Uleb()));
                    break;
                case 0x1a:
                case 0x1b:
                case 0x1c:
                case 0x1d:
                case 0x1e:
                case 0x21:
                case 0x22:
                case 0x24:
                case 0x25:
                case 0x26:
                case 0x27:
                case 0x29:
                case 0x2a:
                case 0x2b:
                case 0x2c:
                case 0x2d:
                case 0x2e: {
                    const uint32_t b = pop(), a = pop();
                    const int32_t sa = static_cast<int32_t>(a), sb = static_cast<int32_t>(b);
                    uint32_t r = 0;
                    switch (op) {
                        case 0x1a:
                            r = a & b;
                            break;
                        case 0x1b:
                            if (sb == 0)
                                throw EvalError("division by zero in a DWARF expression");
                            r = static_cast<uint32_t>(sa / sb);
                            break;
                        case 0x1c:
                            r = a - b;
                            break;
                        case 0x1d:
                            if (b == 0)
                                throw EvalError("division by zero in a DWARF expression");
                            r = a % b;
                            break;
                        case 0x1e:
                            r = a * b;
                            break;
                        case 0x21:
                            r = a | b;
                            break;
                        case 0x22:
                            r = a + b;
                            break;
                        case 0x24:
                            r = b >= 32 ? 0 : a << b;
                            break;
                        case 0x25:
                            r = b >= 32 ? 0 : a >> b;
                            break;
                        case 0x26:
                            r = static_cast<uint32_t>(b >= 32 ? (sa < 0 ? -1 : 0) : sa >> b);
                            break;
                        case 0x27:
                            r = a ^ b;
                            break;
                        case 0x29:
                            r = sa == sb;
                            break;
                        case 0x2a:
                            r = sa >= sb;
                            break;
                        case 0x2b:
                            r = sa > sb;
                            break;
                        case 0x2c:
                            r = sa <= sb;
                            break;
                        case 0x2d:
                            r = sa < sb;
                            break;
                        case 0x2e:
                            r = sa != sb;
                            break;
                        default:
                            break;
                    }
                    st.push_back(r);
                    break;
                }
                case 0x28: { // bra
                    const int16_t off = static_cast<int16_t>(c.U16());
                    if (pop() != 0)
                        c.Seek(static_cast<size_t>(static_cast<int64_t>(c.Pos()) + off));
                    break;
                }
                case 0x2f: { // skip
                    const int16_t off = static_cast<int16_t>(c.U16());
                    c.Seek(static_cast<size_t>(static_cast<int64_t>(c.Pos()) + off));
                    break;
                }
                case 0x90: // regx
                    isReg = true;
                    reg = RegisterNumber(c.Uleb());
                    break;
                case 0x91: { // fbreg
                    const int64_t off = c.Sleb();
                    const std::optional<uint32_t> fb = FrameBase();
                    if (!fb)
                        return unavailable("no frame base here");
                    st.push_back(*fb + static_cast<uint32_t>(off));
                    break;
                }
                case 0x92: { // bregx
                    const int r = RegisterNumber(c.Uleb());
                    const int64_t off = c.Sleb();
                    st.push_back(regVal(r) + static_cast<uint32_t>(off));
                    break;
                }
                case 0x93: { // piece
                    const uint64_t size = c.Uleb();
                    CheckValueSize(size);
                    CheckValueSize(composite.size() + size);
                    const uint32_t n = static_cast<uint32_t>(size);
                    pieces = true;
                    if (isReg) {
                        if (reg < 0 || reg >= 16)
                            return unavailable(RegisterUnavailable(reg));
                        auto b = LowBytes(regVal(reg), n);
                        composite.insert(composite.end(), b.begin(), b.end());
                    } else if (isValue && !st.empty()) {
                        auto b = LowBytes(st.back(), n);
                        composite.insert(composite.end(), b.begin(), b.end());
                    } else if (isImplicit) {
                        implicit.resize(n, 0);
                        composite.insert(composite.end(), implicit.begin(), implicit.end());
                    } else if (!st.empty()) {
                        std::vector<uint8_t> b(n, 0);
                        if (!m_frame.readMemory || !m_frame.readMemory(st.back(), b.data(), n))
                            throw EvalError(
                                fmt::format("cannot read memory at ${:08X}", st.back()));
                        composite.insert(composite.end(), b.begin(), b.end());
                    } else {
                        composite.insert(composite.end(), n, 0); // this piece was optimized out
                    }
                    st.clear();
                    isReg = isValue = isImplicit = false;
                    break;
                }
                case 0x96: // nop
                    break;
                case kOpCallFrameCfa:
                    if (!m_frame.cfa)
                        return unavailable("no call-frame information here");
                    st.push_back(*m_frame.cfa);
                    break;
                case 0x9e: { // implicit_value
                    auto b = c.Bytes(static_cast<size_t>(c.Uleb()));
                    implicit.assign(b.begin(), b.end());
                    isImplicit = true;
                    break;
                }
                case 0x9f: // stack_value
                    isValue = true;
                    break;
                case 0xa8: // convert
                case 0xa9: // reinterpret
                    c.Uleb();
                    break;
                case 0xa3: // entry_value
                case 0xf3: // GNU_entry_value
                    return unavailable("optimized out");
                case 0xa0: // implicit_pointer
                case 0xf2: // GNU_implicit_pointer
                    return unavailable("optimized out (implicit pointer)");
                default:
                    return unavailable(fmt::format("unsupported DWARF operation 0x{:02x}", op));
            }
        }
        if (!c.Ok())
            throw EvalError("malformed DWARF expression");

        if (pieces) {
            out.kind = Evaluated::Kind::Bytes;
            out.bytes = std::move(composite);
        } else if (isImplicit) {
            out.kind = Evaluated::Kind::Bytes;
            out.bytes = std::move(implicit);
        } else if (isReg) {
            out.kind = Evaluated::Kind::Register;
            out.reg = reg;
        } else if (st.empty()) {
            return unavailable("optimized out");
        } else {
            out.kind = isValue ? Evaluated::Kind::Value : Evaluated::Kind::Memory;
            out.value = st.back();
        }
        return out;
    }

    Value FromExpression(std::span<const uint8_t> expr, TypeRef type, uint32_t size)
    {
        Value v;
        v.type = type;
        Evaluated e = Evaluate(expr);
        switch (e.kind) {
            case Evaluated::Kind::Memory:
                v.inMemory = true;
                v.address = e.value;
                v.where = fmt::format("${:08X}", e.value);
                break;
            case Evaluated::Kind::Register:
                if (e.reg < 0 || e.reg >= 16) {
                    v.unavailable = RegisterUnavailable(e.reg);
                    break;
                }
                v.bytes = LowBytes(m_frame.regs[static_cast<size_t>(e.reg)], size);
                v.where = RegName(e.reg);
                break;
            case Evaluated::Kind::Value:
                v.bytes = LowBytes(e.value, size);
                v.where = "computed";
                break;
            case Evaluated::Kind::Bytes:
                CheckValueSize(size);
                v.bytes = std::move(e.bytes);
                v.bytes.resize(size, 0);
                v.where = "computed";
                break;
            case Evaluated::Kind::Unavailable:
                v.unavailable = e.why.empty() ? "optimized out" : e.why;
                break;
        }
        return v;
    }

    // --- operators ---

    std::vector<uint8_t> Read(const Value& v, uint32_t offset, uint32_t n)
    {
        if (!v.unavailable.empty())
            throw EvalError("value is " + v.unavailable);
        CheckValueSize(n);
        if (!v.inMemory) {
            std::vector<uint8_t> out(n, 0);
            for (uint32_t i = 0; i < n && offset + i < v.bytes.size(); ++i)
                out[i] = v.bytes[offset + i];
            return out;
        }
        std::vector<uint8_t> out(n, 0);
        if (n > 0 &&
            (!m_frame.readMemory || !m_frame.readMemory(v.address + offset, out.data(), n)))
            throw EvalError(fmt::format("cannot read memory at ${:08X}", v.address + offset));
        return out;
    }

    /// The part of `v` at `offset`, of type `t`.
    Value Slice(const Value& v, uint32_t offset, TypeRef t)
    {
        Value out;
        out.type = t;
        out.unavailable = v.unavailable;
        if (v.inMemory) {
            out.inMemory = true;
            out.address = v.address + offset;
            out.where = fmt::format("${:08X}", out.address);
        } else {
            const uint32_t n = SizeOf(m_dies, t);
            CheckValueSize(n);
            out.bytes.assign(n, 0);
            for (uint32_t i = 0; i < n && offset + i < v.bytes.size(); ++i)
                out.bytes[i] = v.bytes[offset + i];
            out.where = v.where;
        }
        return out;
    }

    Value Deref(const Value& v)
    {
        TypeRef target;
        const uint32_t die = Strip(m_dies, v.type.die);
        if (v.type.ptr > 0) {
            target = TypeRef{v.type.die, v.type.ptr - 1, v.type.dim};
        } else if (die != kNone &&
                   (m_dies[die].tag == kTagPointerType || m_dies[die].tag == kTagReferenceType)) {
            target = TypeRef{m_dies[die].type};
        } else if (die != kNone && m_dies[die].tag == kTagArrayType) {
            return Index(v, 0);
        } else {
            throw EvalError("attempt to take contents of a non-pointer value");
        }
        if (Strip(m_dies, target.die) == kNone && target.ptr == 0)
            throw EvalError("attempt to take contents of a void pointer");
        const auto b = Read(v, 0, 4);
        Value out;
        out.type = target;
        out.inMemory = true;
        out.address = static_cast<uint32_t>(BigEndian(b, 0, 4));
        out.where = fmt::format("${:08X}", out.address);
        return out;
    }

    Value AddressOf(const Value& v)
    {
        if (!v.unavailable.empty())
            throw EvalError("value is " + v.unavailable);
        if (!v.inMemory)
            throw EvalError(fmt::format("cannot take the address of a value in {}", v.where));
        Value out;
        out.type = TypeRef{v.type.die, v.type.ptr + 1, v.type.dim};
        out.bytes = LowBytes(v.address, 4);
        out.where = "computed";
        return out;
    }

    Value Index(const Value& v, int64_t index)
    {
        const uint32_t die = Strip(m_dies, v.type.die);
        if (v.type.ptr == 0 && die != kNone && m_dies[die].tag == kTagArrayType) {
            const auto dims = Dims(m_dies, die);
            const size_t dim = static_cast<size_t>(v.type.dim);
            if (dim >= dims.size())
                throw EvalError("too many subscripts");
            if (dims[dim] > 0 && (index < 0 || index >= dims[dim]))
                throw EvalError(fmt::format("index {} is outside [0, {})", index, dims[dim]));
            TypeRef element = dim + 1 < dims.size() ? TypeRef{die, 0, static_cast<int>(dim + 1)}
                                                    : TypeRef{m_dies[die].type};
            const uint32_t stride = SizeOf(m_dies, element);
            // In uint64: the index is the client's, and a signed product can overflow. The
            // offset wraps at 32 bits, as the 68k's address does.
            return Slice(v, static_cast<uint32_t>(static_cast<uint64_t>(index) * stride), element);
        }
        // A pointer: index from where it points.
        Value base = Deref(v);
        const uint32_t stride = std::max<uint32_t>(SizeOf(m_dies, base.type), 1);
        base.address += static_cast<uint32_t>(static_cast<uint64_t>(index) * stride);
        base.where = fmt::format("${:08X}", base.address);
        return base;
    }

    /// The member DIE called `name` in a struct/union, looking inside anonymous members too.
    bool FindMember(uint32_t record, const std::string& name, uint32_t& outMember,
                    int64_t& outOffset, int depth = 0)
    {
        if (depth > kMaxTypeDepth)
            return false;
        for (uint32_t j = record + 1; j < m_dies[record].end; j = m_dies[j].end) {
            const Die& m = m_dies[j];
            if (m.tag != kTagMember)
                continue;
            if (m.name == name) {
                outMember = j;
                outOffset = m.memberOffset;
                return true;
            }
            if (m.name.empty()) {
                const uint32_t inner = Strip(m_dies, m.type);
                if (inner != kNone && (m_dies[inner].tag == kTagStructureType ||
                                       m_dies[inner].tag == kTagUnionType)) {
                    int64_t innerOffset = 0;
                    if (FindMember(inner, name, outMember, innerOffset, depth + 1)) {
                        outOffset = m.memberOffset + innerOffset;
                        return true;
                    }
                }
            }
        }
        return false;
    }

    Value Member(const Value& v, const std::string& name)
    {
        const uint32_t die = Strip(m_dies, v.type.die);
        if (v.type.ptr > 0 || die == kNone ||
            (m_dies[die].tag != kTagStructureType && m_dies[die].tag != kTagUnionType)) {
            if (v.type.ptr > 0 || (die != kNone && m_dies[die].tag == kTagPointerType))
                throw EvalError(fmt::format("it is a pointer: use \"->{}\"", name));
            throw EvalError(fmt::format("\"{}\" is not a member: not a struct or union", name));
        }
        uint32_t member = kNone;
        int64_t offset = 0;
        if (!FindMember(die, name, member, offset))
            throw EvalError(fmt::format("there is no member named {}", name));
        return MemberValue(v, member, offset);
    }

    Value MemberValue(const Value& record, uint32_t member, int64_t offset)
    {
        const Die& m = m_dies[member];
        const TypeRef t{m.type};
        if (m.bitSize == 0)
            return Slice(record, static_cast<uint32_t>(offset), t);
        // A bit field: big-endian bit numbering from the start of the record.
        const uint32_t firstByte = m.dataBitOffset / 8;
        const uint32_t lastByte = (m.dataBitOffset + m.bitSize - 1) / 8;
        const uint32_t n = lastByte - firstByte + 1;
        Value out;
        out.type = t;
        out.where = "bit field";
        if (!record.unavailable.empty() || n > 8) {
            out.unavailable = record.unavailable.empty() ? "unreadable" : record.unavailable;
            return out;
        }
        const auto bytes = Read(record, firstByte, n);
        uint64_t raw = BigEndian(bytes, 0, n);
        raw >>= (n * 8 - (m.dataBitOffset % 8) - m.bitSize);
        raw &= m.bitSize >= 64 ? ~0ull : ((1ull << m.bitSize) - 1);
        const uint32_t base = Strip(m_dies, m.type);
        const bool isSigned = base != kNone && (m_dies[base].encoding == kAteSigned ||
                                                m_dies[base].encoding == kAteSignedChar);
        if (isSigned && m.bitSize < 64 && (raw >> (m.bitSize - 1)) & 1)
            raw |= ~0ull << m.bitSize;
        out.bytes = LowBytes(raw, SizeOf(m_dies, t));
        return out;
    }

    // --- formatting ---

    std::string ReadCString(uint32_t addr)
    {
        std::string s = "\"";
        uint8_t ch = 0;
        size_t i = 0;
        for (; i < kMaxString; ++i) {
            if (!m_frame.readMemory || !m_frame.readMemory(addr + static_cast<uint32_t>(i), &ch, 1))
                return s + "\" <unreadable>";
            if (ch == 0)
                break;
            s += EscapeChar(ch, '"');
        }
        s += '"';
        if (i == kMaxString)
            s += "...";
        return s;
    }

    std::string FormatInteger(uint64_t raw, uint32_t size, bool isSigned, bool isChar)
    {
        if (m_format == ValueFormat::Hex)
            return fmt::format("0x{:x}", raw & (size >= 8 ? ~0ull : ((1ull << (size * 8)) - 1)));
        int64_t sv = static_cast<int64_t>(raw);
        if (isSigned && size < 8 && ((raw >> (size * 8 - 1)) & 1))
            sv = static_cast<int64_t>(raw | (~0ull << (size * 8)));
        std::string s = isSigned ? fmt::format("{}", sv) : fmt::format("{}", raw);
        if (isChar && m_format == ValueFormat::Natural)
            s += " '" + EscapeChar(static_cast<uint8_t>(raw), '\'') + "'";
        return s;
    }

    std::string Format(const Value& v, int depth)
    {
        if (!v.unavailable.empty())
            return "<" + v.unavailable + ">";
        const TypeRef t = v.type;
        if (t.ptr > 0)
            return FormatPointer(v, TypeRef{t.die, t.ptr - 1, t.dim});
        const uint32_t die = Strip(m_dies, t.die);
        if (die == kNone)
            return "void";
        const Die& d = m_dies[die];
        switch (d.tag) {
            case kTagArrayType:
                return FormatArray(v, die, t.dim, depth);
            case kTagPointerType:
            case kTagReferenceType:
                return FormatPointer(v, TypeRef{d.type});
            case kTagBaseType:
                return FormatBase(v, d);
            case kTagEnumerationType: {
                const uint32_t size = std::max<uint32_t>(d.byteSize, 1);
                const uint64_t raw = BigEndian(Read(v, 0, size), 0, size);
                if (m_format == ValueFormat::Natural) {
                    for (uint32_t j = die + 1; j < d.end; j = m_dies[j].end) {
                        const uint64_t mask = size >= 8 ? ~0ull : ((1ull << (size * 8)) - 1);
                        if (m_dies[j].tag == kTagEnumerator && (m_dies[j].locValue & mask) == raw)
                            return m_dies[j].name;
                    }
                }
                return FormatInteger(raw, size, false, false);
            }
            case kTagStructureType:
            case kTagUnionType:
                return FormatRecord(v, die, depth);
            case kTagSubroutineType:
                return v.inMemory ? fmt::format("{{function}} 0x{:08x}", v.address) : "{function}";
            default:
                return "?";
        }
    }

    std::string FormatBase(const Value& v, const Die& d)
    {
        const uint32_t size = d.byteSize;
        if (size == 0 || size > 8)
            return fmt::format("<{}-byte value>", size);
        const auto bytes = Read(v, 0, size);
        const uint64_t raw = BigEndian(bytes, 0, size);
        switch (d.encoding) {
            case kAteBoolean:
                if (m_format == ValueFormat::Natural)
                    return raw ? "true" : "false";
                return FormatInteger(raw, size, false, false);
            case kAteFloat:
                if (m_format == ValueFormat::Hex)
                    return FormatInteger(raw, size, false, false);
                if (size == 4)
                    return fmt::format("{}", std::bit_cast<float>(static_cast<uint32_t>(raw)));
                if (size == 8)
                    return fmt::format("{}", std::bit_cast<double>(raw));
                return fmt::format("<{}-byte float>", size);
            default: {
                const bool isSigned = d.encoding == kAteSigned || d.encoding == kAteSignedChar;
                return FormatInteger(raw, size, isSigned, IsCharEncoding(d.encoding));
            }
        }
    }

    std::string FormatPointer(const Value& v, TypeRef target)
    {
        const uint32_t p = static_cast<uint32_t>(BigEndian(Read(v, 0, 4), 0, 4));
        std::string s = fmt::format("0x{:08x}", p);
        const uint32_t to = Strip(m_dies, target.die);
        if (target.ptr == 0 && to != kNone && m_dies[to].tag == kTagBaseType &&
            m_dies[to].byteSize == 1 && IsCharEncoding(m_dies[to].encoding) && p != 0 &&
            m_format == ValueFormat::Natural)
            s += " " + ReadCString(p);
        return s;
    }

    std::string FormatRecord(const Value& v, uint32_t die, int depth)
    {
        if (depth >= kMaxDepth)
            return "{...}";
        std::string s = "{";
        size_t count = 0;
        for (uint32_t j = die + 1; j < m_dies[die].end; j = m_dies[j].end) {
            const Die& m = m_dies[j];
            if (m.tag != kTagMember)
                continue;
            if (count == kMaxElements) {
                s += ", ...";
                break;
            }
            if (count++)
                s += ", ";
            std::string text;
            try {
                text = Format(MemberValue(v, j, m.memberOffset), depth + 1);
            } catch (const EvalError& e) {
                text = std::string("<") + e.what() + ">";
            }
            s += m.name.empty() ? text : m.name + " = " + text;
        }
        return s + "}";
    }

    std::string FormatArray(const Value& v, uint32_t die, int dim, int depth)
    {
        const auto dims = Dims(m_dies, die);
        if (static_cast<size_t>(dim) >= dims.size() || dims[static_cast<size_t>(dim)] <= 0)
            return "{}";
        const int64_t n = dims[static_cast<size_t>(dim)];
        const bool last = static_cast<size_t>(dim) + 1 == dims.size();
        const TypeRef element = last ? TypeRef{m_dies[die].type} : TypeRef{die, 0, dim + 1};
        const uint32_t stride = SizeOf(m_dies, element);
        const uint32_t elemDie = Strip(m_dies, element.die);
        if (last && element.ptr == 0 && elemDie != kNone && m_dies[elemDie].tag == kTagBaseType &&
            m_dies[elemDie].byteSize == 1 && IsCharEncoding(m_dies[elemDie].encoding) &&
            m_format == ValueFormat::Natural) {
            const uint32_t len = static_cast<uint32_t>(std::min<int64_t>(n, kMaxString));
            const auto bytes = Read(v, 0, len);
            std::string s = "\"";
            size_t i = 0;
            for (; i < bytes.size() && bytes[i] != 0; ++i)
                s += EscapeChar(bytes[i], '"');
            s += '"';
            if (i == bytes.size() && static_cast<int64_t>(len) < n)
                s += "...";
            return s;
        }
        if (depth >= kMaxDepth)
            return "{...}";
        std::string s = "{";
        const int64_t shown = std::min<int64_t>(n, static_cast<int64_t>(kMaxElements));
        for (int64_t i = 0; i < shown; ++i) {
            if (i)
                s += ", ";
            try {
                s += Format(Slice(v, static_cast<uint32_t>(i * stride), element), depth + 1);
            } catch (const EvalError& e) {
                s += std::string("<") + e.what() + ">";
                break;
            }
        }
        if (shown < n)
            s += ", ...";
        return s + "}";
    }

    const std::vector<Die>& m_dies;
    const std::vector<Unit>& m_units;
    std::span<const uint8_t> m_loclists;
    const std::unordered_multimap<std::string, uint32_t>& m_globals;
    std::vector<const DebugVariables::Scope*> m_scopes;
    const VariableFrame& m_frame;
    ValueFormat m_format;
    std::string_view m_text;
    size_t m_pos = 0;
    int m_parseDepth = 0;
    bool m_inFrameBase = false;
};

} // namespace

bool DebugVariables::LoadFromElf(const std::string& path)
{
    std::ifstream f(path, std::ios::binary);
    if (!f) {
        Clear();
        return false;
    }
    std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(f)),
                               std::istreambuf_iterator<char>());
    return LoadFromElf(bytes);
}

bool DebugVariables::LoadFromElf(std::span<const uint8_t> data)
{
    Clear();
    m_elf.assign(data.begin(), data.end());
    std::unordered_map<std::string, std::span<const uint8_t>> sections;
    if (!FindElfSections(m_elf, sections)) {
        Clear();
        return false;
    }
    auto sec = [&](const char* name) -> std::span<const uint8_t> {
        auto it = sections.find(name);
        return it == sections.end() ? std::span<const uint8_t>{} : it->second;
    };
    const auto info = sec(".debug_info");
    const auto abbrev = sec(".debug_abbrev");
    const auto str = sec(".debug_str");
    const auto lineStr = sec(".debug_line_str");
    const auto rnglists = sec(".debug_rnglists");
    m_loclists = sec(".debug_loclists");
    if (info.empty() || abbrev.empty()) {
        Clear();
        return false;
    }

    struct PendingScope
    {
        uint32_t die;
        uint64_t lowPc = 0, highPc = 0, rangesOff = 0;
        bool haveLow = false, haveHigh = false, highIsOffset = true, haveRanges = false;
    };
    std::vector<PendingScope> pending;
    std::unordered_map<size_t, AbbrevTable> abbrevCache;
    std::unordered_map<uint32_t, uint32_t> byOffset;

    size_t cuStart = 0;
    while (cuStart + 4 <= info.size()) {
        Cursor c(info, cuStart, info.size());
        const uint32_t unitLen = c.U32();
        if (unitLen == 0xFFFFFFFFu || unitLen == 0)
            break;
        const size_t cuEnd = c.Pos() + unitLen;
        if (cuEnd > info.size())
            break;
        const uint16_t version = c.U16();
        const uint8_t unitType = c.U8();
        const uint32_t addrSize = c.U8();
        const uint32_t abbrevOff = c.U32();
        // DW_UT_compile and DW_UT_partial share this header; the others carry more.
        if (version != 5 || (unitType != 1 && unitType != 3)) {
            cuStart = cuEnd;
            continue;
        }
        auto itA = abbrevCache.find(abbrevOff);
        if (itA == abbrevCache.end())
            itA = abbrevCache.emplace(abbrevOff, ParseAbbrev(abbrev, abbrevOff)).first;
        const AbbrevTable& table = itA->second;

        const uint32_t unitIndex = static_cast<uint32_t>(m_units.size());
        Unit unit;
        unit.offset = static_cast<uint32_t>(cuStart);
        unit.addrSize = addrSize;
        m_units.push_back(unit);

        auto ref = [&](uint32_t form, uint64_t num) -> uint32_t {
            if (form == kFormRefAddr)
                return static_cast<uint32_t>(num);
            if (IsUnitRef(form))
                return static_cast<uint32_t>(cuStart + num);
            return kNone;
        };
        // ReadForm has already sign-extended DW_FORM_sdata; the data forms are taken as they are.
        auto constant = [](uint32_t, uint64_t num) { return static_cast<int64_t>(num); };

        std::vector<uint32_t> open;
        while (c.Pos() < cuEnd && c.Ok()) {
            const uint32_t dieOff = static_cast<uint32_t>(c.Pos());
            const uint64_t code = c.Uleb();
            if (code == 0) {
                if (!open.empty()) {
                    m_dies[open.back()].end = static_cast<uint32_t>(m_dies.size());
                    open.pop_back();
                }
                continue;
            }
            auto itD = table.find(code);
            if (itD == table.end())
                break;
            const AbbrevDecl& decl = itD->second;

            Die d;
            d.offset = dieOff;
            d.unit = unitIndex;
            d.tag = static_cast<uint16_t>(decl.tag);
            d.parent = open.empty() ? kNone : open.back();
            PendingScope ps;
            for (const AttrSpec& a : decl.attrs) {
                FormVal fv = ReadForm(c, a.form, addrSize, a.implicitConst, str, lineStr);
                switch (a.attr) {
                    case kAtName:
                        if (fv.haveStr)
                            d.name = std::move(fv.str);
                        break;
                    case kAtType:
                        d.type = ref(a.form, fv.num);
                        break;
                    case kAtAbstractOrigin:
                    case kAtSpecification:
                        d.origin = ref(a.form, fv.num);
                        break;
                    case kAtLocation:
                        if (a.form == kFormExprloc || !fv.block.empty()) {
                            d.locKind = LocKind::Expr;
                            d.expr = fv.block;
                        } else if (a.form == kFormLoclistx) {
                            d.locKind = LocKind::LocListIndex;
                            d.locValue = fv.num;
                        } else {
                            d.locKind = LocKind::LocList;
                            d.locValue = fv.num;
                        }
                        break;
                    case kAtConstValue:
                        if (!fv.block.empty()) {
                            d.locKind = LocKind::ConstBlock;
                            d.expr = fv.block;
                        } else {
                            d.locKind = LocKind::Const;
                            d.locValue = fv.num;
                        }
                        break;
                    case kAtByteSize:
                        d.byteSize = static_cast<uint32_t>(fv.num);
                        d.haveByteSize = true;
                        break;
                    case kAtEncoding:
                        d.encoding = static_cast<uint32_t>(fv.num);
                        break;
                    case kAtLowPc:
                        ps.lowPc = fv.num;
                        ps.haveLow = true;
                        break;
                    case kAtHighPc:
                        ps.highPc = fv.num;
                        ps.haveHigh = true;
                        ps.highIsOffset = a.form != kFormAddr;
                        break;
                    case kAtRanges:
                        if (a.form == kFormSecOffset) {
                            ps.rangesOff = fv.num;
                            ps.haveRanges = true;
                        }
                        break;
                    case kAtFrameBase:
                        d.frameBase = fv.block;
                        break;
                    case kAtDataMemberLocation:
                        if (!fv.block.empty()) {
                            // DW_OP_plus_uconst N, which is all GCC writes here.
                            Cursor e(fv.block, 0, fv.block.size());
                            if (e.U8() == 0x23)
                                d.memberOffset = static_cast<int64_t>(e.Uleb());
                        } else {
                            d.memberOffset = constant(a.form, fv.num);
                        }
                        break;
                    case kAtDataBitOffset:
                        d.dataBitOffset = static_cast<uint32_t>(fv.num);
                        break;
                    case kAtBitSize:
                        d.bitSize = static_cast<uint32_t>(fv.num);
                        break;
                    case kAtUpperBound:
                        if (fv.block.empty())
                            d.upperBound = constant(a.form, fv.num);
                        break;
                    case kAtCount:
                        if (fv.block.empty())
                            d.count = constant(a.form, fv.num);
                        break;
                    case kAtDeclaration:
                        d.declaration = fv.num != 0;
                        break;
                    case kAtExternal:
                        d.external = fv.num != 0;
                        break;
                    case kAtLoclistsBase:
                        m_units[unitIndex].loclistsBase = static_cast<uint32_t>(fv.num);
                        break;
                    default:
                        break;
                }
            }
            if (!c.Ok())
                break;
            if (d.tag == kTagCompileUnit && ps.haveLow)
                m_units[unitIndex].lowPc = static_cast<uint32_t>(ps.lowPc);

            const uint32_t index = static_cast<uint32_t>(m_dies.size());
            byOffset.emplace(dieOff, index);
            d.end = index + 1;
            const bool scope = IsScopeTag(d.tag);
            m_dies.push_back(std::move(d));
            if (scope) {
                ps.die = index;
                pending.push_back(ps);
            }
            if (decl.hasChildren)
                open.push_back(index);
        }
        while (!open.empty()) {
            m_dies[open.back()].end = static_cast<uint32_t>(m_dies.size());
            open.pop_back();
        }
        cuStart = cuEnd;
    }
    if (m_dies.empty()) {
        Clear();
        return false;
    }

    // Offsets to indices.
    auto resolve = [&byOffset](uint32_t off) -> uint32_t {
        if (off == kNone)
            return kNone;
        auto it = byOffset.find(off);
        return it == byOffset.end() ? kNone : it->second;
    };
    for (Die& d : m_dies) {
        d.type = resolve(d.type);
        d.origin = resolve(d.origin);
    }

    // Scopes with their pc ranges.
    for (const PendingScope& ps : pending) {
        std::vector<std::pair<uint32_t, uint32_t>> ranges;
        if (ps.haveLow && ps.haveHigh) {
            const uint64_t hi = ps.highIsOffset ? ps.lowPc + ps.highPc : ps.highPc;
            if (hi > ps.lowPc)
                ranges.emplace_back(static_cast<uint32_t>(ps.lowPc), static_cast<uint32_t>(hi));
        } else if (ps.haveRanges && !rnglists.empty()) {
            ParseRnglist(rnglists, ps.rangesOff, m_units[m_dies[ps.die].unit].lowPc, ranges);
        }
        if (ranges.empty())
            continue;
        uint32_t depth = 0;
        for (uint32_t p = m_dies[ps.die].parent; p != kNone; p = m_dies[p].parent)
            ++depth;
        for (const auto& r : ranges)
            m_scopes.push_back({r.first, r.second, ps.die, depth});
    }
    std::sort(m_scopes.begin(), m_scopes.end(),
              [](const Scope& a, const Scope& b) { return a.lo < b.lo; });

    // Variables with static storage, by name: a fixed address (DW_OP_addr) or a constant.
    for (uint32_t i = 0; i < m_dies.size(); ++i) {
        const Die& d = m_dies[i];
        if (d.tag != kTagVariable)
            continue;
        const bool fixedAddress =
            d.locKind == LocKind::Expr && !d.expr.empty() && d.expr[0] == kOpAddr;
        const bool atUnit = d.parent == kNone || m_dies[d.parent].tag == kTagCompileUnit;
        const bool constant =
            (d.locKind == LocKind::Const || d.locKind == LocKind::ConstBlock) && atUnit;
        if (!fixedAddress && !constant)
            continue;
        std::string name = ResolveName(m_dies, i);
        if (!name.empty())
            m_globals.emplace(std::move(name), i);
    }
    return true;
}

void DebugVariables::Clear()
{
    m_elf.clear();
    m_units.clear();
    m_dies.clear();
    m_scopes.clear();
    m_globals.clear();
    m_loclists = {};
}

std::vector<const DebugVariables::Scope*> DebugVariables::ScopesAt(uint32_t linkPc) const
{
    std::vector<const Scope*> out;
    // Sorted by lo; every scope starting at or before the pc is a candidate.
    auto end = std::upper_bound(m_scopes.begin(), m_scopes.end(), linkPc,
                                [](uint32_t pc, const Scope& s) { return pc < s.lo; });
    std::unordered_set<uint32_t> seen;
    for (auto it = m_scopes.begin(); it != end; ++it) {
        if (linkPc < it->hi && seen.insert(it->die).second)
            out.push_back(&*it);
    }
    std::sort(out.begin(), out.end(),
              [](const Scope* a, const Scope* b) { return a->depth > b->depth; });
    return out;
}

std::string DebugVariables::FunctionAt(uint32_t linkPc) const
{
    for (const Scope* s : ScopesAt(linkPc)) {
        if (IsFunctionTag(m_dies[s->die].tag))
            return ResolveName(m_dies, s->die);
    }
    return {};
}

std::vector<LocalVariable> DebugVariables::LocalsAt(uint32_t linkPc) const
{
    std::vector<LocalVariable> out;
    std::unordered_set<std::string> seen;
    const auto scopes = ScopesAt(linkPc);
    for (size_t k = 0; k < scopes.size(); ++k) {
        const uint32_t s = scopes[k]->die;
        // A lexical block belongs to the function around it.
        std::string scopeName;
        for (size_t f = k; f < scopes.size() && scopeName.empty(); ++f) {
            if (IsFunctionTag(m_dies[scopes[f]->die].tag))
                scopeName = ResolveName(m_dies, scopes[f]->die);
        }
        for (uint32_t j = s + 1; j < m_dies[s].end; j = m_dies[j].end) {
            const Die& d = m_dies[j];
            if (d.tag != kTagVariable && d.tag != kTagFormalParameter)
                continue;
            std::string name = ResolveName(m_dies, j);
            if (name.empty() || !seen.insert(name).second)
                continue;
            LocalVariable v;
            v.name = std::move(name);
            v.type = TypeName(m_dies, TypeRef{ResolveType(m_dies, j)});
            v.parameter = d.tag == kTagFormalParameter;
            v.available = HasLocationAt(m_loclists, m_units, d, linkPc);
            v.scope = scopeName;
            out.push_back(std::move(v));
        }
        // Stop at the first real function: its caller's variables are another frame's.
        if (m_dies[s].tag == kTagSubprogram)
            break;
    }
    return out;
}

std::vector<std::string> DebugVariables::GlobalNames() const
{
    std::vector<std::string> names;
    names.reserve(m_globals.size());
    for (const auto& [name, die] : m_globals)
        names.push_back(name);
    std::sort(names.begin(), names.end());
    names.erase(std::unique(names.begin(), names.end()), names.end());
    return names;
}

VariableValue DebugVariables::Evaluate(std::string_view expression, const VariableFrame& frame,
                                       ValueFormat format) const
{
    auto scopes = ScopesAt(frame.linkPc);
    // Only the innermost real function's scopes: its callers are other frames.
    for (size_t k = 0; k < scopes.size(); ++k) {
        if (m_dies[scopes[k]->die].tag == kTagSubprogram) {
            scopes.resize(k + 1);
            break;
        }
    }
    Evaluator ev(m_dies, m_units, m_loclists, m_globals, std::move(scopes), frame, format);
    return ev.Run(expression);
}

} // namespace adm::core
