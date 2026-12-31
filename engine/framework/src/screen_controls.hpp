#pragma once
#include "jage/framework/settings_screen.hpp"

namespace jage::framework {
bool bind_controls(MenuStack& stack, jage::ui::Document& doc);
void refresh_controls(MenuStack& stack, jage::ui::Document& doc);
bool edit_control(MenuStack& stack, jage::ui::Element& control);
}  // namespace jage::framework
