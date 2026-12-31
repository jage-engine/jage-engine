#pragma once
#include <cstdint>
#include <string_view>

// The project's renderer feature list and the settings that need an entry of it (manual 14, "Renderer features").
namespace jage::ui { class Element; }
namespace jage::editor {
class Session;
[[nodiscard]] std::uint32_t project_triangle_budget(Session& s);

// Project Settings' rows: each setting that is on without its feature, the reason, and the button that adds it; nothing while there is none.
void add_renderer_feature_settings(Session& s, ui::Element& root);
// One line in an Inspector card while `what` does nothing: the setting of the registry key `key` is off, or `type` is not listed or not active; with the button where that cures it.
void add_feature_notice(Session& s, ui::Element& card, std::string_view type, std::string_view what, std::string_view key = {});

}  // namespace jage::editor
