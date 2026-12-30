#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <utility>

namespace adm::core {

// What the last new machine was (Machine::LastNewMachine), for whoever hears OnNewMachine.
struct NewMachine
{
    // The core image the machine runs in (AmigaEmulator::GetCoreImageGeneration).
    uint64_t coreImageGeneration = 0;
    // The core's library image was dropped and made again since the machine before - on the fork
    // every start, hard reset, disk load and model change: nothing anyone had set in the core
    // (stops, captures, taps) is there now, and its frame counter started again at 0. False for
    // a warm reset, which keeps the image.
    bool coreImageReplaced = false;
};

// What a core::Machine tells whoever is listening (Machine::Listen). Every method has an empty
// default: a listener overrides what it serves. Called on the main thread, listeners in the
// order they registered.
//
// Kept apart from Machine.h so that a class can be a listener without its header pulling in
// the emulator.
class MachineListener
{
public:
    virtual ~MachineListener() = default;

    // A new machine exists: one was started, or the running one was reset, or the machine found
    // its core image replaced with no start of its own (Machine::BeginHostFrame). The one hook for
    // whatever holds state of the machine's; Machine::LastNewMachine says whether the core image
    // went with it. The machine has re-armed its breakpoints and dropped its DOS breakpoints by
    // then.
    virtual void OnNewMachine() {}
    // The machine is about to run under its own steam: resume, any step, run-until.
    virtual void OnWillRun() {}
    // The machine has just been paused, by any route.
    virtual void OnPaused() {}
    // After every batch of frames a host frame's Step() ran.
    virtual void OnAdvanced() {}
    // After any run of the core - a Step() that advanced, a frame or instruction step - with
    // that run's debug data still in the emulator.
    virtual void OnMachineRan() {}
    // Every whole emulated frame, at its boundary: one host frame can run a batch of them, and
    // turbo many.
    virtual void OnFrameComplete(uint64_t /*frame*/) {}
    // The machine stopped by itself: a breakpoint, or a run-until-frame target. The breakpoint
    // model has counted the hit (and removed a one-shot) by then.
    virtual void OnDebugBreak() {}
    // A DOS breakpoint or a catch (CATCHALERT / CATCHTASK) is stopping the machine: the line to
    // report it with. Sent from the break filter, before the stop itself is reported.
    virtual void OnDosBreak(const std::string& /*banner*/) {}
    // The machine's own break filter swallowed a stop (a log-mode watchpoint, an ignored
    // access, a catch's AddTask stop, a DOS breakpoint whose predicate did not match) and the
    // machine runs on.
    virtual void OnBreakSwallowed() {}
    // A saved state has been put under the machine (Machine::LoadState): memory, CPU and chipset
    // are all different, with no frames having run in between. Whatever was driving the machine
    // from a record of its own - the frame timeline replaying - lets go here. The machine has
    // asked its breakpoints to be re-read by then. A restore that was refused, or that the core
    // rejected, is not reported.
    virtual void OnStateRestored() {}
};

// What Machine::Listen and its Add... registrations return: destroying it (or Reset()) takes
// the listener, filter, guard or caveat off the machine again. Move-only. It may outlive the
// machine, and then does nothing.
class Subscription
{
public:
    Subscription() = default;
    explicit Subscription(std::function<void()> cancel) : m_cancel(std::move(cancel)) {}
    Subscription(Subscription&& other) noexcept : m_cancel(std::move(other.m_cancel))
    {
        other.m_cancel = nullptr;
    }
    Subscription& operator=(Subscription&& other) noexcept
    {
        if (this != &other) {
            Reset();
            m_cancel = std::move(other.m_cancel);
            other.m_cancel = nullptr;
        }
        return *this;
    }
    Subscription(const Subscription&) = delete;
    Subscription& operator=(const Subscription&) = delete;
    ~Subscription() { Reset(); }

    void Reset()
    {
        if (m_cancel) {
            auto cancel = std::move(m_cancel);
            m_cancel = nullptr;
            cancel();
        }
    }
    explicit operator bool() const { return static_cast<bool>(m_cancel); }

private:
    std::function<void()> m_cancel;
};

} // namespace adm::core
