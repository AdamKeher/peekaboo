#include "Catches.h"

#include <algorithm>
#include <cctype>

#include <fmt/format.h>

#include "AmigaEmulator.h"
#include "BreakpointModel.h"
#include "EmulatorMemoryAccess.h"
#include "GuruDecode.h"

namespace adm::core {

namespace {

bool EqualsNoCase(const std::string& a, const std::string& b)
{
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) {
               return std::tolower(static_cast<unsigned char>(x)) ==
                      std::tolower(static_cast<unsigned char>(y));
           });
}

std::string TaskName(const exec::Readers& r, uint32_t task)
{
    return exec::ReadCString(r, r.Long(task + Catches::kLnName));
}

} // namespace

void Catches::Bind(EmulatorFn emulator, BreakpointModel* bps)
{
    m_emulator = std::move(emulator);
    m_bps = bps;
}

uint32_t Catches::ResolveJumpSlot(const exec::Readers& r, uint32_t slot)
{
    if (r.Word(slot) == 0x4EF9) // JMP abs.l
        return r.Long(slot + 2);
    return slot;
}

std::string Catches::CatchAlert(bool on)
{
    if (!on) {
        if (m_alertStop && m_bps)
            m_bps->RemoveOwnedStop(m_alertStop);
        m_alertStop = 0;
        m_alertPc = 0;
        return {};
    }
    if (m_alertPc)
        return {};
    auto* emu = Emu();
    if (!emu || !m_bps)
        return "no machine";
    const auto r = MakeEmulatorExecReaders(emu);
    const auto execBase = exec::ExecBase(r);
    if (!execBase)
        return "no ExecBase yet: boot the OS first";
    const uint32_t pc = ResolveJumpSlot(r, *execBase - static_cast<uint32_t>(-kLvoAlert));
    const int stop = m_bps->AddOwnedBreakpoint(pc, "CATCHALERT");
    if (!stop)
        return fmt::format("could not set a breakpoint at ${:08X}: {}", pc, m_bps->LastAddError());
    m_alertStop = stop;
    m_alertPc = pc;
    m_alertHits = 0;
    return {};
}

std::string Catches::EnsureAddTaskBreakpoint(const exec::Readers& r, uint32_t execBase)
{
    if (m_addTaskPc)
        return {};
    const uint32_t pc = ResolveJumpSlot(r, execBase - static_cast<uint32_t>(-kLvoAddTask));
    const int stop = m_bps->AddOwnedBreakpoint(pc, "CATCHTASK");
    if (!stop)
        return fmt::format("could not set a breakpoint on AddTask at ${:08X}: {}", pc,
                           m_bps->LastAddError());
    m_addTaskStop = stop;
    m_addTaskPc = pc;
    return {};
}

void Catches::DropAddTaskBreakpoint()
{
    if (m_addTaskStop && m_bps)
        m_bps->RemoveOwnedStop(m_addTaskStop);
    m_addTaskStop = 0;
    m_addTaskPc = 0;
}

std::string Catches::ArmTaskWatch(TaskCatch& c)
{
    if (!m_bps || !m_execBase || !c.task)
        return "no task";
    WatchpointSpec spec;
    spec.addr = m_execBase + kThisTaskOffset + 2;
    spec.len = 2;
    spec.write = true;
    spec.source = "CPU";
    spec.valueEnabled = true;
    spec.value = c.task & 0xFFFFu;
    std::string err;
    // Two catches on tasks that share a low word share one watch.
    for (const auto& o : m_tasks)
        if (&o != &c && o.watch != 0 && (o.task & 0xFFFFu) == (c.task & 0xFFFFu)) {
            c.watch = o.watch;
            return {};
        }
    const int watch = m_bps->AddOwnedWatchpoint(spec, "CATCHTASK", err);
    if (!watch)
        return err.empty() ? "could not set the ThisTask watch" : err;
    c.watch = watch;
    return {};
}

void Catches::DisarmTaskWatch(TaskCatch& c)
{
    if (c.watch == 0)
        return;
    const bool shared = std::any_of(m_tasks.begin(), m_tasks.end(), [&](const TaskCatch& o) {
        return &o != &c && o.watch == c.watch;
    });
    if (!shared && m_bps)
        m_bps->RemoveOwnedStop(c.watch);
    c.watch = 0;
}

std::string Catches::CatchTask(const std::string& name, int* outId)
{
    if (name.empty())
        return "a task name is needed";
    auto* emu = Emu();
    if (!emu || !m_bps)
        return "no machine";
    for (const auto& c : m_tasks)
        if (EqualsNoCase(c.name, name))
            return "already catching \"" + c.name + "\"";
    const auto r = MakeEmulatorExecReaders(emu);
    const auto execBase = exec::ExecBase(r);
    if (!execBase)
        return "no ExecBase yet: boot the OS first";
    if (m_execBase != *execBase) {
        for (auto& c : m_tasks)
            DisarmTaskWatch(c);
        m_execBase = *execBase;
    }
    // AddTask stays caught while any catch exists, so a task that ends and is started again
    // is followed to its new address.
    if (auto err = EnsureAddTaskBreakpoint(r, *execBase); !err.empty())
        return err;

    TaskCatch c;
    c.id = m_nextId++;
    c.name = name;
    for (const auto& t : exec::ListTasks(r, *execBase))
        if (EqualsNoCase(t.name, name)) {
            c.task = t.node;
            break;
        }
    m_tasks.push_back(c);
    if (m_tasks.back().task) {
        if (auto err = ArmTaskWatch(m_tasks.back()); !err.empty()) {
            m_tasks.pop_back();
            if (m_tasks.empty())
                DropAddTaskBreakpoint();
            return err;
        }
    }
    if (outId)
        *outId = c.id;
    return {};
}

bool Catches::RemoveTask(int id)
{
    auto it = std::find_if(m_tasks.begin(), m_tasks.end(),
                           [id](const TaskCatch& c) { return c.id == id; });
    if (it == m_tasks.end())
        return false;
    DisarmTaskWatch(*it);
    m_tasks.erase(it);
    if (m_tasks.empty())
        DropAddTaskBreakpoint();
    return true;
}

void Catches::ClearTasks()
{
    for (auto& c : m_tasks)
        DisarmTaskWatch(c);
    m_tasks.clear();
    DropAddTaskBreakpoint();
}

void Catches::OnEmulatorReset()
{
    for (auto& c : m_tasks) {
        DisarmTaskWatch(c);
        c.task = 0;
    }
    m_execBase = 0;
}

Catches::Outcome Catches::OnBreak()
{
    Outcome o;
    if (Empty())
        return o;
    auto* emu = Emu();
    if (!emu)
        return o;
    adm::AmigaEmulator::CpuState cpu{};
    if (!emu->GetCpuState(cpu))
        return o;

    if (m_alertPc && cpu.pc == m_alertPc) {
        ++m_alertHits;
        o.ours = true;
        o.banner = fmt::format("*** Guru Meditation {} - A5 ${:08X} ***",
                               guru::Decode(cpu.d[7]).Summary(), cpu.a[5]);
        m_lastBanner = o.banner;
        return o;
    }

    const auto r = MakeEmulatorExecReaders(emu);
    if (m_addTaskPc && cpu.pc == m_addTaskPc) {
        // A task being added: if it is one being waited for, watch for it now. AddTask itself
        // is never the stop - unless the user has a breakpoint of their own there: then it is
        // theirs, and shown.
        const uint32_t task = cpu.a[1];
        const std::string name = TaskName(r, task);
        if (!m_execBase)
            if (auto eb = exec::ExecBase(r))
                m_execBase = *eb;
        for (auto& c : m_tasks)
            if (EqualsNoCase(c.name, name)) {
                DisarmTaskWatch(c);
                c.task = task;
                ArmTaskWatch(c);
            }
        if (m_bps && m_bps->UserBreakpointAt(cpu.pc))
            return o;
        o.ours = true;
        o.resume = true;
        return o;
    }

    adm::AmigaEmulator::MemwatchHit wh;
    const uint32_t thisTask = m_execBase + kThisTaskOffset;
    if (m_execBase && emu->GetLastMemwatchHit(wh) && wh.addr >= thisTask &&
        wh.addr < thisTask + 4) {
        const bool watching = std::any_of(m_tasks.begin(), m_tasks.end(),
                                          [](const TaskCatch& c) { return c.watch != 0; });
        if (!watching)
            return o;
        o.ours = true;
        const uint32_t current = r.Long(thisTask);
        for (auto& c : m_tasks) {
            if (c.watch == 0 || c.task != current)
                continue;
            if (!EqualsNoCase(TaskName(r, current), c.name)) {
                // The task ended and something else now lives at its address.
                DisarmTaskWatch(c);
                c.task = 0;
                continue;
            }
            ++c.switches;
            o.banner = fmt::format("*** Task \"{}\" (${:08X}) switched in - OUTROM runs on into "
                                   "its code ***",
                                   c.name, current);
            m_lastBanner = o.banner;
            return o;
        }
        // Another task whose address shares the low word: run on, unless a watchpoint of the
        // user's covers the write too - then the stop is theirs.
        if (m_bps && m_bps->UserWatchCovers(wh.addr, wh.size, wh.rwi)) {
            o.ours = false;
            return o;
        }
        o.resume = true;
    }
    return o;
}

} // namespace adm::core
