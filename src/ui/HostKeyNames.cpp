#include "HostKeyNames.h"

#include <unordered_map>

namespace adm::ui {

bool IsKeyboardKey(ImGuiKey key)
{
    // The named keys run keyboard first, then gamepad, then mouse, then the modifier aliases.
    return key >= ImGuiKey_NamedKey_BEGIN && key < ImGuiKey_GamepadStart;
}

ImGuiKey HostKeyFromName(const std::string& name)
{
    // GetKeyName's table is fixed for a build, so the reverse index is built once.
    static const std::unordered_map<std::string, ImGuiKey> index = [] {
        std::unordered_map<std::string, ImGuiKey> m;
        for (int k = ImGuiKey_NamedKey_BEGIN; k < ImGuiKey_GamepadStart; ++k) {
            const auto key = static_cast<ImGuiKey>(k);
            if (const char* n = ImGui::GetKeyName(key); n && *n)
                m.emplace(n, key);
        }
        return m;
    }();
    if (name.empty())
        return ImGuiKey_None;
    auto it = index.find(name);
    return it != index.end() ? it->second : ImGuiKey_None;
}

std::string HostKeyName(ImGuiKey key)
{
    if (key == ImGuiKey_None)
        return {};
    const char* n = ImGui::GetKeyName(key);
    return n ? n : "";
}

ImGuiKey FirstPressedKeyboardKey()
{
    for (int k = ImGuiKey_NamedKey_BEGIN; k < ImGuiKey_GamepadStart; ++k) {
        const auto key = static_cast<ImGuiKey>(k);
        if (ImGui::IsKeyPressed(key, false))
            return key;
    }
    return ImGuiKey_None;
}

} // namespace adm::ui
