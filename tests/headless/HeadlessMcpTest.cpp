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

#include <algorithm>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <httplib.h>
#include <nlohmann/json.hpp>

#include "core/AdfWrapper.h"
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

// Saved states through both front ends, which share the machine's store and its restore: one
// saved by the save_state tool is restored by the console's STATE LOAD, and the other way round.
void ExerciseSavedStates(Client& c)
{
    // Somewhere in chip RAM nothing is using this early in a boot. The machine is paused
    // throughout but for the frames run below.
    const char* const addr = "00070000";
    const auto peek = [&]() {
        return c.Tool("read_memory", {{"addr", addr}, {"len", 4}}).value("hex", std::string("?"));
    };
    const auto poke = [&](const char* hex) {
        return c.Tool("write_memory", {{"addr", addr}, {"hex", hex}}).value("ok", false);
    };
    const auto sameHex = [](std::string a, const char* b) {
        std::erase(a, ' ');
        std::transform(a.begin(), a.end(), a.begin(),
                       [](unsigned char ch) { return static_cast<char>(std::toupper(ch)); });
        return a == b;
    };

    // A state is the machine at the start of the current frame, so the marker has to be a
    // frame old before it is in one.
    Check(poke("C0DEF00D"), "write_memory");
    const json aged = RunFor(c, 2);
    Check(aged.value("reached", false), "two frames on", aged.dump());
    Check(sameHex(peek(), "C0DEF00D"), "the marker survives two frames", peek());

    const json saved = c.Tool("save_state", {{"name", "by-tool"}});
    Check(saved.value("ok", false), "save_state", saved.dump());
    const json consoleSave = c.Tool("exec_console", {{"cmd", "STATE SAVE by-console"}});
    Check(consoleSave.dump().find("Saved snapshot 'by-console'") != std::string::npos, "STATE SAVE",
          consoleSave.dump());

    const json listed = c.Tool("list_states");
    int known = 0;
    for (const auto& s : listed.value("states", json::array())) {
        const std::string name = s.value("name", "");
        known += name == "by-tool" || name == "by-console";
    }
    Check(known == 2, "list_states has the tool's state and the console's", listed.dump());
    const json consoleList = c.Tool("exec_console", {{"cmd", "STATE"}});
    Check(consoleList.dump().find("by-tool") != std::string::npos,
          "STATE lists the state the tool saved", consoleList.dump());

    Check(poke("11223344"), "overwrite the marker");
    const json consoleLoad = c.Tool("exec_console", {{"cmd", "STATE LOAD by-tool"}});
    Check(consoleLoad.dump().find("Restored snapshot 'by-tool'") != std::string::npos,
          "STATE LOAD restores the state the tool saved", consoleLoad.dump());
    Check(sameHex(peek(), "C0DEF00D"), "the marker is back after STATE LOAD", peek());

    Check(poke("11223344"), "overwrite the marker again");
    const json loaded = c.Tool("load_state", {{"name", "by-console"}});
    Check(loaded.value("ok", false), "load_state restores the state the console saved",
          loaded.dump());
    Check(sameHex(peek(), "C0DEF00D"), "the marker is back after load_state", peek());

    const json missing = c.Tool("load_state", {{"name", "never-saved"}});
    Check(missing.contains("error"), "load_state refuses a state that does not exist",
          missing.dump());

    // The machine still runs after a restore.
    const json after = RunFor(c, 5);
    Check(after.value("reached", false), "the machine runs on from a restored state", after.dump());

    const json removed = c.Tool("delete_state", {{"name", "by-tool"}});
    Check(removed.value("ok", false), "delete_state", removed.dump());
    const json consoleDelete = c.Tool("exec_console", {{"cmd", "STATE DELETE by-console"}});
    Check(consoleDelete.dump().find("Deleted snapshot 'by-console'") != std::string::npos,
          "STATE DELETE", consoleDelete.dump());
    Check(c.Tool("list_states").value("states", json::array()).empty(), "no states are left");
}

// A named state restored while the frame timeline holds a frame it re-ran (goto_frame) is the
// machine from then on. Before core::Machine the load_state tool left the timeline holding that
// frame, and the next run put it back over the restored machine (public PR #4).
void ExerciseLoadStateAfterSeek(Client& c)
{
    const char* const addr = "00070010";
    const auto peek = [&]() {
        std::string hex =
            c.Tool("read_memory", {{"addr", addr}, {"len", 4}}).value("hex", std::string("?"));
        std::erase(hex, ' ');
        std::transform(hex.begin(), hex.end(), hex.begin(),
                       [](unsigned char ch) { return static_cast<char>(std::toupper(ch)); });
        return hex;
    };
    const auto poke = [&](const char* hex) {
        return c.Tool("write_memory", {{"addr", addr}, {"hex", hex}}).value("ok", false);
    };

    // Recording starts with the main loop's next pass, so the reply to this still says false.
    c.Tool("get_frame_history", {{"record", true}});
    // Frames for the timeline, the marker's long clear in all of them.
    Check(poke("00000000"), "clear the marker");
    const json clear = RunFor(c, 10);
    Check(clear.value("reached", false), "ten recorded frames", clear.dump());
    const json before = c.Tool("get_frame_history");
    const uint64_t seekTo = before.value("newestFrame", uint64_t{0});
    Check(!before.value("empty", true) && seekTo > before.value("oldestFrame", uint64_t{0}),
          "the timeline holds frames", before.dump().substr(0, 300));

    // The marker, a frame old, in a saved state.
    Check(poke("C0DEF00D"), "write the marker");
    const json aged = RunFor(c, 2);
    Check(aged.value("reached", false), "two frames on", aged.dump());
    const json saved = c.Tool("save_state", {{"name", "after-seek"}});
    Check(saved.value("ok", false), "save_state", saved.dump());

    // Back to a frame from before the marker: the timeline now holds the frame it re-ran.
    const json seek = c.Tool("goto_frame", {{"frame", seekTo}});
    Check(seek.value("ok", false), "goto_frame", seek.dump());
    Check(peek() == "00000000", "the seek put the machine back before the marker", peek());

    const json loaded = c.Tool("load_state", {{"name", "after-seek"}});
    Check(loaded.value("ok", false), "load_state after the seek", loaded.dump());
    Check(peek() == "C0DEF00D", "the marker is back after load_state", peek());
    const json ran = RunFor(c, 3);
    Check(ran.value("reached", false), "three frames on from the restored state", ran.dump());
    Check(peek() == "C0DEF00D",
          "the restored state holds once the machine runs (not the seek's frame)", peek());

    c.Tool("delete_state", {{"name", "after-seek"}});
    c.Tool("get_frame_history", {{"record", false}});
}

// The console's LOAD loads a document the way the load_document tool does: what the disk tools
// read is the disk LOAD named, not the one loaded before it (DBG-17).
void ExerciseConsoleLoad(Client& c, const std::filesystem::path& scratch)
{
    const std::filesystem::path a = scratch / "volume-a.adf";
    const std::filesystem::path b = scratch / "volume-b.adf";
    adm::core::AdfHandler init; // CreateBlank is static; a handler runs adfLibInit() first
    const bool made = adm::core::AdfHandler::CreateBlank(a.string(), "VolumeA") &&
                      adm::core::AdfHandler::CreateBlank(b.string(), "VolumeB");
    Check(made, "two blank disks to load");
    if (!made)
        return;
    const auto volume = [&]() {
        return c.Tool("list_disk_files").value("volume", std::string("?"));
    };

    const json loadA = c.Tool("load_document", {{"path", a.string()}});
    Check(loadA.value("ok", false), "load_document A", loadA.dump());
    Check(volume() == "VolumeA", "the disk tools read A after load_document", volume());

    const json loadB = c.Tool("exec_console", {{"cmd", "LOAD " + b.string()}});
    Check(loadB.dump().find("Error") == std::string::npos, "the console's LOAD B", loadB.dump());
    Check(volume() == "VolumeB", "the disk tools read B after the console's LOAD", volume());
    const json docs = c.Tool("list_documents");
    Check(docs.dump().find("volume-b.adf") != std::string::npos, "the document is B", docs.dump());

    // A file that is not there leaves the loaded disk as it was.
    const json missing =
        c.Tool("exec_console", {{"cmd", "LOAD " + (scratch / "no-such.adf").string()}});
    Check(missing.dump().find("Error") != std::string::npos, "LOAD of a missing file fails",
          missing.dump());
    Check(volume() == "VolumeB", "a failed LOAD keeps B", volume());

    // A .uss is a machine to restore, as through load_document, never a document: this one is no
    // state at all, so the import refuses it and B stays the document.
    const std::filesystem::path notAState = scratch / "not-a-state.uss";
    {
        std::ofstream out(notAState, std::ios::binary);
        out << "not a UAE state";
    }
    const json uss = c.Tool("exec_console", {{"cmd", "LOAD " + notAState.string()}});
    Check(uss.dump().find("Error") != std::string::npos, "LOAD of a .uss that is no state fails",
          uss.dump());
    const json docsAfter = c.Tool("list_documents");
    Check(docsAfter.dump().find("volume-b.adf") != std::string::npos,
          "a .uss through LOAD is not opened as the document", docsAfter.dump());
    Check(volume() == "VolumeB", "B is still the disk after the .uss", volume());
}

// Machine after machine in one process, as a user's Start, Stop and Start again builds them: the
// core builds one machine per loaded image, so each needs a fresh one. macOS (and Linux, once a
// thread has run a core thread_local's destructor) kept the closed library loaded, and the second
// start was refused ("a machine already exists").
void ExerciseNextMachines(Client& c)
{
    for (int round = 1; round <= 2; ++round) {
        const std::string which = "machine " + std::to_string(round + 1);
        const json stop = c.Tool("stop");
        Check(stop.value("ok", false) && !stop.value("running", true), which + ": stop",
              stop.dump());
        const json start = c.Tool("start");
        Check(start.value("ok", false) && start.value("running", false), which + ": start",
              start.dump());
        const json ran = RunFor(c, 50);
        Check(ran.value("reached", false), which + " runs its frames", ran.dump());
    }
}

void Exercise(Client& c, const std::filesystem::path& scratch)
{
    Check(c.Status("/tools", false) == 401, "GET /tools without the token is refused");
    const json tools = c.GetJson("/tools");
    bool hasShutdown = false;
    bool hasBreakpoints = false;
    bool hasWindowTools = false;
    for (const auto& t : tools.is_array() ? tools : json::array()) {
        hasShutdown |= t.value("name", "") == "shutdown";
        hasBreakpoints |= t.value("name", "") == "add_breakpoint";
        hasWindowTools |= t.value("name", "") == "list_windows";
    }
    Check(hasShutdown && hasBreakpoints, "the manifest lists shutdown and add_breakpoint",
          std::to_string(tools.is_array() ? tools.size() : 0) + " tools");
    // Peekaboo's own windows are not here, and a tool that works on them says so.
    Check(!hasWindowTools, "the manifest leaves out the window tools");
    const json windows = c.Tool("list_windows");
    Check(windows.value("error", std::string()).find("peekaboo-headless") != std::string::npos,
          "a window tool says this program has no windows", windows.dump());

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

    // What the application kept in its windows, reached here through the same core code: the
    // CPU profile, the logs, frame history and Paula.
    const json trace = c.Tool("set_cpu_trace", {{"enabled", true}});
    Check(trace.value("cpuTrace", false), "set_cpu_trace", trace.dump());
    // Stepped, not run in turbo: turbo suppresses the trace.
    c.Tool("step_frame", {{"count", 2}});
    const json profile = c.Tool("get_profile", {{"view", "instructions"}, {"limit", 8}});
    Check(profile.value("available", false) &&
              !profile.value("instructions", json::array()).empty(),
          "get_profile ranks the traced instructions", profile.dump().substr(0, 300));
    c.Tool("set_cpu_trace", {{"enabled", false}});
    for (const char* name : {"get_blitter_log", "get_disk_log", "get_frame_history",
                             "get_paula_state", "get_checkpoints"}) {
        const json r = c.Tool(name);
        Check(!r.contains("error"), std::string(name) + " answers", r.dump().substr(0, 300));
    }
    ExerciseSavedStates(c);
    ExerciseLoadStateAfterSeek(c);
    ExerciseConsoleLoad(c, scratch);
    ExerciseNextMachines(c);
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
        Exercise(client, scratch);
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
