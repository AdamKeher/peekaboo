#pragma once

#include <imgui.h>

namespace adm::ui {

// A window whose data the loaded core doesn't give draws its real interface greyed, with the
// reason as a tooltip over the window, never a line of text in its place (a native core gives
// less than PuAE: the WinUAE migration's phase 1 item 12). Construct it inside the window's
// Begin()/End(), before the content: what is drawn while it lives is disabled. It ends at scope
// exit, so an early return stays balanced; a scope that would outlive the window's End() calls
// End() before it.
class CoreLacksScope
{
public:
    CoreLacksScope(bool lacking, const char* why) : m_lacking(lacking), m_why(why)
    {
        if (m_lacking)
            ImGui::BeginDisabled();
    }

    ~CoreLacksScope() { End(); }

    void End()
    {
        if (!m_lacking)
            return;
        m_lacking = false;
        ImGui::EndDisabled();
        if (ImGui::IsWindowHovered(ImGuiHoveredFlags_RootAndChildWindows))
            ImGui::SetTooltip("%s", m_why);
    }

    CoreLacksScope(const CoreLacksScope&) = delete;
    CoreLacksScope& operator=(const CoreLacksScope&) = delete;

private:
    bool m_lacking;
    const char* m_why;
};

} // namespace adm::ui
