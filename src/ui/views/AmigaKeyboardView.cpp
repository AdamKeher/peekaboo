#include "AmigaKeyboardView.h"

#include <algorithm>
#include <string_view>

#include <imgui.h>

#include "../../core/AmigaEmulator.h"
#include "../../core/AmigaKeyboardLayout.h"

namespace adm::ui {

void AmigaKeyboardView::Press(AmigaEmulator* emu, int code)
{
    if (emu)
        emu->SendKeyEvent(true, static_cast<AmigaEmulator::RetroKey>(code));
}

void AmigaKeyboardView::Release(AmigaEmulator* emu, int code)
{
    if (emu)
        emu->SendKeyEvent(false, static_cast<AmigaEmulator::RetroKey>(code));
}

void AmigaKeyboardView::ReleaseAll(AmigaEmulator* emu)
{
    if (m_momentary >= 0)
        Release(emu, m_momentary);
    m_momentary = -1;
    for (int code : m_latched)
        Release(emu, code);
    m_latched.clear();
}

void AmigaKeyboardView::Draw()
{
    AmigaEmulator* emu = getEmulator ? getEmulator() : nullptr;
    const bool usable = emu && emu->IsGameLoaded();
    // Nothing may stay held down once the window or the machine goes away.
    if ((!m_isOpen || !usable) && (m_momentary >= 0 || !m_latched.empty()))
        ReleaseAll(m_wasUsable ? emu : nullptr);
    m_wasUsable = usable;
    if (!m_isOpen)
        return;

    ImGui::SetNextWindowSize(ImVec2(ImGui::GetFontSize() * 46, ImGui::GetFontSize() * 15),
                             ImGuiCond_FirstUseEver);
    if (!ImGui::Begin("Amiga Keyboard", &m_isOpen)) {
        ImGui::End();
        return;
    }

    ImGui::BeginDisabled(!usable);
    const ImVec2 avail = ImGui::GetContentRegionAvail();
    // One key unit: as large as fits, never so small the labels cannot be read.
    const float unit =
        std::max(ImGui::GetFontSize() * 1.6f, std::min(avail.x / core::kAmigaKeyboardWidth,
                                                       avail.y / core::kAmigaKeyboardHeight));
    const float gap = std::max(2.0f, unit * 0.08f);
    const ImVec2 origin = ImGui::GetCursorPos();

    const ImU32 heldColor = ImGui::GetColorU32(ImGuiCol_ButtonActive);
    int pressed = -1;
    bool released = false;
    for (const auto& cap : core::AmigaKeyboardLayout()) {
        ImGui::SetCursorPos(ImVec2(origin.x + cap.x * unit, origin.y + cap.y * unit));
        const bool lit = m_latched.count(cap.code) || (usable && emu->IsKeyHeld(cap.code));
        if (lit)
            ImGui::PushStyleColor(ImGuiCol_Button, heldColor);
        ImGui::PushID(&cap);
        // A label wider than its key ("Return", the cursor keys) is drawn smaller, not clipped.
        const ImVec2 size(cap.w * unit - gap, cap.h * unit - gap);
        const float room = size.x - ImGui::GetStyle().FramePadding.x * 2.0f;
        const float textW = ImGui::CalcTextSize(cap.label).x;
        const bool shrink = textW > room && room > 0.0f;
        if (shrink)
            ImGui::PushFont(nullptr,
                            ImGui::GetStyle().FontSizeBase * std::max(0.55f, room / textW));
        ImGui::Button(cap.label, size);
        if (shrink)
            ImGui::PopFont();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal) &&
            std::string_view(cap.label) != cap.name)
            ImGui::SetTooltip("%s", cap.name);
        if (cap.modifier) {
            if (ImGui::IsItemClicked(ImGuiMouseButton_Left)) {
                if (m_latched.erase(cap.code)) {
                    Release(emu, cap.code);
                } else {
                    m_latched.insert(cap.code);
                    Press(emu, cap.code);
                }
            }
        } else {
            if (ImGui::IsItemActivated())
                pressed = cap.code;
            if (ImGui::IsItemDeactivated() && m_momentary == cap.code)
                released = true;
        }
        ImGui::PopID();
        if (lit)
            ImGui::PopStyleColor();
    }
    if (pressed >= 0 && usable) {
        if (m_momentary >= 0)
            Release(emu, m_momentary);
        m_momentary = pressed;
        Press(emu, pressed);
    }
    if (released && usable) {
        Release(emu, m_momentary);
        m_momentary = -1;
        // A latched modifier applies to one key, as a sticky key does.
        for (int code : m_latched)
            Release(emu, code);
        m_latched.clear();
    }
    // Keep the window's content size what the keys took, so it scrolls rather than clips.
    ImGui::SetCursorPos(ImVec2(origin.x, origin.y + core::kAmigaKeyboardHeight * unit));
    ImGui::Dummy(ImVec2(core::kAmigaKeyboardWidth * unit, 0));
    ImGui::EndDisabled();
    ImGui::End();
}

} // namespace adm::ui
