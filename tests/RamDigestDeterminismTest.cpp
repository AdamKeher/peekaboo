#include "core/AmigaEmulator.h"
#include "core/ScenarioFile.h"

#include <gtest/gtest.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <string>
#include <vector>

// The boot and Cosmic Orbs smoke goldens' RAM lane followed the BUILD: re-blessed on one binary,
// they failed on the next one, a rebuild that changed only comments, while video and audio
// matched every frame (13 Nov 2026). Within one binary the digest was stable. So something in
// the hashed RAM depends on the host process - most likely memory the core maps into the Amiga
// without clearing, whose contents follow whatever the host heap held before.
//
// This runs the boot scenario twice in one process, and between the two runs fills the freed host
// heap with a pattern. If any byte of emulated RAM is host garbage, the two runs differ there.
namespace {

#if defined(_WIN32)
constexpr const char* kCoreName = "puae_libretro.dll";
#elif defined(__APPLE__)
constexpr const char* kCoreName = "puae_libretro.dylib";
#else
constexpr const char* kCoreName = "puae_libretro.so";
#endif

std::filesystem::path SourceRoot()
{
    for (auto dir = std::filesystem::current_path(); !dir.empty(); dir = dir.parent_path()) {
        if (std::filesystem::exists(dir / "tests" / "smoke" / "fixtures" / "boot-a500-pal.pkscn"))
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

// Leaves the stack below the caller full of 0xA5, so a callee that reads a local it never set
// reads that rather than whatever the host's own calls left behind.
#if defined(__GNUC__)
__attribute__((noinline))
#endif
void DirtyTheStack()
{
    volatile uint8_t pad[256 * 1024];
    std::memset(const_cast<uint8_t*>(pad), 0xA5, sizeof(pad));
}

bool g_dirtyStack = false;

struct RegionCopy
{
    uint32_t amigaAddr = 0;
    std::vector<uint8_t> bytes;
};

// Boots the scenario's machine and runs `frames` frames of its input; returns every writable
// region's contents, by name.
std::map<std::string, RegionCopy> RunBoot(const std::filesystem::path& root, uint64_t frames,
                                          uint64_t& digest, std::string& error,
                                          std::filesystem::path system = {})
{
    std::map<std::string, RegionCopy> out;
    adm::core::ScenarioFile scn;
    if (!scn.Load(root / "tests/smoke/fixtures/boot-a500-pal.pkscn", error))
        return out;
    if (system.empty())
        system = root / "emulation";
    const auto core = std::filesystem::current_path() / "emulation" / kCoreName;
    auto emu = std::make_unique<adm::AmigaEmulator>();
    emu->SetMuted(true);
    emu->SetSystemDirectory(system.string());
    emu->SelectModelPreset(adm::AmigaModel::A500);
    emu->SetUserVariable("puae_video_standard", "PAL");
    if (g_dirtyStack)
        DirtyTheStack();
    if (!emu->LoadCore(core.string())) {
        error = "no core at " + core.string();
        return out;
    }
    const auto adf = ReadFile(root / "tests/amiga_validation/fixtures/peekaboo_validation.adf");
    if (g_dirtyStack)
        DirtyTheStack();
    if (adf.empty() || !emu->LoadADF(adf, "adf")) {
        error = "could not load the validation ADF";
        return out;
    }
    emu->SetCpuTraceEnabled(false);
    emu->SetDebugDma(0);
    emu->BeginInputReplay();
    for (uint64_t i = 0; i < frames && i < scn.input.size(); ++i) {
        emu->SetReplayInput(scn.input[static_cast<size_t>(i)]);
        if (g_dirtyStack)
            DirtyTheStack();
        emu->StepOneFrame(false);
    }
    digest = emu->ComputeRamDigest();
    for (const auto& r : emu->GetMemoryRegions()) {
        if (!r.hostPtr || !r.writable || r.size == 0)
            continue;
        out[r.name] = {r.amigaAddr, std::vector<uint8_t>(r.hostPtr, r.hostPtr + r.size)};
    }
    return out;
}

// Leaves the freed heap full of 0xA5, in blocks of many sizes, so a later allocation that is not
// cleared hands that pattern to whoever gets it.
void DirtyTheHeap()
{
    std::vector<void*> blocks;
    for (size_t size = 16; size <= (size_t{4} << 20); size = size * 3 / 2 + 8) {
        for (int n = 0; n < 8; ++n) {
            void* p = std::malloc(size);
            if (!p)
                continue;
            std::memset(p, 0xA5, size);
            blocks.push_back(p);
        }
    }
    for (void* p : blocks)
        std::free(p);
}

// What was ruled out on 23 Nov 2026, kept as a guard: the boot scenario's RAM at frame 200 is
// the same after the host heap and stack are filled with a pattern, and with the system files at
// another path. (The 13 Nov goldens' odd digests were never reproduced by any build since; the
// September goldens they replaced match every build tried, and are back.)
TEST(RamDigestDeterminism, TheRamDoesNotFollowTheHostProcess)
{
    const auto root = SourceRoot();
    if (root.empty() ||
        !std::filesystem::exists(std::filesystem::current_path() / "emulation" / kCoreName) ||
        !std::filesystem::exists(root / "emulation" / "kick34005.A500"))
        GTEST_SKIP() << "needs the source tree, the bundled core and Kickstart 1.3";

    std::string error;
    uint64_t d1 = 0, d2 = 0;
    const auto a = RunBoot(root, 201, d1, error);
    ASSERT_FALSE(a.empty()) << error;

    DirtyTheHeap();
    g_dirtyStack = true;
    const auto otherSystem = std::filesystem::temp_directory_path() / "elsewhere" / "emulation";
    std::filesystem::create_directories(otherSystem);
    std::filesystem::copy_file(root / "emulation" / "kick34005.A500",
                               otherSystem / "kick34005.A500",
                               std::filesystem::copy_options::overwrite_existing);
    const auto b = RunBoot(root, 201, d2, error, otherSystem);
    g_dirtyStack = false;
    ASSERT_FALSE(b.empty()) << error;

    EXPECT_EQ(d1, d2);
    for (const auto& [name, ra] : a) {
        auto it = b.find(name);
        ASSERT_NE(it, b.end()) << name << " is missing from the second run";
        size_t first = SIZE_MAX, count = 0;
        for (size_t i = 0; i < std::min(ra.bytes.size(), it->second.bytes.size()); ++i)
            if (ra.bytes[i] != it->second.bytes[i]) {
                first = std::min(first, i);
                ++count;
            }
        EXPECT_EQ(count, 0u) << name << ": " << count << " bytes differ, the first at $" << std::hex
                             << ra.amigaAddr + first;
    }
}

} // namespace
