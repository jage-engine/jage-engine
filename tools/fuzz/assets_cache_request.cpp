// The cache server's answer to a request: the head parser, the bearer token check and the handler behind them (GET, PUT and HEAD /d/<hex>, /library/, /stats, /health) over a store with
// a size bound, so a write evicts. The input is a request, the head ending at the first empty line and the rest its body.
#include <algorithm>
#include <memory>
#include <string>

#include "fuzz.hpp"
#include "jage/assets/cache_server.hpp"
#include "jage/platform/file.hpp"

namespace {

using jage::fuzz::Bytes;
namespace http = jage::assets::http;

constexpr const char* kReader = "reader-token-0123456789";
constexpr const char* kWriter = "writer-token-0123456789";

jage::assets::CacheServer* server() {
    static const std::unique_ptr<jage::assets::CacheServer> instance = [] {
        auto s = std::make_unique<jage::assets::CacheServer>();
        const std::string root = jage::fuzz::scratch_directory("assets_cache_request");
        const std::string library = jage::platform::join(root, "library");
        (void)jage::platform::create_directories(library);
        const std::string index = "{\"entries\":[]}";
        (void)jage::platform::write_file(jage::platform::join(library, "index.json"), std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(index.data()), index.size()));
        jage::assets::CacheServerConfig config;
        config.directory = jage::platform::join(root, "store");
        config.library = library;
        config.max_bytes = 4096;
        config.tokens = {{kReader, false}, {kWriter, true}};
        std::string error;
        if (!s->start(config, "127.0.0.1", 0, error)) s.reset();
        return s;
    }();
    return instance.get();
}

int run(std::span<const std::uint8_t> input) {
    jage::assets::CacheServer* cache = server();
    if (cache == nullptr) return 0;
    static constexpr std::string_view kEnd = "\r\n\r\n";
    const std::string_view text = jage::fuzz::text_of(input);
    const std::size_t end = text.find(kEnd);
    http::Request request;
    std::uint64_t length = 0;
    if (http::parse_request_head(text.substr(0, end), request, length) != 0) return 0;
    if (end != std::string_view::npos) {
        const std::size_t body = std::min<std::uint64_t>(length, text.size() - end - kEnd.size());
        request.body.assign(input.begin() + static_cast<std::ptrdiff_t>(end + kEnd.size()), input.begin() + static_cast<std::ptrdiff_t>(end + kEnd.size() + body));
    }
    http::Response response;
    cache->answer(request, response);
    JAGE_FUZZ_REQUIRE(response.status >= 200 && response.status < 600);
    return 0;
}

std::vector<Bytes> seeds() {
    const std::string hex(64, 'a');
    const std::string body = "derivation bytes";
    const auto request = [](const std::string& method, const std::string& path, const std::string& token, const std::string& payload) {
        std::string head = method + " " + path + " HTTP/1.1\r\nHost: cache.example.test\r\n";
        if (!token.empty()) head += "Authorization: Bearer " + token + "\r\n";
        head += "Content-Length: " + std::to_string(payload.size()) + "\r\n\r\n" + payload;
        return jage::fuzz::bytes_of(head);
    };
    return {request("PUT", "/d/" + hex, kWriter, body), request("GET", "/d/" + hex, kReader, ""), request("HEAD", "/d/" + hex, kReader, ""), request("PUT", "/d/" + hex, kReader, body),
            request("GET", "/stats", kReader, ""), request("GET", "/health", "", ""), request("GET", "/library/index.json", "", ""), request("GET", "/library/..%2f..", "", ""),
            request("DELETE", "/d/" + hex, kWriter, "")};
}

}  // namespace

JAGE_FUZZ_HARNESS(assets_cache_request, run, seeds);
