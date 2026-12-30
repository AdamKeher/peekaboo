#include <gtest/gtest.h>

#include <string>
#include <vector>

#include "../src/ui/WorkspacePicture.h"

using adm::ui::BuildWorkspacePicture;
using adm::ui::PictureWindow;
using adm::ui::WorkspacePicture;

namespace {

// Cut down from the Debugger workspace Peekaboo ships, ids and all: the emulator behind-left with
// the Documents panel in its tab bar, and on the right a tab bar of panels, Debug on top, which
// holds the CPU beside the disassembly. Registers is a panel behind Debug, with a window in it.
constexpr const char* kDebugger = R"([Window][WindowOverViewport_11111111]
Pos=0,80
Size=3840,1974
Collapsed=0

[Window][Documents##panel_AD001234]
Pos=0,80
Size=1168,1974
Collapsed=0
DockId=0x00000005,0

[Window][Amiga Emulator]
Pos=0,80
Size=1168,1974
Collapsed=0
DockId=0x00000005,1

[Window][Debug##panel_0043E547]
Pos=1171,80
Size=2669,1974
Collapsed=0
DockId=0x00000002,1

[Window][Registers##panel_2B4FA442]
Pos=1171,80
Size=2669,1974
Collapsed=0
DockId=0x00000002,0

[Window][Custom Registers##debugger]
Pos=1183,92
Size=2645,1950
Collapsed=0
DockId=0x2B4FA442,0

[Window][CPU##debugger]
Pos=1183,124
Size=702,1918
Collapsed=0
DockId=0x00000011,0

[Window][Disassembly##debugger]
Pos=1888,124
Size=1940,1918
Collapsed=0
DockId=0x00000010,0

[Docking][Data]
DockSpace             ID=0x0043E547 Window=0xE9355DE7 Pos=1183,124 Size=2645,1918 Split=X Selected=0x81D3EE07
  DockNode            ID=0x00000011 Parent=0x0043E547 SizeRef=702,1918 Selected=0xE661AECB
  DockNode            ID=0x00000010 Parent=0x0043E547 SizeRef=1016,1918 CentralNode=1 Selected=0xA48FEBE7
DockSpace             ID=0x08BD597D Window=0x1BBC0F80 Pos=0,80 Size=3840,1974 Split=X
  DockNode            ID=0x00000005 Parent=0x08BD597D SizeRef=1026,871 Selected=0x19379E34
  DockNode            ID=0x00000002 Parent=0x08BD597D SizeRef=2669,400 CentralNode=1 Selected=0x9D42EB91
DockSpace             ID=0x2B4FA442 Window=0x657C1253 Pos=1183,92 Size=2645,1950 CentralNode=1 Selected=0x8506CD06
)";

const PictureWindow kDocuments{"Documents", "Documents##panel_AD001234", "", false};
const PictureWindow kEmulator{"Amiga Emulator", "Amiga Emulator", "", true};
const PictureWindow kDebug{"Debug", "Debug##panel_0043E547", "", false};
const PictureWindow kRegisters{"Registers", "Registers##panel_2B4FA442", "", false};
const PictureWindow kCustom{"Custom Registers", "Custom Registers##debugger", "", false};
const PictureWindow kCpu{"CPU", "CPU##debugger", "", false};
const PictureWindow kDisassembly{"Disassembly", "Disassembly##debugger", "", false};

// Each frame as its tabs, the one on top in brackets
std::vector<std::string> Names(const WorkspacePicture& picture)
{
    std::vector<std::string> out;
    for (const auto& frame : picture.frames) {
        std::string s;
        for (size_t i = 0; i < frame.tabs.size(); ++i) {
            s += i ? "|" : "";
            s += i == frame.selected ? "[" + frame.tabs[i].label + "]" : frame.tabs[i].label;
        }
        out.push_back(s);
    }
    return out;
}

using Strings = std::vector<std::string>;

} // namespace

TEST(WorkspacePicture, TheTabOnTopIsTheOneTheLayoutSaved)
{
    const auto picture = BuildWorkspacePicture(
        kDebugger, {kRegisters, kEmulator, kDocuments, kDebug}); // in any order
    EXPECT_EQ(Names(picture), (Strings{"Registers|[Debug]", "Documents|[Amiga Emulator]"}));
}

TEST(WorkspacePicture, APanelsWindowsAreOverItAndOneBehindATabHasNone)
{
    const auto picture =
        BuildWorkspacePicture(kDebugger, {kCpu, kDisassembly, kCustom, kDebug, kRegisters});
    EXPECT_EQ(Names(picture), (Strings{"Registers|[Debug]", "[CPU]", "[Disassembly]"}));
    ASSERT_EQ(picture.frames.size(), 3u);
    EXPECT_EQ(picture.frames[0].parent, -1);
    EXPECT_EQ(picture.frames[1].parent, 0);
    EXPECT_EQ(picture.frames[2].parent, 0);
}

TEST(WorkspacePicture, AWindowInAClosedPanelIsNotShown)
{
    EXPECT_EQ(Names(BuildWorkspacePicture(kDebugger, {kEmulator, kCpu})),
              (Strings{"[Amiga Emulator]"}));
}

// The saved tab can be a window that has been closed since, or one this build no longer has.
TEST(WorkspacePicture, TheFirstTabIsOnTopWhenTheSavedOneIsClosed)
{
    EXPECT_EQ(Names(BuildWorkspacePicture(kDebugger, {kRegisters, kDocuments, kCustom})),
              (Strings{"[Registers]", "[Documents]", "[Custom Registers]"}));
}

TEST(WorkspacePicture, CornersAreFractionsOfTheMainWindow)
{
    const auto picture = BuildWorkspacePicture(kDebugger, {kEmulator});
    ASSERT_EQ(picture.frames.size(), 1u);
    EXPECT_FLOAT_EQ(picture.aspect, 3840.0f / 2054.0f);
    EXPECT_FLOAT_EQ(picture.menuBottom, 80.0f / 2054.0f);
    EXPECT_FLOAT_EQ(picture.frames[0].min.x, 0.0f);
    EXPECT_FLOAT_EQ(picture.frames[0].min.y, 80.0f / 2054.0f);
    EXPECT_FLOAT_EQ(picture.frames[0].max.x, 1168.0f / 3840.0f);
    EXPECT_FLOAT_EQ(picture.frames[0].max.y, 1.0f);
}

// A window that isn't docked, or whose node is gone, floats: over everything, a frame of its own.
TEST(WorkspacePicture, FloatingWindowsAreOnTop)
{
    std::string ini = kDebugger;
    ini = "[Window][Log]\nPos=100,100\nSize=400,300\nCollapsed=0\n\n"
          "[Window][CD Drive]\nPos=3000,1900\nSize=2000,900\nCollapsed=0\n"
          "DockId=0x000000AA,0\n\n" +
          ini;
    const auto picture = BuildWorkspacePicture(
        ini,
        {{"Log", "Log", "", false}, {"CD Drive", "CD Drive", "", false}, kEmulator, kDebug, kCpu});
    EXPECT_EQ(Names(picture),
              (Strings{"[Amiga Emulator]", "[Debug]", "[CPU]", "[Log]", "[CD Drive]"}));
    // and one that runs off the screen stops at its edge
    EXPECT_FLOAT_EQ(picture.frames[4].max.x, 1.0f);
    EXPECT_FLOAT_EQ(picture.frames[4].max.y, 1.0f);
}

TEST(WorkspacePicture, ALayoutThatSaysNothingGivesNoFrames)
{
    EXPECT_TRUE(BuildWorkspacePicture("", {kEmulator}).frames.empty());
    EXPECT_TRUE(
        BuildWorkspacePicture("[Window][Amiga Emulator]\nPos=0,0\nSize=10,10\n", {kEmulator})
            .frames.empty());
    EXPECT_TRUE(BuildWorkspacePicture(kDebugger, {}).frames.empty());
    EXPECT_TRUE(
        BuildWorkspacePicture(kDebugger, {{"Unknown", "Unknown", "", false}}).frames.empty());
}

// workspaces.json comes from anywhere: a tree that loops must not hang the wizard.
TEST(WorkspacePicture, ADockTreeThatLoopsEnds)
{
    std::string ini = kDebugger;
    const std::string node = "ID=0x00000005 Parent=0x08BD597D";
    ini.replace(ini.find(node), node.size(), "ID=0x00000005 Parent=0x00000005");
    EXPECT_EQ(BuildWorkspacePicture(ini, {kEmulator, kDocuments}).frames.size(), 1u);
}
