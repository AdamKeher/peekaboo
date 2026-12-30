#pragma once

#include <cstdint>
#include <optional>
#include <string>

#include <nlohmann/json_fwd.hpp>

// The pure parts of the analog and light pen / lightgun ports: where a point on the picture lands
// in libretro's lightgun coordinates, a stick's deflection as libretro's analog value, and the
// MCP verbs' arguments. AmigaEmulator answers the core with these; nothing here needs a machine.
//
// What PuAE does with them (libretro-mapper.c retro_ui_get_pointer_state, libretro-glue.c
// retro_lightpen_update): at the end of each frame it asks a light pen / gun port for
// RETRO_DEVICE_ID_LIGHTGUN_SCREEN_X / SCREEN_Y and places the pen at
//     x = (SCREEN_X + 0x7fff) * frame width  / 0xffff + crop x
//     y = (SCREEN_Y + 0x7fff) * frame height / 0xffff + crop y
// in its bitmap, where the frame is exactly what it hands the frontend (retrow_crop x
// retroh_crop at retrox_crop, retroy_crop). So -0x7fff..0x7fff spans the picture the frontend
// shows, edge to edge, and a pixel of that picture is all a caller needs to know.
//
// Two things the core does that a caller cannot see from libretro's contract:
// - IS_OFFSCREEN does not take the pen off the screen: the core feeds its -1000 through the same
//   formula, which puts the pen near the middle. A pen that leaves the picture stays at its
//   edge instead.
// - The pen only works once UAE has seen it move as a mouse (inputdevice.c sets lightpen_active
//   on a light pen axis event, and every input reconfiguration or reset clears it), and that
//   movement is added to the position before the frame's latch is worked out - twice: once as
//   the event arrives and again as the frame's lightpen_delta. AmigaEmulator moves the mouse
//   one step right every frame, with the core's mouse speed held at 100%, and asks for the
//   pixel kPenNudgeLead short.
// - The latch then reads one line below the pixel's own beam line, and its horizontal position
//   is the pixel's lores column / 2 + 30 or so: UAE's calibration, measured in
//   tests/PortDeviceRegistersTest.cpp.

namespace adm::core {

// libretro's lightgun range: the picture's left/top edge is -kLightgunMax, the right/bottom
// edge +kLightgunMax.
constexpr int kLightgunMax = 0x7fff;

// How far right the activation nudge has moved the pen, in picture pixels, by the time the
// core works out the latch: a one-count mouse step at 100% speed, applied twice.
constexpr int kPenNudgeLead = 2;

// A point on the picture as fractions of its width and height, each [0, 1): resolution
// independent, so a pen placed on one frame stays on the same spot if the next is a different
// size. `inside` is false when the point it came from was off the picture and was clamped to
// the nearest edge.
struct PenPoint
{
    double u = 0.5;
    double v = 0.5;
    bool inside = true;
};

// The pixel (x, y) of a picture `width` x `height` - the coordinates screenshot returns - as
// the centre of that pixel.
PenPoint PenFromPixel(double x, double y, int width, int height);
// A point on the picture as drawn on screen, from (x0, y0) to (x1, y1) exclusive, in any units
// (ImGui's screen coordinates): the host mouse over the emulator view.
PenPoint PenFromView(float mx, float my, float x0, float y0, float x1, float y1);
// The picture pixel a fraction lands on, [0, size).
int PenPixel(double fraction, int size);

// A pixel along one axis of the picture as the lightgun value whose pixel the core computes
// back to the same one. Positions outside [0, size) clamp to the edge.
int16_t LightgunAxisFromPixel(double pos, int size);
// The core's own inverse: the picture pixel a lightgun value lands on (before the crop offset).
int LightgunAxisToPixel(int16_t value, int size);
// The value to answer for a pen at `fraction` of a picture `size` pixels across, when the core
// will move it `lead` pixels further along before using it (kPenNudgeLead horizontally).
int16_t LightgunAxisForPen(double fraction, int size, int lead = 0);

// A stick's deflection, -1 .. 1 (clamped), as libretro's analog value.
int16_t AnalogAxisFromUnit(double v);

// PuAE's analog joystick deadzone (libretro-mapper.c: the left stick of an analog port, through
// adjust_analog_deadzone), for a core that takes the stick as it is (the WinUAE fork). `x`, `y`
// are libretro's values, `deadzonePercent` puae_analogmouse_deadzone. PuAE sends an axis only
// when the stick is out of the deadzone (by its length) and the axis isn't 0: `sendX` / `sendY`
// say which, and the pots keep their count otherwise.
struct AnalogPots
{
    bool sendX = false, sendY = false;
    int x = 0, y = 0;
};
AnalogPots PuaeAnalogDeadzone(int x, int y, int deadzonePercent);

// PuAE's analog stick mouse (libretro-mapper.c, process_analogmouse): what one stick adds to
// the mouse in a frame at puae_analogmouse_speed `speed` (the option's 0.1 .. 3.0 as PuAE reads
// it), with PuAE's deadzone. `remainder` is the stick's sub-pixel motion, x then y, carried from
// frame to frame as PuAE carries it.
struct MouseStep
{
    int dx = 0, dy = 0;
};
MouseStep PuaeAnalogMouse(int x, int y, int deadzonePercent, float speed, float remainder[2]);

// ---- MCP -----------------------------------------------------------------------------------

// set_lightpen's arguments, port in Amiga numbering. x / y / trigger left unset keep what the
// pen had.
struct LightpenArgs
{
    int amigaPort = 1;
    std::optional<double> x; // picture pixels, as screenshot's
    std::optional<double> y;
    std::optional<bool> trigger;
    bool release = false; // hand the pen back to the host mouse
};
// Empty string on success.
std::string ParseLightpenArgs(const nlohmann::json& args, LightpenArgs& out);

// set_analog's arguments: each stick axis -1 .. 1, unset ones keep their value.
struct AnalogArgs
{
    int amigaPort = 1;
    std::optional<double> axes[4]; // left x, left y, right x, right y
    bool release = false;          // hand the port back to the controllers
};
std::string ParseAnalogArgs(const nlohmann::json& args, AnalogArgs& out);
// "x", "y", "rightX", "rightY": the argument names, in AnalogArgs::axes order.
const char* AnalogAxisArgName(int axis);

} // namespace adm::core
