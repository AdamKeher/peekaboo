#include "DebuggerBitplanesView.h"
#include <imgui.h>
#include <algorithm>
#include "../../core/UserPreferences.h"
#include "../IconsFontAwesome6.h"
#include "BitplaneDisplayView.h"
#include "BitplanesView.h"
#include "EmulatorView.h"
#include "TurboSuppressedPlaceholder.h"

namespace adm::ui {

DebuggerBitplanesView::DebuggerBitplanesView(EmulatorView* emulatorView)
    : m_emulatorView(emulatorView),
      m_displayView(std::make_unique<BitplaneDisplayView>(emulatorView)),
      m_bitplanesView(std::make_unique<BitplanesView>(emulatorView))
{
}

DebuggerBitplanesView::~DebuggerBitplanesView() = default;

void DebuggerBitplanesView::Clear()
{
    m_displayView->Clear();
    m_bitplanesView->Clear();
}

void DebuggerBitplanesView::SetOnJumpToMemory(std::function<void(uint32_t)> cb)
{
    m_displayView->SetOnJumpToMemory(cb);
    m_bitplanesView->SetOnJumpToMemory(std::move(cb));
}

void DebuggerBitplanesView::SetAddressContext(const AddressActionContext* ctx)
{
    m_displayView->SetAddressContext(ctx);
    m_bitplanesView->SetAddressContext(ctx);
}

void DebuggerBitplanesView::SetUserPreferences(core::UserPreferences* preferences)
{
    m_userPreferences = preferences;
    m_displayView->SetUserPreferences(preferences);
    m_bitplanesView->SetUserPreferences(preferences);
    if (m_userPreferences) {
        m_tab = std::clamp(m_userPreferences->Get().bitplaneDisplay.tab, kTabDisplay, kTabDecoder);
        m_selectTab = true;
    }
}

core::BitplaneLayout DebuggerBitplanesView::GetBitplaneLayout()
{
    return m_bitplanesView->GetBitplaneLayout();
}

void DebuggerBitplanesView::SetActiveBlit(const core::BlitRecord* rec)
{
    m_bitplanesView->SetActiveBlit(rec);
}

void DebuggerBitplanesView::Restore(bool open)
{
    m_open = open;
    m_noFocus = open;
}

void DebuggerBitplanesView::Draw()
{
    // The Display tab's index capture stays on while the window is on screen, whichever tab
    // shows, so going back to it doesn't wait for a frame.
    bool shown = false;

    if (m_open) {
        ImGui::SetNextWindowSize(ImVec2(900, 540), ImGuiCond_FirstUseEver);

        ImGuiWindowFlags flags = 0;
        if (m_noFocus) {
            flags |= ImGuiWindowFlags_NoFocusOnAppearing;
            m_noFocus = false;
        }

        if (ImGui::Begin(ICON_FA_LAYER_GROUP " Bitplanes###Bitplanes##debugger", &m_open, flags)) {
            if (m_turboSuppressed) {
                DrawTurboSuppressedPlaceholder();
            } else if (ImGui::BeginTabBar("##bitplanetabs")) {
                shown = true;
                const int tabBefore = m_tab;
                const auto selectIf = [&](int tab) {
                    return m_selectTab && m_tab == tab ? ImGuiTabItemFlags_SetSelected : 0;
                };
                if (ImGui::BeginTabItem("Display", nullptr, selectIf(kTabDisplay))) {
                    m_tab = kTabDisplay;
                    m_displayView->Draw();
                    ImGui::EndTabItem();
                }
                if (ImGui::BeginTabItem("Decoder", nullptr, selectIf(kTabDecoder))) {
                    m_tab = kTabDecoder;
                    m_bitplanesView->Draw();
                    ImGui::EndTabItem();
                }
                ImGui::EndTabBar();
                m_selectTab = false;

                if (m_tab != tabBefore && m_userPreferences) {
                    auto prefs = m_userPreferences->Get().bitplaneDisplay;
                    prefs.tab = m_tab;
                    m_userPreferences->SetBitplaneDisplaySettings(prefs);
                }
            }
        }
        ImGui::End();
    }

    if (shown)
        m_displayView->HoldCapture();
    else
        m_displayView->ReleaseCapture();
}

} // namespace adm::ui
