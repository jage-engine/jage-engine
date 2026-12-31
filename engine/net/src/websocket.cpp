#include "jage/net/websocket.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <unordered_map>
#include <utility>

#include "jage/core/diagnostics.hpp"
#include "jage/core/sha1.hpp"
#include "jage/net/crypto.hpp"
#include "jage/net/token.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "web/host_name.hpp"
#include "web/inbox.hpp"

namespace jage::net {
namespace {

constexpr std::size_t kMaxHeadBytes = 8192;                    // the HTTP header block, and the read buffer of a connection
constexpr std::size_t kMaxFrameBytes = 14 + kMaxDatagram;      // the longest frame header plus a datagram
constexpr int kPollMs = 100;                                   // socket timeout of a plain connection: how fast a stop is noticed
constexpr int kAcceptPollMs = 200;
constexpr std::size_t kOutboxLimit = 256;                      // frames queued per connection before send() reports a loss
constexpr std::size_t kThreadStackBytes = std::size_t{1} << 20;
constexpr int kWriterGraceMs = 1000;
constexpr int kLingerMs = 250;                                 // the most a closing connection reads
constexpr int kLingerPollMs = 25;                              // and how long a silence ends it
constexpr int kShutdownGraceMs = 3000;
constexpr std::size_t kMaxClosing = 32;                      // sessions on their way out whose places a full server gives away already
constexpr std::int64_t kNsPerMs = 1'000'000;
constexpr std::string_view kHandshakeGuid = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
constexpr std::uint8_t kOpContinuation = 0x0, kOpText = 0x1, kOpBinary = 0x2, kOpClose = 0x8, kOpPing = 0x9, kOpPong = 0xa;

std::int64_t now_ns() noexcept { return platform::monotonic_ns(); }

void note(core::Severity severity, std::string_view message) { core::emit(severity, "net", message); }
void note(core::Severity severity, std::string_view message, std::string_view detail) {
    std::string text(message);
    text += detail;
    core::emit(severity, "net", text);
}

constexpr std::string_view kBase64 = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

std::string base64_encode(std::span<const std::uint8_t> in) {
    std::string out;
    out.reserve((in.size() + 2) / 3 * 4);
    for (std::size_t i = 0; i < in.size(); i += 3) {
        const std::size_t left = in.size() - i;
        const std::uint32_t v = (std::uint32_t{in[i]} << 16) | (left > 1 ? std::uint32_t{in[i + 1]} << 8 : 0u) | (left > 2 ? std::uint32_t{in[i + 2]} : 0u);
        out += kBase64[(v >> 18) & 63];
        out += kBase64[(v >> 12) & 63];
        out += left > 1 ? kBase64[(v >> 6) & 63] : '=';
        out += left > 2 ? kBase64[v & 63] : '=';
    }
    return out;
}

// The decoded byte count, -1 for anything but padded standard base64 that fits `out`.
std::ptrdiff_t base64_decode(std::string_view text, std::span<std::uint8_t> out) noexcept {
    if (text.empty() || text.size() % 4 != 0) return -1;
    std::size_t n = 0;
    for (std::size_t i = 0; i < text.size(); i += 4) {
        std::uint32_t v = 0;
        std::size_t pad = 0;
        for (std::size_t k = 0; k < 4; ++k) {
            const char c = text[i + k];
            std::uint32_t digit = 0;
            if (c == '=') {
                if (i + 4 != text.size() || k < 2) return -1;
                ++pad;
            } else {
                if (pad != 0) return -1;
                const std::size_t at = kBase64.find(c);
                if (at == std::string_view::npos) return -1;
                digit = static_cast<std::uint32_t>(at);
            }
            v = (v << 6) | digit;
        }
        const std::size_t bytes = 3 - pad;
        if (n + bytes > out.size()) return -1;
        for (std::size_t k = 0; k < bytes; ++k) out[n++] = static_cast<std::uint8_t>(v >> (16 - 8 * k));
    }
    return static_cast<std::ptrdiff_t>(n);
}

std::string accept_for(std::string_view key) {
    std::string joined(key);
    joined += kHandshakeGuid;
    const auto digest = core::sha1(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(joined.data()), joined.size()));
    return base64_encode(digest);
}

char lower(char c) noexcept { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + ('a' - 'A')) : c; }

bool iequals(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i)
        if (lower(a[i]) != lower(b[i])) return false;
    return true;
}

std::string_view trim(std::string_view s) noexcept {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.remove_suffix(1);
    return s;
}

bool token_char(char c) noexcept {
    if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) return true;
    return std::string_view("!#$%&'*+-.^_`|~").find(c) != std::string_view::npos;
}

bool plain_text(std::string_view s) noexcept {
    for (const char c : s) {
        const auto u = static_cast<unsigned char>(c);
        if (u <= 0x20 || u == 0x7f) return false;
    }
    return true;
}

struct HeaderField {
    std::string_view name, value;
};

// A request or status line and its header fields, views into the connection's read buffer.
struct HttpHead {
    static constexpr std::size_t kMaxFields = 48;
    std::string_view line;
    std::array<HeaderField, kMaxFields> fields{};
    std::size_t count = 0;

    [[nodiscard]] std::size_t occurrences(std::string_view name) const noexcept {
        std::size_t n = 0;
        for (std::size_t i = 0; i < count; ++i) n += iequals(fields[i].name, name) ? 1 : 0;
        return n;
    }
    [[nodiscard]] std::string_view get(std::string_view name) const noexcept {
        for (std::size_t i = 0; i < count; ++i)
            if (iequals(fields[i].name, name)) return fields[i].value;
        return {};
    }
    // Some field of this name lists `token` in its comma separated value.
    [[nodiscard]] bool lists(std::string_view name, std::string_view token) const noexcept {
        for (std::size_t i = 0; i < count; ++i) {
            if (!iequals(fields[i].name, name)) continue;
            std::string_view rest = fields[i].value;
            while (!rest.empty()) {
                const std::size_t comma = rest.find(',');
                if (iequals(trim(rest.substr(0, comma)), token)) return true;
                if (comma == std::string_view::npos) break;
                rest.remove_prefix(comma + 1);
            }
        }
        return false;
    }
};

// `block` ends with the empty line; bare CR or LF, control characters, folded lines and bad names are refused.
bool parse_head(std::string_view block, HttpHead& out) noexcept {
    if (!block.ends_with("\r\n\r\n")) return false;
    block.remove_suffix(2);
    std::size_t pos = 0;
    bool first = true;
    while (pos < block.size()) {
        const std::size_t eol = block.find("\r\n", pos);
        if (eol == std::string_view::npos) return false;
        const std::string_view line = block.substr(pos, eol - pos);
        pos = eol + 2;
        for (const char c : line) {
            const auto u = static_cast<unsigned char>(c);
            if (c == '\r' || c == '\n' || u == 0x7f || (u < 0x20 && c != '\t')) return false;
        }
        if (line.empty()) return false;
        if (first) {
            out.line = line;
            first = false;
            continue;
        }
        if (line.front() == ' ' || line.front() == '\t') return false;
        const std::size_t colon = line.find(':');
        if (colon == std::string_view::npos || colon == 0) return false;
        const std::string_view name = line.substr(0, colon);
        for (const char c : name)
            if (!token_char(c)) return false;
        if (out.count == out.fields.size()) return false;
        out.fields[out.count++] = HeaderField{name, trim(line.substr(colon + 1))};
    }
    return !first;
}

// Blocking byte stream of a plain or a TLS connection.
class Stream {
public:
    static constexpr std::ptrdiff_t kClosed = 0, kFailed = -1, kTimedOut = -2;
    void adopt(platform::TcpStream&& s) noexcept { tcp_ = std::move(s); secure_ = false; }
    void adopt(platform::TlsStream&& s) noexcept { tls_ = std::move(s); secure_ = true; }
    [[nodiscard]] bool secure() const noexcept { return secure_; }
    [[nodiscard]] bool send_all(std::span<const std::uint8_t> data) { return secure_ ? tls_.send_all(data) : tcp_.send_all(data); }
    [[nodiscard]] bool send_all(std::string_view text) { return send_all(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()), text.size())); }
    void set_timeout(int ms) {
        timeout_ms_ = ms;
        if (secure_) tls_.set_timeout(ms); else tcp_.set_timeout(ms);
    }
    // Bytes read, kClosed at end of stream, kTimedOut after a silent timeout, else kFailed (the platform reports both alike).
    [[nodiscard]] std::ptrdiff_t recv(std::span<std::uint8_t> out) {
        const std::int64_t start = now_ns();
        const std::ptrdiff_t n = secure_ ? tls_.recv_some(out) : tcp_.recv_some(out);
        if (n >= 0) return n;
        return (now_ns() - start) * 2 >= std::int64_t{timeout_ms_} * kNsPerMs ? kTimedOut : kFailed;
    }
    void close() noexcept {
        tcp_.close();
        tls_.close();
    }
private:
    platform::TcpStream tcp_;
    platform::TlsStream tls_;
    bool secure_ = false;
    int timeout_ms_ = kPollMs;
};

struct OutFrame {
    std::uint16_t size = 0;
    bool last = false;  // a close frame: the writer stops after it
    std::array<std::uint8_t, kMaxFrameBytes> bytes{};
};

// One final frame; a client masks it with a fresh random key.
bool build_frame(OutFrame& f, std::uint8_t opcode, std::span<const std::uint8_t> payload, bool mask) noexcept {
    if (payload.size() > kMaxDatagram) return false;
    std::uint8_t* p = f.bytes.data();
    std::size_t n = 0;
    const std::uint8_t mask_bit = mask ? 0x80 : 0x00;
    p[n++] = static_cast<std::uint8_t>(0x80 | opcode);
    if (payload.size() < 126) {
        p[n++] = static_cast<std::uint8_t>(mask_bit | payload.size());
    } else {
        p[n++] = static_cast<std::uint8_t>(mask_bit | 126);
        p[n++] = static_cast<std::uint8_t>(payload.size() >> 8);
        p[n++] = static_cast<std::uint8_t>(payload.size());
    }
    if (mask) {
        std::array<std::uint8_t, 4> key{};
        random_bytes(key);
        std::memcpy(p + n, key.data(), 4);
        n += 4;
        for (std::size_t i = 0; i < payload.size(); ++i) p[n + i] = static_cast<std::uint8_t>(payload[i] ^ key[i & 3]);
    } else if (!payload.empty()) {
        std::memcpy(p + n, payload.data(), payload.size());
    }
    f.size = static_cast<std::uint16_t>(n + payload.size());
    return true;
}

bool valid_close_code(std::uint32_t code) noexcept { return (code >= 1000 && code <= 1003) || (code >= 1007 && code <= 1014) || (code >= 3000 && code <= 4999); }

struct Counters {
    std::atomic<std::uint64_t> accepted{0}, upgraded{0}, refused{0}, protocol_closes{0}, rejected_full{0}, rejected_source{0}, never_joined{0}, gave_way{0}, datagrams_in{0}, datagrams_out{0}, datagrams_dropped{0};
    [[nodiscard]] WebSocketStats snapshot() const noexcept {
        WebSocketStats s;
        s.accepted = accepted.load();
        s.upgraded = upgraded.load();
        s.refused = refused.load();
        s.protocol_closes = protocol_closes.load();
        s.rejected_full = rejected_full.load();
        s.rejected_source = rejected_source.load();
        s.never_joined = never_joined.load();
        s.gave_way = gave_way.load();
        s.datagrams_in = datagrams_in.load();
        s.datagrams_out = datagrams_out.load();
        s.datagrams_dropped = datagrams_dropped.load();
        return s;
    }
};

// The connections each source holds whose client has not joined the game.
class Waiting {
public:
    void configure(std::uint32_t limit) noexcept { limit_ = limit; }
    [[nodiscard]] bool enter(const Address& source) {
        std::lock_guard lock(mutex_);
        std::uint32_t& held = held_[source];
        if (limit_ != 0 && held >= limit_) return false;
        ++held;
        return true;
    }
    void leave(const Address& source) {
        std::lock_guard lock(mutex_);
        if (const auto it = held_.find(source); it != held_.end() && --it->second == 0) held_.erase(it);
    }
private:
    std::mutex mutex_;
    std::unordered_map<Address, std::uint32_t, AddressHash> held_;
    std::uint32_t limit_ = 0;
};

// Shared by a link and its connection threads, so a thread that outlives the link touches nothing freed.
struct Hub {
    jage::net::Inbox inbox;
    Waiting waiting;
    Counters counters;
    std::atomic<bool> unnamed_noted{false};  // a connection behind a proxy named no player, which was logged
};

struct Policy {
    std::string path;
    std::vector<std::string> allowed_origins, allowed_hosts;
    int handshake_timeout_ms = 5000;
    int idle_timeout_ms = 30000;
    int join_timeout_ms = 0;
    bool limits_sources = false;
    std::int64_t (*clock)() noexcept = nullptr;
};

const char* status_reason(int status) noexcept {
    switch (status) {
        case 400: return "Bad Request";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 408: return "Request Timeout";
        case 421: return "Misdirected Request";
        case 426: return "Upgrade Required";
        case 429: return "Too Many Requests";
        case 431: return "Request Header Fields Too Large";
        default: return "Error";
    }
}

// 0 when the request upgrades; else the HTTP status to answer with. `accept` receives the Sec-WebSocket-Accept value.
int check_upgrade_request(const HttpHead& head, const Policy& policy, std::string& accept) {
    const std::string_view line = head.line;
    const std::size_t sp1 = line.find(' ');
    const std::size_t sp2 = line.rfind(' ');
    if (!line.starts_with("GET ") || sp2 == sp1 || line.substr(sp2 + 1) != "HTTP/1.1") return 400;
    const std::string_view target = line.substr(sp1 + 1, sp2 - sp1 - 1);
    if (target.empty() || target.front() != '/' || !plain_text(target)) return 400;
    if (target.substr(0, target.find('?')) != policy.path) return 404;
    if (head.occurrences("host") != 1 || head.occurrences("content-length") > 1 || head.occurrences("transfer-encoding") != 0) return 400;
    if (const std::string_view length = head.get("content-length"); !length.empty() && length != "0") return 400;
    if (!head.lists("upgrade", "websocket") || !head.lists("connection", "upgrade")) return 426;
    if (head.occurrences("sec-websocket-version") != 1 || head.get("sec-websocket-version") != "13") return 426;
    const std::string_view key = head.get("sec-websocket-key");
    std::array<std::uint8_t, 16> raw{};
    if (head.occurrences("sec-websocket-key") != 1 || base64_decode(key, raw) != 16) return 400;
    if (!jage::net::host_listed(policy.allowed_hosts, head.get("host"))) return 421;
    if (!policy.allowed_origins.empty()) {
        if (head.occurrences("origin") != 1) return 403;
        const std::string_view origin = head.get("origin");
        const bool listed = std::ranges::any_of(policy.allowed_origins, [&](const std::string& allowed) { return iequals(allowed, origin); });
        if (!listed) return 403;
    }
    if (head.occurrences("sec-websocket-protocol") != 0 && !head.lists("sec-websocket-protocol", kWebSocketSubprotocol)) return 400;
    accept = accept_for(key);
    return 0;
}

// `line` is the request line once the block parsed (it holds no control character), empty for a block that did not.
int upgrade_status(std::string_view block, const Policy& policy, std::string& accept, bool& subprotocol, std::string& line, Address& forwarded) {
    subprotocol = false;
    line.clear();
    HttpHead head;
    if (!parse_head(block, head)) return 400;
    line = head.line;
    for (std::size_t i = head.count; i-- > 0;)
        if (iequals(head.fields[i].name, "x-forwarded-for")) {
            (void)jage::net::forwarded_address(head.fields[i].value, forwarded);
            break;
        }
    if (const int status = check_upgrade_request(head, policy, accept); status != 0) return status;
    subprotocol = head.lists("sec-websocket-protocol", kWebSocketSubprotocol);
    return 0;
}

class Connection;

struct ThreadArg {
    std::shared_ptr<Connection> connection;
};

void reader_main(void* arg) noexcept;
void writer_main(void* arg) noexcept;

// One WebSocket connection of either role: a reader thread parses frames, a writer thread drains the outbox.
class Connection final : public std::enable_shared_from_this<Connection>, public WebSocketFrameSink {
public:
    Connection(bool server, std::uint64_t id, std::shared_ptr<Hub> hub, std::shared_ptr<const Policy> policy)
        : server_(server), id_(id), peer_(Address::local(id, kWebSocketPortMarker)), hub_(std::move(hub)), policy_(std::move(policy)), frames_(server) {}
    ~Connection() override { stop_waiting(); }

    [[nodiscard]] Stream& stream() noexcept { return stream_; }
    [[nodiscard]] std::int64_t now() const noexcept { return policy_->clock != nullptr ? policy_->clock() : now_ns(); }
    [[nodiscard]] bool established() const noexcept { return established_.load(); }
    [[nodiscard]] bool closing() const noexcept { return closing_.load(); }
    [[nodiscard]] bool done() const noexcept { return reader_done_.load() && writer_done_.load(); }
    // released before the socket closes: a peer that saw the close finds the slot free even before the reaper ran
    [[nodiscard]] bool holds_slot() const noexcept { return !released_.load(); }
    // Before start(): whom the connection counts under until its client joins, false when that source holds its share already.
    [[nodiscard]] bool accepted_from(const Address& peer, bool proxy) {
        by_proxy_ = proxy;
        remote_ = jage::net::unmapped(peer);
        return proxy || !peer.valid() || wait_as(jage::net::source_of(peer));
    }
    [[nodiscard]] Address source() const noexcept { return established_.load() && source_.valid() ? source_ : peer_; }
    [[nodiscard]] Address remote() const noexcept { return established_.load() && remote_.valid() ? remote_ : peer_; }
    void joined() {
        joined_ = true;
        stop_waiting();
    }
    [[nodiscard]] bool has_client() const noexcept { return joined_.load(); }
    void give_way() {
        ++hub_->counters.gave_way;
        note(core::Severity::Trace, "websocket: a session without a joined client gives its place to a new one");
        if (established_.load()) request_close(1013, false);
        else request_stop();
    }

    // The reader thread; a client starts its writer here, a server once the upgrade succeeded.
    [[nodiscard]] bool start() {
        if (!server_ && !start_writer()) return false;
        auto* r = new ThreadArg{shared_from_this()};
        bool started = false;
        {
            std::lock_guard lock(thread_mutex_);
            started = platform::start_thread_with_stack(platform::ThreadKind::Service, kThreadStackBytes, &reader_main, r, reader_thread_);
        }
        if (started) return true;
        delete r;
        request_stop();
        join();
        return false;
    }

    // The client's upgrade, run on the caller's thread before start().
    [[nodiscard]] bool client_handshake(std::string_view request, std::string_view expected_accept, int timeout_ms) {
        const std::int64_t deadline = now() + std::int64_t{timeout_ms} * kNsPerMs;
        stream_.set_timeout(stream_.secure() ? timeout_ms : kPollMs);
        if (!stream_.send_all(request)) {
            note(core::Severity::Warning, "websocket: the upgrade request could not be sent");
            return false;
        }
        std::size_t end = 0;
        const Head got = read_head("HTTP/1.1 ", deadline, end);
        if (got != Head::Ok) {
            note(core::Severity::Warning, got == Head::Timeout ? "websocket: the server did not answer the upgrade in time" : "websocket: the server did not answer with an HTTP response");
            return false;
        }
        HttpHead head;
        if (!parse_head(std::string_view(reinterpret_cast<const char*>(rx_.data()), end + 4), head)) {
            note(core::Severity::Warning, "websocket: malformed upgrade response");
            return false;
        }
        const bool status_101 = head.line.starts_with("HTTP/1.1 101") && (head.line.size() == 12 || head.line[12] == ' ');
        const bool accepted = head.occurrences("sec-websocket-accept") == 1 && head.get("sec-websocket-accept") == expected_accept;
        const bool protocol_ok = head.occurrences("sec-websocket-protocol") == 0 || (head.occurrences("sec-websocket-protocol") == 1 && head.get("sec-websocket-protocol") == kWebSocketSubprotocol);
        if (!status_101 || head.occurrences("upgrade") != 1 || !iequals(head.get("upgrade"), "websocket") || !head.lists("connection", "upgrade") || !accepted || !protocol_ok || head.occurrences("sec-websocket-extensions") != 0) {
            note(core::Severity::Warning, "websocket: the server refused the upgrade: ", head.line);
            return false;
        }
        drop_head(end + 4);
        established_ = true;
        return true;
    }

    [[nodiscard]] bool send_datagram(std::span<const std::uint8_t> d) {
        if (d.empty() || d.size() > kMaxDatagram || !established_.load() || closing_.load()) return false;
        OutFrame f;
        if (!build_frame(f, kOpBinary, d, !server_)) return false;
        if (!enqueue(f)) {
            ++hub_->counters.datagrams_dropped;
            return false;
        }
        ++hub_->counters.datagrams_out;
        return true;
    }

    // Queues a close frame behind queued datagrams; `code` 0 sends no code. Only the first call has an effect.
    void request_close(std::uint16_t code, bool linger) {
        const std::array<std::uint8_t, 2> body = {static_cast<std::uint8_t>(code >> 8), static_cast<std::uint8_t>(code)};
        OutFrame f;
        const bool built = build_frame(f, kOpClose, std::span<const std::uint8_t>(body.data(), code != 0 ? 2 : 0), !server_);
        f.last = true;
        {
            std::lock_guard lock(out_mutex_);
            if (close_queued_) return;
            close_queued_ = true;
            closing_ = true;
            if (built) outbox_.push_back(f);
        }
        if (linger) linger_ = true;
        out_cv_.notify_all();
    }

    // Ends the connection without a close frame; one already queued still goes out.
    void request_stop() {
        {
            std::lock_guard lock(out_mutex_);
            closing_ = true;
            if (!close_queued_) outbox_.clear();
        }
        out_cv_.notify_all();
    }

    void shutdown(std::uint16_t code) {
        if (established_.load()) request_close(code, true); else request_stop();
    }

    [[nodiscard]] bool wait_done(int timeout_ms) const {
        const std::int64_t deadline = now_ns() + std::int64_t{timeout_ms} * kNsPerMs;
        while (!done() && now_ns() < deadline) platform::sleep_ns(kNsPerMs);
        return done();
    }
    void join() noexcept {
        platform::ThreadHandle reader, writer;
        {
            std::lock_guard lock(thread_mutex_);
            reader = std::exchange(reader_thread_, platform::ThreadHandle{});
            writer = std::exchange(writer_thread_, platform::ThreadHandle{});
        }
        platform::join_thread(reader);
        platform::join_thread(writer);
    }
    void detach() noexcept {
        std::lock_guard lock(thread_mutex_);
        detached_ = true;
        platform::detach_thread(reader_thread_);
        platform::detach_thread(writer_thread_);
    }

    void run_reader() {
        platform::set_current_thread_name("jage.ws.read");
        if (!server_ || server_handshake()) read_loop();
        finish();
    }

    void run_writer() {
        platform::set_current_thread_name("jage.ws.write");
        for (;;) {
            OutFrame f;
            {
                std::unique_lock lock(out_mutex_);
                out_cv_.wait(lock, [&] { return !outbox_.empty() || closing_.load(); });
                if (outbox_.empty()) break;
                f = outbox_.front();
                outbox_.pop_front();
            }
            if (!stream_.send_all(std::span<const std::uint8_t>(f.bytes.data(), f.size))) {
                dead_ = true;
                break;
            }
            if (f.last) break;
        }
        {
            std::lock_guard lock(out_mutex_);
            outbox_.clear();
            writer_done_ = true;
        }
        out_cv_.notify_all();
    }

private:
    bool wait_as(const Address& source) {
        if (!hub_->waiting.enter(source)) return false;
        source_ = source;
        waiting_ = true;
        return true;
    }
    void stop_waiting() {
        if (waiting_.exchange(false)) hub_->waiting.leave(source_);
    }

    enum class Head { Ok, BadStart, TooLarge, Timeout, Closed };

    bool start_writer() {
        auto* w = new ThreadArg{shared_from_this()};
        std::lock_guard lock(thread_mutex_);
        if (!platform::start_thread_with_stack(platform::ThreadKind::Service, kThreadStackBytes, &writer_main, w, writer_thread_)) {
            delete w;
            return false;
        }
        writer_started_ = true;
        if (detached_) platform::detach_thread(writer_thread_);
        return true;
    }

    bool enqueue(const OutFrame& f) {
        {
            std::lock_guard lock(out_mutex_);
            if (closing_.load() || outbox_.size() >= kOutboxLimit) return false;
            outbox_.push_back(f);
        }
        out_cv_.notify_one();
        return true;
    }

    // Reads until the empty line that ends an HTTP header block; `end` is the index of its first CR.
    Head read_head(std::string_view start, std::int64_t deadline, std::size_t& end) {
        std::size_t scanned = 0;
        int quick_failures = 0;
        for (;;) {
            if (std::memcmp(rx_.data(), start.data(), std::min(rx_len_, start.size())) != 0) return Head::BadStart;
            for (; scanned + 4 <= rx_len_; ++scanned) {
                if (rx_[scanned] == '\r' && rx_[scanned + 1] == '\n' && rx_[scanned + 2] == '\r' && rx_[scanned + 3] == '\n') {
                    end = scanned;
                    return Head::Ok;
                }
            }
            if (rx_len_ == rx_.size()) return Head::TooLarge;
            if (closing_.load()) return Head::Closed;
            const std::int64_t at = now();
            if (at >= deadline) return Head::Timeout;
            stream_.set_timeout(stream_.secure() ? static_cast<int>(std::max<std::int64_t>(1, (deadline - at) / kNsPerMs)) : kPollMs);
            const std::ptrdiff_t n = stream_.recv(std::span<std::uint8_t>(rx_.data() + rx_len_, rx_.size() - rx_len_));
            if (n > 0) {
                rx_len_ += static_cast<std::size_t>(n);
                quick_failures = 0;
            } else if (n != Stream::kTimedOut && (n == Stream::kClosed || ++quick_failures >= 3)) {
                return Head::Closed;
            }
        }
    }

    void drop_head(std::size_t bytes) noexcept {
        std::memmove(rx_.data(), rx_.data() + bytes, rx_len_ - bytes);
        rx_len_ -= bytes;
    }

    bool refuse(int status, std::string_view why) {
        ++hub_->counters.refused;
        note(core::Severity::Trace, "websocket: upgrade refused: ", why);
        std::string r = "HTTP/1.1 " + std::to_string(status) + " " + status_reason(status) + "\r\nConnection: close\r\nContent-Length: 0\r\n";
        if (status == 426) r += "Upgrade: websocket\r\nSec-WebSocket-Version: 13\r\n";
        r += "\r\n";
        (void)stream_.send_all(r);
        linger_ = true;
        return false;
    }

    bool server_handshake() {
        const std::int64_t deadline = now() + std::int64_t{policy_->handshake_timeout_ms} * kNsPerMs;
        std::size_t end = 0;
        switch (read_head("GET ", deadline, end)) {
            case Head::Ok: break;
            case Head::BadStart: return refuse(400, "not a GET request");
            case Head::TooLarge: return refuse(431, "header block over the limit");
            case Head::Timeout: return refuse(408, "no complete request in time");
            case Head::Closed: ++hub_->counters.refused; return false;
        }
        const std::string_view block(reinterpret_cast<const char*>(rx_.data()), end + 4);
        std::string accept;
        bool subprotocol = false;
        std::string line;
        Address forwarded;
        if (const int status = upgrade_status(block, *policy_, accept, subprotocol, line, forwarded); status != 0) return refuse(status, line.empty() ? std::string_view("malformed request") : std::string_view(line));
        if (by_proxy_ && forwarded.valid()) remote_ = forwarded;
        if (by_proxy_ && forwarded.valid() && !wait_as(jage::net::source_of(forwarded))) {
            ++hub_->counters.rejected_source;
            return refuse(429, "its source holds its share of sessions without a joined client");
        }
        if (by_proxy_ && !forwarded.valid() && policy_->limits_sources && !hub_->unnamed_noted.exchange(true))
            note(core::Severity::Warning, "websocket: a connection from this machine or a listed proxy names no player in X-Forwarded-For; until the TLS proxy sets it, the players behind it share no limit");
        std::string r = "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: " + accept + "\r\n";
        if (subprotocol) r += "Sec-WebSocket-Protocol: " + std::string(kWebSocketSubprotocol) + "\r\n";
        r += "\r\n";
        if (!stream_.send_all(r)) {
            ++hub_->counters.refused;
            return false;
        }
        drop_head(end + 4);
        if (!start_writer()) {
            note(core::Severity::Warning, "websocket: the writer thread of a session could not start");
            ++hub_->counters.refused;
            return false;
        }
        established_ = true;
        ++hub_->counters.upgraded;
        return true;
    }

    void read_loop() {
        const std::int64_t idle_ns = std::int64_t{policy_->idle_timeout_ms} * kNsPerMs;
        const std::int64_t join_ns = std::int64_t{policy_->join_timeout_ms} * kNsPerMs;
        stream_.set_timeout(stream_.secure() ? policy_->idle_timeout_ms : kPollMs);
        const std::int64_t opened = last_frame_ = now();
        int quick_failures = 0;
        while (!closing_.load() && !dead_.load()) {
            if (!consume()) return;
            if (join_ns > 0 && !joined_.load() && now() - opened >= join_ns) {
                ++hub_->counters.never_joined;
                note(core::Severity::Trace, "websocket: no client joined the game over a session, closing");
                request_close(1008, true);
                return;
            }
            if (!joined_.load() && now() - last_frame_ >= idle_ns) {
                note(core::Severity::Trace, "websocket: session idle, closing");
                request_close(1001, true);
                return;
            }
            if (rx_len_ == rx_.size()) return;
            const std::ptrdiff_t n = stream_.recv(std::span<std::uint8_t>(rx_.data() + rx_len_, rx_.size() - rx_len_));
            if (n > 0) {
                rx_len_ += static_cast<std::size_t>(n);
                quick_failures = 0;
            } else if (n != Stream::kTimedOut && (n == Stream::kClosed || ++quick_failures >= 3)) {
                return;
            }
        }
    }

    // Parses every complete frame in the buffer; false once the connection is ending.
    bool consume() {
        const std::size_t used = frames_.consume(std::span<std::uint8_t>(rx_.data(), rx_len_), *this);
        if (used != 0) {
            last_frame_ = now();
            std::memmove(rx_.data(), rx_.data() + used, rx_len_ - used);
            rx_len_ -= used;
        }
        return !frames_.stopped();
    }

    void message(std::span<const std::uint8_t> d) override {
        if (d.empty()) return;
        if (hub_->inbox.push(id_, peer_, d)) ++hub_->counters.datagrams_in;
        else ++hub_->counters.datagrams_dropped;
    }

    void ping(std::span<const std::uint8_t> payload) override {
        OutFrame f;
        if (build_frame(f, kOpPong, payload, !server_)) (void)enqueue(f);
    }

    void close(std::uint16_t code, bool failure, std::string_view why) override {
        if (failure) {
            ++hub_->counters.protocol_closes;
            note(core::Severity::Trace, "websocket: closing a session: ", why);
        }
        request_close(code, failure);
    }

    // Reads what the peer has already sent until it falls silent, so the reset of unread input cannot eat our close frame.
    void linger() {
        stream_.set_timeout(kLingerPollMs);
        const std::int64_t deadline = now_ns() + std::int64_t{kLingerMs} * kNsPerMs;
        std::size_t drained = 0;
        while (now_ns() < deadline && drained < 16384) {
            const std::ptrdiff_t n = stream_.recv(std::span<std::uint8_t>(rx_.data(), rx_.size()));
            if (n <= 0) break;
            drained += static_cast<std::size_t>(n);
        }
    }

    void finish() {
        request_stop();
        if (!writer_started_.load()) writer_done_ = true;
        {
            std::unique_lock lock(out_mutex_);
            out_cv_.wait_for(lock, std::chrono::milliseconds(kWriterGraceMs), [&] { return writer_done_.load(); });
        }
        const bool writer_done = writer_done_.load();
        if (writer_done && linger_.load() && !stream_.secure() && !dead_.load()) linger();
        stop_waiting();
        if (writer_done) {
            released_ = true;
            stream_.close();
        }
        reader_done_ = true;
    }

    const bool server_;
    const std::uint64_t id_;
    const Address peer_;
    Address source_, remote_;  // set before established_, read by the link after it
    bool by_proxy_ = false;
    std::atomic<bool> joined_{false}, waiting_{false};
    std::shared_ptr<Hub> hub_;
    std::shared_ptr<const Policy> policy_;
    Stream stream_;
    std::array<std::uint8_t, kMaxHeadBytes> rx_{};
    std::size_t rx_len_ = 0;
    WebSocketFrameReader frames_;
    std::int64_t last_frame_ = 0;
    std::atomic<bool> linger_{false};
    std::mutex out_mutex_;
    std::condition_variable out_cv_;
    std::deque<OutFrame> outbox_;
    bool close_queued_ = false;
    std::atomic<bool> established_{false}, closing_{false}, dead_{false}, reader_done_{false}, writer_done_{false}, writer_started_{false}, released_{false};
    std::mutex thread_mutex_;
    bool detached_ = false;
    platform::ThreadHandle reader_thread_, writer_thread_;
};

void reader_main(void* arg) noexcept {
    const std::unique_ptr<ThreadArg> a(static_cast<ThreadArg*>(arg));
    a->connection->run_reader();
}

void writer_main(void* arg) noexcept {
    const std::unique_ptr<ThreadArg> a(static_cast<ThreadArg*>(arg));
    a->connection->run_writer();
}

struct Url {
    bool secure = false;
    std::string host;
    std::uint16_t port = 0;
    std::string target;
    std::string host_header;
};

bool parse_url(std::string_view url, Url& out) {
    std::string_view rest = url;
    if (rest.size() > 6 && iequals(rest.substr(0, 6), "wss://")) { out.secure = true; rest.remove_prefix(6); }
    else if (rest.size() > 5 && iequals(rest.substr(0, 5), "ws://")) { out.secure = false; rest.remove_prefix(5); }
    else return false;
    if (const std::size_t hash = rest.find('#'); hash != std::string_view::npos) rest = rest.substr(0, hash);
    const std::size_t slash = rest.find_first_of("/?");
    const std::string_view authority = rest.substr(0, slash);
    std::string_view target = slash == std::string_view::npos ? std::string_view() : rest.substr(slash);
    if (authority.empty() || !plain_text(authority) || authority.find('@') != std::string_view::npos || !plain_text(target)) return false;
    std::string_view host, port_text;
    bool v6 = false;
    if (authority.front() == '[') {
        const std::size_t close = authority.find(']');
        if (close == std::string_view::npos) return false;
        host = authority.substr(1, close - 1);
        const std::string_view after = authority.substr(close + 1);
        if (!after.empty()) {
            if (after.front() != ':') return false;
            port_text = after.substr(1);
        }
        v6 = true;
    } else {
        const std::size_t colon = authority.find(':');
        if (colon != std::string_view::npos && colon != authority.rfind(':')) return false;
        host = authority.substr(0, colon);
        if (colon != std::string_view::npos) port_text = authority.substr(colon + 1);
    }
    if (host.empty()) return false;
    unsigned port = out.secure ? 443u : 80u;
    if (!port_text.empty()) {
        const auto [end, ec] = std::from_chars(port_text.data(), port_text.data() + port_text.size(), port);
        if (ec != std::errc() || end != port_text.data() + port_text.size() || port == 0 || port > 65535) return false;
    }
    out.host = std::string(host);
    out.port = static_cast<std::uint16_t>(port);
    if (target.empty()) target = "/";
    out.target = target.front() == '?' ? "/" + std::string(target) : std::string(target);
    out.host_header = v6 ? "[" + out.host + "]" : out.host;
    if (port != (out.secure ? 443u : 80u)) out.host_header += ":" + std::to_string(port);
    return true;
}

bool parse_ipv4(std::string_view text, std::array<std::uint8_t, 4>& out) {
    std::size_t index = 0;
    while (index < 4) {
        unsigned value = 0;
        const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
        if (ec != std::errc() || end == text.data() || value > 255) return false;
        out[index++] = static_cast<std::uint8_t>(value);
        text.remove_prefix(static_cast<std::size_t>(end - text.data()));
        if (index < 4) {
            if (text.empty() || text.front() != '.') return false;
            text.remove_prefix(1);
        }
    }
    return text.empty();
}

}  // namespace

int websocket_upgrade_status(std::string_view request_head, const WebSocketServerOptions& options, std::string& accept, bool& subprotocol) {
    Policy policy;
    policy.path = options.path;
    policy.allowed_origins = options.allowed_origins;
    policy.allowed_hosts = options.allowed_hosts;
    std::string line;
    Address forwarded;
    return upgrade_status(request_head, policy, accept, subprotocol, line, forwarded);
}

std::size_t WebSocketFrameReader::consume(std::span<std::uint8_t> buffer, WebSocketFrameSink& sink) {
    std::size_t pos = 0;
    const auto fail = [&](std::uint16_t code, std::string_view why) {
        stopped_ = true;
        sink.close(code, true, why);
    };
    while (!stopped_) {
        const std::size_t avail = buffer.size() - pos;
        if (avail < 2) break;
        std::uint8_t* h = buffer.data() + pos;
        const bool fin = (h[0] & 0x80) != 0;
        const std::uint8_t opcode = h[0] & 0x0f;
        const bool masked = (h[1] & 0x80) != 0;
        const std::uint8_t len7 = h[1] & 0x7f;
        const bool control = (opcode & 0x08) != 0;
        if ((h[0] & 0x70) != 0) { fail(1002, "reserved bits set"); break; }
        if (opcode != kOpContinuation && opcode != kOpText && opcode != kOpBinary && opcode != kOpClose && opcode != kOpPing && opcode != kOpPong) { fail(1002, "unknown opcode"); break; }
        if (masked != server_) { fail(1002, server_ ? "unmasked client frame" : "masked server frame"); break; }
        if (control && (!fin || len7 > 125)) { fail(1002, "bad control frame"); break; }
        std::size_t head_bytes = 2;
        std::uint64_t length = len7;
        if (len7 == 126) {
            head_bytes = 4;
            if (avail < head_bytes) break;
            length = (std::uint64_t{h[2]} << 8) | h[3];
            if (length < 126) { fail(1002, "non-minimal length"); break; }
        } else if (len7 == 127) {
            head_bytes = 10;
            if (avail < head_bytes) break;
            length = 0;
            for (std::size_t i = 0; i < 8; ++i) length = (length << 8) | h[2 + i];
            if ((length >> 63) != 0 || length < 65536) { fail(1002, "bad 64-bit length"); break; }
        }
        if (opcode == kOpContinuation && !in_message_) { fail(1002, "continuation without a message"); break; }
        if ((opcode == kOpText || opcode == kOpBinary) && in_message_) { fail(1002, "new message inside a fragmented one"); break; }
        if (opcode == kOpText) { fail(1003, "text frame"); break; }
        if (!control && (opcode == kOpContinuation ? message_len_ : 0) + length > kMaxDatagram) { fail(1009, "message over the datagram limit"); break; }
        const std::size_t mask_bytes = masked ? 4 : 0;
        const std::size_t total = head_bytes + mask_bytes + static_cast<std::size_t>(length);
        if (avail < total) break;
        const std::span<std::uint8_t> payload(h + head_bytes + mask_bytes, static_cast<std::size_t>(length));
        if (masked)
            for (std::size_t i = 0; i < payload.size(); ++i) payload[i] ^= h[head_bytes + (i & 3)];
        pos += total;
        switch (opcode) {
            case kOpContinuation:
                if (!payload.empty()) std::memcpy(message_.data() + message_len_, payload.data(), payload.size());
                message_len_ += payload.size();
                if (fin) {
                    sink.message(std::span<const std::uint8_t>(message_.data(), message_len_));
                    message_len_ = 0;
                    in_message_ = false;
                }
                break;
            case kOpBinary:
                if (fin) {
                    sink.message(payload);
                } else {
                    if (!payload.empty()) std::memcpy(message_.data(), payload.data(), payload.size());
                    message_len_ = payload.size();
                    in_message_ = true;
                }
                break;
            case kOpPing: sink.ping(payload); break;
            case kOpClose: {
                if (payload.size() == 1) { fail(1002, "one byte close payload"); break; }
                std::uint16_t code = 0;
                if (payload.size() >= 2) {
                    code = static_cast<std::uint16_t>((payload[0] << 8) | payload[1]);
                    if (!valid_close_code(code)) { fail(1002, "invalid close code"); break; }
                    if (const auto reason = payload.subspan(2); !core::valid_utf8(std::string_view(reinterpret_cast<const char*>(reason.data()), reason.size()))) { fail(1007, "close reason is not UTF-8"); break; }
                }
                stopped_ = true;
                sink.close(code, false, {});
                break;
            }
            default: break;
        }
    }
    return pos;
}

struct WebSocketServerLink::Impl {
    std::shared_ptr<Hub> hub = std::make_shared<Hub>();
    std::shared_ptr<Policy> policy = std::make_shared<Policy>();
    std::uint32_t max_sessions = 256;
    std::vector<Address> proxies;
    std::int64_t full_noted = 0;  // when a full link was last logged
    platform::TcpListener tcp;
    platform::TlsListener tls;
    bool secure = false;
    std::atomic<bool> listening{false};
    std::atomic<bool> stop{false};
    std::uint16_t port = 0;
    Address local;
    platform::ThreadHandle accept_thread;
    mutable std::mutex mutex;
    std::unordered_map<std::uint64_t, std::shared_ptr<Connection>> sessions;
    std::uint64_t next_id = 1;

    // a proxy on this machine or a named one: every player behind it has its address
    [[nodiscard]] bool is_proxy(const Address& peer) const noexcept {
        return (peer.kind == Address::Kind::IPv4 && peer.bytes[0] == 127) || std::ranges::find(proxies, jage::net::source_of(peer)) != proxies.end();
    }

    // Under the mutex. Whether a new connection has a place: in a full link the oldest session without a joined client gives up its own.
    [[nodiscard]] bool make_room() {
        std::size_t held = 0, closing = 0;
        std::uint64_t oldest = 0;
        for (const auto& [id, connection] : sessions) {
            if (!connection->holds_slot()) continue;
            if (connection->closing()) {
                ++closing;
                continue;
            }
            ++held;
            if (!connection->has_client() && (oldest == 0 || id < oldest)) oldest = id;
        }
        if (held + closing < max_sessions + std::min(closing, kMaxClosing)) return true;
        const bool room = policy->join_timeout_ms > 0 && oldest != 0 && closing < kMaxClosing;
        if (const std::int64_t now = now_ns(); full_noted == 0 || now - full_noted >= 60'000 * kNsPerMs) {
            full_noted = now;
            note(core::Severity::Warning, room ? "websocket: every session is taken, the oldest without a joined client closes for a new one: " : "websocket: a player was refused, every session is taken: ",
                 std::to_string(max_sessions));
        }
        if (room) sessions.at(oldest)->give_way();
        return room;
    }

    void adopt(Stream&& stream, const Address& peer) {
        ++hub->counters.accepted;
        std::lock_guard lock(mutex);
        const std::uint64_t id = next_id++;
        auto connection = std::make_shared<Connection>(true, id, hub, std::shared_ptr<const Policy>(policy));
        connection->stream() = std::move(stream);
        if (!connection->accepted_from(peer, is_proxy(peer))) {
            ++hub->counters.rejected_source;
            note(core::Severity::Trace, "websocket: a source holds its share of sessions without a joined client");
            return;
        }
        // after the source's share: who is refused anyway takes nobody's place
        if (!make_room()) {
            ++hub->counters.rejected_full;
            return;
        }
        if (!connection->start()) {
            note(core::Severity::Warning, "websocket: a session thread could not start");
            return;
        }
        sessions.emplace(id, std::move(connection));
    }

    [[nodiscard]] std::shared_ptr<Connection> find(const Address& session) const {
        if (session.kind != Address::Kind::Local || session.port != kWebSocketPortMarker) return nullptr;
        std::lock_guard lock(mutex);
        const auto it = sessions.find(session.local_id());
        return it == sessions.end() ? nullptr : it->second;
    }

    void reap() {
        std::vector<std::shared_ptr<Connection>> finished;
        {
            std::lock_guard lock(mutex);
            for (auto it = sessions.begin(); it != sessions.end();) {
                if (it->second->done()) {
                    finished.push_back(std::move(it->second));
                    it = sessions.erase(it);
                } else {
                    ++it;
                }
            }
        }
        for (const auto& c : finished) c->join();
    }
};

namespace {

void accept_main(void* arg) noexcept {
    auto& m = *static_cast<WebSocketServerLink::Impl*>(arg);
    platform::set_current_thread_name("jage.ws.accept");
    while (!m.stop.load()) {
        m.reap();
        Stream stream;
        platform::SocketAddress from;
        if (m.secure) {
            platform::TlsStream t;
            if (!m.tls.accept(t, kAcceptPollMs)) continue;
            stream.adopt(std::move(t));
        } else {
            platform::TcpStream t;
            if (!m.tcp.accept(t, kAcceptPollMs, &from)) continue;
            stream.adopt(std::move(t));
        }
        m.reap();
        m.adopt(std::move(stream), m.secure ? Address{} : Address::from(from));
    }
}

}  // namespace

WebSocketServerLink::WebSocketServerLink() : impl_(std::make_unique<Impl>()) {}
WebSocketServerLink::~WebSocketServerLink() { close(); }

bool WebSocketServerLink::listen(std::string_view bind_address, std::uint16_t port, const WebSocketServerOptions& options) {
    Impl& m = *impl_;
    if (m.listening.load()) {
        note(core::Severity::Warning, "websocket: the server link is already listening");
        return false;
    }
    if (options.path.empty() || options.path.front() != '/' || options.path.find('?') != std::string::npos || !plain_text(options.path) || options.max_sessions == 0 ||
        options.receive_queue_limit == 0 || options.handshake_timeout_ms <= 0 || options.idle_timeout_ms <= 0 || options.join_timeout_ms < 0 || options.tls_handshake_timeout_ms <= 0) {
        note(core::Severity::Warning, "websocket: invalid server options");
        return false;
    }
    std::array<std::uint8_t, 4> octets{};
    const bool dotted = parse_ipv4(bind_address, octets);
    bool secure = false;
    std::uint16_t bound = 0;
    if (!options.pkcs12.empty()) {
        if (!platform::tls_listener_available()) {
            note(core::Severity::Warning, "websocket: wss needs a TLS listener, which this platform lacks; terminate TLS at a reverse proxy and listen for plain ws");
            return false;
        }
        std::string error;
        m.tls.set_handshake_timeout(options.tls_handshake_timeout_ms);
        if (!m.tls.listen(bind_address, port, options.pkcs12, options.pkcs12_password, error)) {
            note(core::Severity::Warning, "websocket: wss listen failed: ", error);
            return false;
        }
        secure = true;
        bound = m.tls.port();
    } else {
        if (!m.tcp.listen(bind_address, port)) {
            note(core::Severity::Warning, "websocket: cannot listen on ", std::string(bind_address) + ":" + std::to_string(port));
            return false;
        }
        bound = m.tcp.port();
    }
    m.secure = secure;
    m.port = bound;
    m.local = dotted ? Address::ipv4(octets[0], octets[1], octets[2], octets[3], bound) : Address::ipv4(0, 0, 0, 0, bound);
    m.max_sessions = options.max_sessions;
    m.proxies.clear();
    for (const Address& proxy : options.proxies) m.proxies.push_back(jage::net::source_of(proxy));
    auto policy = std::make_shared<Policy>();
    policy->path = options.path;
    policy->allowed_origins = options.allowed_origins;
    policy->allowed_hosts = options.allowed_hosts;
    policy->handshake_timeout_ms = options.handshake_timeout_ms;
    policy->idle_timeout_ms = options.idle_timeout_ms;
    policy->join_timeout_ms = options.join_timeout_ms;
    policy->limits_sources = options.max_waiting_per_source != 0;
    policy->clock = options.clock;
    m.policy = std::move(policy);
    m.hub->inbox.configure(options.receive_queue_limit);
    m.hub->waiting.configure(options.max_waiting_per_source);
    m.stop = false;
    if (!platform::start_thread_with_stack(platform::ThreadKind::Service, kThreadStackBytes, &accept_main, &m, m.accept_thread)) {
        note(core::Severity::Warning, "websocket: the accept thread could not start");
        m.tcp.close();
        m.tls.close();
        return false;
    }
    m.listening = true;
    return true;
}

void WebSocketServerLink::close() {
    Impl& m = *impl_;
    if (!m.listening.exchange(false)) return;
    m.stop = true;
    platform::join_thread(m.accept_thread);
    std::vector<std::shared_ptr<Connection>> all;
    {
        std::lock_guard lock(m.mutex);
        for (auto& entry : m.sessions) all.push_back(std::move(entry.second));
        m.sessions.clear();
    }
    for (const auto& c : all) c->shutdown(1001);
    const std::int64_t deadline = now_ns() + std::int64_t{kShutdownGraceMs} * kNsPerMs;
    for (const auto& c : all) {
        const std::int64_t left = (deadline - now_ns()) / kNsPerMs;
        if (c->wait_done(static_cast<int>(std::max<std::int64_t>(left, 0)))) c->join();
        else c->detach();
    }
    m.tcp.close();
    m.tls.close();
    m.hub->inbox.clear();
}

std::uint16_t WebSocketServerLink::port() const noexcept { return impl_->listening.load() ? impl_->port : std::uint16_t{0}; }
bool WebSocketServerLink::secure() const noexcept { return impl_->listening.load() && impl_->secure; }

std::size_t WebSocketServerLink::session_count() const {
    std::lock_guard lock(impl_->mutex);
    return static_cast<std::size_t>(std::ranges::count_if(impl_->sessions, [](const auto& entry) { return entry.second->established() && !entry.second->closing(); }));
}

WebSocketStats WebSocketServerLink::stats() const { return impl_->hub->counters.snapshot(); }

bool WebSocketServerLink::send(const Address& to, std::span<const std::uint8_t> datagram) {
    const std::shared_ptr<Connection> connection = impl_->find(to);
    return connection && connection->send_datagram(datagram);
}

void WebSocketServerLink::joined(const Address& peer) {
    if (const std::shared_ptr<Connection> connection = impl_->find(peer)) {
        std::lock_guard lock(impl_->mutex);  // make_room() picks the session that gives way under it
        connection->joined();
    }
}

void WebSocketServerLink::disconnected(const Address& peer) {
    if (const std::shared_ptr<Connection> connection = impl_->find(peer)) connection->request_close(1000, true);
}

Address WebSocketServerLink::source(const Address& peer) const {
    const std::shared_ptr<Connection> connection = impl_->find(peer);
    return connection ? connection->source() : peer;
}

Address WebSocketServerLink::remote(const Address& peer) const {
    const std::shared_ptr<Connection> connection = impl_->find(peer);
    return connection ? connection->remote() : peer;
}

std::ptrdiff_t WebSocketServerLink::receive(Address& from, std::span<std::uint8_t> out) {
    const std::ptrdiff_t n = impl_->hub->inbox.pop(from, out);
    if (n == 0 && !impl_->listening.load()) return -1;
    return n;
}

Address WebSocketServerLink::local_address() const { return impl_->listening.load() ? impl_->local : Address{}; }

struct WebSocketClientLink::Impl {
    mutable std::mutex mutex;
    std::shared_ptr<Hub> hub = std::make_shared<Hub>();
    std::shared_ptr<Connection> connection;
};

WebSocketClientLink::WebSocketClientLink() : impl_(std::make_unique<Impl>()) {}
WebSocketClientLink::~WebSocketClientLink() { close(); }

bool WebSocketClientLink::connect(std::string_view url, const platform::TlsClientOptions& tls, int timeout_ms, std::string_view origin) {
    close();
    Url parsed;
    if (timeout_ms <= 0 || !parse_url(url, parsed) || (!origin.empty() && !plain_text(origin))) {
        note(core::Severity::Warning, "websocket: invalid url or origin: ", url);
        return false;
    }
    auto hub = std::make_shared<Hub>();
    hub->inbox.configure(1024);
    auto policy = std::make_shared<Policy>();
    policy->idle_timeout_ms = static_cast<int>(kLinkIdleSeconds) * 1000;
    auto connection = std::make_shared<Connection>(false, 1, hub, std::shared_ptr<const Policy>(policy));
    if (parsed.secure) {
        platform::TlsStream stream;
        if (!platform::tls_available() || !stream.connect(parsed.host, parsed.port, tls, timeout_ms)) {
            const platform::TlsMissing lack = tls.verify && tls.pinned_sha256.empty() ? platform::tls_missing() : platform::TlsMissing{};
            note(core::Severity::Warning, "websocket: cannot open a TLS connection to ", parsed.host_header + (lack.any() ? ": " + lack.sentence() : std::string()));
            return false;
        }
        connection->stream().adopt(std::move(stream));
    } else {
        platform::TcpStream stream;
        if (!stream.connect(parsed.host, parsed.port, timeout_ms)) {
            note(core::Severity::Warning, "websocket: cannot connect to ", parsed.host_header);
            return false;
        }
        connection->stream().adopt(std::move(stream));
    }
    std::array<std::uint8_t, 16> nonce{};
    random_bytes(nonce);
    const std::string key = base64_encode(nonce);
    std::string request = "GET " + parsed.target + " HTTP/1.1\r\nHost: " + parsed.host_header + "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: " + key +
                          "\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Protocol: " + std::string(kWebSocketSubprotocol) + "\r\n";
    if (!origin.empty()) request += "Origin: " + std::string(origin) + "\r\n";
    request += "\r\n";
    if (!connection->client_handshake(request, accept_for(key), timeout_ms) || !connection->start()) return false;
    std::lock_guard lock(impl_->mutex);
    impl_->hub = std::move(hub);
    impl_->connection = std::move(connection);
    return true;
}

void WebSocketClientLink::close() {
    std::shared_ptr<Connection> connection;
    {
        std::lock_guard lock(impl_->mutex);
        connection = std::move(impl_->connection);
    }
    if (!connection) return;
    connection->shutdown(1000);
    if (connection->wait_done(kShutdownGraceMs)) connection->join();
    else connection->detach();
}

bool WebSocketClientLink::connected() const noexcept {
    std::lock_guard lock(impl_->mutex);
    return impl_->connection && impl_->connection->established() && !impl_->connection->closing() && !impl_->connection->done();
}

WebSocketStats WebSocketClientLink::stats() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->hub->counters.snapshot();
}

bool WebSocketClientLink::send(const Address& to, std::span<const std::uint8_t> datagram) {
    if (!(to == server_address())) return false;
    std::shared_ptr<Connection> connection;
    {
        std::lock_guard lock(impl_->mutex);
        connection = impl_->connection;
    }
    return connection && connection->send_datagram(datagram);
}

std::ptrdiff_t WebSocketClientLink::receive(Address& from, std::span<std::uint8_t> out) {
    std::shared_ptr<Hub> hub;
    std::shared_ptr<Connection> connection;
    {
        std::lock_guard lock(impl_->mutex);
        hub = impl_->hub;
        connection = impl_->connection;
    }
    const std::ptrdiff_t n = hub->inbox.pop(from, out);
    if (n > 0) {
        from = server_address();
        return n;
    }
    return connection && !connection->done() ? 0 : -1;
}

}  // namespace jage::net
