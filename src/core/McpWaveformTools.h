#pragma once

#include <optional>
#include <string>

#include <nlohmann/json.hpp>

#include "WaveformTypes.h"

namespace adm::core {

struct McpHost;

// record_waveform: the VCD waveform export over MCP (core/WaveformCapture.h) - start a capture
// with a trigger and a bound, see how far it got, stop it.

void AppendMcpWaveformToolManifest(nlohmann::json& tools);

// nullopt when the name is not one of these tools.
std::optional<nlohmann::json>
DispatchMcpWaveformTool(const std::string& name, const nlohmann::json& args, const McpHost& host);

// A status as the tool answers it.
nlohmann::json WaveformStatusJson(const WaveformStatus& s);

} // namespace adm::core
