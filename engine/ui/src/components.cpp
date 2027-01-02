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

using WorldLabel = jage::ui::WorldLabel;
using LabelSide = jage::ui::LabelSide;
using LabelEdge = jage::ui::LabelEdge;
using LabelOcclusion = jage::ui::LabelOcclusion;
JAGE_ENUM(LabelSide, {"Above", 0}, {"Below", 1}, {"Centre", 2}, {"AboveThenBelow", 3}, {"BelowThenAbove", 4});
JAGE_ENUM(LabelEdge, {"Leave", 0}, {"Clamp", 1});
JAGE_ENUM(LabelOcclusion, {"None", 0}, {"Fade", 1}, {"Hide", 2});
JAGE_SCHEMA_IMPL(WorldLabel, 1, true) {
    JAGE_FIELD(text).doc("name or hint, empty for the translated term");
    JAGE_FIELD(term).doc("localization key when text is empty");
    JAGE_FIELD(template_name).doc("template in the label document, empty for jage-label");
    JAGE_FIELD(style_class).doc("extra class on the instance");
    JAGE_FIELD(offset).doc("anchor in local metres");
    JAGE_FIELD(extent).min(0).doc("local half sizes to keep clear of");
    JAGE_FIELD(side).doc("first place to try, relative to the anchor");
    JAGE_FIELD(gap).min(0).doc("points from the anchor");
    JAGE_FIELD(margin).min(0).doc("clearance to other labels in points");
    JAGE_FIELD(priority).range(0, 255).doc("lower numbers take their place first");
    JAGE_FIELD(moves).range(0, 255).doc("extra positions to try");
    JAGE_FIELD(leader).doc("draw a line to the anchor when displaced");
    JAGE_FIELD(occlusion).doc("what to do behind a collider");
    JAGE_FIELD(occluded_opacity).range(0, 1).doc("opacity behind a collider in Fade mode");
    JAGE_FIELD(occlusion_layers).doc("physics layers that block the line of sight");
    JAGE_FIELD(fade_distance).min(0).doc("metres where the fade begins, zero for none");
    JAGE_FIELD(max_distance).min(0).doc("metres, zero for 1.25 times fade distance or no limit");
    JAGE_FIELD(edge).doc("Leave the view or Clamp to its safe edge");
    JAGE_FIELD(layers).mask_of("render_layers").doc("render layer mask");
    JAGE_FIELD(enabled);
}

using WorldPanel = jage::ui::WorldPanel;
JAGE_SCHEMA_IMPL(WorldPanel, 1, true) {
    JAGE_FIELD(markup).doc("UI markup, empty for a document filled by game code");
    JAGE_FIELD(style).doc("stylesheet applied after the markup's own sheets");
    JAGE_FIELD(size).min(0.0001).doc("width and height in metres before the Transform scales them");
    JAGE_FIELD(pixels_per_metre).range(16, 4096).doc("layout points per metre, at most 4096 points on either side");
    JAGE_FIELD(pivot).doc("point at the Transform, from (0,0) top left to (1,1) bottom right");
    JAGE_FIELD(facing).doc("Fixed has its front at +Z, Billboard faces each camera, BillboardUp turns around Y");
    JAGE_FIELD(lighting).doc("Unlit still takes exposure and fog");
    JAGE_FIELD(depth).doc("AlwaysOnTop draws over solids, line_of_sight still applies to presses");
    JAGE_FIELD(double_sided).doc("show the back and accept presses there");
    JAGE_FIELD(material).doc("optional surface material whose base map takes the document");
    JAGE_FIELD(clear).range(0, 1).doc("colour behind the document");
    JAGE_FIELD(sort_bias).doc("added to the distance in the transparent order");
    JAGE_FIELD(max_distance).min(0).doc("hide and stop updating beyond this distance in metres, zero for no limit");
    JAGE_FIELD(sorting_layer).choices("sorting_layers");
    JAGE_FIELD(order_in_layer);
    JAGE_FIELD(interactive).doc("accept pointer input");
    JAGE_FIELD(line_of_sight).doc("colliders between the pointer and the panel stop a press");
    JAGE_FIELD(interact_distance).min(0).doc("maximum reach in metres, zero for no limit");
    JAGE_FIELD(blocking_layers).doc("physics layers which stop a press");
    JAGE_FIELD(layers).mask_of("render_layers");
    JAGE_FIELD(enabled);
}
