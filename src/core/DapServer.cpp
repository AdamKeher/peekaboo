#include "DapServer.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <optional>
#include <vector>

#include "JsonRead.h"
#include "LocalListenerPolicy.h"
#include "Logger.h"

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
using dap_socket_t = SOCKET;
constexpr dap_socket_t kDapInvalidSocket = INVALID_SOCKET;
#define ADM_DAP_CLOSESOCKET closesocket
#define ADM_DAP_SHUT_BOTH   SD_BOTH
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>
using dap_socket_t = int;
constexpr dap_socket_t kDapInvalidSocket = -1;
#define ADM_DAP_CLOSESOCKET ::close
#define ADM_DAP_SHUT_BOTH   SHUT_RDWR
#endif

namespace adm::core {

namespace {

using json = nlohmann::json;

// A request larger than this is not a debugger talking: drop the connection.
constexpr size_t kMaxMessageBytes = 16u * 1024u * 1024u;

bool DapWouldBlock()
{
#ifdef _WIN32
    const int err = WSAGetLastError();
    return err == WSAETIMEDOUT || err == WSAEWOULDBLOCK;
#else
    return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
#endif
}

std::string_view TrimBlanks(std::string_view s)
{
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t'))
        s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t'))
        s.remove_suffix(1);
    return s;
}

std::string LowerAscii(std::string_view s)
{
    std::string out(s);
    for (char& c : out)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

// The answer to a request whose handling threw: built from the client's fields without
// throwing again.
DapRequestHandler::Result FailedRequest(const json& request, const std::string& why)
{
    DapRequestHandler::Result r;
    r.messages.push_back({{"type", "response"},
                          {"request_seq", jsonread::ReadOr<int64_t>(request, "seq", 0)},
                          {"command", jsonread::ReadOr(request, "command", "")},
                          {"success", false},
                          {"message", "internal error: " + why}});
    return r;
}

} // namespace

long long DapServer::ParseHeaderBlock(std::string_view block)
{
    constexpr long long kTooBig = static_cast<long long>(kMaxMessageBytes) + 1;
    long long length = -1;
    size_t pos = 0;
    while (pos < block.size()) {
        size_t eol = block.find("\r\n", pos);
        if (eol == std::string_view::npos)
            eol = block.size();
        const std::string_view line = block.substr(pos, eol - pos);
        pos = eol + 2;
        if (line.empty())
            continue;
        const size_t colon = line.find(':');
        if (colon == std::string_view::npos)
            return -1;
        const std::string name = LowerAscii(line.substr(0, colon));
        const std::string_view value = TrimBlanks(line.substr(colon + 1));
        if (name == "content-type")
            continue;
        if (name != "content-length" || length >= 0 || value.empty())
            return -1;
        long long n = 0;
        for (char c : value) {
            if (c < '0' || c > '9')
                return -1;
            if (n < kTooBig)
                n = std::min(n * 10 + (c - '0'), kTooBig);
        }
        length = n;
    }
    return length;
}

// What the socket thread hands the main thread: a request, or a connection coming or going.
// Markers travel in the same queue as requests so the order is never in doubt.
struct DapInbound
{
    enum class Kind { Request, Connected, Disconnected } kind = Kind::Request;
    json request;
    uint64_t gen = 0; // the connection it came from (Impl::clientGen)
};

struct DapNotification
{
    enum class Kind { Stop, Entry } kind = Kind::Stop;
    DapRequestHandler::StopCause cause = DapRequestHandler::StopCause::Break;
    uint32_t addr = 0;
    bool ok = false;
    std::string why;
};

struct DapServer::Impl
{
    std::atomic<dap_socket_t> listenSock{kDapInvalidSocket};
    std::atomic<dap_socket_t> clientSock{kDapInvalidSocket};

    DapRequestHandler handler; // main thread only
    DapTargetOps ops;          // set before Start(), read-only afterwards

    std::mutex queueMutex;
    std::condition_variable queueCv;
    std::deque<DapInbound> inbound;

    std::mutex notifyMutex;
    std::vector<DapNotification> notifications;

    std::mutex sendMutex;
    int64_t seq = 0;
    // Connection generations (DBG-09). The main thread can still be answering a client that
    // has gone - its requests queued, then it dropped - when the next one connects: answers go
    // out only while the connection Pump is serving is the one clientSock holds, so they never
    // reach the next client's socket.
    uint64_t clientGen = 0;  // clientSock's connection, 0 for none; under sendMutex
    uint64_t nextGen = 0;    // socket thread only
    uint64_t servingGen = 0; // main thread only: the connection whose items Pump is handling

#ifdef _WIN32
    bool wsaStarted = false;
#endif
};

DapServer::DapServer() : m_impl(std::make_unique<Impl>()) {}

DapServer::~DapServer() { Stop(); }

void DapServer::SetTargetOps(DapTargetOps ops) { m_impl->ops = std::move(ops); }

std::string DapServer::LastError() const
{
    std::lock_guard<std::mutex> lock(m_errorMutex);
    return m_lastError;
}

bool DapServer::Start(int port)
{
    if (m_running.load())
        return true;
    m_port = port;
    m_stopping.store(false);

#ifdef _WIN32
    if (!m_impl->wsaStarted) {
        WSADATA wsa{};
        if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
            std::lock_guard<std::mutex> lock(m_errorMutex);
            m_lastError = "WSAStartup failed";
            return false;
        }
        m_impl->wsaStarted = true;
    }
#endif

    dap_socket_t s = ::socket(AF_INET, SOCK_STREAM, 0);
    if (s == kDapInvalidSocket) {
        std::lock_guard<std::mutex> lock(m_errorMutex);
        m_lastError = "could not create socket";
        return false;
    }
    int yes = 1;
#ifdef _WIN32
    // Not SO_REUSEADDR: on Windows it lets a second socket bind a port that is already being
    // listened on, so a stale Peekaboo could silently take the debug port (see GdbServer).
    ::setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&yes),
                 sizeof(yes));
#else
    ::setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&yes), sizeof(yes));
#endif

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(port));
    // Loopback only: this port reads and writes emulated memory (LocalListenerPolicy.h, rule 1).
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        ADM_DAP_CLOSESOCKET(s);
        std::lock_guard<std::mutex> lock(m_errorMutex);
        m_lastError = "port " + std::to_string(port) + " is already in use";
        return false;
    }
    if (::listen(s, 1) != 0) {
        ADM_DAP_CLOSESOCKET(s);
        std::lock_guard<std::mutex> lock(m_errorMutex);
        m_lastError = "listen failed on port " + std::to_string(port);
        return false;
    }

    m_impl->listenSock = s;
    m_running.store(true);
    {
        std::lock_guard<std::mutex> lock(m_errorMutex);
        m_lastError.clear();
    }
    m_thread = std::thread([this] { ServerLoop(); });
    Logger::Info("DapServer: listening on 127.0.0.1:{}", port);
    return true;
}

void DapServer::Stop()
{
    if (!m_running.load() && !m_thread.joinable())
        return;
    m_stopping.store(true);
    m_running.store(false);
    {
        std::lock_guard<std::mutex> lock(m_impl->sendMutex);
        dap_socket_t client = m_impl->clientSock.exchange(kDapInvalidSocket);
        if (client != kDapInvalidSocket) {
            ::shutdown(client, ADM_DAP_SHUT_BOTH);
            ADM_DAP_CLOSESOCKET(client);
        }
        m_impl->clientGen = 0;
    }
    dap_socket_t listener = m_impl->listenSock.exchange(kDapInvalidSocket);
    if (listener != kDapInvalidSocket) {
        // On Linux a close does not wake a thread already parked in accept(); a shutdown does.
        ::shutdown(listener, ADM_DAP_SHUT_BOTH);
        ADM_DAP_CLOSESOCKET(listener);
    }
    m_impl->queueCv.notify_all();
    if (m_thread.joinable())
        m_thread.join();
    {
        std::lock_guard<std::mutex> lock(m_impl->queueMutex);
        m_impl->inbound.clear();
    }
    {
        std::lock_guard<std::mutex> lock(m_impl->notifyMutex);
        m_impl->notifications.clear();
    }
    // Not ClientGone: Stop also runs from the destructor, after the views the ops reach are
    // gone. A server stopped with a client attached is Peekaboo shutting down.
    m_impl->handler.Reset();
    m_impl->servingGen = 0;
    m_clientConnected.store(false);
}

void DapServer::NotifyStopped(DapRequestHandler::StopCause cause, uint32_t addr)
{
    if (!m_clientConnected.load())
        return;
    DapNotification n;
    n.kind = DapNotification::Kind::Stop;
    n.cause = cause;
    n.addr = addr;
    std::lock_guard<std::mutex> lock(m_impl->notifyMutex);
    m_impl->notifications.push_back(std::move(n));
}

void DapServer::NotifyEntry(bool ok, uint32_t pc, const std::string& why)
{
    if (!m_clientConnected.load())
        return;
    DapNotification n;
    n.kind = DapNotification::Kind::Entry;
    n.ok = ok;
    n.addr = pc;
    n.why = why;
    std::lock_guard<std::mutex> lock(m_impl->notifyMutex);
    m_impl->notifications.push_back(std::move(n));
}

bool DapServer::SendJson(json msg)
{
    std::lock_guard<std::mutex> lock(m_impl->sendMutex);
    const dap_socket_t client = m_impl->clientSock.load();
    if (client == kDapInvalidSocket || m_impl->clientGen != m_impl->servingGen)
        return false; // no client, or not the one this answer is for
    msg["seq"] = ++m_impl->seq;
    // Replace rather than throw on bad UTF-8: a KPrintF line or a console reply can carry
    // Latin-1 bytes, and one bad byte must not take the session down.
    const std::string body = msg.dump(-1, ' ', false, json::error_handler_t::replace);
    const std::string frame = "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
    size_t sent = 0;
    while (sent < frame.size()) {
        const int n = ::send(client, frame.data() + sent, static_cast<int>(frame.size() - sent), 0);
        if (n <= 0)
            return false;
        sent += static_cast<size_t>(n);
    }
    return true;
}

void DapServer::SendAll(DapRequestHandler::Result& result)
{
    for (auto& m : result.messages)
        SendJson(std::move(m));
    if (result.closeConnection) {
        // The socket thread sees the shutdown as an orderly close and cleans up. Under the
        // mutex, and only the connection that asked: not a socket being closed or reused.
        std::lock_guard<std::mutex> lock(m_impl->sendMutex);
        const dap_socket_t client = m_impl->clientSock.load();
        if (client != kDapInvalidSocket && m_impl->clientGen == m_impl->servingGen)
            ::shutdown(client, ADM_DAP_SHUT_BOTH);
    }
}

void DapServer::Pump(std::chrono::microseconds budget)
{
    if (!m_running.load())
        return;
    const DapTargetOps& ops = m_impl->ops;
    DapRequestHandler& handler = m_impl->handler;
    const auto deadline = std::chrono::steady_clock::now() + budget;

    auto processNotifications = [&]() {
        std::vector<DapNotification> pending;
        {
            std::lock_guard<std::mutex> lock(m_impl->notifyMutex);
            pending.swap(m_impl->notifications);
        }
        for (const auto& n : pending) {
            DapRequestHandler::Result r = n.kind == DapNotification::Kind::Stop
                                              ? handler.OnStopped(n.cause, n.addr, ops)
                                              : handler.OnEntry(n.ok, n.addr, n.why, ops);
            SendAll(r);
        }
    };

    bool polled = false;
    for (;;) {
        std::optional<DapInbound> item;
        {
            std::lock_guard<std::mutex> lock(m_impl->queueMutex);
            if (!m_impl->inbound.empty()) {
                item = std::move(m_impl->inbound.front());
                m_impl->inbound.pop_front();
            }
        }
        if (item) {
            switch (item->kind) {
                case DapInbound::Kind::Connected: {
                    handler.Reset();
                    m_impl->servingGen = item->gen;
                    std::lock_guard<std::mutex> lock(m_impl->notifyMutex);
                    m_impl->notifications.clear();
                    break;
                }
                case DapInbound::Kind::Disconnected: {
                    handler.ClientGone(ops);
                    m_impl->servingGen = 0;
                    std::lock_guard<std::mutex> lock(m_impl->notifyMutex);
                    m_impl->notifications.clear();
                    break;
                }
                case DapInbound::Kind::Request: {
                    // A backstop: whatever a request throws (a client's JSON, a hook) costs that
                    // request, not Peekaboo. Nothing above RunFrame catches (DBG-02).
                    DapRequestHandler::Result r;
                    try {
                        r = handler.Handle(item->request, ops);
                    } catch (const std::exception& e) {
                        Logger::Warn("DapServer: a request threw ({})", e.what());
                        r = FailedRequest(item->request, e.what());
                    } catch (...) {
                        Logger::Warn("DapServer: a request threw");
                        r = FailedRequest(item->request, "unknown exception");
                    }
                    SendAll(r);
                    // Stops the request itself caused (a short source step) go after its
                    // response.
                    processNotifications();
                    break;
                }
            }
            continue;
        }

        processNotifications();
        if (!polled) {
            DapRequestHandler::Result r = handler.Poll(ops);
            SendAll(r);
            polled = true;
        }

        // While the target is halted the client is usually mid-burst (threads, stackTrace,
        // scopes, variables): wait a little for the next request rather than a whole frame.
        const bool halted = ops.isHalted && ops.isHalted();
        if (!m_clientConnected.load() || !halted)
            return;
        if (std::chrono::steady_clock::now() >= deadline)
            return;
        std::unique_lock<std::mutex> lock(m_impl->queueMutex);
        m_impl->queueCv.wait_until(lock, deadline,
                                   [&] { return !m_impl->inbound.empty() || m_stopping.load(); });
        if (m_impl->inbound.empty())
            return;
    }
}

void DapServer::ServerLoop()
{
    while (m_running.load() && !m_stopping.load()) {
        const dap_socket_t listener = m_impl->listenSock.load();
        if (listener == kDapInvalidSocket)
            break;
        sockaddr_in peer{};
#ifdef _WIN32
        int peerLen = sizeof(peer);
#else
        socklen_t peerLen = sizeof(peer);
#endif
        dap_socket_t client = ::accept(listener, reinterpret_cast<sockaddr*>(&peer), &peerLen);
        if (client == kDapInvalidSocket) {
            if (m_stopping.load())
                break;
#ifdef _WIN32
            if (WSAGetLastError() == WSAEINTR)
                continue;
#else
            if (errno == EINTR)
                continue;
#endif
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            continue;
        }

        int yes = 1;
        ::setsockopt(client, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&yes),
                     sizeof(yes));
        // The read timeout only lets this loop notice Stop(); replies are sent by the main
        // thread. The send timeout keeps a client that stops reading from freezing the UI.
#ifdef _WIN32
        DWORD recvMs = 100, sendMs = 2000;
        ::setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&recvMs),
                     sizeof(recvMs));
        ::setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&sendMs),
                     sizeof(sendMs));
#else
        timeval rtv{};
        rtv.tv_usec = 100 * 1000;
        timeval stv{};
        stv.tv_sec = 2;
        ::setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&rtv),
                     sizeof(rtv));
        ::setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&stv),
                     sizeof(stv));
#endif
        // Requests are processed in queue order: all of one connection's, then its
        // Disconnected, then the next one's Connected. Its generation tags every item.
        const uint64_t gen = ++m_impl->nextGen;
        {
            std::lock_guard<std::mutex> lock(m_impl->sendMutex);
            m_impl->seq = 0;
            m_impl->clientSock.store(client);
            m_impl->clientGen = gen;
        }
        {
            std::lock_guard<std::mutex> lock(m_impl->queueMutex);
            m_impl->inbound.push_back({DapInbound::Kind::Connected, {}, gen});
        }
        m_clientConnected.store(true);
        Logger::Info("DapServer: client connected");

        std::string buf;
        std::vector<char> chunk(8192);
        bool closing = false;
        // A browser's request opens with an HTTP request line, a DAP client with its header.
        // Decided on the first bytes (LocalListenerPolicy.h, rule 2); ParseHeaderBlock refuses
        // whatever else is not DAP's.
        bool preambleChecked = false;
        while (m_running.load() && !m_stopping.load() && !closing) {
            const int n = ::recv(client, chunk.data(), static_cast<int>(chunk.size()), 0);
            if (n == 0)
                break;
            if (n < 0) {
                if (!DapWouldBlock())
                    break; // a dead socket, not a timeout (see GdbServer's CLOSE_WAIT note)
                continue;
            }
            buf.append(chunk.data(), static_cast<size_t>(n));
            if (!preambleChecked) {
                const listener::Preamble preamble = listener::ClassifyPreamble(buf);
                if (preamble == listener::Preamble::Http) {
                    Logger::Warn("DapServer: an HTTP request, not a debug adapter; closing the "
                                 "connection");
                    break;
                }
                if (preamble == listener::Preamble::NeedMore)
                    continue;
                preambleChecked = true;
            }
            for (;;) {
                const size_t headerEnd = buf.find("\r\n\r\n");
                if (headerEnd == std::string::npos) {
                    if (buf.size() > 8192)
                        closing = true; // a header that never ends is not DAP
                    break;
                }
                const long long len = ParseHeaderBlock(std::string_view(buf).substr(0, headerEnd));
                if (len < 0) {
                    // Not a DAP header: an HTTP request (a web page posting here) or a stranger.
                    // Nothing more from this connection is read.
                    Logger::Warn("DapServer: a header that is not DAP's (an HTTP request?); "
                                 "closing the connection");
                    closing = true;
                    break;
                }
                if (static_cast<size_t>(len) > kMaxMessageBytes) {
                    Logger::Warn("DapServer: a {} byte message; closing the connection", len);
                    closing = true;
                    break;
                }
                const size_t total = headerEnd + 4 + static_cast<size_t>(len);
                if (buf.size() < total)
                    break; // wait for the rest of the body
                const std::string body = buf.substr(headerEnd + 4, static_cast<size_t>(len));
                buf.erase(0, total);
                try {
                    DapInbound in;
                    in.request = json::parse(body);
                    in.gen = gen;
                    std::lock_guard<std::mutex> lock(m_impl->queueMutex);
                    m_impl->inbound.push_back(std::move(in));
                } catch (const std::exception& e) {
                    Logger::Warn("DapServer: unparseable message ({})", e.what());
                }
                m_impl->queueCv.notify_all();
            }
        }

        {
            std::lock_guard<std::mutex> lock(m_impl->sendMutex); // not mid-send
            dap_socket_t toClose = m_impl->clientSock.exchange(kDapInvalidSocket);
            if (toClose != kDapInvalidSocket)
                ADM_DAP_CLOSESOCKET(toClose);
            m_impl->clientGen = 0;
        }
        m_clientConnected.store(false);
        {
            std::lock_guard<std::mutex> lock(m_impl->queueMutex);
            m_impl->inbound.push_back({DapInbound::Kind::Disconnected, {}, gen});
        }
        m_impl->queueCv.notify_all();
        Logger::Info("DapServer: client disconnected");
    }
}

} // namespace adm::core
