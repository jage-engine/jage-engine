#pragma once
#include <string>
#include <string_view>

#include "jage/editor/panels.hpp"

// The Inspector's colour picker and the colour commands it shares with the CLI (manual 14, "Colour picker").
namespace jage::editor {

struct Rgba { double r = 1, g = 1, b = 1, a = 1; };
// A colour as the picker edits it: hue in degrees, saturation and value 0 to 1 of the colour divided by its HDR scale, the alpha,
// and the intensity in stops (the scale is 2^intensity, at least 1).
struct ColorParts { double h = 0, s = 0, v = 1, a = 1, intensity = 0; };
[[nodiscard]] ColorParts split_color(const Rgba& c) noexcept;
[[nodiscard]] Rgba join_color(const ColorParts& p) noexcept;
[[nodiscard]] std::string hex_of(const ColorParts& p);                      // #RRGGBB of the colour without its intensity
[[nodiscard]] bool parse_hex(std::string_view text, Rgba& out, bool& alpha);  // #RGB, #RRGGBB or #RRGGBBAA, the # optional
// A colour field takes an HDR intensity unless its schema range ends at 1 or below.
[[nodiscard]] bool hdr_field(const schema::Field& f) noexcept;

// The closed colour row: the colour without its intensity over the whole value, the alpha as a bar's share, the intensity as text for HDR.
void paint_color_field(ui::Element& fill, ui::Element& alpha, ui::Element& intensity, const core::json::Value& value, bool hdr);
// The swatch of a colour row opens the picker below the row; it stays open for that field across the panel's rebuilds.
void attach_color_picker(ui::Element& row, ui::Element& swatch, const FieldRef& f, const FieldCommit& commit, Session* session);
// A click in the Scene or Game view while the eyedropper is armed: samples the target pixel into the armed field; false when unarmed.
bool eyedropper_click(Session& s, std::string_view view, double x, double y);

}  // namespace jage::editor
