// The JavaScript host a wasm32 build reports, and Native everywhere else (manual 04, "Web").
#include <string_view>

#include "jage/platform/web.hpp"
#include "jage/test/test.hpp"

namespace w = jage::platform::web;

JAGE_TEST(web, the_host_is_node_with_shared_memory_under_node_and_native_elsewhere) {
    const w::HostInfo h = w::host_info();
    JAGE_CHECK(h.logical_cores >= 1);
#if defined(__EMSCRIPTEN__)
    // the suites of web-wasm run under Node with pthreads, which need SharedArrayBuffer
    JAGE_CHECK(h.host == w::Host::Node);
    JAGE_CHECK(h.shared_memory);
    JAGE_CHECK(!h.cross_origin_isolated);
#else
    JAGE_CHECK(h.host == w::Host::Native);
    JAGE_CHECK(!h.shared_memory && !h.cross_origin_isolated);
#endif
    JAGE_CHECK(std::string_view(w::host_name(h.host)) == (h.host == w::Host::Node ? "node" : "native"));
}

// The web backend's translation of DOM events and the Gamepad API, tested on every host (src/web/web_translate.cpp).
#include "web_translate.hpp"

namespace p = jage::platform;

JAGE_TEST(web, keyboard_codes_are_physical_keys_and_unknown_codes_stay_unknown) {
    JAGE_CHECK(w::key_from_code("KeyA") == p::Key::A && w::key_from_code("KeyZ") == p::Key::Z);
    JAGE_CHECK(w::key_from_code("Digit0") == p::Key::D0 && w::key_from_code("Digit9") == p::Key::D9);
    JAGE_CHECK(w::key_from_code("Numpad7") == p::Key::Kp7 && w::key_from_code("NumpadEnter") == p::Key::KpEnter);
    JAGE_CHECK(w::key_from_code("F1") == p::Key::F1 && w::key_from_code("F20") == p::Key::F20 && w::key_from_code("F21") == p::Key::Unknown);
    JAGE_CHECK(w::key_from_code("ArrowUp") == p::Key::Up && w::key_from_code("Space") == p::Key::Space && w::key_from_code("Escape") == p::Key::Escape);
    JAGE_CHECK(w::key_from_code("MetaLeft") == p::Key::LeftSuper && w::key_from_code("OSRight") == p::Key::RightSuper);
    JAGE_CHECK(w::key_from_code("Backquote") == p::Key::GraveAccent && w::key_from_code("Quote") == p::Key::Apostrophe);
    JAGE_CHECK(w::key_from_code("") == p::Key::Unknown && w::key_from_code("Keya") == p::Key::Unknown && w::key_from_code("Lang1") == p::Key::Unknown);
}

JAGE_TEST(web, a_key_types_its_one_code_point_unless_a_named_key_or_a_control_chord) {
    JAGE_CHECK(w::text_from_key("w", false, false) == 'w');
    JAGE_CHECK(w::text_from_key("\xC3\xA4", false, false) == 0xE4);  // ä
    JAGE_CHECK(w::text_from_key("\xF0\x9F\x98\x80", false, false) == 0x1F600);
    JAGE_CHECK(w::text_from_key("Enter", false, false) == 0 && w::text_from_key("Shift", false, false) == 0);
    JAGE_CHECK(w::text_from_key("c", true, false) == 0 && w::text_from_key("v", false, true) == 0);
    JAGE_CHECK(w::text_from_key("\xC3", false, false) == 0 && w::text_from_key("", false, false) == 0);
}

JAGE_TEST(web, mouse_buttons_wheel_notches_and_the_drawing_buffer) {
    p::MouseButton b{};
    JAGE_CHECK(w::mouse_button_from_dom(0, b) && b == p::MouseButton::Left);
    JAGE_CHECK(w::mouse_button_from_dom(1, b) && b == p::MouseButton::Middle);
    JAGE_CHECK(w::mouse_button_from_dom(2, b) && b == p::MouseButton::Right);
    JAGE_CHECK(w::mouse_button_from_dom(4, b) && b == p::MouseButton::Button5);
    JAGE_CHECK(!w::mouse_button_from_dom(5, b));
    const w::Scroll px = w::scroll_from_wheel(0, 100, 0);
    const w::Scroll lines = w::scroll_from_wheel(-3, -3, 1);
    JAGE_CHECK(px.y == -1.0f && px.x == 0.0f);
    JAGE_CHECK(lines.x == 1.0f && lines.y == 1.0f);
    std::uint32_t fw = 0, fh = 0;
    w::framebuffer_from_css(320, 200, 2.0, fw, fh);
    JAGE_CHECK(fw == 640 && fh == 400);
    w::framebuffer_from_css(100.4, 0, 1.25, fw, fh);
    JAGE_CHECK(fw == 126 && fh == 1);
    w::framebuffer_from_css(320, 200, 0.0, fw, fh);
    JAGE_CHECK(fw == 320 && fh == 200);
}

JAGE_TEST(web, the_standard_gamepad_mapping_and_its_usb_ids) {
    w::StandardPad pad;
    pad.connected = true;
    pad.standard = true;
    pad.button_count = 17;
    pad.axis_count = 4;
    pad.pressed[0] = true;
    pad.pressed[12] = true;
    pad.pressed[16] = true;
    pad.buttons[7] = 0.5;
    pad.axes[1] = -1.0;
    pad.axes[2] = 0.25;
    const p::GamepadState s = w::gamepad_from_standard(pad);
    JAGE_CHECK(s.connected);
    JAGE_CHECK(s.buttons[static_cast<int>(p::GamepadButton::A)] && s.buttons[static_cast<int>(p::GamepadButton::DpadUp)] && s.buttons[static_cast<int>(p::GamepadButton::Guide)]);
    JAGE_CHECK(!s.buttons[static_cast<int>(p::GamepadButton::B)]);
    JAGE_CHECK(s.axes[static_cast<int>(p::GamepadAxis::LeftY)] == 1.0f);  // pushed up
    JAGE_CHECK(s.axes[static_cast<int>(p::GamepadAxis::RightX)] == 0.25f);
    JAGE_CHECK(s.axes[static_cast<int>(p::GamepadAxis::RightTrigger)] == 0.5f);
    pad.button_count = 4;
    JAGE_CHECK(!w::gamepad_from_standard(pad).buttons[static_cast<int>(p::GamepadButton::Guide)]);
    JAGE_CHECK(!w::gamepad_from_standard(w::StandardPad{}).connected);
    std::uint16_t v = 0, pr = 0;
    JAGE_CHECK(w::gamepad_ids_from_name("Wireless Controller (STANDARD GAMEPAD Vendor: 054c Product: 0ce6)", v, pr) && v == 0x054c && pr == 0x0ce6);
    JAGE_CHECK(w::gamepad_ids_from_name("045e-02ea-Wireless Gamepad", v, pr) && v == 0x045e && pr == 0x02ea);
    JAGE_CHECK(!w::gamepad_ids_from_name("Wireless Gamepad (STANDARD GAMEPAD)", v, pr));
}

JAGE_TEST(web, the_canvas_selector_and_a_native_build_without_presenter_or_fetch) {
    JAGE_CHECK(std::string_view(w::canvas_selector()) == "#canvas");
#if !defined(__EMSCRIPTEN__)
    JAGE_CHECK(!w::run_presenter([](double, void*) { return false; }, nullptr));
#endif
    std::vector<std::byte> bytes;
    std::string error;
    JAGE_CHECK(!w::fetch_bytes("pack.bin", bytes, error) && !error.empty());  // Node and native hosts have no page to fetch from
    JAGE_CHECK(std::string_view(w::persistent_root()).empty() && !w::flush_persistent(0.1));  // nor a persistent folder of a page
}
