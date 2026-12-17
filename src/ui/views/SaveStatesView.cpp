#include "SaveStatesView.h"

#include <algorithm>
#include <cstring>
#include <optional>
#include <vector>

#include <fmt/format.h>
#include <imgui.h>
#include <stb_image.h>

#include "../../core/EmulatorStateStore.h"

namespace adm::ui {

namespace {

using core::EmulatorStateStore;

struct Row
{
    std::string name;
    int slot = 0; // 1-9, 0 for a named snapshot
    std::optional<EmulatorStateStore::StateInfo> info;
};

std::string RowLabel(const Row& r) { return r.slot ? fmt::format("Slot {}", r.slot) : r.name; }

std::string SizeText(size_t bytes)
{
    if (bytes >= 1024 * 1024)
        return fmt::format("{:.1f} MB", bytes / (1024.0 * 1024.0));
    return fmt::format("{} KB", (bytes + 1023) / 1024);
}

std::string FileName(const std::string& path)
{
    const size_t slash = path.find_last_of("/\\");
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

} // namespace

SaveStatesView::SaveStatesView(core::EmulatorStateStore* store) : m_store(store) {}

SaveStatesView::~SaveStatesView() = default;

const SaveStatesView::Picture* SaveStatesView::PictureFor(const std::string& name,
                                                          const std::string& created, bool has)
{
    if (!has || !m_store)
        return nullptr;
    auto it = m_pictures.find(name);
    if (it != m_pictures.end() && it->second.created == created)
        return it->second.texture ? &it->second : nullptr;
    if (it != m_pictures.end() && it->second.texture)
        m_textures.ReleaseTexture(it->second.texture);
    Picture p;
    p.created = created;
    if (auto png = m_store->Thumbnail(name)) {
        int w = 0, h = 0, channels = 0;
        if (unsigned char* px = stbi_load_from_memory(png->data(), static_cast<int>(png->size()),
                                                      &w, &h, &channels, 4)) {
            p.texture = m_textures.CreateTexture(px, w, h);
            p.w = w;
            p.h = h;
            stbi_image_free(px);
        }
    }
    auto& slot = m_pictures[name] = p;
    return slot.texture ? &slot : nullptr;
}

void SaveStatesView::Run(const char* verb, const std::function<std::string(const std::string&)>& fn,
                         const std::string& name)
{
    if (!fn)
        return;
    const std::string err = fn(name);
    const std::string label = EmulatorStateStore::SlotOf(name)
                                  ? fmt::format("slot {}", EmulatorStateStore::SlotOf(name))
                                  : "'" + name + "'";
    if (err.empty())
        SetStatus(fmt::format("{} {}.", verb, label), false);
    else
        SetStatus(err, true);
}

void SaveStatesView::Save(const std::string& name)
{
    if (!onSave)
        return;
    std::string warning;
    Run("Saved", [&](const std::string& n) { return onSave(n, warning); }, name);
    if (!m_statusError && !warning.empty())
        m_status += " " + warning;
    if (!m_statusError)
        m_selected = name;
}

void SaveStatesView::Draw()
{
    if (!m_isOpen)
        return;
    ImGui::SetNextWindowSize(ImVec2(560, 600), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin("Save States", &m_isOpen)) {
        ImGui::End();
        return;
    }

    // Any save or delete (here, the console, MCP, a hotkey) may have replaced a picture; only the
    // highlighted row's is drawn, so drop them all and decode that one again.
    if (m_store && m_store->Generation() != m_picturesGeneration) {
        m_picturesGeneration = m_store->Generation();
        for (auto& [name, pic] : m_pictures)
            if (pic.texture)
                m_textures.ReleaseTexture(pic.texture);
        m_pictures.clear();
    }

    std::vector<Row> rows;
    for (int i = 1; i <= EmulatorStateStore::kSlotCount; ++i) {
        Row r;
        r.name = EmulatorStateStore::SlotName(i);
        r.slot = i;
        if (m_store)
            r.info = m_store->Info(r.name);
        rows.push_back(std::move(r));
    }
    if (m_store)
        for (const auto& s : m_store->List())
            if (!EmulatorStateStore::SlotOf(s.name))
                rows.push_back({s.name, 0, s});

    const Row* selected = nullptr;
    for (const auto& r : rows)
        if (r.name == m_selected)
            selected = &r;
    if (!selected) {
        m_selected = rows.front().name;
        selected = &rows.front();
    }

    // The table on top, the highlighted row's details under it.
    const float tableHeight = std::max(ImGui::GetTextLineHeightWithSpacing() * 6.0f,
                                       ImGui::GetContentRegionAvail().y * 0.42f);
    const ImGuiTableFlags flags = ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV |
                                  ImGuiTableFlags_ScrollY | ImGuiTableFlags_Resizable |
                                  ImGuiTableFlags_SizingStretchProp;
    if (ImGui::BeginTable("##states", 5, flags, ImVec2(0, tableHeight))) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_WidthStretch, 1.4f);
        ImGui::TableSetupColumn("Frame", ImGuiTableColumnFlags_WidthStretch, 0.8f);
        ImGui::TableSetupColumn("Saved", ImGuiTableColumnFlags_WidthStretch, 1.6f);
        ImGui::TableSetupColumn("Size", ImGuiTableColumnFlags_WidthStretch, 0.7f);
        ImGui::TableSetupColumn("Document", ImGuiTableColumnFlags_WidthStretch, 1.5f);
        ImGui::TableHeadersRow();
        for (const auto& r : rows) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::PushID(r.name.c_str());
            if (!r.info)
                ImGui::PushStyleColor(ImGuiCol_Text,
                                      ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
            if (ImGui::Selectable(RowLabel(r).c_str(), r.name == m_selected,
                                  ImGuiSelectableFlags_SpanAllColumns |
                                      ImGuiSelectableFlags_AllowDoubleClick)) {
                m_selected = r.name;
                if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left) && r.info && m_running)
                    Run("Loaded", onLoad, r.name);
            }
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(r.info ? fmt::format("{}", r.info->frame).c_str() : "-");
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(r.info ? r.info->created.c_str() : "-");
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(r.info ? SizeText(r.info->bytes).c_str() : "-");
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(r.info ? FileName(r.info->document).c_str() : "-");
            if (!r.info)
                ImGui::PopStyleColor();
            ImGui::PopID();
        }
        ImGui::EndTable();
    }

    ImGui::Separator();
    const Row& sel = *selected;
    const bool exists = sel.info.has_value();

    // The picture: the screen when the snapshot was taken, or an empty frame of the same shape.
    const float availW = ImGui::GetContentRegionAvail().x;
    const Picture* pic =
        exists ? PictureFor(sel.name, sel.info->created, sel.info->hasThumbnail) : nullptr;
    const float aspect = pic ? static_cast<float>(pic->h) / static_cast<float>(pic->w) : 0.8f;
    const float picW = std::min(availW * 0.5f, pic ? pic->w * 2.0f : 320.0f);
    const ImVec2 picSize(picW, picW * aspect);
    ImGui::BeginGroup();
    if (pic) {
        ImGui::Image(TextureManager::ToImTextureID(pic->texture), picSize);
    } else {
        const ImVec2 p0 = ImGui::GetCursorScreenPos();
        ImGui::Dummy(picSize);
        ImGui::GetWindowDrawList()->AddRect(p0, ImVec2(p0.x + picSize.x, p0.y + picSize.y),
                                            ImGui::GetColorU32(ImGuiCol_Border));
    }
    ImGui::EndGroup();
    ImGui::SameLine();

    ImGui::BeginGroup();
    ImGui::TextUnformatted(RowLabel(sel).c_str());
    ImGui::BeginDisabled(!exists);
    auto field = [](const char* label, const std::string& value) {
        ImGui::TextDisabled("%s", label);
        ImGui::SameLine(90);
        ImGui::TextUnformatted(value.empty() ? "-" : value.c_str());
    };
    field("Frame", exists ? fmt::format("{}", sel.info->frame) : "");
    field("Saved", exists ? sel.info->created : "");
    field("Size", exists ? SizeText(sel.info->bytes) : "");
    field("Core", exists ? sel.info->coreVersion : "");
    field("Document", exists ? FileName(sel.info->document) : "");
    field("Kept", exists ? (sel.info->persisted ? "on disk" : "in memory") : "");
    ImGui::EndDisabled();
    ImGui::Spacing();

    ImGui::BeginDisabled(!exists || !m_running);
    if (ImGui::Button("Load"))
        Run("Loaded", onLoad, sel.name);
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(!m_running);
    if (ImGui::Button(exists ? "Save Over" : "Save"))
        Save(sel.name);
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(!exists);
    if (ImGui::Button("Delete")) {
        m_pendingDelete = sel.name;
        ImGui::OpenPopup("Delete save state?");
    }
    ImGui::EndDisabled();
    if (ImGui::BeginPopupModal("Delete save state?", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::Text("Delete %s?", m_pendingDelete.c_str());
        if (ImGui::Button("Delete")) {
            Run("Deleted", onDelete, m_pendingDelete);
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel"))
            ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
    ImGui::EndGroup();

    ImGui::Separator();
    ImGui::BeginDisabled(!m_running);
    ImGui::SetNextItemWidth(std::min(240.0f, availW * 0.5f));
    const bool enter = ImGui::InputTextWithHint("##newname", "name", m_newName, sizeof(m_newName),
                                                ImGuiInputTextFlags_EnterReturnsTrue);
    ImGui::SameLine();
    const std::string newName = m_newName;
    const bool nameOk = EmulatorStateStore::IsValidName(newName);
    ImGui::BeginDisabled(!nameOk);
    if (ImGui::Button("Save As") || (enter && nameOk)) {
        Save(newName);
        if (!m_statusError)
            m_newName[0] = '\0';
    }
    ImGui::EndDisabled();
    ImGui::EndDisabled();
    if (!newName.empty() && !nameOk)
        ImGui::TextDisabled("Letters, digits, '-', '_' and '.' only.");

    if (!m_status.empty()) {
        if (m_statusError)
            ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.4f, 1.0f), "%s", m_status.c_str());
        else
            ImGui::TextDisabled("%s", m_status.c_str());
    }
    ImGui::End();
}

} // namespace adm::ui
