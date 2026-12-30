#include "RipScanView.h"

#include <fmt/format.h>
#include <imgui.h>
#include <imgui_internal.h>
#include <imgui_stdlib.h>

#include <algorithm>
#include <cstdlib>

#include "../../core/ArCommandInterpreter.h"
#include "../IconsFontAwesome6.h"
#include "../TableLayout.h"

namespace adm::ui {

namespace {

const char* SourceName(RipScanView::Source source)
{
    switch (source) {
        case RipScanView::Source::Image:
            return "image";
        case RipScanView::Source::Memory:
            return "memory";
        case RipScanView::Source::File:
            return "file";
    }
    return "";
}

std::string Offset(RipScanView::Source source, uint32_t base, uint32_t offset)
{
    if (source == RipScanView::Source::Memory)
        return fmt::format("${:06X}", base + offset);
    return fmt::format("{}", offset);
}

} // namespace

void RipScanView::SetTools(bool prowiz, bool xfd, const std::string& problem)
{
    m_prowiz = prowiz;
    m_xfd = xfd;
    m_toolProblem = problem;
}

void RipScanView::SetChipRange(uint32_t start, uint32_t end)
{
    m_chipStart = start;
    m_chipEnd = end;
}

void RipScanView::SetSourcesAvailable(bool image, bool memory)
{
    m_imageAvailable = image;
    m_memoryAvailable = memory;
}

void RipScanView::ScanStarted(Source source, const std::string& what)
{
    m_scanning = true;
    m_resultSource = source;
    m_resultWhat = what;
    m_findings.clear();
    m_error.clear();
    m_selected = -1;
    m_isOpen = true;
}

void RipScanView::ScanFinished(Source source, const std::string& what, uint32_t base,
                               std::vector<core::RipFinding> findings, const std::string& error)
{
    m_scanning = false;
    m_resultSource = source;
    m_resultWhat = what;
    m_resultBase = base;
    m_findings = std::move(findings);
    m_error = error;
    m_selected = m_findings.empty() ? -1 : 0;
}

const core::RipFile* RipScanView::PlayableFile(const core::RipFinding& finding) const
{
    if (finding.kind != "music")
        return nullptr;
    // the ProTracker conversion of a packed module plays everywhere; the rip itself otherwise
    if (const auto* converted = finding.File("converted"); converted && !converted->data.empty())
        return converted;
    if (const auto* rip = finding.File("rip"); rip && !rip->data.empty())
        return rip;
    return nullptr;
}

void RipScanView::Draw()
{
    if (!m_isOpen)
        return;
    ImGui::SetNextWindowSize(ImVec2(620, 560), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin(ICON_FA_VOLUME_HIGH " Music & Packers###Music & Packers", &m_isOpen)) {
        ImGui::End();
        return;
    }

    // --- the scan form ------------------------------------------------------------------
    ImGui::BeginDisabled(!m_prowiz || m_scanning);
    const char* sources[] = {"Disk image", "Chip RAM", "Memory range"};
    ImGui::SetNextItemWidth(160.0f * ImGui::GetFontSize() / 13.0f);
    ImGui::Combo("##source", &m_sourceIndex, sources, IM_ARRAYSIZE(sources));
    ImGui::SameLine();
    if (m_sourceIndex == 2) {
        ImGui::SetNextItemWidth(ImGui::CalcTextSize("$00000000").x + 16.0f);
        ImGui::InputText("##start", &m_rangeStart);
        ImGui::SameLine();
        ImGui::TextUnformatted("-");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(ImGui::CalcTextSize("$00000000").x + 16.0f);
        ImGui::InputText("##end", &m_rangeEnd);
        ImGui::SameLine();
    }
    ImGui::Checkbox("Music", &m_music);
    ImGui::SameLine();
    ImGui::Checkbox("Data", &m_data);
    ImGui::SameLine();
    const bool sourceReady = m_sourceIndex == 0 ? m_imageAvailable : m_memoryAvailable;
    ImGui::BeginDisabled(!sourceReady || (!m_music && !m_data));
    if (ImGui::Button(ICON_FA_MAGNIFYING_GLASS " Scan")) {
        ScanRequest req;
        req.music = m_music;
        req.data = m_data;
        m_formError.clear();
        if (m_sourceIndex == 0) {
            req.source = Source::Image;
        } else if (m_sourceIndex == 1) {
            req.source = Source::Memory;
            req.start = m_chipStart;
            req.end = m_chipEnd;
        } else {
            req.source = Source::Memory;
            auto start = core::ArCommandInterpreter::ParseNumber(m_rangeStart);
            auto end = core::ArCommandInterpreter::ParseNumber(m_rangeEnd);
            if (!start || !end || *end <= *start)
                m_formError = "The range needs a start below its end";
            else if (*end - *start > kMaxMemoryBytes)
                m_formError = fmt::format("The range is at most {} MB", kMaxMemoryBytes >> 20);
            else {
                req.start = *start;
                req.end = *end;
            }
        }
        if (m_formError.empty() && m_callbacks.scan)
            m_callbacks.scan(req);
    }
    ImGui::EndDisabled();
    ImGui::EndDisabled();

    if (!m_prowiz)
        ImGui::TextDisabled("%s",
                            m_toolProblem.empty() ? "prowiz was not found" : m_toolProblem.c_str());
    else if (!m_formError.empty())
        ImGui::TextColored(ImVec4(1.0f, 0.5f, 0.4f, 1.0f), "%s", m_formError.c_str());
    else if (m_scanning)
        ImGui::TextDisabled("Scanning %s...", m_resultWhat.c_str());
    else if (!m_error.empty())
        ImGui::TextColored(ImVec4(1.0f, 0.5f, 0.4f, 1.0f), "%s", m_error.c_str());
    else if (!m_resultWhat.empty())
        ImGui::TextDisabled("%zu found in %s", m_findings.size(), m_resultWhat.c_str());
    else
        ImGui::TextDisabled("Nothing scanned yet");

    ImGui::Separator();
    DrawFindings();
    ImGui::Separator();
    DrawDetails();
    ImGui::End();
}

void RipScanView::DrawFindings()
{
    const float detailsHeight = ImGui::GetTextLineHeightWithSpacing() * 9.0f;
    const float listHeight = std::max(ImGui::GetContentRegionAvail().y - detailsHeight,
                                      ImGui::GetTextLineHeightWithSpacing() * 4.0f);
    if (!ImGui::BeginTableEx("Findings", StableTableId("adm.RipScanView.Findings"), 5,
                             ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                                 ImGuiTableFlags_ScrollY | ImGuiTableFlags_NoBordersInBody |
                                 kAdjustableColumns,
                             ImVec2(0.0f, listHeight)))
        return;
    ImGui::TableSetupScrollFreeze(0, 1);
    ImGui::TableSetupColumn("Offset", ImGuiTableColumnFlags_WidthFixed, 90.0f);
    ImGui::TableSetupColumn("Size", ImGuiTableColumnFlags_WidthFixed, 70.0f);
    ImGui::TableSetupColumn("Format", ImGuiTableColumnFlags_WidthStretch);
    ImGui::TableSetupColumn("Kind", ImGuiTableColumnFlags_WidthFixed, 50.0f);
    ImGui::TableSetupColumn("Status", ImGuiTableColumnFlags_WidthFixed, 80.0f);
    ImGui::TableHeadersRow();

    for (int i = 0; i < static_cast<int>(m_findings.size()); ++i) {
        const auto& f = m_findings[static_cast<size_t>(i)];
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::PushID(i);
        const auto offset = Offset(m_resultSource, m_resultBase, f.offset);
        if (ImGui::Selectable(offset.c_str(), m_selected == i,
                              ImGuiSelectableFlags_SpanAllColumns |
                                  ImGuiSelectableFlags_AllowDoubleClick)) {
            m_selected = i;
            if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left) && m_callbacks.play) {
                if (const auto* file = PlayableFile(f))
                    m_callbacks.play(file->data, file->name);
            }
        }
        ImGui::PopID();
        ImGui::TableNextColumn();
        ImGui::Text("%u", f.size);
        ImGui::TableNextColumn();
        ImGui::TextUnformatted(f.format.c_str());
        ImGui::TableNextColumn();
        ImGui::TextUnformatted(f.kind.c_str());
        ImGui::TableNextColumn();
        if (f.status == "saved")
            ImGui::TextUnformatted("ok");
        else
            ImGui::TextDisabled("%s", f.status.c_str());
    }
    ImGui::EndTable();
}

void RipScanView::DrawDetails()
{
    const core::RipFinding* f =
        (m_selected >= 0 && m_selected < static_cast<int>(m_findings.size()))
            ? &m_findings[static_cast<size_t>(m_selected)]
            : nullptr;
    // the same controls with nothing selected, greyed
    ImGui::BeginDisabled(f == nullptr);
    ImGui::TextUnformatted(f ? f->format.c_str() : "No finding selected");
    if (f) {
        ImGui::TextDisabled("%s at %s, %u bytes%s%s", SourceName(m_resultSource),
                            Offset(m_resultSource, m_resultBase, f->offset).c_str(), f->size,
                            f->missing ? fmt::format(", {} bytes missing", f->missing).c_str() : "",
                            f->headerRebuilt ? ", header rebuilt" : "");
    } else {
        ImGui::TextDisabled("-");
    }

    const auto* playable = f ? PlayableFile(*f) : nullptr;
    ImGui::BeginDisabled(!playable);
    if (ImGui::Button(ICON_FA_PLAY " Play") && playable && m_callbacks.play)
        m_callbacks.play(playable->data, playable->name);
    ImGui::EndDisabled();
    ImGui::SameLine();
    // a file has no offset anyone can go to; an image or memory scan does
    ImGui::BeginDisabled(!f || m_resultSource == Source::File);
    if (ImGui::Button(ICON_FA_EYE " Show") && f && m_callbacks.show)
        m_callbacks.show(m_resultSource,
                         m_resultSource == Source::Memory ? m_resultBase + f->offset : f->offset,
                         f->size);
    ImGui::EndDisabled();
    ImGui::SameLine();
    const core::RipFile* rip = f ? f->File("rip") : nullptr;
    ImGui::BeginDisabled(!f || f->kind != "data" || !m_xfd || !rip || rip->data.empty());
    if (ImGui::Button(ICON_FA_EXPAND " Decrunch...") && rip && m_callbacks.decrunch)
        m_callbacks.decrunch(rip->data, rip->name);
    ImGui::EndDisabled();

    if (ImGui::BeginTable("Files", 3,
                          ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY,
                          ImVec2(0.0f, ImGui::GetContentRegionAvail().y))) {
        ImGui::TableSetupColumn("File", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("Size", ImGuiTableColumnFlags_WidthFixed, 70.0f);
        ImGui::TableSetupColumn("##save", ImGuiTableColumnFlags_WidthFixed, 70.0f);
        ImGui::TableHeadersRow();
        if (f) {
            for (size_t i = 0; i < f->files.size(); ++i) {
                const auto& file = f->files[i];
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::Text("%s  (%s)", file.name.c_str(), file.role.c_str());
                ImGui::TableNextColumn();
                ImGui::Text("%u", file.size);
                ImGui::TableNextColumn();
                ImGui::PushID(static_cast<int>(i));
                ImGui::BeginDisabled(file.data.empty());
                if (ImGui::SmallButton("Save...") && m_callbacks.save)
                    m_callbacks.save(file.data, file.name);
                ImGui::EndDisabled();
                ImGui::PopID();
            }
        }
        ImGui::EndTable();
    }
    ImGui::EndDisabled();
}

} // namespace adm::ui
