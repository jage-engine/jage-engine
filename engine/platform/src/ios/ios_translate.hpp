#pragma once
// What the iOS backend makes of UIKit's touches, presses, orientations and safe area; no UIKit header needed (manual 04, "iOS").
#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/platform/window.hpp"

namespace jage::platform::ios {

// UITouchPhase, UITouchType and UIEventButtonMask (UITouch.h, UIEvent.h); the iOS build asserts each value.
constexpr std::int32_t kPhaseBegan = 0, kPhaseMoved = 1, kPhaseStationary = 2, kPhaseEnded = 3, kPhaseCancelled = 4;
constexpr std::int32_t kPhaseRegionEntered = 5, kPhaseRegionMoved = 6, kPhaseRegionExited = 7;
constexpr std::int32_t kTouchDirect = 0, kTouchIndirect = 1, kTouchPencil = 2, kTouchIndirectPointer = 3;
constexpr std::uint32_t kButtonPrimary = 1u << 0, kButtonSecondary = 1u << 1;
constexpr float kHalfPi = 1.57079632679489661923f;
// UIKeyModifierFlags (UICommand.h); the iOS build asserts each value.
constexpr std::uint32_t kModShift = 1u << 17, kModControl = 1u << 18, kModAlternate = 1u << 19, kModCommand = 1u << 20;

// One UITouch of a touches call, as the view saw it.
struct TouchSample {
    std::uintptr_t touch = 0;  // the UITouch object's identity, the same from its begin to its end
    std::int32_t phase = kPhaseBegan;
    std::int32_t type = kTouchDirect;
    float x = 0, y = 0;          // locationInView: points, origin top left
    float force = 0, maximum_force = 0;  // force and maximumPossibleForce; 0 where the device has no force sensing
    std::uint32_t buttons = 0;   // UIEvent.buttonMask of an indirect pointer's touch
    float major_radius = 0.0f;   // UITouch.majorRadius in points
    float altitude = kHalfPi;    // UITouch.altitudeAngle: pi/2 upright, 0 flat
    float azimuth = 0.0f;        // UITouch.azimuthAngleInView: 0 right (+x), +pi/2 down (+y)
    bool eraser = false;         // recorded/synthetic eraser end; UIKit UITouch reports no eraser
};

// Finger ids, mouse buttons and the events of UIKit's touches; the main thread's own.
class TouchTranslator {
public:
    static constexpr std::size_t kCapacity = 32;
    // Appends the events of one touch: direct touches and the pencil as touches, an indirect pointer as the mouse.
    void translate(const TouchSample& sample, WindowId window, std::vector<Event>& out);
    // A hover of an indirect pointer (UIHoverGestureRecognizer): entered, moved or left at a point.
    void hover(std::int32_t phase, float x, float y, WindowId window, std::vector<Event>& out) const;
    // A scroll of an indirect pointer (UIPanGestureRecognizer for scrolls): the translation since the last call, in points.
    static void scroll(float dx, float dy, WindowId window, std::vector<Event>& out);
    [[nodiscard]] std::size_t held() const noexcept;  // touches and buttons down
    [[nodiscard]] bool pen_in_contact() const noexcept;
    void forget() noexcept;  // the scene ended or resigned: UIKit sends no end for what was down
private:
    struct Slot {
        std::uintptr_t touch = 0;
        std::uint32_t id = 0;
        bool used = false, mouse = false, pen = false;
        std::uint32_t buttons = 0;  // a pointer's buttons down, UIEvent.buttonMask's bits
    };
    Slot* find(std::uintptr_t touch) noexcept;
    Slot* begin(std::uintptr_t touch) noexcept;
    std::array<Slot, kCapacity> slots_{};
};

// The mouse button of one bit of UIEvent.buttonMask: button n is bit n - 1 (primary, secondary, the third button, two more).
constexpr std::uint32_t kMouseButtonBits = 5;
[[nodiscard]] MouseButton button_from_bit(std::uint32_t bit) noexcept;
// A pressure from 0 to 1: force over maximumPossibleForce, 1 where the device reports none (as a desktop touch).
[[nodiscard]] float pressure_from_force(float force, float maximum_force) noexcept;

// USB HID keyboard usages the Key table names (UIKeyboardHIDUsage of UIKeyConstants.h); every other usage goes through as Key::Unknown.
#define JAGE_IOS_KEYS(ROW) \
    ROW(KeyboardA, 0x04, A) ROW(KeyboardB, 0x05, B) ROW(KeyboardC, 0x06, C) ROW(KeyboardD, 0x07, D) ROW(KeyboardE, 0x08, E) ROW(KeyboardF, 0x09, F) \
    ROW(KeyboardG, 0x0A, G) ROW(KeyboardH, 0x0B, H) ROW(KeyboardI, 0x0C, I) ROW(KeyboardJ, 0x0D, J) ROW(KeyboardK, 0x0E, K) ROW(KeyboardL, 0x0F, L) \
    ROW(KeyboardM, 0x10, M) ROW(KeyboardN, 0x11, N) ROW(KeyboardO, 0x12, O) ROW(KeyboardP, 0x13, P) ROW(KeyboardQ, 0x14, Q) ROW(KeyboardR, 0x15, R) \
    ROW(KeyboardS, 0x16, S) ROW(KeyboardT, 0x17, T) ROW(KeyboardU, 0x18, U) ROW(KeyboardV, 0x19, V) ROW(KeyboardW, 0x1A, W) ROW(KeyboardX, 0x1B, X) \
    ROW(KeyboardY, 0x1C, Y) ROW(KeyboardZ, 0x1D, Z) ROW(Keyboard1, 0x1E, D1) ROW(Keyboard2, 0x1F, D2) ROW(Keyboard3, 0x20, D3) ROW(Keyboard4, 0x21, D4) \
    ROW(Keyboard5, 0x22, D5) ROW(Keyboard6, 0x23, D6) ROW(Keyboard7, 0x24, D7) ROW(Keyboard8, 0x25, D8) ROW(Keyboard9, 0x26, D9) ROW(Keyboard0, 0x27, D0) \
    ROW(KeyboardReturnOrEnter, 0x28, Enter) ROW(KeyboardEscape, 0x29, Escape) ROW(KeyboardDeleteOrBackspace, 0x2A, Backspace) ROW(KeyboardTab, 0x2B, Tab) \
    ROW(KeyboardSpacebar, 0x2C, Space) ROW(KeyboardHyphen, 0x2D, Minus) ROW(KeyboardEqualSign, 0x2E, Equal) ROW(KeyboardOpenBracket, 0x2F, LeftBracket) \
    ROW(KeyboardCloseBracket, 0x30, RightBracket) ROW(KeyboardBackslash, 0x31, Backslash) ROW(KeyboardSemicolon, 0x33, Semicolon) \
    ROW(KeyboardQuote, 0x34, Apostrophe) ROW(KeyboardGraveAccentAndTilde, 0x35, GraveAccent) ROW(KeyboardComma, 0x36, Comma) ROW(KeyboardPeriod, 0x37, Period) \
    ROW(KeyboardSlash, 0x38, Slash) ROW(KeyboardCapsLock, 0x39, CapsLock) ROW(KeyboardF1, 0x3A, F1) ROW(KeyboardF2, 0x3B, F2) ROW(KeyboardF3, 0x3C, F3) \
    ROW(KeyboardF4, 0x3D, F4) ROW(KeyboardF5, 0x3E, F5) ROW(KeyboardF6, 0x3F, F6) ROW(KeyboardF7, 0x40, F7) ROW(KeyboardF8, 0x41, F8) ROW(KeyboardF9, 0x42, F9) \
    ROW(KeyboardF10, 0x43, F10) ROW(KeyboardF11, 0x44, F11) ROW(KeyboardF12, 0x45, F12) ROW(KeyboardPrintScreen, 0x46, PrintScreen) \
    ROW(KeyboardScrollLock, 0x47, ScrollLock) ROW(KeyboardPause, 0x48, Pause) ROW(KeyboardInsert, 0x49, Insert) ROW(KeyboardHome, 0x4A, Home) \
    ROW(KeyboardPageUp, 0x4B, PageUp) ROW(KeyboardDeleteForward, 0x4C, Delete) ROW(KeyboardEnd, 0x4D, End) ROW(KeyboardPageDown, 0x4E, PageDown) \
    ROW(KeyboardRightArrow, 0x4F, Right) ROW(KeyboardLeftArrow, 0x50, Left) ROW(KeyboardDownArrow, 0x51, Down) ROW(KeyboardUpArrow, 0x52, Up) \
    ROW(KeypadNumLock, 0x53, NumLock) ROW(KeypadSlash, 0x54, KpDivide) ROW(KeypadAsterisk, 0x55, KpMultiply) ROW(KeypadHyphen, 0x56, KpSubtract) \
    ROW(KeypadPlus, 0x57, KpAdd) ROW(KeypadEnter, 0x58, KpEnter) ROW(Keypad1, 0x59, Kp1) ROW(Keypad2, 0x5A, Kp2) ROW(Keypad3, 0x5B, Kp3) \
    ROW(Keypad4, 0x5C, Kp4) ROW(Keypad5, 0x5D, Kp5) ROW(Keypad6, 0x5E, Kp6) ROW(Keypad7, 0x5F, Kp7) ROW(Keypad8, 0x60, Kp8) ROW(Keypad9, 0x61, Kp9) \
    ROW(Keypad0, 0x62, Kp0) ROW(KeypadPeriod, 0x63, KpDecimal) ROW(KeyboardApplication, 0x65, Menu) ROW(KeypadEqualSign, 0x67, KpEqual) \
    ROW(KeyboardF13, 0x68, F13) ROW(KeyboardF14, 0x69, F14) ROW(KeyboardF15, 0x6A, F15) ROW(KeyboardF16, 0x6B, F16) ROW(KeyboardF17, 0x6C, F17) \
    ROW(KeyboardF18, 0x6D, F18) ROW(KeyboardF19, 0x6E, F19) ROW(KeyboardF20, 0x6F, F20) ROW(KeyboardLeftControl, 0xE0, LeftControl) \
    ROW(KeyboardLeftShift, 0xE1, LeftShift) ROW(KeyboardLeftAlt, 0xE2, LeftAlt) ROW(KeyboardLeftGUI, 0xE3, LeftSuper) \
    ROW(KeyboardRightControl, 0xE4, RightControl) ROW(KeyboardRightShift, 0xE5, RightShift) ROW(KeyboardRightAlt, 0xE6, RightAlt) ROW(KeyboardRightGUI, 0xE7, RightSuper)

[[nodiscard]] Key key_from_usage(std::uint32_t usage) noexcept;
[[nodiscard]] Modifiers modifiers_from_flags(std::uint32_t flags) noexcept;
// A KeyDown or KeyUp of a UIPress with a key: the Key, the HID usage in native_key; false for usage 0, which names no key.
[[nodiscard]] bool translate_press(bool down, std::uint32_t usage, std::uint32_t flags, WindowId window, Event& out) noexcept;

// UIInterfaceOrientation (UIApplication.h) to the platform's; the iOS build asserts each value.
constexpr std::int32_t kInterfacePortrait = 1, kInterfacePortraitUpsideDown = 2, kInterfaceLandscapeRight = 3, kInterfaceLandscapeLeft = 4;
[[nodiscard]] ScreenOrientation orientation_from_interface(std::int32_t interface_orientation) noexcept;
// The UIInterfaceOrientationMask of the names of UISupportedInterfaceOrientations (the bundle's Info.plist, written from
// player.orientations); both landscapes for none or no name it knows.
[[nodiscard]] std::uint32_t orientation_mask(std::span<const std::string_view> names) noexcept;
constexpr std::uint32_t kMaskPortrait = 1u << kInterfacePortrait, kMaskPortraitUpsideDown = 1u << kInterfacePortraitUpsideDown;
constexpr std::uint32_t kMaskLandscapeRight = 1u << kInterfaceLandscapeRight, kMaskLandscapeLeft = 1u << kInterfaceLandscapeLeft;
constexpr std::uint32_t kMaskAll = kMaskPortrait | kMaskPortraitUpsideDown | kMaskLandscapeLeft | kMaskLandscapeRight;
// Whether the scene is asked for the game's orientations: the game lists fewer than four and the scene shows one it does not list.
[[nodiscard]] bool needs_geometry_request(std::int32_t interface_orientation, std::uint32_t mask) noexcept;
// The orientations of a mask as the console names them, "portrait, portrait upside down".
[[nodiscard]] std::string mask_names(std::uint32_t mask);
// The console's lines of a geometry request: asked (at connect, before a sheet), refused with UIKit's error, and the scene's answer.
[[nodiscard]] std::string geometry_request_line(std::uint32_t mask, std::int32_t interface_orientation, std::string_view when);
[[nodiscard]] std::string geometry_refused_line(std::uint32_t mask, std::string_view error);
[[nodiscard]] std::string geometry_answer_line(std::int32_t interface_orientation, std::uint32_t mask, bool locked);

// The view's safeAreaInsets in points, kept inside the view: negative or overlapping insets are cut to its size.
[[nodiscard]] SafeArea safe_area_in_view(float top, float left, float bottom, float right, float width, float height) noexcept;

}  // namespace jage::platform::ios
