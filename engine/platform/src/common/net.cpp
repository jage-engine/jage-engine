#include "jage/platform/net.hpp"
#include "jage/platform/time.hpp"
#include "wait_until.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <string>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#pragma comment(lib, "ws2_32.lib")
using socklen_type = int;
using len_type = int;
using native_socket = SOCKET;
#define JAGE_CLOSE closesocket
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
using socklen_type = socklen_t;
using len_type = std::size_t;
using native_socket = int;
#define JAGE_CLOSE ::close
#endif

namespace jage::platform {

// A write to a peer that has gone must be an error return, never a SIGPIPE that ends the process.
#if defined(MSG_NOSIGNAL)
constexpr int kSendFlags = MSG_NOSIGNAL;
#else
constexpr int kSendFlags = 0;
#endif

namespace {
void no_sigpipe([[maybe_unused]] std::intptr_t fd) {
#if defined(SO_NOSIGPIPE)
    int one = 1;
    setsockopt(static_cast<native_socket>(fd), SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
}
}  // namespace

bool net_init() noexcept {
#if defined(_WIN32)
    // a magic static: the first network calls of several threads start Winsock once
    static const bool done = [] {
        WSADATA d;
        return WSAStartup(MAKEWORD(2, 2), &d) == 0;
    }();
    return done;
#else
    return true;
#endif
}
void net_shutdown() noexcept {
#if defined(_WIN32)
    WSACleanup();
#endif
}

namespace {
bool from_native(const sockaddr_storage& in, SocketAddress& out);
bool wait_fd(std::intptr_t fd, bool write, int timeout_ms) {
#if defined(_WIN32)
    const auto s = static_cast<SOCKET>(fd);
    const auto select_once = [&](std::int64_t left_us) {
        fd_set set;
        FD_ZERO(&set);
        FD_SET(s, &set);
        timeval tv{static_cast<long>(left_us / 1000000), static_cast<long>(left_us % 1000000)};
        const int ready = select(0, write ? nullptr : &set, write ? &set : nullptr, nullptr, timeout_ms < 0 ? nullptr : &tv);
        return ready > 0 ? 1 : ready < 0 ? -1 : 0;
    };
    if (timeout_ms < 0) return select_once(0) > 0;
    // select may wake a timer tick before its time-out: wait_until waits again for what is left
    return detail::wait_until(monotonic_ns() + std::int64_t{timeout_ms} * 1000000, monotonic_ns, select_once) > 0;
#else
    pollfd p{static_cast<native_socket>(fd), static_cast<short>(write ? POLLOUT : POLLIN), 0};
    return poll(&p, 1, timeout_ms) > 0;
#endif
}

#if defined(_WIN32)
bool is_loopback(const sockaddr* address) {
    if (address->sa_family == AF_INET) return (ntohl(reinterpret_cast<const sockaddr_in*>(address)->sin_addr.s_addr) >> 24) == 127;
    if (address->sa_family != AF_INET6) return false;
    const in6_addr& a = reinterpret_cast<const sockaddr_in6*>(address)->sin6_addr;
    return IN6_IS_ADDR_LOOPBACK(&a) || (IN6_IS_ADDR_V4MAPPED(&a) && a.s6_addr[12] == 127);
}
#endif

// A connect that gives up after `timeout_ms`; SO_SNDTIMEO does not bound connect on macOS or Linux.
bool connect_within(std::intptr_t fd, const sockaddr* address, socklen_type length, int timeout_ms) {
    const auto s = static_cast<native_socket>(fd);
#if defined(_WIN32)
    // a reset on loopback is final: Windows would send the SYN again and refuse only after about 2 s
    if (is_loopback(address)) {
        const DWORD one = 1;
        setsockopt(s, IPPROTO_TCP, TCP_NOSYNRETRIES, reinterpret_cast<const char*>(&one), sizeof one);
    }
    u_long on = 1;
    ioctlsocket(s, static_cast<long>(FIONBIO), &on);
    bool ok = ::connect(s, address, length) == 0;
    if (!ok && WSAGetLastError() == WSAEWOULDBLOCK) {
        // Windows reports a failed connect in the exception set
        const auto select_once = [&](std::int64_t left_us) {
            fd_set writable, failed;
            FD_ZERO(&writable);
            FD_ZERO(&failed);
            FD_SET(s, &writable);
            FD_SET(s, &failed);
            timeval tv{static_cast<long>(left_us / 1000000), static_cast<long>(left_us % 1000000)};
            const int ready = select(0, nullptr, &writable, &failed, timeout_ms < 0 ? nullptr : &tv);
            return ready > 0 ? (FD_ISSET(s, &writable) && !FD_ISSET(s, &failed) ? 1 : -1) : ready < 0 ? -1 : 0;
        };
        ok = (timeout_ms < 0 ? select_once(0) : detail::wait_until(monotonic_ns() + std::int64_t{timeout_ms} * 1000000, monotonic_ns, select_once)) > 0;
    }
    u_long off = 0;
    ioctlsocket(s, static_cast<long>(FIONBIO), &off);
    return ok;
#else
    const int flags = fcntl(s, F_GETFL, 0);
    fcntl(s, F_SETFL, flags | O_NONBLOCK);
    bool ok = ::connect(s, address, length) == 0;
    if (!ok && errno == EINPROGRESS && wait_fd(fd, true, timeout_ms)) {
        int error = 1;
        socklen_t size = sizeof error;
        ok = getsockopt(s, SOL_SOCKET, SO_ERROR, &error, &size) == 0 && error == 0;
    }
    fcntl(s, F_SETFL, flags);
    return ok;
#endif
}
}  // namespace

TcpStream::~TcpStream() { close(); }
void TcpStream::close() noexcept { if (fd_ >= 0) { JAGE_CLOSE(static_cast<native_socket>(fd_)); fd_ = -1; } }
void TcpStream::shutdown() noexcept {
    if (fd_ < 0) return;
#if defined(_WIN32)
    (void)::shutdown(static_cast<native_socket>(fd_), SD_BOTH);
#else
    (void)::shutdown(static_cast<native_socket>(fd_), SHUT_RDWR);
#endif
}
void TcpStream::set_timeout(int ms) {
    if (fd_ < 0) return;
#if defined(_WIN32)
    DWORD t = static_cast<DWORD>(ms);
    setsockopt(static_cast<SOCKET>(fd_), SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&t), sizeof t);
    setsockopt(static_cast<SOCKET>(fd_), SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&t), sizeof t);
#else
    timeval tv{ms / 1000, (ms % 1000) * 1000};
    setsockopt(static_cast<native_socket>(fd_), SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(static_cast<native_socket>(fd_), SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
#endif
}

bool TcpStream::connect(std::string_view host, std::uint16_t port, int timeout_ms) {
    (void)net_init();
    close();
#if defined(__EMSCRIPTEN__)
    // a wasm32 module has no sockets: the browser's WebSocket and WebTransport objects are its network
    return false;
#endif
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* res = nullptr;
    const std::string h(host), p = std::to_string(port);
    if (getaddrinfo(h.c_str(), p.c_str(), &hints, &res) != 0 || res == nullptr) return false;
    bool ok = false;
    for (addrinfo* a = res; a != nullptr && !ok; a = a->ai_next) {
        const auto fd = static_cast<std::intptr_t>(socket(a->ai_family, a->ai_socktype, a->ai_protocol));
        if (fd < 0) continue;
        fd_ = fd;
        no_sigpipe(fd_);
        set_timeout(timeout_ms);
        if (connect_within(fd_, a->ai_addr, static_cast<socklen_type>(a->ai_addrlen), timeout_ms)) {
            ok = true;
            int one = 1;
            setsockopt(static_cast<native_socket>(fd_), IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof one);
        } else {
            close();
        }
    }
    freeaddrinfo(res);
    return ok;
}

bool TcpStream::send_all(std::span<const std::uint8_t> data) {
    std::size_t sent = 0;
    while (sent < data.size()) {
        const auto n = ::send(static_cast<native_socket>(fd_), reinterpret_cast<const char*>(data.data() + sent), static_cast<len_type>(std::min<std::size_t>(data.size() - sent, std::size_t{1} << 20)), kSendFlags);
        if (n <= 0) return false;
        sent += static_cast<std::size_t>(n);
    }
    return true;
}

std::ptrdiff_t TcpStream::recv_some(std::span<std::uint8_t> out) {
    const auto n = ::recv(static_cast<native_socket>(fd_), reinterpret_cast<char*>(out.data()), static_cast<len_type>(std::min<std::size_t>(out.size(), std::size_t{1} << 20)), 0);
    return static_cast<std::ptrdiff_t>(n);
}

bool TcpStream::wait_readable(int timeout_ms) const { return fd_ >= 0 && wait_fd(fd_, false, timeout_ms); }

TcpListener::~TcpListener() { close(); }
void TcpListener::close() noexcept { if (fd_ >= 0) { JAGE_CLOSE(static_cast<native_socket>(fd_)); fd_ = -1; } }

bool TcpListener::listen(std::string_view bind_address, std::uint16_t port, int backlog) {
    (void)net_init();
    close();
#if defined(__EMSCRIPTEN__)
    // a wasm32 module has no sockets: the browser's WebSocket and WebTransport objects are its network
    return false;
#endif
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    const std::string b(bind_address);
    if (b.empty() || b == "0.0.0.0") addr.sin_addr.s_addr = htonl(INADDR_ANY);
    else if (inet_pton(AF_INET, b.c_str(), &addr.sin_addr) != 1) return false;
    fd_ = static_cast<std::intptr_t>(socket(AF_INET, SOCK_STREAM, 0));
    if (fd_ < 0) return false;
    int one = 1;
    setsockopt(static_cast<native_socket>(fd_), SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&one), sizeof one);
    if (bind(static_cast<native_socket>(fd_), reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0) { close(); return false; }
#if defined(_WIN32)
    // Windows takes a queue longer than 200 only as a hint
    const int queue = backlog > 200 ? SOMAXCONN_HINT(backlog) : backlog;
#else
    const int queue = backlog;
#endif
    if (::listen(static_cast<native_socket>(fd_), queue) != 0) { close(); return false; }
    sockaddr_in bound{};
    socklen_type len = sizeof bound;
    if (getsockname(static_cast<native_socket>(fd_), reinterpret_cast<sockaddr*>(&bound), &len) == 0) port_ = ntohs(bound.sin_port);
    return true;
}

bool TcpListener::accept(TcpStream& out, int timeout_ms, SocketAddress* peer) {
    if (fd_ < 0 || !wait_fd(fd_, false, timeout_ms)) return false;
    sockaddr_storage from{};
    socklen_type from_length = sizeof from;
    const auto fd = static_cast<std::intptr_t>(::accept(static_cast<native_socket>(fd_), reinterpret_cast<sockaddr*>(&from), &from_length));
    if (fd < 0) return false;
    if (peer != nullptr && !from_native(from, *peer)) *peer = SocketAddress{};
    out.close();
    out.fd_ = fd;
    no_sigpipe(fd);
    int one = 1;
    setsockopt(static_cast<native_socket>(fd), IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof one);
    return true;
}

namespace {
socklen_type to_native(const SocketAddress& a, sockaddr_storage& out) {
    std::memset(&out, 0, sizeof out);
    if (a.v6) {
        auto& s = reinterpret_cast<sockaddr_in6&>(out);
        s.sin6_family = AF_INET6;
        s.sin6_port = htons(a.port);
        std::memcpy(&s.sin6_addr, a.ip.data(), 16);
        return sizeof(sockaddr_in6);
    }
    auto& s = reinterpret_cast<sockaddr_in&>(out);
    s.sin_family = AF_INET;
    s.sin_port = htons(a.port);
    std::memcpy(&s.sin_addr, a.ip.data(), 4);
    return sizeof(sockaddr_in);
}

bool from_native(const sockaddr_storage& in, SocketAddress& out) {
    out = SocketAddress{};
    if (in.ss_family == AF_INET6) {
        const auto& s = reinterpret_cast<const sockaddr_in6&>(in);
        static constexpr std::uint8_t kMapped[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};
        out.port = ntohs(s.sin6_port);
        if (std::memcmp(&s.sin6_addr, kMapped, 12) == 0) {
            std::memcpy(out.ip.data(), reinterpret_cast<const std::uint8_t*>(&s.sin6_addr) + 12, 4);  // an IPv4 peer on a dual-stack socket
        } else {
            std::memcpy(out.ip.data(), &s.sin6_addr, 16);
            out.v6 = true;
        }
        return true;
    }
    if (in.ss_family == AF_INET) {
        const auto& s = reinterpret_cast<const sockaddr_in&>(in);
        out.port = ntohs(s.sin_port);
        std::memcpy(out.ip.data(), &s.sin_addr, 4);
        return true;
    }
    return false;
}

#if defined(_WIN32)
std::string system_text(int code) {
    wchar_t* text = nullptr;
    const DWORD n = ::FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, static_cast<DWORD>(code), 0,
                                     reinterpret_cast<wchar_t*>(&text), 0, nullptr);
    std::string out;
    if (n != 0 && text != nullptr) {
        const int bytes = ::WideCharToMultiByte(CP_UTF8, 0, text, static_cast<int>(n), nullptr, 0, nullptr, nullptr);
        out.resize(static_cast<std::size_t>(bytes > 0 ? bytes : 0));
        if (bytes > 0) ::WideCharToMultiByte(CP_UTF8, 0, text, static_cast<int>(n), out.data(), bytes, nullptr, nullptr);
    }
    if (text != nullptr) ::LocalFree(text);
    return out;
}
#endif

// How a receive that took no bytes ended: nothing waits, something was taken that carries nothing, or the socket failed.
enum class Refused : std::uint8_t { Empty, PassedOver, Failed };
Refused refused() noexcept {
#if defined(_WIN32)
    switch (WSAGetLastError()) {
        case WSAEWOULDBLOCK: return Refused::Empty;
        case WSAEMSGSIZE:
        case WSAECONNRESET:
        case WSAENETRESET: return Refused::PassedOver;
        default: return Refused::Failed;
    }
#else
    if (errno == EAGAIN || errno == EWOULDBLOCK) return Refused::Empty;
    return errno == EINTR || errno == ECONNREFUSED ? Refused::PassedOver : Refused::Failed;
#endif
}
}  // namespace

SendFailureKind send_failure_kind(int os_error) noexcept {
#if defined(_WIN32)
    switch (os_error) {
        case WSAENETUNREACH:
        case WSAEHOSTUNREACH: return SendFailureKind::NoRoute;
        case WSAENETDOWN:
        case WSAENETRESET:
        case WSAEADDRNOTAVAIL: return SendFailureKind::NetworkDown;
        case WSAEACCES: return SendFailureKind::Permission;
        case WSAENOBUFS:
        case WSAEWOULDBLOCK: return SendFailureKind::BufferFull;
        case WSAEMSGSIZE: return SendFailureKind::TooLarge;
        case WSAECONNREFUSED:
        case WSAECONNRESET:
        case WSAEHOSTDOWN: return SendFailureKind::Unreachable;
        default: return SendFailureKind::Other;
    }
#else
    // EAGAIN and EWOULDBLOCK are one value on some systems, so no switch
    if (os_error == ENETUNREACH || os_error == EHOSTUNREACH) return SendFailureKind::NoRoute;
    if (os_error == ENETDOWN || os_error == ENETRESET || os_error == EADDRNOTAVAIL) return SendFailureKind::NetworkDown;
    if (os_error == EACCES || os_error == EPERM) return SendFailureKind::Permission;
    if (os_error == ENOBUFS || os_error == EAGAIN || os_error == EWOULDBLOCK) return SendFailureKind::BufferFull;
    if (os_error == EMSGSIZE) return SendFailureKind::TooLarge;
    if (os_error == ECONNREFUSED || os_error == EHOSTDOWN) return SendFailureKind::Unreachable;
    return SendFailureKind::Other;
#endif
}

bool resolve_address(std::string_view host, std::uint16_t port, SocketAddress& out, bool v6) {
    (void)net_init();
    addrinfo hints{};
    hints.ai_family = v6 ? AF_INET6 : AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    addrinfo* res = nullptr;
    const std::string h(host);
    if (getaddrinfo(h.c_str(), nullptr, &hints, &res) != 0 || res == nullptr) return false;
    sockaddr_storage storage{};
    std::memcpy(&storage, res->ai_addr, std::min<std::size_t>(static_cast<std::size_t>(res->ai_addrlen), sizeof storage));
    freeaddrinfo(res);
    if (!from_native(storage, out)) return false;
    out.port = port;
    return true;
}

bool numeric_address(std::string_view text, SocketAddress& out) noexcept {
    (void)net_init();
    std::array<char, 64> copy{};
    if (text.empty() || text.size() >= copy.size() || text.find('\0') != std::string_view::npos) return false;
    std::copy(text.begin(), text.end(), copy.begin());
    SocketAddress a;
    a.v6 = text.find(':') != std::string_view::npos;
    if (inet_pton(a.v6 ? AF_INET6 : AF_INET, copy.data(), a.ip.data()) != 1) return false;
    out = a;
    return true;
}

std::string format_address(const SocketAddress& a) {
    char text[64] = {};
    if (a.v6) {
        inet_ntop(AF_INET6, a.ip.data(), text, sizeof text);
        return "[" + std::string(text) + "]:" + std::to_string(a.port);
    }
    inet_ntop(AF_INET, a.ip.data(), text, sizeof text);
    return std::string(text) + ":" + std::to_string(a.port);
}

UdpSocket::~UdpSocket() { close(); }
void UdpSocket::close() noexcept { if (fd_ >= 0) { JAGE_CLOSE(static_cast<native_socket>(fd_)); fd_ = -1; } }

bool UdpSocket::open(const SocketAddress& bind_to, std::size_t buffer_bytes) {
    (void)net_init();
    close();
#if defined(__EMSCRIPTEN__)
    // a wasm32 module has no sockets: the browser's WebSocket and WebTransport objects are its network
    return false;
#endif
    const auto s = socket(bind_to.v6 ? AF_INET6 : AF_INET, SOCK_DGRAM, IPPROTO_UDP);
#if defined(_WIN32)
    if (s == INVALID_SOCKET) return false;
#else
    if (s < 0) return false;
#endif
    fd_ = static_cast<std::intptr_t>(s);
    const int size = static_cast<int>(std::min<std::size_t>(buffer_bytes, std::size_t{1} << 26));
    setsockopt(s, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&size), sizeof size);
    setsockopt(s, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&size), sizeof size);
    if (bind_to.v6) {
        int off = 0;
        setsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<const char*>(&off), sizeof off);
    }
#if defined(_WIN32)
    u_long on = 1;
    ioctlsocket(s, static_cast<long>(FIONBIO), &on);
    BOOL report = FALSE;  // an ICMP port unreachable must not fail the next recvfrom
    DWORD returned = 0;
    WSAIoctl(s, _WSAIOW(IOC_VENDOR, 12), &report, sizeof report, nullptr, 0, &returned, nullptr, nullptr);
#else
    fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) | O_NONBLOCK);
#endif
    sockaddr_storage addr{};
    const socklen_type length = to_native(bind_to, addr);
    if (::bind(s, reinterpret_cast<sockaddr*>(&addr), length) != 0) { close(); return false; }
    sockaddr_storage bound{};
    socklen_type bound_length = sizeof bound;
    if (getsockname(s, reinterpret_cast<sockaddr*>(&bound), &bound_length) != 0 || !from_native(bound, local_)) { close(); return false; }
    if (bind_to.v6) local_.v6 = true;
    return true;
}

bool UdpSocket::send_to(const SocketAddress& to, std::span<const std::uint8_t> data) {
    if (fd_ < 0) return false;
    sockaddr_storage addr{};
    SocketAddress target = to;
    if (local_.v6 && !to.v6) {  // an IPv4 peer through a dual-stack socket
        target.ip = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff, to.ip[0], to.ip[1], to.ip[2], to.ip[3]};
        target.v6 = true;
    }
    const socklen_type length = to_native(target, addr);
    const auto attempt = [&] { return ::sendto(static_cast<native_socket>(fd_), reinterpret_cast<const char*>(data.data()), static_cast<len_type>(data.size()), kSendFlags, reinterpret_cast<const sockaddr*>(&addr), length); };
    auto n = attempt();
#if !defined(_WIN32)
    while (n < 0 && errno == EINTR) n = attempt();
#endif
    if (n == static_cast<decltype(n)>(data.size())) return true;
    if (n >= 0) {
        note_send_failure(0, "the system took " + std::to_string(n) + " of " + std::to_string(data.size()) + " bytes (error 0)", to);
        return false;
    }
#if defined(_WIN32)
    const int code = WSAGetLastError();
    note_send_failure(code, send_failure_text(code, system_text(code), to), to);
#else
    const int code = errno;
    note_send_failure(code, send_failure_text(code, std::strerror(code), to), to);
#endif
    return false;
}

std::ptrdiff_t UdpSocket::recv_from(SocketAddress& from, std::span<std::uint8_t> out) {
    if (fd_ < 0) return -1;
    for (std::uint32_t taken = 0; taken < kPassedOverPerCall; ++taken) {
        sockaddr_storage addr{};
        socklen_type length = sizeof addr;
        const auto n = ::recvfrom(static_cast<native_socket>(fd_), reinterpret_cast<char*>(out.data()), static_cast<len_type>(out.size()), 0, reinterpret_cast<sockaddr*>(&addr), &length);
        if (n > 0 && from_native(addr, from)) return static_cast<std::ptrdiff_t>(n);
        const Refused why = n < 0 ? refused() : Refused::PassedOver;
        if (why == Refused::Empty) return 0;
        if (why == Refused::Failed) return -1;
        ++passed_over_;
    }
    return kPassedOver;
}

bool UdpSocket::wait(int timeout_ms) { return fd_ >= 0 && wait_fd(fd_, false, timeout_ms); }

bool UdpSocket::set_broadcast(bool on) {
    if (fd_ < 0) return false;
    int value = on ? 1 : 0;
    return setsockopt(static_cast<native_socket>(fd_), SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&value), sizeof value) == 0;
}

}  // namespace jage::platform
