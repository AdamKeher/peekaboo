// The picture's aspect on a running machine (AmigaEmulator::UpdatePictureAspect): the start-up
// aspect scaled by the announced picture's shape against the frame's.

#include "core/AmigaEmulator.h"
#include "core/CdMedia.h"
#include "core/HostMountService.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <memory>
#include <string>

namespace {

#if defined(_WIN32)
constexpr const char* kCoreName = "peekaboo_core.dll";
#elif defined(__APPLE__)
constexpr const char* kCoreName = "peekaboo_core.dylib";
#else
constexpr const char* kCoreName = "peekaboo_core.so";
#endif

// The CD32's boot screen is super-hires and goes laced about 270 frames in. The core announces
// the laced picture (1440x574) a frame before the frame's own size follows (1440x287 -> 574):
// the aspect was worked out then, once, at half the width, and the boot screen was drawn half as
// wide as it should be from then on. With no crop the picture is the whole frame, at its aspect.
TEST(PictureAspectLive, TheCd32BootScreenGoingLacedKeepsItsShape)
{
    const auto systemDirectory = std::filesystem::absolute("emulation");
    const auto corePath = systemDirectory / kCoreName;
    if (!std::filesystem::is_regular_file(corePath))
        GTEST_SKIP() << "The bundled core is not present at " << corePath;
    const std::string missing = adm::core::MachineRoms::MissingRoms("CD32", systemDirectory);
    if (!missing.empty())
        GTEST_SKIP() << "No CD32 ROMs in " << systemDirectory << ": " << missing;

    auto emulatorPtr = std::make_unique<adm::AmigaEmulator>(); // ~5 MB: not on the stack
    auto& emulator = *emulatorPtr;
    emulator.SetMuted(true);
    emulator.SetSystemDirectory(systemDirectory.string());
    ASSERT_TRUE(emulator.SelectModelPreset(adm::AmigaModel::CD32));
    ASSERT_TRUE(emulator.LoadCore(corePath.string()));
    adm::core::EmulatorLaunchProfile profile = emulator.CreateLaunchProfile();
    profile.modelId = "CD32";
    std::string error;
    ASSERT_TRUE(emulator.StartHostMountProfile(profile, error)) << error;
    const float full = emulator.GetAspectRatio(); // 720/574: the whole PAL frame

    int frame = 0;
    for (; frame < 600 && emulator.GetDisplayGeometry().fullH != 574; ++frame)
        emulator.StepOneFrame(false);
    ASSERT_EQ(emulator.GetDisplayGeometry().fullH, 574)
        << "the boot screen never went laced in " << frame << " frames: nothing was tested";
    for (int i = 0; i < 10; ++i)
        emulator.StepOneFrame(false);
    EXPECT_NEAR(emulator.GetAspectRatio(), full, 0.001f)
        << "the laced picture is the whole frame, at the frame's aspect";

    emulator.UnloadCore();
}

} // namespace
