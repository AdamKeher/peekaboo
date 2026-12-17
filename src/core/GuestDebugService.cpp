// ENGINE9000's guest debug registers, host side. Lifted from the application
// (ApplicationGuestDebug.cpp) so peekaboo-headless serves guest_debug, get_checkpoints and
// get_frame_timing from the same code. Debug text needs nothing here: it joins the KPrintF
// stream in the core.

#include "GuestDebugService.h"

#include <algorithm>

#include <fmt/format.h>

#include "AmigaEmulator.h"
#include "CheckpointProfile.h"
#include "LaunchOptions.h"
#include "Logger.h"

namespace adm::core {

namespace {

std::string Hex(uint32_t v) { return fmt::format("${:08X}", v); }

} // namespace

GuestDebugService::~GuestDebugService()
{
    if (m_frameTimingCsv)
        std::fclose(m_frameTimingCsv);
}

void GuestDebugService::Init(Deps deps)
{
    m_deps = std::move(deps);

    auto emulator = m_deps.emulator;
    FrameTimingLog* log = m_deps.frameTiming;
    CheckpointProfile* checkpoints = m_deps.checkpoints;
    m_timingHooks.log = [log]() -> const FrameTimingLog* { return log; };
    m_timingHooks.sites = [emulator]() {
        AmigaEmulator* emu = emulator ? emulator() : nullptr;
        return emu ? emu->FrameTimingSites() : std::vector<FrameTimingSite>{};
    };
    m_timingHooks.mode = [emulator]() {
        AmigaEmulator* emu = emulator ? emulator() : nullptr;
        return emu ? emu->GetFrameTimingMode() : FrameTimingMode::Off;
    };
    m_timingHooks.capturing = [emulator]() {
        AmigaEmulator* emu = emulator ? emulator() : nullptr;
        return emu && emu->FrameTimingCapturing();
    };
    m_timingHooks.setMode = [emulator](FrameTimingMode mode) {
        AmigaEmulator* emu = emulator ? emulator() : nullptr;
        if (!emu || !emu->HasFrameTiming())
            return false;
        emu->SetFrameTimingMode(mode);
        return true;
    };
    m_timingHooks.reset = [log]() {
        if (log)
            log->Reset();
    };
    m_timingHooks.phaseName = [checkpoints](int phase) {
        if (!checkpoints || phase < 0 || phase >= CheckpointProfile::kSlots)
            return std::string("?");
        return CheckpointLabel(checkpoints->Checkpoints()[static_cast<size_t>(phase)], phase);
    };
    auto where = m_deps.where;
    m_timingHooks.where = [where](uint32_t pc) { return where ? where(pc) : std::string{}; };
}

void GuestDebugService::Service()
{
    auto* emu = Emu();
    if (!emu || !emu->HasGuestDebug())
        return;
    uint64_t dropped = 0;
    const std::vector<GuestDebugEvent> events = emu->TakeGuestDebugEvents(&dropped);
    if (dropped) {
        m_state.dropped += dropped;
        Logger::Warn("Guest debug: {} register writes were lost (more than the ring holds "
                     "between two frames)",
                     dropped);
    }
    for (const GuestDebugEvent& e : events)
        Handle(e);
}

void GuestDebugService::ServiceFrameTiming()
{
    AmigaEmulator* emu = Emu();
    if (!emu || !emu->HasFrameTiming() || !m_deps.frameTiming)
        return;
    uint64_t dropped = 0;
    const std::vector<FrameTimingRecord> records = emu->TakeFrameTiming(&dropped);
    FrameTimingLog& log = *m_deps.frameTiming;
    log.AddDropped(dropped);
    for (const auto& r : records)
        log.Add(r);

    const std::string& path = GetLaunchOptions().frameTimingPath;
    if (path.empty() || m_frameTimingCsvFailed)
        return;
    if (!m_frameTimingCsv) {
        m_frameTimingCsv = std::fopen(path.c_str(), "w");
        if (!m_frameTimingCsv) {
            m_frameTimingCsvFailed = true;
            Logger::Error("Frame timing: cannot write {}", path);
            return;
        }
        std::fprintf(m_frameTimingCsv, "%s\n", FrameTimingCsvHeader().c_str());
    }
    for (const auto& r : records)
        std::fprintf(m_frameTimingCsv, "%s\n", FrameTimingCsvLine(r).c_str());
    // At the end of a capture, its poll sites (ENGINE9000 writes them then too).
    const bool capturing = emu->FrameTimingCapturing();
    if (m_frameTimingWasCapturing && !capturing) {
        for (const auto& s : emu->FrameTimingSites())
            std::fprintf(m_frameTimingCsv, "%s\n", FrameTimingSiteCsvLine(s).c_str());
        if (emu->FrameTimingSitesFull())
            std::fprintf(m_frameTimingCsv, "E9K-TIMING,site-table-full\n");
    }
    m_frameTimingWasCapturing = capturing;
    if (!records.empty() || !capturing)
        std::fflush(m_frameTimingCsv);
}

void GuestDebugService::Handle(const GuestDebugEvent& e)
{
    ++m_state.events;
    auto say = [this](const std::string& line) {
        Logger::Info("Guest debug: {}", line);
        if (m_deps.say)
            m_deps.say(line);
    };
    switch (e.type) {
        case GuestDebugEventType::SetBase:
        case GuestDebugEventType::PushBase: {
            if (e.index < 0 || e.index >= kGuestSectionKinds)
                return;
            const bool push = e.type == GuestDebugEventType::PushBase;
            const int ordinal = push ? m_state.pushed[static_cast<size_t>(e.index)]++ : 0;
            State::Section s;
            s.kind = e.index;
            s.base = e.value;
            s.size = push ? std::optional<uint32_t>(e.value2) : std::nullopt;
            if (m_deps.placeSection)
                s.placed = m_deps.placeSection(e.index, ordinal, e.value);
            m_state.sections.push_back(s);
            Logger::Info("Guest debug: {} section at {}{}", GuestSectionKindName(e.index),
                         Hex(e.value),
                         s.placed.empty() ? " (no ELF section of that kind to place)"
                                          : fmt::format(" - {} placed there", s.placed));
            return;
        }
        case GuestDebugEventType::Breakpoint: {
            m_state.breakpoints.push_back(e.value);
            if (m_deps.addBreakpoint && m_deps.addBreakpoint(e.value))
                say(fmt::format("The program set a breakpoint at {}", Hex(e.value)));
            return;
        }
        case GuestDebugEventType::Exit: {
            m_state.exit = State::Exit{e.frame, e.pc};
            say(fmt::format("The program finished: $DEAD written to $FC0024 at {} (frame {})",
                            Hex(e.pc), e.frame));
            if (m_deps.onExit)
                m_deps.onExit();
            return;
        }
        case GuestDebugEventType::Present:
            ++m_state.presents;
            return;
        case GuestDebugEventType::Start:
            m_state.started = e.value != 0;
            return;
        case GuestDebugEventType::Checkpoint:
        case GuestDebugEventType::Counter:
            if (m_deps.checkpoints)
                m_deps.checkpoints->OnEvent(e);
            return;
        case GuestDebugEventType::CheckpointName:
        case GuestDebugEventType::CounterName: {
            const bool counter = e.type == GuestDebugEventType::CounterName;
            const AmigaEmulator* emu = Emu();
            if (emu && m_deps.checkpoints)
                m_deps.checkpoints->SetName(counter, e.index,
                                            emu->GuestDebugName(counter, e.index));
            return;
        }
        default:
            return;
    }
}

nlohmann::json GuestDebugService::Report(const nlohmann::json& args, std::string& error)
{
    using json = nlohmann::json;
    auto* emu = Emu();
    if (!emu) {
        error = "no emulator";
        return {};
    }
    if (args.contains("args")) {
        const json& list = args["args"];
        if (!list.is_array() || list.size() > static_cast<size_t>(kGuestDebugArgCount)) {
            error =
                fmt::format("args must be an array of at most {} integers", kGuestDebugArgCount);
            return {};
        }
        std::array<uint32_t, kGuestDebugArgCount> values{};
        for (size_t i = 0; i < list.size(); ++i) {
            std::optional<uint32_t> v;
            if (list[i].is_number_integer())
                v = static_cast<uint32_t>(list[i].get<int64_t>());
            else if (list[i].is_string())
                v = ParseGuestDebugArg(list[i].get<std::string>());
            if (!v) {
                error = fmt::format("args[{}] is not a 32-bit integer", i);
                return {};
            }
            values[i] = *v;
        }
        emu->SetGuestDebugArgs(values);
    }
    if (args.value("reset", false))
        m_state = State{};

    // Anything that arrived since the last frame.
    Service();

    json out;
    out["available"] = emu->HasGuestDebug();
    json argList = json::array();
    for (uint32_t v : emu->GuestDebugArgs())
        argList.push_back(Hex(v));
    out["args"] = argList;
    json sections = json::array();
    for (const auto& s : m_state.sections) {
        json j{{"kind", GuestSectionKindName(s.kind)}, {"base", Hex(s.base)}};
        if (s.size)
            j["size"] = *s.size;
        j["placed"] = s.placed.empty() ? json(nullptr) : json(s.placed);
        sections.push_back(j);
    }
    out["sections"] = sections;
    json breakpoints = json::array();
    for (uint32_t a : m_state.breakpoints)
        breakpoints.push_back(Hex(a));
    out["breakpoints"] = breakpoints;
    out["exit"] = m_state.exit ? json{{"frame", m_state.exit->frame}, {"pc", Hex(m_state.exit->pc)}}
                               : json(nullptr);
    out["presents"] = m_state.presents;
    out["capture"] = m_state.started ? json(*m_state.started ? "on" : "off") : json(nullptr);
    out["events"] = m_state.events;
    out["dropped"] = m_state.dropped;
    return out;
}

nlohmann::json GuestDebugService::Checkpoints(bool reset)
{
    Service(); // the events of the frames since the host last serviced them
    if (!m_deps.checkpoints)
        return nlohmann::json::object();
    nlohmann::json out = CheckpointProfileToJson(*m_deps.checkpoints);
    if (reset) {
        m_deps.checkpoints->Reset();
        out["reset"] = true;
    }
    return out;
}

nlohmann::json GuestDebugService::FrameTiming(const nlohmann::json& args, std::string& error)
{
    Service();
    ServiceFrameTiming();
    const FrameTimingHooks& ft = m_timingHooks;
    if (args.contains("mode")) {
        const auto mode = args["mode"].is_string()
                              ? ParseFrameTimingMode(args["mode"].get<std::string>())
                              : std::nullopt;
        if (!mode) {
            error = "mode must be on, start or off";
            return {};
        }
        if (!ft.setMode(*mode)) {
            error = "this core has no frame timing (it needs 1.111.0)";
            return {};
        }
    }
    if (!m_deps.frameTiming) {
        error = "frame timing unavailable";
        return {};
    }
    const int recent = std::clamp(args.value("recent", 0), 0, 64);
    nlohmann::json out =
        FrameTimingToJson(*m_deps.frameTiming, ft.sites(), ft.phaseName, ft.where, recent);
    out["mode"] = FrameTimingModeName(ft.mode());
    out["capturing"] = ft.capturing();
    if (args.value("reset", false)) {
        ft.reset();
        out["reset"] = true;
    }
    return out;
}

} // namespace adm::core
