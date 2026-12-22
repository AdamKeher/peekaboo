#include "ChipChecksView.h"
#include "../../core/CoreWords.h"

#include <algorithm>
#include <fstream>

#include <fmt/format.h>
#include <imgui.h>

#include "../AddressLink.h"
#include "../FontRoles.h"
#include "../IconsFontAwesome6.h"
#include "../TableLayout.h"

namespace adm::ui {

namespace cc = core::chipcheck;
namespace smc = core::smc;

namespace {

constexpr int kKindCount = 11;  // cc::Kind runs 1..11
constexpr int kSmcFilter = 100; // kind filter: 100 + an smc::Kind
constexpr int kSmcKindCount = 2;

void FramesCell(uint32_t first, uint32_t last)
{
    if (first == last)
        ImGui::Text("%u", first);
    else
        ImGui::Text("%u-%u", first, last);
}

} // namespace

ChipChecksView::ChipChecksView(adm::AmigaEmulator* emu) : m_emu(emu)
{
    std::ifstream f("assets/custom_registers.json");
    if (f.is_open())
        m_regs = nlohmann::json::parse(f, nullptr, false);
    if (!m_regs.is_object())
        m_regs = nlohmann::json::object();
}

std::string ChipChecksView::RegName(uint16_t reg) const
{
    const std::string key = fmt::format("{:03X}", reg & 0x1FE);
    auto it = m_regs.find(key);
    if (it == m_regs.end() || !it->is_object())
        return {};
    auto n = it->find("name");
    return n != it->end() && n->is_string() ? n->get<std::string>() : std::string();
}

const std::string& ChipChecksView::Instruction(uint32_t pc)
{
    auto it = m_disasm.find(pc);
    if (it != m_disasm.end())
        return it->second;
    std::string text;
    char mnemo[128] = {0};
    char hex[64] = {0};
    uint32_t next = 0;
    if (m_emu && m_emu->Disassemble(pc, mnemo, sizeof(mnemo), hex, sizeof(hex), next)) {
        text = mnemo;
        const size_t s = text.find_first_not_of(' ');
        text = s == std::string::npos ? std::string() : text.substr(s);
    }
    return m_disasm.emplace(pc, std::move(text)).first->second;
}

ChipChecksView::Key ChipChecksView::KeyOf(const Row& r) const
{
    Key k;
    k.valid = true;
    k.smc = r.smc;
    if (r.smc) {
        const smc::RawEntry& e = m_smc.entries[r.index];
        k.kind = e.kind;
        k.source = e.source;
        k.pc = e.pc;
        k.where = e.source == smc::Cpu ? 0 : e.firstAddr >> 16;
    } else {
        const cc::RawEntry& e = m_cc.entries[r.index];
        k.kind = e.kind;
        k.source = e.source;
        k.write = e.write;
        k.pc = e.pc;
        k.where = e.reg;
    }
    return k;
}

void ChipChecksView::Refresh()
{
    if (!m_emu || !m_emu->GetChipChecks(m_cc))
        m_cc = {};
    if (!m_emu || !m_emu->GetSmc(m_smc))
        m_smc = {};
    m_disasm.clear();
    m_rows.clear();
    for (size_t i = 0; i < m_cc.entries.size(); ++i)
        m_rows.push_back({false, i, m_cc.entries[i].count});
    for (size_t i = 0; i < m_smc.entries.size(); ++i)
        m_rows.push_back({true, i, m_smc.entries[i].count});
    std::stable_sort(m_rows.begin(), m_rows.end(),
                     [](const Row& a, const Row& b) { return a.count > b.count; });
    m_selected = -1;
    if (m_selKey.valid) {
        for (size_t i = 0; i < m_rows.size(); ++i) {
            if (KeyOf(m_rows[i]) == m_selKey) {
                m_selected = static_cast<int>(i);
                break;
            }
        }
    }
}

void ChipChecksView::Draw()
{
    if (!m_isOpen)
        return;
    ImGuiWindowFlags flags = ImGuiWindowFlags_None;
    if (m_noFocusOnAppearing) {
        flags |= ImGuiWindowFlags_NoFocusOnAppearing;
        m_noFocusOnAppearing = false;
    }
    ImGui::SetNextWindowSize(ImVec2(760, 520), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin(ICON_FA_TRIANGLE_EXCLAMATION " Chipset Checks###Chipset Checks", &m_isOpen,
                      flags)) {
        ImGui::End();
        return;
    }

    const bool coreLoaded = m_emu && m_emu->IsCoreLoaded();
    const bool ccOk = m_emu && (!coreLoaded || m_emu->HasChipChecks());
    const bool smcOk = m_emu && (!coreLoaded || m_emu->HasSmc());
    const uint64_t run = m_emu ? m_emu->GetRunCount() : 0;
    if (run != m_lastRun) {
        m_lastRun = run;
        Refresh();
    }
    DrawToolbar(coreLoaded, ccOk, smcOk);

    // List on top, the selected finding below.
    const float detailH = ImGui::GetTextLineHeightWithSpacing() * 8.0f;
    const float tableH = std::max(ImGui::GetTextLineHeightWithSpacing() * 4.0f,
                                  ImGui::GetContentRegionAvail().y - detailH);
    // What the core is capturing (Refresh), not what was asked for: a machine that has not
    // taken a check yet finds nothing, and must not say it looked.
    const bool anyOn = m_cc.on || m_smc.on;
    const bool anyAsked = m_emu && (m_emu->IsChipChecks() || m_emu->IsSmc());
    ImGui::BeginDisabled(!coreLoaded || (!ccOk && !smcOk));
    if (ImGui::BeginChild("##findings", ImVec2(0, tableH), ImGuiChildFlags_None))
        DrawTable();
    ImGui::EndChild();
    ImGui::Separator();
    if (ImGui::BeginChild("##detail", ImVec2(0, 0), ImGuiChildFlags_None)) {
        if (m_selected >= 0 && m_selected < static_cast<int>(m_rows.size())) {
            const Row& r = m_rows[static_cast<size_t>(m_selected)];
            if (r.smc)
                DrawDetails(m_smc.entries[r.index]);
            else
                DrawDetails(m_cc.entries[r.index]);
        } else {
            ImGui::TextDisabled(m_rows.empty()
                                    ? (anyOn      ? "Nothing found so far."
                                       : anyAsked ? "The machine has not taken the checks yet."
                                                  : "Tick a check, then run the program.")
                                    : "Select a finding.");
        }
    }
    ImGui::EndChild();
    ImGui::EndDisabled();
    ImGui::End();
}

void ChipChecksView::DrawToolbar(bool coreLoaded, bool ccOk, bool smcOk)
{
    ImGui::BeginDisabled(!ccOk);
    bool ccOn = m_emu && m_emu->IsChipChecks();
    if (ImGui::Checkbox("Registers", &ccOn) && m_emu) {
        m_emu->SetChipChecks(ccOn);
        Refresh();
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(!smcOk);
    bool smcOn = m_emu && m_emu->IsSmc();
    if (ImGui::Checkbox("Self-modifying code", &smcOn) && m_emu) {
        m_emu->SetSmc(smcOn);
        Refresh();
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(m_rows.empty());
    if (ImGui::Button(ICON_FA_ERASER " Clear")) {
        m_emu->ClearChipChecks();
        m_emu->ClearSmc();
        Refresh();
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 15.0f);
    const char* preview = m_kindFilter == 0            ? "Every kind"
                          : m_kindFilter >= kSmcFilter ? smc::KindTitle(m_kindFilter - kSmcFilter)
                                                       : cc::KindTitle(m_kindFilter);
    if (ImGui::BeginCombo("##kind", preview)) {
        if (ImGui::Selectable("Every kind", m_kindFilter == 0))
            m_kindFilter = 0;
        ImGui::SeparatorText("Registers");
        for (int k = 1; k <= kKindCount; ++k) {
            if (ImGui::Selectable(cc::KindTitle(k), m_kindFilter == k))
                m_kindFilter = k;
        }
        ImGui::SeparatorText("Self-modifying code");
        for (int k = 1; k <= kSmcKindCount; ++k) {
            if (ImGui::Selectable(smc::KindTitle(k), m_kindFilter == kSmcFilter + k))
                m_kindFilter = kSmcFilter + k;
        }
        ImGui::EndCombo();
    }
    ImGui::SameLine();
    const size_t dropped = m_cc.dropped + m_smc.dropped;
    if (!ccOk && !smcOk)
        ImGui::TextDisabled("%s", adm::core::CoreWords("Needs core 1.114.0 or later").c_str());
    else if (!coreLoaded)
        ImGui::TextDisabled("No machine running");
    else if (dropped)
        ImGui::TextDisabled("%zu findings, %zu more did not fit", m_rows.size(), dropped);
    else
        ImGui::TextDisabled("%zu findings", m_rows.size());
    if (smcOn && coreLoaded && ImGui::IsItemHovered())
        ImGui::SetTooltip("%u words of code tracked", m_smc.codeWords);
}

void ChipChecksView::DrawPc(const char* id, uint32_t pc, bool code)
{
    if (m_addrCtx)
        DrawAddressLink(id, pc, "$%06X", *m_addrCtx, AddressLinkHost::Window,
                        code ? AddressDefault::Disasm : AddressDefault::Memory);
    else
        ImGui::Text("$%06X", pc);
}

void ChipChecksView::DrawTable()
{
    constexpr ImGuiTableFlags kFlags = ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV |
                                       ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingFixedFit |
                                       kAdjustableColumns;
    ScopedFontRole font(FontRole::Code);
    if (!ImGui::BeginTable("##chipchecks", 7, kFlags))
        return;
    ImGui::TableSetupScrollFreeze(0, 1);
    ImGui::TableSetupColumn("Count");
    ImGui::TableSetupColumn("Check");
    ImGui::TableSetupColumn("Target");
    ImGui::TableSetupColumn("By");
    ImGui::TableSetupColumn("PC");
    ImGui::TableSetupColumn("Instruction", ImGuiTableColumnFlags_WidthStretch);
    ImGui::TableSetupColumn("Frames");
    ImGui::TableHeadersRow();

    const cc::RegNameFn name = [this](uint16_t r) { return RegName(r); };
    for (size_t i = 0; i < m_rows.size(); ++i) {
        const Row& r = m_rows[i];
        const int kind = r.smc ? kSmcFilter + m_smc.entries[r.index].kind
                               : static_cast<int>(m_cc.entries[r.index].kind);
        if (m_kindFilter && kind != m_kindFilter)
            continue;
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::PushID(static_cast<int>(i));
        if (ImGui::Selectable("##row", m_selected == static_cast<int>(i),
                              ImGuiSelectableFlags_SpanAllColumns |
                                  ImGuiSelectableFlags_AllowOverlap)) {
            m_selected = static_cast<int>(i);
            m_selKey = KeyOf(r);
        }
        ImGui::SameLine(0, 0);
        ImGui::Text("%u", r.count);
        if (r.smc) {
            const smc::RawEntry& e = m_smc.entries[r.index];
            const bool cpu = e.source == smc::Cpu;
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(smc::KindTitle(e.kind));
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(smc::RangeLabel(e).c_str());
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(cpu ? "CPU" : e.source == smc::Blitter ? "Blitter" : "Disk");
            ImGui::TableNextColumn();
            if (cpu)
                DrawPc("smcpc", e.pc, true);
            ImGui::TableNextColumn();
            if (cpu)
                ImGui::TextUnformatted(Instruction(e.pc).c_str());
            else
                ImGui::TextDisabled("DMA");
            ImGui::TableNextColumn();
            FramesCell(e.firstFrame, e.lastFrame);
        } else {
            const cc::RawEntry& e = m_cc.entries[r.index];
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(cc::KindTitle(e.kind));
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(cc::RegisterLabel(e, name).c_str());
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(e.source ? "Copper" : "CPU");
            ImGui::TableNextColumn();
            DrawPc("ccpc", e.pc, !e.source);
            ImGui::TableNextColumn();
            if (e.source)
                ImGui::TextDisabled("Copper MOVE");
            else
                ImGui::TextUnformatted(Instruction(e.pc).c_str());
            ImGui::TableNextColumn();
            FramesCell(e.firstFrame, e.lastFrame);
        }
        ImGui::PopID();
    }
    ImGui::EndTable();
}

void ChipChecksView::DrawDetails(const cc::RawEntry& e)
{
    const cc::RegNameFn name = [this](uint16_t r) { return RegName(r); };
    ImGui::TextUnformatted(cc::KindTitle(e.kind));
    ImGui::SameLine();
    ImGui::TextDisabled("%u time%s, %s", e.count, e.count == 1 ? "" : "s",
                        cc::FramesLabel(e).c_str());
    {
        ScopedFontRole font(FontRole::Code);
        ImGui::TextUnformatted(cc::Describe(e, name).c_str());
        ImGui::TextDisabled("%s at", e.source ? "Copper MOVE" : "Instruction");
        ImGui::SameLine();
        DrawPc("ccdetail", e.pc, !e.source);
        if (!e.source) {
            ImGui::SameLine();
            ImGui::TextUnformatted(Instruction(e.pc).c_str());
        }
        ImGui::TextDisabled("%s, %u byte%s, address", e.write ? "Write" : "Read", e.size,
                            e.size == 1 ? "" : "s");
        ImGui::SameLine();
        ImGui::Text("$%08X", e.addr);
        if (e.write) {
            ImGui::SameLine();
            ImGui::TextDisabled(e.kind == cc::UnusedBits ? "stray bits" : "value");
            ImGui::SameLine();
            ImGui::Text("$%04X", e.value);
        }
    }
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextDisabled("%s", cc::KindWhy(e.kind));
    ImGui::PopTextWrapPos();
}

void ChipChecksView::DrawDetails(const smc::RawEntry& e)
{
    const bool cpu = e.source == smc::Cpu;
    ImGui::TextUnformatted(smc::KindTitle(e.kind));
    ImGui::SameLine();
    ImGui::TextDisabled("%u %s%s, %s", e.count, e.kind == smc::PatchedPrefetch ? "time" : "word",
                        e.count == 1 ? "" : "s", smc::FramesLabel(e).c_str());
    {
        ScopedFontRole font(FontRole::Code);
        ImGui::TextUnformatted(smc::Describe(e).c_str());
        ImGui::TextDisabled("Written by");
        ImGui::SameLine();
        if (cpu) {
            DrawPc("smcdetail", e.pc, true);
            ImGui::SameLine();
            ImGui::TextUnformatted(Instruction(e.pc).c_str());
            if (e.pc >= 0xF80000u && e.pc < 0x1000000u) {
                ImGui::SameLine();
                ImGui::TextDisabled("(Kickstart)");
            }
        } else {
            ImGui::TextUnformatted(smc::SourceName(e.source));
        }
        ImGui::TextDisabled("First word");
        ImGui::SameLine();
        DrawPc("smcfirst", e.firstAddr, true);
        ImGui::SameLine();
        ImGui::TextDisabled("got");
        ImGui::SameLine();
        ImGui::Text("$%04X", e.value);
    }
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextDisabled("%s", smc::KindWhy(e.kind));
    if (cpu && e.pc >= 0xF80000u && e.pc < 0x1000000u)
        ImGui::TextDisabled("Kickstart writing over code is usually the system's own business: "
                            "LoadSeg loading a program where another ran, or SetFunction.");
    ImGui::PopTextWrapPos();
}

} // namespace adm::ui
