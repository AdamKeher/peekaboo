#include "core/AmigaEmulator.h"

#include <gtest/gtest.h>

#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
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

constexpr int kDdTrack = 11 * 512;

void RunFrames(adm::AmigaEmulator& emulator, int frames)
{
    for (int i = 0; i < frames; ++i)
        emulator.StepOneFrame(false);
}

std::vector<uint8_t> ReadFile(const std::filesystem::path& path)
{
    std::ifstream file(path, std::ios::binary);
    if (!file)
        return {};
    return std::vector<uint8_t>(std::istreambuf_iterator<char>(file),
                                std::istreambuf_iterator<char>());
}

// The core PEEKABOO_TEST_WINUAE_CORE names, else the bundled one.
std::filesystem::path CorePath()
{
    if (const char* env = std::getenv("PEEKABOO_TEST_WINUAE_CORE"); env && *env)
        return std::filesystem::path(env);
    return std::filesystem::absolute("emulation") / kCoreName;
}

// F17: media_read_track gives a track's sectors as the ADF stores them, through the host's two
// users of it - the track read (the AR console, the disk-write mirror) and WriteDiskBytes, which
// rebuilds the disk from 160 of them to patch it (on the WinUAE core since phase 2 part E,
// Q8 #7).
void TracksAreTheAdfsBytes()
{
    const auto systemDirectory = std::filesystem::absolute("emulation");
    const auto corePath = CorePath();
    if (!std::filesystem::is_regular_file(corePath))
        GTEST_SKIP() << "No core at " << corePath;
    const auto adfPath = std::filesystem::absolute("images/OFS.adf");
    const std::vector<uint8_t> adf = ReadFile(adfPath);
    if (adf.size() != 160u * kDdTrack)
        GTEST_SKIP() << "Test ADF is not present at " << adfPath;

    // Heap, not stack: AmigaEmulator is ~5 MB (see EmulatorWarmResetTest).
    auto emulator = std::make_unique<adm::AmigaEmulator>();
    emulator->SetMuted(true);
    emulator->SetSystemDirectory(systemDirectory.string());
    ASSERT_TRUE(emulator->SelectModelPreset(adm::AmigaModel::A500));
    ASSERT_TRUE(emulator->LoadCore(corePath.string()));
    ASSERT_TRUE(emulator->LoadADF(adf));
    RunFrames(*emulator, 5);

    // Track 0 is the file's first 5,632 bytes; track 1 the next; a DD disk's track size.
    std::vector<uint8_t> track(22 * 512, 0xEE);
    ASSERT_EQ(emulator->ReadDiskTrack(0, 0, track.data(), int(track.size())), kDdTrack);
    EXPECT_EQ(0, std::memcmp(track.data(), adf.data(), kDdTrack));
    ASSERT_EQ(emulator->ReadDiskTrack(0, 1, track.data(), int(track.size())), kDdTrack);
    EXPECT_EQ(0, std::memcmp(track.data(), adf.data() + kDdTrack, kDdTrack));
    EXPECT_EQ(emulator->DiskTrackBytes(0), kDdTrack);

    // A buffer smaller than the track gets its first bytes.
    std::vector<uint8_t> sector(512, 0xEE);
    ASSERT_EQ(emulator->ReadDiskTrack(0, 159, sector.data(), int(sector.size())), 512);
    EXPECT_EQ(0, std::memcmp(sector.data(), adf.data() + 159 * kDdTrack, 512));

    // An empty drive and a track the image doesn't have answer nothing.
    EXPECT_EQ(emulator->ReadDiskTrack(1, 0, track.data(), int(track.size())), -1);
    EXPECT_EQ(emulator->DiskTrackBytes(1), -1);
    EXPECT_EQ(emulator->ReadDiskTrack(0, 200, track.data(), int(track.size())), -1);

    // WriteDiskBytes: a patch inside track 2 reads back in that track, and nothing else moves.
    const uint8_t patch[] = {'P', 'E', 'E', 'K', 'A', 'B', 'O', 'O'};
    const uint32_t offset = 2 * kDdTrack + 100;
    ASSERT_TRUE(emulator->WriteDiskBytes(0, offset, patch, sizeof(patch)));
    // The patched disk goes in as a disk change, which the drive takes over a few frames.
    int frames = 0;
    while (emulator->DiskTrackBytes(0) < 0 && frames < 250) {
        RunFrames(*emulator, 1);
        ++frames;
    }
    ASSERT_EQ(emulator->ReadDiskTrack(0, 2, track.data(), int(track.size())), kDdTrack);
    EXPECT_EQ(0, std::memcmp(track.data() + 100, patch, sizeof(patch)));
    EXPECT_EQ(0, std::memcmp(track.data(), adf.data() + 2 * kDdTrack, 100));
    ASSERT_EQ(emulator->ReadDiskTrack(0, 0, track.data(), int(track.size())), kDdTrack);
    EXPECT_EQ(0, std::memcmp(track.data(), adf.data(), kDdTrack));
    EXPECT_FALSE(emulator->WriteDiskBytes(0, 160u * kDdTrack - 4, patch, sizeof(patch)))
        << "a patch past the disk's end is refused";

    emulator->UnloadCore();
}

// Every track of one disk, read on a core: what ReadDiskTrack gave, track after track.
std::vector<uint8_t> AllTracks(const std::vector<uint8_t>& adf)
{
    auto emulator = std::make_unique<adm::AmigaEmulator>();
    emulator->SetMuted(true);
    emulator->SetSystemDirectory(std::filesystem::absolute("emulation").string());
    if (!emulator->SelectModelPreset(adm::AmigaModel::A500) ||
        !emulator->LoadCore(CorePath().string()) || !emulator->LoadADF(adf))
        return {};
    RunFrames(*emulator, 50);
    std::vector<uint8_t> all;
    std::vector<uint8_t> track(22 * 512);
    for (int t = 0; t < 160; ++t) {
        const int got = emulator->ReadDiskTrack(0, t, track.data(), int(track.size()));
        if (got > 0)
            all.insert(all.end(), track.begin(), track.begin() + got);
    }
    emulator->UnloadCore();
    return all;
}

} // namespace

TEST(DiskTrackReadLive, TracksAreTheAdfsBytesAndAPatchReadsBack) { TracksAreTheAdfsBytes(); }

// Q8 #7: a running demo's disk (cosmicorbs, booting) reads as the file has it, track for track
// (as PuAE's did).
TEST(DiskTrackReadLive, ABootingDemosDiskReadsAsTheFile)
{
    const std::filesystem::path disk = "D:/scratch/pk-winuae-build/appcheck/main/cosmicorbs.adf";
    const std::vector<uint8_t> adf = ReadFile(disk);
    if (adf.size() != 160u * kDdTrack)
        GTEST_SKIP() << "no " << disk;
    if (!std::filesystem::is_regular_file(CorePath()))
        GTEST_SKIP() << "No core at " << CorePath();
    const std::vector<uint8_t> tracks = AllTracks(adf);
    ASSERT_EQ(tracks.size(), adf.size());
    EXPECT_TRUE(tracks == adf);
}
