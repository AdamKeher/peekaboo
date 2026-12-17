#include "McpPortDeviceTools.h"

#include <cmath>

#include "InputConfig.h"
#include "McpAgentTools.h"
#include "McpToolHandler.h"
#include "PortDeviceInput.h"

namespace adm::core {

using nlohmann::json;

namespace {

json Err(const std::string& message) { return json{{"error", message}}; }

double Unit(int16_t v) { return std::round(v / 32767.0 * 1000.0) / 1000.0; }

json PenPixelJson(const PenPoint& p, int width, int height)
{
    return json{{"x", PenPixel(p.u, width)}, {"y", PenPixel(p.v, height)}};
}

const char* TriggerWiring(PortDevice d)
{
    return d == PortDevice::LightGun
               ? "the gun's trigger is port 1's left direction: JOY1DAT ($DFF00C) bits 9 and 8 "
                 "set while it is held. PuAE quirk: the first pull after the gun is plugged in "
                 "reads as held until the second pull lets go"
               : "the pen's switch is port 1's pin 5 (POTX): POTGOR ($DFF016) bit 12, DATRX, "
                 "reads 0 while it is pressed";
}

json HandleSetLightpen(const json& args, AmigaEmulator& emu)
{
    LightpenArgs la;
    if (std::string e = ParseLightpenArgs(args, la); !e.empty())
        return Err(e);
    if (!emu.HasLightPen())
        return Err("port 1 has no light pen or lightgun: plug one in with configure_input "
                   "{\"config\": {\"portDevices\": {\"port1\": \"Light pen\"}}} (or \"Lightgun\")");
    const int width = static_cast<int>(emu.GetWidth());
    const int height = static_cast<int>(emu.GetHeight());
    std::optional<PenPoint> point;
    if (la.x) {
        if (width <= 0 || height <= 0)
            return Err("no picture to place x, y on yet");
        point = PenFromPixel(*la.x, *la.y, width, height);
    }
    std::optional<uint64_t> at;
    if (const std::string e =
            ParseInputTime(args, emu.GetTotalFrameCount(), emu.GetTargetFps(), at);
        !e.empty())
        return Err(e);

    AmigaEmulator::ScheduledInput in;
    in.kind = AmigaEmulator::ScheduledInput::Kind::LightPen;
    in.frame = at.value_or(0);
    in.releaseAll = la.release;
    in.penPoint = point;
    in.penTrigger = la.trigger;
    emu.ScheduleInput(in); // a frame already reached (or none) applies now

    const PortDevice device = emu.GetPortDevice(1);
    const AmigaEmulator::LightPenState pen = emu.GetLightPen();
    json state = PenPixelJson(pen.point, width, height);
    state["trigger"] = pen.trigger;
    state["injected"] = {{"position", emu.IsLightPenPositionInjected()},
                         {"trigger", emu.IsLightPenTriggerInjected()}};
    json j{{"ok", true},
           {"port", 1},
           {"device", PortDeviceName(device)},
           {"picture", {{"width", width}, {"height", height}}},
           {"pen", state},
           {"latch", "VPOSR / VHPOSR ($DFF004 / $DFF006) hold the beam position the pen saw "
                     "while the program has BPLCON0 bit 3 (LPEN) set; a move shows there two "
                     "frames later. PuAE's latch is one line below the pixel, at about its lores "
                     "column / 2 + 30"},
           {"triggerWiring", TriggerWiring(device)}};
    if (at && *at > emu.GetTotalFrameCount()) {
        j["atFrame"] = *at;
        json changes = json::object();
        if (la.release)
            changes["release"] = true;
        if (point)
            changes.update(PenPixelJson(*point, width, height));
        if (la.trigger)
            changes["trigger"] = *la.trigger;
        j["changes"] = changes;
    }
    if (point && !point->inside) {
        j["clamped"] = true;
        j["note"] = "x, y is off the picture; the pen sits on its nearest edge (PuAE cannot "
                    "point a pen away from the screen)";
    }
    return j;
}

json HandleSetAnalog(const json& args, AmigaEmulator& emu)
{
    AnalogArgs aa;
    if (std::string e = ParseAnalogArgs(args, aa); !e.empty())
        return Err(e);
    std::optional<uint64_t> at;
    if (const std::string e =
            ParseInputTime(args, emu.GetTotalFrameCount(), emu.GetTargetFps(), at);
        !e.empty())
        return Err(e);

    AmigaEmulator::ScheduledInput in;
    in.kind = AmigaEmulator::ScheduledInput::Kind::Analog;
    in.frame = at.value_or(0);
    in.port = aa.amigaPort;
    in.releaseAll = aa.release;
    for (int axis = 0; axis < AmigaEmulator::kAnalogAxes; ++axis)
        if (aa.axes[axis])
            in.analog[axis] = AnalogAxisFromUnit(*aa.axes[axis]);
    emu.ScheduleInput(in);

    json axes = json::object();
    json injected = json::object();
    for (int axis = 0; axis < AmigaEmulator::kAnalogAxes; ++axis) {
        axes[AnalogAxisArgName(axis)] = Unit(emu.GetAnalogAxis(aa.amigaPort, axis));
        injected[AnalogAxisArgName(axis)] = emu.IsAnalogAxisInjected(aa.amigaPort, axis);
    }
    const PortDevice device = emu.GetPortDevice(aa.amigaPort);
    const AnalogMouseConfig& mouse = emu.GetInputConfig().analogMouse;
    json j{{"ok", true},
           {"port", aa.amigaPort},
           {"device", PortDeviceName(device)},
           {"analogMouse", AnalogMouseStickName(mouse.stick)},
           {"axes", axes},
           {"injected", injected}};
    if (at && *at > emu.GetTotalFrameCount()) {
        j["atFrame"] = *at;
        json changes = json::object();
        if (aa.release)
            changes["release"] = true;
        for (int axis = 0; axis < AmigaEmulator::kAnalogAxes; ++axis)
            if (aa.axes[axis])
                changes[AnalogAxisArgName(axis)] = *aa.axes[axis];
        j["changes"] = changes;
    }
    // Without an analog joystick here, a stick can only be the analog stick mouse; and while
    // one is plugged in anywhere PuAE takes every left stick for pots, so only the right moves it.
    const auto& devices = emu.GetInputConfig().portDevices;
    const bool anyAnalog = devices[0] == PortDevice::Analog || devices[1] == PortDevice::Analog;
    const bool leftMouse = !anyAnalog && (mouse.stick == AnalogMouseStick::Left ||
                                          mouse.stick == AnalogMouseStick::Both);
    const bool rightMouse =
        mouse.stick == AnalogMouseStick::Right || mouse.stick == AnalogMouseStick::Both;
    if (device == PortDevice::Analog)
        j["potRegister"] = "POT1DAT ($DFF014)";
    if (device == PortDevice::Analog)
        j["deadzone"] = "the core ignores a stick within analogMouse.deadzone (" +
                        std::to_string(mouse.deadzone) +
                        "%) of the centre, and a centred stick leaves the counters where they "
                        "were, as a paddle left alone does";
    else if (!leftMouse && !rightMouse)
        j["note"] = "nothing reads these axes: port " + std::to_string(aa.amigaPort) +
                    " is not an analog joystick and the analog stick mouse is off "
                    "(configure_input portDevices / analogMouse)";
    else if (!leftMouse || !rightMouse)
        j["note"] = std::string("only the ") + (leftMouse ? "left stick (x, y)" : "right stick") +
                    " moves the mouse here" +
                    (anyAnalog && !leftMouse && mouse.stick != AnalogMouseStick::Right
                         ? ": with an analog joystick plugged in, PuAE reads every left stick as "
                           "pots"
                         : " (configure_input analogMouse)");
    return j;
}

} // namespace

void AppendMcpPortDeviceToolManifest(json& tools)
{
    auto timed = [](json properties) {
        properties["atFrame"] = {
            {"type", "integer"},
            {"description", "apply at this absolute frame (frameCount) instead of now"}};
        properties["atSeconds"] = {{"type", "number"},
                                   {"description",
                                    "apply at this much emulated time since frame 0 (seconds x the "
                                    "machine's frame rate); not with atFrame"}};
        return properties;
    };
    const std::string timedNote =
        " atFrame or atSeconds schedules it for a later frame, as set_joystick's do; "
        "scheduled_input lists or cancels what is queued.";
    const std::string recordedNote =
        " What the core reads each frame is recorded with the frame's input, so frame-history "
        "rewind and replay (rewind, goto_frame, the scrubber) and scenario files reproduce it.";
    auto tool = [&](const char* name, const std::string& desc, json properties) {
        tools.push_back({{"name", name},
                         {"description", desc},
                         {"inputSchema", {{"type", "object"}, {"properties", properties}}}});
    };

    tool("set_lightpen",
         "Point the light pen or lightgun in Amiga port 1 at a pixel of the picture and press "
         "or let go of its trigger. Plug one in first with configure_input {\"config\": "
         "{\"portDevices\": {\"port1\": \"Light pen\"}}} (or \"Lightgun\", the Trojan Phazer); "
         "the pen is port 1's alone, as the Amiga's light pen input is. x, y are picture pixels, "
         "the coordinates screenshot returns; the pen stays put (and its trigger as it is) until "
         "changed, and an injected position or trigger wins over the host mouse until "
         "release:true hands the pen back. The program sees the pen through the light pen latch: "
         "with BPLCON0 bit 3 (LPEN) set, VPOSR / VHPOSR ($DFF004 / $DFF006) freeze on the beam "
         "position the pen saw, two frames after a move; with nothing under the pen they freeze "
         "at the start of the last line. PuAE latches one line below the pixel, at about its "
         "lores column / 2 + 30 (so the right edge latches on the next line). The light pen's "
         "switch reads in POTGOR bit 12 (DATRX), the lightgun's trigger as port 1's left "
         "direction in JOY1DAT. PuAE latches its second pen instead while POTGO bits 15 and 14 "
         "are both set, so keep those clear. While a pen is in, the host mouse no longer moves "
         "the Amiga mouse: PuAE only switches a pen on after a mouse move, so Peekaboo moves "
         "it a count every frame." +
             timedNote + recordedNote,
         timed({{"port",
                 {{"type", "integer"},
                  {"enum", json::array({1})},
                  {"default", 1},
                  {"description", "Amiga port: 1, the joystick port"}}},
                {"x", {{"type", "number"}, {"description", "picture pixel column (with y)"}}},
                {"y", {{"type", "number"}, {"description", "picture pixel row (with x)"}}},
                {"trigger", {{"type", "boolean"}, {"description", "press or let go"}}},
                {"release",
                 {{"type", "boolean"},
                  {"description", "drop the injected position and trigger: the host mouse "
                                  "over the picture drives the pen again"}}}}));
    tool("set_analog",
         "Deflect an analog stick in an Amiga port: the analog joystick (paddles) that "
         "configure_input portDevices plugs in, and the analog stick mouse "
         "(configure_input analogMouse). x, y are the left stick, rightX, rightY the right; "
         "each -1 .. 1 with 0 centred, -1 left / up. Level-triggered: an axis holds until "
         "changed, unnamed axes keep theirs, and an injected axis wins over the controllers "
         "routed to the port until release:true. An analog joystick charges POT1DAT ($DFF014) in "
         "port 1, POT0DAT ($DFF012) in port 0, where it takes the place of the mouse (core "
         "1.130.0), from the left stick, x in the high byte (pin 9) and y in the low (pin 5), "
         "which the program starts with POTGO bit 0 (bit 0 starts both ports) and reads a frame "
         "later; a centred stick sends nothing, so the counters keep their last "
         "value; its fire buttons (set_joystick fire / fire2) read as the left and right "
         "directions. While an analog joystick is plugged in, PuAE takes every left stick for "
         "pots: the analog stick mouse then works from the right stick only." +
             timedNote + recordedNote,
         timed({{"port",
                 {{"type", "integer"},
                  {"enum", json::array({0, 1})},
                  {"default", 1},
                  {"description", "Amiga port: 1 = joystick port (default), 0 = mouse port"}}},
                {"x", {{"type", "number"}, {"description", "left stick, -1 left .. 1 right"}}},
                {"y", {{"type", "number"}, {"description", "left stick, -1 up .. 1 down"}}},
                {"rightX", {{"type", "number"}, {"description", "right stick, -1 .. 1"}}},
                {"rightY", {{"type", "number"}, {"description", "right stick, -1 .. 1"}}},
                {"release",
                 {{"type", "boolean"},
                  {"description", "drop every injected axis: the controllers drive the port"}}}}));
}

std::optional<json> DispatchMcpPortDeviceTool(const std::string& name, const json& args,
                                              const McpHost& host)
{
    if (name != "set_lightpen" && name != "set_analog")
        return std::nullopt;
    AmigaEmulator* emu = host.emulator ? host.emulator() : nullptr;
    if (!emu || !emu->IsGameLoaded())
        return Err("emulator not running");
    return name == "set_lightpen" ? HandleSetLightpen(args, *emu) : HandleSetAnalog(args, *emu);
}

std::optional<json> DescribeScheduledPortDeviceInput(const AmigaEmulator::ScheduledInput& in,
                                                     int width, int height)
{
    json e{{"atFrame", in.frame}};
    json changes = json::object();
    if (in.releaseAll)
        e["release"] = true;
    switch (in.kind) {
        case AmigaEmulator::ScheduledInput::Kind::LightPen:
            e["kind"] = "set_lightpen";
            e["port"] = 1;
            if (in.penPoint)
                changes.update(PenPixelJson(*in.penPoint, width, height));
            if (in.penTrigger)
                changes["trigger"] = *in.penTrigger;
            break;
        case AmigaEmulator::ScheduledInput::Kind::Analog:
            e["kind"] = "set_analog";
            e["port"] = in.port;
            for (int axis = 0; axis < AmigaEmulator::kAnalogAxes; ++axis)
                if (in.analog[axis])
                    changes[AnalogAxisArgName(axis)] = Unit(*in.analog[axis]);
            break;
        default:
            return std::nullopt;
    }
    e["changes"] = changes;
    return e;
}

} // namespace adm::core
