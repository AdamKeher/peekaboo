#include "core/AmigaEmulator.h"
#include "core/FaultInjection.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace {

#ifdef _WIN32
constexpr const char* kCoreName = "peekaboo_core.dll";
#elif defined(__APPLE__)
constexpr const char* kCoreName = "peekaboo_core.dylib";
#else
constexpr const char* kCoreName = "peekaboo_core.so";
#endif

using adm::core::BusFaultRule;
using adm::core::DiskFaultKind;
using adm::core::DiskFaultRule;

} // namespace

// F10: the protection and fault tables are knob blocks. Each is set through the host's call and
// read back from the core: the protection count (PKC_KNOB_PROTECT's value), and the fault tables
// (PKC_KNOB_FAULT_BUS, and FAULT_DISK with its leading seed) as the core holds them.
TEST(FaultTablesLive, TheCoreHoldsTheTablesTheHostSet)
{
    const auto systemDirectory = std::filesystem::absolute("emulation");
    const auto corePath = systemDirectory / kCoreName;
    if (!std::filesystem::is_regular_file(corePath))
        GTEST_SKIP() << "The bundled core is not present at " << corePath;

    // Heap, not stack: AmigaEmulator is ~5 MB (see EmulatorWarmResetTest).
    auto emulator = std::make_unique<adm::AmigaEmulator>();
    emulator->SetMuted(true);
    emulator->SetSystemDirectory(systemDirectory.string());
    ASSERT_TRUE(emulator->SelectModelPreset(adm::AmigaModel::A500));
    ASSERT_TRUE(emulator->LoadCore(corePath.string()));
    ASSERT_TRUE(emulator->SupportsProtections());
    ASSERT_TRUE(emulator->HasFaultInjection());
    ASSERT_TRUE(emulator->StartEmpty());
    for (int i = 0; i < 5; ++i)
        emulator->StepOneFrame(false);

    // Protection: two entries armed, then none; the empty list and the clear both disarm.
    using Entry = adm::AmigaEmulator::ProtectEntry;
    Entry block{};
    block.addr = 0x100;
    block.len = 4;
    block.mode = static_cast<uint8_t>(adm::AmigaEmulator::ProtectMode::Block);
    Entry set{};
    set.addr = 0x200;
    set.len = 2;
    set.mode = static_cast<uint8_t>(adm::AmigaEmulator::ProtectMode::Set);
    set.size = 2;
    set.value = 0x1234;
    EXPECT_EQ(emulator->GetProtectionCount(), 0);
    ASSERT_TRUE(emulator->SetProtections({block, set}));
    EXPECT_EQ(emulator->GetProtectionCount(), 2);
    ASSERT_TRUE(emulator->SetProtections({}));
    EXPECT_EQ(emulator->GetProtectionCount(), 0);
    ASSERT_TRUE(emulator->SetProtections({set}));
    EXPECT_EQ(emulator->GetProtectionCount(), 1);
    ASSERT_TRUE(emulator->ClearProtections());
    EXPECT_EQ(emulator->GetProtectionCount(), 0);

    // The bus rules come back as given, with no hits yet.
    std::string error;
    const std::vector<BusFaultRule> busRules = {
        {0x80000, 0x80010, adm::core::kFaultRead | adm::core::kFaultWrite, 0},
        {0xC00000, 0xC00002, adm::core::kFaultFetch, 0},
    };
    ASSERT_TRUE(emulator->SetBusFaults(busRules, error)) << error;

    // The disk rules and their seed come back as given.
    const std::vector<DiskFaultRule> diskRules = {
        {0, DiskFaultKind::Corrupt, 250000, 0, 39, -1, 0},
        {-1, DiskFaultKind::DropWrite, 1000000, -1, -1, 1, 0},
    };
    const uint64_t seed = 0x0123456789ABCDEFull;
    ASSERT_TRUE(emulator->SetDiskFaults(diskRules, seed, error)) << error;

    std::vector<BusFaultRule> bus;
    std::vector<DiskFaultRule> disk;
    uint64_t seedBack = 0;
    ASSERT_TRUE(emulator->ReadCoreFaultTables(bus, disk, seedBack));
    EXPECT_EQ(bus, busRules);
    EXPECT_EQ(disk, diskRules);
    EXPECT_EQ(seedBack, seed);

    // Emptied, both tables read back empty; the seed stays the one given.
    ASSERT_TRUE(emulator->SetBusFaults({}, error)) << error;
    ASSERT_TRUE(emulator->SetDiskFaults({}, 7, error)) << error;
    ASSERT_TRUE(emulator->ReadCoreFaultTables(bus, disk, seedBack));
    EXPECT_TRUE(bus.empty());
    EXPECT_TRUE(disk.empty());
    EXPECT_EQ(seedBack, 7u);

    // The last bus fault: none raised since the rules were set.
    const auto status = emulator->GetFaultStatus();
    EXPECT_TRUE(status.supported);
    EXPECT_EQ(status.last.total, 0u);

    emulator->UnloadCore();
    EXPECT_FALSE(emulator->SupportsProtections());
    EXPECT_FALSE(emulator->HasFaultInjection());
}
