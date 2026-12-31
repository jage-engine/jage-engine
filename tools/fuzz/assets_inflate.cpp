// The own inflate under PNG, EXR, FBX, packs and patches: a raw deflate stream and a zlib stream, each bounded as the callers bound it.
#include <string>

#include "fuzz.hpp"
#include "jage/assets/image.hpp"

namespace {

constexpr std::size_t kLimit = std::size_t{64} << 20;

int run(std::span<const std::uint8_t> input) {
    std::vector<std::uint8_t> out;
    std::string error;
    (void)jage::assets::inflate(input, out, error, kLimit);
    out.clear();
    (void)jage::assets::zlib_decompress(input, out, error, kLimit);
    return 0;
}

std::vector<jage::fuzz::Bytes> seeds() {
    std::vector<jage::fuzz::Bytes> out;
    jage::fuzz::Bytes text = jage::fuzz::bytes_of("the quick brown fox jumps over the lazy dog, the quick brown fox jumps over the lazy dog again");
    for (std::size_t i = 0; i < 600; ++i) text.push_back(static_cast<std::uint8_t>((i * 7) % 13));
    for (const jage::fuzz::Bytes& z : {jage::assets::zlib_deflate(text), jage::assets::zlib_store(text)}) {
        out.push_back(z);
        out.emplace_back(z.begin() + 2, z.end() - 4);  // the raw deflate stream inside the zlib frame
    }
    return out;
}

}  // namespace

JAGE_FUZZ_HARNESS(assets_inflate, run, seeds);
