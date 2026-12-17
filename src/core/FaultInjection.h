#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace adm::core {

// Fault injection (next-ten #3, core 1.131.2, patches/adm_fault.inc and patch 1680).
//
// Bus errors: a CPU access to an address range - a data read, a data write, an instruction
// fetch, as chosen - raises the CPU's bus error, as a missing or faulting device on the bus
// would. DMA is never faulted. Floppy faults: seeded and repeatable, on the disk DMA paths - a
// word delivered to memory with one bit flipped (corrupt), a sync mark lost (nosync: read with
// its last bit wrong, so neither the word sync nor a trackdisk that searches for $4489 itself
// finds it), a write that does not land (dropwrite). One generator, seeded by FaultStatus::seed,
// decides every event a rule covers; its state is in the save state (the ADFI chunk), so a
// restored state draws the same faults again.
//
// The rules are the host's (AmigaEmulator keeps them and arms the core); the hit counts are the
// core's, and restart whenever the rules of that kind are set again.

enum FaultAccess : uint32_t {
    kFaultRead = 1,
    kFaultWrite = 2,
    kFaultFetch = 4,
    kFaultAllAccess = 7,
};

struct BusFaultRule
{
    uint32_t start = 0;
    uint32_t end = 0; // one past the last faulting byte
    uint32_t access = kFaultRead | kFaultWrite;
    uint32_t hits = 0; // from the core

    bool operator==(const BusFaultRule&) const = default;
};

enum class DiskFaultKind : uint32_t {
    Corrupt = 1,   // a word disk DMA delivers to memory, one bit flipped
    NoSync = 2,    // a sync mark lost: neither the word sync nor a reader searching finds it
    DropWrite = 3, // a DMA write does not land on the disk
};

constexpr uint32_t kFaultRateMax = 1000000; // rates are events in a million

struct DiskFaultRule
{
    int drive = -1; // 0-3, -1 any
    DiskFaultKind kind = DiskFaultKind::Corrupt;
    uint32_t ratePpm = kFaultRateMax;
    int cylLo = -1; // -1: from the first cylinder
    int cylHi = -1; // -1: to the last
    int side = -1;  // 0, 1, -1 either
    uint32_t hits = 0;

    bool operator==(const DiskFaultRule&) const = default;
};

struct LastBusFault
{
    uint32_t addr = 0;
    uint32_t pc = 0;     // the instruction that made the access
    uint32_t access = 0; // one kFault* bit
    uint32_t total = 0;  // bus errors raised since the bus rules were set
};

struct FaultStatus
{
    bool supported = false; // the core has fault injection (1.131.2)
    std::vector<BusFaultRule> bus;
    std::vector<DiskFaultRule> disk;
    uint64_t seed = 0;
    LastBusFault last;
};

constexpr size_t kMaxBusFaults = 32;  // ADM_FAULT_BUS_MAX
constexpr size_t kMaxDiskFaults = 16; // ADM_FAULT_DISK_MAX

const char* DiskFaultKindName(DiskFaultKind kind); // "corrupt", "nosync", "dropwrite"
bool LookupDiskFaultKind(const std::string& name, DiskFaultKind& out);

// "R", "RW", "RWX" ... in that order; "-" for none.
std::string FaultAccessLetters(uint32_t access);
// Letters R, W, X (or F for fetch) in any order and case; false on anything else or none.
bool ParseFaultAccess(const std::string& letters, uint32_t& out);

// A rate in events per million as a percentage: "100%", "5%", "0.25%", "0.0001%".
std::string FaultRateText(uint32_t ratePpm);
// "5", "5%", "0.25%" (a percentage) or "1/200" (a fraction) to events per million; false when
// not a number or outside 0..100%.
bool ParseFaultRate(const std::string& text, uint32_t& outPpm);

// One line each, as the console, the window and MCP's text show them.
std::string DescribeBusFault(const BusFaultRule& rule);
std::string DescribeDiskFault(const DiskFaultRule& rule);
std::string DescribeLastBusFault(const LastBusFault& last);

nlohmann::json FaultStatusToJson(const FaultStatus& status);
// MCP's shapes. Bus: {start, end | length, access: ["read","write","fetch"] | "rwx"}.
// Disk: {fault, rate (0..1), drive, cylinders: [lo, hi] | cylinder, side}.
bool BusFaultFromJson(const nlohmann::json& j, BusFaultRule& out, std::string& error);
bool DiskFaultFromJson(const nlohmann::json& j, DiskFaultRule& out, std::string& error);

} // namespace adm::core
