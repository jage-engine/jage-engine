#pragma once
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::platform {

// Native windows with a surface the RHI creates a swapchain on; events are pulled per frame by `poll_events`.
enum class Key : std::uint16_t {
    Unknown = 0, Space, Apostrophe, Comma, Minus, Period, Slash, D0, D1, D2, D3, D4, D5, D6, D7, D8, D9,
    Semicolon, Equal, A, B, C, D, E, F, G, H, I, J, K, L, M, N, O, P, Q, R, S, T, U, V, W, X, Y, Z,
    LeftBracket, Backslash, RightBracket, GraveAccent, Escape, Enter, Tab, Backspace, Insert, Delete,
    Right, Left, Down, Up, PageUp, PageDown, Home, End, CapsLock, ScrollLock, NumLock, PrintScreen, Pause,
    F1, F2, F3, F4, F5, F6, F7, F8, F9, F10, F11, F12, F13, F14, F15, F16, F17, F18, F19, F20,
    Kp0, Kp1, Kp2, Kp3, Kp4, Kp5, Kp6, Kp7, Kp8, Kp9, KpDecimal, KpDivide, KpMultiply, KpSubtract, KpAdd, KpEnter, KpEqual,
    LeftShift, LeftControl, LeftAlt, LeftSuper, RightShift, RightControl, RightAlt, RightSuper, Menu, Count
};

enum class MouseButton : std::uint8_t { Left, Right, Middle, Button4, Button5, Count };

using WindowId = std::uint32_t;

// Touch: a finger id is unique while the finger is down. Indirect touches are trackpad fingers (no screen under them).
enum class TouchPhase : std::uint8_t { Began, Moved, Ended, Cancelled, Stationary };
enum class PointerKind : std::uint8_t { Mouse, Touch, Pen };
constexpr std::uint32_t kMaxTouches = 10;

enum class EventType : std::uint8_t {
    None, WindowClose, WindowResize, WindowFocus, WindowBlur, WindowMoved, WindowDpiChanged,
    KeyDown, KeyUp, Text, MouseMove, MouseDown, MouseUp, MouseScroll, MouseEnter, MouseLeave,
    GamepadConnected, GamepadDisconnected, Quit,
    TouchBegan, TouchMoved, TouchEnded, TouchCancelled, Motion,
    WindowMinimize, WindowRestore,  // iconified to the dock or taskbar, and back
    LowMemory,  // the system runs short of memory: drop what can be loaded again
    Suspending, Resumed,  // the process is about to stop running for an unknown time, and runs again (application.hpp, "suspension")
    DeviceClassChanged, KeyboardLayoutChanged,  // active prompt device class or keyboard layout changed (manual 04, "Device classes")
    PenHover, PenLeave,  // stylus in proximity without surface contact, and leaving proximity
    FileDragMove, FileDragLeave, FileDrop,  // files of another program dragged over a window that takes them (desktop.hpp)
    WindowExposed  // Linux without a compositor: a covered part shows again and holds nothing until the next picture
};

// What a player holds, by the labels printed on it: what prompts follow (manual 04, "Device classes").
enum class DeviceClass : std::uint8_t {
    None, KeyboardMouse, Touch,
    GamepadGeneric,          // a pad the platform cannot tell more about
    GamepadLetters,          // four letters, south is A
    GamepadShapes,           // four geometric shapes
    GamepadLettersMirrored,  // four letters, south is B
    Handheld,                // the handheld with the letter family's labels and its own extra controls
    PlatformOwn,             // an external platform's own pad; GamepadInfo::variant tells its kinds apart
    Count
};

struct Modifiers { bool shift = false, control = false, alt = false, super = false; };

struct Event {
    EventType type = EventType::None;
    std::uint32_t window = 0;     // WindowId
    Key key = Key::Unknown;       // the key's place, named as a US layout prints it
    Key printed = Key::Unknown;   // KeyDown, KeyUp of a desktop window: printed_key(key) when it was pressed; Unknown for an injected event
    std::uint32_t native_key = 0;  // KeyDown, KeyUp: the platform's own key code where the backend gives one (Android's KeyEvent code)
    bool repeat = false;
    bool back = false;            // KeyDown, KeyUp: Android's Back, which arrives as Escape (manual 04, "Back")
    Modifiers mods;
    std::uint32_t codepoint = 0;  // Text
    float x = 0, y = 0;           // MouseMove, MouseDown, MouseUp: window coordinates in points; MouseScroll: delta
    MouseButton button = MouseButton::Left;
    std::uint32_t width = 0, height = 0;  // WindowResize: framebuffer size in pixels
    float dpi_scale = 1.0f;       // WindowResize, WindowDpiChanged
    std::uint32_t gamepad = 0;    // GamepadConnected, GamepadDisconnected: the slot; DeviceClassChanged: the slot when a pad
    std::uint32_t touch = 0;      // Touch*: the finger or pen contact id; x and y are window coordinates in points
    float pressure = 1.0f;        // Touch*, Pen*: 0 to 1 (0 on hover or lift)
    float radius = 0.0f;          // Touch*, Pen*: contact radius in window points (0 when unknown)
    float tilt_x = 0.0f;          // Pen*: normalized tilt along screen +x (-1 left to +1 right)
    float tilt_y = 0.0f;          // Pen*: normalized tilt along screen +y (-1 top to +1 bottom)
    PointerKind pointer_kind = PointerKind::Touch;  // Touch*, Pen*, Mouse*: device family
    bool eraser = false;          // Pen*: inverted eraser end active
    bool barrel = false;          // Pen*: barrel side button held
    bool upper = false;           // Pen*: the second side button held
    float turn = 0.0f;            // Pen*: radians around its own axis, clockwise from above, 0 to 2 pi; 0 for a pen that does not say
    std::uint32_t tablet = 0;     // Pen*: the tablet it came from, a pen_tablet() of pen.hpp; 0 when the system names none
    bool pen_stays = false;       // WindowBlur: the window system goes on telling of a pen that is down
    bool indirect = false;        // Touch*: a trackpad finger
    bool injected = false;        // queued by inject.hpp, not by the window system: it does not depend on the window's focus
    bool contained = false;       // injected under a ContainedInput: for the game alone, a host drops what the game does not take
    bool session_end = false;     // Quit: a logoff or shutdown the window system does not let the game refuse
    bool relative = false;        // MouseMove: x and y are motion, the cursor is captured; the input core sets it
    bool start = false;           // MouseMove: a place no motion leads to; the input core sets it
    std::int64_t slept_ns = 0;    // Resumed: the nanoseconds the system slept or the app was in the background
    DeviceClass device_class = DeviceClass::None;  // DeviceClassChanged: the new active class
};

struct WindowDesc {
    std::string_view title = "JAGE";
    std::uint32_t width = 1280, height = 720;  // points
    bool positioned = false;  // true: place top-left at (x, y) in desktop screen coordinates instead of OS default
    std::int32_t x = 0, y = 0;
    bool resizable = true;
    bool visible = true;
    bool high_dpi = true;
    bool system_menu_keys = true;  // Windows: Alt+Space opens the window's system menu, which holds the program while it is open; false (a game window): the keys are input alone
    bool click_through = false;  // the click that makes the window key also reaches it (a game window; an editor window only takes the focus)
    // Fill colour before the first present (display-encoded sRGB, 0 to 1): the splash background.
    float background[3] = {0.0f, 0.0f, 0.0f};
    // iOS: the drawable's pixels per point are the display's times this (player.drawable_scale); other platforms take no notice of it
    float drawable_scale = 1.0f;
    // A view the operating system hands over (an NSView on macOS, a parent HWND on Windows): the window fills it as a child (manual 04, "Hosted windows").
    void* host = nullptr;
    // A borderless window over every display, above the menu bar and the taskbar (a screensaver's full-screen run); Linux opens a plain window.
    bool cover_displays = false;
};
// The drawable scale's range: a share of the display's pixels per point from 0.25 to 1.
constexpr float kDrawableScaleLowest = 0.25f;
[[nodiscard]] constexpr bool valid_drawable_scale(float scale) noexcept { return scale >= kDrawableScaleLowest && scale <= 1.0f; }
[[nodiscard]] constexpr bool valid_drawable_scale(double scale) noexcept { return scale >= static_cast<double>(kDrawableScaleLowest) && scale <= 1.0; }

// A swapchain's images from a consumer instead of a window: a video encoder's pixel buffers (manual 08, "Frame sinks").
class FrameSink {
public:
    virtual ~FrameSink() = default;
    // A free image the consumer owns (macOS: a retained, IOSurface-backed 32BGRA CVPixelBufferRef); null while every image is out.
    [[nodiscard]] virtual void* acquire() = 0;
    // The GPU finished drawing `image` (any thread): it goes to the consumer with its time, -1 when none was set.
    virtual void present(void* image, std::int64_t time_ns) = 0;
    // `image` goes back undrawn.
    virtual void discard(void* image) = 0;
};

// What the RHI consumes: CAMetalLayer on macOS, HWND on Windows, wl_surface or X window plus display on Linux; or a frame sink.
struct NativeSurface {
    void* layer_or_hwnd = nullptr;
    void* display = nullptr;
    FrameSink* sink = nullptr;
};

[[nodiscard]] bool init();          // once per process; false when there is no display (headless)
void shutdown() noexcept;  // closes every window; on macOS and Windows the window system and its pads are not polled again before the next init()
[[nodiscard]] bool has_display() noexcept;

[[nodiscard]] WindowId create_window(const WindowDesc& desc);  // 0 on failure
void destroy_window(WindowId id) noexcept;
[[nodiscard]] bool window_hosted(WindowId id) noexcept;  // the window lives in a host's view (WindowDesc::host)
// A host handle as a command line names it: decimal or 0x hexadecimal, never 0; false for anything else.
[[nodiscard]] bool parse_host_handle(std::string_view text, void*& out) noexcept;
[[nodiscard]] bool hosted_windows_supported() noexcept;  // macOS and Windows
// The display paces the window's presents: false for no window and for one of which the system says nothing is seen.
[[nodiscard]] bool display_paces(WindowId id);
void set_window_title(WindowId id, std::string_view title);
void set_window_size(WindowId id, std::uint32_t width, std::uint32_t height);
void set_window_position(WindowId id, std::int32_t x, std::int32_t y);  // top-left in desktop coordinates (same space as WindowState and DisplayInfo)
void framebuffer_size(WindowId id, std::uint32_t& width, std::uint32_t& height) noexcept;  // pixels
[[nodiscard]] float dpi_scale(WindowId id) noexcept;
[[nodiscard]] NativeSurface native_surface(WindowId id) noexcept;
// Runs on the polling thread while a window's surface is still valid, right before the system takes it (Android); the RHI drops its swapchain there.
using SurfaceLostHandler = void (*)(WindowId id, void* user);
void set_surface_lost_handler(SurfaceLostHandler handler, void* user) noexcept;
// The first show of a window puts it in front of the other windows and asks the system for the foreground, which the system
// gives or refuses (WindowState tells); a later show only orders it to the front and takes no focus (manual 04, window.hpp).
void show_window(WindowId id, bool show);
// The interface's orientation in UIKit's names (LandscapeLeft: the device turned a quarter clockwise from portrait, its home side on the left);
// Unknown where the platform reports none (the desktop).
enum class ScreenOrientation : std::uint8_t { Unknown, Portrait, PortraitUpsideDown, LandscapeLeft, LandscapeRight };
// Insets from the window's edges in points that system bars, rounded corners or a camera housing cover; zero where nothing does.
struct SafeArea { float left = 0, top = 0, right = 0, bottom = 0; };
// What the window system says of a window: on screen, the key window of the active application, how much of it is seen.
struct WindowState {
    bool visible = false;     // ordered in
    bool key = false;         // it has the keyboard focus
    bool app_active = false;  // its application is the active one (Windows: it is the foreground window)
    bool occluded = false;    // nothing of it is seen (macOS occlusionState; false where the system does not tell)
    std::int32_t x = 0, y = 0;            // top-left in desktop coordinates
    std::uint32_t width = 0, height = 0;  // points
    float scale = 1.0f;
    std::string display;      // the display's name
    SafeArea safe_area;       // iOS: the view's safeAreaInsets; Android: the shell's bar and cutout insets; zero elsewhere
    ScreenOrientation orientation = ScreenOrientation::Unknown;
};
[[nodiscard]] bool window_state(WindowId id, WindowState& out);  // false: no such window
[[nodiscard]] inline SafeArea safe_area_insets(WindowId id) {
    WindowState state;
    return id != 0 && window_state(id, state) ? state.safe_area : SafeArea{};
}
void set_window_background(WindowId id, float r, float g, float b);  // the pre-present fill of WindowDesc::background
void focus_window(WindowId id);
[[nodiscard]] bool window_focused(WindowId id) noexcept;  // the window has the keyboard focus
void set_input_needs_focus(WindowId id, bool needs);  // a game window: what the window system sends for it while it has no focus is dropped
// true (default): while every focus-gated window is blurred, hardware gamepads read at rest.
void set_ignore_unfocused_gamepads(bool ignore) noexcept;
[[nodiscard]] bool ignore_unfocused_gamepads() noexcept;
void suspend_input(bool suspended);  // a splash covers the game: what is held is let go, the window system's input is dropped, hardware pads rest
// Tells the platform whether a password field holds input focus on `id` (macOS secure event input, Windows IME, mobile secure keyboard).
void set_secure_text_input(WindowId id, bool enabled);
[[nodiscard]] bool secure_text_input_active(WindowId id = 0) noexcept;
[[nodiscard]] std::uint32_t secure_text_input_balance() noexcept;  // net native enables held by this process (0 when none)
void secure_text_input_counts(std::uint64_t& enables, std::uint64_t& disables) noexcept;

// How a window covers its display: framed, zoomed to the work area, borderless over the display (macOS: its full-screen space),
// or the display switched to the window's size (Windows; elsewhere the borderless one).
enum class WindowMode : std::uint8_t { Windowed, Maximized, FullScreenWindow, ExclusiveFullScreen };
struct DisplayResolution {
    std::uint32_t width = 0, height = 0;  // pixels
    float refresh_hz = 0;
};
// width and height in pixels: the window's size, the display mode of an exclusive one; 0 keeps the current size
void set_window_mode(WindowId id, WindowMode mode, std::uint32_t width = 0, std::uint32_t height = 0);
[[nodiscard]] WindowMode window_mode(WindowId id) noexcept;
// the display modes of the window's display, smallest first, each size and rate once
[[nodiscard]] std::vector<DisplayResolution> display_resolutions(WindowId id);
// Usable work area of every connected display, primary first, in desktop top-left coordinates.
struct DisplayInfo {
    std::string name;
    std::int32_t x = 0, y = 0;
    std::uint32_t width = 0, height = 0;
    float scale = 1.0f;
    bool primary = false;
};
[[nodiscard]] std::vector<DisplayInfo> displays();

// Where a window stands with the title bar and borders of the system around its content.
struct WindowPlace {
    std::int32_t x = 0, y = 0;            // the outer top-left corner in desktop coordinates, which set_window_position sets
    std::uint32_t width = 0, height = 0;  // the content in points
    std::int32_t left = 0, top = 0, right = 0, bottom = 0;  // the system's part on each side, in desktop coordinates
    float units = 1.0f;                   // desktop coordinates per point: the scale on Windows and X11, 1 on macOS
    bool framed = true;                   // false: the window manager has not said yet what it puts around the window (X11)
};
[[nodiscard]] bool window_place(WindowId id, WindowPlace& out);  // false: no such window, a hosted one, or a system that places no windows
// `wanted` as large as there is room in the work area of the display that shows most of it, else of the primary one; `keep_shape`: a smaller one keeps its width to height.
[[nodiscard]] WindowPlace fit_window(const WindowPlace& wanted, std::span<const DisplayInfo> displays, bool keep_shape = false);
// Gives a framed window that content in points (0: what it has) as fit_window has it; false: only its size, ask again once its window manager has framed it.
[[nodiscard]] bool fit_to_work_area(WindowId id, std::uint32_t width, std::uint32_t height, bool keep_shape = false);

// Pulls every pending event into `out` (cleared first), once per frame on the main thread; returns the count.
std::size_t poll_events(std::vector<Event>& out);
// Main thread: blocks until an OS or injected event is pending, wake_events is called or `timeout_seconds` pass; poll_events then reads.
void wait_events(double timeout_seconds);
void wake_events() noexcept;  // any thread: the current or next wait_events returns at once

// Immediate input state after the last poll.
[[nodiscard]] bool key_down(Key k) noexcept;
[[nodiscard]] bool mouse_down(MouseButton b) noexcept;
void mouse_position(WindowId id, float& x, float& y) noexcept;
[[nodiscard]] bool pointer_position(WindowId id, float& x, float& y) noexcept;  // where the window's events last placed its pointer, in points; false before the first
[[nodiscard]] bool cursor_captured(WindowId id) noexcept;
// The input frame: what the last poll changed (Input System's wasPressedThisFrame and wasReleasedThisFrame, the frame's scroll,
// motion and text). Every poll_events starts a new one, so a key pressed and released between two polls reads as both.
[[nodiscard]] bool key_pressed(Key k) noexcept;
[[nodiscard]] bool key_released(Key k) noexcept;
[[nodiscard]] bool any_key_down() noexcept;
[[nodiscard]] bool any_key_pressed() noexcept;
[[nodiscard]] bool any_key_released() noexcept;
// A key by the platform's own code (Event::native_key), also one the Key table does not name, such as a device's programmable key.
[[nodiscard]] bool native_key_down(std::uint32_t code) noexcept;
[[nodiscard]] bool native_key_pressed(std::uint32_t code) noexcept;
[[nodiscard]] bool native_key_released(std::uint32_t code) noexcept;
[[nodiscard]] bool mouse_pressed(MouseButton b) noexcept;
[[nodiscard]] bool mouse_released(MouseButton b) noexcept;
void frame_scroll(float& x, float& y) noexcept;      // the scroll deltas of the frame's MouseScroll events, summed
void frame_motion(float& dx, float& dy) noexcept;    // the pointer's motion over the frame's MouseMove events, in points
void restart_pointer_motion() noexcept;              // a reader begins here: the frame's motion is 0 and no motion leads to the next place
[[nodiscard]] std::string_view frame_text() noexcept;  // main-thread only (asserted in debug); off-thread callers use frame_text_copy()
[[nodiscard]] std::string frame_text_copy();           // thread-safe copy of the frame's Text events as UTF-8
[[nodiscard]] std::span<const Event> frame_events() noexcept;  // the events of the last poll in their order, every window's
// The label the current keyboard layout prints on a key ("A", "Ü" on a German layout), else its English name ("Escape", "Left Shift").
[[nodiscard]] std::string key_label(Key k);
// The key a shortcut goes by: the one whose US label the current layout prints at this place, else the place itself (manual 04).
[[nodiscard]] Key printed_key(Key place);
[[nodiscard]] inline Key shortcut_key(const Event& e) noexcept { return e.printed != Key::Unknown ? e.printed : e.key; }
[[nodiscard]] std::string shortcut_key_label(Key k);  // what the current layout prints on the key that runs a shortcut of `k`
[[nodiscard]] std::string keyboard_layout();  // the current layout's id, empty when the platform has none
void set_cursor_visible(bool visible);
// How a window holds the cursor: free, locked (hidden and pinned, MouseMove carries relative motion) or confined to the window.
enum class CursorMode : std::uint8_t { None, Locked, Confined };
// What the window wants: in force while it has the focus, let go when it loses it and taken again on its return; window 0 only turns its moves relative.
void set_cursor_mode(WindowId id, CursorMode mode, bool visible = true);
[[nodiscard]] CursorMode cursor_mode(WindowId id, bool* visible = nullptr) noexcept;  // what was asked for, in force or not
void set_cursor_captured(WindowId id, bool captured);  // relative mouse mode for cameras: MouseMove carries motion, cursor_captured says so
// Cursor shape a window displays beside visibility and capture (manual 04, "Cursor").
enum class CursorShape : std::uint8_t {
    Arrow = 0,
    Text,
    Hand,
    ResizeHorizontal,
    ResizeVertical,
    ResizeDiagNWSE,
    ResizeDiagNESW,
    Move,
    NotAllowed,
    Crosshair,
    Pen,  // drawing freehand; a platform without the picture shows Crosshair, for Pin too
    Pin,
    Count
};
void set_cursor_shape(WindowId id, CursorShape shape);
[[nodiscard]] CursorShape cursor_shape(WindowId id) noexcept;  // the shape in force for `id` (Arrow by default)

// Gamepads: up to 8, polled state (XInput and Raw Input, GameController, evdev, Android's input devices); virtual gamepads of inject.hpp take the lowest free slots (from 0 up).
constexpr std::uint32_t kMaxGamepads = 8;
constexpr std::uint32_t kNoGamepad = 0xFFFFFFFFu;
enum class GamepadButton : std::uint8_t { A, B, X, Y, LeftBumper, RightBumper, Back, Start, Guide, LeftStick, RightStick, DpadUp, DpadRight, DpadDown, DpadLeft, Count };
enum class GamepadAxis : std::uint8_t { LeftX, LeftY, RightX, RightY, LeftTrigger, RightTrigger, Count };
struct GamepadState {
    bool connected = false;
    bool buttons[static_cast<int>(GamepadButton::Count)] = {};
    float axes[static_cast<int>(GamepadAxis::Count)] = {};
};
[[nodiscard]] const GamepadState& gamepad(std::uint32_t index) noexcept;  // main-thread only (asserted in debug); off-thread callers use gamepad_snapshot()
[[nodiscard]] GamepadState gamepad_snapshot(std::uint32_t index) noexcept;
[[nodiscard]] bool gamepad_pressed(std::uint32_t index, GamepadButton b) noexcept;   // went down in the last poll
[[nodiscard]] bool gamepad_released(std::uint32_t index, GamepadButton b) noexcept;
void set_gamepad_rumble(std::uint32_t index, float low, float high);  // motor strengths 0 to 1: low is the heavy (left) motor, high the light (right) one
void stop_gamepad_rumble();  // of the pads whose last strength is not 0; no call to the system when none rumbles

// Joysticks: sticks the gamepad backend does not claim, one device never in both lists (manual 04, "Joysticks"); up to 8, polled.
constexpr std::uint32_t kMaxJoysticks = 8;
constexpr std::uint32_t kNoJoystick = 0xFFFFFFFFu;
constexpr std::uint32_t kMaxJoystickButtons = 16;
struct JoystickState {
    bool connected = false;
    float stick_x = 0.0f, stick_y = 0.0f;  // -1 to 1, +x right, +y away from the player
    float z = 0.0f, twist = 0.0f;          // -1 to 1: the throttle or third axis, the stick's rotation
    float hat_x = 0.0f, hat_y = 0.0f;      // the hat switch, -1, 0 or 1 each, +y up
    bool buttons[kMaxJoystickButtons] = {};  // button 0 is the trigger
};
[[nodiscard]] JoystickState joystick_snapshot(std::uint32_t index) noexcept;  // any thread; at rest for an empty slot
[[nodiscard]] bool joystick_pressed(std::uint32_t index, std::uint32_t button) noexcept;   // went down in the last poll
[[nodiscard]] bool joystick_released(std::uint32_t index, std::uint32_t button) noexcept;

enum class GamepadInfoSource : std::uint8_t { None, System, Table, Store, Injected };

struct GamepadInfo {
    DeviceClass device_class = DeviceClass::None;  // None: no pad in the slot
    std::uint8_t variant = 0;                      // PlatformOwn only
    GamepadInfoSource source = GamepadInfoSource::None;
    std::uint16_t vendor = 0, product = 0;         // USB ids where the system gives them, else 0
    char name[48] = {};                            // the system's product text, UTF-8, cut at a code point, zero-terminated
    bool rumble = false;                           // set_gamepad_rumble reaches a motor of this pad
};

[[nodiscard]] const GamepadInfo& gamepad_info(std::uint32_t index) noexcept;  // polling thread only; off-thread callers use gamepad_info_snapshot()
[[nodiscard]] GamepadInfo gamepad_info_snapshot(std::uint32_t index) noexcept;
[[nodiscard]] DeviceClass active_device_class() noexcept;    // the pinned class, else the detected one; never None after startup
[[nodiscard]] DeviceClass pending_active_device_class() noexcept;  // active class including an undrained pin_device_class() call
[[nodiscard]] DeviceClass detected_device_class() noexcept;  // the class of the device actuated last, whatever is pinned
[[nodiscard]] std::uint32_t active_gamepad() noexcept;       // the slot actuated last, kNoGamepad before any
void pin_device_class(DeviceClass cls) noexcept;             // None follows the devices again; applied at the next poll
// false: hardware pads, keys and touches no longer change the detected class, injected input still does (a scripted run); true by default
void set_class_from_hardware(bool follows) noexcept;
[[nodiscard]] DeviceClass pinned_device_class() noexcept;
// Counts what a prompt depends on: the active class, any slot's info, the keyboard layout.
[[nodiscard]] std::uint64_t device_epoch() noexcept;
[[nodiscard]] std::string_view device_class_name(DeviceClass cls) noexcept;
[[nodiscard]] bool device_class_named(std::string_view name, DeviceClass& out) noexcept;

// Touches down after the last poll, oldest first. A finger that ended or was cancelled is gone from the list but its event is in that poll.
struct TouchPoint {
    std::uint32_t id = 0;
    WindowId window = 0;
    float x = 0, y = 0;  // window coordinates in points
    float pressure = 1.0f;
    bool indirect = false;
    float radius = 0.0f;  // contact radius in window points (0 when unknown)
    float tilt_x = 0.0f, tilt_y = 0.0f;  // -1 to 1 (+x right, +y down)
    PointerKind pointer_kind = PointerKind::Touch;
    bool eraser = false;
    bool barrel = false;
    bool upper = false;
    float turn = 0.0f;
};
[[nodiscard]] std::span<const TouchPoint> touches() noexcept;

// Stylus state after the last poll (window coordinates in points, tilt in -1..1).
struct PenState {
    WindowId window = 0;
    std::uint32_t id = 0;
    bool in_range = false;
    bool tip = false;      // nib touching surface (contact && !eraser)
    bool eraser = false;   // eraser end active (hovering or touching)
    bool contact = false;  // touching surface (tip or eraser end)
    bool barrel = false;   // barrel side button pressed
    bool upper = false;    // the second side button pressed
    float x = 0, y = 0;
    float delta_x = 0, delta_y = 0;
    float pressure = 0.0f;
    float radius = 0.0f;
    float tilt_x = 0.0f, tilt_y = 0.0f;
    float turn = 0.0f;     // radians around its own axis, 0 to 2 pi
    std::uint32_t tablet = 0;  // a pen_tablet() of pen.hpp
};
[[nodiscard]] PenState pen_snapshot() noexcept;
[[nodiscard]] bool pen_tip_pressed() noexcept;
[[nodiscard]] bool pen_tip_released() noexcept;
[[nodiscard]] bool pen_eraser_pressed() noexcept;
[[nodiscard]] bool pen_eraser_released() noexcept;
[[nodiscard]] bool pen_barrel_pressed() noexcept;
[[nodiscard]] bool pen_barrel_released() noexcept;
[[nodiscard]] bool pen_upper_pressed() noexcept;
[[nodiscard]] bool pen_upper_released() noexcept;
[[nodiscard]] bool pen_in_range_pressed() noexcept;
[[nodiscard]] bool pen_in_range_released() noexcept;

// The latest motion sensor sample (a Motion event says it changed): accelerometer, gyroscope, gravity and attitude.
struct MotionState {
    bool available = false;               // a sample has arrived
    float acceleration[3] = {};           // g, device axes, gravity included
    float rotation_rate[3] = {};          // radians per second
    float gravity[3] = {};                // g, device axes
    float attitude[4] = {0, 0, 0, 1};     // unit quaternion x y z w, device to the reference frame
    std::int64_t timestamp_ns = 0;        // monotonic_ns of the sample
};
[[nodiscard]] const MotionState& motion() noexcept;

// Clipboard, text only.
[[nodiscard]] bool clipboard_text(std::string& out);
void set_clipboard_text(std::string_view text);
// The clipboard's picture: a PNG file's bytes and its RGBA8 rows, top down; each system takes the form its programs read.
struct ClipboardPicture {
    std::span<const std::uint8_t> png, rgba;
    std::uint32_t width = 0, height = 0;
};
[[nodiscard]] bool set_clipboard_picture(const ClipboardPicture& picture, std::string& error);  // false with the reason

}  // namespace jage::platform

JAGE_FP_STRICT_END
