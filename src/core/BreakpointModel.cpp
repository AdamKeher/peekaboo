#include "BreakpointModel.h"

#include <fmt/format.h>
#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <map>
#include <nlohmann/json.hpp>
#include <set>
#include <sstream>

#include "AmigaEmulator.h"
#include "BreakpointCommand.h"
#include "HexUtil.h"
#include "MachineRunControl.h"
#include "MemwatchSource.h"

namespace adm::core {

bool BreakpointModel::IsMachineRunning() const { return m_run && m_run->IsRunning(); }

adm::AmigaEmulator* BreakpointModel::Emu() const { return m_run ? m_run->Emulator() : nullptr; }

void BreakpointModel::Tick()
{
    const bool emuRunning = IsMachineRunning();
    // Every host frame, so hit counts and maxHits keep up with the core's log ring.
    if (emuRunning)
        PullMemwatchLog();

    // Track running-state transitions every frame, so that a stop -> restart cycle is detected
    // whatever the window (if any) is doing.
    if (!emuRunning) {
        m_wasRunning = false;
    } else if (!m_wasRunning) {
        // The emulator just started (or restarted). Re-inject any breakpoints we were tracking
        // so they are present in the fresh core instance.
        m_wasRunning = true;
        if (!m_entries.empty())
            ReinjectionToCore();
    }

    // Refresh from the core if flagged, so that every reader (the disassembly gutter, MCP)
    // always sees up-to-date state.
    if (m_needsRefresh)
        RefreshFromCore();
}

bool BreakpointModel::ArmDiskBreak(int access, int cyl, int side, int sector, uint32_t addrLo,
                                   uint32_t addrHi)
{
    if (IsMachineRunning()) {
        auto* emu = Emu();
        if (!emu || !emu->HasDiskBreak())
            return false; // core predates the disk breakpoint exports
    }
    DiskBreak db;
    db.access = access;
    db.cyl = cyl;
    db.side = side;
    db.sector = sector;
    db.addrLo = addrLo;
    db.addrHi = addrHi;
    SetDiskBreak(db);
    return true;
}

// Resolve a UAE memwatch access mask to a short agent name (shared with the AR console).
std::string BreakpointModel::SourceFromAccessMask(uint32_t m)
{
    const char* n = core::MemwatchSourceName(m);
    return n ? std::string(n) : std::string{};
}

void BreakpointModel::MarkNeedsRefresh() { m_needsRefresh = true; }

std::pair<bool, bool> BreakpointModel::GetBreakpointStatus(uint32_t address) const
{
    const std::string norm = FormatAddr8(address);
    for (const auto& e : m_entries) {
        if (e.address == norm && e.type == "PC")
            return {true, e.enabled};
    }
    return {false, false};
}

bool BreakpointModel::IsBreakpointAt(uint32_t address) const
{
    return GetBreakpointStatus(address).first;
}

bool BreakpointModel::IsBreakpointEnabledAt(uint32_t address) const
{
    auto [has, enabled] = GetBreakpointStatus(address);
    return has && enabled;
}

void BreakpointModel::ToggleBreakpointAt(uint32_t address)
{
    const std::string norm = FormatAddr8(address);
    for (int i = 0; i < static_cast<int>(m_entries.size()); ++i) {
        if (m_entries[i].address == norm && m_entries[i].type == "PC") {
            ExecuteToggle(i);
            return;
        }
    }
    // Not found: add it
    ExecuteAdd(norm, "PC");
}

void BreakpointModel::RemoveBreakpointAt(uint32_t address)
{
    const std::string norm = FormatAddr8(address);
    for (int i = 0; i < static_cast<int>(m_entries.size()); ++i) {
        if (m_entries[i].address == norm && m_entries[i].type == "PC") {
            ExecuteRemove(i);
            return;
        }
    }
}

std::pair<bool, bool> BreakpointModel::GetCopperBreakpointStatus(uint32_t address) const
{
    const std::string norm = FormatAddr8(address);
    for (const auto& e : m_entries) {
        if (e.address == norm && e.type == "Read" && e.source == "COP")
            return {true, e.enabled};
    }
    return {false, false};
}

void BreakpointModel::ToggleCopperBreakpointAt(uint32_t address)
{
    const std::string norm = FormatAddr8(address);
    for (int i = 0; i < static_cast<int>(m_entries.size()); ++i) {
        if (m_entries[i].address == norm && m_entries[i].type == "Read" &&
            m_entries[i].source == "COP") {
            ExecuteRemove(i); // a Copper breakpoint is a single click target: remove, not disable
            return;
        }
    }
    // A Copper breakpoint fires when the Copper *fetches* the instruction: Read watchpoint,
    // Source=Copper, 2 bytes at the instruction's first word (one hit per fetch).
    ExecuteAdd(norm, "Read", 2, "COP");
}

std::string BreakpointModel::NormalizeAddress(const std::string& token) const
{
    if (auto v = ParseHexAddress(token))
        return FormatAddr8(*v);
    return {};
}

void BreakpointModel::ClearEntryWatchIgnores(int index)
{
    if (index >= 0 && index < static_cast<int>(m_entries.size()))
        m_entries[static_cast<size_t>(index)].cond.ignoreAddrs.clear();
}

uint64_t BreakpointModel::GetHitCount(const std::string& address) const
{
    const auto it = m_hitCounts.find(address);
    return it != m_hitCounts.end() ? it->second : 0;
}

const BreakpointModel::HitInfo* BreakpointModel::GetLastHit(const std::string& address) const
{
    const auto it = m_lastHit.find(address);
    return it != m_lastHit.end() ? &it->second : nullptr;
}

void BreakpointModel::ResetHits(const std::string& address)
{
    m_hitCounts.erase(address);
    m_lastHit.erase(address);
}

const std::string* BreakpointModel::FindBreakpointOrigin(const std::string& address) const
{
    const auto it = m_origins.find(address);
    return it != m_origins.end() ? &it->second : nullptr;
}

bool BreakpointModel::RunCoreCommand(const std::string& uaeCmd)
{
    if (!IsMachineRunning())
        return false;
    auto* emu = Emu();
    if (!emu || !emu->HasDebugCommand())
        return false;
    std::string output;
    return emu->ExecuteDebugCommand(uaeCmd, output);
}

int BreakpointModel::AllocateWatchpointSlot() const
{
    // UAE provides MEMWATCH_TOTAL (20) memwatch slots. Pick the lowest index not
    // already claimed by a watchpoint entry (enabled or disabled).
    static constexpr int kMemwatchTotal = 20;
    for (int slot = 0; slot < kMemwatchTotal; ++slot) {
        bool used = false;
        for (const auto& e : m_entries) {
            if (e.type != "PC" && e.slot == slot) {
                used = true;
                break;
            }
        }
        if (!used)
            return slot;
    }
    return -1; // all slots in use
}

int BreakpointModel::AllocateBreakpointSlot(const std::set<int>& exclude) const
{
    // UAE provides BREAKPOINT_TOTAL (20) bpnode slots, every one of them handed out here: no
    // PC breakpoint is set with the core's own "f <addr>" any more. Top-down, as it always was,
    // so a node some other route left at the bottom (a raw "f <addr>" typed into UAE's console)
    // is the last to be collided with - and RefreshFromCore adopts such nodes as entries.
    static constexpr int kBreakpointTotal = 20;
    for (int slot = kBreakpointTotal - 1; slot >= 0; --slot) {
        if (exclude.count(slot))
            continue;
        bool used = false;
        for (const auto& e : m_entries) {
            if (e.type == "PC" && (e.bpSlot == slot || e.condSlot == slot)) {
                used = true;
                break;
            }
        }
        if (!used)
            return slot;
    }
    return -1; // all slots in use
}

bool BreakpointModel::IssueAdd(const BreakpointEntry& e)
{
    if (!e.needsExplicitNode()) {
        // A watchpoint: "w ...", then the per-access conditions, which the "w" command has
        // just cleared for this slot. A core without them cannot honour the condition, and
        // a watchpoint that silently fires on every access would be worse than none.
        auto* emu = Emu();
        const bool ext = emu && emu->HasMemwatchExt();
        if (!ext && e.cond.NeedsCoreExt())
            return false;
        if (!RunCoreCommand(BuildAddCommand(e)))
            return false;
        if (ext) {
            const auto addr = ParseHexAddress(e.address);
            emu->SetMemwatchExt(
                e.slot, core::BuildMemwatchExt(e.cond, e.valueEnabled, e.value, addr ? *addr : 0));
        }
        return true;
    }
    if (e.bpSlot < 0)
        return false; // all 20 bpnode slots are in use

    // A PC breakpoint, plain or not: UAE's explicit bpnode command(s) in the entry's own slot.
    auto cmds = core::BuildPcBreakpointAddCommands(e.address, e.bpSlot, e.condEnabled, e.condReg,
                                                   e.condOper, e.condValue, e.condMask, e.condSlot,
                                                   e.ignoreCount);
    bool ok = true;
    for (const auto& c : cmds)
        ok = RunCoreCommand(c) && ok;
    return ok;
}

bool BreakpointModel::IssueRemove(const BreakpointEntry& e)
{
    if (!e.needsExplicitNode())
        return RunCoreCommand(BuildRemoveCommand(e));

    auto cmds = core::BuildSmartBreakpointRemoveCommands(e.bpSlot, e.condEnabled, e.condSlot);
    bool ok = true;
    for (const auto& c : cmds)
        ok = RunCoreCommand(c) && ok;
    return ok;
}

void BreakpointModel::TypeToAccess(const std::string& type, bool& read, bool& write, bool& exec)
{
    read = write = exec = false;
    if (type == "PC")
        return;
    // Types are '+'-joined tokens: Read/Write/Exec, or the short R/W/X forms.
    for (size_t i = 0; i < type.size();) {
        size_t plus = type.find('+', i);
        const std::string tok = type.substr(i, plus == std::string::npos ? plus : plus - i);
        if (tok == "Read" || tok == "R")
            read = true;
        else if (tok == "Write" || tok == "W")
            write = true;
        else if (tok == "Exec" || tok == "X")
            exec = true;
        if (plus == std::string::npos)
            break;
        i = plus + 1;
    }
}

std::string BreakpointModel::AccessToType(bool read, bool write, bool exec)
{
    // Single-access types keep their long-standing names so existing sessions, the AR
    // console and the "fl" refresh path all keep matching on them.
    if (read && !write && !exec)
        return "Read";
    if (!read && write && !exec)
        return "Write";
    if (!read && !write && exec)
        return "Exec";
    if (!read && !write && !exec)
        return "Write"; // a watchpoint with no access would never fire
    // Combinations use the short '+'-joined form: "R+W", "R+X", "W+X", "R+W+X".
    std::string out;
    if (read)
        out = "R";
    if (write)
        out += out.empty() ? "W" : "+W";
    if (exec)
        out += out.empty() ? "X" : "+X";
    return out;
}

std::string BreakpointModel::BuildAddCommand(const BreakpointEntry& e) const
{
    // A PC breakpoint is set in its own bpnode slot (IssueAdd), never with "f <addr>".
    if (e.type == "PC")
        return e.bpSlot >= 0 ? fmt::format("fo {} PC == {} FFFFFFFF 0", e.bpSlot, e.address)
                             : std::string{};
    // Watchpoints use UAE's memwatch: "w <slot> <addr> <size> <accessmask> <flags>".
    // R=read, W=write, I=instruction fetch (execute); they combine. `size` is the watched
    // region length and UAE parses it as HEX — memwatch_func() breaks when an access
    // touches any byte in [addr, addr+size), so a length of 300 watches 768 bytes.
    bool wantRead = false, wantWrite = false, wantExec = false;
    TypeToAccess(e.type, wantRead, wantWrite, wantExec);
    std::string flagStr;
    if (wantRead)
        flagStr += "R";
    if (wantWrite)
        flagStr += "W";
    if (wantExec)
        flagStr += "I";
    if (flagStr.empty())
        flagStr = "RW";
    if (e.cond.changedOnly)
        flagStr += "C";
    // A log-mode watchpoint on a core with the log ring is a nobreak memwatch: the core
    // records each hit and the machine never stops for it (PullMemwatchLog collects them).
    // Older cores break, and ConsumeLogModeBreak records the hit and resumes.
    if (e.logOnly && Emu() && Emu()->HasMemwatchLog())
        flagStr += "N";
    const char* flags = flagStr.c_str();
    int sz = e.size > 0 ? e.size : 2;
    // An address pattern watches every address that can match it; the core then tests each
    // access against the pattern (core 1.108.0).
    std::string watchAddr = e.address;
    if (e.cond.addrMaskEnabled) {
        const auto addr = ParseHexAddress(e.address);
        const auto [lo, hi] = e.cond.MaskedSpan(addr ? *addr : 0);
        watchAddr = FormatAddr8(lo);
        sz = static_cast<int>(hi - lo + 1);
    }
    // With the per-access extension the value is judged there, by the access width; UAE's
    // own V judges by the watched length, which goes wrong for anything wider than a long.
    auto* emu = Emu();
    const bool valueInCore = e.valueEnabled && !(emu && emu->HasMemwatchExt());
    // Access-source token (CPU/COP/BLT/DMA/ALL): which agents trigger the watchpoint.
    // "CPU" restricts to CPU code accesses, which is what you almost always want — it
    // gives a meaningful break PC. Widening to Copper/Blitter/DMA catches async hardware
    // accesses, but then the break surfaces at an unrelated CPU instruction.
    const char* src = e.source.empty() ? "CPU" : e.source.c_str();
    char buf[128];
    if (valueInCore) {
        // "V <value>": break only when the written value matches. UAE infers the value
        // width from the digit count, so pad to the access width for an unambiguous
        // compare. A range watch has no single access width, so clamp to a long.
        const int valueBytes = (sz == 1 || sz == 2 || sz == 4) ? sz : 4;
        const int hexDigits = valueBytes * 2;
        const uint32_t mask = valueBytes == 4 ? 0xFFFFFFFFu : ((1u << (valueBytes * 8)) - 1u);
        snprintf(buf, sizeof(buf), "w %d %s %X %s %s V %0*X", e.slot, watchAddr.c_str(), sz, src,
                 flags, hexDigits, e.value & mask);
    } else {
        snprintf(buf, sizeof(buf), "w %d %s %X %s %s", e.slot, watchAddr.c_str(), sz, src, flags);
    }
    std::string cmd = buf;
    // UAE memwatch's writer filter: only the instruction at this PC fires it.
    if (e.cond.pcEnabled)
        cmd += fmt::format(" PC {:X}", e.cond.pc);
    return cmd;
}

std::string BreakpointModel::BuildRemoveCommand(const BreakpointEntry& e) const
{
    // "fr <slot>" clears the PC breakpoint's node (core 1.103.0).
    if (e.type == "PC")
        return e.bpSlot >= 0 ? fmt::format("fr {}", e.bpSlot) : std::string{};
    // "w <slot>" with no address removes that memwatch slot.
    char buf[24];
    snprintf(buf, sizeof(buf), "w %d", e.slot);
    return buf;
}

void BreakpointModel::SetBreakpointOrigin(uint32_t address, const std::string& origin)
{
    if (origin.empty()) {
        ClearBreakpointOrigin(address);
        return;
    }
    m_origins[FormatAddr8(address)] = origin;
}

void BreakpointModel::ClearBreakpointOrigin(uint32_t address)
{
    m_origins.erase(FormatAddr8(address));
}

std::string BreakpointModel::GetBreakpointOrigin(uint32_t address) const
{
    auto it = m_origins.find(FormatAddr8(address));
    return it == m_origins.end() ? std::string{} : it->second;
}

void BreakpointModel::RefreshFromCore()
{
    m_needsRefresh = false;

    if (!IsMachineRunning())
        return;
    auto* emu = Emu();
    if (!emu || !emu->HasDebugCommand())
        return;

    std::string output;
    if (!emu->ExecuteDebugCommand("fl", output))
        return;

    // "fl" lists every enabled bpnode as "<slot>: <reg> <op> <value> [<mask> <value2>] ...".
    // Every PC breakpoint this window holds owns its slot(s), so the core is checked slot by
    // slot rather than by address: a condition node whose register is PC also reads "PC == ...".
    std::map<int, std::string> pcNodes; // slot -> address, for "<slot>: PC == <addr>" nodes
    std::istringstream iss(output);
    std::string line;
    while (std::getline(iss, line)) {
        const size_t colon = line.find(':');
        if (colon == std::string::npos || colon == 0)
            continue;
        int slot = -1;
        try {
            slot = std::stoi(line.substr(0, colon));
        } catch (...) {
            continue;
        }
        size_t pos = line.find_first_not_of(' ', colon + 1);
        if (pos == std::string::npos || line.compare(pos, 5, "PC ==") != 0)
            continue;
        pos = line.find_first_not_of(' ', pos + 5);
        std::string addrHex;
        while (pos != std::string::npos && pos < line.size() &&
               std::isxdigit(static_cast<unsigned char>(line[pos])))
            addrHex += line[pos++];
        if (auto v = ParseHexAddress(addrHex))
            pcNodes[slot] = FormatAddr8(*v);
    }

    // This window's list is the truth for what it set. An enabled PC breakpoint whose node the
    // core has lost - a fresh core the restart re-injection did not reach, or a raw command
    // typed past this window - is set again; a node nobody here set is adopted as a plain
    // breakpoint, so the list never hides something that will stop the machine.
    std::set<int> owned;
    for (auto& e : m_entries) {
        if (e.type != "PC")
            continue;
        if (e.bpSlot >= 0)
            owned.insert(e.bpSlot);
        if (e.condSlot >= 0)
            owned.insert(e.condSlot);
    }
    bool reissued = false;
    for (auto& e : m_entries) {
        if (e.type != "PC" || !e.enabled)
            continue;
        const auto it = e.bpSlot >= 0 ? pcNodes.find(e.bpSlot) : pcNodes.end();
        if (it != pcNodes.end() && it->second == e.address)
            continue;
        if (e.bpSlot < 0) {
            e.bpSlot = AllocateBreakpointSlot(owned);
            if (e.bpSlot >= 0)
                owned.insert(e.bpSlot);
        }
        if (e.condEnabled && e.condSlot < 0) {
            e.condSlot = AllocateBreakpointSlot(owned);
            if (e.condSlot >= 0)
                owned.insert(e.condSlot);
        }
        reissued = IssueAdd(e) || reissued;
    }
    for (const auto& [slot, addr] : pcNodes) {
        if (owned.count(slot))
            continue;
        BreakpointEntry adopted{addr, "PC", true};
        adopted.bpSlot = slot;
        m_entries.push_back(adopted);
    }
    if (reissued && emu->HasArmDebug())
        emu->ArmDebugTrace();

    NotifyEntriesChanged(EntriesChange::Refreshed);
}

bool BreakpointModel::ExecuteAdd(const std::string& addr, const std::string& type, int size,
                                 const std::string& source, bool valueEnabled, uint32_t value,
                                 const std::string& regName)
{
    const std::string norm = NormalizeAddress(addr);
    if (norm.empty())
        return false;

    // Check not already present (enabled or disabled)
    for (const auto& e : m_entries) {
        if (e.address == norm && e.type == type)
            return false;
    }

    BreakpointEntry entry{norm, type, true};
    entry.size = size > 0 ? size : 2;
    entry.source = source.empty() ? "CPU" : source;
    entry.valueEnabled = valueEnabled && type != "PC";
    entry.value = value;
    entry.regName = regName;
    return InsertEntry(std::move(entry));
}

bool BreakpointModel::InsertEntry(BreakpointEntry entry)
{
    if (entry.type != "PC") {
        entry.slot = AllocateWatchpointSlot();
        if (entry.slot < 0)
            return false; // all 20 UAE memwatch slots are in use
    }
    if (entry.needsExplicitNode()) {
        entry.bpSlot = AllocateBreakpointSlot();
        if (entry.condEnabled)
            entry.condSlot = AllocateBreakpointSlot({entry.bpSlot});
    }
    bool success = true;
    if (IsMachineRunning()) {
        success = IssueAdd(entry);
        if (success)
            m_entries.push_back(entry); // visible immediately; refresh confirms
    } else {
        // If not running, just add it to our local list. It will be injected when the emulator
        // starts.
        m_entries.push_back(entry);
    }

    if (success && IsMachineRunning()) {
        auto* emu = Emu();
        if (emu && emu->HasArmDebug())
            emu->ArmDebugTrace();
        m_needsRefresh = true; // re-query fl to confirm
    }
    return success;
}

void BreakpointModel::ExecuteRemove(int index)
{
    if (index < 0 || index >= static_cast<int>(m_entries.size()))
        return;
    const BreakpointEntry e = m_entries[static_cast<size_t>(index)];
    if (e.enabled) {
        if (IsMachineRunning()) {
            IssueRemove(e); // removes from core
        }
    }
    // Always erase from local caches immediately so the UI reflects the removal
    // even when the emulator is off (RefreshFromCore won't run in that case).
    m_disabledEntries.erase({e.address, e.type});
    if (e.type == "PC")
        m_origins.erase(e.address);
    m_entries.erase(m_entries.begin() + index);
    NotifyEntriesChanged(EntriesChange::Removed);
    m_needsRefresh = true; // re-query fl when running to confirm
}

void BreakpointModel::NotifyEmulatorReset()
{
    // Reset() reloads only the game, so the core's breakpoint nodes survive but lose their armed
    // state. Re-arm the debug trace so they fire again, and re-query "fl" to resync the UI.
    if (auto* emu = Emu()) {
        if (emu && emu->HasArmDebug())
            emu->ArmDebugTrace();
    }
    m_needsRefresh = true;
}

void BreakpointModel::ReinjectionToCore()
{
    // Smart breakpoints need valid bpnode slots before injection (a fresh core / imported set
    // clears them). Assign any that are missing.
    for (auto& e : m_entries) {
        if (e.needsExplicitNode() && e.bpSlot < 0) {
            e.bpSlot = AllocateBreakpointSlot();
            if (e.condEnabled)
                e.condSlot = AllocateBreakpointSlot({e.bpSlot});
        }
    }
    // Push all previously-enabled breakpoints into the fresh core instance.
    // Disabled entries stay disabled (not injected).
    for (const auto& e : m_entries) {
        if (e.enabled)
            IssueAdd(e);
    }
    // Arm the CPU trace so re-injected breakpoints fire on the next retro_run() frame.
    if (auto* emu = Emu()) {
        if (emu && emu->HasArmDebug())
            emu->ArmDebugTrace();
        // Re-arm exception / beam breaks (they live in the core, cleared on reload).
        if (emu) {
            if (m_exceptionMask != 0)
                emu->ArmExceptionBreak(m_exceptionMask);
            if (m_beamVpos >= 0)
                emu->ArmBeamBreak(m_beamVpos, m_beamHpos);
            if (m_diskBreak.Armed())
                emu->ArmDiskBreak(m_diskBreak.access, m_diskBreak.cyl, m_diskBreak.side,
                                  m_diskBreak.sector, m_diskBreak.addrLo, m_diskBreak.addrHi);
        }
    }
    m_needsRefresh = true; // re-query fl to confirm
}

void BreakpointModel::SetExceptionMask(uint64_t mask)
{
    m_exceptionMask = mask;
    if (IsMachineRunning()) {
        if (auto* emu = Emu())
            emu->ArmExceptionBreak(mask);
    }
}

void BreakpointModel::SetBeamBreak(int vpos, int hpos)
{
    m_beamVpos = vpos;
    m_beamHpos = hpos;
    if (IsMachineRunning()) {
        if (auto* emu = Emu())
            emu->ArmBeamBreak(vpos, hpos);
    }
}

void BreakpointModel::SetDiskBreak(const DiskBreak& db)
{
    m_diskBreak = db;
    if (IsMachineRunning()) {
        if (auto* emu = Emu())
            emu->ArmDiskBreak(db.access, db.cyl, db.side, db.sector, db.addrLo, db.addrHi);
    }
}

nlohmann::json BreakpointModel::ExportEntries() const
{
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& e : m_entries) {
        nlohmann::json node;
        node["address"] = e.address;
        node["type"] = e.type;
        node["enabled"] = e.enabled;
        if (e.type != "PC") {
            node["size"] = e.size;
            node["source"] = e.source;
            if (e.valueEnabled) {
                node["valueEnabled"] = true;
                node["value"] = e.value;
            }
            if (!e.regName.empty())
                node["regName"] = e.regName;
            // Only written when set, so a session without log-mode watchpoints still
            // loads in an older build that ignores these keys.
            if (e.logOnly) {
                node["logOnly"] = true;
                if (e.maxHits > 0)
                    node["maxHits"] = e.maxHits;
            }
            if (e.oneShot)
                node["oneShot"] = true;
            if (e.cond.Any()) {
                nlohmann::json c;
                if (e.cond.changedOnly)
                    c["changedOnly"] = true;
                if (e.cond.oldEnabled)
                    c["oldValue"] = e.cond.oldValue;
                if (e.cond.valueMask != 0xFFFFFFFFu)
                    c["valueMask"] = e.cond.valueMask;
                if (e.cond.accessSize != 0)
                    c["accessSize"] = e.cond.accessSize;
                if (e.cond.addrMaskEnabled)
                    c["addrMask"] = e.cond.addrMask;
                if (!e.cond.ignoreAddrs.empty())
                    c["ignore"] = e.cond.ignoreAddrs;
                if (e.cond.pcEnabled)
                    c["pc"] = e.cond.pc;
                node["cond"] = std::move(c);
            }
        } else if (e.hasHostMeta()) {
            // Smart PC breakpoint metadata (bpnode slots are not persisted — reallocated on load).
            if (e.condEnabled) {
                node["condEnabled"] = true;
                node["condReg"] = e.condReg;
                node["condOper"] = e.condOper;
                node["condValue"] = e.condValue;
                node["condMask"] = e.condMask;
            }
            if (e.ignoreCount > 0)
                node["ignoreCount"] = e.ignoreCount;
            if (e.oneShot)
                node["oneShot"] = true;
        }
        arr.push_back(std::move(node));
    }
    nlohmann::json root;
    root["version"] = 2;
    root["entries"] = std::move(arr);
    if (m_exceptionMask != 0)
        root["exceptionMask"] = m_exceptionMask;
    if (m_beamVpos >= 0) {
        root["beamVpos"] = m_beamVpos;
        root["beamHpos"] = m_beamHpos;
    }
    if (m_diskBreak.Armed()) {
        root["diskBreak"] = {{"access", m_diskBreak.access}, {"cyl", m_diskBreak.cyl},
                             {"side", m_diskBreak.side},     {"sector", m_diskBreak.sector},
                             {"addrLo", m_diskBreak.addrLo}, {"addrHi", m_diskBreak.addrHi}};
    }
    if (auto* kp = GetKprintfBreakpoints(); kp && !kp->Empty())
        root["kprintf"] = kp->Export();
    return root;
}

void BreakpointModel::ImportEntries(const nlohmann::json& j)
{
    // Drop any existing breakpoints from the core and our caches so the imported set is
    // authoritative (ClearAllByType("") removes from the core and clears m_entries).
    ClearAllByType("");
    m_entries.clear();
    m_disabledEntries.clear();
    NotifyEntriesChanged(EntriesChange::Cleared);

    // Exception / beam break state (re-armed by ReinjectionToCore below).
    m_exceptionMask = j.value("exceptionMask", 0ull);
    m_beamVpos = j.value("beamVpos", -1);
    m_beamHpos = j.value("beamHpos", -1);
    m_diskBreak = DiskBreak{};
    if (j.contains("diskBreak")) {
        const auto& d = j["diskBreak"];
        m_diskBreak.access = d.value("access", -1);
        m_diskBreak.cyl = d.value("cyl", -1);
        m_diskBreak.side = d.value("side", -1);
        m_diskBreak.sector = d.value("sector", -1);
        m_diskBreak.addrLo = d.value("addrLo", 0u);
        m_diskBreak.addrHi = d.value("addrHi", 0u);
    }

    // KPrintF traps are matched host-side, so they need no re-injection — just replace the store.
    if (auto* kp = GetKprintfBreakpoints()) {
        if (j.contains("kprintf"))
            kp->Import(j["kprintf"]);
        else
            kp->Clear();
    }

    if (j.contains("entries") && j["entries"].is_array()) {
        for (const auto& e : j["entries"]) {
            if (!e.contains("address"))
                continue;
            BreakpointEntry entry;
            entry.address = NormalizeAddress(e.value("address", std::string{}));
            entry.type = e.value("type", std::string("PC"));
            entry.enabled = e.value("enabled", true);
            // Any positive length is valid: watchpoints can cover an arbitrary range, not
            // just byte/word/long.
            entry.size = e.value("size", 2);
            if (entry.size <= 0)
                entry.size = 2;
            entry.source = e.value("source", std::string("CPU"));
            if (entry.source.empty())
                entry.source = "CPU";
            entry.valueEnabled = e.value("valueEnabled", false);
            entry.value = e.value("value", 0u);
            entry.regName = e.value("regName", std::string{});
            entry.logOnly = e.value("logOnly", false);
            entry.maxHits = e.value("maxHits", 0u);
            if (e.contains("cond") && e["cond"].is_object()) {
                const auto& c = e["cond"];
                entry.cond.changedOnly = c.value("changedOnly", false);
                entry.cond.oldEnabled = c.contains("oldValue");
                entry.cond.oldValue = c.value("oldValue", 0u);
                entry.cond.valueMask = c.value("valueMask", 0xFFFFFFFFu);
                entry.cond.accessSize = c.value("accessSize", 0);
                entry.cond.addrMaskEnabled = c.contains("addrMask");
                entry.cond.addrMask = c.value("addrMask", 0xFFFFFFFFu);
                if (c.contains("ignore") && c["ignore"].is_array())
                    entry.cond.ignoreAddrs = c["ignore"].get<std::vector<uint32_t>>();
                entry.cond.pcEnabled = c.contains("pc");
                entry.cond.pc = c.value("pc", 0u);
            }
            entry.slot = -1;
            // Smart PC breakpoint metadata (v2+). Slots are reallocated by ReinjectionToCore.
            entry.condEnabled = e.value("condEnabled", false);
            entry.condReg = e.value("condReg", std::string("D0"));
            entry.condOper = e.value("condOper", std::string("=="));
            entry.condValue = e.value("condValue", 0u);
            entry.condMask = e.value("condMask", 0xFFFFFFFFu);
            entry.ignoreCount = e.value("ignoreCount", 0);
            entry.oneShot = e.value("oneShot", false);
            entry.bpSlot = -1;
            entry.condSlot = -1;
            if (entry.address.empty())
                continue;
            // Skip duplicates of an already-imported (address,type) pair.
            bool dup = false;
            for (const auto& existing : m_entries) {
                if (existing.address == entry.address && existing.type == entry.type) {
                    dup = true;
                    break;
                }
            }
            if (dup)
                continue;
            // Watchpoints need a memwatch slot; AllocateWatchpointSlot scans m_entries, so
            // assign before pushing this entry.
            if (entry.type != "PC")
                entry.slot = AllocateWatchpointSlot();
            m_entries.push_back(entry);
            if (!entry.enabled)
                m_disabledEntries.insert({entry.address, entry.type});
        }
    }

    // Inject the enabled entries into the now-running core.
    ReinjectionToCore();

    // Claim the current running state so Draw()'s not-running→running auto-reinjection does
    // not inject these a second time on the first frame after a session is opened cold.
    m_wasRunning = IsMachineRunning();
}

void BreakpointModel::ExecuteToggle(int index)
{
    if (index < 0 || index >= static_cast<int>(m_entries.size()))
        return;
    BreakpointEntry& e = m_entries[static_cast<size_t>(index)];
    if (e.enabled) {
        // Disable: remove from core, cache locally as disabled.
        if (IsMachineRunning()) {
            IssueRemove(e); // removes from core
        }
        m_disabledEntries.insert({e.address, e.type});
        e.enabled = false;
        // UAE's "f" remove command clears SPCFLAG_BRK globally, which would prevent
        // any remaining enabled breakpoints from firing. Re-arm if there are still
        // enabled breakpoints so they continue to work after this one is disabled.
        if (IsMachineRunning()) {
            bool anyStillEnabled = false;
            for (const auto& entry : m_entries) {
                if (entry.enabled) {
                    anyStillEnabled = true;
                    break;
                }
            }
            if (anyStillEnabled) {
                auto* emu = Emu();
                if (emu && emu->HasArmDebug())
                    emu->ArmDebugTrace();
            }
        }
    } else {
        // Re-enable: inject back into core, remove from disabled cache.
        // A disabled watchpoint may have lost its slot across a RefreshFromCore
        // (m_disabledEntries doesn't track slots); reassign one if needed.
        if (e.type != "PC" && e.slot < 0)
            e.slot = AllocateWatchpointSlot();
        // A re-enabled smart breakpoint may have lost its bpnode slot(s) across a refresh.
        if (e.needsExplicitNode() && e.bpSlot < 0) {
            e.bpSlot = AllocateBreakpointSlot();
            if (e.condEnabled)
                e.condSlot = AllocateBreakpointSlot({e.bpSlot});
        }
        bool success = true;
        if (IsMachineRunning()) {
            success = IssueAdd(e);
        }
        if (success) {
            m_disabledEntries.erase({e.address, e.type});
            if (IsMachineRunning()) {
                auto* emu = Emu();
                if (emu && emu->HasArmDebug())
                    emu->ArmDebugTrace();
            }
            e.enabled = true;
        }
    }
}

bool BreakpointModel::AddBreakpointAt(uint32_t address, const std::string& type, int size,
                                      const std::string& source)
{
    return ExecuteAdd(FormatAddr8(address), type, size, source);
}

int BreakpointModel::FindEntryBySlot(int slot) const
{
    if (slot < 0)
        return -1;
    for (int i = 0; i < static_cast<int>(m_entries.size()); ++i) {
        const auto& e = m_entries[static_cast<size_t>(i)];
        if (e.type != "PC" && e.slot == slot)
            return i;
    }
    return -1;
}

int BreakpointModel::AddWatchpoint(const core::WatchpointSpec& spec, std::string& outError)
{
    if (!spec.read && !spec.write && !spec.exec) {
        outError = "access must include at least one of read/write/exec";
        return -1;
    }
    if (spec.len == 0) {
        outError = "len must be >= 1";
        return -1;
    }

    const std::string type = AccessToType(spec.read, spec.write, spec.exec);
    const std::string norm = FormatAddr8(spec.addr);
    for (const auto& e : m_entries) {
        if (e.address == norm && e.type == type) {
            outError = "a " + type + " watchpoint already exists at $" + norm;
            return -1;
        }
    }
    if (AllocateWatchpointSlot() < 0) {
        outError = "no free watchpoint slots (the core provides 20)";
        return -1;
    }

    BreakpointEntry entry{norm, type, true};
    entry.size = static_cast<int>(spec.len);
    entry.source = spec.source.empty() ? "CPU" : spec.source;
    entry.valueEnabled = spec.valueEnabled;
    entry.value = spec.value;
    entry.logOnly = spec.logOnly;
    entry.maxHits = spec.maxHits;
    entry.oneShot = spec.oneShot;
    entry.cond = spec.cond;

    if (spec.cond.NeedsCoreExt() && IsMachineRunning()) {
        auto* emu = Emu();
        if (!emu || !emu->HasMemwatchExt()) {
            outError = "old-value, access-width, address-pattern and value-mask conditions "
                       "need core 1.108.0 or later";
            return -1;
        }
    }
    if (!InsertEntry(entry)) {
        outError = "the core rejected the watchpoint command";
        return -1;
    }
    // InsertEntry assigned the slot on its own copy; find the entry it stored.
    const int idx = static_cast<int>(m_entries.size()) - 1;
    return idx >= 0 ? m_entries[static_cast<size_t>(idx)].slot : -1;
}

bool BreakpointModel::RemoveWatchpointSlot(int slot)
{
    const int idx = FindEntryBySlot(slot);
    if (idx < 0)
        return false;
    ExecuteRemove(idx);
    return true;
}

std::vector<core::WatchpointInfo> BreakpointModel::ListWatchpoints() const
{
    std::vector<core::WatchpointInfo> out;
    for (const auto& e : m_entries) {
        if (e.type == "PC")
            continue;
        core::WatchpointInfo info;
        TypeToAccess(e.type, info.read, info.write, info.exec);
        auto addr = ParseHexAddress(e.address);
        info.addr = addr ? *addr : 0;
        info.len = static_cast<uint32_t>(e.size > 0 ? e.size : 1);
        info.source = e.source;
        info.valueEnabled = e.valueEnabled;
        info.value = e.value;
        info.logOnly = e.logOnly;
        info.maxHits = e.maxHits;
        info.oneShot = e.oneShot;
        info.cond = e.cond;
        info.slot = e.slot;
        info.enabled = e.enabled;
        auto hitIt = m_hitCounts.find(e.address);
        info.hits = e.logOnly ? e.logHits : (hitIt != m_hitCounts.end() ? hitIt->second : 0);
        out.push_back(std::move(info));
    }
    return out;
}

std::vector<core::PcBreakpointInfo> BreakpointModel::ListPcBreakpoints() const
{
    std::vector<core::PcBreakpointInfo> out;
    for (const auto& e : m_entries) {
        if (e.type != "PC")
            continue;
        auto addr = ParseHexAddress(e.address);
        if (!addr)
            continue;
        core::PcBreakpointInfo info;
        info.addr = *addr;
        info.enabled = e.enabled;
        info.condEnabled = e.condEnabled;
        if (e.condEnabled) {
            info.condReg = e.condReg;
            info.condOper = e.condOper;
            info.condValue = e.condValue;
            info.condMask = e.condMask;
        }
        info.ignoreCount = e.ignoreCount;
        info.oneShot = e.oneShot;
        if (auto it = m_hitCounts.find(e.address); it != m_hitCounts.end())
            info.hits = it->second;
        info.origin = GetBreakpointOrigin(*addr);
        out.push_back(std::move(info));
    }
    return out;
}

void BreakpointModel::PullMemwatchLog()
{
    auto* emu = Emu();
    if (!emu || !emu->HasMemwatchLog())
        return;
    for (const auto& h : emu->TakeMemwatchLog()) {
        const int idx = FindEntryBySlot(h.slot);
        if (idx < 0)
            continue; // removed since, or disarmed by maxHits earlier in this batch
        auto& e = m_entries[static_cast<size_t>(idx)];
        if (e.type == "PC" || !e.enabled || !e.logOnly)
            continue;
        core::WatchpointHit hit;
        hit.slot = e.slot;
        hit.pc = h.pc;
        hit.addr = h.addr;
        hit.value = h.value;
        hit.rwi = h.rwi;
        hit.size = h.size;
        const std::string src = SourceFromAccessMask(h.accessMask);
        hit.source = src.empty() ? e.source : src;
        hit.frame = h.frame;
        hit.vpos = h.vpos;
        hit.hpos = h.hpos;
        hit.beamExact = true;
        if (m_watchLog.size() >= kMaxWatchLog)
            m_watchLog.pop_front();
        m_watchLog.push_back(std::move(hit));
        e.logHits++;
        if ((e.maxHits > 0 && e.logHits >= e.maxHits) || e.oneShot)
            ExecuteRemove(idx);
    }
}

std::vector<core::WatchpointHit> BreakpointModel::GetWatchpointLog(int slot, int limit, bool clear)
{
    PullMemwatchLog();
    std::vector<core::WatchpointHit> out;
    for (const auto& h : m_watchLog) {
        if (slot >= 0 && h.slot != slot)
            continue;
        out.push_back(h);
    }
    // Keep the newest when a limit is given: with a wide watchpoint the tail is what you
    // are usually looking at.
    if (limit > 0 && out.size() > static_cast<size_t>(limit))
        out.erase(out.begin(), out.end() - limit);

    if (clear) {
        if (slot < 0) {
            m_watchLog.clear();
        } else {
            for (auto it = m_watchLog.begin(); it != m_watchLog.end();)
                it = (it->slot == slot) ? m_watchLog.erase(it) : it + 1;
        }
    }
    return out;
}

bool BreakpointModel::ConsumeLogModeBreak()
{
    if (!IsMachineRunning())
        return false;
    auto* emu = Emu();
    if (!emu)
        return false;

    adm::AmigaEmulator::MemwatchHit wh;
    if (!emu->GetLastMemwatchHit(wh))
        return false; // not a watchpoint break (PC breakpoint, KPrintF, beam, ...)

    // Find the log-mode entry whose watched range overlaps the access. A break caused by
    // a normal (breaking) watchpoint must fall through so the machine still stops.
    for (auto& e : m_entries) {
        if (e.type == "PC" || !e.enabled || !e.logOnly)
            continue;
        if (!EntryCoversAccess(e, wh.addr, wh.size))
            continue;

        core::WatchpointHit hit;
        hit.slot = e.slot;
        hit.pc = wh.pc;
        hit.addr = wh.addr;
        hit.value = wh.val;
        hit.rwi = wh.rwi;
        hit.size = wh.size;
        // Name the true triggering agent when the core reports it: a watchpoint stops at
        // the next CPU instruction boundary, so blaming wh.pc for a Copper or Blitter
        // access would point at an unrelated instruction.
        std::string src = SourceFromAccessMask(wh.accessMask);
        hit.source = src.empty() ? e.source : src;
        hit.frame = emu->GetTotalFrameCount();
        // Where the machine stopped: the instruction after the access.
        emu->GetBeamPosition(hit.vpos, hit.hpos);

        if (m_watchLog.size() >= kMaxWatchLog)
            m_watchLog.pop_front();
        m_watchLog.push_back(std::move(hit));
        e.logHits++;

        // maxHits disarms the watchpoint rather than merely stopping the recording, so a
        // finished capture costs nothing in emulation speed.
        if (e.maxHits > 0 && e.logHits >= e.maxHits) {
            const int idx = FindEntryBySlot(e.slot);
            if (idx >= 0)
                ExecuteRemove(idx);
        }
        return true;
    }
    return false;
}

bool BreakpointModel::EntryCoversAccess(const BreakpointEntry& e, uint32_t addr, int size)
{
    const auto ea = ParseHexAddress(e.address);
    if (!ea)
        return false;
    const uint32_t width = size > 0 ? static_cast<uint32_t>(size) : 1u;
    if (e.cond.addrMaskEnabled) {
        for (uint32_t b = 0; b < width; ++b) {
            if (((addr + b) & e.cond.addrMask) == (*ea & e.cond.addrMask))
                return true;
        }
        return false;
    }
    // Proper interval overlap: the watched region [ea, eHi) and the access [addr, accHi).
    const uint32_t eHi = *ea + static_cast<uint32_t>(e.size > 0 ? e.size : 1);
    return *ea < addr + width && addr < eHi;
}

bool BreakpointModel::ConsumeIgnoredWatchBreak()
{
    if (!IsMachineRunning())
        return false;
    auto* emu = Emu();
    adm::AmigaEmulator::MemwatchHit wh;
    if (!emu || !emu->GetLastMemwatchHit(wh))
        return false;
    for (const auto& e : m_entries) {
        if (e.type == "PC" || !e.enabled || e.logOnly || e.cond.ignoreAddrs.empty())
            continue;
        if (EntryCoversAccess(e, wh.addr, wh.size) && e.cond.Ignores(wh.addr))
            return true;
    }
    return false;
}

std::optional<uint32_t> BreakpointModel::IgnoreLastWatchHit(int slot)
{
    const int idx = FindEntryBySlot(slot);
    auto* emu = Emu();
    adm::AmigaEmulator::MemwatchHit wh;
    if (idx < 0 || !emu || !emu->GetLastMemwatchHit(wh))
        return std::nullopt;
    auto& e = m_entries[static_cast<size_t>(idx)];
    if (!EntryCoversAccess(e, wh.addr, wh.size))
        return std::nullopt;
    if (!e.cond.Ignores(wh.addr))
        e.cond.ignoreAddrs.push_back(wh.addr);
    return wh.addr;
}

bool BreakpointModel::ClearWatchIgnores(int slot)
{
    const int idx = FindEntryBySlot(slot);
    if (idx < 0)
        return false;
    m_entries[static_cast<size_t>(idx)].cond.ignoreAddrs.clear();
    return true;
}

bool BreakpointModel::AddSmartBreakpointAt(uint32_t address, bool condEnabled,
                                           const std::string& condReg, const std::string& condOper,
                                           uint32_t condValue, uint32_t condMask, int ignoreCount,
                                           bool oneShot)
{
    const std::string norm = FormatAddr8(address);
    // One PC breakpoint per address (enabled or disabled).
    for (const auto& e : m_entries) {
        if (e.address == norm && e.type == "PC")
            return false;
    }

    BreakpointEntry entry{norm, "PC", true};
    entry.condEnabled = condEnabled;
    if (condEnabled) {
        entry.condReg = condReg.empty() ? "D0" : condReg;
        entry.condOper = condOper.empty() ? "==" : condOper;
        entry.condValue = condValue;
        entry.condMask = condMask;
    }
    entry.ignoreCount = ignoreCount > 0 ? ignoreCount : 0;
    entry.oneShot = oneShot;
    if (entry.needsExplicitNode()) {
        entry.bpSlot = AllocateBreakpointSlot();
        if (entry.condEnabled)
            entry.condSlot = AllocateBreakpointSlot({entry.bpSlot});
    }

    bool success = true;
    if (IsMachineRunning()) {
        success = IssueAdd(entry);
        if (success) {
            m_entries.push_back(entry);
            auto* emu = Emu();
            if (emu && emu->HasArmDebug())
                emu->ArmDebugTrace();
            m_needsRefresh = true;
        }
    } else {
        m_entries.push_back(entry); // injected when the emulator starts
    }
    return success;
}

bool BreakpointModel::RemoveEntryAt(uint32_t address, const std::string& type)
{
    const std::string norm = FormatAddr8(address);
    for (int i = 0; i < static_cast<int>(m_entries.size()); ++i) {
        if (m_entries[i].address == norm && m_entries[i].type == type) {
            ExecuteRemove(i);
            return true;
        }
    }
    return false;
}

void BreakpointModel::ClearAllByType(const std::string& type)
{
    for (auto it = m_entries.begin(); it != m_entries.end();) {
        if (!type.empty() && it->type != type) {
            ++it;
            continue;
        }
        if (it->enabled && IsMachineRunning())
            IssueRemove(*it); // removes from core
        m_disabledEntries.erase({it->address, it->type});
        m_origins.erase(it->address);
        m_hitCounts.erase(it->address);
        m_lastHit.erase(it->address);
        it = m_entries.erase(it);
    }
    NotifyEntriesChanged(EntriesChange::Cleared);
    // Removing breakpoints clears SPCFLAG_BRK globally; re-arm if any remain enabled.
    if (IsMachineRunning()) {
        bool anyEnabled = std::any_of(m_entries.begin(), m_entries.end(),
                                      [](const BreakpointEntry& e) { return e.enabled; });
        if (anyEnabled) {
            auto* emu = Emu();
            if (emu && emu->HasArmDebug())
                emu->ArmDebugTrace();
        }
    }
    m_needsRefresh = true; // re-query fl when running to confirm
}

// The machine has just stopped (EmulatorView's debug-break callback), before anything else gets
// a turn - an MCP resume queued behind the stop included. The hit is counted, and a one-shot
// removed, here rather than in Draw(): Draw() only reached this code while the window was open
// and visible, so a one-shot set from the console or MCP with the window closed was never
// removed and stopped the machine on every later hit.
void BreakpointModel::OnDebugBreak()
{
    if (!IsMachineRunning() || !m_run->LastStopWasBreak())
        return;
    auto* emu = Emu();
    adm::AmigaEmulator::CpuState cpuState;
    if (!emu || !emu->GetCpuState(cpuState))
        return;
    const std::string pcStr = FormatAddr8(cpuState.pc);

    // A PC breakpoint stops BEFORE its instruction runs, so the PC is its address.
    auto [hasBp, bpEnabled] = GetBreakpointStatus(cpuState.pc);
    int oneShotRemoveIdx = -1;
    if (hasBp && bpEnabled) {
        const uint64_t n = ++m_hitCounts[pcStr];
        // Record it for the status row too. Without this the footer only ever spoke about
        // watchpoints, so a run full of PC breakpoint hits still read "No breakpoint hit yet".
        HitInfo hi;
        hi.pcBreak = true;
        hi.accessAddr = cpuState.pc;
        hi.pc = cpuState.pc;
        hi.rwi = 4; // instruction fetch
        hi.source = "CPU";
        hi.hitCount = n;
        m_lastHit[pcStr] = hi;
        m_lastHitAddr = pcStr;
        for (int i = 0; i < static_cast<int>(m_entries.size()); ++i) {
            const auto& e = m_entries[static_cast<size_t>(i)];
            if (e.type == "PC" && e.enabled && e.oneShot && e.address == pcStr) {
                oneShotRemoveIdx = i;
                break;
            }
        }
    }

    // Memory watchpoints break at the *next* PC and are keyed by the accessed data address, so
    // GetBreakpointStatus(pc) never matches them. Match the access range against enabled watch
    // entries instead.
    adm::AmigaEmulator::MemwatchHit wh;
    if (emu->GetLastMemwatchHit(wh)) {
        for (const auto& e : m_entries) {
            if (e.type == "PC" || !e.enabled)
                continue;
            if (EntryCoversAccess(e, wh.addr, wh.size)) {
                HitInfo hi;
                hi.hitCount = ++m_hitCounts[e.address];
                hi.accessAddr = wh.addr;
                hi.value = wh.val;
                hi.rwi = wh.rwi;
                hi.size = wh.size;
                hi.pc = wh.pc;
                // True triggering agent if the core exposes the access mask; otherwise fall
                // back to the watch's configured source.
                std::string src = SourceFromAccessMask(wh.accessMask);
                hi.source = src.empty() ? e.source : src;
                m_lastHit[e.address] = hi;
                m_lastHitAddr = e.address;
                break; // the core fires one slot per access
            }
        }
    }
    // Remove a one-shot breakpoint after all hit bookkeeping (keeps indices valid).
    if (oneShotRemoveIdx >= 0)
        ExecuteRemove(oneShotRemoveIdx);
}

core::KprintfBreakpoints* BreakpointModel::GetKprintfBreakpoints() const
{
    // The store lives in AmigaEmulator, which EmulatorView owns for the whole app lifetime — so
    // rules can be added (and survive) with no emulation running.
    auto* emu = Emu();
    return emu ? &emu->KprintfBreakpoints() : nullptr;
}

} // namespace adm::core
