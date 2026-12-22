#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <optional>
#include <string>

#include <nlohmann/json.hpp>

#include "core/HostMountJson.h"
#include "core/HostMountService.h"
#include "core/PathUtf8.h"

using adm::core::GenericPathToUtf8;
using adm::core::IsUtf8;
using adm::core::PathFromUtf8;
using adm::core::PathToUtf8;

namespace fs = std::filesystem;

// EMU-A3: text from outside can be in the ANSI code page, which libstdc++'s path conversions
// throw on. The helper refuses it instead, and gives back what it reads.
TEST(PathUtf8, ReadsUtf8AndRefusesWhatIsNot)
{
    const std::string utf8 = "C:/J\xC3\xBCrgen/kick.rom";
    const auto path = PathFromUtf8(utf8);
    ASSERT_TRUE(path.has_value());
    EXPECT_EQ(GenericPathToUtf8(*path), utf8);
    EXPECT_EQ(path->filename(), fs::path(u8"kick.rom"));

    EXPECT_FALSE(PathFromUtf8("C:/J\xFCrgen/kick.rom").has_value()); // Latin-1
    EXPECT_FALSE(PathFromUtf8("Zak\x96"
                              "Disk1.adf")
                     .has_value());                              // CP-1252 en dash
    EXPECT_FALSE(PathFromUtf8("a\xC0\xAF").has_value());         // overlong '/'
    EXPECT_FALSE(PathFromUtf8("a\xED\xA0\x80").has_value());     // a surrogate, encoded
    EXPECT_FALSE(PathFromUtf8("a\xE2\x80").has_value());         // cut short
    EXPECT_FALSE(PathFromUtf8("a\xF4\x90\x80\x80").has_value()); // past U+10FFFF

    const auto empty = PathFromUtf8("");
    ASSERT_TRUE(empty.has_value());
    EXPECT_TRUE(empty->empty());
}

TEST(PathUtf8, TheCheckTakesEveryLength)
{
    EXPECT_TRUE(IsUtf8("plain"));
    EXPECT_TRUE(IsUtf8("\xC3\xBC"));         // U+00FC
    EXPECT_TRUE(IsUtf8("\xE2\x80\x93"));     // U+2013
    EXPECT_TRUE(IsUtf8("\xF0\x9F\x92\xBE")); // U+1F4BE
    EXPECT_FALSE(IsUtf8("\x80"));            // a continuation byte on its own
    EXPECT_FALSE(IsUtf8("\xF8\x88\x80\x80\x80"));
    EXPECT_TRUE(PathFromUtf8("\xF0\x9F\x92\xBE.adf").has_value());
}

TEST(PathUtf8, TextComesBackWithTheSeparatorsAsked)
{
    const fs::path path = fs::path(u8"games") / u8"F\u00F6rs\u00F6k.adf";
    EXPECT_EQ(GenericPathToUtf8(path), "games/F\xC3\xB6rs\xC3\xB6k.adf");
    const std::string native = PathToUtf8(path);
    EXPECT_TRUE(native == "games/F\xC3\xB6rs\xC3\xB6k.adf" ||
                native == "games\\F\xC3\xB6rs\xC3\xB6k.adf")
        << native;
}

#ifdef _WIN32
// A Windows name may hold a UTF-16 surrogate with no partner; path::u8string() throws on it.
TEST(PathUtf8, AnUnpairedSurrogateReadsAsTheReplacementCharacter)
{
    std::wstring name = L"a";
    name.push_back(static_cast<wchar_t>(0xD800));
    name += L".adf";
    EXPECT_EQ(PathToUtf8(fs::path(name)), "a\xEF\xBF\xBD.adf");
    std::wstring pair = L"b";
    pair.push_back(static_cast<wchar_t>(0xD83D)); // U+1F4BE as a pair
    pair.push_back(static_cast<wchar_t>(0xDCBE));
    EXPECT_EQ(PathToUtf8(fs::path(pair)), "b\xF0\x9F\x92\xBE");
}
#endif

// The mount readers: a path that is not UTF-8 is left at its default, as a missing one is.
TEST(PathUtf8, AMountPathThatIsNotUtf8IsLeftAtItsDefault)
{
    nlohmann::json json;
    json["backingType"] = "hardfile";
    json["hardfile"] = std::string("C:/J\xFCrgen/work.hdf");
    adm::core::HostDirectoryMount mount;
    mount.hardfilePath = "kept.hdf";
    adm::core::ReadHardfileFields(json, mount);
    EXPECT_TRUE(mount.IsHardfile());
    EXPECT_EQ(mount.hardfilePath, fs::path("kept.hdf"));

    nlohmann::json roms;
    roms["a590A2091"] = std::string("C:/J\xFCrgen/a590.rom");
    roms["a4091"] = "C:/roms/a4091.rom";
    const auto read = adm::core::ControllerRomsFromJson(roms);
    EXPECT_TRUE(read.a590A2091.empty());
    EXPECT_EQ(GenericPathToUtf8(read.a4091), "C:/roms/a4091.rom");
}

// Another emulator's .uae can hold ANSI paths: the base config's relative paths are made
// absolute, and one that is not UTF-8 goes on as it was written rather than throwing.
TEST(PathUtf8, AnAnsiPathInABaseConfigGoesOnAsWritten)
{
    const fs::path dir = fs::temp_directory_path() / "peekaboo_pathutf8_base";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir);
    const fs::path base = dir / "base.uae";
    const std::string ansiLine = "kickstart_rom_file=C:\\J\xFCrgen\\kick.rom";
    {
        std::ofstream out(base, std::ios::binary);
        out << "config_description=base\n" << ansiLine << "\nfloppy0=disk1.adf\n";
    }
    adm::core::EmulatorLaunchProfile profile;
    profile.modelId = "A500";
    profile.baseUaeConfig = base;
    const std::string floppy =
        "floppy0=" + GenericPathToUtf8(fs::weakly_canonical(dir) / "disk1.adf") + "\n";
    std::string error;
    std::optional<std::string> config;
    EXPECT_NO_THROW(config = adm::core::UaeConfigBuilder::Build(profile, error));
    fs::remove_all(dir, ec);
    ASSERT_TRUE(config.has_value()) << error;
    EXPECT_NE(config->find(ansiLine + "\n"), std::string::npos) << *config;
    EXPECT_NE(config->find(floppy), std::string::npos) << *config;
}
