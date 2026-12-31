// The pack reader of shipped builds: Pack::open_bytes checks the table and its chunk hashes, then every package is read (its chunks checked, decrypted with the harness's key, inflated, hashed) and every chunk checked.
#include <string>

#include "fuzz.hpp"
#include "jage/build/pack.hpp"
#include "jage/core/sha256.hpp"

namespace {

constexpr jage::build::PackKey kKey = {7, 7, 7, 7, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28};

int run(std::span<const std::uint8_t> input) {
    jage::build::Pack pack;
    std::string error;
    if (!pack.open_bytes(input, error)) return 0;
    std::size_t budget = 64;
    for (const jage::build::PackEntry& e : pack.entries()) {
        if (budget-- == 0) break;
        (void)pack.find(e.hash);
        std::vector<std::uint8_t> plain;
        (void)pack.read(e, e.encrypted ? &kKey : nullptr, plain, error);
    }
    for (std::size_t i = 0; i < pack.chunk_count() && i < 64; ++i) {
        std::uint64_t hashed = 0;
        (void)pack.verify_chunk(i, hashed, error);
    }
    return 0;
}

std::vector<jage::fuzz::Bytes> seeds() {
    const jage::fuzz::Bytes a = jage::fuzz::bytes_of("a small package"), b(5000, 0x5a), c = jage::fuzz::bytes_of("sealed package bytes");
    std::vector<jage::build::PackageInput> plain = {{jage::core::sha256(a), a, jage::build::Compression::None, nullptr},
                                                    {jage::core::sha256(b), b, jage::build::Compression::Deflate, nullptr}};
    std::vector<jage::build::PackageInput> sealed = {{jage::core::sha256(c), c, jage::build::Compression::Deflate, nullptr}};
    std::vector<jage::build::PackEntry> entries;
    return {jage::build::write_pack(plain, 4096, nullptr, entries), jage::build::write_pack(sealed, 4096, &kKey, entries)};
}

}  // namespace

JAGE_FUZZ_HARNESS(build_pack, run, seeds);
