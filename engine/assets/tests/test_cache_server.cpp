// The cache server for the internet: tokens, https, a bounded store, an S3 bucket behind it.
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#if !defined(_WIN32)
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "jage/assets/http.hpp"
#include "server_fixture.hpp"
#include "jage/assets/assets.hpp"
#include "jage/assets/cache_server.hpp"
#include "jage/assets/library.hpp"
#include "jage/assets/s3.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/sha256.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/net.hpp"
#include "jage/platform/process.hpp"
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

std::string key_of(int n) { return jage::core::sha256("derivation " + std::to_string(n)).hex(); }
std::vector<std::uint8_t> bytes_of(std::size_t n, std::uint8_t fill) { return std::vector<std::uint8_t>(n, fill); }

int status_of(const std::string& method, const std::string& url, const std::vector<std::uint8_t>& body, const std::string& token, h::Response* out = nullptr) {
    h::Options options;
    options.bearer = token;
    options.timeout_ms = a::testing::kNetworkBudgetMs;
    h::Response res;
    if (!h::request(method, url, body, res, options)) return 0;
    if (out != nullptr) *out = res;
    return res.status;
}

// The shortest wall time in ms of up to `tries` runs of `once`, which stop when one is under `bound_ms`: a host that delivers loopback traffic late slows one of them.
template <class Once>
std::int64_t fastest_ms(int tries, std::int64_t bound_ms, Once&& once) {
    std::int64_t best = std::int64_t{1} << 62;
    for (int i = 0; i < tries && best >= bound_ms; ++i) {
        const std::int64_t start = p::monotonic_ns();
        once();
        best = std::min(best, (p::monotonic_ns() - start) / 1000000);
    }
    return best;
}

struct TempDir {
    jage::test::TempDir dir;
    std::string root;
    explicit TempDir(const char* tag) : dir(std::string("server-") + tag), root(dir.path()) {}
};

// An S3 endpoint that verifies every signature the way a real one does and keeps the objects in memory.
struct MockS3 {
    std::mutex mutex;
    std::map<std::string, std::vector<std::uint8_t>> objects;
    int rejected = 0, requests = 0;
    std::string access = "AKIATESTACCESSKEY", secret = "test-secret-key-0123456789abcdef";
    h::Server server;
    std::atomic<bool> stop{false};
    std::unique_ptr<jage::test::Thread> thread;

    bool start() {
        std::string error;
        if (!server.listen("127.0.0.1", 0, nullptr, error)) return false;
        thread = std::make_unique<jage::test::Thread>([this] {
            h::ServerOptions options;
            options.workers = 4;
            options.head_timeout_ms = options.idle_timeout_ms = a::testing::kNetworkBudgetMs;
            server.run([this](const h::Request& req, h::Response& res) { handle(req, res); }, {}, options, [this] { return stop.load(); });
        });
        return true;
    }
    ~MockS3() { stop.store(true); if (thread) thread->join(); }
    [[nodiscard]] std::string url() const { return "http://127.0.0.1:" + std::to_string(server.port()); }

    void handle(const h::Request& req, h::Response& res) {
        std::lock_guard<std::mutex> lock(mutex);
        ++requests;
        const std::string_view auth = req.header("authorization");
        const std::size_t sig_at = auth.find("Signature=");
        a::SigV4Request r;
        r.method = req.method;
        r.path = req.path;
        r.host = std::string(req.header("host"));
        r.payload_sha256 = std::string(req.header("x-amz-content-sha256"));
        r.amz_date = std::string(req.header("x-amz-date"));
        r.region = "us-east-1";
        r.access_key = access;
        r.secret_key = secret;
        const bool signed_ok = sig_at != std::string_view::npos && auth.substr(sig_at + 10) == a::sigv4_sign(r).signature && auth.find("Credential=" + access + "/") != std::string_view::npos;
        if (!signed_ok || jage::core::sha256(req.body).hex() != r.payload_sha256) { ++rejected; res.status = 403; return; }
        if (req.method == "PUT") { objects[req.path] = req.body; res.status = 200; return; }
        const auto it = objects.find(req.path);
        if (it == objects.end()) { res.status = 404; const std::string xml = "<Error><Code>NoSuchKey</Code></Error>"; res.body.assign(xml.begin(), xml.end()); return; }
        res.status = 200;
        if (req.method == "GET") res.body = it->second; else res.content_length = it->second.size();
    }
};

}  // namespace

JAGE_TEST(server_sigv4, signatures_match_the_published_aws_examples) {
    // the GET (Range) and PUT (storage class) examples of the S3 API reference
    a::SigV4Request get;
    get.method = "GET"; get.path = "/test.txt"; get.host = "examplebucket.s3.amazonaws.com";
    get.headers = {{"range", "bytes=0-9"}};
    get.payload_sha256 = jage::core::sha256("").hex();
    get.region = "us-east-1"; get.access_key = "AKIAIOSFODNN7EXAMPLE"; get.secret_key = "wJalrXUtnFEMI/K7MDENG/bPxRfiCYEXAMPLEKEY"; get.amz_date = "20130524T000000Z";
    const a::SigV4Result g = a::sigv4_sign(get);
    JAGE_CHECK(jage::core::sha256(g.canonical_request).hex() == "7344ae5b7ee6c3e7e6b0fe0640412a37625d1fbfff95c48bbb2dc43964946972");
    JAGE_CHECK(g.signature == "f0e8bdb87c964420e857bd35b5d6ed310bd44f0170aba48dd91039c6036bdb41");
    JAGE_CHECK(g.authorization.find("SignedHeaders=host;range;x-amz-content-sha256;x-amz-date") != std::string::npos && g.authorization.find("Credential=AKIAIOSFODNN7EXAMPLE/20130524/us-east-1/s3/aws4_request") != std::string::npos);
    a::SigV4Request put = get;
    put.method = "PUT"; put.path = a::aws_uri_encode("/test$file.text", false);
    put.headers = {{"date", "Fri, 24 May 2013 00:00:00 GMT"}, {"x-amz-storage-class", "REDUCED_REDUNDANCY"}};
    put.payload_sha256 = jage::core::sha256("Welcome to Amazon S3.").hex();
    JAGE_CHECK(put.path == "/test%24file.text" && put.payload_sha256 == "44ce7dd67c959e0d3524ffac1771dfbba87d2b6b4b4e99e42034a8b803f8b072");
    JAGE_CHECK(a::sigv4_sign(put).signature == "98ad721746da40c64f1a55b78f14c238d841ea1380cd77a1b5971af0ece108bd");
    JAGE_CHECK(a::aws_uri_encode("a b/ü~.-_", false) == "a%20b/%C3%BC~.-_" && a::aws_uri_encode("a/b", true) == "a%2Fb");
    JAGE_CHECK(a::amz_date_of(0) == "19700101T000000Z" && a::amz_date_of(1369353600LL * 1000000000LL) == "20130524T000000Z" && a::amz_date_of(1709210096LL * 1000000000LL) == "20240229T123456Z");
}

JAGE_TEST(server_token, tokens_gate_reads_and_writes_and_the_client_sends_its_token) {
    TempDir tp("token");
    const std::string writer = "writer-token-0123456789abcdef", reader = "reader-token-0123456789abcdef";
    JAGE_CHECK(p::create_directories(p::join(tp.root, "library")) && p::write_text(p::join(tp.root, "library/index.json"), "{}"));
    a::CacheServerConfig config;
    config.directory = p::join(tp.root, "cache");
    config.library = p::join(tp.root, "library");
    config.tokens = {{writer, true}, {reader, false}};
    a::testing::RunningServer server;
    JAGE_CHECK(server.start(config));
    const std::string url = server.url(), object = url + "/d/" + key_of(1);
    h::Response res;
    JAGE_CHECK(status_of("GET", object, {}, "", &res) == 401);
    bool challenge = false;
    for (const h::Header& hd : res.headers) challenge = challenge || (hd.name == "www-authenticate" && hd.value.find("Bearer") != std::string::npos);
    JAGE_CHECK(challenge);
    JAGE_CHECK(status_of("GET", object, {}, "wrong-token-0123456789abcdef") == 401);
    JAGE_CHECK(status_of("GET", object, {}, reader) == 404);                                  // known token, nothing stored yet
    JAGE_CHECK(status_of("PUT", object, bytes_of(10, 7), reader) == 403);                     // a reader cannot write
    JAGE_CHECK(status_of("PUT", object, bytes_of(10, 7), writer) == 201);
    JAGE_CHECK(status_of("GET", object, {}, reader, &res) == 200 && res.body == bytes_of(10, 7));
    JAGE_CHECK(status_of("HEAD", object, {}, reader, &res) == 200 && res.content_length == 10 && res.body.empty());
    JAGE_CHECK(status_of("GET", url + "/health", {}, "") == 200 && status_of("GET", url + "/library/index.json", {}, "") == 200);  // monitors and the public library need no token
    JAGE_CHECK(status_of("GET", url + "/stats", {}, "") == 401 && status_of("GET", url + "/stats", {}, reader, &res) == 200);
    JAGE_CHECK(server.server().stats().denied == 4 && server.server().stats().puts == 1);
    // the client: a writer token uploads, a reader token downloads, no token does neither and says so once
    const a::CacheServerClient with_writer = a::testing::patient({url, writer, ""}), with_reader = a::testing::patient({url, reader, ""}), without = a::testing::patient({url, "", ""});
    a::DerivationCache machine_a(p::join(tp.root, "a"), with_writer), machine_b(p::join(tp.root, "b"), with_reader), machine_c(p::join(tp.root, "c"), without);
    const jage::core::Sha256 key = jage::core::sha256("client key");
    std::vector<std::uint8_t> out;
    JAGE_CHECK(machine_a.derive(key, [](std::vector<std::uint8_t>& o) { o = {1, 2, 3}; return true; }, out));
    JAGE_CHECK(machine_b.read(key, out) && out.size() == 3 && machine_b.server_hits() == 1);
    JAGE_CHECK(!machine_c.read(key, out) && machine_c.server_hits() == 0);
    JAGE_CHECK(status_of("GET", url + "/d/" + key.hex(), {}, reader) == 200);
    // token files
    std::vector<a::CacheToken> tokens;
    std::string error;
    JAGE_CHECK(a::parse_token_file("# comment\n\nabcdefghijklmnop\nqrstuvwxyz012345 ro\r\nZZZZZZZZZZZZZZZZ rw  \n", tokens, error) && tokens.size() == 3 && tokens[0].write && !tokens[1].write && tokens[2].write);
    JAGE_CHECK(!a::parse_token_file("short\n", tokens, error) && error.find("16") != std::string::npos);
    JAGE_CHECK(!a::parse_token_file("abcdefghijklmnop admin\n", tokens, error));
    const std::string t1 = a::generate_cache_token(), t2 = a::generate_cache_token();
    JAGE_CHECK(t1.size() == 64 && t1 != t2);
}

// --token-file holds the write tokens: a file its owner alone reads is read, one others may read or a link is refused, and no refusal holds a token.
JAGE_TEST(server_token, a_token_file_others_may_read_is_refused_and_an_owner_only_one_reads) {
    TempDir tp("token-file");
    const std::string token = "c0debabe-token-0123456789", own = p::join(tp.root, "own.txt"), wide = p::join(tp.root, "wide.txt");
    const std::string text = token + " rw\n";
    const std::span<const std::uint8_t> bytes(reinterpret_cast<const std::uint8_t*>(text.data()), text.size());
    JAGE_CHECK(p::create_private(own, bytes) && p::write_text(wide, text));
    std::vector<a::CacheToken> tokens;
    std::string error;
    JAGE_CHECK(a::read_token_file(own, tokens, error) && tokens.size() == 1 && tokens[0].token == token && tokens[0].write);
#if !defined(_WIN32)
    for (const unsigned mode : {0644u, 0640u, 0604u}) {
        JAGE_CHECK(::chmod(wide.c_str(), static_cast<mode_t>(mode)) == 0);
        JAGE_CHECK(!a::read_token_file(wide, tokens, error) && tokens.empty() && error.find("--token-file: the file at the path given can be read or changed") != std::string::npos &&
                   error.find("chmod 600 \"<path>\"") != std::string::npos && error.find(wide) == std::string::npos && error.find("c0debabe") == std::string::npos);
    }
    const std::string link = p::join(tp.root, "link.txt");
    JAGE_CHECK(::symlink(own.c_str(), link.c_str()) == 0 && !a::read_token_file(link, tokens, error) && error.find("names a link") != std::string::npos);
#endif
    JAGE_CHECK(!a::read_token_file(p::join(tp.root, "missing.txt"), tokens, error) && error == "--token-file: no file at the path given");
    // written by Windows PowerShell 5.1: Out-File gives UTF-16 with its mark, Out-File -Encoding utf8 UTF-8 with its mark, both with CRLF
    std::vector<std::uint8_t> utf16{0xFF, 0xFE}, utf8{0xEF, 0xBB, 0xBF};
    for (const char c : token + " rw\r\n") {
        utf16.push_back(static_cast<std::uint8_t>(c));
        utf16.push_back(0);
        utf8.push_back(static_cast<std::uint8_t>(c));
    }
    for (const auto& [name, written] : {std::pair<const char*, const std::vector<std::uint8_t>*>{"utf16.txt", &utf16}, {"utf8.txt", &utf8}}) {
        const std::string path = p::join(tp.root, name);
        JAGE_CHECK(p::create_private(path, *written) && a::read_token_file(path, tokens, error) && tokens.size() == 1 && tokens[0].token == token && tokens[0].write);
    }
}

JAGE_TEST(server_lru, the_store_stays_within_its_bound_and_drops_the_least_recently_used) {
    TempDir tp("lru");
    a::CacheServerConfig config;
    config.directory = p::join(tp.root, "cache");
    config.max_bytes = 250;
    {
        a::testing::RunningServer server;
        JAGE_CHECK(server.start(config));
        const std::string url = server.url();
        JAGE_CHECK(status_of("PUT", url + "/d/" + key_of(1), bytes_of(100, 1), "") == 201 && status_of("PUT", url + "/d/" + key_of(2), bytes_of(100, 2), "") == 201);
        JAGE_CHECK(status_of("GET", url + "/d/" + key_of(1), {}, "") == 200);                      // key 1 is now more recent than key 2
        JAGE_CHECK(status_of("PUT", url + "/d/" + key_of(3), bytes_of(100, 3), "") == 201);         // 300 bytes: key 2 goes
        JAGE_CHECK(status_of("GET", url + "/d/" + key_of(2), {}, "") == 404 && status_of("GET", url + "/d/" + key_of(1), {}, "") == 200 && status_of("GET", url + "/d/" + key_of(3), {}, "") == 200);
        const a::CacheServerStats s = server.server().stats();
        JAGE_CHECK(s.evictions == 1 && s.entries == 2 && s.bytes == 200);
        JAGE_CHECK(status_of("PUT", url + "/d/" + key_of(4), bytes_of(300, 4), "") == 507);         // larger than the whole bound
        JAGE_CHECK(status_of("PUT", url + "/d/" + key_of(1), bytes_of(100, 1), "") == 201 && server.server().stats().evictions == 1);  // the same key again stores nothing new
    }
    // a smaller bound at the next start trims the folder before the first request
    config.max_bytes = 150;
    a::testing::RunningServer again;
    JAGE_CHECK(again.start(config));
    const a::CacheServerStats s = again.server().stats();
    JAGE_CHECK(s.entries == 1 && s.bytes == 100);
}

// A cache with a manifest's floating-point configuration uploads no relaxed entry; its strict entries and another cache's relaxed ones go up.
JAGE_TEST(server_relaxed, a_cache_with_a_manifest_configuration_uploads_no_relaxed_entry) {
    TempDir tp("relaxed");
    a::CacheServerConfig config;
    config.directory = p::join(tp.root, "server");
    a::testing::RunningServer server;
    JAGE_CHECK(server.start(config));
    const std::string url = server.url();
    a::CacheServerClient client;
    client.url = url;
    a::DerivationCache manifest(p::join(tp.root, "manifest"), client), own(p::join(tp.root, "own"), client);
    manifest.set_manifest_fp_config("the producer's configuration");
    const jage::core::Sha256 input = jage::core::sha256("relaxed input"), strict = jage::core::sha256("strict entry");
    const jage::core::Sha256 relaxed = manifest.relaxed_key(input), own_relaxed = own.relaxed_key(input);
    JAGE_CHECK(!(relaxed == input) && !(relaxed == own_relaxed));
    JAGE_CHECK(manifest.write(relaxed, bytes_of(16, 1)) && manifest.write(strict, bytes_of(16, 2)) && own.write(own_relaxed, bytes_of(16, 3)));
    const int relaxed_status = status_of("GET", url + "/d/" + relaxed.hex(), {}, ""), strict_status = status_of("GET", url + "/d/" + strict.hex(), {}, "");
    const int own_status = status_of("GET", url + "/d/" + own_relaxed.hex(), {}, "");
    std::printf("    server answers: manifest relaxed %d, manifest strict %d, own relaxed %d\n", relaxed_status, strict_status, own_status);
    JAGE_CHECK(relaxed_status == 404 && strict_status == 200 && own_status == 200);
    JAGE_CHECK(!manifest.write_remote(relaxed, bytes_of(16, 1)) && status_of("GET", url + "/d/" + relaxed.hex(), {}, "") == 404);
}

// Bug: an entry the server gave and the local folder did not take was silent, so a derive run said done with nothing stored.
JAGE_TEST(server_relaxed, an_entry_from_the_server_the_local_folder_does_not_take_is_a_failed_write) {
    TempDir tp("unstored");
    a::CacheServerConfig config;
    config.directory = p::join(tp.root, "server");
    a::testing::RunningServer server;
    JAGE_CHECK(server.start(config));
    a::CacheServerClient client;
    client.url = server.url();
    const jage::core::Sha256 key = jage::core::sha256("an entry of another machine");
    JAGE_CHECK(p::write_text(p::join(tp.root, "file"), "no folder"));
    a::DerivationCache there(p::join(tp.root, "there"), client), here(p::join(tp.root, "here"), client), shut(p::join(tp.root, "file/derived"), client);
    JAGE_CHECK(there.write(key, bytes_of(16, 4)));
    std::vector<std::uint8_t> got;
    JAGE_CHECK(here.read(key, got) && got == bytes_of(16, 4) && !here.write_failed());
    JAGE_CHECK(shut.read(key, got) && got == bytes_of(16, 4) && shut.write_failed() && shut.closed() && shut.directory().ends_with("derived"));
}

// Bug: on a full disk every entry was written twice, and each try was an Error of its own.
JAGE_TEST(server_relaxed, a_full_disk_is_tried_once_an_entry_and_said_once_a_folder) {
    TempDir tp("full");
    struct Seen {
        std::string dir;
        std::vector<std::pair<jage::core::Severity, std::string>> said;
        int tries = 0;
        void* user = nullptr;
        jage::core::DiagnosticSink sink = jage::core::diagnostic_sink(&user);
        ~Seen() {
            p::detail::set_free_disk_bytes(-1);
            p::detail::set_write_pause(nullptr, nullptr);
            jage::core::set_diagnostic_sink(sink, user);
        }
    } seen;
    seen.dir = p::join(tp.root, "derived");
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* to) {
        auto& s = *static_cast<Seen*>(to);
        if (d.message.find(s.dir) != std::string_view::npos) s.said.emplace_back(d.severity, std::string(d.message));
    }, &seen);
    p::detail::set_write_pause([](void* to, std::string_view path) {
        auto& s = *static_cast<Seen*>(to);
        if (path.starts_with(s.dir)) ++s.tries;
    }, &seen);
    std::vector<jage::core::Sha256> keys;
    a::DerivationCache one(seen.dir), two(seen.dir);  // as the batches of a run open one each
    for (const std::string_view name : {"first", "second", "third"}) {
        keys.push_back(jage::core::sha256(name));
        JAGE_CHECK(p::create_directories(p::join(one.path_of(keys.back()), "in the way")));  // a folder at the entry's name takes no file
    }
    p::detail::set_free_disk_bytes(300'000);
    JAGE_CHECK(!one.write(keys[0], bytes_of(8, 1)) && !one.write(keys[1], bytes_of(8, 1)) && !two.write(keys[2], bytes_of(8, 1)));
    std::printf("    %d tries for 3 entries, said %zu times: %s\n", seen.tries, seen.said.size(), seen.said.empty() ? "" : seen.said[0].second.c_str());
    JAGE_CHECK(seen.tries == 3 && a::DerivationCache::lost_entries(seen.dir) == 3);
    JAGE_CHECK(seen.said.size() == 1 && seen.said[0].first == jage::core::Severity::Error && seen.said[0].second.find("its disk is full, 0.3 MB free") != std::string::npos);
    // with room for it the folder may have been moved away, so there is a second try
    p::detail::set_free_disk_bytes(std::int64_t{1} << 40);
    JAGE_CHECK(!one.write(keys[0], bytes_of(8, 1)) && seen.tries == 5 && seen.said.size() == 1 && a::DerivationCache::lost_entries(seen.dir) == 4);
}

// Bug: one entry that did not get into the folder, as a large one on a nearly full disk, closed it for the smaller ones that came after.
JAGE_TEST(server_relaxed, an_entry_the_folder_does_not_take_leaves_it_open_for_the_others) {
    TempDir tp("open");
    a::CacheServerConfig config;
    config.directory = p::join(tp.root, "server");
    a::testing::RunningServer server;
    JAGE_CHECK(server.start(config));
    a::CacheServerClient client;
    client.url = server.url();
    const auto key = [](std::string_view name) { return jage::core::sha256(name); };
    const jage::core::Sha256 large = key("an entry of another machine"), small = key("a smaller entry of another machine"), own = key("an entry of this machine"), late = key("a second entry of this machine");
    a::DerivationCache there(p::join(tp.root, "there"), client);
    JAGE_CHECK(there.write(large, bytes_of(16, 4)) && there.write(small, bytes_of(8, 5)));
    std::vector<std::uint8_t> got;
    for (const bool reads : {true, false}) {
        const std::string dir = p::join(tp.root, reads ? "reads" : "writes");
        JAGE_CHECK(p::create_directories(dir) && p::write_text(p::join(dir, large.hex().substr(0, 2)), "a file at the large entry's folder"));
        a::DerivationCache cache(dir, client);
        JAGE_CHECK(reads ? cache.read(large, got) && got == bytes_of(16, 4) : !cache.write(large, bytes_of(16, 4)));
        JAGE_CHECK(cache.write_failed() && !cache.closed() && !cache.has(large));
        JAGE_CHECK(cache.read(small, got) && got == bytes_of(8, 5) && cache.has(small));
        JAGE_CHECK(cache.write(own, bytes_of(8, 6)) && cache.write(late, bytes_of(8, 7)) && cache.has(own) && cache.has(late));
    }
}

JAGE_TEST(server_s3, the_bucket_is_the_durable_store_behind_the_local_one) {
    TempDir tp("s3");
    MockS3 s3;
    JAGE_CHECK(s3.start());
    a::CacheServerConfig config;
    config.directory = p::join(tp.root, "first");
    config.s3.endpoint = s3.url();
    config.s3.bucket = "derived";
    config.s3.prefix = "jage/";
    config.s3.access_key = s3.access;
    config.s3.secret_key = s3.secret;
    const std::string key = key_of(5);
    {
        a::testing::RunningServer server;
        JAGE_CHECK(server.start(config));
        JAGE_CHECK(status_of("PUT", server.url() + "/d/" + key, bytes_of(64, 9), "") == 201);
        JAGE_CHECK(s3.objects.count("/derived/jage/" + key.substr(0, 2) + "/" + key) == 1 && s3.rejected == 0);
    }
    // a server with an empty local store reads through to the bucket and keeps what it fetched
    config.directory = p::join(tp.root, "second");
    a::testing::RunningServer second;
    JAGE_CHECK(second.start(config));
    h::Response res;
    JAGE_CHECK(status_of("HEAD", second.url() + "/d/" + key, {}, "", &res) == 200 && res.content_length == 64);
    JAGE_CHECK(status_of("GET", second.url() + "/d/" + key, {}, "", &res) == 200 && res.body == bytes_of(64, 9));
    JAGE_CHECK(status_of("GET", second.url() + "/d/" + key, {}, "") == 200);
    JAGE_CHECK(status_of("GET", second.url() + "/d/" + key_of(6), {}, "") == 404);
    const a::CacheServerStats stats = second.server().stats();
    JAGE_CHECK(stats.s3_reads == 2 && stats.hits == 2 && stats.entries == 1 && s3.rejected == 0);  // the third request came from disk
    // a signature the bucket refuses is a bad gateway and stores nothing
    a::CacheServerConfig wrong = config;
    wrong.directory = p::join(tp.root, "third");
    wrong.s3.secret_key = "not-the-secret";
    a::testing::RunningServer third;
    JAGE_CHECK(third.start(wrong));
    JAGE_CHECK(status_of("PUT", third.url() + "/d/" + key_of(7), bytes_of(8, 1), "") == 502 && s3.rejected > 0 && s3.objects.size() == 1);
}

JAGE_TEST(server_tls, the_server_speaks_https_with_a_pinned_certificate_or_names_the_terminator) {
    TempDir tp("tls");
    a::CacheServerConfig config;
    config.directory = p::join(tp.root, "cache");
    if (!p::tls_listener_available()) {
        // no TLS listener here: the error says where TLS belongs
        config.tls_pkcs12 = {1, 2, 3};
        a::CacheServer server;
        std::string error;
        JAGE_CHECK(!server.start(config, "127.0.0.1", 0, error) && error.find("terminator") != std::string::npos);
        h::Response res;
        JAGE_CHECK(!h::request("GET", "https://127.0.0.1:1/d/" + key_of(1), {}, res));
        return;
    }
    std::vector<std::uint8_t> bundle;
    std::string pin_text;
    JAGE_CHECK(p::read_file(p::join(fixtures(), "tls/localhost.p12"), bundle) && p::read_text(p::join(fixtures(), "tls/localhost.sha256"), pin_text));
    const std::string pin = pin_text.substr(0, 64), token = "tls-token-0123456789abcdef";
    config.tokens = {{token, true}};
    config.tls_pkcs12 = bundle;
    config.tls_password = "jage-test";
    {
        a::CacheServer wrong;
        a::CacheServerConfig bad = config;
        bad.tls_password = "not-the-password";
        std::string error;
        JAGE_CHECK(!wrong.start(bad, "127.0.0.1", 0, error) && !error.empty());
    }
    // the project's file names the pin as openssl prints it: upper case pairs with colons
    std::string colons;
    for (std::size_t i = 0; i < pin.size(); i += 2) colons += (i == 0 ? "" : ":") + pin.substr(i, 2);
    for (char& c : colons) c = static_cast<char>(c >= 'a' && c <= 'f' ? c - 32 : c);
    JAGE_CHECK(a::normalize_fingerprint(colons) == pin);
    if (!jage::test::tls_keys_storable(bundle)) {
        a::CacheServer refused;
        std::string error;
        JAGE_CHECK(!refused.start(config, "127.0.0.1", 0, error) && error == p::kTlsNoUserKeysRefusal);
        std::printf("    cache server: %s\n", error.c_str());
        return;
    }
    a::testing::RunningServer server;
    JAGE_CHECK(server.start(config) && server.server().secure());
    const std::string url = server.url();
    JAGE_CHECK(url.rfind("https://", 0) == 0);
    h::Options pinned;
    pinned.bearer = token;
    pinned.tls_pin = pin;
    pinned.timeout_ms = a::testing::kNetworkBudgetMs;
    h::Response res;
    JAGE_CHECK(h::request("PUT", url + "/d/" + key_of(8), bytes_of(1 << 20, 3), res, pinned) && res.status == 201);
    JAGE_CHECK(h::request("GET", url + "/d/" + key_of(8), {}, res, pinned) && res.status == 200 && res.body == bytes_of(1 << 20, 3));  // a megabyte over several TLS records
    h::Options wrong_pin = pinned;
    wrong_pin.tls_pin = std::string(64, '0');
    wrong_pin.timeout_ms = 5000;
    JAGE_CHECK(!h::request("GET", url + "/d/" + key_of(8), {}, res, wrong_pin));   // another certificate than the pinned one
    h::Options unpinned = pinned;
    unpinned.tls_pin.clear();
    unpinned.timeout_ms = 5000;
    JAGE_CHECK(!h::request("GET", url + "/d/" + key_of(8), {}, res, unpinned));    // self-signed: the system trust store refuses it
    h::Options trusting = pinned;
    trusting.tls_pin.clear();
    trusting.tls_verify = false;
    JAGE_CHECK(h::request("GET", url + "/health", {}, res, trusting) && res.status == 200);
    h::Options brief = pinned;
    brief.timeout_ms = 20000;
    // plain http to the https port is refused at once: the failed handshake is closed, the client does not wait out its own timeout
    jage::test::timing_bound("assets.server.tls plain http to the https port", jage::test::Bound::Below, 8000, "ms (the fastest of up to three)", [&] {
        return static_cast<double>(fastest_ms(3, 8000, [&] { JAGE_CHECK(!h::request("GET", "http://127.0.0.1:" + std::to_string(server.server().port()) + "/health", {}, res, brief)); }));
    });
    // the project's client: token and pin from the cache-server file
    const a::CacheServerClient client = a::parse_cache_server_file("# cache\n" + url + "\npin " + colons + "\n");
    JAGE_CHECK(client.url == url && client.tls_pin == pin && client.token.empty());
    a::CacheServerClient with_token = a::testing::patient(client);
    with_token.token = token;
    a::DerivationCache machine(p::join(tp.root, "client"), with_token);
    std::vector<std::uint8_t> out;
    JAGE_CHECK(machine.read(jage::core::sha256("never stored"), out) == false);
    JAGE_CHECK(machine.write(jage::core::sha256("stored over https"), std::vector<std::uint8_t>{4, 5, 6}));
    a::DerivationCache other(p::join(tp.root, "other"), with_token);
    JAGE_CHECK(other.read(jage::core::sha256("stored over https"), out) && out.size() == 3 && other.server_hits() == 1);
}

// The sentence about a missing library or missing authorities reaches the caller of each request that brought no answer.
JAGE_TEST(server_tls, a_request_without_an_answer_names_what_this_system_lacks_for_https) {
    TempDir tp("lack");
    const jage::test::NoAuthorities none(p::join(tp.root, "absent"));
    const std::string origin = "https://127.0.0.1:1", lack = p::tls_missing().any() ? "; " + p::tls_missing().sentence() : "";
#if defined(__linux__) && !defined(__ANDROID__)
    JAGE_CHECK(!lack.empty());
#endif
    JAGE_CHECK(h::https_lack(origin, 0) == lack && h::https_lack(origin, 503).empty() && h::https_lack("http://127.0.0.1:1", 0).empty());
    JAGE_CHECK(h::https_lack(origin, 0, std::string(64, '0')).empty() == p::tls_available());
    std::vector<a::IndexEntry> entries;
    std::string error;
    JAGE_CHECK(!a::library_list(origin + "/library", entries, error) && error.ends_with(p::tls_available() ? "cannot fetch " + origin + "/library/index.json" + lack : " in place of the address"));
    struct Said {
        std::vector<std::string> lines;
        void* user = nullptr;
        jage::core::DiagnosticSink sink = jage::core::diagnostic_sink(&user);
        ~Said() { jage::core::set_diagnostic_sink(sink, user); }
    } said;
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* to) { static_cast<Said*>(to)->lines.emplace_back(d.message); }, &said);
    a::CacheServerClient client;
    client.url = origin;
    a::DerivationCache cache(p::join(tp.root, "derived"), client);
    a::S3Config bucket;
    bucket.endpoint = origin;
    bucket.bucket = "derived";
    std::vector<std::uint8_t> out;
    JAGE_CHECK(!cache.read(jage::core::sha256("no answer"), out) && a::S3Store(bucket).get("key", out) == a::S3Store::Result::Error);
    const auto told = [&](const std::string& start) { return std::any_of(said.lines.begin(), said.lines.end(), [&](const std::string& l) { return l.starts_with(start) && l.find(lack) != std::string::npos; }); };
    for (const std::string& l : said.lines) std::printf("    %s\n", l.c_str());
    JAGE_CHECK(told("cache server: download failed") && told("s3: GET key failed (status 0)"));
}

JAGE_TEST(server_head, a_request_head_that_trickles_is_dropped_within_the_head_deadline) {
    TempDir tp("head");
    a::CacheServerConfig config;
    config.directory = p::join(tp.root, "cache");
    config.head_timeout_ms = 600;
    a::testing::RunningServer server;
    JAGE_CHECK(server.start(config));
    // the upper bound is the best of five tries: a host that stalls loopback delivers the close late to one of them
    jage::test::timing_bound("assets.server.head trickling head dropped", jage::test::Bound::Below, 4000, "ms (the best of five tries)", [&] {
        std::int64_t best_ms = std::int64_t{1} << 62;
        for (int attempt = 0; attempt < 5; ++attempt) {
            p::TcpStream slow;
            JAGE_CHECK(slow.connect("127.0.0.1", server.server().port(), a::testing::kNetworkBudgetMs));
            slow.set_timeout(100);
            JAGE_CHECK(slow.send_all(std::string_view("GET /health HTTP/1.1\r\nHost: x\r\n")));
            // a header line every 100 ms keeps the socket busy and the head open
            const std::int64_t start = p::monotonic_ns();
            bool dropped = false;
            while (!dropped && p::monotonic_ns() - start < static_cast<std::int64_t>(a::testing::kNetworkBudgetMs) * 1000000) {
                std::uint8_t reply[16];
                dropped = !slow.send_all(std::string_view("X-Slow: 1\r\n")) || slow.recv_some(reply) == 0;
            }
            const std::int64_t took_ms = (p::monotonic_ns() - start) / 1000000;
            std::printf("    dropped after %lld ms with a head deadline of 600 ms\n", static_cast<long long>(took_ms));
            JAGE_CHECK(dropped && took_ms >= 500);
            best_ms = std::min(best_ms, took_ms);
            if (!dropped || best_ms < 4000) break;
        }
        return static_cast<double>(best_ms);
    });
    int health = 0;  // a request meets the 600 ms head deadline too, so a stalled host gets a few tries
    for (int attempt = 0; attempt < 5 && health != 200; ++attempt) health = status_of("GET", server.url() + "/health", {}, "");
    JAGE_CHECK(health == 200);  // the other connections were served meanwhile
}

namespace {
// A server with one worker that refuses every request with 403 from its head.
struct RefusingServer {
    h::Server server;
    std::atomic<bool> stop{false};
    std::atomic<int> handled{0};
    std::unique_ptr<jage::test::Thread> serving;
    explicit RefusingServer(int head_timeout_ms) {
        std::string error;
        JAGE_CHECK(server.listen("127.0.0.1", 0, nullptr, error));
        serving = std::make_unique<jage::test::Thread>([this, head_timeout_ms] {
            h::ServerOptions options;
            options.workers = 1;
            options.head_timeout_ms = head_timeout_ms;
            server.run([this](const h::Request&, h::Response& res) { ++handled; res.status = 200; }, [](const h::Request&, std::uint64_t, h::Response&) { return 403; }, options, [this] { return stop.load(); });
        });
    }
    ~RefusingServer() {
        stop = true;
        serving->join();
        JAGE_CHECK(handled.load() == 0);
    }
    // a connection that has sent its head and announced a body
    p::TcpStream client(std::size_t length) const {
        p::TcpStream s;
        JAGE_CHECK(s.connect("127.0.0.1", server.port(), a::testing::kNetworkBudgetMs));
        s.set_timeout(a::testing::kNetworkBudgetMs);
        JAGE_CHECK(s.send_all("PUT /d/x HTTP/1.1\r\nHost: x\r\nContent-Length: " + std::to_string(length) + "\r\n\r\n"));
        return s;
    }
};
bool refused(p::TcpStream& s) {
    std::string answer;
    std::uint8_t part[1];
    while (!answer.ends_with("\r\n\r\nForbidden") && s.recv_some(part) > 0) answer.push_back(static_cast<char>(part[0]));
    return answer.starts_with("HTTP/1.1 403 ") && answer.ends_with("\r\n\r\nForbidden");
}
}  // namespace

// A request the head check refuses is answered while its body is unsent; a body of 8 MiB, more than the sockets hold, is read away:
// a client that writes it all before it reads gets the answer and an orderly end, whether it waited for the answer or not.
JAGE_TEST(server_head, a_refused_request_is_answered_before_its_body_and_one_that_writes_first_gets_the_answer_too) {
    const RefusingServer server(10 * a::testing::kNetworkBudgetMs);  // a server that waits for the body answers past the client's wait
    const std::string body(std::size_t{8} << 20, 'x');
    std::uint8_t more[1];
    p::TcpStream reads_first = server.client(body.size());
    JAGE_CHECK(refused(reads_first));
    JAGE_CHECK(reads_first.send_all(body) && reads_first.recv_some(more) == 0);
    p::TcpStream writes_first = server.client(body.size());
    JAGE_CHECK(writes_first.send_all(body));
    JAGE_CHECK(refused(writes_first) && writes_first.recv_some(more) == 0);
    h::Response r;
    JAGE_CHECK(h::request("PUT", "http://127.0.0.1:" + std::to_string(server.server.port()) + "/d/x", {reinterpret_cast<const std::uint8_t*>(body.data()), body.size()}, r, a::testing::kNetworkBudgetMs) && r.status == 403);
}

// The status a head that announces `length` bytes is answered with while they stay unsent; 0 when the server waits for them.
int status_of_head(a::testing::RunningServer& server, std::string_view route, const std::string& token, std::size_t length) {
    p::TcpStream s;
    JAGE_CHECK(s.connect("127.0.0.1", server.server().port(), a::testing::kNetworkBudgetMs));
    s.set_timeout(a::testing::kNetworkBudgetMs);
    JAGE_CHECK(s.send_all(std::string(route) + " HTTP/1.1\r\nHost: x\r\nContent-Length: " + std::to_string(length) + "\r\n" + (token.empty() ? "" : "Authorization: Bearer " + token + "\r\n") + "\r\n"));
    std::string answer;
    std::uint8_t part[64];
    for (std::ptrdiff_t n = 0; answer.find("\r\n") == std::string::npos && (n = s.recv_some(part)) > 0;) answer.append(reinterpret_cast<const char*>(part), static_cast<std::size_t>(n));
    return answer.starts_with("HTTP/1.1 ") ? std::atoi(answer.c_str() + 9) : 0;
}

// Only an upload has a body: every other request that announces one is answered from its head, with a token and without.
JAGE_TEST(server_head, a_request_that_takes_no_body_is_answered_from_its_head) {
    TempDir tp("bodies");
    const std::string object = "/d/" + key_of(1), writer = "writer-token-0123456789abcdef";
    constexpr std::size_t kMost = 4096;
    a::CacheServerConfig config;
    config.directory = p::join(tp.root, "cache");
    config.library = tp.root;
    config.max_body_bytes = kMost;
    config.idle_timeout_ms = 15000;  // a server that waits for the body ends the connection after this long
    config.tokens = {{writer, true}};
    const auto expect = [&](a::testing::RunningServer& server, const std::string& route, const std::string& token, std::size_t length, int status) {
        const int got = status_of_head(server, route, token, length);
        if (got != status) std::printf("    %s with %zu bytes: %d, not %d\n", route.c_str(), length, got, status);
        JAGE_CHECK(got == status);
    };
    {
        a::testing::RunningServer server;
        JAGE_CHECK(server.start(config));
        // the routes without a token, then those behind one, then the methods the server does not have
        for (const char* route : {"GET /health", "PUT /health", "GET /library/index.json", "PUT /library/index.json"}) expect(server, route, "", kMost, 413);
        for (const std::string& route : {std::string("GET /stats"), "GET " + object, "HEAD " + object, std::string("PUT /d/short"), std::string("PUT /elsewhere")}) expect(server, route, writer, kMost, 413);
        for (const std::string& route : {"POST " + object, std::string("DELETE /health")}) expect(server, route, writer, kMost, 405);
        expect(server, "GET " + object, "", kMost, 401);
        // an upload keeps its limit
        expect(server, "PUT " + object, writer, kMost + 1, 413);
        JAGE_CHECK(status_of("PUT", server.url() + object, bytes_of(kMost, 1), writer) == 201 && status_of("GET", server.url() + object, {}, writer) == 200);
        JAGE_CHECK(status_of("GET", server.url() + "/health", {}, "") == 200 && status_of("DELETE", server.url() + object, {}, writer) == 405);
    }
    config.open = true;
    a::testing::RunningServer open;
    JAGE_CHECK(open.start(config));
    for (const std::string& route : {std::string("GET /stats"), "GET " + object}) expect(open, route, "", kMost, 413);
    expect(open, "POST " + object, "", kMost, 405);
    expect(open, "PUT " + object, "", kMost, 401);
    JAGE_CHECK(status_of("GET", open.url() + object, {}, "") == 200);
}

// A refused body that trickles holds its worker no longer than a head may: the connection is dropped and the next request answered.
JAGE_TEST(server_head, a_refused_body_that_trickles_is_dropped_at_the_head_deadline) {
    const RefusingServer server(600);
    p::TcpStream slow = server.client(std::size_t{8} << 20);
    JAGE_CHECK(refused(slow));
    slow.set_timeout(20);
    bool dropped = false;
    for (const jage::test::HangDeadline wait; !dropped && wait.open();) {
        std::uint8_t more[1];
        dropped = !slow.send_all(std::string_view("x")) || slow.recv_some(more) == 0;
    }
    JAGE_CHECK(dropped);
    p::TcpStream next = server.client(0);
    JAGE_CHECK(refused(next));
}

// The server's and the client's parsers on bytes, which the fuzz harness assets_http drives (manual 10, "HTTP parsers").
JAGE_TEST(server_parse, request_and_response_heads_and_chunked_bodies_parse_from_bytes) {
    h::Request req;
    std::uint64_t length = 99;
    JAGE_CHECK(h::parse_request_head("PUT /d/ab HTTP/1.1\r\nHost: x\r\nContent-Length: 12\r\nX-A:  v \t", req, length) == 0);
    JAGE_CHECK(req.method == "PUT" && req.path == "/d/ab" && length == 12 && req.header("host") == "x" && req.header("x-a") == "v");
    JAGE_CHECK(h::parse_request_head("GET / HTTP/1.1\r\nTransfer-Encoding: chunked", req, length) == 411);
    JAGE_CHECK(h::parse_request_head("GET / HTTP/1.1\r\nContent-Length: 1x", req, length) == 400);
    JAGE_CHECK(h::parse_request_head("GET / HTTP/1.1\r\nno colon", req, length) == 400);
    JAGE_CHECK(h::parse_request_head("GET/HTTP/1.1", req, length) == 400 && h::parse_request_head("", req, length) == 400);
    h::Response res;
    bool has_length = false;
    JAGE_CHECK(h::parse_response_head("HTTP/1.1 206 Partial\r\nContent-Type: a/b\r\nContent-Length: 7", res, has_length));
    JAGE_CHECK(res.status == 206 && res.content_type == "a/b" && has_length && res.content_length == 7);
    JAGE_CHECK(h::parse_response_head("HTTP/1.1 200 OK\r\nContent-Length: many", res, has_length) && !has_length && res.content_length == 0);
    JAGE_CHECK(!h::parse_response_head("HTTP/1.1 2x0 OK", res, has_length) && !h::parse_response_head("HTTP/1.1 20", res, has_length) && !h::parse_response_head("ICY 200 OK", res, has_length));
    const std::string chunked = "4;ext=1\r\nWiki\r\n5\r\npedia\r\n0\r\nTrailer: t\r\n\r\nnext";
    std::vector<std::uint8_t> body;
    std::size_t consumed = 0;
    JAGE_CHECK(h::decode_chunked(std::span(reinterpret_cast<const std::uint8_t*>(chunked.data()), chunked.size()), body, 64, consumed));
    JAGE_CHECK(std::string(body.begin(), body.end()) == "Wikipedia" && consumed == chunked.size() - 4);
    body.clear();
    JAGE_CHECK(!h::decode_chunked(std::span(reinterpret_cast<const std::uint8_t*>(chunked.data()), chunked.size()), body, 8, consumed) && consumed == 0);  // over the bound
    for (const std::string_view bad : {std::string_view("4\r\nWiki"), std::string_view("4\r\nWikiXX0\r\n\r\n"), std::string_view("g\r\n"), std::string_view("1000000000000000\r\n")}) {
        body.clear();
        JAGE_CHECK(!h::decode_chunked(std::span(reinterpret_cast<const std::uint8_t*>(bad.data()), bad.size()), body, std::uint64_t{1} << 40, consumed));
    }
    // trailers count against 64 KiB: 60 lines of 1000 bytes pass, 70 do not
    const auto with_trailers = [&](int lines) {
        std::string text = "1\r\nx\r\n0\r\n";
        for (int i = 0; i < lines; ++i) text += "T: " + std::string(995, 'a') + "\r\n";
        text += "\r\n";
        body.clear();
        return h::decode_chunked(std::span(reinterpret_cast<const std::uint8_t*>(text.data()), text.size()), body, 64, consumed);
    };
    JAGE_CHECK(with_trailers(60) && !with_trailers(70));
}

// The server's answer to a request without a connection (the fuzz harness assets_cache_request drives it): the token check, then the handler.
JAGE_TEST(server_parse, a_request_is_answered_by_token_method_and_path) {
    const jage::test::TempDir dir_tmp_1("cache-server-answer", false);
    const std::string& dir = dir_tmp_1.path();
    a::CacheServerConfig config;
    config.directory = dir;
    config.tokens = {{"reader-token-0123456789", false}, {"writer-token-0123456789", true}};
    a::CacheServer server;
    std::string error;
    JAGE_CHECK(server.start(config, "127.0.0.1", 0, error));
    const std::string hex(64, 'b');
    const auto ask = [&](const char* method, const std::string& path, const char* token, std::string_view payload) {
        h::Request req;
        req.method = method;
        req.path = path;
        if (token != nullptr) req.headers.push_back(h::Header{"authorization", std::string("Bearer ") + token});
        req.body.assign(payload.begin(), payload.end());
        h::Response res;
        server.answer(req, res);
        return res;
    };
    const char* reader = "reader-token-0123456789";
    const char* writer = "writer-token-0123456789";
    JAGE_CHECK(ask("GET", "/health", nullptr, "").status == 200 && ask("GET", "/d/" + hex, nullptr, "").status == 401 && ask("GET", "/d/" + hex, "other-token-01234567", "").status == 401);
    JAGE_CHECK(ask("PUT", "/d/" + hex, reader, "bytes").status == 403 && ask("PUT", "/d/" + hex, writer, "bytes").status == 201 && ask("PUT", "/d/" + hex, writer, "other").status == 409);
    const h::Response got = ask("GET", "/d/" + hex, reader, "");
    JAGE_CHECK(got.status == 200 && std::string(got.body.begin(), got.body.end()) == "bytes");
    JAGE_CHECK(ask("HEAD", "/d/" + hex, reader, "").status == 200 && ask("HEAD", "/d/" + hex, reader, "").content_length == 5);
    JAGE_CHECK(ask("GET", "/d/" + std::string(64, 'c'), reader, "").status == 404 && ask("GET", "/d/short", reader, "").status == 400 && ask("DELETE", "/d/" + hex, writer, "").status == 405);
    JAGE_CHECK(ask("GET", "/stats", reader, "").status == 200);
    (void)jage::platform::remove_directory(dir);
}

// Acceptance: the project's cache-server.txt wins (an empty one means no server), else JAGE_CACHE_SERVER (off: none), else the user's file.
JAGE_TEST(server_config, the_project_file_wins_over_the_machine_setting) {
    namespace pf = jage::platform;
    const jage::test::TempDir dir_tmp_2("cache-server-config", false);
    const std::string& dir = dir_tmp_2.path();
    const std::string project = pf::join(dir, "project"), user = pf::join(dir, "user");
    JAGE_CHECK(pf::create_directories(project) && pf::create_directories(user));
    std::string saved;
    const bool had = pf::get_env("JAGE_CACHE_SERVER", saved);
    JAGE_CHECK(pf::unset_env("JAGE_CACHE_SERVER"));
    JAGE_CHECK(a::cache_server_for_project(project, user).url.empty());
    JAGE_CHECK(pf::write_text(pf::join(user, "cache-server.txt"), "http://user.example:7447\n"));
    JAGE_CHECK(a::cache_server_for_project(project, user).url == "http://user.example:7447");
    JAGE_CHECK(pf::set_env("JAGE_CACHE_SERVER", "http://cache.lan.example:7447"));
    JAGE_CHECK(a::cache_server_for_project(project, user).url == "http://cache.lan.example:7447");
    JAGE_CHECK(pf::set_env("JAGE_CACHE_SERVER", "off") && a::cache_server_for_project(project, user).url.empty());  // off keeps the user file away too
    JAGE_CHECK(pf::write_text(pf::join(project, "cache-server.txt"), "https://cache.example\npin 00\n"));
    const a::CacheServerClient own = a::cache_server_for_project(project, user);
    JAGE_CHECK(own.url == "https://cache.example" && own.tls_pin == "00");
    JAGE_CHECK(pf::write_text(pf::join(project, "cache-server.txt"), "# no server for this project\n"));
    JAGE_CHECK(a::cache_server_for_project(project, user).url.empty());
    // the two waits of a request are lines of the file; a value that is not a whole number of at least 1 leaves the default
    const a::CacheServerClient waits = a::parse_cache_server_file("http://cache.example\nconnect-timeout 750\nrequest-timeout\t90000\nshader-timeout 500\npin 00\n");
    JAGE_CHECK(waits.url == "http://cache.example" && waits.shader_timeout_ms == 500 && waits.connect_timeout_ms == 750 && waits.request_timeout_ms == 90000 && waits.tls_pin == "00");
    for (const char* bad : {"0", "-5", "12x", "1.5", "99999999999", ""}) {
        const a::CacheServerClient kept = a::parse_cache_server_file(std::string("http://cache.example\nconnect-timeout ") + bad + "\nrequest-timeout " + bad + "\n");
        JAGE_CHECK(kept.url == "http://cache.example" && kept.connect_timeout_ms == 3000 && kept.request_timeout_ms == 30000);
    }
    // the server refuses a head or idle timeout under 1 instead of running with a wait that means something else per transport
    for (int bad : {0, -1}) {
        a::CacheServerConfig config;
        config.directory = pf::join(dir, "server");
        a::CacheServer refused;
        std::string error;
        a::CacheServerConfig head = config, idle = config;
        head.head_timeout_ms = bad;
        idle.idle_timeout_ms = bad;
        JAGE_CHECK(!refused.start(head, "127.0.0.1", 0, error) && error.find("at least 1") != std::string::npos);
        error.clear();
        JAGE_CHECK(!refused.start(idle, "127.0.0.1", 0, error) && error.find("at least 1") != std::string::npos);
    }
    JAGE_CHECK(had ? pf::set_env("JAGE_CACHE_SERVER", saved) : pf::unset_env("JAGE_CACHE_SERVER"));
    (void)pf::remove_directory(dir);
}

// A server that answers late is waited for by a client with a budget, and a client with a short budget leaves it alone.
JAGE_TEST(server_stall, a_late_server_is_waited_for_and_a_client_budget_is_honoured) {
    TempDir tp("stall");
    a::CacheServerConfig config;
    config.directory = p::join(tp.root, "cache");
    a::testing::RunningServer server;
    JAGE_CHECK(server.start(config, true));
    const jage::core::Sha256 key = jage::core::sha256("answered late");
    std::vector<std::uint8_t> out;
    // the first request of the server's life is sent while nothing accepts and is answered once the server runs
    std::atomic<int> status{-1};
    jage::test::Thread requester([&] { status.store(status_of("PUT", server.url() + "/d/" + key.hex(), bytes_of(10, 7), "")); });
    JAGE_CHECK(requester.started());
    // a client with a one second request budget finds the silent server unreachable and leaves it alone afterwards
    a::CacheServerClient brief = a::testing::patient({server.url(), "", ""});
    brief.request_timeout_ms = 1000;
    std::unique_ptr<a::DerivationCache> impatient;
    int made = 0;
    // 1 s with the budget wired, 30 s with the default; a miss measures a new cache that has not met the server yet
    jage::test::timing_bound("assets.server.stall impatient client gives up", jage::test::Bound::Below, 20000, "ms", [&] {
        impatient = std::make_unique<a::DerivationCache>(p::join(tp.root, "impatient" + std::to_string(++made)), brief);
        const std::int64_t begin = p::monotonic_ns();
        JAGE_CHECK(!impatient->read(key, out) && impatient->server_hits() == 0);
        return static_cast<double>((p::monotonic_ns() - begin) / 1000000);
    });
    server.release();
    requester.join();
    JAGE_CHECK(status.load() == 201);
    jage::test::timing_holds("assets.server.stall client stays away", "marked down for 30 s: it asks no more", [&] {
        const bool away = !impatient->read(key, out) && impatient->server_hits() == 0;
        return jage::test::TimingMeasure{away, away ? "no request" : "asked the server again"};
    });
    a::DerivationCache patient(p::join(tp.root, "patient"), a::testing::patient({server.url(), "", ""}));
    JAGE_CHECK(patient.read(key, out) && out == bytes_of(10, 7) && patient.server_hits() == 1);
}

// A TLS connection that never finishes its handshake, silent or trickling a ClientHello, is dropped after the idle timeout and holds nothing.
JAGE_TEST(server_handshake, a_tls_connection_that_never_finishes_its_handshake_is_dropped) {
    if (!p::tls_listener_available()) return;
    TempDir tp("handshake");
    a::CacheServerConfig config;
    config.directory = p::join(tp.root, "cache");
    JAGE_CHECK(p::read_file(p::join(fixtures(), "tls/localhost.p12"), config.tls_pkcs12));
    config.tls_password = "jage-test";
    config.idle_timeout_ms = 1000;
    if (!jage::test::tls_keys_storable(config.tls_pkcs12)) return;
    a::testing::RunningServer server;
    JAGE_CHECK(server.start(config) && server.server().secure());
    const std::uint16_t port = server.server().port();
    // 1 s with the idle timeout wired, 10 s with the default
    jage::test::timing_bound("assets.server.handshake silent connection dropped", jage::test::Bound::Below, 5000, "ms (the fastest of up to five)", [&] {
        return static_cast<double>(fastest_ms(5, 5000, [&] {
            p::TcpStream silent;
            JAGE_CHECK(silent.connect("127.0.0.1", port, a::testing::kNetworkBudgetMs));
            silent.set_timeout(20000);
            const std::int64_t start = p::monotonic_ns();
            std::uint8_t reply[16];
            const std::ptrdiff_t n = silent.recv_some(reply);
            JAGE_CHECK(n <= 0);  // closed or reset by the server
            if (n < 0) jage::test::hang_guard("assets.server.handshake the server's reset, not the client's own timeout", static_cast<double>(p::monotonic_ns() - start) / 1e6, 19000, "ms");
        }));
    });
    // a record header that announces 240 bytes, then one byte every 100 ms: the record never completes
    jage::test::timing_bound("assets.server.handshake trickling hello dropped", jage::test::Bound::Below, 5000, "ms (the fastest of up to five)", [&] {
        return static_cast<double>(fastest_ms(5, 5000, [&] {
            const std::uint8_t hello[] = {0x16, 0x03, 0x01, 0x00, 0xf0, 0x01, 0x00, 0x00, 0xec, 0x03, 0x03};
            const std::uint8_t filler = 0;
            p::TcpStream slow;
            JAGE_CHECK(slow.connect("127.0.0.1", port, a::testing::kNetworkBudgetMs));
            slow.set_timeout(100);
            JAGE_CHECK(slow.send_all(std::span<const std::uint8_t>(hello, sizeof hello)));
            const std::int64_t start = p::monotonic_ns();
            bool dropped = false;
            while (!dropped && p::monotonic_ns() - start < 20000000000LL) {
                std::uint8_t reply[16];
                dropped = !slow.send_all(std::span<const std::uint8_t>(&filler, 1)) || slow.recv_some(reply) == 0;
            }
            JAGE_CHECK(dropped);
        }));
    });
    h::Options trusting;
    trusting.tls_verify = false;
    trusting.timeout_ms = a::testing::kNetworkBudgetMs;
    h::Response res;
    bool served = false;  // the head of this request is bound by the 1 s idle timeout too, so a stalled host gets a few tries
    for (int attempt = 0; attempt < 5 && !served; ++attempt) served = h::request("GET", server.url() + "/health", {}, res, trusting) && res.status == 200;
    JAGE_CHECK(served);  // the dropped connections held no worker
}

// --open: anyone reads without a token, a write needs a write token, so a peer without one cannot plant a derivation for everybody.
JAGE_TEST(server_open, open_mode_reads_for_everyone_and_writes_only_with_a_write_token) {
    TempDir tp("open");
    const std::string writer = "writer-token-0123456789abcdef", reader = "reader-token-0123456789abcdef";
    a::CacheServerConfig config;
    config.directory = p::join(tp.root, "cache");
    config.open = true;
    config.tokens = {{writer, true}, {reader, false}};
    a::testing::RunningServer server;
    JAGE_CHECK(server.start(config));
    const std::string url = server.url(), object = url + "/d/" + key_of(1);
    h::Response res;
    JAGE_CHECK(status_of("PUT", object, bytes_of(10, 7), "") == 401);
    JAGE_CHECK(status_of("PUT", object, bytes_of(10, 7), "unknown-token-0123456789abcdef") == 401);
    JAGE_CHECK(status_of("PUT", object, bytes_of(10, 7), reader) == 403);
    JAGE_CHECK(status_of("GET", object, {}, "") == 404);
    JAGE_CHECK(status_of("PUT", object, bytes_of(10, 7), writer) == 201);
    JAGE_CHECK(status_of("GET", object, {}, "", &res) == 200 && res.body == bytes_of(10, 7));
    JAGE_CHECK(status_of("HEAD", object, {}, "", &res) == 200 && res.content_length == 10);
    JAGE_CHECK(status_of("GET", url + "/stats", {}, "") == 200);
    JAGE_CHECK(server.server().stats().puts == 1 && server.server().stats().denied == 3);
    server.stop();
    // without any write token an open server is read-only for everybody
    a::CacheServerConfig read_only;
    read_only.directory = p::join(tp.root, "cache");
    read_only.open = true;
    a::testing::RunningServer second;
    JAGE_CHECK(second.start(read_only));
    JAGE_CHECK(status_of("PUT", second.url() + "/d/" + key_of(2), bytes_of(4, 1), "") == 401);
    JAGE_CHECK(status_of("GET", second.url() + "/d/" + key_of(1), {}, "", &res) == 200 && res.body == bytes_of(10, 7));
    // a client without a token: its refused upload (64 MiB, which the server drops unread) leaves its reads on
    const a::CacheServerClient without = a::testing::patient({second.url(), "", ""});
    a::DerivationCache machine(p::join(tp.root, "machine"), without);
    std::vector<std::uint8_t> out;
    int derived = 0;
    JAGE_CHECK(machine.derive(jage::core::sha256("open client key"), [&](std::vector<std::uint8_t>& o) { ++derived; o = bytes_of(std::size_t{64} << 20, 9); return true; }, out) && derived == 1);
    JAGE_CHECK(machine.derive(jage::core::sha256("derivation 1"), [&](std::vector<std::uint8_t>& o) { ++derived; o = {0}; return true; }, out));
    JAGE_CHECK(derived == 1 && out == bytes_of(10, 7) && machine.server_hits() == 1 && second.server().stats().puts == 0);
}
