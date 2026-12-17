#include <gtest/gtest.h>

#include <cmath>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "../src/core/FrameProfile.h"
#include "../src/core/ProfileExport.h"
#include "../src/core/ProgramSymbols.h"

using adm::core::ClassifyOpcode;
using adm::core::FrameProfiler;
using adm::core::MakeSymbolResolver;
using adm::core::ProfileInstr;
using adm::core::ProfileRegionOf;
using adm::core::ProgramSymbol;
using adm::core::TraceCf;

namespace {

ProgramSymbol Sym(const char* name, uint32_t addr, uint32_t size,
                  ProgramSymbol::Kind kind = ProgramSymbol::Kind::Function)
{
    ProgramSymbol s;
    s.name = name;
    s.address = addr;
    s.size = size;
    s.kind = kind;
    return s;
}

std::vector<ProgramSymbol> Symbols()
{
    return {Sym("main", 0x1000, 0x100), Sym("sub", 0x2000, 0x40),
            Sym("table", 0x3000, 0x100, ProgramSymbol::Kind::Data)};
}

ProfileInstr I(uint32_t pc, uint16_t op, uint32_t cycle, uint8_t len = 2)
{
    ProfileInstr p;
    p.pc = pc;
    p.op = op;
    p.cycle = cycle;
    p.len = len;
    p.sp = 0x7FF00;
    return p;
}

// main calls sub, then a Kickstart routine; 70 colour clocks from the first instruction to the
// last.
std::vector<ProfileInstr> Frame(uint32_t base)
{
    return {
        I(0x1000, 0x4E71, base + 0),     // NOP          main  4
        I(0x1002, 0x4EB9, base + 4, 6),  // JSR sub      main  16
        I(0x2000, 0x4E71, base + 20),    // NOP          sub   4
        I(0x2002, 0x4E75, base + 24),    // RTS          sub   16
        I(0x1008, 0x4E71, base + 40),    // NOP          main  4
        I(0x100A, 0x4EAE, base + 44, 4), // JSR -x(A6)   main  16
        I(0xF80100, 0x4E75, base + 60),  // RTS          ROM   10
        I(0x100E, 0x4E71, base + 70),    // NOP          main  (the last: 0)
    };
}

} // namespace

TEST(FrameProfile, OpcodesClassify)
{
    EXPECT_EQ(ClassifyOpcode(0x4E75), TraceCf::Return); // RTS
    EXPECT_EQ(ClassifyOpcode(0x4E73), TraceCf::Return); // RTE
    EXPECT_EQ(ClassifyOpcode(0x6100), TraceCf::Call);   // BSR.W
    EXPECT_EQ(ClassifyOpcode(0x61FE), TraceCf::Call);   // BSR.S
    EXPECT_EQ(ClassifyOpcode(0x4EB9), TraceCf::Call);   // JSR abs.l
    EXPECT_EQ(ClassifyOpcode(0x4EAE), TraceCf::Call);   // JSR d16(A6)
    EXPECT_EQ(ClassifyOpcode(0x4EF9), TraceCf::Jump);   // JMP abs.l
    EXPECT_EQ(ClassifyOpcode(0x6000), TraceCf::Branch); // BRA
    EXPECT_EQ(ClassifyOpcode(0x66FE), TraceCf::Branch); // BNE.S
    EXPECT_EQ(ClassifyOpcode(0x51C8), TraceCf::Branch); // DBF D0
    EXPECT_EQ(ClassifyOpcode(0x4E71), TraceCf::Seq);    // NOP
    EXPECT_EQ(ClassifyOpcode(0x0839), TraceCf::Seq);    // BTST #n,abs
    EXPECT_EQ(ClassifyOpcode(0x4E4F), TraceCf::Seq);    // TRAP #15: an exception, not a call
}

TEST(FrameProfile, SymbolsNameFunctionsAndRegionsTheRest)
{
    const auto resolve = MakeSymbolResolver(Symbols());
    EXPECT_EQ(resolve(0x1000).name, "main");
    EXPECT_EQ(resolve(0x10FF).name, "main");
    EXPECT_TRUE(resolve(0x1004).symbol);
    EXPECT_EQ(resolve(0x1100).name, "[chip RAM]"); // past main's size
    EXPECT_EQ(resolve(0x3004).name, "[chip RAM]"); // data symbols are not functions
    EXPECT_EQ(resolve(0xF80100).name, "[Kickstart ROM]");
    EXPECT_EQ(ProfileRegionOf(0x200000).name, "[fast RAM]");
    EXPECT_EQ(ProfileRegionOf(0x08000000).name, "[fast RAM]");
    EXPECT_EQ(ProfileRegionOf(0xC01000).name, "[slow RAM]");

    // An assembler program has labels only: they name the code instead.
    const auto labels = MakeSymbolResolver({Sym("start", 0x4000, 0, ProgramSymbol::Kind::Label),
                                            Sym("vbl", 0x4100, 0, ProgramSymbol::Kind::Label)});
    EXPECT_EQ(labels(0x40FE).name, "start");
    EXPECT_EQ(labels(0x4102).name, "vbl");
}

TEST(FrameProfile, SelfTimeByFunctionAndByCallStack)
{
    FrameProfiler prof(MakeSymbolResolver(Symbols()));
    const auto& rec = prof.AddFrame(7, Frame(1000), false);
    EXPECT_EQ(rec.frame, 7u);
    EXPECT_EQ(rec.instructions, 8u);
    EXPECT_EQ(rec.cycles, 70u);
    ASSERT_EQ(rec.functions.size(), 3u);
    EXPECT_EQ(rec.functions[0], (std::pair<std::string, uint64_t>{"main", 40}));
    EXPECT_EQ(rec.functions[1], (std::pair<std::string, uint64_t>{"sub", 20}));
    EXPECT_EQ(rec.functions[2], (std::pair<std::string, uint64_t>{"[Kickstart ROM]", 10}));
    ASSERT_EQ(rec.stacks.size(), 3u);
    EXPECT_EQ(rec.stacks[0], (std::pair<std::string, uint64_t>{"main", 40}));
    EXPECT_EQ(rec.stacks[1], (std::pair<std::string, uint64_t>{"main;sub", 20}));
    EXPECT_EQ(rec.stacks[2], (std::pair<std::string, uint64_t>{"main;[Kickstart ROM]", 10}));

    const auto line = FrameProfiler::FrameJson(rec, 2);
    EXPECT_EQ(line["frame"], 7);
    EXPECT_EQ(line["functions"].size(), 2u);
    EXPECT_EQ(line["stacks"][1][0], "main;sub");
    EXPECT_FALSE(line.contains("overflow"));
}

TEST(FrameProfile, FramesAddUp)
{
    FrameProfiler prof(MakeSymbolResolver(Symbols()));
    prof.AddFrame(1, Frame(1000), false);
    prof.AddFrame(2, Frame(80000), true);
    EXPECT_EQ(prof.Frames(), 2u);
    EXPECT_EQ(prof.TotalCycles(), 140u);

    const auto s = prof.SummaryJson(10);
    EXPECT_EQ(s["frames"], 2);
    EXPECT_EQ(s["instructions"], 16);
    EXPECT_EQ(s["overflowFrames"], 1);
    EXPECT_EQ(s["functions"][0]["name"], "main");
    EXPECT_EQ(s["functions"][0]["cycles"], 80);
    EXPECT_NEAR(s["functions"][0]["percent"].get<double>(), 80.0 * 100 / 140, 1e-9);
    EXPECT_EQ(s["stacks"][1]["stack"], "main;sub");
    // The hottest instructions: the JSRs and the RTS of sub, 32 clocks each over two frames.
    EXPECT_EQ(s["pcs"][0]["cycles"], 32);
    EXPECT_EQ(s["pcs"][0]["where"].get<std::string>().rfind("main+$", 0), 0u);

    // speedscope: the stacks, weighted by self time in microseconds.
    const auto doc = nlohmann::json::parse(prof.Speedscope("t"));
    const auto& p = doc["profiles"][0];
    EXPECT_EQ(p["type"], "sampled");
    double sum = 0;
    for (const auto& w : p["weights"])
        sum += w.get<double>();
    EXPECT_NEAR(sum, 140 * adm::core::profile_export::kCckMicroseconds, 1e-9);
    ASSERT_EQ(p["samples"].size(), 3u);
}

TEST(FrameProfile, WithoutSymbolsTimeGoesToRegions)
{
    FrameProfiler prof;
    const auto& rec = prof.AddFrame(1, Frame(0), false);
    ASSERT_EQ(rec.functions.size(), 2u);
    EXPECT_EQ(rec.functions[0].first, "[chip RAM]");
    EXPECT_EQ(rec.functions[0].second, 60u);
    // The calls still nest: chip RAM calling chip RAM, and the ROM.
    EXPECT_EQ(rec.stacks[0].first, "[chip RAM]");
    EXPECT_EQ(rec.stacks[1].first, "[chip RAM];[chip RAM]");
}

TEST(FrameProfile, AnEmptyFrameCounts)
{
    FrameProfiler prof;
    const auto& rec = prof.AddFrame(3, {}, false);
    EXPECT_EQ(rec.cycles, 0u);
    EXPECT_TRUE(rec.functions.empty());
    EXPECT_EQ(prof.Frames(), 1u);
}
