#include "jage/ui/components.hpp"

using UiDocument = jage::ui::UiDocument;
using UiScaleMode = jage::ui::UiScaleMode;
using UiScreenMatchMode = jage::ui::UiScreenMatchMode;
JAGE_ENUM(UiScaleMode, {"ConstantPixelSize", 0}, {"ScaleWithScreenSize", 1}, {"ConstantPhysicalSize", 2});
JAGE_ENUM(UiScreenMatchMode, {"MatchWidthOrHeight", 0}, {"Shrink", 1}, {"Expand", 2});
JAGE_SCHEMA_IMPL(UiDocument, 1, true) {
    JAGE_FIELD(markup).doc("the markup (.xml) the document shows");
    JAGE_FIELD(stylesheet).doc("a stylesheet (.uss) added after the sheets the markup names; may stay empty");
    JAGE_FIELD(panel_settings).doc("a jage-panel-settings file (.panel.json); set: scaling, sort order, theme, fonts, clear and target come from it and the scaling fields are not read");
    JAGE_FIELD(sort_order).doc("draw and input order among the screen documents, higher on top; equal orders in entity order");
    JAGE_FIELD(scale_mode).doc("ConstantPixelSize lays out in the target's pixels, ScaleWithScreenSize follows the reference size, ConstantPhysicalSize lays out in the platform's points");
    JAGE_FIELD(screen_match_mode).doc("ScaleWithScreenSize: MatchWidthOrHeight blends by match, Shrink fits inside, Expand covers");
    JAGE_FIELD(reference_width).range(1, 100000);
    JAGE_FIELD(reference_height).range(1, 100000);
    JAGE_FIELD(match).range(0, 1).doc("MatchWidthOrHeight: 0 follows the width, 1 the height");
    JAGE_FIELD(scale).range(0.01, 100).doc("on top of every mode");
    JAGE_FIELD(visible).doc("false: loaded, not drawn, no input");
    JAGE_FIELD(localization).doc("a terms folder below the project; empty: the project's localisation");
    JAGE_FIELD(language).doc("with localization: the language its texts show in");
}

namespace jage::ui {
void link_ui_components() noexcept {}
}  // namespace jage::ui
