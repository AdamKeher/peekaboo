// The blitter visualisation's spans (the third run's part D2). An A500 is taken over by a copper
// list that shows one bitplane and blits two filled rectangles into it every frame, before the
// display; the frame's spans are compared with the ones blessed for each display. They were
// PuAE's, which the WinUAE core matched span for span when it replaced PuAE (phase 5).

#include <gtest/gtest.h>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <optional>
#include <sstream>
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

constexpr uint32_t kCopperList = 0x20000;
constexpr uint32_t kPlane = 0x30000;
constexpr uint32_t kPlane2 = 0x38000;
constexpr uint32_t kLoop = 0x00C00000; // the A500's slow RAM
constexpr uint32_t kLevel3Autovector = 0x6C;
constexpr uint32_t kCustom = 0xDFF000;

struct Display
{
    bool hires = false;
    uint16_t bplcon1 = 0;
    bool plane2 = false;     // two planes, the blits into the second (an even plane: PF2's delay)
    uint16_t ddfstrt = 0x38; // lores; hires takes $3C
    // The blessed frame: FNV-1a over Describe(), and the map's writes and tags.
    uint64_t hash = 0;
    uint64_t writes = 0, tags = 0;
};

void Move(std::vector<uint16_t>& list, uint16_t reg, uint32_t value)
{
    list.push_back(reg);
    list.push_back(static_cast<uint16_t>(value));
}

// A filled rectangle of `words` words by `rows` rows at word `x` of row `y`, D only.
void Fill(std::vector<uint16_t>& list, uint32_t plane, int stride, int x, int y, int words,
          int rows)
{
    const uint32_t dst = plane + uint32_t(y * stride + x * 2);
    Move(list, 0x040, 0x01FF); // BLTCON0: D, all ones
    Move(list, 0x042, 0);
    Move(list, 0x054, dst >> 16);
    Move(list, 0x056, dst & 0xFFFF);
    Move(list, 0x066, uint32_t(stride - words * 2));
    Move(list, 0x058, uint32_t((rows << 6) | words));
    list.push_back(0x0001); // WAIT for the blitter to finish
    list.push_back(0x0000);
}

std::vector<uint8_t> CopperList(const Display& d)
{
    const int stride = d.hires ? 80 : 40;
    std::vector<uint16_t> list;
    const uint16_t planes = d.plane2 ? 0x2000 : 0x1000;
    Move(list, 0x100, uint32_t((d.hires ? 0x8200 : 0x0200) | planes));
    Move(list, 0x102, d.bplcon1);
    Move(list, 0x104, 0);
    // The window opens where the fetch's first word shows: DIWSTRT = 2 * DDFSTRT + 17 (lores).
    Move(list, 0x08E, d.hires ? 0x2C81 : uint32_t(0x2C00 | (2 * d.ddfstrt + 17)));
    Move(list, 0x090, 0x2CC1);
    Move(list, 0x092, d.hires ? 0x003C : d.ddfstrt);
    Move(list, 0x094, d.hires ? 0x00D4 : 0x00D0);
    Move(list, 0x108, 0);
    Move(list, 0x10A, 0);
    Move(list, 0x0E0, kPlane >> 16);
    Move(list, 0x0E2, kPlane & 0xFFFF);
    Move(list, 0x0E4, kPlane2 >> 16);
    Move(list, 0x0E6, kPlane2 & 0xFFFF);
    Move(list, 0x180, 0x000);
    Move(list, 0x182, 0xFFF);
    list.push_back(0x1001); // WAIT for line $10, before the display
    list.push_back(0xFFFE);
    const uint32_t target = d.plane2 ? kPlane2 : kPlane;
    Fill(list, target, stride, 5, 20, 4, 10);
    Fill(list, target, stride, 12, 60, 3, 8);
    list.push_back(0xFFFF);
    list.push_back(0xFFFE);
    std::vector<uint8_t> bytes;
    for (const uint16_t word : list) {
        bytes.push_back(static_cast<uint8_t>(word >> 8));
        bytes.push_back(static_cast<uint8_t>(word));
    }
    return bytes;
}

struct Result
{
    std::vector<adm::AmigaEmulator::BlitVisSpan> spans;
    adm::AmigaEmulator::BlitVisStats stats;
};

// Boots an A500 on `core`, takes it over with the display and parks the CPU in slow RAM, then
// reads the spans of the third frame with the map on. nullopt when the core or ROM is missing.
std::optional<Result> RunVis(const std::filesystem::path& core, const Display& d)
{
    const auto systemDirectory = std::filesystem::absolute("emulation");
    if (!std::filesystem::is_regular_file(core))
        return std::nullopt;
    auto emulator = std::make_unique<adm::AmigaEmulator>();
    emulator->SetMuted(true); // StartEmpty() opens a real playback device
    emulator->SetSystemDirectory(systemDirectory.string());
    if (!emulator->SelectModelPreset(adm::AmigaModel::A500) || !emulator->LoadCore(core.string()) ||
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
    const auto copper = CopperList(d);
    const std::vector<uint8_t> clear(0x10000, 0);
    const uint8_t loop[] = {0x60, 0xFE}; // bra.s *
    const uint8_t vector[] = {static_cast<uint8_t>(kLoop >> 24), static_cast<uint8_t>(kLoop >> 16),
                              static_cast<uint8_t>(kLoop >> 8), static_cast<uint8_t>(kLoop)};
    if (!mem.Write(kCopperList, copper.data(), copper.size(), err) ||
        !mem.Write(kPlane, clear.data(), clear.size(), err) ||
        !mem.Write(kLoop, loop, sizeof(loop), err) ||
        !mem.Write(kLevel3Autovector, vector, sizeof(vector), err)) {
        ADD_FAILURE() << "memory write: " << err;
        return Result{};
    }
    auto custom = [&](uint32_t reg, uint16_t value) {
        EXPECT_TRUE(emulator->WriteCustomRegister(kCustom + reg, value)) << std::hex << reg;
    };
    custom(0x09A, 0x7FFF);
    custom(0x096, 0x7FFF);
    custom(0x080, kCopperList >> 16);
    custom(0x082, kCopperList & 0xFFFF);
    custom(0x02E, 0x0002); // COPCON: CDANG, so the copper may write the blitter
    custom(0x096, 0x83C0); // DMAEN | BPLEN | COPEN | BLTEN
    custom(0x088, 0);
    custom(0x09C, 0x7FFF);
    custom(0x09A, 0xC020); // INTEN | VERTB: the CPU goes to the loop at IPL 3
    for (int i = 0; i < 5; ++i)
        emulator->StepOneFrame(false);
    custom(0x09A, 0x7FFF);

    emulator->SetBlitterVisEnabled(true);
    for (int i = 0; i < 3; ++i)
        emulator->StepOneFrame(false);
    Result result;
    result.stats = emulator->GetBlitVisStats();
    result.spans.resize(adm::AmigaEmulator::kMaxBlitVisSpans);
    const int count =
        emulator->GetBlitVisSpans(result.spans.data(), static_cast<int>(result.spans.size()));
    result.spans.resize(static_cast<size_t>(std::max(count, 0)));
    return result;
}

// The spans with each blit's id as the order it first appears in, so two cores' ids compare.
std::string Describe(const Result& r)
{
    std::vector<uint32_t> ids;
    std::ostringstream out;
    out << r.spans.size() << " spans (writes " << r.stats.writes << ", tags " << r.stats.tags
        << ")";
    for (const auto& s : r.spans) {
        size_t n = 0;
        while (n < ids.size() && ids[n] != s.blitId)
            ++n;
        if (n == ids.size())
            ids.push_back(s.blitId);
        out << "\n  y " << s.y << " x " << s.x << "-" << s.xEnd << " blit " << n;
    }
    return out.str();
}

class BlitVisParity : public ::testing::TestWithParam<Display>
{
};

uint64_t Fnv1a(const std::string& s)
{
    uint64_t h = 0xcbf29ce484222325ull;
    for (const char c : s)
        h = (h ^ static_cast<uint8_t>(c)) * 0x100000001b3ull;
    return h;
}

TEST_P(BlitVisParity, TheSpansAreTheBlessedOnes)
{
    const char* env = std::getenv("PEEKABOO_TEST_WINUAE_CORE");
    const auto core = env && *env ? std::filesystem::path(env)
                                  : std::filesystem::absolute("emulation") / kCoreName;
    const auto run = RunVis(core, GetParam());
    if (!run)
        GTEST_SKIP() << "the core or the A500 Kickstart is not present";
    ASSERT_TRUE(run->stats.enabled);
    ASSERT_FALSE(run->spans.empty()) << Describe(*run);
    const Display& d = GetParam();
    EXPECT_EQ(run->stats.writes, d.writes);
    EXPECT_EQ(run->stats.tags, d.tags);
    EXPECT_EQ(Fnv1a(Describe(*run)), d.hash) << std::hex << "0x" << Fnv1a(Describe(*run)) << "\n"
                                             << Describe(*run);
}

INSTANTIATE_TEST_SUITE_P(
    Displays, BlitVisParity,
    ::testing::Values(Display{false, 0, false, 0x38, 0xAA50096EAC040DD4ull, 64, 64},
                      Display{false, 0x0053, false, 0x38, 0x8A48B79E2D3BB7C0ull, 64, 64},
                      Display{true, 0, false, 0x38, 0x28F30FEDC7B81510ull, 64, 64},
                      Display{false, 0x0053, true, 0x38, 0xC5E64DDF8DBDE81Cull, 64, 64},
                      Display{false, 0, false, 0x30, 0x864E70438402FA9Cull, 64, 64}),
    [](const ::testing::TestParamInfo<Display>& info) {
        return std::string(info.param.hires ? "Hires" : "Lores") +
               (info.param.bplcon1 ? "Scrolled" : "") + (info.param.plane2 ? "Plane2" : "") +
               (info.param.ddfstrt != 0x38 ? "EarlyFetch" : "");
    });

} // namespace
