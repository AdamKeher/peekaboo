#include "FaultInjectionView.h"
#include "../../core/CoreWords.h"

#include <algorithm>
#include <cstdlib>
#include <vector>

#include <fmt/format.h>
#include <imgui.h>
#include <imgui_stdlib.h>

#include "../../core/HexUtil.h"
#include "../IconsFontAwesome6.h"

namespace adm::ui {

namespace {

std::string DiskWhere(const core::DiskFaultRule& r)
{
    std::string where = r.drive < 0 ? "any drive" : fmt::format("DF{}", r.drive);
    if (r.cylLo >= 0 || r.cylHi >= 0) {
        const int lo = r.cylLo < 0 ? 0 : r.cylLo;
        where += r.cylHi < 0     ? fmt::format(", cyl {}-", lo)
                 : r.cylHi == lo ? fmt::format(", cyl {}", lo)
                                 : fmt::format(", cyl {}-{}", lo, r.cylHi);
    }
    if (r.side >= 0)
        where += fmt::format(", side {}", r.side);
    return where;
}

} // namespace

void FaultInjectionView::Draw()
{
    if (!m_isOpen)
        return;
    ImGuiWindowFlags flags = ImGuiWindowFlags_None;
    if (m_noFocusOnAppearing) {
        flags |= ImGuiWindowFlags_NoFocusOnAppearing;
        m_noFocusOnAppearing = false;
    }
    ImGui::SetNextWindowSize(ImVec2(560, 460), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin(ICON_FA_FLASK " Fault Injection###FaultInjection", &m_isOpen, flags)) {
        ImGui::End();
        return;
    }

    const core::FaultStatus status = m_emu ? m_emu->GetFaultStatus() : core::FaultStatus{};
    const bool usable = m_emu && m_emu->IsGameLoaded() && status.supported;
    const int rows = static_cast<int>(m_selBus ? status.bus.size() : status.disk.size());
    if (m_selIndex >= rows)
        m_selIndex = -1;

    ImGui::BeginDisabled(!usable);
    DrawTable(status);
    ImGui::Spacing();
    DrawEditor(status);
    ImGui::EndDisabled();

    ImGui::Separator();
    if (!m_message.empty())
        ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.4f, 1.0f), "%s", m_message.c_str());
    if (m_emu && m_emu->IsGameLoaded() && !status.supported)
        ImGui::TextWrapped(
            "%s", adm::core::CoreWords("The loaded core has no fault injection (PuAE 1.131.2 or "
                                       "later).")
                      .c_str());
    ImGui::TextWrapped("%s", core::DescribeLastBusFault(status.last).c_str());
    ImGui::End();
}

void FaultInjectionView::DrawTable(const core::FaultStatus& status)
{
    const float rowsHigh = ImGui::GetTextLineHeightWithSpacing() * 8.0f;
    constexpr ImGuiTableFlags kFlags = ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV |
                                       ImGuiTableFlags_ScrollY | ImGuiTableFlags_Resizable;
    if (!ImGui::BeginTable("##faults", 5, kFlags, ImVec2(0.0f, rowsHigh)))
        return;
    ImGui::TableSetupScrollFreeze(0, 1);
    ImGui::TableSetupColumn("Id", ImGuiTableColumnFlags_WidthFixed);
    ImGui::TableSetupColumn("Fault", ImGuiTableColumnFlags_WidthFixed);
    ImGui::TableSetupColumn("Where", ImGuiTableColumnFlags_WidthStretch);
    ImGui::TableSetupColumn("Access / rate", ImGuiTableColumnFlags_WidthFixed);
    ImGui::TableSetupColumn("Hits", ImGuiTableColumnFlags_WidthFixed);
    ImGui::TableHeadersRow();

    auto row = [&](bool bus, int i, const std::string& id, const char* fault,
                   const std::string& where, const std::string& how, uint32_t hits) {
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        const bool selected = m_selBus == bus && m_selIndex == i;
        if (ImGui::Selectable(fmt::format("{}##{}", id, id).c_str(), selected,
                              ImGuiSelectableFlags_SpanAllColumns))
            Select(status, bus, i);
        ImGui::TableNextColumn();
        ImGui::TextUnformatted(fault);
        ImGui::TableNextColumn();
        ImGui::TextUnformatted(where.c_str());
        ImGui::TableNextColumn();
        ImGui::TextUnformatted(how.c_str());
        ImGui::TableNextColumn();
        ImGui::Text("%u", hits);
    };
    for (size_t i = 0; i < status.bus.size(); ++i) {
        const auto& r = status.bus[i];
        row(true, static_cast<int>(i), fmt::format("B{}", i + 1), "bus error",
            fmt::format("${:08X}-${:08X}", r.start, r.end - 1), core::FaultAccessLetters(r.access),
            r.hits);
    }
    for (size_t i = 0; i < status.disk.size(); ++i) {
        const auto& r = status.disk[i];
        row(false, static_cast<int>(i), fmt::format("D{}", i + 1), core::DiskFaultKindName(r.kind),
            DiskWhere(r), core::FaultRateText(r.ratePpm), r.hits);
    }
    ImGui::EndTable();
}

void FaultInjectionView::DrawEditor(const core::FaultStatus& status)
{
    const float label = ImGui::GetFontSize() * 7.0f;
    const float field = ImGui::GetFontSize() * 10.0f;
    auto rowLabel = [&](const char* text) {
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(text);
        ImGui::SameLine(label);
        ImGui::SetNextItemWidth(field);
    };

    rowLabel("Kind");
    ImGui::Combo("##kind", &m_kind, "Bus error\0Floppy\0");
    if (m_kind == 0) {
        rowLabel("First byte");
        ImGui::InputText("##start", &m_start, ImGuiInputTextFlags_CharsUppercase);
        rowLabel("Last byte");
        ImGui::InputText("##last", &m_last, ImGuiInputTextFlags_CharsUppercase);
        rowLabel("Accesses");
        ImGui::Checkbox("Read", &m_read);
        ImGui::SameLine();
        ImGui::Checkbox("Write", &m_write);
        ImGui::SameLine();
        ImGui::Checkbox("Fetch", &m_fetch);
    } else {
        rowLabel("Fault");
        ImGui::Combo("##diskfault", &m_diskFault, "Corrupt\0No sync\0Drop write\0");
        rowLabel("Rate %");
        ImGui::InputFloat("##rate", &m_ratePct, 1.0f, 10.0f, "%.4g");
        m_ratePct = std::clamp(m_ratePct, 0.0f, 100.0f);
        rowLabel("Drive");
        ImGui::Combo("##drive", &m_drive, "Any\0DF0\0DF1\0DF2\0DF3\0");
        rowLabel("Cylinders");
        ImGui::Checkbox("All##cyls", &m_allCyls);
        ImGui::BeginDisabled(m_allCyls);
        ImGui::SameLine();
        ImGui::SetNextItemWidth(field * 0.45f);
        ImGui::InputInt("##cyllo", &m_cylLo, 0);
        ImGui::SameLine();
        ImGui::TextUnformatted("-");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(field * 0.45f);
        ImGui::InputInt("##cylhi", &m_cylHi, 0);
        ImGui::EndDisabled();
        m_cylLo = std::clamp(m_cylLo, 0, 255);
        m_cylHi = std::clamp(m_cylHi, m_cylLo, 255);
        rowLabel("Side");
        ImGui::Combo("##side", &m_side,
                     "Either\0"
                     "0\0"
                     "1\0");
        rowLabel("Seed");
        ImGui::InputText("##seed", &m_seed, ImGuiInputTextFlags_CharsDecimal);
    }

    ImGui::Spacing();
    if (ImGui::Button(ICON_FA_PLUS " Add"))
        Commit(status, -1);
    ImGui::SameLine();
    const bool sameKind = m_selIndex >= 0 && m_selBus == (m_kind == 0);
    ImGui::BeginDisabled(!sameKind);
    if (ImGui::Button(ICON_FA_CHECK " Apply"))
        Commit(status, m_selIndex);
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(m_selIndex < 0);
    if (ImGui::Button(ICON_FA_TRASH " Remove"))
        Remove(status);
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(status.bus.empty() && status.disk.empty());
    if (ImGui::Button(ICON_FA_ERASER " Clear all") && m_emu) {
        std::string error;
        if (!m_emu->SetBusFaults({}, error) || !m_emu->SetDiskFaults({}, status.seed, error))
            m_message = error;
        else
            m_message.clear();
        m_selIndex = -1;
    }
    ImGui::EndDisabled();
}

void FaultInjectionView::Select(const core::FaultStatus& status, bool bus, int index)
{
    m_selBus = bus;
    m_selIndex = index;
    m_message.clear();
    if (bus) {
        const auto& r = status.bus[static_cast<size_t>(index)];
        m_kind = 0;
        m_start = fmt::format("${:08X}", r.start);
        m_last = fmt::format("${:08X}", r.end - 1);
        m_read = r.access & core::kFaultRead;
        m_write = r.access & core::kFaultWrite;
        m_fetch = r.access & core::kFaultFetch;
    } else {
        const auto& r = status.disk[static_cast<size_t>(index)];
        m_kind = 1;
        m_diskFault = static_cast<int>(r.kind) - 1;
        m_ratePct = static_cast<float>(r.ratePpm / 10000.0);
        m_drive = r.drive + 1;
        m_allCyls = r.cylLo < 0 && r.cylHi < 0;
        if (!m_allCyls) {
            m_cylLo = std::max(r.cylLo, 0);
            m_cylHi = r.cylHi < 0 ? 255 : r.cylHi;
        }
        m_side = r.side + 1;
        m_seed = fmt::format("{}", status.seed);
    }
}

bool FaultInjectionView::BuildBus(core::BusFaultRule& out)
{
    const auto start = core::ParseHexAddress(m_start);
    const auto last = core::ParseHexAddress(m_last);
    if (!start || !last || *last < *start || *last == 0xFFFFFFFFu) {
        m_message = "First and last byte: hex addresses, first <= last";
        return false;
    }
    const uint32_t access = (m_read ? core::kFaultRead : 0u) | (m_write ? core::kFaultWrite : 0u) |
                            (m_fetch ? core::kFaultFetch : 0u);
    if (!access) {
        m_message = "Choose at least one access";
        return false;
    }
    out = {};
    out.start = *start;
    out.end = *last + 1;
    out.access = access;
    return true;
}

bool FaultInjectionView::BuildDisk(core::DiskFaultRule& out)
{
    out = {};
    out.kind = static_cast<core::DiskFaultKind>(m_diskFault + 1);
    out.ratePpm = static_cast<uint32_t>(m_ratePct * 10000.0f + 0.5f);
    out.drive = m_drive - 1;
    if (!m_allCyls) {
        out.cylLo = m_cylLo;
        out.cylHi = m_cylHi;
    }
    out.side = m_side - 1;
    return true;
}

void FaultInjectionView::Commit(const core::FaultStatus& status, int index)
{
    if (!m_emu)
        return;
    std::string error;
    bool ok = false;
    if (m_kind == 0) {
        core::BusFaultRule rule;
        if (!BuildBus(rule))
            return;
        auto rules = status.bus;
        if (index >= 0)
            rules[static_cast<size_t>(index)] = rule;
        else
            rules.push_back(rule);
        ok = m_emu->SetBusFaults(rules, error);
        if (ok) {
            m_selBus = true;
            m_selIndex = index >= 0 ? index : static_cast<int>(rules.size()) - 1;
        }
    } else {
        core::DiskFaultRule rule;
        BuildDisk(rule);
        char* end = nullptr;
        const uint64_t seed = std::strtoull(m_seed.c_str(), &end, 10);
        if (m_seed.empty() || *end) {
            m_message = "Seed: a decimal number";
            return;
        }
        auto rules = status.disk;
        if (index >= 0)
            rules[static_cast<size_t>(index)] = rule;
        else
            rules.push_back(rule);
        ok = m_emu->SetDiskFaults(rules, seed, error);
        if (ok) {
            m_selBus = false;
            m_selIndex = index >= 0 ? index : static_cast<int>(rules.size()) - 1;
        }
    }
    m_message = ok ? std::string() : error;
}

void FaultInjectionView::Remove(const core::FaultStatus& status)
{
    if (!m_emu || m_selIndex < 0)
        return;
    std::string error;
    bool ok = false;
    if (m_selBus) {
        auto rules = status.bus;
        rules.erase(rules.begin() + m_selIndex);
        ok = m_emu->SetBusFaults(rules, error);
    } else {
        auto rules = status.disk;
        rules.erase(rules.begin() + m_selIndex);
        ok = m_emu->SetDiskFaults(rules, status.seed, error);
    }
    m_message = ok ? std::string() : error;
    m_selIndex = -1;
}

} // namespace adm::ui
