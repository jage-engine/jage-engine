#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>
#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

#include "jage/platform/adapter.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/dialog.hpp"
#include "jage/platform/window.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// The backend contract: what the window systems and console ports feed the input core (src/common/input_core.cpp).
namespace jage::platform::backend {

void set_application_suspended(bool suspended) noexcept;
// The window system's side of the GPU hold: hold or release, refuse GPU work for good (the end in the background), wake the parked loop.
void request_gpu_hold(bool hold) noexcept;
void refuse_gpu_work() noexcept;
void wake_gpu_hold() noexcept;
[[nodiscard]] bool wait_gpu_held(double timeout_seconds) noexcept;  // after a request: true once no submission is in flight
[[nodiscard]] bool wait_gpu_hold_parked(std::uint64_t parked, std::uint64_t waiting, double timeout_seconds) noexcept;  // true once parked loops and waiting submissions sit in the hold
// Of the hold that ended last: the submissions that waited at the gate, and those let through while it held (0 by construction).
void last_gpu_hold(std::uint64_t& waited, std::uint64_t& let_through) noexcept;
void set_application_suspended(bool suspended) noexcept;  // the platform's own inactive state (application.hpp)
// Any thread: the system is about to stop the process. Runs the handler on the polling thread and returns when it is through or budget_ns passed.
void notify_suspending(SuspendCause cause, std::int64_t budget_ns) noexcept;
// Any thread: the process runs again. The time slept is read from the two clocks.
void notify_resumed() noexcept;
// Tests: the two clocks as functions, null restores the system's.
void set_sleep_clocks(std::int64_t (*continuous)() noexcept, std::int64_t (*awake)() noexcept) noexcept;
// Tests: 1 or 0 is what monotonic_counts_sleep answers, -1 restores the platform's.
void set_monotonic_counts_sleep(int counts) noexcept;

void queue_event(const Event& e);  // an event from the OS, applied at the next drain; any thread
// Combines UTF-16 surrogate pairs across units and drops lone surrogates before queuing EventType::Text.
struct Utf16TextDecoder {
    std::uint16_t pending_high = 0;
    void reset() noexcept { pending_high = 0; }
    [[nodiscard]] bool push(std::uint16_t unit, std::uint32_t& out) noexcept;
};
void queue_utf16_unit(WindowId window, Utf16TextDecoder& decoder, std::uint16_t unit, bool filter_apple_private = false);
void queue_utf16_text(WindowId window, std::span<const std::uint16_t> units, bool filter_apple_private = false);
// Handles one Win32 WM_CHAR WPARAM through a window's Utf16TextDecoder (called by wnd_proc and tested cross-platform).
void handle_win32_char(WindowId window, Utf16TextDecoder& decoder, std::uintptr_t wparam);
#if defined(__APPLE__) && TARGET_OS_OSX
// Feeds UTF-16 units through JageView's keyDown: translation without opening a window.
void macos_deliver_key_text(WindowId window, std::span<const std::uint16_t> utf16);
// Tests: a key event by its virtual key code through JageView's keyDown or keyUp, with the characters the layout gives it.
void macos_deliver_key(WindowId window, std::uint16_t code, const Modifiers& mods, bool down);
// Tests: a change of the modifier keys through JageView's flagsChanged, by the key code and the flags held after it.
void macos_deliver_flags(WindowId window, std::uint16_t code, const Modifiers& mods);
// Tests: a move of the mouse through NSApp's queue, and first through JageView's mouseMoved as its tracking area sends it when `tracked`.
void macos_post_move(WindowId window, float dx, float dy, bool tracked);
bool macos_use_keyboard_layout(std::string_view source_id);  // tests: an installed input source instead of the user's; empty takes the user's again
#endif
// A window system's wait for its OS queue and the wake that ends it from any thread; without one, wait_events waits on the event queue.
using NativeWait = void (*)(double timeout_seconds);
using NativeWake = void (*)() noexcept;
void set_native_wait(NativeWait wait, NativeWake wake) noexcept;
// What a Back no consumer took runs (manual 04, "Back"): the Android shell's default; null runs nothing.
using BackAction = void (*)() noexcept;
void set_back_action(BackAction action) noexcept;
void surface_lost(WindowId window) noexcept;  // the system takes the window's surface when this returns: runs the SurfaceLostHandler
// The end of every `poll_events`: hands the events out (replacing `out`), applies them and the pending states.
std::size_t drain_events(std::vector<Event>& out);
void begin_modal_input();
void end_modal_input();
void set_gamepad(std::uint32_t index, const GamepadState& state);  // the polled hardware state; a virtual slot keeps its injected state
[[nodiscard]] bool gamepad_slot_is_virtual(std::uint32_t index) noexcept;  // a virtual gamepad of inject.hpp holds the slot: a backend connects no pad there
void set_joystick(std::uint32_t index, const JoystickState& state);  // the polled hardware state; a virtual slot keeps its injected state
// A slot's identity, from a backend, a store backend or an external platform; any thread, applied at the next drain.
void set_gamepad_info(std::uint32_t index, const GamepadInfo& info);
// The class of a pad by its bus ids: src/common/gamepad_classes.inc; GamepadGeneric for what it does not hold.
[[nodiscard]] DeviceClass classify_gamepad(std::uint16_t vendor, std::uint16_t product) noexcept;
// A project's controller mapping rows, one per line (manual 04, "Controller mappings"): replaces the rows of the call before and
// returns how many it took; a line that is no row is one warning. Any thread; the gamepad backends take the rows at their next poll.
std::size_t set_controller_mappings(std::string_view rows);
// The text of the last set_controller_mappings call: a run that sets its own rows hands these back when it ends.
[[nodiscard]] std::string controller_mappings();
// Lock-free focus/suspend rumble filter (safe off-thread): zeroes low/high while muted and notifies any test RumbleObserver.
void filter_gamepad_rumble(std::uint32_t index, float& low, float& high) noexcept;
// Tests: optional observer invoked with post-filter (index, low, high); nullptr clears.
using RumbleObserver = void (*)(std::uint32_t index, float low, float high, void* user) noexcept;
void set_rumble_observer(RumbleObserver fn, void* user) noexcept;
void note_keyboard_layout_changed() noexcept;  // queues KeyboardLayoutChanged; any thread
[[nodiscard]] std::size_t gamepad_info_updates_capacity() noexcept;  // tests: steady-state drain never reallocates info_updates
void set_motion(const MotionState& sample);                         // also queues a Motion event
// What the keyboard holds now, asked of the system and not of the events; `key` nullptr: the system does not say, an asked key goes up.
struct KeyboardProbe {
    Modifiers (*modifiers)() = nullptr;
    bool (*key)(Key key) = nullptr;
};
// Each poll a held modifier of the window system whose kind the probe denies goes up; returns the probe it replaces.
KeyboardProbe set_keyboard_probe(const KeyboardProbe& probe);
// An up may have been lost (Command released, a window became key): each poll asks the probe for the held keys until none is held.
void ask_keyboard();
void note_cursor_captured(WindowId window, bool captured) noexcept;  // injected mouse moves turn relative while it holds
// The injected pointer position of a window; false when none was injected or a real mouse move came after it.
[[nodiscard]] bool injected_mouse_position(WindowId window, float& x, float& y) noexcept;
void native_confine_cursor(WindowId window, bool confined);  // keeps the system cursor inside the window while it holds
void native_set_cursor_shape(WindowId window, CursorShape shape);  // applies the OS cursor shape when the window's cursor is visible
[[nodiscard]] bool native_cursor_hidden() noexcept;  // true while the OS cursor is hidden or captured
[[nodiscard]] bool native_cursor_matches_shape(WindowId window) noexcept;  // tests: true when the OS cursor matches the window's shape
// A host the backend cannot fill: true after an Error that says so (create_window then answers 0).
[[nodiscard]] bool host_refused(const WindowDesc& desc);
void release_window_cursor(WindowId window) noexcept;  // window destroyed: clears its cursor mode and shape
void native_set_secure_input(WindowId window, bool enabled);  // OS secure input (macOS EnableSecureEventInput, Windows IME, mobile secure flag)
void window_deactivated(WindowId window);                     // OS focus-loss callback: drops secure input at once
void application_deactivated();                               // OS app-deactivation callback: drops secure input for every window
void release_window_secure_input(WindowId window);            // window destroyed: clears its secure input request and state
void release_all_secure_input();                              // shutdown: clears every window's secure input request and state
#if defined(__APPLE__)
[[nodiscard]] bool macos_secure_event_input_held() noexcept;  // true while EnableSecureEventInput succeeded and awaits DisableSecureEventInput
#endif
[[nodiscard]] bool native_post_pointer(WindowId window, EventType type, MouseButton button, float x, float y);  // inject.hpp, post_native_pointer
[[nodiscard]] std::string english_key_label(Key k);  // the label of a key on a US layout, what key_label falls back to

// Unavailable: this backend has no dialog of the kind. Cancelled: it opened and the user backed out.
enum class DialogOutcome : std::uint8_t { Unavailable, Cancelled, Accepted };
[[nodiscard]] DialogOutcome native_open_file(const FileDialogDesc& desc, std::vector<std::string>& out);
[[nodiscard]] DialogOutcome native_save_file(const FileDialogDesc& desc, std::string& out);
[[nodiscard]] DialogOutcome native_pick_folder(const FileDialogDesc& desc, std::string& out);
// A system whose choosers run beside the event loop sets these in init(), and a test its stand-in; without them begin_file_dialog calls the three above.
struct FileDialogHooks {
    FileDialogState (*begin)(FileDialogKind kind, const FileDialogDesc& desc, std::vector<std::string>& out) = nullptr;
    FileDialogState (*poll)(std::vector<std::string>& out) = nullptr;
    void (*end)() noexcept = nullptr;
};
void set_file_dialog_hooks(const FileDialogHooks& hooks) noexcept;
[[nodiscard]] FileDialogHooks file_dialog_hooks() noexcept;
[[nodiscard]] bool native_message_box(const MessageBoxDesc& desc, bool fatal, MessageResult& out);
#if defined(_WIN32)
// Runs `fn` on the thread that polls the window events and waits for it; false when that thread did not take it within `wait_ms`.
[[nodiscard]] bool win32_run_on_event_thread(const std::function<void()>& fn, unsigned wait_ms);
// Tests: a window that is never shown, also in a session without a display; messages sent to it run through the window procedure.
[[nodiscard]] WindowId win32_create_hidden_window(const WindowDesc& desc);
#endif  // fatal: before init(), task-modal; false: nothing shown
[[nodiscard]] CapabilityInfo native_capability(Capability c);  // Touch, MotionSensors, Haptics and FileDialogs of the desktop adapter

}  // namespace jage::platform::backend

JAGE_FP_STRICT_END
