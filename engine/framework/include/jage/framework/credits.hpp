#pragma once
#include "jage/framework/menu_stack.hpp"

namespace jage::framework {
[[nodiscard]] ScreenDesc credits_screen();
bool open_credits(MenuStack& stack);
}  // namespace jage::framework
