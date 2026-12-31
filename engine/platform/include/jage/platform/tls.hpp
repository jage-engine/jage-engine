#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>

namespace jage::platform {

// Transport security through the platform's TLS: Network.framework on macOS, SChannel on Windows, on Linux the system's OpenSSL 3 for clients.
// Whether TlsStream::connect can open a connection; the first call on Linux loads the library.
[[nodiscard]] bool tls_available() noexcept;
// Whether TlsListener can listen: macOS and Windows; elsewhere a server runs behind a TLS terminator.
[[nodiscard]] bool tls_listener_available() noexcept;

// What this system lacks for a verified connection to a public server, and what to install; both empty where nothing is missing.
struct TlsMissing {
    std::string what, fix;
    [[nodiscard]] bool any() const noexcept { return !what.empty(); }
    [[nodiscard]] std::string sentence() const { return what + ": " + fix; }
};
[[nodiscard]] TlsMissing tls_missing();
// The version text of a TLS library the system has as a package of its own, "OpenSSL 3.0.13 30 Jan 2024"; empty for TLS that is part of the system.
[[nodiscard]] std::string tls_library();

// Whether a TLS listener can store its key in this session: on Windows a DPAPI round trip for the user, which a network logon without
// credentials fails, and then a listener refuses with kTlsNoUserKeysRefusal (manual 28, "TLS key on Windows"); true elsewhere.
[[nodiscard]] bool tls_session_stores_user_keys() noexcept;
inline constexpr std::string_view kTlsNoUserKeys = "this session cannot store user keys (network logon without credentials)";
inline constexpr std::string_view kTlsNoUserKeysRefusal = "this session cannot store user keys (network logon without credentials): start the server from an interactive logon or as a service";

struct TlsClientOptions {
    std::string pinned_sha256;  // lowercase hex SHA-256 of the server's leaf certificate (DER); empty: system trust store
    bool verify = true;         // false accepts any certificate (tests only)
};

// A blocking secure stream: a client connection or a connection a TlsListener accepted. One reader and one writer thread may use it at once;
// a send or receive that times out ends the connection and fails, and only close (or the destructor) frees the stream.
class TlsStream {
public:
    TlsStream() noexcept;
    ~TlsStream();
    TlsStream(TlsStream&& other) noexcept;
    TlsStream& operator=(TlsStream&& other) noexcept;
    TlsStream(const TlsStream&) = delete;
    TlsStream& operator=(const TlsStream&) = delete;
    // Checks the certificate as `options` say; without a pin its chain, its dates and `host`, a name or an address. Nothing falls back to less.
    [[nodiscard]] bool connect(std::string_view host, std::uint16_t port, const TlsClientOptions& options, int timeout_ms = 5000);
    [[nodiscard]] bool send_all(std::span<const std::uint8_t> data);
    [[nodiscard]] std::ptrdiff_t recv_some(std::span<std::uint8_t> out);  // 0 on orderly close, negative on error or timeout
    [[nodiscard]] bool open() const noexcept;
    void set_timeout(int ms);
    void close() noexcept;
    struct Impl;
private:
    friend class TlsListener;
    std::unique_ptr<Impl> impl_;
};

// Per listener at most this many handshakes run and as many finished streams wait for accept; a new one drops the oldest (manual 25,
// "WebSocket and WebTransport"). On Windows at most twice as many handshake threads exist: a dropped one ends within 100 ms.
inline constexpr int kTlsMaxPendingHandshakes = 64;

// Accepts TLS connections with the identity of a PKCS#12 bundle. On every platform the handshake runs off the accept caller and
// accept hands over only a stream whose handshake finished; a handshake not done after the handshake timeout is dropped.
class TlsListener {
public:
    TlsListener() noexcept;
    ~TlsListener();
    TlsListener(const TlsListener&) = delete;
    TlsListener& operator=(const TlsListener&) = delete;
    [[nodiscard]] bool listen(std::string_view bind_address, std::uint16_t port, std::span<const std::uint8_t> pkcs12, std::string_view password, std::string& error);
    [[nodiscard]] std::uint16_t port() const noexcept;
    [[nodiscard]] bool accept(TlsStream& out, int timeout_ms);  // false on timeout or error; a stream whose handshake finished
    // A connection still shaking hands this long after it was taken is dropped (default 10000, below 1 keeps the value); kept across listen().
    void set_handshake_timeout(int ms) noexcept;
    void close() noexcept;
    struct Impl;
private:
    std::unique_ptr<Impl> impl_;
    int handshake_timeout_ms_ = 10000;
};

}  // namespace jage::platform
