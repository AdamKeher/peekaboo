#pragma once

#include <optional>
#include <string>

#include <nlohmann/json.hpp>

#include "AmigaEmulator.h"

namespace adm::core {

struct McpHost;

// set_lightpen and set_analog: the light pen / lightgun and the analog sticks over MCP, now or
// at a later frame (atFrame / atSeconds), as set_joystick does for a joystick. The devices
// themselves are chosen with configure_input (portDevices); core/PortDeviceInput.h has the
// pure parts and what PuAE does with them.

void AppendMcpPortDeviceToolManifest(nlohmann::json& tools);

// nullopt when the name is not one of these tools.
std::optional<nlohmann::json>
DispatchMcpPortDeviceTool(const std::string& name, const nlohmann::json& args, const McpHost& host);

// scheduled_input's row for a queued light pen or analog change; nullopt for any other kind.
std::optional<nlohmann::json>
DescribeScheduledPortDeviceInput(const AmigaEmulator::ScheduledInput& in, int width, int height);

} // namespace adm::core
