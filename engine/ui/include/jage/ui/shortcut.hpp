#pragma once
#include <string>
#include <string_view>

namespace jage::ui {

// Shortcuts: "Ctrl+Shift+S", "Cmd+Z" (Cmd maps to Ctrl on Windows and Linux), "F5", "Delete".
struct Shortcut {
    bool ctrl = false, shift = false, alt = false;
    std::string key;
    bool operator==(const Shortcut& o) const noexcept { return ctrl == o.ctrl && shift == o.shift && alt == o.alt && key == o.key; }
};
[[nodiscard]] bool parse_shortcut(std::string_view text, Shortcut& out);
[[nodiscard]] std::string shortcut_text(const Shortcut& s, bool mac);
[[nodiscard]] std::string shortcut_label(const Shortcut& s, bool mac);  // shortcut_text with the key the keyboard in use has for it (manual 14)

}  // namespace jage::ui
