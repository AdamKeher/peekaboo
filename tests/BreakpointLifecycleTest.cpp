#include "core/AmigaEmulator.h"
#include "core/BreakpointCommand.h"
#include "core/BreakpointModel.h"
#include "core/Catches.h"
#include "core/HexUtil.h"
#include "core/MachineRunControl.h"
#include "core/WatchpointTypes.h"

#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

// PC breakpoints driven the way the Breakpoints window drives them - UAE's explicit bpnode
// commands, `fo <slot> PC == <addr>` to set one and `fr <slot>` to clear it - checked against a
// real A500/KS1.3 that reaches the breakpoint once a frame.
//
// Reported 22 Sep and 8 Oct 2026: a conditional or one-shot breakpoint
// could not be removed - remove answered ok, the address stayed listed, and the old condition
// stayed armed - and a stop sometimes reported the PC one instruction past the breakpoint.
//
// The VBlank interrupt is pointed at a stub of our own in Chip RAM, so the breakpoint is reached
// exactly once a frame, at a known address, with a known instruction after it.
namespace {

#if defined(_WIN32)
constexpr const char* kCoreName = "peekaboo_core.dll";
#elif defined(__APPLE__)
constexpr const char* kCoreName = "peekaboo_core.dylib";
#else
constexpr const char* kCoreName = "peekaboo_core.so";
#endif

constexpr uint32_t kStub = 0x00070000; // Chip RAM, above anything KS 1.3 boots into
constexpr int kLevel3Autovector = 0x6C;

void PokeWord(uint8_t* chip, uint32_t addr, uint16_t value)
{
    chip[addr] = static_cast<uint8_t>(value >> 8);
    chip[addr + 1] = static_cast<uint8_t>(value);
}

uint32_t PeekLong(const uint8_t* chip, uint32_t addr)
{
    return (static_cast<uint32_t>(chip[addr]) << 24) |
           (static_cast<uint32_t>(chip[addr + 1]) << 16) |
           (static_cast<uint32_t>(chip[addr + 2]) << 8) | static_cast<uint32_t>(chip[addr + 3]);
}

void PokeLong(uint8_t* chip, uint32_t addr, uint32_t value)
{
    PokeWord(chip, addr, static_cast<uint16_t>(value >> 16));
    PokeWord(chip, addr + 2, static_cast<uint16_t>(value));
}

// The level-3 autovector -> kStub: three NOPs (at +0, +2, +4) and a JMP to the handler Exec
// installed, so the machine carries on exactly as before. Returns false before Exec has set the
// vector up.
bool InstallStub(const adm::AmigaEmulator& emulator)
{
    for (const auto& region : emulator.GetMemoryRegions()) {
        if (region.name != "Chip RAM" || !region.hostPtr || region.amigaAddr != 0)
            continue;
        uint8_t* chip = region.hostPtr;
        const uint32_t installed = PeekLong(chip, kLevel3Autovector);
        if (installed == 0 || installed == kStub)
            return installed == kStub;
        PokeWord(chip, kStub + 0, 0x4E71); // nop
        PokeWord(chip, kStub + 2, 0x4E71); // nop
        PokeWord(chip, kStub + 4, 0x4E71); // nop
        PokeWord(chip, kStub + 6, 0x4EF9); // jmp (installed).l
        PokeLong(chip, kStub + 8, installed);
        PokeLong(chip, kLevel3Autovector, kStub);
        return true;
    }
    return false;
}

std::unique_ptr<adm::AmigaEmulator> BootA500WithStub()
{
    const auto systemDirectory = std::filesystem::absolute("emulation");
    const auto corePath = systemDirectory / kCoreName;
    if (!std::filesystem::is_regular_file(corePath))
        return nullptr;
    auto emulator = std::make_unique<adm::AmigaEmulator>();
    emulator->SetMuted(true); // StartEmpty() opens a real playback device otherwise
    emulator->SetSystemDirectory(systemDirectory.string());
    if (!emulator->SelectModelPreset(adm::AmigaModel::A500))
        return nullptr;
    if (!emulator->LoadCore(corePath.string()) || !emulator->StartEmpty())
        return nullptr;
    if (!emulator->HasDebugCommand() || !emulator->HasArmDebug())
        return nullptr;
    for (int i = 0; i < 150; ++i)
        emulator->StepOneFrame(false);
    if (!InstallStub(*emulator))
        return nullptr;
    return emulator;
}

std::string Uae(adm::AmigaEmulator& emulator, const std::string& cmd)
{
    std::string out;
    emulator.ExecuteDebugCommand(cmd, out);
    return out;
}

std::string Addr8(uint32_t addr)
{
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%08X", addr);
    return buf;
}

// Runs frames until a break, up to `frames`. Returns the PC it stopped on, or 0 for no break.
uint32_t RunUntilBreak(adm::AmigaEmulator& emulator, int frames)
{
    for (int i = 0; i < frames; ++i) {
        emulator.StepOneFrame(false);
        if (!emulator.IsDebugBreakPending())
            continue;
        adm::AmigaEmulator::CpuState cpu{};
        if (!emulator.GetCpuState(cpu))
            return 0xFFFFFFFFu;
        return cpu.pc;
    }
    return 0;
}

// What every resume path does (EmulatorView::TogglePause, the MCP resume, gdb's continue).
void Resume(adm::AmigaEmulator& emulator) { emulator.ArmDebugTrace(); }

void SetNode(adm::AmigaEmulator& emulator, int slot, uint32_t addr)
{
    for (const auto& cmd :
         adm::core::BuildPcBreakpointAddCommands(Addr8(addr), slot, false, "", "", 0, 0, -1, 0))
        Uae(emulator, cmd);
    emulator.ArmDebugTrace();
}

void ClearNode(adm::AmigaEmulator& emulator, int slot)
{
    for (const auto& cmd : adm::core::BuildSmartBreakpointRemoveCommands(slot, false, -1))
        Uae(emulator, cmd);
}

std::string Lower(std::string s)
{
    for (auto& c : s)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool CoreHasNodeFor(adm::AmigaEmulator& emulator, uint32_t addr)
{
    // "fl" prints "N: PC == 00070000 [ffffffff 00000000]"; the address case follows the core.
    return Lower(Uae(emulator, "fl")).find("pc == " + Lower(Addr8(addr))) != std::string::npos;
}

constexpr uint32_t kQuietCode = 0x00060000; // Chip RAM nothing runs or writes in these tests

PkcStopCond PcCond(uint32_t addr)
{
    auto c = adm::pkc::Sized<PkcStopCond>();
    c.kind = PKC_COND_PC;
    c.addr = addr;
    c.slot = PKC_SLOT_ANY;
    c.cond_slot = PKC_SLOT_ANY;
    return c;
}

PkcStopCond WatchCond(uint32_t addr, uint32_t length = 2)
{
    auto c = adm::pkc::Sized<PkcStopCond>();
    c.kind = PKC_COND_MEMORY;
    c.addr = addr;
    c.end = addr + length - 1;
    c.access = PKC_ACCESS_WRITE | PKC_ACCESS_CPU;
    c.slot = PKC_SLOT_ANY;
    c.cond_slot = PKC_SLOT_ANY;
    return c;
}

#define SKIP_WITHOUT_MACHINE(e)                                                                    \
    if (!(e))                                                                                      \
    GTEST_SKIP() << "The bundled core or ROM is not present in emulation/, or the VBlank stub "    \
                    "could not be installed"

// The stop must report the breakpoint's own address - the instruction has NOT run - on every
// hit, not only the first. A resume steps over the instruction under the breakpoint and the next
// frame's VBlank comes back to it.
TEST(BreakpointLifecycle, EveryStopReportsTheBreakpointAddress)
{
    auto emulator = BootA500WithStub();
    SKIP_WITHOUT_MACHINE(emulator);

    SetNode(*emulator, 19, kStub);
    for (int hit = 1; hit <= 30; ++hit) {
        const uint32_t pc = RunUntilBreak(*emulator, 5);
        ASSERT_EQ(pc, kStub) << "hit " << hit << " stopped at $" << std::hex << pc;
        Resume(*emulator);
    }
}

// Same, with the breakpoint on the stub's second instruction, so the instruction before it has
// just run when it is checked.
TEST(BreakpointLifecycle, AMidStubBreakpointStopsOnItsOwnInstruction)
{
    auto emulator = BootA500WithStub();
    SKIP_WITHOUT_MACHINE(emulator);

    SetNode(*emulator, 19, kStub + 2);
    for (int hit = 1; hit <= 30; ++hit) {
        const uint32_t pc = RunUntilBreak(*emulator, 5);
        ASSERT_EQ(pc, kStub + 2) << "hit " << hit << " stopped at $" << std::hex << pc;
        Resume(*emulator);
    }
}

// A breakpoint added while the machine sits stopped on another one (the "paused, add, resume"
// order from the report) stops on its own address too.
TEST(BreakpointLifecycle, ABreakpointAddedWhileStoppedStopsExactly)
{
    auto emulator = BootA500WithStub();
    SKIP_WITHOUT_MACHINE(emulator);

    SetNode(*emulator, 19, kStub);
    ASSERT_EQ(RunUntilBreak(*emulator, 5), kStub);
    // Stopped on $70000: move the breakpoint to $70004 and resume.
    ClearNode(*emulator, 19);
    SetNode(*emulator, 18, kStub + 4);
    Resume(*emulator);
    for (int hit = 1; hit <= 10; ++hit) {
        const uint32_t pc = RunUntilBreak(*emulator, 5);
        ASSERT_EQ(pc, kStub + 4) << "hit " << hit << " stopped at $" << std::hex << pc;
        Resume(*emulator);
    }
}

// `fr <slot>` takes the node out of the core: it is gone from "fl", and the machine runs on.
TEST(BreakpointLifecycle, ClearingANodeRemovesItFromTheCore)
{
    auto emulator = BootA500WithStub();
    SKIP_WITHOUT_MACHINE(emulator);

    SetNode(*emulator, 19, kStub);
    ASSERT_TRUE(CoreHasNodeFor(*emulator, kStub)) << Uae(*emulator, "fl");
    ClearNode(*emulator, 19);
    EXPECT_FALSE(CoreHasNodeFor(*emulator, kStub)) << Uae(*emulator, "fl");
    Resume(*emulator);
    EXPECT_EQ(RunUntilBreak(*emulator, 10), 0u);
}

// The report's case: stopped ON the breakpoint, remove it, resume - the machine must run on, and
// a new breakpoint at the same address must then work with its own settings.
TEST(BreakpointLifecycle, RemovingTheBreakpointYouAreStoppedOnLetsTheMachineRunOn)
{
    auto emulator = BootA500WithStub();
    SKIP_WITHOUT_MACHINE(emulator);

    SetNode(*emulator, 19, kStub);
    ASSERT_EQ(RunUntilBreak(*emulator, 5), kStub);
    ClearNode(*emulator, 19);
    EXPECT_FALSE(CoreHasNodeFor(*emulator, kStub)) << Uae(*emulator, "fl");
    Resume(*emulator);
    EXPECT_EQ(RunUntilBreak(*emulator, 10), 0u);

    // Back at the same address, counted this time (the stop calls, as the Breakpoints window
    // sets it): skip two hits, stop on the third.
    auto counted = PcCond(kStub);
    counted.slot = 19;
    counted.count = 2;
    const auto id = emulator->CoreApiForTest().StopAdd(counted);
    ASSERT_TRUE(id) << id.error();
    emulator->ArmDebugTrace();
    int framesToStop = 0;
    uint32_t pc = 0;
    for (; framesToStop < 10 && pc == 0; ++framesToStop)
        pc = RunUntilBreak(*emulator, 1);
    EXPECT_EQ(pc, kStub);
    EXPECT_EQ(framesToStop, 3) << "an ignore count of 2 stops on the third hit";
}

} // namespace

namespace {

// The app does not step one frame at a time: EmulatorView calls Update(), which runs a catch-up
// batch of every frame the wall clock says is due. A breakpoint on a VBlank handler's first
// instruction stops the core just after vpos 0, in a retro_run() that also crossed the frame
// boundary and so reported the frame complete - and the batch ran on into its next frame, which
// executed the instruction under the breakpoint before the stop was looked at. 1 stop in 10 came
// back one instruction late (22 Nov 2026, the field report's "bp+4"). Here every call is made to
// owe at least two frames, so every hit lands inside a batch.
TEST(BreakpointLifecycle, StopsInsideACatchUpBatchAreExact)
{
    auto emulator = BootA500WithStub();
    SKIP_WITHOUT_MACHINE(emulator);
    uint32_t handler = 0; // Kickstart's own level-3 handler, which the stub jumps on to
    for (const auto& region : emulator->GetMemoryRegions())
        if (region.name == "Chip RAM" && region.hostPtr && region.amigaAddr == 0)
            handler = PeekLong(region.hostPtr, kStub + 8);
    ASSERT_NE(handler, 0u);

    SetNode(*emulator, 19, handler);
    emulator->Update(); // starts Update()'s wall clock
    for (int hit = 1; hit <= 40; ++hit) {
        uint32_t pc = 0;
        for (int call = 0; call < 20 && pc == 0; ++call) {
            std::this_thread::sleep_for(std::chrono::milliseconds(45)); // > 2 PAL frames
            emulator->Update();
            if (emulator->IsDebugBreakPending()) {
                adm::AmigaEmulator::CpuState cpu{};
                ASSERT_TRUE(emulator->GetCpuState(cpu));
                pc = cpu.pc;
            }
        }
        ASSERT_EQ(pc, handler) << "hit " << hit << " stopped at $" << std::hex << pc;
        Resume(*emulator);
    }
}

uint8_t* ChipRamAtZero(const adm::AmigaEmulator& emulator)
{
    for (const auto& region : emulator.GetMemoryRegions())
        if (region.name == "Chip RAM" && region.hostPtr && region.amigaAddr == 0)
            return region.hostPtr;
    return nullptr;
}

// A warm reset (Ctrl+Amiga+Amiga, the MCP reset_emulator) used to leave every PC breakpoint dead:
// the CPU reset zeroed the core's special flags, SPCFLAG_BRK with them, and the host's re-arm
// came frames too early - the reset happens when the keys are released, and the CPU is held in
// reset until then. Fixed in core 1.120.0 (patch 1560). The breakpoint is on Kickstart's own
// VBlank handler, which the rebooted Kickstart installs again; TRAP #0's vector, which Kickstart
// rewrites while it comes up, says a stop came after the reboot.
TEST(BreakpointLifecycle, APcBreakpointSurvivesAWarmReset)
{
    auto emulator = BootA500WithStub();
    SKIP_WITHOUT_MACHINE(emulator);
    uint8_t* chip = ChipRamAtZero(*emulator);
    ASSERT_NE(chip, nullptr);
    const uint32_t handler = PeekLong(chip, kStub + 8);
    ASSERT_GE(handler, 0x00F80000u) << "Kickstart's VBlank handler should be in ROM";
    constexpr uint32_t kVectorTrap0 = 0x80;
    constexpr uint32_t kSentinel = 0x5A5A5A5Au;
    PokeLong(chip, kVectorTrap0, kSentinel);

    SetNode(*emulator, 19, handler);
    ASSERT_TRUE(emulator->Reset()) << "a running machine takes the warm-reset path";
    emulator->ArmDebugTrace(); // what BreakpointModel::NotifyEmulatorReset does, then and there

    bool hitAfterReboot = false;
    for (int frame = 0; frame < 600 && !hitAfterReboot; ++frame) {
        const uint32_t pc = RunUntilBreak(*emulator, 1);
        if (pc == 0)
            continue;
        ASSERT_EQ(pc, handler) << "stopped at $" << std::hex << pc;
        hitAfterReboot = PeekLong(chip, kVectorTrap0) != kSentinel;
        Resume(*emulator);
    }
    EXPECT_TRUE(hitAfterReboot) << "the breakpoint should fire again once Kickstart has rebooted";
}

// Group 7 of the core API: what the debugger's watch slots and traces have beyond debug_command.
// The VBlank vector goes to a second stub that writes a word, so a watchpoint on that word is hit
// once a frame by a known instruction.
constexpr uint32_t kWriter = kStub + 0x20;
constexpr uint32_t kWatched = kStub + 0x100;

bool InstallWriterStub(adm::AmigaEmulator& emulator, uint16_t value)
{
    uint8_t* chip = ChipRamAtZero(emulator);
    if (!chip)
        return false;
    const uint32_t handler = PeekLong(chip, kStub + 8);
    PokeWord(chip, kWriter + 0, 0x33FC); // move.w #value,(kWatched).l
    PokeWord(chip, kWriter + 2, value);
    PokeLong(chip, kWriter + 4, kWatched);
    PokeWord(chip, kWriter + 8, 0x4EF9); // jmp (handler).l
    PokeLong(chip, kWriter + 10, handler);
    PokeLong(chip, kLevel3Autovector, kWriter);
    return true;
}

// A watchpoint's stop reports its access (PKC_SNAP_STOP_HIT's watch fields); a PC breakpoint's
// stop after it reports none.
TEST(WatchpointCoreApi, AWatchStopReportsTheAccessAndAPcStopNone)
{
    auto emulator = BootA500WithStub();
    SKIP_WITHOUT_MACHINE(emulator);
    ASSERT_TRUE(InstallWriterStub(*emulator, 0x1234));
    Uae(*emulator, "w 3 " + Addr8(kWatched) + " 2 CPU W");
    emulator->ArmDebugTrace();
    ASSERT_NE(RunUntilBreak(*emulator, 10), 0u) << "the watchpoint should stop the machine";
    adm::AmigaEmulator::MemwatchHit hit{};
    ASSERT_TRUE(emulator->GetLastMemwatchHit(hit));
    EXPECT_EQ(hit.pc, kWriter);
    EXPECT_EQ(hit.addr, kWatched);
    EXPECT_EQ(hit.val, 0x1234u);
    EXPECT_EQ(hit.rwi & 3, 2) << "a write";
    EXPECT_EQ(hit.size, 2);
    EXPECT_NE(hit.accessMask, 0u) << "who made it, in the core's terms";

    Uae(*emulator, "w 3");
    SetNode(*emulator, 7, kWriter);
    Resume(*emulator);
    ASSERT_EQ(RunUntilBreak(*emulator, 10), kWriter);
    EXPECT_FALSE(emulator->GetLastMemwatchHit(hit)) << "a PC stop is no watch hit";
    ClearNode(*emulator, 7);
}

// A watch slot's value condition is PKC_KNOB_WATCH_EXT: a value the writer never writes holds it,
// the one it writes stops it.
TEST(WatchpointCoreApi, AValueConditionThroughTheKnobDecidesTheStop)
{
    auto emulator = BootA500WithStub();
    SKIP_WITHOUT_MACHINE(emulator);
    ASSERT_TRUE(emulator->HasMemwatchExt());
    ASSERT_TRUE(InstallWriterStub(*emulator, 0x1234));
    adm::core::MemwatchExt ext;
    ext.flags = adm::core::MemwatchExt::kValue;
    ext.valueMask = 0xFFFF;
    ext.value = 0x9999;
    // A slot the stop calls made, as the Breakpoints window makes it.
    auto watch = WatchCond(kWatched);
    watch.slot = 3;
    const auto id = emulator->CoreApiForTest().StopAdd(watch);
    ASSERT_TRUE(id) << id.error();
    ASSERT_TRUE(emulator->SetMemwatchExt(3, ext));
    emulator->ArmDebugTrace();
    EXPECT_EQ(RunUntilBreak(*emulator, 10), 0u) << "the writer never writes $9999";

    ext.value = 0x1234;
    ASSERT_TRUE(emulator->SetMemwatchExt(3, ext));
    emulator->ArmDebugTrace();
    ASSERT_NE(RunUntilBreak(*emulator, 10), 0u) << "it writes $1234 every frame";
    adm::AmigaEmulator::MemwatchHit hit{};
    ASSERT_TRUE(emulator->GetLastMemwatchHit(hit));
    EXPECT_EQ(hit.val, 0x1234u);

    // A slot the core hasn't got, and a width no access has, are refused.
    EXPECT_FALSE(emulator->SetMemwatchExt(-1, ext));
    EXPECT_FALSE(emulator->SetMemwatchExt(1000, ext));
    adm::core::MemwatchExt bad;
    bad.flags = adm::core::MemwatchExt::kSize;
    bad.size = 3;
    EXPECT_FALSE(emulator->SetMemwatchExt(3, bad));
    EXPECT_TRUE(emulator->CoreApiForTest().StopRemove(*id));
}

// PKC_ACTION_CANCEL_TRACE drops a trace that was armed and never ran; the same trace armed again
// stops where it says.
TEST(WatchpointCoreApi, CancellingATraceDropsItsStop)
{
    auto emulator = BootA500WithStub();
    SKIP_WITHOUT_MACHINE(emulator);
    const std::string range = "f " + Addr8(kStub) + " " + Addr8(kStub + 2);
    Uae(*emulator, range);
    emulator->ArmDebugTrace();
    emulator->CancelDebugTrace();
    EXPECT_EQ(RunUntilBreak(*emulator, 5), 0u) << "the cancelled trace should not stop";

    Uae(*emulator, range);
    emulator->ArmDebugTrace();
    EXPECT_EQ(RunUntilBreak(*emulator, 5), kStub);
}

// ---- F19: breakpoint nodes and watch slots through the stop calls (ABI 0.6) ------------------

std::vector<std::pair<uint32_t, PkcStopCond>> DebuggerStops(const adm::AmigaEmulator& emulator)
{
    std::vector<std::pair<uint32_t, PkcStopCond>> out;
    const auto list = emulator.CoreApiForTest().StopList();
    if (!list)
        return out;
    for (const auto& [id, cond] : *list) {
        if (cond.kind == PKC_COND_PC || cond.kind == PKC_COND_MEMORY)
            out.emplace_back(id, cond);
    }
    return out;
}

const PkcStopCond* FindStop(const std::vector<std::pair<uint32_t, PkcStopCond>>& stops, uint32_t id)
{
    for (const auto& [i, cond] : stops)
        if (i == id)
            return &cond;
    return nullptr;
}

// 20 nodes and 20 watch slots, as PuAE has: the 21st of each is refused, as the Breakpoints
// window refused it. PC nodes come from the top down and watch slots from the bottom up, the
// window's order; each is removed by its id.
TEST(DebuggerStopsCoreApi, TwentyOfEachAndTheTwentyFirstIsRefused)
{
    auto emulator = BootA500WithStub();
    SKIP_WITHOUT_MACHINE(emulator);
    const auto& core = emulator->CoreApiForTest();
    std::vector<uint32_t> ids;
    for (uint32_t i = 0; i < 20; ++i) {
        const auto id = core.StopAdd(PcCond(kQuietCode + i * 2));
        ASSERT_TRUE(id) << "node " << i << ": " << id.error();
        ids.push_back(*id);
    }
    const auto pc21 = core.StopAdd(PcCond(kQuietCode + 40));
    ASSERT_FALSE(pc21);
    EXPECT_EQ(pc21.status(), PKC_E_STATE);
    for (uint32_t i = 0; i < 20; ++i) {
        const auto id = core.StopAdd(WatchCond(kQuietCode + 0x1000 + i * 4));
        ASSERT_TRUE(id) << "slot " << i << ": " << id.error();
        ids.push_back(*id);
    }
    const auto mem21 = core.StopAdd(WatchCond(kQuietCode + 0x2000));
    ASSERT_FALSE(mem21);
    EXPECT_EQ(mem21.status(), PKC_E_STATE);

    const auto stops = DebuggerStops(*emulator);
    ASSERT_EQ(stops.size(), 40u);
    for (uint32_t i = 0; i < 20; ++i) {
        const auto* pc = FindStop(stops, ids[i]);
        ASSERT_NE(pc, nullptr);
        EXPECT_EQ(pc->kind, uint32_t(PKC_COND_PC));
        EXPECT_EQ(pc->addr, kQuietCode + i * 2);
        EXPECT_EQ(pc->slot, 19 - i);
        EXPECT_EQ(pc->flags & PKC_COND_FOREIGN, 0u);
        const auto* mem = FindStop(stops, ids[20 + i]);
        ASSERT_NE(mem, nullptr);
        EXPECT_EQ(mem->kind, uint32_t(PKC_COND_MEMORY));
        EXPECT_EQ(mem->addr, kQuietCode + 0x1000 + i * 4);
        EXPECT_EQ(mem->end, kQuietCode + 0x1001 + i * 4);
        EXPECT_EQ(mem->slot, i);
        EXPECT_EQ(mem->flags & PKC_COND_FOREIGN, 0u);
    }
    for (uint32_t id : ids)
        EXPECT_TRUE(core.StopRemove(id)) << id;
    EXPECT_TRUE(DebuggerStops(*emulator).empty());
    EXPECT_NE(Uae(*emulator, "fl").find("No breakpoints"), std::string::npos);
    EXPECT_EQ(core.StopRemove(ids[0]).status(), PKC_E_NOT_FOUND);
}

// A node and a watch slot the console made are listed as foreign, keep their ids from one list
// to the next, and go by those ids.
TEST(DebuggerStopsCoreApi, ConsoleMadeOnesAreListedAsForeign)
{
    auto emulator = BootA500WithStub();
    SKIP_WITHOUT_MACHINE(emulator);
    const auto& core = emulator->CoreApiForTest();
    Uae(*emulator, "fo 5 PC == " + Addr8(kQuietCode) + " FFFFFFFF 0");
    Uae(*emulator, "w 2 " + Addr8(kQuietCode + 0x1000) + " 4 CPU W");

    auto stops = DebuggerStops(*emulator);
    ASSERT_EQ(stops.size(), 2u);
    const auto [pcId, pc] = stops[0];
    EXPECT_EQ(pc.kind, uint32_t(PKC_COND_PC));
    EXPECT_NE(pc.flags & PKC_COND_FOREIGN, 0u);
    EXPECT_EQ(pc.slot, 5u);
    EXPECT_EQ(pc.addr, kQuietCode);
    EXPECT_EQ(pc.count, 0u) << "WinUAE's console has no hit count (PuAE's N<count>)";
    const auto [memId, mem] = stops[1];
    EXPECT_EQ(mem.kind, uint32_t(PKC_COND_MEMORY));
    EXPECT_NE(mem.flags & PKC_COND_FOREIGN, 0u);
    EXPECT_EQ(mem.slot, 2u);
    EXPECT_EQ(mem.addr, kQuietCode + 0x1000);
    EXPECT_EQ(mem.end, kQuietCode + 0x1003);
    EXPECT_EQ(mem.access & (PKC_ACCESS_READ | PKC_ACCESS_WRITE | PKC_ACCESS_EXEC),
              uint32_t(PKC_ACCESS_WRITE));
    EXPECT_EQ(mem.source, 0x7u) << "CPU, in PuAE's MW_MASK_ terms";

    const auto again = DebuggerStops(*emulator);
    ASSERT_EQ(again.size(), 2u);
    EXPECT_EQ(again[0].first, pcId);
    EXPECT_EQ(again[1].first, memId);

    // An API-made node takes a free one and is not foreign.
    const auto own = core.StopAdd(PcCond(kQuietCode + 2));
    ASSERT_TRUE(own) << own.error();
    stops = DebuggerStops(*emulator);
    ASSERT_EQ(stops.size(), 3u);
    const auto* ownCond = FindStop(stops, *own);
    ASSERT_NE(ownCond, nullptr);
    EXPECT_EQ(ownCond->flags & PKC_COND_FOREIGN, 0u);
    EXPECT_EQ(ownCond->slot, 19u);

    EXPECT_TRUE(core.StopRemove(pcId));
    EXPECT_TRUE(core.StopRemove(memId));
    EXPECT_TRUE(core.StopRemove(*own));
    EXPECT_TRUE(DebuggerStops(*emulator).empty());
    EXPECT_NE(Uae(*emulator, "fl").find("No breakpoints"), std::string::npos);
}

// A console command that removes or replaces an API-made node or slot takes it off the list; a
// node with a register condition is one condition over two nodes, and fires as the window's did.
TEST(DebuggerStopsCoreApi, TheConsoleRemovingOnesNodeDropsIt)
{
    auto emulator = BootA500WithStub();
    SKIP_WITHOUT_MACHINE(emulator);
    const auto& core = emulator->CoreApiForTest();
    const auto pc = core.StopAdd(PcCond(kQuietCode));
    ASSERT_TRUE(pc) << pc.error();
    const auto watch = core.StopAdd(WatchCond(kQuietCode + 0x1000));
    ASSERT_TRUE(watch) << watch.error();
    ASSERT_EQ(DebuggerStops(*emulator).size(), 2u);

    Uae(*emulator, "fr 19");
    Uae(*emulator, "w 0");
    EXPECT_EQ(core.StopFind(*pc).status(), PKC_E_NOT_FOUND);
    EXPECT_EQ(core.StopFind(*watch).status(), PKC_E_NOT_FOUND);
    EXPECT_TRUE(DebuggerStops(*emulator).empty());

    // A register condition: two nodes in the core, one condition in the list.
    auto cond = PcCond(kStub);
    cond.cond_oper = PKC_OPER_NE;
    cond.cond_value = 0xDEADBEEF;
    cond.cond_mask = 0xFFFFFFFF;
    std::snprintf(cond.cond_operand, sizeof(cond.cond_operand), "D0");
    const auto smart = core.StopAdd(cond);
    ASSERT_TRUE(smart) << smart.error();
    const auto stops = DebuggerStops(*emulator);
    ASSERT_EQ(stops.size(), 1u);
    EXPECT_EQ(stops[0].second.slot, 19u);
    EXPECT_EQ(stops[0].second.cond_slot, 18u);
    EXPECT_EQ(std::string(stops[0].second.cond_operand), "D0");
    const std::string fl = Uae(*emulator, "fl");
    EXPECT_NE(fl.find("18: D0 != deadbeef"), std::string::npos) << fl;
    EXPECT_NE(fl.find("19: PC == " + Lower(Addr8(kStub))), std::string::npos) << fl;
    emulator->ArmDebugTrace();
    EXPECT_EQ(RunUntilBreak(*emulator, 5), kStub);
    EXPECT_TRUE(core.StopRemove(*smart));
    EXPECT_NE(Uae(*emulator, "fl").find("No breakpoints"), std::string::npos);
}

// The Breakpoints window's model on the stop calls (F19): a breakpoint typed in the console is
// adopted as an entry, and the window's own breakpoint, cleared by a console `fr`, comes back in
// its slot, as it did when the window read `fl` itself.
TEST(DebuggerStopsModel, TheConsoleAndTheWindowSeeEachOther)
{
    auto emulator = BootA500WithStub();
    SKIP_WITHOUT_MACHINE(emulator);
    adm::core::MachineRunControl run(emulator.get());
    adm::core::BreakpointModel model(&run);
    model.Tick(); // the machine is running: nothing to re-inject yet

    Uae(*emulator, "fo 5 PC == " + Addr8(kQuietCode) + " FFFFFFFF 0");
    model.MarkNeedsRefresh();
    model.Tick();
    ASSERT_TRUE(model.IsBreakpointAt(kQuietCode)) << "the console's node is adopted";
    const auto& adopted = model.GetEntries().back();
    EXPECT_EQ(adopted.bpSlot, 5);

    ASSERT_TRUE(model.AddBreakpointAt(kStub, "PC"));
    model.Tick();
    EXPECT_TRUE(CoreHasNodeFor(*emulator, kStub));
    const auto findStub = [&]() -> const adm::core::BreakpointModel::BreakpointEntry* {
        for (const auto& e : model.GetEntries())
            if (e.type == "PC" && e.address == Addr8(kStub))
                return &e;
        return nullptr;
    };
    ASSERT_NE(findStub(), nullptr);
    EXPECT_EQ(findStub()->bpSlot, 19);

    Uae(*emulator, "fr 19");
    EXPECT_FALSE(CoreHasNodeFor(*emulator, kStub));
    model.MarkNeedsRefresh();
    model.Tick();
    EXPECT_TRUE(CoreHasNodeFor(*emulator, kStub)) << "the window sets its breakpoint again";
    ASSERT_NE(findStub(), nullptr);
    EXPECT_EQ(findStub()->bpSlot, 19);
    EXPECT_EQ(model.GetEntries().size(), 2u);
    EXPECT_EQ(RunUntilBreak(*emulator, 5), kStub);

    model.ClearAllByType("");
    EXPECT_NE(Uae(*emulator, "fl").find("No breakpoints"), std::string::npos);
}

// DBG-A3 in the core: a feature's own breakpoint and the user's at the same address are two
// nodes. Clear-all takes the user's and leaves the feature's armed; a console `fr` that drops the
// feature's node is undone on the next refresh, as it is for the user's; the feature's handle
// alone removes it.
TEST(DebuggerStopsModel, AFeaturesOwnBreakpointIsANodeBesideTheUsers)
{
    auto emulator = BootA500WithStub();
    SKIP_WITHOUT_MACHINE(emulator);
    adm::core::MachineRunControl run(emulator.get());
    adm::core::BreakpointModel model(&run);
    model.Tick();

    const int own = model.AddOwnedBreakpoint(kStub, "CATCHTASK");
    ASSERT_NE(own, 0) << model.LastAddError();
    ASSERT_TRUE(model.AddBreakpointAt(kStub, "PC"));
    model.Tick();
    int nodes = 0;
    for (const auto& [id, cond] : DebuggerStops(*emulator))
        nodes += cond.kind == PKC_COND_PC && cond.addr == kStub ? 1 : 0;
    EXPECT_EQ(nodes, 2);

    model.ClearAllByType("");
    model.Tick();
    ASSERT_EQ(DebuggerStops(*emulator).size(), 1u);
    EXPECT_EQ(DebuggerStops(*emulator)[0].second.addr, kStub);
    EXPECT_EQ(RunUntilBreak(*emulator, 5), kStub) << "the feature's breakpoint still stops";
    Resume(*emulator);

    const int slot = model.GetOwnedStops()[0].bpSlot;
    Uae(*emulator, "fr " + std::to_string(slot));
    EXPECT_FALSE(CoreHasNodeFor(*emulator, kStub));
    model.MarkNeedsRefresh();
    model.Tick();
    EXPECT_TRUE(CoreHasNodeFor(*emulator, kStub)) << "set again, as the user's would be";
    EXPECT_TRUE(model.GetEntries().empty()) << "and not adopted as the user's";

    EXPECT_TRUE(model.RemoveOwnedStop(own));
    model.Tick();
    EXPECT_TRUE(DebuggerStops(*emulator).empty());
}

// DBG-05: a task catch and the user share AddTask. exec's AddTask jump-table slot is pointed at
// the VBlank stub while the catch resolves it (and put back after), so the catch's "AddTask"
// breakpoint is hit once a frame. The catch's own stop there is resumed; the user's breakpoint at
// the same address is accepted and its stop is shown; clear-all leaves the catch armed, and
// dropping the catch leaves the user's breakpoint.
TEST(CatchesLive, ATaskCatchAndTheUsersBreakpointShareAddTask)
{
    auto emulator = BootA500WithStub();
    SKIP_WITHOUT_MACHINE(emulator);
    uint8_t* chip = ChipRamAtZero(*emulator);
    ASSERT_NE(chip, nullptr);
    const uint32_t addTaskSlot = PeekLong(chip, 4) - 282; // ExecBase + LVO AddTask
    uint8_t* slot = nullptr; // the slot's 6 bytes, wherever ExecBase is
    for (const auto& region : emulator->GetMemoryRegions())
        if (region.hostPtr && region.writable && addTaskSlot >= region.amigaAddr &&
            addTaskSlot + 6 <= region.amigaAddr + region.size)
            slot = region.hostPtr + (addTaskSlot - region.amigaAddr);
    ASSERT_NE(slot, nullptr) << "ExecBase should be in RAM";
    ASSERT_EQ(PeekLong(slot, 0) >> 16, 0x4EF9u) << "JMP abs.l";
    const uint32_t realAddTask = PeekLong(slot, 2);

    adm::core::MachineRunControl run(emulator.get());
    adm::core::BreakpointModel model(&run);
    model.Tick();
    adm::core::Catches catches;
    catches.Bind([&emulator]() { return emulator.get(); }, &model);
    int id = 0;
    PokeLong(slot, 2, kStub);
    const std::string caught = catches.CatchTask("nosuchtask", &id);
    PokeLong(slot, 2, realAddTask);
    ASSERT_EQ(caught, "");
    ASSERT_EQ(model.GetOwnedStops().size(), 1u);
    EXPECT_EQ(adm::core::ParseHexAddress(model.GetOwnedStops()[0].address), kStub);

    const auto stopAndAsk = [&]() {
        EXPECT_EQ(RunUntilBreak(*emulator, 5), kStub);
        const auto outcome = catches.OnBreak();
        Resume(*emulator);
        return outcome;
    };
    auto outcome = stopAndAsk();
    EXPECT_TRUE(outcome.ours);
    EXPECT_TRUE(outcome.resume) << "the catch's own AddTask stop runs on";

    ASSERT_TRUE(model.AddBreakpointAt(kStub, "PC")) << "the user's breakpoint is not refused";
    outcome = stopAndAsk();
    EXPECT_FALSE(outcome.resume) << "the user's breakpoint stops";
    EXPECT_FALSE(outcome.ours);

    model.ClearAllByType(""); // BDA, the window's Clear all
    model.Tick();
    ASSERT_EQ(catches.Tasks().size(), 1u);
    EXPECT_EQ(model.GetOwnedStops().size(), 1u) << "the catch is still armed";
    outcome = stopAndAsk();
    EXPECT_TRUE(outcome.resume) << "and still works";

    ASSERT_TRUE(model.AddBreakpointAt(kStub, "PC"));
    EXPECT_TRUE(catches.RemoveTask(id));
    EXPECT_TRUE(model.GetOwnedStops().empty());
    EXPECT_TRUE(model.IsBreakpointAt(kStub)) << "dropping the catch leaves the user's breakpoint";
    model.Tick();
    EXPECT_TRUE(CoreHasNodeFor(*emulator, kStub));
}

// DBG-04: an address-pattern watch spans the machine's address space. TRAIN's "every address"
// (AMASK 0) reached the core as $000000-$FFFFFF whatever the machine, so on a 68030 with 32-bit
// addressing it never saw Fast RAM above $00FFFFFF. On a 32-bit machine it now ends at $7FFEFFFF,
// the last address the core's memwatch can map (no model has RAM above it); on a 68000, at
// $FFFFFF as before.
TEST(DebuggerStopsModel, AnEveryAddressWatchSpansTheMachinesAddressSpace)
{
    const auto systemDirectory = std::filesystem::absolute("emulation");
    const auto corePath = systemDirectory / kCoreName;
    if (!std::filesystem::is_regular_file(corePath))
        GTEST_SKIP() << "The bundled core is not present at " << corePath;
    const struct
    {
        adm::AmigaModel model;
        const char* kickstart;
        uint32_t end;
    } cases[] = {
        {adm::AmigaModel::A500, "kick34005.A500", 0x00FFFFFFu},
        {adm::AmigaModel::A4030, "kick40068.A4000", 0x7FFEFFFFu},
    };
    for (const auto& c : cases) {
        if (!std::filesystem::is_regular_file(systemDirectory / c.kickstart))
            GTEST_SKIP() << c.kickstart << " is not present in " << systemDirectory;
        auto emulator = std::make_unique<adm::AmigaEmulator>();
        emulator->SetMuted(true);
        emulator->SetSystemDirectory(systemDirectory.string());
        ASSERT_TRUE(emulator->SelectModelPreset(c.model));
        ASSERT_TRUE(emulator->LoadCore(corePath.string()));
        ASSERT_TRUE(emulator->StartEmpty());
        emulator->StepOneFrame(false); // the core builds the machine at its first frame
        if (!emulator->HasMachineConfig() || !emulator->HasDebuggerStops())
            GTEST_SKIP() << "the bundled core has no machine config or no debugger stops";

        adm::core::MachineRunControl run(emulator.get());
        adm::core::BreakpointModel model(&run);
        model.Tick();
        adm::core::WatchpointSpec spec; // what TRAIN 3 2 sets
        spec.addr = 0;
        spec.len = 1;
        spec.write = true;
        spec.cond.addrMaskEnabled = true;
        spec.cond.addrMask = 0;
        spec.cond.oldEnabled = true;
        spec.cond.oldValue = 3;
        spec.valueEnabled = true;
        spec.value = 2;
        std::string error;
        ASSERT_GE(model.AddWatchpoint(spec, error), 0) << error;
        model.Tick();
        const auto stops = DebuggerStops(*emulator);
        ASSERT_EQ(stops.size(), 1u);
        EXPECT_EQ(stops[0].second.addr, 0u);
        EXPECT_EQ(stops[0].second.end, c.end)
            << adm::GetAmigaModelInfo(c.model).id << ": the span ends at $" << std::hex
            << stops[0].second.end;
    }
}

// December review EMU-03: on the fork every disk load, model change and hard reset drops the core
// image and builds a new one, inside one host frame. The new core holds none of the stops; its ids
// count from 1 again. Once the new machine is built (its first frame) the model sets everything
// again - the watch slots, the exception break, not only PC breakpoints - and an id kept from the
// old image never removes a stop of the new one's.
TEST(DebuggerStopsModel, EverythingIsSetAgainInANewCoreImage)
{
    auto emulator = BootA500WithStub();
    SKIP_WITHOUT_MACHINE(emulator);
    if (!emulator->HasDebuggerStops() || !emulator->HasExceptionBreak())
        GTEST_SKIP() << "the bundled core has no debugger stops or exception break";
    adm::core::MachineRunControl run(emulator.get());
    adm::core::BreakpointModel model(&run);
    model.Tick();

    constexpr uint32_t kIntreq = 0xDFF09C; // Exec's VBlank handler acknowledges it every frame
    constexpr uint64_t kAddressError = uint64_t{1} << 3;
    ASSERT_TRUE(model.AddBreakpointAt(kQuietCode, "PC"));
    adm::core::WatchpointSpec spec;
    spec.addr = kIntreq;
    spec.len = 2;
    spec.write = true;
    std::string error;
    ASSERT_GE(model.AddWatchpoint(spec, error), 0) << error;
    model.SetExceptionMask(kAddressError);
    model.Tick();

    struct Held
    {
        int pc = 0, watch = 0, exception = 0;
    };
    // The list is kept in a local: a range-for over *StopList() would outlive its temporary.
    const auto stopList = [&]() {
        auto list = emulator->CoreApiForTest().StopList();
        return list ? *list : std::vector<adm::pkc::Core::StopEntry>{};
    };
    const auto held = [&]() {
        Held h;
        for (const auto& [id, cond] : stopList()) {
            h.pc += cond.kind == PKC_COND_PC && cond.addr == kQuietCode ? 1 : 0;
            h.watch += cond.kind == PKC_COND_MEMORY && cond.addr == kIntreq ? 1 : 0;
            h.exception += cond.kind == PKC_COND_EXCEPTION && cond.vectors == kAddressError;
        }
        return h;
    };
    ASSERT_EQ(held().pc, 1);
    ASSERT_EQ(held().watch, 1);
    ASSERT_EQ(held().exception, 1);

    const uint64_t generation = emulator->GetCoreImageGeneration();
    emulator->HardReset();
    ASSERT_TRUE(emulator->IsGameLoaded()) << emulator->GetStartError();
    ASSERT_NE(emulator->GetCoreImageGeneration(), generation) << "the reset kept the image";
    EXPECT_TRUE(stopList().empty()) << "a new image starts empty";
    model.Tick(); // no machine yet: the core takes no PC or memory stop until its first frame
    emulator->StepOneFrame(false);
    ASSERT_TRUE(emulator->HasCoreImageRun());

    // Before the model has set anything in the new image, a stop of someone else's takes an id an
    // entry kept; removing that entry leaves the other's stop alone.
    uint32_t foreign = 0;
    const adm::core::BreakpointModel::BreakpointEntry* stale = nullptr;
    for (uint32_t i = 0; i < 8 && !stale; ++i) {
        auto added = emulator->CoreApiForTest().StopAdd(PcCond(kStub + 0x100 + 2 * i));
        ASSERT_TRUE(added);
        foreign = *added;
        for (const auto& e : model.GetEntries())
            if (e.stopId == foreign)
                stale = &e;
    }
    ASSERT_NE(stale, nullptr) << "no entry kept an id the new image gave out";
    if (stale->type == "PC")
        EXPECT_TRUE(model.RemoveEntryAt(kQuietCode, "PC"));
    else
        EXPECT_TRUE(model.RemoveWatchpointSlot(stale->slot));
    EXPECT_TRUE(emulator->CoreApiForTest().StopFind(foreign))
        << "an id from the old image removed a stop of the new one's";
    for (const auto& [id, cond] : stopList())
        (void)emulator->CoreApiForTest().StopRemove(id);
    // Put the removed entry back as it was.
    if (!model.IsBreakpointAt(kQuietCode))
        ASSERT_TRUE(model.AddBreakpointAt(kQuietCode, "PC"));
    else
        ASSERT_GE(model.AddWatchpoint(spec, error), 0) << error;

    model.Tick();
    EXPECT_EQ(held().pc, 1);
    EXPECT_EQ(held().watch, 1);
    EXPECT_EQ(held().exception, 1);
    for (const auto& e : model.GetEntries())
        EXPECT_TRUE(emulator->CoreApiForTest().StopFind(e.stopId))
            << e.type << " " << e.address << " keeps an id the core does not have";

    // The watch fires in the new machine, once its Exec has a VBlank handler in.
    bool watchHit = false;
    for (int i = 0; i < 300 && !watchHit; ++i) {
        emulator->StepOneFrame(false);
        if (!emulator->IsDebugBreakPending())
            continue;
        adm::AmigaEmulator::MemwatchHit hit{};
        watchHit =
            emulator->GetLastMemwatchHit(hit) && hit.addr >= kIntreq && hit.addr < kIntreq + 2;
        Resume(*emulator);
    }
    EXPECT_TRUE(watchHit) << "the watchpoint did not fire in the new machine";

    // Toggling the exception break leaves the PC breakpoint and the watch where they are.
    model.SetExceptionMask(0);
    EXPECT_EQ(held().exception, 0);
    EXPECT_EQ(held().pc, 1);
    EXPECT_EQ(held().watch, 1);
    model.SetExceptionMask(kAddressError);
    EXPECT_EQ(held().exception, 1);
    EXPECT_EQ(held().pc, 1);
    EXPECT_EQ(held().watch, 1);
}

// Each trace entry carries the instruction's own bytes. Before core 1.120.0 the core read its
// opcode table's length (bytes) as words: a NOP came back as 4 bytes and the stub's 6-byte JMP
// as 10, so pc + length - the fall-through the Frame Scrubber and the trace view test - was past
// the next instruction and every instruction looked like a branch.
TEST(CpuTraceCore, EachEntryHoldsItsInstructionsLength)
{
    auto emulator = BootA500WithStub();
    SKIP_WITHOUT_MACHINE(emulator);
    emulator->SetCpuTraceEnabled(true);
    emulator->StepOneFrame(false);
    emulator->StepOneFrame(false);

    int nops = 0, jmps = 0;
    const auto* entries = emulator->GetCpuTracePtr();
    for (int i = 0; i < emulator->GetCpuTraceCount(); ++i) {
        const auto& e = entries[i];
        if (e.pc == kStub || e.pc == kStub + 2 || e.pc == kStub + 4) {
            EXPECT_EQ(e.raw_len, 2) << "NOP at $" << std::hex << e.pc;
            EXPECT_EQ(e.raw[0], 0x4E);
            EXPECT_EQ(e.raw[1], 0x71);
            ++nops;
        } else if (e.pc == kStub + 6) {
            EXPECT_EQ(e.raw_len, 6) << "JMP (abs).L";
            EXPECT_EQ(e.raw[0], 0x4E);
            EXPECT_EQ(e.raw[1], 0xF9);
            ++jmps;
        }
    }
    EXPECT_GE(nops, 3) << "the trace should hold the stub's NOPs";
    EXPECT_GE(jmps, 1) << "and its JMP";
}

} // namespace
