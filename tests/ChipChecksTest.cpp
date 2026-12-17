#include <gtest/gtest.h>

#include <cstddef>
#include <string>

#include <nlohmann/json.hpp>

#include "core/ChipChecks.h"

using namespace adm::core::chipcheck;

namespace {

RawEntry Make(uint8_t kind, uint16_t reg, uint32_t pc, uint32_t count, uint8_t write = 1)
{
    RawEntry e{};
    e.kind = kind;
    e.reg = reg;
    e.addr = 0xDFF000u + reg;
    e.pc = pc;
    e.count = count;
    e.firstFrame = 10;
    e.lastFrame = 10 + count;
    e.size = 2;
    e.write = write;
    return e;
}

std::string Names(uint16_t reg)
{
    return reg == 0x100 ? "BPLCON0" : reg == 0x096 ? "DMACON" : reg == 0x002 ? "DMACONR" : "";
}

} // namespace

// The core copies adm_cc_entry_t out byte for byte: the offsets are part of the contract.
TEST(ChipChecks, RawEntryLayoutMatchesTheCore)
{
    EXPECT_EQ(offsetof(RawEntry, pc), 0u);
    EXPECT_EQ(offsetof(RawEntry, addr), 4u);
    EXPECT_EQ(offsetof(RawEntry, count), 8u);
    EXPECT_EQ(offsetof(RawEntry, firstFrame), 12u);
    EXPECT_EQ(offsetof(RawEntry, lastFrame), 16u);
    EXPECT_EQ(offsetof(RawEntry, reg), 20u);
    EXPECT_EQ(offsetof(RawEntry, value), 22u);
    EXPECT_EQ(offsetof(RawEntry, kind), 24u);
    EXPECT_EQ(offsetof(RawEntry, source), 25u);
    EXPECT_EQ(offsetof(RawEntry, size), 26u);
    EXPECT_EQ(offsetof(RawEntry, write), 27u);
}

TEST(ChipChecks, EveryKindHasAKeyTitleAndReason)
{
    for (int k = Mirror; k <= CiaWord; ++k) {
        EXPECT_STRNE(KindKey(k), "unknown") << k;
        EXPECT_STRNE(KindTitle(k), "Unknown") << k;
        EXPECT_GT(std::string(KindWhy(k)).size(), 20u) << k;
    }
    EXPECT_STREQ(KindKey(0), "unknown");
    EXPECT_STREQ(KindKey(99), "unknown");
}

TEST(ChipChecks, DescribesWhatHappened)
{
    RawEntry b = Make(ByteWrite, 0x100, 0x20000, 1);
    b.value = 0x0012;
    b.size = 1;
    EXPECT_EQ(Describe(b, Names), "byte write $12 to BPLCON0 ($100)");

    RawEntry ro = Make(WriteReadOnly, 0x002, 0x20004, 1);
    ro.value = 0x8200;
    EXPECT_EQ(Describe(ro, Names), "write $8200 to read-only DMACONR ($002)");

    RawEntry wo = Make(ReadWriteOnly, 0x096, 0x20008, 1, 0);
    EXPECT_EQ(Describe(wo, Names), "read of write-only DMACON ($096)");

    // An unnamed register falls back to its offset; a CIA finding names the address.
    RawEntry unnamed = Make(ByteRead, 0x1F0, 0x2000C, 1, 0);
    EXPECT_EQ(RegisterLabel(unnamed, Names), "$1F0");
    RawEntry cia = Make(CiaWord, 0xE001, 0x20010, 1);
    cia.addr = 0xBFE001;
    EXPECT_EQ(Describe(cia, Names), "word write of CIA address $BFE001");

    EXPECT_EQ(FramesLabel(cia), "frames 10-11");
    cia.lastFrame = 10;
    EXPECT_EQ(FramesLabel(cia), "frame 10");
}

TEST(ChipChecks, JsonSortsByCountAndTotalsByKind)
{
    Report r;
    r.on = true;
    r.dropped = 3;
    r.entries = {Make(ByteWrite, 0x100, 0x100, 2), Make(ReadWriteOnly, 0x096, 0x200, 50, 0),
                 Make(ByteWrite, 0x096, 0x300, 7)};
    r.entries[2].source = 1; // a Copper MOVE: no disassembly
    int described = 0;
    std::function<std::string(uint32_t)> describe = [&](uint32_t pc) {
        ++described;
        return pc == 0x200 ? std::string("move.w $dff096,d0") : std::string("?");
    };
    const nlohmann::json j = ToJson(r, Names, &describe, 2);
    EXPECT_TRUE(j["on"].get<bool>());
    EXPECT_EQ(j["findings"], 3);
    EXPECT_EQ(j["accesses"], 59);
    EXPECT_EQ(j["dropped"], 3);
    EXPECT_EQ(j["byKind"]["byteWrite"], 9);
    EXPECT_EQ(j["byKind"]["readOfWriteOnly"], 50);
    ASSERT_EQ(j["list"].size(), 2u);
    EXPECT_TRUE(j["truncated"].get<bool>());
    EXPECT_EQ(j["list"][0]["count"], 50);
    EXPECT_EQ(j["list"][0]["where"], "move.w $dff096,d0");
    EXPECT_FALSE(j["list"][0].contains("value")); // a read carries no value
    EXPECT_EQ(j["list"][1]["source"], "copper");
    EXPECT_FALSE(j["list"][1].contains("where"));
    EXPECT_EQ(described, 1);
}
