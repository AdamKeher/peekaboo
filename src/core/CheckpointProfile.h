#pragma once

#include <array>
#include <cstdint>
#include <string>

#include <nlohmann/json.hpp>

#include "GuestDebug.h"

namespace adm::core {

/// Count, last, sum, minimum and maximum of one measure.
struct CheckpointStat
{
    uint64_t count = 0;
    uint64_t last = 0;
    uint64_t sum = 0;
    uint64_t min = 0;
    uint64_t max = 0;

    void Add(uint64_t value);
    uint64_t Average() const { return count ? sum / count : 0; }
};

struct CheckpointEntry
{
    std::string name; // from the program's name register, or empty
    bool seen = false;
    // Colour clocks from this checkpoint's write to the next checkpoint written (not 0).
    CheckpointStat cycles;
    // The scanline (vpos) the checkpoint was written on.
    CheckpointStat line;
};

struct CounterEntry
{
    std::string name;
    bool seen = false;
    uint32_t value = 0; // the last value written
    uint32_t min = 0;
    uint32_t max = 0;
    uint64_t writes = 0;
};

/**
 * @brief ENGINE9000's checkpoint profiler, fed from the guest debug event stream.
 *
 * A program writes a checkpoint index (0-63) to $FC0020 as it passes each point of its loop.
 * Writing one closes the checkpoint written before it: that one is credited the colour
 * clocks since it was written, so a checkpoint's time is the phase that starts there.
 * Checkpoint 0 is the top of the loop: writing it closes nothing (the last phase of a loop
 * would otherwise include the wait for the next frame) and publishes the table, so what is
 * shown comes from whole loops. Every write also records the scanline it happened on.
 *
 * Counters ($FC0300 + index*4) keep the last value written, with its range. Names are
 * pointers to strings written to $FC0100 + index*4 (checkpoints) and $FC0200 (counters).
 */
class CheckpointProfile
{
public:
    static constexpr int kSlots = kGuestDebugSlots;
    // Colour clocks a scanline: 227 on PAL and NTSC alike (NTSC alternates 227 and 228).
    static constexpr double kCckPerLine = 227.0;

    void OnEvent(const GuestDebugEvent& event);
    void SetName(bool counter, int index, std::string name);
    void Reset();

    /// What to show: the table as of the last checkpoint 0, or the live one until there is one.
    const std::array<CheckpointEntry, kSlots>& Checkpoints() const
    {
        return m_hasPublished ? m_published : m_live;
    }
    const std::array<CounterEntry, kSlots>& Counters() const { return m_counters; }
    bool Published() const { return m_hasPublished; }
    /// How many loops (checkpoint 0 after another checkpoint) were seen.
    uint64_t Loops() const { return m_loops; }
    /// Checkpoint and counter events taken since the last reset.
    uint64_t Events() const { return m_events; }
    bool Empty() const { return m_events == 0; }
    /// Changes whenever the table does.
    uint64_t Generation() const { return m_generation; }

private:
    std::array<CheckpointEntry, kSlots> m_live{};
    std::array<CheckpointEntry, kSlots> m_published{};
    std::array<CounterEntry, kSlots> m_counters{};
    bool m_hasPublished = false;
    int m_active = -1;
    uint64_t m_activeCycle = 0;
    uint64_t m_loops = 0;
    uint64_t m_events = 0;
    uint64_t m_generation = 0;
};

/// The default label of a slot without a name: "checkpoint 3", "counter 0".
std::string CheckpointLabel(const CheckpointEntry& entry, int index);
std::string CounterLabel(const CounterEntry& entry, int index);

/// The checkpoints and counters seen, for get_checkpoints: cycles in colour clocks, lines
/// (cycles / 227) and the scanline each was written on; counters with their range.
nlohmann::json CheckpointProfileToJson(const CheckpointProfile& profile);

} // namespace adm::core
