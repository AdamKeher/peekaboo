#include <gtest/gtest.h>

#include <string>
#include <string_view>
#include <vector>

#include <imgui.h>
#include <imgui_internal.h>

#include "../src/ui/OrphanDockIds.h"

using adm::ui::DropOrphanDockIds;
using adm::ui::LayoutSafeToLoadNow;
using adm::ui::WindowWouldRedockOnLoad;

namespace {

// The shape the built-in default layout gave every saved workspace and session: two windows in a
// floating node (0xA) the [Docking] data doesn't define, beside windows in defined nodes.
constexpr std::string_view kLayout = R"([Window][Block]
Pos=402,32
Size=500,400
Collapsed=0
DockId=0x00000002,0

[Window][DMS Information]
Pos=0,516
Size=400,284
Collapsed=0
DockId=0x0000000A,1

[Window][Identify Disk]
Pos=0,516
Size=400,284
Collapsed=0
DockId=0x0000000A,0

[Window][Block Type Map]
Pos=904,32
Size=376,688
Collapsed=0
DockId=0x00000009,0

[Docking][Data]
DockSpace         ID=0x08BD597D Window=0x1BBC0F80 Pos=0,32 Size=1280,688 Split=X
  DockNode        ID=0x00000008 Parent=0x08BD597D SizeRef=902,688 Split=Y
    DockNode      ID=0x00000002 Parent=0x00000008 SizeRef=500,400 CentralNode=1
  DockNode        ID=0x00000009 Parent=0x08BD597D SizeRef=376,688 Selected=0x1D712532
)";

std::string Without(std::string_view text, std::string_view line)
{
    std::string s(text);
    const size_t at = s.find(line);
    if (at != std::string::npos)
        s.erase(at, line.size());
    return s;
}

std::string Crlf(std::string_view text)
{
    std::string s;
    for (char c : text) {
        if (c == '\n')
            s += '\r';
        s += c;
    }
    return s;
}

} // namespace

TEST(OrphanDockIds, TheLiveWindowInAnUndefinedNodeLosesItsDockId)
{
    std::vector<std::string> undocked;
    const std::string out = DropOrphanDockIds(
        kLayout, [](std::string_view name) { return name == "Identify Disk"; }, &undocked);

    EXPECT_EQ(out, Without(kLayout, "DockId=0x0000000A,0\n"));
    EXPECT_EQ(undocked, std::vector<std::string>{"Identify Disk"});
}

TEST(OrphanDockIds, AWindowNotDrawnKeepsItsDockIdForBeginToRebuild)
{
    std::vector<std::string> undocked;
    const std::string out =
        DropOrphanDockIds(kLayout, [](std::string_view) { return false; }, &undocked);

    EXPECT_EQ(out, kLayout);
    EXPECT_TRUE(undocked.empty());
}

TEST(OrphanDockIds, WindowsInDefinedNodesAreLeftAlone)
{
    // Every window live: only the two in 0xA change; 0x2 (a nested DockNode) and 0x9 stay.
    std::vector<std::string> undocked;
    const std::string out =
        DropOrphanDockIds(kLayout, [](std::string_view) { return true; }, &undocked);

    EXPECT_EQ(out, Without(Without(kLayout, "DockId=0x0000000A,1\n"), "DockId=0x0000000A,0\n"));
    EXPECT_EQ(undocked, (std::vector<std::string>{"DMS Information", "Identify Disk"}));
}

TEST(OrphanDockIds, ACrlfLayoutLosesTheWholeLine)
{
    const std::string out = DropOrphanDockIds(
        Crlf(kLayout), [](std::string_view name) { return name == "Identify Disk"; });

    EXPECT_EQ(out, Crlf(Without(kLayout, "DockId=0x0000000A,0\n")));
}

TEST(OrphanDockIds, NoDockingDataMeansEveryDockIdIsAnOrphan)
{
    const std::string layout = "[Window][A]\nPos=1,2\nDockId=0x00000003\n\n[Window][B]\n"
                               "DockId=0x00000000,0\n";
    const std::string out = DropOrphanDockIds(layout, [](std::string_view) { return true; });

    // DockId 0 is "not docked", never an orphan; a DockId without an order is read too.
    EXPECT_EQ(out, "[Window][A]\nPos=1,2\n\n[Window][B]\nDockId=0x00000000,0\n");
}

TEST(OrphanDockIds, OnlyWindowSectionsAreRead)
{
    // A DockId line outside a [Window] section is not ImGui's and stays.
    const std::string layout = "[Table][0x1,2]\nDockId=0x00000005\n";
    EXPECT_EQ(DropOrphanDockIds(layout, [](std::string_view) { return true; }), layout);
}

// ImGui itself, headless: what the text rule protects against.

namespace {

class HeadlessImGui : public ::testing::Test
{
protected:
    void SetUp() override
    {
        m_ctx = ImGui::CreateContext();
        ImGuiIO& io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;
        io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
        io.DisplaySize = ImVec2(1280, 720);
        io.DeltaTime = 1.0f / 60.0f;
        io.Fonts->AddFontDefault();
    }
    void TearDown() override { ImGui::DestroyContext(m_ctx); }

    // One frame; @p identify draws the Identify window under its real title.
    ImGuiWindow* Frame(bool identify)
    {
        ImGuiWindow* window = nullptr;
        ImGui::NewFrame();
        if (identify) {
            ImGui::Begin("Disk Identifier###Identify Disk");
            window = ImGui::GetCurrentWindow();
            ImGui::End();
        }
        ImGui::EndFrame();
        return window;
    }

    ImGuiContext* m_ctx = nullptr;
};

} // namespace

TEST_F(HeadlessImGui, TheRedockTestIsImGuisOwn)
{
    // The section's name and the window's title hash alike ("Title###Id" is "Id").
    Frame(true);
    EXPECT_TRUE(WindowWouldRedockOnLoad("Identify Disk"));
    EXPECT_FALSE(WindowWouldRedockOnLoad("DMS Information")); // no such window

    // Drawn the frame before last: the load leaves it to Begin().
    Frame(false);
    Frame(false);
    EXPECT_FALSE(WindowWouldRedockOnLoad("Identify Disk"));
}

TEST_F(HeadlessImGui, ALayoutLoadedOverTheOpenWindowLeavesItUndocked)
{
    // Loaded as it was, this layout made LoadIniSettingsFromMemory call DockNodeAddWindow with
    // a null node for the open window.
    ImGuiWindow* window = Frame(true);
    ASSERT_NE(window, nullptr);

    std::vector<std::string> undocked;
    const std::string layout = LayoutSafeToLoadNow(kLayout, &undocked);
    ImGui::LoadIniSettingsFromMemory(layout.c_str(), layout.size());

    EXPECT_EQ(undocked, std::vector<std::string>{"Identify Disk"});
    EXPECT_EQ(window->DockId, 0u);
    EXPECT_EQ(window->DockNode, nullptr);
    window = Frame(true); // and it keeps drawing
    EXPECT_EQ(window->DockNode, nullptr);
}

TEST_F(HeadlessImGui, AClosedWindowKeepsItsNodeAndBeginRebuildsIt)
{
    Frame(true);
    Frame(false);
    Frame(false);

    const std::string layout = LayoutSafeToLoadNow(kLayout);
    ImGui::LoadIniSettingsFromMemory(layout.c_str(), layout.size());

    ImGuiWindow* window = ImGui::FindWindowByName("Disk Identifier###Identify Disk");
    ASSERT_NE(window, nullptr);
    EXPECT_EQ(window->DockId, 0xAu);
    EXPECT_EQ(ImGui::DockBuilderGetNode(0xA), nullptr);

    // Opened again: Begin() makes node 0xA for it, as ImGui means a kept DockId to work.
    window = Frame(true);
    ASSERT_NE(window->DockNode, nullptr);
    EXPECT_EQ(window->DockNode->ID, 0xAu);
}
