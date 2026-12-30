#include "core/AmigaEmulator.h"

#include <gtest/gtest.h>

#include <cstdlib>
#include <filesystem>
#include <memory>
#include <string>

namespace {

void RunFrames(adm::AmigaEmulator& emulator, int frames)
{
    for (int i = 0; i < frames; ++i)
        emulator.StepOneFrame(false);
}

std::string Utf8(const std::filesystem::path& path)
{
    const auto u8 = path.u8string();
    return std::string(reinterpret_cast<const char*>(u8.c_str()), u8.size());
}

// The printer port's file reaches the core both ways the host gives it: chosen before the core is
// loaded (the core is handed it at load), and changed while a machine runs. The core takes a
// request on its next run and reports the path in its status, which is what this reads back. No
// byte is printed, so the files stay empty or absent.
TEST(HostPortsLive, TheCoreReportsTheParallelOutputItWasGiven)
{
#ifdef _WIN32
    constexpr const char* coreName = "peekaboo_core.dll";
#elif defined(__APPLE__)
    constexpr const char* coreName = "peekaboo_core.dylib";
#else
    constexpr const char* coreName = "peekaboo_core.so";
#endif
    const auto systemDirectory = std::filesystem::absolute("emulation");
    const char* env = std::getenv("PEEKABOO_TEST_WINUAE_CORE");
    const auto corePath = env && *env ? std::filesystem::path(env) : systemDirectory / coreName;
    if (!std::filesystem::is_regular_file(corePath))
        GTEST_SKIP() << "No core at " << corePath;

    const auto dir = std::filesystem::temp_directory_path() / "peekaboo-hostports-live";
    std::filesystem::create_directories(dir);
    const auto first = dir / "first.prn";
    const auto second = dir / "second.prn";

    // Heap, not stack: AmigaEmulator is ~5 MB (see EmulatorWarmResetTest).
    auto emulator = std::make_unique<adm::AmigaEmulator>();
    emulator->SetMuted(true);
    emulator->SetSystemDirectory(systemDirectory.string());
    ASSERT_TRUE(emulator->SelectModelPreset(adm::AmigaModel::A500));
    emulator->SetParallelOutput(first);
    ASSERT_TRUE(emulator->LoadCore(corePath.string()));
    if (!emulator->HasHostPorts())
        GTEST_SKIP() << "This core has no host ports";
    ASSERT_TRUE(emulator->StartEmpty());
    RunFrames(*emulator, 5);

    auto status = emulator->GetHostPortsStatus();
    ASSERT_TRUE(status);
    EXPECT_EQ(status->parallelPath, Utf8(first));

    emulator->SetParallelOutput(second);
    RunFrames(*emulator, 5);
    status = emulator->GetHostPortsStatus();
    ASSERT_TRUE(status);
    EXPECT_EQ(status->parallelPath, Utf8(second));

    emulator->UnloadCore();
    std::error_code ignored;
    std::filesystem::remove_all(dir, ignored);
}

} // namespace
