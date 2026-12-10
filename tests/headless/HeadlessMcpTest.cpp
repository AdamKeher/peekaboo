// End-to-end test of peekaboo-headless: starts it as a child process, as an agent would, and
// drives it over the MCP tool server.
//
//   headless_mcp_test <path to peekaboo-headless>
//
// Checks the process contract (one line on stdout naming the port, the token, the shutdown tool
// and exit status 0) and that a real machine runs, stops on a PC breakpoint and records a
// log-mode watchpoint without stopping - the run control and breakpoints the executable shares
// with the application. Needs the PuAE core next to the executable; boots whatever Kickstart the
// emulation folder has, or AROS.

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <httplib.h>
#include <nlohmann/json.hpp>

#include "core/Subprocess.h"

using nlohmann::json;

namespace {

constexpr const char* kToken = "headless-test-token";
int g_failures = 0;

void Check(bool ok, const std::string& what, const std::string& detail = {})
{
    std::printf("%s  %s%s%s\n", ok ? "PASS" : "FAIL", what.c_str(), detail.empty() ? "" : ": ",
                detail.c_str());
    std::fflush(stdout);
    if (!ok)
        ++g_failures;
}

class Client
{
public:
    explicit Client(int port) : m_http("127.0.0.1", port)
    {
        m_http.set_read_timeout(60, 0);
        m_http.set_connection_timeout(5, 0);
    }

    json Tool(const std::string& name, const json& args = json::object())
    {
        const json body{{"name", name}, {"args", args}};
        auto res =
            m_http.Post("/tool", {{"X-Peekaboo-Token", kToken}}, body.dump(), "application/json");
        if (!res)
            return json{{"error", "no response"}};
        const json reply = json::parse(res->body, nullptr, false);
        return reply.is_discarded() ? json{{"error", "not JSON: " + res->body}} : reply;
    }

    int Status(const std::string& path, bool withToken)
    {
        auto res = withToken ? m_http.Get(path, {{"X-Peekaboo-Token", kToken}}) : m_http.Get(path);
        return res ? res->status : -1;
    }

    json GetJson(const std::string& path)
    {
        auto res = m_http.Get(path, {{"X-Peekaboo-Token", kToken}});
        return res ? json::parse(res->body, nullptr, false) : json();
    }

private:
    httplib::Client m_http;
};

uint32_t ParseHex(const json& v)
{
    return v.is_string() ? static_cast<uint32_t>(std::stoul(v.get<std::string>(), nullptr, 16))
                         : 0u;
}

// Runs the machine on to `frames` past now and says how it stopped.
json RunFor(Client& c, uint64_t frames)
{
    const json status = c.Tool("get_status");
    const uint64_t now = status.value("frameCount", uint64_t{0});
    return c.Tool("run_until_frame", {{"frame", now + frames}, {"wait", true}, {"turbo", true}});
}

void Exercise(Client& c)
{
    Check(c.Status("/tools", false) == 401, "GET /tools without the token is refused");
    const json tools = c.GetJson("/tools");
    bool hasShutdown = false;
    bool hasBreakpoints = false;
    for (const auto& t : tools.is_array() ? tools : json::array()) {
        hasShutdown |= t.value("name", "") == "shutdown";
        hasBreakpoints |= t.value("name", "") == "add_breakpoint";
    }
    Check(hasShutdown && hasBreakpoints, "the manifest lists shutdown and add_breakpoint",
          std::to_string(tools.is_array() ? tools.size() : 0) + " tools");

    const json start = c.Tool("start");
    Check(start.value("ok", false) && start.value("running", false), "start", start.dump());
    if (!start.value("running", false))
        return;

    const json warm = RunFor(c, 100);
    Check(warm.value("reached", false), "run_until_frame reaches its target and pauses",
          warm.dump());

    // A log-mode watchpoint on INTREQ, which every interrupt handler writes to acknowledge:
    // it records each write and the machine keeps running to its target. How long the boot
    // takes before interrupts are on depends on the ROM the profile found (with none, the
    // core's built-in AROS), so run in steps until the log has writes.
    const json wp = c.Tool("add_watchpoint",
                           {{"addr", "DFF09C"}, {"len", 2}, {"access", "w"}, {"mode", "log"}});
    Check(!wp.contains("error"), "add_watchpoint (log mode)", wp.dump());
    json logged;
    json hitList = json::array();
    for (int step = 0; step < 25 && hitList.empty(); ++step) {
        logged = RunFor(c, 40);
        if (!logged.value("reached", false))
            break;
        hitList = c.Tool("get_watchpoint_log").value("hits", json::array());
    }
    Check(logged.value("reached", false), "a log-mode watchpoint does not stop the machine",
          logged.dump());
    Check(!hitList.empty(), "get_watchpoint_log has the writes",
          std::to_string(hitList.size()) + " hits");
    const json removedWp = c.Tool("remove_watchpoint", {{"slot", wp.value("slot", 0)}});
    Check(removedWp.value("ok", false), "remove_watchpoint", removedWp.dump());
    if (hitList.empty())
        return;

    // A breakpoint on the instruction the log caught writing INTREQ: code the machine is known
    // to run every frame, whichever Kickstart the profile found.
    const uint32_t target = ParseHex(hitList.back().value("pc", json("0")));
    char addr[16];
    std::snprintf(addr, sizeof(addr), "%08X", target);
    const json add = c.Tool("add_breakpoint", {{"addr", addr}});
    Check(!add.contains("error"), "add_breakpoint", add.dump());
    const json stop = RunFor(c, 200);
    Check(stop.value("stoppedEarly", false), "the machine stops on the breakpoint", stop.dump());
    const json regs = c.Tool("get_registers");
    Check(ParseHex(regs.value("pc", json("0"))) == target, "PC is at the breakpoint",
          regs.value("pc", std::string("?")));
    const json list = c.Tool("list_breakpoints");
    uint64_t hits = 0;
    for (const auto& b : list.value("breakpoints", json::array()))
        if (ParseHex(b.value("addr", json("0"))) == target)
            hits = b.value("hits", uint64_t{0});
    Check(hits >= 1, "list_breakpoints counts the hit", list.dump());
    const json removed = c.Tool("remove_breakpoint", {{"addr", addr}});
    Check(removed.value("ok", false), "remove_breakpoint", removed.dump());

    const json console = c.Tool("exec_console", {{"cmd", "r"}});
    Check(console.dump().find("PC") != std::string::npos, "exec_console runs a command");
}

} // namespace

int main(int argc, char** argv)
{
    if (argc < 2) {
        std::fprintf(stderr, "usage: headless_mcp_test <path to peekaboo-headless>\n");
        return 2;
    }
    const std::filesystem::path exe = std::filesystem::absolute(argv[1]);
    const auto scratch = std::filesystem::temp_directory_path() / "peekaboo_headless_mcp_test";
    std::error_code ec;
    std::filesystem::remove_all(scratch, ec);
    std::filesystem::create_directories(scratch / "profile", ec);

    std::mutex mutex;
    std::condition_variable announced;
    std::vector<std::string> stdoutLines;
    std::optional<int> exitCode;

    adm::core::Subprocess child;
    adm::core::SubprocessOptions options;
    options.stderrFile = scratch / "stderr.log"; // the log; stdout carries the one line
    std::thread runner([&]() {
        const int code = child.Run(
            {exe.string(), "--mcp-token", kToken, "--profile", (scratch / "profile").string()},
            [&](const std::string& line) {
                std::lock_guard<std::mutex> lock(mutex);
                stdoutLines.push_back(line);
                announced.notify_all();
            },
            options);
        std::lock_guard<std::mutex> lock(mutex);
        exitCode = code;
        announced.notify_all();
    });

    int port = 0;
    {
        std::unique_lock<std::mutex> lock(mutex);
        announced.wait_for(lock, std::chrono::seconds(60),
                           [&]() { return !stdoutLines.empty() || exitCode.has_value(); });
        const std::string prefix = "peekaboo-headless: MCP listening on 127.0.0.1:";
        if (!stdoutLines.empty() && stdoutLines[0].rfind(prefix, 0) == 0)
            port = std::atoi(stdoutLines[0].c_str() + prefix.size());
        Check(port > 0, "stdout announces the port",
              stdoutLines.empty() ? std::string("nothing") : stdoutLines[0]);
    }

    if (port > 0) {
        Client client(port);
        Exercise(client);
        const json bye = client.Tool("shutdown");
        Check(bye.value("ok", false), "shutdown answers", bye.dump());
    } else {
        child.Cancel();
    }

    {
        std::unique_lock<std::mutex> lock(mutex);
        announced.wait_for(lock, std::chrono::seconds(30), [&]() { return exitCode.has_value(); });
    }
    if (!exitCode) {
        child.Cancel();
        Check(false, "the process exits after shutdown");
    } else if (port > 0) {
        Check(*exitCode == 0, "the process exits with status 0", std::to_string(*exitCode));
        Check(stdoutLines.size() == 1, "stdout has exactly one line",
              std::to_string(stdoutLines.size()) + " lines");
    }
    runner.join();

    if (g_failures) {
        std::printf("%d check(s) failed; the process log is %s\n", g_failures,
                    (scratch / "stderr.log").string().c_str());
        return 1;
    }
    std::filesystem::remove_all(scratch, ec);
    std::printf("all checks passed\n");
    return 0;
}
