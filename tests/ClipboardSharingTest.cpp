#include "core/AdfWrapper.h"
#include "core/AmigaEmulator.h"
#include "core/HostMountService.h"
#include "core/IlbmCodec.h"
#include "core/Latin1Text.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

// Clipboard sharing's host interface, pictures and the floppy drive types, on a real A500.
// The whole round trip needs a Workbench to boot,
// which is not in the repository: ClipboardRoundTrip runs where PEEKABOO_TEST_WB13_ADF /
// PEEKABOO_TEST_WB31_ADF name a Workbench 1.3 / 3.1 disk, booting it from a folder with
// tests/clipboard/cliptest run from its startup-sequence.
//
// On the WinUAE core, od-peekaboo/clipboard.cpp puts WinUAE's own clipboard engine behind the
// API.
namespace {

#if defined(_WIN32)
constexpr const char* kCoreName = "peekaboo_core.dll";
#elif defined(__APPLE__)
constexpr const char* kCoreName = "peekaboo_core.dylib";
#else
constexpr const char* kCoreName = "peekaboo_core.so";
#endif

// The core PEEKABOO_TEST_WINUAE_CORE names, else the one this build deployed.
std::filesystem::path CorePath()
{
    if (const char* core = std::getenv("PEEKABOO_TEST_WINUAE_CORE"); core && *core)
        return std::filesystem::u8path(core);
    return std::filesystem::absolute("emulation") / kCoreName;
}

// `setup` runs with the core loaded and before the machine starts.
template <typename Setup> std::unique_ptr<adm::AmigaEmulator> BootA500(Setup setup)
{
    const auto systemDirectory = std::filesystem::absolute("emulation");
    const auto corePath = CorePath();
    if (corePath.empty() || !std::filesystem::is_regular_file(corePath))
        return nullptr;
    auto emulator = std::make_unique<adm::AmigaEmulator>();
    emulator->SetMuted(true); // StartEmpty() opens a real playback device
    emulator->SetSystemDirectory(systemDirectory.string());
    if (!emulator->SelectModelPreset(adm::AmigaModel::A500))
        return nullptr;
    if (!emulator->LoadCore(corePath.string()))
        return nullptr;
    setup(*emulator);
    if (!emulator->StartEmpty())
        return nullptr;
    for (int i = 0; i < 10; ++i)
        emulator->StepOneFrame(false);
    return emulator;
}

std::unique_ptr<adm::AmigaEmulator> BootA500()
{
    return BootA500([](adm::AmigaEmulator&) {});
}

void RunFrames(adm::AmigaEmulator& emu, int frames)
{
    for (int i = 0; i < frames; ++i)
        emu.StepOneFrame(false);
}

std::filesystem::path FindRepoFile(const char* relative)
{
    for (const char* up : {"", "../", "../../"}) {
        const auto p = std::filesystem::path(up) / relative;
        if (std::filesystem::is_regular_file(p))
            return std::filesystem::absolute(p);
    }
    return {};
}

// A folder's entry by name, any case ("C" or "c").
std::filesystem::path FindEntry(const std::filesystem::path& dir, const std::string& name)
{
    std::error_code ec;
    for (const auto& e : std::filesystem::directory_iterator(dir, ec)) {
        std::string n = e.path().filename().string();
        std::transform(n.begin(), n.end(), n.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (n == name)
            return e.path();
    }
    return dir / name;
}

// The Workbench disk extracted into `folder`, cliptest in its C:, and a startup-sequence that
// waits for the clipboard process to come up and runs it.
bool PrepareWorkbench(const std::filesystem::path& adf, const std::filesystem::path& folder,
                      std::string& error)
{
    std::error_code ec;
    std::filesystem::remove_all(folder, ec);
    std::filesystem::create_directories(folder, ec);
    adm::core::AdfHandler vol;
    if (!vol.Mount(adf.string())) {
        error = "cannot read " + adf.string();
        return false;
    }
    const auto r = vol.ExportNodes(vol.GetFileTree().children, folder.string(), true);
    if (r.errors || r.filesExported == 0) {
        error = "extracting the Workbench failed";
        return false;
    }
    const auto cliptest = FindRepoFile("tests/clipboard/cliptest");
    if (cliptest.empty()) {
        error = "tests/clipboard/cliptest is missing";
        return false;
    }
    std::filesystem::copy_file(cliptest, FindEntry(folder, "c") / "cliptest",
                               std::filesystem::copy_options::overwrite_existing, ec);
    std::ofstream(FindEntry(folder, "s") / "startup-sequence", std::ios::binary)
        << "Wait 15\ncliptest\n";
    return !ec;
}

} // namespace

TEST(Latin1Text, CarriesTheAmigaCharacterSet)
{
    using adm::core::Latin1ToUtf8;
    using adm::core::Utf8ToLatin1;
    EXPECT_EQ(Utf8ToLatin1("Gr\xC3\xBC\xC3\x9F"
                           "e"),
              std::string("Gr\xFC\xDF"
                          "e"));
    EXPECT_EQ(Utf8ToLatin1("a\xE2\x80\x94"
                           "b"),
              "a?b");                                // an em dash is not in ISO-8859-1
    EXPECT_EQ(Utf8ToLatin1("x\xFFy"), "x?y");        // a malformed byte
    EXPECT_EQ(Utf8ToLatin1("cut\xE2\x80"), "cut??"); // a truncated sequence
    std::string all;
    for (int c = 1; c < 256; ++c)
        all.push_back(static_cast<char>(c));
    EXPECT_EQ(Utf8ToLatin1(Latin1ToUtf8(all)), all);
}

TEST(ClipboardSharing, HostTextWaitsForTheAmigaSide)
{
    auto emu = BootA500();
    if (!emu)
        GTEST_SKIP() << "no core under emulation/";
    ASSERT_TRUE(emu->HasClipboardSharing());

    emu->SetClipboardSharing(true);
    auto st = emu->GetClipboardStatus();
    EXPECT_TRUE(st.sharing);
    EXPECT_FALSE(st.amigaReady); // nothing has booted to DOS

    // Before the Amiga's clipboard process is up the text is kept, to go in when it is.
    EXPECT_TRUE(emu->PutAmigaClipboardText("caf\xC3\xA9"));
    EXPECT_TRUE(emu->GetClipboardStatus().hostTextWaiting);
    RunFrames(*emu, 5);
    EXPECT_TRUE(emu->GetClipboardStatus().hostTextWaiting);

    std::string text;
    uint32_t writes = 99;
    EXPECT_FALSE(emu->GetAmigaClipboardText(text, &writes)); // the Amiga has copied nothing
    EXPECT_EQ(writes, 0u);

    emu->SetClipboardSharing(false);
    EXPECT_FALSE(emu->GetClipboardStatus().sharing);
}

TEST(FloppyDriveTypes, AutomaticFollowsTheImageAndKeepsTheDisk)
{
    auto emu = BootA500();
    if (!emu)
        GTEST_SKIP() << "no core under emulation/";
    ASSERT_TRUE(emu->HasFloppyDriveTypes());
    EXPECT_EQ(emu->GetMachineFloppyDriveType(0), adm::AmigaEmulator::kFloppyTypeDD);
    EXPECT_EQ(emu->GetMachineFloppyDriveType(2), -1); // off

    const std::vector<uint8_t> hd(80 * 2 * 22 * 512, 0);
    const std::vector<uint8_t> dd(80 * 2 * 11 * 512, 0);
    // The core takes a drive's type at the next frame end.
    ASSERT_TRUE(emu->InsertDisk(1, hd, "adf"));
    RunFrames(*emu, 1);
    EXPECT_EQ(emu->GetMachineFloppyDriveType(1), adm::AmigaEmulator::kFloppyTypeHD);
    RunFrames(*emu, 120); // UAE's two-second disk change
    EXPECT_TRUE(emu->IsDiskInserted(1));

    ASSERT_TRUE(emu->InsertDisk(1, dd, "adf"));
    RunFrames(*emu, 1);
    EXPECT_EQ(emu->GetMachineFloppyDriveType(1), adm::AmigaEmulator::kFloppyTypeDD);
    RunFrames(*emu, 120);
    ASSERT_TRUE(emu->IsDiskInserted(1));

    // A fixed type reaches the running drive without taking its disk out.
    emu->SetFloppyDriveType(1, adm::AmigaEmulator::kFloppyTypeHD);
    RunFrames(*emu, 1);
    EXPECT_EQ(emu->GetMachineFloppyDriveType(1), adm::AmigaEmulator::kFloppyTypeHD);
    EXPECT_TRUE(emu->IsDiskInserted(1)) << "the disk stays in as the type changes";
    RunFrames(*emu, 20);
    EXPECT_EQ(emu->GetMachineFloppyDriveType(1), adm::AmigaEmulator::kFloppyTypeHD);
    EXPECT_TRUE(emu->IsDiskInserted(1));
}

TEST(FloppyDriveTypes, TheNextMachineGetsTheSetting)
{
    auto emu = BootA500([](adm::AmigaEmulator& e) {
        e.SetDriveEnabled(2, true);
        e.SetFloppyDriveType(0, adm::AmigaEmulator::kFloppyTypeHD);
        e.SetFloppyDriveType(2, adm::AmigaEmulator::kFloppyType525);
    });
    if (!emu)
        GTEST_SKIP() << "no core under emulation/";
    EXPECT_EQ(emu->GetMachineFloppyDriveType(0), adm::AmigaEmulator::kFloppyTypeHD);
    EXPECT_EQ(emu->GetMachineFloppyDriveType(1), adm::AmigaEmulator::kFloppyTypeDD);
    EXPECT_EQ(emu->GetMachineFloppyDriveType(2), adm::AmigaEmulator::kFloppyType525);
    EXPECT_EQ(emu->GetMachineFloppyDriveType(3), -1);
}

// A picture waits for the Amiga side as text does, as an IFF ILBM; anything that
// is not a FORM is refused.
TEST(ClipboardSharing, AHostPictureWaitsAsAnIlbm)
{
    auto emu = BootA500();
    if (!emu)
        GTEST_SKIP() << "no core under emulation/";
    ASSERT_TRUE(emu->HasClipboardPictures());
    emu->SetClipboardSharing(true);
    const std::vector<uint8_t> rgb = {255, 0, 0, 0, 255, 0, 0, 0, 255, 255, 255, 255};
    EXPECT_EQ(emu->PutAmigaClipboardPicture(rgb.data(), 2, 2), 1);
    EXPECT_TRUE(emu->GetClipboardStatus().hostTextWaiting);
    EXPECT_EQ(emu->PutAmigaClipboardIff({'N', 'O', 'P', 'E', 0, 0, 0, 4, 'I', 'L', 'B', 'M'}), -1);
    EXPECT_EQ(emu->PutAmigaClipboardIff({'F', 'O', 'R', 'M', 0, 0, 1, 0, 'I', 'L', 'B', 'M'}), -1)
        << "a FORM longer than its bytes";
    std::vector<uint8_t> form;
    EXPECT_FALSE(emu->GetAmigaClipboardIff(form)) << "the Amiga has copied nothing";
    EXPECT_FALSE(emu->GetClipboardStatus().amigaPicture);
}

// The round trip on a real Workbench: text the host put on the clipboard before the machine
// started is what an Amiga program reads there; the picture that program writes comes out as
// a picture; a picture from the host is taken; nothing echoes back.
class ClipboardRoundTrip : public ::testing::TestWithParam<int>
{
};

TEST_P(ClipboardRoundTrip, TextInPictureOutOnAWorkbench)
{
    const bool ks13 = GetParam() == 13;
    if (ks13)
        GTEST_SKIP() << "WinUAE's boot ROM shares the clipboard from Kickstart 2.04 on; PuAE's "
                        "Kickstart 1.x path (patch 1710) is not in WinUAE (core-api.md F39)";
    const char* env = std::getenv(ks13 ? "PEEKABOO_TEST_WB13_ADF" : "PEEKABOO_TEST_WB31_ADF");
    if (!env || !*env || !std::filesystem::is_regular_file(env))
        GTEST_SKIP() << (ks13 ? "PEEKABOO_TEST_WB13_ADF" : "PEEKABOO_TEST_WB31_ADF")
                     << " does not name a Workbench disk";
    const auto systemDirectory = std::filesystem::absolute("emulation");
    const auto corePath = CorePath();
    if (corePath.empty() || !std::filesystem::is_regular_file(corePath))
        GTEST_SKIP() << "no core under emulation/";
    const auto folder = std::filesystem::temp_directory_path() /
                        std::string(ks13 ? "adm-clip-wb13" : "adm-clip-wb31");
    std::string error;
    ASSERT_TRUE(PrepareWorkbench(env, folder, error)) << error;

    auto emu = std::make_unique<adm::AmigaEmulator>(); // ~5 MB: not on the stack
    emu->SetMuted(true);
    emu->SetSystemDirectory(systemDirectory.string());
    if (!emu->SelectModelPreset(ks13 ? adm::AmigaModel::A500 : adm::AmigaModel::A1200))
        GTEST_SKIP() << "no Kickstart for the model in emulation/";
    ASSERT_TRUE(emu->LoadCore(corePath.string()));
    if (!emu->HasClipboardPictures())
        GTEST_SKIP() << "the bundled core has no clipboard pictures (1.134.9)";
    emu->SetClipboardSharing(true);
    adm::core::EmulatorLaunchProfile profile = emu->CreateLaunchProfile();
    profile.mounts = {adm::core::DefaultHostMount(adm::core::HostMountDevice::DH0)};
    profile.mounts[0].enabled = true;
    profile.mounts[0].hostDirectory = folder;
    profile.mounts[0].volumeLabel = "Workbench";
    profile.mounts[0].readOnly = false;
    profile.mounts[0].bootPriority = 5;
    profile.bootIntent = adm::core::EmulatorBootIntent::Directory;
    ASSERT_TRUE(emu->StartHostMountProfile(profile, error)) << error;
    ASSERT_TRUE(emu->PutAmigaClipboardText("hello from the host"));

    std::vector<std::pair<uint64_t, std::string>> lines;
    auto serialHas = [&](const std::string& text) {
        lines.clear();
        emu->GetSerialLinesAfter(0, lines);
        return std::any_of(lines.begin(), lines.end(),
                           [&](const auto& l) { return l.second == text; });
    };
    bool ready = false;
    int frame = 0;
    for (; frame < 9000 && !(emu->GetClipboardStatus().amigaPicture && serialHas("WROTE"));
         frame += 25) {
        RunFrames(*emu, 25);
        ready = ready || emu->GetClipboardStatus().amigaReady;
    }
    ASSERT_TRUE(ready) << "the Amiga's clipboard process never came up";
    EXPECT_TRUE(serialHas("CLIP:hello from the host"))
        << "what cliptest read: " << (lines.empty() ? "(nothing)" : lines.front().second);
    ASSERT_TRUE(serialHas("WROTE")) << "cliptest never ran, after " << frame << " frames";

    auto st = emu->GetClipboardStatus();
    EXPECT_EQ(st.delivered, 1u);
    ASSERT_TRUE(st.amigaPicture);
    EXPECT_EQ(st.amigaWrites, 1u) << "the host's own text must not come back";
    adm::core::IlbmImage picture;
    ASSERT_TRUE(emu->GetAmigaClipboardPicture(picture, error)) << error;
    EXPECT_EQ(picture.width, 16);
    EXPECT_EQ(picture.height, 2);
    EXPECT_EQ(picture.planes, 2);
    auto px = [&](int x, int y) {
        const size_t at = (static_cast<size_t>(y) * picture.width + x) * 3;
        return std::vector<uint8_t>(picture.rgb.begin() + at, picture.rgb.begin() + at + 3);
    };
    EXPECT_EQ(px(0, 0), (std::vector<uint8_t>{255, 0, 0}));
    EXPECT_EQ(px(15, 0), (std::vector<uint8_t>{0, 255, 0}));
    EXPECT_EQ(px(7, 1), (std::vector<uint8_t>{0, 0, 255}));

    // A picture the other way: the Amiga side takes it and writes it to clipboard.device.
    const std::vector<uint8_t> rgb(8 * 8 * 3, 0x55);
    ASSERT_EQ(emu->PutAmigaClipboardPicture(rgb.data(), 8, 8), 1);
    for (int i = 0; i < 400 && emu->GetClipboardStatus().delivered < 2; ++i)
        RunFrames(*emu, 5);
    RunFrames(*emu, 150); // three seconds: long enough for a poll to see it, were it to echo
    st = emu->GetClipboardStatus();
    EXPECT_EQ(st.delivered, 2u);
    EXPECT_EQ(st.amigaWrites, 1u) << "the host's own picture must not come back";
    emu->UnloadCore();
    std::error_code ec;
    std::filesystem::remove_all(folder, ec);
}

INSTANTIATE_TEST_SUITE_P(Workbench, ClipboardRoundTrip, ::testing::Values(13, 31),
                         [](const auto& info) { return "Kickstart" + std::to_string(info.param); });
