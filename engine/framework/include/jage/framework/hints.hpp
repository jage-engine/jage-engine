#pragma once

#include <functional>
#include <string>
#include <string_view>

#include "jage/ui/document.hpp"

namespace jage::framework {

struct Hint {
    std::string_view name, label, keyboard, gamepad, touch;
};

void install_hint_bar(jage::ui::Document& doc);
void add_hint(jage::ui::Document& doc, const Hint& hint, std::function<void()> activate = {});
[[nodiscard]] bool read_menu_markup(std::string_view path, const jage::ui::FileResolver& read, std::string& bytes);
inline constexpr std::string_view controls_path = "jage/controls.xml";

}  // namespace jage::framework
