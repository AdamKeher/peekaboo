#include "CpuWaitsView.h"

#include <imgui.h>
#include <algorithm>

#include "../../core/BreakpointModel.h"
#include "../../core/CoreWords.h"
#include "../DmaBar.h"
#include "../DmaColors.h"
#include "../HyperlinkText.h"
#include "../IconsFontAwesome6.h"
#include "TurboSuppressedPlaceholder.h"

namespace adm::ui {

CpuWaitsView::CpuWaitsView(adm::AmigaEmulator* emu) : m_emu(emu) {}

void CpuWaitsView::Refresh(bool on)
{
    const uint64_t run = m_emu->GetRunCount();
    if (run == m_lastRun && (on || !m_report))
        return;
    m_lastRun = run;
    m_report.reset();
    m_text.clear();
    if (on && m_emu->IsGameLoaded())
        m_report = m_emu->GetCpuWaits(m_emu->IsPartialFrame(), kTopPcs);
    if (!m_report)
        return;
    for (const auto& p : m_report->topPcs) {
        char mnemo[128] = {0};
        char hex[64] = {0};
        uint32_t next = 0;
        std::string text;
        if (m_emu->Disassemble(p.pc, mnemo, sizeof(mnemo), hex, sizeof(hex), next)) {
            text = mnemo;
            const size_t s = text.find_first_not_of(' ');
            text = s == std::string::npos ? std::string() : text.substr(s);
        }
        m_text.push_back(std::move(text));
    }
}

void CpuWaitsView::Draw()
{
    if (!m_isOpen)
        return;

    ImGuiWindowFlags flags = ImGuiWindowFlags_None;
    if (m_noFocusOnAppearing) {
        flags |= ImGuiWindowFlags_NoFocusOnAppearing;
        m_noFocusOnAppearing = false;
    }

    ImGui::SetNextWindowSize(ImVec2(420, 560), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin(ICON_FA_HOURGLASS_HALF " CPU Waits###CPU Waits##cpu_waits", &m_isOpen,
                      flags)) {
        ImGui::End();
        return;
    }

    if (m_emu && m_emu->IsDebugHarvestSuppressed())
        DrawTurboSuppressedPlaceholder();
    else if (m_emu)
        DrawContent();
    ImGui::End();
}

// The Disassembly's breakpoint dot: a click sets a breakpoint on the instruction, then turns it
// off and on; a right-click removes it.
void CpuWaitsView::DrawBreakpointGutter(uint32_t pc)
{
    const float h = ImGui::GetTextLineHeight();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const bool clicked = ImGui::InvisibleButton("##bp", ImVec2(h, h));
    const bool hovered = ImGui::IsItemHovered();
    if (!m_breakpoints)
        return;
    if (clicked)
        m_breakpoints->ToggleBreakpointAt(pc);
    if (ImGui::IsItemClicked(ImGuiMouseButton_Right))
        m_breakpoints->RemoveBreakpointAt(pc);
    const auto [has, enabled] = m_breakpoints->GetBreakpointStatus(pc);

    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 c(p.x + h * 0.5f, p.y + h * 0.5f);
    const float r = h * 0.3f;
    if (has && enabled)
        dl->AddCircleFilled(c, r, IM_COL32(210, 50, 50, 255));
    else if (has)
        dl->AddCircle(c, r, IM_COL32(210, 50, 50, 180), 0, 1.5f);
    else if (hovered)
        dl->AddCircle(c, r, IM_COL32(210, 50, 50, 110), 0, 1.5f);

    if (hovered) {
        if (!has)
            ImGui::SetTooltip("Set a breakpoint at $%06X", pc);
        else
            ImGui::SetTooltip(enabled
                                  ? "Breakpoint on: click turns it off, right-click removes it"
                                  : "Breakpoint off: click turns it on, right-click removes it");
    }
}

// Always drawn; greyed until there is a frame to show (capture off, no frame yet, or a core
// without the support).
void CpuWaitsView::DrawContent()
{
    const bool avail = m_emu->HasCpuWaits();
    bool on = m_emu->IsCpuWaitCapture();
    ImGui::BeginDisabled(!avail);
    if (ImGui::Checkbox("Track##cpuwaits", &on))
        m_emu->SetCpuWaitCapture(on);
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
        ImGui::SetTooltip("%s",
                          avail ? "Charge every colour clock the CPU waits for the chip bus to the "
                                  "channel that held it, and to the waiting instruction"
                                : adm::core::CoreWords("Needs core 1.113.0 or later").c_str());

    Refresh(on);

    const adm::core::CpuWaitReport empty;
    const auto& r = m_report ? *m_report : empty;
    if (on && m_emu->IsGameLoaded() && !m_emu->IsCpuWaitCycleExact()) {
        ImGui::SameLine();
        ImGui::TextDisabled("the CPU is not cycle-exact: it never waits in this mode");
    } else if (m_report) {
        ImGui::SameLine();
        ImGui::TextDisabled("%u cck, %.1f%% of the %s", r.waitCck, 100.0 * r.WaitShareOfFrame(),
                            r.complete ? "frame" : "frame so far");
    }

    ImGui::BeginDisabled(!m_report);
    ImGui::Text("%u of %u CPU chip accesses waited", r.waited, r.accesses);

    // Who held the bus.
    namespace cw = adm::core::cpuwait;
    static const uint8_t kOwners[] = {cw::Bitplane, cw::Blitter, cw::BlitterNasty, cw::Copper,
                                      cw::Sprite,   cw::Disk,    cw::Audio,        cw::Refresh};
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 start = ImGui::GetCursorScreenPos();
    const float width = std::max(50.0f, ImGui::GetContentRegionAvail().x);
    constexpr float kH = 18.0f;
    constexpr float kGap = 3.0f;
    float y = start.y;
    for (uint8_t o : kOwners) {
        DrawDmaBar(dl, cw::OwnerName(o), r.ownerCck[o], r.waitCck,
                   DmaTypeColor(cw::OwnerDmaRecordType(o)), 0.0f, {start.x, y}, width, kH);
        y += kH + kGap;
    }
    ImGui::Dummy(ImVec2(width, y - start.y));

    // Where the CPU was: the table takes the rest of the window.
    ImGui::Spacing();
    const float minH = 6 * ImGui::GetTextLineHeightWithSpacing();
    const ImGuiTableFlags tableFlags = ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                                       ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_ScrollY;
    if (ImGui::BeginTable("##cpuwaitpcs", 5, tableFlags,
                          ImVec2(0, std::max(minH, ImGui::GetContentRegionAvail().y)))) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("",
                                ImGuiTableColumnFlags_WidthFixed | ImGuiTableColumnFlags_NoResize,
                                ImGui::GetTextLineHeight());
        ImGui::TableSetupColumn("PC", ImGuiTableColumnFlags_WidthFixed, 80.0f);
        ImGui::TableSetupColumn("CCK", ImGuiTableColumnFlags_WidthFixed, 56.0f);
        ImGui::TableSetupColumn("%", ImGuiTableColumnFlags_WidthFixed, 44.0f);
        ImGui::TableSetupColumn("Instruction", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableHeadersRow();
        for (size_t i = 0; i < r.topPcs.size(); ++i) {
            const auto& p = r.topPcs[i];
            ImGui::TableNextRow();
            ImGui::PushID(static_cast<int>(i));
            // A click on the row shows the instruction in the Disassembly. The gutter is drawn
            // over it (AllowOverlap), so its click sets a breakpoint instead.
            ImGui::TableSetColumnIndex(0);
            const ImVec2 col0 = ImGui::GetCursorScreenPos();
            if (ImGui::Selectable("##row", p.pc == m_selectedPc,
                                  ImGuiSelectableFlags_SpanAllColumns |
                                      ImGuiSelectableFlags_AllowOverlap)) {
                m_selectedPc = p.pc;
                if (m_onJumpToDisasm)
                    m_onJumpToDisasm(p.pc);
            }
            ImGui::SetCursorScreenPos(col0);
            DrawBreakpointGutter(p.pc);
            ImGui::PopID();
            ImGui::TableSetColumnIndex(1);
            ImGui::TextColored(kHyperlinkColor, "$%06X", p.pc); // the row's click follows it
            HoverableLink();
            ImGui::TableSetColumnIndex(2);
            ImGui::Text("%u", p.cck);
            ImGui::TableSetColumnIndex(3);
            ImGui::Text("%.1f", r.waitCck ? 100.0 * p.cck / r.waitCck : 0.0);
            ImGui::TableSetColumnIndex(4);
            ImGui::TextUnformatted(i < m_text.size() ? m_text[i].c_str() : "");
        }
        ImGui::EndTable();
    }
    ImGui::EndDisabled();
}

} // namespace adm::ui
