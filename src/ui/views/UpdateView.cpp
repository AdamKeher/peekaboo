#include "UpdateView.h"

#include <imgui.h>

#include <string>

#include "../../core/Constants.h"
#include "../HelpLinks.h"

namespace adm::ui {

using State = core::UpdateChecker::State;

void UpdateView::Open()
{
    m_isOpen = true;
    m_openRequested = true;
    m_checker.Start(std::string(core::constants::AppVersion));
}

void UpdateView::Draw()
{
    if (!m_isOpen)
        return;

    if (m_openRequested) {
        ImGui::OpenPopup("Check for Updates");
        m_openRequested = false;
    }

    const ImVec2 center = ImGui::GetMainViewport()->GetCenter();
    ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    if (!ImGui::BeginPopupModal("Check for Updates", &m_isOpen,
                                ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoResize))
        return;

    const auto result = m_checker.GetResult();
    const std::string current(core::constants::AppVersion);

    ImGui::Text("This version: %s", current.c_str());
    ImGui::Spacing();

    switch (result.state) {
        case State::Idle:
        case State::Checking:
            ImGui::TextUnformatted("Checking GitHub for the latest release...");
            break;
        case State::UpToDate:
            ImGui::Text("PEEKaboo is up to date. The latest release is %s.",
                        result.latestVersion.c_str());
            break;
        case State::UpdateAvailable:
            ImGui::Text("PEEKaboo %s is available.", result.latestVersion.c_str());
            ImGui::TextDisabled("Download the zip for your system from the release page.");
            break;
        case State::Failed:
            ImGui::TextUnformatted("Could not check for updates.");
            ImGui::TextDisabled("%s", result.error.c_str());
            break;
    }

    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();

    if (result.state == State::UpdateAvailable) {
        if (ImGui::Button("Open Release Page", ImVec2(160, 0))) {
            OpenHelpUrl(result.releaseUrl);
            m_isOpen = false;
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
    } else if (result.state == State::Failed) {
        if (ImGui::Button("Open Releases", ImVec2(160, 0))) {
            OpenHelpUrl(kReleasesUrl);
            m_isOpen = false;
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
    }
    if (ImGui::Button("Close", ImVec2(120, 0))) {
        m_isOpen = false;
        ImGui::CloseCurrentPopup();
    }

    ImGui::EndPopup();
}

} // namespace adm::ui
