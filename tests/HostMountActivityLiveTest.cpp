#include "core/AmigaEmulator.h"
#include "core/HostMountService.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <memory>
#include <string>

namespace {

// A folder mounted as DH0 is read as soon as the machine boots from it: its reads come from the
// core as PKC_EVENT_HD_ACTIVITY and land in the host-mount service against DH0, which is what the
// drive chips' lamps show.
TEST(HostMountActivityLive, AFolderDriveReportsItsReads)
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

    const auto folder = std::filesystem::temp_directory_path() / "peekaboo-hd-activity-live";
    std::error_code ignored;
    std::filesystem::remove_all(folder, ignored);
    std::filesystem::create_directories(folder / "s");
    std::ofstream(folder / "s" / "startup-sequence") << "echo \"hello\"\n";

    // Heap, not stack: AmigaEmulator is ~5 MB (see EmulatorWarmResetTest).
    auto emu = std::make_unique<adm::AmigaEmulator>();
    emu->SetMuted(true);
    emu->SetSystemDirectory(systemDirectory.string());
    if (!emu->SelectModelPreset(adm::AmigaModel::A500))
        GTEST_SKIP() << "no Kickstart for the model in emulation/";
    ASSERT_TRUE(emu->LoadCore(corePath.string()));
    if (!emu->HasPerUnitHdActivity())
        GTEST_SKIP() << "This core does not report each unit's activity";

    adm::core::EmulatorLaunchProfile profile = emu->CreateLaunchProfile();
    profile.mounts = {adm::core::DefaultHostMount(adm::core::HostMountDevice::DH0)};
    profile.mounts[0].enabled = true;
    profile.mounts[0].hostDirectory = folder;
    profile.mounts[0].volumeLabel = "Work";
    profile.mounts[0].readOnly = true;
    profile.mounts[0].bootPriority = 5;
    profile.bootIntent = adm::core::EmulatorBootIntent::Directory;
    std::string error;
    ASSERT_TRUE(emu->StartHostMountProfile(profile, error)) << error;

    const auto& activity = emu->GetHostMountService().GetActivity();
    int frame = 0;
    for (; frame < 3000 && activity[0].reads == 0; ++frame)
        emu->StepOneFrame(false);
    EXPECT_GT(activity[0].reads, 0u) << "no read of DH0 reported in " << frame << " frames";
    EXPECT_EQ(activity[0].writes, 0u);

    emu->UnloadCore();
    std::filesystem::remove_all(folder, ignored);
}

} // namespace
