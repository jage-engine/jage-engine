#pragma once
#include "jage/framework/menu_stack.hpp"
#include "jage/framework/settings.hpp"

namespace jage::framework {
bool open_settings(MenuStack& stack, std::string_view group = {});
}  // namespace jage::framework
