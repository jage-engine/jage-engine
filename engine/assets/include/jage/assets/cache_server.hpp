#pragma once
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "jage/assets/http.hpp"
#include "jage/assets/s3.hpp"

namespace jage::assets {

// One access token of the cache server: a reader token may GET and HEAD, a writer token also PUTs.
struct CacheToken {
    std::string token;
    bool write = true;
};
// A token file: one "<token> [ro|rw]" per line, '#' comments; 16+ characters, no spaces.
[[nodiscard]] bool parse_token_file(std::string_view text, std::vector<CacheToken>& out, std::string& error);
// --token-file: a token file of this user's alone (platform::read_key_material, at most 1 MiB), parsed; the error never holds a token.
[[nodiscard]] bool read_token_file(std::string_view path, std::vector<CacheToken>& out, std::string& error);
// A fresh random token (64 hex digits).
[[nodiscard]] std::string generate_cache_token();

struct CacheServerConfig {
    std::string directory;                      // the local content-addressed store
    std::string library;                        // library mode: a folder served read-only without a token at /library/
    std::uint64_t max_bytes = 0;                // size bound of the local store (least recently used entries go first); 0: unbounded
    std::vector<CacheToken> tokens;             // empty: no authentication, loopback only unless `open`
    std::vector<std::uint8_t> tls_pkcs12;       // a PKCS#12 bundle makes the server speak https (macOS and Windows)
    std::string tls_password;
    S3Config s3;                                // an endpoint makes the bucket the durable store; the local store caches in front of it
    bool open = false;                          // anyone who reaches the port reads without a token; a write still needs a write token
    int head_timeout_ms = 5000;                 // a request head that takes longer is dropped; at least 1
    int idle_timeout_ms = 10000;                // a connection that stays silent, or a TLS handshake that is not finished, this long is dropped; at least 1
    std::uint64_t max_body_bytes = std::uint64_t{1} << 30;
    unsigned workers = 0;                       // 0: the hardware threads, between 4 and 32
};
struct CacheServerStats {
    std::uint64_t hits = 0, misses = 0, puts = 0, evictions = 0, denied = 0, s3_reads = 0, s3_writes = 0;
    std::uint64_t entries = 0, bytes = 0;       // the local store now
};

// The cache server: GET, PUT and HEAD /d/<64 hex>, bearer tokens, a bounded store, S3 behind it.
class CacheServer {
public:
    CacheServer();
    ~CacheServer();
    CacheServer(const CacheServer&) = delete;
    CacheServer& operator=(const CacheServer&) = delete;
    [[nodiscard]] bool start(const CacheServerConfig& config, std::string_view bind_address, std::uint16_t port, std::string& error);
    [[nodiscard]] std::uint16_t port() const noexcept;
    [[nodiscard]] bool secure() const noexcept;
    // Accepts and answers until `stop` is set (blocks); `once` ends it after the first answered request.
    void serve(const std::atomic<bool>& stop, bool once = false);
    [[nodiscard]] CacheServerStats stats() const;
    // The answer to one request without a connection: the token check of the head, then the handler.
    void answer(const http::Request& request, http::Response& response);
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace jage::assets
