// AWS Signature Version 4 and the GET, HEAD and PUT the cache server needs.
#include "jage/assets/s3.hpp"

#include <algorithm>
#include <cstdio>

#include "jage/assets/http.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/sha256.hpp"
#include "jage/platform/time.hpp"

namespace jage::assets {
namespace {

std::string hex_of(const core::Sha256& h) { return h.hex(); }

std::span<const std::uint8_t> bytes_of(std::string_view s) { return std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(s.data()), s.size()); }

}  // namespace

std::string aws_uri_encode(std::string_view text, bool encode_slash) {
    static constexpr char digits[] = "0123456789ABCDEF";
    std::string out;
    for (const char ch : text) {
        const unsigned char c = static_cast<unsigned char>(ch);
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~' || (c == '/' && !encode_slash)) out += ch;
        else { out += '%'; out += digits[c >> 4]; out += digits[c & 15]; }
    }
    return out;
}

std::string amz_date_of(std::int64_t wall_ns) {
    std::int64_t secs = wall_ns / 1000000000LL;
    std::int64_t days = secs / 86400;
    std::int64_t rem = secs % 86400;
    if (rem < 0) { rem += 86400; --days; }
    // days since 1970-01-01 to a civil date (Howard Hinnant's algorithm)
    days += 719468;
    const std::int64_t era = (days >= 0 ? days : days - 146096) / 146097;
    const std::int64_t doe = days - era * 146097;
    const std::int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const std::int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const std::int64_t mp = (5 * doy + 2) / 153;
    const std::int64_t d = doy - (153 * mp + 2) / 5 + 1;
    const std::int64_t m = mp < 10 ? mp + 3 : mp - 9;
    const std::int64_t y = yoe + era * 400 + (m <= 2 ? 1 : 0);
    char buf[32];
    std::snprintf(buf, sizeof buf, "%04d%02d%02dT%02d%02d%02dZ", static_cast<int>(y), static_cast<int>(m), static_cast<int>(d), static_cast<int>(rem / 3600), static_cast<int>(rem % 3600 / 60), static_cast<int>(rem % 60));
    return buf;
}

SigV4Result sigv4_sign(const SigV4Request& r) {
    std::vector<std::pair<std::string, std::string>> headers = r.headers;
    headers.emplace_back("host", r.host);
    headers.emplace_back("x-amz-content-sha256", r.payload_sha256);
    headers.emplace_back("x-amz-date", r.amz_date);
    if (!r.session_token.empty()) headers.emplace_back("x-amz-security-token", r.session_token);
    std::sort(headers.begin(), headers.end());
    std::string canonical_headers, signed_headers;
    for (const auto& [name, value] : headers) {
        canonical_headers += name + ":" + value + "\n";
        signed_headers += (signed_headers.empty() ? "" : ";") + name;
    }
    SigV4Result out;
    out.canonical_request = r.method + "\n" + r.path + "\n" + r.query + "\n" + canonical_headers + "\n" + signed_headers + "\n" + r.payload_sha256;
    const std::string date = r.amz_date.substr(0, 8);
    const std::string scope = date + "/" + r.region + "/" + r.service + "/aws4_request";
    out.string_to_sign = "AWS4-HMAC-SHA256\n" + r.amz_date + "\n" + scope + "\n" + hex_of(core::sha256(out.canonical_request));
    core::Sha256 key = core::hmac_sha256("AWS4" + r.secret_key, date);
    key = core::hmac_sha256(std::span<const std::uint8_t>(key.bytes.data(), 32), bytes_of(r.region));
    key = core::hmac_sha256(std::span<const std::uint8_t>(key.bytes.data(), 32), bytes_of(r.service));
    key = core::hmac_sha256(std::span<const std::uint8_t>(key.bytes.data(), 32), bytes_of("aws4_request"));
    out.signature = hex_of(core::hmac_sha256(std::span<const std::uint8_t>(key.bytes.data(), 32), bytes_of(out.string_to_sign)));
    out.authorization = "AWS4-HMAC-SHA256 Credential=" + r.access_key + "/" + scope + ", SignedHeaders=" + signed_headers + ", Signature=" + out.signature;
    return out;
}

int S3Store::send(std::string_view method, std::string_view key, std::span<const std::uint8_t> body, std::vector<std::uint8_t>* out, std::uint64_t* length) {
    http::Url endpoint;
    if (!http::parse_url(config_.endpoint, endpoint)) return 0;
    std::string object = config_.prefix + std::string(key);
    std::string path, host = http::host_header(endpoint);
    if (config_.path_style) path = "/" + aws_uri_encode(config_.bucket, true) + "/" + aws_uri_encode(object, false);
    else { path = "/" + aws_uri_encode(object, false); host = config_.bucket + "." + host; }
    const std::string url = std::string(endpoint.secure ? "https://" : "http://") + host + path;
    int status = 0;
    for (int attempt = 0; attempt < 3; ++attempt) {
        if (attempt > 0) platform::sleep_ns(static_cast<std::int64_t>(attempt) * 250000000LL);
        SigV4Request sig;
        sig.method = std::string(method);
        sig.path = path;
        sig.host = host;
        sig.payload_sha256 = hex_of(core::sha256(body));
        sig.region = config_.region;
        sig.access_key = config_.access_key;
        sig.secret_key = config_.secret_key;
        sig.session_token = config_.session_token;
        sig.amz_date = amz_date_of(platform::wall_ns());
        const SigV4Result signed_request = sigv4_sign(sig);
        http::Options options;
        options.timeout_ms = 60000;
        options.tls_pin = config_.tls_pin;
        options.headers = {{"x-amz-date", sig.amz_date}, {"x-amz-content-sha256", sig.payload_sha256}, {"authorization", signed_request.authorization}};
        if (!config_.session_token.empty()) options.headers.push_back({"x-amz-security-token", config_.session_token});
        http::Response res;
        if (!http::request(method, url, body, res, options)) { status = 0; continue; }
        status = res.status;
        if (status >= 500) continue;
        if (out != nullptr && status == 200) *out = std::move(res.body);
        if (length != nullptr) *length = res.content_length;
        return status;
    }
    core::emit(core::Severity::Warning, "assets", "s3: " + std::string(method) + " " + std::string(key) + " failed (status " + std::to_string(status) + ")" + http::https_lack(url, status, config_.tls_pin));
    return status;
}

S3Store::Result S3Store::get(std::string_view key, std::vector<std::uint8_t>& out) {
    const int status = send("GET", key, {}, &out, nullptr);
    return status == 200 ? Result::Ok : status == 404 ? Result::NotFound : Result::Error;
}
S3Store::Result S3Store::head(std::string_view key, std::uint64_t& size) {
    const int status = send("HEAD", key, {}, nullptr, &size);
    return status == 200 ? Result::Ok : status == 404 ? Result::NotFound : Result::Error;
}
bool S3Store::put(std::string_view key, std::span<const std::uint8_t> bytes) {
    const int status = send("PUT", key, bytes, nullptr, nullptr);
    return status == 200 || status == 201 || status == 204;
}

}  // namespace jage::assets
