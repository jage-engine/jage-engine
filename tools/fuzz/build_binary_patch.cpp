// The code patch reader: binary_patch rebuilds a game library from a fixed base and a diff, every copy and seek bounded.
#include <string>

#include "fuzz.hpp"
#include "jage/build/build.hpp"

namespace {

const jage::fuzz::Bytes& base() {
    static const jage::fuzz::Bytes b = [] {
        jage::fuzz::Bytes out(4096);
        std::uint32_t x = 2463534242u;
        for (std::uint8_t& v : out) {
            x ^= x << 13;
            x ^= x >> 17;
            x ^= x << 5;
            v = static_cast<std::uint8_t>(x >> 24);
        }
        return out;
    }();
    return b;
}

int run(std::span<const std::uint8_t> input) {
    std::vector<std::uint8_t> out;
    std::string error;
    (void)jage::build::binary_patch(base(), input, out, error);
    return 0;
}

std::vector<jage::fuzz::Bytes> seeds() {
    jage::fuzz::Bytes edited = base(), grown = base(), cut(base().begin(), base().begin() + 1000);
    for (std::size_t i = 100; i < 4000; i += 97) edited[i] = static_cast<std::uint8_t>(edited[i] + 1);
    grown.insert(grown.begin() + 2000, 300, 0x90);
    return {jage::build::binary_diff(base(), edited), jage::build::binary_diff(base(), grown), jage::build::binary_diff(base(), cut)};
}

}  // namespace

JAGE_FUZZ_HARNESS(build_binary_patch, run, seeds);
