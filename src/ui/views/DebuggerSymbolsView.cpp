#include "DebuggerSymbolsView.h"

#include "../AddressLink.h"
#include "../FontRoles.h"
#include "../TableLayout.h"
#include "AddressActions.h"

#include <imgui.h>

#include <algorithm>
#include <cstdio>

namespace adm::ui {

namespace {

enum Column { kColName, kColAddress, kColSize, kColKind, kColSection, kColCount };

// Code (functions and code labels) goes to the Disassembly window, everything else to Memory.
AddressDefault DefaultFor(const core::ProgramSymbol& sym)
{
    return sym.kind == core::ProgramSymbol::Kind::Function ||
                   sym.kind == core::ProgramSymbol::Kind::Label
               ? AddressDefault::Disasm
               : AddressDefault::Memory;
}

} // namespace

void DebuggerSymbolsView::RebuildView()
{
    m_view.clear();
    if (!m_symbols)
        return;
    m_filter.text = m_filterText;
    for (size_t i = 0; i < m_symbols->size(); ++i)
        if (m_filter.Matches((*m_symbols)[i]))
            m_view.push_back(i);

    const auto& syms = *m_symbols;
    const int col = m_sortColumn;
    const bool asc = m_sortAscending;
    std::stable_sort(m_view.begin(), m_view.end(), [&](size_t ia, size_t ib) {
        const auto& a = syms[ia];
        const auto& b = syms[ib];
        int c = 0;
        switch (col) {
            case kColName:
                c = a.name.compare(b.name);
                break;
            case kColAddress: {
                // Unplaced symbols sort after every placed one, whichever the direction.
                if (a.address.has_value() != b.address.has_value())
                    return a.address.has_value();
                const uint32_t va = a.address.value_or(a.link);
                const uint32_t vb = b.address.value_or(b.link);
                c = va < vb ? -1 : (va > vb ? 1 : 0);
                break;
            }
            case kColSize:
                c = a.size < b.size ? -1 : (a.size > b.size ? 1 : 0);
                break;
            case kColKind:
                c = static_cast<int>(a.kind) - static_cast<int>(b.kind);
                break;
            case kColSection:
                c = a.section.compare(b.section);
                break;
            default:
                break;
        }
        return asc ? c < 0 : c > 0;
    });
    m_viewDirty = false;
}

void DebuggerSymbolsView::Navigate(const core::ProgramSymbol& sym)
{
    if (!sym.address || !m_addrCtx)
        return;
    RunAddressDefaultAction(*sym.address, *m_addrCtx, AddressLinkHost::Window, DefaultFor(sym));
}

void DebuggerSymbolsView::Draw()
{
    if (!m_open)
        return;

    if (m_noFocus) {
        ImGui::SetNextWindowFocus();
        m_noFocus = false;
    }
    ImGui::SetNextWindowSize(ImVec2(560.0f, 420.0f), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin("Symbols##debugger", &m_open)) {
        ImGui::End();
        return;
    }

    size_t total = m_symbols ? m_symbols->size() : 0;
    bool any = total > 0;

    // ---- Filter row. Greyed rather than hidden while there is nothing to filter.
    ImGui::BeginDisabled(!any);
    ImGui::SetNextItemWidth(200.0f);
    if (ImGui::InputTextWithHint("##symfilter", "Filter", m_filterText, sizeof(m_filterText)))
        m_viewDirty = true;
    ImGui::SameLine();
    m_viewDirty |= ImGui::Checkbox("Functions", &m_filter.functions);
    ImGui::SameLine();
    m_viewDirty |= ImGui::Checkbox("Data", &m_filter.data);
    ImGui::SameLine();
    m_viewDirty |= ImGui::Checkbox("Labels", &m_filter.labels);
    ImGui::SameLine();
    m_viewDirty |= ImGui::Checkbox("User", &m_filter.userLabels);
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
        ImGui::SetTooltip("Labels put on addresses in the Annotations window.");
    ImGui::EndDisabled();

    // ---- Source row. Each button can replace the list *m_symbols points at, partway through
    // this Draw: the view is rebuilt from the new list before the table indexes it.
    if (ImGui::Button("Load Executable...") && onLoadExecutable) {
        onLoadExecutable();
        m_viewDirty = true;
    }
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Read the HUNK_SYMBOL table of a hunk executable (vasm, Devpac, ...)\n"
                          "and place it at the running program's seglist.");
    ImGui::SameLine();
    ImGui::BeginDisabled(!m_hunkLoaded);
    if (ImGui::Button("Locate") && onLocate) {
        onLocate();
        m_viewDirty = true;
    }
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
        ImGui::SetTooltip("Find the program in memory again: walk the seglist of the process\n"
                          "that is running now. Do it once the program has started.");
    ImGui::SameLine();
    if (ImGui::Button("Unload") && onUnloadExecutable) {
        onUnloadExecutable();
        m_viewDirty = true;
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    total = m_symbols ? m_symbols->size() : 0;
    any = total > 0;
    if (m_viewDirty)
        RebuildView();
    if (any)
        ImGui::TextDisabled("%zu of %zu  %s%s", m_view.size(), total, m_source.c_str(),
                            m_hunkLoaded && !m_hunkPlaced ? "  (not placed)" : "");
    else
        ImGui::TextDisabled("No symbols");

    // ---- The list. Drawn even when empty, so the window keeps its shape.
    PushFontRole(FontRole::Code);
    const ImGuiTableFlags flags = ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV |
                                  kAdjustableColumns | ImGuiTableFlags_ScrollY |
                                  ImGuiTableFlags_Sortable | ImGuiTableFlags_SizingStretchProp;
    if (ImGui::BeginTable("##symbols", kColCount, flags)) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_WidthStretch, 3.0f, kColName);
        ImGui::TableSetupColumn(
            "Address", ImGuiTableColumnFlags_WidthStretch | ImGuiTableColumnFlags_DefaultSort, 1.0f,
            kColAddress);
        ImGui::TableSetupColumn("Size", ImGuiTableColumnFlags_WidthStretch, 0.7f, kColSize);
        ImGui::TableSetupColumn("Kind", ImGuiTableColumnFlags_WidthStretch, 0.9f, kColKind);
        ImGui::TableSetupColumn("Section", ImGuiTableColumnFlags_WidthStretch, 1.0f, kColSection);
        ImGui::TableHeadersRow();

        if (ImGuiTableSortSpecs* sort = ImGui::TableGetSortSpecs(); sort && sort->SpecsDirty) {
            if (sort->SpecsCount > 0) {
                m_sortColumn = static_cast<int>(sort->Specs[0].ColumnUserID);
                m_sortAscending = sort->Specs[0].SortDirection == ImGuiSortDirection_Ascending;
            }
            sort->SpecsDirty = false;
            RebuildView();
        }

        ImGuiListClipper clipper;
        clipper.Begin(static_cast<int>(m_view.size()));
        while (any && clipper.Step()) {
            for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row) {
                const size_t idx = m_view[static_cast<size_t>(row)];
                if (idx >= m_symbols->size())
                    continue;
                const core::ProgramSymbol& sym = (*m_symbols)[idx];
                ImGui::PushID(static_cast<int>(idx));
                ImGui::TableNextRow();

                ImGui::TableSetColumnIndex(kColName);
                const bool selected = m_selected == static_cast<int>(idx);
                if (ImGui::Selectable(sym.name.c_str(), selected,
                                      ImGuiSelectableFlags_SpanAllColumns |
                                          ImGuiSelectableFlags_AllowOverlap |
                                          ImGuiSelectableFlags_AllowDoubleClick)) {
                    m_selected = static_cast<int>(idx);
                    if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
                        Navigate(sym);
                }
                if (ImGui::BeginPopupContextItem("##symctx")) {
                    m_selected = static_cast<int>(idx);
                    if (ImGui::MenuItem("Copy Name"))
                        ImGui::SetClipboardText(sym.name.c_str());
                    if (sym.address && m_addrCtx && m_addrCtx->valid()) {
                        ImGui::Separator();
                        DrawAddressMenuBody(*sym.address, *m_addrCtx, AddressLinkHost::Window,
                                            DefaultFor(sym));
                    }
                    ImGui::EndPopup();
                }

                ImGui::TableSetColumnIndex(kColAddress);
                if (sym.address && m_addrCtx && m_addrCtx->valid())
                    DrawAddressLink("sym", *sym.address, "$%08X", *m_addrCtx,
                                    AddressLinkHost::Window, DefaultFor(sym));
                else if (sym.address)
                    ImGui::Text("$%08X", *sym.address);
                else
                    ImGui::TextDisabled("+$%X", sym.link);

                ImGui::TableSetColumnIndex(kColSize);
                if (sym.size)
                    ImGui::Text("%u", sym.size);

                ImGui::TableSetColumnIndex(kColKind);
                ImGui::TextUnformatted(core::SymbolKindName(sym.kind));

                ImGui::TableSetColumnIndex(kColSection);
                ImGui::TextUnformatted(sym.section.c_str());

                ImGui::PopID();
            }
        }
        ImGui::EndTable();
    }
    PopFontRole();

    ImGui::End();
}

} // namespace adm::ui
