#pragma once
#include <memory>

#include "jage/editor/panels.hpp"
#include "jage/editor/session.hpp"

// The Paint Objects panel and the brush's bar in the Scene view (manual 14, "Paint Objects").
namespace jage::editor {

[[nodiscard]] std::unique_ptr<Panel> make_paint_panel();
void build_paint_bar(Session& s, ui::Element& root);
void sync_paint_bar(Session& s, ui::Element& root);  // its line, between two builds

}  // namespace jage::editor
