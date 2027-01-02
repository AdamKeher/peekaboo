#include "McpServer.h"

#include <algorithm>

#include <httplib.h>
#include <chrono>

#include "LocalListenerPolicy.h"
#include "Logger.h"
#include "PathUtf8.h"

namespace adm {
namespace core {

namespace {

int64_t SteadyMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// A tool call being answered: counted while it is, and its answer stamped as the client's last
// word, so the idle span starts when the call ends rather than when it arrived.
class ToolCallInFlight
{
public:
    ToolCallInFlight(std::atomic<int>& count, std::atomic<int64_t>& lastClientMs)
        : m_count(count), m_lastClientMs(lastClientMs)
    {
        m_count.fetch_add(1);
    }
    ~ToolCallInFlight()
    {
        // Stamped before the count drops, so HasClient() never sees neither.
        m_lastClientMs.store(SteadyMs());
        m_count.fetch_sub(1);
    }
    ToolCallInFlight(const ToolCallInFlight&) = delete;
    ToolCallInFlight& operator=(const ToolCallInFlight&) = delete;

private:
    std::atomic<int>& m_count;
    std::atomic<int64_t>& m_lastClientMs;
};

} // namespace

struct McpServer::Impl
{
    httplib::Server server;
};

bool McpServer::HasClient() const
{
    if (!m_running.load())
        return false;
    if (m_toolCallsInFlight.load() > 0)
        return true;
    const int64_t last = m_lastClientMs.load();
    return last >= 0 && SteadyMs() - last < m_clientIdleMs;
}

McpServer::McpServer() : m_impl(std::make_unique<Impl>()) {}

McpServer::~McpServer() { Stop(); }

void McpServer::Start(int port, const std::string& token)
{
    if (m_running.load())
        return;

    m_port = port;
    m_token = token;
    auto& srv = m_impl->server;

    // Localhost only, but still gate on a shared token so other local processes can't drive the
    // emulator. Token comes via the X-Peekaboo-Token header or a ?token= query parameter.
    auto authorized = [this](const httplib::Request& req) {
        // Fail closed: an empty token means configuration went wrong, not "no auth required" —
        // this server grants full emulator/memory control. TokenMatches refuses an empty
        // expected token, and compares in constant time (LocalListenerPolicy.h, rule 3).
        std::string tok = req.get_header_value("X-Peekaboo-Token");
        if (tok.empty())
            tok = req.get_param_value("token");
        if (!listener::TokenMatches(m_token, tok))
            return false;
        m_lastClientMs.store(SteadyMs());
        return true;
    };

    // A page in a browser - a local HTML file (Origin "null"), say - can use the API too, but
    // only with the token. The browser's preflight carries no token (it never carries custom
    // headers), so it is answered for any origin: all it grants is permission to ASK. The real
    // request then has to be authorized, and only an authorized response carries
    // Access-Control-Allow-Origin, so a page without the token cannot read anything - and
    // cannot do anything either, since an unauthorized request executes nothing.
    auto preflight = [](const httplib::Request& req, httplib::Response& res) {
        const std::string origin = req.get_header_value("Origin");
        if (!origin.empty()) {
            res.set_header("Access-Control-Allow-Origin", origin);
            res.set_header("Vary", "Origin");
        }
        res.set_header("Access-Control-Allow-Methods", "GET, POST, OPTIONS");
        res.set_header("Access-Control-Allow-Headers", "Content-Type, X-Peekaboo-Token");
        res.set_header("Access-Control-Max-Age", "600");
        // Chrome's Private Network Access: a request into localhost from a less private
        // context is preflighted with this, and refused without the answer
        if (req.get_header_value("Access-Control-Request-Private-Network") == "true")
            res.set_header("Access-Control-Allow-Private-Network", "true");
        res.status = 204;
    };
    srv.Options("/tools", preflight);
    srv.Options("/tool", preflight);
    auto allowOrigin = [](const httplib::Request& req, httplib::Response& res) {
        const std::string origin = req.get_header_value("Origin");
        if (!origin.empty()) {
            res.set_header("Access-Control-Allow-Origin", origin);
            res.set_header("Vary", "Origin");
        }
    };

    srv.Get("/tools",
            [this, authorized, allowOrigin](const httplib::Request& req, httplib::Response& res) {
                if (!authorized(req)) {
                    res.status = 401;
                    res.set_content(R"({"error":"unauthorized"})", "application/json");
                    return;
                }
                allowOrigin(req, res);
                nlohmann::json manifest = m_manifest ? m_manifest() : nlohmann::json::array();
                res.set_content(manifest.dump(), "application/json");
            });

    srv.Post("/tool", [this, authorized, allowOrigin](const httplib::Request& req,
                                                      httplib::Response& res) {
        if (!authorized(req)) {
            res.status = 401;
            res.set_content(R"({"error":"unauthorized"})", "application/json");
            return;
        }
        allowOrigin(req, res);
        const ToolCallInFlight inFlight(m_toolCallsInFlight, m_lastClientMs);

        nlohmann::json body;
        try {
            body = nlohmann::json::parse(req.body);
        } catch (const std::exception& e) {
            res.status = 400;
            // The parser's message quotes the bytes it read, which need not be UTF-8.
            res.set_content(
                DumpToolJson(nlohmann::json{{"error", std::string("invalid JSON: ") + e.what()}}),
                "application/json");
            return;
        }

        auto request = std::make_shared<Request>();
        request->name = body.value("name", std::string{});
        request->args = body.contains("args") ? body["args"] : nlohmann::json::object();
        if (request->name.empty()) {
            res.status = 400;
            res.set_content(R"({"error":"tool name required"})", "application/json");
            return;
        }

        std::future<nlohmann::json> fut = request->result.get_future();
        {
            std::lock_guard<std::mutex> lk(m_mutex);
            m_pending.push_back(request);
        }

        // Block this httplib worker thread until the main thread drains + fulfils the request,
        // for kRequestTimeoutSeconds or the longer budget a deferred tool asked for.
        const auto waitStart = std::chrono::steady_clock::now();
        while (fut.wait_for(std::chrono::milliseconds(100)) != std::future_status::ready) {
            const int64_t budgetMs =
                std::max<int64_t>(int64_t{kRequestTimeoutSeconds} * 1000, request->budgetMs.load());
            const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - waitStart)
                                    .count();
            if (waited >= budgetMs) {
                res.status = 504;
                res.set_content(R"j({"error":"tool timed out (main thread busy?)"})j",
                                "application/json");
                return;
            }
        }

        try {
            nlohmann::json result = fut.get();
            res.set_content(DumpToolJson(result), "application/json");
        } catch (const std::exception& e) {
            res.status = 500;
            res.set_content(DumpToolJson(nlohmann::json{{"error", e.what()}}), "application/json");
        }
    });

    // Bound here rather than on the server thread, so that when Start() returns the port is
    // known to be ours. Port 0 asks the system for a free one, which Port() then reports.
    // Loopback only (LocalListenerPolicy.h, rule 1).
    if (port == 0)
        m_port = srv.bind_to_any_port(listener::kLoopbackAddress);
    else if (!srv.bind_to_port(listener::kLoopbackAddress, port))
        m_port = -1;
    if (m_port <= 0) {
        Logger::Error("McpServer: failed to bind port {}", port);
        m_port = port;
        return;
    }

    m_running.store(true);
    m_thread = std::thread([this] { ServerLoop(); });
    // Stop() only reaches a server that is already accepting.
    srv.wait_until_ready();
}

void McpServer::Stop()
{
    if (m_impl)
        m_impl->server.stop();
    if (m_thread.joinable())
        m_thread.join();
    m_running.store(false);

    // Fail any in-flight requests so blocked workers (already stopped) and future drains don't
    // leak.
    std::lock_guard<std::mutex> lk(m_mutex);
    for (auto& req : m_pending) {
        try {
            req->result.set_value(nlohmann::json{{"error", "server stopped"}});
        } catch (...) {
            // The promise may already hold a value; second set_value throws — nothing to do.
        }
    }
    m_pending.clear();
}

void McpServer::ServerLoop()
{
    Logger::Info("McpServer: listening on http://127.0.0.1:{}", m_port);
    if (!m_impl->server.listen_after_bind()) {
        Logger::Error("McpServer: failed to listen on port {}", m_port);
        m_running.store(false);
    }
}

void McpServer::DrainPending(const ToolDispatch& dispatch)
{
    std::vector<std::shared_ptr<Request>> batch;
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        batch.swap(m_pending);
    }
    std::vector<std::shared_ptr<Request>> deferred;
    for (auto& req : batch) {
        nlohmann::json result;
        try {
            result = dispatch(req->name, req->args);
        } catch (const std::exception& e) {
            result = nlohmann::json{{"error", e.what()}};
        } catch (...) {
            result = nlohmann::json{{"error", "unknown error"}};
        }
        // The tool is waiting on the emulator, which only advances once this function returns.
        // Leave the worker parked on its future and try again next frame.
        if (result.is_object() && result.value(kRetryKey, false)) {
            if (result.contains(kRetryBudgetKey) && result[kRetryBudgetKey].is_number_integer())
                req->budgetMs.store(std::clamp<int64_t>(result[kRetryBudgetKey].get<int64_t>(), 0,
                                                        int64_t{kMaxDeferredSeconds} * 1000));
            deferred.push_back(req);
            continue;
        }
        try {
            req->result.set_value(std::move(result));
        } catch (...) {
            // promise already satisfied (e.g. server stopped) — ignore
        }
    }
    if (!deferred.empty()) {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_pending.insert(m_pending.begin(), deferred.begin(), deferred.end());
    }
}

std::string DumpToolJson(const nlohmann::json& j, int indent)
{
    return j.dump(indent, ' ', false, nlohmann::json::error_handler_t::replace);
}

std::filesystem::path FindMcpBridge(const std::filesystem::path& programDir)
{
    const std::filesystem::path name = "peekaboo_mcp_bridge.py";
    const auto packaged = programDir / "extras" / "mcp" / name;
    const auto source = programDir.parent_path().parent_path() / "mcp" / name;
    std::error_code ec;
    if (!std::filesystem::is_regular_file(packaged, ec) &&
        std::filesystem::is_regular_file(source, ec))
        return source;
    return packaged;
}

std::string ClaudeDesktopConfig(const std::filesystem::path& bridge, int port,
                                const std::string& token)
{
#ifdef _WIN32
    const char* python = "python"; // python3 is the Microsoft Store's placeholder there
#else
    const char* python = "python3";
#endif
    nlohmann::ordered_json peekaboo;
    peekaboo["command"] = python;
    peekaboo["args"] = nlohmann::ordered_json::array({PathToUtf8(bridge)});
    peekaboo["env"] = {{"PEEKABOO_MCP_URL", "http://127.0.0.1:" + std::to_string(port)},
                       {"PEEKABOO_MCP_TOKEN", token}};
    nlohmann::ordered_json config;
    config["mcpServers"]["peekaboo"] = peekaboo;
    return config.dump(2) + "\n";
}

} // namespace core
} // namespace adm
