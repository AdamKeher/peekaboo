#include "OrphanDockIds.h"

#include <charconv>
#include <cstdint>
#include <set>

#include <imgui.h>
#include <imgui_internal.h>

namespace adm::ui {

namespace {

// A line without its trailing '\r', so a layout written with CRLF parses like one with LF.
std::string_view WithoutCr(std::string_view line)
{
    if (!line.empty() && line.back() == '\r')
        line.remove_suffix(1);
    return line;
}

std::string_view WithoutLeadingBlanks(std::string_view s)
{
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t'))
        s.remove_prefix(1);
    return s;
}

// "<prefix><hex>..." -> the hex number, as ImGui's sscanf("...0x%X") reads it.
bool ParseHexAfter(std::string_view s, std::string_view prefix, uint32_t& out)
{
    if (s.substr(0, prefix.size()) != prefix)
        return false;
    s.remove_prefix(prefix.size());
    const auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), out, 16);
    return ec == std::errc() && end != s.data();
}

// A section header "[Type][Name]", split as LoadIniSettingsFromMemory splits it: the type ends
// at the first ']', the name starts after the next '[' and ends before the last ']'.
bool ParseHeader(std::string_view line, std::string_view& type, std::string_view& name)
{
    if (line.size() < 2 || line.front() != '[' || line.back() != ']')
        return false;
    const std::string_view inner = line.substr(1, line.size() - 2);
    const size_t typeEnd = inner.find(']');
    if (typeEnd == std::string_view::npos)
        return false;
    const size_t nameStart = inner.find('[', typeEnd + 1);
    if (nameStart == std::string_view::npos)
        return false;
    type = inner.substr(0, typeEnd);
    name = inner.substr(nameStart + 1);
    return true;
}

// Calls @p fn(line, lineWithItsBreak) for every line of @p text.
template <typename Fn> void ForEachLine(std::string_view text, Fn&& fn)
{
    size_t pos = 0;
    while (pos < text.size()) {
        const size_t nl = text.find('\n', pos);
        const size_t end = nl == std::string_view::npos ? text.size() : nl + 1;
        const std::string_view whole = text.substr(pos, end - pos);
        std::string_view line = whole;
        if (!line.empty() && line.back() == '\n')
            line.remove_suffix(1);
        fn(WithoutCr(line), whole);
        pos = end;
    }
}

// Every DockSpace and DockNode id the layout's [Docking] sections define.
std::set<uint32_t> DefinedDockNodes(std::string_view layout)
{
    std::set<uint32_t> nodes;
    bool inDocking = false;
    ForEachLine(layout, [&](std::string_view line, std::string_view) {
        std::string_view type, name;
        if (ParseHeader(line, type, name)) {
            inDocking = type == "Docking";
            return;
        }
        if (!inDocking)
            return;
        std::string_view rest = WithoutLeadingBlanks(line);
        if (rest.substr(0, 8) == "DockNode")
            rest.remove_prefix(8);
        else if (rest.substr(0, 9) == "DockSpace")
            rest.remove_prefix(9);
        else
            return;
        uint32_t id = 0;
        if (ParseHexAfter(WithoutLeadingBlanks(rest), "ID=0x", id))
            nodes.insert(id);
    });
    return nodes;
}

} // namespace

std::string DropOrphanDockIds(std::string_view layout,
                              const std::function<bool(std::string_view windowName)>& isLive,
                              std::vector<std::string>* undocked)
{
    const std::set<uint32_t> nodes = DefinedDockNodes(layout);

    std::string out;
    out.reserve(layout.size());
    std::string_view window; // the [Window] section we are in, empty in any other
    ForEachLine(layout, [&](std::string_view line, std::string_view whole) {
        std::string_view type, name;
        if (ParseHeader(line, type, name)) {
            window = type == "Window" ? name : std::string_view();
        } else if (!window.empty()) {
            uint32_t dockId = 0;
            if (ParseHexAfter(line, "DockId=0x", dockId) && dockId != 0 &&
                nodes.count(dockId) == 0 && isLive(window)) {
                if (undocked)
                    undocked->emplace_back(window);
                return; // the line and its break are left out
            }
        }
        out.append(whole);
    });
    return out;
}

bool WindowWouldRedockOnLoad(std::string_view windowName)
{
    const ImGuiContext* g = ImGui::GetCurrentContext();
    if (!g)
        return false;
    // The id WindowSettingsHandler_ReadOpen gives the section: the same hash as the window's.
    const ImGuiWindow* window =
        ImGui::FindWindowByID(ImHashStr(windowName.data(), windowName.size()));
    return window && window->LastFrameActive >= g->FrameCount - 1;
}

std::string LayoutSafeToLoadNow(std::string_view layout, std::vector<std::string>* undocked)
{
    return DropOrphanDockIds(layout, WindowWouldRedockOnLoad, undocked);
}

} // namespace adm::ui
