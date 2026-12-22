#include "McpFaultTools.h"
#include "CoreWords.h"

#include <fmt/format.h>

#include "AmigaEmulator.h"
#include "FaultInjection.h"
#include "McpToolHandler.h"

namespace adm::core {

using nlohmann::json;

namespace {

// A native core is told what it lacks, not which PuAE version added it (CoreWords.h).
json Err(const std::string& message) { return json{{"error", CoreWords(message)}}; }

json Listing(const AmigaEmulator& emu)
{
    json r = FaultStatusToJson(emu.GetFaultStatus());
    r["ok"] = true;
    return r;
}

json Inject(const json& args, AmigaEmulator& emu)
{
    const FaultStatus status = emu.GetFaultStatus();
    const std::string kind = args.value("kind", std::string());
    std::string error;
    if (kind == "bus") {
        BusFaultRule rule;
        if (!BusFaultFromJson(args, rule, error))
            return Err(error);
        auto rules = status.bus;
        rules.push_back(rule);
        if (!emu.SetBusFaults(rules, error))
            return Err(error);
        json r = Listing(emu);
        r["added"] = fmt::format("B{}", rules.size());
        return r;
    }
    if (kind == "disk") {
        DiskFaultRule rule;
        if (!DiskFaultFromJson(args, rule, error))
            return Err(error);
        uint64_t seed = status.seed;
        if (args.contains("seed")) {
            if (!args["seed"].is_number_unsigned() &&
                !(args["seed"].is_number_integer() && args["seed"].get<int64_t>() >= 0))
                return Err("seed: a whole number");
            seed = args["seed"].get<uint64_t>();
        }
        auto rules = status.disk;
        rules.push_back(rule);
        if (!emu.SetDiskFaults(rules, seed, error))
            return Err(error);
        json r = Listing(emu);
        r["added"] = fmt::format("D{}", rules.size());
        return r;
    }
    return Err("kind must be bus or disk");
}

json Clear(const json& args, AmigaEmulator& emu)
{
    const FaultStatus status = emu.GetFaultStatus();
    auto bus = status.bus;
    auto disk = status.disk;
    const std::string id = args.value("id", std::string());
    const std::string kind = args.value("kind", std::string("all"));
    if (!id.empty()) {
        const bool isBus = id[0] == 'B' || id[0] == 'b';
        const bool isDisk = id[0] == 'D' || id[0] == 'd';
        const size_t n = id.size() > 1 ? std::strtoul(id.c_str() + 1, nullptr, 10) : 0;
        if ((!isBus && !isDisk) || n < 1 || n > (isBus ? bus.size() : disk.size()))
            return Err(fmt::format("no fault {} (list_faults shows the ids)", id));
        if (isBus)
            bus.erase(bus.begin() + static_cast<long>(n - 1));
        else
            disk.erase(disk.begin() + static_cast<long>(n - 1));
    } else if (kind == "all") {
        bus.clear();
        disk.clear();
    } else if (kind == "bus") {
        bus.clear();
    } else if (kind == "disk") {
        disk.clear();
    } else {
        return Err("kind must be all, bus or disk");
    }
    std::string error;
    if (bus.size() != status.bus.size() && !emu.SetBusFaults(bus, error))
        return Err(error);
    if (disk.size() != status.disk.size() && !emu.SetDiskFaults(disk, status.seed, error))
        return Err(error);
    return Listing(emu);
}

} // namespace

void AppendMcpFaultToolManifest(json& tools)
{
    auto str = [](const char* d) { return json{{"type", "string"}, {"description", d}}; };
    auto num = [](const char* d) { return json{{"type", "number"}, {"description", d}}; };
    auto addr = [](const char* d) {
        return json{{"type", json::array({"integer", "string"})}, {"description", d}};
    };
    tools.push_back(
        {{"name", "inject_fault"},
         {"description",
          "Fault injection. kind \"bus\": CPU accesses to [start, end) - data reads, data writes "
          "and/or instruction fetches - raise the CPU's bus error (vector 2), as a faulting device "
          "would; DMA is never faulted, nor the exception vector fetch. kind \"disk\": seeded, "
          "repeatable floppy faults on the disk DMA paths: corrupt (a word delivered to memory "
          "with one bit flipped), nosync (a sync mark lost: neither the word sync nor a "
          "trackdisk that searches for $4489 itself finds it), dropwrite (a DMA write that "
          "does not land: the track reads back as it was). rate is the share of events that "
          "fault (0..1); every event a rule covers draws from one generator seeded by seed, so "
          "the same seed gives the same faults, and rewind and reverse execution replay them. "
          "Adding a rule sets that kind's rules again: their hit counts restart, and so does the "
          "generator. Needs core 1.131.2. Returns the list_faults listing."},
         {"inputSchema",
          {{"type", "object"},
           {"properties",
            {{"kind",
              {{"type", "string"},
               {"enum", json::array({"bus", "disk"})},
               {"description", "what to inject"}}},
             {"start", addr("bus: the first faulting address (integer or hex string \"$BFE001\")")},
             {"end", addr("bus: one past the last faulting address")},
             {"length", num("bus: instead of end, the range's length in bytes")},
             {"access",
              {{"type", json::array({"array", "string"})},
               {"items", {{"type", "string"}, {"enum", json::array({"read", "write", "fetch"})}}},
               {"description", "bus: which CPU accesses fault, [\"read\",\"write\",\"fetch\"] "
                               "or letters \"RWX\" (default read and write)"}}},
             {"fault",
              {{"type", "string"},
               {"enum", json::array({"corrupt", "nosync", "dropwrite"})},
               {"description", "disk: which fault"}}},
             {"rate", num("disk: the share of events that fault, 0..1 (default 1)")},
             {"drive", num("disk: 0-3 (default any)")},
             {"cylinder", num("disk: one cylinder only")},
             {"cylinders",
              {{"type", "array"},
               {"description", "disk: [first, last] cylinders (last may be null: to the end)"}}},
             {"side", num("disk: 0 or 1 (default either)")},
             {"seed", num("disk: reseed the generator (default: keep the current seed)")}}},
           {"required", json::array({"kind"})}}}});
    tools.push_back(
        {{"name", "list_faults"},
         {"description", "The fault injection rules armed (inject_fault), each with its id (B1.. "
                         "bus, D1.. disk) and hit count, the floppy seed, and the last bus error "
                         "raised (address, the PC of the instruction, read/write/fetch, total)."},
         {"inputSchema", {{"type", "object"}, {"properties", json::object()}}}});
    tools.push_back(
        {{"name", "clear_faults"},
         {"description", "Remove fault injection rules: one by id (\"B2\", \"D1\"), every rule of "
                         "a kind, or all (the default). Returns the list_faults listing."},
         {"inputSchema",
          {{"type", "object"},
           {"properties",
            {{"id", str("one rule, as list_faults names it")},
             {"kind",
              {{"type", "string"},
               {"enum", json::array({"all", "bus", "disk"})},
               {"description", "without id: which rules (default all)"}}}}}}}});
}

std::optional<json> DispatchMcpFaultTool(const std::string& name, const json& args,
                                         const McpHost& host)
{
    if (name != "inject_fault" && name != "list_faults" && name != "clear_faults")
        return std::nullopt;
    AmigaEmulator* emu = host.emulator ? host.emulator() : nullptr;
    if (!emu)
        return Err("emulator not available");
    if (!emu->HasFaultInjection())
        return Err("the loaded core has no fault injection (PuAE 1.131.2 or later)");
    if (name == "list_faults")
        return Listing(*emu);
    if (name == "clear_faults")
        return Clear(args, *emu);
    return Inject(args, *emu);
}

} // namespace adm::core
