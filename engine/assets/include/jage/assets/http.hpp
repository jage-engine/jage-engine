#pragma once
// A small HTTP/1.1 client and server: Content-Length and chunked bodies, http and https, bearer tokens.
#include <atomic>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "jage/core/lifetime.hpp"
#include "jage/platform/net.hpp"
#include "jage/platform/tls.hpp"

namespace jage::assets::http {

struct Header { std::string name, value; };  // names are lowercase in a received message

struct Url {
    bool secure = false;
    std::string host;
    std::uint16_t port = 80;
    std::string path = "/";  // with the query
};
// http://host[:port]/path or https://host[:port]/path, an IPv6 host in brackets (kept without them); no space or control byte anywhere.
[[nodiscard]] bool parse_url(std::string_view url, Url& out);
// localhost, 127.a.b.c (decimal parts 0 to 255) and ::1: an address that never leaves the machine (a plain request to localhost connects to 127.0.0.1, never a resolver's answer).
[[nodiscard]] bool is_loopback_host(std::string_view host) noexcept;
// The Host header value of a request to this URL.
[[nodiscard]] std::string host_header(const Url& url);

struct Response {
    int status = 0;
    std::vector<std::uint8_t> body;
    std::string content_type;
    std::vector<Header> headers;
    std::uint64_t content_length = 0;  // what the message announced (a HEAD response has no body)
    bool tls_failed = false;           // the server took the connection and the TLS handshake failed: its certificate did not verify, or it speaks no TLS
    bool stalled = false;              // request: no byte of the answer came for timeout_ms, and the request was given up
    bool too_large = false;            // request: the answer announced a body longer than max_response_bytes
};

struct Options {
    int timeout_ms = 10000;      // the stall limit: the longest wait for the next byte of the answer; no total limit but deadline_ns
    int connect_timeout_ms = 0;  // 0: timeout_ms
    std::int64_t deadline_ns = 0;  // platform::monotonic_ns() by which the whole request has ended; 0: none, in a page small_answer_deadline
    std::string bearer;        // sent as "Authorization: Bearer <token>"
    std::vector<Header> headers;
    std::string tls_pin;       // lowercase hex SHA-256 of the server certificate; empty: the system trust store decides
    bool tls_verify = true;
    std::uint64_t max_response_bytes = std::uint64_t{4} << 30;
    // the body's bytes received so far and its length (0: not known), after each read of the body; false stops the request (it fails)
    std::function<bool(std::uint64_t received, std::uint64_t total)> on_body;
    const std::atomic<bool>* stop = nullptr;  // with deadline_ns: true ends a wait for the answer within a tenth of a second; over TLS at the next byte or the wait's end
};
[[nodiscard]] bool request(std::string_view method, std::string_view url, std::span<const std::uint8_t> body, Response& out, const Options& options);
// The deadline_ns of a request whose answer is small: max(timeout_ms, 60 s) from now, and 1 ms more per KB of upload.
[[nodiscard]] std::int64_t small_answer_deadline(int timeout_ms, std::size_t upload_bytes = 0) noexcept;
// A small answer under timeout_ms, ended by small_answer_deadline at the latest.
[[nodiscard]] inline bool request(std::string_view method, std::string_view url, std::span<const std::uint8_t> body, Response& out, int timeout_ms = 10000) {
    Options options;
    options.timeout_ms = timeout_ms;
    options.deadline_ns = small_answer_deadline(timeout_ms, body.size());
    return request(method, url, body, out, options);
}

// A download into "<file>.partial", hashed while written, resumed, renamed when size and hash agree (manual 28, "Downloads and archives").
inline constexpr int kMaxRedirects = 5;
// Why nothing is downloaded where platform::tls_available() is false, and what helps; `instead` is the way without a download.
[[nodiscard]] std::string https_refusal(std::string_view instead);
// What this system lacks for a request to `url` that brought no answer (`status` 0), "; " in front; empty for http, an answer or a system that lacks nothing.
[[nodiscard]] std::string https_lack(std::string_view url, int status, std::string_view tls_pin = {});

struct DownloadOptions {
    std::uint64_t expected_size = 0;  // 0: not known, and a partial file is started again
    std::string expected_sha256;      // 64 lowercase hex digits; empty: not checked, and a partial file is started again
    std::uint64_t max_bytes = std::uint64_t{16} << 30;  // the most a body without expected_size may bring
    std::function<void(std::uint64_t done, std::uint64_t total)> progress;  // after each piece; total is expected_size
    const std::atomic<bool>* cancel = nullptr;  // read between pieces; a cancelled download keeps its partial file
    std::string tls_pin;              // as in Options; empty: the system trust store decides
    bool tls_verify = true;
    int connect_timeout_ms = 10000;
    int stall_timeout_ms = 60000;     // the longest wait for the next byte
    std::string bearer;               // "Authorization: Bearer <token>" to the URL's own scheme, host and port only; never in an error
    std::string by_hand;              // what https_refusal says to do instead; empty: download the URL with a browser
};
struct DownloadResult {
    int status = 0;                   // the last HTTP status
    std::uint64_t bytes = 0;          // the file's size
    std::uint64_t resumed_from = 0;   // the bytes of a partial file the download continued
    std::string sha256;               // lowercase hex of the file
    std::string url;                  // where the body came from, after redirects
    int redirects = 0;
    bool cancelled = false;
    bool tls_failed = false;          // the certificate did not verify, or is not the pinned one
    bool wrong_bytes = false;         // the server's bytes are not of the expected size or hash
    std::string error;                // one sentence when download returns false
};
[[nodiscard]] bool download(std::string_view url, std::string_view file, const DownloadOptions& options, DownloadResult& result);

// A TCP or TLS stream behind one interface.
class Connection {
public:
    Connection() = default;
    explicit Connection(platform::TcpStream tcp) : stream_(std::move(tcp)) {}
    explicit Connection(platform::TlsStream tls) : stream_(std::move(tls)) {}
    [[nodiscard]] bool send_all(std::span<const std::uint8_t> data);
    [[nodiscard]] bool send_all(std::string_view text) { return send_all(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()), text.size())); }
    [[nodiscard]] std::ptrdiff_t recv_some(std::span<std::uint8_t> out);
    void set_timeout(int ms);
    [[nodiscard]] bool open() const;
    // A plain TCP stream: whether data or a close is pending within `ms`; nullopt for TLS, whose buffered bytes no socket wait sees.
    [[nodiscard]] std::optional<bool> wait_readable(int ms) const;
private:
    std::variant<std::monostate, platform::TcpStream, platform::TlsStream> stream_;
};

struct Request {
    std::string method, path;
    std::vector<Header> headers;
    std::vector<std::uint8_t> body;
    [[nodiscard]] std::string_view header(std::string_view lowercase_name) const noexcept JAGE_LIFETIMEBOUND;
};
// The parsers of the server and of request(), on bytes without a connection. A head is everything before its empty line.
// 0 when a request head parses (method, path, headers, Content-Length), else the status the server answers: 400, or 411 for a Transfer-Encoding.
[[nodiscard]] int parse_request_head(std::string_view head, Request& out, std::uint64_t& content_length);
// A response head: status, headers, content type, the announced length; `has_length` when it carries a valid Content-Length. False when malformed.
[[nodiscard]] bool parse_response_head(std::string_view head, Response& out, bool& has_length);
// A chunked body and its trailers at the start of `bytes`; `consumed` is their size. False when malformed, cut short or over `max_bytes`.
[[nodiscard]] bool decode_chunked(std::span<const std::uint8_t> bytes, std::vector<std::uint8_t>& out, std::uint64_t max_bytes, std::size_t& consumed);

using Handler = std::function<void(const Request&, Response&)>;
// Runs after the head is read: a status other than 0 answers without reading the body, with `answer` where the check filled it, else a plain one of that status.
using HeadCheck = std::function<int(const Request& head, std::uint64_t content_length, Response& answer)>;

struct TlsIdentity {
    std::vector<std::uint8_t> pkcs12;
    std::string password;
};
struct ServerOptions {
    std::uint64_t max_body_bytes = std::uint64_t{1} << 30;
    unsigned workers = 0;                 // 0: the hardware threads, between 4 and 32
    int head_timeout_ms = 5000;           // the request head must be complete this long after the connection was taken
    int idle_timeout_ms = 10000;          // a silent connection, or a TLS handshake that is not finished, is dropped after this long
    int request_timeout_ms = 600000;      // the body has this long once the head passed the check; a refused one is read away after the answer, to 8 MiB and the head's deadline
};

class Server {
public:
    [[nodiscard]] bool listen(std::string_view bind_address, std::uint16_t port, const TlsIdentity* tls, std::string& error);
    [[nodiscard]] std::uint16_t port() const noexcept { return secure_ ? tls_.port() : tcp_.port(); }
    [[nodiscard]] bool secure() const noexcept { return secure_; }
    // Accepts until `stopped`; the workers are joined before it returns.
    void run(const Handler& handler, const HeadCheck& head_check, const ServerOptions& options, const std::function<bool()>& stopped);
private:
    platform::TcpListener tcp_;
    platform::TlsListener tls_;
    bool secure_ = false;
};

[[nodiscard]] std::string_view reason_phrase(int status) noexcept;

}  // namespace jage::assets::http
