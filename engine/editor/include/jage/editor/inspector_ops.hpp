#pragma once
#include <string>
#include <string_view>
#include <vector>

#include "jage/editor/session.hpp"
#include "jage/scene/document.hpp"
#include "jage/ui/menu.hpp"

// Inspector component and property menu helpers shared by commands and InspectorPanel.
namespace jage::editor {

[[nodiscard]] std::vector<std::string> inspector_component_order(const Session& s, const scene::Entity& entity);
[[nodiscard]] std::string inspector_clipboard_component_type(const Session& s);
[[nodiscard]] bool inspector_clipboard_property_compatible(const Session& s, std::string_view type, std::string_view field);
[[nodiscard]] std::vector<ui::MenuItem> inspector_component_menu_items(Session& s, const std::vector<scene::LocalId>& ids,
                                                                       std::string_view type);
[[nodiscard]] std::vector<ui::MenuItem> inspector_field_menu_items(Session& s, const std::vector<scene::LocalId>& ids,
                                                                   std::string_view type, std::string_view field,
                                                                   bool overridden);
// Keep After Stop for a value this Play changed (checked while it is marked); no rows outside a Play that takes edits. No ids: the scene's own values.
[[nodiscard]] std::vector<ui::MenuItem> inspector_play_menu_items(Session& s, const std::vector<scene::LocalId>& ids, std::string_view type, std::string_view field);

}  // namespace jage::editor
