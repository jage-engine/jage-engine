#pragma once
#include <array>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/net/crypto.hpp"
#include "jage/net/token.hpp"
#include "jage/net/webtransport.hpp"

// QUIC on ngtcp2 with picotls (manual 25): the live QuicConnection and QuicListener under WebTransport.
namespace jage::net {

// An ECDSA P-256 identity: the certificate chain (DER, leaf first) and the leaf's private key.
struct QuicIdentity {
    std::vector<std::vector<std::uint8_t>> chain;
    std::array<std::uint8_t, 32> private_key{};
    [[nodiscard]] Mac leaf_sha256() const;  // what a browser pins in serverCertificateHashes
};

// A self-signed certificate for `common_name` valid from now for `days` (browsers accept pinned ones up to 14 days).
[[nodiscard]] bool make_self_signed_identity(std::string_view common_name, std::uint32_t days, std::uint64_t now_unix, QuicIdentity& out);
// A PEM certificate chain and a PEM EC private key (SEC1 or PKCS#8, P-256), as a CA issues them; false when they do not match.
[[nodiscard]] bool load_pem_identity(std::string_view certificate_pem, std::string_view private_key_pem, QuicIdentity& out);

struct QuicServerConfig {
    Address bind = Address::ipv4(0, 0, 0, 0, 443);
    QuicIdentity identity;
    std::vector<std::string> server_names;           // TLS server names a client may ask for; empty: any. A client that names none (an IP address) passes here
    std::uint32_t max_connections = 1024;
    std::int64_t idle_timeout_ns = std::int64_t{kLinkIdleSeconds} * 1'000'000'000;  // the shorter one of both ends holds
    std::uint64_t max_streams = 100;                 // bidirectional and unidirectional streams a peer may open
    std::uint64_t stream_window = 256 * 1024;        // flow control per stream and (times 16) per connection
    std::uint64_t max_datagram_frame_size = 1500;    // the DATAGRAM frames this end accepts
    std::int64_t handshake_timeout_ns = 5'000'000'000;  // a connection whose handshake has not finished by then is dropped
    std::size_t retry_threshold = 16;                // unproven handshakes before every new one must answer a Retry first; 0: always
    std::size_t max_handshakes_per_source = 4;       // handshakes in flight per source, an IPv4 address or an IPv6 network of 64 bits, before it must answer a Retry
    std::int64_t retry_token_life_ns = 10'000'000'000;
    // A handshake costs the thread that polls the server curve arithmetic, so each waits for its turn (manual 25).
    std::uint32_t handshakes_per_second = 20;        // of all sources together, evenly spaced; 0: neither limit
    std::uint32_t source_handshakes_per_second = 4;  // of one source, after sixteen times as many at once; from half of those on it answers a Retry first
    std::uint32_t retries_per_second = 2000;         // Retries and version answers to all sources, a tenth of them at once; 0: any number
    std::uint32_t token_checks_per_second = 2000;    // Retry tokens of all sources, likewise
};

struct QuicServerStats {
    std::uint64_t accepted = 0;  // connections created
    std::uint64_t retries = 0;   // Retry packets sent instead of a connection
    std::uint64_t refused = 0;   // Initials dropped: a bad Retry token, the connection cap, a source over its share or its rate, no turn in time, no Retry or check left
    std::uint64_t read = 0;        // datagrams a connection opened
    std::uint64_t waiting = 0;     // handshakes that wait for their turn now
    std::uint64_t over_share = 0;  // datagrams dropped unopened: an unfinished handshake had read its share
    std::uint64_t passed_over = 0;  // datagrams that carried nothing (UdpSocket::passed_over)
};

// Listens on UDP; poll() receives, runs every connection's timers and sends; accept() hands out each new connection once.
class QuicServer final : public QuicListener {
public:
    QuicServer();
    ~QuicServer() override;
    QuicServer(const QuicServer&) = delete;
    QuicServer& operator=(const QuicServer&) = delete;
    [[nodiscard]] bool open(const QuicServerConfig& config, std::string& error);
    void poll(std::int64_t now_ns) override;
    [[nodiscard]] bool wait(int timeout_ms);  // true when a datagram is waiting for poll()
    [[nodiscard]] std::unique_ptr<QuicConnection> accept() override;
    [[nodiscard]] Address local_address() const;
    [[nodiscard]] std::size_t connection_count() const noexcept;
    [[nodiscard]] QuicServerStats stats() const noexcept;
    struct Impl;
private:
    std::unique_ptr<Impl> impl_;
};

struct QuicClientConfig {
    std::string server_name = "localhost";           // the TLS server name
    std::vector<Mac> certificate_hashes;             // the server's leaf certificate must hash to one of these (SHA-256 of the DER)
    std::int64_t idle_timeout_ns = std::int64_t{kLinkIdleSeconds} * 1'000'000'000;  // the shorter one of both ends holds
    std::uint64_t max_streams = 100;
    std::uint64_t stream_window = 256 * 1024;
    std::uint64_t max_datagram_frame_size = 1500;
    std::int64_t handshake_timeout_ns = 10'000'000'000;
};

// Opens a client connection over its own UDP socket; its poll() does all I/O. Null with `error` set when it cannot start.
[[nodiscard]] std::unique_ptr<QuicConnection> quic_connect(const Address& server, const QuicClientConfig& config, std::int64_t now_ns, std::string& error);

}  // namespace jage::net
