// The emulated drive reads every FDI track encoding FdiConverter::BuildFromAdf writes.
//
// The FdiConverter tests decode the builder's images with Peekaboo's own decoder, which proves
// the two agree and nothing about the format. Here the core - its fdi2raw, trackdisk and
// AmigaDOS - boots the validation disk from each encoding, and the validation program's code
// has to turn up in RAM: every sector on the way passed trackdisk's checksums.

#include "core/AmigaEmulator.h"
#include "core/FdiConverter.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

namespace {

#if defined(_WIN32)
constexpr const char* kCoreName = "puae_libretro.dll";
#elif defined(__APPLE__)
constexpr const char* kCoreName = "puae_libretro.dylib";
#else
constexpr const char* kCoreName = "puae_libretro.so";
#endif

using adm::core::FdiConverter;

std::filesystem::path SourceRoot()
{
    for (auto dir = std::filesystem::current_path(); !dir.empty(); dir = dir.parent_path()) {
        if (std::filesystem::exists(dir / "tests" / "amiga_validation" / "fixtures" /
                                    "peekaboo_validation.adf"))
            return dir;
        if (dir == dir.parent_path())
            break;
    }
    return {};
}

std::vector<uint8_t> ReadFile(const std::filesystem::path& p)
{
    std::ifstream in(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

// Bytes of the validation program's code hunk: immediates no relocation touches.
constexpr char kMarker[] = "1234(<ABCD*<QRST";

// Boots an A500 from `image`, handed to the core as `ext`, and reports whether the validation
// program got loaded within `frames` frames.
bool BootsTheValidationProgram(const std::vector<uint8_t>& image, const std::string& ext,
                               int frames)
{
    const auto core = std::filesystem::current_path() / "emulation" / kCoreName;
    auto emu = std::make_unique<adm::AmigaEmulator>();
    // Muted: a start opens a real host playback device. See EmulatorWarmResetTest.
    emu->SetMuted(true);
    emu->SetSystemDirectory((std::filesystem::current_path() / "emulation").string());
    emu->SelectModelPreset(adm::AmigaModel::A500);
    if (!emu->LoadCore(core.string()) || !emu->LoadADF(image, ext))
        return false;
    const size_t markerLen = std::strlen(kMarker);
    for (int f = 1; f <= frames; ++f) {
        emu->StepOneFrame(false);
        if (f % 50 != 0)
            continue;
        for (const auto& r : emu->GetMemoryRegions()) {
            if (!r.hostPtr || r.size < markerLen)
                continue;
            const uint8_t* begin = r.hostPtr;
            const uint8_t* end = begin + r.size;
            const auto* marker = reinterpret_cast<const uint8_t*>(kMarker);
            if (std::search(begin, end, marker, marker + markerLen) != end)
                return true;
        }
    }
    return false;
}

class FdiBoot : public ::testing::Test
{
protected:
    void SetUp() override
    {
        m_root = SourceRoot();
        const auto cwd = std::filesystem::current_path();
        if (m_root.empty() || !std::filesystem::exists(cwd / "emulation" / kCoreName) ||
            !std::filesystem::exists(cwd / "emulation" / "kick34005.A500"))
            GTEST_SKIP() << "needs the source tree, the bundled core and Kickstart 1.3";
        m_adf = ReadFile(m_root / "tests/amiga_validation/fixtures/peekaboo_validation.adf");
        ASSERT_EQ(m_adf.size(), 901120u);
    }

    static constexpr int kFrames = 1500;
    std::filesystem::path m_root;
    std::vector<uint8_t> m_adf;
};

TEST_F(FdiBoot, TheAdfItselfBoots)
{
    // The control: if this fails, the marker or the frame budget is wrong, not an encoding.
    EXPECT_TRUE(BootsTheValidationProgram(m_adf, "adf", kFrames));
}

TEST_F(FdiBoot, SectorDataTracksBoot)
{
    EXPECT_TRUE(BootsTheValidationProgram(
        FdiConverter::BuildFromAdf(m_adf, FdiConverter::Encoding::SectorData), "fdi", kFrames));
}

// Core 1.128.0 (patch 1650): upstream fdi2raw handed the drive every raw track empty.
TEST_F(FdiBoot, RawMfmTracksBoot)
{
    EXPECT_TRUE(BootsTheValidationProgram(
        FdiConverter::BuildFromAdf(m_adf, FdiConverter::Encoding::RawMfm), "fdi", kFrames));
}

TEST_F(FdiBoot, SectorsDescribedTracksBoot)
{
    EXPECT_TRUE(BootsTheValidationProgram(
        FdiConverter::BuildFromAdf(m_adf, FdiConverter::Encoding::SectorsDescribed), "fdi",
        kFrames));
}

// Core 1.128.0 (patch 1650): a pulse stream with no index stream read its index table through
// offsets nobody set.
TEST_F(FdiBoot, FluxTracksBoot)
{
    EXPECT_TRUE(BootsTheValidationProgram(
        FdiConverter::BuildFromAdf(m_adf, FdiConverter::Encoding::Flux), "fdi", kFrames));
}

} // namespace
