#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>

#include "DapRequestHandler.h"
#include "DapTargetOps.h"

namespace adm::core {

/**
 * @brief A Debug Adapter Protocol server, so VS Code (or any DAP client) can debug the emulated
 *        program while Peekaboo keeps its own debugger windows live.
 *
 * A client connects to it through launch.json's `debugServer`, whatever its extension: the
 * protocol is the same JSON over TCP every adapter speaks, framed with Content-Length headers.
 *
 * Threading, the GDB server's rules. The socket thread only reads: it parses requests and
 * queues them. Pump() runs on the main thread, the only one allowed to touch the emulator; it
 * hands each request to DapRequestHandler and sends what comes back. Sending from the main
 * thread is what keeps a reply from waiting for the socket thread's next wake-up: a stop
 * produces a burst of requests (threads, stackTrace, scopes, variables), and while the
 * target is halted Pump waits briefly for the next one so the burst completes in one frame.
 *
 * Ownership: an observer of the paused state, never its owner (the two-masters rule). Stops
 * reach it through NotifyStopped from the debug-break callback, the end of a source step and
 * the stop-on-entry handshake - the same places the GDB server hears them - and they are
 * queued, not handled on the spot, because some arrive while a request is still being handled
 * (a short source step ends inside the `next` that began it). Queuing also puts the response
 * on the wire before the event it caused.
 */
class DapServer
{
public:
    /// Default port. GDB is 2346 (Bartman's adapter hardcodes 2345); 2347 keeps Peekaboo's two
    /// debug ports together. Not 4711, VS Code's customary DAP port, which Copperline's docs use
    /// for its own `--dap-listen`: two emulators answering on one port is a lost afternoon.
    static constexpr int kDefaultPort = 2347;

    DapServer();
    ~DapServer();

    DapServer(const DapServer&) = delete;
    DapServer& operator=(const DapServer&) = delete;

    /// Supply the hooks the protocol runs against. Call before Start().
    void SetTargetOps(DapTargetOps ops);

    /// Begin listening on 127.0.0.1:port. Safe to call when already running (no-op).
    bool Start(int port = kDefaultPort);
    void Stop();

    [[nodiscard]] bool IsRunning() const { return m_running.load(); }
    [[nodiscard]] bool IsClientConnected() const { return m_clientConnected.load(); }
    [[nodiscard]] int Port() const { return m_port; }
    [[nodiscard]] std::string LastError() const;

    /// Service queued requests and notifications on the main thread. Call once per frame.
    void Pump(std::chrono::microseconds budget = std::chrono::milliseconds(6));

    /// The machine stopped (debug-break callback, end of a source step). Main thread.
    void NotifyStopped(DapRequestHandler::StopCause cause, uint32_t addr = 0);
    /// The stop-on-entry handshake ended. Main thread.
    void NotifyEntry(bool ok, uint32_t pc, const std::string& why);

    /// The Content-Length of one header block (the text before its blank line), or -1 when the
    /// block is not DAP's. Every line must be `Content-Length: <digits>` or `Content-Type: ...`,
    /// Content-Length exactly once. Anything else - an HTTP request line, `Host:`, `Origin:` -
    /// is a browser or a stranger talking, and the connection is closed: a web page can make
    /// the browser POST to this port, and the old parser took a `content-length:` from anywhere
    /// in the block, the request line included. A length over the message cap comes back as
    /// the cap plus one. Exposed for testing.
    static long long ParseHeaderBlock(std::string_view block);

private:
    void ServerLoop();
    bool SendJson(nlohmann::json msg);
    void SendAll(DapRequestHandler::Result& result);

    struct Impl;
    std::unique_ptr<Impl> m_impl;

    std::thread m_thread;
    std::atomic<bool> m_running{false};
    std::atomic<bool> m_clientConnected{false};
    std::atomic<bool> m_stopping{false};
    int m_port = kDefaultPort;

    mutable std::mutex m_errorMutex;
    std::string m_lastError;
};

} // namespace adm::core
