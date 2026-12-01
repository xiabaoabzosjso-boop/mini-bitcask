#include "bitcask/server.hpp"

#include "bitcask/resp.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstring>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace bitcask {
namespace {

inline constexpr int kPollIntervalMs = 20;
inline constexpr int kShutdownReplyTimeoutMs = 1000;
inline constexpr std::size_t kRecvChunkSize = 65536;
inline constexpr std::size_t kSendChunkSize = 1024U * 1024U;
inline constexpr std::size_t kMaxRecvBufferBytes = kMaxRespFrameBytes + kRecvChunkSize;

#ifdef _WIN32
using NativeSocket = SOCKET;
using SockLen = int;
inline constexpr NativeSocket kInvalidSocket = INVALID_SOCKET;
#else
using NativeSocket = int;
using SockLen = socklen_t;
inline constexpr NativeSocket kInvalidSocket = -1;
#endif

void CloseNativeSocket(NativeSocket sock) noexcept {
    if (sock == kInvalidSocket) {
        return;
    }
#ifdef _WIN32
    ::closesocket(sock);
#else
    ::close(sock);
#endif
}

class WsaSession {
public:
    WsaSession() = default;
    ~WsaSession() { Shutdown(); }

    WsaSession(const WsaSession&) = delete;
    WsaSession& operator=(const WsaSession&) = delete;

    bool Init() noexcept {
#ifdef _WIN32
        if (initialized_) {
            return true;
        }
        WSADATA wsa_data{};
        if (::WSAStartup(MAKEWORD(2, 2), &wsa_data) != 0) {
            return false;
        }
        initialized_ = true;
        return true;
#else
        return true;
#endif
    }

    void Shutdown() noexcept {
#ifdef _WIN32
        if (initialized_) {
            ::WSACleanup();
            initialized_ = false;
        }
#endif
    }

private:
#ifdef _WIN32
    bool initialized_ = false;
#endif
};

class ScopedSocket {
public:
    ScopedSocket() = default;
    explicit ScopedSocket(NativeSocket sock) noexcept : sock_(sock) {}
    ~ScopedSocket() { Reset(); }

    ScopedSocket(const ScopedSocket&) = delete;
    ScopedSocket& operator=(const ScopedSocket&) = delete;

    ScopedSocket(ScopedSocket&& other) noexcept : sock_(other.Release()) {}
    ScopedSocket& operator=(ScopedSocket&& other) noexcept {
        if (this != &other) {
            Reset(other.Release());
        }
        return *this;
    }

    bool IsValid() const noexcept { return sock_ != kInvalidSocket; }
    NativeSocket Get() const noexcept { return sock_; }

    NativeSocket Release() noexcept {
        const NativeSocket s = sock_;
        sock_ = kInvalidSocket;
        return s;
    }

    void Reset(NativeSocket sock = kInvalidSocket) noexcept {
        if (sock_ != kInvalidSocket) {
            CloseNativeSocket(sock_);
        }
        sock_ = sock;
    }

private:
    NativeSocket sock_ = kInvalidSocket;
};

struct AddrInfoGuard {
    struct addrinfo* ptr = nullptr;
    ~AddrInfoGuard() {
        if (ptr != nullptr) {
            ::freeaddrinfo(ptr);
        }
    }
};

enum class WaitResult : std::uint8_t {
    Ready,
    Timeout,
    Error,
};

WaitResult WaitReadable(NativeSocket sock, int timeout_ms) noexcept {
#ifdef _WIN32
    fd_set readfds;
    FD_ZERO(&readfds);
    FD_SET(sock, &readfds);
    timeval tv{};
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    const int rc = ::select(0, &readfds, nullptr, nullptr, &tv);
    if (rc > 0) {
        return WaitResult::Ready;
    }
    if (rc == 0) {
        return WaitResult::Timeout;
    }
    return WaitResult::Error;
#else
    struct pollfd pfd{};
    pfd.fd = sock;
    pfd.events = POLLIN;
    const int rc = ::poll(&pfd, 1, timeout_ms);
    if (rc > 0) {
        return WaitResult::Ready;
    }
    if (rc == 0 || errno == EINTR) {
        return WaitResult::Timeout;
    }
    return WaitResult::Error;
#endif
}

WaitResult WaitWritable(NativeSocket sock, int timeout_ms) noexcept {
#ifdef _WIN32
    fd_set writefds;
    fd_set exceptfds;
    FD_ZERO(&writefds);
    FD_ZERO(&exceptfds);
    FD_SET(sock, &writefds);
    FD_SET(sock, &exceptfds);
    timeval tv{};
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    const int rc = ::select(0, nullptr, &writefds, &exceptfds, &tv);
    if (rc > 0) {
        return WaitResult::Ready;
    }
    if (rc == 0) {
        return WaitResult::Timeout;
    }
    return WaitResult::Error;
#else
    struct pollfd pfd{};
    pfd.fd = sock;
    pfd.events = POLLOUT;
    const int rc = ::poll(&pfd, 1, timeout_ms);
    if (rc > 0) {
        return WaitResult::Ready;
    }
    if (rc == 0 || errno == EINTR) {
        return WaitResult::Timeout;
    }
    return WaitResult::Error;
#endif
}

bool SetNonBlocking(NativeSocket sock) noexcept {
#ifdef _WIN32
    u_long mode = 1;
    return ::ioctlsocket(sock, FIONBIO, &mode) == 0;
#else
    const int flags = ::fcntl(sock, F_GETFL, 0);
    if (flags < 0) {
        return false;
    }
    return ::fcntl(sock, F_SETFL, flags | O_NONBLOCK) == 0;
#endif
}

bool SendAll(NativeSocket sock,
             const std::string& data,
             const std::atomic<bool>* stop_flag,
             int timeout_ms = -1) noexcept {
    const auto start = std::chrono::steady_clock::now();
    std::size_t offset = 0;

    while (offset < data.size()) {
        if (stop_flag != nullptr && stop_flag->load(std::memory_order_acquire)) {
            return false;
        }

        const std::size_t remaining = data.size() - offset;
        const std::size_t chunk = std::min(remaining, kSendChunkSize);
        bool would_block = false;
#ifdef _WIN32
        const int sent = ::send(sock, data.data() + offset, static_cast<int>(chunk), 0);
        if (sent > 0) {
            offset += static_cast<std::size_t>(sent);
            continue;
        }
        if (sent == 0) {
            return false;
        }
        const int err = ::WSAGetLastError();
        if (err == WSAEINTR) {
            continue;
        }
        if (err == WSAEWOULDBLOCK) {
            would_block = true;
        } else {
            return false;
        }
#else
        int flags = 0;
#ifdef MSG_NOSIGNAL
        flags |= MSG_NOSIGNAL;
#endif
        const ssize_t sent = ::send(sock, data.data() + offset, chunk, flags);
        if (sent > 0) {
            offset += static_cast<std::size_t>(sent);
            continue;
        }
        if (sent == 0) {
            return false;
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            would_block = true;
        } else {
            return false;
        }
#endif

        if (would_block) {
            int wait_ms = kPollIntervalMs;
            if (timeout_ms >= 0) {
                const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                                         std::chrono::steady_clock::now() - start)
                                         .count();
                if (elapsed >= static_cast<long long>(timeout_ms)) {
                    return false;
                }
                const long long remaining_ms = static_cast<long long>(timeout_ms) - elapsed;
                wait_ms = static_cast<int>(
                    std::min<long long>(static_cast<long long>(kPollIntervalMs), remaining_ms));
                if (wait_ms <= 0) {
                    wait_ms = 1;
                }
            }
            if (WaitWritable(sock, wait_ms) == WaitResult::Error) {
                return false;
            }
        }
    }
    return true;
}

enum class RecvStatus : std::uint8_t {
    Data,
    WouldBlock,
    Eof,
    Error,
};

RecvStatus RecvSome(NativeSocket sock,
                    char* buf,
                    std::size_t cap,
                    std::size_t& out_bytes) noexcept {
    out_bytes = 0;
    for (;;) {
#ifdef _WIN32
        const int n = ::recv(sock, buf, static_cast<int>(cap), 0);
        if (n < 0) {
            const int err = ::WSAGetLastError();
            if (err == WSAEINTR) {
                continue;
            }
            if (err == WSAEWOULDBLOCK) {
                return RecvStatus::WouldBlock;
            }
            return RecvStatus::Error;
        }
        if (n == 0) {
            return RecvStatus::Eof;
        }
        out_bytes = static_cast<std::size_t>(n);
        return RecvStatus::Data;
#else
        const ssize_t n = ::recv(sock, buf, cap, 0);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return RecvStatus::WouldBlock;
            }
            return RecvStatus::Error;
        }
        if (n == 0) {
            return RecvStatus::Eof;
        }
        out_bytes = static_cast<std::size_t>(n);
        return RecvStatus::Data;
#endif
    }
}

void EnableTcpNoDelay(NativeSocket sock) noexcept {
    const int one = 1;
    (void)::setsockopt(
        sock, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof(one));
}

bool ExtractPortFromSockaddr(const struct sockaddr_storage& ss, std::uint16_t& out_port) noexcept {
    if (ss.ss_family == AF_INET) {
        const auto* addr4 = reinterpret_cast<const struct sockaddr_in*>(&ss);
        out_port = ntohs(addr4->sin_port);
        return true;
    }
    if (ss.ss_family == AF_INET6) {
        const auto* addr6 = reinterpret_cast<const struct sockaddr_in6*>(&ss);
        out_port = ntohs(addr6->sin6_port);
        return true;
    }
    return false;
}

std::string ToUpperAscii(const std::string& input) {
    std::string out;
    out.reserve(input.size());
    for (unsigned char ch : input) {
        if (ch >= 'a' && ch <= 'z') {
            out.push_back(static_cast<char>(ch - ('a' - 'A')));
        } else {
            out.push_back(static_cast<char>(ch));
        }
    }
    return out;
}

const char* StatusToString(Status status) noexcept {
    switch (status) {
        case Status::Ok:
            return "Ok";
        case Status::NotFound:
            return "NotFound";
        case Status::IoError:
            return "IoError";
        case Status::Corruption:
            return "Corruption";
        case Status::InvalidArgument:
            return "InvalidArgument";
    }
    return "Unknown";
}

struct ClientSession {
    std::mutex socket_mutex;
    ScopedSocket socket;
    std::thread thread;
    std::atomic<bool> finished{false};

    void Interrupt() noexcept {
        std::lock_guard<std::mutex> lock(socket_mutex);
        if (socket.IsValid()) {
#ifdef _WIN32
            (void)::shutdown(socket.Get(), SD_BOTH);
#else
            (void)::shutdown(socket.Get(), SHUT_RDWR);
#endif
        }
    }

    void CloseSocket() noexcept {
        std::lock_guard<std::mutex> lock(socket_mutex);
        socket.Reset();
    }
};

}  // namespace

struct BitcaskServer::Impl {
    WsaSession wsa;
    std::unique_ptr<DB> db;
    ScopedSocket listen_sock;
    std::string bound_host = "127.0.0.1";
    std::uint16_t actual_port = 0;
    std::atomic<bool> stop_requested{false};
    std::mutex sessions_mutex;
    std::list<std::unique_ptr<ClientSession>> sessions;
    bool started = false;

    std::string ExecuteCommand(const std::vector<std::string>& args,
                               bool& out_close_conn,
                               bool& out_trigger_shutdown) {
        out_close_conn = false;
        out_trigger_shutdown = false;
        const std::string cmd = ToUpperAscii(args[0]);

        if (cmd == "PING") {
            if (args.size() == 1U) {
                return EncodeSimpleString("PONG");
            }
            if (args.size() == 2U) {
                return EncodeBulkString(args[1]);
            }
            return EncodeError("wrong number of arguments for 'ping' command");
        }

        if (cmd == "SET") {
            if (args.size() != 3U) {
                return EncodeError("wrong number of arguments for 'set' command");
            }
            const Status status = db->Put(args[1], args[2]);
            if (status == Status::Ok) {
                return EncodeSimpleString("OK");
            }
            if (status == Status::InvalidArgument) {
                return EncodeError("key must not be empty");
            }
            return EncodeError(std::string("set failed: ") + StatusToString(status));
        }

        if (cmd == "GET") {
            if (args.size() != 2U) {
                return EncodeError("wrong number of arguments for 'get' command");
            }
            std::string value;
            const Status status = db->Get(args[1], value);
            if (status == Status::Ok) {
                return EncodeBulkString(value);
            }
            if (status == Status::NotFound) {
                return EncodeNullBulkString();
            }
            return EncodeError(std::string("get failed: ") + StatusToString(status));
        }

        if (cmd == "DEL") {
            if (args.size() != 2U) {
                return EncodeError("wrong number of arguments for 'del' command");
            }
            const Status status = db->Del(args[1]);
            if (status == Status::Ok) {
                return EncodeInteger(1);
            }
            if (status == Status::NotFound) {
                return EncodeInteger(0);
            }
            if (status == Status::InvalidArgument) {
                return EncodeError("key must not be empty");
            }
            return EncodeError(std::string("del failed: ") + StatusToString(status));
        }

        if (cmd == "MSET") {
            if (args.size() < 3U || ((args.size() - 1U) % 2U) != 0U) {
                return EncodeError("wrong number of arguments for 'mset' command");
            }
            WriteBatch batch;
            for (std::size_t i = 1; i < args.size(); i += 2U) {
                batch.Put(args[i], args[i + 1U]);
            }
            const Status status = db->Write(batch);
            if (status == Status::Ok) {
                return EncodeSimpleString("OK");
            }
            if (status == Status::InvalidArgument) {
                return EncodeError("key must not be empty");
            }
            return EncodeError(std::string("mset failed: ") + StatusToString(status));
        }

        if (cmd == "COMPACT") {
            if (args.size() != 1U) {
                return EncodeError("wrong number of arguments for 'compact' command");
            }
            const Status status = db->Compact();
            if (status == Status::Ok) {
                return EncodeSimpleString("OK");
            }
            return EncodeError(std::string("compact failed: ") + StatusToString(status));
        }

        if (cmd == "QUIT") {
            if (args.size() != 1U) {
                return EncodeError("wrong number of arguments for 'quit' command");
            }
            out_close_conn = true;
            return EncodeSimpleString("OK");
        }

        if (cmd == "SHUTDOWN") {
            if (args.size() != 1U) {
                return EncodeError("wrong number of arguments for 'shutdown' command");
            }
            out_trigger_shutdown = true;
            out_close_conn = true;
            return EncodeSimpleString("OK");
        }

        return EncodeError("unknown command '" + args[0] + "'");
    }

    void HandleClient(ClientSession* session) {
        const NativeSocket sock = session->socket.Get();
        std::string recv_buffer;
        std::vector<char> chunk(kRecvChunkSize);
        std::vector<std::string> args;

        while (!stop_requested.load(std::memory_order_acquire)) {
            const WaitResult wait_res = WaitReadable(sock, kPollIntervalMs);
            if (wait_res == WaitResult::Timeout) {
                continue;
            }
            if (wait_res == WaitResult::Error) {
                break;
            }

            std::size_t bytes_read = 0;
            const RecvStatus recv_status = RecvSome(sock, chunk.data(), chunk.size(), bytes_read);
            if (recv_status == RecvStatus::WouldBlock) {
                continue;
            }
            if (recv_status != RecvStatus::Data) {
                break;
            }

            if (recv_buffer.size() > kMaxRecvBufferBytes - bytes_read) {
                (void)SendAll(sock,
                              EncodeError("protocol error: command too large"),
                              &stop_requested,
                              kShutdownReplyTimeoutMs);
                break;
            }
            recv_buffer.append(chunk.data(), bytes_read);

            bool should_close = false;
            while (!recv_buffer.empty()) {
                std::size_t bytes_consumed = 0;
                const RespParseStatus parse_status =
                    ParseRespCommand(recv_buffer, args, bytes_consumed);
                if (parse_status == RespParseStatus::Incomplete) {
                    break;
                }
                if (parse_status == RespParseStatus::Error) {
                    (void)SendAll(sock,
                                  EncodeError("protocol error"),
                                  &stop_requested,
                                  kShutdownReplyTimeoutMs);
                    should_close = true;
                    break;
                }

                if (bytes_consumed == recv_buffer.size()) {
                    recv_buffer.clear();
                    if (recv_buffer.capacity() > 1024U * 1024U) {
                        std::string().swap(recv_buffer);
                    }
                } else {
                    recv_buffer.erase(0, bytes_consumed);
                }

                bool close_after_reply = false;
                bool trigger_shutdown = false;
                const std::string reply =
                    ExecuteCommand(args, close_after_reply, trigger_shutdown);
                const int send_timeout_ms = trigger_shutdown ? kShutdownReplyTimeoutMs : -1;
                const bool sent_ok = SendAll(sock, reply, &stop_requested, send_timeout_ms);
                if (trigger_shutdown) {
                    stop_requested.store(true, std::memory_order_release);
                }
                if (!sent_ok || close_after_reply) {
                    should_close = true;
                    break;
                }
            }

            if (should_close) {
                break;
            }
            if (recv_buffer.size() >= kMaxRespFrameBytes) {
                (void)SendAll(sock,
                              EncodeError("protocol error: command too large"),
                              &stop_requested,
                              kShutdownReplyTimeoutMs);
                break;
            }
        }

        session->CloseSocket();
        session->finished.store(true, std::memory_order_release);
    }

    void ReapFinishedSessions() {
        std::lock_guard<std::mutex> lock(sessions_mutex);
        for (auto it = sessions.begin(); it != sessions.end();) {
            if ((*it)->finished.load(std::memory_order_acquire)) {
                if ((*it)->thread.joinable()) {
                    (*it)->thread.join();
                }
                it = sessions.erase(it);
            } else {
                ++it;
            }
        }
    }

    void ShutdownAllResources() {
        stop_requested.store(true, std::memory_order_release);

        std::list<std::unique_ptr<ClientSession>> remaining_sessions;
        {
            std::lock_guard<std::mutex> lock(sessions_mutex);
            remaining_sessions.swap(sessions);
        }
        for (auto& session : remaining_sessions) {
            if (session) {
                session->Interrupt();
            }
        }
        for (auto& session : remaining_sessions) {
            if (session && session->thread.joinable()) {
                session->thread.join();
            }
        }

        listen_sock.Reset();
        if (db) {
            db->Close();
            db.reset();
        }
        wsa.Shutdown();
        started = false;
    }
};

BitcaskServer::BitcaskServer() : impl_(std::make_unique<Impl>()) {}

BitcaskServer::~BitcaskServer() {
    Stop();
}

Status BitcaskServer::Start(const std::filesystem::path& db_dir, const ServerOptions& options) {
    if (impl_->started) {
        return Status::InvalidArgument;
    }

#ifndef _WIN32
    // Avoid process termination when a client closes its socket mid-write.
    std::signal(SIGPIPE, SIG_IGN);
#endif

    if (!impl_->wsa.Init()) {
        return Status::IoError;
    }

    std::unique_ptr<DB> opened_db;
    const Status db_status = DB::Open(db_dir, options.db_options, opened_db);
    if (db_status != Status::Ok || !opened_db) {
        impl_->wsa.Shutdown();
        return db_status != Status::Ok ? db_status : Status::IoError;
    }

    const std::string host = options.host.empty() ? std::string("127.0.0.1") : options.host;
    const std::string port_str = std::to_string(options.port);

    struct addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;

    AddrInfoGuard addr_list;
    if (::getaddrinfo(host.c_str(), port_str.c_str(), &hints, &addr_list.ptr) != 0 ||
        addr_list.ptr == nullptr) {
        opened_db->Close();
        impl_->wsa.Shutdown();
        return Status::InvalidArgument;
    }

    ScopedSocket bound_sock;
    for (const struct addrinfo* ai = addr_list.ptr; ai != nullptr; ai = ai->ai_next) {
        ScopedSocket candidate(::socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol));
        if (!candidate.IsValid()) {
            continue;
        }

#ifndef _WIN32
        const int reuse = 1;
        (void)::setsockopt(candidate.Get(),
                           SOL_SOCKET,
                           SO_REUSEADDR,
                           reinterpret_cast<const char*>(&reuse),
                           sizeof(reuse));
#endif

        if (::bind(candidate.Get(), ai->ai_addr, static_cast<SockLen>(ai->ai_addrlen)) != 0) {
            continue;
        }
        if (::listen(candidate.Get(), SOMAXCONN) != 0) {
            continue;
        }

        bound_sock = std::move(candidate);
        break;
    }

    if (!bound_sock.IsValid()) {
        opened_db->Close();
        impl_->wsa.Shutdown();
        return Status::IoError;
    }

    struct sockaddr_storage bound_addr{};
    SockLen addr_len = static_cast<SockLen>(sizeof(bound_addr));
    std::uint16_t actual_port = options.port;
    if (::getsockname(bound_sock.Get(), reinterpret_cast<struct sockaddr*>(&bound_addr), &addr_len) !=
            0 ||
        !ExtractPortFromSockaddr(bound_addr, actual_port)) {
        bound_sock.Reset();
        opened_db->Close();
        impl_->wsa.Shutdown();
        return Status::IoError;
    }

    impl_->db = std::move(opened_db);
    impl_->listen_sock = std::move(bound_sock);
    impl_->bound_host = host;
    impl_->actual_port = actual_port;
    impl_->stop_requested.store(false, std::memory_order_release);
    impl_->started = true;
    return Status::Ok;
}

Status BitcaskServer::Serve(const volatile std::sig_atomic_t* external_stop) {
    if (!impl_->started || !impl_->listen_sock.IsValid() || !impl_->db) {
        return Status::InvalidArgument;
    }

    auto should_stop = [this, external_stop]() noexcept {
        if (impl_->stop_requested.load(std::memory_order_acquire)) {
            return true;
        }
        return external_stop != nullptr && (*external_stop != 0);
    };

    while (!should_stop()) {
        impl_->ReapFinishedSessions();

        const WaitResult wait_res = WaitReadable(impl_->listen_sock.Get(), kPollIntervalMs);
        if (wait_res == WaitResult::Timeout) {
            continue;
        }
        if (wait_res == WaitResult::Error) {
            if (!should_stop()) {
                impl_->ShutdownAllResources();
                return Status::IoError;
            }
            break;
        }

        struct sockaddr_storage client_addr{};
        SockLen client_len = static_cast<SockLen>(sizeof(client_addr));
        ScopedSocket client_sock(
            ::accept(impl_->listen_sock.Get(),
                     reinterpret_cast<struct sockaddr*>(&client_addr),
                     &client_len));
        if (!client_sock.IsValid()) {
#ifndef _WIN32
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
                continue;
            }
#endif
            if (should_stop()) {
                break;
            }
            continue;
        }

        if (!SetNonBlocking(client_sock.Get())) {
            continue;
        }
        EnableTcpNoDelay(client_sock.Get());

        auto session = std::make_unique<ClientSession>();
        session->socket = std::move(client_sock);
        ClientSession* session_ptr = session.get();

        std::lock_guard<std::mutex> lock(impl_->sessions_mutex);
        session->thread = std::thread([this, session_ptr]() { impl_->HandleClient(session_ptr); });
        impl_->sessions.push_back(std::move(session));
    }

    impl_->ShutdownAllResources();
    return Status::Ok;
}

void BitcaskServer::RequestStop() noexcept {
    if (impl_) {
        impl_->stop_requested.store(true, std::memory_order_release);
    }
}

void BitcaskServer::Stop() {
    if (impl_ && impl_->started) {
        impl_->ShutdownAllResources();
    }
}

std::uint16_t BitcaskServer::ActualPort() const noexcept {
    return impl_ ? impl_->actual_port : 0;
}

const std::string& BitcaskServer::BoundHost() const noexcept {
    static const std::string kEmpty;
    return impl_ ? impl_->bound_host : kEmpty;
}

}  // namespace bitcask
