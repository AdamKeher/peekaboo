#include "WaveformView.h"

#include <algorithm>
#include <filesystem>

#include <fmt/format.h>
#include <imgui.h>
#include <imgui_stdlib.h>

#include "../../core/FileDialogs.h"
#include "../../core/HexUtil.h"
#include "../../core/Logger.h"
#include "../IconsFontAwesome6.h"

namespace adm::ui {

void WaveformView::Draw()
{
    if (!m_isOpen)
        return;
    ImGuiWindowFlags flags = ImGuiWindowFlags_None;
    if (m_noFocusOnAppearing) {
        flags |= ImGuiWindowFlags_NoFocusOnAppearing;
        m_noFocusOnAppearing = false;
    }
    ImGui::SetNextWindowSize(ImVec2(520, 330), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin(ICON_FA_CLOCK " Waveform###Waveform", &m_isOpen, flags)) {
        ImGui::End();
        return;
    }

    const bool machine = m_emu && m_emu->IsGameLoaded();
    const core::WaveformStatus status = m_emu ? m_emu->GetWaveformStatus() : core::WaveformStatus{};
    const bool active =
        status.state == core::WaveState::Armed || status.state == core::WaveState::Recording;
    const float label = ImGui::GetFontSize() * 7.0f;
    const float field = ImGui::GetFontSize() * 10.0f;
    auto row = [&](const char* text) {
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(text);
        ImGui::SameLine(label);
        ImGui::SetNextItemWidth(field);
    };

    // The request: greyed while there is no machine or a capture is running.
    ImGui::BeginDisabled(!machine || active);
    row("Trigger");
    ImGui::Combo("##trigger", &m_trigger, "Now\0PC\0Beam\0");

    ImGui::BeginDisabled(m_trigger != static_cast<int>(core::WaveTrigger::Pc));
    row("PC");
    ImGui::InputText("##pc", &m_pc, ImGuiInputTextFlags_CharsUppercase);
    ImGui::EndDisabled();

    ImGui::BeginDisabled(m_trigger != static_cast<int>(core::WaveTrigger::Beam));
    row("Line");
    ImGui::InputInt("##line", &m_line);
    row("Colour clock");
    ImGui::InputInt("##hpos", &m_hpos);
    ImGui::EndDisabled();
    m_line = std::clamp(m_line, 0, 999);
    m_hpos = std::clamp(m_hpos, 0, 227);

    row("Frames");
    ImGui::InputInt("##frames", &m_frames);
    m_frames = std::clamp(m_frames, 0, static_cast<int>(core::kMaxWaveformFrames));
    row("Colour clocks");
    ImGui::InputInt("##clocks", &m_clocks, 1000, 10000);
    m_clocks = std::max(m_clocks, 0);

    row("File");
    ImGui::SetNextItemWidth(
        std::max(field, ImGui::GetContentRegionAvail().x - ImGui::GetFrameHeight() * 2.0f));
    ImGui::InputText("##path", &m_path);
    ImGui::SameLine();
    if (ImGui::Button(ICON_FA_FOLDER_OPEN "##browse"))
        Browse();
    ImGui::EndDisabled();

    ImGui::Spacing();
    ImGui::BeginDisabled(!machine || active || m_path.empty() || (!m_frames && !m_clocks));
    if (ImGui::Button(ICON_FA_PLAY " Start"))
        Start();
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(!active);
    if (ImGui::Button(ICON_FA_STOP " Stop") && m_emu)
        m_emu->StopWaveform();
    ImGui::EndDisabled();

    ImGui::Separator();
    if (!m_message.empty())
        ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.4f, 1.0f), "%s", m_message.c_str());
    for (const auto& line : core::DescribeWaveformStatus(status))
        ImGui::TextWrapped("%s", line.c_str());
    ImGui::End();
}

void WaveformView::Browse()
{
    nfdchar_t* outPath = nullptr;
    nfdfilteritem_t filters[1] = {{"Value change dump", "vcd"}};
    const nfdresult_t result = core::NfdSaveDialog(&outPath, filters, 1, nullptr, "waveform.vcd");
    // The dialog blocks and can miss key-up events.
    ImGui::GetIO().ClearInputKeys();
    if (result == NFD_OKAY && outPath) {
        m_path = outPath;
        NFD_FreePath(outPath);
        if (std::filesystem::path(m_path).extension().empty())
            m_path += ".vcd";
    } else if (result == NFD_ERROR) {
        core::Logger::Error("NFD Error: {}", core::NfdError());
    }
}

void WaveformView::Start()
{
    m_message.clear();
    core::WaveformOptions o;
    o.path = m_path;
    o.trigger = static_cast<core::WaveTrigger>(m_trigger);
    if (o.trigger == core::WaveTrigger::Pc) {
        const auto pc = core::ParseHexAddress(m_pc);
        if (!pc) {
            m_message = "PC: a hex address, such as $FC00D2";
            return;
        }
        o.pc = *pc;
    }
    o.line = m_line;
    o.hpos = m_hpos;
    o.frames = static_cast<uint64_t>(m_frames);
    o.clocks = static_cast<uint64_t>(m_clocks);
    std::string error;
    if (!m_emu->StartWaveform(o, error))
        m_message = error;
}

} // namespace adm::ui
