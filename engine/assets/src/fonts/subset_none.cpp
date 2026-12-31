#include "jage/assets/font_subset.hpp"

namespace jage::assets {

bool font_subsetter_available() noexcept { return false; }

std::string_view font_subsetter_version() noexcept { return "none"; }

bool subset_font(std::span<const std::uint8_t>, std::span<const std::uint32_t>, std::vector<std::uint8_t>& out, std::string& error) {
    out.clear();
    error = "font subsetting is available in the jage build tool only";
    return false;
}

}  // namespace jage::assets
