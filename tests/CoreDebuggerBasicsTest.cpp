// Phase 2 group 1 (debugger basics): the CPU, a CIA and the custom registers as the debugger reads
// them, the disassembler, the assembler and the console, through the host's own calls, on the
// core (PEEKABOO_TEST_WINUAE_CORE's, else the bundled one). tests/native/regs_probe.s leaves
// known values in the machine and loops on one instruction; the core must show them, as PuAE's
// did.

#include "core/AmigaEmulator.h"
#include "core/CpuExtState.h"

#include <gtest/gtest.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace {

namespace fs = std::filesystem;

#ifdef _WIN32
constexpr const char* kCoreName = "peekaboo_core.dll";
#elif defined(__APPLE__)
constexpr const char* kCoreName = "peekaboo_core.dylib";
#else
constexpr const char* kCoreName = "peekaboo_core.so";
#endif

// The core PEEKABOO_TEST_WINUAE_CORE names, else the bundled one.
fs::path CorePath()
{
    if (const char* env = std::getenv("PEEKABOO_TEST_WINUAE_CORE"); env && *env)
        return fs::path(env);
    return fs::absolute("emulation") / kCoreName;
}

// A floppy whose boot block is `code` (at offset 12), with the root block at 880 and the sum
// Kickstart checks.
std::vector<uint8_t> BootBlockDisk(const uint8_t* code, size_t length)
{
    std::vector<uint8_t> disk(901120, 0);
    disk[0] = 'D';
    disk[1] = 'O';
    disk[2] = 'S';
    disk[10] = 0x03;
    disk[11] = 0x70;
    std::memcpy(disk.data() + 12, code, length);
    uint32_t sum = 0;
    for (size_t i = 0; i < 1024; i += 4) {
        const uint32_t v = (uint32_t(disk[i]) << 24) | (uint32_t(disk[i + 1]) << 16) |
                           (uint32_t(disk[i + 2]) << 8) | disk[i + 3];
        const uint32_t before = sum;
        sum += v;
        if (sum < before)
            ++sum;
    }
    sum = ~sum;
    for (int i = 0; i < 4; ++i)
        disk[4 + i] = uint8_t(sum >> (24 - 8 * i));
    return disk;
}

std::vector<uint8_t> RegsProbeDisk()
{
    static const uint8_t code[] = {
#include "native/regs_probe.inc"
    };
    return BootBlockDisk(code, sizeof(code));
}

// What one core shows once the probe is looping.
struct Reading
{
    adm::AmigaEmulator::CpuState cpu{};
    adm::core::CIAState cia{};
    uint16_t color00 = 0, intenar = 0xFFFF;
    std::string loopText, hex;
    uint32_t loopLength = 0;
    std::vector<uint16_t> addq;
    std::string console;
};

void ReadProbe(const fs::path& corePath, Reading& out)
{
    auto emulator = std::make_unique<adm::AmigaEmulator>(); // ~5 MB: the heap
    auto& emu = *emulator;
    emu.SetMuted(true);
    emu.SetSystemDirectory(fs::absolute("emulation").string());
    ASSERT_TRUE(emu.SelectModelPreset(adm::AmigaModel::A500));
    ASSERT_TRUE(emu.LoadCore(corePath.string())) << corePath;
    ASSERT_TRUE(emu.StartEmpty());
    ASSERT_TRUE(emu.InsertDisk(0, RegsProbeDisk()));
    bool looping = false;
    for (int frame = 0; frame < 800 && !looping; ++frame) {
        emu.StepOneFrame(false);
        if (frame % 25 == 24 && emu.GetCpuState(out.cpu))
            looping = out.cpu.d[0] == 0xDD000000u && out.cpu.pc == out.cpu.d[7];
    }
    ASSERT_TRUE(looping) << "the probe never reached its loop";
    emu.StepOneFrame(false); // a frame more: nothing may change
    ASSERT_TRUE(emu.GetCpuState(out.cpu));
    ASSERT_TRUE(emu.GetCIARegisters(out.cia));
    ASSERT_TRUE(emu.ReadCustomRegisterWord(0x180, out.color00));
    ASSERT_TRUE(emu.ReadCustomRegisterWord(0x01C, out.intenar));
    adm::core::CpuExtendedState ext;
    ASSERT_TRUE(emu.GetCpuExtState(ext));
    EXPECT_EQ(ext.cpuModel, 68000);
    char mnemo[128] = {}, hex[64] = {};
    uint32_t next = 0;
    ASSERT_TRUE(emu.Disassemble(out.cpu.pc, mnemo, sizeof(mnemo), hex, sizeof(hex), next));
    out.loopText = mnemo;
    out.hex = hex;
    out.loopLength = next - out.cpu.pc;
    uint16_t words[16] = {};
    const int n = emu.Assemble("addq.w #1,d5", out.cpu.pc, words, 16);
    out.addq.assign(words, words + std::max(n, 0));
    ASSERT_TRUE(emu.ExecuteDebugCommand("r", out.console));
}

void ExpectProbe(const Reading& r)
{
    for (int i = 0; i < 7; ++i) {
        EXPECT_EQ(r.cpu.d[i], 0xDD000000u + uint32_t(i) * 0x00111111u) << "D" << i;
        EXPECT_EQ(r.cpu.a[i], 0xAA000000u + uint32_t(i) * 0x00111111u) << "A" << i;
    }
    EXPECT_EQ(r.cpu.pc, r.cpu.d[7]) << "the PC is the loop's";
    EXPECT_EQ(r.cpu.sr & 0x1F, 0x15) << "the condition codes";
    const adm::core::CIAChip& b = r.cia.b;
    EXPECT_EQ(b.talo, 0x34);
    EXPECT_EQ(b.tahi, 0x12);
    EXPECT_EQ(b.tblo, 0x78);
    EXPECT_EQ(b.tbhi, 0x56);
    EXPECT_EQ(b.cra & 1, 0) << "timer A stopped";
    EXPECT_EQ(b.crb & 1, 0) << "timer B stopped";
    EXPECT_EQ(b.imask, 0);
    EXPECT_EQ(r.color00, 0x0123) << "the write shadow";
    EXPECT_EQ(r.intenar, 0) << "INTENAR, peeked";
    // BRA.S: WinUAE 6.1 says BRA.B (PuAE's short disassembler named the condition, BT.b).
    EXPECT_TRUE(r.loopText.rfind("BRA", 0) == 0) << r.loopText;
    EXPECT_EQ(r.loopLength, 2u);
    EXPECT_NE(r.hex.find("60fe"), std::string::npos) << r.hex;
    EXPECT_EQ(r.addq, std::vector<uint16_t>{0x5245});
    char d5[16];
    std::snprintf(d5, sizeof(d5), "%08X", r.cpu.d[5]);
    EXPECT_NE(r.console.find(d5), std::string::npos) << r.console;
}

} // namespace

TEST(NativeCoreDebuggerBasics, TheRegisterProbeReadsAsTheProgramLeftIt)
{
    const fs::path core = CorePath();
    if (!fs::is_regular_file(core))
        GTEST_SKIP() << "no core at " << core;
    Reading reading;
    ReadProbe(core, reading);
    ExpectProbe(reading);
}

namespace {

// Kickstart 1.3's first `count` instructions from its entry ($FC00D2), as the host disassembles
// them on one core, at the insert-disk screen.
std::vector<std::pair<uint32_t, std::string>> KickstartListing(const fs::path& corePath, int count)
{
    std::vector<std::pair<uint32_t, std::string>> out;
    auto emulator = std::make_unique<adm::AmigaEmulator>();
    auto& emu = *emulator;
    emu.SetMuted(true);
    emu.SetSystemDirectory(fs::absolute("emulation").string());
    if (!emu.SelectModelPreset(adm::AmigaModel::A500) || !emu.LoadCore(corePath.string()) ||
        !emu.StartEmpty())
        return out;
    for (int i = 0; i < 50; ++i)
        emu.StepOneFrame(false);
    uint32_t pc = 0xFC00D2;
    for (int i = 0; i < count; ++i) {
        char mnemo[128] = {}, hex[64] = {};
        uint32_t next = 0;
        if (!emu.Disassemble(pc, mnemo, sizeof(mnemo), hex, sizeof(hex), next))
            break;
        out.emplace_back(next - pc, mnemo);
        pc = next;
    }
    return out;
}

} // namespace

uint64_t Fnv1a(uint64_t h, uint32_t v) { return (h ^ v) * 0x100000001b3ull; }

// Phase 2 group 1: the disassembler walks Kickstart 1.3 as PuAE's did - each instruction's
// length the same (a different length would put every later line on the wrong address), up
// to the first opcode the 68000 lacks. There PuAE's said ILLEGAL (a word) and WinUAE 6.1's
// decodes it in brackets ("[ MOVEC d1,VBR ]", its whole length), and the walks part. The
// blessed values are PuAE's walk: that line, and a hash of every length before it.
TEST(NativeCoreDebuggerBasics, KickstartDisassemblesToTheInstructionsPuaesDid)
{
    constexpr int kFirstMissingOpcode = 135;
    constexpr uint64_t kLengthsBefore = 0x96E07C0BF22DCE93ull;
    const fs::path core = CorePath();
    if (!fs::is_regular_file(core))
        GTEST_SKIP() << "no core at " << core;
    const auto listing = KickstartListing(core, 1000);
    ASSERT_EQ(listing.size(), 1000u);
    int illegal = 0;
    uint64_t lengths = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < listing.size() && !illegal; ++i) {
        if (listing[i].second.rfind("ILLEGAL", 0) == 0 || listing[i].second.rfind("[", 0) == 0)
            illegal = int(i) + 1;
        else
            lengths = Fnv1a(lengths, listing[i].first);
    }
    EXPECT_EQ(illegal, kFirstMissingOpcode);
    EXPECT_EQ(lengths, kLengthsBefore) << std::hex << "0x" << lengths;
}
