// ENGINE9000's guest debug registers, host side: what a program instrumented for ENGINE9000
// asks of its debugger (breakpoints, section bases, "I have finished"), and the guest_debug
// MCP tool. The registers are the core's (patches/series/1460); its events arrive here once a
// frame. Debug text needs nothing here: it joins the KPrintF stream in the core.

#include "Application.h"

#include <fmt/format.h>

#include "../ui/views/ARConsoleView.h"
#include "../ui/views/BreakpointsView.h"
#include "../ui/views/DebuggerView.h"
#include "../ui/views/EmulatorView.h"
#include "GuestDebug.h"
#include "LaunchOptions.h"
#include "Logger.h"

namespace adm::core {

namespace {

std::string Hex(uint32_t v) { return fmt::format("${:08X}", v); }

} // namespace

void Application::ServiceGuestDebug()
{
    auto* emu = m_emulatorView ? m_emulatorView->GetEmulator() : nullptr;
    if (!emu || !emu->HasGuestDebug())
        return;
    uint64_t dropped = 0;
    const std::vector<GuestDebugEvent> events = emu->TakeGuestDebugEvents(&dropped);
    if (dropped) {
        m_guestDebug.dropped += dropped;
        Logger::Warn("Guest debug: {} register writes were lost (more than the ring holds "
                     "between two frames)",
                     dropped);
    }
    for (const GuestDebugEvent& e : events)
        HandleGuestDebugEvent(e);
}

void Application::ServiceFrameTiming()
{
    AmigaEmulator* emu = m_emulatorView ? m_emulatorView->GetEmulator() : nullptr;
    if (!emu || !emu->HasFrameTiming())
        return;
    uint64_t dropped = 0;
    const std::vector<FrameTimingRecord> records = emu->TakeFrameTiming(&dropped);
    FrameTimingLog& log = m_debuggerView->GetFrameTimingLog();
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

void Application::HandleGuestDebugEvent(const GuestDebugEvent& e)
{
    ++m_guestDebug.events;
    auto say = [this](const std::string& line) {
        Logger::Info("Guest debug: {}", line);
        if (auto* console = m_debuggerView->GetConsoleView())
            console->AddOutputLine(line);
    };
    switch (e.type) {
        case GuestDebugEventType::SetBase:
        case GuestDebugEventType::PushBase: {
            if (e.index < 0 || e.index >= kGuestSectionKinds)
                return;
            const bool push = e.type == GuestDebugEventType::PushBase;
            const int ordinal = push ? m_guestDebug.pushed[static_cast<size_t>(e.index)]++ : 0;
            GuestDebugState::Section s;
            s.kind = e.index;
            s.base = e.value;
            s.size = push ? std::optional<uint32_t>(e.value2) : std::nullopt;
            s.placed = m_compiledProgram.PlaceGuestSection(e.index, ordinal, e.value);
            m_guestDebug.sections.push_back(s);
            Logger::Info("Guest debug: {} section at {}{}", GuestSectionKindName(e.index),
                         Hex(e.value),
                         s.placed.empty() ? " (no ELF section of that kind to place)"
                                          : fmt::format(" - {} placed there", s.placed));
            return;
        }
        case GuestDebugEventType::Breakpoint: {
            m_guestDebug.breakpoints.push_back(e.value);
            auto* bps = m_debuggerView->GetBreakpointsView();
            if (bps && bps->AddBreakpointAt(e.value, "PC"))
                say(fmt::format("The program set a breakpoint at {}", Hex(e.value)));
            return;
        }
        case GuestDebugEventType::Exit: {
            m_guestDebug.exit = GuestDebugState::Exit{e.frame, e.pc};
            say(fmt::format("The program finished: $DEAD written to $FC0024 at {} (frame {})",
                            Hex(e.pc), e.frame));
            if (GetLaunchOptions().exitOnGuestExit) {
                Logger::Info("Guest debug: quitting (--exit-on-guest-exit)");
                m_wantsToExit = true;
            } else if (m_emulatorView && m_emulatorView->IsRunning()) {
                m_emulatorView->SetPausedState(true);
            }
            return;
        }
        case GuestDebugEventType::Present:
            ++m_guestDebug.presents;
            return;
        case GuestDebugEventType::Start:
            m_guestDebug.started = e.value != 0;
            return;
        case GuestDebugEventType::Checkpoint:
        case GuestDebugEventType::Counter:
            m_debuggerView->GetCheckpointProfile().OnEvent(e);
            return;
        case GuestDebugEventType::CheckpointName:
        case GuestDebugEventType::CounterName: {
            const bool counter = e.type == GuestDebugEventType::CounterName;
            const AmigaEmulator* emu = m_emulatorView ? m_emulatorView->GetEmulator() : nullptr;
            if (emu)
                m_debuggerView->GetCheckpointProfile().SetName(
                    counter, e.index, emu->GuestDebugName(counter, e.index));
            return;
        }
        default:
            return;
    }
}

nlohmann::json Application::GuestDebugReport(const nlohmann::json& args, std::string& error)
{
    using json = nlohmann::json;
    auto* emu = m_emulatorView ? m_emulatorView->GetEmulator() : nullptr;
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
        m_guestDebug = GuestDebugState{};

    // Anything that arrived since the last frame.
    ServiceGuestDebug();

    json out;
    out["available"] = emu->HasGuestDebug();
    json argList = json::array();
    for (uint32_t v : emu->GuestDebugArgs())
        argList.push_back(Hex(v));
    out["args"] = argList;
    json sections = json::array();
    for (const auto& s : m_guestDebug.sections) {
        json j{{"kind", GuestSectionKindName(s.kind)}, {"base", Hex(s.base)}};
        if (s.size)
            j["size"] = *s.size;
        j["placed"] = s.placed.empty() ? json(nullptr) : json(s.placed);
        sections.push_back(j);
    }
    out["sections"] = sections;
    json breakpoints = json::array();
    for (uint32_t a : m_guestDebug.breakpoints)
        breakpoints.push_back(Hex(a));
    out["breakpoints"] = breakpoints;
    out["exit"] = m_guestDebug.exit ? json{{"frame", m_guestDebug.exit->frame},
                                           {"pc", Hex(m_guestDebug.exit->pc)}}
                                    : json(nullptr);
    out["presents"] = m_guestDebug.presents;
    out["capture"] =
        m_guestDebug.started ? json(*m_guestDebug.started ? "on" : "off") : json(nullptr);
    out["events"] = m_guestDebug.events;
    out["dropped"] = m_guestDebug.dropped;
    return out;
}

} // namespace adm::core
