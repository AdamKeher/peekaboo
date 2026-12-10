#include "CheckpointProfile.h"

#include <algorithm>
#include <cmath>

namespace adm::core {

void CheckpointStat::Add(uint64_t value)
{
    if (count == 0) {
        min = value;
        max = value;
    } else {
        min = std::min(min, value);
        max = std::max(max, value);
    }
    ++count;
    last = value;
    sum += value;
}

void CheckpointProfile::OnEvent(const GuestDebugEvent& event)
{
    if (event.index < 0 || event.index >= kSlots)
        return;
    switch (event.type) {
        case GuestDebugEventType::Checkpoint: {
            const int index = event.index;
            if (m_active >= 0 && index != 0 && event.cycle >= m_activeCycle)
                m_live[static_cast<size_t>(m_active)].cycles.Add(event.cycle - m_activeCycle);
            if (index == 0 && m_active >= 0) {
                m_published = m_live;
                m_hasPublished = true;
                ++m_loops;
            }
            CheckpointEntry& entry = m_live[static_cast<size_t>(index)];
            entry.seen = true;
            entry.line.Add(static_cast<uint64_t>(std::max(event.vpos, 0)));
            m_active = index;
            m_activeCycle = event.cycle;
            break;
        }
        case GuestDebugEventType::Counter: {
            CounterEntry& counter = m_counters[static_cast<size_t>(event.index)];
            if (counter.writes == 0) {
                counter.min = event.value;
                counter.max = event.value;
            } else {
                counter.min = std::min(counter.min, event.value);
                counter.max = std::max(counter.max, event.value);
            }
            counter.seen = true;
            counter.value = event.value;
            ++counter.writes;
            break;
        }
        default:
            return;
    }
    ++m_events;
    ++m_generation;
}

void CheckpointProfile::SetName(bool counter, int index, std::string name)
{
    if (index < 0 || index >= kSlots)
        return;
    if (counter) {
        m_counters[static_cast<size_t>(index)].name = std::move(name);
    } else {
        // The name belongs to the slot, whichever table is showing.
        m_published[static_cast<size_t>(index)].name = name;
        m_live[static_cast<size_t>(index)].name = std::move(name);
    }
    ++m_generation;
}

void CheckpointProfile::Reset()
{
    // Names stay: a program sets them once at startup, and a reset is for the numbers.
    for (auto& e : m_live)
        e = CheckpointEntry{e.name};
    for (auto& e : m_published)
        e = CheckpointEntry{e.name};
    for (auto& c : m_counters)
        c = CounterEntry{c.name};
    m_hasPublished = false;
    m_active = -1;
    m_activeCycle = 0;
    m_loops = 0;
    m_events = 0;
    ++m_generation;
}

std::string CheckpointLabel(const CheckpointEntry& entry, int index)
{
    return entry.name.empty() ? "checkpoint " + std::to_string(index) : entry.name;
}

std::string CounterLabel(const CounterEntry& entry, int index)
{
    return entry.name.empty() ? "counter " + std::to_string(index) : entry.name;
}

nlohmann::json CheckpointProfileToJson(const CheckpointProfile& profile)
{
    auto lines = [](uint64_t cycles) {
        return std::round(static_cast<double>(cycles) / CheckpointProfile::kCckPerLine * 10.0) /
               10.0;
    };
    nlohmann::json checkpoints = nlohmann::json::array();
    const auto& table = profile.Checkpoints();
    for (int i = 0; i < CheckpointProfile::kSlots; ++i) {
        const CheckpointEntry& e = table[static_cast<size_t>(i)];
        if (!e.seen)
            continue;
        nlohmann::json row;
        row["index"] = i;
        row["name"] = CheckpointLabel(e, i);
        row["count"] = e.cycles.count;
        if (e.cycles.count) {
            row["cycles"] = {{"last", e.cycles.last},
                             {"avg", e.cycles.Average()},
                             {"min", e.cycles.min},
                             {"max", e.cycles.max}};
            row["lines"] = {{"last", lines(e.cycles.last)},
                            {"avg", lines(e.cycles.Average())},
                            {"min", lines(e.cycles.min)},
                            {"max", lines(e.cycles.max)}};
        } else {
            row["cycles"] = nullptr;
            row["lines"] = nullptr;
        }
        row["writtenOnLine"] = {{"last", e.line.last},
                                {"avg", e.line.Average()},
                                {"min", e.line.min},
                                {"max", e.line.max}};
        checkpoints.push_back(std::move(row));
    }
    nlohmann::json counters = nlohmann::json::array();
    const auto& ctable = profile.Counters();
    for (int i = 0; i < CheckpointProfile::kSlots; ++i) {
        const CounterEntry& c = ctable[static_cast<size_t>(i)];
        if (!c.seen)
            continue;
        counters.push_back({{"index", i},
                            {"name", CounterLabel(c, i)},
                            {"value", c.value},
                            {"min", c.min},
                            {"max", c.max},
                            {"writes", c.writes}});
    }
    return {{"loops", profile.Loops()},
            {"published", profile.Published()},
            {"events", profile.Events()},
            {"cyclesUnit", "colour clocks (CCK); a 68000 at 7 MHz runs 2 CPU cycles per CCK"},
            {"checkpoints", std::move(checkpoints)},
            {"counters", std::move(counters)}};
}

} // namespace adm::core
