#pragma once

#include <optional>
#include <string>

#include <nlohmann/json.hpp>

namespace adm::core {

struct McpHost;

// The CD command trace over MCP (core/CdTrace.h, core 1.132.0): get_cd_trace lists the CD32's
// Akiko commands with their emulated times, and can clear the trace. The same records arrive as
// subscribe_events' "cd" events.

void AppendMcpCdTraceToolManifest(nlohmann::json& tools);

// nullopt when the name is not one of these tools.
std::optional<nlohmann::json>
DispatchMcpCdTraceTool(const std::string& name, const nlohmann::json& args, const McpHost& host);

} // namespace adm::core
