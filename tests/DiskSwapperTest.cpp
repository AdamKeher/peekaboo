#include <gtest/gtest.h>

#include "core/DiskSwapper.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

using adm::core::DiskSwapper;

namespace {

std::string Generic(const std::string& path)
{
    std::string s = path;
    std::replace(s.begin(), s.end(), '\\', '/');
    return s;
}

} // namespace

TEST(DiskSwapper, StepsWrapAndStartFromTheEnds)
{
    DiskSwapper s;
    EXPECT_FALSE(s.IndexAfter(0, 1).has_value());
    s.Set(0, {"a.adf", "b.adf", "c.adf"});
    EXPECT_EQ(s.Get(0).current, -1);
    EXPECT_EQ(s.IndexAfter(0, 1), 0);  // nothing inserted yet: next is the first
    EXPECT_EQ(s.IndexAfter(0, -1), 2); // and previous the last
    s.SetCurrent(0, 2);
    EXPECT_EQ(s.IndexAfter(0, 1), 0);
    EXPECT_EQ(s.IndexAfter(0, -1), 1);
    s.SetCurrent(0, 7); // out of range: ignored
    EXPECT_EQ(s.Get(0).current, 2);
}

TEST(DiskSwapper, NoteInsertedFollowsAnyPathSpelling)
{
    DiskSwapper s;
    s.Set(1, {"C:/Games/X/Disk1.adf", "C:/Games/X/Disk2.adf"});
    s.NoteInserted(1, "c:\\games\\x\\DISK2.ADF");
    EXPECT_EQ(s.Get(1).current, 1);
    s.NoteInserted(1, "C:/elsewhere.adf"); // not in the list: unchanged
    EXPECT_EQ(s.Get(1).current, 1);
}

TEST(DiskSwapper, DefaultDrivePrefersDf0)
{
    DiskSwapper s;
    EXPECT_EQ(s.DefaultDrive(), -1);
    s.Set(2, {"a.adf"});
    EXPECT_EQ(s.DefaultDrive(), 2);
    s.Set(0, {"b.adf"});
    EXPECT_EQ(s.DefaultDrive(), 0);
    s.Clear(0);
    EXPECT_EQ(s.DefaultDrive(), 2);
    EXPECT_EQ(s.Get(9).disks.size(), 0u); // out of range reads as empty
}

TEST(DiskSwapper, ParsesM3u)
{
    const std::string text = "\xEF\xBB\xBF# comment\r\n"
                             "Game (Disk 1).adf\r\n"
                             "\r\n"
                             "  sub/Game (Disk 2).adf|Disk 2  \n"
                             "#EXTINF:0,ignored\n"
                             "/abs/three.adf";
    const auto disks = DiskSwapper::ParseM3u(text, std::filesystem::u8path("/lists"));
    ASSERT_EQ(disks.size(), 3u);
    EXPECT_EQ(Generic(disks[0]), "/lists/Game (Disk 1).adf");
    EXPECT_EQ(Generic(disks[1]), "/lists/sub/Game (Disk 2).adf");
    EXPECT_EQ(Generic(disks[2]), "/abs/three.adf");
}

TEST(DiskSwapper, NaturalOrder)
{
    std::vector<std::string> v = {"x/Game Disk 10.adf", "y/game disk 2.adf", "Game Disk 1.adf",
                                  "Game Disk 09.adf"};
    std::sort(v.begin(), v.end(), DiskSwapper::NaturalLess);
    EXPECT_EQ(v[0], "Game Disk 1.adf");
    EXPECT_EQ(v[1], "y/game disk 2.adf");
    EXPECT_EQ(v[2], "Game Disk 09.adf");
    EXPECT_EQ(v[3], "x/Game Disk 10.adf");
}

TEST(DiskSwapper, ExpandKeepsPlaylistOrderAndSortsLooseFiles)
{
    const auto dir = std::filesystem::temp_directory_path() / "peekaboo_swapper_test";
    std::filesystem::create_directories(dir);
    const auto list = dir / "game.m3u";
    {
        std::ofstream out(list);
        out << "c.adf\nb.adf\nother.m3u\n";
    }
    std::string error;
    const auto disks = DiskSwapper::ExpandPlaylists(
        {"Disk 2.adf", list.string(), "Disk 1.adf", (dir / "missing.m3u").string()}, &error);
    std::filesystem::remove_all(dir);
    ASSERT_EQ(disks.size(), 4u); // the nested playlist is skipped
    EXPECT_EQ(std::filesystem::path(disks[0]).filename().string(), "c.adf");
    EXPECT_EQ(std::filesystem::path(disks[1]).filename().string(), "b.adf");
    EXPECT_EQ(disks[2], "Disk 1.adf");
    EXPECT_EQ(disks[3], "Disk 2.adf");
    EXPECT_NE(error.find("missing.m3u"), std::string::npos);
}

TEST(DiskSwapper, FloppyPaths)
{
    EXPECT_TRUE(DiskSwapper::IsFloppyPath("a/Game.ADF"));
    EXPECT_TRUE(DiskSwapper::IsFloppyPath("Game.ipf"));
    EXPECT_TRUE(DiskSwapper::IsFloppyPath("Game.m3u"));
    EXPECT_FALSE(DiskSwapper::IsFloppyPath("Game.lha"));
    EXPECT_FALSE(DiskSwapper::IsFloppyPath("Game.hdf"));
    EXPECT_FALSE(DiskSwapper::IsFloppyPath("noext"));
}

// EMU-10: an .m3u saved as ANSI by Notepad (only .m3u8 is defined as UTF-8). Its lines are read
// as Windows-1252 rather than thrown on.
TEST(DiskSwapper, ParseM3uLatin1LineDoesNotThrow)
{
    std::vector<std::string> disks;
    ASSERT_NO_THROW(disks = DiskSwapper::ParseM3u("Zak\x96"
                                                  "Disk1.adf\n",
                                                  "C:/games"));
    ASSERT_EQ(disks.size(), 1u);
    EXPECT_EQ(Generic(disks[0]), "C:/games/Zak\xE2\x80\x93"
                                 "Disk1.adf"); // U+2013, the en dash
}

TEST(DiskSwapper, AnAnsiPlaylistNamesItsDisksInUtf8)
{
    const auto dir = std::filesystem::temp_directory_path() / "peekaboo_swapper_ansi";
    std::filesystem::create_directories(dir);
    const auto list = dir / "games.m3u";
    {
        std::ofstream out(list, std::ios::binary);
        out << "F\xF6rs\xF6k 1.adf\r\nF\xF6rs\xF6k 2.adf\r\n";
    }
    std::string error;
    std::vector<std::string> disks;
    ASSERT_NO_THROW(disks = DiskSwapper::ExpandPlaylists({list.string()}, &error));
    std::filesystem::remove_all(dir);
    EXPECT_TRUE(error.empty()) << error;
    ASSERT_EQ(disks.size(), 2u);
    EXPECT_EQ(std::filesystem::path(std::u8string(disks[0].begin(), disks[0].end())).filename(),
              std::filesystem::path(u8"F\u00F6rs\u00F6k 1.adf"));
    EXPECT_EQ(std::filesystem::path(std::u8string(disks[1].begin(), disks[1].end())).filename(),
              std::filesystem::path(u8"F\u00F6rs\u00F6k 2.adf"));
}

// A list's text from elsewhere (a console's SWAP in the ANSI code page) is compared, sorted and
// classed without throwing.
TEST(DiskSwapper, TextThatIsNotUtf8DoesNotThrow)
{
    const std::string ansi = "C:/J\xFCrgen/Disk 2.adf";
    EXPECT_NO_THROW(EXPECT_TRUE(DiskSwapper::IsFloppyPath(ansi)));
    EXPECT_NO_THROW(EXPECT_FALSE(DiskSwapper::IsPlaylist(ansi)));
    EXPECT_NO_THROW(EXPECT_TRUE(DiskSwapper::NaturalLess("Disk 1.adf", ansi)));
    DiskSwapper s;
    s.Set(0, {"C:/J\xC3\xBCrgen/Disk 1.adf", ansi});
    EXPECT_NO_THROW(s.NoteInserted(0, ansi));
    EXPECT_EQ(s.Get(0).current, 1);
    std::string error;
    std::vector<std::string> disks;
    EXPECT_NO_THROW(disks = DiskSwapper::ExpandPlaylists({"C:/J\xFCrgen/missing.m3u"}, &error));
    EXPECT_TRUE(disks.empty());
    EXPECT_FALSE(error.empty());
}
