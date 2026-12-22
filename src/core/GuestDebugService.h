#pragma once

#include <array>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "FrameTiming.h"
#include "GuestDebug.h"

namespace adm {
class AmigaEmulator;
}

namespace adm::core {

class CheckpointProfile;

/**
 * @brief ENGINE9000's guest debug registers, host side, with the checkpoint profile and the
 * frame timing they feed.
 *
 * What a program instrumented for ENGINE9000 asks of its debugger (breakpoints, section bases,
 * "I have finished"), its checkpoints and counters, and the per-frame phase timing - and the
 * guest_debug, get_checkpoints and get_frame_timing answers over them. The registers are the
 * core's (od-peekaboo/guestdbg.cpp); their events are taken once a frame by Service(). The
 * application and peekaboo-headless each own one; the application's Checkpoints window draws
 * the same profile and log.
 */
class GuestDebugService
{
public:
    struct Deps
    {
        std::function<AmigaEmulator*()> emulator;
        // The checkpoint profile and the timing log. Not owned; they outlive this object.
        CheckpointProfile* checkpoints = nullptr;
        FrameTimingLog* frameTiming = nullptr;
        // An address as symbol+offset, for the timing's poll sites. Optional.
        std::function<std::string(uint32_t pc)> where;
        // Place the program's ELF section of `kind` (the `ordinal`th pushed) at `base`; answers
        // the section's name, or empty. Optional: without it nothing is placed.
        std::function<std::string(int kind, int ordinal, uint32_t base)> placeSection;
        // A breakpoint the program asked for. Optional.
        std::function<bool(uint32_t pc)> addBreakpoint;
        // Something the user should see besides the log (the console). Optional.
        std::function<void(const std::string& line)> say;
        // The program wrote $DEAD to $FC0024: quit, or pause the machine. Optional.
        std::function<void()> onExit;
    };

    struct State
    {
        struct Section
        {
            int kind = 0; // 0 text, 1 data, 2 bss
            uint32_t base = 0;
            std::optional<uint32_t> size; // given by the pushed form only
            std::string placed;           // the ELF section put there, if any
        };
        struct Exit
        {
            uint64_t frame = 0;
            uint32_t pc = 0;
        };
        std::vector<Section> sections;
        std::array<int, kGuestSectionKinds> pushed{}; // pushed sections of each kind
        std::vector<uint32_t> breakpoints;
        std::optional<Exit> exit;
        uint64_t presents = 0;
        std::optional<bool> started; // the last write to $FC0028: capture on or off
        uint64_t events = 0;
        uint64_t dropped = 0;
    };

    GuestDebugService() = default;
    ~GuestDebugService();
    GuestDebugService(const GuestDebugService&) = delete;
    GuestDebugService& operator=(const GuestDebugService&) = delete;

    void Init(Deps deps);

    // Every frame: act on the program's register writes (breakpoints, bases, exit).
    void Service();
    // Frame timing: records into the log, and --frame-timing's CSV.
    void ServiceFrameTiming();

    // The guest_debug MCP tool: sets the arguments, resets, reports what the program asked for.
    nlohmann::json Report(const nlohmann::json& args, std::string& error);
    // get_checkpoints.
    nlohmann::json Checkpoints(bool reset);
    // get_frame_timing.
    nlohmann::json FrameTiming(const nlohmann::json& args, std::string& error);

    // The console's FT, the Checkpoints window and get_frame_timing reach the timing by these.
    const FrameTimingHooks& TimingHooks() const { return m_timingHooks; }

private:
    AmigaEmulator* Emu() const { return m_deps.emulator ? m_deps.emulator() : nullptr; }
    void Handle(const GuestDebugEvent& e);

    Deps m_deps;
    FrameTimingHooks m_timingHooks;
    State m_state;
    std::FILE* m_frameTimingCsv = nullptr;
    bool m_frameTimingCsvFailed = false;
    bool m_frameTimingWasCapturing = false;
};

// Fills the frameTiming, checkpoints and guestDebug hooks of a core::McpHost from `service`.
template <typename Host> void WireGuestDebugHostHooks(Host& host, GuestDebugService* service)
{
    host.frameTiming = [service](const nlohmann::json& args, std::string& error) {
        return service->FrameTiming(args, error);
    };
    host.checkpoints = [service](bool reset) { return service->Checkpoints(reset); };
    host.guestDebug = [service](const nlohmann::json& args, std::string& error) {
        return service->Report(args, error);
    };
}

} // namespace adm::core
