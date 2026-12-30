#include "WorkspacePicture.h"

#include <algorithm>
#include <cfloat>
#include <cstdio>
#include <map>
#include <set>

#include <imgui_internal.h>

#include "../core/ScreenProfile.h"

namespace adm::ui {

namespace {

struct IniWindow
{
    float x = 0, y = 0, w = 0, h = 0;
    ImGuiID dockId = 0; // 0: not docked
    int order = 0;      // its place in the tab bar
};

struct IniNode
{
    ImGuiID parent = 0; // 0: a dock space, or a floating node
    ImGuiID selected = 0;
};

struct IniLayout
{
    std::map<ImGuiID, IniWindow> windows; // by window id
    std::map<ImGuiID, IniNode> nodes;
    std::set<ImGuiID> spaces; // the main window's dock space and the panels'
    ImGuiID mainSpace = 0;    // the largest, as FindMainDockSpace has it
};

// The value after `key` in a [Docking] line, whose keys all follow a space
bool HexAfter(const std::string& line, const char* key, ImGuiID& out)
{
    const size_t at = line.find(key);
    unsigned int value = 0;
    if (at == std::string::npos ||
        std::sscanf(line.c_str() + at + std::char_traits<char>::length(key), "0x%x", &value) != 1)
        return false;
    out = value;
    return true;
}

IniLayout ReadLayout(std::string_view ini)
{
    IniLayout layout;
    IniWindow* window = nullptr;
    bool docking = false;
    float mainArea = 0;
    size_t pos = 0;
    while (pos < ini.size()) {
        const size_t eol = std::min(ini.find('\n', pos), ini.size());
        std::string line(ini.substr(pos, eol - pos));
        pos = eol + 1;
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (!line.empty() && line.front() == '[') {
            window = nullptr;
            docking = line.rfind("[Docking]", 0) == 0;
            constexpr std::string_view kWindow = "[Window][";
            if (line.rfind(kWindow, 0) == 0 && line.back() == ']') {
                const std::string name =
                    line.substr(kWindow.size(), line.size() - kWindow.size() - 1);
                window = &layout.windows[ImHashStr(name.c_str())];
            }
            continue;
        }
        if (window) {
            unsigned int id = 0;
            if (std::sscanf(line.c_str(), "Pos=%f,%f", &window->x, &window->y) == 2 ||
                std::sscanf(line.c_str(), "Size=%f,%f", &window->w, &window->h) == 2)
                continue;
            if (std::sscanf(line.c_str(), "DockId=0x%x,%d", &id, &window->order) >= 1)
                window->dockId = id;
        } else if (docking) {
            ImGuiID id = 0;
            if (!HexAfter(line, " ID=", id))
                continue;
            IniNode node;
            HexAfter(line, " Parent=", node.parent);
            HexAfter(line, " Selected=", node.selected);
            layout.nodes[id] = node;
            if (line.rfind("DockSpace", 0) != 0)
                continue;
            layout.spaces.insert(id);
            float w = 0, h = 0;
            const size_t size = line.find(" Size=");
            if (size != std::string::npos &&
                std::sscanf(line.c_str() + size, " Size=%f,%f", &w, &h) == 2 && w * h > mainArea) {
                mainArea = w * h;
                layout.mainSpace = id;
            }
        }
    }
    return layout;
}

} // namespace

WorkspacePicture BuildWorkspacePicture(std::string_view ini, const std::vector<PictureWindow>& open)
{
    WorkspacePicture picture;
    float x = 0, y = 0, w = 0, h = 0;
    if (!core::FindMainDockSpace(ini, x, y, w, h))
        return picture;
    // The dock space runs from under the bars to the window's bottom-right corner
    const float screenW = x + w, screenH = y + h;
    picture.aspect = screenW / screenH;
    picture.menuBottom = y / screenH;
    const IniLayout layout = ReadLayout(ini);

    // The windows docked together, and those that float alone (a node of 0)
    struct Group
    {
        ImGuiID node = 0;
        std::vector<std::pair<const PictureWindow*, const IniWindow*>> tabs;
        std::vector<ImGuiID> ids;
        size_t selected = 0;
    };
    std::vector<Group> groups;
    for (const auto& win : open) {
        const ImGuiID id = ImHashStr(win.iniName.c_str());
        const auto found = layout.windows.find(id);
        if (found == layout.windows.end() || found->second.w <= 0 || found->second.h <= 0)
            continue;
        const auto& saved = found->second;
        const ImGuiID node = layout.nodes.count(saved.dockId) ? saved.dockId : 0;
        auto group = std::find_if(groups.begin(), groups.end(),
                                  [node](const Group& g) { return node != 0 && g.node == node; });
        if (group == groups.end()) {
            groups.push_back({node, {}, {}, 0});
            group = std::prev(groups.end());
        }
        const auto at =
            std::upper_bound(group->tabs.begin(), group->tabs.end(), saved.order,
                             [](int order, const auto& tab) { return order < tab.second->order; });
        group->ids.insert(group->ids.begin() + (at - group->tabs.begin()), id);
        group->tabs.insert(at, {&win, &saved});
    }
    // The tab on top: the one the node says, or the first if that window is closed
    std::set<ImGuiID> onTop;
    for (auto& group : groups) {
        if (group.node != 0) {
            const ImGuiID selected = layout.nodes.at(group.node).selected;
            for (size_t i = 0; i < group.ids.size(); ++i) {
                if (ImHashStr("#TAB", 0, group.ids[i]) == selected)
                    group.selected = i;
            }
        }
        onTop.insert(group.ids[group.selected]);
    }

    // A panel holds a dock space whose id is the one in the panel's name ("Debug##panel_0043E547")
    std::map<ImGuiID, ImGuiID> panelOf; // dock space -> the panel's window id
    for (const auto& win : open) {
        const size_t at = win.iniName.find("##panel_");
        unsigned int space = 0;
        if (at != std::string::npos &&
            std::sscanf(win.iniName.c_str() + at, "##panel_%x", &space) == 1)
            panelOf[space] = ImHashStr(win.iniName.c_str());
    }
    const auto groupOf = [&groups](ImGuiID windowId) -> const Group* {
        for (const auto& group : groups) {
            if (std::find(group.ids.begin(), group.ids.end(), windowId) != group.ids.end())
                return &group;
        }
        return nullptr;
    };
    const auto rootOf = [&layout](ImGuiID node) {
        for (size_t hops = 0; hops < layout.nodes.size(); ++hops) {
            const auto it = layout.nodes.find(node);
            if (it == layout.nodes.end() || it->second.parent == 0)
                break;
            node = it->second.parent;
        }
        return node;
    };
    // A group's place in the pile: over the panels it is inside of, and floating windows over the
    // docked ones. -1 when a panel it is inside of is closed or behind another tab.
    constexpr int kFloating = 100;
    const auto pileOf = [&](const Group& group) {
        int depth = 0;
        const Group* at = &group;
        while (at && at->node != 0) {
            const ImGuiID root = rootOf(at->node);
            const auto panel = panelOf.find(root);
            if (panel == panelOf.end()) {
                if (root == layout.mainSpace)
                    return depth;
                return layout.spaces.count(root) ? -1 : kFloating + depth;
            }
            if (!onTop.count(panel->second) || ++depth > 8)
                return -1;
            at = groupOf(panel->second);
        }
        return kFloating + depth;
    };

    struct Placed
    {
        int place = 0;
        const Group* group = nullptr;
        WorkspacePicture::Frame frame;
    };
    std::vector<Placed> frames;
    for (const auto& group : groups) {
        const int place = pileOf(group);
        if (place < 0)
            continue;
        WorkspacePicture::Frame frame;
        for (const auto& tab : group.tabs)
            frame.tabs.push_back(*tab.first);
        frame.selected = group.selected;
        const IniWindow& top = *group.tabs[group.selected].second;
        const auto across = [](float value, float whole) {
            return std::clamp(value / whole, 0.0f, 1.0f);
        };
        frame.min = ImVec2(across(top.x, screenW), across(top.y, screenH));
        frame.max = ImVec2(across(top.x + top.w, screenW), across(top.y + top.h, screenH));
        if (frame.max.x <= frame.min.x || frame.max.y <= frame.min.y)
            continue;
        frames.push_back({place, &group, std::move(frame)});
    }
    std::stable_sort(frames.begin(), frames.end(),
                     [](const Placed& a, const Placed& b) { return a.place < b.place; });
    for (auto& placed : frames) {
        const auto panel = panelOf.find(placed.group->node ? rootOf(placed.group->node) : 0);
        const Group* in = panel != panelOf.end() ? groupOf(panel->second) : nullptr;
        for (size_t i = 0; in && i < picture.frames.size(); ++i) {
            if (frames[i].group == in)
                placed.frame.parent = static_cast<int>(i);
        }
        picture.frames.push_back(std::move(placed.frame));
    }
    return picture;
}

void DrawWorkspacePicture(const WorkspacePicture& picture, ImVec2 size)
{
    if (size.x < 1.0f || size.y < 1.0f)
        return;
    if (size.x / size.y > picture.aspect)
        size.x = size.y * picture.aspect;
    else
        size.y = size.x / picture.aspect;
    ImGui::Dummy(size);
    if (!ImGui::IsItemVisible())
        return;
    const bool hovered = ImGui::IsItemHovered();
    const ImVec2 origin = ImFloor(ImGui::GetItemRectMin());
    size = ImFloor(size);

    ImDrawList* draw = ImGui::GetWindowDrawList();
    ImFont* font = ImGui::GetFont();
    const float tiny = ImGui::GetFontSize() * 0.75f;
    const float pad = tiny * 0.35f;
    const ImVec4 back = ImGui::GetStyleColorVec4(ImGuiCol_WindowBg);
    const ImVec4 ink = ImGui::GetStyleColorVec4(ImGuiCol_Text);
    // A shade between the theme's background and its text, so it suits a dark theme or a light one
    const auto shade = [&](float t) {
        ImVec4 c = ImLerp(back, ink, t);
        c.w = 1.0f;
        return ImGui::GetColorU32(c);
    };
    const auto widthOf = [&](const std::string& text, float height) {
        return font->CalcTextSizeA(height, FLT_MAX, 0.0f, text.c_str()).x;
    };
    const auto nameOf = [](const PictureWindow& win) {
        return win.icon.empty() ? win.label : win.icon + " " + win.label;
    };

    const ImVec2 corner(origin.x + size.x, origin.y + size.y);
    draw->PushClipRect(origin, corner, true);
    draw->AddRectFilled(origin, corner, shade(0.0f));
    draw->AddRectFilled(origin, ImVec2(corner.x, origin.y + size.y * picture.menuBottom),
                        shade(0.16f));

    // Where each frame goes. A tab bar's names are larger here than the bar they stand for, so a
    // panel's windows are fitted under its bar rather than drawn over it.
    const float barRoom = tiny * 1.35f;
    std::vector<ImRect> rects;
    for (const auto& frame : picture.frames) {
        ImRect from(ImVec2(0, 0), ImVec2(1, 1)), to(origin, corner);
        if (frame.parent >= 0) {
            to = rects[static_cast<size_t>(frame.parent)];
            to.Min.y += std::min(barRoom, to.GetHeight() * 0.5f);
            to.Expand(-1.0f);
            from = ImRect(FLT_MAX, FLT_MAX, -FLT_MAX, -FLT_MAX);
            for (const auto& other : picture.frames) {
                if (other.parent == frame.parent)
                    from.Add(ImRect(other.min, other.max));
            }
        }
        const auto place = [&](const ImVec2& p) {
            return ImFloor(
                ImVec2(to.Min.x + (p.x - from.Min.x) / from.GetWidth() * to.GetWidth(),
                       to.Min.y + (p.y - from.Min.y) / from.GetHeight() * to.GetHeight()));
        };
        rects.emplace_back(place(frame.min), place(frame.max));
    }

    const WorkspacePicture::Frame* under = nullptr;
    for (size_t at = 0; at < picture.frames.size(); ++at) {
        const auto& frame = picture.frames[at];
        const ImVec2 a = rects[at].Min, b = rects[at].Max;
        const bool isPanel =
            std::any_of(picture.frames.begin(), picture.frames.end(),
                        [at](const auto& f) { return f.parent == static_cast<int>(at); });
        if (hovered && ImGui::IsMouseHoveringRect(a, b, false))
            under = &frame;
        const PictureWindow& top = frame.tabs[frame.selected];
        draw->PushClipRect(a, b, true);
        draw->AddRectFilled(a, b, top.screen ? IM_COL32(0, 0, 0, 255) : shade(0.05f));

        // The tab bar. Too many tabs for their names: the one on top keeps its own.
        const float barH = std::min(barRoom, b.y - a.y);
        draw->AddRectFilled(a, ImVec2(b.x, a.y + barH), shade(0.12f));
        float all = 0.0f;
        for (const auto& tab : frame.tabs)
            all += widthOf(tab.label, tiny) + pad * 2 + 1.0f;
        const bool named = all <= b.x - a.x;
        const float topW = std::min(widthOf(top.label, tiny) + pad * 2, (b.x - a.x) * 0.8f);
        const float stub =
            frame.tabs.size() > 1
                ? std::min(tiny * 1.6f,
                           (b.x - a.x - topW) / static_cast<float>(frame.tabs.size() - 1) - 1.0f)
                : 0.0f;
        float left = a.x;
        for (size_t i = 0; i < frame.tabs.size(); ++i) {
            const bool selected = i == frame.selected;
            const float tabW = named      ? widthOf(frame.tabs[i].label, tiny) + pad * 2
                               : selected ? topW
                                          : std::max(stub, 1.0f);
            const ImVec2 tabA(left, a.y), tabB(left + tabW, a.y + barH);
            draw->AddRectFilled(tabA, tabB,
                                selected ? ImGui::GetColorU32(ImGuiCol_TabSelected) : shade(0.22f));
            if (named || selected) {
                draw->PushClipRect(tabA, tabB, true);
                draw->AddText(font, tiny, ImVec2(left + pad, a.y + (barH - tiny) * 0.5f),
                              ImGui::GetColorU32(selected ? ImGuiCol_Text : ImGuiCol_TextDisabled),
                              frame.tabs[i].label.c_str());
                draw->PopClipRect();
            }
            left += tabW + 1.0f;
        }

        // The window's name across it, unless the frames of a panel are about to cover it
        if (!isPanel) {
            const std::string name = nameOf(top);
            const float room = b.x - a.x - pad * 2;
            float height = ImGui::GetFontSize();
            if (const float wide = widthOf(name, height); wide > room)
                height = std::max(height * room / wide, tiny * 0.8f);
            const float textW = widthOf(name, height);
            const float bodyH = b.y - a.y - barH;
            if (bodyH >= height)
                draw->AddText(font, height,
                              ImVec2(a.x + pad + std::max(0.0f, (room - textW) * 0.5f),
                                     a.y + barH + (bodyH - height) * 0.5f),
                              top.screen ? IM_COL32(230, 230, 230, 255) : shade(0.75f),
                              name.c_str());
        }
        draw->AddRect(a, b, shade(0.35f));
        draw->PopClipRect();
    }
    draw->AddRect(origin, corner, shade(0.5f));
    draw->PopClipRect();

    if (under && ImGui::BeginTooltip()) {
        for (const auto& tab : under->tabs)
            ImGui::TextUnformatted(nameOf(tab).c_str());
        ImGui::EndTooltip();
    }
}

} // namespace adm::ui
