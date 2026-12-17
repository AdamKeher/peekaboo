#include "FrameInputCodec.h"

#include <bit>
#include <cmath>

namespace adm::core {

namespace {

constexpr uint8_t kHasAnalog = 0x01;
constexpr uint8_t kHasPen = 0x02;
constexpr uint8_t kPenTrigger = 0x01;
constexpr uint8_t kPenInside = 0x02;

bool AnyAxis(const FrameInput& in)
{
    for (const auto& port : in.analog)
        for (int16_t axis : port)
            if (axis != 0)
                return true;
    return false;
}

bool PlausibleFraction(double f) { return std::isfinite(f) && f >= 0.0 && f <= 1.0; }

} // namespace

void WriteFrameInput(std::vector<uint8_t>& out, const FrameInput& in)
{
    PutLE<uint16_t>(out, in.joypad[0]);
    PutLE<uint16_t>(out, in.joypad[1]);
    PutLE<uint16_t>(out, static_cast<uint16_t>(in.mouseDeltaX));
    PutLE<uint16_t>(out, static_cast<uint16_t>(in.mouseDeltaY));
    PutLE<uint8_t>(out, in.mouseButtons);

    PutLE<uint32_t>(out, static_cast<uint32_t>(in.keysDown.size()));
    for (uint16_t k : in.keysDown)
        PutLE<uint16_t>(out, k);

    PutLE<uint32_t>(out, static_cast<uint32_t>(in.keyEvents.size()));
    for (const auto& ev : in.keyEvents) {
        PutLE<uint16_t>(out, ev.key);
        PutLE<uint8_t>(out, ev.down ? 1u : 0u);
    }

    // Version 2: the port devices.
    const bool analog = AnyAxis(in);
    PutLE<uint8_t>(out, static_cast<uint8_t>((analog ? kHasAnalog : 0) | (in.pen ? kHasPen : 0)));
    if (analog)
        for (const auto& port : in.analog)
            for (int16_t axis : port)
                PutLE<uint16_t>(out, static_cast<uint16_t>(axis));
    if (in.pen) {
        PutLE<uint64_t>(out, std::bit_cast<uint64_t>(in.pen->u));
        PutLE<uint64_t>(out, std::bit_cast<uint64_t>(in.pen->v));
        PutLE<uint8_t>(out, static_cast<uint8_t>((in.pen->trigger ? kPenTrigger : 0) |
                                                 (in.pen->inside ? kPenInside : 0)));
    }
}

bool ReadFrameInput(ByteReader& r, FrameInput& out, uint32_t version)
{
    if (version < 1 || version > kFrameInputVersion)
        return false;

    out.joypad[0] = r.Get<uint16_t>();
    out.joypad[1] = r.Get<uint16_t>();
    out.mouseDeltaX = static_cast<int16_t>(r.Get<uint16_t>());
    out.mouseDeltaY = static_cast<int16_t>(r.Get<uint16_t>());
    out.mouseButtons = r.Get<uint8_t>();

    const uint32_t keys = r.Get<uint32_t>();
    if (!r.Ok() || keys > r.Remaining() / sizeof(uint16_t))
        return false;
    out.keysDown.clear();
    out.keysDown.reserve(keys);
    for (uint32_t k = 0; k < keys; ++k)
        out.keysDown.push_back(r.Get<uint16_t>());

    const uint32_t events = r.Get<uint32_t>();
    if (!r.Ok() || events > r.Remaining() / 3)
        return false;
    out.keyEvents.clear();
    out.keyEvents.reserve(events);
    for (uint32_t k = 0; k < events; ++k) {
        FrameInput::KeyEvent ev;
        ev.key = r.Get<uint16_t>();
        ev.down = r.Get<uint8_t>() != 0;
        out.keyEvents.push_back(ev);
    }

    for (auto& port : out.analog)
        for (int16_t& axis : port)
            axis = 0;
    out.pen.reset();
    if (version < 2)
        return r.Ok();

    const uint8_t flags = r.Get<uint8_t>();
    if (flags & ~(kHasAnalog | kHasPen))
        return false;
    if (flags & kHasAnalog)
        for (auto& port : out.analog)
            for (int16_t& axis : port)
                axis = static_cast<int16_t>(r.Get<uint16_t>());
    if (flags & kHasPen) {
        FrameInput::Pen pen;
        pen.u = std::bit_cast<double>(r.Get<uint64_t>());
        pen.v = std::bit_cast<double>(r.Get<uint64_t>());
        const uint8_t penFlags = r.Get<uint8_t>();
        if (!r.Ok() || (penFlags & ~(kPenTrigger | kPenInside)) || !PlausibleFraction(pen.u) ||
            !PlausibleFraction(pen.v))
            return false;
        pen.trigger = (penFlags & kPenTrigger) != 0;
        pen.inside = (penFlags & kPenInside) != 0;
        out.pen = pen;
    }

    return r.Ok();
}

} // namespace adm::core
