#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace adm::core {

// The pure parts of the MCP tools an agent uses to drive a run without polling: collect on the
// run verbs, run_until's conditions, move_mouse_to's pointer steering and the event queue.
// McpToolHandler binds them to the machine; everything here is testable without one.

// ---- collect -------------------------------------------------------------------------------

// One inspection call to evaluate where a run verb stops: {"tool": name, "args": {...}}, or
// just the tool's name.
struct CollectCall
{
    std::string tool;
    nlohmann::json args = nlohmann::json::object();
};

// The verbs that take `collect`: each ends with the machine stopped (or waits until it is).
const std::set<std::string>& CollectVerbs();

// Parses a `collect` argument. A run verb cannot be collected (it would run the machine again),
// and neither can a tool `known` rejects. Empty string on success.
std::string ParseCollect(const nlohmann::json& collect, const std::set<std::string>& known,
                         std::vector<CollectCall>& out);

// ---- run_until -----------------------------------------------------------------------------

struct RunUntilPlan
{
    std::optional<uint32_t> pc;        // stop before the instruction at this address
    std::optional<uint32_t> outsideLo; // stop before the first instruction outside [lo, hi)
    std::optional<uint32_t> outsideHi;
    std::optional<int> line;       // stop when the beam reaches this line
    std::optional<int> hpos;       // ... this many colour clocks into it (needs line)
    std::optional<uint64_t> frame; // stop when the frame counter reaches this
    std::optional<double> seconds; // stop after this much emulated time
    int stableFrames = 0;          // stop once this many pictures in a row are identical
    uint64_t maxFrames = 0;        // give up after this many frames (always set by the parser)
    bool turbo = false;
    int64_t timeoutMs = 0; // wall-clock limit of the wait

    bool HasPcCondition() const { return pc.has_value() || outsideLo.has_value(); }
};

inline constexpr uint64_t kRunUntilDefaultMaxFrames = 50 * 60 * 5; // five minutes of PAL
inline constexpr uint64_t kRunUntilMaxMaxFrames = 50 * 60 * 60;    // an hour
inline constexpr int kRunUntilMaxStableFrames = 3000;
inline constexpr int kRunUntilMaxHpos = 227; // a PAL line is 227 colour clocks, NTSC's long 228

// Whether a stop at beam (vpos, hpos) is the beam break's: on the line at or past hpos, or on
// the next line when the instruction that crossed hpos also crossed the line's end. Without an
// hpos the break fires at the line start, so the line itself or the next one.
bool BeamStopHit(const RunUntilPlan& plan, int vpos, int hpos);

// Validates run_until's arguments into a plan. `parseAddr` reads an address argument the way
// every MCP tool does ($hex, 0x, decimal or a symbol); false means the argument is bad. At least
// one stop condition is required. Empty string on success.
std::string
ParseRunUntil(const nlohmann::json& args,
              const std::function<bool(const nlohmann::json& value, uint32_t& out)>& parseAddr,
              int64_t defaultTimeoutMs, int64_t maxTimeoutMs, RunUntilPlan& out);

// The frame the run must stop at by itself: the nearest of `frame`, `seconds` from now at
// `fps`, and the maxFrames guard. `which` says which one it is ("frame", "seconds",
// "maxFrames").
uint64_t RunUntilFrameTarget(const RunUntilPlan& plan, uint64_t currentFrame, double fps,
                             std::string& which);

// What the machine looked like when the run ended.
struct RunUntilStop
{
    uint32_t pc = 0;
    int vpos = -1;
    uint64_t frame = 0;
    bool stableHit = false; // the stable-picture stop fired
    bool beamHit = false;   // the beam break fired
    bool timedOut = false;  // the wall-clock limit ended it
};

// Why the run ended: "pc", "pcOutside", "line", "stableFrames", the frame target's `which`,
// "timeout", or "break" (something else stopped it: a breakpoint, a watchpoint, a pause).
std::string RunUntilReason(const RunUntilPlan& plan, const RunUntilStop& stop, uint64_t frameTarget,
                           const std::string& frameTargetWhich);

// ---- timed input ---------------------------------------------------------------------------

// Reads an input verb's `atFrame` / `atSeconds` into the absolute frame it should land on.
// atSeconds is emulated time from the session's frame 0 at `fps` (50 for PAL). Neither given
// leaves `out` empty: the input applies now. Both given, or a frame already passed, is an error
// (the current frame itself is now). Empty string on success.
std::string ParseInputTime(const nlohmann::json& args, uint64_t currentFrame, double fps,
                           std::optional<uint64_t>& out);

// ---- move_mouse_to -------------------------------------------------------------------------

// Steers the Amiga pointer to a target by feeding mouse counts and watching where the pointer
// sprite lands. Intuition's speed setting and acceleration make the counts-to-pixels ratio
// unknown and uneven, so each axis learns its own gain from what the last move did.
class PointerSteer
{
public:
    struct Move
    {
        int dx = 0;
        int dy = 0;
        bool done = false;    // within tolerance
        bool stalled = false; // stopped making progress (an edge, or a pointer that ignores us)
    };

    explicit PointerSteer(int tolerance = 0) : m_tolerance(tolerance) {}

    // Called once the last move has shown up: the pointer is at (x, y), the target at (tx, ty),
    // all in the same units (lores pixels, lines). Returns the next counts to send.
    Move Next(int x, int y, int tx, int ty);

    double GainX() const { return m_gain[0]; }
    double GainY() const { return m_gain[1]; }
    int Steps() const { return m_steps; }

    static constexpr int kMaxCounts = 100; // a mouse counter is read as a signed byte
    static constexpr int kStallSteps = 6;

private:
    int Axis(int axis, int pos, int target);

    int m_tolerance;
    double m_gain[2] = {1.0, 1.0}; // pixels per count
    int m_lastPos[2] = {0, 0};
    int m_lastSent[2] = {0, 0};
    bool m_havePos = false;
    int m_steps = 0;
    int m_bestError = -1;
    int m_sinceBest = 0;
};

// ---- events --------------------------------------------------------------------------------

// What subscribe_events can ask for.
enum EventKind : uint32_t {
    kEventFrame = 1u << 0,     // every N frames: the frame number (and its digest, if asked)
    kEventStop = 1u << 1,      // the machine stopped (breakpoint, pause, a run's target)
    kEventRun = 1u << 2,       // the machine started running
    kEventSerial = 1u << 3,    // a line of serial / KPrintF output
    kEventMedia = 1u << 4,     // a disk went into or out of a drive
    kEventReset = 1u << 5,     // a new machine: start, stop, reset
    kEventInterrupt = 1u << 6, // the CPU took an interrupt (core 1.123.0)
    kEventRegister = 1u << 7,  // a custom register was written (core 1.123.0)
    kEventCd = 1u << 8,        // a CD32 drive command completed (core 1.132.0)
    kEventBus = 1u << 9,       // the CPU was given a bus error (core 1.132.0)
};

// The Paula interrupts behind an interrupt the CPU took at `level`: the INTREQ bits of that
// level that were pending and enabled ("VERTB", "COPER", ...). Empty when INTEN was off or
// nothing of that level was pending (an NMI, a CIA through another path).
std::vector<std::string> InterruptCauses(int level, uint16_t intreq, uint16_t intena);

// Reads subscribe_events' `registers`: names (via offsetForName, case as the definitions spell
// them) or offsets ($180, $DFF180, 0x180, 384) into custom-register offsets. Empty string on
// success.
std::string
ParseRegisterFilter(const nlohmann::json& list,
                    const std::function<std::optional<uint16_t>(const std::string&)>& offsetForName,
                    std::set<uint16_t>& out);

// Name <-> bit for the kinds above. 0 for an unknown name.
uint32_t EventKindFromName(const std::string& name);
const char* EventKindName(uint32_t kind);
std::vector<std::string> EventKindNames();

// A bounded queue of numbered events. Sequence numbers start at 1 and never repeat within a
// session; a poller that falls more than the capacity behind is told how many it missed.
class McpEventQueue
{
public:
    explicit McpEventQueue(size_t capacity = 4096) : m_capacity(capacity) {}

    void Subscribe(uint32_t kinds, uint32_t frameEvery, bool frameDigest)
    {
        m_kinds = kinds;
        m_frameEvery = frameEvery == 0 ? 1 : frameEvery;
        m_frameDigest = frameDigest;
    }
    uint32_t Kinds() const { return m_kinds; }
    uint32_t FrameEvery() const { return m_frameEvery; }
    bool FrameDigest() const { return m_frameDigest; }
    bool Wants(uint32_t kind) const { return (m_kinds & kind) != 0; }

    // Queues an event of a subscribed kind; others are dropped. Returns its sequence number,
    // or 0 when it was not wanted.
    uint64_t Push(uint32_t kind, nlohmann::json data);

    struct PollResult
    {
        std::vector<nlohmann::json> events; // {seq, kind, ...data}
        uint64_t next = 0;                  // pass as `since` next time
        uint64_t missed = 0;                // events that fell out of the queue unread
    };
    // Events after `since` (0 = all still held), at most `max`.
    PollResult Poll(uint64_t since, size_t max) const;

    uint64_t LastSeq() const { return m_nextSeq - 1; }
    void Clear() { m_events.clear(); }

private:
    struct Event
    {
        uint64_t seq;
        uint32_t kind;
        nlohmann::json data;
    };
    size_t m_capacity;
    std::deque<Event> m_events;
    uint64_t m_nextSeq = 1;
    uint32_t m_kinds = 0;
    uint32_t m_frameEvery = 1;
    bool m_frameDigest = false;
};

// ---- digests -------------------------------------------------------------------------------

// "1.118.0+2b0ed42" is at least 1.118. False for anything that does not parse.
bool CoreVersionAtLeast(const std::string& version, int major, int minor);

// FNV-1a 64 over a rectangle of an RGBA picture (4 bytes a pixel, rows top first), with the
// rectangle's size folded in first. The rectangle must lie inside the picture.
uint64_t HashRgbaRegion(const uint8_t* rgba, int width, int height, int x, int y, int w, int h);

} // namespace adm::core
