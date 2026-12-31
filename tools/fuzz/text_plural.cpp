// The plural rules: PluralOperands::parse on any number text, the category selection of a language for it, and the keys of plural rows (#one, #=0, #ordinal:few).
#include "fuzz.hpp"
#include "jage/text/plural.hpp"

namespace {

int run(std::span<const std::uint8_t> input) {
    const std::string_view text = jage::fuzz::text_of(input);
    jage::text::PluralOperands operands;
    if (jage::text::PluralOperands::parse(text, operands))
        for (const char* language : {"en", "ru", "ar", "pl", "fr", "ja"}) {
            (void)jage::text::plural_select(language, operands);
            (void)jage::text::plural_select_ordinal(language, operands);
        }
    jage::text::PluralCategory category;
    (void)jage::text::plural_parse_key(text, category);
    std::int64_t value = 0;
    (void)jage::text::plural_forms_parse_exact(text, value);
    return 0;
}

std::vector<jage::fuzz::Bytes> seeds() { return {jage::fuzz::bytes_of("-12"), jage::fuzz::bytes_of("1.50"), jage::fuzz::bytes_of("1.2c3"), jage::fuzz::bytes_of("#=0"), jage::fuzz::bytes_of("#ordinal:few")}; }

}  // namespace

JAGE_FUZZ_HARNESS(text_plural, run, seeds);
