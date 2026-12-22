#include "CdTraceView.h"
#include "../../core/CoreWords.h"

#include <algorithm>
#include <vector>

#include <fmt/format.h>
#include <imgui.h>

#include "../../core/WaveformTypes.h"
#include "../FontRoles.h"
#include "../IconsFontAwesome6.h"

namespace adm::ui {

namespace {

constexpr const char* kStageLabels[4] = {"Accepted", "Executed", "Replied", "First sector"};

// "+1.234 ms" from acceptance; "-" when the stage was not reached.
std::string Since(const core::CdTraceRecord& r, int stage, double hz)
{
    const auto& from = r.t[core::kCdAccepted];
    const auto& at = r.t[stage];
    if (!from.Set() || !at.Set() || at.cck < from.cck)
        return "-";
    return fmt::format("+{:.3f} ms", core::CdTraceMicros(at.cck - from.cck, hz) / 1000.0);
}

const core::CdTraceStamp& FirstStamp(const core::CdTraceRecord& r)
{
    return (r.flags & core::kCdTraceUnsolicited) ? r.t[core::kCdReplied] : r.t[core::kCdAccepted];
}

} // namespace

void CdTraceView::Draw()
{
    if (!m_isOpen)
        return;
    ImGuiWindowFlags flags = ImGuiWindowFlags_None;
    if (m_noFocusOnAppearing) {
        flags |= ImGuiWindowFlags_NoFocusOnAppearing;
        m_noFocusOnAppearing = false;
    }
    ImGui::SetNextWindowSize(ImVec2(640, 460), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin(ICON_FA_COMPACT_DISC " CD Trace###CdTrace", &m_isOpen, flags)) {
        ImGui::End();
        return;
    }

    const bool supported = m_emu && m_emu->HasCdTrace();
    const bool usable = supported && m_emu->IsGameLoaded();
    const std::vector<core::CdTraceRecord> trace =
        usable ? m_emu->GetCdTrace() : std::vector<core::CdTraceRecord>{};
    const double hz = usable ? m_emu->ColourClockHz() : core::kCckHzPal;

    ImGui::BeginDisabled(!usable);
    if (ImGui::Button(ICON_FA_TRASH " Clear")) {
        m_emu->ClearCdTrace();
        m_selSeq = 0;
    }
    ImGui::SameLine();
    ImGui::Checkbox("Follow", &m_follow);
    DrawTable(trace, hz);
    ImGui::EndDisabled();

    ImGui::Separator();
    const auto sel = std::find_if(trace.begin(), trace.end(), [this](const core::CdTraceRecord& r) {
        return r.seq == m_selSeq;
    });
    if (sel != trace.end())
        DrawDetails(*sel, hz);
    else if (m_emu && m_emu->IsGameLoaded() && !supported)
        ImGui::TextWrapped(
            "%s", adm::core::CoreWords("The loaded core has no CD trace (PuAE 1.132.0 or later).")
                      .c_str());
    else if (usable && trace.empty())
        ImGui::TextWrapped("No CD commands yet. A CD32 sends them once its Kickstart starts the "
                           "drive; CDTV commands are not traced.");
    ImGui::End();
}

void CdTraceView::DrawTable(const std::vector<core::CdTraceRecord>& trace, double hz)
{
    const float high = ImGui::GetTextLineHeightWithSpacing() * 12.0f;
    constexpr ImGuiTableFlags kFlags = ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV |
                                       ImGuiTableFlags_ScrollY | ImGuiTableFlags_Resizable;
    if (!ImGui::BeginTable("##cdtrace", 8, kFlags, ImVec2(0.0f, high)))
        return;
    ImGui::TableSetupScrollFreeze(0, 1);
    ImGui::TableSetupColumn("Seq", ImGuiTableColumnFlags_WidthFixed);
    ImGui::TableSetupColumn("Command", ImGuiTableColumnFlags_WidthFixed);
    ImGui::TableSetupColumn("Frame", ImGuiTableColumnFlags_WidthFixed);
    ImGui::TableSetupColumn("Beam", ImGuiTableColumnFlags_WidthFixed);
    ImGui::TableSetupColumn("Executed", ImGuiTableColumnFlags_WidthFixed);
    ImGui::TableSetupColumn("Replied", ImGuiTableColumnFlags_WidthFixed);
    ImGui::TableSetupColumn("First sector", ImGuiTableColumnFlags_WidthFixed);
    ImGui::TableSetupColumn("Units", ImGuiTableColumnFlags_WidthStretch);
    ImGui::TableHeadersRow();
    PushFontRole(FontRole::Code);
    for (const auto& r : trace) {
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        const std::string id = fmt::format("{}##cd{}", r.seq, r.seq);
        if (ImGui::Selectable(id.c_str(), r.seq == m_selSeq, ImGuiSelectableFlags_SpanAllColumns))
            m_selSeq = r.seq;
        ImGui::TableNextColumn();
        ImGui::TextUnformatted(core::CdTraceName(r).c_str());
        const auto& at = FirstStamp(r);
        ImGui::TableNextColumn();
        ImGui::Text("%u", at.frame);
        ImGui::TableNextColumn();
        ImGui::Text("%3u,%3u", at.vpos, at.hpos);
        for (int s = core::kCdExecuted; s <= core::kCdFirstUnit; ++s) {
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(Since(r, s, hz).c_str());
        }
        ImGui::TableNextColumn();
        if (r.flags & (core::kCdTraceDataRead | core::kCdTraceToc))
            ImGui::Text("%u %s", r.units, (r.flags & core::kCdTraceToc) ? "toc" : "sectors");
    }
    PopFontRole();
    if (m_follow && !trace.empty() && ImGui::GetScrollY() < ImGui::GetScrollMaxY())
        ImGui::SetScrollHereY(1.0f);
    ImGui::EndTable();
}

void CdTraceView::DrawDetails(const core::CdTraceRecord& r, double hz)
{
    ImGui::Text("%s, seq %u", core::CdTraceName(r).c_str(), r.seq);
    PushFontRole(FontRole::Code);
    if (!(r.flags & core::kCdTraceUnsolicited))
        ImGui::Text("Sent:   %s", core::CdTraceBytes(r.bytes, r.len).c_str());
    if (r.replyLen)
        ImGui::Text("Reply:  %s", core::CdTraceBytes(r.reply, r.replyLen).c_str());
    for (int s = 0; s < 4; ++s) {
        const auto& t = r.t[s];
        if (!t.Set())
            continue;
        ImGui::Text("%-13s frame %u, beam %3u,%3u, cck %llu  %s", kStageLabels[s], t.frame, t.vpos,
                    t.hpos, static_cast<unsigned long long>(t.cck),
                    s == core::kCdAccepted ? "" : Since(r, s, hz).c_str());
    }
    PopFontRole();
    if (r.flags & core::kCdTraceChecksum)
        ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.4f, 1.0f), "The checksum did not add up.");
    if (r.flags & core::kCdTraceUnknown)
        ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.4f, 1.0f), "A command the drive does not know.");
}

} // namespace adm::ui
