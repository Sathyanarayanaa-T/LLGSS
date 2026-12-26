#include "net/signaling_server.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <optional>
#include <sstream>
#include <utility>

#include <openssl/ssl.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#pragma comment(lib, "ws2_32.lib")
using SocketHandle = SOCKET;
constexpr SocketHandle kInvalidSocket = INVALID_SOCKET;
inline int CloseSocket(SocketHandle s) { return closesocket(s); }
inline int ShutdownSocket(SocketHandle s) { return shutdown(s, SD_BOTH); }
inline int PollSockets(WSAPOLLFD* fds, unsigned long nfds, int timeout_ms) {
    return WSAPoll(fds, nfds, timeout_ms);
}
#else
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
using SocketHandle = int;
constexpr SocketHandle kInvalidSocket = -1;
inline int CloseSocket(SocketHandle s) { return ::close(s); }
inline int ShutdownSocket(SocketHandle s) { return ::shutdown(s, SHUT_RDWR); }
inline int PollSockets(pollfd* fds, nfds_t nfds, int timeout_ms) {
    return ::poll(fds, nfds, timeout_ms);
}
#endif

#include "net/http_static.hpp"
#include "net/signaling_protocol.hpp"
#include "net/webrtc_transport.hpp"

namespace llgss::net {
namespace {

constexpr std::size_t kMaxHttpHeaderBytes = 16384;
constexpr int kPollTimeoutMs = 100;

#ifdef _WIN32
struct WinsockGuard {
    WinsockGuard() {
        WSADATA wsa{};
        ok = (WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
    }
    ~WinsockGuard() {
        if (ok) WSACleanup();
    }
    bool ok = false;
};

void EnsureWinsockInitialized() {
    static WinsockGuard guard;
}
#else
void EnsureWinsockInitialized() {}
#endif

std::string ToLowerAscii(std::string_view s) {
    std::string out(s);
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    return out;
}

std::vector<std::string> DetectLanIpv4() {
    std::vector<std::string> ips;
#ifndef _WIN32
    ifaddrs* ifaddr = nullptr;
    if (getifaddrs(&ifaddr) != 0 || ifaddr == nullptr) {
        return ips;
    }
    for (ifaddrs* ifa = ifaddr; ifa != nullptr; ifa = ifa->ifa_next) {
        if (ifa->ifa_addr == nullptr || ifa->ifa_addr->sa_family != AF_INET) {
            continue;
        }
        const auto* sa = reinterpret_cast<const sockaddr_in*>(ifa->ifa_addr);
        char buf[INET_ADDRSTRLEN]{};
        if (inet_ntop(AF_INET, &sa->sin_addr, buf, sizeof(buf)) == nullptr) {
            continue;
        }
        std::string ip(buf);
        if (core::IsRfc1918Ipv4(ip) &&
            std::find(ips.begin(), ips.end(), ip) == ips.end()) {
            ips.push_back(std::move(ip));
        }
    }
    freeifaddrs(ifaddr);
#endif
    return ips;
}

std::uintptr_t ToUintPtr(SocketHandle s) noexcept {
    return static_cast<std::uintptr_t>(s);
}

SocketHandle FromUintPtr(std::uintptr_t v) noexcept {
    return static_cast<SocketHandle>(v);
}

SocketHandle CreateListenSocket(const std::string& bind_address,
                                uint16_t requested_port,
                                uint16_t& out_bound_port) {
    SocketHandle sock = ::socket(AF_INET, SOCK_STREAM, 0);
    if (sock == kInvalidSocket) {
        return kInvalidSocket;
    }

    int yes = 1;
#ifdef _WIN32
    ::setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&yes), sizeof(yes));
#else
    ::setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
#endif

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(requested_port);
    if (bind_address.empty() || bind_address == "0.0.0.0") {
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
    } else if (::inet_pton(AF_INET, bind_address.c_str(), &addr.sin_addr) != 1) {
        CloseSocket(sock);
        return kInvalidSocket;
    }

    if (::bind(sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
        ::listen(sock, 16) != 0) {
        CloseSocket(sock);
        return kInvalidSocket;
    }

    sockaddr_in actual{};
#ifdef _WIN32
    int actual_len = sizeof(actual);
#else
    socklen_t actual_len = sizeof(actual);
#endif
    if (::getsockname(sock, reinterpret_cast<sockaddr*>(&actual), &actual_len) == 0) {
        out_bound_port = ntohs(actual.sin_port);
    } else {
        out_bound_port = requested_port;
    }
    return sock;
}

std::string LoadBinaryFile(const std::filesystem::path& path) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) {
        return {};
    }
    std::ostringstream ss;
    ss << ifs.rdbuf();
    return ss.str();
}

} // namespace

struct SignalingServer::ClientConn {
    explicit ClientConn(SocketHandle s, SSL* ssl_handle) : sock(s), ssl(ssl_handle) {}

    ~ClientConn() {
        Close();
    }

    void Close() noexcept {
        std::lock_guard<std::mutex> rlock(write_mutex);
        std::lock_guard<std::mutex> slock(sock_mutex);
        if (closed.exchange(true, std::memory_order_acq_rel)) {
            return;
        }
        if (ssl != nullptr) {
            SSL_shutdown(ssl);
            SSL_free(ssl);
            ssl = nullptr;
        }
        if (sock != kInvalidSocket) {
            ShutdownSocket(sock);
            CloseSocket(sock);
            sock = kInvalidSocket;
        }
    }

    void Interrupt() noexcept {
        std::lock_guard<std::mutex> slock(sock_mutex);
        interrupted.store(true, std::memory_order_release);
        if (sock != kInvalidSocket) {
            ShutdownSocket(sock);
        }
    }

    bool WaitReadable(int timeout_ms) const noexcept {
        SocketHandle s = kInvalidSocket;
        {
            std::lock_guard<std::mutex> slock(sock_mutex);
            if (closed.load(std::memory_order_acquire) || sock == kInvalidSocket) {
                return false;
            }
            s = sock;
        }
#ifdef _WIN32
        WSAPOLLFD pfd{};
        pfd.fd = s;
        pfd.events = POLLIN;
#else
        pollfd pfd{};
        pfd.fd = s;
        pfd.events = POLLIN;
#endif
        const int rc = PollSockets(&pfd, 1, timeout_ms);
        return rc > 0;
    }

    int Read(void* buf, std::size_t len) noexcept {
        if (closed.load(std::memory_order_acquire) || interrupted.load(std::memory_order_acquire)) {
            return -1;
        }
        if (ssl != nullptr) {
            return SSL_read(ssl, buf, static_cast<int>(len));
        }
#ifdef _WIN32
        return ::recv(sock, static_cast<char*>(buf), static_cast<int>(len), 0);
#else
        return static_cast<int>(::recv(sock, buf, len, 0));
#endif
    }

    bool ReadExact(void* buf, std::size_t len, const std::atomic<bool>& server_running) noexcept {
        auto* dst = static_cast<uint8_t*>(buf);
        std::size_t got = 0;
        while (got < len) {
            if (!server_running.load(std::memory_order_acquire) ||
                closed.load(std::memory_order_acquire) ||
                interrupted.load(std::memory_order_acquire)) {
                return false;
            }
            if (ssl == nullptr || SSL_pending(ssl) <= 0) {
                if (!WaitReadable(kPollTimeoutMs)) {
                    continue;
                }
            }
            const int n = Read(dst + got, len - got);
            if (n <= 0) {
                return false;
            }
            got += static_cast<std::size_t>(n);
        }
        return true;
    }

    bool WriteAll(const void* buf, std::size_t len) noexcept {
        std::lock_guard<std::mutex> lock(write_mutex);
        if (closed.load(std::memory_order_acquire) || sock == kInvalidSocket) {
            return false;
        }
        const auto* src = static_cast<const uint8_t*>(buf);
        std::size_t sent = 0;
        while (sent < len) {
            int n = 0;
            if (ssl != nullptr) {
                n = SSL_write(ssl, src + sent, static_cast<int>(len - sent));
            } else {
#ifdef _WIN32
                n = ::send(sock, reinterpret_cast<const char*>(src + sent),
                           static_cast<int>(len - sent), 0);
#else
                n = static_cast<int>(::send(sock, src + sent, len - sent, MSG_NOSIGNAL));
#endif
            }
            if (n <= 0) {
                return false;
            }
            sent += static_cast<std::size_t>(n);
        }
        return true;
    }

    bool WsSendFrame(uint8_t opcode, std::string_view payload) noexcept {
        std::string frame;
        frame.reserve(payload.size() + 10);
        frame.push_back(static_cast<char>(0x80U | (opcode & 0x0FU)));
        const std::size_t len = payload.size();
        if (len <= 125) {
            frame.push_back(static_cast<char>(len));
        } else if (len <= 65535) {
            frame.push_back(static_cast<char>(126));
            frame.push_back(static_cast<char>((len >> 8) & 0xFF));
            frame.push_back(static_cast<char>(len & 0xFF));
        } else {
            frame.push_back(static_cast<char>(127));
            for (int shift = 56; shift >= 0; shift -= 8) {
                frame.push_back(static_cast<char>((static_cast<uint64_t>(len) >> shift) & 0xFF));
            }
        }
        frame.append(payload);
        return WriteAll(frame.data(), frame.size());
    }

    bool WsSendText(std::string_view text) noexcept { return WsSendFrame(0x01, text); }

    std::optional<std::pair<uint8_t, std::string>> WsReadMessage(
        const std::atomic<bool>& server_running) {
        std::string assembled;
        uint8_t assembled_opcode = 0;

        while (true) {
            uint8_t hdr[2]{};
            if (!ReadExact(hdr, 2, server_running)) {
                return std::nullopt;
            }

            const bool fin = (hdr[0] & 0x80U) != 0;
            const uint8_t opcode = static_cast<uint8_t>(hdr[0] & 0x0FU);
            const bool masked = (hdr[1] & 0x80U) != 0;
            uint64_t len = static_cast<uint64_t>(hdr[1] & 0x7FU);

            if (!masked) {
                // RFC 6455 requires client-to-server frames to be masked.
                return std::nullopt;
            }

            if (len == 126) {
                uint8_t ext[2]{};
                if (!ReadExact(ext, 2, server_running)) {
                    return std::nullopt;
                }
                len = (static_cast<uint64_t>(ext[0]) << 8U) | ext[1];
            } else if (len == 127) {
                uint8_t ext[8]{};
                if (!ReadExact(ext, 8, server_running)) {
                    return std::nullopt;
                }
                len = 0;
                for (int i = 0; i < 8; ++i) {
                    len = (len << 8U) | ext[i];
                }
            }

            if (len > kMaxSignalingMessageBytes) {
                return std::nullopt;
            }

            uint8_t mask[4]{};
            if (!ReadExact(mask, 4, server_running)) {
                return std::nullopt;
            }

            std::string chunk(static_cast<std::size_t>(len), '\0');
            if (len > 0 && !ReadExact(chunk.data(), static_cast<std::size_t>(len), server_running)) {
                return std::nullopt;
            }
            for (std::size_t i = 0; i < chunk.size(); ++i) {
                chunk[i] = static_cast<char>(static_cast<uint8_t>(chunk[i]) ^ mask[i % 4]);
            }

            // Control frames may be interleaved between fragmented data frames.
            if (opcode == 0x08 || opcode == 0x09 || opcode == 0x0A) {
                return std::make_pair(opcode, std::move(chunk));
            }

            if (opcode != 0x00) {
                assembled_opcode = opcode;
                assembled = std::move(chunk);
            } else {
                if (assembled.size() + chunk.size() > kMaxSignalingMessageBytes) {
                    return std::nullopt;
                }
                assembled.append(chunk);
            }

            if (fin) {
                return std::make_pair(assembled_opcode, std::move(assembled));
            }
        }
    }

    mutable std::mutex sock_mutex;
    std::mutex write_mutex;
    SocketHandle sock = kInvalidSocket;
    SSL* ssl = nullptr;
    std::atomic<bool> closed{false};
    std::atomic<bool> interrupted{false};
};

struct SignalingServer::ActiveSession {
    std::shared_ptr<ClientConn> conn;
    SignalingStateMachine fsm;
    std::mutex fsm_mutex;
    std::shared_ptr<WebRtcTransport> transport;
    std::atomic<bool> notified_connected{false};
    std::atomic<bool> closed{false};

    ActiveSession(std::shared_ptr<ClientConn> c, std::string default_profile)
        : conn(std::move(c)), fsm(std::move(default_profile)) {}

    void Close() noexcept {
        if (closed.exchange(true, std::memory_order_acq_rel)) {
            return;
        }
        if (transport) {
            transport->Close();
        }
    }
};

SignalingServer::SignalingServer(SignalingServerConfig config, SignalingServerCallbacks callbacks)
    : config_(std::move(config)), callbacks_(std::move(callbacks)) {
    lan_ips_ = DetectLanIpv4();
}

SignalingServer::~SignalingServer() {
    Stop();
}

bool SignalingServer::Start() {
    if (running_.load(std::memory_order_acquire)) {
        return false;
    }

    EnsureWinsockInitialized();

    if (!config_.enable_http && !config_.enable_tls) {
        last_error_ = "both HTTP and HTTPS listeners are disabled";
        return false;
    }
    if (config_.network.rtc_port_range_begin == 0 ||
        config_.network.rtc_port_range_end == 0 ||
        config_.network.rtc_port_range_begin > config_.network.rtc_port_range_end) {
        last_error_ = "invalid WebRTC UDP port range";
        return false;
    }

    if (config_.enable_tls) {
        std::string tls_err;
        tls_ctx_ = CreateInMemorySelfSignedTlsContext(lan_ips_, tls_err);
        if (!tls_ctx_) {
            last_error_ = "failed to initialize TLS context: " + tls_err;
            return false;
        }
    }

    SocketHandle http_sock = kInvalidSocket;
    SocketHandle https_sock = kInvalidSocket;
    uint16_t http_port = 0;
    uint16_t https_port = 0;

    if (config_.enable_http) {
        http_sock = CreateListenSocket(config_.bind_address, config_.network.http_port, http_port);
        if (http_sock == kInvalidSocket) {
            last_error_ = "failed to bind HTTP signaling port";
            tls_ctx_.reset();
            return false;
        }
    }

    if (config_.enable_tls) {
        https_sock = CreateListenSocket(config_.bind_address, config_.network.https_port, https_port);
        if (https_sock == kInvalidSocket) {
            if (http_sock != kInvalidSocket) {
                CloseSocket(http_sock);
            }
            last_error_ = "failed to bind HTTPS signaling port";
            tls_ctx_.reset();
            return false;
        }
    }

    http_listen_sock_ = ToUintPtr(http_sock);
    https_listen_sock_ = ToUintPtr(https_sock);
    bound_http_port_.store(http_port, std::memory_order_release);
    bound_https_port_.store(https_port, std::memory_order_release);
    running_.store(true, std::memory_order_release);

    if (http_sock != kInvalidSocket) {
        http_accept_thread_ = std::thread([this, http_sock]() {
            AcceptLoop(ToUintPtr(http_sock), false);
        });
    }
    if (https_sock != kInvalidSocket) {
        https_accept_thread_ = std::thread([this, https_sock]() {
            AcceptLoop(ToUintPtr(https_sock), true);
        });
    }
    return true;
}

void SignalingServer::Stop() {
    if (!running_.exchange(false, std::memory_order_acq_rel)) {
        return;
    }

    // Wake accept loops and close listener sockets.
    const SocketHandle hs = FromUintPtr(http_listen_sock_);
    const SocketHandle ss = FromUintPtr(https_listen_sock_);
    http_listen_sock_ = ToUintPtr(kInvalidSocket);
    https_listen_sock_ = ToUintPtr(kInvalidSocket);
    if (hs != kInvalidSocket) {
        ShutdownSocket(hs);
        CloseSocket(hs);
    }
    if (ss != kInvalidSocket) {
        ShutdownSocket(ss);
        CloseSocket(ss);
    }

    if (http_accept_thread_.joinable()) {
        http_accept_thread_.join();
    }
    if (https_accept_thread_.joinable()) {
        https_accept_thread_.join();
    }

    // Tear down active WebRTC session.
    ReplaceSession(nullptr);

    // Interrupt active client sockets so worker threads exit promptly.
    {
        std::lock_guard<std::mutex> lock(clients_mutex_);
        for (auto& client : active_clients_) {
            if (client) {
                client->Interrupt();
            }
        }
    }

    // Join all client workers cleanly.
    std::vector<WorkerEntry> to_join;
    {
        std::lock_guard<std::mutex> lock(workers_mutex_);
        to_join = std::move(workers_);
    }
    for (auto& w : to_join) {
        if (w.thread.joinable()) {
            w.thread.join();
        }
    }

    {
        std::lock_guard<std::mutex> lock(clients_mutex_);
        active_clients_.clear();
    }

    tls_ctx_.reset();
    bound_http_port_.store(0, std::memory_order_release);
    bound_https_port_.store(0, std::memory_order_release);
}

bool SignalingServer::SendVideoPacket(const core::EncodedPacket& pkt) {
    std::shared_ptr<WebRtcTransport> transport;
    {
        std::lock_guard<std::mutex> lock(session_mutex_);
        if (!active_session_ || active_session_->closed.load(std::memory_order_acquire)) {
            return false;
        }
        transport = active_session_->transport;
    }
    if (!transport) {
        return false;
    }
    return transport->SendVideoPacket(pkt);
}

bool SignalingServer::SendAudioPacket(const core::EncodedAudioPacket& pkt) {
    std::shared_ptr<WebRtcTransport> transport;
    {
        std::lock_guard<std::mutex> lock(session_mutex_);
        if (!active_session_ || active_session_->closed.load(std::memory_order_acquire)) {
            return false;
        }
        transport = active_session_->transport;
    }
    if (!transport) {
        return false;
    }
    return transport->SendAudioPacket(pkt);
}

void SignalingServer::InjectRtcpStats(double rtt_ms, double packet_loss_pct) {
    std::shared_ptr<WebRtcTransport> transport;
    {
        std::lock_guard<std::mutex> lock(session_mutex_);
        if (!active_session_ || active_session_->closed.load(std::memory_order_acquire)) {
            return;
        }
        transport = active_session_->transport;
    }
    if (transport) {
        transport->InjectRtcpStats(rtt_ms, packet_loss_pct);
    } else if (config_.telemetry != nullptr) {
        config_.telemetry->SetRtcpStats(rtt_ms, packet_loss_pct);
        if (callbacks_.on_rtcp_stats) {
            callbacks_.on_rtcp_stats(rtt_ms, packet_loss_pct);
        }
    }
}

bool SignalingServer::has_active_session() const noexcept {
    std::lock_guard<std::mutex> lock(session_mutex_);
    return active_session_ != nullptr && !active_session_->closed.load(std::memory_order_acquire);
}

SignalingServerStats SignalingServer::Stats() const noexcept {
    return SignalingServerStats{
        .rejected_non_lan_peers = rejected_non_lan_peers_.load(std::memory_order_acquire),
        .malformed_messages = malformed_messages_.load(std::memory_order_acquire),
        .sessions_started = sessions_started_.load(std::memory_order_acquire),
        .sessions_closed = sessions_closed_.load(std::memory_order_acquire),
        .keyframe_requests = keyframe_requests_.load(std::memory_order_acquire),
    };
}

void SignalingServer::ReplaceSession(std::shared_ptr<ActiveSession> new_session) {
    std::shared_ptr<ActiveSession> old_session;
    {
        std::lock_guard<std::mutex> lock(session_mutex_);
        old_session = std::move(active_session_);
        active_session_ = std::move(new_session);
    }
    if (old_session) {
        old_session->Close();
        sessions_closed_.fetch_add(1, std::memory_order_relaxed);
        if (old_session->notified_connected.load(std::memory_order_acquire) &&
            callbacks_.on_session_disconnected) {
            callbacks_.on_session_disconnected();
        }
    }
}

void SignalingServer::ClearSession(const ActiveSession* expected_session) {
    std::shared_ptr<ActiveSession> old_session;
    {
        std::lock_guard<std::mutex> lock(session_mutex_);
        if (active_session_.get() != expected_session) {
            return;
        }
        old_session = std::move(active_session_);
    }
    if (old_session) {
        old_session->Close();
        sessions_closed_.fetch_add(1, std::memory_order_relaxed);
        if (old_session->notified_connected.load(std::memory_order_acquire) &&
            callbacks_.on_session_disconnected) {
            callbacks_.on_session_disconnected();
        }
    }
}

void SignalingServer::PruneFinishedWorkers() {
    std::lock_guard<std::mutex> lock(workers_mutex_);
    auto it = workers_.begin();
    while (it != workers_.end()) {
        if (it->done->load(std::memory_order_acquire)) {
            if (it->thread.joinable()) {
                it->thread.join();
            }
            it = workers_.erase(it);
        } else {
            ++it;
        }
    }
}

void SignalingServer::AcceptLoop(std::uintptr_t listen_sock_val, bool is_tls) {
    const SocketHandle listen_sock = FromUintPtr(listen_sock_val);
    while (running_.load(std::memory_order_acquire)) {
#ifdef _WIN32
        WSAPOLLFD pfd{};
        pfd.fd = listen_sock;
        pfd.events = POLLIN;
#else
        pollfd pfd{};
        pfd.fd = listen_sock;
        pfd.events = POLLIN;
#endif
        const int rc = PollSockets(&pfd, 1, kPollTimeoutMs);
        if (rc <= 0) {
            continue;
        }

        sockaddr_in peer_addr{};
#ifdef _WIN32
        int peer_len = sizeof(peer_addr);
#else
        socklen_t peer_len = sizeof(peer_addr);
#endif
        SocketHandle client_sock =
            ::accept(listen_sock, reinterpret_cast<sockaddr*>(&peer_addr), &peer_len);
        if (client_sock == kInvalidSocket) {
            continue;
        }

        char ip_buf[INET_ADDRSTRLEN]{};
        const char* ip_ptr = inet_ntop(AF_INET, &peer_addr.sin_addr, ip_buf, sizeof(ip_buf));
        const std::string peer_ip = (ip_ptr != nullptr) ? std::string(ip_ptr) : std::string();
        if (!core::IsAllowedPeerIpv4(peer_ip, config_.network.lan_only)) {
            rejected_non_lan_peers_.fetch_add(1, std::memory_order_relaxed);
            CloseSocket(client_sock);
            continue;
        }

        int nodelay = 1;
#ifdef _WIN32
        ::setsockopt(client_sock, IPPROTO_TCP, TCP_NODELAY,
                     reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));
#else
        ::setsockopt(client_sock, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
#endif

        SSL* ssl = nullptr;
        if (is_tls && tls_ctx_) {
            ssl = SSL_new(tls_ctx_.get());
            if (!ssl) {
                CloseSocket(client_sock);
                continue;
            }
            SSL_set_fd(ssl, static_cast<int>(client_sock));
            if (SSL_accept(ssl) <= 0) {
                SSL_free(ssl);
                CloseSocket(client_sock);
                continue;
            }
        }

        auto conn = std::make_shared<ClientConn>(client_sock, ssl);
        {
            std::lock_guard<std::mutex> lock(clients_mutex_);
            active_clients_.push_back(conn);
        }

        PruneFinishedWorkers();
        auto done = std::make_shared<std::atomic<bool>>(false);
        std::lock_guard<std::mutex> lock(workers_mutex_);
        workers_.push_back(WorkerEntry{
            .done = done,
            .thread = std::thread([this, conn, done]() {
                HandleClient(conn);
                {
                    std::lock_guard<std::mutex> clock(clients_mutex_);
                    active_clients_.erase(
                        std::remove(active_clients_.begin(), active_clients_.end(), conn),
                        active_clients_.end());
                }
                done->store(true, std::memory_order_release);
            }),
        });
    }
}

void SignalingServer::HandleClient(std::shared_ptr<ClientConn> conn) {
    std::string req;
    req.reserve(1024);
    char buf[2048];

    while (req.find("\r\n\r\n") == std::string::npos && req.size() < kMaxHttpHeaderBytes) {
        if (!running_.load(std::memory_order_acquire)) {
            return;
        }
        if (conn->ssl == nullptr || SSL_pending(conn->ssl) <= 0) {
            if (!conn->WaitReadable(kPollTimeoutMs)) {
                continue;
            }
        }
        const int n = conn->Read(buf, sizeof(buf));
        if (n <= 0) {
            return;
        }
        req.append(buf, static_cast<std::size_t>(n));
    }

    const std::size_t hdr_end = req.find("\r\n\r\n");
    if (hdr_end == std::string::npos) {
        return;
    }

    auto head = ParseHttpRequestHead(req.substr(0, hdr_end + 2));
    if (!head) {
        const std::string resp = FormatHttpResponse(400, "Bad Request", "text/plain", "Bad Request");
        conn->WriteAll(resp.data(), resp.size());
        return;
    }

    if (head->method != "GET") {
        const std::string resp =
            FormatHttpResponse(405, "Method Not Allowed", "text/plain", "Method Not Allowed");
        conn->WriteAll(resp.data(), resp.size());
        return;
    }

    const auto upgrade = head->GetHeader("upgrade");
    const auto ws_key = head->GetHeader("sec-websocket-key");
    if (head->path == "/ws" && upgrade && ToLowerAscii(*upgrade) == "websocket" &&
        ws_key && !ws_key->empty()) {
        const std::string accept = ComputeWebSocketAccept(*ws_key);
        std::ostringstream resp;
        resp << "HTTP/1.1 101 Switching Protocols\r\n"
             << "Upgrade: websocket\r\n"
             << "Connection: Upgrade\r\n"
             << "Sec-WebSocket-Accept: " << accept << "\r\n\r\n";
        const std::string rs = resp.str();
        if (!conn->WriteAll(rs.data(), rs.size())) {
            return;
        }
        HandleWebSocket(std::move(conn));
        return;
    }

    HandleHttpRequest(*conn, req.substr(0, hdr_end + 2));
}

void SignalingServer::HandleHttpRequest(ClientConn& conn, const std::string& raw_head) {
    auto head = ParseHttpRequestHead(raw_head);
    if (!head) {
        return;
    }

    if (head->path == "/health") {
        std::ostringstream js;
        js << R"({"ok":true,"active_session":)" << (has_active_session() ? "true" : "false")
           << R"(,"lan_only":)" << (config_.network.lan_only ? "true" : "false")
           << R"(,"tls":)" << (config_.enable_tls ? "true" : "false")
           << R"(,"default_profile":")" << JsonEscape(config_.default_profile)
           << R"(","lan_ips":[)";
        for (std::size_t i = 0; i < lan_ips_.size(); ++i) {
            if (i > 0) js << ',';
            js << '"' << JsonEscape(lan_ips_[i]) << '"';
        }
        js << "]}";
        const std::string resp =
            FormatHttpResponse(200, "OK", "application/json; charset=utf-8", js.str());
        conn.WriteAll(resp.data(), resp.size());
        return;
    }

    if (head->path == "/metrics") {
        const core::TelemetrySnapshot snap = (config_.telemetry != nullptr)
                                                 ? config_.telemetry->Snapshot()
                                                 : core::TelemetrySnapshot{};
        const std::string body = core::SerializeTelemetryJson(snap);
        const std::string resp =
            FormatHttpResponse(200, "OK", "application/json; charset=utf-8", body);
        conn.WriteAll(resp.data(), resp.size());
        return;
    }

    const auto asset = ResolveStaticAssetPath(config_.web_dir, head->target);
    if (!asset) {
        const std::string resp = FormatHttpResponse(404, "Not Found", "text/plain", "Not Found");
        conn.WriteAll(resp.data(), resp.size());
        return;
    }

    const std::string body = LoadBinaryFile(*asset);
    const std::string_view mime = MimeTypeForExtension(asset->string());
    const std::string resp = FormatHttpResponse(200, "OK", mime, body);
    conn.WriteAll(resp.data(), resp.size());
}

void SignalingServer::HandleWebSocket(std::shared_ptr<ClientConn> conn) {
    std::shared_ptr<ActiveSession> session;

    while (running_.load(std::memory_order_acquire) &&
           !conn->closed.load(std::memory_order_acquire)) {
        auto frame = conn->WsReadMessage(running_);
        if (!frame) {
            break;
        }
        const auto& [opcode, payload] = *frame;
        if (opcode == 0x08) {
            conn->WsSendFrame(0x08, {});
            break;
        }
        if (opcode == 0x09) {
            conn->WsSendFrame(0x0A, payload);
            continue;
        }
        if (opcode != 0x01) {
            continue;
        }

        // Parse message up-front; if hello arrives, start/replace session cleanly.
        const auto peek = ParseSignalingMessage(payload);
        if (!peek.ok()) {
            malformed_messages_.fetch_add(1, std::memory_order_relaxed);
            conn->WsSendText(SerializeError(peek.error_detail));
            continue;
        }

        if (peek.message.type == SignalingMessageType::kHello) {
            // Tear down any previous session before binding the new one.
            if (session) {
                ClearSession(session.get());
                session.reset();
            }

            auto new_session = std::make_shared<ActiveSession>(conn, config_.default_profile);
            {
                std::lock_guard<std::mutex> lock(new_session->fsm_mutex);
                const auto res = new_session->fsm.ProcessIncoming(payload);
                if (!res.ok()) {
                    malformed_messages_.fetch_add(1, std::memory_order_relaxed);
                    conn->WsSendText(SerializeError(res.error_detail));
                    continue;
                }
            }

            WebRtcTransportConfig rtc_cfg;
            rtc_cfg.network = config_.network;
            rtc_cfg.requested_profile = peek.message.profile;
            rtc_cfg.video_bitrate_kbps = config_.video_bitrate_kbps;
            rtc_cfg.bind_address = config_.bind_address;
            rtc_cfg.telemetry = config_.telemetry;

            std::weak_ptr<ActiveSession> weak_session = new_session;
            WebRtcTransportCallbacks rtc_cbs;
            rtc_cbs.on_local_description = [weak_session](std::string sdp, std::string /*type*/) {
                auto s = weak_session.lock();
                if (!s || s->closed.load(std::memory_order_acquire)) {
                    return;
                }
                std::optional<std::string> json;
                {
                    std::lock_guard<std::mutex> lock(s->fsm_mutex);
                    json = s->fsm.RecordLocalOffer(sdp);
                }
                if (json) {
                    s->conn->WsSendText(*json);
                }
            };
            rtc_cbs.on_local_candidate = [weak_session](std::string cand, std::string mid) {
                auto s = weak_session.lock();
                if (!s || s->closed.load(std::memory_order_acquire)) {
                    return;
                }
                s->conn->WsSendText(SerializeCandidate(cand, mid));
            };
            rtc_cbs.on_state_change = [this, weak_session](rtc::PeerConnection::State state) {
                auto s = weak_session.lock();
                if (!s || s->closed.load(std::memory_order_acquire)) {
                    return;
                }
                if (state == rtc::PeerConnection::State::Connected) {
                    std::string prof;
                    int pt = 96;
                    {
                        std::lock_guard<std::mutex> lock(s->fsm_mutex);
                        s->fsm.MarkConnected();
                        prof = s->fsm.negotiated_profile();
                        pt = s->fsm.negotiated_payload_type();
                    }
                    if (!s->notified_connected.exchange(true, std::memory_order_acq_rel) &&
                        callbacks_.on_session_connected) {
                        if (prof.empty() && s->transport) {
                            prof = s->transport->negotiated_profile_level_id();
                            pt = s->transport->negotiated_payload_type();
                        }
                        callbacks_.on_session_connected(prof, pt);
                    }
                } else if (state == rtc::PeerConnection::State::Disconnected ||
                           state == rtc::PeerConnection::State::Failed ||
                           state == rtc::PeerConnection::State::Closed) {
                    {
                        std::lock_guard<std::mutex> lock(s->fsm_mutex);
                        s->fsm.MarkDisconnected();
                    }
                }
            };
            rtc_cbs.on_keyframe_requested = [this, weak_session]() {
                auto s = weak_session.lock();
                if (!s || s->closed.load(std::memory_order_acquire)) {
                    return;
                }
                keyframe_requests_.fetch_add(1, std::memory_order_relaxed);
                if (callbacks_.on_keyframe_requested) {
                    callbacks_.on_keyframe_requested();
                }
            };
            rtc_cbs.on_rtcp_stats = [this, weak_session](double rtt_ms, double loss_pct) {
                auto s = weak_session.lock();
                if (!s || s->closed.load(std::memory_order_acquire)) {
                    return;
                }
                if (callbacks_.on_rtcp_stats) {
                    callbacks_.on_rtcp_stats(rtt_ms, loss_pct);
                }
            };

            new_session->transport = std::make_shared<WebRtcTransport>(rtc_cfg, std::move(rtc_cbs));
            ReplaceSession(new_session);
            session = new_session;
            const uint64_t session_num =
                sessions_started_.fetch_add(1, std::memory_order_relaxed) + 1;
            if (session_num > 1 && config_.telemetry != nullptr) {
                config_.telemetry->IncrementSessionReconnectCount(1);
            }

            if (!new_session->transport->StartOffer()) {
                conn->WsSendText(SerializeError("failed to start WebRTC offer"));
                ClearSession(new_session.get());
                session.reset();
            }
            continue;
        }

        if (!session) {
            malformed_messages_.fetch_add(1, std::memory_order_relaxed);
            conn->WsSendText(SerializeError("expected hello before signaling message"));
            continue;
        }

        SignalingParseResult res;
        {
            std::lock_guard<std::mutex> lock(session->fsm_mutex);
            res = session->fsm.ProcessIncoming(payload);
        }
        if (!res.ok()) {
            malformed_messages_.fetch_add(1, std::memory_order_relaxed);
            conn->WsSendText(SerializeError(res.error_detail));
            continue;
        }

        switch (res.message.type) {
            case SignalingMessageType::kAnswer:
                if (session->transport) {
                    if (!session->transport->SetRemoteDescription(res.message.sdp, "answer")) {
                        malformed_messages_.fetch_add(1, std::memory_order_relaxed);
                        conn->WsSendText(SerializeError("failed to apply SDP answer"));
                    }
                }
                break;

            case SignalingMessageType::kCandidate:
                if (session->transport) {
                    if (!session->transport->AddRemoteCandidate(res.message.candidate,
                                                                res.message.mid)) {
                        conn->WsSendText(SerializeError("ICE candidate rejected"));
                    }
                }
                break;

            case SignalingMessageType::kKeyframeRequest:
                keyframe_requests_.fetch_add(1, std::memory_order_relaxed);
                if (config_.telemetry != nullptr) {
                    config_.telemetry->IncrementPliCount(1);
                }
                if (callbacks_.on_keyframe_requested) {
                    callbacks_.on_keyframe_requested();
                }
                break;

            case SignalingMessageType::kError:
                ClearSession(session.get());
                session.reset();
                break;

            default:
                break;
        }
    }

    if (session) {
        ClearSession(session.get());
        session.reset();
    }
}

} // namespace llgss::net
