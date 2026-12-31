// The base64 reader of the persistence service's answers: base64_decode on any text, and what it decodes encodes back to a text that decodes alike.
#include <string>

#include "fuzz.hpp"
#include "jage/core/base64.hpp"

namespace {

int run(std::span<const std::uint8_t> input) {
    std::vector<std::uint8_t> bytes;
    if (!jage::core::base64_decode(jage::fuzz::text_of(input), bytes)) return 0;
    std::vector<std::uint8_t> again;
    return jage::core::base64_decode(jage::core::base64_encode(bytes), again) && again == bytes ? 0 : 1;
}

std::vector<jage::fuzz::Bytes> seeds() { return {jage::fuzz::bytes_of("aGVsbG8gd29ybGQ="), jage::fuzz::bytes_of("AAECAwQFBgc"), jage::fuzz::bytes_of("====")}; }

}  // namespace

JAGE_FUZZ_HARNESS(persist_base64, run, seeds);
