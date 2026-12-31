// A project's cache-server.txt: parse_cache_server_file on any text returns the URL, the pinned certificate, the two waits and the fingerprint form.
#include <string>

#include "fuzz.hpp"
#include "jage/assets/assets.hpp"

namespace {

int run(std::span<const std::uint8_t> input) {
    (void)jage::assets::parse_cache_server_file(jage::fuzz::text_of(input));
    (void)jage::assets::normalize_fingerprint(jage::fuzz::text_of(input));
    return 0;
}

std::vector<jage::fuzz::Bytes> seeds() {
    return {jage::fuzz::bytes_of("# the studio's server\nhttps://cache.example.test:7447\npin AA:BB:CC:DD:EE:FF:00:11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF:00:11:22:33:44:55:66:77:88:99\n"),
            jage::fuzz::bytes_of("http://cache.lan:7447\nconnect-timeout 750\nrequest-timeout\t90000\nconnect-timeout 0\nrequest-timeout 99999999999\n")};
}

}  // namespace

JAGE_FUZZ_HARNESS(assets_cache_server_file, run, seeds);
