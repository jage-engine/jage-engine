#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/net/link.hpp"
#include "jage/platform/tls.hpp"

// WebSocket adapter (manual 25): one transport datagram per binary message, so browsers run the same transport over wss.
namespace jage::net {

inline constexpr std::string_view kWebSocketSubprotocol = "jage-net-1";
inline constexpr std::uint16_t kWebSocketPortMarker = 0x5753;  // the port of every session address: never equals a loopback address

struct WebSocketServerOptions {
    std::string path = "/jage";                  // the request path that upgrades; any other path is a 404
    std::vector<std::string> allowed_origins;    // exact Origin values (browser pages); empty: any, a missing Origin passes only then
    std::vector<std::string> allowed_hosts;      // names the Host header may carry, without a port; empty: any, another one is a 421
    std::vector<std::uint8_t> pkcs12;            // a PKCS#12 identity serves wss through the platform's TLS; empty: plain ws
    std::string pkcs12_password;
    std::uint32_t max_sessions = 256;            // open connections, upgraded or not; one more is closed unanswered, with join_timeout_ms the oldest without a joined client is instead
    std::uint32_t max_waiting_per_source = 0;    // plain ws: connections one source address may hold while their client has not joined the game; 0: any number
    std::vector<Address> proxies;                // TLS proxies besides those on this machine: a connection of one counts under the last X-Forwarded-For entry
    std::uint32_t receive_queue_limit = 128;     // datagrams queued per session before the transport reads them; more are dropped
    int handshake_timeout_ms = 5000;             // the whole HTTP upgrade must arrive within this
    int idle_timeout_ms = 30000;                 // a session that completes no frame within this is closed, until its client joined: the transport says when that one is gone
    int join_timeout_ms = 0;                     // a session whose client has not joined the game this long after the upgrade is closed; 0: never
    int tls_handshake_timeout_ms = 10000;        // wss: a TLS handshake still open this long after the connection was taken is dropped
    std::int64_t (*clock)() noexcept = nullptr;  // nanoseconds the handshake and idle timers read (null: the platform's monotonic clock; a test sets its own)
};

struct WebSocketStats {
    std::uint64_t accepted = 0;           // TCP (or TLS) connections taken from the listener
    std::uint64_t upgraded = 0;           // handshakes completed
    std::uint64_t refused = 0;            // handshakes answered with an HTTP error or dropped
    std::uint64_t protocol_closes = 0;    // sessions closed after a frame that broke the protocol
    std::uint64_t rejected_full = 0;      // connections closed at once because max_sessions was reached
    std::uint64_t rejected_source = 0;    // connections refused because their source held max_waiting_per_source already
    std::uint64_t never_joined = 0;       // sessions closed by join_timeout_ms
    std::uint64_t gave_way = 0;           // sessions without a joined client closed for a new one because max_sessions was reached
    std::uint64_t datagrams_in = 0;       // binary messages queued for the transport
    std::uint64_t datagrams_out = 0;      // datagrams queued for a socket
    std::uint64_t datagrams_dropped = 0;  // a full receive queue or send queue
};

// 0 when an upgrade request's header block (through its empty line) opens a session under the options' path, hosts and origins, else the
// HTTP status to answer; `accept` is the Sec-WebSocket-Accept value, `subprotocol` whether jage-net-1 was offered (manual 25).
[[nodiscard]] int websocket_upgrade_status(std::string_view request_head, const WebSocketServerOptions& options, std::string& accept, bool& subprotocol);

// What a frame reader reports, once per complete frame.
class WebSocketFrameSink {
public:
    virtual ~WebSocketFrameSink() = default;
    virtual void message(std::span<const std::uint8_t> datagram) = 0;  // a whole binary message, reassembled
    virtual void ping(std::span<const std::uint8_t> payload) = 0;
    // The peer's close frame (`code` 0: it carried none), or with `failure` a broken frame and the close code to answer it with.
    virtual void close(std::uint16_t code, bool failure, std::string_view why) = 0;
};

// The frames one connection receives (RFC 6455 section 5): a server reads masked frames, a client unmasked ones.
class WebSocketFrameReader {
public:
    explicit WebSocketFrameReader(bool server) noexcept : server_(server) {}
    // Every complete frame at the front of `buffer`, unmasked in place; returns the bytes consumed. Nothing is read after a close.
    std::size_t consume(std::span<std::uint8_t> buffer, WebSocketFrameSink& sink);
    [[nodiscard]] bool stopped() const noexcept { return stopped_; }
private:
    bool server_;
    bool stopped_ = false, in_message_ = false;
    std::size_t message_len_ = 0;
    std::array<std::uint8_t, kMaxDatagram> message_{};
};

// Accepts WebSocket connections; every session is one peer address of the transport's Server.
class WebSocketServerLink final : public Link {
public:
    WebSocketServerLink();
    ~WebSocketServerLink() override;
    WebSocketServerLink(const WebSocketServerLink&) = delete;
    WebSocketServerLink& operator=(const WebSocketServerLink&) = delete;
    // Binds an IPv4 address (empty: any), port 0 picks one; false on failure, also for a PKCS#12 identity without system TLS.
    [[nodiscard]] bool listen(std::string_view bind_address, std::uint16_t port, const WebSocketServerOptions& options = {});
    // Closes every session with 1001 and joins the threads.
    void close();
    [[nodiscard]] std::uint16_t port() const noexcept;
    [[nodiscard]] bool secure() const noexcept;
    [[nodiscard]] std::size_t session_count() const;  // upgraded sessions still open
    [[nodiscard]] WebSocketStats stats() const;
    // false for an unknown or closed session, a datagram that is empty or over kMaxDatagram, or a full send queue
    bool send(const Address& to, std::span<const std::uint8_t> datagram) override;
    std::ptrdiff_t receive(Address& from, std::span<std::uint8_t> out) override;
    [[nodiscard]] Address local_address() const override;
    void joined(const Address& peer) override;
    void disconnected(const Address& peer) override;  // closes the session with 1000, behind the datagrams queued for it
    [[nodiscard]] Address source(const Address& peer) const override;  // the session's own address when a proxy names no client
    [[nodiscard]] Address remote(const Address& peer) const override;  // the proxy's when it names no client
    [[nodiscard]] bool any_thread() const noexcept override { return true; }
    struct Impl;
private:
    std::unique_ptr<Impl> impl_;
};

// One connection to a WebSocket server; the transport's Client runs over it with server_address() as the override.
class WebSocketClientLink final : public Link {
public:
    WebSocketClientLink();
    ~WebSocketClientLink() override;
    WebSocketClientLink(const WebSocketClientLink&) = delete;
    WebSocketClientLink& operator=(const WebSocketClientLink&) = delete;
    // A ws:// or wss:// url; `origin`, when not empty, is sent as the Origin header (an allow-listing server needs one).
    [[nodiscard]] bool connect(std::string_view url, const platform::TlsClientOptions& tls = {}, int timeout_ms = 5000, std::string_view origin = {});
    void close();
    [[nodiscard]] bool connected() const noexcept;
    // The address the server has on this link; pass it to Client::connect.
    [[nodiscard]] Address server_address() const noexcept { return Address::local(1, kWebSocketPortMarker); }
    [[nodiscard]] WebSocketStats stats() const;
    bool send(const Address& to, std::span<const std::uint8_t> datagram) override;
    // Negative once the connection is closed and the queue is empty
    std::ptrdiff_t receive(Address& from, std::span<std::uint8_t> out) override;
    [[nodiscard]] Address local_address() const override { return Address::local(0, kWebSocketPortMarker); }
    [[nodiscard]] bool closed() const noexcept override { return !connected(); }
    [[nodiscard]] bool any_thread() const noexcept override { return true; }
    struct Impl;
private:
    std::unique_ptr<Impl> impl_;
};

}  // namespace jage::net
