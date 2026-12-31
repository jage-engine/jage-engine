#include <cmath>
#include <cstdint>
#include <cstdio>
#include <vector>

#include "jage/platform/application.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/window.hpp"
#include "jage/test/test.hpp"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace p = jage::platform;

#if defined(_WIN32)
namespace {
// a top-level window that is never shown stands in for the screensaver dialog's preview
void* jage_test_host_new(double width, double height) {
    return ::CreateWindowExW(0, L"STATIC", L"jage host", WS_OVERLAPPEDWINDOW, 0, 0, static_cast<int>(width) + 64, static_cast<int>(height) + 64,
                             nullptr, nullptr, ::GetModuleHandleW(nullptr), nullptr);
}
void jage_test_host_resize(void* host, double width, double height) {
    RECT client{}, outer{};
    ::GetClientRect(static_cast<HWND>(host), &client);
    ::GetWindowRect(static_cast<HWND>(host), &outer);
    const int dw = (outer.right - outer.left) - client.right, dh = (outer.bottom - outer.top) - client.bottom;
    ::SetWindowPos(static_cast<HWND>(host), nullptr, 0, 0, static_cast<int>(width) + dw, static_cast<int>(height) + dh, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
}
bool jage_test_host_holds(void* host, void* surface) {
    RECT client{}, child{};
    ::GetClientRect(static_cast<HWND>(host), &client);
    ::GetClientRect(static_cast<HWND>(surface), &child);
    return ::GetParent(static_cast<HWND>(surface)) == host && child.right == client.right && child.bottom == client.bottom;
}
void jage_test_host_release(void* host) { ::DestroyWindow(static_cast<HWND>(host)); }
}  // namespace
#elif defined(JAGE_TEST_HOSTED_APPLE)
void* jage_test_host_new(double width, double height);  // hosted_apple.mm
void jage_test_host_resize(void* host, double width, double height);
bool jage_test_host_holds(void* host, void* surface);
void jage_test_host_release(void* host);
#endif

JAGE_TEST(window, a_host_handle_is_decimal_or_hexadecimal_and_never_zero) {
    void* h = nullptr;
    JAGE_CHECK(p::parse_host_handle("1234", h) && reinterpret_cast<std::uintptr_t>(h) == 1234u);
    JAGE_CHECK(p::parse_host_handle("0x1A2b", h) && reinterpret_cast<std::uintptr_t>(h) == 0x1a2bu);
    JAGE_CHECK(!p::parse_host_handle("0", h) && h == nullptr);
    JAGE_CHECK(!p::parse_host_handle("", h) && !p::parse_host_handle("0x", h) && !p::parse_host_handle("12ab", h) && !p::parse_host_handle("-5", h));
}

JAGE_TEST(window, a_hosted_window_fills_its_host_follows_its_size_and_closes_when_the_host_lets_it_go) {
#if defined(_WIN32) || defined(JAGE_TEST_HOSTED_APPLE)
    JAGE_CHECK(p::hosted_windows_supported());
    if (!jage::test::windows_allowed()) { std::printf("    not run: a hosted window is a real one, and windows are not allowed here\n"); return; }
    if (!p::init() || !p::has_display()) { std::printf("no display: the hosted window is not checked\n"); return; }
    void* host = jage_test_host_new(400, 300);
    JAGE_CHECK(host != nullptr);
    p::WindowDesc d;
    d.title = "jage hosted test";
    d.host = host;
    const p::WindowId w = p::create_window(d);
    JAGE_CHECK(w != 0 && p::window_hosted(w));
    JAGE_CHECK(jage_test_host_holds(host, p::native_surface(w).layer_or_hwnd));
    const float scale = p::dpi_scale(w);
    std::uint32_t fw = 0, fh = 0;
    p::framebuffer_size(w, fw, fh);
    std::printf("hosted window: %u x %u pixels at scale %.2f\n", fw, fh, static_cast<double>(scale));
#if defined(JAGE_TEST_HOSTED_APPLE)
    // a host view in no window is seen by nobody: no display paces it, so the target frame rate does
    JAGE_CHECK(!p::display_paces(w) && !p::display_paces(0));
    const int rate = p::target_frame_rate(), vsync = p::vsync_count();
    p::set_target_frame_rate(50);
    p::set_vsync_count(1);
    JAGE_CHECK(p::pace_frame(p::monotonic_ns(), p::display_paces(w)) > 0);
    p::set_target_frame_rate(rate);
    p::set_vsync_count(vsync);
#endif
    JAGE_CHECK(fw == static_cast<std::uint32_t>(std::lround(400.0f * scale)) && fh == static_cast<std::uint32_t>(std::lround(300.0f * scale)));
    // the host grows: the window follows and says so as an own window's resize does
    jage_test_host_resize(host, 640, 360);
    std::vector<p::Event> events;
    bool resized = false;
    for (int i = 0; i < 20 && !resized; ++i) {
        (void)p::poll_events(events);
        for (const p::Event& e : events)
            if (e.type == p::EventType::WindowResize && e.window == w && e.width == static_cast<std::uint32_t>(std::lround(640.0f * scale))) resized = true;
    }
    JAGE_CHECK(resized && jage_test_host_holds(host, p::native_surface(w).layer_or_hwnd));
    p::framebuffer_size(w, fw, fh);
    JAGE_CHECK(fh == static_cast<std::uint32_t>(std::lround(360.0f * scale)));
    // the host goes away: one WindowClose, and the window's calls stay safe
    jage_test_host_release(host);
    int closes = 0;
    for (int i = 0; i < 4; ++i) {
        (void)p::poll_events(events);
        for (const p::Event& e : events) if (e.type == p::EventType::WindowClose && e.window == w) ++closes;
    }
    JAGE_CHECK(closes == 1);
    p::show_window(w, true);
    p::set_window_mode(w, p::WindowMode::FullScreenWindow);
    p::destroy_window(w);
    JAGE_CHECK(!p::window_hosted(w));
    p::shutdown();
#else
    JAGE_CHECK(!p::hosted_windows_supported());
    p::WindowDesc d;
    int stand_in = 0;
    d.host = &stand_in;
    JAGE_CHECK(p::create_window(d) == 0);
#endif
}
