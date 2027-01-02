#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "jage/ui/document.hpp"
#include "jage/ui/style.hpp"

// The native readers of the UI's asset formats (manual 13, "Panel scale"): C# and the scene's documents read through them.
namespace jage::ui {

[[nodiscard]] std::string style_src_path(std::string_view folder, std::string_view src);

// The fields of a jage-panel-settings file; absent keys keep these defaults, which are C#'s PanelSettings defaults.
struct PanelSettingsFile {
    struct Font {
        std::string family, path, id;
        std::string label;  // what a warning names: the path, else the id, else the family, else the entry's text
    };
    std::string name;  // empty: the caller names it by the file
    PanelScaling scaling{PanelScaleMode::ConstantPixelSize, PanelScreenMatchMode::MatchWidthOrHeight, 1920, 1080, 0, 1};
    std::int32_t sort_order = 0;
    bool clear = false;
    Color clear_color = Color::transparent();
    std::uint64_t target_texture = 0;  // a render texture's id; 0: the screen
    std::string theme;                 // a jage-ui-theme asset's id text
    std::vector<Font> fonts;
};

struct UiThemeSounds {
    std::string focus;
    std::string press;
    std::string confirm;
    std::string cancel;
    std::string bus;
    [[nodiscard]] bool empty() const noexcept { return focus.empty() && press.empty() && confirm.empty() && cancel.empty() && bus.empty(); }
    bool operator==(const UiThemeSounds&) const = default;
};

struct UiThemeFile {
    std::vector<std::string> stylesheets;
    UiThemeSounds sounds;
};

// False with the key that does not read (or the parse error) in `error`; nothing of `out` is kept then.
[[nodiscard]] bool read_panel_settings(std::string_view json, PanelSettingsFile& out, std::string& error);

// Reads a jage-ui-theme JSON asset: its stylesheets list and optional sounds object.
[[nodiscard]] bool read_ui_theme(std::string_view json, UiThemeFile& out, std::string& error);

// Emits a :root stylesheet declaring any non-empty theme sound properties (empty when none are set).
[[nodiscard]] std::string theme_sounds_stylesheet(const UiThemeSounds& sounds);

// url("x.png") relative to the sheet's folder becomes url("asset:<path below assets>"); a url with a scheme, an absolute or a # one stays.
[[nodiscard]] std::string resolve_stylesheet_urls(std::string_view text, std::string_view folder);

}  // namespace jage::ui
