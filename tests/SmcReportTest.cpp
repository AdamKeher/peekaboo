#include <gtest/gtest.h>

#include <cstddef>
#include <functional>
#include <string>

#include <nlohmann/json.hpp>

#include "core/SmcReport.h"

using namespace adm::core::smc;

namespace {

RawEntry Make(uint8_t kind, uint8_t source, uint32_t pc, uint32_t lo, uint32_t hi, uint32_t count)
{
    RawEntry e{};
    e.kind = kind;
    e.source = source;
    e.pc = pc;
    e.firstAddr = lo;
    e.lo = lo;
    e.hi = hi;
    e.count = count;
    e.firstFrame = 5;
    e.lastFrame = 5;
    e.value = 0x4E71;
    return e;
}

} // namespace

// The core copies adm_smc_entry_t out byte for byte: the offsets are part of the contract.
TEST(SmcReport, RawEntryLayoutMatchesTheCore)
{
    EXPECT_EQ(offsetof(RawEntry, pc), 0u);
    EXPECT_EQ(offsetof(RawEntry, firstAddr), 4u);
    EXPECT_EQ(offsetof(RawEntry, lo), 8u);
    EXPECT_EQ(offsetof(RawEntry, hi), 12u);
    EXPECT_EQ(offsetof(RawEntry, count), 16u);
    EXPECT_EQ(offsetof(RawEntry, firstFrame), 20u);
    EXPECT_EQ(offsetof(RawEntry, lastFrame), 24u);
    EXPECT_EQ(offsetof(RawEntry, value), 28u);
    EXPECT_EQ(offsetof(RawEntry, kind), 30u);
    EXPECT_EQ(offsetof(RawEntry, source), 31u);
}

TEST(SmcReport, DescribesAndLabels)
{
    const RawEntry one = Make(OverwroteCode, Cpu, 0x70010, 0x70040, 0x70040, 1);
    EXPECT_EQ(RangeLabel(one), "$070040");
    EXPECT_EQ(Describe(one), "wrote 1 word over code that ran, $070040");
    EXPECT_EQ(FramesLabel(one), "frame 5");

    RawEntry many = Make(OverwroteCode, Blitter, 0, 0x20000, 0x203FE, 512);
    many.lastFrame = 9;
    EXPECT_EQ(Describe(many), "wrote 512 words over code that ran, $020000-$0203FE");
    EXPECT_EQ(FramesLabel(many), "frames 5-9");

    RawEntry pf = Make(PatchedPrefetch, Cpu, 0x70020, 0x70028, 0x70028, 3);
    EXPECT_EQ(Describe(pf),
              "wrote $4E71 into the prefetched next instruction at $070028 (3 times)");

    EXPECT_STREQ(KindKey(OverwroteCode), "overwroteCode");
    EXPECT_STREQ(KindKey(PatchedPrefetch), "patchedPrefetch");
    EXPECT_STREQ(KindKey(9), "unknown");
    EXPECT_STREQ(SourceKey(Disk), "disk");
    EXPECT_GT(std::string(KindWhy(OverwroteCode)).size(), 20u);
    EXPECT_GT(std::string(KindWhy(PatchedPrefetch)).size(), 20u);
}

TEST(SmcReport, JsonSortsByWordsAndMarksRomWriters)
{
    Report r;
    r.on = true;
    r.codeWords = 1234;
    r.entries = {Make(PatchedPrefetch, Cpu, 0x70020, 0x70028, 0x70028, 2),
                 Make(OverwroteCode, Cpu, 0xFC1234, 0x30000, 0x30FFE, 2048),
                 Make(OverwroteCode, Disk, 0, 0x40000, 0x4FFFE, 300)};
    int described = 0;
    std::function<std::string(uint32_t)> describe = [&](uint32_t) {
        ++described;
        return std::string("move.w d0,(a1)+");
    };
    const nlohmann::json j = ToJson(r, &describe, 10);
    EXPECT_EQ(j["codeWords"], 1234);
    EXPECT_EQ(j["findings"], 3);
    EXPECT_EQ(j["words"], 2350);
    EXPECT_EQ(j["byKind"]["overwroteCode"], 2348);
    EXPECT_EQ(j["byKind"]["patchedPrefetch"], 2);
    ASSERT_EQ(j["list"].size(), 3u);
    EXPECT_EQ(j["list"][0]["words"], 2048);
    EXPECT_TRUE(j["list"][0]["inRom"].get<bool>());
    EXPECT_EQ(j["list"][0]["range"], "$030000-$030FFE");
    EXPECT_EQ(j["list"][1]["source"], "disk");
    EXPECT_FALSE(j["list"][1].contains("pc")); // DMA has no writing instruction
    EXPECT_FALSE(j["list"][2]["inRom"].get<bool>());
    EXPECT_EQ(described, 2);
    EXPECT_FALSE(j["truncated"].get<bool>());
}
