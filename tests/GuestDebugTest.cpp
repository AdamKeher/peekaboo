#include <gtest/gtest.h>

#include "core/GuestDebug.h"

using adm::core::GuestSectionKindName;
using adm::core::ParseGuestDebugArg;

TEST(GuestDebugTest, ArgumentsTakeDecimalAndBothHexSpellings)
{
    EXPECT_EQ(ParseGuestDebugArg("0"), 0u);
    EXPECT_EQ(ParseGuestDebugArg("1234"), 1234u);
    EXPECT_EQ(ParseGuestDebugArg("0x10"), 16u);
    EXPECT_EQ(ParseGuestDebugArg("0XfF"), 255u);
    EXPECT_EQ(ParseGuestDebugArg("$C0FFEE"), 0xC0FFEEu);
    EXPECT_EQ(ParseGuestDebugArg(" 42 "), 42u);
    EXPECT_EQ(ParseGuestDebugArg("4294967295"), 0xFFFFFFFFu);
    EXPECT_EQ(ParseGuestDebugArg("0xFFFFFFFF"), 0xFFFFFFFFu);
}

TEST(GuestDebugTest, NegativeArgumentsWrapToTwosComplement)
{
    EXPECT_EQ(ParseGuestDebugArg("-1"), 0xFFFFFFFFu);
    EXPECT_EQ(ParseGuestDebugArg("-2147483648"), 0x80000000u);
    EXPECT_FALSE(ParseGuestDebugArg("-2147483649"));
}

TEST(GuestDebugTest, ArgumentsThatAreNotA32BitIntegerAreRefused)
{
    EXPECT_FALSE(ParseGuestDebugArg(""));
    EXPECT_FALSE(ParseGuestDebugArg("0x"));
    EXPECT_FALSE(ParseGuestDebugArg("$"));
    EXPECT_FALSE(ParseGuestDebugArg("12ab"));
    EXPECT_FALSE(ParseGuestDebugArg("4294967296"));
    EXPECT_FALSE(ParseGuestDebugArg("0x100000000"));
    EXPECT_FALSE(ParseGuestDebugArg("ten"));
}

TEST(GuestDebugTest, SectionKindsHaveTheirNames)
{
    EXPECT_STREQ(GuestSectionKindName(0), "text");
    EXPECT_STREQ(GuestSectionKindName(1), "data");
    EXPECT_STREQ(GuestSectionKindName(2), "bss");
    EXPECT_STREQ(GuestSectionKindName(3), "?");
}
