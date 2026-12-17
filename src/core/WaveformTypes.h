#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace adm::core {

// What starts a waveform capture (core/WaveformCapture.h).
enum class WaveTrigger {
    Now,  // the first frame recorded whole from the start (at or after fromFrame)
    Pc,   // the first instruction at `pc` the CPU trace sees
    Beam, // a beam position: line, hpos
};

// A waveform capture as the console (WAVE), MCP (record_waveform), the Debug menu's Waveform
// window and peekaboo-headless --waveform ask for it.
struct WaveformOptions
{
    std::string path; // the .vcd to write
    WaveTrigger trigger = WaveTrigger::Now;
    uint32_t pc = 0; // Pc
    int line = 0;    // Beam
    int hpos = 0;    // Beam
    // Frames from the trigger: the capture ends at the trigger's beam position this many frames
    // on (whole frames for a Now trigger). 0: no frame bound - clocks must be set.
    uint64_t frames = 1;
    uint64_t clocks = 0;    // colour clocks from the trigger; 0: no clock bound
    uint64_t fromFrame = 0; // the trigger is not looked for in a frame before this one

    // Filled in by the emulator when it starts the capture.
    bool ntsc = false;       // the colour clock is NTSC's 3.579545 MHz, not PAL's 3.546895
    bool cycleExact = false; // CPU bus accesses are in the record only on a cycle-exact CPU
    std::string producer;    // $version
};

enum class WaveState {
    Idle,      // never started
    Armed,     // waiting for the trigger
    Recording, // writing
    Done,      // reached its bound, or stopped; the file is closed
    Failed,    // a write failed; the file is closed
};

struct WaveformStatus
{
    WaveState state = WaveState::Idle;
    std::string path;
    std::string trigger; // as asked, in words
    bool triggered = false;
    uint64_t triggerFrame = 0;
    int triggerLine = 0;
    int triggerHpos = 0;
    uint64_t framesWatched = 0;    // frames seen before the trigger
    uint64_t framesWritten = 0;    // frames with at least one clock written
    uint64_t clocks = 0;           // colour clocks covered since the trigger, gaps included
    uint64_t gaps = 0;             // holes: frames that could not be written
    uint64_t gapFrames = 0;        // frames missing in all
    uint64_t traceOverflows = 0;   // armed frames whose CPU trace overflowed (a Pc trigger)
    uint64_t lengthMismatches = 0; // frames whose record length disagreed with the clock count
    uint64_t bytes = 0;
    uint64_t lastFrame = 0; // the last frame seen
    std::string error;
    std::vector<std::string> notes;
};

inline const char* WaveStateName(WaveState s)
{
    switch (s) {
        case WaveState::Idle:
            return "idle";
        case WaveState::Armed:
            return "armed";
        case WaveState::Recording:
            return "recording";
        case WaveState::Done:
            return "done";
        case WaveState::Failed:
            return "failed";
    }
    return "idle";
}

// The trigger in words: "now", "pc $00FC0F00", "beam 100,40", with the bounds.
std::string DescribeWaveformOptions(const WaveformOptions& o);

// Checks a request before anything is armed: a bound, frames within kMaxWaveformFrames, a path.
bool ValidateWaveformOptions(const WaveformOptions& o, std::string& error);

// A status in a few lines of plain text (the console's WAVE STATUS, the Waveform window).
std::vector<std::string> DescribeWaveformStatus(const WaveformStatus& s);

// The PAL and NTSC colour clocks, Hz.
inline constexpr double kCckHzPal = 3546895.0;
inline constexpr double kCckHzNtsc = 3579545.0;

// The most frames one capture may ask for. A busy frame is several megabytes of VCD.
inline constexpr uint64_t kMaxWaveformFrames = 500;

} // namespace adm::core
