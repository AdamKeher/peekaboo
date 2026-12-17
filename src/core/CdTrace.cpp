#include "CdTrace.h"

#include "FaultInjection.h"

#include <cmath>

#include <fmt/format.h>

namespace adm::core {

namespace {

constexpr const char* kStageNames[4] = {"accepted", "executed", "replied", "firstUnit"};

nlohmann::json StampToJson(const CdTraceStamp& s)
{
    return {{"frame", s.frame}, {"vpos", s.vpos}, {"hpos", s.hpos}, {"cck", s.cck}};
}

} // namespace

std::string CdTraceName(const CdTraceRecord& r)
{
    if (r.flags & kCdTraceUnsolicited) {
        switch (r.cmd) {
            case 0x0a:
                return "media status";
            case 0x04:
                return "play status";
            case 0x06:
                return "toc entry";
            default:
                return fmt::format("reply ${:02X}", r.cmd);
        }
    }
    if (r.flags & kCdTraceUnknown)
        return fmt::format("unknown ${:X}", r.cmd & 0x0f);
    switch (r.cmd & 0x0f) {
        case 0:
            return "nop";
        case 1:
            return "stop";
        case 2:
            return "pause";
        case 3:
            return "unpause";
        case 4:
            return (r.flags & kCdTraceDataRead) ? "read" : (r.flags & kCdTraceToc) ? "toc" : "play";
        case 5:
            return "led";
        case 6:
            return "subq";
        case 7:
            return "info";
        default:
            return fmt::format("cmd ${:X}", r.cmd & 0x0f);
    }
}

std::string CdTraceBytes(const uint8_t* bytes, int len)
{
    std::string out;
    for (int i = 0; i < len && i < 16; ++i) {
        if (i)
            out += '.';
        out += fmt::format("{:02X}", bytes[i]);
    }
    return out;
}

double CdTraceMicros(uint64_t cck, double cckHz)
{
    return cckHz > 0 ? static_cast<double>(cck) * 1e6 / cckHz : 0.0;
}

std::string FormatCdTraceLine(const CdTraceRecord& r, double cckHz)
{
    const CdTraceStamp& at = (r.flags & kCdTraceUnsolicited) ? r.t[kCdReplied] : r.t[kCdAccepted];
    std::string line = fmt::format("{:5} {:<12} f{:<6} {:3},{:3}", r.seq, CdTraceName(r), at.frame,
                                   at.vpos, at.hpos);
    if (!(r.flags & kCdTraceUnsolicited)) {
        line += fmt::format(" [{}]", CdTraceBytes(r.bytes, r.len));
        for (int s = kCdExecuted; s <= kCdFirstUnit; ++s) {
            if (!r.t[s].Set() || r.t[s].cck < at.cck)
                continue;
            const double ms = CdTraceMicros(r.t[s].cck - at.cck, cckHz) / 1000.0;
            line += fmt::format(" {} +{:.3f}ms",
                                s == kCdExecuted  ? "exec"
                                : s == kCdReplied ? "reply"
                                                  : "unit",
                                ms);
        }
    }
    if (r.replyLen)
        line += fmt::format(" -> [{}]", CdTraceBytes(r.reply, r.replyLen));
    if (r.units)
        line += fmt::format(" {} {}", r.units,
                            (r.flags & kCdTraceToc) ? (r.units == 1 ? "toc entry" : "toc entries")
                                                    : (r.units == 1 ? "sector" : "sectors"));
    if (r.flags & kCdTraceChecksum)
        line += " CHECKSUM";
    return line;
}

nlohmann::json CdTraceToJson(const CdTraceRecord& r, double cckHz)
{
    nlohmann::json j{
        {"seq", r.seq}, {"name", CdTraceName(r)}, {"command", fmt::format("${:02X}", r.cmd)}};
    if (!(r.flags & kCdTraceUnsolicited))
        j["bytes"] = CdTraceBytes(r.bytes, r.len);
    if (r.replyLen)
        j["reply"] = CdTraceBytes(r.reply, r.replyLen);
    auto flags = nlohmann::json::array();
    if (r.flags & kCdTraceChecksum)
        flags.push_back("checksum");
    if (r.flags & kCdTraceUnknown)
        flags.push_back("unknown");
    if (r.flags & kCdTraceUnsolicited)
        flags.push_back("unsolicited");
    if (r.flags & kCdTraceDataRead)
        flags.push_back("dataRead");
    if (r.flags & kCdTraceToc)
        flags.push_back("toc");
    if (!flags.empty())
        j["flags"] = flags;
    if (r.flags & (kCdTraceDataRead | kCdTraceToc))
        j[(r.flags & kCdTraceToc) ? "tocEntries" : "sectors"] = r.units;
    for (int s = 0; s < 4; ++s)
        if (r.t[s].Set())
            j[kStageNames[s]] = StampToJson(r.t[s]);
    const CdTraceStamp& from = r.t[kCdAccepted];
    if (from.Set()) {
        nlohmann::json lat = nlohmann::json::object();
        for (int s = kCdExecuted; s <= kCdFirstUnit; ++s)
            if (r.t[s].Set() && r.t[s].cck >= from.cck)
                lat[kStageNames[s]] =
                    std::round(CdTraceMicros(r.t[s].cck - from.cck, cckHz) * 10.0) / 10.0;
        if (!lat.empty())
            j["latencyUs"] = lat;
    }
    return j;
}

nlohmann::json BusEventToJson(const BusEventRecord& e, uint64_t hostFrame)
{
    const char* access = e.access == kFaultFetch   ? "fetch"
                         : e.access == kFaultWrite ? "write"
                                                   : "read";
    nlohmann::json j{{"frame", hostFrame},
                     {"addr", fmt::format("${:08X}", e.addr)},
                     {"pc", fmt::format("${:08X}", e.pc)},
                     {"access", access},
                     {"injected", e.injected != 0},
                     {"beam", {{"vpos", e.vpos}, {"hpos", e.hpos}}}};
    if (e.size)
        j["size"] = e.size;
    return j;
}

} // namespace adm::core
