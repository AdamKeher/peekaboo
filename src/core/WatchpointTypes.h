#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>

// Shared description of a memory watchpoint, so the MCP layer, the AR console and the
// Breakpoints window all talk about the same thing.
//
// These map onto UAE's memwatch command, "w <slot> <addr> <len> <source> <R/W/I> [V<val>]":
// the watched region is [addr, addr+len), access selects read / write / instruction fetch,
// and source names which agents (CPU, Copper, Blitter, DMA) can trigger it.

namespace adm::core {

// Conditions judged against each ACCESS rather than the watched range (core 1.108.0,
// adm_memwatch_set_ext). UAE's own V compare builds its mask from the range length, which is
// meaningless for a range wider than a long; these use the access width instead.
struct WatchCondition
{
    // A write that leaves the value in memory unchanged does not fire (UAE's "C" flag).
    bool changedOnly = false;
    // The value in memory before the write must equal oldValue. Only memory that can be read
    // back has one: a custom-register write never matches an old-value condition.
    bool oldEnabled = false;
    uint32_t oldValue = 0;
    // ANDed into both the value and the old-value compare.
    uint32_t valueMask = 0xFFFFFFFFu;
    // 0 = any width; otherwise only accesses of exactly 1, 2 or 4 bytes fire.
    int accessSize = 0;
    // Address pattern instead of a range: fires when some byte of the access has
    // (byte & addrMask) == (addr & addrMask). addrMask 0 matches every address, which is what
    // TRAIN uses to find whichever variable goes from 3 lives to 2.
    bool addrMaskEnabled = false;
    uint32_t addrMask = 0xFFFFFFFFu;
    // Host-side: a break caused by an access to one of these addresses resumes at once
    // (TRAIN IGNORE - "not that one, keep looking").
    std::vector<uint32_t> ignoreAddrs;
    // Only accesses made by the instruction at this address fire (UAE memwatch's own "PC"
    // flag, compared with the access's instruction PC). CPU accesses only: a Copper or DMA
    // access never matches.
    bool pcEnabled = false;
    uint32_t pc = 0;

    // Needs adm_memwatch_set_ext: anything beyond what the "w" command can carry.
    [[nodiscard]] bool NeedsCoreExt() const
    {
        return oldEnabled || accessSize != 0 || addrMaskEnabled || valueMask != 0xFFFFFFFFu;
    }
    [[nodiscard]] bool Any() const
    {
        return changedOnly || NeedsCoreExt() || !ignoreAddrs.empty() || pcEnabled;
    }
    [[nodiscard]] bool Ignores(uint32_t addr) const
    {
        return std::find(ignoreAddrs.begin(), ignoreAddrs.end(), addr) != ignoreAddrs.end();
    }
    // The span the core has to watch for an address pattern: every address that can match it on
    // a machine with `addressBits` address lines (24, or 32 for a 68020 or better with 32-bit
    // addressing), [lo, hi] inclusive. The pattern itself then filters each access.
    [[nodiscard]] std::pair<uint32_t, uint32_t> MaskedSpan(uint32_t addr,
                                                           int addressBits = 24) const
    {
        const uint32_t space = addressBits >= 32 ? 0xFFFFFFFFu : 0x00FFFFFFu;
        const uint32_t lo = addr & addrMask & space;
        return {lo, lo | (~addrMask & space)};
    }
};

// What a watchpoint slot's conditions are. Flag values are PKC_WATCH_*'s (AmigaEmulator's
// SetMemwatchExt asserts it).
struct MemwatchExt
{
    static constexpr uint32_t kValue = 0x01;
    static constexpr uint32_t kOld = 0x02;
    static constexpr uint32_t kSize = 0x04;
    static constexpr uint32_t kAddrMask = 0x08;
    uint32_t flags = 0;
    uint32_t value = 0;
    uint32_t oldValue = 0;
    uint32_t valueMask = 0xFFFFFFFFu;
    uint32_t addrMask = 0xFFFFFFFFu;
    uint32_t addrCompare = 0;
    int size = 0;
};

// The core-side half of a watchpoint's conditions. A value condition rides along whenever the
// extension is in use at all: once the slot judges by access width, UAE's V must not also judge
// by range length.
inline MemwatchExt BuildMemwatchExt(const WatchCondition& c, bool valueEnabled, uint32_t value,
                                    uint32_t addr)
{
    MemwatchExt x;
    x.valueMask = c.valueMask;
    if (valueEnabled) {
        x.flags |= MemwatchExt::kValue;
        x.value = value;
    }
    if (c.oldEnabled) {
        x.flags |= MemwatchExt::kOld;
        x.oldValue = c.oldValue;
    }
    if (c.accessSize == 1 || c.accessSize == 2 || c.accessSize == 4) {
        x.flags |= MemwatchExt::kSize;
        x.size = c.accessSize;
    }
    if (c.addrMaskEnabled) {
        x.flags |= MemwatchExt::kAddrMask;
        x.addrMask = c.addrMask;
        x.addrCompare = addr;
    }
    return x;
}

// One line for tables, tooltips and the console: "old=$3 val=$2 .b changed mask=$0".
inline std::string DescribeWatchCondition(const WatchCondition& c, bool valueEnabled,
                                          uint32_t value)
{
    std::string s;
    auto hex = [](uint32_t v) {
        char buf[16];
        snprintf(buf, sizeof(buf), "$%X", v);
        return std::string(buf);
    };
    auto add = [&s](const std::string& part) {
        if (!s.empty())
            s += ' ';
        s += part;
    };
    if (c.oldEnabled)
        add("old=" + hex(c.oldValue));
    if (valueEnabled)
        add("val=" + hex(value));
    if (c.valueMask != 0xFFFFFFFFu)
        add("vmask=" + hex(c.valueMask));
    if (c.changedOnly)
        add("changed");
    if (c.accessSize == 1)
        add(".b");
    else if (c.accessSize == 2)
        add(".w");
    else if (c.accessSize == 4)
        add(".l");
    if (c.addrMaskEnabled)
        add("amask=" + hex(c.addrMask));
    if (c.pcEnabled)
        add("pc=" + hex(c.pc));
    if (!c.ignoreAddrs.empty())
        add("ignoring " + std::to_string(c.ignoreAddrs.size()));
    return s;
}

struct WatchpointSpec
{
    uint32_t addr = 0;
    // Watched region length in bytes. UAE breaks when an access touches any byte in
    // [addr, addr+len), so this is a genuine range, not just an access width.
    uint32_t len = 2;
    bool read = false;
    bool write = true;
    bool exec = false; // instruction fetch ("I") — fires when the CPU executes from here
    // UAE access-source token: CPU, CPUD, CPUI, COP, BLT, DSK, BPL, SPR, AUD, DMA, ALL.
    // CPU is the sensible default: it restricts to CPU accesses, which are the ones with a
    // meaningful break PC.
    std::string source = "CPU";
    // Fire only when the written value matches (UAE's "V <value>").
    bool valueEnabled = false;
    uint32_t value = 0;
    // Log mode: record the hit and keep running instead of stopping. A read watchpoint over
    // a wide range fires constantly, so breaking on every access is unusable; this is what
    // makes "who touches this region?" answerable in one run.
    bool logOnly = false;
    // Stop recording (and disarm) after this many hits. 0 = unlimited.
    uint32_t maxHits = 0;
    // Remove the watchpoint after it first fires (host-side).
    bool oneShot = false;
    // Old value, access width, address pattern, value mask, changed-only, ignored addresses.
    WatchCondition cond;
    // The console command that set it and keeps track of it ("TRAIN"); empty otherwise. Listed
    // back unchanged, so the command finds its own watch by this, not by a slot that another
    // watch may hold since. Not saved in a session.
    std::string tag;

    // "r", "w", "rw", "x", "rwx", ... in the order read/write/exec. Empty if nothing is set.
    std::string AccessString() const
    {
        std::string s;
        if (read)
            s += 'r';
        if (write)
            s += 'w';
        if (exec)
            s += 'x';
        return s;
    }
};

struct WatchpointInfo : WatchpointSpec
{
    int slot = -1; // UAE memwatch slot index
    bool enabled = true;
    uint64_t hits = 0;
};

// A PC breakpoint as the Breakpoints window holds it - list_breakpoints and the console's B.
struct PcBreakpointInfo
{
    uint32_t addr = 0;
    bool enabled = true;
    bool condEnabled = false; // a register condition: (condReg & condMask) condOper condValue
    std::string condReg;
    std::string condOper;
    uint32_t condValue = 0;
    uint32_t condMask = 0xFFFFFFFFu;
    int ignoreCount = 0;  // hits skipped before the first stop
    bool oneShot = false; // removed after it first stops
    uint64_t hits = 0;    // stops counted against it this session
    std::string origin;   // "gdb" when the debugger set it; empty otherwise
};

// One recorded access, for log-mode watchpoints.
struct WatchpointHit
{
    int slot = -1;
    uint32_t pc = 0;    // instruction that performed the access
    uint32_t addr = 0;  // exact address touched
    uint32_t value = 0; // value written (0 for reads)
    int rwi = 0;        // bit0=read, bit1=write, bit2=instruction fetch
    int size = 0;       // access width in bytes
    std::string source; // resolved agent name (CPU/Copper/Blitter/...) when known
    uint64_t frame = 0; // emulated frame the hit was recorded on
    // Beam position of the access: exact from the core's log ring (core 1.106.0), or where
    // the machine stopped - one instruction later - on the older stop-and-resume path.
    // -1 when unknown.
    int vpos = -1;
    int hpos = -1;
    bool beamExact = false;
};

} // namespace adm::core
