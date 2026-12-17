#include "core/AmigaEmulator.h"
#include "core/BreakpointCommand.h"

#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>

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
constexpr const char* kCoreName = "puae_libretro.dll";
#elif defined(__APPLE__)
constexpr const char* kCoreName = "puae_libretro.dylib";
#else
constexpr const char* kCoreName = "puae_libretro.so";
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

#define SKIP_WITHOUT_MACHINE(e)                                                                    \
    if (!(e))                                                                                      \
    GTEST_SKIP() << "Bundled PuAE core or ROM is not present in emulation/, or the VBlank stub "   \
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

    // Back at the same address, counted this time: skip two hits, stop on the third.
    for (const auto& cmd :
         adm::core::BuildSmartBreakpointAddCommands(Addr8(kStub), 19, false, "", "", 0, 0, -1, 2))
        Uae(*emulator, cmd);
    emulator->ArmDebugTrace();
    int framesToStop = 0;
    uint32_t pc = 0;
    for (; framesToStop < 10 && pc == 0; ++framesToStop)
        pc = RunUntilBreak(*emulator, 1);
    EXPECT_EQ(pc, kStub);
    EXPECT_EQ(framesToStop, 3) << "an ignore count of 2 stops on the third hit";
}

// A conditional breakpoint is two nodes, the condition chained from the PC node. Clearing both
// leaves nothing armed - the report had the old condition still firing after a remove.
TEST(BreakpointLifecycle, ClearingAConditionalBreakpointClearsBothNodes)
{
    auto emulator = BootA500WithStub();
    SKIP_WITHOUT_MACHINE(emulator);

    // D7 == D7 & 0 == 0: true on every hit, so the condition never hides the breakpoint.
    for (const auto& cmd : adm::core::BuildSmartBreakpointAddCommands(Addr8(kStub), 19, true, "D7",
                                                                      "==", 0, 0, 18, 0))
        Uae(*emulator, cmd);
    emulator->ArmDebugTrace();
    ASSERT_EQ(RunUntilBreak(*emulator, 5), kStub);

    for (const auto& cmd : adm::core::BuildSmartBreakpointRemoveCommands(19, true, 18))
        Uae(*emulator, cmd);
    const std::string fl = Uae(*emulator, "fl");
    EXPECT_NE(fl.find("No breakpoints"), std::string::npos) << fl;
    Resume(*emulator);
    EXPECT_EQ(RunUntilBreak(*emulator, 10), 0u);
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
