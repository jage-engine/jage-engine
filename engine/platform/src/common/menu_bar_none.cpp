// Platforms without a menu bar of the system: the program draws its own row (manual 04, "Menu bar").
#include "jage/platform/app_menu.hpp"

namespace jage::platform {
bool install_menu_bar(MenuBarDesc) { return false; }
void remove_menu_bar() noexcept {}
std::vector<std::function<void()>> take_menu_bar_choices() { return {}; }
std::vector<std::string> take_opened_documents() { return {}; }
std::vector<MenuBarItem> menu_bar_tree(const MenuBarDesc&) { return {}; }
bool menu_bar_keeps_key(std::string_view, bool) noexcept { return false; }
}  // namespace jage::platform
