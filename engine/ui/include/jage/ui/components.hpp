#pragma once
#include <cstdint>
#include <string_view>

#include "jage/schema/schema.hpp"
#include "jage/schema/types.hpp"

// The scene's UI document (manual 13, "UI documents in a scene"): a client type, the server profile neither registers nor instantiates it.
namespace jage::ui {

struct UiMarkupAssetTag { static constexpr std::string_view name = "ui_markup"; };
struct StyleSheetAssetTag { static constexpr std::string_view name = "stylesheet"; };
struct PanelSettingsAssetTag { static constexpr std::string_view name = "panel_settings"; };

// The component's own values; the services map them to the ABI's JAGE_UI_SCALE_* (C#'s PanelScaleMode orders its values differently).
enum class UiScaleMode : std::uint8_t { ConstantPixelSize = 0, ScaleWithScreenSize = 1, ConstantPhysicalSize = 2 };
enum class UiScreenMatchMode : std::uint8_t { MatchWidthOrHeight = 0, Shrink = 1, Expand = 2 };

struct UiDocument {
    schema::AssetRef<UiMarkupAssetTag> markup{};
    schema::AssetRef<StyleSheetAssetTag> stylesheet{};
    schema::AssetRef<PanelSettingsAssetTag> panel_settings{};  // set: scaling, order, theme, fonts, clear and target come from the file
    std::int32_t sort_order = 0;
    UiScaleMode scale_mode = UiScaleMode::ScaleWithScreenSize;
    UiScreenMatchMode screen_match_mode = UiScreenMatchMode::MatchWidthOrHeight;
    float reference_width = 1280, reference_height = 720;
    float match = 0.5f;
    float scale = 1;
    bool visible = true;
    schema::StringId localization{};  // a terms folder below the project; empty: the project's localisation
    schema::StringId language{};
};

// Keeps the component's registration in a link that names no other symbol of its file.
void link_ui_components() noexcept;

}  // namespace jage::ui

JAGE_SCHEMA_TRAITS_NAMED(jage::ui::UiDocument, "UiDocument");
