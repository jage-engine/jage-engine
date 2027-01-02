#include "jage/assets/http.hpp"

#include <algorithm>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <limits>
#include <mutex>

#include "jage/core/sha256.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/web.hpp"

namespace jage::assets::http {
namespace {

std::string lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
    return out;
}

bool parse_uint(std::string_view s, std::uint64_t& out) {
    while (!s.empty() && s.front() == ' ') s.remove_prefix(1);
    while (!s.empty() && s.back() == ' ') s.remove_suffix(1);
    if (s.empty() || s.size() > 19) return false;
    std::uint64_t v = 0;
    for (const char c : s) { if (c < '0' || c > '9') return false; v = v * 10 + static_cast<std::uint64_t>(c - '0'); }
    out = v;
    return true;
}

std::string_view find_header(const std::vector<Header>& headers, std::string_view name) {
    for (const Header& h : headers) if (h.name == name) return h.value;
    return {};
}

// "Name: value" lines after the first line; false on a line without a colon.
bool parse_headers(std::string_view text, std::vector<Header>& out) {
    while (!text.empty()) {
        const std::size_t eol = text.find("\r\n");
        const std::string_view line = text.substr(0, eol);
        text = eol == std::string_view::npos ? std::string_view() : text.substr(eol + 2);
        if (line.empty()) continue;
        const std::size_t colon = line.find(':');
        if (colon == std::string_view::npos || colon == 0) return false;
        std::string_view value = line.substr(colon + 1);
        while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) value.remove_prefix(1);
        while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) value.remove_suffix(1);
        out.push_back(Header{lower(line.substr(0, colon)), std::string(value)});
    }
    return true;
}

// Buffered reading of one message with an overall deadline; without a connection it reads what `buf` holds.
struct Reader {
    Reader(Connection* c, std::int64_t deadline) : conn(c), deadline_ns(deadline) {}
    Connection* conn;
    std::int64_t deadline_ns;
    bool hard_deadline = false;  // each receive waits no longer than the deadline leaves
    int stall_ms = 0;            // the longest wait for the next byte, 0 none; without a hard deadline the socket time-out that waits it
    bool stalled = false;        // the last receive waited its whole stall limit and nothing came
    std::vector<std::uint8_t> buf;
    std::size_t pos = 0;
    const std::function<bool(std::uint64_t, std::uint64_t)>* on_body = nullptr;
    std::uint64_t body_total = 0;
    [[nodiscard]] bool report(std::size_t received) const { return on_body == nullptr || !*on_body || (*on_body)(received, body_total); }
    std::ptrdiff_t last = 1;  // the last receive: 0 the peer closed, negative a failure or a time-out
    const std::atomic<bool>* stop = nullptr;  // looked at every tenth of a second of a wait

    bool fill() {
        std::uint8_t chunk[16384];
        std::ptrdiff_t n = 0;
        const std::int64_t began = platform::monotonic_ns();
        for (;;) {
            const std::int64_t now = platform::monotonic_ns();
            if (conn == nullptr || now > deadline_ns || (stop != nullptr && stop->load(std::memory_order_acquire))) return false;
            const std::int64_t left_ms = std::clamp<std::int64_t>((deadline_ns - now + 999999) / 1000000, 1, 600000);
            const std::int64_t stall_left_ms = std::max<std::int64_t>(1, stall_ms - (now - began) / 1000000);
            const std::int64_t whole_ms = hard_deadline && stall_ms > 0 ? std::min(left_ms, stall_left_ms) : left_ms;
            std::int64_t wait_ms = hard_deadline && stop != nullptr ? std::min<std::int64_t>(whole_ms, 100) : whole_ms;
            // a plain stream waits with poll or select and receives only what is there; TLS waits in its receive with the socket's time-out
            const std::optional<bool> ready = hard_deadline ? conn->wait_readable(static_cast<int>(wait_ms)) : std::nullopt;
            if (!ready) wait_ms = whole_ms;
            if (hard_deadline && !ready) conn->set_timeout(static_cast<int>(wait_ms));
            n = ready.value_or(true) ? conn->recv_some(chunk) : -1;
            // a wait that woke before the deadline it was set for waits on; a failure that came at once does not
            const std::int64_t after = platform::monotonic_ns();
            const bool waited = after - now >= (wait_ms - 1) * 1000000;
            // without a hard deadline the socket's time-out is the stall limit: a failed receive that waited it out is a stall
            if (!hard_deadline) { stalled = n < 0 && stall_ms > 0 && after - now >= static_cast<std::int64_t>(stall_ms) * 900000; break; }
            if (n >= 0 || after > deadline_ns || !waited) break;
            if (stall_ms > 0 && wait_ms == stall_left_ms && wait_ms < left_ms) { stalled = true; break; }
        }
        last = n;
        if (n <= 0) return false;
        if (pos > 0) { buf.erase(buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(pos)); pos = 0; }  // the consumed prefix goes, the buffer holds what is unread
        buf.insert(buf.end(), chunk, chunk + n);
        return true;
    }
    [[nodiscard]] std::size_t available() const noexcept { return buf.size() - pos; }
    // Everything up to the empty line; the bytes after it stay buffered.
    bool read_head(std::string& head, std::size_t max_bytes) {
        for (;;) {
            const std::string_view view(reinterpret_cast<const char*>(buf.data()) + pos, available());
            const std::size_t end = view.find("\r\n\r\n");
            if (end != std::string_view::npos) { head.assign(view.substr(0, end)); pos += end + 4; return true; }
            if (available() > max_bytes || !fill()) return false;
        }
    }
    bool read_line(std::string& line, std::size_t max_bytes) {
        for (;;) {
            const std::string_view view(reinterpret_cast<const char*>(buf.data()) + pos, available());
            const std::size_t end = view.find("\r\n");
            if (end != std::string_view::npos) { line.assign(view.substr(0, end)); pos += end + 2; return true; }
            if (available() > max_bytes || !fill()) return false;
        }
    }
    bool read_bytes(std::uint64_t n, std::vector<std::uint8_t>& out) {
        while (n > 0) {
            if (available() == 0 && !fill()) return false;
            const std::size_t take = static_cast<std::size_t>(std::min<std::uint64_t>(n, available()));
            out.insert(out.end(), buf.begin() + static_cast<std::ptrdiff_t>(pos), buf.begin() + static_cast<std::ptrdiff_t>(pos + take));
            pos += take;
            n -= take;
            if (!report(out.size())) return false;
        }
        return true;
    }
    void skip_bytes(std::uint64_t n) {
        while (n > 0 && (available() != 0 || fill())) {
            const std::size_t take = static_cast<std::size_t>(std::min<std::uint64_t>(n, available()));
            pos += take;
            n -= take;
        }
    }
    bool read_to_end(std::vector<std::uint8_t>& out, std::uint64_t max_bytes) {
        for (;;) {
            out.insert(out.end(), buf.begin() + static_cast<std::ptrdiff_t>(pos), buf.end());
            pos = buf.size();
            if (out.size() > max_bytes || !report(out.size())) return false;
            if (!fill()) return last == 0;  // the peer's close completes the body; a stall or a failure cuts it
        }
    }
};

bool read_chunked(Reader& r, std::vector<std::uint8_t>& out, std::uint64_t max_bytes) {
    for (;;) {
        std::string line;
        if (!r.read_line(line, 1024)) return false;
        const std::size_t semi = line.find(';');
        std::uint64_t size = 0;
        const std::string digits = line.substr(0, semi);
        if (digits.empty() || digits.size() > 15) return false;
        for (const char c : digits) {
            std::uint64_t d;
            if (c >= '0' && c <= '9') d = static_cast<std::uint64_t>(c - '0');
            else if (c >= 'a' && c <= 'f') d = static_cast<std::uint64_t>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') d = static_cast<std::uint64_t>(c - 'A' + 10);
            else return false;
            size = size * 16 + d;
        }
        if (size == 0) break;
        if (out.size() + size > max_bytes || !r.read_bytes(size, out)) return false;
        std::string crlf;
        if (!r.read_line(crlf, 8) || !crlf.empty()) return false;
    }
    // trailers up to the empty line, 64 KiB of them at most
    std::size_t trailer_bytes = 0;
    for (;;) {
        std::string line;
        if (!r.read_line(line, 8192)) return false;
        trailer_bytes += line.size() + 2;
        if (trailer_bytes > 65536) return false;
        if (line.empty()) return true;
    }
}

}  // namespace

int parse_request_head(std::string_view head, Request& out, std::uint64_t& content_length) {
    out = Request{};
    content_length = 0;
    const std::size_t eol = head.find("\r\n");
    const std::string_view line = head.substr(0, eol);
    const std::size_t sp1 = line.find(' '), sp2 = line.rfind(' ');
    if (sp1 == std::string_view::npos || sp2 == sp1 || line.substr(sp2 + 1, 5) != "HTTP/" || !parse_headers(eol == std::string_view::npos ? std::string_view() : head.substr(eol + 2), out.headers)) return 400;
    out.method = std::string(line.substr(0, sp1));
    out.path = std::string(line.substr(sp1 + 1, sp2 - sp1 - 1));
    if (!find_header(out.headers, "transfer-encoding").empty()) return 411;
    const std::string_view length_text = out.header("content-length");
    if (!length_text.empty() && !parse_uint(length_text, content_length)) return 400;
    return 0;
}

bool parse_response_head(std::string_view head, Response& out, bool& has_length) {
    out = Response{};
    has_length = false;
    const std::size_t eol = head.find("\r\n");
    const std::string_view status_line = head.substr(0, eol);
    if (status_line.size() < 12 || status_line.substr(0, 5) != "HTTP/") return false;
    std::uint64_t status = 0;
    if (!parse_uint(status_line.substr(9, 3), status)) return false;
    out.status = static_cast<int>(status);
    if (!parse_headers(eol == std::string_view::npos ? std::string_view() : head.substr(eol + 2), out.headers)) return false;
    out.content_type = std::string(find_header(out.headers, "content-type"));
    std::uint64_t length = 0;
    has_length = parse_uint(find_header(out.headers, "content-length"), length);
    out.content_length = has_length ? length : 0;
    return true;
}

bool decode_chunked(std::span<const std::uint8_t> bytes, std::vector<std::uint8_t>& out, std::uint64_t max_bytes, std::size_t& consumed) {
    Reader reader{nullptr, 0};
    reader.buf.assign(bytes.begin(), bytes.end());
    const bool ok = read_chunked(reader, out, max_bytes);
    consumed = ok ? reader.pos : 0;
    return ok;
}

bool parse_url(std::string_view url, Url& out) {
    out = Url{};
    // no space or control byte anywhere: the URL goes into a request line and a Host header
    if (std::any_of(url.begin(), url.end(), [](char c) { return static_cast<unsigned char>(c) <= 0x20 || static_cast<unsigned char>(c) == 0x7f; })) return false;
    if (url.substr(0, 7) == "http://") { out.secure = false; out.port = 80; url.remove_prefix(7); }
    else if (url.substr(0, 8) == "https://") { out.secure = true; out.port = 443; url.remove_prefix(8); }
    else return false;
    const std::size_t slash = url.find('/');
    const std::string_view hostport = url.substr(0, slash);
    out.path = slash == std::string_view::npos ? "/" : std::string(url.substr(slash));
    std::string_view host = hostport, port_text;
    bool has_port = false;
    if (hostport.starts_with('[')) {
        // an IPv6 literal: [::1] or [::1]:8790, the host kept without its brackets
        const std::size_t close = hostport.find(']');
        if (close == std::string_view::npos) return false;
        host = hostport.substr(1, close - 1);
        const std::string_view rest = hostport.substr(close + 1);
        if (host.find(':') == std::string_view::npos || host.find_first_not_of("0123456789abcdefABCDEF:.") != std::string_view::npos) return false;
        if (!rest.empty()) { if (rest.front() != ':') return false; port_text = rest.substr(1); has_port = true; }
    } else if (const std::size_t colon = hostport.find(':'); colon != std::string_view::npos) {
        host = hostport.substr(0, colon);
        port_text = hostport.substr(colon + 1);
        has_port = true;
    }
    if (has_port) {
        std::uint64_t port = 0;
        if (!parse_uint(port_text, port) || port == 0 || port > 65535) return false;
        out.port = static_cast<std::uint16_t>(port);
    }
    out.host = std::string(host);
    return !out.host.empty() && out.host.find('@') == std::string::npos && out.host.find('[') == std::string::npos && out.host.find(']') == std::string::npos;
}

bool is_loopback_host(std::string_view host) noexcept {
    if (host.size() >= 2 && host.front() == '[' && host.back() == ']') host = host.substr(1, host.size() - 2);
    if (host == "localhost" || host == "::1") return true;
    // 127.a.b.c in decimal, each part 0 to 255 without a leading zero: anything else ("127.300.0.1", "127.08.0.1", "127.0.0.1.example.net") is a name another machine may answer
    if (host.substr(0, 4) != "127.") return false;
    int parts = 1;
    host.remove_prefix(4);
    for (;;) {
        const std::size_t dot = host.find('.');
        const std::string_view part = host.substr(0, dot);
        if (part.empty() || part.size() > 3 || (part.size() > 1 && part.front() == '0')) return false;
        int value = 0;
        for (const char c : part) { if (c < '0' || c > '9') return false; value = value * 10 + (c - '0'); }
        if (value > 255) return false;
        ++parts;
        if (dot == std::string_view::npos) break;
        host.remove_prefix(dot + 1);
    }
    return parts == 4;
}

std::string host_header(const Url& url) {
    const std::string host = url.host.find(':') != std::string::npos ? "[" + url.host + "]" : url.host;
    return url.port == (url.secure ? 443 : 80) ? host : host + ":" + std::to_string(url.port);
}

bool Connection::send_all(std::span<const std::uint8_t> data) {
    if (auto* t = std::get_if<platform::TcpStream>(&stream_)) return t->send_all(data);
    if (auto* s = std::get_if<platform::TlsStream>(&stream_)) return s->send_all(data);
    return false;
}
std::ptrdiff_t Connection::recv_some(std::span<std::uint8_t> out) {
    if (auto* t = std::get_if<platform::TcpStream>(&stream_)) return t->recv_some(out);
    if (auto* s = std::get_if<platform::TlsStream>(&stream_)) return s->recv_some(out);
    return -1;
}
void Connection::set_timeout(int ms) {
    if (auto* t = std::get_if<platform::TcpStream>(&stream_)) t->set_timeout(ms);
    else if (auto* s = std::get_if<platform::TlsStream>(&stream_)) s->set_timeout(ms);
}
std::optional<bool> Connection::wait_readable(int ms) const {
    if (const auto* t = std::get_if<platform::TcpStream>(&stream_)) return t->wait_readable(ms);
    return std::nullopt;
}
bool Connection::open() const {
    if (const auto* t = std::get_if<platform::TcpStream>(&stream_)) return t->open();
    if (const auto* s = std::get_if<platform::TlsStream>(&stream_)) return s->open();
    return false;
}

std::string_view Request::header(std::string_view lowercase_name) const noexcept JAGE_LIFETIMEBOUND { return find_header(headers, lowercase_name); }

std::string_view reason_phrase(int status) noexcept {
    switch (status) {
        case 100: return "Continue"; case 200: return "OK"; case 201: return "Created"; case 204: return "No Content";
        case 400: return "Bad Request"; case 401: return "Unauthorized"; case 403: return "Forbidden"; case 404: return "Not Found";
        case 405: return "Method Not Allowed"; case 409: return "Conflict"; case 408: return "Request Timeout"; case 411: return "Length Required"; case 413: return "Payload Too Large";
        case 429: return "Too Many Requests";
        case 500: return "Internal Server Error"; case 502: return "Bad Gateway"; case 503: return "Service Unavailable"; case 507: return "Insufficient Storage";
        default: return "Error";
    }
}

namespace {

// A plain request to localhost connects to 127.0.0.1, never to what a resolver answers.
bool open_connection(const Url& u, int connect_ms, int timeout_ms, const std::string& tls_pin, bool tls_verify, Connection& conn, bool& tls_failed, std::int64_t deadline_ns = 0) {
    tls_failed = false;
    if (!u.secure) {
        platform::TcpStream tcp;
        if (!tcp.connect(u.host == "localhost" ? std::string("127.0.0.1") : u.host, u.port, connect_ms)) return false;
        tcp.set_timeout(timeout_ms);
        conn = Connection(std::move(tcp));
        return true;
    }
    if (!platform::tls_available()) return false;
    platform::TlsStream tls;
    platform::TlsClientOptions tls_options;
    tls_options.pinned_sha256 = tls_pin;
    tls_options.verify = tls_verify;
    if (!tls.connect(u.host, u.port, tls_options, connect_ms)) {
        // the probe that tells a refused certificate from an absent host takes only what the deadline leaves, and nothing past it
        int probe_ms = connect_ms;
        if (deadline_ns > 0) {
            const std::int64_t left_ns = deadline_ns - platform::monotonic_ns();
            if (left_ns <= 0) return false;
            probe_ms = static_cast<int>(std::min<std::int64_t>(probe_ms, (left_ns + 999999) / 1000000));
        }
        platform::TcpStream probe;
        tls_failed = probe.connect(u.host, u.port, probe_ms);
        return false;
    }
    tls.set_timeout(timeout_ms);
    conn = Connection(std::move(tls));
    return true;
}

// RFC 6750 b64token: [A-Za-z0-9-._~+/]+ then =*
bool bearer_token(std::string_view t) {
    std::size_t i = 0;
    const auto part = [](char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '.' || c == '_' || c == '~' || c == '+' || c == '/'; };
    while (i < t.size() && part(t[i])) ++i;
    if (i == 0) return false;
    while (i < t.size() && t[i] == '=') ++i;
    return i == t.size();
}
// a header a request head carries: a name of token characters, a value without CR, LF or another control byte but tab
bool header_line_ok(std::string_view name, std::string_view value) {
    const auto tchar = [](char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || std::string_view("!#$%&'*+-.^_`|~").find(c) != std::string_view::npos; };
    const auto ctl = [](char c) { return (static_cast<unsigned char>(c) < 0x20 && c != '\t') || c == 0x7f; };
    return !name.empty() && std::all_of(name.begin(), name.end(), tchar) && std::none_of(value.begin(), value.end(), ctl);
}

// a page's worker has no sockets: the browser makes the request with its trust store alone, and tells of no stall: a deadline limits it, small_answer_deadline without one of the caller
bool in_page() noexcept {
    const platform::web::Host host = platform::web::host_info().host;
    return host == platform::web::Host::Page || host == platform::web::Host::Worker;
}
bool page_request(std::string_view method, std::string_view url, std::span<const std::uint8_t> body, const std::string& fields, int timeout_ms, Response& out, const Options& options) {
    out.tls_failed = !options.tls_pin.empty();
    if (out.tls_failed) return false;
    platform::web::WebAnswer answer;
    if (!platform::web::request(method, url, fields, body, timeout_ms, answer)) {
        out.stalled = answer.timed_out;
        return false;
    }
    out.status = answer.status;
    if (!parse_headers(answer.headers, out.headers) || answer.body.size() > options.max_response_bytes) return false;
    out.content_type = std::string(find_header(out.headers, "content-type"));
    out.content_length = answer.body.size();
    out.body = std::move(answer.body);
    return !options.on_body || out.body.empty() || options.on_body(out.body.size(), out.body.size());
}

}  // namespace

std::int64_t small_answer_deadline(int timeout_ms, std::size_t upload_bytes) noexcept {
    return platform::monotonic_ns() + static_cast<std::int64_t>(std::max(timeout_ms, 60000)) * 1000000 + static_cast<std::int64_t>(upload_bytes / 1000) * 1000000;
}

bool request(std::string_view method, std::string_view url, std::span<const std::uint8_t> body, Response& out, const Options& options) {
    out = Response{};
    Url u;
    if (!parse_url(url, u)) return false;
    // a token or header that would break the head is refused before a connection
    if (std::any_of(options.bearer.begin(), options.bearer.end(), [](char c) { return static_cast<unsigned char>(c) <= 0x20 || c == 0x7f; })) return false;
    if (!std::all_of(options.headers.begin(), options.headers.end(), [](const Header& h) { return header_line_ok(h.name, h.value); })) return false;
    Connection conn;
    int connect_ms = options.connect_timeout_ms > 0 ? options.connect_timeout_ms : options.timeout_ms, timeout_ms = options.timeout_ms, whole_ms = 0;
    if (options.deadline_ns > 0) {
        const std::int64_t left_ns = options.deadline_ns - platform::monotonic_ns();
        if (left_ns <= 0) return false;
        const std::int64_t left_ms = (left_ns + 999999) / 1000000;
        connect_ms = static_cast<int>(std::min<std::int64_t>(connect_ms, left_ms));
        timeout_ms = static_cast<int>(std::min<std::int64_t>(timeout_ms, left_ms));
        whole_ms = static_cast<int>(std::min<std::int64_t>(left_ms, std::numeric_limits<int>::max()));
    }
    std::string fields;
    const bool typed = std::any_of(options.headers.begin(), options.headers.end(), [](const Header& h) { return lower(h.name) == "content-type"; });
    if (!body.empty() && !typed) fields += "Content-Type: application/octet-stream\r\n";
    if (!options.bearer.empty()) fields += "Authorization: Bearer " + options.bearer + "\r\n";
    for (const Header& h : options.headers) fields += h.name + ": " + h.value + "\r\n";
    if (in_page()) return page_request(method, url, body, fields, whole_ms > 0 ? whole_ms : static_cast<int>((small_answer_deadline(timeout_ms, body.size()) - platform::monotonic_ns()) / 1000000), out, options);
    if (!open_connection(u, connect_ms, timeout_ms, options.tls_pin, options.tls_verify, conn, out.tls_failed, options.deadline_ns)) return false;
    const std::string head = std::string(method) + " " + u.path + " HTTP/1.1\r\nHost: " + host_header(u) + "\r\nConnection: close\r\nContent-Length: " + std::to_string(body.size()) + "\r\n" + fields + "\r\n";
    if (!conn.send_all(head) || (!body.empty() && !conn.send_all(body))) return false;
    // no total limit unless the caller sets deadline_ns: a body that keeps coming is read however long it takes, and a stall of timeout_ms ends it
    Reader reader{&conn, options.deadline_ns > 0 ? options.deadline_ns : std::numeric_limits<std::int64_t>::max()};
    reader.hard_deadline = options.deadline_ns > 0;
    reader.stall_ms = std::clamp(timeout_ms, 1, 600000);
    reader.stop = options.deadline_ns > 0 ? options.stop : nullptr;
    const auto ended = [&](bool ok) {
        out.stalled = !ok && reader.stalled;
        return ok;
    };
    std::string head_text;
    if (!reader.read_head(head_text, 65536)) return ended(false);
    bool has_length = false;
    if (!parse_response_head(head_text, out, has_length)) return false;
    const std::uint64_t length = out.content_length;
    reader.on_body = &options.on_body;
    reader.body_total = has_length ? length : 0;
    if (method == "HEAD" || out.status == 204 || out.status == 304 || (out.status >= 100 && out.status < 200)) return true;
    if (lower(find_header(out.headers, "transfer-encoding")).find("chunked") != std::string::npos) return ended(read_chunked(reader, out.body, options.max_response_bytes));
    if (has_length) {
        if (length > options.max_response_bytes) { out.too_large = true; return false; }
        out.body.reserve(static_cast<std::size_t>(std::min<std::uint64_t>(length, std::uint64_t{1} << 28)));
        return ended(reader.read_bytes(length, out.body));
    }
    return ended(reader.read_to_end(out.body, options.max_response_bytes));
}

namespace {

constexpr std::size_t kDownloadPiece = std::size_t{1} << 20;

bool is_redirect(int status) noexcept { return status == 301 || status == 302 || status == 303 || status == 307 || status == 308; }

// A Location header against the URL it answers: absolute, scheme-relative, an absolute path or a relative one.
bool resolve_location(const Url& base, std::string_view location, std::string& out) {
    if (location.empty()) return false;
    if (location.starts_with("http://") || location.starts_with("https://")) { out = std::string(location); return true; }
    if (location.starts_with("//")) { out = std::string(base.secure ? "https:" : "http:") + std::string(location); return true; }
    const std::string origin = std::string(base.secure ? "https://" : "http://") + host_header(base);
    if (location.starts_with('/')) { out = origin + std::string(location); return true; }
    std::string dir = base.path.substr(0, base.path.find('?'));
    dir = dir.substr(0, dir.rfind('/') + 1);
    out = origin + dir + std::string(location);
    return true;
}

bool lowercase_hex64(std::string_view text) noexcept {
    return text.size() == 64 && std::all_of(text.begin(), text.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

// The partial file: written in pieces, hashed as written, the caller told after each piece.
struct DownloadSink {
    DownloadSink(const DownloadOptions& o, DownloadResult& r, std::string p) : options(o), result(r), path(std::move(p)) { piece.reserve(kDownloadPiece + 16384); }
    const DownloadOptions& options;
    DownloadResult& result;
    std::string path;
    platform::AppendFile file;
    core::Sha256Stream hash;
    std::vector<std::uint8_t> piece;
    std::uint64_t done = 0;
    bool discard = false;  // the bytes are wrong, not short: the partial file goes
    bool flush() {
        if (piece.empty()) return true;
        if (!file.write(std::string_view(reinterpret_cast<const char*>(piece.data()), piece.size()))) { result.error = "cannot write " + path + ": " + platform::write_failure(path); return false; }
        hash.update(piece);
        done += piece.size();
        piece.clear();
        if (options.progress) options.progress(done, options.expected_size);
        return true;
    }
    bool add(std::span<const std::uint8_t> bytes) {
        const std::uint64_t bound = options.expected_size != 0 ? options.expected_size : options.max_bytes;
        if (done + piece.size() + bytes.size() > bound) {
            result.error = "the server sent more than the " + std::string(options.expected_size != 0 ? "expected " : "allowed ") + std::to_string(bound) + " bytes for " + result.url + "; the download was removed";
            discard = true;
            result.wrong_bytes = true;
            return false;
        }
        piece.insert(piece.end(), bytes.begin(), bytes.end());
        return piece.size() < kDownloadPiece || flush();
    }
    [[nodiscard]] bool cancelled() const noexcept { return options.cancel != nullptr && options.cancel->load(); }
};

// Why the body ended early: the cancel flag, the peer's close or a wait for a byte past the stall time-out.
bool body_ended(const Reader& r, DownloadSink& sink, std::string_view url, std::int64_t waited_ns) {
    if (sink.cancelled()) { sink.result.cancelled = true; sink.result.error = "the download of " + std::string(url) + " was cancelled"; return false; }
    const std::string kept = std::to_string(sink.done + sink.piece.size()) + " bytes stay in " + sink.path + " for the next call";
    const int ms = sink.options.stall_timeout_ms;
    const std::string waited = ms % 1000 == 0 ? std::to_string(ms / 1000) + " s" : std::to_string(ms) + " ms";
    if (r.last < 0 && waited_ns >= static_cast<std::int64_t>(sink.options.stall_timeout_ms) * 900000)
        sink.result.error = "the download of " + std::string(url) + " stalled: no byte for " + waited + "; " + kept;
    else
        sink.result.error = "the download of " + std::string(url) + " was cut; " + kept;
    return false;
}

// `length` bytes of the body, or everything to the close when `to_close`.
bool pump_body(Reader& r, DownloadSink& sink, std::string_view url, std::uint64_t length, bool to_close) {
    std::uint64_t left = length;
    while (to_close || left > 0) {
        if (r.available() == 0) {
            if (sink.cancelled()) return body_ended(r, sink, url, 0);
            const std::int64_t started = platform::monotonic_ns();
            if (!r.fill()) {
                if (to_close && r.last == 0) return true;
                return body_ended(r, sink, url, platform::monotonic_ns() - started);
            }
        }
        const std::size_t take = to_close ? r.available() : static_cast<std::size_t>(std::min<std::uint64_t>(left, r.available()));
        if (!sink.add(std::span<const std::uint8_t>(r.buf.data() + r.pos, take))) return false;
        r.pos += take;
        left -= to_close ? 0 : take;
    }
    return true;
}

bool pump_chunked(Reader& r, DownloadSink& sink, std::string_view url) {
    const auto malformed = [&] { sink.result.error = "the server's chunked body is malformed: " + std::string(url); return false; };
    for (;;) {
        std::string line;
        const std::int64_t started = platform::monotonic_ns();
        if (!r.read_line(line, 1024)) return r.last <= 0 && r.available() <= 1024 ? body_ended(r, sink, url, platform::monotonic_ns() - started) : malformed();
        const std::string digits = line.substr(0, line.find(';'));
        if (digits.empty() || digits.size() > 15) return malformed();
        std::uint64_t size = 0;
        for (const char c : digits) {
            std::uint64_t d;
            if (c >= '0' && c <= '9') d = static_cast<std::uint64_t>(c - '0');
            else if (c >= 'a' && c <= 'f') d = static_cast<std::uint64_t>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') d = static_cast<std::uint64_t>(c - 'A' + 10);
            else return malformed();
            size = size * 16 + d;
        }
        if (size == 0) break;
        if (!pump_body(r, sink, url, size, false)) return false;
        std::string crlf;
        if (!r.read_line(crlf, 8) || !crlf.empty()) return malformed();
    }
    std::size_t trailer_bytes = 0;
    for (;;) {
        std::string line;
        if (!r.read_line(line, 8192)) return malformed();
        trailer_bytes += line.size() + 2;
        if (trailer_bytes > 65536) return malformed();
        if (line.empty()) return true;
    }
}

// The SHA-256 of what a partial file holds, read in pieces.
bool hash_partial(const std::string& path, std::uint64_t size, core::Sha256Stream& hash) {
    if (size == 0) return true;
    platform::MappedFile mapped;
    if (!mapped.open(path) || mapped.bytes().size() != size) return false;
    for (std::size_t at = 0; at < size; at += kDownloadPiece) {
        const std::size_t n = std::min<std::size_t>(kDownloadPiece, static_cast<std::size_t>(size) - at);
        hash.update(mapped.bytes().subspan(at, n));
        mapped.unload(at, n);
    }
    return true;
}

// The partial file's strong ETag from <file>.partial.etag; empty when none was kept.
std::string partial_etag(const std::string& partial) {
    std::vector<std::uint8_t> bytes;
    if (!platform::read_file_bounded(partial + ".etag", 512, bytes)) return {};
    const std::string tag(bytes.begin(), bytes.end());
    return tag.size() >= 2 && tag.front() == '"' && tag.back() == '"' && tag.find_first_of("\r\n") == std::string::npos ? tag : std::string();
}
void forget_partial(const std::string& partial) {
    (void)platform::remove_file(partial);
    (void)platform::remove_file(partial + ".etag");
}

bool finish_download(DownloadSink& sink, const std::string& target) {
    DownloadResult& result = sink.result;
    const DownloadOptions& options = sink.options;
    if (!sink.flush()) return false;
    if (sink.file.is_open() && !sink.file.sync()) { result.error = "cannot write " + sink.path + " to the disk: " + platform::write_failure(sink.path); return false; }
    sink.file.close();
    result.bytes = sink.done;
    result.sha256 = sink.hash.finish().hex();
    if (options.expected_size != 0 && sink.done != options.expected_size) {
        result.error = "the download of " + result.url + " ended after " + std::to_string(sink.done) + " of " + std::to_string(options.expected_size) + " bytes; " + sink.path + " stays for the next call";
        return false;
    }
    if (!options.expected_sha256.empty() && result.sha256 != options.expected_sha256) {
        forget_partial(sink.path);
        result.wrong_bytes = true;
        result.error = target + ": SHA-256 " + result.sha256 + " where " + options.expected_sha256 + " was expected; the download was removed";
        return false;
    }
    if (platform::exists(target)) (void)platform::remove_file(target);
    std::string rename_error;
    if (!platform::rename(sink.path, target, &rename_error)) { result.error = "cannot rename " + sink.path + " to " + target + ": " + rename_error; return false; }
    (void)platform::remove_file(sink.path + ".etag");
    return true;
}

}  // namespace

std::string https_refusal(std::string_view instead) { return platform::tls_missing().sentence() + "; or " + std::string(instead); }

std::string https_lack(std::string_view url, int status, std::string_view tls_pin) {
    // a pinned certificate needs the library and no authority
    if (status != 0 || !url.starts_with("https://") || (!tls_pin.empty() && platform::tls_available())) return {};
    const platform::TlsMissing lack = platform::tls_missing();
    return lack.any() ? "; " + lack.sentence() : std::string();
}

bool download(std::string_view url, std::string_view file, const DownloadOptions& options, DownloadResult& result) {
    result = DownloadResult{};
    result.url = std::string(url);
    const auto refused_https = [&](const std::string& at) { return https_refusal(options.by_hand.empty() ? "download " + at + " with a browser" : options.by_hand); };
    const std::string target(file);
    Url u;
    if (!parse_url(url, u)) { result.error = "no URL: " + std::string(url); return false; }
    if (!u.secure && !is_loopback_host(u.host)) { result.error = "plain http is refused for any host but this machine: " + std::string(url); return false; }
    if (u.secure && !platform::tls_available()) {
        result.error = refused_https(result.url);
        return false;
    }
    if (!options.expected_sha256.empty() && !lowercase_hex64(options.expected_sha256)) { result.error = "the expected SHA-256 is not 64 lowercase hex digits"; return false; }
    if (!options.bearer.empty() && !bearer_token(options.bearer)) {
        result.error = "the bearer token for " + result.url + " is no RFC 6750 token: letters, digits and -._~+/, then any number of =";
        return false;
    }
    // the token goes to the URL's own origin only, and never again once a redirect left it
    const Url origin = u;
    bool send_bearer = !options.bearer.empty();
    if (const std::string_view parent = platform::parent_path(target); !parent.empty() && !platform::create_directories(parent)) { result.error = "cannot create " + std::string(parent) + ": " + platform::write_failure(parent); return false; }
    DownloadSink sink(options, result, target + ".partial");
    platform::FileInfo info;
    if (platform::stat(sink.path, info) && !info.directory) {
        const bool usable = options.expected_size != 0 && !options.expected_sha256.empty() && info.size <= options.expected_size && hash_partial(sink.path, info.size, sink.hash);
        if (usable) {
            sink.done = result.resumed_from = info.size;
        } else {
            sink.hash = core::Sha256Stream();
            if (!platform::remove_file(sink.path)) { result.error = "cannot remove " + sink.path; return false; }
            (void)platform::remove_file(sink.path + ".etag");
        }
    }
    // a resume names the version of its bytes in If-Range
    std::string etag = sink.done > 0 ? partial_etag(sink.path) : std::string();
    bool restarted = false;
    if (options.expected_size != 0 && sink.done == options.expected_size) return finish_download(sink, target);
    bool loopback_request = !u.secure;
    for (;;) {
        Connection conn;
        bool tls_failed = false;
        if (!open_connection(u, options.connect_timeout_ms, options.stall_timeout_ms, options.tls_pin, options.tls_verify, conn, tls_failed)) {
            result.tls_failed = tls_failed;
            const platform::TlsMissing lack = tls_failed && options.tls_pin.empty() ? platform::tls_missing() : platform::TlsMissing{};
            result.error = lack.any() ? "the TLS handshake with " + u.host + " failed: " + lack.sentence()
                         : tls_failed ? "the TLS handshake with " + u.host + " failed: its certificate did not verify" : "cannot connect to " + host_header(u) + " for " + result.url;
            return false;
        }
        std::string head = "GET " + u.path + " HTTP/1.1\r\nHost: " + host_header(u) + "\r\nConnection: close\r\nAccept-Encoding: identity\r\nUser-Agent: jage\r\n";
        if (sink.done > 0) head += "Range: bytes=" + std::to_string(sink.done) + "-\r\n";
        if (sink.done > 0 && !etag.empty()) head += "If-Range: " + etag + "\r\n";
        if (send_bearer) head += "Authorization: Bearer " + options.bearer + "\r\n";
        head += "\r\n";
        if (!conn.send_all(head)) { result.error = "cannot send the request for " + result.url; return false; }
        Reader reader{&conn, std::numeric_limits<std::int64_t>::max()};
        std::string head_text;
        Response response;
        bool has_length = false;
        if (!reader.read_head(head_text, 65536) || !parse_response_head(head_text, response, has_length)) {
            result.error = "no valid answer from " + host_header(u) + " for " + result.url;
            return false;
        }
        result.status = response.status;
        if (is_redirect(response.status)) {
            std::string next;
            Url next_url;
            if (++result.redirects > kMaxRedirects) { result.error = "more than " + std::to_string(kMaxRedirects) + " redirects from " + std::string(url); return false; }
            if (!resolve_location(u, find_header(response.headers, "location"), next) || !parse_url(next, next_url)) { result.error = "a redirect without a usable Location from " + result.url; return false; }
            const bool plain_ok = !next_url.secure && is_loopback_host(next_url.host) && loopback_request;
            if (!next_url.secure && !plain_ok) { result.error = "a redirect from " + result.url + " to plain http on another machine is refused: " + next; return false; }
            if (next_url.secure && !platform::tls_available()) {
                result.error = refused_https(next);
                return false;
            }
            loopback_request = !next_url.secure && is_loopback_host(next_url.host);
            if (next_url.secure != origin.secure || lower(next_url.host) != lower(origin.host) || next_url.port != origin.port) send_bearer = false;
            u = next_url;
            result.url = next;
            continue;
        }
        const bool chunked = lower(find_header(response.headers, "transfer-encoding")).find("chunked") != std::string::npos;
        if (response.status == 206 && sink.done > 0) {
            const std::string range(find_header(response.headers, "content-range"));
            const std::string total = options.expected_size != 0 ? std::to_string(options.expected_size) : std::string();
            const bool whole_rest = total.empty() || range == "bytes " + std::to_string(sink.done) + "-" + std::to_string(options.expected_size - 1) + "/" + total;
            if (!range.starts_with("bytes " + std::to_string(sink.done) + "-") || !whole_rest) { result.error = "the server resumed " + result.url + " at another offset or length: " + range; return false; }
            const std::string_view now_tag = find_header(response.headers, "etag");
            if (!etag.empty() && !now_tag.empty() && now_tag != etag) {
                if (restarted) { result.error = "the server resumed " + result.url + " from another version of the file twice"; return false; }
                restarted = true;
                sink.done = 0;
                sink.hash = core::Sha256Stream();
                etag.clear();
                forget_partial(sink.path);
                continue;
            }
        } else if (response.status == 416 && sink.done > 0 && !restarted) {
            // the server's file is shorter than the partial one: another file, started again once
            restarted = true;
            sink.done = 0;
            sink.hash = core::Sha256Stream();
            etag.clear();
            forget_partial(sink.path);
            continue;
        } else if (response.status == 200) {
            if (sink.done > 0) {
                sink.done = 0;
                sink.hash = core::Sha256Stream();
                if (!platform::remove_file(sink.path)) { result.error = "cannot remove " + sink.path; return false; }
                (void)platform::remove_file(sink.path + ".etag");
            }
        } else {
            result.error = "the download of " + result.url + " answered HTTP " + std::to_string(response.status);
            return false;
        }
        result.resumed_from = sink.done;
        if (has_length && !chunked && options.expected_size != 0 && sink.done + response.content_length != options.expected_size) {
            result.wrong_bytes = true;
            result.error = "the server announced " + std::to_string(sink.done + response.content_length) + " bytes for " + result.url + " where " + std::to_string(options.expected_size) + " were expected";
            return false;
        }
        // the tag of these bytes for the next resume: only a strong one, and never one a 206 gives to a prefix of unknown version
        const std::string tag(find_header(response.headers, "etag"));
        const bool strong = tag.size() >= 2 && tag.front() == '"' && tag.back() == '"' && tag.size() <= 512;
        if (!strong || (response.status == 206 && etag.empty())) (void)platform::remove_file(sink.path + ".etag");
        else if (tag != etag && !platform::write_text(sink.path + ".etag", tag)) { result.error = "cannot write " + sink.path + ".etag: " + platform::write_failure(sink.path + ".etag"); return false; }
        if (!sink.file.open(sink.path)) { result.error = "cannot write " + sink.path + ": " + platform::write_failure(sink.path); return false; }
        const bool body = chunked ? pump_chunked(reader, sink, result.url) : pump_body(reader, sink, result.url, response.content_length, !has_length);
        if (!body) {
            if (!sink.discard) (void)sink.flush();
            sink.file.close();
            if (sink.discard) forget_partial(sink.path);
            return false;
        }
        return finish_download(sink, target);
    }
}

bool Server::listen(std::string_view bind_address, std::uint16_t port, const TlsIdentity* tls, std::string& error) {
    secure_ = tls != nullptr;
    if (secure_) return tls_.listen(bind_address, port, tls->pkcs12, tls->password, error);
    if (!tcp_.listen(bind_address, port)) { error = "cannot listen on " + std::string(bind_address) + ":" + std::to_string(port); return false; }
    return true;
}

namespace {

bool respond(Connection& conn, Response& res, bool head_only) {
    std::string out = "HTTP/1.1 " + std::to_string(res.status) + " " + std::string(reason_phrase(res.status)) + "\r\nContent-Length: " +
        std::to_string(head_only && res.content_length != 0 ? res.content_length : res.body.size()) + "\r\nContent-Type: " +
        (res.content_type.empty() ? "application/octet-stream" : res.content_type) + "\r\nConnection: close\r\n";
    const bool challenged = std::any_of(res.headers.begin(), res.headers.end(), [](const Header& h) { return lower(h.name) == "www-authenticate"; });
    if (res.status == 401 && !challenged) out += "WWW-Authenticate: Bearer realm=\"jage-cache\"\r\n";
    for (const Header& h : res.headers) out += h.name + ": " + h.value + "\r\n";
    out += "\r\n";
    if (!conn.send_all(out)) return false;
    return head_only || res.body.empty() || conn.send_all(res.body);
}

void answer(Connection& conn, int status) {
    Response res;
    res.status = status;
    res.content_type = "text/plain";
    const std::string_view text = reason_phrase(status);
    res.body.assign(text.begin(), text.end());
    (void)respond(conn, res, false);
}

constexpr std::uint64_t kDrainBytes = std::uint64_t{8} << 20;  // a refused request body up to this is read away after the answer

void handle_connection(Connection& conn, const Handler& handler, const HeadCheck& head_check, const ServerOptions& options) {
    conn.set_timeout(std::min(options.idle_timeout_ms, options.head_timeout_ms));
    Reader reader{&conn, platform::monotonic_ns() + static_cast<std::int64_t>(options.head_timeout_ms) * 1000000};
    std::string head_text;
    if (!reader.read_head(head_text, 65536)) return;
    Request req;
    std::uint64_t length = 0;
    if (const int refused = parse_request_head(head_text, req, length); refused != 0) { answer(conn, refused); return; }
    if (head_check) {
        Response refusal;
        const int status = head_check(req, length, refusal);
        if (status != 0) {
            if (refusal.status == 0) answer(conn, status);
            else (void)respond(conn, refusal, req.method == "HEAD");
            // a client that writes its whole body before it reads loses the answer when that body stays unread: it is read away until the head's own deadline
            if (length <= kDrainBytes) {
                reader.hard_deadline = true;
                reader.skip_bytes(length);
            }
            return;
        }
    }
    if (length > options.max_body_bytes) { answer(conn, 413); return; }
    conn.set_timeout(options.idle_timeout_ms);
    reader.deadline_ns = platform::monotonic_ns() + static_cast<std::int64_t>(options.request_timeout_ms) * 1000000;
    if (lower(req.header("expect")) == "100-continue" && !conn.send_all(std::string_view("HTTP/1.1 100 Continue\r\n\r\n"))) return;
    if (length > 0) {
        req.body.reserve(static_cast<std::size_t>(std::min<std::uint64_t>(length, std::uint64_t{1} << 28)));
        if (!reader.read_bytes(length, req.body)) return;
    }
    Response res;
    res.status = 404;
    handler(req, res);
    (void)respond(conn, res, req.method == "HEAD");
}

struct WorkQueue {
    std::mutex mutex;
    std::condition_variable wake;
    std::deque<Connection> queue;
    bool done = false;
    const Handler* handler = nullptr;
    const HeadCheck* head_check = nullptr;
    const ServerOptions* options = nullptr;
};

void worker_main(void* arg) {
    WorkQueue& q = *static_cast<WorkQueue*>(arg);
    for (;;) {
        Connection conn;
        {
            std::unique_lock<std::mutex> lock(q.mutex);
            q.wake.wait(lock, [&] { return q.done || !q.queue.empty(); });
            if (q.queue.empty()) return;
            conn = std::move(q.queue.front());
            q.queue.pop_front();
        }
        handle_connection(conn, *q.handler, *q.head_check, *q.options);
    }
}

}  // namespace

void Server::run(const Handler& handler, const HeadCheck& head_check, const ServerOptions& options, const std::function<bool()>& stopped) {
    WorkQueue q;
    q.handler = &handler;
    q.head_check = &head_check;
    q.options = &options;
    unsigned workers = options.workers != 0 ? options.workers : std::clamp(platform::hardware_threads(), 4u, 32u);
    std::vector<platform::ThreadHandle> threads(workers);
    unsigned started = 0;
    for (unsigned i = 0; i < workers; ++i) if (platform::start_thread_with_stack(platform::ThreadKind::Work, platform::kJobWorkerStackBytes, &worker_main, &q, threads[started])) ++started;
    if (started == 0) return;
    const std::size_t max_queued = static_cast<std::size_t>(started) * 4;
    if (secure_) tls_.set_handshake_timeout(options.idle_timeout_ms);
    while (!stopped()) {
        Connection conn;
        if (secure_) {
            platform::TlsStream s;
            if (!tls_.accept(s, 200)) continue;
            conn = Connection(std::move(s));
        } else {
            platform::TcpStream t;
            if (!tcp_.accept(t, 200)) continue;
            conn = Connection(std::move(t));
        }
        {
            std::lock_guard<std::mutex> lock(q.mutex);
            if (q.queue.size() >= max_queued) continue;  // overloaded: the connection closes unanswered
            q.queue.push_back(std::move(conn));
        }
        q.wake.notify_one();
    }
    {
        std::lock_guard<std::mutex> lock(q.mutex);
        q.done = true;
    }
    q.wake.notify_all();
    for (unsigned i = 0; i < started; ++i) platform::join_thread(threads[i]);
}

}  // namespace jage::assets::http
