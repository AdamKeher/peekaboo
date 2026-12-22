#include "ReverseSession.h"
#include "CoreWords.h"

#include "AmigaEmulator.h"
#include "FrameTimeline.h"

namespace adm::core {

void ReverseSession::Init(std::function<AmigaEmulator*()> emulator, FrameTimeline* timeline,
                          std::function<std::vector<uint32_t>()> pcBreakpoints)
{
    m_emulator = std::move(emulator);
    m_timeline = timeline;
    m_pcBreakpoints = std::move(pcBreakpoints);
}

bool ReverseSession::Supported() const
{
    auto* emu = Emu();
    return emu && emu->HasReverse() && emu->IsReverseSupported();
}

bool ReverseSession::Available(std::string& why) const
{
    auto* emu = Emu();
    if (!emu || !emu->IsGameLoaded()) {
        why = "the emulator is not running";
        return false;
    }
    if (!emu->HasReverse()) {
        why = "this core cannot run backwards";
        return false;
    }
    if (!emu->IsReverseSupported()) {
        why = emu->ReverseRefusal();
        if (why.empty())
            why = "reverse execution is not available on this machine's CPU";
        return false;
    }
    uint64_t oldest = 0;
    if (!m_timeline || !m_timeline->OldestPosition(oldest)) {
        why = "no frame history to replay from yet: turn on Debug > Frame History > Record "
              "frames with a debugger window open (over MCP: get_frame_history record:true), "
              "then let the machine run";
        return false;
    }
    return true;
}

bool ReverseSession::Prepare(std::string& outError)
{
    if (!Available(outError))
        return false;
    // Reverse execution drives the machine itself, restoring states and replaying frames. Two
    // things steering the same machine is one too many, so the timeline transport lets go first.
    m_timeline->ReleaseMachine();
    m_timeline->CaptureLiveInput();

    if (!m_timeTravelReady) {
        TimeTravel::Deps d;
        d.position = [this] { return Emu() ? Emu()->GetReversePosition() : 0; };
        d.restoreBefore = [this](uint64_t target, uint64_t& landed, std::string& err) {
            err = m_timeline->RestoreForPosition(target, landed);
            return err.empty();
        };
        d.runToward = [this](uint64_t target, std::string& err) {
            return m_timeline->ReplayTowardPosition(target, err);
        };
        d.currentPc = [this]() -> uint32_t {
            AmigaEmulator::CpuState cpu{};
            return Emu() && Emu()->GetCpuState(cpu) ? cpu.pc : 0u;
        };
        d.recordedPc = [this](uint64_t pos, uint32_t& pc) {
            return Emu() && Emu()->GetRecordedPc(pos, pc);
        };
        d.findPc = [this](uint64_t from, uint64_t lo, const std::vector<uint32_t>& pcs,
                          uint64_t& found, uint64_t& covered) {
            covered = from;
            return Emu() && Emu()->FindRecordedPc(from, lo, pcs, found, covered);
        };
        d.oldestPosition = [this](uint64_t& oldest) { return m_timeline->OldestPosition(oldest); };
        d.setQuiet = [this](bool quiet) {
            if (auto* emu = Emu())
                emu->SetReverseQuiet(quiet);
        };
        d.setWriteWatch = [this](uint32_t lo, uint32_t hi) {
            if (auto* emu = Emu())
                emu->SetWriteWatch(lo, hi);
        };
        d.takeWrites = [this] { return Emu() ? Emu()->TakeWrites() : std::vector<WriteRecord>{}; };
        m_timeTravel.SetDeps(std::move(d));
        m_timeTravelReady = true;
    }
    return true;
}

uint64_t ReverseSession::Position() const
{
    auto* emu = Emu();
    return emu ? emu->GetReversePosition() : 0;
}

bool ReverseSession::Step(uint32_t count, std::string& outError)
{
    if (!Prepare(outError))
        return false;
    return m_timeTravel.StepBack(count, outError);
}

bool ReverseSession::Continue(const std::vector<uint32_t>& addresses, std::string& outError)
{
    if (!Prepare(outError))
        return false;
    return m_timeTravel.ReverseContinue(addresses, outError);
}

bool ReverseSession::Continue(std::string& outError)
{
    return Continue(EnabledPcBreakpoints(), outError);
}

bool ReverseSession::LastWriter(uint32_t addr, uint32_t size, bool seek,
                                TimeTravel::WriterResult& out, std::string& outError)
{
    if (!Prepare(outError))
        return false;
    return m_timeTravel.LastWriter(addr, size, seek, out, outError);
}

ReverseHooks MakeReverseHooks(ReverseSession* session)
{
    ReverseHooks h;
    h.available = [session](std::string& why) { return session->Available(why); };
    h.step = [session](uint32_t count) {
        std::string err;
        if (session->Step(count, err))
            return std::string();
        return err.empty() ? std::string("the step back failed") : err;
    };
    h.continueBack = [session]() {
        std::string err;
        if (session->Continue(err))
            return std::string();
        return err.empty() ? std::string("the run back failed") : err;
    };
    h.lastWriter = [session](uint32_t addr, uint32_t size, bool seek,
                             TimeTravel::WriterResult& out) {
        std::string err;
        if (session->LastWriter(addr, size, seek, out, err))
            return std::string();
        return err.empty() ? std::string("the search failed") : err;
    };
    h.position = [session]() { return session->Position(); };
    h.lastVerified = [session]() { return session->LastSeekVerified(); };
    return h;
}

} // namespace adm::core
