#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/core/lifetime.hpp"

namespace jage::assets {

// An S3-compatible bucket as the durable store behind the cache server, signed with AWS SigV4.
struct S3Config {
    std::string endpoint;      // http://host[:port] or https://host[:port]
    std::string bucket;
    std::string region = "us-east-1";
    std::string prefix;        // prepended to every key
    std::string access_key, secret_key, session_token;
    bool path_style = true;    // endpoint/bucket/key; false: bucket.host/key (virtual-hosted style)
    std::string tls_pin;       // lowercase hex SHA-256 of the endpoint's certificate; empty: the system trust store decides
    [[nodiscard]] bool configured() const noexcept { return !endpoint.empty() && !bucket.empty(); }
};

struct SigV4Request {
    std::string method;
    std::string path;                                   // as sent: absolute, every segment percent-encoded once
    std::string query;                                  // canonical form (sorted, percent-encoded); empty for none
    std::string host;                                   // the Host header value
    std::vector<std::pair<std::string, std::string>> headers;  // further headers to sign, lowercase names
    std::string payload_sha256;                         // lowercase hex of the body
    std::string region, service = "s3";
    std::string access_key, secret_key, session_token;
    std::string amz_date;                               // YYYYMMDDTHHMMSSZ
};
struct SigV4Result {
    std::string authorization;
    std::string canonical_request, string_to_sign, signature;
};
// The signature over host, x-amz-content-sha256, x-amz-date, the token header and `headers`.
[[nodiscard]] SigV4Result sigv4_sign(const SigV4Request& request);
// Percent-encoding of AWS (unreserved A-Z a-z 0-9 - _ . ~ stay); `encode_slash` false keeps path separators.
[[nodiscard]] std::string aws_uri_encode(std::string_view text, bool encode_slash);
// "YYYYMMDDTHHMMSSZ" of a wall time in nanoseconds since the Unix epoch.
[[nodiscard]] std::string amz_date_of(std::int64_t wall_ns);

class S3Store {
public:
    explicit S3Store(S3Config config) : config_(std::move(config)) {}
    enum class Result : std::uint8_t { Ok, NotFound, Error };
    [[nodiscard]] Result get(std::string_view key, std::vector<std::uint8_t>& out);
    [[nodiscard]] Result head(std::string_view key, std::uint64_t& size);
    [[nodiscard]] bool put(std::string_view key, std::span<const std::uint8_t> bytes);
    [[nodiscard]] const S3Config& config() const noexcept JAGE_LIFETIMEBOUND { return config_; }
private:
    // One signed request with a retry on connection errors and 5xx answers; returns the status or 0.
    int send(std::string_view method, std::string_view key, std::span<const std::uint8_t> body, std::vector<std::uint8_t>* out, std::uint64_t* length);
    S3Config config_;
};

}  // namespace jage::assets
