// The UI style values: parse_color (#rgb, rgb(), rgba(), names) and parse_length (px, %, auto) on any text.
#include "fuzz.hpp"
#include "jage/ui/style.hpp"

namespace {

int run(std::span<const std::uint8_t> input) {
    const std::string_view text = jage::fuzz::text_of(input);
    jage::ui::Color color;
    (void)jage::ui::parse_color(text, color);
    jage::ui::Length length;
    (void)jage::ui::parse_length(text, length);
    return 0;
}

std::vector<jage::fuzz::Bytes> seeds() {
    return {jage::fuzz::bytes_of("#3366cc"), jage::fuzz::bytes_of("rgba(10, 20, 30, 0.5)"), jage::fuzz::bytes_of("12.5px"), jage::fuzz::bytes_of("50%")};
}

}  // namespace

JAGE_FUZZ_HARNESS(ui_style_value, run, seeds);
