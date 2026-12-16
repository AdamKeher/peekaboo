#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <utility>

namespace adm::core {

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

    // A new machine exists: one was started, or the running one was reset. The machine has
    // re-armed its breakpoints and dropped its DOS breakpoints by then.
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
    // A DOS breakpoint is stopping the machine: the line to report it with. Sent from the
    // break filter, before the stop itself is reported.
    virtual void OnDosBreak(const std::string& /*banner*/) {}
    // The machine's own break filter swallowed a stop (a log-mode watchpoint, an ignored
    // access, a DOS breakpoint whose predicate did not match) and the machine runs on.
    virtual void OnBreakSwallowed() {}
    // A saved state has passed its checks and is about to be put under the machine
    // (Machine::LoadState). Whatever is driving the machine from a record of its own - the
    // frame timeline replaying - lets go here, before the restore: its hand-back would otherwise
    // land on top of the restored state the next time the machine ran.
    virtual void OnWillRestoreState() {}
    // The machine is now the saved one: memory, CPU and chipset are all different, with no
    // frames having run in between. The machine has asked its breakpoints to be re-read by then.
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
