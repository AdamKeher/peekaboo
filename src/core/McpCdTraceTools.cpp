#include "McpCdTraceTools.h"
#include "CoreWords.h"

#include "AmigaEmulator.h"
#include "CdTrace.h"
#include "McpToolHandler.h"

namespace adm::core {

using nlohmann::json;

namespace {

// A native core is told what it lacks, not which PuAE version added it (CoreWords.h).
json Err(const std::string& message) { return json{{"error", CoreWords(message)}}; }

} // namespace

void AppendMcpCdTraceToolManifest(json& tools)
{
    tools.push_back(
        {{"name", "get_cd_trace"},
         {"description",
          "The CD32's CD drive commands (Akiko), newest last, with emulated timestamps for each "
          "stage: accepted (the command's last byte and checksum came in over TX DMA), executed "
          "(the drive ran it), replied (the whole reply is in the guest's RX ring) and, for a "
          "data read, firstUnit (the first sector DMA'd to the guest). Each stamp has the frame, "
          "the beam and the colour clock (cck, since power-on); latencyUs gives each stage's "
          "time from acceptance. bytes and reply are the bytes on the wire, checksum included. "
          "A reply no command asked for (the media status, a play notification) is a record of "
          "its own, flagged unsolicited. A data read counts its sectors, a TOC read its TOC "
          "entries. The core keeps the last 64 records. CDTV commands are not traced. Needs core "
          "1.132.0."},
         {"inputSchema",
          {{"type", "object"},
           {"properties",
            {{"count",
              {{"type", "integer"},
               {"description", "the newest N records, 1-64 (default all the core holds)"}}},
             {"clear",
              {{"type", "boolean"}, {"description", "empty the trace after reading it"}}}}}}}});
}

std::optional<json> DispatchMcpCdTraceTool(const std::string& name, const json& args,
                                           const McpHost& host)
{
    if (name != "get_cd_trace")
        return std::nullopt;
    AmigaEmulator* emu = host.emulator ? host.emulator() : nullptr;
    if (!emu)
        return Err("emulator not available");
    if (!emu->HasCdTrace())
        return Err("the loaded core has no CD trace (PuAE 1.132.0 or later)");
    size_t count = 64;
    if (args.contains("count")) {
        if (!args["count"].is_number_integer() || args["count"].get<int64_t>() < 1 ||
            args["count"].get<int64_t>() > 64)
            return Err("count must be between 1 and 64");
        count = args["count"].get<size_t>();
    }
    if (args.contains("clear") && !args["clear"].is_boolean())
        return Err("clear must be true or false");
    const auto records = emu->GetCdTrace();
    const double hz = emu->ColourClockHz();
    json list = json::array();
    const size_t first = records.size() > count ? records.size() - count : 0;
    for (size_t i = first; i < records.size(); ++i)
        list.push_back(CdTraceToJson(records[i], hz));
    json r{{"ok", true}, {"records", list}, {"clockHz", hz}, {"cdDrive", emu->HasCdDrive()}};
    if (records.empty())
        r["note"] = "no CD commands traced: a CD32 sends them once its Kickstart starts the "
                    "drive; CDTV commands are not traced";
    if (args.value("clear", false)) {
        emu->ClearCdTrace();
        r["cleared"] = true;
    }
    return r;
}

} // namespace adm::core
