#pragma once
#include <algorithm>

#include "jage/ui/element.hpp"

namespace jage::editor {

// The share of its radius a brush of the editor paints with at a pen's pressure: the lightest touch a tenth, a mouse and a finger all of it.
[[nodiscard]] inline float pen_width(float pressure) noexcept { return 0.1f + 0.9f * std::clamp(pressure, 0.0f, 1.0f); }
[[nodiscard]] inline float pen_width(const ui::PointerEventRef& ev) noexcept { return ev.pointer_type == ui::PointerType::Pen ? pen_width(ev.pressure) : 1.0f; }

}  // namespace jage::editor
