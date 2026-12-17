#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include <nlohmann/json_fwd.hpp>

// Host input configuration: what each host input drives on the Amiga.
//
// Two kinds of host joystick feed the emulated joystick ports - the keyboard joystick (host
// keys standing in for a stick) and game controllers - and each can be put in either Amiga
// port, or none, with autofire on its fire buttons. A controller's inputs are bound one by
// one, each to a joystick function or to an Amiga key. Host keyboard keys can be remapped to
// other Amiga keys, or switched off.
//
// Host keys are named as Dear ImGui names them ("UpArrow", "A", "F11"): the core never sees a
// host key code, and the UI layer resolves the names. Amiga keys are RetroKey names
// (RetroKeyNames.h). Joystick functions are libretro joypad ids, which PuAE maps to the
// Amiga's fire buttons (B = fire 1, A = fire 2) and the CD32 pad's buttons.

namespace adm::core {

// libretro RETRO_DEVICE_ID_JOYPAD_* values, spelt out so this header needs no libretro.h.
namespace joypad {
constexpr int B = 0;
constexpr int Y = 1;
constexpr int Select = 2;
constexpr int Start = 3;
constexpr int Up = 4;
constexpr int Down = 5;
constexpr int Left = 6;
constexpr int Right = 7;
constexpr int A = 8;
constexpr int X = 9;
constexpr int L = 10;
constexpr int R = 11;
constexpr int L2 = 12;
constexpr int R2 = 13;
} // namespace joypad

// One function of the emulated joystick a host input can drive.
struct JoyFunctionInfo
{
    const char* name; // "Fire 1", "Up", "Green", ...
    int joypadId;
};
// Every joystick function, directions and the two fire buttons first, then the CD32 pad's.
const std::vector<JoyFunctionInfo>& JoyFunctions();
// The function's name for a joypad id, or nullptr.
const char* JoyFunctionName(int joypadId);
// Case-insensitive; false when the name is not a function.
bool LookupJoyFunction(const std::string& name, int& joypadId);

// One input of a game controller, in GLFW's standard gamepad layout.
struct PadInputInfo
{
    const char* name; // "A", "D-Pad Up", "Left Stick Left", "Left Trigger", ...
    bool axis;        // false: a GLFW_GAMEPAD_BUTTON_* index; true: a GLFW_GAMEPAD_AXIS_*
    int index;
    int sign; // axes only: -1 or +1, the direction that counts as pressed
};
const std::vector<PadInputInfo>& PadInputs();
// Index into PadInputs(), or -1.
int LookupPadInput(const std::string& name);
// An axis is pressed past this deflection, as the fixed mapping always did.
constexpr float kPadAxisThreshold = 0.5f;

// What a host input drives: nothing, a joystick function, or an Amiga key.
struct InputTarget
{
    enum class Kind : uint8_t { None, Joypad, Key };
    Kind kind = Kind::None;
    int code = 0; // a joypad id, or a RetroKey code

    static InputTarget Joy(int joypadId) { return {Kind::Joypad, joypadId}; }
    static InputTarget AmigaKey(int retroKey) { return {Kind::Key, retroKey}; }

    // "" for none, "joy:Fire 1", "key:Space".
    std::string ToString() const;
    // The forms ToString writes. False (and `out` unchanged) for anything else.
    static bool Parse(const std::string& text, InputTarget& out);
    // What a person reads: "-", "Fire 1", "Key Space".
    std::string Describe() const;

    bool operator==(const InputTarget& o) const { return kind == o.kind && code == o.code; }
    bool operator!=(const InputTarget& o) const { return !(*this == o); }
};

// Which fire buttons repeat by themselves while held.
enum class Autofire : uint8_t { Off, Fire1, Fire2, Both };
const char* AutofireName(Autofire a);
bool LookupAutofire(const std::string& name, Autofire& out);

// What one host joystick (the keyboard joystick, or a controller) plugs into.
struct JoystickRouting
{
    // 1: the joystick port (the default), 0: the mouse port - which takes the mouse's place
    // there, as plugging a stick in does on the real machine - or -1: not connected.
    int amigaPort = 1;
    Autofire autofire = Autofire::Off;
    // Frames the button stays down, then up: 2 is 12.5 presses a second on PAL.
    int autofireFrames = 2;

    bool operator==(const JoystickRouting& o) const
    {
        return amigaPort == o.amigaPort && autofire == o.autofire &&
               autofireFrames == o.autofireFrames;
    }
};
constexpr int kMinAutofireFrames = 1;
constexpr int kMaxAutofireFrames = 25;

struct KeyboardJoystickConfig
{
    JoystickRouting routing;
    // Joystick function name -> host key name. A function with no entry, or an empty name, has
    // no key. Defaults: the arrow keys, A for fire 1 and S for fire 2.
    std::map<std::string, std::string> keys;

    bool operator==(const KeyboardJoystickConfig& o) const
    {
        return routing == o.routing && keys == o.keys;
    }
};

struct PadConfig
{
    JoystickRouting routing;
    // Pad input name -> what it drives. Starts as DefaultPadBindings().
    std::map<std::string, InputTarget> bindings;

    bool operator==(const PadConfig& o) const
    {
        return routing == o.routing && bindings == o.bindings;
    }
};

// What is plugged into an Amiga port, beyond what the joystick routing gives it. Default is the
// mouse in port 0 and the joystick (or CD32 pad) in port 1, taken over by whatever the routing
// puts there. The others are PuAE's own controller types: an analog joystick (paddles; the
// POTxDAT counters, fed from a controller's left stick), and a light pen or the Trojan Phazer
// lightgun (the VPOSR/VHPOSR light pen latch, fed from the host mouse over the picture). The
// core has the light pen on the joystick port only - where every Amiga but the A1000 takes it.
enum class PortDevice : uint8_t { Default, Analog, LightPen, LightGun };
// "Default", "Analog joystick", "Light pen", "Lightgun".
const char* PortDeviceName(PortDevice d);
// Case-insensitive; also "analog", "paddles", "lightpen", "gun". False for anything else.
bool LookupPortDevice(const std::string& name, PortDevice& out);
// Whether `d` may go in Amiga port `amigaPort` (0 or 1).
bool PortDeviceAllowed(int amigaPort, PortDevice d);
inline bool IsLightDevice(PortDevice d)
{
    return d == PortDevice::LightPen || d == PortDevice::LightGun;
}

// Analog stick -> mouse (the core's puae_analogmouse*): which stick moves the Amiga mouse, how
// far it must move first, and how fast.
enum class AnalogMouseStick : uint8_t { Off, Left, Right, Both };
const char* AnalogMouseStickName(AnalogMouseStick s); // "Off", "Left", "Right", "Both"
bool LookupAnalogMouseStick(const std::string& name, AnalogMouseStick& out);

struct AnalogMouseConfig
{
    AnalogMouseStick stick = AnalogMouseStick::Off;
    int deadzone = 20;    // percent of full deflection, 0-50 in steps of 5
    int speedLeft = 100;  // percent, 10-300 in steps of 10
    int speedRight = 100; // percent, 10-300 in steps of 10

    bool operator==(const AnalogMouseConfig& o) const
    {
        return stick == o.stick && deadzone == o.deadzone && speedLeft == o.speedLeft &&
               speedRight == o.speedRight;
    }
};
constexpr int kMaxAnalogDeadzone = 50;
constexpr int kAnalogDeadzoneStep = 5;
constexpr int kMinAnalogSpeed = 10;
constexpr int kMaxAnalogSpeed = 300;
constexpr int kAnalogSpeedStep = 10;
// Snaps to the values the core offers.
int SnapAnalogDeadzone(int percent);
int SnapAnalogSpeed(int percent);

struct InputConfig
{
    KeyboardJoystickConfig keyboardJoystick;
    // Per controller, by the name the system gives it. A controller with no entry uses
    // `defaultPad`.
    std::map<std::string, PadConfig> pads;
    PadConfig defaultPad;
    // Host key name -> Amiga key. A RetroKey code, or -1: the host key does nothing.
    std::map<std::string, int> keyRemaps;
    // Indexed by Amiga port.
    PortDevice portDevices[2] = {PortDevice::Default, PortDevice::Default};
    AnalogMouseConfig analogMouse;

    static InputConfig Defaults();
    const PadConfig& PadFor(const std::string& name) const;

    bool operator==(const InputConfig& o) const
    {
        return keyboardJoystick == o.keyboardJoystick && pads == o.pads &&
               defaultPad == o.defaultPad && keyRemaps == o.keyRemaps &&
               portDevices[0] == o.portDevices[0] && portDevices[1] == o.portDevices[1] &&
               analogMouse == o.analogMouse;
    }
    bool operator!=(const InputConfig& o) const { return !(*this == o); }
};

// The keyboard joystick's keys and a controller's bindings as the fixed mapping had them.
std::map<std::string, std::string> DefaultKeyboardJoystickKeys();
std::map<std::string, InputTarget> DefaultPadBindings();

// Autofire: whether a held button reads as down on `frame`. Down for `frames` frames, up for
// as many, from the frame counter, so a recorded run repeats it exactly.
bool AutofirePhaseDown(uint64_t frame, int frames);
// Applies a routing's autofire to a 16-entry joypad button state.
void ApplyAutofire(bool buttons[16], const JoystickRouting& routing, uint64_t frame);

nlohmann::json InputConfigToJson(const InputConfig& cfg);
// Missing or malformed fields keep their defaults; unknown names are dropped.
InputConfig InputConfigFromJson(const nlohmann::json& j);
// What InputConfigFromJson would drop from `patch` (an object in the shape InputConfigToJson
// gives, any part of it, nulls allowed as in a merge patch): unknown fields, functions, inputs,
// targets, Amiga keys and out-of-range values, one line each. Empty when all of it applies.
// Host key names are not checked: they belong to the frontend.
std::vector<std::string> ValidateInputConfigJson(const nlohmann::json& patch);

// The value the configuration gives one of the core's analog-mouse options (puae_analogmouse,
// puae_analogmouse_deadzone, puae_analogmouse_speed, puae_analogmouse_speed_right), in the
// core's own spelling ("both", "20", "1.5"). Empty for any other key.
std::string AnalogMouseCoreValue(const AnalogMouseConfig& cfg, const std::string& key);

} // namespace adm::core
