// Copper-chained blits on a 68040 with an MMU ran at a fraction of their speed.
//
// Nothing schedules a cycle-exact blitter: decide_blitter() advances it whenever something
// catches the chipset up - every colour clock under a cycle-exact CPU, otherwise only at a CPU
// chip-bus access, a custom register access or the end of the line. The 68040/060 MMU loops spend
// their CPU time through plain do_cycles(), so with the CPU running from fast RAM the end of each
// blit, and the copper's blitter-finished wait behind it, was noticed up to a line late (17 Nov
// 2026: 11-14 colour clocks a word on an A4040 against ~6 on an A4030). Core 1.127.0 (patch 1640)
// polls such a blit.
//
// The test runs one copper list - sixteen 128-word A->D blits under a 5-plane lores display, each
// started by the copper when the last one ends - on an A4030 and an A4040 with the CPU spinning in
// fast RAM, and wants the A4040 to time the chain as the A4030 does. On core 1.126.0 the A4040's
// blits came out not slow but wrong the other way: each started exactly two lines after the last,
// at the same beam position, and logged 405 colour clocks - less than 128 words can take under
// this display - its end caught up in a lump at the start of a line (against the A4030's ~480,
// ~541 apart). With the DMA slot recorder on, the live probe saw the same fault as 625 a blit.

#include <gtest/gtest.h>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>
#include "core/AmigaEmulator.h"
#include "core/ArMemoryAccess.h"

namespace {

#if defined(_WIN32)
constexpr const char* kCoreName = "peekaboo_core.dll";
#elif defined(__APPLE__)
constexpr const char* kCoreName = "peekaboo_core.dylib";
#else
constexpr const char* kCoreName = "peekaboo_core.so";
#endif

constexpr uint32_t kCopperList = 0x100000; // chip RAM, clear of what Kickstart 3.1 uses
constexpr uint32_t kPlanes = 0x110000;
constexpr uint32_t kBlitSrc = 0x140000;
constexpr uint32_t kBlitDst = 0x150000;
constexpr uint32_t kLoop = 0x00700000; // fast RAM on both A4000 presets
constexpr uint32_t kLevel3Autovector = 0x6C;
constexpr int kChain = 16;
constexpr uint16_t kChainLine = 0x40;
constexpr uint32_t kCustom = 0xDFF000;

void Move(std::vector<uint16_t>& list, uint16_t reg, uint32_t value)
{
    list.push_back(reg);
    list.push_back(static_cast<uint16_t>(value));
}

std::vector<uint8_t> CopperList()
{
    std::vector<uint16_t> list;
    Move(list, 0x100, 0x5200); // BPLCON0: 5 planes
    Move(list, 0x102, 0);
    Move(list, 0x104, 0);
    Move(list, 0x1FC, 0); // FMODE: one-word fetches
    Move(list, 0x08E, 0x2C81);
    Move(list, 0x090, 0x2CC1);
    Move(list, 0x092, 0x0038); // lores DDF
    Move(list, 0x094, 0x00D0);
    Move(list, 0x108, 0);
    Move(list, 0x10A, 0);
    for (uint16_t i = 0; i < 5; ++i) {
        const uint32_t plane = kPlanes + i * 0x2800u;
        Move(list, static_cast<uint16_t>(0x0E0 + i * 4), plane >> 16);
        Move(list, static_cast<uint16_t>(0x0E2 + i * 4), plane & 0xFFFF);
    }
    list.push_back(static_cast<uint16_t>((kChainLine << 8) | 0x01)); // WAIT for the chain's line
    list.push_back(0xFFFE);
    for (int i = 0; i < kChain; ++i) {
        Move(list, 0x040, 0x09F0); // BLTCON0: A -> D copy
        Move(list, 0x042, 0);
        Move(list, 0x044, 0xFFFF);
        Move(list, 0x046, 0xFFFF);
        Move(list, 0x050, kBlitSrc >> 16);
        Move(list, 0x052, kBlitSrc & 0xFFFF);
        Move(list, 0x054, kBlitDst >> 16);
        Move(list, 0x056, kBlitDst & 0xFFFF);
        Move(list, 0x064, 0);
        Move(list, 0x066, 0);
        Move(list, 0x058, (4 << 6) | 32); // BLTSIZE: 4 rows of 32 words
        list.push_back(0x0001);           // WAIT for the blitter to finish
        list.push_back(0x0000);
    }
    list.push_back(0xFFFF);
    list.push_back(0xFFFE);

    std::vector<uint8_t> bytes;
    for (const uint16_t word : list) {
        bytes.push_back(static_cast<uint8_t>(word >> 8));
        bytes.push_back(static_cast<uint8_t>(word));
    }
    return bytes;
}

struct ChainTiming
{
    int blits = 0;
    double meanBlit = 0.0;     // colour clocks from a blit's start to its end
    double meanInterval = 0.0; // from one blit's start to the next: the copper's wake included
    bool cpuInLoop = false;
};

// Boots `model` to Kickstart 3.1's insert-disk screen, takes the machine over with the copper
// chain and parks the CPU in a fast-RAM loop, then times the chain's blits over one frame.
// nullopt when the core or the model's ROM is missing.
std::optional<ChainTiming> RunChain(adm::AmigaModel model)
{
    const auto systemDirectory = std::filesystem::absolute("emulation");
    const char* env = std::getenv("PEEKABOO_TEST_WINUAE_CORE");
    const auto corePath = env && *env ? std::filesystem::path(env) : systemDirectory / kCoreName;
    if (!std::filesystem::is_regular_file(corePath))
        return std::nullopt;
    // Heap allocated: AmigaEmulator is several megabytes.
    auto emulator = std::make_unique<adm::AmigaEmulator>();
    // Muted: StartEmpty() opens a real host playback device. See EmulatorWarmResetTest.
    emulator->SetMuted(true);
    emulator->SetSystemDirectory(systemDirectory.string());
    if (!emulator->SelectModelPreset(model) || !emulator->LoadCore(corePath.string()) ||
        !emulator->StartEmpty())
        return std::nullopt;
    for (int i = 0; i < 300; ++i)
        emulator->StepOneFrame(false);

    adm::core::ArMemoryAccess mem;
    std::vector<adm::core::ArMemoryAccess::Region> regions;
    for (const auto& r : emulator->GetMemoryRegions())
        regions.push_back({r.hostPtr, r.amigaAddr, r.size, r.name, r.writable});
    mem.SetRegions(std::move(regions));
    std::string err;
    const auto copper = CopperList();
    const uint8_t loop[] = {0x60, 0xFE}; // bra.s *
    const uint8_t vector[] = {static_cast<uint8_t>(kLoop >> 24), static_cast<uint8_t>(kLoop >> 16),
                              static_cast<uint8_t>(kLoop >> 8), static_cast<uint8_t>(kLoop)};
    if (!mem.Write(kCopperList, copper.data(), copper.size(), err) ||
        !mem.Write(kLoop, loop, sizeof(loop), err) ||
        !mem.Write(kLevel3Autovector, vector, sizeof(vector), err)) {
        ADD_FAILURE() << "memory write: " << err;
        return ChainTiming{};
    }

    auto custom = [&](uint32_t reg, uint16_t value) {
        EXPECT_TRUE(emulator->WriteCustomRegister(kCustom + reg, value)) << std::hex << reg;
    };
    custom(0x09A, 0x7FFF); // INTENA: everything off, Exec stops
    custom(0x096, 0x7FFF); // DMACON: everything off
    custom(0x080, kCopperList >> 16);
    custom(0x082, kCopperList & 0xFFFF);
    custom(0x02E, 0x0002); // COPCON: CDANG, so the copper may write the blitter
    custom(0x096, 0x83C0); // DMAEN | BPLEN | COPEN | BLTEN
    custom(0x088, 0);      // COPJMP1

    // One VBlank in: the CPU takes it into the loop at IPL 3 and never leaves, so from here on
    // it makes no chip-bus access at all.
    custom(0x09C, 0x7FFF);
    custom(0x09A, 0xC020); // INTEN | VERTB
    ChainTiming timing;
    for (int i = 0; i < 10 && !timing.cpuInLoop; ++i) {
        emulator->StepOneFrame(false);
        adm::AmigaEmulator::CpuState cpu{};
        timing.cpuInLoop = emulator->GetCpuState(cpu) && cpu.pc == kLoop;
    }
    custom(0x09A, 0x7FFF);
    for (int i = 0; i < 3; ++i)
        emulator->StepOneFrame(false);

    std::vector<adm::AmigaEmulator::BlitEvent> events(adm::AmigaEmulator::kMaxBlitEvents);
    const int count = emulator->GetBlitEvents(events.data(), static_cast<int>(events.size()));
    uint64_t first = 0, last = 0, total = 0;
    for (int i = 0; i < count; ++i) {
        const auto& e = events[static_cast<size_t>(i)];
        if (e.vpos < kChainLine || !e.fromCopper || e.end_cycle <= e.start_cycle)
            continue;
        if (timing.blits++ == 0)
            first = e.start_cycle;
        last = e.start_cycle;
        total += e.end_cycle - e.start_cycle;
    }
    if (timing.blits > 1) {
        timing.meanBlit = static_cast<double>(total) / timing.blits;
        timing.meanInterval = static_cast<double>(last - first) / (timing.blits - 1);
    }
    return timing;
}

// Within 5% of the A4030's, either way.
::testing::AssertionResult Matches(const char* what, double a4040, double a4030)
{
    if (a4040 > a4030 * 0.95 && a4040 < a4030 * 1.05)
        return ::testing::AssertionSuccess();
    return ::testing::AssertionFailure()
           << what << ": A4040 " << a4040 << " colour clocks, A4030 " << a4030;
}

// PuAE got there with a poll (patch 1640); WinUAE 6.1's chipset, rewritten in 6.0, is measured.
TEST(CeBlitterPoll, AnA4040TimesACopperChainAsAnA4030Does)
{
    const auto a4030 = RunChain(adm::AmigaModel::A4030);
    if (!a4030)
        GTEST_SKIP() << "The bundled core or the A4000 Kickstart is not present in emulation/";
    const auto a4040 = RunChain(adm::AmigaModel::A4040);
    ASSERT_TRUE(a4040);

    ASSERT_TRUE(a4030->cpuInLoop) << "the A4030's CPU never reached the fast-RAM loop";
    ASSERT_TRUE(a4040->cpuInLoop) << "the A4040's CPU never reached the fast-RAM loop";
    ASSERT_EQ(a4030->blits, kChain);
    ASSERT_EQ(a4040->blits, kChain);
    // 128 words, two slots each, in the 123 free slots a line leaves under 5 lores planes.
    EXPECT_GT(a4030->meanBlit, 450.0);
    EXPECT_TRUE(Matches("mean blit", a4040->meanBlit, a4030->meanBlit));
    EXPECT_TRUE(Matches("mean blit-to-blit", a4040->meanInterval, a4030->meanInterval));
    std::printf("A4030 blit %.1f, interval %.1f; A4040 blit %.1f, interval %.1f\n", a4030->meanBlit,
                a4030->meanInterval, a4040->meanBlit, a4040->meanInterval);
}

} // namespace
