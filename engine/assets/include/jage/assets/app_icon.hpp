#pragma once
#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/assets/image.hpp"

namespace jage::assets {

// Sizes in pixels of the app icon, all drawn from the one flat mark (brand/jage-logo-mark-flat.svg).
inline constexpr std::array<std::uint32_t, 8> kAppIconSizes = {16, 32, 48, 64, 128, 256, 512, 1024};
// Heights in pixels of the splash's engine logo: the wordmark for dark surfaces and the logo for light ones, without their plates.
inline constexpr std::array<std::uint32_t, 4> kSplashLogoHeights = {64, 128, 256, 512};

struct IconPng {
    std::uint32_t size = 0;             // width and height in pixels
    std::vector<std::uint8_t> png;      // a complete PNG file, RGBA8
};

struct SplashLogoPng {
    bool light = false;                 // the logo for light surfaces (DarkOnLight), else the wordmark for dark ones
    bool strip = false;                 // the strip through the letters that the start moves, else the whole logo
    std::uint32_t logo_height = 0;      // the entry of `kSplashLogoHeights` it belongs to
    std::uint32_t strip_row = 0;        // a strip: the logo's pixel row its first row lies on
    std::uint32_t width = 0, height = 0;
    std::vector<std::uint8_t> png;      // a complete PNG file, RGBA8
};

// Renders the icon set from the mark: one entry per `kAppIconSizes`, in that order. `images` receives the pixels.
[[nodiscard]] bool render_app_icon(std::string_view mark_svg, std::vector<IconPng>& pngs, std::vector<Image>& images, std::string& error);
// The SVG text without its `<rect id="background" .../>` element: the brand files' plate, left out where a logo stands on its own.
[[nodiscard]] std::string without_background(std::string_view svg);
// The drawing in two: everything but the letters (its element `wordmark`), and the letters alone.
[[nodiscard]] bool split_letters(std::string_view svg, std::string& rest, std::string& letters, std::string& error);
// Renders the splash logos without their plates: the dark wordmark, then the light logo, each at `kSplashLogoHeights` and as wide as
// `platform::kSplashLogoUnits`, every one followed by its strip: the rows the strip covers without its letters, and under them those letters alone.
[[nodiscard]] bool render_splash_logos(std::string_view dark_svg, std::string_view light_svg, std::vector<SplashLogoPng>& pngs, std::vector<Image>& images, std::string& error);

// Apple icon image (.icns); needs the sizes 16, 32, 64, 128, 256, 512 and 1024 in `pngs`, else returns empty.
[[nodiscard]] std::vector<std::uint8_t> build_icns(const std::vector<IconPng>& pngs);
// Windows icon (.ico) with PNG frames; takes the entries up to 256 pixels, ascending.
[[nodiscard]] std::vector<std::uint8_t> build_ico(const std::vector<IconPng>& pngs);
// The C++ translation unit that embeds the PNG sets (jage/platform/app_icon.hpp, `app_icon_images`, `splash_logo_images`).
[[nodiscard]] std::string build_app_icon_source(const std::vector<IconPng>& pngs, const std::vector<SplashLogoPng>& logos);
// Every generated file as (path relative to the icon directory, bytes): png/jage-<size>.png, png/splash-dark-<height>.png,
// png/splash-light-<height>.png, each with its png/splash-<dark|light>-<height>-strip.png, jage.icns, jage.ico, app_icon_data.cpp.
[[nodiscard]] bool build_app_icon_files(const std::vector<IconPng>& pngs, const std::vector<SplashLogoPng>& logos, std::vector<std::pair<std::string, std::vector<std::uint8_t>>>& files, std::string& error);
// The sources `jage app-icon` reads under the icon directory.
inline constexpr const char* kAppIconMarkSource = "brand/jage-logo-mark-flat.svg";
inline constexpr const char* kSplashDarkSource = "brand/jage-wordmark-flat-dark.svg";
inline constexpr const char* kSplashLightSource = "brand/jage-logo-flat-light.svg";

struct IcnsEntry { std::string type; std::vector<std::uint8_t> data; };
struct IcoEntry { std::uint32_t width = 0, height = 0; std::uint16_t planes = 0, bit_count = 0; std::uint32_t offset = 0; std::vector<std::uint8_t> data; };
[[nodiscard]] bool read_icns(std::span<const std::uint8_t> bytes, std::vector<IcnsEntry>& out, std::string& error);
[[nodiscard]] bool read_ico(std::span<const std::uint8_t> bytes, std::vector<IcoEntry>& out, std::string& error);
// An ic04 / ic05 payload ("ARGB" plus four run-length channels) to RGBA8 pixels of size x size.
[[nodiscard]] bool decode_icns_argb(std::span<const std::uint8_t> data, std::uint32_t size, Image& out, std::string& error);

}  // namespace jage::assets
