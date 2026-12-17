#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <mutex>
#include <set>
#include <string>
#include <thread>

#include <nlohmann/json.hpp>

#include "core/DapServer.h"
#include "core/DapTargetOps.h"

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
using dap_test_sock_t = SOCKET;
#define DAP_TEST_CLOSE closesocket
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
using dap_test_sock_t = int;
#ifndef INVALID_SOCKET
#define INVALID_SOCKET (-1)
#endif
#define DAP_TEST_CLOSE ::close
#endif

using adm::core::CodeLocation;
using adm::core::DapBreakAdd;
using adm::core::DapBreakCondition;
using adm::core::DapRequestHandler;
using adm::core::DapServer;
using adm::core::DapTargetOps;
using adm::core::GdbRegs;
using json = nlohmann::json;

namespace {

constexpr int kTestPort = 12347;

// A minimal DAP client: Content-Length framing over a blocking socket.
class DapClient
{
public:
    bool Connect(int port)
    {
        m_sock = ::socket(AF_INET, SOCK_STREAM, 0);
        if (m_sock == INVALID_SOCKET)
            return false;
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(static_cast<uint16_t>(port));
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        for (int attempt = 0; attempt < 100; ++attempt) {
            if (::connect(m_sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0) {
#ifdef _WIN32
                DWORD ms = 50;
                ::setsockopt(m_sock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&ms),
                             sizeof(ms));
#else
                timeval tv{};
                tv.tv_usec = 50 * 1000;
                ::setsockopt(m_sock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tv),
                             sizeof(tv));
#endif
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return false;
    }

    ~DapClient() { Close(); }

    void Close()
    {
        if (m_sock != INVALID_SOCKET)
            DAP_TEST_CLOSE(m_sock);
        m_sock = INVALID_SOCKET;
    }

    void SendRaw(const std::string& s) { ::send(m_sock, s.data(), static_cast<int>(s.size()), 0); }

    static std::string Frame(const json& j)
    {
        const std::string body = j.dump();
        return "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
    }

    void Request(const std::string& command, json args = json::object())
    {
        json req = {{"seq", m_seq++}, {"type", "request"}, {"command", command}};
        if (!args.empty())
            req["arguments"] = std::move(args);
        SendRaw(Frame(req));
    }

    // The next message, or null on timeout or a closed connection.
    json Read(int timeoutMs = 4000)
    {
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
        for (;;) {
            const size_t end = m_buf.find("\r\n\r\n");
            if (end != std::string::npos) {
                const std::string header = m_buf.substr(0, end);
                const size_t at = header.find("Content-Length: ");
                if (at != std::string::npos) {
                    const size_t len = std::stoul(header.substr(at + 16));
                    if (m_buf.size() >= end + 4 + len) {
                        json j = json::parse(m_buf.substr(end + 4, len));
                        m_buf.erase(0, end + 4 + len);
                        return j;
                    }
                }
            }
            if (std::chrono::steady_clock::now() >= deadline)
                return json();
            char chunk[4096];
            const int n = ::recv(m_sock, chunk, sizeof(chunk), 0);
            if (n > 0)
                m_buf.append(chunk, static_cast<size_t>(n));
            else if (n == 0)
                return json(); // closed
        }
    }

    // Messages until one matches; the others are kept in `seen`.
    json ReadUntil(const std::string& type, const std::string& name, int timeoutMs = 4000)
    {
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
        while (std::chrono::steady_clock::now() < deadline) {
            json m = Read(100);
            if (m.is_null())
                continue;
            seen.push_back(m);
            const std::string key = type == "event" ? "event" : "command";
            if (m.value("type", "") == type && m.value(key, "") == name)
                return m;
        }
        return json();
    }

    bool ConnectionClosed(int timeoutMs = 2000)
    {
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
        while (std::chrono::steady_clock::now() < deadline) {
            char c;
            const int n = ::recv(m_sock, &c, 1, 0);
            if (n == 0)
                return true;
        }
        return false;
    }

    std::vector<json> seen;

private:
    dap_test_sock_t m_sock = INVALID_SOCKET;
    std::string m_buf;
    int m_seq = 1;
};

class PumpDriver
{
public:
    explicit PumpDriver(DapServer& server) : m_server(server)
    {
        m_thread = std::thread([this] {
            while (!m_stop.load()) {
                m_server.Pump(std::chrono::milliseconds(2));
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        });
    }
    ~PumpDriver()
    {
        m_stop.store(true);
        if (m_thread.joinable())
            m_thread.join();
    }

private:
    DapServer& m_server;
    std::atomic<bool> m_stop{false};
    std::thread m_thread;
};

struct Fixture
{
    std::atomic<bool> halted{true};
    std::mutex mutex;
    std::set<uint32_t> breakpoints;
    GdbRegs regs;

    DapTargetOps Ops()
    {
        DapTargetOps ops;
        ops.isRunning = [] { return true; };
        ops.isHalted = [this] { return halted.load(); };
        ops.readRegs = [this](GdbRegs& out) {
            out = regs;
            return true;
        };
        ops.cont = [this] { halted.store(false); };
        ops.resolveLocation = [](const std::string& spec) {
            CodeLocation loc;
            if (spec == "main") {
                loc.ok = true;
                loc.addresses = {0x1000};
            }
            return loc;
        };
        ops.addBreakpoint = [this](uint32_t addr, const DapBreakCondition&, std::string&) {
            std::lock_guard<std::mutex> lock(mutex);
            breakpoints.insert(addr);
            return DapBreakAdd::Added;
        };
        ops.removeBreakpoint = [this](uint32_t addr) {
            std::lock_guard<std::mutex> lock(mutex);
            return breakpoints.erase(addr) > 0;
        };
        return ops;
    }

    size_t BreakpointCount()
    {
        std::lock_guard<std::mutex> lock(mutex);
        return breakpoints.size();
    }
};

TEST(DapServer, InitializeOverTheWireIsNumberedAndFramed)
{
    Fixture fx;
    DapServer server;
    server.SetTargetOps(fx.Ops());
    ASSERT_TRUE(server.Start(kTestPort)) << server.LastError();
    PumpDriver pump(server);

    DapClient client;
    ASSERT_TRUE(client.Connect(kTestPort));
    client.Request("initialize", {{"adapterID", "test"}});
    const json resp = client.Read();
    ASSERT_FALSE(resp.is_null());
    EXPECT_EQ(resp["type"], "response");
    EXPECT_EQ(resp["command"], "initialize");
    EXPECT_EQ(resp["request_seq"], 1);
    EXPECT_EQ(resp["seq"], 1);
    const json ev = client.Read();
    EXPECT_EQ(ev["event"], "initialized");
    EXPECT_EQ(ev["seq"], 2);
    server.Stop();
}

TEST(DapServer, SplitAndCoalescedMessagesAreBothParsed)
{
    Fixture fx;
    DapServer server;
    server.SetTargetOps(fx.Ops());
    ASSERT_TRUE(server.Start(kTestPort + 1)) << server.LastError();
    PumpDriver pump(server);

    DapClient client;
    ASSERT_TRUE(client.Connect(kTestPort + 1));
    // One message in two writes.
    const std::string init = DapClient::Frame({{"seq", 1},
                                               {"type", "request"},
                                               {"command", "initialize"},
                                               {"arguments", json::object()}});
    client.SendRaw(init.substr(0, 10));
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    client.SendRaw(init.substr(10));
    EXPECT_EQ(client.ReadUntil("event", "initialized").value("event", ""), "initialized");
    // Two messages in one write.
    client.SendRaw(DapClient::Frame({{"seq", 2}, {"type", "request"}, {"command", "threads"}}) +
                   DapClient::Frame({{"seq", 3}, {"type", "request"}, {"command", "threads"}}));
    const json a = client.ReadUntil("response", "threads");
    const json b = client.ReadUntil("response", "threads");
    EXPECT_EQ(a["request_seq"], 2);
    EXPECT_EQ(b["request_seq"], 3);
    server.Stop();
}

TEST(DapServer, AStopFromTheHostArrivesAsAnEvent)
{
    Fixture fx;
    DapServer server;
    server.SetTargetOps(fx.Ops());
    ASSERT_TRUE(server.Start(kTestPort + 2)) << server.LastError();
    PumpDriver pump(server);

    DapClient client;
    ASSERT_TRUE(client.Connect(kTestPort + 2));
    client.Request("initialize");
    client.ReadUntil("event", "initialized");
    client.Request("attach");
    client.Request("configurationDone");
    client.ReadUntil("event", "stopped"); // attached to a halted machine
    client.Request("continue");
    EXPECT_TRUE(client.ReadUntil("response", "continue")["success"].get<bool>());

    fx.halted.store(true);
    server.NotifyStopped(DapRequestHandler::StopCause::Break, 0);
    const json stopped = client.ReadUntil("event", "stopped");
    ASSERT_FALSE(stopped.is_null());
    EXPECT_EQ(stopped["body"]["threadId"], DapRequestHandler::kThreadId);
    server.Stop();
}

TEST(DapServer, DisconnectClosesAndAnotherClientCanAttach)
{
    Fixture fx;
    DapServer server;
    server.SetTargetOps(fx.Ops());
    ASSERT_TRUE(server.Start(kTestPort + 3)) << server.LastError();
    PumpDriver pump(server);
    {
        DapClient client;
        ASSERT_TRUE(client.Connect(kTestPort + 3));
        client.Request("initialize");
        client.ReadUntil("event", "initialized");
        client.Request("disconnect");
        EXPECT_TRUE(client.ReadUntil("response", "disconnect")["success"].get<bool>());
        EXPECT_TRUE(client.ConnectionClosed());
    }
    DapClient second;
    ASSERT_TRUE(second.Connect(kTestPort + 3));
    second.Request("initialize");
    const json resp = second.ReadUntil("response", "initialize");
    ASSERT_FALSE(resp.is_null());
    EXPECT_EQ(resp["seq"], 1); // a fresh session numbers from one again
    server.Stop();
}

TEST(DapServer, AClientThatVanishesLeavesNoBreakpointsBehind)
{
    Fixture fx;
    DapServer server;
    server.SetTargetOps(fx.Ops());
    ASSERT_TRUE(server.Start(kTestPort + 4)) << server.LastError();
    PumpDriver pump(server);
    {
        DapClient client;
        ASSERT_TRUE(client.Connect(kTestPort + 4));
        client.Request("initialize");
        client.ReadUntil("event", "initialized");
        client.Request("setFunctionBreakpoints",
                       {{"breakpoints", json::array({{{"name", "main"}}})}});
        client.ReadUntil("response", "setFunctionBreakpoints");
        EXPECT_EQ(fx.BreakpointCount(), 1u);
    } // closed without a disconnect request
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (fx.BreakpointCount() != 0 && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    EXPECT_EQ(fx.BreakpointCount(), 0u);
    server.Stop();
}

TEST(DapServer, ASecondServerCannotTakeThePort)
{
    DapServer a, b;
    ASSERT_TRUE(a.Start(kTestPort + 5)) << a.LastError();
    EXPECT_FALSE(b.Start(kTestPort + 5));
    EXPECT_NE(b.LastError().find("in use"), std::string::npos);
    a.Stop();
}

} // namespace
