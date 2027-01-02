#include <gtest/gtest.h>
#include <httplib.h>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include "core/McpServer.h"

// McpServer::HasClient(), which arms the frame-start state capture: a server nobody has called
// has no client, an authorized request makes one, a tool call in flight is one however long it
// runs (run_until_frame waits past the idle span), and its answer starts the idle span afresh.

namespace {

const std::string kToken = "test-token";
constexpr int64_t kIdleMs = 300;

void Wait(std::chrono::milliseconds span) { std::this_thread::sleep_for(span); }

} // namespace

TEST(McpServerClientTest, NobodyCalledIsNoClientAndAnAuthorizedRequestIsOne)
{
    adm::core::McpServer server;
    server.SetManifestProvider([] { return nlohmann::json::array(); });
    server.SetClientIdleMs(kIdleMs);
    server.Start(0, kToken);
    ASSERT_TRUE(server.IsRunning());
    EXPECT_FALSE(server.HasClient());

    httplib::Client client("127.0.0.1", server.Port());
    auto refused = client.Get("/tools", httplib::Headers{{"X-Peekaboo-Token", "nope"}});
    ASSERT_TRUE(refused);
    EXPECT_EQ(refused->status, 401);
    EXPECT_FALSE(server.HasClient());

    auto ok = client.Get("/tools", httplib::Headers{{"X-Peekaboo-Token", kToken}});
    ASSERT_TRUE(ok);
    EXPECT_EQ(ok->status, 200);
    EXPECT_TRUE(server.HasClient());

    Wait(std::chrono::milliseconds(kIdleMs * 3));
    EXPECT_FALSE(server.HasClient());

    server.Stop();
    EXPECT_FALSE(server.HasClient());
}

TEST(McpServerClientTest, ACallInFlightIsAClientAndItsAnswerStartsTheIdleSpan)
{
    adm::core::McpServer server;
    server.SetManifestProvider([] { return nlohmann::json::array(); });
    server.SetClientIdleMs(kIdleMs);
    server.Start(0, kToken);
    ASSERT_TRUE(server.IsRunning());

    // A tool that waits, as run_until_frame {wait:true} does, until it is let go.
    std::atomic<bool> dispatched{false};
    std::atomic<bool> release{false};
    const adm::core::McpServer::ToolDispatch dispatch = [&](const std::string&,
                                                            const nlohmann::json&) {
        dispatched = true;
        if (!release.load())
            return nlohmann::json{{adm::core::McpServer::kRetryKey, true}};
        return nlohmann::json{{"ok", true}};
    };

    std::atomic<bool> answered{false};
    int status = 0;
    std::thread caller([&] {
        httplib::Client client("127.0.0.1", server.Port());
        client.set_read_timeout(30);
        auto r = client.Post("/tool", httplib::Headers{{"X-Peekaboo-Token", kToken}},
                             R"({"name":"wait"})", "application/json");
        status = r ? r->status : -1;
        answered = true;
    });

    // The main thread's part: drain the queue for a while, as a frame loop does.
    const auto drainFor = [&](std::chrono::milliseconds span) {
        const auto end = std::chrono::steady_clock::now() + span;
        while (std::chrono::steady_clock::now() < end) {
            server.DrainPending(dispatch);
            Wait(std::chrono::milliseconds(5));
        }
    };
    for (int i = 0; i < 400 && !dispatched; ++i)
        drainFor(std::chrono::milliseconds(5));
    ASSERT_TRUE(dispatched);

    // Well past the idle span since the call arrived, and it is still waiting: still a client.
    drainFor(std::chrono::milliseconds(kIdleMs * 3));
    EXPECT_FALSE(answered);
    EXPECT_TRUE(server.HasClient());

    release = true;
    for (int i = 0; i < 400 && !answered; ++i)
        drainFor(std::chrono::milliseconds(5));
    caller.join();
    EXPECT_EQ(status, 200);
    // Answered just now: the idle span starts at the answer, not at the call.
    EXPECT_TRUE(server.HasClient());

    Wait(std::chrono::milliseconds(kIdleMs * 3));
    EXPECT_FALSE(server.HasClient());

    server.Stop();
}

// Preferences > Copy Claude Desktop config: the bridge is in extras/mcp in a package and in the
// source's mcp/ for a build; it used to name a mcp/ beside the program, which neither has.
TEST(ClaudeDesktopConfigTest, TheBridgeIsFoundInAPackageAndFromABuild)
{
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / "peekaboo-bridge-test";
    const char* name = "peekaboo_mcp_bridge.py";
    fs::remove_all(root);
    fs::create_directories(root / "package" / "extras" / "mcp");
    fs::create_directories(root / "source" / "mcp");
    fs::create_directories(root / "source" / "build" / "release");
    std::ofstream(root / "package" / "extras" / "mcp" / name) << "#";
    std::ofstream(root / "source" / "mcp" / name) << "#";

    EXPECT_EQ(adm::core::FindMcpBridge(root / "package"),
              root / "package" / "extras" / "mcp" / name);
    EXPECT_EQ(adm::core::FindMcpBridge(root / "source" / "build" / "release"),
              root / "source" / "mcp" / name);
    fs::remove_all(root);
}

// A Windows path's backslashes went in as they were, which is not JSON.
TEST(ClaudeDesktopConfigTest, AWindowsPathIsValidJson)
{
    const std::string path = "C:\\new tools\\extras\\mcp\\bridge.py";
    const auto config =
        nlohmann::json::parse(adm::core::ClaudeDesktopConfig(path, 7475, "abc"), nullptr, false);
    ASSERT_FALSE(config.is_discarded());
    const auto& server = config["mcpServers"]["peekaboo"];
    EXPECT_EQ(server["args"], nlohmann::json::array({path}));
    EXPECT_EQ(server["env"]["PEEKABOO_MCP_URL"], "http://127.0.0.1:7475");
    EXPECT_EQ(server["env"]["PEEKABOO_MCP_TOKEN"], "abc");
#ifdef _WIN32
    EXPECT_EQ(server["command"], "python");
#else
    EXPECT_EQ(server["command"], "python3");
#endif
}
