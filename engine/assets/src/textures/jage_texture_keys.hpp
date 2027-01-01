#pragma once
#include <cmath>
#include <cstdint>
#include <string_view>

#include "jage/core/json.hpp"

namespace jage::assets::texture_keys {

// The parser's field names also define the editable manifest keys.
#define JAGE_TEXTURE_FIELDS(X) \
    X(role) X(srgb) X(cube_mapping) X(alpha_source) X(alpha_map) X(normal_green) X(max_size) X(compression) X(platforms) \
    X(filter_mode) X(aniso_level) X(mip_bias) X(wrap_u) X(wrap_v) X(wrap_w) \
    X(mipmaps) X(mip_preserve_coverage) X(alpha_cutoff) X(coverage_channel) X(mip_border) X(mip_fade) \
    X(mip_fade_start) X(mip_fade_end) X(mip_renormalize) X(alpha_is_transparency) X(mip_pixels) \
    X(sprite_mode) X(pixels_per_unit) X(sprites) X(pivot) X(border) X(alpha_dilate)

#define JAGE_FIELD_NAME(key) inline constexpr char key[] = #key;
JAGE_TEXTURE_FIELDS(JAGE_FIELD_NAME)
#undef JAGE_FIELD_NAME

#define JAGE_FIELD_ENTRY(key) key,
inline constexpr std::string_view fields[] = {JAGE_TEXTURE_FIELDS(JAGE_FIELD_ENTRY)};
#undef JAGE_FIELD_ENTRY
#undef JAGE_TEXTURE_FIELDS

inline bool whole_number(const core::json::Value& v, std::uint32_t maximum, std::uint32_t& result) {
    if (!v.is_number()) return false;
    const auto d = v.as_double();
    if (!(d >= 0.0 && d <= maximum) || d != std::floor(d)) return false;
    result = static_cast<std::uint32_t>(d);
    return true;
}

}  // namespace jage::assets::texture_keys
