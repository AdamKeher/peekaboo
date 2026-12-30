#include <gtest/gtest.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <mutex>
#include <set>
#include <string>
#include <thread>

#include <nlohmann/json.hpp>

#include "core/DapServer.h"
#include "core/DapTargetOps.h"
#include "core/LocalListenerPolicy.h"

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

// GdbServerTest takes 12346-12356; ctest runs the two at once, so this range stays clear of it.
constexpr int kTestPort = 12370;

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

    // True once the server has closed the connection: an orderly close, or a reset (a server
    // that closes with unread bytes in its buffer resets). Data that arrives first is counted.
    bool ConnectionClosed(int timeoutMs = 2000)
    {
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
        while (std::chrono::steady_clock::now() < deadline) {
            char c;
            const int n = ::recv(m_sock, &c, 1, 0);
            if (n == 0)
                return true;
            if (n > 0) {
                ++bytesBeforeClose;
                continue;
            }
#ifdef _WIN32
            const int err = WSAGetLastError();
            if (err != WSAETIMEDOUT && err != WSAEWOULDBLOCK)
                return true;
#else
            if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
                return true;
#endif
        }
        return false;
    }

    size_t bytesBeforeClose = 0;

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

TEST(DapServer, AHeaderBlockTakesOnlyDapsOwnTwoFields)
{
    EXPECT_EQ(DapServer::ParseHeaderBlock("Content-Length: 12"), 12);
    EXPECT_EQ(DapServer::ParseHeaderBlock("content-length:7"), 7);
    EXPECT_EQ(DapServer::ParseHeaderBlock(
                  "Content-Length: 7\r\nContent-Type: application/vscode-jsonrpc; charset=utf-8"),
              7);
    EXPECT_EQ(DapServer::ParseHeaderBlock("Content-Type: x\r\nContent-Length:\t9 "), 9);
    // A web page's POST: the request line carries a "content-length:" of its own (DBG-01).
    EXPECT_EQ(DapServer::ParseHeaderBlock(
                  "POST /content-length:2 HTTP/1.1\r\nHost: x\r\nContent-Length: 50"),
              -1);
    EXPECT_EQ(DapServer::ParseHeaderBlock("GET / HTTP/1.1"), -1);
    EXPECT_EQ(DapServer::ParseHeaderBlock("Host: 127.0.0.1\r\nContent-Length: 5"), -1);
    EXPECT_EQ(DapServer::ParseHeaderBlock("Content-Length: 5\r\nOrigin: http://example.com"), -1);
    EXPECT_EQ(DapServer::ParseHeaderBlock("X-Content-Length: 5"), -1);
    EXPECT_EQ(DapServer::ParseHeaderBlock("Content-Length: 5\r\nContent-Length: 5"), -1);
    EXPECT_EQ(DapServer::ParseHeaderBlock("Content-Length: 5x"), -1);
    EXPECT_EQ(DapServer::ParseHeaderBlock("Content-Length: -5"), -1);
    EXPECT_EQ(DapServer::ParseHeaderBlock("Content-Length:"), -1);
    EXPECT_EQ(DapServer::ParseHeaderBlock("Content-Type: x"), -1);
    EXPECT_EQ(DapServer::ParseHeaderBlock(""), -1);
    // Too big is told apart from not DAP: the caller closes either way, and says which.
    EXPECT_GT(DapServer::ParseHeaderBlock("Content-Length: 99999999999999999999999"),
              16LL * 1024 * 1024);
}

TEST(DapServer, AWebPagesPostIsRefusedAndNothingItCarriesRuns)
{
    // A browser's no-cors POST to http://127.0.0.1:<port>/content-length:2 whose body chains
    // initialize and a console command (DBG-01): the connection closes, nothing reaches the
    // handler, and the server takes the next client.
    Fixture fx;
    std::atomic<int> consoleCalls{0};
    DapTargetOps ops = fx.Ops();
    ops.consoleCommand = [&](const std::string&) {
        ++consoleCalls;
        return std::string("ran\n");
    };
    DapServer server;
    server.SetTargetOps(ops);
    ASSERT_TRUE(server.Start(kTestPort + 6)) << server.LastError();
    PumpDriver pump(server);

    const std::string body =
        "{}" +
        DapClient::Frame({{"seq", 1},
                          {"type", "request"},
                          {"command", "initialize"},
                          {"arguments", json::object()}}) +
        DapClient::Frame(
            {{"seq", 2},
             {"type", "request"},
             {"command", "evaluate"},
             {"arguments", {{"expression", ">SM C:/x.bin,0 FF"}, {"context", "repl"}}}});
    {
        DapClient page;
        ASSERT_TRUE(page.Connect(kTestPort + 6));
        page.SendRaw("POST /content-length:2 HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                     "Origin: http://example.com\r\nContent-Type: text/plain\r\n"
                     "Content-Length: " +
                     std::to_string(body.size()) + "\r\n\r\n" + body);
        EXPECT_TRUE(page.ConnectionClosed());
        EXPECT_EQ(page.bytesBeforeClose, 0u); // not one frame answered
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(200)); // let the pump drain anything
    EXPECT_EQ(consoleCalls.load(), 0);

    DapClient editor;
    ASSERT_TRUE(editor.Connect(kTestPort + 6));
    editor.Request("initialize");
    const json resp = editor.ReadUntil("response", "initialize");
    ASSERT_FALSE(resp.is_null());
    EXPECT_TRUE(resp["success"].get<bool>());
    server.Stop();
}

TEST(DapServer, ARequestThatThrowsIsAnsweredAndTheServerCarriesOn)
{
    // DBG-02's backstop: nothing above Pump catches, so an exception out of Handle used to
    // terminate Peekaboo. One the handler's own catch does not take (not a std::exception):
    Fixture fx;
    DapTargetOps ops = fx.Ops();
    ops.cpuName = []() -> std::string { throw 42; };
    DapServer server;
    server.SetTargetOps(ops);
    ASSERT_TRUE(server.Start(kTestPort + 8)) << server.LastError();
    PumpDriver pump(server);

    DapClient client;
    ASSERT_TRUE(client.Connect(kTestPort + 8));
    client.Request("initialize");
    client.ReadUntil("event", "initialized");
    client.Request("threads"); // seq 2
    const json failed = client.ReadUntil("response", "threads");
    ASSERT_FALSE(failed.is_null());
    EXPECT_FALSE(failed["success"].get<bool>());
    EXPECT_EQ(failed["request_seq"], 2);
    // A malformed seq goes through the same framing and is answered too.
    client.SendRaw(DapClient::Frame({{"seq", "3"}, {"type", "request"}, {"command", "cancel"}}));
    const json cancel = client.ReadUntil("response", "cancel");
    ASSERT_FALSE(cancel.is_null());
    EXPECT_EQ(cancel["request_seq"], 0);
    server.Stop();
}

TEST(DapServer, ADroppedClientsQueuedRequestsAreNotAnsweredToTheNextClient)
{
    // DBG-09: requests a client queued before dropping were answered on the socket of whoever
    // connected next, with the old client's request_seq. No pump runs until both have come
    // and gone, as when the main thread is busy for a frame or two.
    Fixture fx;
    DapServer server;
    server.SetTargetOps(fx.Ops());
    ASSERT_TRUE(server.Start(kTestPort + 9)) << server.LastError();

    {
        DapClient old;
        ASSERT_TRUE(old.Connect(kTestPort + 9));
        old.SendRaw(
            DapClient::Frame({{"seq", 100}, {"type", "request"}, {"command", "initialize"}}));
        old.SendRaw(DapClient::Frame({{"seq", 101}, {"type", "request"}, {"command", "threads"}}));
        std::this_thread::sleep_for(std::chrono::milliseconds(250)); // read and queued
    }
    for (int i = 0; i < 200 && server.IsClientConnected(); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    ASSERT_FALSE(server.IsClientConnected());

    DapClient fresh;
    ASSERT_TRUE(fresh.Connect(kTestPort + 9));
    for (int i = 0; i < 200 && !server.IsClientConnected(); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    ASSERT_TRUE(server.IsClientConnected());

    PumpDriver pump(server);
    fresh.Request("initialize"); // seq 1
    const json first = fresh.Read();
    ASSERT_FALSE(first.is_null());
    EXPECT_EQ(first.value("type", ""), "response");
    EXPECT_EQ(first.value("request_seq", 0), 1);
    EXPECT_EQ(first.value("seq", 0), 1); // the new client's numbering starts at 1
    fresh.ReadUntil("event", "initialized");
    fresh.Request("threads"); // seq 2
    ASSERT_FALSE(fresh.ReadUntil("response", "threads").is_null());
    for (const json& m : fresh.seen)
        EXPECT_LT(m.value("request_seq", 0), 100) << m.dump();
    server.Stop();
}

TEST(DapServer, AnHttpRequestLineClosesTheConnectionBeforeItsHeaderEnds)
{
    // The request line alone is enough to tell (DBG-A1): no waiting for a blank line that a
    // slow or crafted request never sends.
    Fixture fx;
    DapServer server;
    server.SetTargetOps(fx.Ops());
    ASSERT_TRUE(server.Start(kTestPort + 7)) << server.LastError();
    PumpDriver pump(server);

    DapClient page;
    ASSERT_TRUE(page.Connect(kTestPort + 7));
    page.SendRaw("GET / HTTP/1.1\r\nHost: 127.0.0.1\r\n");
    EXPECT_TRUE(page.ConnectionClosed());
    server.Stop();
}

TEST(LocalListenerPolicy, AnHttpRequestLineIsToldFromRspAndDap)
{
    using adm::core::listener::ClassifyPreamble;
    using adm::core::listener::Preamble;
    EXPECT_EQ(ClassifyPreamble("POST /content-length:2 HTTP/1.1\r\n"), Preamble::Http);
    EXPECT_EQ(ClassifyPreamble("GET / HTTP/1.1"), Preamble::Http);
    EXPECT_EQ(ClassifyPreamble("OPTIONS * HTTP/1.1"), Preamble::Http);
    EXPECT_EQ(ClassifyPreamble(""), Preamble::NeedMore);
    EXPECT_EQ(ClassifyPreamble("PO"), Preamble::NeedMore);
    EXPECT_EQ(ClassifyPreamble("+$qSupported:swbreak+#c9"), Preamble::Other);
    EXPECT_EQ(ClassifyPreamble("$g#67"), Preamble::Other);
    EXPECT_EQ(ClassifyPreamble("\x03"), Preamble::Other);
    EXPECT_EQ(ClassifyPreamble("Content-Length: 2\r\n\r\n{}"), Preamble::Other);
    EXPECT_EQ(ClassifyPreamble("CONTENT-LENGTH: 2"), Preamble::Other);
    EXPECT_EQ(ClassifyPreamble("C"), Preamble::NeedMore);
    EXPECT_EQ(ClassifyPreamble("ABCDEFGHIJKLMNOPQRSTUVWXYZ"), Preamble::Other);
}

TEST(LocalListenerPolicy, ATokenMatchesOnlyItselfAndNeverWhenUnset)
{
    using adm::core::listener::TokenMatches;
    EXPECT_TRUE(TokenMatches("s3cret", "s3cret"));
    EXPECT_FALSE(TokenMatches("s3cret", "s3cre"));
    EXPECT_FALSE(TokenMatches("s3cret", "s3cret!"));
    EXPECT_FALSE(TokenMatches("s3cret", "S3cret"));
    EXPECT_FALSE(TokenMatches("s3cret", ""));
    EXPECT_FALSE(TokenMatches("", "")); // a token never configured is not "no auth"
}

TEST(LocalListenerPolicy, ConsoleCommandsThatReachTheHostAreNamed)
{
    using adm::core::listener::HostConsoleCommand;
    // Host files whatever the arguments, read the way the console reads them.
    EXPECT_EQ(HostConsoleCommand("SM C:/x.bin,0 FFFF"), "SM");
    EXPECT_EQ(HostConsoleCommand("  lm\tC:/x.bin,0"), "LM");
    EXPECT_EQ(HostConsoleCommand("L game.adf"), "L");
    EXPECT_EQ(HostConsoleCommand("whdload x.lha"), "WHDLOAD");
    // A sub-verb, quoted or not.
    EXPECT_EQ(HostConsoleCommand("SCEN PLAY x.pkscn"), "SCEN PLAY");
    EXPECT_EQ(HostConsoleCommand("scen \"rec\" x.pkscn"), "SCEN REC");
    EXPECT_EQ(HostConsoleCommand("SYM LOAD a.exe"), "SYM LOAD");
    EXPECT_EQ(HostConsoleCommand("HD MOUNT DH0 C:/"), "HD MOUNT");
    EXPECT_EQ(HostConsoleCommand("PR SAVE t.json"), "PR SAVE");
    EXPECT_EQ(HostConsoleCommand("PROFILE EXPORT CHROME p.json"), "PROFILE EXPORT");
    EXPECT_EQ(HostConsoleCommand("TRACE SAVE t.txt"), "TRACE SAVE");
    EXPECT_EQ(HostConsoleCommand("WAVE START NOW w.vcd"), "WAVE START");
    EXPECT_EQ(HostConsoleCommand("AUDREC CORE a.wav"), "AUDREC");
    EXPECT_EQ(HostConsoleCommand("PARALLEL out.bin"), "PARALLEL");
    EXPECT_EQ(HostConsoleCommand("SERIAL LISTEN 0.0.0.0:1234"), "SERIAL");
    EXPECT_EQ(HostConsoleCommand("SWAP DF1: ADD b.adf"), "SWAP ADD");
    EXPECT_EQ(HostConsoleCommand("SWAP INSERT b.adf"), "SWAP INSERT");
    EXPECT_EQ(HostConsoleCommand("XFD D c/run x.bin"), "XFD D");
    EXPECT_EQ(HostConsoleCommand("RIP SAVE 1 m.mod"), "RIP SAVE");
    EXPECT_EQ(HostConsoleCommand("LIVE 0 1 COM3"), "LIVE");
    // The machine only: memory, the debugger, status lines, OFF and STOP.
    for (const char* line : {"d $c00000",    "M 0",
                             "BS $1000",     "R",
                             "SCEN",         "SCEN STOP",
                             "HD",           "PARALLEL",
                             "PARALLEL OFF", "SERIAL",
                             "SERIAL NONE",  "AUDREC STOP",
                             "SWAP NEXT",    "SWAP DF0: 2",
                             "TRACE ON",     "PROFILE",
                             "SYM",          "LIVE",
                             "NETWORK",      "XFD M 0 100",
                             "RIP DISK",     "LIST",
                             "DIR",          "SMC ON",
                             "LOADX",        "",
                             "   "})
        EXPECT_EQ(HostConsoleCommand(line), "") << line;
}

} // namespace
