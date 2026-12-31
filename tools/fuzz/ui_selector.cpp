// The UI selectors: parse_selector on any text, then its specificity and its text; and the @media conditions: parse_media_condition on the same text.
#include <string>

#include "fuzz.hpp"
#include "jage/ui/stylesheet.hpp"

namespace {

int run(std::span<const std::uint8_t> input) {
    const std::string_view text = jage::fuzz::text_of(input);
    jage::ui::Selector selector;
    std::string error;
    if (jage::ui::parse_selector(text, selector, error)) {
        (void)selector.specificity();
        (void)selector.text();
    }
    jage::ui::MediaCondition condition;
    if (jage::ui::parse_media_condition(text, condition, error)) (void)jage::ui::media_matches(condition, jage::ui::MediaContext{});
    return 0;
}

std::vector<jage::fuzz::Bytes> seeds() {
    return {jage::fuzz::bytes_of("Panel > .big:hover"), jage::fuzz::bytes_of("#ok.primary"), jage::fuzz::bytes_of("(profile: handheld) and (min-width: 600), not (dir: rtl)")};
}

}  // namespace

JAGE_FUZZ_HARNESS(ui_selector, run, seeds);
