#pragma once

#include <atomic>
#include <filesystem>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

namespace adm {
namespace core {

// Local MCP transport for Claude Desktop integration. Serves a tiny JSON-over-HTTP API on
// 127.0.0.1 (the Python stdio bridge in mcp/ speaks MCP and forwards calls here):
//   GET  /tools  -> tool manifest (name/description/inputSchema), the single source of truth
//   POST /tool   -> { "name": "...", "args": {...} } executes a tool and returns its JSON result
//
// The emulator only runs on the main thread, so tool calls cannot touch it from the httplib
// worker threads. Each POST is queued as a request and the worker thread blocks on a future;
// Application::RunFrame() calls DrainPending() on the main thread to execute the tool and fulfil
// the promise. This generalizes PeekabooHttpServer's fire-and-forget queue into a round-trip.
class McpServer
{
public:
    using ToolDispatch =
        std::function<nlohmann::json(const std::string& name, const nlohmann::json& args)>;
    using ManifestFn = std::function<nlohmann::json()>;

    // A tool that has to wait for the emulator cannot block inside DrainPending: the main
    // thread it would block is the one that runs the emulator. Instead it returns a result
    // carrying this key set to true, which re-queues the request for the next frame while the
    // HTTP worker stays parked on its future. The tool is responsible for its own deadline —
    // it must eventually return something without the key, well inside kRequestTimeoutSeconds,
    // or inside the longer budget it asks for with kRetryBudgetKey (milliseconds, at most
    // kMaxDeferredSeconds): run_until_frame {wait:true, timeoutMs} waits as long as asked.
    static constexpr const char* kRetryKey = "__mcp_retry";
    static constexpr const char* kRetryBudgetKey = "__mcp_retry_budget_ms";
    static constexpr int kMaxDeferredSeconds = 1800;

    McpServer();
    ~McpServer();

    McpServer(const McpServer&) = delete;
    McpServer& operator=(const McpServer&) = delete;

    // Manifest provider is invoked on the server thread, so it must be pure / thread-safe
    // (it reads a const tool table; it must not touch the emulator). Set before Start().
    void SetManifestProvider(ManifestFn fn) { m_manifest = std::move(fn); }

    // How long an HTTP worker waits for the main thread to fulfil its request. Bounds the
    // budget any kRetryKey-deferred tool may spend waiting.
    static constexpr int kRequestTimeoutSeconds = 10;

    // Binds 127.0.0.1:port and starts serving; IsRunning() is false afterwards if the port
    // could not be bound. Port 0 takes any free port: Port() says which.
    void Start(int port, const std::string& token);
    void Stop();
    bool IsRunning() const { return m_running.load(); }
    int Port() const { return m_port; }

    // Whether a client is there: a tool call in flight, or an authorized request (the bridge's
    // GET /tools as it attaches, or any tool call) made or answered within the last
    // kClientIdleSeconds. HTTP keeps no connection, so this is all the server can know of one.
    // A call in flight counts however long it runs: run_until_frame can wait out
    // kMaxDeferredSeconds, longer than the idle span, and its caller is still there. A server
    // nobody has called is not a client: the frame-start state capture is armed on this, not on
    // IsRunning() (FrameTimeline).
    static constexpr int kClientIdleSeconds = 600;
    bool HasClient() const;
    // The idle span in milliseconds, kClientIdleSeconds unless a test shortens it. Set it
    // before Start().
    void SetClientIdleMs(int64_t ms) { m_clientIdleMs = ms; }

    // Called every frame on the main thread. Executes queued tool requests via dispatch (which
    // runs on the calling thread) and fulfils their promises.
    void DrainPending(const ToolDispatch& dispatch);

private:
    void ServerLoop();

    struct Request
    {
        std::string name;
        nlohmann::json args;
        std::promise<nlohmann::json> result;
        // How long the worker waits, set by the main thread when a deferred tool asks for more
        // than kRequestTimeoutSeconds. 0 = the default.
        std::atomic<int64_t> budgetMs{0};
    };

    struct Impl;
    std::unique_ptr<Impl> m_impl;

    ManifestFn m_manifest;
    std::string m_token;
    int m_port = 0;
    std::atomic<bool> m_running{false};
    // steady_clock milliseconds of the last authorized request or tool answer; -1 before the
    // first.
    std::atomic<int64_t> m_lastClientMs{-1};
    // Tool calls an HTTP worker is waiting on (POST /tool, from authorization to its answer).
    std::atomic<int> m_toolCallsInFlight{0};
    int64_t m_clientIdleMs = int64_t{kClientIdleSeconds} * 1000;

    std::thread m_thread;
    std::mutex m_mutex;
    std::vector<std::shared_ptr<Request>> m_pending;
};

// A tool's JSON as text: its reply on the wire, its args and result in the activity log, a
// file it writes. Its strings can come from guest memory, a disk's headers or the host's ANSI
// APIs, none of which need be UTF-8, and nlohmann's default dump throws on a byte that is not;
// this one writes U+FFFD for it. Every dump of a tool's data goes through here.
std::string DumpToolJson(const nlohmann::json& j, int indent = -1);

// Where the Python bridge is, for a program in `programDir`: extras/mcp in a package, mcp/ at the
// top of the source for a build in build/<preset>. With neither there, the package's place.
std::filesystem::path FindMcpBridge(const std::filesystem::path& programDir);

// The claude_desktop_config.json that runs `bridge` against the server on `port`.
std::string ClaudeDesktopConfig(const std::filesystem::path& bridge, int port,
                                const std::string& token);

} // namespace core
} // namespace adm
