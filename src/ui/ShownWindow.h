#pragma once

#include <imgui.h>

namespace adm::ui {

// Whether a view's window is on screen: begun this frame or the last, and drawn - open, and not
// a tab behind another or collapsed. A view that keeps something costly running for its window
// (the DMA record) keeps it on only while the window is shown.
//
// Shown goes false on its own when the view stops beginning the window (closed, its Draw()
// returning early), and a window opened again is not shown until Begin() has drawn it.
class ShownWindow
{
public:
    // ImGui::Begin(), noting what it said. End() is the caller's, whatever it returns.
    bool Begin(const char* name, bool* open, ImGuiWindowFlags flags = ImGuiWindowFlags_None)
    {
        m_drawn = ImGui::Begin(name, open, flags);
        m_frame = ImGui::GetFrameCount();
        return m_drawn;
    }

    bool IsShown() const { return m_drawn && m_frame >= ImGui::GetFrameCount() - 1; }

private:
    bool m_drawn = false;
    int m_frame = -1;
};

} // namespace adm::ui
