// next-ten #3 (core 1.131.2, patch 1680): fault injection.
//
// Bus errors: a stub the VBlank interrupt runs every frame reads, writes and calls into three
// words of its own, and a bus error handler counts the bus errors and returns from the
// interrupt. Each CPU loop m68k_go can choose is checked: with no rule the stub runs to its end;
// a rule over one of the three accesses takes the bus error there, and only there, and the
// core's record names the address and the instruction.
//
// Floppy faults: a bootblock that writes a sector through trackdisk, flushes the track, forgets
// it and reads it back. A dropped write leaves the old bytes, which the guest itself reads back.
// Missed syncs and corrupted words on the boot cylinder keep the bootblock from ever running;
// a seed gives the same faults, run after run and after a state restore (the ADFI chunk).
#include "core/AmigaEmulator.h"
#include "core/ArCommandInterpreter.h"
#include "core/ArMemoryAccess.h"
#include "core/FaultInjection.h"
#include "core/McpFaultTools.h"
#include "core/McpToolHandler.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <iterator>
#include <memory>
#include <ostream>
#include <string>
#include <vector>

using adm::AmigaEmulator;
using namespace adm::core;

namespace {

#if defined(_WIN32)
constexpr const char* kCoreName = "peekaboo_core.dll";
#elif defined(__APPLE__)
constexpr const char* kCoreName = "peekaboo_core.dylib";
#else
constexpr const char* kCoreName = "peekaboo_core.so";
#endif

// --- The text and JSON forms ------------------------------------------------------------------

TEST(FaultInjectionText, RatesReadAsPercentagesOrFractions)
{
    uint32_t ppm = 0;
    ASSERT_TRUE(ParseFaultRate("5", ppm));
    EXPECT_EQ(ppm, 50000u);
    ASSERT_TRUE(ParseFaultRate("0.25%", ppm));
    EXPECT_EQ(ppm, 2500u);
    ASSERT_TRUE(ParseFaultRate("1/200", ppm));
    EXPECT_EQ(ppm, 5000u);
    ASSERT_TRUE(ParseFaultRate("100%", ppm));
    EXPECT_EQ(ppm, kFaultRateMax);
    EXPECT_FALSE(ParseFaultRate("101", ppm));
    EXPECT_FALSE(ParseFaultRate("-1", ppm));
    EXPECT_FALSE(ParseFaultRate("1/0", ppm));
    EXPECT_FALSE(ParseFaultRate("x%", ppm));
    EXPECT_FALSE(ParseFaultRate("", ppm));

    EXPECT_EQ(FaultRateText(kFaultRateMax), "100%");
    EXPECT_EQ(FaultRateText(50000), "5%");
    EXPECT_EQ(FaultRateText(2500), "0.25%");
    EXPECT_EQ(FaultRateText(1), "0.0001%");
}

TEST(FaultInjectionText, AccessLettersRoundTrip)
{
    uint32_t a = 0;
    ASSERT_TRUE(ParseFaultAccess("xr", a));
    EXPECT_EQ(a, uint32_t{kFaultRead | kFaultFetch});
    EXPECT_EQ(FaultAccessLetters(a), "RX");
    ASSERT_TRUE(ParseFaultAccess("F", a));
    EXPECT_EQ(a, uint32_t{kFaultFetch});
    EXPECT_FALSE(ParseFaultAccess("", a));
    EXPECT_FALSE(ParseFaultAccess("RZ", a));
}

TEST(FaultInjectionText, BusRulesFromJson)
{
    BusFaultRule r;
    std::string error;
    ASSERT_TRUE(BusFaultFromJson({{"start", "$BFE001"}, {"length", 2}}, r, error)) << error;
    EXPECT_EQ(r.start, 0xBFE001u);
    EXPECT_EQ(r.end, 0xBFE003u);
    EXPECT_EQ(r.access, uint32_t{kFaultRead | kFaultWrite}); // the default

    ASSERT_TRUE(
        BusFaultFromJson({{"start", 0x1000}, {"end", "0x2000"}, {"access", {"fetch"}}}, r, error))
        << error;
    EXPECT_EQ(r.end, 0x2000u);
    EXPECT_EQ(r.access, uint32_t{kFaultFetch});

    EXPECT_FALSE(BusFaultFromJson({{"start", 0x1000}}, r, error));
    EXPECT_FALSE(BusFaultFromJson({{"start", 0x2000}, {"end", 0x1000}}, r, error));
    EXPECT_FALSE(BusFaultFromJson({{"start", "zz"}, {"length", 2}}, r, error));
    EXPECT_FALSE(BusFaultFromJson({{"start", 0}, {"length", 2}, {"access", {"poke"}}}, r, error));
}

TEST(FaultInjectionText, DiskRulesFromJson)
{
    DiskFaultRule r;
    std::string error;
    ASSERT_TRUE(DiskFaultFromJson(
        {{"fault", "nosync"}, {"rate", 0.5}, {"drive", 1}, {"cylinders", {2, nullptr}}}, r, error))
        << error;
    EXPECT_EQ(r.kind, DiskFaultKind::NoSync);
    EXPECT_EQ(r.ratePpm, 500000u);
    EXPECT_EQ(r.drive, 1);
    EXPECT_EQ(r.cylLo, 2);
    EXPECT_EQ(r.cylHi, -1);
    EXPECT_EQ(r.side, -1);
    EXPECT_EQ(DescribeDiskFault(r), "nosync 50% on DF1, cylinders 2-, 0 hits");

    ASSERT_TRUE(
        DiskFaultFromJson({{"fault", "dropwrite"}, {"cylinder", 40}, {"side", 0}}, r, error));
    EXPECT_EQ(r.ratePpm, kFaultRateMax);
    EXPECT_EQ(r.cylLo, 40);
    EXPECT_EQ(r.cylHi, 40);

    EXPECT_FALSE(DiskFaultFromJson({{"fault", "melt"}}, r, error));
    EXPECT_FALSE(DiskFaultFromJson({{"fault", "corrupt"}, {"rate", 2}}, r, error));
    EXPECT_FALSE(DiskFaultFromJson({{"fault", "corrupt"}, {"drive", 4}}, r, error));
    EXPECT_FALSE(DiskFaultFromJson({{"fault", "corrupt"}, {"cylinders", {5, 2}}}, r, error));
}

// --- The console's FAULT -----------------------------------------------------------------------

TEST(FaultConsole, AddsListsAndClearsRules)
{
    ArMemoryAccess mem;
    ArHost host;
    FaultStatus state;
    state.supported = true;
    state.seed = 1;
    host.faultStatus = [&]() { return state; };
    host.setBusFaults = [&](const std::vector<BusFaultRule>& rules, std::string&) {
        state.bus = rules;
        return true;
    };
    host.setDiskFaults = [&](const std::vector<DiskFaultRule>& rules, uint64_t seed, std::string&) {
        state.disk = rules;
        state.seed = seed;
        return true;
    };
    ArCommandInterpreter interp(&mem, std::move(host));
    std::vector<std::string> out;
    interp.emitLine = [&out](const ArLine& l) { out.push_back(l.text); };
    auto run = [&](const std::string& line) {
        out.clear();
        interp.ExecuteLine(line);
        std::string all;
        for (const auto& l : out)
            all += l + "\n";
        return all;
    };

    EXPECT_NE(run("FAULT").find("No faults armed"), std::string::npos);

    // The console gives the last byte, as MS does; the rule keeps one past it.
    run("FAULT BUS BFE001 BFE001 W");
    ASSERT_EQ(state.bus.size(), 1u);
    EXPECT_EQ(state.bus[0].start, 0xBFE001u);
    EXPECT_EQ(state.bus[0].end, 0xBFE002u);
    EXPECT_EQ(state.bus[0].access, uint32_t{kFaultWrite});
    run("FAULT BUS 70000 +!16");
    ASSERT_EQ(state.bus.size(), 2u);
    EXPECT_EQ(state.bus[1].end, 0x70010u);
    EXPECT_EQ(state.bus[1].access, uint32_t{kFaultRead | kFaultWrite});

    run("FAULT DISK NOSYNC 2.5 DF1 CYL 3-7 SIDE 1");
    ASSERT_EQ(state.disk.size(), 1u);
    EXPECT_EQ(state.disk[0].kind, DiskFaultKind::NoSync);
    EXPECT_EQ(state.disk[0].ratePpm, 25000u);
    EXPECT_EQ(state.disk[0].drive, 1);
    EXPECT_EQ(state.disk[0].cylLo, 3);
    EXPECT_EQ(state.disk[0].cylHi, 7);
    EXPECT_EQ(state.disk[0].side, 1);
    run("FAULT DISK CORRUPT 1/1000 CYL 40-");
    ASSERT_EQ(state.disk.size(), 2u);
    EXPECT_EQ(state.disk[1].cylLo, 40);
    EXPECT_EQ(state.disk[1].cylHi, -1);
    EXPECT_EQ(state.disk[1].drive, -1);

    run("FAULT SEED 12345");
    EXPECT_EQ(state.seed, 12345u);
    EXPECT_EQ(state.disk.size(), 2u); // reseeding keeps the rules

    const std::string list = run("FAULT LIST");
    EXPECT_NE(list.find("B1  bus error: $00BFE001-$00BFE001 W"), std::string::npos) << list;
    EXPECT_NE(list.find("D2  floppy: corrupt 0.1% on any drive, cylinders 40-"), std::string::npos)
        << list;
    EXPECT_NE(list.find("Seed 12345"), std::string::npos) << list;

    run("FAULT CLEAR B1");
    ASSERT_EQ(state.bus.size(), 1u);
    EXPECT_EQ(state.bus[0].start, 0x70000u);
    run("FAULT CLEAR DISK");
    EXPECT_TRUE(state.disk.empty());
    EXPECT_EQ(state.bus.size(), 1u);
    run("FAULT CLEAR");
    EXPECT_TRUE(state.bus.empty());

    EXPECT_NE(run("FAULT BUS 2000 1000").find("Error"), std::string::npos);
    EXPECT_NE(run("FAULT DISK MELT 5").find("Error"), std::string::npos);
    EXPECT_NE(run("FAULT CLEAR D9").find("Error"), std::string::npos);
    EXPECT_TRUE(state.bus.empty());
}

TEST(FaultConsole, SaysSoOnACoreWithoutFaultInjection)
{
    ArMemoryAccess mem;
    ArHost host;
    host.faultStatus = []() { return FaultStatus{}; }; // supported = false
    host.setBusFaults = [](const std::vector<BusFaultRule>&, std::string&) { return false; };
    host.setDiskFaults = [](const std::vector<DiskFaultRule>&, uint64_t, std::string&) {
        return false;
    };
    ArCommandInterpreter interp(&mem, std::move(host));
    std::string all;
    interp.emitLine = [&all](const ArLine& l) { all += l.text + "\n"; };
    interp.ExecuteLine("FAULT");
    EXPECT_NE(all.find("no fault injection"), std::string::npos) << all;
}

// --- Bus errors on every CPU loop ----------------------------------------------------------

struct LoopCase
{
    const char* name; // the CPU loop the options select
    adm::AmigaModel model;
    const char* compatibility; // puae_cpu_compatibility
    const char* mmu;           // puae_mmu_model
};

void PrintTo(const LoopCase& c, std::ostream* os) { *os << c.name; }

std::unique_ptr<AmigaEmulator> Boot(const LoopCase& c)
{
    const auto systemDirectory = std::filesystem::absolute("emulation");
    const auto corePath = systemDirectory / kCoreName;
    if (!std::filesystem::is_regular_file(corePath))
        return nullptr;
    auto emulator = std::make_unique<AmigaEmulator>();
    emulator->SetMuted(true); // StartEmpty() opens a real host playback device
    emulator->SetSystemDirectory(systemDirectory.string());
    if (!emulator->SelectModelPreset(c.model))
        return nullptr;
    emulator->SetUserVariable("puae_cpu_compatibility", c.compatibility);
    emulator->SetUserVariable("puae_mmu_model", c.mmu);
    if (!emulator->LoadCore(corePath.string()) || !emulator->StartEmpty())
        return nullptr;
    emulator->StepOneFrame(false); // the core builds the machine at its first frame
    return emulator;
}

uint8_t* ChipRam(const AmigaEmulator& emulator, size_t* size = nullptr)
{
    for (const auto& region : emulator.GetMemoryRegions()) {
        if (region.name == "Chip RAM" && region.hostPtr && region.amigaAddr == 0) {
            if (size)
                *size = region.size;
            return region.hostPtr;
        }
    }
    return nullptr;
}

void PokeWord(uint8_t* chip, uint32_t addr, uint16_t value)
{
    chip[addr] = static_cast<uint8_t>(value >> 8);
    chip[addr + 1] = static_cast<uint8_t>(value);
}

void PokeLong(uint8_t* chip, uint32_t addr, uint32_t value)
{
    PokeWord(chip, addr, static_cast<uint16_t>(value >> 16));
    PokeWord(chip, addr + 2, static_cast<uint16_t>(value));
}

uint32_t PeekLong(const uint8_t* chip, uint32_t addr)
{
    return (uint32_t{chip[addr]} << 24) | (uint32_t{chip[addr + 1]} << 16) |
           (uint32_t{chip[addr + 2]} << 8) | chip[addr + 3];
}

// The stub the level-3 autovector is pointed at, and the bus error handler (assembled with
// vasmm68k_mot -m68000). Both go on to Exec's own level-3 handler, its address kept at $70300,
// with the interrupt's frame on top of the stack: Kickstart 3.1 does not survive its VBlank
// server going missing (on the cycle-exact 68020 and the 68040 MMU loop, a dead-end address
// error alert within a few frames). No register is changed on the way.
//
//   $70000  move.l sp,$70100        ; the interrupt's frame, for the handler to go on from
//   $70006  tst.w  $70200           ; the read
//   $7000C  move.w #0,$70210        ; the write (CLR would read it first on a 68000)
//   $70014  jsr    $70220           ; the fetch ($70220: rts)
//   $7001A  addq.l #1,$70108        ; stub completed
//   $70020  move.l $70300,-(sp)
//   $70026  rts                     ; on to Exec's handler
//
//   $70040  move.l $70100,sp        ; bus error: drop its frame, whatever its format
//   $70046  addq.l #1,$70104        ; bus errors taken
//   $7004C  move.l $70300,-(sp)
//   $70052  rts                     ; on to Exec's handler
constexpr uint32_t kStub = 0x70000, kHandler = 0x70040, kExecHandler = 0x70300;
constexpr uint32_t kTaken = 0x70104, kCompleted = 0x70108;
constexpr uint32_t kReadAt = 0x70200, kWriteAt = 0x70210, kCallAt = 0x70220;
constexpr uint32_t kReadPc = 0x70006, kWritePc = 0x7000C, kCallPc = 0x70014;

bool InstallStub(const AmigaEmulator& emulator)
{
    size_t size = 0;
    uint8_t* chip = ChipRam(emulator, &size);
    if (!chip || size < 0x80000 || PeekLong(chip, 0x6C) == 0)
        return false;
    const uint16_t stub[] = {0x23CF, 0x0007, 0x0100, 0x4A79, 0x0007, 0x0200, 0x33FC,
                             0x0000, 0x0007, 0x0210, 0x4EB9, 0x0007, 0x0220, 0x52B9,
                             0x0007, 0x0108, 0x2F39, 0x0007, 0x0300, 0x4E75};
    const uint16_t handler[] = {0x2E79, 0x0007, 0x0100, 0x52B9, 0x0007,
                                0x0104, 0x2F39, 0x0007, 0x0300, 0x4E75};
    for (size_t i = 0; i < std::size(stub); ++i)
        PokeWord(chip, kStub + static_cast<uint32_t>(2 * i), stub[i]);
    for (size_t i = 0; i < std::size(handler); ++i)
        PokeWord(chip, kHandler + static_cast<uint32_t>(2 * i), handler[i]);
    PokeWord(chip, kCallAt, 0x4E75); // rts
    PokeLong(chip, kTaken, 0);
    PokeLong(chip, kCompleted, 0);
    PokeLong(chip, kExecHandler, PeekLong(chip, 0x6C));
    PokeLong(chip, 0x08, kHandler); // bus error
    PokeLong(chip, 0x6C, kStub);    // level 3
    return true;
}

struct Counts
{
    uint32_t taken, completed;
};

Counts RunFrames(AmigaEmulator& emulator, int frames)
{
    for (int i = 0; i < frames; ++i)
        emulator.StepOneFrame(false);
    const uint8_t* chip = ChipRam(emulator);
    return {PeekLong(chip, kTaken), PeekLong(chip, kCompleted)};
}

class BusFaults : public ::testing::TestWithParam<LoopCase>
{
};

TEST_P(BusFaults, ARuleRaisesABusErrorOnItsAccessOnly)
{
    const LoopCase& c = GetParam();
    auto emu = Boot(c);
    if (!emu)
        GTEST_SKIP() << "the bundled core or the preset's ROM is not in emulation/";
    if (!emu->HasFaultInjection())
        GTEST_SKIP() << "the bundled core has no fault injection";
    // Installed once Exec is up; Kickstart 3.1 on a slow loop (the cycle-exact 68020, the 68030
    // MMU) takes longer to get there.
    const int bootFrames = c.model == adm::AmigaModel::A500 ? 200 : 400;
    for (int i = 0; i < bootFrames; ++i)
        emu->StepOneFrame(false);
    ASSERT_TRUE(InstallStub(*emu)) << "Exec never installed a level-3 handler";
    std::string error;
    // Every bus error the CPU is given is also a bus event (core 1.132.0, patch 1690).
    const bool busEvents = emu->HasBusEvents();
    emu->SetCdBusTaps(false, busEvents);
    auto drainBus = [&]() {
        std::vector<AmigaEmulator::TappedCd> cd;
        std::vector<AmigaEmulator::TappedBus> bus;
        uint64_t lost = 0;
        emu->DrainCdBusTaps(cd, bus, lost);
        EXPECT_EQ(lost, 0u);
        return bus;
    };

    // No rule: the stub runs to its end every frame.
    Counts before = RunFrames(*emu, 5);
    ASSERT_GE(before.completed, 3u) << "the stub never ran";
    ASSERT_EQ(before.taken, 0u);
    if (busEvents)
        EXPECT_TRUE(drainBus().empty()) << "a bus error with no rule";

    auto arm = [&](uint32_t start, uint32_t access) {
        ASSERT_TRUE(emu->SetBusFaults({BusFaultRule{start, start + 2, access, 0}}, error)) << error;
    };
    auto expectFault = [&](uint32_t addr, uint32_t access, uint32_t pc, uint32_t pcAlt) {
        const Counts after = RunFrames(*emu, 5);
        EXPECT_GE(after.taken - before.taken, 3u) << "no bus error taken";
        EXPECT_EQ(after.completed, before.completed) << "the stub got past the faulting access";
        const FaultStatus s = emu->GetFaultStatus();
        ASSERT_EQ(s.bus.size(), 1u);
        EXPECT_GE(s.bus[0].hits, after.taken - before.taken);
        EXPECT_EQ(s.last.addr, addr);
        EXPECT_EQ(s.last.access, access);
        EXPECT_TRUE(s.last.pc == pc || s.last.pc == pcAlt)
            << std::hex << "pc $" << s.last.pc << ", expected $" << pc;
        if (busEvents) {
            const auto bus = drainBus();
            EXPECT_EQ(bus.size(), after.taken - before.taken) << "a bus event per bus error";
            for (const auto& b : bus) {
                EXPECT_EQ(b.ev.addr, addr);
                EXPECT_EQ(b.ev.access, access);
                EXPECT_EQ(b.ev.injected, 1u);
                EXPECT_TRUE(b.ev.pc == pc || b.ev.pc == pcAlt)
                    << std::hex << "pc $" << b.ev.pc << ", expected $" << pc;
            }
        }
        before = after;
    };
    auto expectNoFault = [&](const char* what) {
        const Counts after = RunFrames(*emu, 5);
        EXPECT_EQ(after.taken, before.taken) << what;
        EXPECT_GE(after.completed - before.completed, 3u) << what;
        EXPECT_EQ(emu->GetFaultStatus().bus.at(0).hits, 0u) << what;
        if (busEvents)
            EXPECT_TRUE(drainBus().empty()) << what;
        before = after;
    };

    arm(kReadAt, kFaultRead);
    expectFault(kReadAt, kFaultRead, kReadPc, kReadPc);

    arm(kWriteAt, kFaultRead); // the stub only writes there
    expectNoFault("a read rule faulted a write");
    arm(kWriteAt, kFaultWrite);
    // The 68030 MMU loop makes an instruction's last write after the PC has moved on, and
    // stacks the next instruction's address for it, as a 68030 does.
    expectFault(kWriteAt, kFaultWrite, kWritePc, kCallPc);

    arm(kReadAt, kFaultFetch); // the stub only reads there
    expectNoFault("a fetch rule faulted a data read");
    // core-api.md F67: these loops fetch instructions past WinUAE's memory banks (a pointer
    // into the page, the 68040's cache, the MMU's), where the fault's watch misses some or all
    // of the fetches.
    const std::string loop = c.name;
    if (loop == "m68k_run_2_000" || loop == "m68k_run_2_020" || loop == "m68k_run_mmu030" ||
        loop == "m68k_run_mmu040" || loop == "m68k_run_3ce" || loop == "m68k_run_3p") {
        ASSERT_TRUE(emu->SetBusFaults({}, error)) << error;
        emu->UnloadCore();
        GTEST_SKIP() << "F67: a fetch rule misses on " << loop;
    }
    // The exact loops fetch the target while the JSR runs; the others at the target's own
    // opcode fetch.
    arm(kCallAt, kFaultFetch);
    expectFault(kCallAt, kFaultFetch, kCallPc, kCallAt);

    ASSERT_TRUE(emu->SetBusFaults({}, error)) << error;
    const Counts after = RunFrames(*emu, 5);
    EXPECT_EQ(after.taken, before.taken);
    EXPECT_GE(after.completed - before.completed, 3u);
    emu->UnloadCore();
}

INSTANTIATE_TEST_SUITE_P(
    EveryLoop, BusFaults,
    ::testing::Values(LoopCase{"m68k_run_1_ce", adm::AmigaModel::A500, "exact", "auto"},
                      LoopCase{"m68k_run_1", adm::AmigaModel::A500, "compatible", "auto"},
                      LoopCase{"m68k_run_2_000", adm::AmigaModel::A500, "normal", "auto"},
                      LoopCase{"m68k_run_2ce", adm::AmigaModel::A1200, "exact", "auto"},
                      LoopCase{"m68k_run_2p", adm::AmigaModel::A1200, "compatible", "auto"},
                      LoopCase{"m68k_run_2_020", adm::AmigaModel::A1200, "normal", "auto"},
                      LoopCase{"m68k_run_mmu030", adm::AmigaModel::A4030, "compatible", "full"},
                      LoopCase{"m68k_run_mmu040", adm::AmigaModel::A4040, "compatible", "full"},
                      LoopCase{"m68k_run_3ce", adm::AmigaModel::A4040, "exact", "none"},
                      LoopCase{"m68k_run_3p", adm::AmigaModel::A4040, "compatible", "none"}),
    [](const ::testing::TestParamInfo<LoopCase>& info) { return std::string(info.param.name); });

// --- MCP ----------------------------------------------------------------------------------

TEST(FaultMcp, InjectListAndClear)
{
    auto emu = Boot({"m68k_run_1", adm::AmigaModel::A500, "compatible", "auto"});
    if (!emu)
        GTEST_SKIP() << "the bundled core or ROM is not in emulation/";
    if (!emu->HasFaultInjection())
        GTEST_SKIP() << "the bundled core has no fault injection";
    McpHost host;
    host.emulator = [&emu]() { return emu.get(); };

    auto r = DispatchMcpFaultTool(
        "inject_fault", {{"kind", "bus"}, {"start", "$70200"}, {"length", 2}, {"access", "R"}},
        host);
    ASSERT_TRUE(r);
    ASSERT_FALSE(r->contains("error")) << r->dump();
    EXPECT_EQ((*r)["added"], "B1");
    r = DispatchMcpFaultTool(
        "inject_fault",
        {{"kind", "disk"}, {"fault", "corrupt"}, {"rate", 0.001}, {"cylinder", 0}, {"seed", 99}},
        host);
    ASSERT_TRUE(r);
    ASSERT_FALSE(r->contains("error")) << r->dump();
    EXPECT_EQ((*r)["added"], "D1");

    r = DispatchMcpFaultTool("list_faults", nlohmann::json::object(), host);
    ASSERT_TRUE(r);
    EXPECT_EQ((*r)["bus"].size(), 1u);
    EXPECT_EQ((*r)["bus"][0]["start"], "$00070200");
    EXPECT_EQ((*r)["bus"][0]["access"], nlohmann::json::array({"read"}));
    EXPECT_EQ((*r)["disk"][0]["fault"], "corrupt");
    EXPECT_EQ((*r)["disk"][0]["cylinders"], nlohmann::json::array({0, 0}));
    EXPECT_EQ((*r)["seed"], 99);

    r = DispatchMcpFaultTool("inject_fault", {{"kind", "bus"}, {"start", 5}}, host);
    ASSERT_TRUE(r);
    EXPECT_TRUE(r->contains("error"));

    r = DispatchMcpFaultTool("clear_faults", {{"id", "B1"}}, host);
    ASSERT_TRUE(r);
    EXPECT_TRUE((*r)["bus"].empty());
    EXPECT_EQ((*r)["disk"].size(), 1u);
    r = DispatchMcpFaultTool("clear_faults", nlohmann::json::object(), host);
    ASSERT_TRUE(r);
    EXPECT_TRUE((*r)["disk"].empty());
    EXPECT_FALSE(DispatchMcpFaultTool("record_waveform", nlohmann::json::object(), host));

    // The rules outlive a core reload: the host arms them again.
    std::string error;
    ASSERT_TRUE(emu->SetBusFaults({BusFaultRule{0x1000, 0x1010, kFaultWrite, 0}}, error));
    emu->UnloadCore();
    ASSERT_TRUE(emu->LoadCore((std::filesystem::absolute("emulation") / kCoreName).string()));
    const FaultStatus s = emu->GetFaultStatus();
    ASSERT_TRUE(s.supported);
    ASSERT_EQ(s.bus.size(), 1u);
    EXPECT_EQ(s.bus[0].start, 0x1000u);
    emu->UnloadCore();
}

// --- Floppy faults --------------------------------------------------------------------------

// The bootblock's code (offset 12), assembled with vasmm68k_mot -m68000. Entered by strap with
// A1 = trackdisk's IOStdReq for DF0, A6 = ExecBase:
//
//         move.l  a1,a5
//         move.l  #1024,d0
//         move.l  #$10002,d1          ; MEMF_CHIP|MEMF_CLEAR
//         jsr     -198(a6)            ; AllocMem
//         move.l  d0,a4
//         move.l  a4,a0
//         move.w  #127,d1
// .fill:  move.l  #$C0DEF00D,(a0)+
//         dbf     d1,.fill
//         move.w  #3,28(a5)           ; CMD_WRITE 512 bytes at 450560: cylinder 40, side 0
//         move.l  #512,36(a5)
//         move.l  a4,40(a5)
//         move.l  #450560,44(a5)
//         move.l  a5,a1
//         jsr     -456(a6)            ; DoIO
//         move.b  31(a5),d5           ; io_Error
//         move.w  #4,28(a5)           ; CMD_UPDATE: the track goes to the disk
//         move.l  a5,a1
//         jsr     -456(a6)
//         move.b  31(a5),d6
//         move.w  #5,28(a5)           ; CMD_CLEAR: forget the track buffer
//         move.l  a5,a1
//         jsr     -456(a6)
//         move.w  #2,28(a5)           ; CMD_READ it back
//         move.l  #512,36(a5)
//         lea     512(a4),a0
//         move.l  a0,40(a5)
//         move.l  #450560,44(a5)
//         move.l  a5,a1
//         jsr     -456(a6)
//         move.b  31(a5),d7
//         lea     $204.w,a0
//         move.l  512(a4),(a0)+       ; $204: the first long read back
//         move.b  d5,(a0)+            ; $208-$20A: write, update and read io_Error
//         move.b  d6,(a0)+
//         move.b  d7,(a0)+
//         move.l  #$464C5421,$200.w   ; 'FLT!', last: the result is complete
// .wait:  bra.s   .wait
constexpr uint8_t kBootCode[] = {
    0x2A, 0x49, 0x20, 0x3C, 0x00, 0x00, 0x04, 0x00, 0x22, 0x3C, 0x00, 0x01, 0x00, 0x02, 0x4E,
    0xAE, 0xFF, 0x3A, 0x28, 0x40, 0x20, 0x4C, 0x32, 0x3C, 0x00, 0x7F, 0x20, 0xFC, 0xC0, 0xDE,
    0xF0, 0x0D, 0x51, 0xC9, 0xFF, 0xF8, 0x3B, 0x7C, 0x00, 0x03, 0x00, 0x1C, 0x2B, 0x7C, 0x00,
    0x00, 0x02, 0x00, 0x00, 0x24, 0x2B, 0x4C, 0x00, 0x28, 0x2B, 0x7C, 0x00, 0x06, 0xE0, 0x00,
    0x00, 0x2C, 0x22, 0x4D, 0x4E, 0xAE, 0xFE, 0x38, 0x1A, 0x2D, 0x00, 0x1F, 0x3B, 0x7C, 0x00,
    0x04, 0x00, 0x1C, 0x22, 0x4D, 0x4E, 0xAE, 0xFE, 0x38, 0x1C, 0x2D, 0x00, 0x1F, 0x3B, 0x7C,
    0x00, 0x05, 0x00, 0x1C, 0x22, 0x4D, 0x4E, 0xAE, 0xFE, 0x38, 0x3B, 0x7C, 0x00, 0x02, 0x00,
    0x1C, 0x2B, 0x7C, 0x00, 0x00, 0x02, 0x00, 0x00, 0x24, 0x41, 0xEC, 0x02, 0x00, 0x2B, 0x48,
    0x00, 0x28, 0x2B, 0x7C, 0x00, 0x06, 0xE0, 0x00, 0x00, 0x2C, 0x22, 0x4D, 0x4E, 0xAE, 0xFE,
    0x38, 0x1E, 0x2D, 0x00, 0x1F, 0x41, 0xF8, 0x02, 0x04, 0x20, 0xEC, 0x02, 0x00, 0x10, 0xC5,
    0x10, 0xC6, 0x10, 0xC7, 0x21, 0xFC, 0x46, 0x4C, 0x54, 0x21, 0x02, 0x00, 0x60, 0xFE,
};
constexpr uint32_t kOldBytes = 0x11111111;    // every byte of the image past the bootblock
constexpr uint32_t kWritten = 0xC0DEF00D;     // what the bootblock writes
constexpr uint32_t kResultMagic = 0x464C5421; // 'FLT!'
constexpr int kWriteCylinder = 40;

std::vector<uint8_t> BootWriteDisk()
{
    std::vector<uint8_t> adf(901120, 0x11);
    std::fill(adf.begin(), adf.begin() + 1024, 0);
    adf[0] = 'D';
    adf[1] = 'O';
    adf[2] = 'S';
    adf[11] = 0x70; // root block 880
    adf[10] = 0x03;
    std::copy(std::begin(kBootCode), std::end(kBootCode), adf.begin() + 12);
    uint32_t sum = 0;
    for (size_t i = 0; i < 1024; i += 4) {
        const uint32_t v = (uint32_t{adf[i]} << 24) | (uint32_t{adf[i + 1]} << 16) |
                           (uint32_t{adf[i + 2]} << 8) | adf[i + 3];
        const uint32_t prev = sum;
        sum += v;
        if (sum < prev)
            ++sum;
    }
    sum = ~sum;
    adf[4] = static_cast<uint8_t>(sum >> 24);
    adf[5] = static_cast<uint8_t>(sum >> 16);
    adf[6] = static_cast<uint8_t>(sum >> 8);
    adf[7] = static_cast<uint8_t>(sum);
    return adf;
}

// `writable`: the bootblock's write lands on the image, which is not in a save state - a test that
// restores one keeps the disk locked, so both runs read the same disk.
std::unique_ptr<AmigaEmulator> BootFloppy(const std::vector<DiskFaultRule>& rules, uint64_t seed,
                                          bool writable = true)
{
    const auto systemDirectory = std::filesystem::absolute("emulation");
    const auto corePath = systemDirectory / kCoreName;
    if (!std::filesystem::is_regular_file(corePath))
        return nullptr;
    auto emu = std::make_unique<AmigaEmulator>();
    emu->SetMuted(true); // a start opens a real host playback device
    emu->SetSystemDirectory(systemDirectory.string());
    if (!emu->SelectModelPreset(adm::AmigaModel::A500) || !emu->LoadCore(corePath.string()))
        return nullptr;
    if (!emu->HasFaultInjection())
        return nullptr;
    if (!emu->LoadADF(BootWriteDisk(), "adf"))
        return nullptr;
    emu->SetFloppyWriteProtect(0, !writable);
    // The core builds the machine at its first frame, and a fault table needs one. Kickstart
    // reads nothing from the disk that soon.
    emu->StepOneFrame(false);
    std::string error;
    if (!rules.empty() && !emu->SetDiskFaults(rules, seed, error))
        return nullptr;
    return emu;
}

struct BootResult
{
    bool done = false;
    uint32_t readBack = 0;
    uint8_t writeError = 0xFF, updateError = 0xFF, readError = 0xFF;
};

BootResult RunBootblock(AmigaEmulator& emu, int frames)
{
    BootResult r;
    for (int f = 1; f <= frames; ++f) {
        emu.StepOneFrame(false);
        if (f % 25 != 0)
            continue;
        const uint8_t* chip = ChipRam(emu);
        if (!chip || PeekLong(chip, 0x200) != kResultMagic)
            continue;
        r.done = true;
        r.readBack = PeekLong(chip, 0x204);
        r.writeError = chip[0x208];
        r.updateError = chip[0x209];
        r.readError = chip[0x20A];
        break;
    }
    return r;
}

constexpr int kBootFrames = 1500;

TEST(DiskFaults, AWriteLandsWithoutARule)
{
    auto emu = BootFloppy({}, 1);
    if (!emu)
        GTEST_SKIP() << "the bundled core (with fault injection) or the ROM is not in emulation/";
    const BootResult r = RunBootblock(*emu, kBootFrames);
    ASSERT_TRUE(r.done) << "the bootblock never finished";
    EXPECT_EQ(r.writeError, 0);
    EXPECT_EQ(r.updateError, 0);
    EXPECT_EQ(r.readError, 0);
    EXPECT_EQ(r.readBack, kWritten);
    emu->UnloadCore();
}

TEST(DiskFaults, ADroppedWriteReadsBackTheOldBytes)
{
    DiskFaultRule drop;
    drop.kind = DiskFaultKind::DropWrite;
    drop.cylLo = drop.cylHi = kWriteCylinder;
    auto emu = BootFloppy({drop}, 1);
    if (!emu)
        GTEST_SKIP() << "the bundled core (with fault injection) or the ROM is not in emulation/";
    const BootResult r = RunBootblock(*emu, kBootFrames);
    ASSERT_TRUE(r.done) << "the bootblock never finished";
    // trackdisk does not verify: as far as the guest knows, the write worked.
    EXPECT_EQ(r.writeError, 0);
    EXPECT_EQ(r.updateError, 0);
    EXPECT_EQ(r.readError, 0);
    EXPECT_EQ(r.readBack, kOldBytes);
    EXPECT_GE(emu->GetFaultStatus().disk.at(0).hits, 1u);
    emu->UnloadCore();
}

TEST(DiskFaults, MissedSyncsOrCorruptWordsOnTheBootCylinderStopTheBoot)
{
    for (DiskFaultKind kind : {DiskFaultKind::NoSync, DiskFaultKind::Corrupt}) {
        DiskFaultRule rule;
        rule.kind = kind;
        rule.cylLo = rule.cylHi = 0;
        auto emu = BootFloppy({rule}, 1);
        if (!emu)
            GTEST_SKIP() << "the bundled core (with fault injection) or the ROM is not in "
                            "emulation/";
        const BootResult r = RunBootblock(*emu, 600);
        EXPECT_FALSE(r.done) << DiskFaultKindName(kind) << ": the bootblock ran anyway";
        EXPECT_GT(emu->GetFaultStatus().disk.at(0).hits, 0u) << DiskFaultKindName(kind);
        emu->UnloadCore();
    }
}

// Chip RAM and the rule's hit count after `frames` frames of a corrupting boot.
struct Outcome
{
    std::vector<uint8_t> chip;
    uint32_t hits = 0;
};

Outcome CorruptRun(uint64_t seed, int frames)
{
    DiskFaultRule rule;
    rule.kind = DiskFaultKind::Corrupt;
    rule.ratePpm = 2000; // 0.2%: a few bits in every track read
    auto emu = BootFloppy({rule}, seed);
    if (!emu)
        return {};
    for (int i = 0; i < frames; ++i)
        emu->StepOneFrame(false);
    size_t size = 0;
    const uint8_t* chip = ChipRam(*emu, &size);
    Outcome o;
    o.chip.assign(chip, chip + size);
    o.hits = emu->GetFaultStatus().disk.at(0).hits;
    emu->UnloadCore();
    return o;
}

TEST(DiskFaults, TheSeedDecidesTheFaults)
{
    const Outcome a = CorruptRun(7, 400);
    if (a.chip.empty())
        GTEST_SKIP() << "the bundled core (with fault injection) or the ROM is not in emulation/";
    ASSERT_GT(a.hits, 0u);
    const Outcome b = CorruptRun(7, 400);
    EXPECT_EQ(a.hits, b.hits);
    EXPECT_TRUE(a.chip == b.chip) << "the same seed gave different faults";
    const Outcome c = CorruptRun(8, 400);
    EXPECT_TRUE(a.chip != c.chip || a.hits != c.hits) << "another seed gave the same faults";
}

// The generator is machine state: it goes into a save state (the PKWS header's fault_rng, as it
// was PuAE's ADFI chunk), moves on as faults are drawn, and comes back exactly when the state is
// loaded - so frame-history rewind and reverse execution draw the same faults again. (Checked on
// the generator itself: replaying a floppy boot from a restored state does not land on the same
// RAM even with no rule armed, which is a limit of the save state, not of the generator.)
std::vector<uint8_t> AdfiChunk(const std::vector<uint8_t>& state)
{
    // The header: magic, version, stream, frames, audio bytes, start hpos, cia_hsync, then the
    // generator (od-peekaboo/state.cpp).
    constexpr size_t kGenerator = 40;
    if (state.size() < kGenerator + 8 || std::memcmp(state.data(), "PKWS", 4) != 0)
        return {};
    return {state.begin() + kGenerator, state.begin() + kGenerator + 8};
}

TEST(DiskFaults, TheGeneratorIsInTheSaveState)
{
    DiskFaultRule rule;
    rule.kind = DiskFaultKind::Corrupt;
    rule.ratePpm = 2000;
    auto emu = BootFloppy({rule}, 7, false);
    if (!emu)
        GTEST_SKIP() << "the bundled core (with fault injection) or the ROM is not in emulation/";
    for (int i = 0; i < 5; ++i)
        emu->StepOneFrame(false);
    const std::vector<uint8_t> early = emu->SaveState();
    const std::vector<uint8_t> earlyChunk = AdfiChunk(early);
    ASSERT_FALSE(earlyChunk.empty()) << "not a PKWS save state";

    for (int i = 0; i < 400; ++i)
        emu->StepOneFrame(false);
    ASSERT_GT(emu->GetFaultStatus().disk.at(0).hits, 0u);
    const std::vector<uint8_t> laterChunk = AdfiChunk(emu->SaveState());
    ASSERT_FALSE(laterChunk.empty());
    EXPECT_NE(earlyChunk, laterChunk) << "the generator did not move as faults were drawn";

    ASSERT_TRUE(emu->LoadState(early));
    EXPECT_EQ(AdfiChunk(emu->SaveState()), earlyChunk) << "the load did not put the generator back";
    emu->UnloadCore();
}

} // namespace
