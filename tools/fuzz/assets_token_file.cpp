// The cache server's token file: parse_token_file on any text returns the tokens with their rights or the reason.
#include <string>

#include "fuzz.hpp"
#include "jage/assets/cache_server.hpp"

namespace {

int run(std::span<const std::uint8_t> input) {
    std::vector<jage::assets::CacheToken> tokens;
    std::string error;
    (void)jage::assets::parse_token_file(jage::fuzz::text_of(input), tokens, error);
    return 0;
}

std::vector<jage::fuzz::Bytes> seeds() {
    return {jage::fuzz::bytes_of("# readers and writers\nabcdef0123456789abcdef0123456789 ro\n0123456789abcdef0123456789abcdef rw\n0123456789abcdef0123456789abcdef9\n")};
}

}  // namespace

JAGE_FUZZ_HARNESS(assets_token_file, run, seeds);
