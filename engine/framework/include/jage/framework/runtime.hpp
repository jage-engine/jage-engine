#pragma once
#include "jage/framework/menu_stack.hpp"
#include "jage/framework/settings.hpp"

namespace jage::framework {
class PlatformServices;
class Storage;
[[nodiscard]] PlatformServices* platform_services();
[[nodiscard]] Storage* platform_storage();
// The bound project's stack and pause requests, null outside an enabled game.
[[nodiscard]] Settings* settings();
[[nodiscard]] MenuStack* menus();
[[nodiscard]] PauseRequests* pause_requests();
}  // namespace jage::framework
