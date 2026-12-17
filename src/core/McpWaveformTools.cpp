#include "McpWaveformTools.h"

#include <fmt/format.h>

#include "AmigaEmulator.h"
#include "HexUtil.h"
#include "McpToolHandler.h"

namespace adm::core {

using nlohmann::json;

namespace {

json Err(const std::string& message) { return json{{"error", message}}; }

// A JSON number, or a string read as hex ("0x1234", "$1234", "1234").
bool ParseAddr(const json& j, uint32_t& out)
{
    if (j.is_number_integer() || j.is_number_unsigned()) {
        out = j.get<uint32_t>();
        return true;
    }
    if (j.is_string()) {
        if (auto v = ParseHexAddress(j.get<std::string>())) {
            out = *v;
            return true;
        }
    }
    return false;
}

bool GetCount(const json& args, const char* key, uint64_t& out, std::string& error)
{
    if (!args.contains(key))
        return true;
    const json& v = args[key];
    if (!v.is_number_integer() && !v.is_number_unsigned()) {
        error = fmt::format("{} must be a whole number", key);
        return false;
    }
    if (v.is_number_integer() && v.get<int64_t>() < 0) {
        error = fmt::format("{} must not be negative", key);
        return false;
    }
    out = v.get<uint64_t>();
    return true;
}

json Start(const json& args, AmigaEmulator& emu)
{
    WaveformOptions o;
    o.path = args.value("path", std::string{});
    if (o.path.empty())
        return Err("path required: the .vcd file to write");
    const std::string trigger = args.value("trigger", std::string("now"));
    if (trigger == "now") {
        o.trigger = WaveTrigger::Now;
    } else if (trigger == "pc") {
        o.trigger = WaveTrigger::Pc;
        if (!args.contains("pc") || !ParseAddr(args["pc"], o.pc))
            return Err("trigger pc needs pc: an address (a number or a hex string like "
                       "\"$FC00D2\")");
    } else if (trigger == "beam") {
        o.trigger = WaveTrigger::Beam;
        if (!args.contains("line") || !args["line"].is_number_integer())
            return Err("trigger beam needs line (and optionally hpos), decimal");
        o.line = args["line"].get<int>();
        o.hpos = args.value("hpos", 0);
    } else {
        return Err("trigger must be now, pc or beam");
    }
    std::string error;
    const bool clocksGiven = args.contains("clocks");
    if (!GetCount(args, "frames", o.frames, error) || !GetCount(args, "clocks", o.clocks, error) ||
        !GetCount(args, "fromFrame", o.fromFrame, error))
        return Err(error);
    if (clocksGiven && !args.contains("frames"))
        o.frames = 0; // clocks alone: that many colour clocks, however many frames they span
    if (!emu.StartWaveform(o, error))
        return Err(error);
    json r = WaveformStatusJson(emu.GetWaveformStatus());
    r["ok"] = true;
    r["note"] = "Armed. Run the machine (resume, run_until_frame): every finished frame from the "
                "trigger on is written, and the file closes by itself at the bound. "
                "record_waveform {action: \"status\"} shows how far it got; \"stop\" ends it "
                "early.";
    return r;
}

} // namespace

json WaveformStatusJson(const WaveformStatus& s)
{
    json r{{"state", WaveStateName(s.state)}};
    if (s.state == WaveState::Idle)
        return r;
    r["path"] = s.path;
    r["trigger"] = s.trigger;
    r["triggered"] = s.triggered;
    if (s.triggered) {
        r["triggerFrame"] = s.triggerFrame;
        r["triggerLine"] = s.triggerLine;
        r["triggerHpos"] = s.triggerHpos;
    }
    r["framesWatched"] = s.framesWatched;
    r["framesWritten"] = s.framesWritten;
    r["colourClocks"] = s.clocks;
    r["gaps"] = s.gaps;
    r["gapFrames"] = s.gapFrames;
    r["bytes"] = s.bytes;
    r["lastFrame"] = s.lastFrame;
    if (!s.error.empty())
        r["error"] = s.error;
    if (!s.notes.empty())
        r["notes"] = s.notes;
    return r;
}

void AppendMcpWaveformToolManifest(json& tools)
{
    auto str = [](const char* d) { return json{{"type", "string"}, {"description", d}}; };
    auto num = [](const char* d) { return json{{"type", "integer"}, {"description", d}}; };
    tools.push_back(
        {{"name", "record_waveform"},
         {"description",
          "VCD waveform export for GTKWave: the chip bus colour clock by colour clock, from the "
          "core's DMA record - beam (frame, vpos, hpos, LOF/LOL, gap), display (VB, VS, VDIW, "
          "DIW, DDF), bus (owner as a number and one wire per agent, address, data, register, "
          "channel, conflicts), CPU (PC from the CPU trace, opcode, read/write/fetch and size, "
          "IPL, SR mask, IRQ, STOP), Copper (address, word, WAIT/fetch, waiting, wake, skip), "
          "blitter (channel, fill/line, IRQ, final D, idle), audio DMA per channel, "
          "custom-register writes (CPU or Copper, value, PC) and CIA accesses and E-clock waits. "
          "$timescale 1ps, time 0 the trigger, a colour clock N at round(N * 1e12 / 3546895) ps "
          "(3579545 on NTSC). start arms it and turns the DMA record and the CPU trace on (off "
          "again at the end if it turned them on); each finished frame is written as the machine "
          "runs, and the file closes at the bound. Triggers: now (the first frame recorded whole), "
          "pc (the first instruction at that address, from the CPU trace: works in any CPU mode), "
          "beam (line, hpos). frames: frames from the trigger (default 1; ends at the trigger's "
          "beam position that many frames on), clocks: colour clocks from the trigger; whichever "
          "comes first. A frame that could not be recorded whole is a gap: beam.gap 1, data x. "
          "CPU bus accesses are recorded only on a cycle-exact CPU, and only chip-bus ones. "
          "A busy PAL frame is several MB."},
         {"inputSchema",
          {{"type", "object"},
           {"properties",
            {{"action",
              {{"type", "string"},
               {"enum", json::array({"start", "stop", "status"})},
               {"description", "default status"}}},
             {"path", str("start: the .vcd file to write")},
             {"trigger",
              {{"type", "string"},
               {"enum", json::array({"now", "pc", "beam"})},
               {"description", "start: what starts the capture (default now)"}}},
             {"pc",
              {{"type", json::array({"integer", "string"})},
               {"description", "trigger pc: the address, integer or hex string like \"$FC00D2\""}}},
             {"line", num("trigger beam: the scanline, decimal")},
             {"hpos", num("trigger beam: the colour clock in the line (default 0)")},
             {"frames", num("frames from the trigger, 1-500 (default 1; 0 with clocks)")},
             {"clocks", num("colour clocks from the trigger (alone: frames is not a bound)")},
             {"fromFrame", num("do not look for the trigger before this frame")}}}}}});
}

std::optional<json> DispatchMcpWaveformTool(const std::string& name, const json& args,
                                            const McpHost& host)
{
    if (name != "record_waveform")
        return std::nullopt;
    AmigaEmulator* emu = host.emulator ? host.emulator() : nullptr;
    if (!emu)
        return Err("emulator not available");
    const std::string action = args.value("action", std::string("status"));
    if (action == "status") {
        json r = WaveformStatusJson(emu->GetWaveformStatus());
        r["ok"] = true;
        return r;
    }
    if (action == "stop") {
        if (!emu->IsWaveformActive())
            return Err("no waveform capture is running");
        json r = WaveformStatusJson(emu->StopWaveform());
        r["ok"] = true;
        return r;
    }
    if (action != "start")
        return Err("action must be start, stop or status");
    if (!emu->IsGameLoaded())
        return Err("emulator not running");
    return Start(args, *emu);
}

} // namespace adm::core
