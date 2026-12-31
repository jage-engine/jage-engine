#pragma once
// What the web backend makes of the page's DOM events and the Gamepad API's standard mapping; no Emscripten header needed.
#include <cstdint>
#include <string_view>

#include "jage/platform/window.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::platform::web {

// KeyboardEvent.code, the physical key whatever the layout; Unknown for a code the engine has no key for.
[[nodiscard]] Key key_from_code(std::string_view code) noexcept;
// KeyboardEvent.key: the one code point a printable key types, 0 for a named key ("Enter", "Shift") or a chord with Control or Meta.
[[nodiscard]] std::uint32_t text_from_key(std::string_view key, bool control, bool meta) noexcept;
// MouseEvent.button: 0 main, 1 auxiliary, 2 secondary, 3 back, 4 forward; false for any other.
[[nodiscard]] bool mouse_button_from_dom(int button, MouseButton& out) noexcept;

// WheelEvent's deltas and deltaMode (0 pixels, 1 lines, 2 pages) as notches, positive up and right as the desktop backends report them.
struct Scroll { float x = 0, y = 0; };
[[nodiscard]] Scroll scroll_from_wheel(double delta_x, double delta_y, int delta_mode) noexcept;

// The canvas's CSS box and the device pixel ratio: the drawing buffer in pixels, at least 1 by 1.
void framebuffer_from_css(double css_width, double css_height, double device_pixel_ratio, std::uint32_t& width, std::uint32_t& height) noexcept;

// The Gamepad API's "standard" mapping: 17 buttons and 4 axes, the vertical axes positive down; the engine's are positive up.
constexpr int kStandardButtons = 17;
constexpr int kStandardAxes = 4;
struct StandardPad {
    bool connected = false;
    bool standard = false;  // Gamepad.mapping == "standard"; another mapping's layout is the browser's guess
    int button_count = 0, axis_count = 0;
    double buttons[kStandardButtons] = {};  // GamepadButton.value, 0 to 1
    bool pressed[kStandardButtons] = {};    // GamepadButton.pressed
    double axes[kStandardAxes] = {};
};
[[nodiscard]] GamepadState gamepad_from_standard(const StandardPad& pad) noexcept;
// The USB ids in Gamepad.id: Chrome's "(... Vendor: 054c Product: 09cc)" and Firefox's "054c-09cc-Name"; false when neither form is there.
[[nodiscard]] bool gamepad_ids_from_name(std::string_view id, std::uint16_t& vendor, std::uint16_t& product) noexcept;

}  // namespace jage::platform::web

JAGE_FP_STRICT_END
