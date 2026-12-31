// The SVG reader with its CSS and filters: parse_svg, then rasterize_vector at 48 x 48, where paints, masks and filters run.
#include <string>

#include "fuzz.hpp"
#include "jage/assets/vector.hpp"

namespace {

int run(std::span<const std::uint8_t> input) {
    jage::assets::VectorDocument doc;
    std::string error;
    if (!jage::assets::parse_svg(jage::fuzz::text_of(input), doc, error)) return 0;
    (void)jage::assets::rasterize_vector(doc, 48, 48);
    return 0;
}

}  // namespace

JAGE_FUZZ_HARNESS(assets_svg, run, nullptr);
