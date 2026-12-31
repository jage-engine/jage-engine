#pragma once
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace jage::platform {

// The macOS application menu uses the bundle name or JAGE for an unbundled player.
struct AppMenuItem {
    std::string title;  // "Hide <name>", "Hide Others", "Show All", "Quit <name>"
    std::string key;    // the key pressed with Cmd ("h", "q"), empty when the item has none
};
// The items of that menu for a name, built without a window server; empty where the platform has no menu bar.
[[nodiscard]] std::vector<AppMenuItem> application_menu_items(std::string_view name);

// A program's own menus in the system's menu bar (macOS, NSMenu; manual 04, "Menu bar"). Elsewhere the program draws its own row.
struct MenuBarItem {
    std::string title, tooltip;
    std::string shortcut;  // "Cmd+Shift+S": shown beside the title; the key itself reaches the window as every other key
    bool separator = false, enabled = true, checked = false;
    std::vector<MenuBarItem> items;  // a submenu
    std::function<void()> run;       // returned by take_menu_bar_choices once chosen
};
struct MenuBarMenu {
    std::string title;                                // "Window" also lists the program's windows, "Help" has the system's search field
    std::function<std::vector<MenuBarItem>()> items;  // asked for whenever the menu opens
    std::function<void()> opened;                     // the person opened it
    std::function<bool()> changed;                    // four times a second while it is open: true asks for the items again
};
struct MenuBarDesc {
    std::string application, version;  // the application menu's name; About shows both
    MenuBarItem settings;              // its Settings row
    std::vector<MenuBarMenu> menus;
};
// After init(): puts the application menu and `menus` into the menu bar. False where the platform has none or nothing is displayed.
[[nodiscard]] bool install_menu_bar(MenuBarDesc desc);
void remove_menu_bar() noexcept;  // before what the callbacks reach goes
[[nodiscard]] std::vector<std::function<void()>> take_menu_bar_choices();  // the rows chosen since the last call, in order
// Files and folders the system asked the application to open since the last call (macOS Dock drop, Finder Open With, kAEOpenDocuments at launch and while running), in arrival order. Empty elsewhere (Windows and Linux pass drops as arguments).
[[nodiscard]] std::vector<std::string> take_opened_documents();
// The menus as the system holds them for `desc`, built without a window server; empty where the platform has no menu bar.
[[nodiscard]] std::vector<MenuBarItem> menu_bar_tree(const MenuBarDesc& desc);
// Whether the system's own menus take this key before the window does: Cmd+H, Cmd+Option+H, Cmd+M, Cmd+`.
[[nodiscard]] bool menu_bar_keeps_key(std::string_view key, bool command) noexcept;

// Live desktop application identity after init() (macOS bundle id, menu title, activation policy, Dock icon and restoration state).
struct AppIdentity {
    std::string bundle_id;
    std::string menu_title;
    std::string activation_policy;
    bool dock_icon_applied = false;
    bool restorable_windows = false;
    std::size_t unexpected_windows = 0;
};
[[nodiscard]] AppIdentity app_identity();

}  // namespace jage::platform
