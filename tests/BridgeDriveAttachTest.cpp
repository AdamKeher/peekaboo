#include "core/AmigaEmulator.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <memory>

namespace {

// A live drive is given to the core as a peekaboo.drive.<n>.bridge configuration line. The core
// only records it here: the drive opens at the machine's next vertical blank, and no machine
// runs in this test, so no serial port is touched.
TEST(BridgeDriveAttach, ALoadedCoreTakesAndDropsALiveDrive)
{
#ifdef _WIN32
    constexpr const char* coreName = "peekaboo_core.dll";
#elif defined(__APPLE__)
    constexpr const char* coreName = "peekaboo_core.dylib";
#else
    constexpr const char* coreName = "peekaboo_core.so";
#endif
    const auto systemDirectory = std::filesystem::absolute("emulation");
    const auto corePath = systemDirectory / coreName;
    if (!std::filesystem::is_regular_file(corePath))
        GTEST_SKIP() << "The bundled core is not present at " << corePath;

    auto emulator = std::make_unique<adm::AmigaEmulator>();
    emulator->SetMuted(true);
    emulator->SetSystemDirectory(systemDirectory.string());
    ASSERT_TRUE(emulator->LoadCore(corePath.string()));
    if (!emulator->HasBridgeSupport())
        GTEST_SKIP() << "This core has no FloppyBridge";

    adm::AmigaEmulator::BridgeConfig cfg;
    cfg.driverIndex = 1; // Greaseweazle
    cfg.comPort = "COM250";
    EXPECT_TRUE(emulator->AttachBridgeDrive(1, cfg));
    EXPECT_TRUE(emulator->IsBridgeDrive(1));

    emulator->DetachBridgeDrive(1);
    EXPECT_FALSE(emulator->IsBridgeDrive(1));
    emulator->UnloadCore();
}

} // namespace
