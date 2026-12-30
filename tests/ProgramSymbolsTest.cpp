// The Symbols window's model: every ELF symbol kind (DebugSymbols::AllSymbols), HUNK_SYMBOL
// entries from a plain hunk executable, and the user's labels, merged and placed at runtime
// addresses.

#include <gtest/gtest.h>

#include <cstring>
#include <string>
#include <vector>

#include "core/DebugSymbols.h"
#include "core/ElfHunkMap.h"
#include "core/HunkParser.h"
#include "core/MemoryAnnotations.h"
#include "core/ProgramSymbols.h"
#include "core/SourceDebugContext.h"

using adm::core::AmigaSegment;
using adm::core::Annotation;
using adm::core::CollectProgramSymbols;
using adm::core::DebugSymbols;
using adm::core::ElfSymbol;
using adm::core::FindSymbolByName;
using adm::core::FindSymbolForAddress;
using adm::core::HunkParser;
using adm::core::HunkSymbolSet;
using adm::core::ProgramSymbol;
using adm::core::SourceDebugContext;
using adm::core::SymbolFilter;

namespace {

void Put16(std::vector<uint8_t>& b, size_t off, uint16_t v)
{
    b[off] = static_cast<uint8_t>(v >> 8);
    b[off + 1] = static_cast<uint8_t>(v);
}

void Put32(std::vector<uint8_t>& b, size_t off, uint32_t v)
{
    for (int i = 0; i < 4; ++i)
        b[off + i] = static_cast<uint8_t>(v >> (24 - 8 * i));
}

void Append32(std::vector<uint8_t>& b, uint32_t v)
{
    b.resize(b.size() + 4);
    Put32(b, b.size() - 4, v);
}

struct Sym
{
    const char* name;
    uint32_t value;
    uint32_t size;
    uint8_t type; // STT_*
    uint8_t bind; // STB_*
    uint16_t shndx;
};

// A big-endian ELF32 with sections: 0 null, 1 .text, 2 .data, 3 .symtab, 4 .strtab,
// 5 .shstrtab. Only the headers and the three tables carry bytes.
std::vector<uint8_t> MakeSymbolElf(const std::vector<Sym>& syms)
{
    std::vector<uint8_t> strtab{0};
    std::vector<uint32_t> nameOffs;
    for (const auto& s : syms) {
        nameOffs.push_back(static_cast<uint32_t>(strtab.size()));
        strtab.insert(strtab.end(), s.name, s.name + std::strlen(s.name) + 1);
    }
    const char* secNames[] = {"", ".text", ".data", ".symtab", ".strtab", ".shstrtab"};
    std::vector<uint8_t> shstr;
    std::vector<uint32_t> secNameOffs;
    for (const char* n : secNames) {
        secNameOffs.push_back(static_cast<uint32_t>(shstr.size()));
        shstr.insert(shstr.end(), n, n + std::strlen(n) + 1);
    }
    // symtab: the null symbol, then ours.
    std::vector<uint8_t> symtab(16, 0);
    for (size_t i = 0; i < syms.size(); ++i) {
        std::vector<uint8_t> e(16, 0);
        Put32(e, 0, nameOffs[i]);
        Put32(e, 4, syms[i].value);
        Put32(e, 8, syms[i].size);
        e[12] = static_cast<uint8_t>((syms[i].bind << 4) | syms[i].type);
        Put16(e, 14, syms[i].shndx);
        symtab.insert(symtab.end(), e.begin(), e.end());
    }

    std::vector<uint8_t> elf(52, 0);
    elf[0] = 0x7f;
    elf[1] = 'E';
    elf[2] = 'L';
    elf[3] = 'F';
    elf[4] = 1; // 32-bit
    elf[5] = 2; // big-endian
    elf[6] = 1;
    const size_t symOff = elf.size();
    elf.insert(elf.end(), symtab.begin(), symtab.end());
    const size_t strOff = elf.size();
    elf.insert(elf.end(), strtab.begin(), strtab.end());
    const size_t shstrOff = elf.size();
    elf.insert(elf.end(), shstr.begin(), shstr.end());
    while (elf.size() % 4)
        elf.push_back(0);
    const size_t shoff = elf.size();
    elf.resize(shoff + 6 * 40, 0);
    auto sh = [&](int i, uint32_t type, size_t off, size_t size, uint32_t link, uint32_t ent,
                  uint32_t flags = 0) {
        const size_t h = shoff + static_cast<size_t>(i) * 40;
        Put32(elf, h + 0, secNameOffs[static_cast<size_t>(i)]);
        Put32(elf, h + 4, type);
        Put32(elf, h + 8, flags);
        Put32(elf, h + 16, static_cast<uint32_t>(off));
        Put32(elf, h + 20, static_cast<uint32_t>(size));
        Put32(elf, h + 24, link);
        Put32(elf, h + 36, ent);
    };
    sh(1, 1, 0, 0, 0, 0, 0x6); // PROGBITS, ALLOC|EXECINSTR, no bytes needed
    sh(2, 1, 0, 0, 0, 0, 0x3); // WRITE|ALLOC
    sh(3, 2, symOff, symtab.size(), 4, 16);
    sh(4, 3, strOff, strtab.size(), 0, 0);
    sh(5, 3, shstrOff, shstr.size(), 0, 0);
    Put32(elf, 0x20, static_cast<uint32_t>(shoff));
    Put16(elf, 0x2e, 40);
    Put16(elf, 0x30, 6);
    Put16(elf, 0x32, 5);
    return elf;
}

constexpr uint8_t kNoType = 0, kObject = 1, kFunc = 2, kSection = 3, kFile = 4;
constexpr uint8_t kLocal = 0, kGlobal = 1, kWeak = 2;

const std::vector<Sym> kSyms = {
    {"main", 0x100, 0x40, kFunc, kGlobal, 1},
    {"helper", 0x140, 0x10, kFunc, kLocal, 1},
    {"loop", 0x120, 0, kNoType, kLocal, 1},
    {"counter", 0x10, 4, kObject, kWeak, 2},
    {".L5", 0x130, 0, kNoType, kLocal, 1},       // compiler local: dropped
    {"printf", 0, 0, kFunc, kGlobal, 0},         // undefined: dropped
    {"SysBase", 4, 0, kNoType, kGlobal, 0xfff1}, // absolute: dropped
    {"a.c", 0, 0, kFile, kLocal, 0xfff1},        // file: dropped
    {"", 0, 0, kSection, kLocal, 1},             // section: dropped
};

// Hunk executable: CODE (2 longs) with symbols "go" @0 and "loop" @4, DATA (1 long) with
// "table" @0.
std::vector<uint8_t> MakeHunkExe(bool withSymbols, uint32_t shortRelocType = 0)
{
    std::vector<uint8_t> b;
    Append32(b, 0x3F3); // HUNK_HEADER
    Append32(b, 0);     // no resident libraries
    Append32(b, 2);     // table size
    Append32(b, 0);     // first
    Append32(b, 1);     // last
    Append32(b, 2);     // hunk 0: 2 longs
    Append32(b, 1);     // hunk 1: 1 long
    Append32(b, 0x3E9); // HUNK_CODE
    Append32(b, 2);
    Append32(b, 0x4E714E71);
    Append32(b, 0x4E754E75);
    if (shortRelocType) {
        // 16-bit words: 2 offsets into hunk 0, then the terminator - five words, padded.
        Append32(b, shortRelocType);
        b.insert(b.end(), {0, 2, 0, 0, 0, 2, 0, 4, 0, 0, 0, 0});
    }
    if (withSymbols) {
        Append32(b, 0x3F0); // HUNK_SYMBOL
        Append32(b, 1);
        b.insert(b.end(), {'g', 'o', 0, 0});
        Append32(b, 0);
        Append32(b, 1);
        b.insert(b.end(), {'l', 'o', 'o', 'p'});
        Append32(b, 4);
        Append32(b, 0);
    }
    Append32(b, 0x3F2); // HUNK_END
    Append32(b, 0x3EA); // HUNK_DATA
    Append32(b, 1);
    Append32(b, 0x12345678);
    if (withSymbols) {
        Append32(b, 0x3F0);
        Append32(b, 2);
        b.insert(b.end(), {'t', 'a', 'b', 'l', 'e', 0, 0, 0});
        Append32(b, 0);
        Append32(b, 0);
    }
    Append32(b, 0x3F2);
    return b;
}

} // namespace

TEST(ElfAllSymbolsTest, KeepsFunctionsObjectsAndLabels)
{
    DebugSymbols syms;
    ASSERT_TRUE(syms.LoadFromElf(MakeSymbolElf(kSyms)));
    // The profiler's view is unchanged: functions only (undefined ones included, as before).
    ASSERT_NE(syms.ResolvePc(0x104), nullptr);
    EXPECT_EQ(syms.ResolvePc(0x104)->name, "main");
    for (const auto& fn : syms.Functions())
        EXPECT_NE(fn.name, "counter");

    const auto& all = syms.AllSymbols();
    ASSERT_EQ(all.size(), 4u);
    // Sorted by address.
    EXPECT_EQ(all[0].name, "counter");
    EXPECT_EQ(all[0].kind, ElfSymbol::Kind::Object);
    EXPECT_TRUE(all[0].global); // weak counts as global
    EXPECT_EQ(all[0].section, ".data");
    EXPECT_EQ(all[1].name, "main");
    EXPECT_EQ(all[1].kind, ElfSymbol::Kind::Function);
    EXPECT_EQ(all[1].size, 0x40u);
    EXPECT_EQ(all[1].section, ".text");
    EXPECT_EQ(all[2].name, "loop");
    EXPECT_EQ(all[2].kind, ElfSymbol::Kind::Label);
    EXPECT_FALSE(all[2].global);
    EXPECT_EQ(all[3].name, "helper");
}

TEST(ElfAllSymbolsTest, ClearedWithTheFunctions)
{
    DebugSymbols syms;
    ASSERT_TRUE(syms.LoadFromElf(MakeSymbolElf(kSyms)));
    syms.Clear();
    EXPECT_TRUE(syms.AllSymbols().empty());
    // No functions, only data and labels (an assembler's ELF): it still loads.
    ASSERT_TRUE(syms.LoadFromElf(
        MakeSymbolElf({{"x", 0x10, 4, kObject, kGlobal, 2}, {"start", 0, 0, kNoType, kLocal, 1}})));
    EXPECT_TRUE(syms.IsLoaded());
    EXPECT_EQ(syms.FunctionCount(), 0u);
    EXPECT_EQ(syms.AllSymbols().size(), 2u);
    EXPECT_EQ(syms.ResolvePc(0x10), nullptr);
    // Nothing named at all: still a failure.
    EXPECT_FALSE(syms.LoadFromElf(MakeSymbolElf({{"a.c", 0, 0, kFile, kLocal, 0xfff1}})));
    EXPECT_FALSE(syms.IsLoaded());
}

TEST(HunkSymbolSetTest, ReadsSymbolsPerHunk)
{
    HunkSymbolSet set;
    std::string error;
    ASSERT_TRUE(HunkSymbolSet::FromExecutable(MakeHunkExe(true), set, error)) << error;
    ASSERT_EQ(set.entries.size(), 3u);
    EXPECT_EQ(set.entries[0].name, "go");
    EXPECT_EQ(set.entries[0].hunk, 0);
    EXPECT_EQ(set.entries[1].name, "loop");
    EXPECT_EQ(set.entries[1].offset, 4u);
    EXPECT_EQ(set.entries[2].name, "table");
    EXPECT_EQ(set.entries[2].hunk, 1);
    ASSERT_EQ(set.hunkKinds.size(), 2u);
    EXPECT_EQ(set.hunkKinds[0], "CODE");
    EXPECT_EQ(set.hunkKinds[1], "DATA");
    EXPECT_FALSE(set.Placed());
}

TEST(HunkSymbolSetTest, ReadsPastShortRelocations)
{
    // vasm writes RELOC32SHORT as $3F7 (HUNK_DREL32) in executables, as LoadSeg V37+ reads it;
    // $3FC is the other spelling. Both are 16-bit words, padded once at the end of the block.
    for (uint32_t type : {0x3F7u, 0x3FCu}) {
        HunkSymbolSet set;
        std::string error;
        ASSERT_TRUE(HunkSymbolSet::FromExecutable(MakeHunkExe(true, type), set, error))
            << std::hex << type << ": " << error;
        EXPECT_EQ(set.entries.size(), 3u);
    }
}

TEST(HunkSymbolSetTest, RefusesAnExecutableWithoutSymbols)
{
    HunkSymbolSet set;
    std::string error;
    EXPECT_FALSE(HunkSymbolSet::FromExecutable(MakeHunkExe(false), set, error));
    EXPECT_NE(error.find("HUNK_SYMBOL"), std::string::npos) << error;
    EXPECT_FALSE(HunkSymbolSet::FromExecutable({1, 2, 3, 4}, set, error));
}

// A header's first..last load range is checked against its table: first 0 and last $7FFFFFFF
// would ask for 2^31 hunks, and first 2, last 0 wraps to $FFFFFFFF. Both are refused with an
// error, not a bad_alloc out of the Symbols window's Load Executable button.
TEST(ProgramSymbolsTest, FromExecutableRejectsBadHunkRange)
{
    struct Range
    {
        uint32_t first;
        uint32_t last;
    };
    for (const Range r : {Range{0, 0x7FFFFFFF}, Range{2, 0}}) {
        std::vector<uint8_t> b;
        Append32(b, 0x3F3); // HUNK_HEADER
        Append32(b, 0);     // no resident libraries
        Append32(b, 1);     // table size
        Append32(b, r.first);
        Append32(b, r.last);
        Append32(b, 1);     // hunk 0: 1 long
        Append32(b, 0x3E9); // HUNK_CODE
        Append32(b, 1);
        Append32(b, 0x4E754E75);
        Append32(b, 0x3F0); // HUNK_SYMBOL: "go" @0
        Append32(b, 1);
        b.insert(b.end(), {'g', 'o', 0, 0});
        Append32(b, 0);
        Append32(b, 0);
        Append32(b, 0x3F2); // HUNK_END

        // The header is refused by the parser itself. Asserted first, so that a parser that
        // let it through stops the test here rather than allocating gigabytes below.
        ASSERT_FALSE(HunkParser::Parse(b).success) << std::hex << r.first << ".." << r.last;
        HunkSymbolSet set;
        std::string error;
        bool ok = true;
        EXPECT_NO_THROW(ok = HunkSymbolSet::FromExecutable(b, set, error));
        EXPECT_FALSE(ok);
        EXPECT_FALSE(error.empty());
        EXPECT_TRUE(set.hunkKinds.empty());
    }
}

TEST(ProgramSymbolsTest, PlacesHunkSymbolsAtTheirSegments)
{
    HunkSymbolSet set;
    std::string error;
    ASSERT_TRUE(HunkSymbolSet::FromExecutable(MakeHunkExe(true), set, error)) << error;

    auto unplaced = CollectProgramSymbols(nullptr, &set, nullptr);
    ASSERT_EQ(unplaced.size(), 3u);
    for (const auto& s : unplaced)
        EXPECT_FALSE(s.address.has_value());

    set.segments = {AmigaSegment{0x20000, 8}, AmigaSegment{0x30000, 4}};
    auto placed = CollectProgramSymbols(nullptr, &set, nullptr);
    ASSERT_EQ(placed.size(), 3u);
    EXPECT_EQ(placed[0].name, "go");
    EXPECT_EQ(*placed[0].address, 0x20000u);
    EXPECT_EQ(placed[0].kind, ProgramSymbol::Kind::Label);
    EXPECT_EQ(placed[0].section, "hunk 0 CODE");
    EXPECT_EQ(*placed[1].address, 0x20004u);
    EXPECT_EQ(placed[2].name, "table");
    EXPECT_EQ(*placed[2].address, 0x30000u);
    EXPECT_EQ(placed[2].kind, ProgramSymbol::Kind::Data);
}

TEST(ProgramSymbolsTest, MergesElfAndUserLabels)
{
    DebugSymbols syms;
    ASSERT_TRUE(syms.LoadFromElf(MakeSymbolElf(kSyms)));
    SourceDebugContext ctx;
    ctx.symbols = &syms;
    ctx.segments = {AmigaSegment{0x40000, 0x1000}}; // the code hunk's base

    std::map<uint32_t, Annotation> labels;
    labels[0xDFF180].label = "COLOR00";
    labels[0x400].comment = "a comment, not a label";

    const auto all = CollectProgramSymbols(&ctx, nullptr, &labels);
    ASSERT_EQ(all.size(), 5u);
    const ProgramSymbol* main = FindSymbolByName(all, "main");
    ASSERT_NE(main, nullptr);
    EXPECT_EQ(*main->address, 0x40100u);
    const ProgramSymbol* color = FindSymbolByName(all, "color00"); // case-insensitive
    ASSERT_NE(color, nullptr);
    EXPECT_EQ(color->kind, ProgramSymbol::Kind::UserLabel);
    EXPECT_EQ(*color->address, 0xDFF180u);
    EXPECT_EQ(FindSymbolByName(all, "nope"), nullptr);
}

TEST(ProgramSymbolsTest, PlacesElfSymbolsByTheirOwnSection)
{
    // An assembler's ELF starts every section at link address 0. "counter" at $10 is in .data
    // and must land at the data hunk, not at the code hunk's base + $10.
    DebugSymbols syms;
    ASSERT_TRUE(syms.LoadFromElf(MakeSymbolElf(kSyms)));
    adm::core::ElfHunkMap map;
    adm::core::MappedSection text;
    text.name = ".text";
    text.size = 0x200;
    adm::core::MappedSection data;
    data.name = ".data";
    data.size = 0x40;
    map.SetSections({text, data});
    map.Place(0, 0x20000);
    map.Place(1, 0x60000);
    SourceDebugContext ctx;
    ctx.symbols = &syms;
    ctx.hunkMap = &map;

    const auto all = CollectProgramSymbols(&ctx, nullptr, nullptr);
    const ProgramSymbol* counter = FindSymbolByName(all, "counter");
    ASSERT_NE(counter, nullptr);
    ASSERT_TRUE(counter->address.has_value());
    EXPECT_EQ(*counter->address, 0x60010u);
    const ProgramSymbol* main = FindSymbolByName(all, "main");
    ASSERT_NE(main, nullptr);
    EXPECT_EQ(*main->address, 0x20100u);
    // A plain label is code in an executable section, data anywhere else.
    const ProgramSymbol* loop = FindSymbolByName(all, "loop");
    ASSERT_NE(loop, nullptr);
    EXPECT_EQ(loop->kind, ProgramSymbol::Kind::Label);
}

TEST(ProgramSymbolsTest, APlainLabelOutsideTheCodeIsData)
{
    DebugSymbols syms;
    ASSERT_TRUE(syms.LoadFromElf(MakeSymbolElf(
        {{"table", 0x20, 0, kNoType, kLocal, 2}, {"start", 0, 0, kNoType, kLocal, 1}})));
    SourceDebugContext ctx;
    ctx.symbols = &syms;
    const auto all = CollectProgramSymbols(&ctx, nullptr, nullptr);
    EXPECT_EQ(FindSymbolByName(all, "table")->kind, ProgramSymbol::Kind::Data);
    EXPECT_EQ(FindSymbolByName(all, "start")->kind, ProgramSymbol::Kind::Label);
}

TEST(ProgramSymbolsTest, FindsTheSymbolForAnAddress)
{
    DebugSymbols syms;
    ASSERT_TRUE(syms.LoadFromElf(MakeSymbolElf(kSyms)));
    SourceDebugContext ctx;
    ctx.symbols = &syms;
    ctx.segments = {AmigaSegment{0x40000, 0x1000}};
    const auto all = CollectProgramSymbols(&ctx, nullptr, nullptr);

    uint32_t off = 0;
    // Inside main ($100-$13F), past the unsized "loop" at $120: the sized function wins.
    const ProgramSymbol* s = FindSymbolForAddress(all, 0x40124, off);
    ASSERT_NE(s, nullptr);
    EXPECT_EQ(s->name, "main");
    EXPECT_EQ(off, 0x24u);
    s = FindSymbolForAddress(all, 0x40144, off);
    ASSERT_NE(s, nullptr);
    EXPECT_EQ(s->name, "helper");
    EXPECT_EQ(FindSymbolForAddress(all, 0x100, off), nullptr); // before everything
}

TEST(ProgramSymbolsTest, FilterByKindAndText)
{
    ProgramSymbol fn;
    fn.name = "DrawCopper";
    fn.kind = ProgramSymbol::Kind::Function;
    ProgramSymbol data;
    data.name = "copperList";
    data.kind = ProgramSymbol::Kind::Data;

    SymbolFilter f;
    f.text = "COPPER";
    EXPECT_TRUE(f.Matches(fn));
    EXPECT_TRUE(f.Matches(data));
    f.data = false;
    EXPECT_FALSE(f.Matches(data));
    f.text = "blit";
    EXPECT_FALSE(f.Matches(fn));
}
