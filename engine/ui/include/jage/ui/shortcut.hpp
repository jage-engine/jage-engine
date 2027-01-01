#pragma once
#include <string>
#include <string_view>

namespace jage::ui {

// Shortcuts: "Ctrl+Shift+S", "Cmd+Z" (Cmd maps to Ctrl on Windows and Linux), "F5", "Delete"; with a mouse button "Alt+Left Mouse", and with a
// key held beside it "S+Right Mouse".
struct Shortcut {
    bool ctrl = false, shift = false, alt = false;
    std::string key;   // "s", "f5", or a mouse button: "left mouse", "middle mouse", "right mouse"
    std::string held = {};  // the key held while the mouse button goes down; empty without one
    bool operator==(const Shortcut& o) const noexcept { return ctrl == o.ctrl && shift == o.shift && alt == o.alt && key == o.key && held == o.held; }
};
[[nodiscard]] bool parse_shortcut(std::string_view text, Shortcut& out);
[[nodiscard]] bool mouse_shortcut(const Shortcut& s) noexcept;  // its key is a mouse button
[[nodiscard]] std::string shortcut_text(const Shortcut& s, bool mac);
[[nodiscard]] std::string shortcut_label(const Shortcut& s, bool mac);  // shortcut_text with the key the keyboard in use has for it (manual 14)

}  // namespace jage::ui
