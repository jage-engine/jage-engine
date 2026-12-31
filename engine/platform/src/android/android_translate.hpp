#pragma once
// What the Android backend makes of the activity's commands, key events, motion events and asset index; no Android header needed.
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/platform/file.hpp"
#include "jage/platform/window.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::platform::android {

// native_app_glue's APP_CMD_* in its order (android_native_app_glue.h); the Android build asserts each value.
enum class Command : std::int8_t {
    InputChanged, InitWindow, TermWindow, WindowResized, WindowRedrawNeeded, ContentRectChanged, GainedFocus, LostFocus,
    ConfigChanged, LowMemory, Start, Resume, SaveState, Pause, Stop, Destroy
};

// The activity as the platform contract sees it: on screen while started with a surface.
struct Lifecycle {
    bool started = false, resumed = false, focused = false, surface = false, destroyed = false;
    std::uint32_t width = 0, height = 0;  // the surface in pixels; without one its last size, before the first the display's
    float scale = 1.0f;                   // pixels per point, from the display's density
    [[nodiscard]] bool visible() const noexcept { return started && surface; }
};

// The lifecycle as other threads than the window's read it (the loader's boot, the game's code, the splash's thread): a whole copy
// the window's thread publishes after each command, so no reader sees a size of one surface with the state of another.
class PublishedLifecycle {
public:
    void publish(const Lifecycle& life) {
        const std::lock_guard lock(mutex_);
        copy_ = life;
    }
    [[nodiscard]] Lifecycle read() const {
        const std::lock_guard lock(mutex_);
        return copy_;
    }

private:
    mutable std::mutex mutex_;
    Lifecycle copy_;
};

// AConfiguration's density constants (android/configuration.h); the Android build asserts each value.
constexpr std::int32_t kDensityDefault = 0, kDensityMedium = 160, kDensityAny = 0xfffe, kDensityNone = 0xffff;
// Pixels per point: a point is a density-independent pixel, one pixel at 160 dpi; 1 where the configuration names no density.
[[nodiscard]] float dpi_scale_from_density(std::int32_t density) noexcept;

// Whether the display tick at `tick_ns` may start a frame paced to `vblanks` refreshes: the first tick at least that many
// periods after the tick the frame before started at; with no period known yet any newer tick.
[[nodiscard]] constexpr bool tick_starts_frame(std::int64_t tick_ns, std::int64_t frame_tick_ns, std::int64_t period_ns, int vblanks) noexcept {
    if (tick_ns <= frame_tick_ns) return false;
    return period_ns <= 0 || tick_ns >= frame_tick_ns + vblanks * period_ns - period_ns / 2;
}
// The tick such a frame starts at between callbacks: `vblanks` periods on, or after an overrun the first tick on that cadence
// whose callback (`delay_ns` after it) is not past at `now_ns`.
[[nodiscard]] constexpr std::int64_t predicted_tick(std::int64_t frame_tick_ns, std::int64_t period_ns, int vblanks, std::int64_t now_ns, std::int64_t delay_ns) noexcept {
    std::int64_t tick = frame_tick_ns + vblanks * period_ns;
    if (period_ns > 0 && tick + delay_ns < now_ns) tick += (now_ns - delay_ns - tick + period_ns - 1) / period_ns * period_ns;
    return tick;
}
// The display's period two callback ticks measure: their distance over the whole periods of `period_ns` it spans.
[[nodiscard]] constexpr std::int64_t measured_period(std::int64_t from_ns, std::int64_t to_ns, std::int64_t period_ns) noexcept {
    const std::int64_t n = period_ns > 0 ? (to_ns - from_ns + period_ns / 2) / period_ns : 0;
    return n > 0 ? (to_ns - from_ns) / n : period_ns;
}
// Unwraps a 32-bit choreographer tick around `now_ns` (exact while within 2.14 s of `now_ns`).
[[nodiscard]] std::int64_t unwrap_tick32(std::int32_t tick_ns, std::int64_t now_ns) noexcept;
// Unwraps AChoreographer_postFrameCallback's `long` tick to 64-bit monotonic ns (unchanged on 64-bit long, unwrapped on 32-bit).
[[nodiscard]] std::int64_t unwrap_tick(long tick_ns, std::int64_t now_ns) noexcept;
// Converts Display.getRefreshRate() Hz into a period in ns; 0 when the rate is missing or out of range.
[[nodiscard]] std::int64_t period_ns_from_refresh_hz(float hz) noexcept;

// Applies one command; `width` and `height` are the surface's size after it (0 without one), `scale` the density's
// pixels per point after it. Appends the window's events.
void apply_command(Lifecycle& state, Command command, std::uint32_t width, std::uint32_t height, float scale, WindowId window, std::vector<Event>& out);
// A window without a surface takes the display's size, the configuration's screen in points: one a surface left stays until the display turns.
void apply_display(Lifecycle& state, std::int32_t width_points, std::int32_t height_points) noexcept;
// The event a window created while the activity is not on screen starts with.
[[nodiscard]] bool initial_event(const Lifecycle& state, WindowId window, Event& out);
// One activity's side of the window: its own lifecycle and, until its game begins, the events its commands made.
struct Activity {
    Lifecycle life;
    std::vector<Event> held;
    bool running = false;
};
// Applies one of its commands: the events reach `out` while its game runs, before that they wait in `held`.
void apply_activity_command(Activity& activity, Command command, std::uint32_t width, std::uint32_t height, float scale, WindowId window, std::vector<Event>& out);
// Its game begins: what an earlier activity left in the queue (its destroy's Quit among it) is applied and dropped, so the input core
// holds none of its keys or fingers and the new game does not end at its first poll; then the held events are queued in order.
void begin_game(Activity& activity);

// The activities whose android_main runs in the process, in the order they came: the first holds the turn, so one game runs at a
// time and a later activity's game begins once every earlier android_main has returned. Any thread.
class ActivityTurns {
public:
    void arrive(const void* activity);
    void leave(const void* activity);
    [[nodiscard]] bool holds(const void* activity) const;

private:
    mutable std::mutex mutex_;
    std::vector<const void*> order_;
};
// The shell's window insets in pixels (left, top, right, bottom) as the safe area in points, kept inside the window.
[[nodiscard]] SafeArea safe_area_from_insets(const std::int32_t (&pixels)[4], const Lifecycle& state) noexcept;
// The display's rotation (Surface.ROTATION_*) in UIKit's names, from the natural orientation the display's shape gives; Unknown outside 0 to 3.
[[nodiscard]] ScreenOrientation orientation_from_rotation(std::int32_t rotation, bool display_wide) noexcept;

// What the shell's jageInsets last gave, published from the UI thread and read by window_state; rotation -1 before the first call.
struct ShellView {
    std::int32_t insets[4] = {0, 0, 0, 0};  // pixels: left, top, right, bottom
    std::int32_t rotation = -1;
    bool display_wide = false;
};
class PublishedShellView {
public:
    void publish(const ShellView& view) {
        const std::lock_guard lock(mutex_);
        copy_ = view;
    }
    [[nodiscard]] ShellView read() const {
        const std::lock_guard lock(mutex_);
        return copy_;
    }

private:
    mutable std::mutex mutex_;
    ShellView copy_;
};
// The safe area and the orientation window_state reports for the shell's last view of a window in `state`.
void apply_shell_view(const ShellView& view, const Lifecycle& state, WindowState& out) noexcept;

// Android key codes the Key table names (AKEYCODE_* of android/keycodes.h); every other code goes through as Key::Unknown.
#define JAGE_ANDROID_KEYS(ROW) \
    ROW(BACK, 4, Escape) ROW(0, 7, D0) ROW(1, 8, D1) ROW(2, 9, D2) ROW(3, 10, D3) ROW(4, 11, D4) ROW(5, 12, D5) ROW(6, 13, D6) ROW(7, 14, D7) \
    ROW(8, 15, D8) ROW(9, 16, D9) ROW(DPAD_UP, 19, Up) ROW(DPAD_DOWN, 20, Down) ROW(DPAD_LEFT, 21, Left) ROW(DPAD_RIGHT, 22, Right) \
    ROW(A, 29, A) ROW(B, 30, B) ROW(C, 31, C) ROW(D, 32, D) ROW(E, 33, E) ROW(F, 34, F) ROW(G, 35, G) ROW(H, 36, H) ROW(I, 37, I) ROW(J, 38, J) \
    ROW(K, 39, K) ROW(L, 40, L) ROW(M, 41, M) ROW(N, 42, N) ROW(O, 43, O) ROW(P, 44, P) ROW(Q, 45, Q) ROW(R, 46, R) ROW(S, 47, S) ROW(T, 48, T) \
    ROW(U, 49, U) ROW(V, 50, V) ROW(W, 51, W) ROW(X, 52, X) ROW(Y, 53, Y) ROW(Z, 54, Z) ROW(COMMA, 55, Comma) ROW(PERIOD, 56, Period) \
    ROW(ALT_LEFT, 57, LeftAlt) ROW(ALT_RIGHT, 58, RightAlt) ROW(SHIFT_LEFT, 59, LeftShift) ROW(SHIFT_RIGHT, 60, RightShift) \
    ROW(TAB, 61, Tab) ROW(SPACE, 62, Space) ROW(ENTER, 66, Enter) ROW(DEL, 67, Backspace) ROW(GRAVE, 68, GraveAccent) ROW(MINUS, 69, Minus) \
    ROW(EQUALS, 70, Equal) ROW(LEFT_BRACKET, 71, LeftBracket) ROW(RIGHT_BRACKET, 72, RightBracket) ROW(BACKSLASH, 73, Backslash) \
    ROW(SEMICOLON, 74, Semicolon) ROW(APOSTROPHE, 75, Apostrophe) ROW(SLASH, 76, Slash) ROW(MENU, 82, Menu) ROW(PAGE_UP, 92, PageUp) \
    ROW(PAGE_DOWN, 93, PageDown) ROW(ESCAPE, 111, Escape) ROW(FORWARD_DEL, 112, Delete) ROW(CTRL_LEFT, 113, LeftControl) \
    ROW(CTRL_RIGHT, 114, RightControl) ROW(CAPS_LOCK, 115, CapsLock) ROW(SCROLL_LOCK, 116, ScrollLock) ROW(META_LEFT, 117, LeftSuper) \
    ROW(META_RIGHT, 118, RightSuper) ROW(SYSRQ, 120, PrintScreen) ROW(BREAK, 121, Pause) ROW(MOVE_HOME, 122, Home) ROW(MOVE_END, 123, End) \
    ROW(INSERT, 124, Insert) ROW(F1, 131, F1) ROW(F2, 132, F2) ROW(F3, 133, F3) ROW(F4, 134, F4) ROW(F5, 135, F5) ROW(F6, 136, F6) \
    ROW(F7, 137, F7) ROW(F8, 138, F8) ROW(F9, 139, F9) ROW(F10, 140, F10) ROW(F11, 141, F11) ROW(F12, 142, F12) ROW(NUM_LOCK, 143, NumLock) \
    ROW(NUMPAD_0, 144, Kp0) ROW(NUMPAD_1, 145, Kp1) ROW(NUMPAD_2, 146, Kp2) ROW(NUMPAD_3, 147, Kp3) ROW(NUMPAD_4, 148, Kp4) \
    ROW(NUMPAD_5, 149, Kp5) ROW(NUMPAD_6, 150, Kp6) ROW(NUMPAD_7, 151, Kp7) ROW(NUMPAD_8, 152, Kp8) ROW(NUMPAD_9, 153, Kp9) \
    ROW(NUMPAD_DIVIDE, 154, KpDivide) ROW(NUMPAD_MULTIPLY, 155, KpMultiply) ROW(NUMPAD_SUBTRACT, 156, KpSubtract) \
    ROW(NUMPAD_ADD, 157, KpAdd) ROW(NUMPAD_DOT, 158, KpDecimal) ROW(NUMPAD_ENTER, 160, KpEnter) ROW(NUMPAD_EQUALS, 161, KpEqual)

// The input constants the translation reads (android/input.h); the Android build asserts each value.
constexpr std::int32_t kKeyActionDown = 0, kKeyActionUp = 1;
constexpr std::int32_t kMetaShift = 0x01, kMetaAlt = 0x02, kMetaCtrl = 0x1000, kMetaMeta = 0x10000;
constexpr std::int32_t kMotionActionMask = 0xff, kMotionPointerIndexMask = 0xff00, kMotionPointerIndexShift = 8;
constexpr std::int32_t kMotionDown = 0, kMotionUp = 1, kMotionMove = 2, kMotionCancel = 3, kMotionPointerDown = 5, kMotionPointerUp = 6;
constexpr std::int32_t kMotionHoverMove = 7, kMotionHoverEnter = 9, kMotionHoverExit = 10;
constexpr std::int32_t kAxisOrientation = 8, kAxisTilt = 25;
constexpr std::int32_t kToolTypeUnknown = 0, kToolTypeFinger = 1, kToolTypeStylus = 2, kToolTypeMouse = 3, kToolTypeEraser = 4;
constexpr std::int32_t kButtonStylusPrimary = 1 << 5, kButtonStylusSecondary = 1 << 6;
constexpr std::int32_t kSourceTouchscreen = 0x00001002, kSourceStylus = 0x00004002;
constexpr std::int32_t kKeycodeVolumeUp = 24, kKeycodeVolumeDown = 25, kKeycodeVolumeMute = 164;
constexpr std::int32_t kKeycodeBack = 4;

[[nodiscard]] Key key_from_keycode(std::int32_t keycode) noexcept;
[[nodiscard]] Modifiers modifiers_from_meta(std::int32_t meta) noexcept;

struct KeyInput {
    std::int32_t action = kKeyActionDown;
    std::int32_t keycode = 0;
    std::int32_t meta = 0;
    std::int32_t repeat = 0;  // AKeyEvent_getRepeatCount
};
// A KeyDown or KeyUp with the Key and the raw code in native_key, Back flagged; false for what the contract has no event for.
[[nodiscard]] bool translate_key(const KeyInput& in, WindowId window, Event& out) noexcept;
// The system keeps acting on these after the game saw them: the volume keys.
[[nodiscard]] bool key_goes_on_to_the_system(std::int32_t keycode) noexcept;

struct PointerSample {
    std::int32_t id = 0;  // AMotionEvent_getPointerId
    float x = 0, y = 0;   // pixels in the window
    float pressure = 1.0f;
    std::int32_t tool_type = kToolTypeUnknown;     // AMotionEvent_getToolType
    float touch_major = 0.0f, touch_minor = 0.0f;  // contact ellipse axes in pixels
    float tilt = 0.0f;                             // AMOTION_EVENT_AXIS_TILT, radians [0, pi/2] from vertical
    float orientation = 0.0f;                      // AMOTION_EVENT_AXIS_ORIENTATION, radians (0 up, +pi/2 right, +-pi down)
};
struct MotionInput {
    std::int32_t action = kMotionDown;  // AMotionEvent_getAction: the masked action and the pointer index
    std::int32_t source = kSourceTouchscreen;
    std::span<const PointerSample> pointers;
    float scale = 1.0f;  // pixels per point: the events carry points
    std::int32_t button_state = 0;                 // AMotionEvent_getButtonState
    std::span<const PointerSample> history;        // flat [history_count * pointers.size()] oldest to newest (MOVE only)
    std::size_t history_count = 0;
};
// Touch and stylus events of a motion event; false for another source or non-stylus hover, which goes on to the system.
[[nodiscard]] bool translate_motion(const MotionInput& in, WindowId window, std::vector<Event>& out);

// The player's command line: "jage", then the intent's jage.args in order, at most kMaxIntentArguments, am's "\," as ",", when the app is
// debuggable or the runtime trusts the development manifest key; a release-keyed runtime ignores them all (manual 04, "Entry").
inline constexpr std::size_t kMaxIntentArguments = 256;
[[nodiscard]] std::vector<std::string> command_line(std::span<const std::string> intent_arguments, bool debuggable, bool development_key);

// The APK's file list (assets/jage-assets.idx, one relative path per line): directories and listings the asset manager cannot give.
class AssetIndex {
public:
    static constexpr std::size_t kMaxEntries = 1u << 20;
    static constexpr std::size_t kMaxPath = 1024;
    [[nodiscard]] bool parse(std::string_view text, std::string& error);  // refuses absolute paths, "." and ".." parts, an overlong path or list
    [[nodiscard]] bool has_file(std::string_view relative) const;
    [[nodiscard]] bool has_directory(std::string_view relative) const;  // "" is the root
    // The entries right below a directory, sorted by name; sizes stay 0, files the caller can stat
    [[nodiscard]] bool list(std::string_view relative, std::vector<FileInfo>& out) const;
    [[nodiscard]] std::size_t size() const noexcept { return files_.size(); }
private:
    std::vector<std::string> files_;        // sorted
    std::vector<std::string> directories_;  // sorted, every parent of a file
};

}  // namespace jage::platform::android

JAGE_FP_STRICT_END
