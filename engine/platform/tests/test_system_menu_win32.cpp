// platform.window on Windows: the keys of the system menu, sent to windows that are never shown (manual 04, "System menu keys").
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <initializer_list>
#include <utility>
#include <vector>

#include "jage/platform/backend.hpp"
#include "jage/platform/window.hpp"
#include "jage/test/test.hpp"

namespace p = jage::platform;

namespace {

int g_key_menus = 0, g_icon_menus = 0;

// Windows calls it before it carries out a system command; the answer 1 stops the command, so no menu opens.
LRESULT CALLBACK count_menus(int code, WPARAM command, LPARAM at) {
    if (code == HCBT_SYSCOMMAND && (command & 0xFFF0) == SC_KEYMENU) { ++g_key_menus; return 1; }
    if (code == HCBT_SYSCOMMAND && (command & 0xFFF0) == SC_MOUSEMENU) { ++g_icon_menus; return 1; }
    return ::CallNextHookEx(nullptr, code, command, at);
}

class MenuCount {
public:
    MenuCount() : hook_(::SetWindowsHookExW(WH_CBT, &count_menus, nullptr, ::GetCurrentThreadId())) { g_key_menus = g_icon_menus = 0; }
    ~MenuCount() { if (hook_ != nullptr) ::UnhookWindowsHookEx(hook_); }
    MenuCount(const MenuCount&) = delete;
    MenuCount& operator=(const MenuCount&) = delete;
    [[nodiscard]] bool counts() const noexcept { return hook_ != nullptr; }

private:
    HHOOK hook_;
};

constexpr UINT kAltScan = 0x38, kSpaceScan = 0x39, kF10Scan = 0x44;
constexpr LPARAM key_state(UINT scan, bool alt, bool up) {
    return static_cast<LPARAM>(1u | (scan << 16) | (alt ? 1u << 29 : 0u) | (up ? 3u << 30 : 0u));
}

// What the thread's queue hands the window procedure for Left Alt held and Space struck, TranslateMessage's character included.
void alt_space(HWND w) {
    (void)::SendMessageW(w, WM_SYSKEYDOWN, VK_MENU, key_state(kAltScan, true, false));
    (void)::SendMessageW(w, WM_SYSKEYDOWN, VK_SPACE, key_state(kSpaceScan, true, false));
    (void)::SendMessageW(w, WM_SYSCHAR, L' ', key_state(kSpaceScan, true, false));
    (void)::SendMessageW(w, WM_SYSKEYUP, VK_SPACE, key_state(kSpaceScan, true, true));
    (void)::SendMessageW(w, WM_SYSKEYUP, VK_MENU, key_state(kAltScan, false, true));
}

HWND handle_of(p::WindowId id) { return static_cast<HWND>(p::native_surface(id).layer_or_hwnd); }

}  // namespace

JAGE_TEST(window, a_game_window_gets_alt_space_f10_and_alt_as_keys_and_opens_no_system_menu) {
    const MenuCount menus;
    JAGE_CHECK(menus.counts());
    if (!menus.counts()) return;  // a menu would open and hold the test
    p::WindowDesc d;
    d.title = "jage system menu";
    const p::WindowId editor = p::backend::win32_create_hidden_window(d);
    d.system_menu_keys = false;
    const p::WindowId game = p::backend::win32_create_hidden_window(d);
    JAGE_CHECK(editor != 0 && game != 0);
    if (editor == 0 || game == 0) return;
    JAGE_CHECK(::IsWindowVisible(handle_of(editor)) == 0 && ::IsWindowVisible(handle_of(game)) == 0);

    // a window that keeps the menu: the same messages ask for it once
    alt_space(handle_of(editor));
    JAGE_CHECK(g_key_menus == 1);
    std::vector<p::Event> events;
    (void)p::poll_events(events);

    g_key_menus = 0;
    const HWND w = handle_of(game);
    alt_space(w);
    JAGE_CHECK(g_key_menus == 0);
    (void)::SendMessageW(w, WM_SYSKEYDOWN, VK_F10, key_state(kF10Scan, false, false));
    (void)::SendMessageW(w, WM_SYSKEYUP, VK_F10, key_state(kF10Scan, false, true));
    (void)::SendMessageW(w, WM_SYSKEYDOWN, VK_MENU, key_state(kAltScan, true, false));
    (void)::SendMessageW(w, WM_SYSKEYUP, VK_MENU, key_state(kAltScan, false, true));
    JAGE_CHECK(g_key_menus == 0);
    (void)::SendMessageW(w, WM_SYSCOMMAND, SC_KEYMENU, 0);  // menu mode itself, whoever asks for it
    JAGE_CHECK(g_key_menus == 0);
    (void)p::poll_events(events);
    std::vector<std::pair<p::EventType, p::Key>> keys;
    for (const p::Event& e : events)
        if (e.window == game && (e.type == p::EventType::KeyDown || e.type == p::EventType::KeyUp)) keys.emplace_back(e.type, e.key);
    constexpr auto kDown = p::EventType::KeyDown, kUp = p::EventType::KeyUp;
    const std::vector<std::pair<p::EventType, p::Key>> expected = {
        {kDown, p::Key::LeftAlt}, {kDown, p::Key::Space}, {kUp, p::Key::Space}, {kUp, p::Key::LeftAlt},
        {kDown, p::Key::F10}, {kUp, p::Key::F10}, {kDown, p::Key::LeftAlt}, {kUp, p::Key::LeftAlt}};
    JAGE_CHECK(keys == expected);

    // the title bar's icon and the close command stay as they are
    (void)::SendMessageW(w, WM_SYSCOMMAND, SC_MOUSEMENU | HTSYSMENU, 0);
    JAGE_CHECK(g_icon_menus == 1);
    (void)::SendMessageW(w, WM_SYSCOMMAND, SC_CLOSE, 0);
    (void)p::poll_events(events);
    int closes = 0;
    for (const p::Event& e : events) if (e.type == p::EventType::WindowClose && e.window == game) ++closes;
    JAGE_CHECK(closes == 1);
    p::destroy_window(editor);
    p::destroy_window(game);
}

JAGE_TEST(window, a_hosted_game_window_does_not_open_its_hosts_system_menu_by_a_key) {
    const MenuCount menus;
    JAGE_CHECK(menus.counts());
    if (!menus.counts()) return;  // a menu would open and hold the test
    HWND host = ::CreateWindowExW(0, L"STATIC", L"jage host", WS_OVERLAPPEDWINDOW, 0, 0, 400, 300, nullptr, nullptr, ::GetModuleHandleW(nullptr), nullptr);
    JAGE_CHECK(host != nullptr);
    for (const bool menu_keys : {true, false}) {
        p::WindowDesc d;
        d.host = host;
        d.system_menu_keys = menu_keys;
        const p::WindowId child = p::backend::win32_create_hidden_window(d);
        JAGE_CHECK(child != 0);
        if (child == 0) continue;
        g_key_menus = 0;
        alt_space(handle_of(child));
        JAGE_CHECK(g_key_menus == (menu_keys ? 1 : 0));
        p::destroy_window(child);
    }
    std::vector<p::Event> events;
    (void)p::poll_events(events);
    ::DestroyWindow(host);
}
