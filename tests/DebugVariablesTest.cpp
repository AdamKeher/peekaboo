#include <gtest/gtest.h>

#include "core/DebugVariables.h"
#include "core/DwarfReader.h"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <map>

using adm::core::DebugVariables;
using adm::core::ValueFormat;
using adm::core::VariableFrame;

namespace {

// The bartman-toolchain build checked in under tests/images: GCC 15, -Ofast -flto, DWARF 5.
// Every address below was read off it with m68k-amiga-elf-readelf / objdump.
const DebugVariables* Fixture()
{
    static DebugVariables vars;
    static bool tried = false;
    if (!tried) {
        tried = true;
        for (const char* candidate : {"tests/images/a.elf", "../tests/images/a.elf",
                                      "../../tests/images/a.elf", "../../../tests/images/a.elf"}) {
            if (std::filesystem::exists(candidate) && vars.LoadFromElf(candidate))
                break;
        }
    }
    return vars.IsLoaded() ? &vars : nullptr;
}

// A sparse big-endian memory for the frame to read.
struct FakeMemory
{
    std::map<uint32_t, uint8_t> bytes;
    void Long(uint32_t addr, uint32_t v)
    {
        for (int i = 0; i < 4; ++i)
            bytes[addr + i] = static_cast<uint8_t>(v >> (24 - 8 * i));
    }
    void Str(uint32_t addr, const char* s)
    {
        for (size_t i = 0; i <= std::strlen(s); ++i)
            bytes[addr + static_cast<uint32_t>(i)] = static_cast<uint8_t>(s[i]);
    }
    VariableFrame Frame(uint32_t pc)
    {
        VariableFrame f;
        f.linkPc = pc;
        f.readMemory = [this](uint32_t addr, uint8_t* out, size_t n) {
            for (size_t i = 0; i < n; ++i) {
                auto it = bytes.find(addr + static_cast<uint32_t>(i));
                if (it == bytes.end())
                    return false;
                out[i] = it->second;
            }
            return true;
        };
        return f;
    }
};

} // namespace

#define REQUIRE_FIXTURE()                                                                          \
    const DebugVariables* vars = Fixture();                                                        \
    if (!vars)                                                                                     \
    GTEST_SKIP() << "tests/images/a.elf fixture not found"

TEST(DebugVariablesTest, LoadsTheFixture)
{
    REQUIRE_FIXTURE();
    EXPECT_GT(vars->DieCount(), 1000u);
    EXPECT_GT(vars->GlobalCount(), 10u);
    const auto names = vars->GlobalNames();
    EXPECT_TRUE(std::binary_search(names.begin(), names.end(), "phase_fp"));
}

TEST(DebugVariablesTest, NamesTheFunctionAtAPc)
{
    REQUIRE_FIXTURE();
    // Concrete DIEs carry only an abstract_origin; the name is on the abstract DIE.
    EXPECT_EQ(vars->FunctionAt(0x4340), "strlen");
    EXPECT_EQ(vars->FunctionAt(0x4360), "memset");
    EXPECT_EQ(vars->FunctionAt(0x10), "_start");
    EXPECT_EQ(vars->FunctionAt(0x7fff0000), "");
}

TEST(DebugVariablesTest, ListsLocalsWithTheirTypes)
{
    REQUIRE_FIXTURE();
    const auto locals = vars->LocalsAt(0x4344);
    ASSERT_GE(locals.size(), 2u);
    EXPECT_EQ(locals[0].name, "s");
    EXPECT_TRUE(locals[0].parameter);
    EXPECT_EQ(locals[0].type, "const char *");
    EXPECT_TRUE(locals[0].available);
    EXPECT_EQ(locals[0].scope, "strlen");
    EXPECT_EQ(locals[1].name, "t");
    EXPECT_FALSE(locals[1].parameter);
}

TEST(DebugVariablesTest, ReadsAParameterThroughTheFrameBase)
{
    REQUIRE_FIXTURE();
    // At strlen's first instruction `s` is DW_OP_fbreg 0 and the frame base is the CFA: the
    // argument slot above the return address.
    FakeMemory mem;
    mem.Long(0x1004, 0x2000);
    mem.Str(0x2000, "hi");
    VariableFrame f = mem.Frame(0x433e);
    f.regs[15] = 0x1000;
    f.cfa = 0x1004;
    const auto v = vars->Evaluate("s", f);
    ASSERT_TRUE(v.ok) << v.error;
    EXPECT_EQ(v.value, "0x00002000 \"hi\"");
    EXPECT_EQ(v.type, "const char *");
    EXPECT_EQ(v.location, "$00001004");
    ASSERT_TRUE(v.address.has_value());
    EXPECT_EQ(*v.address, 0x1004u);

    // *s is the first character.
    const auto c = vars->Evaluate("*s", f);
    ASSERT_TRUE(c.ok) << c.error;
    EXPECT_EQ(c.value, "104 'h'");
    const auto c1 = vars->Evaluate("s[1]", f);
    ASSERT_TRUE(c1.ok) << c1.error;
    EXPECT_EQ(c1.value, "105 'i'");
}

TEST(DebugVariablesTest, FollowsTheLocationListAsThePcMoves)
{
    REQUIRE_FIXTURE();
    // From $4342 `s` is a computed value, a0 + 1 (DW_OP_breg8 1; DW_OP_stack_value), and `t`
    // is the constant 0.
    FakeMemory mem;
    mem.Str(0x3000, "xyz");
    VariableFrame f = mem.Frame(0x4344);
    f.regs[8] = 0x3000;
    const auto s = vars->Evaluate("s", f);
    ASSERT_TRUE(s.ok) << s.error;
    EXPECT_EQ(s.value, "0x00003001 \"yz\"");
    EXPECT_EQ(s.location, "computed");
    EXPECT_FALSE(s.address.has_value());
    EXPECT_FALSE(vars->Evaluate("&s", f).ok); // a computed value has no address

    const auto t = vars->Evaluate("t", f);
    ASSERT_TRUE(t.ok) << t.error;
    EXPECT_EQ(t.value, "0");
}

TEST(DebugVariablesTest, ReadsAStaticByItsRelocatedAddress)
{
    REQUIRE_FIXTURE();
    // phase_fp: a function static, `ULONG` (a typedef), DW_OP_addr $30EEE. The program is
    // loaded elsewhere at run time, and toRuntime says where.
    FakeMemory mem;
    mem.Long(0x80000 + 0x30eee, 0x12345678);
    VariableFrame f = mem.Frame(0x10);
    f.toRuntime = [](uint32_t link) { return std::optional<uint32_t>(link + 0x80000); };

    auto v = vars->Evaluate("phase_fp", f);
    ASSERT_TRUE(v.ok) << v.error;
    EXPECT_EQ(v.value, "305419896");
    EXPECT_EQ(v.type, "ULONG");
    EXPECT_EQ(v.location, "$000B0EEE");

    v = vars->Evaluate("phase_fp", f, ValueFormat::Hex);
    ASSERT_TRUE(v.ok) << v.error;
    EXPECT_EQ(v.value, "0x12345678");

    v = vars->Evaluate("&phase_fp", f);
    ASSERT_TRUE(v.ok) << v.error;
    EXPECT_EQ(v.value, "0x000b0eee");
    EXPECT_EQ(v.type, "ULONG *");

    v = vars->Evaluate("*&phase_fp", f);
    ASSERT_TRUE(v.ok) << v.error;
    EXPECT_EQ(v.value, "305419896");
}

TEST(DebugVariablesTest, SaysWhyAnExpressionFails)
{
    REQUIRE_FIXTURE();
    FakeMemory mem;
    VariableFrame f = mem.Frame(0x10);
    auto v = vars->Evaluate("no_such_thing", f);
    EXPECT_FALSE(v.ok);
    EXPECT_NE(v.error.find("no symbol \"no_such_thing\""), std::string::npos);

    v = vars->Evaluate("*phase_fp", f);
    EXPECT_FALSE(v.ok);
    EXPECT_NE(v.error.find("non-pointer"), std::string::npos);

    v = vars->Evaluate("phase_fp", f); // nothing mapped there
    EXPECT_FALSE(v.ok);
    EXPECT_NE(v.error.find("cannot read memory"), std::string::npos);

    v = vars->Evaluate("phase_fp +", f);
    EXPECT_FALSE(v.ok);
}

TEST(DebugVariablesTest, PrintsStructsAndTheirMembers)
{
    REQUIRE_FIXTURE();
    // struct SystemBackup systemBackup at $4D9A0: UWORD Interrupts, DMA, AudioDiskCon; APTR Irq;
    // ULONG CACR; BOOL cache_disabled; pointer Copinit, ActiView. 24 bytes.
    FakeMemory mem;
    for (uint32_t i = 0; i < 24; ++i)
        mem.bytes[0x4d9a0 + i] = 0;
    mem.bytes[0x4d9a0] = 0xc0;
    mem.bytes[0x4d9a1] = 0x28;
    mem.bytes[0x4d9a2] = 0x03;
    mem.bytes[0x4d9a3] = 0xf0;
    mem.Long(0x4d9a6, 0x00fc0000);
    mem.bytes[0x4d9af] = 1;
    mem.Long(0x4d9b0, 0x400);
    VariableFrame f = mem.Frame(0x10);

    auto v = vars->Evaluate("systemBackup", f);
    ASSERT_TRUE(v.ok) << v.error;
    EXPECT_EQ(v.type, "struct SystemBackup");
    EXPECT_EQ(v.value, "{Interrupts = 49192, DMA = 1008, AudioDiskCon = 0, Irq = 0x00fc0000, "
                       "CACR = 0, cache_disabled = 1, Copinit = 0x00000400, "
                       "ActiView = 0x00000000}");

    v = vars->Evaluate("systemBackup.DMA", f, ValueFormat::Hex);
    ASSERT_TRUE(v.ok) << v.error;
    EXPECT_EQ(v.value, "0x3f0");
    EXPECT_EQ(v.location, "$0004D9A2");

    v = vars->Evaluate("(&systemBackup)->Irq", f);
    ASSERT_TRUE(v.ok) << v.error;
    EXPECT_EQ(v.value, "0x00fc0000");
    EXPECT_EQ(v.type, "APTR");

    EXPECT_FALSE(vars->Evaluate("systemBackup.nope", f).ok);
    EXPECT_FALSE(vars->Evaluate("systemBackup->DMA", f).ok);
}

TEST(DebugVariablesTest, PrintsArraysAndCharArraysAsStrings)
{
    REQUIRE_FIXTURE();
    FakeMemory mem;
    // char goth_text[64] at $28000; WORD vox_fov[80] at $4D836.
    for (uint32_t i = 0; i < 64; ++i)
        mem.bytes[0x28000 + i] = 0;
    mem.Str(0x28000, "GOTH\n");
    for (uint32_t i = 0; i < 160; i += 2) {
        mem.bytes[0x4d836 + i] = 0xff;
        mem.bytes[0x4d836 + i + 1] = static_cast<uint8_t>(0x100 - i / 2 - 1);
    }
    VariableFrame f = mem.Frame(0x10);

    auto v = vars->Evaluate("goth_text", f);
    ASSERT_TRUE(v.ok) << v.error;
    EXPECT_EQ(v.type, "char [64]");
    EXPECT_EQ(v.value, "\"GOTH\\n\"");

    v = vars->Evaluate("vox_fov[3]", f);
    ASSERT_TRUE(v.ok) << v.error;
    EXPECT_EQ(v.value, "-4");
    EXPECT_EQ(v.location, "$0004D83C");

    v = vars->Evaluate("vox_fov", f);
    ASSERT_TRUE(v.ok) << v.error;
    EXPECT_EQ(v.value.rfind("{-1, -2, -3, -4, ", 0), 0u) << v.value;
    EXPECT_NE(v.value.find(", ...}"), std::string::npos); // 80 elements, 64 shown

    EXPECT_FALSE(vars->Evaluate("vox_fov[80]", f).ok);
    v = vars->Evaluate("&vox_fov", f);
    ASSERT_TRUE(v.ok) << v.error;
    EXPECT_EQ(v.type, "WORD (*)[80]");
}

// --- Hostile input --------------------------------------------------------------------------
//
// The fixture is a real build, so it cannot carry a damaged length, a looping expression or a
// type that names itself. These tests build the smallest big-endian ELF32 whose DWARF 5
// DebugVariables reads: one unit, a base type `int`, and a function `f` at $1000-$1100 whose
// locals each test supplies.
namespace {

using Bytes = std::vector<uint8_t>;

void PutBe(Bytes& v, uint64_t x, int n)
{
    for (int i = n - 1; i >= 0; --i)
        v.push_back(static_cast<uint8_t>(x >> (8 * i)));
}

void PutUleb(Bytes& v, uint64_t x)
{
    do {
        uint8_t b = static_cast<uint8_t>(x & 0x7f);
        x >>= 7;
        if (x)
            b |= 0x80;
        v.push_back(b);
    } while (x);
}

void PutStr(Bytes& v, std::string_view s)
{
    v.insert(v.end(), s.begin(), s.end());
    v.push_back(0);
}

// Abbreviation codes.
enum : uint8_t {
    kAbUnit = 1,
    kAbInt,
    kAbFunction,
    kAbVar,          // name, type (ref4), location (exprloc)
    kAbVarList,      // name, type (ref4), location (loclistx)
    kAbPointer,      // byte_size, type (ref4)
    kAbStruct,       // name, byte_size; has children
    kAbMember,       // an unnamed member: type (ref4), data_member_location (data1)
    kAbArray,        // type (ref4); has children
    kAbSubrange,     // count (data1)
    kAbVarIndirect,  // name, type (DW_FORM_indirect)
    kAbConstTypedef, // DW_TAG_const_type: type (ref4)
};

Bytes Abbrevs()
{
    Bytes a;
    auto decl = [&a](uint8_t code, uint8_t tag, bool children,
                     std::initializer_list<std::pair<uint8_t, uint8_t>> attrs) {
        PutUleb(a, code);
        PutUleb(a, tag);
        a.push_back(children ? 1 : 0);
        for (const auto& [at, form] : attrs) {
            PutUleb(a, at);
            PutUleb(a, form);
        }
        a.push_back(0);
        a.push_back(0);
    };
    decl(kAbUnit, 0x11, true, {{0x11, 0x01}, {0x12, 0x06}, {0x8c, 0x17}});
    decl(kAbInt, 0x24, false, {{0x03, 0x08}, {0x0b, 0x0b}, {0x3e, 0x0b}});
    decl(kAbFunction, 0x2e, true, {{0x03, 0x08}, {0x11, 0x01}, {0x12, 0x06}, {0x40, 0x18}});
    decl(kAbVar, 0x34, false, {{0x03, 0x08}, {0x49, 0x13}, {0x02, 0x18}});
    decl(kAbVarList, 0x34, false, {{0x03, 0x08}, {0x49, 0x13}, {0x02, 0x22}});
    decl(kAbPointer, 0x0f, false, {{0x0b, 0x0b}, {0x49, 0x13}});
    decl(kAbStruct, 0x13, true, {{0x03, 0x08}, {0x0b, 0x0b}});
    decl(kAbMember, 0x0d, false, {{0x49, 0x13}, {0x38, 0x0b}});
    decl(kAbArray, 0x01, true, {{0x49, 0x13}});
    decl(kAbSubrange, 0x21, false, {{0x37, 0x0b}});
    decl(kAbVarIndirect, 0x34, false, {{0x03, 0x08}, {0x49, 0x16}});
    decl(kAbConstTypedef, 0x26, false, {{0x49, 0x13}});
    a.push_back(0);
    return a;
}

/// .debug_info under construction. Offsets are from the unit's start, which is what
/// DW_FORM_ref4 holds.
struct Info
{
    Bytes b;
    uint32_t intType = 0;

    Info()
    {
        PutBe(b, 0, 4); // unit_length, patched by Finish
        PutBe(b, 5, 2); // version
        b.push_back(1); // DW_UT_compile
        b.push_back(4); // address_size
        PutBe(b, 0, 4); // debug_abbrev_offset
        PutUleb(b, kAbUnit);
        PutBe(b, 0x1000, 4); // low_pc
        PutBe(b, 0x100, 4);  // high_pc, as a length
        PutBe(b, 12, 4);     // loclists_base: just past the .debug_loclists header
        intType = Here();
        PutUleb(b, kAbInt);
        PutStr(b, "int");
        b.push_back(4); // byte_size
        b.push_back(5); // DW_ATE_signed
    }
    uint32_t Here() const { return static_cast<uint32_t>(b.size()); }
    void Expr(const Bytes& e)
    {
        PutUleb(b, e.size());
        b.insert(b.end(), e.begin(), e.end());
    }
    /// `f` at $1000-$1100; its locals follow, then EndChildren().
    void Function(const Bytes& frameBase = {0x9c})
    {
        PutUleb(b, kAbFunction);
        PutStr(b, "f");
        PutBe(b, 0x1000, 4);
        PutBe(b, 0x100, 4);
        Expr(frameBase);
    }
    void Var(std::string_view name, uint32_t type, const Bytes& location)
    {
        PutUleb(b, kAbVar);
        PutStr(b, name);
        PutBe(b, type, 4);
        Expr(location);
    }
    void VarList(std::string_view name, uint32_t type, uint64_t index)
    {
        PutUleb(b, kAbVarList);
        PutStr(b, name);
        PutBe(b, type, 4);
        PutUleb(b, index);
    }
    void EndChildren() { b.push_back(0); }
    Bytes Finish()
    {
        EndChildren(); // the unit's
        Bytes out = b;
        const uint32_t len = static_cast<uint32_t>(out.size() - 4);
        for (int i = 0; i < 4; ++i)
            out[i] = static_cast<uint8_t>(len >> (24 - 8 * i));
        return out;
    }
};

/// A .debug_loclists with one list, offsets[0]: the default location `lit0; stack_value`.
Bytes Loclists()
{
    Bytes l;
    PutBe(l, 0, 4);    // unit_length, patched below
    PutBe(l, 5, 2);    // version
    l.push_back(4);    // address_size
    l.push_back(0);    // segment_selector_size
    PutBe(l, 1, 4);    // offset_entry_count
    PutBe(l, 4, 4);    // offsets[0]: the list, 4 bytes past the base
    l.push_back(0x05); // DW_LLE_default_location
    PutUleb(l, 2);
    l.push_back(0x30); // DW_OP_lit0
    l.push_back(0x9f); // DW_OP_stack_value
    l.push_back(0x00); // DW_LLE_end_of_list
    const uint32_t len = static_cast<uint32_t>(l.size() - 4);
    for (int i = 0; i < 4; ++i)
        l[i] = static_cast<uint8_t>(len >> (24 - 8 * i));
    return l;
}

/// The smallest big-endian ELF32 holding these sections (and .shstrtab).
Bytes MakeElf(const std::vector<std::pair<std::string, Bytes>>& sections)
{
    constexpr size_t kEhSize = 52, kShSize = 40;
    Bytes f(kEhSize, 0);
    const uint8_t ident[] = {0x7f, 'E', 'L', 'F', 1, 2, 1};
    std::copy(std::begin(ident), std::end(ident), f.begin());
    auto put16 = [&f](size_t at, uint16_t x) {
        f[at] = static_cast<uint8_t>(x >> 8);
        f[at + 1] = static_cast<uint8_t>(x);
    };
    auto put32 = [&f](size_t at, uint32_t x) {
        for (int i = 0; i < 4; ++i)
            f[at + i] = static_cast<uint8_t>(x >> (24 - 8 * i));
    };
    put16(16, 1); // ET_REL
    put16(18, 4); // EM_68K
    put16(40, kEhSize);
    put16(46, kShSize);
    const size_t shNum = sections.size() + 2; // + the null section and .shstrtab
    put16(48, static_cast<uint16_t>(shNum));
    put16(50, static_cast<uint16_t>(shNum - 1));

    Bytes names(1, 0);
    struct Placed
    {
        uint32_t name, off, size, type;
    };
    std::vector<Placed> placed;
    for (const auto& [name, bytes] : sections) {
        placed.push_back({static_cast<uint32_t>(names.size()), static_cast<uint32_t>(f.size()),
                          static_cast<uint32_t>(bytes.size()), 1});
        PutStr(names, name);
        f.insert(f.end(), bytes.begin(), bytes.end());
    }
    placed.push_back({static_cast<uint32_t>(names.size()), static_cast<uint32_t>(f.size()), 0, 3});
    PutStr(names, ".shstrtab");
    placed.back().size = static_cast<uint32_t>(names.size());
    f.insert(f.end(), names.begin(), names.end());

    const size_t shOff = f.size();
    put32(32, static_cast<uint32_t>(shOff));
    f.resize(shOff + shNum * kShSize, 0);
    for (size_t i = 0; i < placed.size(); ++i) {
        const size_t sh = shOff + (i + 1) * kShSize;
        put32(sh + 0, placed[i].name);
        put32(sh + 4, placed[i].type);
        put32(sh + 16, placed[i].off);
        put32(sh + 20, placed[i].size);
    }
    return f;
}

Bytes MakeProgram(Info& info)
{
    return MakeElf({{".debug_info", info.Finish()},
                    {".debug_abbrev", Abbrevs()},
                    {".debug_loclists", Loclists()}});
}

VariableFrame FrameAt(uint32_t pc)
{
    VariableFrame f;
    f.linkPc = pc;
    f.cfa = 0x2000;
    f.readMemory = [](uint32_t, uint8_t* out, size_t n) {
        std::fill(out, out + n, uint8_t{0});
        return true;
    };
    return f;
}

bool HasLocal(const DebugVariables& vars, std::string_view name)
{
    for (const auto& l : vars.LocalsAt(0x1010))
        if (l.name == name)
            return true;
    return false;
}

} // namespace

TEST(DwarfCursorTest, ABoundNearTheTopOfSizeTFails)
{
    // `pos + n > end` wraps for an n read from the file; the cursor then passed the check and
    // moved backwards (DBG-06).
    const uint8_t data[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    for (size_t n : {SIZE_MAX, SIZE_MAX - 1, SIZE_MAX - 3}) {
        adm::core::dwarf::Cursor c(data, 4, sizeof(data));
        c.Skip(n);
        EXPECT_FALSE(c.Ok()) << n;
        EXPECT_EQ(c.Pos(), sizeof(data)) << n;

        adm::core::dwarf::Cursor b(data, 4, sizeof(data));
        EXPECT_TRUE(b.Bytes(n).empty()) << n;
        EXPECT_FALSE(b.Ok()) << n;
        EXPECT_EQ(b.Pos(), sizeof(data)) << n;
    }
    adm::core::dwarf::Cursor exact(data, 4, sizeof(data));
    EXPECT_EQ(exact.Bytes(4).size(), 4u);
    EXPECT_TRUE(exact.Ok());
    EXPECT_TRUE(exact.AtEnd());
}

TEST(DwarfCursorTest, AStartPastTheEndIsClampedToIt)
{
    const uint8_t data[4] = {1, 2, 3, 4};
    adm::core::dwarf::Cursor c(data, 100, sizeof(data));
    EXPECT_EQ(c.Pos(), sizeof(data));
    EXPECT_TRUE(c.AtEnd());
    EXPECT_EQ(c.Remaining(), 0u);
    EXPECT_EQ(c.U8(), 0);
    EXPECT_FALSE(c.Ok());

    adm::core::dwarf::Cursor s(data, 0, sizeof(data));
    s.Seek(SIZE_MAX);
    EXPECT_EQ(s.Pos(), sizeof(data));
}

TEST(DebugVariablesTest, AHugeExprlocLengthDropsTheVariable)
{
    // DW_AT_location's exprloc length is a ULEB; 2^64-1 used to pass the bounds check by
    // wrapping and hand the evaluator a span past the section (DBG-06).
    Info info;
    info.Function();
    info.Var("good", info.intType, {0x30, 0x9f});
    PutUleb(info.b, kAbVar);
    PutStr(info.b, "bad");
    PutBe(info.b, info.intType, 4);
    PutUleb(info.b, ~0ull);
    info.EndChildren();

    DebugVariables vars;
    ASSERT_TRUE(vars.LoadFromElf(MakeProgram(info)));
    EXPECT_TRUE(HasLocal(vars, "good"));
    EXPECT_FALSE(HasLocal(vars, "bad"));
    EXPECT_FALSE(vars.Evaluate("bad", FrameAt(0x1010)).ok);
    const auto good = vars.Evaluate("good", FrameAt(0x1010));
    ASSERT_TRUE(good.ok) << good.error;
    EXPECT_EQ(good.value, "0");
}

TEST(DebugVariablesTest, AnExprlocLengthThatWrapsBackDoesNotRereadTheDie)
{
    // A length of 2^64 - k moved the cursor k bytes back: here to the start of the same DIE, so
    // the walk re-read it for ever, adding a DIE each time (DBG-06).
    Info info;
    info.Function();
    const uint32_t start = info.Here();
    PutUleb(info.b, kAbVar);
    PutStr(info.b, "loop");
    PutBe(info.b, info.intType, 4);
    // The ULEB of 2^64 - k is 10 bytes long; after it the cursor is `start + used`.
    const uint64_t used = info.Here() - start + 10;
    PutUleb(info.b, uint64_t{0} - used);
    info.EndChildren();

    DebugVariables vars;
    ASSERT_TRUE(vars.LoadFromElf(MakeProgram(info)));
    EXPECT_FALSE(HasLocal(vars, "loop"));
    EXPECT_LT(vars.DieCount(), 10u);
}

TEST(DebugVariablesTest, ALoclistIndexPastTheSectionHasNoLocation)
{
    // `loclists_base + index * 4` wrapped for a huge DW_FORM_loclistx index: 2^62 read the
    // offset table's entry 0, so the variable took another list's location (DBG-06).
    Info info;
    info.Function();
    info.VarList("listed", info.intType, 0);
    info.VarList("wrapped", info.intType, 1ull << 62);
    info.VarList("past", info.intType, 1000);
    info.EndChildren();

    DebugVariables vars;
    ASSERT_TRUE(vars.LoadFromElf(MakeProgram(info)));
    std::map<std::string, bool> available;
    for (const auto& l : vars.LocalsAt(0x1010))
        available[l.name] = l.available;
    EXPECT_TRUE(available["listed"]);
    EXPECT_FALSE(available["wrapped"]);
    EXPECT_FALSE(available["past"]);

    const auto listed = vars.Evaluate("listed", FrameAt(0x1010));
    ASSERT_TRUE(listed.ok) << listed.error;
    EXPECT_EQ(listed.value, "0");
    const auto wrapped = vars.Evaluate("wrapped", FrameAt(0x1010));
    ASSERT_TRUE(wrapped.ok) << wrapped.error;
    EXPECT_EQ(wrapped.value, "<optimized out>");
}

TEST(DebugVariablesTest, ATypeThatNamesItselfIsCut)
{
    // A pointer, a const and an array whose type is themselves: naming, sizing or printing a
    // local of such a type recursed until the stack ran out (DBG-08).
    for (uint8_t abbrev : {kAbPointer, kAbConstTypedef, kAbArray}) {
        Info info;
        const uint32_t self = info.Here();
        PutUleb(info.b, abbrev);
        if (abbrev == kAbPointer)
            info.b.push_back(4); // byte_size
        PutBe(info.b, self, 4);  // type: itself
        if (abbrev == kAbArray) {
            PutUleb(info.b, kAbSubrange);
            info.b.push_back(2); // count
            info.EndChildren();
        }
        info.Function();
        info.Var("x", self, {0x30, 0x9f});
        info.EndChildren();

        DebugVariables vars;
        ASSERT_TRUE(vars.LoadFromElf(MakeProgram(info)));
        const auto locals = vars.LocalsAt(0x1010);
        ASSERT_EQ(locals.size(), 1u);
        EXPECT_LT(locals[0].type.size(), 1000u) << int(abbrev);
        for (const char* expr : {"x", "*x", "x[1]", "&x"}) {
            const auto v = vars.Evaluate(expr, FrameAt(0x1010));
            EXPECT_LT(v.value.size() + v.type.size(), 2000u) << int(abbrev) << " " << expr;
        }
    }
}

TEST(DebugVariablesTest, AnUnnamedMemberOfItsOwnTypeIsCut)
{
    // FindMember looks inside unnamed struct members; one whose type is the struct around it
    // recursed for ever on a name that is not there (DBG-08).
    Info info;
    const uint32_t s = info.Here();
    PutUleb(info.b, kAbStruct);
    PutStr(info.b, "S");
    info.b.push_back(4); // byte_size
    PutUleb(info.b, kAbMember);
    PutBe(info.b, s, 4); // type: the struct it is in
    info.b.push_back(0); // data_member_location
    info.EndChildren();
    info.Function();
    info.Var("s", s, {0x91, 0x00}); // fbreg 0: in memory at the CFA
    info.EndChildren();

    DebugVariables vars;
    ASSERT_TRUE(vars.LoadFromElf(MakeProgram(info)));
    const auto v = vars.Evaluate("s.nosuch", FrameAt(0x1010));
    EXPECT_FALSE(v.ok);
    EXPECT_NE(v.error.find("no member"), std::string::npos) << v.error;
    EXPECT_TRUE(vars.Evaluate("s", FrameAt(0x1010)).ok);
}

TEST(DebugVariablesTest, AChainOfIndirectFormsIsCut)
{
    // DW_FORM_indirect names the form in the data, and that may be DW_FORM_indirect again: each
    // hop recursed, so a long chain ran the stack out (DBG-08). One hop is fine.
    Info info;
    info.Function();
    PutUleb(info.b, kAbVarIndirect);
    PutStr(info.b, "once");
    info.b.push_back(0x16); // DW_FORM_indirect
    info.b.push_back(0x13); // DW_FORM_ref4
    PutBe(info.b, info.intType, 4);
    info.Var("after", info.intType, {0x30, 0x9f}); // the walk goes on past one hop
    PutUleb(info.b, kAbVarIndirect);
    PutStr(info.b, "chained");
    info.b.insert(info.b.end(), 1000000, 0x16);
    info.b.push_back(0x13);
    PutBe(info.b, info.intType, 4);
    info.EndChildren();

    DebugVariables vars;
    ASSERT_TRUE(vars.LoadFromElf(MakeProgram(info)));
    const auto locals = vars.LocalsAt(0x1010);
    ASSERT_EQ(locals.size(), 2u);
    EXPECT_EQ(locals[0].name, "once");
    EXPECT_EQ(locals[1].name, "after");
    EXPECT_EQ(locals[1].type, "int");
}

TEST(DebugVariablesTest, BackwardSkipIsAnError)
{
    // DWARF allows a backward DW_OP_skip/bra, and nothing counted the steps: `skip -3` jumps to
    // itself, as a location and as the frame base an fbreg local goes through (DBG-20).
    {
        Info info;
        info.Function();
        info.Var("x", info.intType, {0x2f, 0xff, 0xfd}); // skip -3
        info.EndChildren();
        DebugVariables vars;
        ASSERT_TRUE(vars.LoadFromElf(MakeProgram(info)));
        const auto v = vars.Evaluate("x", FrameAt(0x1010));
        EXPECT_FALSE(v.ok);
        EXPECT_NE(v.error.find("too long"), std::string::npos) << v.error;
    }
    {
        Info info;
        info.Function({0x2f, 0xff, 0xfd});
        info.Var("y", info.intType, {0x91, 0x00}); // fbreg 0
        info.EndChildren();
        DebugVariables vars;
        ASSERT_TRUE(vars.LoadFromElf(MakeProgram(info)));
        EXPECT_FALSE(vars.Evaluate("y", FrameAt(0x1010)).ok);
    }
}

TEST(DebugVariablesTest, ABackwardSkipThatPushesIsAnError)
{
    // `lit0; skip -4` pushes on every turn: the stack grew until memory ran out (DBG-20).
    Info info;
    info.Function();
    info.Var("x", info.intType, {0x30, 0x2f, 0xff, 0xfc});
    info.EndChildren();
    DebugVariables vars;
    ASSERT_TRUE(vars.LoadFromElf(MakeProgram(info)));
    EXPECT_FALSE(vars.Evaluate("x", FrameAt(0x1010)).ok);
}

TEST(DebugVariablesTest, RegxOutOfRangeIsUnavailable)
{
    // DW_OP_regx's register is a ULEB that was cut to an int: 2^31 became negative, passed the
    // `>= 16` checks and indexed the register array 8 GiB below it; 2^32-1 became -1 and read
    // the word before it; 2^32+5 became d5 (DBG-21).
    const Bytes regs[] = {
        {0x90, 0x80, 0x80, 0x80, 0x80, 0x08}, // regx 0x80000000
        {0x90, 0xff, 0xff, 0xff, 0xff, 0x0f}, // regx 0xFFFFFFFF
        {0x90, 0x85, 0x80, 0x80, 0x80, 0x10}, // regx 0x100000005
    };
    auto unavailable = [](const adm::core::VariableValue& v) {
        return !v.ok || (!v.value.empty() && v.value.front() == '<');
    };
    for (const Bytes& reg : regs) {
        Info info;
        info.Function(reg); // as the frame base, under an fbreg local
        info.Var("x", info.intType, reg);
        info.Var("y", info.intType, {0x91, 0x00});
        info.EndChildren();
        DebugVariables vars;
        ASSERT_TRUE(vars.LoadFromElf(MakeProgram(info)));
        VariableFrame f = FrameAt(0x1010);
        for (uint32_t& r : f.regs)
            r = 0x5555;
        f.linkPc = 0x1010;
        const auto x = vars.Evaluate("x", f);
        EXPECT_TRUE(unavailable(x)) << x.value;
        const auto y = vars.Evaluate("y", f);
        EXPECT_TRUE(unavailable(y)) << y.value;
    }
    // bregx took its register the same way.
    Info info;
    info.Function();
    info.Var("z", info.intType, {0x92, 0x83, 0x80, 0x80, 0x80, 0x10, 0x00}); // bregx 2^32+3, 0
    info.EndChildren();
    DebugVariables vars;
    ASSERT_TRUE(vars.LoadFromElf(MakeProgram(info)));
    EXPECT_FALSE(vars.Evaluate("z", FrameAt(0x1010)).ok);
}

TEST(DebugVariablesTest, HugePieceRefused)
{
    // DW_OP_piece's size is a ULEB up to 2^32-1, and each piece was zero-filled to it: 4 GB per
    // evaluation. A computed value's size, from DW_AT_byte_size and array counts, was taken the
    // same way (DBG-22). A big array that is simply in memory is still fine.
    Info info;
    uint32_t type = info.intType; // int[255][255][255][255]: more than 4 GB
    for (int i = 0; i < 4; ++i) {
        const uint32_t array = info.Here();
        PutUleb(info.b, kAbArray);
        PutBe(info.b, type, 4);
        PutUleb(info.b, kAbSubrange);
        info.b.push_back(255); // count
        info.EndChildren();
        type = array;
    }
    info.Function();
    info.Var("piece", info.intType, {0x50, 0x93, 0xff, 0xff, 0xff, 0xff, 0x0f}); // reg0; piece
    info.Var("big", type, {0x30, 0x9f});   // lit0; stack_value, of the huge type
    info.Var("inmem", type, {0x91, 0x00}); // fbreg 0
    info.EndChildren();

    DebugVariables vars;
    ASSERT_TRUE(vars.LoadFromElf(MakeProgram(info)));
    for (const char* name : {"piece", "big"}) {
        const auto v = vars.Evaluate(name, FrameAt(0x1010));
        EXPECT_FALSE(v.ok) << name << ": " << v.value;
        EXPECT_NE(v.error.find("too large"), std::string::npos) << name << ": " << v.error;
    }
    const auto element = vars.Evaluate("inmem[1][2][3][4]", FrameAt(0x1010));
    ASSERT_TRUE(element.ok) << element.error;
    EXPECT_EQ(element.value, "0");
    EXPECT_TRUE(vars.Evaluate("inmem", FrameAt(0x1010)).ok);
}

namespace {

/// `int a[3]` and `int *p`, both in memory at the CFA.
Bytes ArrayAndPointerProgram()
{
    Info info;
    const uint32_t pointer = info.Here();
    PutUleb(info.b, kAbPointer);
    info.b.push_back(4);
    PutBe(info.b, info.intType, 4);
    const uint32_t array = info.Here();
    PutUleb(info.b, kAbArray);
    PutBe(info.b, info.intType, 4);
    PutUleb(info.b, kAbSubrange);
    info.b.push_back(3);
    info.EndChildren();
    info.Function();
    info.Var("a", array, {0x91, 0x00});
    info.Var("p", pointer, {0x91, 0x00});
    info.EndChildren();
    return MakeProgram(info);
}

} // namespace

TEST(DebugVariablesTest, DeepExpressionRefused)
{
    // The parser recursed once per `(`, `*` or `&`, and the client's text set how deep: a stack
    // overflow is not an exception, and the app exited (DBG-23).
    DebugVariables vars;
    ASSERT_TRUE(vars.LoadFromElf(ArrayAndPointerProgram()));
    const VariableFrame f = FrameAt(0x1010);

    auto v = vars.Evaluate(std::string(100000, '(') + "a", f);
    EXPECT_FALSE(v.ok);
    EXPECT_NE(v.error.find("too long"), std::string::npos) << v.error;

    for (char c : {'(', '*', '&'}) {
        std::string text = std::string(2000, c) + (c == '(' ? "a" : "p");
        if (c == '(')
            text += std::string(2000, ')');
        v = vars.Evaluate(text, f);
        EXPECT_FALSE(v.ok) << c;
        EXPECT_NE(v.error.find("nested too deeply"), std::string::npos) << c << ": " << v.error;
    }

    v = vars.Evaluate(std::string(40, '(') + "a" + std::string(40, ')'), f);
    ASSERT_TRUE(v.ok) << v.error;
    EXPECT_EQ(v.value, "{0, 0, 0}");
}

TEST(DebugVariablesTest, HugeIndexRefused)
{
    // Number() overflowed int64 past 19 digits (undefined behaviour; in practice it wrapped, and a
    // pointer then read wherever the wrapped index led) (DBG-23).
    DebugVariables vars;
    ASSERT_TRUE(vars.LoadFromElf(ArrayAndPointerProgram()));
    const VariableFrame f = FrameAt(0x1010);
    for (const char* text : {"a[99999999999999999999]", "p[99999999999999999999]",
                             "p[0x10000000000000000]", "p[$FFFFFFFFFFFFFFFFF]"}) {
        const auto v = vars.Evaluate(text, f);
        EXPECT_FALSE(v.ok) << text << ": " << v.value;
        EXPECT_NE(v.error.find("too large"), std::string::npos) << text << ": " << v.error;
    }
    // The largest index that fits is still an index (the address wraps, as the 68k's does).
    const auto v = vars.Evaluate("p[9223372036854775807]", f);
    EXPECT_TRUE(v.ok) << v.error;
    EXPECT_FALSE(vars.Evaluate("a[3]", f).ok);
}
