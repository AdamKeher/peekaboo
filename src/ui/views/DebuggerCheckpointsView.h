#pragma once

#include <functional>

#include "../../core/CheckpointProfile.h"
#include "../../core/FrameTiming.h"

namespace adm::ui {

struct AddressActionContext;

/**
 * @brief The Checkpoints window: ENGINE9000's checkpoint profiler.
 *
 * The program marks the phases of its loop by writing checkpoint numbers to $FC0020 (0 at
 * the top of the loop) and values to its counters at $FC0300. The list shows each phase's
 * time in the chosen unit - colour clocks, scanlines spanned, or the scanline it starts on -
 * with its share of the loop; the highlighted phase's every measure is under it, then the
 * counters. The numbers come from whole loops once the program has written checkpoint 0.
 *
 * Under them, frame timing with wait accounting (core 1.111.0): each phase's time per
 * presented frame and what it spent waiting on the blitter, and the instructions that
 * polled for it.
 *
 * Owns only its view state: DebuggerView owns the profile and feeds it in before Draw().
 */
class DebuggerCheckpointsView
{
public:
    void Draw(const core::CheckpointProfile& profile, const core::FrameTimingHooks* frameTiming);
    void SetAddressContext(const AddressActionContext* ctx) { m_addrCtx = ctx; }

    bool* GetOpenPtr() { return &m_open; }
    bool IsOpen() const { return m_open; }
    void Open() { m_open = true; }

    std::function<void()> onReset;
    // The raster overlay's checkpoints layer: whether it shows, and turning it (and the
    // overlay) on or off.
    std::function<bool()> isOnPicture;
    std::function<void(bool)> setOnPicture;

private:
    enum class Unit { Cycles, Lines, Scanline };

    void DrawDetails(const core::CheckpointEntry& entry, int index, uint64_t timedCycles,
                     uint64_t loops);
    void DrawCounters(const core::CheckpointProfile& profile);
    void DrawFrameTiming(const core::FrameTimingHooks* ft);

    bool m_open = false;
    Unit m_unit = Unit::Cycles;
    int m_selected = -1;
    const AddressActionContext* m_addrCtx = nullptr;
};

} // namespace adm::ui
