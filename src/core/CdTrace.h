#pragma once

#include <cstdint>
#include <string>

#include <nlohmann/json.hpp>

namespace adm::core {

// The CD command trace (core 1.132.0, patches/adm_cdtrace.inc): every Akiko (CD32) command with
// emulated timestamps for the four points in its life - accepted (its last byte and checksum
// came in over TX DMA), executed (the drive ran it), replied (the whole reply is in the guest's
// RX ring) and, for a data read, the first unit (the first sector DMA'd to the guest). A reply no
// command asked for (the media status, a play notification) is a record of its own.
//
// Plain data shared by the emulator, the console's CDTRACE and MCP's get_cd_trace and "cd"
// events; no emulator dependency.

struct CdTraceStamp // 0 cck: not yet
{
    uint64_t cck = 0; // colour clocks since power-on
    uint32_t frame = 0;
    uint16_t vpos = 0;
    uint16_t hpos = 0;
    bool Set() const { return cck != 0; }
};
static_assert(sizeof(CdTraceStamp) == 16, "CdTraceStamp must match adm_cdt_stamp_t");

enum CdTraceFlag : uint8_t {
    kCdTraceChecksum = 1,    // the checksum did not add up
    kCdTraceUnknown = 2,     // a command number the drive does not know
    kCdTraceUnsolicited = 4, // a reply no command asked for
    kCdTraceDataRead = 8,    // a data read: units are sectors
    kCdTraceToc = 16,        // a TOC read: units are TOC entries, one a frame
};

enum CdTraceStage {
    kCdAccepted = 0,
    kCdExecuted = 1,
    kCdReplied = 2,
    kCdFirstUnit = 3,
};

struct CdTraceRecord // wire format of adm_cdtrace_t
{
    uint32_t seq = 0;     // from 1
    uint8_t cmd = 0;      // the command byte: the low nibble is the command, the high a counter
    uint8_t len = 0;      // command bytes kept, the checksum included
    uint8_t replyLen = 0; // the first 16 reply bytes are kept (info's 21 lose their tail)
    uint8_t flags = 0;    // CdTraceFlag
    uint16_t units = 0;
    uint16_t pad = 0;
    uint8_t bytes[16] = {};
    uint8_t reply[16] = {};
    uint32_t pad2 = 0;
    CdTraceStamp t[4];
};
static_assert(sizeof(CdTraceRecord) == 112, "CdTraceRecord must match adm_cdtrace_t");

// What a record is: "read", "play", "led", "subq", "info"... or, for an unsolicited reply,
// "media status" / "play status".
std::string CdTraceName(const CdTraceRecord& r);

// Bytes as "4A.00.12.34" (the checksum included).
std::string CdTraceBytes(const uint8_t* bytes, int len);

// Colour clocks as microseconds at the machine's clock (cckHz: kCckHzPal / kCckHzNtsc).
double CdTraceMicros(uint64_t cck, double cckHz);

// One line for the console: seq, name, the accept frame/beam, and the time to each later stage.
std::string FormatCdTraceLine(const CdTraceRecord& r, double cckHz);

// {seq, command, name, bytes, flags[], reply, units, accepted:{frame,vpos,hpos,cck},
//  executed..., replied..., firstUnit..., latencyUs:{executed, replied, firstUnit}}; stages not
// reached are left out.
nlohmann::json CdTraceToJson(const CdTraceRecord& r, double cckHz);

// The bus error ring (core 1.132.0, patches/adm_fault.inc): every bus error the CPU was given,
// a fault rule's or the machine's own.
struct BusEventRecord // wire format of adm_bus_event_t
{
    uint32_t addr = 0;
    uint32_t pc = 0;
    uint8_t access = 0; // kFaultRead / kFaultWrite / kFaultFetch (FaultInjection.h)
    uint8_t size = 0;   // bytes; 0 another size
    uint8_t injected = 0;
    uint8_t pad = 0;
    uint16_t vpos = 0;
    uint16_t hpos = 0;
    uint32_t frame = 0; // the core's vsync counter
    uint32_t cycle = 0; // colour clocks since power-on, the low 32 bits
};
static_assert(sizeof(BusEventRecord) == 24, "BusEventRecord must match adm_bus_event_t");

// {frame, addr, pc, access, size, injected, beam:{vpos,hpos}}; frame is the host's.
nlohmann::json BusEventToJson(const BusEventRecord& e, uint64_t hostFrame);

} // namespace adm::core
