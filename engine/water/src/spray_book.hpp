// The pictures of flying water (manual 37, "Waterfalls"): 32 frames of a torn lump of water on its way up the picture, 32 of a cloud that boils and
// thins out, each lit from six sides. Computed, from no picture of anybody.
#pragma once
#include <cstdint>
#include <vector>

namespace jage::water::detail {
inline constexpr std::uint32_t kSprayCell = 128, kSprayColumns = 8;
inline constexpr std::uint32_t kSpraySide = kSprayCell * kSprayColumns;
struct SprayBook {
    std::vector<std::uint8_t> positive;  // RGBA8, kSpraySide a side: the light from the right, from above, from before it; how much it hides
    std::vector<std::uint8_t> negative;  // from the left, from below, from behind it; how much it hides
};
[[nodiscard]] SprayBook spray_book();
}  // namespace jage::water::detail
