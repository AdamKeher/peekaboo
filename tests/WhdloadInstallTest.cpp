#include "core/AmigaEmulator.h"
#include "core/WhdloadInstall.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

// The WHDLoad payload Peekaboo ships as its own data (whdload/, F29 (a)) and the host's install
// of it for a native core: PuAE's adm_whdload_prepare, ported.

namespace {

namespace fs = std::filesystem;
using adm::core::WhdloadInstall;
using adm::core::WhdloadSettings;

std::string ReadFile(const fs::path& path)
{
    std::ifstream in(path, std::ios::binary);
    std::ostringstream buffer;
    buffer << in.rdbuf();
    return buffer.str();
}

void WriteFile(const fs::path& path, const std::string& bytes)
{
    fs::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary | std::ios::trunc) << bytes;
}

uint64_t Fnv1a64(const std::string& bytes)
{
    uint64_t hash = 0xCBF29CE484222325ull;
    for (const unsigned char byte : bytes) {
        hash ^= byte;
        hash *= 0x100000001B3ull;
    }
    return hash;
}

// The repository's whdload/ (the tests run in build/<preset>).
fs::path RepoPayload()
{
    for (const char* candidate : {"../../whdload", "../../../whdload", "whdload"})
        if (WhdloadInstall::IsPayloadDirectory(candidate))
            return fs::absolute(candidate).lexically_normal();
    return {};
}

struct Manifest
{
    std::vector<std::string> directories;
    std::vector<std::tuple<uint64_t, uintmax_t, std::string>> files;
};

Manifest ReadManifest(const fs::path& payload)
{
    Manifest manifest;
    std::istringstream lines(ReadFile(payload / "MANIFEST.txt"));
    std::string line;
    while (std::getline(lines, line)) {
        if (line.rfind("D ", 0) == 0)
            manifest.directories.push_back(line.substr(2));
        if (line.rfind("F ", 0) == 0) {
            std::istringstream fields(line.substr(2));
            std::string hash;
            uintmax_t size = 0;
            fields >> hash >> size;
            fields.get();
            std::string path;
            std::getline(fields, path);
            manifest.files.emplace_back(std::stoull(hash, nullptr, 16), size, path);
        }
    }
    return manifest;
}

class WhdloadInstallTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        payload = RepoPayload();
        if (payload.empty())
            GTEST_SKIP() << "no whdload/ payload found from " << fs::current_path();
        const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
        root = fs::weakly_canonical(fs::temp_directory_path()) /
               ("peekaboo_whdinstall_" + std::to_string(nonce));
        fs::create_directories(root / "system");
    }
    void TearDown() override
    {
        std::error_code ec;
        if (!root.empty())
            fs::remove_all(root, ec);
    }
    bool Install(const WhdloadSettings& settings, std::string* error = nullptr)
    {
        std::string ignored;
        return WhdloadInstall::Install(payload, root / "system", root / "save", settings, result,
                                       error ? *error : ignored);
    }
    fs::path payload;
    fs::path root;
    WhdloadInstall::Result result;
};

} // namespace

// The checked-out files are the bytes PuAE installs: the manifest was written from PuAE's two
// arrays (scripts/unpack_whdload_payload.py), and .gitattributes keeps git from turning the
// AmigaDOS scripts' line ends into CRLF.
TEST(WhdloadPayload, TheCheckedOutFilesAreTheBytesPuaeInstalls)
{
    const auto payload = RepoPayload();
    if (payload.empty())
        GTEST_SKIP() << "no whdload/ payload found from " << fs::current_path();
    std::vector<fs::path> copies{payload};
    if (WhdloadInstall::IsPayloadDirectory("whdload") &&
        fs::absolute("whdload").lexically_normal() != payload)
        copies.push_back(fs::absolute("whdload")); // the build's copy beside the program
    for (const auto& copy : copies) {
        SCOPED_TRACE(copy.string());
        const auto manifest = ReadManifest(copy);
        ASSERT_GT(manifest.files.size(), 60u);
        std::map<std::string, bool> listed;
        for (const auto& [hash, size, path] : manifest.files) {
            const auto bytes = ReadFile(copy / path);
            EXPECT_EQ(bytes.size(), size) << path;
            EXPECT_EQ(Fnv1a64(bytes), hash) << path;
            listed[path] = true;
        }
        for (const auto& entry : fs::recursive_directory_iterator(copy / "WHDLoad_files"))
            if (entry.is_regular_file())
                EXPECT_TRUE(listed.count("WHDLoad_files/" +
                                         fs::relative(entry.path(), copy)
                                             .generic_string()
                                             .substr(std::string("WHDLoad_files/").size())))
                    << "not in the manifest: " << entry.path();
        const auto startup = ReadFile(copy / "WHDLoad_files" / "S" / "Startup-Sequence");
        EXPECT_FALSE(startup.empty());
        EXPECT_EQ(startup.find('\r'), std::string::npos) << "CRLF in S/Startup-Sequence";
        EXPECT_EQ(ReadFile(copy / "WHDLoad.prefs").find('\r'), std::string::npos);
    }
}

// whdload_prepare_prefs, rule by rule, on the payload's own WHDLoad.prefs.
TEST_F(WhdloadInstallTest, EditPrefsFollowsPuaesRules)
{
    const std::string original = ReadFile(payload / "WHDLoad.prefs");
    ASSERT_NE(original.find("\nButtonWait\t"), std::string::npos);
    ASSERT_NE(original.find("\nNoWriteCache\t"), std::string::npos);
    ASSERT_NE(original.find("\nWriteDelay=50\n"), std::string::npos);
    const auto replaced = [](std::string text, const std::string& from, const std::string& to) {
        const auto at = text.find(from);
        EXPECT_NE(at, std::string::npos) << from;
        if (at != std::string::npos)
            text.replace(at, from.size(), to);
        return text;
    };

    // The defaults: file mode writes at once (WriteDelay 0); nothing else moves.
    bool changed = false;
    WhdloadSettings defaults;
    const std::string edited = WhdloadInstall::EditPrefs(original, defaults, &changed);
    EXPECT_TRUE(changed);
    EXPECT_EQ(edited, replaced(original, "\nWriteDelay=50\n", "\nWriteDelay=0\n"));
    // Edited again with the same settings: the same text, and no rewrite.
    EXPECT_EQ(WhdloadInstall::EditPrefs(edited, defaults, &changed), edited);
    EXPECT_FALSE(changed);

    // ButtonWait off comments it out; on again brings it back.
    WhdloadSettings noWait;
    noWait.buttonWait = false;
    const std::string waitless = WhdloadInstall::EditPrefs(edited, noWait, &changed);
    EXPECT_TRUE(changed);
    EXPECT_EQ(waitless, replaced(edited, "\nButtonWait\t", "\n;ButtonWait\t"));
    EXPECT_EQ(WhdloadInstall::EditPrefs(waitless, defaults), edited);

    // The write cache on: NoWriteCache commented out and QuitKey=$2b added at the end (the
    // payload's QuitKey line is commented, so it isn't the one taken).
    WhdloadSettings cached;
    cached.noWriteCache = false;
    const std::string withCache = WhdloadInstall::EditPrefs(edited, cached, &changed);
    EXPECT_TRUE(changed);
    EXPECT_EQ(withCache,
              replaced(edited, "\nNoWriteCache\t", "\n;NoWriteCache\t") + "QuitKey=$2b\n");
    // ... and once there, it is kept, not added twice.
    EXPECT_EQ(WhdloadInstall::EditPrefs(withCache, cached, &changed), withCache);
    EXPECT_FALSE(changed);
    // An uncommented QuitKey of another key becomes $2b.
    EXPECT_EQ(WhdloadInstall::EditPrefs("QuitKey=$5a\n", cached), "QuitKey=$2b\n");
    EXPECT_EQ(WhdloadInstall::EditPrefs("QuitKey=$5a\n", defaults), "QuitKey=$5a\n");

    // The prefs modes: the config window (ConfigDelay -1), the splash (SplashDelay 200), both.
    const struct
    {
        int mode;
        const char* config;
        const char* splash;
    } modes[] = {{0, "0", "0"}, {1, "-1", "0"}, {2, "0", "200"}, {3, "-1", "-1"}, {7, "0", "0"}};
    for (const auto& m : modes) {
        WhdloadSettings settings;
        settings.prefsMode = m.mode;
        const std::string text = WhdloadInstall::EditPrefs(original, settings);
        EXPECT_NE(text.find(std::string("\nConfigDelay=") + m.config + "\n"), std::string::npos)
            << m.mode;
        EXPECT_NE(text.find(std::string("\nSplashDelay=") + m.splash + "\n"), std::string::npos)
            << m.mode;
    }

    // Only lines starting with the key: commented ones (";ConfigDelay=400") stay as they are.
    EXPECT_EQ(WhdloadInstall::EditPrefs(";ConfigDelay=400\t\t;wait\n", defaults),
              ";ConfigDelay=400\t\t;wait\n");
    // ;ButtonWait comes back when wanted; a line with no newline keeps none.
    EXPECT_EQ(WhdloadInstall::EditPrefs(";ButtonWait", defaults), "ButtonWait");
    // An empty file with the write cache on gets the quit key alone.
    EXPECT_EQ(WhdloadInstall::EditPrefs("", cached, &changed), "QuitKey=$2b\n");
    EXPECT_TRUE(changed);
    // PuAE's 4096-byte buffer: a longer file is cut at 4095 bytes.
    EXPECT_EQ(WhdloadInstall::EditPrefs(std::string(5000, 'x'), defaults).size(), 4095u);
}

TEST_F(WhdloadInstallTest, InstallsTheVolumeIntoTheSaveFolder)
{
    std::string error;
    ASSERT_TRUE(Install({}, &error)) << error;
    EXPECT_EQ(result.whdloadDirectory, root / "save" / "WHDLoad");
    EXPECT_EQ(result.savesDirectory, root / "save" / "WHDSaves");
    EXPECT_TRUE(fs::is_directory(result.savesDirectory));
    // Every payload file and folder, L/ too (git keeps no empty folder; the manifest names it).
    const auto manifest = ReadManifest(payload);
    for (const auto& directory : manifest.directories)
        EXPECT_TRUE(fs::is_directory(result.whdloadDirectory / directory)) << directory;
    for (const auto& [hash, size, path] : manifest.files) {
        if (path.rfind("WHDLoad_files/", 0) != 0)
            continue;
        const auto installed = result.whdloadDirectory / path.substr(14);
        if (path == "WHDLoad_files/S/WHDLoad.prefs")
            continue; // replaced by the edited prefs, below
        EXPECT_EQ(ReadFile(installed), ReadFile(payload / path)) << path;
    }
    // The prefs: created in the system folder from the payload, edited, the original kept as
    // the backup, and the edited one copied into WHDLoad:S.
    const std::string original = ReadFile(payload / "WHDLoad.prefs");
    const std::string edited = ReadFile(root / "system" / "WHDLoad.prefs");
    EXPECT_EQ(edited, WhdloadInstall::EditPrefs(original, {}));
    EXPECT_EQ(ReadFile(root / "system" / "WHDLoad.prefs_backup"), original);
    EXPECT_FALSE(fs::exists(root / "system" / "WHDLoad.prefs_new"));
    EXPECT_EQ(ReadFile(result.whdloadDirectory / "S" / "WHDLoad.prefs"), edited);
}

TEST_F(WhdloadInstallTest, TheThemeIsCopiedEachTime)
{
    const auto devs = root / "save" / "WHDLoad" / "Devs";
    WhdloadSettings native;
    native.theme = 1;
    ASSERT_TRUE(Install(native));
    EXPECT_EQ(ReadFile(devs / "system-configuration"),
              ReadFile(devs / "system-configuration-native"));
    ASSERT_NE(ReadFile(devs / "system-configuration-native"),
              ReadFile(devs / "system-configuration-default"));
    ASSERT_TRUE(Install({}));
    EXPECT_EQ(ReadFile(devs / "system-configuration"),
              ReadFile(devs / "system-configuration-default"));
}

TEST_F(WhdloadInstallTest, KickstartsAreCopiedUnderPuaesNames)
{
    const auto system = root / "system";
    const std::string kick13(262144, '\x13');
    const std::string encrypted = "AMIROMTYPE1" + std::string(524288, '\x31'); // Amiga Forever
    const std::string kick31a600(524288, '\x60');
    WriteFile(system / "kick34005.A500", kick13);
    WriteFile(system / "amiga-os-310-a1200.rom", encrypted);
    WriteFile(system / "Kickstart v3.1 rev 40.63 (1993)(Commodore)(A500-A600-A2000)[!].rom",
              kick31a600);
    WriteFile(system / "kick33180.A500", std::string(1000, '\x12')); // not a 256 KB image
    WriteFile(system / "rom.key", "key");
    WriteFile(system / "WHDLoad.key", "registered");
    ASSERT_TRUE(Install({}));
    const auto kickstarts = root / "save" / "WHDLoad" / "Devs" / "Kickstarts";
    EXPECT_EQ(ReadFile(kickstarts / "kick34005.A500"), kick13);
    EXPECT_EQ(ReadFile(kickstarts / "kick40068.A1200"), encrypted);
    EXPECT_EQ(ReadFile(kickstarts / "kick40063.A600"), kick31a600);
    EXPECT_FALSE(fs::exists(kickstarts / "kick33180.A500"));
    EXPECT_TRUE(fs::exists(kickstarts / "kick33180.A500.RTB")); // the payload's table
    EXPECT_EQ(ReadFile(kickstarts / "rom.key"), "key");
    EXPECT_EQ(ReadFile(root / "save" / "WHDLoad" / "L" / "WHDLoad.key"), "registered");
}

TEST_F(WhdloadInstallTest, ASecondRunLeavesTheInstallAlone)
{
    ASSERT_TRUE(Install({}));
    const auto whdload = result.whdloadDirectory;
    WriteFile(whdload / "C" / "Assign", "mine");
    fs::remove(whdload / "Libs" / "asl.library");
    WriteFile(whdload / "Devs" / "Kickstarts" / "kick34005.A500", "already here");
    WriteFile(root / "system" / "kick34005.A500", std::string(262144, '\x13'));
    WhdloadSettings other;
    other.prefsMode = 2;
    ASSERT_TRUE(Install(other));
    EXPECT_EQ(ReadFile(whdload / "C" / "Assign"), "mine");
    EXPECT_FALSE(fs::exists(whdload / "Libs" / "asl.library"));
    EXPECT_EQ(ReadFile(whdload / "Devs" / "Kickstarts" / "kick34005.A500"), "already here");
    // The prefs still follow the settings, in the system folder and in WHDLoad:S.
    EXPECT_NE(ReadFile(whdload / "S" / "WHDLoad.prefs").find("\nSplashDelay=200\n"),
              std::string::npos);
    // With C missing, it installs again (and still leaves what is there).
    fs::remove_all(whdload / "C");
    ASSERT_TRUE(Install(other));
    EXPECT_TRUE(fs::exists(whdload / "C" / "WHDLoad"));
    EXPECT_TRUE(fs::exists(whdload / "Libs" / "asl.library"));
}

TEST_F(WhdloadInstallTest, AMissingOrDamagedPayloadIsAClearError)
{
    std::string error;
    EXPECT_FALSE(WhdloadInstall::Install(root / "nowhere", root / "system", root / "save", {},
                                         result, error));
    EXPECT_NE(error.find("whdload folder"), std::string::npos) << error;
    EXPECT_FALSE(fs::exists(root / "save" / "WHDLoad"));
    EXPECT_FALSE(WhdloadInstall::Install({}, root / "system", root / "save", {}, result, error));
    EXPECT_NE(error.find("beside the program"), std::string::npos) << error;

    // A copy whose startup-sequence went through a CRLF checkout.
    const auto damaged = root / "damaged";
    fs::copy(payload, damaged, fs::copy_options::recursive);
    const auto startup = damaged / "WHDLoad_files" / "S" / "Startup-Sequence";
    std::string text = ReadFile(startup);
    std::string crlf;
    for (const char c : text)
        crlf += c == '\n' ? std::string("\r\n") : std::string(1, c);
    WriteFile(startup, crlf);
    EXPECT_FALSE(
        WhdloadInstall::Install(damaged, root / "system", root / "save", {}, result, error));
    EXPECT_NE(error.find("Startup-Sequence"), std::string::npos) << error;
    EXPECT_NE(error.find("line ends"), std::string::npos) << error;
    EXPECT_FALSE(fs::exists(root / "save" / "WHDLoad" / "C"));
}

// TheSameFilesAsPuaesExport compared the host's install, all 32 option combinations, with PuAE's
// adm_whdload_prepare byte for byte; they were the same but for F30's Kickstarts. PuAE went at
// the phase 5 cutover, and with it the export; the cases above keep the rules it held to.
