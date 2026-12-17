#include "core/AmigaKeyboardLayout.h"
#include "core/InputConfig.h"
#include "core/RetroKeyNames.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <set>

using namespace adm::core;

TEST(InputConfig, DefaultsAreTheOldFixedMapping)
{
    const InputConfig cfg = InputConfig::Defaults();
    EXPECT_EQ(cfg.keyboardJoystick.keys.at("Up"), "UpArrow");
    EXPECT_EQ(cfg.keyboardJoystick.keys.at("Fire 1"), "A");
    EXPECT_EQ(cfg.keyboardJoystick.keys.at("Fire 2"), "S");
    EXPECT_EQ(cfg.keyboardJoystick.routing.amigaPort, 1);
    EXPECT_EQ(cfg.keyboardJoystick.routing.autofire, Autofire::Off);
    // A on the controller was fire 1 (libretro B), B fire 2 (libretro A).
    EXPECT_EQ(cfg.defaultPad.bindings.at("A"), InputTarget::Joy(joypad::B));
    EXPECT_EQ(cfg.defaultPad.bindings.at("B"), InputTarget::Joy(joypad::A));
    EXPECT_EQ(cfg.defaultPad.bindings.at("Left Stick Left"), InputTarget::Joy(joypad::Left));
    EXPECT_EQ(cfg.defaultPad.bindings.count("Guide"), 0u);
}

TEST(InputConfig, TargetsRoundTripThroughText)
{
    for (const auto& f : JoyFunctions()) {
        InputTarget t;
        ASSERT_TRUE(InputTarget::Parse(InputTarget::Joy(f.joypadId).ToString(), t)) << f.name;
        EXPECT_EQ(t, InputTarget::Joy(f.joypadId));
    }
    InputTarget key;
    ASSERT_TRUE(InputTarget::Parse("key:Help", key));
    EXPECT_EQ(key.kind, InputTarget::Kind::Key);
    EXPECT_EQ(key.code, 315);
    EXPECT_EQ(key.ToString(), "key:Help");
    InputTarget none = InputTarget::Joy(joypad::B);
    ASSERT_TRUE(InputTarget::Parse("", none));
    EXPECT_EQ(none.kind, InputTarget::Kind::None);
    InputTarget untouched = InputTarget::Joy(joypad::B);
    EXPECT_FALSE(InputTarget::Parse("joy:Fire 9", untouched));
    EXPECT_FALSE(InputTarget::Parse("key:NoSuchKey", untouched));
    EXPECT_FALSE(InputTarget::Parse("Fire 1", untouched));
    EXPECT_EQ(untouched, InputTarget::Joy(joypad::B));
}

TEST(InputConfig, JsonRoundTripKeepsEveryEdit)
{
    InputConfig cfg = InputConfig::Defaults();
    cfg.keyboardJoystick.routing = {0, Autofire::Both, 5};
    cfg.keyboardJoystick.keys["Fire 1"] = "Space";
    cfg.keyboardJoystick.keys.erase("Fire 2"); // unbound must stay unbound
    PadConfig pad = cfg.defaultPad;
    pad.routing.amigaPort = -1;
    pad.bindings["Y"] = InputTarget::AmigaKey(32);
    pad.bindings.erase("Start"); // a default removed must stay removed
    cfg.pads["Xbox Controller"] = pad;
    cfg.keyRemaps["F11"] = 315; // Help
    cfg.keyRemaps["CapsLock"] = -1;

    const InputConfig back = InputConfigFromJson(InputConfigToJson(cfg));
    EXPECT_EQ(back, cfg);
    EXPECT_EQ(back.keyboardJoystick.keys.count("Fire 2"), 0u);
    EXPECT_EQ(back.pads.at("Xbox Controller").bindings.count("Start"), 0u);
}

TEST(InputConfig, MalformedJsonFallsBackToDefaults)
{
    const InputConfig defaults = InputConfig::Defaults();
    EXPECT_EQ(InputConfigFromJson(nlohmann::json()), defaults);
    EXPECT_EQ(InputConfigFromJson(nlohmann::json::array()), defaults);

    nlohmann::json j = {
        {"keyboardJoystick",
         {{"routing", {{"amigaPort", 7}, {"autofire", "sometimes"}, {"autofireFrames", 1000}}},
          {"keys", {{"Fly", "Q"}, {"Up", 3}}}}},
        {"keyRemaps", {{"F11", "NotAKey"}, {"", "Help"}}},
        {"pads", {{"Pad", {{"bindings", {{"Nope", "joy:Up"}, {"A", "joy:Zap"}}}}}}}};
    const InputConfig cfg = InputConfigFromJson(j);
    EXPECT_EQ(cfg.keyboardJoystick.routing.amigaPort, 1);
    EXPECT_EQ(cfg.keyboardJoystick.routing.autofire, Autofire::Off);
    EXPECT_EQ(cfg.keyboardJoystick.routing.autofireFrames, kMaxAutofireFrames);
    EXPECT_EQ(cfg.keyboardJoystick.keys, DefaultKeyboardJoystickKeys());
    EXPECT_TRUE(cfg.keyRemaps.empty());
    EXPECT_EQ(cfg.pads.at("Pad").bindings, DefaultPadBindings());
}

TEST(InputConfig, MergePatchChangesOnlyWhatItNames)
{
    // configure_input's contract: a partial object is a JSON merge patch.
    InputConfig cfg = InputConfig::Defaults();
    cfg.keyRemaps["F11"] = 315;
    nlohmann::json merged = InputConfigToJson(cfg);
    merged.merge_patch({{"keyboardJoystick", {{"routing", {{"amigaPort", 0}}}}},
                        {"keyRemaps", {{"F11", nullptr}, {"F12", "Help"}}}});
    const InputConfig out = InputConfigFromJson(merged);
    EXPECT_EQ(out.keyboardJoystick.routing.amigaPort, 0);
    EXPECT_EQ(out.keyboardJoystick.keys, DefaultKeyboardJoystickKeys());
    EXPECT_EQ(out.keyRemaps.count("F11"), 0u);
    EXPECT_EQ(out.keyRemaps.at("F12"), 315);
}

TEST(InputConfig, AutofireAlternatesInRunsOfTheGivenLength)
{
    JoystickRouting r{1, Autofire::Fire1, 3};
    std::string pattern;
    for (uint64_t f = 0; f < 12; ++f) {
        bool b[16] = {};
        b[joypad::B] = true;
        b[joypad::A] = true;
        ApplyAutofire(b, r, f);
        EXPECT_TRUE(b[joypad::A]) << "fire 2 is not autofired";
        pattern += b[joypad::B] ? '1' : '0';
    }
    EXPECT_EQ(pattern, "111000111000");

    r.autofire = Autofire::Off;
    bool b[16] = {};
    b[joypad::B] = true;
    ApplyAutofire(b, r, 3);
    EXPECT_TRUE(b[joypad::B]);
}

TEST(InputConfig, ValidationNamesWhatTheParserWouldDrop)
{
    // Everything here applies: nulls (merge-patch deletes) and "" (unbind) included.
    const auto good = nlohmann::json::parse(R"({
        "keyboardJoystick": {"routing": {"amigaPort": -1, "autofire": "Both", "autofireFrames": 25},
                             "keys": {"Fire 1": "Space", "Green": ""}},
        "defaultPad": {"bindings": {"A": "key:Help", "B": "", "X": null}},
        "pads": {"Some Pad": null, "Other Pad": {"routing": {"amigaPort": 0}}},
        "keyRemaps": {"F12": "Help", "F11": "", "F10": null}
    })");
    EXPECT_TRUE(ValidateInputConfigJson(good).empty());

    const auto bad = nlohmann::json::parse(R"({
        "keyboardJoystick": {"routing": {"amigaPort": 2, "autofire": "Sometimes",
                                         "autofireFrames": 0, "speed": 1},
                             "keys": {"Jump": "Space"}},
        "defaultPad": {"bindings": {"Paddle": "joy:Up", "A": "joy:Jump", "B": "Help"}},
        "keyRemaps": {"F12": "NoSuchKey", "F11": 5},
        "mouse": {}
    })");
    const auto problems = ValidateInputConfigJson(bad);
    auto has = [&](const std::string& text) {
        for (const auto& p : problems)
            if (p.find(text) != std::string::npos)
                return true;
        return false;
    };
    EXPECT_EQ(problems.size(), 11u);
    EXPECT_TRUE(has("keyboardJoystick.routing.amigaPort"));
    EXPECT_TRUE(has("keyboardJoystick.routing.autofire:"));
    EXPECT_TRUE(has("keyboardJoystick.routing.autofireFrames"));
    EXPECT_TRUE(has("keyboardJoystick.routing.speed: unknown field"));
    EXPECT_TRUE(has("keyboardJoystick.keys.Jump: unknown function"));
    EXPECT_TRUE(has("defaultPad.bindings.Paddle: unknown controller input"));
    EXPECT_TRUE(has("defaultPad.bindings.A:"));
    EXPECT_TRUE(has("defaultPad.bindings.B:"));
    EXPECT_TRUE(has("keyRemaps.F12: unknown Amiga key \"NoSuchKey\""));
    EXPECT_TRUE(has("keyRemaps.F11:"));
    EXPECT_TRUE(has("mouse: unknown field"));
}

TEST(AmigaKeyboardLayout, EveryCapIsAKeyPuaeTranslates)
{
    std::set<int> seen;
    for (const auto& cap : AmigaKeyboardLayout()) {
        EXPECT_NE(RetroKeyName(cap.code), nullptr) << cap.name;
        EXPECT_TRUE(seen.insert(cap.code).second) << "duplicate cap for " << cap.name;
        EXPECT_LE(cap.x + cap.w, kAmigaKeyboardWidth + 1e-4f) << cap.name;
        EXPECT_LE(cap.y + cap.h, kAmigaKeyboardHeight + 1e-4f) << cap.name;
    }
    // The keys an Amiga has that a PC does not, through the codes PuAE maps to them.
    EXPECT_STREQ(FindAmigaKeyCap(315)->name, "Help");
    EXPECT_STREQ(FindAmigaKeyCap(311)->name, "Left Amiga");
    EXPECT_STREQ(FindAmigaKeyCap(278)->name, "Keypad (");
    // An A500's US layout: no international keys (the # and <> keys of other countries).
    EXPECT_EQ(seen.size(), 94u);
}

TEST(InputConfig, PortDevicesAndTheAnalogMouseRoundTrip)
{
    InputConfig cfg = InputConfig::Defaults();
    EXPECT_EQ(cfg.portDevices[0], PortDevice::Default);
    EXPECT_EQ(cfg.portDevices[1], PortDevice::Default);
    EXPECT_EQ(cfg.analogMouse.stick, AnalogMouseStick::Off);

    cfg.portDevices[1] = PortDevice::LightGun;
    cfg.analogMouse = {AnalogMouseStick::Right, 35, 150, 70};
    const nlohmann::json j = InputConfigToJson(cfg);
    EXPECT_EQ(j["portDevices"]["port0"], "Default");
    EXPECT_EQ(j["portDevices"]["port1"], "Lightgun");
    EXPECT_EQ(j["analogMouse"]["stick"], "Right");
    EXPECT_EQ(InputConfigFromJson(j), cfg);

    // Port 0 takes the analog joystick (core 1.130.0) and nothing else; anything malformed falls
    // back to the default.
    EXPECT_EQ(InputConfigFromJson(
                  nlohmann::json::parse(R"({"portDevices": {"port0": "Analog joystick"}})"))
                  .portDevices[0],
              PortDevice::Analog);
    const auto parsed = InputConfigFromJson(nlohmann::json::parse(
        R"({"portDevices": {"port0": "Light pen", "port1": "paddles"},
            "analogMouse": {"stick": "sideways", "deadzone": 23, "speed": 1000}})"));
    EXPECT_EQ(parsed.portDevices[0], PortDevice::Default);
    EXPECT_EQ(parsed.portDevices[1], PortDevice::Analog);
    EXPECT_EQ(parsed.analogMouse.stick, AnalogMouseStick::Off);
    EXPECT_EQ(parsed.analogMouse.deadzone, 25);
    EXPECT_EQ(parsed.analogMouse.speedLeft, 300);
}

TEST(InputConfig, PortDeviceNamesAndAliases)
{
    PortDevice d = PortDevice::Default;
    EXPECT_TRUE(LookupPortDevice("light PEN", d));
    EXPECT_EQ(d, PortDevice::LightPen);
    EXPECT_TRUE(LookupPortDevice("gun", d));
    EXPECT_EQ(d, PortDevice::LightGun);
    EXPECT_TRUE(LookupPortDevice("Analog joystick", d));
    EXPECT_EQ(d, PortDevice::Analog);
    EXPECT_TRUE(LookupPortDevice("default", d));
    EXPECT_EQ(d, PortDevice::Default);
    EXPECT_FALSE(LookupPortDevice("trackball", d));

    EXPECT_TRUE(PortDeviceAllowed(1, PortDevice::LightPen));
    EXPECT_TRUE(PortDeviceAllowed(1, PortDevice::Analog));
    EXPECT_TRUE(PortDeviceAllowed(0, PortDevice::Analog));
    EXPECT_FALSE(PortDeviceAllowed(0, PortDevice::LightPen));
    EXPECT_TRUE(PortDeviceAllowed(0, PortDevice::Default));
    EXPECT_FALSE(PortDeviceAllowed(0, PortDevice::LightGun));
    EXPECT_FALSE(PortDeviceAllowed(2, PortDevice::Default));
}

TEST(InputConfig, AnalogMouseOptionsInTheCoresSpelling)
{
    AnalogMouseConfig am;
    EXPECT_EQ(AnalogMouseCoreValue(am, "puae_analogmouse"), "disabled");
    EXPECT_EQ(AnalogMouseCoreValue(am, "puae_analogmouse_deadzone"), "20");
    EXPECT_EQ(AnalogMouseCoreValue(am, "puae_analogmouse_speed"), "1.0");
    EXPECT_EQ(AnalogMouseCoreValue(am, "puae_analogmouse_speed_right"), "1.0");
    am = {AnalogMouseStick::Both, 50, 10, 300};
    EXPECT_EQ(AnalogMouseCoreValue(am, "puae_analogmouse"), "both");
    EXPECT_EQ(AnalogMouseCoreValue(am, "puae_analogmouse_deadzone"), "50");
    EXPECT_EQ(AnalogMouseCoreValue(am, "puae_analogmouse_speed"), "0.1");
    EXPECT_EQ(AnalogMouseCoreValue(am, "puae_analogmouse_speed_right"), "3.0");
    am.speedLeft = 150;
    EXPECT_EQ(AnalogMouseCoreValue(am, "puae_analogmouse_speed"), "1.5");
    EXPECT_EQ(AnalogMouseCoreValue(am, "puae_mouse_speed"), "");
}

TEST(InputConfig, ValidationCoversPortDevicesAndTheAnalogMouse)
{
    const auto problems = ValidateInputConfigJson(nlohmann::json::parse(
        R"({"portDevices": {"port0": "Lightgun", "port1": "Trackball", "port2": "Default"},
            "analogMouse": {"stick": "Middle", "deadzone": 7, "speed": 5, "speedRight": 120,
                            "accel": true}})"));
    auto has = [&](const std::string& text) {
        for (const auto& p : problems)
            if (p.find(text) != std::string::npos)
                return true;
        return false;
    };
    EXPECT_EQ(problems.size(), 7u);
    EXPECT_TRUE(has("analogMouse.accel: unknown field"));
    EXPECT_TRUE(has("portDevices.port0: a Lightgun goes in port 1"));
    EXPECT_TRUE(has("portDevices.port1: must be"));
    EXPECT_TRUE(has("portDevices.port2: unknown field"));
    EXPECT_TRUE(has("analogMouse.stick:"));
    EXPECT_TRUE(has("analogMouse.deadzone:"));
    EXPECT_TRUE(has("analogMouse.speed:"));
    EXPECT_FALSE(has("analogMouse.speedRight"));
    EXPECT_TRUE(
        ValidateInputConfigJson(
            nlohmann::json::parse(
                R"({"portDevices": {"port1": "Light pen"}, "analogMouse": {"stick": "both"}})"))
            .empty());
}
