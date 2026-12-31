#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/core/lifetime.hpp"

namespace jage::platform {

// Blocking TCP over BSD sockets and Winsock for the cache server, the asset library and tooling.
[[nodiscard]] bool net_init() noexcept;   // once per process (Winsock); idempotent
void net_shutdown() noexcept;

struct SocketAddress;

class TcpStream {
public:
    TcpStream() = default;
    ~TcpStream();
    TcpStream(TcpStream&& o) noexcept : fd_(o.fd_) { o.fd_ = -1; }
    TcpStream& operator=(TcpStream&& o) noexcept { if (this != &o) { close(); fd_ = o.fd_; o.fd_ = -1; } return *this; }
    TcpStream(const TcpStream&) = delete;
    TcpStream& operator=(const TcpStream&) = delete;
    [[nodiscard]] bool connect(std::string_view host, std::uint16_t port, int timeout_ms = 5000);
    [[nodiscard]] bool send_all(std::span<const std::uint8_t> data);
    [[nodiscard]] bool send_all(std::string_view text) { return send_all(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()), text.size())); }
    [[nodiscard]] std::ptrdiff_t recv_some(std::span<std::uint8_t> out);  // 0 on orderly close, negative on error
    [[nodiscard]] bool wait_readable(int timeout_ms) const;  // data or a close is pending; false on timeout; a negative timeout waits without limit
    [[nodiscard]] bool open() const noexcept { return fd_ >= 0; }
    void set_timeout(int ms);
    void close() noexcept;
    void shutdown() noexcept;  // both directions: the peer reads its end, a thread waiting on this stream wakes; the socket stays until close
    [[nodiscard]] std::intptr_t native() const noexcept { return fd_; }
private:
    friend class TcpListener;
    std::intptr_t fd_ = -1;
};

// The queue of connections a listener asks for; macOS holds at most kern.ipc.somaxconn of them (128 by default).
inline constexpr int kListenBacklog = 512;

class TcpListener {
public:
    TcpListener() = default;
    ~TcpListener();
    TcpListener(const TcpListener&) = delete;
    TcpListener& operator=(const TcpListener&) = delete;
    [[nodiscard]] bool listen(std::string_view bind_address, std::uint16_t port, int backlog = kListenBacklog);
    [[nodiscard]] std::uint16_t port() const noexcept { return port_; }  // the bound port (useful with port 0)
    [[nodiscard]] bool accept(TcpStream& out, int timeout_ms, SocketAddress* peer = nullptr);  // false on timeout or error, a negative timeout waits without limit; `peer`: who connected
    void close() noexcept;
private:
    std::intptr_t fd_ = -1;
    std::uint16_t port_ = 0;
};

// An IPv4 or IPv6 endpoint; an IPv4 address fills the first four bytes of `ip`.
struct SocketAddress {
    std::array<std::uint8_t, 16> ip{};
    std::uint16_t port = 0;
    bool v6 = false;
    [[nodiscard]] bool operator==(const SocketAddress&) const noexcept = default;
};
// A numeric address or a host name (its first result of the wanted family); false when it does not resolve.
[[nodiscard]] bool resolve_address(std::string_view host, std::uint16_t port, SocketAddress& out, bool v6 = false);
[[nodiscard]] bool numeric_address(std::string_view text, SocketAddress& out) noexcept;  // "1.2.3.4" or "::1" alone, never a name lookup; port 0
[[nodiscard]] std::string format_address(const SocketAddress& a);  // "1.2.3.4:5" or "[::1]:5"
// A private, link-local or unique-local address: IPv4 10/8, 172.16/12, 192.168/16, 169.254/16; IPv6 fc00::/7, fe80::/10.
[[nodiscard]] bool is_lan_address(const SocketAddress& a) noexcept;

// Where a UDP send failed (manual 04, "UDP send failures"): every kind but Unreachable failed on this machine.
enum class SendFailureKind : std::uint8_t { None, NoRoute, NetworkDown, Permission, BufferFull, TooLarge, Unreachable, Other };
[[nodiscard]] std::string_view send_failure_kind_name(SendFailureKind k) noexcept;
[[nodiscard]] bool local_send_failure(SendFailureKind k) noexcept;
// The kind of an OS error of a send: errno, or the Winsock error on Windows.
[[nodiscard]] SendFailureKind send_failure_kind(int os_error) noexcept;
// The OS text trimmed, with its number: "Message too long (error 40)"; on Apple systems a host-unreachable LAN address adds the Local Network hint.
[[nodiscard]] std::string send_failure_text(int os_error, std::string os_text, const SocketAddress& to);

struct SendFailure {
    SendFailureKind kind = SendFailureKind::None;
    int code = 0;             // the OS error
    SocketAddress to{};
    std::uint64_t count = 0;  // sends that failed with `code` to `to`
    std::string text;         // send_failure_text of the OS error
};
inline constexpr std::int64_t kSendFailureLineIntervalNs = 10'000'000'000;  // repeats of one failure are named at most this often
inline constexpr std::size_t kSendFailureRecords = 16;  // distinct failures named one by one; past these, an error counts for all further destinations

// UdpSocket::recv_from: this many datagrams in a row carried nothing and are taken; more may wait, so the caller asks again.
inline constexpr std::ptrdiff_t kPassedOver = -2;
inline constexpr std::uint32_t kPassedOverPerCall = 16;

// Non-blocking UDP for the transport (manual 25): whole datagrams in and out; one thread at a time.
class UdpSocket {
public:
    UdpSocket() = default;
    ~UdpSocket();
    UdpSocket(UdpSocket&& o) noexcept : fd_(o.fd_), local_(o.local_), failures_(std::move(o.failures_)), failure_interval_ns_(o.failure_interval_ns_), passed_over_(o.passed_over_) { o.fd_ = -1; }
    UdpSocket& operator=(UdpSocket&& o) noexcept {
        if (this != &o) { close(); fd_ = o.fd_; local_ = o.local_; failures_ = std::move(o.failures_); failure_interval_ns_ = o.failure_interval_ns_; passed_over_ = o.passed_over_; o.fd_ = -1; }
        return *this;
    }
    UdpSocket(const UdpSocket&) = delete;
    UdpSocket& operator=(const UdpSocket&) = delete;
    [[nodiscard]] bool open(const SocketAddress& bind, std::size_t buffer_bytes = std::size_t{1} << 20);  // port 0 picks one
    // false when the OS did not take the datagram: each distinct failure is a Warning, its repeats are counted (manual 04)
    [[nodiscard]] bool send_to(const SocketAddress& to, std::span<const std::uint8_t> data);
    // Bytes of one datagram, 0 when none is waiting, kPassedOver, or another negative value on error. What carries nothing is passed over:
    // an empty datagram, a longer one than `out` that Windows refuses (the others cut it), the report of a send that met a closed port.
    [[nodiscard]] std::ptrdiff_t recv_from(SocketAddress& from, std::span<std::uint8_t> out);
    [[nodiscard]] std::uint64_t passed_over() const noexcept { return passed_over_; }  // since the socket was made
    [[nodiscard]] bool wait(int timeout_ms);  // true when a datagram is waiting; a negative timeout waits without limit
    [[nodiscard]] bool set_broadcast(bool on);
    [[nodiscard]] bool open() const noexcept { return fd_ >= 0; }
    [[nodiscard]] const SocketAddress& local_address() const noexcept JAGE_LIFETIMEBOUND { return local_; }
    void close() noexcept;
    [[nodiscard]] SendFailure last_send_failure() const;          // the latest failed send and its count; kind None while none failed
    // every distinct failure in the order they first happened; one counting an error for all further destinations has an empty `to`
    [[nodiscard]] std::vector<SendFailure> send_failures() const;
    [[nodiscard]] std::uint64_t failed_sends() const noexcept;
    void set_send_failure_interval(std::int64_t ns) noexcept { failure_interval_ns_ = ns; }
private:
    struct FailureLog;
    struct FailureLogEnd { void operator()(FailureLog* log) const noexcept; };
    // the common bookkeeping of a send the OS refused, which a platform's send_to calls
    void note_send_failure(int code, std::string text, const SocketAddress& to);
    std::intptr_t fd_ = -1;
    SocketAddress local_{};
    std::unique_ptr<FailureLog, FailureLogEnd> failures_;
    std::int64_t failure_interval_ns_ = kSendFailureLineIntervalNs;
    std::uint64_t passed_over_ = 0;
};

}  // namespace jage::platform
