#include "TimeTravel.h"

#include <fmt/format.h>

namespace adm::core {

namespace {

// Replaying history must not trip a breakpoint, log a watchpoint or trace an instruction a
// second time; quiet for exactly as long as an operation drives the machine.
class QuietScope
{
public:
    explicit QuietScope(const std::function<void(bool)>& set) : m_set(set)
    {
        if (m_set)
            m_set(true);
    }
    ~QuietScope()
    {
        if (m_set)
            m_set(false);
    }
    QuietScope(const QuietScope&) = delete;
    QuietScope& operator=(const QuietScope&) = delete;

private:
    const std::function<void(bool)>& m_set;
};

} // namespace

const char* WriteSourceName(uint8_t source)
{
    switch (static_cast<WriteSource>(source)) {
        case WriteSource::Cpu:
            return "CPU";
        case WriteSource::Blitter:
            return "blitter";
        case WriteSource::Disk:
            return "disk";
        case WriteSource::Exception:
            return "exception entry";
    }
    return "?";
}

const char* WriteSourceKey(uint8_t source)
{
    switch (static_cast<WriteSource>(source)) {
        case WriteSource::Cpu:
            return "cpu";
        case WriteSource::Blitter:
            return "blitter";
        case WriteSource::Disk:
            return "disk";
        case WriteSource::Exception:
            return "exception";
    }
    return "unknown";
}

bool TimeTravel::Ready(std::string& error) const
{
    if (!m_deps.position || !m_deps.restoreBefore || !m_deps.runToward || !m_deps.currentPc) {
        error = "reverse execution is not available";
        return false;
    }
    return true;
}

bool TimeTravel::RunTo(uint64_t target, uint32_t maxFrames, uint32_t& frames, std::string& error)
{
    for (;;) {
        const int r = m_deps.runToward(target, error);
        ++frames;
        if (r < 0)
            return false;
        if (r > 0)
            return true;
        if (m_deps.position() > target) {
            error = fmt::format("the replay ran past instruction {} without stopping", target);
            return false;
        }
        if (frames >= maxFrames) {
            error =
                fmt::format("instruction {} was not reached in {} replayed frames", target, frames);
            return false;
        }
    }
}

bool TimeTravel::SeekQuiet(uint64_t target, std::string& error)
{
    m_lastVerified = false;
    if (m_deps.position() == target) {
        m_lastVerified = true;
        return true;
    }
    uint64_t landed = 0;
    if (!m_deps.restoreBefore(target, landed, error))
        return false;
    // Always at least one run, even when the restore point is the target: the core applies a
    // restored state inside its next run, so until one happens the machine is not there yet.
    uint32_t frames = 0;
    if (!RunTo(target, m_maxReplayFrames, frames, error))
        return false;

    const uint64_t now = m_deps.position();
    if (now != target) {
        error = fmt::format("the replay stopped at instruction {}, not {}", now, target);
        return false;
    }
    uint32_t want = 0;
    if (m_deps.recordedPc && m_deps.recordedPc(target, want)) {
        const uint32_t pc = m_deps.currentPc();
        if (pc != want) {
            error = fmt::format("the replay diverged from history: instruction {} is at ${:06X} "
                                "now, but the machine was at ${:06X} there",
                                target, pc, want);
            return false;
        }
        m_lastVerified = true;
    }
    return true;
}

bool TimeTravel::SeekTo(uint64_t target, std::string& error)
{
    if (!Ready(error))
        return false;
    QuietScope quiet(m_deps.setQuiet);
    return SeekQuiet(target, error);
}

bool TimeTravel::StepBack(uint32_t count, std::string& error)
{
    if (!Ready(error))
        return false;
    const uint64_t pos = m_deps.position();
    if (count == 0)
        return true;
    if (count > pos) {
        error = fmt::format("there are only {} instructions behind this point", pos);
        return false;
    }
    return SeekTo(pos - count, error);
}

bool TimeTravel::ReverseContinue(const std::vector<uint32_t>& pcs, std::string& error)
{
    if (!Ready(error))
        return false;
    if (pcs.empty()) {
        error = "no breakpoints are set to run back to";
        return false;
    }
    if (!m_deps.findPc || !m_deps.oldestPosition) {
        error = "reverse execution is not available";
        return false;
    }
    const uint64_t from = m_deps.position();
    uint64_t oldest = 0;
    if (!m_deps.oldestPosition(oldest) || oldest >= from) {
        error = "there is no recorded history behind this point";
        return false;
    }
    uint64_t found = 0, covered = from;
    if (!m_deps.findPc(from, oldest, pcs, found, covered)) {
        if (covered > oldest) {
            error = fmt::format("no breakpoint was reached in the last {} instructions - as far "
                                "back as the PC ring reaches",
                                from - covered);
        } else {
            error = fmt::format("no breakpoint was reached in the {} instructions of recorded "
                                "history",
                                from - oldest);
        }
        return false;
    }
    return SeekTo(found, error);
}

bool TimeTravel::LastWriter(uint32_t addr, uint32_t size, bool seek, WriterResult& out,
                            std::string& error)
{
    out = {};
    if (!Ready(error))
        return false;
    if (!m_deps.setWriteWatch || !m_deps.takeWrites) {
        error = "this core cannot log writes";
        return false;
    }
    if (size == 0)
        size = 1;
    QuietScope quiet(m_deps.setQuiet);
    out.from = m_deps.position();
    out.searchedTo = out.from;

    // Newest interval first: [restore point before `end`, end), then the one before that, so
    // a recent write is found after one replayed frame and the cost grows only with its age.
    std::string failure;
    uint64_t end = out.from;
    while (end > 0 && out.frames < m_maxSearchFrames) {
        uint64_t landed = 0;
        std::string why;
        if (!m_deps.restoreBefore(end - 1, landed, why))
            break; // history goes no further back
        m_deps.setWriteWatch(addr, addr + size);
        uint32_t frames = 0;
        if (!RunTo(end, m_maxReplayFrames, frames, why)) {
            failure = why;
            break;
        }
        out.frames += frames;
        out.searchedTo = landed;
        // Everything logged happened in this replay, after the restore and before `end`.
        const std::vector<WriteRecord> writes = m_deps.takeWrites();
        for (auto it = writes.rbegin(); it != writes.rend(); ++it) {
            if (it->pos < end) {
                out.write = *it;
                out.found = true;
                break;
            }
        }
        if (out.found)
            break;
        end = landed;
    }
    m_deps.setWriteWatch(0, 0);

    // Leave the machine where asked: before the writer, or back where it started.
    const uint64_t dest = out.found && seek ? out.write.pos : out.from;
    std::string back;
    if (!SeekQuiet(dest, back)) {
        error = failure.empty() ? back : failure + "; " + back;
        error = "the search could not put the machine back: " + error;
        return false;
    }
    out.moved = out.found && seek;
    if (!failure.empty()) {
        error = failure;
        return false;
    }
    return true;
}

} // namespace adm::core
