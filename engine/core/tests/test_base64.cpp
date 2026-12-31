#include <string>
#include <string_view>
#include <vector>

#include "jage/core/base64.hpp"
#include "jage/test/test.hpp"

namespace core = jage::core;

namespace {

std::vector<std::uint8_t> bytes_of(std::string_view s) { return {s.begin(), s.end()}; }

}  // namespace

JAGE_TEST(base64, the_rfc_4648_vectors_encode_and_decode) {
    struct Row { std::string_view plain, text; };
    for (const Row& r : {Row{"", ""}, Row{"f", "Zg=="}, Row{"fo", "Zm8="}, Row{"foo", "Zm9v"}, Row{"foob", "Zm9vYg=="}, Row{"fooba", "Zm9vYmE="}, Row{"foobar", "Zm9vYmFy"}}) {
        const std::vector<std::uint8_t> plain = bytes_of(r.plain);
        jage::test::check(core::base64_encode(plain) == r.text, "encodes to " + std::string(r.text));
        std::vector<std::uint8_t> out;
        jage::test::check(core::base64_decode(r.text, out) && out == plain, "decodes " + std::string(r.text));
    }
}

JAGE_TEST(base64, the_reader_takes_the_url_safe_alphabet_and_line_ends_and_refuses_other_characters) {
    const std::vector<std::uint8_t> bytes{0xfb, 0xef, 0xff};
    JAGE_CHECK(core::base64_encode(bytes) == "++//");
    std::vector<std::uint8_t> out;
    JAGE_CHECK(core::base64_decode("--__", out) && out == bytes);
    JAGE_CHECK(core::base64_decode("Zg", out) && out == bytes_of("f"));
    JAGE_CHECK(core::base64_decode("Zm9v\r\nYmFy", out) && out == bytes_of("foobar"));
    JAGE_CHECK(!core::base64_decode("Zm9v YmFy", out));
    JAGE_CHECK(!core::base64_decode("Zm9*", out));
}
