#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "TimeTravel.h"

namespace adm {
class AmigaEmulator;
}

namespace adm::core {

class FrameTimeline;

/**
 * @brief Reverse execution bound to a machine and its frame history.
 *
 * core/TimeTravel does the searching; this binds it to the emulator (the core's instruction
 * position, its PC ring and write watch) and to the FrameTimeline it restores and replays from.
 * The application's DebugSession and peekaboo-headless each own one, so GDB `bs`, the console's
 * RSTEP and the MCP reverse tools behave alike in both.
 */
class ReverseSession
{
public:
    // `emulator` answers the machine or null; `timeline` outlives this object;
    // `pcBreakpoints` lists the enabled PC breakpoints, for a run back to one of them.
    void Init(std::function<AmigaEmulator*()> emulator, FrameTimeline* timeline,
              std::function<std::vector<uint32_t>()> pcBreakpoints);

    /// Whether this machine can run backwards at all: a core with patch 1530 and a CPU the
    /// core supports reverse on. Whether there is history to run back into is checked per move.
    bool Supported() const;
    /// Whether a reverse operation can run now; `why` says what is missing when not.
    bool Available(std::string& why) const;

    bool Step(uint32_t count, std::string& outError);
    bool Continue(const std::vector<uint32_t>& addresses, std::string& outError);
    /// Back to the newest earlier hit of an enabled PC breakpoint.
    bool Continue(std::string& outError);
    bool LastWriter(uint32_t addr, uint32_t size, bool seek, TimeTravel::WriterResult& out,
                    std::string& outError);

    /// The instruction position now (instructions executed since the core started).
    uint64_t Position() const;
    /// Whether the last move landed where the PC ring says the machine was.
    bool LastSeekVerified() const { return m_timeTravel.LastSeekVerified(); }

    std::vector<uint32_t> EnabledPcBreakpoints() const
    {
        return m_pcBreakpoints ? m_pcBreakpoints() : std::vector<uint32_t>{};
    }

private:
    AmigaEmulator* Emu() const { return m_emulator ? m_emulator() : nullptr; }
    // Binds TimeTravel to the machine (once), hands the machine back from timeline playback
    // and takes the in-progress frame's live input, before any reverse operation.
    bool Prepare(std::string& outError);

    std::function<AmigaEmulator*()> m_emulator;
    FrameTimeline* m_timeline = nullptr;
    std::function<std::vector<uint32_t>()> m_pcBreakpoints;
    TimeTravel m_timeTravel;
    bool m_timeTravelReady = false;
};

// The console's and the MCP server's reverse hooks, over `session`.
ReverseHooks MakeReverseHooks(ReverseSession* session);

} // namespace adm::core
