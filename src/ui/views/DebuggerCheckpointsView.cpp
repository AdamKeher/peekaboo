#include "DebuggerCheckpointsView.h"
#include "../../core/CoreWords.h"

#include "../AddressLink.h"
#include "../FontRoles.h"
#include "../TableLayout.h"
#include "AddressActions.h"

#include <imgui.h>

#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

namespace adm::ui {

namespace {

using core::CheckpointEntry;
using core::CheckpointProfile;
using core::CheckpointStat;

double Lines(uint64_t cycles)
{
    return static_cast<double>(cycles) / CheckpointProfile::kCckPerLine;
}

// One measure's last / avg / min / max in a unit, as table cells.
void StatCells(const CheckpointStat& s, bool asLines)
{
    const uint64_t values[4] = {s.last, s.Average(), s.min, s.max};
    for (uint64_t v : values) {
        ImGui::TableNextColumn();
        if (s.count == 0)
            ImGui::TextDisabled("-");
        else if (asLines)
            ImGui::Text("%.1f", Lines(v));
        else
            ImGui::Text("%llu", static_cast<unsigned long long>(v));
    }
}

} // namespace

void DebuggerCheckpointsView::Draw(const CheckpointProfile& profile,
                                   const core::FrameTimingHooks* frameTiming)
{
    if (!m_open)
        return;
    ImGui::SetNextWindowSize(ImVec2(680.0f, 620.0f), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin("Checkpoints##debugger", &m_open)) {
        ImGui::End();
        return;
    }

    const auto& table = profile.Checkpoints();
    const bool any = !profile.Empty();

    // ---- Toolbar. Greyed, not hidden, until the program writes a checkpoint.
    ImGui::BeginDisabled(!any);
    if (ImGui::Button("Reset") && onReset)
        onReset();
    ImGui::SameLine();
    ImGui::SetNextItemWidth(130.0f);
    const char* units[] = {"Cycles", "Lines", "Scanline"};
    int unit = static_cast<int>(m_unit);
    if (ImGui::Combo("##cpunit", &unit, units, IM_ARRAYSIZE(units)))
        m_unit = static_cast<Unit>(unit);
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
        ImGui::SetTooltip("Cycles: colour clocks from this checkpoint to the next one written\n"
                          "(a 68000 at 7 MHz runs two CPU cycles a colour clock).\n"
                          "Lines: the same time in scanlines (227 colour clocks each).\n"
                          "Scanline: the line the beam was on when the checkpoint was written.");
    ImGui::SameLine();
    bool onPicture = isOnPicture && isOnPicture();
    if (ImGui::Checkbox("On picture", &onPicture) && setOnPicture)
        setOnPicture(onPicture);
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
        ImGui::SetTooltip("Draw each checkpoint on the picture at the scanline it was written "
                          "on (the raster overlay's Checkpoints layer).");
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (!any)
        ImGui::TextDisabled("No checkpoints: the program writes them to $FC0020");
    else if (profile.Published())
        ImGui::TextDisabled("%llu loops", static_cast<unsigned long long>(profile.Loops()));
    else
        ImGui::TextDisabled("live - no checkpoint 0 yet");

    // The timed phases' total, for each one's share of it.
    uint64_t timedCycles = 0;
    for (const auto& e : table)
        if (e.seen && e.cycles.count)
            timedCycles += e.cycles.Average();

    // ---- The checkpoints. Drawn when empty too, so the window keeps its shape; the window
    // scrolls, not each table.
    PushFontRole(FontRole::Code);
    const ImGuiTableFlags flags = ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV |
                                  kAdjustableColumns | ImGuiTableFlags_SizingStretchProp;
    if (ImGui::BeginTable("##checkpoints", 8, flags)) {
        ImGui::TableSetupColumn("#", ImGuiTableColumnFlags_WidthStretch, 0.35f);
        ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_WidthStretch, 2.2f);
        ImGui::TableSetupColumn("Count", ImGuiTableColumnFlags_WidthStretch, 0.8f);
        ImGui::TableSetupColumn("Last", ImGuiTableColumnFlags_WidthStretch, 0.9f);
        ImGui::TableSetupColumn("Avg", ImGuiTableColumnFlags_WidthStretch, 0.9f);
        ImGui::TableSetupColumn("Min", ImGuiTableColumnFlags_WidthStretch, 0.9f);
        ImGui::TableSetupColumn("Max", ImGuiTableColumnFlags_WidthStretch, 0.9f);
        ImGui::TableSetupColumn("Share", ImGuiTableColumnFlags_WidthStretch, 0.8f);
        ImGui::TableHeadersRow();

        for (int i = 0; i < CheckpointProfile::kSlots; ++i) {
            const CheckpointEntry& e = table[static_cast<size_t>(i)];
            if (!e.seen)
                continue;
            ImGui::PushID(i);
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            char num[8];
            std::snprintf(num, sizeof(num), "%d", i);
            if (ImGui::Selectable(num, m_selected == i, ImGuiSelectableFlags_SpanAllColumns))
                m_selected = i;
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(core::CheckpointLabel(e, i).c_str());
            const CheckpointStat& stat = m_unit == Unit::Scanline ? e.line : e.cycles;
            ImGui::TableNextColumn();
            ImGui::Text("%llu", static_cast<unsigned long long>(stat.count));
            StatCells(stat, m_unit == Unit::Lines);
            ImGui::TableNextColumn();
            if (e.cycles.count && timedCycles)
                ImGui::Text("%.1f%%", 100.0 * static_cast<double>(e.cycles.Average()) /
                                          static_cast<double>(timedCycles));
            else
                ImGui::TextDisabled("-");
            ImGui::PopID();
        }
        ImGui::EndTable();
    }

    // ---- The highlighted checkpoint, every measure.
    ImGui::Separator();
    if (m_selected >= 0 && table[static_cast<size_t>(m_selected)].seen)
        DrawDetails(table[static_cast<size_t>(m_selected)], m_selected, timedCycles,
                    profile.Loops());
    else
        ImGui::TextDisabled("Select a checkpoint");

    // ---- Counters.
    ImGui::Separator();
    DrawCounters(profile);

    // ---- Frame timing.
    DrawFrameTiming(frameTiming);
    PopFontRole();

    ImGui::End();
}

void DebuggerCheckpointsView::DrawDetails(const CheckpointEntry& e, int index, uint64_t timedCycles,
                                          uint64_t loops)
{
    ImGui::Text("%d  %s", index, core::CheckpointLabel(e, index).c_str());
    const ImGuiTableFlags flags = ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_SizingStretchSame;
    if (!ImGui::BeginTable("##cpdetail", 5, flags))
        return;
    ImGui::TableSetupColumn("");
    ImGui::TableSetupColumn("Last");
    ImGui::TableSetupColumn("Avg");
    ImGui::TableSetupColumn("Min");
    ImGui::TableSetupColumn("Max");
    ImGui::TableHeadersRow();
    ImGui::TableNextRow();
    ImGui::TableNextColumn();
    ImGui::TextUnformatted("Cycles");
    StatCells(e.cycles, false);
    ImGui::TableNextRow();
    ImGui::TableNextColumn();
    ImGui::TextUnformatted("Lines");
    StatCells(e.cycles, true);
    ImGui::TableNextRow();
    ImGui::TableNextColumn();
    ImGui::TextUnformatted("Scanline");
    StatCells(e.line, false);
    ImGui::EndTable();
    if (e.cycles.count && timedCycles)
        ImGui::TextDisabled("%llu phases timed, %.1f%% of the %llu colour clocks the timed "
                            "phases take",
                            static_cast<unsigned long long>(e.cycles.count),
                            100.0 * static_cast<double>(e.cycles.Average()) /
                                static_cast<double>(timedCycles),
                            static_cast<unsigned long long>(timedCycles));
    else if (loops > 0)
        ImGui::TextDisabled("Not timed: its phase runs into checkpoint 0, which closes nothing.\n"
                            "Write another checkpoint after it to time it.");
    else
        ImGui::TextDisabled("Not timed yet: a checkpoint's time ends at the next one written.");
}

void DebuggerCheckpointsView::DrawCounters(const CheckpointProfile& profile)
{
    const ImGuiTableFlags flags = ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV |
                                  kAdjustableColumns | ImGuiTableFlags_SizingStretchProp;
    if (!ImGui::BeginTable("##counters", 6, flags))
        return;
    ImGui::TableSetupColumn("#", ImGuiTableColumnFlags_WidthStretch, 0.35f);
    ImGui::TableSetupColumn("Counter", ImGuiTableColumnFlags_WidthStretch, 2.2f);
    ImGui::TableSetupColumn("Value", ImGuiTableColumnFlags_WidthStretch, 1.0f);
    ImGui::TableSetupColumn("Min", ImGuiTableColumnFlags_WidthStretch, 1.0f);
    ImGui::TableSetupColumn("Max", ImGuiTableColumnFlags_WidthStretch, 1.0f);
    ImGui::TableSetupColumn("Writes", ImGuiTableColumnFlags_WidthStretch, 0.8f);
    ImGui::TableHeadersRow();
    const auto& counters = profile.Counters();
    for (int i = 0; i < CheckpointProfile::kSlots; ++i) {
        const core::CounterEntry& c = counters[static_cast<size_t>(i)];
        if (!c.seen)
            continue;
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::Text("%d", i);
        ImGui::TableNextColumn();
        ImGui::TextUnformatted(core::CounterLabel(c, i).c_str());
        ImGui::TableNextColumn();
        ImGui::Text("%u", c.value);
        ImGui::TableNextColumn();
        ImGui::Text("%u", c.min);
        ImGui::TableNextColumn();
        ImGui::Text("%u", c.max);
        ImGui::TableNextColumn();
        ImGui::Text("%llu", static_cast<unsigned long long>(c.writes));
    }
    ImGui::EndTable();
}

void DebuggerCheckpointsView::DrawFrameTiming(const core::FrameTimingHooks* ft)
{
    ImGui::Separator();
    const bool available = ft && ft->log && ft->setMode && ft->mode;
    const core::FrameTimingLog* log = available ? ft->log() : nullptr;

    ImGui::TextUnformatted("Frame timing");
    ImGui::SameLine();
    ImGui::BeginDisabled(!available);
    const char* modes[] = {"Off", "On", "While started"};
    int mode = available ? static_cast<int>(ft->mode()) : 0;
    ImGui::SetNextItemWidth(150.0f);
    if (ImGui::Combo("##ftmode", &mode, modes, IM_ARRAYSIZE(modes)) && available)
        ft->setMode(static_cast<core::FrameTimingMode>(mode));
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
        ImGui::SetTooltip("Time each checkpoint phase of the frames the program presents\n"
                          "($FC002C), and what it spent waiting on the blitter.\n"
                          "On: from now. While started: only while the program has written\n"
                          "nonzero to $FC0028 (ENGINE9000's --frame-timing).\n"
                          "The program's exit ($DEAD to $FC0024) ends either.");
    ImGui::SameLine();
    if (ImGui::Button("Reset##ft") && available && ft->reset)
        ft->reset();
    ImGui::EndDisabled();
    ImGui::SameLine();
    const bool capturing = available && ft->capturing && ft->capturing();
    if (!available)
        ImGui::TextDisabled("%s", adm::core::CoreWords("needs core 1.111.0").c_str());
    else
        ImGui::TextDisabled("%s%llu frames", capturing ? "capturing, " : "",
                            static_cast<unsigned long long>(log ? log->Frames() : 0));

    // Per phase, per presented frame on average.
    const ImGuiTableFlags flags = ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV |
                                  kAdjustableColumns | ImGuiTableFlags_SizingStretchProp;
    if (ImGui::BeginTable("##frametiming", 9, flags)) {
        ImGui::TableSetupColumn("#", ImGuiTableColumnFlags_WidthStretch, 0.35f);
        ImGui::TableSetupColumn("Phase", ImGuiTableColumnFlags_WidthStretch, 1.8f);
        ImGui::TableSetupColumn("Time", ImGuiTableColumnFlags_WidthStretch, 0.9f);
        ImGui::TableSetupColumn("Lines", ImGuiTableColumnFlags_WidthStretch, 0.7f);
        ImGui::TableSetupColumn("Polling", ImGuiTableColumnFlags_WidthStretch, 1.2f);
        ImGui::TableSetupColumn("Blits", ImGuiTableColumnFlags_WidthStretch, 0.6f);
        ImGui::TableSetupColumn("Blit time", ImGuiTableColumnFlags_WidthStretch, 0.9f);
        ImGui::TableSetupColumn("Stalled", ImGuiTableColumnFlags_WidthStretch, 0.8f);
        ImGui::TableSetupColumn("Nasty", ImGuiTableColumnFlags_WidthStretch, 0.7f);
        ImGui::TableHeadersRow();
        for (int i = 0; log && i < core::FrameTimingLog::kPhases; ++i) {
            const core::FrameTimingPhase& p = log->Phases()[static_cast<size_t>(i)];
            if (!p.seen)
                continue;
            const double time = p.PerFrame(p.phaseCck);
            const double poll = p.PerFrame(p.pollCck);
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::Text("%d", i);
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(ft->phaseName ? ft->phaseName(i).c_str() : "");
            ImGui::TableNextColumn();
            ImGui::Text("%.0f", time);
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("Colour clocks per frame: %u to %u", p.minPhaseCck,
                                  p.maxPhaseCck);
            ImGui::TableNextColumn();
            ImGui::Text("%.1f", time / CheckpointProfile::kCckPerLine);
            ImGui::TableNextColumn();
            ImGui::Text("%.0f (%.0f%%)", poll, time > 0 ? 100.0 * poll / time : 0.0);
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("Colour clocks a frame the CPU spent polling DMACONR for the\n"
                                  "blitter, in %.1f polls; %.0f of them it was also kept off the\n"
                                  "bus by the blitter.",
                                  p.PerFrame(p.polls), p.PerFrame(p.pollStallCck));
            ImGui::TableNextColumn();
            ImGui::Text("%.1f", p.PerFrame(p.blits));
            ImGui::TableNextColumn();
            ImGui::Text("%.0f", p.PerFrame(p.blitCck));
            ImGui::TableNextColumn();
            ImGui::Text("%.0f", p.PerFrame(p.stallCck));
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("Colour clocks a frame the CPU waited for a bus slot the\n"
                                  "blitter had (cycle-exact 68000).");
            ImGui::TableNextColumn();
            ImGui::Text("%.0f", p.PerFrame(p.nastyCck));
        }
        ImGui::EndTable();
    }

    // The instructions that polled for the blitter, most time first.
    std::vector<core::FrameTimingSite> sites =
        available && ft->sites ? ft->sites() : std::vector<core::FrameTimingSite>{};
    std::sort(sites.begin(), sites.end(),
              [](const core::FrameTimingSite& a, const core::FrameTimingSite& b) {
                  return a.cycles > b.cycles;
              });
    if (ImGui::BeginTable("##ftsites", 6, flags)) {
        ImGui::TableSetupColumn("Polled at", ImGuiTableColumnFlags_WidthStretch, 0.9f);
        ImGui::TableSetupColumn("Where", ImGuiTableColumnFlags_WidthStretch, 1.8f);
        ImGui::TableSetupColumn("Phase", ImGuiTableColumnFlags_WidthStretch, 0.6f);
        ImGui::TableSetupColumn("Polls", ImGuiTableColumnFlags_WidthStretch, 0.7f);
        ImGui::TableSetupColumn("Total", ImGuiTableColumnFlags_WidthStretch, 0.9f);
        ImGui::TableSetupColumn("Longest", ImGuiTableColumnFlags_WidthStretch, 0.8f);
        ImGui::TableHeadersRow();
        for (size_t i = 0; i < sites.size(); ++i) {
            const core::FrameTimingSite& s = sites[i];
            ImGui::PushID(static_cast<int>(i));
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            if (m_addrCtx && m_addrCtx->valid())
                DrawAddressLink("ftpc", s.pc, "$%08X", *m_addrCtx, AddressLinkHost::Window,
                                AddressDefault::Disasm);
            else
                ImGui::Text("$%08X", s.pc);
            ImGui::TableNextColumn();
            if (ft->where)
                ImGui::TextUnformatted(ft->where(s.pc).c_str());
            ImGui::TableNextColumn();
            ImGui::Text("%d", s.phase);
            ImGui::TableNextColumn();
            ImGui::Text("%u", s.count);
            ImGui::TableNextColumn();
            ImGui::Text("%llu", static_cast<unsigned long long>(s.cycles));
            ImGui::TableNextColumn();
            ImGui::Text("%llu", static_cast<unsigned long long>(s.longest));
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
}

} // namespace adm::ui
