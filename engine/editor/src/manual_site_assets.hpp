#pragma once
#include <string_view>

// The portal's stylesheet and scripts (manual 14, "The documentation portal"): no font, script or image from the network.
namespace jage::editor::manual_site {

// Runs in each page's head before the first paint: the theme a person chose earlier.
inline constexpr std::string_view kThemeScript = "try{var t=localStorage.getItem(\"jage-theme\");if(t)document.documentElement.setAttribute(\"data-theme\",t)}catch(e){}";

// manual.css: the editor's dark colours first, the light theme after its media query.
[[nodiscard]] std::string_view stylesheet() noexcept;
// site.js: the search over search-index.js, copy buttons, the theme switch, the menu and the "On this page" highlight.
[[nodiscard]] std::string_view site_script() noexcept;

}  // namespace jage::editor::manual_site
