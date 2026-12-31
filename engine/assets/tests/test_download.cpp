// http::download over loopback servers and the streaming inflater against inflate (manual 28, "Downloads and archives").
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <vector>

#include "jage/assets/http.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/inflate.hpp"
#include "jage/core/sha256.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/net.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/tls.hpp"
#include "jage/test/network.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

namespace a = jage::assets;
namespace h = jage::assets::http;
namespace p = jage::platform;

namespace {

std::string fixtures() {
    std::string dir;
    if (p::get_env("JAGE_ASSETS_FIXTURES", dir)) return dir;
    return p::normalize(p::join(p::executable_directory(), "../../../engine/assets/tests/fixtures"));
}

std::vector<std::uint8_t> payload(std::size_t n, std::uint32_t seed) {
    std::vector<std::uint8_t> out(n);
    std::uint32_t x = seed;
    for (std::uint8_t& b : out) { x = x * 1664525u + 1013904223u; b = static_cast<std::uint8_t>(x >> 24); }
    return out;
}

std::string text_of(std::span<const std::uint8_t> bytes) { return std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size()); }

// A loopback server that hands each connection's request head and stream to `answer`, one connection at a time.
class ScriptedServer {
public:
    using Answer = std::function<void(const std::string& head, p::TcpStream& stream)>;
    ~ScriptedServer() { stop(); }
    bool start(Answer answer) {
        answer_ = std::move(answer);
        if (!p::net_init() || !listener_.listen("127.0.0.1", 0)) return false;
        thread_ = std::make_unique<jage::test::Thread>([this] {
            while (!stop_.load()) {
                p::TcpStream s;
                if (!listener_.accept(s, 50)) continue;
                s.set_timeout(jage::test::kNetworkBudgetMs);
                std::string head;
                std::uint8_t chunk[4096];
                while (head.find("\r\n\r\n") == std::string::npos) {
                    const std::ptrdiff_t n = s.recv_some(chunk);
                    if (n <= 0) break;
                    head.append(reinterpret_cast<const char*>(chunk), static_cast<std::size_t>(n));
                }
                {
                    const std::lock_guard<std::mutex> lock(mutex_);
                    heads_.push_back(head);
                }
                answer_(head, s);
                s.close();
            }
        });
        return true;
    }
    void stop() {
        stop_.store(true);
        if (thread_) { thread_->join(); thread_.reset(); }
    }
    [[nodiscard]] std::string url(const std::string& path) const { return "http://127.0.0.1:" + std::to_string(listener_.port()) + path; }
    [[nodiscard]] std::vector<std::string> heads() {
        const std::lock_guard<std::mutex> lock(mutex_);
        return heads_;
    }
private:
    Answer answer_;
    p::TcpListener listener_;
    std::atomic<bool> stop_{false};
    std::unique_ptr<jage::test::Thread> thread_;
    std::mutex mutex_;
    std::vector<std::string> heads_;
};

std::string path_of(const std::string& head) {
    const std::size_t sp = head.find(' ');
    return head.substr(sp + 1, head.find(' ', sp + 1) - sp - 1);
}

std::uint64_t range_start(const std::string& head) {
    std::size_t at = head.find("Range: bytes=");
    std::uint64_t v = 0;
    if (at == std::string::npos) return 0;
    for (at += 13; at < head.size() && head[at] >= '0' && head[at] <= '9'; ++at) v = v * 10 + static_cast<std::uint64_t>(head[at] - '0');
    return v;
}

std::string header_of(const std::string& head, std::string_view name) {
    const std::size_t at = head.find("\r\n" + std::string(name) + ": ");
    if (at == std::string::npos) return std::string();
    const std::size_t from = at + 4 + name.size();
    return head.substr(from, head.find("\r\n", from) - from);
}

void send_whole(p::TcpStream& s, std::span<const std::uint8_t> body) {
    (void)s.send_all("HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n");
    (void)s.send_all(body);
}

h::DownloadOptions expecting(std::span<const std::uint8_t> body) {
    h::DownloadOptions o;
    o.expected_size = body.size();
    o.expected_sha256 = jage::core::sha256(body).hex();
    o.connect_timeout_ms = jage::test::kNetworkBudgetMs;
    o.stall_timeout_ms = jage::test::kNetworkBudgetMs;
    return o;
}

bool file_is(const std::string& path, std::span<const std::uint8_t> body) {
    std::vector<std::uint8_t> bytes;
    return p::read_file(path, bytes) && bytes.size() == body.size() && std::equal(bytes.begin(), bytes.end(), body.begin());
}

}  // namespace

JAGE_TEST(http_download, a_file_arrives_whole_and_its_announced_size_its_length_and_its_hash_are_checked) {
    jage::test::TempDir tmp("download-whole");
    const std::vector<std::uint8_t> body = payload((std::size_t{3} << 20) + 123, 7);
    ScriptedServer server;
    JAGE_CHECK(server.start([&](const std::string& head, p::TcpStream& s) {
        if (path_of(head) == "/chunked") {
            (void)s.send_all(std::string_view("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n"));
            const std::size_t half = body.size() / 2;
            char size_line[32];
            std::snprintf(size_line, sizeof size_line, "%zx\r\n", half);
            (void)s.send_all(std::string_view(size_line));
            (void)s.send_all(std::span<const std::uint8_t>(body).first(half));
            std::snprintf(size_line, sizeof size_line, "\r\n%zx\r\n", body.size() - half);
            (void)s.send_all(std::string_view(size_line));
            (void)s.send_all(std::span<const std::uint8_t>(body).subspan(half));
            (void)s.send_all(std::string_view("\r\n0\r\n\r\n"));
            return;
        }
        send_whole(s, body);
    }));
    const std::string file = tmp.child("tool.zip");
    h::DownloadOptions options = expecting(body);
    std::uint64_t last_done = 0;
    int calls = 0;
    options.progress = [&](std::uint64_t done, std::uint64_t total) { last_done = done; ++calls; JAGE_CHECK(total == body.size()); };
    h::DownloadResult result;
    JAGE_CHECK(h::download(server.url("/file"), file, options, result));
    JAGE_CHECK(result.error.empty() && result.status == 200 && result.bytes == body.size() && result.sha256 == options.expected_sha256);
    JAGE_CHECK(file_is(file, body) && !p::exists(file + ".partial"));
    JAGE_CHECK(last_done == body.size() && calls >= 3);  // pieces of 1 MiB and a little more
    const std::vector<std::string> heads = server.heads();
    JAGE_CHECK(!heads.empty() && heads.back().find("Accept-Encoding: identity") != std::string::npos);
    // a chunked body, streamed the same way
    JAGE_CHECK(p::remove_file(file));
    JAGE_CHECK(h::download(server.url("/chunked"), file, expecting(body), result) && file_is(file, body));
    JAGE_CHECK(p::remove_file(file));
    // an announced length other than the expected size
    h::DownloadOptions bigger = expecting(body);
    bigger.expected_size += 1;
    JAGE_CHECK(!h::download(server.url("/file"), file, bigger, result) && result.error.find("announced") != std::string::npos && !p::exists(file));
    // more bytes than expected in a body without a length: refused and the partial file goes
    h::DownloadOptions smaller = expecting(body);
    smaller.expected_size -= 10;
    JAGE_CHECK(!h::download(server.url("/chunked"), file, smaller, result) && result.error.find("more than the expected") != std::string::npos);
    JAGE_CHECK(!p::exists(file) && !p::exists(file + ".partial"));
    // a body without an expected size stops at max_bytes
    h::DownloadOptions unknown;
    unknown.max_bytes = 100;
    unknown.connect_timeout_ms = unknown.stall_timeout_ms = jage::test::kNetworkBudgetMs;
    JAGE_CHECK(!h::download(server.url("/chunked"), file, unknown, result) && result.error.find("more than the allowed 100 bytes") != std::string::npos && !p::exists(file + ".partial"));
    // a hash that differs: named with both values, nothing kept
    h::DownloadOptions wrong = expecting(body);
    wrong.expected_sha256 = std::string(64, 'a');
    JAGE_CHECK(!h::download(server.url("/file"), file, wrong, result));
    std::printf("    %s\n", result.error.c_str());
    JAGE_CHECK(result.error.find(wrong.expected_sha256) != std::string::npos && result.error.find(jage::core::sha256(body).hex()) != std::string::npos);
    JAGE_CHECK(!p::exists(file) && !p::exists(file + ".partial"));
}

JAGE_TEST(http_download, a_cut_download_resumes_with_a_range_and_a_server_that_answers_200_starts_again) {
    jage::test::TempDir tmp("download-resume");
    const std::vector<std::uint8_t> body = payload((std::size_t{2} << 20) + 77, 11);
    const std::size_t cut = (std::size_t{1} << 20) + 5000;
    ScriptedServer server;
    JAGE_CHECK(server.start([&](const std::string& head, p::TcpStream& s) {
        const std::uint64_t from = range_start(head);
        if (path_of(head) == "/whole" || from == 0) {
            if (path_of(head) == "/whole") { send_whole(s, body); return; }
            (void)s.send_all("HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n");
            (void)s.send_all(std::span<const std::uint8_t>(body).first(cut));  // and the connection ends
            return;
        }
        (void)s.send_all("HTTP/1.1 206 Partial Content\r\nContent-Range: bytes " + std::to_string(from) + "-" + std::to_string(body.size() - 1) + "/" + std::to_string(body.size()) +
                         "\r\nContent-Length: " + std::to_string(body.size() - from) + "\r\n\r\n");
        (void)s.send_all(std::span<const std::uint8_t>(body).subspan(static_cast<std::size_t>(from)));
    }));
    const std::string file = tmp.child("ndk.zip");
    h::DownloadResult result;
    JAGE_CHECK(!h::download(server.url("/file"), file, expecting(body), result));
    std::printf("    %s\n", result.error.c_str());
    p::FileInfo info;
    JAGE_CHECK(result.error.find("cut") != std::string::npos && p::stat(file + ".partial", info) && info.size == cut && !p::exists(file));
    JAGE_CHECK(h::download(server.url("/file"), file, expecting(body), result));
    JAGE_CHECK(result.status == 206 && result.resumed_from == cut && file_is(file, body) && !p::exists(file + ".partial"));
    JAGE_CHECK(server.heads().back().find("Range: bytes=" + std::to_string(cut) + "-") != std::string::npos);
    // a partial file and a server that ignores the range: the whole body replaces it
    JAGE_CHECK(p::remove_file(file));
    JAGE_CHECK(p::write_file(file + ".partial", payload(1000, 99)));
    JAGE_CHECK(h::download(server.url("/whole"), file, expecting(body), result));
    JAGE_CHECK(result.status == 200 && result.resumed_from == 0 && file_is(file, body));
    // a partial file without an expected hash is of unknown origin: started again, never continued
    JAGE_CHECK(p::remove_file(file));
    JAGE_CHECK(p::write_file(file + ".partial", std::span<const std::uint8_t>(body).first(cut)));
    h::DownloadOptions unhashed = expecting(body);
    unhashed.expected_sha256.clear();
    JAGE_CHECK(!h::download(server.url("/file"), file, unhashed, result) && result.resumed_from == 0 && server.heads().back().find("Range:") == std::string::npos);
}

// A resume sends the partial bytes' strong ETag as If-Range, and a changed file starts again instead of being appended to.
JAGE_TEST(http_download, a_resume_names_its_version_and_a_changed_file_starts_again_instead_of_appending) {
    jage::test::TempDir tmp("download-if-range");
    const std::size_t size = (std::size_t{1} << 20) + 333, cut = 400000;
    const std::vector<std::uint8_t> one = payload(size, 21), two = payload(size, 22), short_body = payload(1000, 23);
    std::atomic<int> version{1};
    std::atomic<bool> cut_next{true}, ignore_if_range{false}, short_file{false}, weak_tag{false};
    ScriptedServer server;
    JAGE_CHECK(server.start([&](const std::string& head, p::TcpStream& s) {
        if (short_file.load()) {
            const std::uint64_t from = range_start(head);
            if (from >= short_body.size()) { (void)s.send_all("HTTP/1.1 416 Range Not Satisfiable\r\nContent-Range: bytes */1000\r\nContent-Length: 0\r\n\r\n"); return; }
            send_whole(s, short_body);
            return;
        }
        const std::vector<std::uint8_t>& body = version.load() == 1 ? one : two;
        const std::string etag = version.load() == 1 ? "\"v1\"" : "\"v2\"";
        const std::uint64_t from = range_start(head);
        const std::string if_range = header_of(head, "If-Range");
        const bool ranged = from > 0 && (if_range.empty() || if_range == etag || ignore_if_range.load());
        if (!ranged) {
            (void)s.send_all("HTTP/1.1 200 OK\r\nETag: " + std::string(weak_tag.load() ? "W/" : "") + etag + "\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n");
            (void)s.send_all(cut_next.exchange(false) ? std::span<const std::uint8_t>(body).first(cut) : std::span<const std::uint8_t>(body));
            return;
        }
        (void)s.send_all("HTTP/1.1 206 Partial Content\r\nETag: " + etag + "\r\nContent-Range: bytes " + std::to_string(from) + "-" + std::to_string(body.size() - 1) + "/" +
                         std::to_string(body.size()) + "\r\nContent-Length: " + std::to_string(body.size() - from) + "\r\n\r\n");
        (void)s.send_all(std::span<const std::uint8_t>(body).subspan(static_cast<std::size_t>(from)));
    }));
    const std::string file = tmp.child("engine.zip");
    std::string kept;
    h::DownloadResult result;
    // cut, then continued under the same version
    JAGE_CHECK(!h::download(server.url("/file"), file, expecting(one), result));
    JAGE_CHECK(p::read_text(file + ".partial.etag", kept) && kept == "\"v1\"");
    JAGE_CHECK(h::download(server.url("/file"), file, expecting(one), result));
    JAGE_CHECK(result.status == 206 && result.resumed_from == cut && file_is(file, one) && !p::exists(file + ".partial") && !p::exists(file + ".partial.etag"));
    JAGE_CHECK(header_of(server.heads().back(), "If-Range") == "\"v1\"" && header_of(server.heads().back(), "Range") == "bytes=" + std::to_string(cut) + "-");
    // cut under v1, then the file changes: the resume is answered whole and nothing of v1 stays in the file
    JAGE_CHECK(p::remove_file(file));
    cut_next = true;
    JAGE_CHECK(!h::download(server.url("/file"), file, expecting(one), result));
    version = 2;
    JAGE_CHECK(h::download(server.url("/file"), file, expecting(two), result));
    JAGE_CHECK(result.status == 200 && result.resumed_from == 0 && file_is(file, two) && header_of(server.heads().back(), "If-Range") == "\"v1\"");
    // a server that ignores If-Range and answers 206 under another tag: the partial bytes go and the file is fetched whole
    JAGE_CHECK(p::remove_file(file));
    version = 1;
    cut_next = true;
    JAGE_CHECK(!h::download(server.url("/file"), file, expecting(one), result));
    version = 2;
    ignore_if_range = true;
    const std::size_t before = server.heads().size();
    JAGE_CHECK(h::download(server.url("/file"), file, expecting(two), result));
    JAGE_CHECK(result.status == 200 && file_is(file, two) && server.heads().size() == before + 2 && header_of(server.heads().back(), "Range").empty());
    // a 416 for the resume: the file the server holds is shorter than the partial one, so the download starts again once and says what arrived
    JAGE_CHECK(p::remove_file(file));
    version = 1;
    ignore_if_range = false;
    cut_next = true;
    JAGE_CHECK(!h::download(server.url("/file"), file, expecting(one), result));
    short_file = true;
    const std::size_t asked = server.heads().size();
    JAGE_CHECK(!h::download(server.url("/file"), file, expecting(one), result) && result.status == 200 && server.heads().size() == asked + 2);
    JAGE_CHECK(header_of(server.heads().back(), "Range").empty() && result.error.find("announced 1000 bytes") != std::string::npos && !p::exists(file + ".partial.etag"));
    // a weak tag names no byte-identical version: none is kept, and the resume goes without If-Range
    short_file = false;
    weak_tag = true;
    cut_next = true;
    (void)p::remove_file(file + ".partial");
    JAGE_CHECK(!h::download(server.url("/file"), file, expecting(one), result) && p::exists(file + ".partial") && !p::exists(file + ".partial.etag"));
    JAGE_CHECK(h::download(server.url("/file"), file, expecting(one), result) && result.status == 206 && file_is(file, one));
    JAGE_CHECK(header_of(server.heads().back(), "If-Range").empty() && header_of(server.heads().back(), "Range") == "bytes=" + std::to_string(cut) + "-");
}

JAGE_TEST(http_download, redirects_are_followed_up_to_five_and_plain_http_stays_on_this_machine) {
    jage::test::TempDir tmp("download-redirect");
    const std::vector<std::uint8_t> body = payload(5000, 3);
    ScriptedServer server;
    JAGE_CHECK(server.start([&](const std::string& head, p::TcpStream& s) {
        const std::string path = path_of(head);
        const auto redirect = [&](const std::string& to) { (void)s.send_all("HTTP/1.1 302 Found\r\nLocation: " + to + "\r\nContent-Length: 0\r\n\r\n"); };
        if (path == "/dir/start") redirect("next");
        else if (path == "/dir/next") redirect("/file");
        else if (path == "/loop") redirect("/loop");
        else if (path == "/away") redirect("http://example.com/file");
        else send_whole(s, body);
    }));
    const std::string file = tmp.child("jdk.tar.gz");
    h::DownloadResult result;
    JAGE_CHECK(h::download(server.url("/dir/start"), file, expecting(body), result));
    JAGE_CHECK(result.redirects == 2 && result.url == server.url("/file") && file_is(file, body));
    JAGE_CHECK(!h::download(server.url("/loop"), tmp.child("loop"), expecting(body), result) && result.error.find("more than 5 redirects") != std::string::npos);
    JAGE_CHECK(result.redirects == h::kMaxRedirects + 1);
    const std::size_t asked = server.heads().size();
    JAGE_CHECK(!h::download(server.url("/away"), tmp.child("away"), expecting(body), result) && result.error.find("plain http on another machine") != std::string::npos);
    JAGE_CHECK(!h::download("http://example.com/file", tmp.child("direct"), expecting(body), result) && result.error.find("plain http is refused") != std::string::npos);
    JAGE_CHECK(server.heads().size() == asked + 1);  // the refused locations were never asked
}

JAGE_TEST(http_download, a_stalled_server_is_left_and_a_cancel_keeps_the_partial_file) {
    jage::test::TempDir tmp("download-stall");
    const std::vector<std::uint8_t> body = payload(std::size_t{4} << 20, 5);
    ScriptedServer server;
    JAGE_CHECK(server.start([&](const std::string& head, p::TcpStream& s) {
        if (path_of(head) == "/stall") {
            (void)s.send_all(std::string_view("HTTP/1.1 200 OK\r\nContent-Length: 1000\r\n\r\n"));
            (void)s.send_all(std::span<const std::uint8_t>(body).first(100));
            (void)s.wait_readable(jage::test::kNetworkBudgetMs);  // until the client gives up and closes
            return;
        }
        send_whole(s, body);
    }));
    h::DownloadOptions stall;
    stall.stall_timeout_ms = 300;
    stall.connect_timeout_ms = jage::test::kNetworkBudgetMs;
    h::DownloadResult result;
    const std::string file = tmp.child("stalled");
    const std::int64_t start = p::monotonic_ns();
    JAGE_CHECK(!h::download(server.url("/stall"), file, stall, result));
    const std::int64_t took_ms = (p::monotonic_ns() - start) / 1000000;
    std::printf("    %s (after %lld ms)\n", result.error.c_str(), static_cast<long long>(took_ms));
    p::FileInfo info;
    JAGE_CHECK(result.error.find("stalled") != std::string::npos);
    JAGE_CHECK(p::stat(file + ".partial", info) && info.size == 100);
    // a cancel after the first piece: the download stops and its partial file stays for the next call
    std::atomic<bool> cancel{false};
    h::DownloadOptions options = expecting(body);
    options.cancel = &cancel;
    options.progress = [&](std::uint64_t, std::uint64_t) { cancel.store(true); };
    const std::string big = tmp.child("big");
    JAGE_CHECK(!h::download(server.url("/big"), big, options, result));
    JAGE_CHECK(result.cancelled && result.error.find("cancelled") != std::string::npos && !p::exists(big));
    JAGE_CHECK(p::stat(big + ".partial", info) && info.size >= (std::size_t{1} << 20) && info.size < body.size());
}

// http::request ends on a stall, not on a total: a trickle arrives past a minute, a stall ends it, a small answer keeps its 60 s bound.
JAGE_TEST(http_request, a_trickling_answer_arrives_past_a_minute_and_a_stalled_one_ends_at_its_stall_limit) {
    constexpr std::size_t kPieces = 63, kPiece = 1000;
    const std::vector<std::uint8_t> body = payload(kPieces * kPiece, 31);
    ScriptedServer server;
    const bool serving = server.start([&](const std::string& head, p::TcpStream& s) {
        (void)s.send_all("HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n");
        const bool stalls = path_of(head) == "/stall";
        for (std::size_t i = 0; i < kPieces; ++i) {
            if (stalls && i == 3) {
                (void)s.wait_readable(jage::test::kNetworkBudgetMs);  // until the client gives up and closes
                return;
            }
            if (!s.send_all(std::span<const std::uint8_t>(body).subspan(i * kPiece, kPiece))) return;
            if (i + 1 < kPieces) p::sleep_ns(1'000'000'000);
        }
    });
    JAGE_CHECK(serving);
    // a server that drips one byte every half second never stalls: only the bound of a small answer ends a caller of the plain overload
    ScriptedServer drip;
    std::atomic<bool> dripping{true};
    const bool drip_serving = drip.start([&](const std::string&, p::TcpStream& s) {
        (void)s.send_all(std::string_view("HTTP/1.1 200 OK\r\nContent-Length: 100000\r\n\r\n"));
        const std::uint8_t one[1] = {'x'};
        while (dripping.load() && s.send_all(std::span<const std::uint8_t>(one))) p::sleep_ns(500'000'000);
    });
    JAGE_CHECK(drip_serving);
    bool dripped = true, drip_stalled = true;
    double drip_seconds = 0;
    jage::test::Thread small([&] {
        h::Response r;
        const std::int64_t at = p::monotonic_ns();
        dripped = h::request("GET", drip.url("/index"), {}, r, 5000);
        drip_seconds = static_cast<double>(p::monotonic_ns() - at) / 1e9;
        drip_stalled = r.stalled;
    });
    h::Options options;
    options.connect_timeout_ms = jage::test::kNetworkBudgetMs;
    options.timeout_ms = 20000;
    h::Response res;
    std::int64_t start = p::monotonic_ns();
    const bool whole = h::request("GET", server.url("/trickle"), {}, res, options);
    const double trickled = static_cast<double>(p::monotonic_ns() - start) / 1e9;
    std::printf("    trickle: %.1f s, %zu bytes\n", trickled, res.body.size());
    JAGE_CHECK(whole && res.status == 200 && res.body == body && !res.stalled);
    // the piece every second kept the 20 s stall limit fresh for more than a minute: a total limit of 60 s would have ended it
    JAGE_CHECK(trickled > 60.0);
    small.join();
    dripping = false;
    std::printf("    drip: %.1f s\n", drip_seconds);
    JAGE_CHECK(!dripped && !drip_stalled && drip_seconds >= 59.0);
    (void)jage::test::hang_guard("a small answer dripping a byte every half second", drip_seconds, 120.0, "s");
    options.timeout_ms = 1500;
    start = p::monotonic_ns();
    JAGE_CHECK(!h::request("GET", server.url("/stall"), {}, res, options) && res.stalled);
    (void)jage::test::hang_guard("a stall after three pieces with a 1.5 s stall limit", static_cast<double>(p::monotonic_ns() - start) / 1e9, 30.0, "s");
    // a total limit the caller asks for ends a trickle that never stalls, and is no stall
    options.timeout_ms = 20000;
    start = p::monotonic_ns();
    options.deadline_ns = start + 2'500'000'000;
    JAGE_CHECK(!h::request("GET", server.url("/trickle"), {}, res, options) && !res.stalled && res.status == 200);
    const double bounded = static_cast<double>(p::monotonic_ns() - start) / 1e9;
    JAGE_CHECK(bounded >= 2.4);
    (void)jage::test::hang_guard("a trickle under a 2.5 s deadline", bounded, 30.0, "s");
}

JAGE_TEST(http_download, https_downloads_with_a_pinned_certificate_and_a_refusal_says_what_the_system_lacks_and_what_a_person_does_instead) {
    jage::test::TempDir tmp("download-tls");
    const std::vector<std::uint8_t> body = payload((std::size_t{1} << 20) + 999, 13);
    h::DownloadResult result;
    if (!p::tls_available()) {
        JAGE_CHECK(!h::download("https://127.0.0.1:1/tool.zip", tmp.child("tool.zip"), expecting(body), result));
        std::printf("    %s\n", result.error.c_str());
        JAGE_CHECK(result.error == p::tls_missing().sentence() + "; or download https://127.0.0.1:1/tool.zip with a browser");
        h::DownloadOptions by_hand = expecting(body);
        by_hand.by_hand = "pass its folder with --archives";
        JAGE_CHECK(!h::download("https://127.0.0.1:1/tool.zip", tmp.child("tool.zip"), by_hand, result) && result.error == h::https_refusal(by_hand.by_hand));
        return;
    }
    // a server of a test needs the listener; the Linux client meets one in platform.tls_client and cli.feed_engine_install
    if (!p::tls_listener_available()) return;
    h::TlsIdentity identity;
    std::string pin_text;
    JAGE_CHECK(p::read_file(p::join(fixtures(), "tls/localhost.p12"), identity.pkcs12) && p::read_text(p::join(fixtures(), "tls/localhost.sha256"), pin_text));
    identity.password = "jage-test";
    if (!jage::test::tls_keys_storable(identity.pkcs12)) return;
    h::Server server;
    std::string error;
    JAGE_CHECK(server.listen("127.0.0.1", 0, &identity, error));
    std::atomic<bool> stop{false};
    jage::test::Thread thread([&] {
        h::ServerOptions options;
        options.head_timeout_ms = jage::test::kNetworkBudgetMs;
        options.idle_timeout_ms = jage::test::kNetworkBudgetMs;
        server.run([&](const h::Request& req, h::Response& res) {
            // from https no redirect leads to plain http, on this machine neither
            const bool away = req.path == "/away", here = req.path == "/here";
            res.status = away || here ? 302 : 200;
            if (away) res.headers.push_back({"Location", "http://example.com/tool.zip"});
            else if (here) res.headers.push_back({"Location", "http://127.0.0.1:" + std::to_string(server.port()) + "/tool.zip"});
            else res.body = body;
        }, {}, options, [&] { return stop.load(); });
    });
    const std::string origin = "https://127.0.0.1:" + std::to_string(server.port()), url = origin + "/tool.zip";
    h::DownloadOptions pinned = expecting(body);
    pinned.tls_pin = pin_text.substr(0, 64);
    JAGE_CHECK(h::download(url, tmp.child("tool.zip"), pinned, result) && file_is(tmp.child("tool.zip"), body));
    h::DownloadOptions other = pinned;
    other.tls_pin = std::string(64, '0');
    JAGE_CHECK(!h::download(url, tmp.child("other.zip"), other, result) && result.error.find("TLS") != std::string::npos && !p::exists(tmp.child("other.zip")));
    for (const char* path : {"/away", "/here"})
        JAGE_CHECK(!h::download(origin + path, tmp.child("plain.zip"), pinned, result) && result.redirects == 1 && result.error.find("to plain http on another machine is refused") != std::string::npos && !p::exists(tmp.child("plain.zip")));
    stop.store(true);
    thread.join();
}

// A feed service's download: the bearer token on every request to the URL's own origin, a resume under it, and never to another host or port.
JAGE_TEST(http_download, a_bearer_token_goes_with_each_request_and_a_resume_to_its_own_origin_only) {
    jage::test::TempDir tmp("download-bearer");
    const std::vector<std::uint8_t> body = payload((std::size_t{1} << 20) + 4321, 31);
    const std::size_t cut = 300000;
    const std::string token = "feedtoken-5e1f-secret";
    const std::string file = tmp.child("engine.jageexport");
    const auto quiet = [&](const h::DownloadResult& r) { return r.error.find(token) == std::string::npos && r.url.find(token) == std::string::npos; };
    h::DownloadResult result;
    h::TlsIdentity identity;
    std::string pin_text;
    if (p::tls_listener_available()) {
        JAGE_CHECK(p::read_file(p::join(fixtures(), "tls/localhost.p12"), identity.pkcs12) && p::read_text(p::join(fixtures(), "tls/localhost.sha256"), pin_text));
        identity.password = "jage-test";
    }
    if (p::tls_listener_available() && jage::test::tls_keys_storable(identity.pkcs12)) {
        h::Server server;
        std::string error;
        JAGE_CHECK(server.listen("127.0.0.1", 0, &identity, error));
        std::mutex mutex;
        std::vector<std::string> seen;
        std::atomic<bool> stop{false};
        jage::test::Thread thread([&] {
            h::ServerOptions options;
            options.head_timeout_ms = jage::test::kNetworkBudgetMs;
            options.idle_timeout_ms = jage::test::kNetworkBudgetMs;
            server.run([&](const h::Request& req, h::Response& res) {
                const std::string authorization(req.header("authorization")), range(req.header("range"));
                {
                    const std::lock_guard<std::mutex> lock(mutex);
                    seen.push_back(authorization + "|" + range);
                }
                if (authorization != "Bearer " + token) { res.status = 401; return; }
                const std::uint64_t from = range_start("\r\nRange: " + range + "\r\n");
                res.headers.push_back({"ETag", "\"v1\""});
                if (from == 0 || from >= body.size()) { res.status = 200; res.body = body; return; }
                res.status = 206;
                res.headers.push_back({"Content-Range", "bytes " + std::to_string(from) + "-" + std::to_string(body.size() - 1) + "/" + std::to_string(body.size())});
                res.body.assign(body.begin() + static_cast<std::ptrdiff_t>(from), body.end());
            }, {}, options, [&] { return stop.load(); });
        });
        const std::string url = "https://127.0.0.1:" + std::to_string(server.port()) + "/v1/packages/public/engine.jageexport";
        h::DownloadOptions o = expecting(body);
        o.tls_pin = pin_text.substr(0, 64);
        o.bearer = token;
        // the bytes a cut left: continued with a Range under the token, hashed whole
        JAGE_CHECK(p::write_file(file + ".partial", std::span<const std::uint8_t>(body).first(cut)));
        JAGE_CHECK(h::download(url, file, o, result) && result.status == 206 && result.resumed_from == cut && file_is(file, body) && quiet(result));
        // without the token, and with another one: refused by the service, the token named nowhere
        JAGE_CHECK(p::remove_file(file));
        h::DownloadOptions none = o;
        none.bearer.clear();
        JAGE_CHECK(!h::download(url, file, none, result) && result.status == 401 && !p::exists(file));
        h::DownloadOptions wrong = o;
        wrong.bearer = token + "x";
        JAGE_CHECK(!h::download(url, file, wrong, result) && result.status == 401 && result.error.find(wrong.bearer) == std::string::npos && quiet(result));
        stop.store(true);
        thread.join();
        const std::lock_guard<std::mutex> lock(mutex);
        JAGE_CHECK(seen.size() == 3 && seen[0] == "Bearer " + token + "|bytes=" + std::to_string(cut) + "-" && seen[1] == "|" && seen[2] == "Bearer " + wrong.bearer + "|");
    }
    // a redirect on the same origin keeps the token, one to another host name drops it for the rest of the download
    ScriptedServer plain;
    std::string other;
    JAGE_CHECK(plain.start([&](const std::string& head, p::TcpStream& s) {
        const std::string path = path_of(head);
        const auto redirect = [&](const std::string& to) { (void)s.send_all("HTTP/1.1 302 Found\r\nLocation: " + to + "\r\nContent-Length: 0\r\n\r\n"); };
        if (path == "/start") redirect("/moved");
        else if (path == "/moved") redirect(other);
        else if (path == "/elsewhere") redirect(plain.url("/back"));
        else send_whole(s, body);
    }));
    other = "http://localhost:" + plain.url("").substr(std::string("http://127.0.0.1:").size()) + "/elsewhere";
    h::DownloadOptions o = expecting(body);
    o.bearer = token;
    (void)p::remove_file(file);
    JAGE_CHECK(h::download(plain.url("/start"), file, o, result) && result.redirects == 3 && file_is(file, body) && quiet(result));
    const std::vector<std::string> heads = plain.heads();
    JAGE_CHECK(heads.size() == 4);
    if (heads.size() == 4) {
        JAGE_CHECK(header_of(heads[0], "Authorization") == "Bearer " + token && header_of(heads[1], "Authorization") == "Bearer " + token);
        JAGE_CHECK(header_of(heads[2], "Host").starts_with("localhost:") && header_of(heads[2], "Authorization").empty() && header_of(heads[3], "Authorization").empty());
    }
    // another port on the same host is another origin: its request carries no token
    ScriptedServer second;
    JAGE_CHECK(second.start([&](const std::string&, p::TcpStream& s) { send_whole(s, body); }));
    const std::string port_target = second.url("/file");
    ScriptedServer first;
    JAGE_CHECK(first.start([&](const std::string&, p::TcpStream& s) { (void)s.send_all("HTTP/1.1 302 Found\r\nLocation: " + port_target + "\r\nContent-Length: 0\r\n\r\n"); }));
    (void)p::remove_file(file);
    JAGE_CHECK(h::download(first.url("/port"), file, o, result) && result.redirects == 1 && file_is(file, body) && quiet(result));
    JAGE_CHECK(first.heads().size() == 1 && second.heads().size() == 1);
    if (first.heads().size() == 1 && second.heads().size() == 1)
        JAGE_CHECK(header_of(first.heads()[0], "Authorization") == "Bearer " + token && header_of(second.heads()[0], "Authorization").empty());
    // a token outside RFC 6750's characters is refused before a connection, and not repeated
    for (const std::string& bad : {token + "\r\nX-Injected: 1", token + "\xc2\x85", std::string("==")}) {
        o.bearer = bad;
        JAGE_CHECK(!h::download(plain.url("/file"), tmp.child("injected"), o, result) && result.error.find("RFC 6750") != std::string::npos && result.error.find(bad) == std::string::npos);
    }
    JAGE_CHECK(plain.heads().size() == 4);
    // http::request refuses a token or a header that would break its head, before it connects
    h::Response res;
    h::Options ro;
    ro.timeout_ms = jage::test::kNetworkBudgetMs;
    ro.bearer = token + "\r\nX-Injected: 1";
    JAGE_CHECK(!h::request("GET", plain.url("/file"), {}, res, ro) && res.status == 0);
    ro.bearer = token;
    ro.headers = {{"X-Note", "a\nX-Injected: 1"}};
    JAGE_CHECK(!h::request("GET", plain.url("/file"), {}, res, ro) && res.status == 0);
    ro.headers = {{"X Note", "a"}};
    JAGE_CHECK(!h::request("GET", plain.url("/file"), {}, res, ro) && res.status == 0);
    JAGE_CHECK(plain.heads().size() == 4);
    ro.headers = {{"X-Note", "a\tb"}};
    JAGE_CHECK(h::request("GET", plain.url("/file"), {}, res, ro) && res.status == 200 && header_of(plain.heads().back(), "Authorization") == "Bearer " + token);
}

namespace {

std::vector<std::uint8_t> idat_of(const std::vector<std::uint8_t>& png) {
    std::vector<std::uint8_t> z;
    for (std::size_t at = 8; at + 12 <= png.size();) {
        const std::size_t len = static_cast<std::size_t>(png[at]) << 24 | static_cast<std::size_t>(png[at + 1]) << 16 | static_cast<std::size_t>(png[at + 2]) << 8 | png[at + 3];
        if (text_of(std::span<const std::uint8_t>(png).subspan(at + 4, 4)) == "IDAT") z.insert(z.end(), png.begin() + static_cast<std::ptrdiff_t>(at + 8), png.begin() + static_cast<std::ptrdiff_t>(at + 8 + len));
        at += 12 + len;
    }
    return z;
}

// A reader that hands out `step` bytes at a time.
a::InflateRead pieces_of(std::span<const std::uint8_t> bytes, std::size_t step, std::size_t& at) {
    return [bytes, step, &at](std::span<const std::uint8_t>& piece, std::string&) {
        const std::size_t n = std::min(step, bytes.size() - at);
        piece = bytes.subspan(at, n);
        at += n;
        return true;
    };
}

bool stream(std::span<const std::uint8_t> in, std::size_t step, bool gzip, std::vector<std::uint8_t>& out, std::string& error, std::uint64_t max_size = UINT64_MAX) {
    std::size_t at = 0;
    out.clear();
    const a::InflateWrite write = [&](std::span<const std::uint8_t> bytes, std::string&) {
        JAGE_CHECK(bytes.size() <= a::kInflatePiece);
        out.insert(out.end(), bytes.begin(), bytes.end());
        return true;
    };
    return gzip ? a::gunzip_stream(pieces_of(in, step, at), write, max_size, error) : a::inflate_stream(pieces_of(in, step, at), write, max_size, error);
}

std::vector<std::uint8_t> gzip_member(std::span<const std::uint8_t> data) {
    const std::vector<std::uint8_t> z = a::zlib_deflate(data);
    std::vector<std::uint8_t> out = {0x1F, 0x8B, 8, 0x08, 0, 0, 0, 0, 0, 3, 'n', 'a', 'm', 'e', 0};  // FNAME set
    out.insert(out.end(), z.begin() + 2, z.end() - 4);
    const std::uint32_t crc = a::crc32(data), size = static_cast<std::uint32_t>(data.size());
    for (int i = 0; i < 4; ++i) out.push_back(static_cast<std::uint8_t>(crc >> (8 * i)));
    for (int i = 0; i < 4; ++i) out.push_back(static_cast<std::uint8_t>(size >> (8 * i)));
    return out;
}

}  // namespace

JAGE_TEST(inflate_stream, the_streaming_inflater_matches_inflate_on_the_png_fixtures_in_any_piece_size) {
    for (const char* name : {"rgba8.png", "rgba16.png", "pal.png", "gray.png", "interlaced.png"}) {
        std::vector<std::uint8_t> png, whole, streamed;
        JAGE_CHECK(p::read_file(p::join(fixtures(), name), png));
        const std::vector<std::uint8_t> z = idat_of(png);
        JAGE_CHECK(z.size() > 6);
        const std::span<const std::uint8_t> raw = std::span<const std::uint8_t>(z).subspan(2, z.size() - 6);
        std::string error;
        JAGE_CHECK(a::inflate(raw, whole, error) && !whole.empty());
        for (const std::size_t step : {std::size_t{1}, std::size_t{7}, std::size_t{4096}}) {
            JAGE_CHECK(stream(raw, step, false, streamed, error) && streamed == whole);
        }
    }
    // more output than the window holds, with back references across every piece the writer gets
    std::vector<std::uint8_t> data(std::size_t{1} << 20);
    for (std::size_t i = 0; i < data.size(); ++i) data[i] = static_cast<std::uint8_t>((i * 7) % 251 ^ (i >> 13));
    const std::vector<std::uint8_t> z = a::zlib_deflate(data);
    const std::span<const std::uint8_t> raw = std::span<const std::uint8_t>(z).subspan(2, z.size() - 6);
    std::vector<std::uint8_t> out;
    std::string error;
    JAGE_CHECK(stream(raw, 1000, false, out, error) && out == data);
    JAGE_CHECK(!stream(raw, 1000, false, out, error, data.size() - 1) && error == "deflate: output over its limit");
    JAGE_CHECK(!stream(raw.first(raw.size() / 2), 1000, false, out, error) && error == "deflate: truncated");
}

// archives deflate with dynamic Huffman blocks: the same bytes back for every kind of input, and far fewer of them than the fixed code writes
JAGE_TEST(inflate_stream, the_archive_deflate_reads_back_and_is_much_smaller_than_the_fixed_code) {
    const auto back = [](const std::vector<std::uint8_t>& data, const std::vector<std::uint8_t>& z) {
        std::vector<std::uint8_t> out;
        std::string error;
        return a::inflate(z, out, error) && out == data;
    };
    std::vector<std::vector<std::uint8_t>> inputs = {{}, {7}, {1, 2}, std::vector<std::uint8_t>(3, 9), std::vector<std::uint8_t>(300000, 0), payload(200000, 1)};
    std::vector<std::uint8_t> skewed;  // counts that grow like Fibonacci numbers want codes longer than 15 bits
    for (std::uint32_t i = 0, a0 = 1, b0 = 1; i < 26; ++i) {
        for (std::uint32_t k = 0; k < a0; ++k) skewed.push_back(static_cast<std::uint8_t>(i * 9));
        const std::uint32_t next = a0 + b0;
        a0 = b0;
        b0 = next;
    }
    for (std::size_t i = skewed.size(); i > 1; --i) std::swap(skewed[i - 1], skewed[(i * std::size_t{2654435761u} >> 7) % i]);
    inputs.push_back(std::move(skewed));
    std::vector<std::uint8_t> far(70000);  // matches at the window's last distance and beyond it
    for (std::size_t i = 0; i < far.size(); ++i) far[i] = static_cast<std::uint8_t>((i % 32768) * 2654435761u >> 24);
    inputs.push_back(std::move(far));
    for (const std::vector<std::uint8_t>& data : inputs) {
        const std::vector<std::uint8_t> z = a::deflate_small(data);
        JAGE_CHECK(back(data, z) && z == a::deflate_small(data));
    }
    std::string source;
    JAGE_CHECK(p::read_text(p::join(fixtures(), "../test_download.cpp"), source) && source.size() > 20000);
    const std::vector<std::uint8_t> text(source.begin(), source.end());
    const std::vector<std::uint8_t> z = a::deflate_small(text);
    const std::size_t fixed = a::zlib_deflate(text).size();
    std::printf("    %zu bytes of source: %zu with the fixed code, %zu with dynamic blocks\n", text.size(), fixed, z.size());
    JAGE_CHECK(back(text, z) && z.size() * 100 < fixed * 88);
}

JAGE_TEST(inflate_stream, gzip_members_are_checked_by_crc_and_length_and_a_bad_crc_is_refused) {
    const std::vector<std::uint8_t> first = payload(200000, 1), second = payload(70000, 2);
    std::vector<std::uint8_t> gz = gzip_member(first);
    const std::vector<std::uint8_t> more = gzip_member(second);
    gz.insert(gz.end(), more.begin(), more.end());
    gz.insert(gz.end(), 600, 0);  // the zero padding some writers leave
    std::vector<std::uint8_t> out, expected = first;
    expected.insert(expected.end(), second.begin(), second.end());
    std::string error;
    JAGE_CHECK(stream(gz, 3000, true, out, error) && out == expected);
    std::vector<std::uint8_t> bad = gz;
    bad[gzip_member(first).size() - 8] ^= 0x01;  // the first member's CRC-32
    JAGE_CHECK(!stream(bad, 3000, true, out, error) && error == "gzip: CRC-32 mismatch");
    std::vector<std::uint8_t> length = gz;
    length[gzip_member(first).size() - 4] ^= 0x01;
    JAGE_CHECK(!stream(length, 3000, true, out, error) && error == "gzip: length mismatch");
    JAGE_CHECK(!stream(std::span<const std::uint8_t>(gz).first(gz.size() / 3), 3000, true, out, error) && error == "deflate: truncated");
    std::vector<std::uint8_t> garbage = gzip_member(first);
    garbage.push_back(0x42);
    JAGE_CHECK(!stream(garbage, 3000, true, out, error) && error == "gzip: bytes after the last member");
    JAGE_CHECK(!stream(first, 3000, true, out, error) && error == "gzip: not a gzip file");
}
