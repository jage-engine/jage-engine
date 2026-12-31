// The UTF-8 reader under every text the engine shapes: utf8_decode on any bytes, and what it decoded encodes to valid UTF-8 that decodes to the same code points.
#include <string>

#include "fuzz.hpp"
#include "jage/text/unicode.hpp"

namespace {

int run(std::span<const std::uint8_t> input) {
    std::vector<char32_t> points;
    jage::text::utf8_decode(jage::fuzz::text_of(input), points);
    std::vector<char32_t> again;
    jage::text::utf8_decode(jage::text::utf8_encode(points), again);
    return again == points ? 0 : 1;
}

std::vector<jage::fuzz::Bytes> seeds() { return {jage::fuzz::bytes_of("h\xc3\xa9llo \xe2\x82\xac \xf0\x9f\x98\x80"), jage::fuzz::bytes_of("\xed\xa0\x80\xff\xc0\x80")}; }

}  // namespace

JAGE_FUZZ_HARNESS(text_utf8, run, seeds);
