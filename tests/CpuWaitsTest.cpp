#include <gtest/gtest.h>

#include <functional>
#include <memory>

#include <nlohmann/json.hpp>

#include "core/CpuWaits.h"

using namespace adm::core;
using adm::core::cpuwait::RawFrame;

namespace {

std::unique_ptr<RawFrame> MakeFrame()
{
    auto f = std::make_unique<RawFrame>();
    *f = RawFrame{};
    f->size = sizeof(RawFrame);
    f->frame = 77;
    f->complete = 1;
    f->lines = 313;
    return f;
}

void Charge(RawFrame& f, int line, int hpos, uint8_t owner, uint32_t pc, int kind)
{
    f.waitCck++;
    f.ownerCck[owner]++;
    f.kindCck[kind]++;
    f.lineCck[line]++;
    f.map[line * cpuwait::kHpos + hpos] = owner;
    for (int i = 0; i < cpuwait::kPcs; ++i) {
        if (f.pc[i] == pc + 1) {
            f.pcCck[i]++;
            return;
        }
        if (f.pc[i] == 0) {
            f.pc[i] = pc + 1;
            f.pcCck[i] = 1;
            f.pcUsed++;
            return;
        }
    }
}

} // namespace

TEST(CpuWaits, RejectsAnotherLayout)
{
    auto f = MakeFrame();
    f->size = sizeof(RawFrame) - 4;
    CpuWaitReport r;
    EXPECT_FALSE(SummarizeCpuWaits(*f, 10, r));
}

TEST(CpuWaits, SummarisesOwnersKindsLinesAndPcs)
{
    auto f = MakeFrame();
    f->accesses = 100;
    f->waited = 3;
    for (int h = 40; h < 50; ++h)
        Charge(*f, 120, h, cpuwait::Blitter, 0xC00100, 2);
    for (int h = 60; h < 64; ++h)
        Charge(*f, 121, h, cpuwait::Bitplane, 0xC00200, 1);
    Charge(*f, 10, 3, cpuwait::Copper, 0xC00300, 3);

    CpuWaitReport r;
    ASSERT_TRUE(SummarizeCpuWaits(*f, 10, r));
    EXPECT_TRUE(r.complete);
    EXPECT_EQ(r.frame, 77u);
    EXPECT_EQ(r.lines, 313u);
    EXPECT_EQ(r.waitCck, 15u);
    EXPECT_EQ(r.fetchCck, 10u);
    EXPECT_EQ(r.dataReadCck, 4u);
    EXPECT_EQ(r.writeCck, 1u);
    EXPECT_EQ(r.ownerCck[cpuwait::Blitter], 10u);
    EXPECT_EQ(r.ownerCck[cpuwait::Bitplane], 4u);
    ASSERT_EQ(r.topPcs.size(), 3u);
    EXPECT_EQ(r.topPcs[0].pc, 0xC00100u); // most colour clocks first, the +1 removed
    EXPECT_EQ(r.topPcs[0].cck, 10u);
    EXPECT_EQ(r.topPcs[2].pc, 0xC00300u);
    ASSERT_EQ(r.lineCck.size(), 313u);
    EXPECT_EQ(r.lineCck[120], 10u);
    EXPECT_EQ(r.OwnerAt(120, 45), cpuwait::Blitter);
    EXPECT_EQ(r.OwnerAt(120, 50), 0);
    EXPECT_EQ(r.OwnerAt(400, 5), 0); // out of range is "no wait", not a crash
    EXPECT_NEAR(r.WaitShareOfFrame(), 15.0 / (313 * 227.0), 1e-9);
}

TEST(CpuWaits, CapsThePcList)
{
    auto f = MakeFrame();
    for (uint32_t i = 0; i < 20; ++i)
        Charge(*f, 50, static_cast<int>(i), cpuwait::Sprite, 0x1000 + i * 2, 1);
    CpuWaitReport r;
    ASSERT_TRUE(SummarizeCpuWaits(*f, 5, r));
    EXPECT_EQ(r.topPcs.size(), 5u);
}

TEST(CpuWaits, ClampsLinesToTheMap)
{
    auto f = MakeFrame();
    f->lines = 5000; // a garbage value must not read past the arrays
    CpuWaitReport r;
    ASSERT_TRUE(SummarizeCpuWaits(*f, 5, r));
    EXPECT_EQ(r.lines, static_cast<uint32_t>(cpuwait::kLines));
    EXPECT_EQ(r.map.size(), static_cast<size_t>(cpuwait::kLines) * cpuwait::kHpos);
}

TEST(CpuWaits, JsonHasOwnersPcsAndSpans)
{
    auto f = MakeFrame();
    for (int h = 40; h < 44; ++h)
        Charge(*f, 120, h, cpuwait::BlitterNasty, 0xC00100, 2);
    Charge(*f, 120, 50, cpuwait::Copper, 0xC00100, 2);
    CpuWaitReport r;
    ASSERT_TRUE(SummarizeCpuWaits(*f, 10, r));

    std::function<std::string(uint32_t)> describe = [](uint32_t pc) {
        return pc == 0xC00100 ? std::string("move.l (a0)+,(a1)+") : std::string();
    };
    CpuWaitJsonOptions opt;
    opt.spans = true;
    const nlohmann::json j = CpuWaitsToJson(r, opt, &describe);
    EXPECT_EQ(j["waitCck"], 5);
    EXPECT_EQ(j["byOwner"]["blitterNasty"], 4);
    EXPECT_EQ(j["byOwner"]["copper"], 1);
    EXPECT_FALSE(j["byOwner"].contains("bitplane"));
    EXPECT_EQ(j["topPcs"][0]["pc"], "$00C00100");
    EXPECT_EQ(j["topPcs"][0]["where"], "move.l (a0)+,(a1)+");
    EXPECT_FALSE(j.contains("lineCck"));
    ASSERT_EQ(j["spans"].size(), 1u);
    EXPECT_EQ(j["spans"][0]["line"], 120);
    const auto& runs = j["spans"][0]["runs"];
    ASSERT_EQ(runs.size(), 2u);
    EXPECT_EQ(runs[0], nlohmann::json::array({40, 43, "blitterNasty"}));
    EXPECT_EQ(runs[1], nlohmann::json::array({50, 50, "copper"}));
}

TEST(CpuWaits, OwnerNamesAndColours)
{
    EXPECT_STREQ(cpuwait::OwnerName(cpuwait::BlitterNasty), "Blitter (BLTPRI)");
    EXPECT_STREQ(cpuwait::OwnerName(12), "?");
    EXPECT_EQ(cpuwait::OwnerDmaRecordType(cpuwait::Bitplane), 6);
    EXPECT_EQ(cpuwait::OwnerDmaRecordType(cpuwait::None), 0);
}
