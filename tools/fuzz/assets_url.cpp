// The URLs of the HTTP client: parse_url on any text, then the loopback test and the Host header of what it returned.
#include <string>

#include "fuzz.hpp"
#include "jage/assets/http.hpp"

namespace {

int run(std::span<const std::uint8_t> input) {
    jage::assets::http::Url url;
    if (!jage::assets::http::parse_url(jage::fuzz::text_of(input), url)) return 0;
    (void)jage::assets::http::is_loopback_host(url.host);
    (void)jage::assets::http::host_header(url);
    return 0;
}

std::vector<jage::fuzz::Bytes> seeds() {
    return {jage::fuzz::bytes_of("http://127.0.0.1:7447/d/ab"), jage::fuzz::bytes_of("https://cache.example.test/library/index.json?x=1"), jage::fuzz::bytes_of("http://[::1]:80/")};
}

}  // namespace

JAGE_FUZZ_HARNESS(assets_url, run, seeds);
