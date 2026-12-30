#include "core/AmigaEmulator.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <memory>
#include <vector>

namespace {

#ifdef _WIN32
constexpr const char* kCoreName = "peekaboo_core.dll";
#elif defined(__APPLE__)
constexpr const char* kCoreName = "peekaboo_core.dylib";
#else
constexpr const char* kCoreName = "peekaboo_core.so";
#endif

uint16_t Word(const adm::AmigaEmulator& emu, uint32_t offset)
{
    uint16_t v = 0xDEAD;
    EXPECT_TRUE(emu.ReadCustomRegisterWord(offset, v)) << std::hex << offset;
    return v;
}

uint8_t CiaByte(const adm::AmigaEmulator& emu, bool chipB, int reg)
{
    uint8_t v = 0xEE;
    EXPECT_TRUE(emu.ReadCIARegisterByte(chipB, reg, v)) << chipB << " " << reg;
    return v;
}

} // namespace

// The rest of group 6: the custom and CIA register writes go through write_memory (PKC_MEM_BUS),
// the registers as last written are PKC_SNAP_CUSTOM, and state_load rebuilds that write shadow
// from the state (memory custom-registers-are-a-write-shadow). Each through the host's call.
TEST(RegisterWriteLive, WritesLandAndTheShadowFollowsARestore)
{
    const auto systemDirectory = std::filesystem::absolute("emulation");
    const auto corePath = systemDirectory / kCoreName;
    if (!std::filesystem::is_regular_file(corePath))
        GTEST_SKIP() << "The bundled core is not present at " << corePath;

    // Heap, not stack: AmigaEmulator is ~5 MB (see EmulatorWarmResetTest).
    auto emulator = std::make_unique<adm::AmigaEmulator>();
    auto& emu = *emulator;
    emu.SetMuted(true);
    emu.SetSystemDirectory(systemDirectory.string());
    ASSERT_TRUE(emu.SelectModelPreset(adm::AmigaModel::A500));
    ASSERT_TRUE(emu.LoadCore(corePath.string()));

    // No machine yet: nothing to write to.
    EXPECT_FALSE(emu.WriteCustomRegister(0xDFF084, 0));
    EXPECT_FALSE(emu.WriteCIARegister(0xBFE301, 0));

    ASSERT_TRUE(emu.StartEmpty());
    for (int i = 0; i < 20; ++i)
        emu.StepOneFrame(false);

    // A custom register write lands in the registers as last written (PKC_SNAP_CUSTOM).
    ASSERT_TRUE(emu.WriteCustomRegister(0xDFF084, 0x0001)); // COP2LCH
    ASSERT_TRUE(emu.WriteCustomRegister(0xDFF086, 0x2340)); // COP2LCL
    EXPECT_EQ(Word(emu, 0x084), 0x0001);
    EXPECT_EQ(Word(emu, 0x086), 0x2340);

    // ... and runs the register's write handler: INTENA's PORTS bit shows in INTENAR.
    ASSERT_TRUE(emu.WriteCustomRegister(0xDFF09A, 0x0008));
    EXPECT_EQ(Word(emu, 0x01C) & 0x0008, 0);
    ASSERT_TRUE(emu.WriteCustomRegister(0xDFF09A, 0x8008));
    EXPECT_EQ(Word(emu, 0x01C) & 0x0008, 0x0008);

    // Only even addresses in $DFF000-$DFF1FE.
    EXPECT_FALSE(emu.WriteCustomRegister(0xDFF085, 0));
    EXPECT_FALSE(emu.WriteCustomRegister(0xDFF200, 0));

    // A CIA write reaches the chip its address selects: CIA-A's DDRB at $BFE301, CIA-B's DDRA
    // at $BFD200.
    const uint8_t ddrbA = CiaByte(emu, false, 3);
    const uint8_t ddraB = CiaByte(emu, true, 2);
    ASSERT_TRUE(emu.WriteCIARegister(0xBFE301, 0x5A));
    EXPECT_EQ(CiaByte(emu, false, 3), 0x5A);
    EXPECT_EQ(CiaByte(emu, true, 2), ddraB);
    ASSERT_TRUE(emu.WriteCIARegister(0xBFD200, 0x3C));
    EXPECT_EQ(CiaByte(emu, true, 2), 0x3C);
    EXPECT_EQ(CiaByte(emu, false, 3), 0x5A);
    ASSERT_TRUE(emu.WriteCIARegister(0xBFE301, ddrbA));
    ASSERT_TRUE(emu.WriteCIARegister(0xBFD200, ddraB));
    EXPECT_EQ(CiaByte(emu, false, 3), ddrbA);
    EXPECT_EQ(CiaByte(emu, true, 2), ddraB);
    // Outside CIA space.
    EXPECT_FALSE(emu.WriteCIARegister(0xBFF001, 0));
    EXPECT_FALSE(emu.WriteCIARegister(0xBFC001, 0));

    // A restore puts the shadow back to the state's registers, not the last ones written.
    const std::vector<uint8_t> state = emu.SaveState();
    ASSERT_FALSE(state.empty());
    ASSERT_TRUE(emu.WriteCustomRegister(0xDFF084, 0x0005));
    ASSERT_TRUE(emu.WriteCustomRegister(0xDFF086, 0x6780));
    EXPECT_EQ(Word(emu, 0x086), 0x6780);
    ASSERT_TRUE(emu.LoadState(state));
    EXPECT_EQ(Word(emu, 0x084), 0x0001);
    EXPECT_EQ(Word(emu, 0x086), 0x2340);

    // The machine runs on after it.
    for (int i = 0; i < 5; ++i)
        emu.StepOneFrame(false);

    emu.UnloadCore();
    EXPECT_FALSE(emu.WriteCustomRegister(0xDFF084, 0));
}
