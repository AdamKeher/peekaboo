#include "PortDeviceInput.h"

#include <algorithm>
#include <cmath>

#include <nlohmann/json.hpp>

namespace adm::core {

namespace {

constexpr int kSpan = 2 * kLightgunMax + 1; // 0xffff: the core divides by it

int16_t ClampAxis(long long v)
{
    return static_cast<int16_t>(std::clamp<long long>(v, -kLightgunMax, kLightgunMax));
}

// Just below 1, so a fraction on the far edge still names the last pixel.
constexpr double kBelowOne = 1.0 - 1e-9;

} // namespace

PenPoint PenFromPixel(double x, double y, int width, int height)
{
    PenPoint p;
    if (width <= 0 || height <= 0 || !std::isfinite(x) || !std::isfinite(y)) {
        p.inside = false;
        return p;
    }
    p.inside = x >= 0.0 && y >= 0.0 && x < width && y < height;
    const double px = std::clamp(std::floor(x), 0.0, static_cast<double>(width - 1));
    const double py = std::clamp(std::floor(y), 0.0, static_cast<double>(height - 1));
    p.u = (px + 0.5) / width;
    p.v = (py + 0.5) / height;
    return p;
}

PenPoint PenFromView(float mx, float my, float x0, float y0, float x1, float y1)
{
    PenPoint p;
    if (!(x1 > x0) || !(y1 > y0)) {
        p.inside = false;
        return p;
    }
    const double u = (static_cast<double>(mx) - x0) / (static_cast<double>(x1) - x0);
    const double v = (static_cast<double>(my) - y0) / (static_cast<double>(y1) - y0);
    p.inside = u >= 0.0 && v >= 0.0 && u < 1.0 && v < 1.0;
    p.u = std::clamp(u, 0.0, kBelowOne);
    p.v = std::clamp(v, 0.0, kBelowOne);
    return p;
}

int PenPixel(double fraction, int size)
{
    if (size <= 0 || !std::isfinite(fraction))
        return 0;
    return std::clamp(static_cast<int>(std::floor(fraction * size)), 0, size - 1);
}

int16_t LightgunAxisFromPixel(double pos, int size)
{
    if (size <= 0)
        return 0;
    // The middle of the pixel, so the core's truncating division lands on the pixel itself
    // whatever the rounding on the way.
    const double pixel = std::clamp(std::floor(pos), 0.0, static_cast<double>(size - 1));
    return ClampAxis(std::llround((pixel + 0.5) / size * kSpan) - kLightgunMax);
}

int LightgunAxisToPixel(int16_t value, int size)
{
    // libretro-mapper.c: (int)((v + 0x7fff) * retrow_crop / 0xffff), all in int.
    return (static_cast<int>(value) + kLightgunMax) * size / kSpan;
}

int16_t LightgunAxisForPen(double fraction, int size, int lead)
{
    return LightgunAxisFromPixel(PenPixel(fraction, size) - lead, size);
}

int16_t AnalogAxisFromUnit(double v)
{
    if (!std::isfinite(v))
        return 0;
    return static_cast<int16_t>(std::llround(std::clamp(v, -1.0, 1.0) * 32767.0));
}

AnalogPots PuaeAnalogDeadzone(int x, int y, int deadzonePercent)
{
    // PuAE's own arithmetic, types included: the deadzone and the length go through float, and
    // adjust_analog_deadzone takes the length as an int.
    AnalogPots out;
    const int deadzone = static_cast<int>(deadzonePercent * 32768.0f / 100.0f);
    const float mag =
        static_cast<float>(std::sqrt(static_cast<double>(int64_t{x} * x + int64_t{y} * y)));
    if (mag <= deadzone)
        return out;
    const int length = static_cast<int>(mag);
    const auto adjust = [&](int axis) {
        const float max = 32768.0f;
        const float range = max - deadzone;
        const float norm = (length - deadzone) / range;
        const float scale = norm / length * max;
        return static_cast<int>(axis * scale);
    };
    if (x != 0) {
        out.sendX = true;
        out.x = adjust(x);
    }
    if (y != 0) {
        out.sendY = true;
        out.y = adjust(y);
    }
    return out;
}

MouseStep PuaeAnalogMouse(int x, int y, int deadzonePercent, float speed, float remainder[2])
{
    const int deadzone = static_cast<int>(deadzonePercent * 32768.0f / 100.0f);
    const float mag =
        static_cast<float>(std::sqrt(static_cast<double>(int64_t{x} * x + int64_t{y} * y)));
    if (mag <= deadzone)
        x = y = 0;
    const int length = static_cast<int>(mag);
    const auto axis = [&](int value, float& rest) {
        if (value == 0) {
            rest = 0;
            return 0;
        }
        const float max = 32768.0f;
        const float norm = (length - deadzone) / (max - deadzone);
        const int adjusted = static_cast<int>(value * (norm / length * max));
        const float delta = adjusted * 10.0f * speed / (32768.0f / 1.0f);
        const int out = static_cast<int>(delta + rest);
        if (std::fabs(delta) < 0.1f)
            rest = 0;
        else
            rest += delta - out;
        if (std::fabs(rest) > 1.0f)
            rest = 0;
        return out;
    };
    MouseStep step;
    step.dx = axis(x, remainder[0]);
    step.dy = axis(y, remainder[1]);
    return step;
}

// ---- MCP -----------------------------------------------------------------------------------

namespace {

std::string ParsePort(const nlohmann::json& args, bool lightPen, int& out)
{
    out = 1;
    if (!args.contains("port"))
        return {};
    const auto& p = args["port"];
    if (!p.is_number_integer() || (p.get<int>() != 0 && p.get<int>() != 1))
        return "port must be 0 (mouse port) or 1 (joystick port)";
    if (lightPen && p.get<int>() != 1)
        return "the light pen is port 1's: the Amiga's light pen input is on the joystick port";
    out = p.get<int>();
    return {};
}

std::string ParseFlag(const nlohmann::json& args, const char* name, std::optional<bool>& out)
{
    if (!args.contains(name))
        return {};
    if (!args[name].is_boolean())
        return std::string(name) + " must be true or false";
    out = args[name].get<bool>();
    return {};
}

} // namespace

std::string ParseLightpenArgs(const nlohmann::json& args, LightpenArgs& out)
{
    out = LightpenArgs{};
    if (std::string e = ParsePort(args, true, out.amigaPort); !e.empty())
        return e;
    for (const char* axis : {"x", "y"}) {
        if (!args.contains(axis))
            continue;
        if (!args[axis].is_number() || !std::isfinite(args[axis].get<double>()))
            return std::string(axis) + " must be a number (a picture pixel, as screenshot's)";
        (axis[0] == 'x' ? out.x : out.y) = args[axis].get<double>();
    }
    if (out.x.has_value() != out.y.has_value())
        return "give x and y together";
    if (std::string e = ParseFlag(args, "trigger", out.trigger); !e.empty())
        return e;
    std::optional<bool> release;
    if (std::string e = ParseFlag(args, "release", release); !e.empty())
        return e;
    out.release = release.value_or(false);
    if (out.release && (out.x || out.trigger))
        return "release hands the pen back to the host mouse: give it alone";
    if (!out.x && !out.trigger && !out.release)
        return "give x and y, trigger, or release:true";
    return {};
}

const char* AnalogAxisArgName(int axis)
{
    static const char* kNames[4] = {"x", "y", "rightX", "rightY"};
    return axis >= 0 && axis < 4 ? kNames[axis] : "";
}

std::string ParseAnalogArgs(const nlohmann::json& args, AnalogArgs& out)
{
    out = AnalogArgs{};
    if (std::string e = ParsePort(args, false, out.amigaPort); !e.empty())
        return e;
    bool any = false;
    for (int axis = 0; axis < 4; ++axis) {
        const char* name = AnalogAxisArgName(axis);
        if (!args.contains(name))
            continue;
        const auto& v = args[name];
        if (!v.is_number() || !(v.get<double>() >= -1.0 && v.get<double>() <= 1.0))
            return std::string(name) + " must be a number from -1 to 1 (0 is centred)";
        out.axes[axis] = v.get<double>();
        any = true;
    }
    std::optional<bool> release;
    if (std::string e = ParseFlag(args, "release", release); !e.empty())
        return e;
    out.release = release.value_or(false);
    if (out.release && any)
        return "release hands the port back to the controllers: give it alone";
    if (!any && !out.release)
        return "give at least one of x, y, rightX, rightY, or release:true";
    return {};
}

} // namespace adm::core
