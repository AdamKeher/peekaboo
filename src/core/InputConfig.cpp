#include "InputConfig.h"

#include <algorithm>
#include <cctype>

#include <nlohmann/json.hpp>

#include "RetroKeyNames.h"

namespace adm::core {

namespace {

std::string Lower(const std::string& s)
{
    std::string out(s);
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

constexpr const char* kJoyPrefix = "joy:";
constexpr const char* kKeyPrefix = "key:";

} // namespace

const std::vector<JoyFunctionInfo>& JoyFunctions()
{
    static const std::vector<JoyFunctionInfo> kFunctions = {
        {"Up", joypad::Up},
        {"Down", joypad::Down},
        {"Left", joypad::Left},
        {"Right", joypad::Right},
        {"Fire 1", joypad::B},
        {"Fire 2", joypad::A},
        // The CD32 pad's other buttons (PuAE's RetroPad layout).
        {"Green", joypad::Y},
        {"Yellow", joypad::X},
        {"Rewind", joypad::L},
        {"Forward", joypad::R},
        {"Play", joypad::Start},
        // RetroPad buttons with no Amiga meaning of their own, kept so the old fixed mapping
        // can still be expressed.
        {"Select", joypad::Select},
        {"L2", joypad::L2},
        {"R2", joypad::R2},
    };
    return kFunctions;
}

const char* JoyFunctionName(int joypadId)
{
    for (const auto& f : JoyFunctions())
        if (f.joypadId == joypadId)
            return f.name;
    return nullptr;
}

bool LookupJoyFunction(const std::string& name, int& joypadId)
{
    const std::string want = Lower(name);
    for (const auto& f : JoyFunctions()) {
        if (Lower(f.name) == want) {
            joypadId = f.joypadId;
            return true;
        }
    }
    return false;
}

const std::vector<PadInputInfo>& PadInputs()
{
    // GLFW_GAMEPAD_BUTTON_* / GLFW_GAMEPAD_AXIS_* values; AmigaEmulator.cpp static_asserts them.
    static const std::vector<PadInputInfo> kInputs = {
        {"A", false, 0, 0},
        {"B", false, 1, 0},
        {"X", false, 2, 0},
        {"Y", false, 3, 0},
        {"Left Bumper", false, 4, 0},
        {"Right Bumper", false, 5, 0},
        {"Back", false, 6, 0},
        {"Start", false, 7, 0},
        {"Guide", false, 8, 0},
        {"Left Stick Click", false, 9, 0},
        {"Right Stick Click", false, 10, 0},
        {"D-Pad Up", false, 11, 0},
        {"D-Pad Right", false, 12, 0},
        {"D-Pad Down", false, 13, 0},
        {"D-Pad Left", false, 14, 0},
        {"Left Stick Up", true, 1, -1},
        {"Left Stick Down", true, 1, +1},
        {"Left Stick Left", true, 0, -1},
        {"Left Stick Right", true, 0, +1},
        {"Right Stick Up", true, 3, -1},
        {"Right Stick Down", true, 3, +1},
        {"Right Stick Left", true, 2, -1},
        {"Right Stick Right", true, 2, +1},
        {"Left Trigger", true, 4, +1},
        {"Right Trigger", true, 5, +1},
    };
    return kInputs;
}

int LookupPadInput(const std::string& name)
{
    const std::string want = Lower(name);
    const auto& inputs = PadInputs();
    for (size_t i = 0; i < inputs.size(); ++i)
        if (Lower(inputs[i].name) == want)
            return static_cast<int>(i);
    return -1;
}

std::string InputTarget::ToString() const
{
    switch (kind) {
        case Kind::Joypad:
            if (const char* n = JoyFunctionName(code))
                return std::string(kJoyPrefix) + n;
            return {};
        case Kind::Key:
            if (const char* n = RetroKeyName(code))
                return std::string(kKeyPrefix) + n;
            return {};
        case Kind::None:
            break;
    }
    return {};
}

bool InputTarget::Parse(const std::string& text, InputTarget& out)
{
    if (text.empty()) {
        out = InputTarget{};
        return true;
    }
    if (text.rfind(kJoyPrefix, 0) == 0) {
        int id = 0;
        if (!LookupJoyFunction(text.substr(4), id))
            return false;
        out = Joy(id);
        return true;
    }
    if (text.rfind(kKeyPrefix, 0) == 0) {
        int code = 0;
        if (!LookupRetroKey(text.substr(4), code))
            return false;
        out = AmigaKey(code);
        return true;
    }
    return false;
}

std::string InputTarget::Describe() const
{
    switch (kind) {
        case Kind::Joypad:
            if (const char* n = JoyFunctionName(code))
                return n;
            break;
        case Kind::Key:
            if (const char* n = RetroKeyName(code))
                return std::string("Key ") + n;
            break;
        case Kind::None:
            break;
    }
    return "-";
}

const char* AutofireName(Autofire a)
{
    switch (a) {
        case Autofire::Fire1:
            return "Fire 1";
        case Autofire::Fire2:
            return "Fire 2";
        case Autofire::Both:
            return "Both";
        case Autofire::Off:
            break;
    }
    return "Off";
}

bool LookupAutofire(const std::string& name, Autofire& out)
{
    const std::string want = Lower(name);
    for (Autofire a : {Autofire::Off, Autofire::Fire1, Autofire::Fire2, Autofire::Both}) {
        if (Lower(AutofireName(a)) == want) {
            out = a;
            return true;
        }
    }
    return false;
}

const char* PortDeviceName(PortDevice d)
{
    switch (d) {
        case PortDevice::Analog:
            return "Analog joystick";
        case PortDevice::LightPen:
            return "Light pen";
        case PortDevice::LightGun:
            return "Lightgun";
        case PortDevice::Default:
            break;
    }
    return "Default";
}

bool LookupPortDevice(const std::string& name, PortDevice& out)
{
    const std::string want = Lower(name);
    for (PortDevice d :
         {PortDevice::Default, PortDevice::Analog, PortDevice::LightPen, PortDevice::LightGun}) {
        if (Lower(PortDeviceName(d)) == want) {
            out = d;
            return true;
        }
    }
    static const std::pair<const char*, PortDevice> kAliases[] = {
        {"analog", PortDevice::Analog},     {"paddles", PortDevice::Analog},
        {"lightpen", PortDevice::LightPen}, {"light gun", PortDevice::LightGun},
        {"gun", PortDevice::LightGun},
    };
    for (const auto& [alias, d] : kAliases) {
        if (want == alias) {
            out = d;
            return true;
        }
    }
    return false;
}

bool PortDeviceAllowed(int amigaPort, PortDevice d)
{
    if (amigaPort == 1)
        return true;
    // PuAE maps a light pen on its port 1 onto UAE's joystick devices and feeds its trigger
    // through the mouse, which leaves it half wired; the Amiga's own light pen input is
    // port 1's on everything but the A1000. An analog joystick takes port 0 from the mouse since
    // core 1.130.0 (patch 1670): before it, PuAE's mouse kept port 0's pot lines as its second
    // and third buttons and UAE stopped their counts at 10 (POT0DAT $0A0A).
    return amigaPort == 0 && (d == PortDevice::Default || d == PortDevice::Analog);
}

const char* AnalogMouseStickName(AnalogMouseStick s)
{
    switch (s) {
        case AnalogMouseStick::Left:
            return "Left";
        case AnalogMouseStick::Right:
            return "Right";
        case AnalogMouseStick::Both:
            return "Both";
        case AnalogMouseStick::Off:
            break;
    }
    return "Off";
}

bool LookupAnalogMouseStick(const std::string& name, AnalogMouseStick& out)
{
    const std::string want = Lower(name);
    for (AnalogMouseStick s : {AnalogMouseStick::Off, AnalogMouseStick::Left,
                               AnalogMouseStick::Right, AnalogMouseStick::Both}) {
        if (Lower(AnalogMouseStickName(s)) == want) {
            out = s;
            return true;
        }
    }
    return false;
}

int SnapAnalogDeadzone(int percent)
{
    const int p = std::clamp(percent, 0, kMaxAnalogDeadzone);
    return (p + kAnalogDeadzoneStep / 2) / kAnalogDeadzoneStep * kAnalogDeadzoneStep;
}

int SnapAnalogSpeed(int percent)
{
    const int p = std::clamp(percent, kMinAnalogSpeed, kMaxAnalogSpeed);
    return (p + kAnalogSpeedStep / 2) / kAnalogSpeedStep * kAnalogSpeedStep;
}

std::string AnalogMouseCoreValue(const AnalogMouseConfig& cfg, const std::string& key)
{
    // The speeds are the core's "0.1" .. "3.0".
    auto speed = [](int percent) {
        const int p = SnapAnalogSpeed(percent);
        return std::to_string(p / 100) + "." + std::to_string(p / 10 % 10);
    };
    if (key == "puae_analogmouse") {
        switch (cfg.stick) {
            case AnalogMouseStick::Left:
                return "left";
            case AnalogMouseStick::Right:
                return "right";
            case AnalogMouseStick::Both:
                return "both";
            case AnalogMouseStick::Off:
                break;
        }
        return "disabled";
    }
    if (key == "puae_analogmouse_deadzone")
        return std::to_string(SnapAnalogDeadzone(cfg.deadzone));
    if (key == "puae_analogmouse_speed")
        return speed(cfg.speedLeft);
    if (key == "puae_analogmouse_speed_right")
        return speed(cfg.speedRight);
    return {};
}

std::map<std::string, std::string> DefaultKeyboardJoystickKeys()
{
    return {{"Up", "UpArrow"},       {"Down", "DownArrow"}, {"Left", "LeftArrow"},
            {"Right", "RightArrow"}, {"Fire 1", "A"},       {"Fire 2", "S"}};
}

std::map<std::string, InputTarget> DefaultPadBindings()
{
    using T = InputTarget;
    // What PollGamepad hard-wired before it was configurable: the D-pad and the left stick are
    // the stick, the face buttons the CD32 pad's colours with A as fire 1.
    return {
        {"D-Pad Up", T::Joy(joypad::Up)},
        {"D-Pad Down", T::Joy(joypad::Down)},
        {"D-Pad Left", T::Joy(joypad::Left)},
        {"D-Pad Right", T::Joy(joypad::Right)},
        {"Left Stick Up", T::Joy(joypad::Up)},
        {"Left Stick Down", T::Joy(joypad::Down)},
        {"Left Stick Left", T::Joy(joypad::Left)},
        {"Left Stick Right", T::Joy(joypad::Right)},
        {"A", T::Joy(joypad::B)},
        {"B", T::Joy(joypad::A)},
        {"X", T::Joy(joypad::Y)},
        {"Y", T::Joy(joypad::X)},
        {"Left Bumper", T::Joy(joypad::L)},
        {"Right Bumper", T::Joy(joypad::R)},
        {"Left Stick Click", T::Joy(joypad::L2)},
        {"Right Stick Click", T::Joy(joypad::R2)},
        {"Back", T::Joy(joypad::Select)},
        {"Start", T::Joy(joypad::Start)},
    };
}

InputConfig InputConfig::Defaults()
{
    InputConfig cfg;
    cfg.keyboardJoystick.keys = DefaultKeyboardJoystickKeys();
    cfg.defaultPad.bindings = DefaultPadBindings();
    return cfg;
}

const PadConfig& InputConfig::PadFor(const std::string& name) const
{
    auto it = pads.find(name);
    return it != pads.end() ? it->second : defaultPad;
}

bool AutofirePhaseDown(uint64_t frame, int frames)
{
    const int n = std::clamp(frames, kMinAutofireFrames, kMaxAutofireFrames);
    return (frame / static_cast<uint64_t>(n)) % 2 == 0;
}

void ApplyAutofire(bool buttons[16], const JoystickRouting& routing, uint64_t frame)
{
    if (routing.autofire == Autofire::Off || AutofirePhaseDown(frame, routing.autofireFrames))
        return;
    if (routing.autofire == Autofire::Fire1 || routing.autofire == Autofire::Both)
        buttons[joypad::B] = false;
    if (routing.autofire == Autofire::Fire2 || routing.autofire == Autofire::Both)
        buttons[joypad::A] = false;
}

namespace {

nlohmann::json RoutingToJson(const JoystickRouting& r)
{
    return {{"amigaPort", r.amigaPort},
            {"autofire", AutofireName(r.autofire)},
            {"autofireFrames", r.autofireFrames}};
}

void RoutingFromJson(const nlohmann::json& j, JoystickRouting& r)
{
    if (!j.is_object())
        return;
    if (auto it = j.find("amigaPort"); it != j.end() && it->is_number_integer()) {
        const int p = it->get<int>();
        if (p >= -1 && p <= 1)
            r.amigaPort = p;
    }
    if (auto it = j.find("autofire"); it != j.end() && it->is_string())
        LookupAutofire(it->get<std::string>(), r.autofire);
    if (auto it = j.find("autofireFrames"); it != j.end() && it->is_number_integer())
        r.autofireFrames = std::clamp(it->get<int>(), kMinAutofireFrames, kMaxAutofireFrames);
}

nlohmann::json PadToJson(const PadConfig& p)
{
    nlohmann::json bindings = nlohmann::json::object();
    // Every input is written, unbound ones as "", so a binding removed from the defaults stays
    // removed when the defaults are applied under it on load.
    for (const auto& input : PadInputs()) {
        auto it = p.bindings.find(input.name);
        bindings[input.name] = it != p.bindings.end() ? it->second.ToString() : std::string();
    }
    return {{"routing", RoutingToJson(p.routing)}, {"bindings", bindings}};
}

PadConfig PadFromJson(const nlohmann::json& j)
{
    PadConfig p;
    p.bindings = DefaultPadBindings();
    if (!j.is_object())
        return p;
    if (auto it = j.find("routing"); it != j.end())
        RoutingFromJson(*it, p.routing);
    if (auto it = j.find("bindings"); it != j.end() && it->is_object()) {
        for (const auto& [name, value] : it->items()) {
            const int idx = LookupPadInput(name);
            if (idx < 0 || !value.is_string())
                continue;
            InputTarget t;
            if (!InputTarget::Parse(value.get<std::string>(), t))
                continue;
            const std::string canonical = PadInputs()[idx].name;
            if (t.kind == InputTarget::Kind::None)
                p.bindings.erase(canonical);
            else
                p.bindings[canonical] = t;
        }
    }
    return p;
}

void ValidateRouting(const nlohmann::json& j, const std::string& where,
                     std::vector<std::string>& out)
{
    if (j.is_null())
        return;
    if (!j.is_object()) {
        out.push_back(where + ": must be an object");
        return;
    }
    for (const auto& [key, value] : j.items()) {
        if (value.is_null())
            continue;
        if (key == "amigaPort") {
            if (!value.is_number_integer() || value.get<int>() < -1 || value.get<int>() > 1)
                out.push_back(where + ".amigaPort: must be 1, 0 or -1 (none)");
        } else if (key == "autofire") {
            Autofire a = Autofire::Off;
            if (!value.is_string() || !LookupAutofire(value.get<std::string>(), a))
                out.push_back(where + ".autofire: must be Off, Fire 1, Fire 2 or Both");
        } else if (key == "autofireFrames") {
            if (!value.is_number_integer() || value.get<int>() < kMinAutofireFrames ||
                value.get<int>() > kMaxAutofireFrames)
                out.push_back(where + ".autofireFrames: must be " +
                              std::to_string(kMinAutofireFrames) + "-" +
                              std::to_string(kMaxAutofireFrames));
        } else {
            out.push_back(where + "." + key + ": unknown field");
        }
    }
}

void ValidatePad(const nlohmann::json& j, const std::string& where, std::vector<std::string>& out)
{
    if (j.is_null())
        return;
    if (!j.is_object()) {
        out.push_back(where + ": must be an object");
        return;
    }
    for (const auto& [key, value] : j.items()) {
        if (key == "routing") {
            ValidateRouting(value, where + ".routing", out);
        } else if (key == "bindings") {
            if (value.is_null())
                continue;
            if (!value.is_object()) {
                out.push_back(where + ".bindings: must be an object");
                continue;
            }
            for (const auto& [input, target] : value.items()) {
                if (LookupPadInput(input) < 0) {
                    out.push_back(where + ".bindings." + input + ": unknown controller input");
                    continue;
                }
                InputTarget t;
                if (!target.is_null() &&
                    (!target.is_string() || !InputTarget::Parse(target.get<std::string>(), t)))
                    out.push_back(where + ".bindings." + input +
                                  ": must be \"joy:<function>\", \"key:<Amiga key>\" or \"\"");
            }
        } else {
            out.push_back(where + "." + key + ": unknown field");
        }
    }
}

const char* const kPortKeys[2] = {"port0", "port1"};

void ValidatePortDevices(const nlohmann::json& j, std::vector<std::string>& out)
{
    if (!j.is_object()) {
        out.push_back("portDevices: must be an object");
        return;
    }
    for (const auto& [key, value] : j.items()) {
        if (value.is_null())
            continue;
        const int port = key == kPortKeys[0] ? 0 : key == kPortKeys[1] ? 1 : -1;
        if (port < 0) {
            out.push_back("portDevices." + key + ": unknown field (port0 or port1)");
            continue;
        }
        PortDevice d = PortDevice::Default;
        if (!value.is_string() || !LookupPortDevice(value.get<std::string>(), d))
            out.push_back("portDevices." + key +
                          ": must be Default, Analog joystick, Light pen or Lightgun");
        else if (!PortDeviceAllowed(port, d))
            out.push_back("portDevices." + key + (d == PortDevice::Analog ? ": an " : ": a ") +
                          PortDeviceName(d) +
                          (IsLightDevice(d) ? " goes in port 1, the Amiga's light pen port"
                                            : " goes in port 1: PuAE does not charge port 0's "
                                              "pots"));
    }
}

void ValidateAnalogMouse(const nlohmann::json& j, std::vector<std::string>& out)
{
    if (!j.is_object()) {
        out.push_back("analogMouse: must be an object");
        return;
    }
    auto stepped = [](const nlohmann::json& v, int lo, int hi, int step) {
        return v.is_number_integer() && v.get<int>() >= lo && v.get<int>() <= hi &&
               v.get<int>() % step == 0;
    };
    for (const auto& [key, value] : j.items()) {
        if (value.is_null())
            continue;
        if (key == "stick") {
            AnalogMouseStick s = AnalogMouseStick::Off;
            if (!value.is_string() || !LookupAnalogMouseStick(value.get<std::string>(), s))
                out.push_back("analogMouse.stick: must be Off, Left, Right or Both");
        } else if (key == "deadzone") {
            if (!stepped(value, 0, kMaxAnalogDeadzone, kAnalogDeadzoneStep))
                out.push_back("analogMouse.deadzone: must be 0-50 (percent) in steps of 5");
        } else if (key == "speed" || key == "speedRight") {
            if (!stepped(value, kMinAnalogSpeed, kMaxAnalogSpeed, kAnalogSpeedStep))
                out.push_back("analogMouse." + key + ": must be 10-300 (percent) in steps of 10");
        } else {
            out.push_back("analogMouse." + key + ": unknown field");
        }
    }
}

} // namespace

std::vector<std::string> ValidateInputConfigJson(const nlohmann::json& patch)
{
    std::vector<std::string> out;
    if (!patch.is_object()) {
        out.push_back("config: must be an object");
        return out;
    }
    for (const auto& [key, value] : patch.items()) {
        if (value.is_null())
            continue;
        if (key == "keyboardJoystick") {
            if (!value.is_object()) {
                out.push_back("keyboardJoystick: must be an object");
                continue;
            }
            for (const auto& [kbKey, kbValue] : value.items()) {
                if (kbKey == "routing") {
                    ValidateRouting(kbValue, "keyboardJoystick.routing", out);
                } else if (kbKey == "keys") {
                    if (kbValue.is_null())
                        continue;
                    if (!kbValue.is_object()) {
                        out.push_back("keyboardJoystick.keys: must be an object");
                        continue;
                    }
                    for (const auto& [fn, hostKey] : kbValue.items()) {
                        int id = 0;
                        if (!LookupJoyFunction(fn, id))
                            out.push_back("keyboardJoystick.keys." + fn + ": unknown function");
                        else if (!hostKey.is_null() && !hostKey.is_string())
                            out.push_back("keyboardJoystick.keys." + fn +
                                          ": must be a host key name or \"\"");
                    }
                } else {
                    out.push_back("keyboardJoystick." + kbKey + ": unknown field");
                }
            }
        } else if (key == "defaultPad") {
            ValidatePad(value, "defaultPad", out);
        } else if (key == "pads") {
            if (!value.is_object()) {
                out.push_back("pads: must be an object");
                continue;
            }
            for (const auto& [name, pad] : value.items())
                ValidatePad(pad, "pads." + name, out);
        } else if (key == "keyRemaps") {
            if (!value.is_object()) {
                out.push_back("keyRemaps: must be an object");
                continue;
            }
            for (const auto& [host, target] : value.items()) {
                if (target.is_null())
                    continue;
                int code = 0;
                if (!target.is_string())
                    out.push_back("keyRemaps." + host + ": must be an Amiga key name or \"\"");
                else if (!target.get<std::string>().empty() &&
                         !LookupRetroKey(target.get<std::string>(), code))
                    out.push_back("keyRemaps." + host + ": unknown Amiga key \"" +
                                  target.get<std::string>() + "\"");
            }
        } else if (key == "portDevices") {
            ValidatePortDevices(value, out);
        } else if (key == "analogMouse") {
            ValidateAnalogMouse(value, out);
        } else {
            out.push_back(key + ": unknown field");
        }
    }
    return out;
}

nlohmann::json InputConfigToJson(const InputConfig& cfg)
{
    nlohmann::json kbKeys = nlohmann::json::object();
    for (const auto& f : JoyFunctions()) {
        auto it = cfg.keyboardJoystick.keys.find(f.name);
        kbKeys[f.name] = it != cfg.keyboardJoystick.keys.end() ? it->second : std::string();
    }
    nlohmann::json pads = nlohmann::json::object();
    for (const auto& [name, pad] : cfg.pads)
        pads[name] = PadToJson(pad);
    nlohmann::json remaps = nlohmann::json::object();
    for (const auto& [host, code] : cfg.keyRemaps) {
        const char* n = code >= 0 ? RetroKeyName(code) : nullptr;
        remaps[host] = n ? n : "";
    }
    return {{"keyboardJoystick",
             {{"routing", RoutingToJson(cfg.keyboardJoystick.routing)}, {"keys", kbKeys}}},
            {"defaultPad", PadToJson(cfg.defaultPad)},
            {"pads", pads},
            {"keyRemaps", remaps},
            {"portDevices",
             {{kPortKeys[0], PortDeviceName(cfg.portDevices[0])},
              {kPortKeys[1], PortDeviceName(cfg.portDevices[1])}}},
            {"analogMouse",
             {{"stick", AnalogMouseStickName(cfg.analogMouse.stick)},
              {"deadzone", cfg.analogMouse.deadzone},
              {"speed", cfg.analogMouse.speedLeft},
              {"speedRight", cfg.analogMouse.speedRight}}}};
}

InputConfig InputConfigFromJson(const nlohmann::json& j)
{
    InputConfig cfg = InputConfig::Defaults();
    if (!j.is_object())
        return cfg;
    if (auto kb = j.find("keyboardJoystick"); kb != j.end() && kb->is_object()) {
        if (auto it = kb->find("routing"); it != kb->end())
            RoutingFromJson(*it, cfg.keyboardJoystick.routing);
        if (auto it = kb->find("keys"); it != kb->end() && it->is_object()) {
            for (const auto& [name, value] : it->items()) {
                int id = 0;
                if (!LookupJoyFunction(name, id) || !value.is_string())
                    continue;
                const std::string canonical = JoyFunctionName(id);
                const std::string key = value.get<std::string>();
                if (key.empty())
                    cfg.keyboardJoystick.keys.erase(canonical);
                else
                    cfg.keyboardJoystick.keys[canonical] = key;
            }
        }
    }
    if (auto it = j.find("defaultPad"); it != j.end())
        cfg.defaultPad = PadFromJson(*it);
    if (auto it = j.find("pads"); it != j.end() && it->is_object()) {
        for (const auto& [name, value] : it->items())
            cfg.pads[name] = PadFromJson(value);
    }
    if (auto it = j.find("keyRemaps"); it != j.end() && it->is_object()) {
        for (const auto& [host, value] : it->items()) {
            if (host.empty() || !value.is_string())
                continue;
            const std::string target = value.get<std::string>();
            int code = -1;
            if (!target.empty() && !LookupRetroKey(target, code))
                continue;
            cfg.keyRemaps[host] = code;
        }
    }
    if (auto it = j.find("portDevices"); it != j.end() && it->is_object()) {
        for (int port = 0; port < 2; ++port) {
            auto d = it->find(kPortKeys[port]);
            PortDevice device = PortDevice::Default;
            if (d != it->end() && d->is_string() &&
                LookupPortDevice(d->get<std::string>(), device) && PortDeviceAllowed(port, device))
                cfg.portDevices[port] = device;
        }
    }
    if (auto it = j.find("analogMouse"); it != j.end() && it->is_object()) {
        AnalogMouseConfig& am = cfg.analogMouse;
        if (auto s = it->find("stick"); s != it->end() && s->is_string())
            LookupAnalogMouseStick(s->get<std::string>(), am.stick);
        if (auto d = it->find("deadzone"); d != it->end() && d->is_number_integer())
            am.deadzone = SnapAnalogDeadzone(d->get<int>());
        if (auto s = it->find("speed"); s != it->end() && s->is_number_integer())
            am.speedLeft = SnapAnalogSpeed(s->get<int>());
        if (auto s = it->find("speedRight"); s != it->end() && s->is_number_integer())
            am.speedRight = SnapAnalogSpeed(s->get<int>());
    }
    return cfg;
}

} // namespace adm::core
