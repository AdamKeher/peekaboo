// A hunk executable's own debug info: HUNK_SYMBOL labels and HUNK_DEBUG "LINE" blocks, as vasm
// -linedebug writes them, read into the readers the source-level debugger uses.

#include "core/HunkDebugInfo.h"

#include "core/DebugLines.h"
#include "core/DebugSymbols.h"
#include "core/ElfHunkMap.h"

#include <gtest/gtest.h>

#include <string>
#include <vector>

using namespace adm::core;

namespace {

class Hunk
{
public:
    Hunk& L(uint32_t v)
    {
        for (int s = 24; s >= 0; s -= 8)
            bytes.push_back(static_cast<uint8_t>(v >> s));
        return *this;
    }
    Hunk& W(uint32_t v)
    {
        bytes.push_back(static_cast<uint8_t>(v >> 8));
        bytes.push_back(static_cast<uint8_t>(v));
        return *this;
    }
    // A name padded to longwords, preceded by its length in longwords.
    Hunk& Name(const std::string& s)
    {
        std::string p = s;
        p.resize((s.size() + 4) & ~size_t{3}, '\0');
        L(static_cast<uint32_t>(p.size() / 4));
        bytes.insert(bytes.end(), p.begin(), p.end());
        return *this;
    }
    Hunk& Line(const std::string& file, uint32_t base,
               const std::vector<std::pair<uint32_t, uint32_t>>& lineOffset)
    {
        std::string p = file;
        p.resize((file.size() + 4) & ~size_t{3}, '\0');
        L(0x3F1).L(static_cast<uint32_t>(3 + p.size() / 4 + lineOffset.size() * 2));
        L(base).L(0x4C494E45).Name(file);
        for (const auto& [line, off] : lineOffset)
            L(line).L(off);
        return *this;
    }
    std::vector<uint8_t> bytes;
};

// What vasm makes of a 28-byte code section and a 4-byte data section.
std::vector<uint8_t> VasmShaped()
{
    Hunk h;
    h.L(0x3F3).L(0).L(2).L(0).L(1).L(7).L(1);
    h.L(0x3E9).L(7);
    for (int i = 0; i < 7; ++i)
        h.L(0x4E714E71);
    h.L(0x3F7).W(1).W(1).W(4).W(0); // RELOC32SHORT in executable form, padded
    h.L(0x3F0).Name("start").L(0).Name("bump").L(0x16).L(0);
    h.Line("src/lt.s", 0, {{4, 0}, {5, 2}, {7, 8}, {8, 0xA}, {13, 0x16}});
    h.L(0x3F2);
    h.L(0x3EA).L(1).L(0);
    h.L(0x3F0).Name("counter").L(0).L(0);
    h.Line("src/lt.s", 0, {{18, 0}});
    h.L(0x3F2);
    return h.bytes;
}

// A stabs table as gcc and GNU ld make them. A unit table is one object's .stab and .stabstr:
// a header entry first (n_desc = its entries, n_value = its strings' size) and string offsets
// from its own strings' start, which begin with a NUL. The old whole-symtab table has no header
// and its strings begin with their own size.
class StabTable
{
public:
    enum class Style { Unit, Old };
    explicit StabTable(Style style, const std::string& unitName = {}) : m_style(style)
    {
        m_strings.assign(style == Style::Unit ? 1 : 4, '\0');
        if (style == Style::Unit)
            m_nameStrx = Str(unitName);
    }
    StabTable& S(const std::string& str, uint8_t type, uint16_t desc, uint32_t value)
    {
        m_rows.push_back({str.empty() ? 0u : Str(str), type, desc, value});
        return *this;
    }
    void AppendTo(std::vector<uint8_t>& stab, std::string& stabstr) const
    {
        std::string strings = m_strings;
        if (m_style == Style::Unit) {
            Put(stab, {m_nameStrx, 0, static_cast<uint16_t>(m_rows.size()),
                       static_cast<uint32_t>(strings.size())});
        } else {
            const auto n = static_cast<uint32_t>(strings.size());
            for (int i = 0; i < 4; ++i)
                strings[i] = static_cast<char>(n >> (24 - 8 * i));
        }
        for (const auto& r : m_rows)
            Put(stab, r);
        stabstr += strings;
    }

private:
    struct Row
    {
        uint32_t strx;
        uint8_t type;
        uint16_t desc;
        uint32_t value;
    };
    uint32_t Str(const std::string& str)
    {
        const auto at = static_cast<uint32_t>(m_strings.size());
        m_strings += str;
        m_strings.push_back('\0');
        return at;
    }
    static void Put(std::vector<uint8_t>& v, const Row& r)
    {
        for (int sh = 24; sh >= 0; sh -= 8)
            v.push_back(static_cast<uint8_t>(r.strx >> sh));
        v.push_back(r.type);
        v.push_back(0);
        v.push_back(static_cast<uint8_t>(r.desc >> 8));
        v.push_back(static_cast<uint8_t>(r.desc));
        for (int sh = 24; sh >= 0; sh -= 8)
            v.push_back(static_cast<uint8_t>(r.value >> sh));
    }
    Style m_style;
    std::string m_strings;
    uint32_t m_nameStrx = 0;
    std::vector<Row> m_rows;
};

constexpr uint8_t kNText = 0x04, kNData = 0x06, kNExt = 0x01, kNFun = 0x24, kNStsym = 0x26,
                  kNSline = 0x44, kNSo = 0x64, kNSol = 0x84;

// The stabs block GNU ld's amigaos back end writes after the last hunk, with its own HUNK_END.
void AppendStabsBlock(Hunk& h, const std::vector<const StabTable*>& units)
{
    std::vector<uint8_t> stab;
    std::string stabstr;
    for (const auto* u : units)
        u->AppendTo(stab, stabstr);
    const size_t body = 12 + stab.size() + stabstr.size();
    h.L(0x3F1).L(static_cast<uint32_t>((body + 3) / 4));
    h.L(0x10B).L(static_cast<uint32_t>(stab.size())).L(static_cast<uint32_t>(stabstr.size()));
    h.bytes.insert(h.bytes.end(), stab.begin(), stab.end());
    h.bytes.insert(h.bytes.end(), stabstr.begin(), stabstr.end());
    while (h.bytes.size() % 4)
        h.bytes.push_back(0);
    h.L(0x3F2);
}

// A 64-byte code hunk (with a HUNK_SYMBOL "_main" at $10) and an 8-byte data hunk at $40.
Hunk CodeAndData()
{
    Hunk h;
    h.L(0x3F3).L(0).L(2).L(0).L(1).L(16).L(2);
    h.L(0x3E9).L(16);
    for (int i = 0; i < 16; ++i)
        h.L(0x4E714E71);
    h.L(0x3F0).Name("_main").L(0x10).L(0);
    h.L(0x3F2);
    h.L(0x3EA).L(2).L(0).L(0);
    h.L(0x3F2);
    return h;
}

const ElfSymbol* FindSymbol(const DebugSymbols& syms, const std::string& name)
{
    for (const auto& s : syms.AllSymbols())
        if (s.name == name)
            return &s;
    return nullptr;
}

} // namespace

TEST(HunkDebugInfo, ReadsVasmLineBlocksAndSymbols)
{
    HunkDebugInfo info;
    std::string err;
    ASSERT_TRUE(ReadHunkDebugInfo(VasmShaped(), info, err)) << err;
    ASSERT_EQ(info.sections.size(), 2u);
    EXPECT_EQ(info.sections[0].kind, "code");
    EXPECT_EQ(info.sections[0].size, 28u);
    EXPECT_EQ(info.sections[1].kind, "data");
    EXPECT_EQ(info.sections[1].linkAddr, 28u);
    ASSERT_EQ(info.symbols.size(), 3u);
    EXPECT_EQ(info.symbols[1].name, "bump");
    EXPECT_EQ(info.symbols[1].offset, 0x16u);
    EXPECT_EQ(info.symbols[2].hunk, 1);
    ASSERT_EQ(info.lines.size(), 2u);
    EXPECT_EQ(info.lines[0].file, "src/lt.s");
    EXPECT_EQ(info.lines[0].rows.size(), 5u);
    EXPECT_EQ(info.lines[1].hunk, 1);
}

TEST(HunkDebugInfo, BuildsLinkTimeReaders)
{
    HunkDebugInfo info;
    std::string err;
    ASSERT_TRUE(ReadHunkDebugInfo(VasmShaped(), info, err)) << err;
    DebugSymbols syms;
    DebugLines lines;
    std::vector<MappedSection> sections;
    ASSERT_TRUE(BuildHunkDebugReaders(info, syms, lines, sections));

    auto at = lines.ResolveLine(0x9); // inside line 7's two words
    ASSERT_TRUE(at);
    EXPECT_EQ(at->line, 7u);
    EXPECT_EQ(lines.ResolveLine(0x16)->line, 13u);
    EXPECT_FALSE(lines.ResolveLine(28)); // the data hunk's dc.l is not a line with code
    EXPECT_EQ(lines.LinesWithCode("lt.s"), (std::vector<uint32_t>{4, 5, 7, 8, 13}));

    ASSERT_EQ(syms.AllSymbols().size(), 3u);
    EXPECT_EQ(syms.AllSymbols()[2].name, "counter");
    EXPECT_EQ(syms.AllSymbols()[2].address, 28u);
    EXPECT_FALSE(syms.AllSymbols()[2].inCode);

    // The sections relocate like an ELF's: the data hunk moves independently of the code.
    ElfHunkMap map;
    map.SetSections(sections);
    map.Place(0, 0x40000);
    map.Place(1, 0x60000);
    EXPECT_EQ(map.ToRuntime(0x16), 0x40016u);
    EXPECT_EQ(map.ToRuntime(28), 0x60000u);
    EXPECT_EQ(map.ToLink(0x4000A), 0xAu);
}

TEST(HunkDebugInfo, IncludeRowsInterleaveWithTheirIncluder)
{
    Hunk h;
    h.L(0x3F3).L(0).L(1).L(0).L(0).L(8);
    h.L(0x3E9).L(8);
    for (int i = 0; i < 8; ++i)
        h.L(0x4E714E71);
    h.Line("main.s", 0, {{10, 0}, {11, 2}, {14, 0x18}});
    h.Line("macros.i", 0, {{3, 4}, {4, 0x10}});
    h.L(0x3F2);
    HunkDebugInfo info;
    std::string err;
    ASSERT_TRUE(ReadHunkDebugInfo(h.bytes, info, err)) << err;
    DebugSymbols syms;
    DebugLines lines;
    std::vector<MappedSection> sections;
    ASSERT_TRUE(BuildHunkDebugReaders(info, syms, lines, sections));
    EXPECT_EQ(lines.ResolveLine(2)->line, 11u);
    EXPECT_EQ(lines.ResolveLine(6)->file, "macros.i");
    EXPECT_EQ(lines.ResolveLine(0x12)->line, 4u);
    EXPECT_EQ(lines.ResolveLine(0x1C)->file, "main.s");
    EXPECT_EQ(lines.ResolveLine(0x1C)->line, 14u);
}

TEST(HunkDebugInfo, RefusesWhatIsNotAHunkExecutable)
{
    HunkDebugInfo info;
    std::string err;
    const std::vector<uint8_t> elf{0x7F, 'E', 'L', 'F', 1, 2, 1, 0};
    EXPECT_FALSE(ReadHunkDebugInfo(elf, info, err));
    EXPECT_NE(err.find("HUNK_HEADER"), std::string::npos);

    auto cut = VasmShaped();
    cut.resize(60);
    EXPECT_FALSE(ReadHunkDebugInfo(cut, info, err));
}

TEST(HunkDebugInfo, CountsOtherDebugFormatsAndHasNoLinesWithoutThem)
{
    Hunk h;
    h.L(0x3F3).L(0).L(1).L(0).L(0).L(1);
    h.L(0x3E9).L(1).L(0x4E754E71);
    h.L(0x3F1).L(4).L(0).L(0x48454144).L(0x44424756).L(0x30310000); // SAS/C "HEAD DBGV01"
    h.L(0x3F2);
    HunkDebugInfo info;
    std::string err;
    ASSERT_TRUE(ReadHunkDebugInfo(h.bytes, info, err)) << err;
    EXPECT_EQ(info.otherDebugBlocks, 1u);
    EXPECT_FALSE(info.HasLines());
    DebugSymbols syms;
    DebugLines lines;
    std::vector<MappedSection> sections;
    EXPECT_FALSE(BuildHunkDebugReaders(info, syms, lines, sections));
}

TEST(HunkDebugInfo, ReadsBebboStabsAfterTheLastHunk)
{
    // Two objects' .stab / .stabstr, concatenated as the linker leaves them.
    StabTable a(StabTable::Style::Unit, "main.c");
    a.S("/work/demo/", kNSo, 0, 0)
        .S("main.c", kNSo, 0, 0)
        .S("main:F(0,1)", kNFun, 0, 0x10)
        .S("", kNSline, 5, 0x10)
        .S("", kNSline, 6, 0x14)
        .S("inc/util.h", kNSol, 0, 0x18)
        .S("", kNSline, 3, 0x18)
        .S("/work/demo/main.c", kNSol, 0, 0x1C)
        .S("", kNSline, 7, 0x1C)
        .S("", kNFun, 0, 0x10)
        .S("counter:S(0,1)", kNStsym, 0, 0x44)
        .S("", kNSo, 0, 0x20);
    StabTable b(StabTable::Style::Unit, "second.c");
    b.S("/work/demo/", kNSo, 0, 0x20)
        .S("second.c", kNSo, 0, 0x20)
        .S("helper:f(0,1)", kNFun, 0, 0x20)
        .S("", kNSline, 12, 0x20)
        .S("", kNSline, 13, 0x2A)
        .S("", kNFun, 0, 0x10)
        .S("", kNSo, 0, 0x30);
    Hunk h = CodeAndData();
    AppendStabsBlock(h, {&a, &b});

    HunkDebugInfo info;
    std::string err;
    ASSERT_TRUE(ReadHunkDebugInfo(h.bytes, info, err)) << err;
    EXPECT_EQ(info.stabsBlocks, 1u);
    EXPECT_EQ(info.otherDebugBlocks, 0u);
    DebugSymbols syms;
    DebugLines lines;
    std::vector<MappedSection> sections;
    ASSERT_TRUE(BuildHunkDebugReaders(info, syms, lines, sections));

    ASSERT_TRUE(lines.ResolveLine(0x12));
    EXPECT_EQ(lines.ResolveLine(0x12)->line, 5u);
    EXPECT_EQ(lines.ResolveLine(0x12)->file, "/work/demo/main.c");
    EXPECT_EQ(lines.ResolveLine(0x14)->line, 6u);
    EXPECT_EQ(lines.ResolveLine(0x18)->file, "/work/demo/inc/util.h");
    EXPECT_EQ(lines.ResolveLine(0x18)->line, 3u);
    EXPECT_EQ(lines.ResolveLine(0x1C)->line, 7u);
    // The second unit's strings count from its own start.
    EXPECT_EQ(lines.ResolveLine(0x2C)->file, "/work/demo/second.c");
    EXPECT_EQ(lines.ResolveLine(0x2C)->line, 13u);

    ASSERT_TRUE(FindSymbol(syms, "main"));
    EXPECT_EQ(FindSymbol(syms, "main")->address, 0x10u);
    EXPECT_TRUE(FindSymbol(syms, "main")->inCode);
    EXPECT_FALSE(FindSymbol(syms, "_main")); // the HUNK_SYMBOL twin of the stabs name
    ASSERT_TRUE(FindSymbol(syms, "helper"));
    EXPECT_EQ(FindSymbol(syms, "helper")->address, 0x20u);
    ASSERT_TRUE(FindSymbol(syms, "counter"));
    EXPECT_EQ(FindSymbol(syms, "counter")->address, 0x44u);
    EXPECT_FALSE(FindSymbol(syms, "counter")->inCode);
}

TEST(HunkDebugInfo, ReadsTheOldWholeSymtabStabsBlock)
{
    // binutils 2.14's amigaos back end: every a.out symbol, stabs and plain, one string table
    // that starts with its own size.
    StabTable t(StabTable::Style::Old);
    t.S("/src/main.c", kNSo, 0, 0)
        .S("main:F1", kNFun, 0, 0x10)
        .S("", kNSline, 20, 0x10)
        .S("", kNSline, 21, 0x14)
        .S("_main", kNText | kNExt, 0, 0x10)
        .S("_start", kNText | kNExt, 0, 0x0)
        .S("_counter", kNData | kNExt, 0, 0x40)
        .S("crt0.o", kNText, 0, 0x0);
    Hunk h = CodeAndData();
    AppendStabsBlock(h, {&t});

    HunkDebugInfo info;
    std::string err;
    ASSERT_TRUE(ReadHunkDebugInfo(h.bytes, info, err)) << err;
    DebugSymbols syms;
    DebugLines lines;
    std::vector<MappedSection> sections;
    ASSERT_TRUE(BuildHunkDebugReaders(info, syms, lines, sections));
    EXPECT_EQ(lines.ResolveLine(0x12)->line, 20u);
    EXPECT_EQ(lines.ResolveLine(0x12)->file, "/src/main.c");
    EXPECT_EQ(lines.ResolveLine(0x16)->line, 21u);
    EXPECT_TRUE(FindSymbol(syms, "main"));
    EXPECT_FALSE(FindSymbol(syms, "_main"));
    ASSERT_TRUE(FindSymbol(syms, "_start"));
    ASSERT_TRUE(FindSymbol(syms, "_counter"));
    EXPECT_EQ(FindSymbol(syms, "_counter")->address, 0x40u);
    EXPECT_FALSE(FindSymbol(syms, "crt0.o"));
}

TEST(HunkDebugInfo, FunctionRelativeStabLines)
{
    StabTable t(StabTable::Style::Unit, "rel.c");
    t.S("/src/rel.c", kNSo, 0, 0)
        .S("f:F1", kNFun, 0, 0x20)
        .S("", kNSline, 3, 0)
        .S("", kNSline, 4, 6)
        .S("", kNFun, 0, 0x10)
        .S("g:F1", kNFun, 0, 0x30)
        .S("", kNSline, 9, 0)
        .S("", kNSline, 10, 4)
        .S("", kNFun, 0, 0x10);
    Hunk h = CodeAndData();
    AppendStabsBlock(h, {&t});

    HunkDebugInfo info;
    std::string err;
    ASSERT_TRUE(ReadHunkDebugInfo(h.bytes, info, err)) << err;
    DebugSymbols syms;
    DebugLines lines;
    std::vector<MappedSection> sections;
    ASSERT_TRUE(BuildHunkDebugReaders(info, syms, lines, sections));
    EXPECT_EQ(lines.ResolveLine(0x20)->line, 3u);
    EXPECT_EQ(lines.ResolveLine(0x26)->line, 4u);
    EXPECT_EQ(lines.ResolveLine(0x34)->line, 10u);
}

TEST(HunkDebugInfo, ALineBlockBasedAtTheStabsMagicIsStillALineBlock)
{
    Hunk h;
    h.L(0x3F3).L(0).L(1).L(0).L(0).L(0x80);
    h.L(0x3E9).L(0x80);
    for (int i = 0; i < 0x80; ++i)
        h.L(0x4E714E71);
    h.Line("a.s", 0x10B, {{1, 0}});
    h.L(0x3F2);
    HunkDebugInfo info;
    std::string err;
    ASSERT_TRUE(ReadHunkDebugInfo(h.bytes, info, err)) << err;
    EXPECT_EQ(info.stabsBlocks, 0u);
    ASSERT_EQ(info.lines.size(), 1u);
    EXPECT_EQ(info.lines[0].rows[0].first, 0x10Bu);
}
