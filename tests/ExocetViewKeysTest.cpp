#include <gtest/gtest.h>

#include <imgui.h>

#include "../src/ui/views/ExocetView.h"

using adm::ui::ExocetView;

// The Exocet Grid's keyboard stamp (APP-15): MainLayout draws before the views, so it reads the
// stamp the grid took the frame before, and leaves the grid's Ctrl+S, Ctrl+(Shift+)1-9 and Del to
// it while it holds. Headless ImGui, as OrphanDockIdsTest has it.

namespace {

class ExocetGridKeyboard : public ::testing::Test
{
protected:
    void SetUp() override
    {
        m_ctx = ImGui::CreateContext();
        ImGuiIO& io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
        io.DisplaySize = ImVec2(1280, 720);
        io.DeltaTime = 1.0f / 60.0f;
        io.Fonts->AddFontDefault();
        // The windows made, and a stamp an earlier test left - of a context further on - run
        // out; then the other window has the focus.
        do
            Frame(Focus::None, false);
        while (ExocetView::HasKeyboard() && ImGui::GetFrameCount() < 1000);
        Frame(Focus::Other, false);
        ASSERT_FALSE(ExocetView::HasKeyboard());
    }
    void TearDown() override { ImGui::DestroyContext(m_ctx); }

    enum class Focus { None, Grid, GridChild, Other };

    // One frame: another window, then the grid, as the Exocet view draws it - its cells in a
    // child window, TakeKeyboard at the end. @p focus is the window given the focus this frame.
    // Returns TakeKeyboard's answer; @p heldBefore, HasKeyboard as MainLayout saw it.
    bool Frame(Focus focus, bool keys, bool* heldBefore = nullptr)
    {
        ImGui::NewFrame();
        if (heldBefore)
            *heldBefore = ExocetView::HasKeyboard();
        if (focus == Focus::Other)
            ImGui::SetNextWindowFocus();
        ImGui::Begin("Other");
        ImGui::End();
        if (focus == Focus::Grid)
            ImGui::SetNextWindowFocus();
        ImGui::Begin("Exocet Grid###Exocet");
        if (focus == Focus::GridChild)
            ImGui::SetNextWindowFocus();
        ImGui::BeginChild("##grid_area", ImVec2(0, 100));
        ImGui::EndChild();
        const bool focused = ExocetView::TakeKeyboard(keys);
        ImGui::End();
        ImGui::EndFrame();
        return focused;
    }

    ImGuiContext* m_ctx = nullptr;
};

} // namespace

TEST_F(ExocetGridKeyboard, TheFocusedGridHoldsTheKeyboardIntoTheNextFrame)
{
    EXPECT_TRUE(Frame(Focus::Grid, true));
    bool held = false;
    EXPECT_TRUE(Frame(Focus::None, true, &held));
    EXPECT_TRUE(held); // what MainLayout sees, before the grid draws again
    EXPECT_TRUE(ExocetView::HasKeyboard());
}

TEST_F(ExocetGridKeyboard, TheGridsCellsAreTheGrid)
{
    EXPECT_TRUE(Frame(Focus::GridChild, true));
    bool held = false;
    Frame(Focus::None, true, &held);
    EXPECT_TRUE(held);
}

TEST_F(ExocetGridKeyboard, TheGridLosingTheFocusLetsTheKeyboardGo)
{
    Frame(Focus::Grid, true);
    bool held = false;
    EXPECT_FALSE(Frame(Focus::Other, true, &held));
    EXPECT_TRUE(held); // the press the frame the focus moves is still the grid's
    Frame(Focus::None, true, &held);
    EXPECT_FALSE(held);
    EXPECT_FALSE(ExocetView::HasKeyboard());
}

TEST_F(ExocetGridKeyboard, TheOtherWindowFocusedLeavesTheKeyboard)
{
    EXPECT_FALSE(Frame(Focus::None, true));
    bool held = true;
    Frame(Focus::None, true, &held);
    EXPECT_FALSE(held);
}

TEST_F(ExocetGridKeyboard, AGridWithNoPackToKeyLeavesTheKeyboard)
{
    // focused, but its keys edit nothing: MainLayout keeps Ctrl+S and the rest
    EXPECT_TRUE(Frame(Focus::Grid, false));
    bool held = true;
    Frame(Focus::None, false, &held);
    EXPECT_FALSE(held);
}

TEST_F(ExocetGridKeyboard, AClosedGridLetsTheKeyboardGo)
{
    Frame(Focus::Grid, true);
    // the window not drawn: nothing takes the keyboard
    for (int i = 0; i < 2; ++i) {
        ImGui::NewFrame();
        ImGui::EndFrame();
    }
    EXPECT_FALSE(ExocetView::HasKeyboard());
}
