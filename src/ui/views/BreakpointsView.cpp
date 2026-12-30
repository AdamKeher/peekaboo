#include "BreakpointsView.h"
#include "../../core/CoreWords.h"
#include "../FontRoles.h"
#include "../TableLayout.h"

#include <fmt/format.h>
#include <imgui.h>
#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <map>
#include <nlohmann/json.hpp>
#include <set>
#include <sstream>
#include "../AddressLink.h"

#include "../../core/BreakpointCommand.h"
#include "../../core/HexUtil.h"
#include "../../core/MemwatchSource.h"
#include "../IconsFontAwesome6.h"
#include "EmulatorView.h"
#include "WatchRegisters.h"

namespace adm::ui {

using core::FormatAddr8;
using core::ParseHexAddress;

using core::BreakpointModel;
using HitInfo = BreakpointModel::HitInfo;

BreakpointsView::BreakpointsView(EmulatorView& emulatorView)
    : m_model(emulatorView.GetMachine().Breakpoints()), m_emulatorView(emulatorView)
{
    m_model.SetOnEntriesChanged(
        [this](BreakpointModel::EntriesChange change) { OnEntriesChanged(change); });
}

BreakpointsView::~BreakpointsView() { m_model.SetOnEntriesChanged(nullptr); }

void BreakpointsView::OnEntriesChanged(BreakpointModel::EntriesChange change)
{
    const int count = static_cast<int>(m_model.GetEntries().size());
    switch (change) {
        case BreakpointModel::EntriesChange::Cleared:
            m_selectedRow = -1;
            break;
        case BreakpointModel::EntriesChange::Removed:
            if (m_selectedRow >= count)
                m_selectedRow = count - 1;
            break;
        case BreakpointModel::EntriesChange::Refreshed:
            if (m_selectedRow >= count)
                m_selectedRow = -1;
            break;
    }
}

void BreakpointsView::Restore(bool open)
{
    m_open = open;
    m_noFocus = open;
    if (open)
        m_model.MarkNeedsRefresh();
}

void BreakpointsView::Draw()
{
    // The model's per-frame upkeep - the core's log-mode hits, re-injection into a new
    // machine, a pending refresh - is the machine's (core::Machine::BeginHostFrame), so it runs
    // whether or not this window is open.
    if (!m_open)
        return;

    ImGui::SetNextWindowSize(ImVec2(520, 300), ImGuiCond_FirstUseEver);

    ImGuiWindowFlags flags = 0;
    if (m_noFocus) {
        flags |= ImGuiWindowFlags_NoFocusOnAppearing;
        m_noFocus = false;
    }

    if (m_requestFocus) {
        m_requestFocus = false;
        ImGui::SetNextWindowFocus();
    }

    if (!ImGui::Begin(ICON_FA_CIRCLE_DOT " Breakpoints###Breakpoints##debugger", &m_open, flags)) {
        ImGui::End();
        return;
    }

    // Refresh when window first opens
    if (ImGui::IsWindowAppearing())
        m_model.MarkNeedsRefresh();

    // ----- Breakpoint list -----
    // Collapsible like the Exceptions / KPrintF sections below, so a long list can be folded
    // away when you are working with one of those instead.
    if (ImGui::CollapsingHeader("Breakpoints / watchpoints", ImGuiTreeNodeFlags_DefaultOpen))
        DrawBreakpointList();

    // Drawn outside the collapsing section: the modal owns the whole window while it is up,
    // so it must keep being submitted regardless of the section state.
    DrawAddPopup();

    // ----- Exceptions & raster breaks -----
    DrawExceptionAndBeamSection();

    // ----- Break on KPrintF debug output -----
    DrawKprintfSection();

    // ----- Last-hit status row: communicates which breakpoint fired and its source -----
    DrawLastHitStatus();

    ImGui::End();
}

void BreakpointsView::DrawBreakpointList()
{
    const auto& entries = m_model.GetEntries();
    const bool emuRunning = m_emulatorView.IsRunning();
    const bool hasSelection =
        m_selectedRow >= 0 && m_selectedRow < static_cast<int>(entries.size());

    std::string currentPcStr;
    if (emuRunning && m_emulatorView.IsPaused()) {
        adm::AmigaEmulator::CpuState cpuState;
        if (m_emulatorView.GetEmulator()->GetCpuState(cpuState)) {
            currentPcStr = FormatAddr8(cpuState.pc);
        }
    }

    // ----- Toolbar -----
    // A core that can't stop at an address keeps the window, greyed: nothing added would arm.
    const bool noStops = m_model.CoreLacksStops();
    ImGui::BeginDisabled(noStops);
    const bool addPressed = ImGui::Button(ICON_FA_PLUS " Add");
    ImGui::EndDisabled();
    if (noStops)
        ImGui::SetItemTooltip("This core can't stop at an address or a memory access");
    if (addPressed) {
        m_addAddress[0] = '\0';
        m_addTypeIndex = 0;
        m_addSizeIndex = 1;   // word
        m_addSourceIndex = 0; // CPU
        m_addUseRegister = false;
        m_addValueEnabled = false;
        m_addValue[0] = '\0';
        m_addLength[0] = '\0';
        m_addLogOnly = false;
        m_addMaxHits[0] = '\0';
        m_addCondEnabled = false;
        m_addCondRegIndex = 0;
        m_addCondOperIndex = 0;
        m_addCondValue[0] = '\0';
        m_addCondMask[0] = '\0';
        m_addIgnoreCount[0] = '\0';
        m_addOneShot = false;
        m_addPcEnabled = false;
        m_addPc[0] = '\0';
        m_addCondMemAddr[0] = '\0';
        m_addCondMemSize = 1;
        m_showAddPopup = true;
    }

    ImGui::SameLine();
    ImGui::BeginDisabled(!hasSelection);
    if (ImGui::Button(ICON_FA_MINUS " Remove"))
        m_model.ExecuteRemove(m_selectedRow);
    ImGui::EndDisabled();

    ImGui::SameLine();
    ImGui::BeginDisabled(entries.empty());
    if (ImGui::Button(ICON_FA_TRASH " Clear All")) {
        m_model.ClearAllByType("");
    }
    ImGui::EndDisabled();

    ImGui::Separator();

    // ----- Table -----
    // kAdjustableColumns makes ImGui persist this table's column widths, order and visibility
    // (keyed by the "##bptable" id); TableLayoutStore is what carries them across sessions.
    constexpr ImGuiTableFlags tableFlags = ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                                           ImGuiTableFlags_ScrollY |
                                           ImGuiTableFlags_SizingFixedFit | kAdjustableColumns;

    const float lineH = ImGui::GetTextLineHeight();
    const float rowH = lineH + 2.0f;

    // Height: fit the rows we actually have, but never shrink below a few rows (an empty or
    // one-entry list still needs somewhere to drop the next breakpoint), and never grow so tall
    // that the Exceptions / KPrintF sections and the status footer below get pushed off-screen.
    // Beyond that the list scrolls *inside* the table rather than scrolling the whole window.
    const float hdrH = ImGui::GetFrameHeight(); // the table's own header row
    const float minTableH = hdrH + rowH * kMinTableRows;
    const float wantTableH = hdrH +
                             rowH * std::max(kMinTableRows, static_cast<float>(entries.size())) +
                             ImGui::GetStyle().CellPadding.y * 2.0f;
    // What has to survive underneath: two collapsed section headers + the status footer
    // (a separator plus one text line).
    const float reservedH = 2.0f * ImGui::GetFrameHeightWithSpacing() +
                            ImGui::GetFrameHeightWithSpacing() + ImGui::GetStyle().ItemSpacing.y;
    const float roomH = ImGui::GetContentRegionAvail().y - reservedH;
    const float tableH = std::min(wantTableH, std::max(minTableH, roomH));

    PushFontRole(FontRole::Code);
    if (ImGui::BeginTable("##bptable", 5, tableFlags, ImVec2(0.0f, tableH))) {
        ImGui::TableSetupScrollFreeze(0, 1);
        // Empty label on the status column removes the header text and lets the
        // column be as narrow as the fixed width allows. It's the enable/disable toggle, so keep
        // it pinned (not hideable / reorderable).
        ImGui::TableSetupColumn("",
                                ImGuiTableColumnFlags_WidthFixed | ImGuiTableColumnFlags_NoHide |
                                    ImGuiTableColumnFlags_NoReorder,
                                rowH);
        ImGui::TableSetupColumn("Type", ImGuiTableColumnFlags_WidthFixed, 74.0f);
        ImGui::TableSetupColumn("Address", ImGuiTableColumnFlags_WidthFixed, 80.0f);
        // Who set it, and the source line it sits on when the debug info can say.
        ImGui::TableSetupColumn("Source", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("Hits", ImGuiTableColumnFlags_WidthFixed, 60.0f);

        // --- Manual Header Row ---
        ImGui::TableNextRow(ImGuiTableRowFlags_Headers);

        // Column 0 Header: All/None/Mixed toggle
        ImGui::TableSetColumnIndex(0);
        ImGui::TableHeader("");

        int enabledCount = 0;
        for (const auto& e : entries) {
            if (e.enabled)
                enabledCount++;
        }
        int totalCount = static_cast<int>(entries.size());

        if (ImGui::IsItemClicked()) {
            bool anyDisabled = (enabledCount < totalCount);
            // Logic:
            // All enabled (anyDisabled=false) -> Disable all (target=false)
            // All disabled (anyDisabled=true) -> Enable all (target=true)
            // Mixed (anyDisabled=true) -> Enable all (target=true)
            bool target = anyDisabled;
            if (totalCount > 0) {
                for (int i = 0; i < totalCount; ++i) {
                    if (entries[i].enabled != target)
                        m_model.ExecuteToggle(i);
                }
            }
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Click to Enable/Disable all breakpoints");
        }

        // Draw a decorative circle in the header to indicate state
        {
            ImVec2 headerPos = ImGui::GetCursorScreenPos();
            float cellW = ImGui::GetContentRegionAvail().x;
            ImVec2 center(headerPos.x + cellW * 0.5f,
                          headerPos.y - ImGui::GetTextLineHeightWithSpacing() * 0.5f);

            const ImU32 color = IM_COL32(200, 200, 200, 200);
            const float radius = rowH * 0.3f;

            if (totalCount > 0) {
                if (enabledCount == totalCount) {
                    // All enabled: fill
                    ImGui::GetWindowDrawList()->AddCircleFilled(center, radius, color);
                } else if (enabledCount == 0) {
                    // None enabled: hollow
                    ImGui::GetWindowDrawList()->AddCircle(center, radius, color, 0, 1.0f);
                } else {
                    // Mixed: hollow with small filled circle inside
                    ImGui::GetWindowDrawList()->AddCircle(center, radius, color, 0, 1.0f);
                    ImGui::GetWindowDrawList()->AddCircleFilled(center, radius * 0.5f, color);
                }
            } else {
                // No breakpoints: faint hollow circle
                ImGui::GetWindowDrawList()->AddCircle(center, radius, IM_COL32(200, 200, 200, 60),
                                                      0, 1.0f);
            }
        }

        ImGui::TableSetColumnIndex(1);
        ImGui::TableHeader("Type");
        ImGui::TableSetColumnIndex(2);
        ImGui::TableHeader("Address");
        ImGui::TableSetColumnIndex(3);
        ImGui::TableHeader("Source");
        ImGui::TableSetColumnIndex(4);
        ImGui::TableHeader("Hits");

        const float circleR = rowH * 0.3f;
        const ImU32 colEnabled = IM_COL32(210, 50, 50, 255);
        const ImU32 colDisabled = IM_COL32(210, 50, 50, 180);

        // A row asked to be removed is removed after the loop: `e` below is a reference into
        // the model's entries, and erasing one mid-row leaves it pointing at the next entry,
        // or past the end.
        int removeRow = -1;
        for (int i = 0; i < static_cast<int>(entries.size()); ++i) {
            const auto& e = entries[static_cast<size_t>(i)];
            const bool rowSelected = (m_selectedRow == i);

            ImGui::TableNextRow();

            if (e.enabled && e.type == "PC" && e.address == currentPcStr) {
                ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg0, IM_COL32(200, 150, 0, 100));
            }

            ImGui::PushID(i);

            // --- Column 0: status circle ---
            // Capture the column 0 cursor position BEFORE drawing the SpanAllColumns
            // Selectable so we can reposition back to column 0 for the InvisibleButton.
            ImGui::TableSetColumnIndex(0);
            const ImVec2 col0Pos = ImGui::GetCursorScreenPos();
            const float col0W = ImGui::GetContentRegionAvail().x;

            // Row-spanning selectable for row selection and background highlight.
            // AllowOverlap lets items drawn after it (the InvisibleButton) take priority.
            if (ImGui::Selectable("##rowsel", rowSelected,
                                  ImGuiSelectableFlags_SpanAllColumns |
                                      ImGuiSelectableFlags_AllowOverlap,
                                  ImVec2(0, rowH)))
                m_selectedRow = i;

            // Right-click context menu on the row selectable
            if (ImGui::BeginPopupContextItem("##bp_ctx")) {
                m_selectedRow = i;
                if (ImGui::MenuItem(e.enabled ? "Disable" : "Enable"))
                    m_model.ExecuteToggle(i);
                if (ImGui::MenuItem("Remove"))
                    removeRow = i;
                if (ImGui::MenuItem("Reset Hits"))
                    m_model.ResetHits(e.address);
                if (ImGui::MenuItem("Forget Ignored Addresses", nullptr, false,
                                    !e.cond.ignoreAddrs.empty()))
                    m_model.ClearEntryWatchIgnores(i);
                ImGui::EndPopup();
            }

            // Reposition to column 0 so the InvisibleButton is drawn there.
            // Using SetCursorScreenPos (not SameLine) because SameLine after
            // SpanAllColumns places the cursor at the end of the last column.
            ImGui::SetCursorScreenPos(col0Pos);
            const ImVec2 btnSize(col0W, rowH);
            const ImVec2 center(col0Pos.x + col0W * 0.5f, col0Pos.y + rowH * 0.5f);

            if (ImGui::InvisibleButton("##toggle", btnSize))
                m_model.ExecuteToggle(i);
            if (ImGui::IsItemClicked(ImGuiMouseButton_Right))
                removeRow = i;
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip(e.enabled ? "Enabled" : "Disabled");

            // Draw the circle (decorative, on top of everything)
            if (e.enabled)
                ImGui::GetWindowDrawList()->AddCircleFilled(center, circleR, colEnabled);
            else
                ImGui::GetWindowDrawList()->AddCircle(center, circleR, colDisabled, 0, 1.5f);

            // --- Column 1: type (with size suffix for watchpoints: .b/.w/.l) ---
            ImGui::TableSetColumnIndex(1);
            if (e.type == "PC") {
                // Suffix flags: ? = condition, N = ignore-count, 1 = one-shot.
                char suffix[8] = {};
                int sp = 0;
                if (e.condEnabled)
                    suffix[sp++] = '?';
                if (e.ignoreCount > 0)
                    suffix[sp++] = 'N';
                if (e.oneShot)
                    suffix[sp++] = '1';
                if (sp > 0)
                    ImGui::Text("PC %s", suffix);
                else
                    ImGui::TextUnformatted("PC");
                if (e.hasHostMeta() && ImGui::IsItemHovered()) {
                    ImGui::BeginTooltip();
                    if (e.condEnabled)
                        ImGui::Text("Condition: (%s & $%X) %s $%X", e.condReg.c_str(), e.condMask,
                                    e.condOper.c_str(), e.condValue);
                    if (e.ignoreCount > 0)
                        ImGui::Text("Ignore first %d hit%s", e.ignoreCount,
                                    e.ignoreCount == 1 ? "" : "s");
                    if (e.oneShot)
                        ImGui::TextUnformatted("One-shot (removed after first hit)");
                    ImGui::EndTooltip();
                }
            } else {
                // Byte/word/long keep their familiar suffix; a wider range shows its length
                // in hex instead, since ".w" would be a lie for a 0x300-byte watch.
                char szc[16];
                if (e.size == 1)
                    snprintf(szc, sizeof(szc), "b");
                else if (e.size == 2)
                    snprintf(szc, sizeof(szc), "w");
                else if (e.size == 4)
                    snprintf(szc, sizeof(szc), "l");
                else
                    snprintf(szc, sizeof(szc), "$%X", e.size);
                const bool cpuSrc = (e.source.empty() || e.source == "CPU");
                // Append a '*' for non-CPU sources so async watchpoints stand out (their
                // break PC is the unrelated CPU instruction, not the accessing agent), '='
                // when a value condition is attached, and '~' for log mode (never stops).
                ImGui::Text("%s.%s%s%s%s%s", e.type.c_str(), szc, cpuSrc ? "" : "*",
                            e.valueEnabled ? "=" : "", e.cond.Any() ? "?" : "",
                            e.logOnly ? "~" : "");
                if (ImGui::IsItemHovered()) {
                    ImGui::BeginTooltip();
                    ImGui::Text("%s watchpoint, %d byte%s, source %s", e.type.c_str(), e.size,
                                e.size == 1 ? "" : "s", cpuSrc ? "CPU" : e.source.c_str());
                    if (auto a = ParseHexAddress(e.address)) {
                        if (e.cond.addrMaskEnabled)
                            ImGui::Text("Pattern: (addr & $%06X) == $%06X", e.cond.addrMask,
                                        *a & e.cond.addrMask);
                        else
                            ImGui::Text("Range:   [$%08X, $%08X)", *a, *a + e.size);
                    }
                    if (e.valueEnabled)
                        ImGui::Text("Only when value = $%X", e.value);
                    if (e.cond.Any())
                        ImGui::Text("Conditions: %s",
                                    core::DescribeWatchCondition(e.cond, false, 0).c_str());
                    for (size_t k = 0; k < e.cond.ignoreAddrs.size() && k < 8; ++k)
                        ImGui::Text("  ignoring $%06X", e.cond.ignoreAddrs[k]);
                    if (e.logOnly) {
                        ImGui::Separator();
                        ImGui::TextUnformatted("Log mode: records hits and keeps running.");
                        if (e.maxHits > 0)
                            ImGui::Text("Disarms after %u hits.", e.maxHits);
                    }
                    ImGui::EndTooltip();
                }
            }

            // --- Column 2: address (clickable hyperlink, with register name if symbolic) ---
            ImGui::TableSetColumnIndex(2);
            if (m_addrCtx && m_addrCtx->valid()) {
                if (auto a = ParseHexAddress(e.address))
                    DrawAddressLink("bp", *a, "$%06X", *m_addrCtx);
                else
                    ImGui::TextUnformatted(e.address.c_str());
            } else {
                ImGui::TextUnformatted(e.address.c_str());
            }
            const std::string regName =
                !e.regName.empty() ? e.regName : (e.type != "PC" ? [&] {
                    if (auto a = ParseHexAddress(e.address))
                        return WatchRegisterNameAt(*a);
                    return std::string{};
                }()
                                                                 : std::string{});
            if (!regName.empty()) {
                ImGui::SameLine(0.0f, 4.0f);
                ImGui::TextDisabled("%s", regName.c_str());
            }

            // --- Column 3: origin + source line ---
            //
            // GDB inserts its breakpoints on every resume and removes them on every stop, so
            // rows appear here that were never set in Peekaboo. Labelling them is what stops
            // that looking like the breakpoint list corrupting itself.
            ImGui::TableSetColumnIndex(3);
            {
                const std::string* origin = m_model.FindBreakpointOrigin(e.address);
                const bool fromDebugger = origin && (*origin == BreakpointModel::kOriginGdb ||
                                                     *origin == BreakpointModel::kOriginDap);
                if (fromDebugger) {
                    // Same blue the debugger uses for hyperlinks: this row came from outside.
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.45f, 0.70f, 1.00f, 1.0f));
                    ImGui::TextUnformatted(origin->c_str());
                    ImGui::PopStyleColor();
                } else if (origin) {
                    ImGui::TextUnformatted(origin->c_str());
                } else {
                    ImGui::TextDisabled("user");
                }

                // The file:line is resolved live rather than remembered, so it stays right after
                // a reload puts the same program at a different address.
                std::string file;
                uint32_t srcLine = 0;
                if (e.type == "PC" && m_sourceResolver) {
                    if (auto a = ParseHexAddress(e.address)) {
                        if (m_sourceResolver(*a, file, srcLine) && srcLine > 0) {
                            const size_t slash = file.find_last_of("/\\");
                            const std::string base =
                                slash == std::string::npos ? file : file.substr(slash + 1);
                            ImGui::SameLine(0.0f, 6.0f);
                            ImGui::TextDisabled("%s:%u", base.c_str(), srcLine);
                            if (ImGui::IsItemHovered()) {
                                ImGui::BeginTooltip();
                                ImGui::Text("%s:%u", file.c_str(), srcLine);
                                if (fromDebugger && *origin == BreakpointModel::kOriginGdb)
                                    ImGui::TextDisabled(
                                        "Set by GDB (VS Code). Removed and reinserted on every "
                                        "stop and resume, so it may vanish while halted.");
                                else if (fromDebugger)
                                    ImGui::TextDisabled("Set by VS Code over DAP. Removed when "
                                                        "the debug session ends.");
                                ImGui::EndTooltip();
                            }
                        }
                    }
                }
            }

            // --- Column 4: hits ---
            ImGui::TableSetColumnIndex(4);
            // A log-mode watchpoint never pauses, so it has no break count — show the
            // number of accesses it has recorded instead.
            uint64_t hits = e.logOnly ? e.logHits : m_model.GetHitCount(e.address);
            if (hits > 0)
                ImGui::Text("%llu%s", (unsigned long long)hits, e.logOnly ? " logged" : "");
            else
                ImGui::TextDisabled("0");

            if (ImGui::IsItemClicked(ImGuiMouseButton_Right))
                m_model.ResetHits(e.address);
            if (ImGui::IsItemHovered() && hits > 0) {
                ImGui::BeginTooltip();
                if (const HitInfo* lastHit = m_model.GetLastHit(e.address)) {
                    const HitInfo& h = *lastHit;
                    if (h.pcBreak) {
                        ImGui::Text("Last hit: stopped at PC $%08X", h.pc);
                    } else {
                        const char* dir = (h.rwi & 2) ? "write" : ((h.rwi & 1) ? "read" : "access");
                        std::string accReg = WatchRegisterNameAt(h.accessAddr);
                        ImGui::Text("Last hit: %s of $%08X%s%s", dir, h.accessAddr,
                                    accReg.empty() ? "" : " ", accReg.c_str());
                        if (h.rwi & 2)
                            ImGui::Text("Value:   $%X (%d-byte)", h.value, h.size);
                        if (!h.source.empty())
                            ImGui::Text("Source:  %s", h.source.c_str());
                        ImGui::Text("By PC:   $%08X", h.pc);
                    }
                    ImGui::Separator();
                }
                ImGui::TextDisabled("Right-click to reset");
                ImGui::EndTooltip();
            }

            ImGui::PopID();
        }
        if (removeRow >= 0)
            m_model.ExecuteRemove(removeRow);

        ImGui::EndTable();
    }
    PopFontRole();
}

void BreakpointsView::DrawAddPopup()
{
    // ----- Add popup -----
    if (m_showAddPopup)
        ImGui::OpenPopup("Add Breakpoint##bp_add");

    ImGui::SetNextWindowSize(ImVec2(480, 0), ImGuiCond_Always);
    if (ImGui::BeginPopupModal("Add Breakpoint##bp_add", nullptr,
                               ImGuiWindowFlags_AlwaysAutoResize)) {
        static const char* kTypes[] = {"PC (execution)", "Read watchpoint", "Write watchpoint",
                                       "Read+Write watchpoint", "Exec watchpoint (opcode fetch)"};
        ImGui::Text("Type:");
        ImGui::SetNextItemWidth(-1.0f);
        ImGui::Combo("##bp_type", &m_addTypeIndex, kTypes, 5);
        if (m_addTypeIndex == 4 && ImGui::IsItemHovered())
            ImGui::SetTooltip("Fires when the CPU fetches an instruction from the watched\n"
                              "range — use it to catch the moment control enters a segment.");

        // Size/source/value/register apply to watchpoints only. A PC breakpoint just
        // matches the instruction address.
        const bool isWatchpoint = (m_addTypeIndex != 0);
        static const int kSizeBytes[] = {1, 2, 4};

        // --- Target: a named hardware register, or a raw address ---
        const WatchRegister* selReg = nullptr;
        if (isWatchpoint) {
            ImGui::Checkbox("Named register", &m_addUseRegister);
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("Pick a Custom/CIA register by name instead of typing an "
                                  "address (sets address + width automatically).");
        }

        bool enterPressed = false;
        if (isWatchpoint && m_addUseRegister) {
            const auto& groups = WatchRegisterGroups();
            if (m_addRegGroup >= static_cast<int>(groups.size()))
                m_addRegGroup = 0;
            ImGui::Text("Group:");
            ImGui::SetNextItemWidth(-1.0f);
            if (ImGui::BeginCombo("##bp_reggroup", groups[m_addRegGroup].label.c_str())) {
                for (int g = 0; g < static_cast<int>(groups.size()); ++g)
                    if (ImGui::Selectable(groups[g].label.c_str(), g == m_addRegGroup)) {
                        m_addRegGroup = g;
                        m_addRegIndex = 0;
                    }
                ImGui::EndCombo();
            }
            const auto& regs = groups[m_addRegGroup].regs;
            if (m_addRegIndex >= static_cast<int>(regs.size()))
                m_addRegIndex = 0;
            ImGui::Text("Register:");
            ImGui::SetNextItemWidth(-1.0f);
            const char* preview = regs.empty() ? "" : regs[m_addRegIndex].name.c_str();
            if (ImGui::BeginCombo("##bp_reg", preview)) {
                for (int r = 0; r < static_cast<int>(regs.size()); ++r) {
                    char lbl[48];
                    snprintf(lbl, sizeof(lbl), "%-8s $%06X", regs[r].name.c_str(), regs[r].address);
                    if (ImGui::Selectable(lbl, r == m_addRegIndex))
                        m_addRegIndex = r;
                }
                ImGui::EndCombo();
            }
            if (!regs.empty())
                selReg = &regs[m_addRegIndex];
        } else if (isWatchpoint) {
            ImGui::Text("Size:");
            ImGui::SetNextItemWidth(-1.0f);
            static const char* kSizes[] = {"Byte (1)", "Word (2)", "Long (4)", "Range (hex)"};
            ImGui::Combo("##bp_size", &m_addSizeIndex, kSizes, 4);
            if (m_addSizeIndex == 3) {
                ImGui::Text("Length:");
                ImGui::SetNextItemWidth(-1.0f);
                ImGui::InputText("##bp_len", m_addLength, sizeof(m_addLength),
                                 ImGuiInputTextFlags_CharsHexadecimal);
                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip("Watched region length in bytes (hex). One slot covers\n"
                                      "the whole range: $300 watches 768 bytes.");
            }
        }

        if (isWatchpoint) {
            ImGui::Text("Source:");
            ImGui::SetNextItemWidth(-1.0f);
            static const char* kSources[] = {"CPU code", "Copper", "Blitter", "DMA (all)",
                                             "Any source"};
            ImGui::Combo("##bp_source", &m_addSourceIndex, kSources, 5);
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("Which agent's accesses trigger the watchpoint.\n"
                                  "CPU code is the usual choice and gives a meaningful break PC.\n"
                                  "Copper/Blitter/DMA/Any catch async hardware accesses, but the\n"
                                  "break then stops at an unrelated CPU instruction.");

            // Value condition: break only when the written value matches.
            ImGui::Checkbox("Only when value =", &m_addValueEnabled);
            ImGui::SameLine();
            ImGui::BeginDisabled(!m_addValueEnabled);
            ImGui::SetNextItemWidth(90.0f);
            ImGui::InputText("##bp_value", m_addValue, sizeof(m_addValue),
                             ImGuiInputTextFlags_CharsHexadecimal);
            ImGui::EndDisabled();
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("Break only when the access value (masked to the watch width)\n"
                                  "equals this hex value, e.g. a DMACON write that sets a bit.");

            // Conditions judged against each access (core 1.108.0). Greyed on an older core
            // rather than hidden, so it is clear they exist and what they need.
            auto* addEmu = m_emulatorView.GetEmulator();
            const bool extAvailable =
                !m_emulatorView.IsRunning() || (addEmu && addEmu->HasMemwatchExt());
            ImGui::BeginDisabled(!extAvailable);
            ImGui::Checkbox("Only when old value =", &m_addOldEnabled);
            ImGui::SameLine();
            ImGui::BeginDisabled(!m_addOldEnabled);
            ImGui::SetNextItemWidth(90.0f);
            ImGui::InputText("##bp_old", m_addOld, sizeof(m_addOld),
                             ImGuiInputTextFlags_CharsHexadecimal);
            ImGui::EndDisabled();
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
                ImGui::SetTooltip("Break only when the value in memory BEFORE the write equals\n"
                                  "this. With a value as well: catches 3 -> 2 and nothing else.");
            ImGui::Text("Access width:");
            ImGui::SameLine();
            ImGui::SetNextItemWidth(90.0f);
            static const char* kAccessSizes[] = {"Any", "Byte", "Word", "Long"};
            ImGui::Combo("##bp_accsize", &m_addAccessSizeIndex, kAccessSizes, 4);
            ImGui::SameLine();
            ImGui::TextUnformatted("Value mask $");
            ImGui::SameLine(0.0f, 0.0f);
            ImGui::SetNextItemWidth(90.0f);
            ImGui::InputText("##bp_vmask", m_addValueMask, sizeof(m_addValueMask),
                             ImGuiInputTextFlags_CharsHexadecimal);
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
                ImGui::SetTooltip("ANDed into the value and old-value compares.\n"
                                  "Blank = FFFFFFFF (every bit counts).");
            ImGui::Checkbox("Address pattern, mask $", &m_addAddrMaskEnabled);
            ImGui::SameLine(0.0f, 0.0f);
            ImGui::BeginDisabled(!m_addAddrMaskEnabled);
            ImGui::SetNextItemWidth(90.0f);
            ImGui::InputText("##bp_amask", m_addAddrMask, sizeof(m_addAddrMask),
                             ImGuiInputTextFlags_CharsHexadecimal);
            ImGui::EndDisabled();
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
                ImGui::SetTooltip("Fire on any address where (addr & mask) == (Address & mask)\n"
                                  "instead of a range. Mask 0 watches every address.");
            ImGui::EndDisabled();
            if (!extAvailable && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
                ImGui::SetTooltip("%s",
                                  adm::core::CoreWords("Needs core 1.108.0 or later.").c_str());
            ImGui::Checkbox("Only the instruction at $", &m_addPcEnabled);
            ImGui::SameLine(0.0f, 0.0f);
            ImGui::BeginDisabled(!m_addPcEnabled);
            ImGui::SetNextItemWidth(90.0f);
            ImGui::InputText("##bp_wpc", m_addPc, sizeof(m_addPc),
                             ImGuiInputTextFlags_CharsHexadecimal);
            ImGui::EndDisabled();
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
                ImGui::SetTooltip(
                    "Fire only for accesses made by the instruction at this address.\n"
                    "CPU accesses only: a Copper or DMA access never matches.");
            ImGui::Checkbox("Only when the value changes", &m_addChangedOnly);
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("A write that leaves memory unchanged does not fire.");

            // Log mode: record hits and keep running. Essential for wide ranges — a read
            // watchpoint over a few hundred bytes fires constantly, so breaking is useless.
            ImGui::Checkbox("Log hits, don't break", &m_addLogOnly);
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("Record every access and keep running, instead of stopping.\n"
                                  "Read the recorded hits back with the get_watchpoint_log MCP\n"
                                  "tool. This is what makes a wide read watchpoint usable.");
            if (m_addLogOnly) {
                ImGui::SameLine();
                ImGui::TextUnformatted("max");
                ImGui::SameLine();
                ImGui::SetNextItemWidth(70.0f);
                ImGui::InputText("##bp_maxhits", m_addMaxHits, sizeof(m_addMaxHits),
                                 ImGuiInputTextFlags_CharsDecimal);
                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip("Disarm after this many recorded hits (blank = unlimited).");
            }
        }

        // Condition register / operator token tables (shared by the controls and the Add handler).
        static const char* kCondRegs[] = {"D0", "D1", "D2", "D3", "D4",  "D5",    "D6",
                                          "D7", "A0", "A1", "A2", "A3",  "A4",    "A5",
                                          "A6", "A7", "PC", "SR", "USP", "Memory"};
        constexpr int kCondMemoryIndex = IM_ARRAYSIZE(kCondRegs) - 1;
        static const char* kCondMemSizes[] = {"B", "W", "L"};
        static const char* kCondOpers[] = {"==", "!=", "<", ">", "<=", ">="};

        // --- Smart controls (PC breakpoints only): register condition, ignore-count, one-shot ---
        if (!isWatchpoint) {
            ImGui::Checkbox("Condition", &m_addCondEnabled);
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("Break only when a CPU register compares true at this PC.\n"
                                  "Evaluated in-core every instruction (no slowdown).");
            if (m_addCondEnabled) {
                ImGui::Indent();
                ImGui::SetNextItemWidth(60.0f);
                ImGui::Combo("##cond_reg", &m_addCondRegIndex, kCondRegs, IM_ARRAYSIZE(kCondRegs));
                if (m_addCondRegIndex == kCondMemoryIndex) {
                    // Memory compared at the break (core 1.119.0): RAM and ROM only.
                    ImGui::SameLine();
                    ImGui::TextUnformatted("at $");
                    ImGui::SameLine(0.0f, 0.0f);
                    ImGui::SetNextItemWidth(80.0f);
                    ImGui::InputText("##cond_mem", m_addCondMemAddr, sizeof(m_addCondMemAddr),
                                     ImGuiInputTextFlags_CharsHexadecimal);
                    if (ImGui::IsItemHovered())
                        ImGui::SetTooltip("The byte, word or long at this address is compared.\n"
                                          "RAM and ROM only: a custom register never matches.");
                    ImGui::SameLine();
                    ImGui::SetNextItemWidth(40.0f);
                    ImGui::Combo("##cond_memsz", &m_addCondMemSize, kCondMemSizes, 3);
                }
                ImGui::SameLine();
                ImGui::SetNextItemWidth(48.0f);
                ImGui::Combo("##cond_oper", &m_addCondOperIndex, kCondOpers,
                             IM_ARRAYSIZE(kCondOpers));
                ImGui::SameLine();
                ImGui::TextUnformatted("$");
                ImGui::SameLine(0.0f, 0.0f);
                ImGui::SetNextItemWidth(80.0f);
                ImGui::InputText("##cond_val", m_addCondValue, sizeof(m_addCondValue),
                                 ImGuiInputTextFlags_CharsHexadecimal);
                ImGui::SameLine();
                ImGui::TextUnformatted("& $");
                ImGui::SameLine(0.0f, 0.0f);
                ImGui::SetNextItemWidth(80.0f);
                ImGui::InputText("##cond_mask", m_addCondMask, sizeof(m_addCondMask),
                                 ImGuiInputTextFlags_CharsHexadecimal);
                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip(
                        "AND-mask applied before the compare: (reg & mask) %s value.\n"
                        "Leave blank for no mask (FFFFFFFF).",
                        kCondOpers[m_addCondOperIndex]);
                ImGui::Unindent();
            }

            ImGui::TextUnformatted("Ignore count:");
            ImGui::SameLine();
            ImGui::SetNextItemWidth(70.0f);
            ImGui::InputText("##ignore", m_addIgnoreCount, sizeof(m_addIgnoreCount),
                             ImGuiInputTextFlags_CharsDecimal);
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("Skip this many hits before breaking (0 = break immediately).");

            ImGui::Checkbox("One-shot (remove after first hit)", &m_addOneShot);
        }

        // Address field (raw-address mode, or PC breakpoints).
        const bool manualAddr = !(isWatchpoint && m_addUseRegister);
        if (manualAddr) {
            ImGui::Text("Address (hex):");
            ImGui::SetNextItemWidth(-1.0f);
            if (ImGui::IsWindowAppearing())
                ImGui::SetKeyboardFocusHere();
            enterPressed = ImGui::InputText("##bp_addr", m_addAddress, sizeof(m_addAddress),
                                            ImGuiInputTextFlags_EnterReturnsTrue);
        }

        // Resolve the effective target + width.
        std::string addrStr;
        int sizeBytes;
        std::string regName;
        if (selReg) {
            addrStr = FormatAddr8(selReg->address);
            sizeBytes = selReg->size;
            regName = selReg->name;
        } else {
            addrStr = m_addAddress;
            if (!isWatchpoint) {
                sizeBytes = 2;
            } else if (m_addSizeIndex == 3) {
                // Custom range: an unparseable or empty length falls back to a word so the
                // Add button stays usable while the field is being typed.
                auto len = ParseHexAddress(m_addLength);
                sizeBytes = (len && *len > 0) ? static_cast<int>(*len) : 2;
            } else {
                sizeBytes = kSizeBytes[m_addSizeIndex];
            }
        }
        const std::string normAddr = m_model.NormalizeAddress(addrStr);
        const bool addrOk = !normAddr.empty();

        // Value validity (only gates Add when the condition is enabled).
        uint32_t valNum = 0;
        bool valOk = true;
        if (isWatchpoint && m_addValueEnabled) {
            if (auto v = ParseHexAddress(m_addValue))
                valNum = *v;
            else
                valOk = false;
        }

        // Watchpoint access conditions.
        core::WatchCondition addCond;
        bool addCondOk = true;
        if (isWatchpoint) {
            addCond.changedOnly = m_addChangedOnly;
            static const int kAccessBytes[] = {0, 1, 2, 4};
            addCond.accessSize = kAccessBytes[std::clamp(m_addAccessSizeIndex, 0, 3)];
            if (m_addOldEnabled) {
                if (auto v = ParseHexAddress(m_addOld)) {
                    addCond.oldEnabled = true;
                    addCond.oldValue = *v;
                } else {
                    addCondOk = false;
                }
            }
            if (m_addValueMask[0] != '\0') {
                if (auto v = ParseHexAddress(m_addValueMask))
                    addCond.valueMask = *v;
                else
                    addCondOk = false;
            }
            if (m_addAddrMaskEnabled) {
                if (auto v = ParseHexAddress(m_addAddrMask)) {
                    addCond.addrMaskEnabled = true;
                    addCond.addrMask = *v;
                } else {
                    addCondOk = false;
                }
            }
            if (m_addPcEnabled) {
                if (auto v = ParseHexAddress(m_addPc)) {
                    addCond.pcEnabled = true;
                    addCond.pc = *v;
                } else {
                    addCondOk = false;
                }
            }
        }

        // Smart PC condition validity + parsed ignore-count.
        uint32_t condValNum = 0;
        uint32_t condMaskNum = 0xFFFFFFFFu;
        bool condOk = true;
        std::string condRegToken;
        if (!isWatchpoint && m_addCondEnabled) {
            if (auto v = ParseHexAddress(m_addCondValue))
                condValNum = *v;
            else
                condOk = false;
            if (m_addCondRegIndex == kCondMemoryIndex) {
                if (auto a = ParseHexAddress(m_addCondMemAddr))
                    condRegToken = fmt::format("M{:08X}.{}", *a,
                                               kCondMemSizes[std::clamp(m_addCondMemSize, 0, 2)]);
                else
                    condOk = false;
            } else {
                condRegToken = kCondRegs[m_addCondRegIndex];
            }
            if (m_addCondMask[0] != '\0') {
                if (auto m = ParseHexAddress(m_addCondMask))
                    condMaskNum = *m;
                else
                    condOk = false;
            }
        }
        int ignoreNum = 0;
        if (!isWatchpoint && m_addIgnoreCount[0] != '\0')
            ignoreNum = std::atoi(m_addIgnoreCount);

        // Size hint — the trap commonly missed by 2 bytes on a copper MOVE.
        if (isWatchpoint && addrOk) {
            if (auto a = ParseHexAddress(normAddr)) {
                if (addCond.addrMaskEnabled)
                    ImGui::TextDisabled("Breaks on any address with (addr & $%06X) == $%06X",
                                        addCond.addrMask, *a & addCond.addrMask);
                else
                    ImGui::TextDisabled("Breaks on access to [$%08X, $%08X)", *a, *a + sizeBytes);
            }
        }

        if (ImGui::IsKeyPressed(ImGuiKey_Escape)) {
            m_showAddPopup = false;
            ImGui::CloseCurrentPopup();
        }

        ImGui::Spacing();
        ImGui::BeginDisabled(!addrOk || !valOk || !condOk || !addCondOk);
        if (ImGui::Button("Add", ImVec2(80, 0)) ||
            (enterPressed && addrOk && valOk && condOk && addCondOk)) {
            if (m_addTypeIndex == 0) {
                const bool smart = m_addCondEnabled || ignoreNum > 0 || m_addOneShot;
                if (smart) {
                    if (auto a = ParseHexAddress(normAddr))
                        m_model.AddSmartBreakpointAt(*a, m_addCondEnabled, condRegToken,
                                                     kCondOpers[m_addCondOperIndex], condValNum,
                                                     condMaskNum, ignoreNum, m_addOneShot);
                } else {
                    m_model.ExecuteAdd(addrStr, "PC");
                }
            } else {
                static const char* kTypeNames[] = {"PC", "Read", "Write", "R+W", "Exec"};
                static const char* kSourceTokens[] = {"CPU", "COP", "BLT", "DMA", "ALL"};
                if (m_addLogOnly || addCond.Any()) {
                    // Log mode and the access conditions carry state the plain ExecuteAdd
                    // path does not, so build the spec and go through the full watchpoint API.
                    core::WatchpointSpec spec;
                    if (auto a = ParseHexAddress(normAddr))
                        spec.addr = *a;
                    spec.len = static_cast<uint32_t>(sizeBytes > 0 ? sizeBytes : 2);
                    BreakpointModel::TypeToAccess(kTypeNames[m_addTypeIndex], spec.read, spec.write,
                                                  spec.exec);
                    spec.source = kSourceTokens[m_addSourceIndex];
                    spec.valueEnabled = m_addValueEnabled;
                    spec.value = valNum;
                    spec.cond = addCond;
                    spec.logOnly = m_addLogOnly;
                    spec.maxHits = m_addMaxHits[0] != '\0'
                                       ? static_cast<uint32_t>(std::atoi(m_addMaxHits))
                                       : 0;
                    std::string err;
                    m_model.AddWatchpoint(spec, err);
                } else {
                    m_model.ExecuteAdd(addrStr, kTypeNames[m_addTypeIndex], sizeBytes,
                                       kSourceTokens[m_addSourceIndex], m_addValueEnabled, valNum,
                                       regName);
                }
            }
            m_showAddPopup = false;
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndDisabled();
        ImGui::SameLine();
        if (ImGui::Button("Cancel", ImVec2(80, 0))) {
            m_showAddPopup = false;
            ImGui::CloseCurrentPopup();
        }

        if (manualAddr && !addrOk && m_addAddress[0] != '\0')
            ImGui::TextColored(ImVec4(1.0f, 0.4f, 0.4f, 1.0f), "Invalid hex address");
        else if (isWatchpoint && m_addValueEnabled && !valOk)
            ImGui::TextColored(ImVec4(1.0f, 0.4f, 0.4f, 1.0f), "Invalid hex value");
        else if (isWatchpoint && !addCondOk)
            ImGui::TextColored(ImVec4(1.0f, 0.4f, 0.4f, 1.0f), "Invalid hex in a condition");

        ImGui::EndPopup();
    }
}

void BreakpointsView::DrawExceptionAndBeamSection()
{
    const bool emuRunning = m_emulatorView.IsRunning();
    auto* emu = emuRunning ? m_emulatorView.GetEmulator() : nullptr;
    const bool excAvail = emu && emu->HasExceptionBreak();
    const bool beamAvail = emu && emu->HasBeamBreak();

    if (ImGui::CollapsingHeader("Exceptions / Raster")) {
        // --- CPU exception vectors ---
        struct Vec
        {
            const char* label;
            int vec;
        };
        static const Vec kVecs[] = {
            {"Bus", 2},   {"Address", 3},   {"Illegal", 4}, {"ZeroDiv", 5}, {"CHK", 6},
            {"TRAPV", 7}, {"Privilege", 8}, {"Trace", 9},   {"Line-A", 10}, {"Line-F", 11},
        };
        ImGui::BeginDisabled(!excAvail);
        ImGui::TextUnformatted("Break on CPU exception:");
        uint64_t newMask = m_model.GetExceptionMask();
        int col = 0;
        for (const auto& v : kVecs) {
            bool on = (m_model.GetExceptionMask() >> v.vec) & 1u;
            if (ImGui::Checkbox(v.label, &on)) {
                if (on)
                    newMask |= (1ull << v.vec);
                else
                    newMask &= ~(1ull << v.vec);
            }
            if (++col % 4 != 0)
                ImGui::SameLine();
        }
        if (col % 4 != 0)
            ImGui::NewLine();
        if (newMask != m_model.GetExceptionMask())
            m_model.SetExceptionMask(newMask);
        ImGui::EndDisabled();
        if (!excAvail)
            ImGui::TextDisabled("(needs a rebuilt core)");

        ImGui::Separator();

        // --- Raster (beam) break ---
        ImGui::BeginDisabled(!beamAvail);
        bool beamOn = m_model.GetBeamVpos() >= 0;
        if (ImGui::Checkbox("Break at scanline", &beamOn)) {
            if (beamOn)
                m_model.SetBeamBreak(m_model.GetBeamVpos() >= 0 ? m_model.GetBeamVpos() : 0,
                                     m_model.GetBeamHpos());
            else
                m_model.SetBeamBreak(-1, -1);
        }
        if (beamOn) {
            ImGui::SameLine();
            int vp = m_model.GetBeamVpos() < 0 ? 0 : m_model.GetBeamVpos();
            ImGui::SetNextItemWidth(80.0f);
            if (ImGui::InputInt("##beamline", &vp)) {
                if (vp < 0)
                    vp = 0;
                if (vp > 624)
                    vp = 624;
                m_model.SetBeamBreak(vp, m_model.GetBeamHpos());
            }
            ImGui::SameLine();
            ImGui::TextUnformatted("clock");
            ImGui::SameLine();
            // -1 means "anywhere on the line". The raster overlay sets an exact colour clock, so
            // it has to be visible and editable here or the armed breakpoint would be misreported.
            int hp = m_model.GetBeamHpos();
            ImGui::SetNextItemWidth(80.0f);
            if (ImGui::InputInt("##beamclock", &hp)) {
                if (hp < -1)
                    hp = -1;
                if (hp > 227)
                    hp = 227;
                m_model.SetBeamBreak(m_model.GetBeamVpos(), hp);
            }
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("Colour clock within the scanline (0-227). "
                                  "-1 breaks anywhere on the line.");
            ImGui::SameLine();
            ImGui::TextDisabled("(one-shot)");
        }
        ImGui::EndDisabled();
        if (!beamAvail)
            ImGui::TextDisabled("(needs a rebuilt core)");
    }
}

void BreakpointsView::DrawKprintfSection()
{
    auto* store = m_model.GetKprintfBreakpoints();

    if (!ImGui::CollapsingHeader("KPrintF text"))
        return;

    if (!store) {
        ImGui::TextDisabled("(no emulator instance)");
        return;
    }

    ImGui::TextDisabled("Break when the program's serial debug output (KPrintF) matches:");

    static const char* kMatchModes[] = {"Contains", "Exact", "Starts with", "Regex"};
    static const core::KprintfMatch kMatchValues[] = {
        core::KprintfMatch::Contains, core::KprintfMatch::Exact, core::KprintfMatch::Prefix,
        core::KprintfMatch::Regex};

    ImGui::SetNextItemWidth(110.0f);
    ImGui::Combo("##kp_mode", &m_kprintfMatchIndex, kMatchModes, IM_ARRAYSIZE(kMatchModes));
    ImGui::SameLine();
    ImGui::SetNextItemWidth(-90.0f);
    const bool entered =
        ImGui::InputTextWithHint("##kp_text", "text to match", m_kprintfText, sizeof(m_kprintfText),
                                 ImGuiInputTextFlags_EnterReturnsTrue);
    ImGui::SameLine();
    const bool canAdd = m_kprintfText[0] != '\0';
    ImGui::BeginDisabled(!canAdd);
    const bool addClicked = ImGui::Button(ICON_FA_PLUS " Add##kp");
    ImGui::EndDisabled();

    ImGui::Checkbox("Match case", &m_kprintfCaseSensitive);
    ImGui::SameLine();
    ImGui::Checkbox("One-shot##kp", &m_kprintfOneShot);
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Remove the trap once it has fired.");

    if ((addClicked || (entered && canAdd)) && canAdd) {
        const int id = store->Add(m_kprintfText, kMatchValues[m_kprintfMatchIndex],
                                  m_kprintfCaseSensitive, m_kprintfOneShot);
        m_kprintfAddFailed = (id == 0);
        if (id != 0)
            m_kprintfText[0] = '\0';
    }
    if (m_kprintfAddFailed) {
        ImGui::TextColored(ImVec4(1.0f, 0.4f, 0.4f, 1.0f), m_kprintfMatchIndex == 3
                                                               ? "Duplicate rule or invalid regex"
                                                               : "That rule already exists");
    }

    const auto& entries = store->Entries();
    if (entries.empty()) {
        ImGui::TextDisabled("No KPrintF traps set.");
        return;
    }

    constexpr ImGuiTableFlags kpFlags = ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                                        ImGuiTableFlags_SizingFixedFit | kAdjustableColumns;
    PushFontRole(FontRole::Code);
    if (ImGui::BeginTable("##kptable", 5, kpFlags)) {
        ImGui::TableSetupColumn("On", ImGuiTableColumnFlags_WidthFixed, 26.0f);
        ImGui::TableSetupColumn("Match", ImGuiTableColumnFlags_WidthFixed, 74.0f);
        ImGui::TableSetupColumn("Text", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("Hits", ImGuiTableColumnFlags_WidthFixed, 44.0f);
        ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed | ImGuiTableColumnFlags_NoHide,
                                26.0f);
        ImGui::TableHeadersRow();

        // Mutations are deferred so the table iteration isn't invalidated mid-draw.
        int toggleId = 0, removeId = 0;
        bool toggleTo = false;
        for (const auto& e : entries) {
            ImGui::TableNextRow();
            ImGui::PushID(e.id);

            ImGui::TableSetColumnIndex(0);
            bool on = e.enabled;
            if (ImGui::Checkbox("##kp_en", &on)) {
                toggleId = e.id;
                toggleTo = on;
            }

            ImGui::TableSetColumnIndex(1);
            ImGui::TextUnformatted(core::KprintfBreakpoints::MatchName(e.match));
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip(
                    "%s match, case %s%s", core::KprintfBreakpoints::MatchName(e.match),
                    e.caseSensitive ? "sensitive" : "insensitive", e.oneShot ? ", one-shot" : "");
            }

            ImGui::TableSetColumnIndex(2);
            ImGui::TextUnformatted(e.text.c_str());
            if (!e.lastLine.empty() && ImGui::IsItemHovered())
                ImGui::SetTooltip("Last match: %s", e.lastLine.c_str());

            ImGui::TableSetColumnIndex(3);
            if (e.hits > 0)
                ImGui::Text("%llu", (unsigned long long)e.hits);
            else
                ImGui::TextDisabled("0");

            ImGui::TableSetColumnIndex(4);
            if (ImGui::SmallButton(ICON_FA_XMARK))
                removeId = e.id;

            ImGui::PopID();
        }
        ImGui::EndTable();

        if (toggleId != 0)
            store->SetEnabled(toggleId, toggleTo);
        if (removeId != 0)
            store->Remove(removeId);
    }
    PopFontRole();

    if (ImGui::Button(ICON_FA_TRASH " Clear##kp"))
        store->Clear();
    ImGui::SameLine();
    if (ImGui::Button("Reset hits##kp"))
        store->ResetHits();

    // Most recent match across all rules — this is the line that stopped execution.
    if (auto* emu = m_emulatorView.GetEmulator()) {
        core::KprintfHit hit;
        if (emu->GetLastKprintfHit(hit)) {
            ImGui::Separator();
            ImGui::TextColored(ImVec4(0.9f, 0.75f, 0.35f, 1.0f), "Last match: %s",
                               hit.line.c_str());
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("Matched rule: \"%s\" (%s)", hit.text.c_str(),
                                  core::KprintfBreakpoints::MatchName(hit.match));
        }
    }
}

void BreakpointsView::DrawLastHitStatus()
{
    ImGui::Separator();

    const auto& entries = m_model.GetEntries();
    const std::string& lastHitAddr = m_model.GetLastHitAddress();
    const HitInfo* lastHit = lastHitAddr.empty() ? nullptr : m_model.GetLastHit(lastHitAddr);
    if (!lastHit) {
        // Say why there is nothing to report rather than a bare "no hit yet", which reads like a
        // fault when the real answer is "nothing is armed" or "it hasn't run into one".
        size_t armed = 0;
        for (const auto& e : entries)
            if (e.enabled)
                ++armed;
        if (entries.empty())
            ImGui::TextDisabled("No breakpoints set");
        else if (armed == 0)
            ImGui::TextDisabled("%zu breakpoint%s, none enabled", entries.size(),
                                entries.size() == 1 ? "" : "s");
        else
            ImGui::TextDisabled("%zu breakpoint%s armed - none hit yet", armed,
                                armed == 1 ? "" : "s");
        return;
    }
    const HitInfo& h = *lastHit;

    // A coloured dot keyed to the source makes the agent scannable at a glance.
    const bool cpu = h.source.empty() || h.source.rfind("CPU", 0) == 0;
    ImU32 dot = cpu ? IM_COL32(120, 200, 120, 255) : IM_COL32(230, 170, 80, 255);
    ImVec2 p = ImGui::GetCursorScreenPos();
    float r = ImGui::GetTextLineHeight() * 0.3f;
    ImGui::GetWindowDrawList()->AddCircleFilled(
        {p.x + r + 1.0f, p.y + ImGui::GetTextLineHeight() * 0.5f}, r, dot);
    ImGui::Dummy(ImVec2(r * 2.0f + 6.0f, 0));
    ImGui::SameLine();

    // Hit count, when the same breakpoint has fired more than once. Repeats are the useful
    // signal in a loop, and the count is otherwise only visible in the table's Hits column.
    char times[32] = {};
    if (h.hitCount > 1)
        snprintf(times, sizeof(times), "  x%llu", (unsigned long long)h.hitCount);

    if (h.pcBreak) {
        std::string file;
        uint32_t line = 0;
        if (m_sourceResolver && m_sourceResolver(h.pc, file, line) && !file.empty())
            ImGui::Text("Last hit: PC $%08X  (%s:%u)%s", h.pc, file.c_str(), line, times);
        else
            ImGui::Text("Last hit: PC $%08X%s", h.pc, times);
        return;
    }

    // Resolve a friendly name for the hit address: register (e.g. COLOR00) else raw hex.
    std::string regName = WatchRegisterNameAt(h.accessAddr);
    char addrLabel[40];
    if (!regName.empty())
        snprintf(addrLabel, sizeof(addrLabel), "%s ($%08X)", regName.c_str(), h.accessAddr);
    else
        snprintf(addrLabel, sizeof(addrLabel), "$%08X", h.accessAddr);

    const char* src = h.source.empty() ? "CPU" : h.source.c_str();
    const char* verb = (h.rwi & 2) ? "wrote" : ((h.rwi & 1) ? "read" : "hit");

    if (h.rwi & 2)
        ImGui::Text("Last hit: %s %s %s $%X  (PC $%08X)%s", src, verb, addrLabel, h.value, h.pc,
                    times);
    else
        ImGui::Text("Last hit: %s %s %s  (PC $%08X)%s", src, verb, addrLabel, h.pc, times);
}

} // namespace adm::ui
