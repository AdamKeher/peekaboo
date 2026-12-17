#pragma once

#include <string>

#include <imgui.h>

// Host keyboard keys by name, for the input configuration (core/InputConfig.h), which stores
// host keys as Dear ImGui names them ("UpArrow", "A", "F11") so the core needs no ImGui.

namespace adm::ui {

// The keyboard key with this name, or ImGuiKey_None. Exact match.
ImGuiKey HostKeyFromName(const std::string& name);
// The name InputConfig stores for a key; "" for ImGuiKey_None.
std::string HostKeyName(ImGuiKey key);
// A keyboard key (not a mouse button or gamepad input) pressed this frame, or ImGuiKey_None.
// For "press a key to bind it".
ImGuiKey FirstPressedKeyboardKey();
// Whether a key is one of the keyboard's (as opposed to the mouse's or a gamepad's).
bool IsKeyboardKey(ImGuiKey key);

} // namespace adm::ui
