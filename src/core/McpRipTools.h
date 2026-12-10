#pragma once

#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace adm::core {

struct McpHost;

// xfd-native and prowiz over MCP (core/RipTools.h): which packer crunched a disk file, a host
// file or a stretch of memory; decrunching it (to the reply, a host file, memory or the disk
// in place); splitting a linked executable; and finding music modules and crunched data.
//
// The tools are separate programs, run on their own thread. A call starts the job and parks on
// McpServer::kRetryKey until it has finished, so the main thread never waits for a child.

void AppendMcpRipToolManifest(nlohmann::json& tools);

// nullopt when the name is not one of these tools.
std::optional<nlohmann::json> DispatchMcpRipTool(const std::string& name,
                                                 const nlohmann::json& args, const McpHost& host);

const std::vector<std::string>& McpRipToolNames();

} // namespace adm::core
