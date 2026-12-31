#pragma once
#include "jage/ui/element.hpp"

// A panel's bar in any width: the controls that do not fit wait behind a "more" button at its right end (manual 14, "Bars in a narrow panel").
namespace jage::editor {

// Fits the controls of `row` whenever its width changes, the last ones leaving first; `end` holds what always stays, `room` its place in the row.
void fit_bar(ui::Element& row, ui::Element& room, ui::Element& end);
// Where a menu of the bar control `e` opens: under it, or under the "more" button while it waits there.
[[nodiscard]] ui::Rect bar_anchor(ui::Element& e);

}  // namespace jage::editor
