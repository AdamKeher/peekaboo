#include "ChipChecks.h"

#include <algorithm>

#include <fmt/format.h>

namespace adm::core::chipcheck {

const char* KindKey(int kind)
{
    switch (kind) {
        case Mirror:
            return "mirrorAddress";
        case Absent:
            return "absentRegister";
        case WriteReadOnly:
            return "writeToReadOnly";
        case ReadWriteOnly:
            return "readOfWriteOnly";
        case UnusedBits:
            return "unusedBits";
        case PointerBeyondChip:
            return "pointerBeyondChipRam";
        case ByteWrite:
            return "byteWrite";
        case ByteRead:
            return "byteRead";
        case Unaligned:
            return "unalignedWord";
        case InvalidCia:
            return "invalidCiaAddress";
        case CiaWord:
            return "ciaWordAccess";
        default:
            return "unknown";
    }
}

const char* KindTitle(int kind)
{
    switch (kind) {
        case Mirror:
            return "Mirror address";
        case Absent:
            return "Register not on this chipset";
        case WriteReadOnly:
            return "Write to read-only register";
        case ReadWriteOnly:
            return "Read of write-only register";
        case UnusedBits:
            return "Unused bits set";
        case PointerBeyondChip:
            return "DMA pointer beyond chip RAM";
        case ByteWrite:
            return "Byte write";
        case ByteRead:
            return "Byte read";
        case Unaligned:
            return "Unaligned word access";
        case InvalidCia:
            return "Invalid CIA address";
        case CiaWord:
            return "Word access to a CIA";
        default:
            return "Unknown";
    }
}

const char* KindWhy(int kind)
{
    switch (kind) {
        case Mirror:
            return "Works on some machines only: later Agnus/Alice and accelerator boards decode "
                   "the custom chips more tightly.";
        case Absent:
            return "The register belongs to a newer chipset; on this one the write goes nowhere "
                   "and a read returns bus noise.";
        case WriteReadOnly:
            return "Read-only registers ignore writes; the write usually meant a different "
                   "register.";
        case ReadWriteOnly:
            return "On OCS/ECS the read also writes whatever was last on the bus into the "
                   "register, "
                   "and returns bus noise: the read changes the register.";
        case UnusedBits:
            return "Bits this chipset does not implement; harmless here, but they may mean "
                   "something on a later chipset.";
        case PointerBeyondChip:
            return "DMA can only reach chip RAM; the fetches wrap or read garbage.";
        case ByteWrite:
            return "A 68000 byte write to a custom register puts the byte in both halves of the "
                   "word - rarely what was meant.";
        case ByteRead:
            return "Custom registers are word-wide; a byte read sees half of it.";
        case Unaligned:
            return "Odd-address word accesses split across two registers (68020+ only).";
        case InvalidCia:
            return "Selects both CIAs, or neither, or the wrong half of the bus: behaviour "
                   "differs between models.";
        case CiaWord:
            return "The CIAs are 8-bit: a word access hits both, or the wrong one.";
        default:
            return "";
    }
}

std::string RegisterLabel(const RawEntry& e, const RegNameFn& name)
{
    if (IsCiaKind(e.kind))
        return fmt::format("${:06X}", e.addr & 0xFFFFFFu);
    const std::string n = name ? name(e.reg) : std::string();
    if (n.empty())
        return fmt::format("${:03X}", e.reg);
    return fmt::format("{} (${:03X})", n, e.reg);
}

std::string Describe(const RawEntry& e, const RegNameFn& name)
{
    const std::string reg = RegisterLabel(e, name);
    const char* dir = e.write ? "write" : "read";
    switch (e.kind) {
        case Mirror:
            return fmt::format("{} {} through mirror ${:08X}", reg, dir, e.addr);
        case Absent:
            return fmt::format("{} {}: not on this chipset", reg, dir);
        case WriteReadOnly:
            return fmt::format("write ${:04X} to read-only {}", e.value, reg);
        case ReadWriteOnly:
            return fmt::format("read of write-only {}", reg);
        case UnusedBits:
            return fmt::format("write to {} sets unused bits ${:04X}", reg, e.value);
        case PointerBeyondChip:
            return fmt::format("{} now points at ${:08X}, beyond chip RAM", reg, e.addr);
        case ByteWrite:
            return fmt::format("byte write ${:02X} to {}", e.value & 0xFF, reg);
        case ByteRead:
            return fmt::format("byte read of {}", reg);
        case Unaligned:
            return fmt::format("word {} at odd address ${:08X} ({})", dir, e.addr, reg);
        case InvalidCia:
            return e.write
                       ? fmt::format("CIA write ${:02X} to invalid address {}", e.value & 0xFF, reg)
                       : fmt::format("CIA read of invalid address {}", reg);
        case CiaWord:
            return fmt::format("word {} of CIA address {}", dir, reg);
        default:
            return fmt::format("kind {} at {}", e.kind, reg);
    }
}

std::string FramesLabel(const RawEntry& e)
{
    if (e.firstFrame == e.lastFrame)
        return fmt::format("frame {}", e.firstFrame);
    return fmt::format("frames {}-{}", e.firstFrame, e.lastFrame);
}

void SortByCount(std::vector<RawEntry>& entries)
{
    std::stable_sort(entries.begin(), entries.end(),
                     [](const RawEntry& a, const RawEntry& b) { return a.count > b.count; });
}

nlohmann::json ToJson(const Report& r, const RegNameFn& name,
                      const std::function<std::string(uint32_t)>* describePc, size_t limit)
{
    using nlohmann::json;
    std::vector<RawEntry> sorted = r.entries;
    SortByCount(sorted);
    json byKind = json::object();
    uint64_t accesses = 0;
    for (const auto& e : sorted) {
        auto& slot = byKind[KindKey(e.kind)];
        slot = (slot.is_number() ? slot.get<uint64_t>() : 0) + e.count;
        accesses += e.count;
    }
    json list = json::array();
    for (size_t i = 0; i < sorted.size() && i < limit; ++i) {
        const RawEntry& e = sorted[i];
        json j{{"kind", KindKey(e.kind)},
               {"title", KindTitle(e.kind)},
               {"register", RegisterLabel(e, name)},
               {"source", e.source ? "copper" : "cpu"},
               {"pc", fmt::format("${:08X}", e.pc)},
               {"write", e.write != 0},
               {"size", e.size},
               {"count", e.count},
               {"firstFrame", e.firstFrame},
               {"lastFrame", e.lastFrame},
               {"description", Describe(e, name)}};
        if (e.write)
            j["value"] = fmt::format("${:04X}", e.value);
        if (describePc && *describePc && !e.source)
            j["where"] = (*describePc)(e.pc);
        list.push_back(std::move(j));
    }
    return json{{"on", r.on},
                {"findings", r.entries.size()},
                {"accesses", accesses},
                {"dropped", r.dropped},
                {"byKind", std::move(byKind)},
                {"list", std::move(list)},
                {"truncated", sorted.size() > limit}};
}

} // namespace adm::core::chipcheck
