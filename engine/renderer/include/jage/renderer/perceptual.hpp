#pragma once
#include <cstdint>
#include <span>

// Perceptual comparison of two pictures (manual 15): mean SSIM of the luma (Wang et al., IEEE TIP 13(4), 2004) and CIEDE2000 (Sharma et al., Color Res. Appl. 30(1), 2005).
namespace jage::renderer {

struct Lab { double l = 0, a = 0, b = 0; };

[[nodiscard]] Lab srgb8_to_lab(std::uint8_t r, std::uint8_t g, std::uint8_t b) noexcept;
[[nodiscard]] double delta_e_2000(const Lab& x, const Lab& y) noexcept;
[[nodiscard]] double delta_e_2000_srgb8(std::span<const std::uint8_t, 3> x, std::span<const std::uint8_t, 3> y) noexcept;

// a pixel above this delta E 2000 (twice the one-unit just-noticeable difference) counts as visibly different
inline constexpr double kVisibleDeltaE = 2.0;

struct PerceptualDifference {
    double mssim = 0;         // 1 for equal images
    double delta_e_mean = 0;
    double delta_e_max = 0;
    double delta_e_over = 0;  // share of the pixels above kVisibleDeltaE
};

// two RGBA8 images, top row first, alpha ignored; a size mismatch or an image under 11 x 11 reports the worst values
[[nodiscard]] PerceptualDifference perceptual_difference(std::span<const std::uint8_t> a, std::span<const std::uint8_t> b, std::uint32_t width, std::uint32_t height);

}  // namespace jage::renderer
