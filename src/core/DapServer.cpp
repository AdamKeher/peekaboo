#include "DapServer.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <optional>
#include <vector>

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

// The Content-Length of one header block, or -1 when it has none.
long long ContentLength(const std::string& headers)
{
    std::string lower;
    lower.reserve(headers.size());
    for (char c : headers)
        lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    const size_t at = lower.find("content-length:");
    if (at == std::string::npos)
        return -1;
    size_t i = at + 15;
    while (i < lower.size() && (lower[i] == ' ' || lower[i] == '\t'))
        ++i;
    long long n = 0;
    bool any = false;
    while (i < lower.size() && std::isdigit(static_cast<unsigned char>(lower[i]))) {
        n = n * 10 + (lower[i] - '0');
        any = true;
        if (n > static_cast<long long>(kMaxMessageBytes))
            return static_cast<long long>(kMaxMessageBytes) + 1;
        ++i;
    }
    return any ? n : -1;
}

} // namespace

// What the socket thread hands the main thread: a request, or a connection coming or going.
// Markers travel in the same queue as requests so the order is never in doubt.
struct DapInbound
{
    enum class Kind { Request, Connected, Disconnected } kind = Kind::Request;
    json request;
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
    // Loopback only: this port reads and writes emulated memory.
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
    dap_socket_t client = m_impl->clientSock.exchange(kDapInvalidSocket);
    if (client != kDapInvalidSocket)
        ADM_DAP_CLOSESOCKET(client);
    dap_socket_t listener = m_impl->listenSock.exchange(kDapInvalidSocket);
    if (listener != kDapInvalidSocket)
        ADM_DAP_CLOSESOCKET(listener);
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
    if (client == kDapInvalidSocket)
        return false;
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
        // The socket thread sees the shutdown as an orderly close and cleans up.
        const dap_socket_t client = m_impl->clientSock.load();
        if (client != kDapInvalidSocket)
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
                    std::lock_guard<std::mutex> lock(m_impl->notifyMutex);
                    m_impl->notifications.clear();
                    break;
                }
                case DapInbound::Kind::Disconnected: {
                    handler.ClientGone(ops);
                    std::lock_guard<std::mutex> lock(m_impl->notifyMutex);
                    m_impl->notifications.clear();
                    break;
                }
                case DapInbound::Kind::Request: {
                    DapRequestHandler::Result r = handler.Handle(item->request, ops);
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
        {
            std::lock_guard<std::mutex> lock(m_impl->sendMutex);
            m_impl->seq = 0;
        }
        {
            std::lock_guard<std::mutex> lock(m_impl->queueMutex);
            m_impl->inbound.push_back({DapInbound::Kind::Connected, {}});
        }
        m_impl->clientSock.store(client);
        m_clientConnected.store(true);
        Logger::Info("DapServer: client connected");

        std::string buf;
        std::vector<char> chunk(8192);
        bool closing = false;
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
            for (;;) {
                const size_t headerEnd = buf.find("\r\n\r\n");
                if (headerEnd == std::string::npos) {
                    if (buf.size() > 8192)
                        closing = true; // a header that never ends is not DAP
                    break;
                }
                const long long len = ContentLength(buf.substr(0, headerEnd));
                if (len < 0) {
                    Logger::Warn("DapServer: a message with no Content-Length; dropped");
                    buf.erase(0, headerEnd + 4);
                    continue;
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
                    std::lock_guard<std::mutex> lock(m_impl->queueMutex);
                    m_impl->inbound.push_back(std::move(in));
                } catch (const std::exception& e) {
                    Logger::Warn("DapServer: unparseable message ({})", e.what());
                }
                m_impl->queueCv.notify_all();
            }
        }

        dap_socket_t toClose = m_impl->clientSock.exchange(kDapInvalidSocket);
        if (toClose != kDapInvalidSocket) {
            std::lock_guard<std::mutex> lock(m_impl->sendMutex); // not mid-send
            ADM_DAP_CLOSESOCKET(toClose);
        }
        m_clientConnected.store(false);
        {
            std::lock_guard<std::mutex> lock(m_impl->queueMutex);
            m_impl->inbound.push_back({DapInbound::Kind::Disconnected, {}});
        }
        m_impl->queueCv.notify_all();
        Logger::Info("DapServer: client disconnected");
    }
}

} // namespace adm::core
