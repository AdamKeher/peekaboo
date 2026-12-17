// Preferences > Input: which Amiga port the keyboard joystick and each game controller drive,
// their autofire, a controller's input bindings and the keyboard joystick's keys, the device in
// each port, the analog stick mouse, and host key remaps. Everything applies at once (no Apply
// button) and is saved with the preferences.

#include "PreferencesView.h"

#include <imgui.h>

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

#include "../../core/AmigaEmulator.h"
#include "../../core/AmigaKeyboardLayout.h"
#include "../../core/InputConfig.h"
#include "../../core/RetroKeyNames.h"
#include "../../core/UserPreferences.h"
#include "../HostKeyNames.h"
#include "EmulatorView.h"

// After the headers above: glad must come before anything that includes the GL headers.
#include <GLFW/glfw3.h>

namespace adm::ui {

namespace {

float Em(float px16) { return px16 * ImGui::GetFontSize() / 16.0f; }

constexpr const char* kKeyboardSource = "#keyboard";
constexpr const char* kDefaultSource = "#default";

const char* PortLabel(int amigaPort)
{
    switch (amigaPort) {
        case 1:
            return "Port 1 (joystick)";
        case 0:
            return "Port 0 (mouse)";
        default:
            return "Not connected";
    }
}

// An Amiga key's name for a list: the keyboard layout's name, else the RetroKey name.
std::string AmigaKeyLabel(int code)
{
    if (code < 0)
        return "Nothing";
    if (const auto* cap = core::FindAmigaKeyCap(code))
        return cap->name;
    if (const char* n = core::RetroKeyName(code))
        return n;
    return "Key " + std::to_string(code);
}

// A combo over the Amiga's keys; `allowNothing` adds "Nothing" first (code -1).
bool AmigaKeyCombo(const char* id, int& code, bool allowNothing)
{
    bool changed = false;
    if (ImGui::BeginCombo(id, AmigaKeyLabel(code).c_str(), ImGuiComboFlags_HeightLarge)) {
        if (allowNothing && ImGui::Selectable("Nothing", code < 0)) {
            code = -1;
            changed = true;
        }
        for (const auto& cap : core::AmigaKeyboardLayout()) {
            ImGui::PushID(&cap);
            if (ImGui::Selectable(cap.name, cap.code == code)) {
                code = cap.code;
                changed = true;
            }
            ImGui::PopID();
        }
        ImGui::EndCombo();
    }
    return changed;
}

// A combo over what a controller input can drive: nothing, a joystick function, an Amiga key.
bool TargetCombo(const char* id, core::InputTarget& target)
{
    bool changed = false;
    if (ImGui::BeginCombo(id, target.Describe().c_str(), ImGuiComboFlags_HeightLarge)) {
        if (ImGui::Selectable("-", target.kind == core::InputTarget::Kind::None)) {
            target = {};
            changed = true;
        }
        ImGui::SeparatorText("Joystick");
        for (const auto& f : core::JoyFunctions()) {
            const auto t = core::InputTarget::Joy(f.joypadId);
            if (ImGui::Selectable(f.name, t == target)) {
                target = t;
                changed = true;
            }
        }
        ImGui::SeparatorText("Amiga key");
        for (const auto& cap : core::AmigaKeyboardLayout()) {
            const auto t = core::InputTarget::AmigaKey(cap.code);
            ImGui::PushID(&cap);
            if (ImGui::Selectable(cap.name, t == target)) {
                target = t;
                changed = true;
            }
            ImGui::PopID();
        }
        ImGui::EndCombo();
    }
    return changed;
}

bool PadInputPressed(const GLFWgamepadstate& state, const core::PadInputInfo& input)
{
    if (input.axis)
        return state.axes[input.index] * static_cast<float>(input.sign) > core::kPadAxisThreshold;
    return state.buttons[input.index] == GLFW_PRESS;
}

} // namespace

void PreferencesView::ApplyInputConfig(const core::InputConfig& cfg)
{
    if (m_emulatorView)
        m_emulatorView->SetInputConfig(cfg);
}

void PreferencesView::DrawInputTab()
{
    if (!m_emulator || !m_emulatorView)
        return;
    core::InputConfig cfg = m_emulator->GetInputConfig();
    bool changed = false;

    // A key capture in progress takes the next keyboard key; Escape cancels it.
    ImGuiKey captured = ImGuiKey_None;
    if (!m_inputCapture.empty()) {
        if (ImGui::IsKeyPressed(ImGuiKey_Escape, false))
            m_inputCapture.clear();
        else
            captured = FirstPressedKeyboardKey();
    }

    const auto controllers = m_emulatorView->GetConnectedControllers();
    // Controllers configured before but not plugged in now are still listed, to edit or forget.
    std::vector<std::string> padNames;
    for (const auto& c : controllers)
        padNames.push_back(c.name);
    for (const auto& [name, pad] : cfg.pads)
        if (std::find(padNames.begin(), padNames.end(), name) == padNames.end())
            padNames.push_back(name);

    // ---------------------------------------------------------------- joystick sources
    ImGui::SeparatorText("Joysticks");
    const bool kbEnabled = m_emulatorView->IsKeyboardJoystickEnabled();
    const float tableH = ImGui::GetTextLineHeightWithSpacing() * (3.5f + padNames.size());
    if (ImGui::BeginTable("##inputSources", 4,
                          ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV |
                              ImGuiTableFlags_ScrollY | ImGuiTableFlags_Resizable,
                          ImVec2(0, std::min(tableH, Em(220))))) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("Source", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("Amiga port", ImGuiTableColumnFlags_WidthFixed, Em(130));
        ImGui::TableSetupColumn("Autofire", ImGuiTableColumnFlags_WidthFixed, Em(70));
        ImGui::TableSetupColumn("State", ImGuiTableColumnFlags_WidthFixed, Em(110));
        ImGui::TableHeadersRow();

        auto row = [&](const std::string& key, const char* label,
                       const core::JoystickRouting& routing, const char* state) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::PushID(key.c_str());
            if (ImGui::Selectable(label, m_inputSource == key,
                                  ImGuiSelectableFlags_SpanAllColumns)) {
                if (m_inputSource != key)
                    m_inputCapture.clear();
                m_inputSource = key;
            }
            ImGui::PopID();
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(PortLabel(routing.amigaPort));
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(core::AutofireName(routing.autofire));
            ImGui::TableNextColumn();
            ImGui::TextDisabled("%s", state);
        };
        row(kKeyboardSource, "Keyboard joystick", cfg.keyboardJoystick.routing,
            kbEnabled ? "on" : "off");
        for (const auto& name : padNames) {
            const bool connected = std::any_of(controllers.begin(), controllers.end(),
                                               [&](const auto& c) { return c.name == name; });
            row(name, name.c_str(), cfg.PadFor(name).routing,
                connected ? (cfg.pads.count(name) ? "connected" : "connected, default")
                          : "not connected");
        }
        row(kDefaultSource, "Any other controller", cfg.defaultPad.routing, "default");
        ImGui::EndTable();
    }

    // ---------------------------------------------------------------- the highlighted source
    const bool isKeyboard = m_inputSource == kKeyboardSource;
    const bool isDefault = m_inputSource == kDefaultSource ||
                           (!isKeyboard && std::find(padNames.begin(), padNames.end(),
                                                     m_inputSource) == padNames.end());
    if (!isKeyboard && isDefault)
        m_inputSource = kDefaultSource;
    const std::string sourceLabel = isKeyboard  ? std::string("Keyboard joystick")
                                    : isDefault ? std::string("Any other controller")
                                                : m_inputSource;
    ImGui::SeparatorText(sourceLabel.c_str());

    // The routing of what is highlighted; a named controller gets its own entry on first edit.
    core::JoystickRouting* routing = nullptr;
    core::PadConfig* pad = nullptr;
    if (isKeyboard) {
        routing = &cfg.keyboardJoystick.routing;
    } else if (isDefault) {
        pad = &cfg.defaultPad;
        routing = &pad->routing;
    } else {
        auto it = cfg.pads.find(m_inputSource);
        if (it == cfg.pads.end())
            it = cfg.pads.emplace(m_inputSource, cfg.defaultPad).first;
        pad = &it->second;
        routing = &pad->routing;
    }
    const core::PadConfig padBefore = pad ? *pad : core::PadConfig{};
    const core::JoystickRouting routingBefore = *routing;

    const float labelW = Em(120);
    auto label = [labelW](const char* text) {
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(text);
        ImGui::SameLine(labelW);
    };

    if (isKeyboard) {
        label("Enabled");
        bool enabled = kbEnabled;
        if (ImGui::Checkbox("##kbjoy", &enabled)) {
            m_emulatorView->SetKeyboardJoystickEnabled(enabled);
            if (m_userPrefs)
                m_userPrefs->SetKeyboardJoystick(enabled);
        }
    } else if (!isDefault) {
        // The joystick port's device type for this controller, as Emulator > Controller sets.
        label("Device");
        const std::string type =
            m_userPrefs ? m_userPrefs->GetControllerType(m_inputSource) : "Standard Joystick";
        ImGui::SetNextItemWidth(Em(180));
        if (ImGui::BeginCombo("##padtype", type.c_str())) {
            for (const char* t : {"Standard Joystick", "CD32 Controller"}) {
                if (ImGui::Selectable(t, type == t)) {
                    m_emulatorView->SetControllerType(m_inputSource, t);
                    if (m_userPrefs)
                        m_userPrefs->SetControllerType(m_inputSource, t);
                }
            }
            ImGui::EndCombo();
        }
    }

    label("Amiga port");
    ImGui::SetNextItemWidth(Em(180));
    if (ImGui::BeginCombo("##port", PortLabel(routing->amigaPort))) {
        for (int p : {1, 0, -1})
            if (ImGui::Selectable(PortLabel(p), routing->amigaPort == p))
                routing->amigaPort = p;
        ImGui::EndCombo();
    }

    label("Autofire");
    ImGui::SetNextItemWidth(Em(180));
    if (ImGui::BeginCombo("##autofire", core::AutofireName(routing->autofire))) {
        for (auto a : {core::Autofire::Off, core::Autofire::Fire1, core::Autofire::Fire2,
                       core::Autofire::Both})
            if (ImGui::Selectable(core::AutofireName(a), routing->autofire == a))
                routing->autofire = a;
        ImGui::EndCombo();
    }
    label("Autofire rate");
    ImGui::BeginDisabled(routing->autofire == core::Autofire::Off);
    ImGui::SetNextItemWidth(Em(180));
    // Down for N frames, up for N: 50 / 2N presses a second on a PAL machine.
    const float pressesPerSecond = 50.0f / (2.0f * routing->autofireFrames);
    const std::string rateFormat =
        "%d frames (" + std::to_string(static_cast<int>(pressesPerSecond * 10 + 0.5f) / 10) + "." +
        std::to_string(static_cast<int>(pressesPerSecond * 10 + 0.5f) % 10) + "/s)";
    ImGui::SliderInt("##afrate", &routing->autofireFrames, core::kMinAutofireFrames,
                     core::kMaxAutofireFrames, rateFormat.c_str(), ImGuiSliderFlags_AlwaysClamp);
    ImGui::EndDisabled();

    // ---- bindings
    if (isKeyboard) {
        if (ImGui::BeginTable("##kbjoykeys", 3,
                              ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV |
                                  ImGuiTableFlags_SizingFixedFit)) {
            ImGui::TableSetupColumn("Function", ImGuiTableColumnFlags_WidthFixed, Em(110));
            ImGui::TableSetupColumn("Host key", ImGuiTableColumnFlags_WidthFixed, Em(130));
            ImGui::TableSetupColumn("##actions", ImGuiTableColumnFlags_WidthStretch);
            ImGui::TableHeadersRow();
            for (const auto& f : core::JoyFunctions()) {
                const std::string captureId = std::string("joy:") + f.name;
                auto it = cfg.keyboardJoystick.keys.find(f.name);
                const std::string key = it != cfg.keyboardJoystick.keys.end() ? it->second : "";
                const bool capturing = m_inputCapture == captureId;
                if (capturing && captured != ImGuiKey_None) {
                    cfg.keyboardJoystick.keys[f.name] = HostKeyName(captured);
                    m_inputCapture.clear();
                    changed = true;
                }
                ImGui::TableNextRow();
                ImGui::PushID(f.name);
                ImGui::TableNextColumn();
                ImGui::AlignTextToFramePadding();
                ImGui::TextUnformatted(f.name);
                ImGui::TableNextColumn();
                const bool held = !key.empty() && ImGui::IsKeyDown(HostKeyFromName(key));
                if (capturing)
                    ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.3f, 1.0f), "press a key...");
                else if (key.empty())
                    ImGui::TextDisabled("-");
                else if (held)
                    ImGui::TextColored(ImVec4(0.4f, 1.0f, 0.4f, 1.0f), "%s", key.c_str());
                else
                    ImGui::TextUnformatted(key.c_str());
                ImGui::TableNextColumn();
                if (ImGui::SmallButton(capturing ? "Cancel" : "Set"))
                    m_inputCapture = capturing ? "" : captureId;
                ImGui::SameLine();
                ImGui::BeginDisabled(key.empty());
                if (ImGui::SmallButton("Clear")) {
                    cfg.keyboardJoystick.keys.erase(f.name);
                    changed = true;
                }
                ImGui::EndDisabled();
                ImGui::PopID();
            }
            ImGui::EndTable();
        }
        if (ImGui::Button("Default Keys##kbjoy")) {
            cfg.keyboardJoystick.keys = core::DefaultKeyboardJoystickKeys();
            changed = true;
        }
    } else {
        // Which inputs of the highlighted controller are pressed now, to find a button by
        // pressing it. The default entry shows any connected controller's.
        GLFWgamepadstate state{};
        bool haveState = false;
        for (const auto& c : controllers) {
            if (!isDefault && c.name != m_inputSource)
                continue;
            GLFWgamepadstate s{};
            if (glfwGetGamepadState(c.id, &s)) {
                for (int b = 0; b <= GLFW_GAMEPAD_BUTTON_LAST; ++b)
                    state.buttons[b] = state.buttons[b] || s.buttons[b];
                for (int a = 0; a <= GLFW_GAMEPAD_AXIS_LAST; ++a)
                    if (std::abs(s.axes[a]) > std::abs(state.axes[a]))
                        state.axes[a] = s.axes[a];
                haveState = true;
            }
        }
        if (ImGui::BeginTable("##padbind", 2,
                              ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV |
                                  ImGuiTableFlags_ScrollY,
                              ImVec2(0, Em(260)))) {
            ImGui::TableSetupScrollFreeze(0, 1);
            ImGui::TableSetupColumn("Controller input", ImGuiTableColumnFlags_WidthFixed, Em(150));
            ImGui::TableSetupColumn("Drives", ImGuiTableColumnFlags_WidthStretch);
            ImGui::TableHeadersRow();
            for (const auto& input : core::PadInputs()) {
                ImGui::TableNextRow();
                ImGui::PushID(input.name);
                ImGui::TableNextColumn();
                ImGui::AlignTextToFramePadding();
                if (haveState && PadInputPressed(state, input))
                    ImGui::TextColored(ImVec4(0.4f, 1.0f, 0.4f, 1.0f), "%s", input.name);
                else
                    ImGui::TextUnformatted(input.name);
                ImGui::TableNextColumn();
                auto it = pad->bindings.find(input.name);
                core::InputTarget target =
                    it != pad->bindings.end() ? it->second : core::InputTarget{};
                ImGui::SetNextItemWidth(-FLT_MIN);
                if (TargetCombo("##target", target)) {
                    if (target.kind == core::InputTarget::Kind::None)
                        pad->bindings.erase(input.name);
                    else
                        pad->bindings[input.name] = target;
                }
                ImGui::PopID();
            }
            ImGui::EndTable();
        }
        if (ImGui::Button("Default Bindings##pad"))
            pad->bindings = core::DefaultPadBindings();
        if (!isDefault) {
            ImGui::SameLine();
            if (ImGui::Button("Forget This Controller")) {
                cfg.pads.erase(m_inputSource);
                pad = nullptr;
                changed = true;
            }
        }
    }
    if (pad && !(padBefore == *pad))
        changed = true;
    if (pad == nullptr && !isKeyboard)
        routing = nullptr;
    if (routing && !(routingBefore == *routing))
        changed = true;

    // ---------------------------------------------------------------- port devices
    ImGui::SeparatorText("Ports");
    for (int amigaPort : {1, 0}) {
        ImGui::PushID(amigaPort);
        label(amigaPort == 1 ? "Port 1" : "Port 0");
        core::PortDevice& device = cfg.portDevices[amigaPort];
        ImGui::SetNextItemWidth(Em(180));
        if (ImGui::BeginCombo("##device", core::PortDeviceName(device))) {
            for (auto d : {core::PortDevice::Default, core::PortDevice::Analog,
                           core::PortDevice::LightPen, core::PortDevice::LightGun}) {
                // A light pen is the joystick port's alone (core::PortDeviceAllowed).
                ImGui::BeginDisabled(!core::PortDeviceAllowed(amigaPort, d));
                if (ImGui::Selectable(core::PortDeviceName(d), device == d) && device != d) {
                    device = d;
                    changed = true;
                }
                ImGui::EndDisabled();
            }
            ImGui::EndCombo();
        }
        ImGui::PopID();
    }

    // ---------------------------------------------------------------- analog stick mouse
    ImGui::SeparatorText("Analog Stick Mouse");
    core::AnalogMouseConfig& am = cfg.analogMouse;
    const core::AnalogMouseConfig amBefore = am;
    label("Stick");
    ImGui::SetNextItemWidth(Em(180));
    if (ImGui::BeginCombo("##amstick", core::AnalogMouseStickName(am.stick))) {
        for (auto s : {core::AnalogMouseStick::Off, core::AnalogMouseStick::Left,
                       core::AnalogMouseStick::Right, core::AnalogMouseStick::Both})
            if (ImGui::Selectable(core::AnalogMouseStickName(s), am.stick == s))
                am.stick = s;
        ImGui::EndCombo();
    }
    // The dead zone is the analog joystick's as well as the mouse's.
    const bool analogPort = cfg.portDevices[0] == core::PortDevice::Analog ||
                            cfg.portDevices[1] == core::PortDevice::Analog;
    const bool mouseOff = am.stick == core::AnalogMouseStick::Off;
    label("Dead zone");
    ImGui::BeginDisabled(mouseOff && !analogPort);
    ImGui::SetNextItemWidth(Em(180));
    if (ImGui::SliderInt("##amdead", &am.deadzone, 0, core::kMaxAnalogDeadzone, "%d%%",
                         ImGuiSliderFlags_AlwaysClamp))
        am.deadzone = core::SnapAnalogDeadzone(am.deadzone);
    ImGui::EndDisabled();
    // With an analog joystick plugged in, PuAE reads every left stick as pots.
    label("Left speed");
    ImGui::BeginDisabled(analogPort || (am.stick != core::AnalogMouseStick::Left &&
                                        am.stick != core::AnalogMouseStick::Both));
    ImGui::SetNextItemWidth(Em(180));
    if (ImGui::SliderInt("##amleft", &am.speedLeft, core::kMinAnalogSpeed, core::kMaxAnalogSpeed,
                         "%d%%", ImGuiSliderFlags_AlwaysClamp))
        am.speedLeft = core::SnapAnalogSpeed(am.speedLeft);
    ImGui::EndDisabled();
    label("Right speed");
    ImGui::BeginDisabled(am.stick != core::AnalogMouseStick::Right &&
                         am.stick != core::AnalogMouseStick::Both);
    ImGui::SetNextItemWidth(Em(180));
    if (ImGui::SliderInt("##amright", &am.speedRight, core::kMinAnalogSpeed, core::kMaxAnalogSpeed,
                         "%d%%", ImGuiSliderFlags_AlwaysClamp))
        am.speedRight = core::SnapAnalogSpeed(am.speedRight);
    ImGui::EndDisabled();
    if (!(am == amBefore))
        changed = true;

    // ---------------------------------------------------------------- key remaps
    ImGui::SeparatorText("Keyboard");
    // A remap being added takes its host key from the capture.
    if (m_inputCapture == "remap:" && captured != ImGuiKey_None) {
        const std::string host = HostKeyName(captured);
        if (!cfg.keyRemaps.count(host))
            cfg.keyRemaps[host] = -1;
        m_inputRemap = host;
        m_inputCapture.clear();
        changed = true;
    }
    if (ImGui::BeginTable("##remaps", 2,
                          ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV |
                              ImGuiTableFlags_ScrollY,
                          ImVec2(0, ImGui::GetTextLineHeightWithSpacing() *
                                        (1.5f + std::clamp<size_t>(cfg.keyRemaps.size(), 2, 8))))) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("Host key", ImGuiTableColumnFlags_WidthFixed, Em(150));
        ImGui::TableSetupColumn("Amiga key", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableHeadersRow();
        for (const auto& [host, code] : cfg.keyRemaps) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::PushID(host.c_str());
            if (ImGui::Selectable(host.c_str(), m_inputRemap == host,
                                  ImGuiSelectableFlags_SpanAllColumns))
                m_inputRemap = host;
            ImGui::PopID();
            ImGui::TableNextColumn();
            if (code < 0)
                ImGui::TextDisabled("Nothing");
            else
                ImGui::TextUnformatted(AmigaKeyLabel(code).c_str());
        }
        ImGui::EndTable();
    }

    const bool addCapturing = m_inputCapture == "remap:";
    if (ImGui::Button(addCapturing ? "Press a host key... (Esc cancels)" : "Add Remap..."))
        m_inputCapture = addCapturing ? "" : "remap:";

    auto selected = cfg.keyRemaps.find(m_inputRemap);
    ImGui::BeginDisabled(selected == cfg.keyRemaps.end());
    label("Host key");
    ImGui::TextUnformatted(selected != cfg.keyRemaps.end() ? m_inputRemap.c_str() : "-");
    label("Sends");
    int code = selected != cfg.keyRemaps.end() ? selected->second : -1;
    ImGui::SetNextItemWidth(Em(220));
    if (AmigaKeyCombo("##remapTarget", code, true) && selected != cfg.keyRemaps.end()) {
        selected->second = code;
        changed = true;
    }
    ImGui::SameLine();
    if (ImGui::Button("Remove##remap") && selected != cfg.keyRemaps.end()) {
        cfg.keyRemaps.erase(selected);
        m_inputRemap.clear();
        changed = true;
    }
    ImGui::EndDisabled();

    if (changed)
        ApplyInputConfig(cfg);
}

} // namespace adm::ui
