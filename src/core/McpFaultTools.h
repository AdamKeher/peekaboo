#pragma once

#include <optional>
#include <string>

#include <nlohmann/json.hpp>

namespace adm::core {

struct McpHost;

// Fault injection over MCP (core/FaultInjection.h, core 1.131.2): inject_fault adds a bus error
// range or a floppy fault rule, list_faults shows them with their hit counts and the last bus
// error, clear_faults removes some or all.

void AppendMcpFaultToolManifest(nlohmann::json& tools);

// nullopt when the name is not one of these tools.
std::optional<nlohmann::json> DispatchMcpFaultTool(const std::string& name,
                                                   const nlohmann::json& args, const McpHost& host);

} // namespace adm::core
