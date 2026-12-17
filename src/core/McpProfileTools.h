#pragma once

#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace adm {
class AmigaEmulator;
}

namespace adm::core {

struct McpHost;
struct ProfileInstr;

// The profile tools that work outside the debugger windows, in the application and headless
// alike: a program's size from its file (size_profile), a CPU profile of a saved state run on
// the side and put back (profile_state), and a per-frame profile streamed to a JSON-lines file
// while the machine runs (profile_stream).
class McpProfileTools
{
public:
    explicit McpProfileTools(const McpHost& host);
    ~McpProfileTools();

    // nullopt when the name is not one of ours.
    std::optional<nlohmann::json> Dispatch(const std::string& name, const nlohmann::json& args);

    static void AppendManifest(nlohmann::json& tools);
    static const std::vector<std::string>& Names();

    // A running stream (profile_state refuses to run under one: the stream would see its frames).
    [[nodiscard]] bool Streaming() const;

private:
    struct Stream;

    nlohmann::json SizeProfileTool(const nlohmann::json& args);
    nlohmann::json ProfileStateTool(const nlohmann::json& args);
    nlohmann::json ProfileStreamTool(const nlohmann::json& args);

    const McpHost& m_host;
    std::shared_ptr<Stream> m_stream;
};

// The CPU trace of the frame the emulator last ran, as profile input.
std::vector<ProfileInstr> ProfileTraceOf(const adm::AmigaEmulator& emu);

} // namespace adm::core
