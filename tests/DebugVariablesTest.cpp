#include <gtest/gtest.h>

#include "core/DebugVariables.h"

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
