// Tests for the watchpoint access conditions (core/WatchpointTypes.h): what reaches the core's
// adm_memwatch_set_ext, the address-pattern span handed to the "w" command, and the one-line
// description the Breakpoints window, console and MCP share.

#include "core/WatchpointTypes.h"

#include <gtest/gtest.h>

using adm::core::BuildMemwatchExt;
using adm::core::DescribeWatchCondition;
using adm::core::MemwatchExt;
using adm::core::WatchCondition;

TEST(WatchCondition, DefaultNeedsNothing)
{
    WatchCondition c;
    EXPECT_FALSE(c.Any());
    EXPECT_FALSE(c.NeedsCoreExt());
    EXPECT_EQ(DescribeWatchCondition(c, false, 0), "");
}

TEST(WatchCondition, ChangedOnlyAndIgnoresStayOnTheHost)
{
    // "C" rides on the w command and the ignore list is checked by the break filter, so
    // neither needs the core extension.
    WatchCondition c;
    c.changedOnly = true;
    c.ignoreAddrs = {0x1234};
    EXPECT_TRUE(c.Any());
    EXPECT_FALSE(c.NeedsCoreExt());
    EXPECT_TRUE(c.Ignores(0x1234));
    EXPECT_FALSE(c.Ignores(0x1235));
}

TEST(WatchCondition, EachCoreConditionNeedsTheExtension)
{
    WatchCondition old;
    old.oldEnabled = true;
    EXPECT_TRUE(old.NeedsCoreExt());
    WatchCondition size;
    size.accessSize = 2;
    EXPECT_TRUE(size.NeedsCoreExt());
    WatchCondition amask;
    amask.addrMaskEnabled = true;
    EXPECT_TRUE(amask.NeedsCoreExt());
    WatchCondition vmask;
    vmask.valueMask = 0xFF;
    EXPECT_TRUE(vmask.NeedsCoreExt());
}

TEST(WatchCondition, MaskedSpanCoversEveryMatchingAddress)
{
    WatchCondition c;
    c.addrMaskEnabled = true;
    c.addrMask = 0xFFFF00; // any byte of the page
    auto [lo, hi] = c.MaskedSpan(0x012345);
    EXPECT_EQ(lo, 0x012300u);
    EXPECT_EQ(hi, 0x0123FFu);

    c.addrMask = 0; // TRAIN: the whole 24-bit space
    std::tie(lo, hi) = c.MaskedSpan(0xDEADBE);
    EXPECT_EQ(lo, 0u);
    EXPECT_EQ(hi, 0xFFFFFFu);

    c.addrMask = 0xFFFFFE; // even/odd pair
    std::tie(lo, hi) = c.MaskedSpan(0x000101);
    EXPECT_EQ(lo, 0x000100u);
    EXPECT_EQ(hi, 0x000101u);
}

// DBG-04: on a machine with 32 address lines the span is over all of them. TRAIN's "every
// address" used to stop at $00FFFFFF and so never saw Fast RAM at $07000000 or in Zorro III.
TEST(WatchCondition, MaskedSpanCoversTheMachinesAddressSpace)
{
    WatchCondition c;
    c.addrMaskEnabled = true;
    c.addrMask = 0; // TRAIN
    auto [lo, hi] = c.MaskedSpan(0x07001234, 32);
    EXPECT_EQ(lo, 0u);
    EXPECT_EQ(hi, 0xFFFFFFFFu);
    std::tie(lo, hi) = c.MaskedSpan(0x07001234, 24);
    EXPECT_EQ(lo, 0u);
    EXPECT_EQ(hi, 0x00FFFFFFu);

    c.addrMask = 0xFFFFFF00; // a page, wherever it is
    std::tie(lo, hi) = c.MaskedSpan(0x07001234, 32);
    EXPECT_EQ(lo, 0x07001200u);
    EXPECT_EQ(hi, 0x070012FFu);
}

TEST(WatchCondition, BuildExtCarriesEveryCondition)
{
    WatchCondition c;
    c.oldEnabled = true;
    c.oldValue = 3;
    c.accessSize = 1;
    c.addrMaskEnabled = true;
    c.addrMask = 0;
    c.valueMask = 0xFF;
    const MemwatchExt x = BuildMemwatchExt(c, true, 2, 0x4000);
    EXPECT_EQ(x.flags, MemwatchExt::kValue | MemwatchExt::kOld | MemwatchExt::kSize |
                           MemwatchExt::kAddrMask);
    EXPECT_EQ(x.value, 2u);
    EXPECT_EQ(x.oldValue, 3u);
    EXPECT_EQ(x.size, 1);
    EXPECT_EQ(x.addrMask, 0u);
    EXPECT_EQ(x.addrCompare, 0x4000u);
    EXPECT_EQ(x.valueMask, 0xFFu);
}

TEST(WatchCondition, BuildExtWithoutConditionsIsEmpty)
{
    // A plain watchpoint clears the slot's extension: flags 0 means "judge as UAE does".
    const MemwatchExt x = BuildMemwatchExt(WatchCondition{}, false, 0, 0x100);
    EXPECT_EQ(x.flags, 0u);
    EXPECT_EQ(x.valueMask, 0xFFFFFFFFu);
}

TEST(WatchCondition, BuildExtRejectsOddAccessSizes)
{
    WatchCondition c;
    c.accessSize = 3;
    EXPECT_EQ(BuildMemwatchExt(c, false, 0, 0).flags & MemwatchExt::kSize, 0u);
}

TEST(WatchCondition, DescribeListsConditionsInOrder)
{
    WatchCondition c;
    c.oldEnabled = true;
    c.oldValue = 3;
    c.changedOnly = true;
    c.accessSize = 1;
    c.addrMaskEnabled = true;
    c.addrMask = 0;
    c.ignoreAddrs = {0x100, 0x200};
    EXPECT_EQ(DescribeWatchCondition(c, true, 2), "old=$3 val=$2 changed .b amask=$0 ignoring 2");

    WatchCondition v;
    v.valueMask = 0x8000;
    v.accessSize = 4;
    EXPECT_EQ(DescribeWatchCondition(v, true, 0x8000), "val=$8000 vmask=$8000 .l");
}
