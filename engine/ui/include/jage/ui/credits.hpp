#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/ui/document.hpp"
#include "jage/ui/painter.hpp"

// The <Credits> element: the game's title, its people and the line "Made with JAGE Engine" with the logo (manual 13, "Credits").
namespace jage::ui {

inline constexpr std::string_view kCreditsFile = "asset:ui/credits.json";
inline constexpr std::string_view kEngineLine = "Made with JAGE Engine";

struct CreditsText { std::string text, term; };  // as written, or a localization term
struct CreditsRole { CreditsText role; std::vector<std::string> names; };
struct CreditsSection { CreditsText title; std::vector<CreditsRole> roles; std::vector<std::string> names; };
struct CreditsFile { std::string title; std::vector<CreditsSection> sections; };

[[nodiscard]] bool read_credits(std::string_view json, CreditsFile& out, std::string& error);
// The sentences the licences of a notices file want inside the running game (cmake/JageThirdParty.cmake, ON_SCREEN).
[[nodiscard]] std::vector<std::string> on_screen_lines(std::string_view notices);
// Fills one <Credits>; what is wrong with its file goes into `problem`.
void fill_credits(Element& credits, const FileResolver& resolver, std::string& problem);

// A number a sheet gives as a variable, such as --jage-credits-speed; 0 without it.
[[nodiscard]] float style_number(const Element& e, std::string_view variable);

// jage:logo is the embedded engine logo for the element's ink: the version for dark surfaces under a light one, else the one for light surfaces.
inline constexpr std::string_view kEngineLogo = "jage:logo";
// An Image's source until its src is set again: its src, with jage:logo as jage:logo-dark or jage:logo-light.
[[nodiscard]] std::string_view image_source(const Element& image JAGE_LIFETIMEBOUND);
// The embedded PNG of jage:logo-dark or jage:logo-light and its size; false for another source.
[[nodiscard]] bool engine_logo_png(std::string_view source, std::span<const std::uint8_t>& png, std::uint32_t& width, std::uint32_t& height);

}  // namespace jage::ui
