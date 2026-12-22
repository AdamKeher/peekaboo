// BlitProfiler's destination-word buffers (APP-16).
//
// With destination capture on, Update() puts each blit's D words in a buffer from a pool, and a
// pooled buffer nothing else holds is handed out again the next frame: the k-th blit of every
// frame gets the same vector. So a buffer's address is no identity across frames. The Blitter
// window's thumbnail cache (ui/BlitDestPreview) keyed its textures on that address alone and
// showed the first frame's picture for ever; it now holds the buffer while the entry lives. This
// test pins both halves of the pool's contract that rests on: an unheld buffer is reused, a held
// one is never handed out again and keeps its words.
//
// The blits come from a real machine: Kickstart 3.1 on an A1200 is taken over with a copper list
// that runs one A->D blit a frame, its source rewritten between frames.

#include <gtest/gtest.h>

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include "core/AmigaEmulator.h"
#include "core/ArMemoryAccess.h"
#include "core/BlitProfiler.h"

namespace {

#if defined(_WIN32)
constexpr const char* kCoreName = "peekaboo_core.dll";
#elif defined(__APPLE__)
constexpr const char* kCoreName = "peekaboo_core.dylib";
#else
constexpr const char* kCoreName = "peekaboo_core.so";
#endif

// Chip RAM clear of what Kickstart 3.1 uses (as CeBlitterPollTest).
constexpr uint32_t kCopperList = 0x100000;
constexpr uint32_t kBlitSrc = 0x140000;
constexpr uint32_t kBlitDst = 0x150000;
constexpr uint32_t kLoop = 0x160000;
constexpr uint32_t kLevel3Autovector = 0x6C;
constexpr uint32_t kCustom = 0xDFF000;
constexpr int kBlitWords = 4;

void Move(std::vector<uint16_t>& list, uint16_t reg, uint32_t value)
{
    list.push_back(reg);
    list.push_back(static_cast<uint16_t>(value));
}

// One A->D copy of kBlitWords words from kBlitSrc to kBlitDst at line $40, every frame.
std::vector<uint8_t> CopperList()
{
    std::vector<uint16_t> list;
    list.push_back(0x4001); // WAIT line $40
    list.push_back(0xFFFE);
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
    Move(list, 0x058, (1 << 6) | kBlitWords); // BLTSIZE: 1 row
    list.push_back(0x0001);                   // WAIT for the blitter to finish
    list.push_back(0x0000);
    list.push_back(0xFFFF);
    list.push_back(0xFFFE);

    std::vector<uint8_t> bytes;
    for (const uint16_t word : list) {
        bytes.push_back(static_cast<uint8_t>(word >> 8));
        bytes.push_back(static_cast<uint8_t>(word));
    }
    return bytes;
}

struct BlitMachine
{
    std::unique_ptr<adm::AmigaEmulator> emulator;
    adm::core::ArMemoryAccess mem;
    std::string skip; // why the machine could not be had; empty when it runs
};

// Boots an A1200 to Kickstart 3.1's insert-disk screen, takes it over with the copper list, parks
// the CPU in a chip-RAM loop with every interrupt off, and turns destination capture on.
void Boot(BlitMachine& m)
{
    const auto systemDirectory = std::filesystem::absolute("emulation");
    const char* env = std::getenv("PEEKABOO_TEST_WINUAE_CORE");
    const auto corePath = env && *env ? std::filesystem::path(env) : systemDirectory / kCoreName;
    if (!std::filesystem::is_regular_file(corePath)) {
        m.skip = "The bundled core is not present in emulation/";
        return;
    }
    // Heap allocated: AmigaEmulator is several megabytes.
    m.emulator = std::make_unique<adm::AmigaEmulator>();
    // Muted: StartEmpty() opens a real host playback device. See EmulatorWarmResetTest.
    m.emulator->SetMuted(true);
    m.emulator->SetSystemDirectory(systemDirectory.string());
    if (!m.emulator->SelectModelPreset(adm::AmigaModel::A1200OG) ||
        !m.emulator->LoadCore(corePath.string()) || !m.emulator->StartEmpty()) {
        m.skip = "The A1200 Kickstart is not present in emulation/";
        return;
    }
    if (!m.emulator->HasBlitDataCapture()) {
        m.skip = "The core has no blitter destination capture";
        return;
    }
    for (int i = 0; i < 300; ++i)
        m.emulator->StepOneFrame(false);

    std::vector<adm::core::ArMemoryAccess::Region> regions;
    for (const auto& r : m.emulator->GetMemoryRegions())
        regions.push_back({r.hostPtr, r.amigaAddr, r.size, r.name, r.writable});
    m.mem.SetRegions(std::move(regions));
    std::string err;
    const auto copper = CopperList();
    const uint8_t loop[] = {0x60, 0xFE}; // bra.s *
    const uint8_t vector[] = {static_cast<uint8_t>(kLoop >> 24), static_cast<uint8_t>(kLoop >> 16),
                              static_cast<uint8_t>(kLoop >> 8), static_cast<uint8_t>(kLoop)};
    ASSERT_TRUE(m.mem.Write(kCopperList, copper.data(), copper.size(), err)) << err;
    ASSERT_TRUE(m.mem.Write(kLoop, loop, sizeof(loop), err)) << err;
    ASSERT_TRUE(m.mem.Write(kLevel3Autovector, vector, sizeof(vector), err)) << err;

    auto custom = [&](uint32_t reg, uint16_t value) {
        EXPECT_TRUE(m.emulator->WriteCustomRegister(kCustom + reg, value)) << std::hex << reg;
    };
    custom(0x09A, 0x7FFF); // INTENA: everything off, Exec stops
    custom(0x096, 0x7FFF); // DMACON: everything off
    custom(0x080, kCopperList >> 16);
    custom(0x082, kCopperList & 0xFFFF);
    custom(0x02E, 0x0002); // COPCON: CDANG, so the copper may write the blitter
    custom(0x096, 0x82C0); // DMAEN | COPEN | BLTEN
    custom(0x088, 0);      // COPJMP1

    // One VBlank in: the CPU takes it into the loop at IPL 3 and never leaves.
    custom(0x09C, 0x7FFF);
    custom(0x09A, 0xC020); // INTEN | VERTB
    bool inLoop = false;
    for (int i = 0; i < 10 && !inLoop; ++i) {
        m.emulator->StepOneFrame(false);
        adm::AmigaEmulator::CpuState cpu{};
        inLoop = m.emulator->GetCpuState(cpu) && cpu.pc == kLoop;
    }
    custom(0x09A, 0x7FFF);
    ASSERT_TRUE(inLoop) << "the CPU never reached the loop";

    m.emulator->SetBlitDataCaptureEnabled(true);
    for (int i = 0; i < 2; ++i)
        m.emulator->StepOneFrame(false);
}

// Writes `first`, first+1, ... as the blit's source, runs a frame and harvests it. Returns the
// frame's record of the blit, or null when there is none with destination words.
const adm::core::BlitRecord* RunFrame(BlitMachine& m, adm::core::BlitProfiler& prof, uint16_t first)
{
    uint8_t src[kBlitWords * 2];
    for (int i = 0; i < kBlitWords; ++i) {
        const auto w = static_cast<uint16_t>(first + i);
        src[i * 2] = static_cast<uint8_t>(w >> 8);
        src[i * 2 + 1] = static_cast<uint8_t>(w);
    }
    std::string err;
    EXPECT_TRUE(m.mem.Write(kBlitSrc, src, sizeof(src), err)) << err;
    m.emulator->StepOneFrame(false);
    prof.Update(m.emulator.get());
    for (const auto& rec : prof.GetCurrentFrame()) {
        if (rec.raw.bltdpt == kBlitDst && rec.destWords && !rec.destWords->empty())
            return &rec;
    }
    return nullptr;
}

TEST(BlitProfilerTest, WordBufferReusedAcrossFrames)
{
    BlitMachine m;
    Boot(m);
    if (HasFatalFailure())
        return;
    if (!m.skip.empty())
        GTEST_SKIP() << m.skip;

    // Large (a frame's raw events): on the heap.
    auto prof = std::make_unique<adm::core::BlitProfiler>();

    // Frame 1: nothing outside the profiler keeps the buffer.
    const adm::core::BlitRecord* rec = RunFrame(m, *prof, 0x1110);
    ASSERT_NE(rec, nullptr) << "no captured blit in frame 1";
    ASSERT_EQ(rec->destWords->size(), static_cast<size_t>(kBlitWords));
    EXPECT_EQ(rec->destWords->front().addr, kBlitDst);
    EXPECT_EQ(rec->destWords->front().val, 0x1110);
    const void* first = rec->destWords.get();

    // Frame 2: the same buffer again, other words in it. Its address names no frame.
    rec = RunFrame(m, *prof, 0x2220);
    ASSERT_NE(rec, nullptr) << "no captured blit in frame 2";
    EXPECT_EQ(rec->destWords.get(), first) << "the pool no longer reuses an unheld buffer";
    EXPECT_EQ(rec->destWords->front().val, 0x2220);

    // Held, as the thumbnail cache holds the buffer behind a texture: frame 3 gets another, and
    // the held one keeps frame 2's words.
    const std::shared_ptr<const std::vector<adm::AmigaEmulator::BlitWord>> held = rec->destWords;
    rec = RunFrame(m, *prof, 0x3330);
    ASSERT_NE(rec, nullptr) << "no captured blit in frame 3";
    EXPECT_NE(rec->destWords.get(), held.get());
    EXPECT_EQ(rec->destWords->front().val, 0x3330);
    ASSERT_EQ(held->size(), static_cast<size_t>(kBlitWords));
    EXPECT_EQ(held->front().val, 0x2220);
    EXPECT_EQ(held->back().val, 0x2223);
}

} // namespace
