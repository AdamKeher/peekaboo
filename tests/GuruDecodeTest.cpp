// Alert numbers taken apart the way the Guru Meditation box would be read: the dead-end bit, the
// subsystem, a general error and its object, and the named alerts from exec/alerts.h.

#include "core/GuruDecode.h"

#include <gtest/gtest.h>

using adm::core::guru::Decode;

TEST(GuruDecode, CpuExceptionIsNamed)
{
    const auto d = Decode(0x80000003u);
    EXPECT_TRUE(d.deadEnd);
    EXPECT_TRUE(d.cpu);
    EXPECT_EQ(d.subsystem, "CPU");
    EXPECT_EQ(d.name, "ACPU_AddressErr");
    EXPECT_NE(d.Summary().find("ACPU_AddressErr"), std::string::npos);
}

TEST(GuruDecode, CpuExceptionWithoutDeadEndBit)
{
    // Kickstart shows a task's exception as the vector number; some code raises it recoverable.
    const auto d = Decode(0x00000004u);
    EXPECT_FALSE(d.deadEnd);
    EXPECT_EQ(d.name, "ACPU_InstErr");
}

TEST(GuruDecode, NamedSubsystemAlert)
{
    const auto d = Decode(0x81000005u);
    EXPECT_TRUE(d.deadEnd);
    EXPECT_EQ(d.subsystem, "exec.library");
    EXPECT_EQ(d.name, "AN_MemCorrupt");
    EXPECT_EQ(d.description, "Corrupt memory list detected in FreeMem");
}

TEST(GuruDecode, GeneralErrorAndObject)
{
    // dos.library could not open a library: the object is in the low word.
    const auto d = Decode(0x07038003u);
    EXPECT_FALSE(d.deadEnd);
    EXPECT_EQ(d.subsystem, "dos.library");
    EXPECT_EQ(d.general, "could not open a library");
    EXPECT_EQ(d.object, "layers.library");
    EXPECT_EQ(d.Summary(),
              "$07038003 recoverable - dos.library: could not open a library (layers.library) "
              "(AG_OpenLib|AO_LayersLib)");
}

TEST(GuruDecode, UnknownNumberStillReadable)
{
    const auto d = Decode(0xFE00ABCDu);
    EXPECT_TRUE(d.deadEnd);
    EXPECT_TRUE(d.name.empty());
    EXPECT_NE(d.Summary().find("subsystem $7E"), std::string::npos);
}
