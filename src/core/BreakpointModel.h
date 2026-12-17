#pragma once

#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <nlohmann/json_fwd.hpp>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "HexUtil.h"
#include "KprintfBreakpoints.h"
#include "WatchpointTypes.h"

namespace adm {
class AmigaEmulator;
}

namespace adm::core {

class MachineRunControl;

// PC breakpoints, watchpoints and the core-side breaks (exception, beam, disk) of one machine:
// the entries, the UAE debugger commands that set them in the core, their hit counts and the
// log-mode watchpoint log. core::Machine owns the one each host has: the application's
// Breakpoints window (ui::BreakpointsView) draws it and peekaboo-headless uses it as it is. It
// reaches the machine through its MachineRunControl, and Tick() must be called once per host
// frame (Machine::BeginHostFrame does).
class BreakpointModel
{
public:
    explicit BreakpointModel(MachineRunControl* run) : m_run(run) {}
    BreakpointModel(const BreakpointModel&) = delete;
    BreakpointModel& operator=(const BreakpointModel&) = delete;

    // Once per host frame, whatever is drawn: collects the core's log-mode watch hits,
    // re-injects every entry into a machine that has just started, and re-reads the core's
    // breakpoint list when something may have changed it.
    void Tick();

    // Signal that core breakpoint state may have changed (called whenever the console executes
    // any command that could modify it).
    void MarkNeedsRefresh();

    // Who asked for a breakpoint. GDB inserts and removes its breakpoints on every stop and
    // resume, so a row can appear that the user never set from Peekaboo; saying which side put
    // it there is the difference between "the debugger is working" and "something is adding
    // breakpoints behind my back".
    static constexpr const char* kOriginGdb = "GDB";
    static constexpr const char* kOriginDap = "DAP";
    // Record (or clear) the origin of the PC breakpoint at `address`. Kept beside the entry
    // list rather than inside it because RefreshFromCore rebuilds plain PC entries from UAE's
    // "fl" output, which cannot round-trip anything host-side.
    void SetBreakpointOrigin(uint32_t address, const std::string& origin);
    void ClearBreakpointOrigin(uint32_t address);
    [[nodiscard]] std::string GetBreakpointOrigin(uint32_t address) const;

    struct BreakpointEntry
    {
        std::string address; // normalised 8-digit uppercase hex, e.g. "00FC0000"
        // "PC", or a watchpoint access combination: "Read", "Write", "R+W", "Exec",
        // "R+X", "W+X", "R+W+X". Use TypeToAccess/AccessToType rather than comparing
        // against the strings directly.
        std::string type;
        bool enabled = true;
        int slot = -1; // UAE memwatch slot index (watchpoints only; -1 for PC / unassigned)
        // Watched region length in bytes. Ignored for PC breakpoints. UAE's memwatch
        // breaks when an access touches any byte in [address, address + size), so this
        // is a genuine range and not just an access width — a length of 0x300 watches
        // 768 bytes with one slot.
        int size = 2;
        // UAE memwatch access-source mask token: which agents trigger the watchpoint.
        // "CPU" = CPU code only (predictable; default). "COP"/"BLT"/"DMA"/"ALL" widen it
        // to Copper / Blitter / all DMA / everything. Ignored for PC breakpoints.
        // NB: registers the Copper or display touches every frame (e.g. COLOR00 at
        // $DFF180) fire constantly under anything but "CPU", and the break PC is then the
        // unrelated CPU instruction that happened to be running when the access occurred.
        std::string source = "CPU";
        // Optional value condition (watchpoints only): when valueEnabled, the watchpoint
        // only fires if the written value (masked to `size` bytes) equals `value`. Maps to
        // UAE memwatch's "V <value>" token. Lets you break on "DMACON write that sets X".
        bool valueEnabled = false;
        uint32_t value = 0;
        // Optional symbolic register name (e.g. "DMACON") chosen via the picker; purely for
        // display, the address is authoritative.
        std::string regName;
        // Log mode (watchpoints only): record every hit and keep running instead of
        // stopping. A read watchpoint over a wide range fires on essentially every access,
        // so breaking on each one is unusable; log mode is what makes "who touches this
        // region?" answerable in a single run. Hits land in the watchpoint log.
        bool logOnly = false;
        // Stop recording and disarm after this many hits. 0 = unlimited.
        uint32_t maxHits = 0;
        // Old value, access width, address pattern, value mask, changed-only and ignored
        // addresses (watchpoints only). The address pattern replaces the [address, +size)
        // range when set; see core::WatchCondition.
        WatchCondition cond;
        // Hits recorded in log mode (separate from m_hitCounts, which counts breaks).
        uint64_t logHits = 0;

        // ---- Smart PC breakpoint extensions (PC type only) ----
        // A register condition is a second bpnode chained from the PC node ("fo <idx> ... H<n>"),
        // an ignore-count the PC node's N=. One-shot is host-side only: OnDebugBreak() removes
        // the breakpoint when it first stops.
        bool condEnabled = false;       // register-compare condition attached
        std::string condReg = "D0";     // UAE register token: D0..D7, A0..A7, PC, SR, USP, ...
        std::string condOper = "==";    // UAE operator token: == != < > <= >=
        uint32_t condValue = 0;         // compared value (hex)
        uint32_t condMask = 0xFFFFFFFF; // AND-mask before compare: (reg & mask) <oper> value
        int ignoreCount = 0;            // skip this many hits before breaking (UAE N=)
        bool oneShot = false;           // remove the breakpoint after it first fires (host-side)
        int bpSlot = -1;   // UAE bpnode index for the PC head node (explicit-node only)
        int condSlot = -1; // UAE bpnode index for the chained condition node

        // True when this PC breakpoint carries host-side metadata (condition / ignore-count /
        // one-shot) and must be carried across refreshes rather than reparsed from "fl".
        bool hasHostMeta() const
        {
            return type == "PC" && (condEnabled || ignoreCount > 0 || oneShot);
        }
        // Every PC breakpoint lives in a bpnode slot of its own, set with "fo <slot> PC ==
        // <addr>" and cleared with "fr <slot>" (core 1.103.0 - before it "fr" did nothing). UAE's
        // "f <addr>" is a toggle that removes the first enabled node of ANY kind holding that
        // value, takes the lowest free slot, and zeroes trace_mode; it is no longer used.
        bool needsExplicitNode() const { return type == "PC"; }
    };

    // Split a watchpoint type string into its read/write/execute flags, and back again.
    // "PC" yields all-false. AccessToType returns "Write" when nothing is set, since a
    // watchpoint with no access would never fire.
    static void TypeToAccess(const std::string& type, bool& read, bool& write, bool& exec);
    static std::string AccessToType(bool read, bool write, bool exec);

    // Transient details of the most recent hit on a watchpoint, keyed by address. Populated
    // when the emulator breaks; surfaced in the table tooltip / hit column.
    struct HitInfo
    {
        uint32_t accessAddr = 0; // exact address the access touched
        uint32_t value = 0;      // value written (0 for reads)
        int rwi = 0;             // bit0=read, bit1=write, bit2=instr fetch
        int size = 0;            // access width in bytes
        std::string source;      // resolved access source (CPU/Copper/Blitter/...) if known
        uint32_t pc = 0;         // instruction that performed the access
        // True when this was a plain PC breakpoint rather than a watchpoint: there is no
        // access to describe, only the address the CPU stopped at.
        bool pcBreak = false;
        uint64_t hitCount = 0; // value of the entry's hit counter when this hit was recorded
    };

    const std::vector<BreakpointEntry>& GetEntries() const { return m_entries; }

    // For whoever keeps a selection over the entries (the Breakpoints window's table): the
    // list was emptied or replaced, an entry was removed, or the list was re-read from the core.
    enum class EntriesChange { Cleared, Removed, Refreshed };
    void SetOnEntriesChanged(std::function<void(EntriesChange)> cb)
    {
        m_onEntriesChanged = std::move(cb);
    }

    // ---- By row, for a table over GetEntries() ----
    // `addr` is hex as typed; false if it does not parse or an entry of that type is there.
    bool ExecuteAdd(const std::string& addr, const std::string& type, int size = 2,
                    const std::string& source = "CPU", bool valueEnabled = false,
                    uint32_t value = 0, const std::string& regName = {});
    void ExecuteRemove(int index);
    void ExecuteToggle(int index);
    // Forgets the ignored addresses (TRAIN IGNORE) of the watchpoint in row `index`.
    void ClearEntryWatchIgnores(int index);
    // Hex as typed to the 8-digit uppercase form entries are keyed by; empty if it is not hex.
    std::string NormalizeAddress(const std::string& token) const;

    // ---- Hits, keyed by an entry's address ----
    uint64_t GetHitCount(const std::string& address) const;
    // Null when the entry has not stopped the machine since its hits were last reset.
    const HitInfo* GetLastHit(const std::string& address) const;
    // The entry that stopped the machine most recently; empty when none has.
    const std::string& GetLastHitAddress() const { return m_lastHitAddr; }
    void ResetHits(const std::string& address);
    // Null for a breakpoint set from Peekaboo itself.
    const std::string* FindBreakpointOrigin(const std::string& address) const;

    // Serialize current breakpoints/watchpoints (address/type/enabled) for the .peek session
    // format. Slots are not persisted — they are reallocated on import.
    nlohmann::json ExportEntries() const;
    // Replace all entries from JSON and re-inject the enabled ones into the core. Must be
    // called with the emulator running so re-injection takes effect.
    void ImportEntries(const nlohmann::json& j);

    // Returns {exists, enabled} for a PC breakpoint at the given address in one pass.
    std::pair<bool, bool> GetBreakpointStatus(uint32_t address) const;
    bool IsBreakpointAt(uint32_t address) const;
    bool IsBreakpointEnabledAt(uint32_t address) const;
    void ToggleBreakpointAt(uint32_t address);
    void RemoveBreakpointAt(uint32_t address);

    // Copper breakpoints (the Copper-window gutter). A Copper breakpoint is a Read watchpoint
    // with Source=Copper on the instruction's chip-RAM address: it fires when the Copper
    // fetches that instruction. Returns {exists, enabled}; Toggle adds/removes one at addr.
    std::pair<bool, bool> GetCopperBreakpointStatus(uint32_t address) const;
    void ToggleCopperBreakpointAt(uint32_t address);

    // AR console API: add/remove/clear entries by address and type.
    // AddBreakpointAt returns false if an entry of that type already exists.
    // size (1/2/4 bytes) and source (UAE mask token, e.g. "CPU"/"ALL") apply to
    // watchpoints only; both ignored for "PC".
    bool AddBreakpointAt(uint32_t address, const std::string& type, int size = 2,
                         const std::string& source = "CPU");
    // AR console API: add a smart PC breakpoint with an optional register condition, ignore-count
    // and/or one-shot flag. condReg/condOper are UAE tokens (e.g. "D0", "=="); pass condEnabled
    // false to omit the condition. Returns false if a PC entry already exists at the address.
    bool AddSmartBreakpointAt(uint32_t address, bool condEnabled, const std::string& condReg,
                              const std::string& condOper, uint32_t condValue, uint32_t condMask,
                              int ignoreCount, bool oneShot);
    bool RemoveEntryAt(uint32_t address, const std::string& type);
    void ClearAllByType(const std::string& type); // "" clears everything

    // ---- Full watchpoint API (MCP add_watchpoint / list_watchpoints) ----
    // Add a watchpoint with an arbitrary range, access set (read/write/execute), access
    // source, optional value condition and log mode. Returns the allocated memwatch slot,
    // or -1 with outError set (duplicate, no free slot, emulator not running).
    int AddWatchpoint(const WatchpointSpec& spec, std::string& outError);
    // Remove the watchpoint occupying a memwatch slot. False if no entry uses that slot.
    bool RemoveWatchpointSlot(int slot);
    // TRAIN IGNORE: add the address of the access that stopped the machine to the ignore list
    // of the watchpoint in `slot`, so a later access there resumes instead of stopping. Returns
    // the address, or nullopt when the stop was not a watchpoint access the slot covers.
    std::optional<uint32_t> IgnoreLastWatchHit(int slot);
    // Forget a watchpoint's ignored addresses. False if no entry uses that slot.
    bool ClearWatchIgnores(int slot);
    // Every watchpoint entry (not PC breakpoints), with its configuration and hit count.
    std::vector<WatchpointInfo> ListWatchpoints() const;
    // Every PC breakpoint, with its condition, ignore-count, one-shot flag, hits and origin.
    std::vector<PcBreakpointInfo> ListPcBreakpoints() const;
    // Recorded log-mode hits, oldest first. slot < 0 means every slot; limit <= 0 means
    // all of them. With clear, the returned hits are removed from the buffer.
    std::vector<WatchpointHit> GetWatchpointLog(int slot, int limit, bool clear);
    void ClearWatchpointLog() { m_watchLog.clear(); }
    // Moves the core's log-mode hits (core 1.106.0) into the log, attributing each to its
    // watchpoint and disarming one whose maxHits it reaches. Cheap when there are none.
    void PullMemwatchLog();

    // Called from the machine's break filter when a debug break fires, BEFORE it pauses. If the
    // break was caused by a log-mode watchpoint, the hit is recorded and true is returned,
    // meaning "keep running". Anything else returns false and the normal pause happens.
    bool ConsumeLogModeBreak();
    // Also from the break filter: true when the stop was an access to an address the
    // watchpoint that caught it has been told to ignore (TRAIN IGNORE), so the machine resumes.
    bool ConsumeIgnoredWatchBreak();

    // Called when the machine has stopped and the stop is being surfaced (after the filters
    // above let it through): counts the hit against the breakpoint or watchpoint that fired and
    // removes a one-shot, whether or not any window is open.
    void OnDebugBreak();

    // Break-on-CPU-exception (EB): the armed mask is a bitmask of 68k vector numbers (0..63).
    // SetExceptionMask arms the core (if running) and stores the mask for the UI + session.
    void SetExceptionMask(uint64_t mask);
    uint64_t GetExceptionMask() const { return m_exceptionMask; }

    // Break-on-beam-position (BL): vpos < 0 means disarmed. Arms the core (if running) and stores
    // the position for the UI + session.
    void SetBeamBreak(int vpos, int hpos = -1);
    int GetBeamVpos() const { return m_beamVpos; }
    int GetBeamHpos() const { return m_beamHpos; }

    // Break-on-disk-DMA (BDSK). Like the beam and exception breaks this is core-side
    // state rather than an address-keyed entry, since it is not expressible as a UAE
    // "f"/"w" command. access < 0 disarms; 0 any, 1 read, 2 write. cyl/side/sector < 0
    // mean "any"; addrHi == 0 means "any address".
    struct DiskBreak
    {
        int access = -1; // -1 disarmed
        int cyl = -1, side = -1, sector = -1;
        uint32_t addrLo = 0, addrHi = 0;
        bool Armed() const { return access >= 0; }
    };
    void SetDiskBreak(const DiskBreak& db);
    const DiskBreak& GetDiskBreak() const { return m_diskBreak; }
    // The MCP set_disk_break tool: false when a running machine's core predates the disk
    // breakpoint exports, else arms (or, access < 0, disarms) it as SetDiskBreak does.
    bool ArmDiskBreak(int access, int cyl, int side, int sector, uint32_t addrLo, uint32_t addrHi);

    // Break-on-KPrintF-text. The rule store lives in AmigaEmulator (which assembles the serial
    // output into lines and does the matching); the Breakpoints window, the AR console and the MCP
    // tools all drive that one store. Returns null when there is no emulator instance to reach.
    KprintfBreakpoints* GetKprintfBreakpoints() const;

    // Call when the emulator is reset (toolbar button or console "reset"). Unlike a stop→start,
    // Reset() only reloads the game (retro_unload_game/retro_load_game); the core dylib stays
    // loaded, so its breakpoint nodes survive — but the CPU re-init clears SPCFLAG_BRK/trace_mode
    // so they stop firing. Re-arm the debug trace; the nodes themselves are still there.
    void NotifyEmulatorReset();

private:
    // A machine to set breakpoints in, and its emulator.
    bool IsMachineRunning() const;
    adm::AmigaEmulator* Emu() const;

    void NotifyEntriesChanged(EntriesChange change)
    {
        if (m_onEntriesChanged)
            m_onEntriesChanged(change);
    }
    std::function<void(EntriesChange)> m_onEntriesChanged;

    // Key for the locally-cached disabled set (not in core; address + type)
    using DisabledKey = std::pair<std::string, std::string>;

    void RefreshFromCore();
    // Allocate slots for a fully-built entry, push it to the core (if running) and cache
    // it. False if no memwatch/bpnode slot is free or the core rejected the command.
    bool InsertEntry(BreakpointEntry entry);
    bool RunCoreCommand(const std::string& uaeCmd);
    // A PC breakpoint is "fo <slot> PC == <addr>" / "fr <slot>". Watchpoints use UAE's memwatch
    // "w <slot> <addr> <size> <flags>" to add and "w <slot>" to remove.
    std::string BuildAddCommand(const BreakpointEntry& e) const;
    std::string BuildRemoveCommand(const BreakpointEntry& e) const;
    // Lowest memwatch slot (0..MEMWATCH_TOTAL-1) not used by an existing watchpoint entry.
    int AllocateWatchpointSlot() const;
    // Highest free bpnode index (BREAKPOINT_TOTAL-1 .. 0) not used by an existing PC
    // breakpoint, excluding any indices in `exclude`.
    int AllocateBreakpointSlot(const std::set<int>& exclude = {}) const;
    // Run the core command(s) to add/remove an entry. A conditional PC breakpoint needs two
    // bpnode commands; any other PC breakpoint and a watchpoint need one. Returns true on
    // success (or when the emulator is not running, treated as deferred success).
    bool IssueAdd(const BreakpointEntry& e);
    bool IssueRemove(const BreakpointEntry& e);
    void ReinjectionToCore();

    // Index of an entry in m_entries by memwatch slot, or -1.
    int FindEntryBySlot(int slot) const;
    // Whether watch entry `e` covers an access of `size` bytes at `addr`: its address pattern
    // when it has one, otherwise an overlap with [address, address + size).
    static bool EntryCoversAccess(const BreakpointEntry& e, uint32_t addr, int size);
    // Resolve a UAE memwatch access mask (if the core exposes it) to a short source name.
    static std::string SourceFromAccessMask(uint32_t accessMask);

    MachineRunControl* m_run = nullptr;

    bool m_needsRefresh = false;
    bool m_wasRunning = false; // used to detect emulator restart for breakpoint re-injection

    // m_entries is rebuilt from "fl" output on each refresh.
    // Enabled entries come from the core; disabled entries come from m_disabledEntries.
    std::vector<BreakpointEntry> m_entries;
    std::set<DisabledKey> m_disabledEntries; // removed from core but cached here

    // Break-on-exception / break-on-beam state (mirrors the core; persisted in the session).
    uint64_t m_exceptionMask = 0;
    int m_beamVpos = -1;
    int m_beamHpos = -1;
    DiskBreak m_diskBreak;

    // Hit tracking
    // Origin per PC breakpoint address ("GDB"); absent means the user set it here. Survives
    // RefreshFromCore, which rebuilds the entry list from UAE and knows nothing host-side.
    std::map<std::string, std::string> m_origins;
    std::map<std::string, uint64_t> m_hitCounts; // key: Normalized address (8-digit hex)
    std::map<std::string, HitInfo> m_lastHit;    // key: Normalized address (8-digit hex)
    std::string m_lastHitAddr;                   // key of the most recent hit (for the status row)

    // Log-mode watchpoint hits. Bounded so a wide read watchpoint left running cannot
    // grow without limit; the oldest entries are dropped first.
    static constexpr size_t kMaxWatchLog = 100000;
    std::deque<WatchpointHit> m_watchLog;
};

// Fills the breakpoint and watchpoint hooks that the console's ArHost and the MCP server's
// McpHost share (templated, like WireRunControlHostHooks: the two hosts are unrelated structs
// with the same field names). The KPrintF rules live in the emulator and are reached through the
// model. Null `bps` leaves every hook answering "nothing".
template <typename Host> void WireBreakpointHostHooks(Host& host, BreakpointModel* bps)
{
    host.addBreakpoint = [bps](uint32_t addr) { return bps && bps->AddBreakpointAt(addr, "PC"); };
    host.addSmartBreakpoint = [bps](uint32_t addr, bool condEnabled, const std::string& reg,
                                    const std::string& oper, uint32_t value, uint32_t mask,
                                    int ignoreCount, bool oneShot) {
        return bps && bps->AddSmartBreakpointAt(addr, condEnabled, reg, oper, value, mask,
                                                ignoreCount, oneShot);
    };
    host.removeBreakpoint = [bps](uint32_t addr) { return bps && bps->RemoveEntryAt(addr, "PC"); };
    host.listBreakpoints = [bps]() {
        return bps ? bps->ListPcBreakpoints() : std::vector<PcBreakpointInfo>{};
    };
    host.clearAllBreakpoints = [bps]() {
        if (bps)
            bps->ClearAllByType("PC");
    };
    // Break-on-KPrintF-text. The rules live in AmigaEmulator (which does the matching against the
    // serial debug output), so the console, MCP and the Breakpoints window all drive one store.
    host.addKprintfBreakpoint = [bps](const std::string& text, KprintfMatch match,
                                      bool caseSensitive, bool oneShot) -> int {
        auto* kp = bps ? bps->GetKprintfBreakpoints() : nullptr;
        return kp ? kp->Add(text, match, caseSensitive, oneShot) : 0;
    };
    host.removeKprintfBreakpoint = [bps](int id) {
        auto* kp = bps ? bps->GetKprintfBreakpoints() : nullptr;
        return kp ? kp->Remove(id) : false;
    };
    host.clearKprintfBreakpoints = [bps]() {
        if (auto* kp = bps ? bps->GetKprintfBreakpoints() : nullptr)
            kp->Clear();
    };
    host.listKprintfBreakpoints = [bps]() {
        auto* kp = bps ? bps->GetKprintfBreakpoints() : nullptr;
        return kp ? kp->Entries() : std::vector<KprintfBreakpoint>{};
    };
    host.addWatchpoint = [bps](uint32_t addr) {
        return bps && bps->AddBreakpointAt(addr, "Write");
    };
    host.removeWatchpoint = [bps](uint32_t addr) {
        return bps && bps->RemoveEntryAt(addr, "Write");
    };
    host.listWatchpoints = [bps]() {
        std::vector<uint32_t> out;
        if (!bps)
            return out;
        for (const auto& e : bps->GetEntries()) {
            if (e.type == "PC")
                continue;
            if (auto addr = ParseHexAddress(e.address))
                out.push_back(*addr);
        }
        return out;
    };
}

// The full watchpoint API (range, read / write / execute, access source, value condition, log
// mode), which the console's ArHost and the MCP server's McpHost both carry.
template <typename Host> void WireWatchpointHostHooks(Host& host, BreakpointModel* bps)
{
    host.addWatchpointFull = [bps](const WatchpointSpec& spec, std::string& outError) -> int {
        if (!bps) {
            outError = "breakpoints unavailable";
            return -1;
        }
        return bps->AddWatchpoint(spec, outError);
    };
    host.removeWatchpointSlot = [bps](int slot) { return bps && bps->RemoveWatchpointSlot(slot); };
    host.listWatchpointsFull = [bps]() {
        if (bps)
            bps->PullMemwatchLog(); // so the hit counts are current
        return bps ? bps->ListWatchpoints() : std::vector<WatchpointInfo>{};
    };
}

} // namespace adm::core
