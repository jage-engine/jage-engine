#pragma once
#include <cstddef>
#include <cstdint>
#include <span>
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::platform {

// The application icon as one embedded PNG per size, written to icon/app_icon_data.cpp by `jage app-icon` from JAGE's mark.
struct AppIconImage {
    std::uint32_t size = 0;                // width and height in pixels
    std::span<const std::uint8_t> png;     // a complete PNG file
};

// 16, 32, 48, 64, 128, 256, 512 and 1024 pixels, ascending.
[[nodiscard]] std::span<const AppIconImage> app_icon_images() noexcept;

struct MacIconGrid {
    std::uint32_t inset, side, radius;
};

[[nodiscard]] constexpr MacIconGrid mac_icon_grid(std::uint32_t size) noexcept {
    const auto inset = (size * 100 + 512) / 1024;
    return {inset, size - 2 * inset, (size * 185 + 512) / 1024};
}

// The splash's engine logo as one embedded PNG per height, without a plate: JAGE's wordmark for dark surfaces, or its logo for light ones.
struct SplashLogoImage {
    std::uint32_t width = 0, height = 0;
    std::span<const std::uint8_t> png;     // a complete PNG file
    std::span<const std::uint8_t> strip;   // a PNG as wide: the rows from strip_row on without the letters' strip, under them the strip alone
    std::uint32_t strip_row = 0;
};
// The width of both drawings in their own units, in which the strip's places are given.
inline constexpr double kSplashLogoUnits = 5835.62;
// 64, 128, 256 and 512 pixels high, ascending.
[[nodiscard]] std::span<const SplashLogoImage> splash_logo_images(bool light) noexcept;

// Hands the icon to the operating system; false before `init()`, without a display, or where there is none.
bool apply_app_icon();

// Image representations in the icon the platform builds from `app_icon_images()`; 0 when it has none.
[[nodiscard]] std::size_t app_icon_representations() noexcept;

}  // namespace jage::platform

JAGE_FP_STRICT_END
