// The HTTP/1.1 parsers of the cache server and the client: the request head, the response head and a chunked body with its trailers.
#include <string>

#include "fuzz.hpp"
#include "jage/assets/http.hpp"

namespace {

int run(std::span<const std::uint8_t> input) {
    namespace h = jage::assets::http;
    const std::string_view text = jage::fuzz::text_of(input);
    h::Request request;
    std::uint64_t length = 0;
    (void)h::parse_request_head(text, request, length);
    (void)request.header("authorization");
    h::Response response;
    bool has_length = false;
    (void)h::parse_response_head(text, response, has_length);
    std::vector<std::uint8_t> body;
    std::size_t consumed = 0;
    (void)h::decode_chunked(input, body, std::uint64_t{1} << 20, consumed);
    return 0;
}

std::vector<jage::fuzz::Bytes> seeds() {
    return {jage::fuzz::bytes_of("PUT /d/0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef HTTP/1.1\r\nHost: cache:7447\r\nAuthorization: Bearer abcdefghijklmnop\r\nContent-Length: 4\r\nExpect: 100-continue"),
            jage::fuzz::bytes_of("GET /library/index.json HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close"),
            jage::fuzz::bytes_of("HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\nContent-Length: 12\r\nConnection: close"),
            jage::fuzz::bytes_of("HTTP/1.1 401 Unauthorized\r\nWWW-Authenticate: Bearer realm=\"jage-cache\"\r\nTransfer-Encoding: chunked"),
            jage::fuzz::bytes_of("4;ext=1\r\nWiki\r\n5\r\npedia\r\nE\r\n in\r\n\r\nchunks.\r\n0\r\nTrailer: t\r\n\r\n")};
}

}  // namespace

JAGE_FUZZ_HARNESS(assets_http, run, seeds);
