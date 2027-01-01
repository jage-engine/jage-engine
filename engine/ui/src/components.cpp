#include "jage/ui/components.hpp"
#include "jage/ui/world.hpp"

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

using WorldText = jage::ui::WorldText;
using WorldFacing = jage::ui::WorldFacing;
using WorldDepth = jage::ui::WorldDepth;
using WorldLighting = jage::ui::WorldLighting;
using WorldTextAlign = jage::ui::TextAlign;

JAGE_ENUM(WorldTextAlign, {"Left", 0}, {"Center", 1}, {"Right", 2}, {"Justify", 3});
JAGE_ENUM(WorldFacing, {"Fixed", 0}, {"Billboard", 1}, {"BillboardUp", 2});
JAGE_ENUM(WorldLighting, {"Unlit", 0}, {"Lit", 1});
JAGE_ENUM(WorldDepth, {"Tested", 0}, {"AlwaysOnTop", 1});
JAGE_SCHEMA_IMPL(WorldText, 1, true) {
    JAGE_FIELD(text).doc("letters on the sign, or empty to show the translated term");
    JAGE_FIELD(term).doc("localization key when text is empty");
    JAGE_FIELD(font_family).doc("project font family, empty for the default face");
    JAGE_FIELD(size).range(0.0001, 100000).doc("metres per em before the Transform scales it");
    JAGE_FIELD(align).doc("alignment of lines within the block");
    JAGE_FIELD(pivot).doc("point held at the Transform, from (0,0) top left to (1,1) bottom right");
    JAGE_FIELD(wrap_width).min(0).doc("metres, zero for no wrapping");
    JAGE_FIELD(line_height).doc("line spacing in ems, zero for the default, negative for the face's own");
    JAGE_FIELD(letter_spacing).doc("extra space between letters in ems");
    JAGE_FIELD(color).range(0, 1).doc("sRGB, alpha linear");
    JAGE_FIELD(outline).range(0, 1).doc("outline width in ems, limited by the distance field");
    JAGE_FIELD(outline_color).range(0, 1);
    JAGE_FIELD(facing).doc("Fixed follows the Transform, Billboard faces each camera, BillboardUp turns around world Y");
    JAGE_FIELD(lighting).doc("Lit takes light from the scene, Unlit still takes exposure and fog");
    JAGE_FIELD(depth).doc("Tested hides behind solids, AlwaysOnTop draws over them");
    JAGE_FIELD(double_sided).doc("also draw the back of the sign");
    JAGE_FIELD(sort_bias).doc("added to the distance in the transparent order");
    JAGE_FIELD(max_distance).min(0).doc("metres, zero for the size limit alone");
    JAGE_FIELD(sorting_layer).choices("sorting_layers").doc("sorting layer id");
    JAGE_FIELD(order_in_layer);
    JAGE_FIELD(layers).mask_of("render_layers").doc("render layer mask");
    JAGE_FIELD(enabled);
}
