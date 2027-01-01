// The input core: one event queue and one input state for every backend, and the synthetic input on top of it.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "jage/core/diagnostics.hpp"
#include "jage/platform/backend.hpp"
#include "jage/platform/inject.hpp"
#include "jage/platform/pointer.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/window.hpp"
#include "suspend_internal.hpp"

namespace jage::platform {
namespace {

struct PadUpdate {
    std::uint32_t index;
    GamepadState state;
};

struct InfoUpdate {
    std::uint32_t index = 0;
    GamepadInfo info;
};

struct JoystickUpdate {
    std::uint32_t index;
    JoystickState state;
};

// a finger by its window and id: a touch slot or the primary touch
struct TouchRef {
    bool used = false, ended = false;
    WindowId window = 0;
    std::uint32_t id = 0;
    float start_x = 0.0f, start_y = 0.0f;  // where it landed, in points
    std::int64_t start_ns = 0;
    bool strayed = false, tap = false;  // it left the tap's circle; it lifted as a tap
    bool cancelled = false;
    float end_x = 0.0f, end_y = 0.0f;  // where it lifted
    [[nodiscard]] bool is(WindowId w, std::uint32_t i) const noexcept { return used && window == w && id == i; }
};

constexpr DeviceClass default_device_class() noexcept {
#if defined(__ANDROID__) || (defined(__APPLE__) && !TARGET_OS_OSX)
    return DeviceClass::Touch;
#else
    return DeviceClass::KeyboardMouse;
#endif
}

constexpr bool is_pad_class(DeviceClass cls) noexcept {
    return cls >= DeviceClass::GamepadGeneric && cls <= DeviceClass::PlatformOwn;
}

bool same_gamepad_info(const GamepadInfo& a, const GamepadInfo& b) noexcept {
    return a.device_class == b.device_class && a.variant == b.variant && a.source == b.source &&
           a.vendor == b.vendor && a.product == b.product && std::memcmp(a.name, b.name, sizeof(a.name)) == 0 && a.rumble == b.rumble;
}

void copy_info_name(char (&dst)[48], std::string_view src) noexcept {
    std::memset(dst, 0, sizeof(dst));
    const std::size_t max_len = sizeof(dst) - 1;
    std::size_t n = std::min(src.size(), max_len);
    while (n > 0 && n < src.size() && (static_cast<unsigned char>(src[n]) & 0xC0u) == 0x80u) --n;
    if (n > 0) std::memcpy(dst, src.data(), n);
    dst[n] = '\0';
}

struct CursorWish {
    CursorMode mode = CursorMode::None;
    bool visible = true;
    CursorShape shape = CursorShape::Arrow;
};

// a key held by its platform code, with the Key it stands for
struct NativeHeld {
    std::uint32_t code;
    Key key;
};

constexpr int kKeyCount = static_cast<int>(Key::Count);
constexpr int kKeyWords = (kKeyCount + 63) / 64;
static_assert(static_cast<int>(MouseButton::Count) <= 32);
static_assert(static_cast<int>(GamepadButton::Count) <= 32);
static_assert(kMaxJoystickButtons <= 32);

constexpr float sanitize_pressure(float v, float fallback) noexcept {
    return std::isfinite(v) ? std::clamp(v, 0.0f, 1.0f) : fallback;
}
constexpr float sanitize_radius(float v) noexcept {
    return (std::isfinite(v) && v > 0.0f) ? v : 0.0f;
}
constexpr float sanitize_tilt(float v) noexcept {
    return std::isfinite(v) ? std::clamp(v, -1.0f, 1.0f) : 0.0f;
}
float sanitize_turn(float v) noexcept {
    constexpr float kRound = 6.28318531f;
    if (!std::isfinite(v)) return 0.0f;
    const float in = std::fmod(v, kRound);
    return in < 0.0f ? in + kRound : in;
}

constexpr std::uint32_t kPenBitInRange = 1u << 0;
constexpr std::uint32_t kPenBitTip = 1u << 1;
constexpr std::uint32_t kPenBitEraser = 1u << 2;
constexpr std::uint32_t kPenBitBarrel = 1u << 3;
constexpr std::uint32_t kPenBitUpper = 1u << 4;

struct Core {
    Core() {
        queue.reserve(32);
        drained.reserve(32);
        pad_updates.reserve(kMaxGamepads);
        joystick_updates.reserve(kMaxJoysticks);
        info_updates.reserve(kMaxGamepads);
        pointer_events.reserve(64);
        for (auto& slot : armed) for (bool& a : slot) a = true;
    }
    std::mutex mutex;
    std::condition_variable waiter;  // wait_events without a window system sleeps on it until an event is queued or a wake comes
    bool woken = false;
    std::vector<Event> queue;
    std::vector<Event> drained;  // swapped with queue in drain_events to keep capacities without heap allocation
    std::vector<PadUpdate> pad_updates;
    std::vector<InfoUpdate> info_updates;
    std::vector<JoystickUpdate> joystick_updates;
    std::vector<MotionState> motion_updates;
    bool motion_reset = false;
    // the state, changed only under mutex by drain_events and suspend_input
    bool keys[static_cast<int>(Key::Count)] = {};
    std::vector<NativeHeld> native_held;
    bool buttons[static_cast<int>(MouseButton::Count)] = {};
    WindowId left_window = 0;
    WindowId button_windows[static_cast<int>(MouseButton::Count)] = {};
    WindowId key_window = 0;               // the window of the last key the window system sent
    backend::KeyboardProbe keyboard_probe;
    bool asking_keyboard = false;          // an up may have been lost: held keys are asked each poll
    bool probe_answers = false;            // the probe reported a held modifier once, so its denial counts
    bool chord_keys[static_cast<int>(Key::Count)] = {};    // held while Command was: their ups may have gone to a system shortcut
    std::int64_t denied_since[static_cast<int>(Key::Count)] = {};  // when the probe first denied a held modifier, 0 while it does not
    bool probe_released[static_cast<int>(Key::Count)] = {};  // let go by the probe: the window system's late up is dropped
    bool chord_typed = false;              // a key went down while Command was held: the shortcut reached the window
    bool asked_by_denial = false;          // the asking began with a denied modifier, an up the system took
    GamepadState pads[kMaxGamepads];
    GamepadInfo pad_info[kMaxGamepads];
    DeviceClass detected = DeviceClass::None;
    DeviceClass pinned = DeviceClass::None;
    DeviceClass pending_pin = DeviceClass::None;
    DeviceClass active_before = default_device_class();
    std::uint32_t active_pad = kNoGamepad;
    std::uint64_t device_epoch = 0;
    bool class_from_hardware = true;
    bool layout_changed_pending = false;
    bool device_class_reset = false;
    bool armed[kMaxGamepads][static_cast<int>(GamepadAxis::Count)] = {};
    TouchPoint touch_list[kMaxTouches];
    std::uint32_t touch_count = 0;
    TouchRef touch_slots[kMaxTouches];
    TouchRef primary_touch, next_primary_touch;
    JoystickState joysticks[kMaxJoysticks];
    MotionState motion_state;
    PenState pen_state;
    bool pen_has_last_pos = false;
    float pen_last_x = 0.0f, pen_last_y = 0.0f;
    bool pen_tip_pressed = false, pen_tip_released = false;
    bool pen_eraser_pressed = false, pen_eraser_released = false;
    bool pen_barrel_pressed = false, pen_barrel_released = false;
    bool pen_upper_pressed = false, pen_upper_released = false;
    bool pen_in_range_pressed = false, pen_in_range_released = false;
    bool pointers_enabled = false;
    PointerState pointers[kMaxPointers];
    std::uint32_t pointers_size = 0;
    std::vector<PointerState> pointer_events;
    std::int64_t input_timestamp = -1, next_input_timestamp = -1;
    std::uint64_t polls = 0;
    // physical pads and the slots virtual pads hold, under the mutex
    GamepadState physical[kMaxGamepads];
    bool virtual_pad[kMaxGamepads] = {};
    JoystickState physical_joysticks[kMaxJoysticks];
    bool virtual_joystick[kMaxJoysticks] = {};
    // what injection holds, under the mutex
    bool injected_keys[static_cast<int>(Key::Count)] = {};
    bool injected_buttons[static_cast<int>(MouseButton::Count)] = {};
    std::unordered_set<std::uint32_t> injected_fingers;
    std::unordered_set<std::uint32_t> injected_pen_ids;
    bool injected_pen_in_range = false;
    WindowId injected_pen_window = 0;
    std::unordered_map<WindowId, std::pair<float, float>> pointer;
    std::unordered_set<WindowId> captured;
    // each window's pointer as its events placed it, and the events of the last drain
    std::unordered_map<WindowId, std::pair<float, float>> at;
    std::vector<Event> frame;
    std::unordered_set<WindowId> blurred;  // windows that lost the focus
    std::unordered_set<WindowId> gated;    // game windows: while they are blurred the window system's input for them is dropped
    struct Modal {
        bool open = false;
        std::vector<Key> keys, released, blocked_keys;
        std::vector<MouseButton> blocked_buttons;
        std::vector<std::uint32_t> blocked_codes;
        std::vector<MouseButton> buttons, lifted;
        WindowId windows[static_cast<int>(MouseButton::Count)] = {};
        std::vector<PointerState> contacts;
        std::vector<std::pair<std::uint32_t, TouchRef>> slots;
        TouchRef primary;
        std::vector<NativeHeld> native;
        std::vector<std::uint32_t> native_up;
        std::vector<TouchPoint> fingers;
    } modal;
    bool suspended = false;                // suspend_input: nothing the window system sends is input
    // each window's cursor as asked for and as the backend was last told; under the mutex
    struct Cursor { CursorWish want, now; };
    std::unordered_map<WindowId, Cursor> cursors;
    // each window's secure text input request and applied native state; secure_mutex serialises OS transitions outside mutex
    struct SecureInput { bool want = false, now = false; };
    std::mutex secure_mutex;
    std::unordered_map<WindowId, SecureInput> secure_inputs;
    std::uint32_t secure_balance = 0;
    std::uint64_t secure_enables = 0, secure_disables = 0;
    // the input frame: edges and sums of the last drain
    bool key_pressed[static_cast<int>(Key::Count)] = {};
    bool key_released[static_cast<int>(Key::Count)] = {};
    std::vector<std::uint32_t> native_pressed, native_released;
    bool button_pressed[static_cast<int>(MouseButton::Count)] = {};
    bool button_released[static_cast<int>(MouseButton::Count)] = {};
    GamepadState pads_before[kMaxGamepads];
    JoystickState joysticks_before[kMaxJoysticks];
    bool pads_rested = false;  // the last frame's hardware pads read at rest
    float scroll_x = 0, scroll_y = 0, motion_x = 0, motion_y = 0;
    // the last place of the system's pointer and of the injected one: a move's motion is the way from it
    struct LastPlace {
        bool known = false;
        bool start = true;  // the next place queued is a first one
        WindowId window = 0;
        float x = 0, y = 0;
    };
    LastPlace last_place[2];
    std::string text;
    // published seqlock snapshot updated on every drain_events and release_held
    std::atomic<std::uint64_t> published_seq{0};
    std::atomic<std::uint64_t> published_keys[kKeyWords] = {};
    std::atomic<std::uint64_t> published_key_pressed[kKeyWords] = {};
    std::atomic<std::uint64_t> published_key_released[kKeyWords] = {};
    std::atomic<std::uint32_t> published_buttons{0};
    std::atomic<std::uint32_t> published_button_pressed{0};
    std::atomic<std::uint32_t> published_button_released{0};
    std::atomic<std::uint32_t> published_pen_pressed{0};
    std::atomic<std::uint32_t> published_pen_released{0};
    std::atomic<std::uint32_t> published_pad_pressed[kMaxGamepads] = {};
    std::atomic<std::uint32_t> published_pad_released[kMaxGamepads] = {};
    std::atomic<std::uint32_t> published_joystick_pressed[kMaxJoysticks] = {};
    std::atomic<std::uint32_t> published_joystick_released[kMaxJoysticks] = {};
    std::atomic<float> published_scroll_x{0.0f}, published_scroll_y{0.0f};
    std::atomic<float> published_motion_x{0.0f}, published_motion_y{0.0f};
    std::atomic<std::uint64_t> published_polls{0};
    std::atomic<std::uint8_t> published_active_class{static_cast<std::uint8_t>(default_device_class())};
    std::atomic<std::uint8_t> published_detected_class{static_cast<std::uint8_t>(DeviceClass::None)};
    std::atomic<std::uint8_t> published_pinned_class{static_cast<std::uint8_t>(DeviceClass::None)};
    std::atomic<std::uint32_t> published_active_pad{kNoGamepad};
    std::atomic<std::uint64_t> published_device_epoch{0};
    std::atomic<std::uint64_t> poll_thread{0};
    std::atomic<bool> gamepad_off_thread_reported{false};
    std::atomic<bool> gamepad_info_off_thread_reported{false};
    std::atomic<bool> frame_text_off_thread_reported{false};
    std::atomic<bool> ignore_unfocused_gamepads{true};
    std::atomic<bool> published_pads_muted{false};
    std::atomic<bool> published_rumble_muted{false};
    std::atomic<std::uint32_t> rumbling{0};  // a bit for each pad whose last strength is not 0
    std::atomic<backend::RumbleObserver> rumble_observer{nullptr};
    std::atomic<void*> rumble_observer_user{nullptr};
};

bool all_gated_windows_unfocused_locked(const Core& c) noexcept {
    if (c.gated.empty()) return false;
    for (const WindowId id : c.gated) {
        if (c.blurred.count(id) == 0) return false;
        if (id != 0 && window_focused(id)) return false;
    }
    return true;
}

bool refresh_pad_mute_locked(Core& c) noexcept {
    const bool unfocused = all_gated_windows_unfocused_locked(c);
    const bool ignore = c.ignore_unfocused_gamepads.load(std::memory_order_acquire);
    c.published_pads_muted.store(c.suspended || (ignore && unfocused), std::memory_order_release);
    const bool mute_rumble = c.suspended || unfocused;
    const bool was_muted = c.published_rumble_muted.exchange(mute_rumble, std::memory_order_acq_rel);
    return mute_rumble && !was_muted;
}

// `up_keys` and `up_buttons` read as up at once, before the poll that applies their queued releases.
void publish_snapshot_locked(Core& c, const bool* up_keys = nullptr, const bool* up_buttons = nullptr) noexcept {
    std::uint64_t down[kKeyWords] = {};
    std::uint64_t pressed[kKeyWords] = {};
    std::uint64_t released[kKeyWords] = {};
    for (int k = 1; k < kKeyCount; ++k) {
        const std::uint64_t bit = std::uint64_t{1} << (k & 63);
        const int word = k >> 6;
        const bool up = up_keys != nullptr && up_keys[k];
        if (c.keys[k] && !up) down[word] |= bit;
        if (c.key_pressed[k] && !up) pressed[word] |= bit;
        if (c.key_released[k]) released[word] |= bit;
    }
    std::uint32_t b_down = 0, b_pressed = 0, b_released = 0;
    for (int b = 0; b < static_cast<int>(MouseButton::Count); ++b) {
        const std::uint32_t bit = std::uint32_t{1} << b;
        const bool up = up_buttons != nullptr && up_buttons[b];
        if (c.buttons[b] && !up) b_down |= bit;
        if (c.button_pressed[b] && !up) b_pressed |= bit;
        if (c.button_released[b]) b_released |= bit;
    }
    std::uint32_t pad_pressed[kMaxGamepads] = {};
    std::uint32_t pad_released[kMaxGamepads] = {};
    for (std::uint32_t i = 0; i < kMaxGamepads; ++i) {
        for (int b = 0; b < static_cast<int>(GamepadButton::Count); ++b) {
            const bool now = c.pads[i].buttons[b];
            const bool before = c.pads_before[i].buttons[b];
            if (now && !before) pad_pressed[i] |= std::uint32_t{1} << b;
            if (!now && before) pad_released[i] |= std::uint32_t{1} << b;
        }
    }
    std::uint32_t stick_pressed[kMaxJoysticks] = {};
    std::uint32_t stick_released[kMaxJoysticks] = {};
    for (std::uint32_t i = 0; i < kMaxJoysticks; ++i) {
        for (std::uint32_t b = 0; b < kMaxJoystickButtons; ++b) {
            const bool now = c.joysticks[i].buttons[b];
            const bool before = c.joysticks_before[i].buttons[b];
            if (now && !before) stick_pressed[i] |= std::uint32_t{1} << b;
            if (!now && before) stick_released[i] |= std::uint32_t{1} << b;
        }
    }
    const std::uint64_t seq = c.published_seq.load(std::memory_order_relaxed);
    c.published_seq.store(seq + 1, std::memory_order_release);
    std::atomic_thread_fence(std::memory_order_release);
    for (int w = 0; w < kKeyWords; ++w) {
        c.published_keys[w].store(down[w], std::memory_order_relaxed);
        c.published_key_pressed[w].store(pressed[w], std::memory_order_relaxed);
        c.published_key_released[w].store(released[w], std::memory_order_relaxed);
    }
    c.published_buttons.store(b_down, std::memory_order_relaxed);
    c.published_button_pressed.store(b_pressed, std::memory_order_relaxed);
    c.published_button_released.store(b_released, std::memory_order_relaxed);
    const std::uint32_t p_pressed = (c.pen_in_range_pressed ? kPenBitInRange : 0u) | (c.pen_tip_pressed ? kPenBitTip : 0u) |
                                    (c.pen_eraser_pressed ? kPenBitEraser : 0u) | (c.pen_barrel_pressed ? kPenBitBarrel : 0u) | (c.pen_upper_pressed ? kPenBitUpper : 0u);
    const std::uint32_t p_released = (c.pen_in_range_released ? kPenBitInRange : 0u) | (c.pen_tip_released ? kPenBitTip : 0u) |
                                     (c.pen_eraser_released ? kPenBitEraser : 0u) | (c.pen_barrel_released ? kPenBitBarrel : 0u) | (c.pen_upper_released ? kPenBitUpper : 0u);
    c.published_pen_pressed.store(p_pressed, std::memory_order_relaxed);
    c.published_pen_released.store(p_released, std::memory_order_relaxed);
    for (std::uint32_t i = 0; i < kMaxGamepads; ++i) {
        c.published_pad_pressed[i].store(pad_pressed[i], std::memory_order_relaxed);
        c.published_pad_released[i].store(pad_released[i], std::memory_order_relaxed);
    }
    for (std::uint32_t i = 0; i < kMaxJoysticks; ++i) {
        c.published_joystick_pressed[i].store(stick_pressed[i], std::memory_order_relaxed);
        c.published_joystick_released[i].store(stick_released[i], std::memory_order_relaxed);
    }
    c.published_scroll_x.store(c.scroll_x, std::memory_order_relaxed);
    c.published_scroll_y.store(c.scroll_y, std::memory_order_relaxed);
    c.published_motion_x.store(c.motion_x, std::memory_order_relaxed);
    c.published_motion_y.store(c.motion_y, std::memory_order_relaxed);
    c.published_polls.store(c.polls, std::memory_order_relaxed);
    const DeviceClass pub_active = c.pinned != DeviceClass::None ? c.pinned
                                 : c.detected != DeviceClass::None ? c.detected
                                 : default_device_class();
    c.published_active_class.store(static_cast<std::uint8_t>(pub_active), std::memory_order_relaxed);
    c.published_detected_class.store(static_cast<std::uint8_t>(c.detected), std::memory_order_relaxed);
    c.published_pinned_class.store(static_cast<std::uint8_t>(c.pinned), std::memory_order_relaxed);
    c.published_active_pad.store(c.active_pad, std::memory_order_relaxed);
    c.published_device_epoch.store(c.device_epoch, std::memory_order_release);
    c.published_seq.store(seq + 2, std::memory_order_release);
}

template <typename Fn>
auto read_snapshot(const Core& c, Fn&& fn) noexcept {
    for (;;) {
        const std::uint64_t s1 = c.published_seq.load(std::memory_order_acquire);
        if ((s1 & 1u) != 0) continue;
        auto result = fn(c);
        std::atomic_thread_fence(std::memory_order_acquire);
        if (c.published_seq.load(std::memory_order_acquire) == s1) return result;
    }
}

bool read_key_bit(const Core& c, const std::atomic<std::uint64_t> (&words)[kKeyWords], Key k) noexcept {
    const int idx = static_cast<int>(k);
    if (idx <= 0 || idx >= kKeyCount) return false;
    return read_snapshot(c, [&](const Core&) noexcept {
        return (words[idx >> 6].load(std::memory_order_relaxed) & (std::uint64_t{1} << (idx & 63))) != 0;
    });
}

bool any_key_bit(const Core& c, const std::atomic<std::uint64_t> (&words)[kKeyWords]) noexcept {
    return read_snapshot(c, [&](const Core&) noexcept {
        std::uint64_t mask = 0;
        for (int w = 0; w < kKeyWords; ++w) mask |= words[w].load(std::memory_order_relaxed);
        return mask != 0;
    });
}

bool finished(TouchPhase phase) {
    return phase == TouchPhase::Ended || phase == TouchPhase::Cancelled;
}

std::int64_t touch_now(const Core& c) noexcept { return c.input_timestamp >= 0 ? c.input_timestamp : monotonic_ns(); }

bool within_tap(const TouchRef& t, float x, float y) noexcept {
    const float dx = x - t.start_x, dy = y - t.start_y;
    return dx * dx + dy * dy <= kTapTravel * kTapTravel;
}

// A finger lands: the lowest free slot is its own, and it is the primary touch when none is down or the primary lifts in this poll.
void touch_slot_began(Core& c, const Event& e) noexcept {
    TouchRef landed{true, false, e.window, e.touch};
    landed.start_x = e.x;
    landed.start_y = e.y;
    landed.start_ns = touch_now(c);
    TouchRef* slot = nullptr;
    for (TouchRef& s : c.touch_slots) if (s.is(e.window, e.touch)) slot = &s;
    for (std::uint32_t i = 0; slot == nullptr && i < kMaxTouches; ++i) if (!c.touch_slots[i].used) slot = &c.touch_slots[i];
    if (slot != nullptr) *slot = landed;
    if (!c.primary_touch.used || (c.primary_touch.is(e.window, e.touch) && !c.primary_touch.ended)) {
        c.primary_touch = landed;
        c.next_primary_touch = TouchRef{};
    } else if (c.primary_touch.ended && !c.next_primary_touch.used) {
        c.next_primary_touch = landed;
    }
}

void touch_slot_moved(Core& c, const Event& e) noexcept {
    for (TouchRef* t : {&c.primary_touch, &c.next_primary_touch}) {
        if (!t->is(e.window, e.touch) || t->ended) continue;
        if (!within_tap(*t, e.x, e.y)) t->strayed = true;
    }
}

void touch_slot_ended(Core& c, const Event& e) noexcept {
    for (TouchRef& s : c.touch_slots) if (s.is(e.window, e.touch)) s.ended = true;
    if (c.primary_touch.is(e.window, e.touch) && !c.primary_touch.ended) {
        TouchRef& t = c.primary_touch;
        t.ended = true;
        t.cancelled = e.type == EventType::TouchCancelled;
        t.end_x = e.x;
        t.end_y = e.y;
        t.tap = !t.cancelled && !t.strayed && within_tap(t, e.x, e.y) && touch_now(c) - t.start_ns <= kTapNs;
    } else if (c.next_primary_touch.is(e.window, e.touch)) {
        c.next_primary_touch = TouchRef{};
    }
}

// A new poll: the fingers that lifted in the last one leave their slots, and the primary touch passes on.
void sweep_touch_slots(Core& c) noexcept {
    for (TouchRef& s : c.touch_slots) if (s.ended) s = TouchRef{};
    if (c.primary_touch.ended) c.primary_touch = c.next_primary_touch;
    c.next_primary_touch = TouchRef{};
}

void clear_touch_slots(Core& c) noexcept {
    for (TouchRef& s : c.touch_slots) s = TouchRef{};
    c.primary_touch = c.next_primary_touch = TouchRef{};
}

// A pen's contact the window system still tells of after this blur: nothing but the pen ends it.
bool pen_goes_on(const Core& c, const Event& blur, PointerKind kind, std::uint32_t id) {
    return blur.pen_stays && kind == PointerKind::Pen && c.injected_pen_ids.count(id) == 0;
}

// In a window without the focus: the rest of a contact that outlived the blur, and the pen's leave after it.
bool pen_finishes(const Core& c, const Event& e) {
    if (e.pointer_kind != PointerKind::Pen) return false;
    if (e.type == EventType::PenLeave) return c.pen_state.in_range && c.pen_state.window == e.window;
    if (e.type != EventType::TouchMoved && e.type != EventType::TouchEnded && e.type != EventType::TouchCancelled) return false;
    return std::any_of(c.touch_list, c.touch_list + c.touch_count, [&](const TouchPoint& t) { return t.pointer_kind == PointerKind::Pen && t.id == e.touch && t.window == e.window; });
}

void pointer_event(Core& c, const Event& e, bool observing = false) {
    const bool mouse = e.type == EventType::MouseDown || e.type == EventType::MouseMove || e.type == EventType::MouseUp;
    const bool touch = e.type == EventType::TouchBegan || e.type == EventType::TouchMoved || e.type == EventType::TouchEnded || e.type == EventType::TouchCancelled;
    if (e.type == EventType::WindowBlur) {
        for (std::uint32_t i = 0; i < c.pointers_size; ++i) {
            if (c.pointers[i].window == e.window && !finished(c.pointers[i].phase) && !pen_goes_on(c, e, c.pointers[i].pointer_kind, static_cast<std::uint32_t>(c.pointers[i].id))) {
                c.pointers[i].phase = TouchPhase::Cancelled;
                c.pointers[i].pressure = 0.0f;
                c.pointers[i].radius = 0.0f;
                c.pointers[i].timestamp_ns = c.input_timestamp;
                PointerState cancelled = c.pointers[i];
                cancelled.delta_x = cancelled.delta_y = 0.0f;
                c.pointer_events.push_back(cancelled);
            }
        }
        return;
    }
    if ((!mouse && !touch) || e.indirect) return;
    if (mouse && ((e.type != EventType::MouseMove && e.button != MouseButton::Left) || c.captured.count(e.window) != 0)) return;
    const std::uint64_t id = mouse ? kMousePointer : e.touch;
    const bool began = e.type == EventType::MouseDown || e.type == EventType::TouchBegan;
    // a contact that ended in this frame keeps its record: a press under its id is a new one
    PointerState* p = nullptr;
    bool over = false;
    for (std::uint32_t i = 0; i < c.pointers_size && p == nullptr; ++i)
        if (c.pointers[i].window == e.window && c.pointers[i].id == id) {
            if (finished(c.pointers[i].phase)) over = true;
            else p = &c.pointers[i];
        }
    if (p == nullptr) {
        if (!began && (over || !observing)) return;
        if (c.pointers_size == kMaxPointers) {
            std::uint32_t old = 0;
            while (old < c.pointers_size && !finished(c.pointers[old].phase)) ++old;
            if (old == c.pointers_size) return;
            std::copy(c.pointers + old + 1, c.pointers + c.pointers_size, c.pointers + old);
            --c.pointers_size;
        }
        p = &c.pointers[c.pointers_size++];
        *p = PointerState{};
        p->id = id;
        p->window = e.window;
        p->x = e.x;
        p->y = e.y;
    }
    const PointerKind kind = mouse ? PointerKind::Mouse : e.pointer_kind;
    if (e.type == EventType::TouchCancelled) {
        p->phase = TouchPhase::Cancelled;
        p->pressure = 0.0f;
        p->radius = 0.0f;
        p->pointer_kind = kind;
        p->eraser = mouse ? false : e.eraser;
        p->barrel = mouse ? false : e.barrel;
        p->upper = mouse ? false : e.upper;
        p->timestamp_ns = c.input_timestamp;
        PointerState rec = *p;
        rec.delta_x = rec.delta_y = 0.0f;
        c.pointer_events.push_back(rec);
        return;
    }
    const float step_dx = began ? 0.0f : e.x - p->x;
    const float step_dy = began ? 0.0f : e.y - p->y;
    const bool ended = e.type == EventType::MouseUp || e.type == EventType::TouchEnded;
    if (began) {
        p->delta_x = p->delta_y = 0;
        p->phase = TouchPhase::Began;
    } else {
        p->delta_x += step_dx;
        p->delta_y += step_dy;
        if (ended) p->phase = TouchPhase::Ended;
        else if (p->phase != TouchPhase::Began && (p->delta_x != 0 || p->delta_y != 0)) p->phase = TouchPhase::Moved;
    }
    p->x = e.x;
    p->y = e.y;
    p->timestamp_ns = c.input_timestamp;
    p->pointer_kind = kind;
    p->pressure = ended ? 0.0f : (mouse ? 1.0f : sanitize_pressure(e.pressure, 1.0f));
    p->radius = (mouse || ended) ? 0.0f : sanitize_radius(e.radius);
    p->tilt_x = mouse ? 0.0f : sanitize_tilt(e.tilt_x);
    p->tilt_y = mouse ? 0.0f : sanitize_tilt(e.tilt_y);
    p->eraser = mouse ? false : e.eraser;
    p->barrel = mouse ? false : e.barrel;
    p->upper = mouse ? false : e.upper;
    p->turn = mouse ? 0.0f : sanitize_turn(e.turn);
    PointerState rec = *p;
    rec.phase = began ? TouchPhase::Began : ended ? TouchPhase::Ended : TouchPhase::Moved;
    rec.delta_x = step_dx;
    rec.delta_y = step_dy;
    c.pointer_events.push_back(rec);
}

void begin_pointers(Core& c) {
    c.pointer_events.clear();
    std::uint32_t kept = 0;
    for (std::uint32_t i = 0; i < c.pointers_size; ++i) {
        PointerState p = c.pointers[i];
        if (finished(p.phase)) continue;
        p.phase = p.id == kMousePointer && c.captured.count(p.window) != 0 ? TouchPhase::Cancelled : TouchPhase::Stationary;
        if (p.phase == TouchPhase::Cancelled) {
            p.pressure = 0.0f;
            p.radius = 0.0f;
            p.delta_x = 0.0f;
            p.delta_y = 0.0f;
            p.timestamp_ns = c.input_timestamp;
            c.pointer_events.push_back(p);
        } else {
            p.delta_x = 0;
            p.delta_y = 0;
            p.timestamp_ns = c.input_timestamp;
        }
        c.pointers[kept++] = p;
    }
    c.pointers_size = kept;
}

void enable_pointers(Core& c) {
    if (c.pointers_enabled) return;
    c.pointers_enabled = true;
    c.pointer_events.clear();
    if (c.input_timestamp < 0) c.input_timestamp = monotonic_ns();
    for (std::uint32_t i = 0; i < c.touch_count; ++i) {
        const TouchPoint& t = c.touch_list[i];
        if (t.indirect) continue;
        PointerState& p = c.pointers[c.pointers_size++];
        p = PointerState{};
        p.id = t.id;
        p.window = t.window;
        p.x = t.x;
        p.y = t.y;
        p.pressure = sanitize_pressure(t.pressure, 1.0f);
        p.radius = sanitize_radius(t.radius);
        p.tilt_x = sanitize_tilt(t.tilt_x);
        p.tilt_y = sanitize_tilt(t.tilt_y);
        p.pointer_kind = t.pointer_kind;
        p.eraser = t.eraser;
        p.barrel = t.barrel;
        p.upper = t.upper;
        p.turn = t.turn;
        for (const Event& e : c.frame) {
            if (e.window == t.window && e.touch == t.id && (e.type == EventType::TouchBegan || e.type == EventType::TouchMoved)) {
                p.x = e.x;
                p.y = e.y;
                break;
            }
        }
        p.timestamp_ns = c.input_timestamp;
    }
    if (c.buttons[static_cast<int>(MouseButton::Left)] && c.captured.count(c.left_window) == 0) {
        const auto at = c.at.find(c.left_window);
        if (at != c.at.end() && c.pointers_size < kMaxPointers) {
            PointerState& p = c.pointers[c.pointers_size++];
            p = PointerState{};
            p.id = kMousePointer;
            p.window = c.left_window;
            p.x = at->second.first;
            p.y = at->second.second;
            p.pressure = 1.0f;
            p.pointer_kind = PointerKind::Mouse;
            p.timestamp_ns = c.input_timestamp;
            for (const Event& e : c.frame) {
                if (e.window == p.window && (e.type == EventType::MouseDown || e.type == EventType::MouseMove)) { p.x = e.x; p.y = e.y; break; }
            }
        }
    }
    for (const Event& e : c.frame) {
        if (e.type == EventType::MouseMove && !c.buttons[static_cast<int>(MouseButton::Left)]) {
            bool contact = false;
            for (std::uint32_t i = 0; i < c.pointers_size; ++i) contact = contact || (c.pointers[i].id == kMousePointer && c.pointers[i].window == e.window);
            if (!contact) continue;
        }
        pointer_event(c, e, true);
    }
}

PointerState pointer_pixels(PointerState p, std::uint32_t width, std::uint32_t height, float scale) {
    if (!(scale > 0)) scale = 1;
    p.x *= scale;
    p.y *= scale;
    p.delta_x *= scale;
    p.delta_y *= scale;
    p.radius *= scale;
    p.normalized_x = width == 0 ? 0 : p.x / static_cast<float>(width);
    p.normalized_y = height == 0 ? 0 : p.y / static_cast<float>(height);
    return p;
}

void append_utf8(std::string& out, std::uint32_t cp) {
    if ((cp >= 0xD800u && cp <= 0xDFFFu) || cp > 0x10FFFFu) return;
    if (cp < 0x80) out += static_cast<char>(cp);
    else if (cp < 0x800) { out += static_cast<char>(0xC0 | (cp >> 6)); out += static_cast<char>(0x80 | (cp & 0x3F)); }
    else if (cp < 0x10000) { out += static_cast<char>(0xE0 | (cp >> 12)); out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F)); out += static_cast<char>(0x80 | (cp & 0x3F)); }
    else { out += static_cast<char>(0xF0 | (cp >> 18)); out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F)); out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F)); out += static_cast<char>(0x80 | (cp & 0x3F)); }
}

const NativeHeld* native_held(const Core& c, std::uint32_t code) {
    for (const NativeHeld& h : c.native_held) if (h.code == code) return &h;
    return nullptr;
}

// the edges of one event for the input frame
void note_frame_event(Core& c, const Event& e) {
    if (e.native_key != 0 && e.type == EventType::KeyDown && !e.repeat && native_held(c, e.native_key) == nullptr) c.native_pressed.push_back(e.native_key);
    if (e.native_key != 0 && e.type == EventType::KeyUp && native_held(c, e.native_key) != nullptr) c.native_released.push_back(e.native_key);
    switch (e.type) {
        case EventType::KeyDown: if (e.key != Key::Unknown && !e.repeat && !c.keys[static_cast<int>(e.key)]) c.key_pressed[static_cast<int>(e.key)] = true; break;
        case EventType::KeyUp: if (e.key != Key::Unknown && c.keys[static_cast<int>(e.key)]) c.key_released[static_cast<int>(e.key)] = true; break;
        case EventType::MouseDown: if (!c.buttons[static_cast<int>(e.button)]) c.button_pressed[static_cast<int>(e.button)] = true; break;
        case EventType::MouseUp: if (c.buttons[static_cast<int>(e.button)]) c.button_released[static_cast<int>(e.button)] = true; break;
        case EventType::MouseScroll: c.scroll_x += e.x; c.scroll_y += e.y; break;
        case EventType::Text: append_utf8(c.text, e.codepoint); break;
        case EventType::WindowBlur:
            // the window that takes focus gets the key and button ups: what is held reads as released now
            for (int k = 0; k < static_cast<int>(Key::Count); ++k) if (c.keys[k]) c.key_released[k] = true;
            for (const NativeHeld& h : c.native_held) c.native_released.push_back(h.code);
            for (int b = 0; b < static_cast<int>(MouseButton::Count); ++b) if (c.buttons[b]) c.button_released[b] = true;
            break;
        default: break;
    }
}

Core& core() {
    static auto* c = new Core();
    return *c;
}

std::atomic<backend::NativeWait>& native_wait() {
    static std::atomic<backend::NativeWait> w{nullptr};
    return w;
}
std::atomic<backend::NativeWake>& native_wake() {
    static std::atomic<backend::NativeWake> w{nullptr};
    return w;
}

struct SurfaceLost {
    std::atomic<SurfaceLostHandler> fn{nullptr};
    std::atomic<void*> user{nullptr};
};
SurfaceLost& surface_lost_handler() {
    static SurfaceLost h;
    return h;
}

// A queued event or a wake is pending; the wake is consumed.
bool take_wake() {
    Core& c = core();
    std::lock_guard lock(c.mutex);
    const bool pending = c.woken || !c.queue.empty();
    c.woken = false;
    return pending;
}

Modifiers mods_of(const bool* keys) {
    Modifiers m;
    m.shift = keys[static_cast<int>(Key::LeftShift)] || keys[static_cast<int>(Key::RightShift)];
    m.control = keys[static_cast<int>(Key::LeftControl)] || keys[static_cast<int>(Key::RightControl)];
    m.alt = keys[static_cast<int>(Key::LeftAlt)] || keys[static_cast<int>(Key::RightAlt)];
    m.super = keys[static_cast<int>(Key::LeftSuper)] || keys[static_cast<int>(Key::RightSuper)];
    return m;
}

void apply_event(Core& c, const Event& e) {
    if (e.native_key != 0 && e.type == EventType::KeyDown && native_held(c, e.native_key) == nullptr) c.native_held.push_back(NativeHeld{e.native_key, e.key});
    if (e.native_key != 0 && e.type == EventType::KeyUp) std::erase_if(c.native_held, [&](const NativeHeld& h) { return h.code == e.native_key; });
    switch (e.type) {
        case EventType::KeyDown: if (e.key != Key::Unknown) c.keys[static_cast<int>(e.key)] = true; break;
        case EventType::KeyUp: if (e.key != Key::Unknown) c.keys[static_cast<int>(e.key)] = false; break;
        case EventType::MouseMove: if (c.captured.empty() || c.captured.count(e.window) == 0) c.at[e.window] = {e.x, e.y}; break;
        case EventType::MouseDown:
            c.buttons[static_cast<int>(e.button)] = true;
            c.button_windows[static_cast<int>(e.button)] = e.window;
            c.at[e.window] = {e.x, e.y};
            if (e.button == MouseButton::Left) c.left_window = e.window;
            break;
        case EventType::MouseUp: c.buttons[static_cast<int>(e.button)] = false; c.at[e.window] = {e.x, e.y}; break;
        case EventType::WindowBlur:
            std::fill(std::begin(c.keys), std::end(c.keys), false);
            c.native_held.clear();
            std::fill(std::begin(c.buttons), std::end(c.buttons), false);
            break;
        case EventType::TouchBegan: case EventType::TouchMoved: {
            TouchPoint* slot = nullptr;
            for (std::uint32_t i = 0; i < c.touch_count; ++i) if (c.touch_list[i].id == e.touch && c.touch_list[i].window == e.window) slot = &c.touch_list[i];
            if (slot == nullptr && c.touch_count < kMaxTouches) slot = &c.touch_list[c.touch_count++];
            if (slot != nullptr) {
                *slot = TouchPoint{e.touch, e.window, e.x, e.y, sanitize_pressure(e.pressure, 1.0f), e.indirect,
                                   sanitize_radius(e.radius), sanitize_tilt(e.tilt_x), sanitize_tilt(e.tilt_y),
                                   e.pointer_kind, e.eraser, e.barrel, e.upper, sanitize_turn(e.turn)};
            }
            if (!e.indirect && e.pointer_kind == PointerKind::Touch) {
                if (e.type == EventType::TouchBegan) touch_slot_began(c, e);
                else touch_slot_moved(c, e);
            }
            break;
        }
        case EventType::TouchEnded: case EventType::TouchCancelled:
            for (std::uint32_t i = 0; i < c.touch_count; ++i)
                if (c.touch_list[i].id == e.touch && c.touch_list[i].window == e.window) { std::copy(c.touch_list + i + 1, c.touch_list + c.touch_count, c.touch_list + i); --c.touch_count; break; }
            if (!e.indirect && e.pointer_kind == PointerKind::Touch) touch_slot_ended(c, e);
            break;
        default: break;
    }
}

void apply_pen_event(Core& c, const Event& e) {
    const bool pen_touch = e.pointer_kind == PointerKind::Pen &&
        (e.type == EventType::TouchBegan || e.type == EventType::TouchMoved || e.type == EventType::TouchEnded || e.type == EventType::TouchCancelled);
    const bool pen_hover = e.type == EventType::PenHover || e.type == EventType::PenLeave;
    const bool pen_blur = e.type == EventType::WindowBlur && c.pen_state.in_range && c.pen_state.window == e.window && !(c.pen_state.contact && pen_goes_on(c, e, PointerKind::Pen, c.pen_state.id));
    if (!pen_touch && !pen_hover && !pen_blur) return;
    const bool was_in_range = c.pen_state.in_range;
    const bool was_tip = c.pen_state.tip;
    const bool was_eraser_contact = c.pen_state.contact && c.pen_state.eraser;
    const bool was_barrel = c.pen_state.barrel;
    const bool was_upper = c.pen_state.upper;
    const auto move_pos = [&](float x, float y) {
        if (c.pen_has_last_pos && c.pen_state.window == e.window) {
            c.pen_state.delta_x += x - c.pen_last_x;
            c.pen_state.delta_y += y - c.pen_last_y;
        }
        c.pen_state.x = x;
        c.pen_state.y = y;
        c.pen_last_x = x;
        c.pen_last_y = y;
        c.pen_has_last_pos = true;
    };
    if (e.type == EventType::PenLeave && c.pen_state.contact) return;
    if (!pen_blur) c.pen_state.tablet = e.tablet;
    if (pen_blur || e.type == EventType::PenLeave) {
        c.pen_state.in_range = false;
        c.pen_state.contact = false;
        c.pen_state.tip = false;
        c.pen_state.id = 0;
        c.pen_state.eraser = false;
        c.pen_state.barrel = c.pen_state.upper = false;
        c.pen_state.turn = 0.0f;
        c.pen_state.pressure = 0.0f;
        c.pen_state.radius = 0.0f;
        c.pen_state.tilt_x = 0.0f;
        c.pen_state.tilt_y = 0.0f;
        if (pen_blur) { c.pen_state.delta_x = 0.0f; c.pen_state.delta_y = 0.0f; }
        c.pen_has_last_pos = false;
    } else if (e.type == EventType::PenHover) {
        move_pos(e.x, e.y);
        c.pen_state.window = e.window;
        c.pen_state.id = e.touch;
        c.pen_state.in_range = true;
        c.pen_state.contact = false;
        c.pen_state.tip = false;
        c.pen_state.eraser = e.eraser;
        c.pen_state.barrel = e.barrel;
        c.pen_state.upper = e.upper;
        c.pen_state.turn = sanitize_turn(e.turn);
        c.pen_state.pressure = 0.0f;
        c.pen_state.radius = sanitize_radius(e.radius);
        c.pen_state.tilt_x = sanitize_tilt(e.tilt_x);
        c.pen_state.tilt_y = sanitize_tilt(e.tilt_y);
    } else if (e.type == EventType::TouchBegan || e.type == EventType::TouchMoved) {
        move_pos(e.x, e.y);
        c.pen_state.window = e.window;
        c.pen_state.id = e.touch;
        c.pen_state.in_range = true;
        c.pen_state.contact = true;
        c.pen_state.eraser = e.eraser;
        c.pen_state.tip = !e.eraser;
        c.pen_state.barrel = e.barrel;
        c.pen_state.upper = e.upper;
        c.pen_state.turn = sanitize_turn(e.turn);
        c.pen_state.pressure = sanitize_pressure(e.pressure, 1.0f);
        c.pen_state.radius = sanitize_radius(e.radius);
        c.pen_state.tilt_x = sanitize_tilt(e.tilt_x);
        c.pen_state.tilt_y = sanitize_tilt(e.tilt_y);
    } else if (e.type == EventType::TouchEnded) {
        move_pos(e.x, e.y);
        c.pen_state.window = e.window;
        c.pen_state.id = e.touch;
        c.pen_state.in_range = true;
        c.pen_state.contact = false;
        c.pen_state.tip = false;
        c.pen_state.eraser = e.eraser;
        c.pen_state.barrel = e.barrel;
        c.pen_state.upper = e.upper;
        c.pen_state.turn = sanitize_turn(e.turn);
        c.pen_state.pressure = 0.0f;
        c.pen_state.radius = 0.0f;
        c.pen_state.tilt_x = sanitize_tilt(e.tilt_x);
        c.pen_state.tilt_y = sanitize_tilt(e.tilt_y);
    } else if (e.type == EventType::TouchCancelled) {
        c.pen_state.id = 0;
        c.pen_state.in_range = false;
        c.pen_state.contact = false;
        c.pen_state.tip = false;
        c.pen_state.eraser = false;
        c.pen_state.barrel = c.pen_state.upper = false;
        c.pen_state.turn = 0.0f;
        c.pen_state.pressure = 0.0f;
        c.pen_state.radius = 0.0f;
        c.pen_state.tilt_x = 0.0f;
        c.pen_state.tilt_y = 0.0f;
        c.pen_has_last_pos = false;
    }
    const bool now_in_range = c.pen_state.in_range;
    const bool now_tip = c.pen_state.tip;
    const bool now_eraser_contact = c.pen_state.contact && c.pen_state.eraser;
    const bool now_barrel = c.pen_state.barrel;
    if (now_in_range && !was_in_range) c.pen_in_range_pressed = true;
    if (!now_in_range && was_in_range) c.pen_in_range_released = true;
    if (now_tip && !was_tip) c.pen_tip_pressed = true;
    if (!now_tip && was_tip) c.pen_tip_released = true;
    if (now_eraser_contact && !was_eraser_contact) c.pen_eraser_pressed = true;
    if (!now_eraser_contact && was_eraser_contact) c.pen_eraser_released = true;
    if (now_barrel && !was_barrel) c.pen_barrel_pressed = true;
    if (!now_barrel && was_barrel) c.pen_barrel_released = true;
    if (c.pen_state.upper && !was_upper) c.pen_upper_pressed = true;
    if (!c.pen_state.upper && was_upper) c.pen_upper_released = true;
}

// A window's pointer: the injected position, else where its events last placed it; call with the mutex held.
const std::pair<float, float>* pointer_of(const Core& c, WindowId id) {
    if (const auto it = c.pointer.find(id); it != c.pointer.end()) return &it->second;
    if (const auto it = c.at.find(id); it != c.at.end()) return &it->second;
    return nullptr;
}

Core::LastPlace& last_place_of(Core& c, const Event& e) { return c.last_place[e.injected ? 1 : 0]; }

void forget_places(Core& c) {
    for (Core::LastPlace& p : c.last_place) p.known = false;
}

// No motion leads to the next place of either pointer, queued already or still to come.
void start_places(Core& c) {
    forget_places(c);
    for (Core::LastPlace& p : c.last_place) p.start = true;
}

// Whether a move is a motion or a place is settled as it is queued: the lock may change before the poll.
void stamp_move(Core& c, Event& e, bool relative) {
    e.relative = relative;
    e.start = !relative && std::exchange(last_place_of(c, e).start, false);
}

// Adds a move's motion to the frame and turns the event into what the cursor sends now; false when that is a place nobody knows.
bool read_move(Core& c, Event& e) {
    float dx = e.x, dy = e.y;
    if (!e.relative) {
        Core::LastPlace& last = last_place_of(c, e);
        const bool leads = last.known && !e.start && last.window == e.window;
        dx = leads ? e.x - last.x : 0.0f;
        dy = leads ? e.y - last.y : 0.0f;
        last.known = true;
        last.window = e.window;
        last.x = e.x;
        last.y = e.y;
    }
    c.motion_x += dx;
    c.motion_y += dy;
    const bool locked = c.captured.count(e.window) != 0;
    if (locked == e.relative) return true;
    const std::pair<float, float>* at = pointer_of(c, e.window);
    if (!locked && at == nullptr) return false;
    e.x = locked ? dx : at->first;
    e.y = locked ? dy : at->second;
    e.relative = locked;
    return true;
}

// Appends an injected event to the queue; call with the mutex held.
constinit thread_local bool t_contained = false;
void push_locked(Core& c, Event e) {
    e.injected = true;
    e.contained = t_contained;
    c.queue.push_back(e);
}

bool is_input(EventType t) {
    switch (t) {
        case EventType::KeyDown: case EventType::KeyUp: case EventType::Text: case EventType::MouseMove: case EventType::MouseDown: case EventType::MouseUp:
        case EventType::MouseScroll: case EventType::MouseEnter: case EventType::MouseLeave: case EventType::TouchBegan: case EventType::TouchMoved:
        case EventType::TouchEnded: case EventType::TouchCancelled: case EventType::PenHover: case EventType::PenLeave: return true;
        default: return false;
    }
}

void take(Core& c, const Event& e, std::vector<Event>& out) {
    out.push_back(e);
    if (c.pointers_enabled) pointer_event(c, e);
    note_frame_event(c, e);
    apply_event(c, e);
    apply_pen_event(c, e);
}

// The window lost the focus: after its WindowBlur come an up for every key and button that was held and a cancel for each of its contacts but a pen that goes on,
// the frame's motion and scroll are gone, and injection holds nothing any more.
void blur(Core& c, const Event& e, std::vector<Event>& out) {
    std::vector<Event> ups;
    for (int k = 1; k < static_cast<int>(Key::Count); ++k)
        if (c.keys[k]) { Event u; u.type = EventType::KeyUp; u.window = e.window; u.key = static_cast<Key>(k); ups.push_back(u); }
    for (const NativeHeld& h : c.native_held) {
        const auto known = std::find_if(ups.begin(), ups.end(), [&](const Event& u) { return h.key != Key::Unknown && u.key == h.key && u.native_key == 0; });
        if (known != ups.end()) { known->native_key = h.code; continue; }
        Event u;
        u.type = EventType::KeyUp;
        u.window = e.window;
        u.key = h.key;
        u.native_key = h.code;
        ups.push_back(u);
    }
    const std::pair<float, float>* at = pointer_of(c, e.window);
    for (int b = 0; b < static_cast<int>(MouseButton::Count); ++b)
        if (c.buttons[b]) {
            Event u;
            u.type = EventType::MouseUp;
            u.window = e.window;
            u.button = static_cast<MouseButton>(b);
            u.pointer_kind = PointerKind::Mouse;
            u.pressure = 0.0f;
            if (at != nullptr) { u.x = at->first; u.y = at->second; }
            ups.push_back(u);
        }
    std::vector<Event> cancels;
    for (std::uint32_t i = 0; i < c.touch_count; ++i)
        if (c.touch_list[i].window == e.window && !pen_goes_on(c, e, c.touch_list[i].pointer_kind, c.touch_list[i].id)) {
            Event u;
            u.type = EventType::TouchCancelled;
            u.window = e.window;
            u.touch = c.touch_list[i].id;
            u.x = c.touch_list[i].x;
            u.y = c.touch_list[i].y;
            u.pressure = 0.0f;
            u.radius = 0.0f;
            u.pointer_kind = c.touch_list[i].pointer_kind;
            u.eraser = c.touch_list[i].eraser;
            u.barrel = c.touch_list[i].barrel;
            u.upper = c.touch_list[i].upper;
            cancels.push_back(u);
        }
    take(c, e, out);  // marks what was held released and clears it
    out.insert(out.end(), ups.begin(), ups.end());
    for (const Event& u : cancels) take(c, u, out);
    c.blurred.insert(e.window);
    c.scroll_x = c.scroll_y = c.motion_x = c.motion_y = 0;
    forget_places(c);
    std::fill(std::begin(c.injected_keys), std::end(c.injected_keys), false);
    std::fill(std::begin(c.injected_buttons), std::end(c.injected_buttons), false);
    c.injected_fingers.clear();
    c.injected_pen_ids.clear();
    c.injected_pen_in_range = false;
}

// Tells the backend what the window's cursor is now: what it asked for while it has the focus, a free and visible one without it.
void apply_cursor(WindowId id) {
    Core& c = core();
    CursorWish want, now;
    {
        std::lock_guard lock(c.mutex);
        const auto it = c.cursors.find(id);
        if (it == c.cursors.end()) return;
        if (c.blurred.count(id) == 0) want = it->second.want;
        now = it->second.now;
        it->second.now = want;
    }
    const bool locked = want.mode == CursorMode::Locked, confined = want.mode == CursorMode::Confined;
    if (now.mode != want.mode) {
        // window 0 has no system cursor: its moves turn relative and nothing else
        if (id == 0) backend::note_cursor_captured(0, locked);
        else {
            if (locked || now.mode == CursorMode::Locked) set_cursor_captured(id, locked);
            if (confined || now.mode == CursorMode::Confined) backend::native_confine_cursor(id, confined);
        }
    }
    // a locked cursor is hidden by the capture; the calls are counted by the systems, so only a change is passed on
    const bool hidden = !want.visible && !locked, was_hidden = !now.visible && now.mode != CursorMode::Locked;
    if (id != 0 && hidden != was_hidden) set_cursor_visible(!hidden);
    if (id != 0 && !locked && !hidden) {
        if (now.shape != want.shape || was_hidden || now.mode == CursorMode::Locked) backend::native_set_cursor_shape(id, want.shape);
    }
}

// Applies a window's desired secure input state against focus and suspension; every native enable is strictly balanced by a disable.
void apply_secure_input(WindowId id) {
    Core& c = core();
    const std::lock_guard secure_lock(c.secure_mutex);
    bool target = false;
    {
        std::lock_guard lock(c.mutex);
        const auto it = c.secure_inputs.find(id);
        if (it == c.secure_inputs.end()) return;
        target = it->second.want && c.blurred.count(id) == 0 && !c.suspended;
        if (it->second.now == target) return;
        it->second.now = target;
        if (target) { ++c.secure_balance; ++c.secure_enables; }
        else { if (c.secure_balance > 0) --c.secure_balance; ++c.secure_disables; }
    }
    backend::native_set_secure_input(id, target);
}

void apply_all_secure_inputs() {
    Core& c = core();
    std::vector<WindowId> ids;
    {
        std::lock_guard lock(c.mutex);
        ids.reserve(c.secure_inputs.size());
        for (const auto& [id, _] : c.secure_inputs) ids.push_back(id);
    }
    for (const WindowId id : ids) apply_secure_input(id);
}

// Lets go of every key, button and finger held without an edge: a splash covered the game, or the process was suspended.
void release_held(Core& c) {
    std::fill(std::begin(c.keys), std::end(c.keys), false);
    c.native_held.clear();
    c.native_pressed.clear();
    std::fill(std::begin(c.buttons), std::end(c.buttons), false);
    std::fill(std::begin(c.key_pressed), std::end(c.key_pressed), false);
    std::fill(std::begin(c.button_pressed), std::end(c.button_pressed), false);
    c.touch_count = 0;
    c.pointers_size = 0;
    c.pointer_events.clear();
    clear_touch_slots(c);
    c.pen_state = PenState{};
    c.pen_has_last_pos = false;
    c.pen_tip_pressed = c.pen_tip_released = false;
    c.pen_eraser_pressed = c.pen_eraser_released = false;
    c.pen_barrel_pressed = c.pen_barrel_released = false;
    c.pen_upper_pressed = c.pen_upper_released = false;
    c.pen_in_range_pressed = c.pen_in_range_released = false;
    c.scroll_x = c.scroll_y = c.motion_x = c.motion_y = 0;
    c.text.clear();
}

bool is_modifier(int k) noexcept { return k >= static_cast<int>(Key::LeftShift) && k <= static_cast<int>(Key::RightSuper); }

bool modifier_held(const Modifiers& m, Key k) noexcept {
    switch (k) {
        case Key::LeftShift: case Key::RightShift: return m.shift;
        case Key::LeftControl: case Key::RightControl: return m.control;
        case Key::LeftAlt: case Key::RightAlt: return m.alt;
        default: return m.super;
    }
}

constexpr std::int64_t kDenialNs = 50'000'000;  // a modifier's up event comes within this of the system's state

// Keys of the window system the keyboard no longer holds go up: a modifier the probe denies for kDenialNs (its up event never came),
// then the keys the keyboard does not hold; a probe that cannot say keys lets go only of keys held through a Command chord.
void ask_probe(Core& c, std::vector<Event>& out) {
    const backend::KeyboardProbe probe = c.keyboard_probe;
    if (probe.modifiers == nullptr) { c.asking_keyboard = false; return; }
    const std::int64_t now = c.input_timestamp >= 0 ? c.input_timestamp : monotonic_ns();
    const auto system = [&](int k) { return c.keys[k] && !c.injected_keys[k]; };
    const auto up = [&](int k) {
        Event u;
        u.type = EventType::KeyUp;
        u.window = c.key_window;
        u.key = static_cast<Key>(k);
        take(c, u, out);
        c.chord_keys[k] = false;
        c.probe_released[k] = true;
    };
    const bool command = system(static_cast<int>(Key::LeftSuper)) || system(static_cast<int>(Key::RightSuper));
    bool modifier = false;
    for (int k = 1; k < static_cast<int>(Key::Count); ++k) {
        if (!system(k)) { c.chord_keys[k] = false; c.denied_since[k] = 0; continue; }
        if (is_modifier(k)) modifier = true;
        else if (command) c.chord_keys[k] = true;
    }
    if (modifier) {
        const Modifiers held = probe.modifiers();
        for (int k = static_cast<int>(Key::LeftShift); k <= static_cast<int>(Key::RightSuper); ++k)
            if (system(k) && modifier_held(held, static_cast<Key>(k))) c.probe_answers = true;
        for (int k = static_cast<int>(Key::LeftShift); k <= static_cast<int>(Key::RightSuper); ++k) {
            if (!system(k) || modifier_held(held, static_cast<Key>(k)) || !c.probe_answers) { c.denied_since[k] = 0; continue; }
            if (c.denied_since[k] == 0) { c.denied_since[k] = now != 0 ? now : 1; continue; }
            if (now - c.denied_since[k] < kDenialNs) continue;
            c.denied_since[k] = 0;
            up(k);
            c.asking_keyboard = c.asked_by_denial = true;
        }
    }
    const auto chord_over = [&] {
        if (!c.asking_keyboard && !system(static_cast<int>(Key::LeftSuper)) && !system(static_cast<int>(Key::RightSuper)))
            std::fill(std::begin(c.chord_keys), std::end(c.chord_keys), false);
    };
    if (!c.asking_keyboard) { chord_over(); return; }
    // without key answers a chord key goes only when an up was taken: a denied modifier, or a Command hold no key reached
    const bool chord_lost = c.asked_by_denial || !c.chord_typed;
    bool held = false;
    for (int k = 1; k < static_cast<int>(Key::Count); ++k) {
        // a lock key reads as held while its lock is on
        if (!system(k) || is_modifier(k) || k == static_cast<int>(Key::CapsLock)) continue;
        if (probe.key != nullptr && probe.key(static_cast<Key>(k))) held = true;
        else if (probe.key != nullptr || (c.chord_keys[k] && chord_lost)) up(k);
    }
    c.asking_keyboard = held;
    if (!held) c.asked_by_denial = false;
    chord_over();
}

}  // namespace

namespace backend {

void queue_event(const Event& e) {
    Core& c = core();
    std::lock_guard lock(c.mutex);
    c.queue.push_back(e);
    if (e.type == EventType::MouseMove) {
        c.pointer.erase(e.window);
        stamp_move(c, c.queue.back(), c.captured.count(e.window) != 0);
    }
    c.waiter.notify_all();
}

bool Utf16TextDecoder::push(std::uint16_t unit, std::uint32_t& out) noexcept {
    if (unit >= 0xD800u && unit <= 0xDBFFu) {
        pending_high = unit;
        return false;
    }
    if (unit >= 0xDC00u && unit <= 0xDFFFu) {
        if (pending_high == 0) return false;
        out = 0x10000u + ((static_cast<std::uint32_t>(pending_high) - 0xD800u) << 10) + (static_cast<std::uint32_t>(unit) - 0xDC00u);
        pending_high = 0;
        return true;
    }
    pending_high = 0;
    out = unit;
    return true;
}

void queue_utf16_unit(WindowId window, Utf16TextDecoder& decoder, std::uint16_t unit, bool filter_apple_private) {
    std::uint32_t cp = 0;
    if (!decoder.push(unit, cp)) return;
    if (cp < 0x20u || cp == 0x7Fu) return;
    if (filter_apple_private && cp >= 0xF700u && cp <= 0xF8FFu) return;
    Event e;
    e.type = EventType::Text;
    e.window = window;
    e.codepoint = cp;
    queue_event(e);
}

void queue_utf16_text(WindowId window, std::span<const std::uint16_t> units, bool filter_apple_private) {
    Utf16TextDecoder decoder;
    for (const std::uint16_t unit : units) queue_utf16_unit(window, decoder, unit, filter_apple_private);
}

void handle_win32_char(WindowId window, Utf16TextDecoder& decoder, std::uintptr_t wparam) {
    if (wparam <= 0xFFFFu) queue_utf16_unit(window, decoder, static_cast<std::uint16_t>(wparam));
}

void surface_lost(WindowId window) noexcept {
    const SurfaceLost& h = surface_lost_handler();
    const SurfaceLostHandler fn = h.fn.load();
    if (fn != nullptr) fn(window, h.user.load());
}

void set_native_wait(NativeWait wait, NativeWake wake) noexcept {
    native_wait().store(wait);
    native_wake().store(wake);
}

void begin_modal_input() {
    Core& c = core();
    std::lock_guard lock(c.mutex);
    auto& m = c.modal;
    if (m.open) return;
    m.open = true;
    std::copy(std::begin(c.button_windows), std::end(c.button_windows), m.windows);
    enable_pointers(c);
    for (std::uint32_t i = 0; i < c.pointers_size; ++i) {
        const auto& p = c.pointers[i];
        if (p.id == kMousePointer) {
            if (!finished(p.phase) && !c.button_pressed[static_cast<int>(MouseButton::Left)]) m.contacts.push_back(p);
            continue;
        }
        if (std::ranges::any_of(c.frame, [&](const Event& e) {
                return e.type == EventType::TouchBegan && e.touch == p.id && e.window == p.window;
            })) continue;
        m.contacts.push_back(p);
        for (std::uint32_t slot = 0; slot < kMaxTouches; ++slot)
            if (c.touch_slots[slot].is(p.window, static_cast<std::uint32_t>(p.id))) m.slots.emplace_back(slot, c.touch_slots[slot]);
        if (c.primary_touch.is(p.window, static_cast<std::uint32_t>(p.id))) m.primary = c.primary_touch;
    }
    for (int k = 1; k < kKeyCount; ++k) {
        if (c.key_pressed[k]) continue;
        if (c.keys[k]) m.keys.push_back(static_cast<Key>(k));
        else if (c.key_released[k]) m.released.push_back(static_cast<Key>(k));
    }
    for (int b = 0; b < static_cast<int>(MouseButton::Count); ++b) {
        if (c.button_pressed[b]) continue;
        if (c.buttons[b]) m.buttons.push_back(static_cast<MouseButton>(b));
        else if (c.button_released[b]) m.lifted.push_back(static_cast<MouseButton>(b));
    }
    for (const auto& h : c.native_held)
        if (std::ranges::find(c.native_pressed, h.code) == c.native_pressed.end()) m.native.push_back(h);
    m.native_up = c.native_released;
}

void end_modal_input() {
    Core& c = core();
    std::lock_guard lock(c.mutex);
    auto& m = c.modal;
    if (!m.open) return;
    m.open = false;
    for (int k = 1; k < kKeyCount; ++k)
        if (c.keys[k] && std::ranges::find(m.keys, static_cast<Key>(k)) == m.keys.end()) m.blocked_keys.push_back(static_cast<Key>(k));
    for (int b = 0; b < static_cast<int>(MouseButton::Count); ++b)
        if (c.buttons[b] && std::ranges::find(m.buttons, static_cast<MouseButton>(b)) == m.buttons.end()) m.blocked_buttons.push_back(static_cast<MouseButton>(b));
    for (const auto& h : c.native_held)
        if (std::ranges::find(m.native, h.code, &NativeHeld::code) == m.native.end()) m.blocked_codes.push_back(h.code);
    for (std::uint32_t i = 0; i < c.touch_count; ++i) m.fingers.push_back(c.touch_list[i]);
    release_held(c);
    c.frame.clear();
    std::fill(std::begin(c.key_released), std::end(c.key_released), false);
    std::fill(std::begin(c.button_released), std::end(c.button_released), false);
    for (Key k : m.keys) c.keys[static_cast<int>(k)] = true;
    for (Key k : m.released) {
        c.key_released[static_cast<int>(k)] = true;
        Event e;
        e.type = EventType::KeyUp;
        e.window = c.key_window;
        e.key = k;
        c.frame.push_back(e);
    }
    for (MouseButton b : m.buttons) c.buttons[static_cast<int>(b)] = true;
    for (const auto& [slot, touch] : m.slots) c.touch_slots[slot] = touch;
    c.primary_touch = m.primary;
    c.primary_touch.ended = false;
    for (auto p : m.contacts) {
        p.delta_x = p.delta_y = 0.0f;
        p.phase = TouchPhase::Stationary;
        c.pointers[c.pointers_size++] = p;
        if (p.id == kMousePointer) continue;
        Event e;
        e.type = EventType::TouchCancelled;
        e.window = p.window;
        e.touch = static_cast<std::uint32_t>(p.id);
        e.pointer_kind = p.pointer_kind;
        e.eraser = p.eraser;
        e.barrel = p.barrel;
        e.upper = p.upper;
        e.turn = p.turn;
        e.x = p.x;
        e.y = p.y;
        e.pressure = e.radius = 0.0f;
        pointer_event(c, e);
        apply_event(c, e);
        c.frame.push_back(e);
    }
    m.contacts.clear();
    m.slots.clear();
    m.primary = {};
    for (MouseButton b : m.lifted) {
        const int index = static_cast<int>(b);
        c.button_released[index] = true;
        Event e;
        e.type = EventType::MouseUp;
        e.window = m.windows[index];
        e.button = b;
        e.pointer_kind = PointerKind::Mouse;
        e.pressure = 0.0f;
        if (const auto* at = pointer_of(c, e.window)) { e.x = at->first; e.y = at->second; }
        pointer_event(c, e);
        c.frame.push_back(e);
    }
    c.native_held.swap(m.native);
    c.native_released.swap(m.native_up);
    m.keys.clear();
    m.buttons.clear();
    m.native.clear();
    m.released.clear();
    m.lifted.clear();
    m.native_up.clear();
    start_places(c);
    publish_snapshot_locked(c);
}

std::size_t drain_events(std::vector<Event>& out) {
    detail::suspend_drain();
    Core& c = core();
    std::vector<WindowId> refocused;  // their cursors follow the focus once the lock is gone
    struct GenericLog { std::uint32_t index = 0; std::uint16_t vendor = 0; std::uint16_t product = 0; char name[48] = {}; };
    GenericLog generic_logs[kMaxGamepads];
    std::size_t generic_log_count = 0;
    bool resumed = false;
    bool stop_rumble = false;
    {
    std::lock_guard lock(c.mutex);
    c.drained.clear();
    c.drained.swap(c.queue);
    out.clear();
    c.input_timestamp = c.next_input_timestamp >= 0 ? c.next_input_timestamp : c.pointers_enabled ? monotonic_ns() : -1;
    c.next_input_timestamp = -1;
    ++c.polls;
    if (c.pointers_enabled) begin_pointers(c);
    sweep_touch_slots(c);
    std::fill(std::begin(c.key_pressed), std::end(c.key_pressed), false);
    std::fill(std::begin(c.key_released), std::end(c.key_released), false);
    c.native_pressed.clear();
    c.native_released.clear();
    std::fill(std::begin(c.button_pressed), std::end(c.button_pressed), false);
    std::fill(std::begin(c.button_released), std::end(c.button_released), false);
    c.pen_state.delta_x = c.pen_state.delta_y = 0.0f;
    c.pen_tip_pressed = c.pen_tip_released = false;
    c.pen_eraser_pressed = c.pen_eraser_released = false;
    c.pen_barrel_pressed = c.pen_barrel_released = false;
    c.pen_upper_pressed = c.pen_upper_released = false;
    c.pen_in_range_pressed = c.pen_in_range_released = false;
    c.scroll_x = c.scroll_y = c.motion_x = c.motion_y = 0;
    c.text.clear();
    for (std::uint32_t i = 0; i < kMaxGamepads; ++i) c.pads_before[i] = c.pads[i];
    for (std::uint32_t i = 0; i < kMaxJoysticks; ++i) c.joysticks_before[i] = c.joysticks[i];
    bool epoch_bump = false;
    if (c.device_class_reset) {
        c.device_class_reset = false;
        c.detected = DeviceClass::None;
        c.active_pad = kNoGamepad;
        c.pinned = c.pending_pin;
        c.active_before = c.pinned != DeviceClass::None ? c.pinned : default_device_class();
        for (auto& slot : c.armed) for (bool& a : slot) a = true;
        epoch_bump = true;
    }
    DeviceClass candidate = DeviceClass::None;
    std::uint32_t candidate_pad = kNoGamepad;
    float class_motion_x = 0.0f, class_motion_y = 0.0f;
    for (Event& e : c.drained) {
        if (c.suspended && !e.injected && is_input(e.type)) continue;
        // nothing the window system sends reaches a game window without the focus; one that has it again though no WindowFocus came is back
        if (!e.injected && is_input(e.type) && c.gated.count(e.window) != 0 && c.blurred.count(e.window) != 0 && !pen_finishes(c, e)) {
            if (e.window == 0 || !window_focused(e.window)) continue;
            c.blurred.erase(e.window);
            forget_places(c);
            refocused.push_back(e.window);
        }
        auto& m = c.modal;
        if (e.type == EventType::WindowBlur || e.type == EventType::Resumed) {
            m.fingers.clear();
            m.blocked_keys.clear();
            m.blocked_buttons.clear();
            m.blocked_codes.clear();
        }
        if (e.type == EventType::KeyDown || e.type == EventType::KeyUp) {
            const bool blocked = std::ranges::find(m.blocked_keys, e.key) != m.blocked_keys.end() ||
                                 std::ranges::find(m.blocked_codes, e.native_key) != m.blocked_codes.end();
            if (blocked) {
                if (e.type == EventType::KeyUp) {
                    std::erase(m.blocked_keys, e.key);
                    std::erase(m.blocked_codes, e.native_key);
                }
                continue;
            }
        }
        if ((e.type == EventType::MouseDown || e.type == EventType::MouseUp) &&
            std::ranges::find(m.blocked_buttons, e.button) != m.blocked_buttons.end()) {
            if (e.type == EventType::MouseUp) std::erase(m.blocked_buttons, e.button);
            continue;
        }
        if (!m.fingers.empty() && (e.type == EventType::TouchBegan || e.type == EventType::TouchMoved ||
                                   e.type == EventType::TouchEnded || e.type == EventType::TouchCancelled)) {
            const auto finger = std::ranges::find_if(m.fingers, [&](const TouchPoint& t) { return t.id == e.touch && t.window == e.window; });
            if (finger != m.fingers.end()) {
                if (e.type != EventType::TouchMoved) m.fingers.erase(finger);
                if (e.type != EventType::TouchBegan) continue;
            }
        }
        if (e.type == EventType::WindowBlur || e.type == EventType::WindowFocus) refocused.push_back(e.window);
        if (e.type == EventType::WindowBlur) { blur(c, e, out); continue; }
        if (!e.injected && (e.type == EventType::KeyDown || e.type == EventType::KeyUp) && e.key != Key::Unknown) {
            c.key_window = e.window;
            const int k = static_cast<int>(e.key);
            const bool super = e.key == Key::LeftSuper || e.key == Key::RightSuper;
            const bool command = c.keys[static_cast<int>(Key::LeftSuper)] || c.keys[static_cast<int>(Key::RightSuper)];
            if (e.type == EventType::KeyUp && std::exchange(c.probe_released[k], false) && !c.keys[k]) continue;  // the probe let it go already
            if (e.type == EventType::KeyDown) {
                c.probe_released[k] = false;
                if (super && !command) c.chord_typed = false;
                else if (!super && !is_modifier(k) && command) c.chord_typed = true;
            }
        }
        if (e.type == EventType::Resumed) {
            // what was held before the suspension is let go without an edge, and the pads are read anew
            release_held(c);
            std::fill(std::begin(c.injected_keys), std::end(c.injected_keys), false);
            std::fill(std::begin(c.injected_buttons), std::end(c.injected_buttons), false);
            c.injected_fingers.clear();
            c.injected_pen_ids.clear();
            c.injected_pen_in_range = false;
            for (auto& slot : c.armed) for (bool& a : slot) a = true;
            epoch_bump = true;
            resumed = true;
        }
        const float prev_mx = c.motion_x, prev_my = c.motion_y;
        if (e.type != EventType::MouseMove || read_move(c, e)) take(c, e, out);
        if (c.class_from_hardware || e.injected) {
            if (e.type == EventType::KeyDown && !e.repeat && e.key != Key::Unknown) {
                candidate = DeviceClass::KeyboardMouse;
                candidate_pad = kNoGamepad;
            } else if (e.type == EventType::MouseDown || e.type == EventType::MouseScroll) {
                candidate = DeviceClass::KeyboardMouse;
                candidate_pad = kNoGamepad;
            } else if (e.type == EventType::TouchBegan && !e.indirect && e.pointer_kind != PointerKind::Pen) {
                candidate = DeviceClass::Touch;
                candidate_pad = kNoGamepad;
            } else if (e.type == EventType::MouseMove) {
                class_motion_x += c.motion_x - prev_mx;
                class_motion_y += c.motion_y - prev_my;
            }
        }
        if (e.type == EventType::GamepadConnected) {
            epoch_bump = true;
        } else if (e.type == EventType::GamepadDisconnected) {
            epoch_bump = true;
            if (e.gamepad < kMaxGamepads && (e.injected || !c.virtual_pad[e.gamepad])) {
                c.pad_info[e.gamepad] = GamepadInfo{};
                for (bool& a : c.armed[e.gamepad]) a = true;
                if (c.active_pad == e.gamepad) c.active_pad = kNoGamepad;
            }
        } else if (e.type == EventType::KeyboardLayoutChanged) {
            epoch_bump = true;
        }
        // the pointer came back or left with no button down: the next move is no motion from where it was
        if (e.type == EventType::WindowFocus) { c.blurred.erase(e.window); forget_places(c); }
        else if (e.type == EventType::MouseEnter || e.type == EventType::MouseLeave) {
            const bool held = std::any_of(std::begin(c.buttons), std::end(c.buttons), [](bool b) { return b; });
            if (!held) last_place_of(c, e).known = false;
        }
    }
    ask_probe(c, out);
    if (c.layout_changed_pending) {
        c.layout_changed_pending = false;
        Event ev;
        ev.type = EventType::KeyboardLayoutChanged;
        out.push_back(ev);
        epoch_bump = true;
    }
    if (std::abs(class_motion_x) + std::abs(class_motion_y) > 4.0f) {
        candidate = DeviceClass::KeyboardMouse;
        candidate_pad = kNoGamepad;
    }
    stop_rumble = refresh_pad_mute_locked(c);
    const bool mute_pads = c.published_pads_muted.load(std::memory_order_acquire);
    const bool pads_back = std::exchange(c.pads_rested, mute_pads) && !mute_pads;  // what was held through the rest is held, not pressed
    for (std::uint32_t i = 0; i < kMaxGamepads; ++i) {
        if (c.virtual_pad[i]) continue;
        c.pads[i] = c.physical[i];
        if (mute_pads) { c.pads[i] = GamepadState{}; c.pads[i].connected = c.physical[i].connected; }
    }
    for (const PadUpdate& u : c.pad_updates) if (c.virtual_pad[u.index]) c.pads[u.index] = u.state;
    c.pad_updates.clear();
    for (std::uint32_t i = 0; i < kMaxGamepads; ++i) if (resumed || (pads_back && !c.virtual_pad[i])) c.pads_before[i] = c.pads[i];
    for (std::uint32_t i = 0; i < kMaxJoysticks; ++i) {
        if (c.virtual_joystick[i]) continue;
        c.joysticks[i] = c.physical_joysticks[i];
        if (mute_pads) { c.joysticks[i] = JoystickState{}; c.joysticks[i].connected = c.physical_joysticks[i].connected; }
    }
    for (const JoystickUpdate& u : c.joystick_updates) if (c.virtual_joystick[u.index]) c.joysticks[u.index] = u.state;
    c.joystick_updates.clear();
    for (std::uint32_t i = 0; i < kMaxJoysticks; ++i) if (resumed || (pads_back && !c.virtual_joystick[i])) c.joysticks_before[i] = c.joysticks[i];
    for (std::uint32_t i = 0; i < kMaxGamepads; ++i) {
        if (c.pads_before[i].connected && !c.pads[i].connected) {
            c.pad_info[i] = GamepadInfo{};
            for (bool& a : c.armed[i]) a = true;
            if (c.active_pad == i) c.active_pad = kNoGamepad;
            epoch_bump = true;
        }
    }
    for (const InfoUpdate& u : c.info_updates) {
        if (u.index >= kMaxGamepads) continue;
        if (u.info.source == GamepadInfoSource::Injected && !c.virtual_pad[u.index]) continue;
        if (u.info.source != GamepadInfoSource::Injected && c.virtual_pad[u.index]) continue;
        GamepadInfo& dst = c.pad_info[u.index];
        if (dst.source == GamepadInfoSource::Store &&
            (u.info.source == GamepadInfoSource::System || u.info.source == GamepadInfoSource::Table)) continue;
        if (!same_gamepad_info(dst, u.info)) {
            dst = u.info;
            epoch_bump = true;
            if (dst.device_class == DeviceClass::GamepadGeneric && dst.source != GamepadInfoSource::Injected &&
                dst.source != GamepadInfoSource::None && generic_log_count < kMaxGamepads) {
                GenericLog& g = generic_logs[generic_log_count++];
                g.index = u.index;
                g.vendor = dst.vendor;
                g.product = dst.product;
                std::memcpy(g.name, dst.name, sizeof g.name);
            }
            if (c.active_pad == u.index && dst.device_class != DeviceClass::None && dst.device_class < DeviceClass::Count)
                c.detected = dst.device_class;
        }
    }
    c.info_updates.clear();
    for (std::uint32_t i = 0; i < kMaxGamepads; ++i) {
        if (!c.pads[i].connected) continue;
        if (!c.class_from_hardware && !c.virtual_pad[i]) continue;
        if (mute_pads && !c.virtual_pad[i]) continue;
        bool actuated = false;
        for (int b = 0; b < static_cast<int>(GamepadButton::Count); ++b) {
            if (c.pads[i].buttons[b] && !c.pads_before[i].buttons[b]) { actuated = true; break; }
        }
        for (int a = 0; a < static_cast<int>(GamepadAxis::Count); ++a) {
            const float mag = std::abs(c.pads[i].axes[a]);
            if (c.armed[i][a]) {
                if (mag >= 0.5f) { actuated = true; c.armed[i][a] = false; }
            } else if (mag < 0.25f) {
                c.armed[i][a] = true;
            }
        }
        if (actuated) {
            DeviceClass cls = c.pad_info[i].device_class;
            if (cls == DeviceClass::None || cls >= DeviceClass::Count) cls = DeviceClass::GamepadGeneric;
            candidate = cls;
            candidate_pad = i;
        }
    }
    if (candidate != DeviceClass::None) {
        c.detected = candidate;
        if (candidate_pad != kNoGamepad) c.active_pad = candidate_pad;
    }
    c.pinned = c.pending_pin;
    const DeviceClass active = c.pinned != DeviceClass::None ? c.pinned
        : (c.detected != DeviceClass::None ? c.detected : default_device_class());
    if (active != c.active_before) {
        ++c.device_epoch;
        epoch_bump = false;
        Event ev;
        ev.type = EventType::DeviceClassChanged;
        ev.device_class = active;
        ev.gamepad = is_pad_class(ev.device_class) ? c.active_pad : kNoGamepad;
        out.push_back(ev);
        c.active_before = active;
    } else if (epoch_bump) {
        ++c.device_epoch;
    }
    if (c.motion_reset) { c.motion_state = MotionState{}; c.motion_reset = false; }
    for (const MotionState& m : c.motion_updates) { c.motion_state = m; c.motion_state.available = true; }
    c.motion_updates.clear();
    if (c.modal.open) {
        auto& m = c.modal;
        std::erase_if(m.keys, [&](Key k) {
            if (c.keys[static_cast<int>(k)] && !c.key_released[static_cast<int>(k)]) return false;
            m.released.push_back(k);
            return true;
        });
        std::erase_if(m.buttons, [&](MouseButton b) {
            if (c.buttons[static_cast<int>(b)] && !c.button_released[static_cast<int>(b)]) return false;
            m.lifted.push_back(b);
            return true;
        });
        std::erase_if(m.native, [&](const NativeHeld& h) {
            if (native_held(c, h.code) && std::ranges::find(c.native_released, h.code) == c.native_released.end()) return false;
            m.native_up.push_back(h.code);
            return true;
        });
    }
    c.frame.assign(out.begin(), out.end());
    c.poll_thread.store(current_thread_id(), std::memory_order_release);
    publish_snapshot_locked(c);
    }
    for (const WindowId id : refocused) {
        apply_cursor(id);
        apply_secure_input(id);
    }
    if (stop_rumble) stop_gamepad_rumble();
    for (std::size_t i = 0; i < generic_log_count; ++i) {
        char msg[160];
        std::snprintf(msg, sizeof msg, "gamepad slot %u classified as gamepad-generic (vendor 0x%04x product 0x%04x name \"%s\")",
                      generic_logs[i].index, static_cast<unsigned>(generic_logs[i].vendor),
                      static_cast<unsigned>(generic_logs[i].product), generic_logs[i].name);
        core::emit(core::Severity::Info, "platform", msg);
    }
    detail::back_drain(out);
    return out.size();
}

void set_gamepad(std::uint32_t index, const GamepadState& state) {
    if (index >= kMaxGamepads) return;
    Core& c = core();
    std::lock_guard lock(c.mutex);
    c.physical[index] = state;
}

bool gamepad_slot_is_virtual(std::uint32_t index) noexcept {
    if (index >= kMaxGamepads) return false;
    Core& c = core();
    std::lock_guard lock(c.mutex);
    return c.virtual_pad[index];
}

void set_joystick(std::uint32_t index, const JoystickState& state) {
    if (index >= kMaxJoysticks) return;
    Core& c = core();
    std::lock_guard lock(c.mutex);
    c.physical_joysticks[index] = state;
}

void set_gamepad_info(std::uint32_t index, const GamepadInfo& info) {
    if (index >= kMaxGamepads || static_cast<std::uint8_t>(info.device_class) >= static_cast<std::uint8_t>(DeviceClass::Count)) {
        core::emit(core::Severity::Warning, "platform", "platform::set_gamepad_info() ignored out-of-range slot or device class");
        return;
    }
    GamepadInfo clean = info;
    clean.name[sizeof(clean.name) - 1] = '\0';
    Core& c = core();
    std::lock_guard lock(c.mutex);
    c.info_updates.push_back(InfoUpdate{index, clean});
}

void note_keyboard_layout_changed() noexcept {
    Core& c = core();
    std::lock_guard lock(c.mutex);
    c.layout_changed_pending = true;
    c.waiter.notify_all();
}

std::size_t gamepad_info_updates_capacity() noexcept {
    Core& c = core();
    std::lock_guard lock(c.mutex);
    return c.info_updates.capacity();
}

void set_motion(const MotionState& sample) {
    Core& c = core();
    std::lock_guard lock(c.mutex);
    c.motion_updates.push_back(sample);
    Event e;
    e.type = EventType::Motion;
    c.queue.push_back(e);
}

KeyboardProbe set_keyboard_probe(const KeyboardProbe& probe) {
    Core& c = core();
    std::lock_guard lock(c.mutex);
    const KeyboardProbe before = c.keyboard_probe;
    c.keyboard_probe = probe;
    c.probe_answers = false;
    c.asking_keyboard = false;
    std::fill(std::begin(c.chord_keys), std::end(c.chord_keys), false);
    std::fill(std::begin(c.denied_since), std::end(c.denied_since), std::int64_t{0});
    std::fill(std::begin(c.probe_released), std::end(c.probe_released), false);
    c.chord_typed = c.asked_by_denial = false;
    return before;
}

void ask_keyboard() {
    Core& c = core();
    std::lock_guard lock(c.mutex);
    c.asking_keyboard = true;
}

void note_cursor_captured(WindowId window, bool captured_now) noexcept {
    Core& c = core();
    std::lock_guard lock(c.mutex);
    if ((c.captured.count(window) != 0) == captured_now) return;
    if (captured_now) c.captured.insert(window); else c.captured.erase(window);
    start_places(c);
}

void filter_gamepad_rumble(std::uint32_t index, float& low, float& high) noexcept {
    Core& c = core();
    if (c.published_rumble_muted.load(std::memory_order_acquire)) {
        low = 0.0f;
        high = 0.0f;
    }
    if (index < 32) {
        const std::uint32_t bit = std::uint32_t{1} << index;
        if (low > 0.0f || high > 0.0f) c.rumbling.fetch_or(bit, std::memory_order_acq_rel); else c.rumbling.fetch_and(~bit, std::memory_order_acq_rel);
    }
    const RumbleObserver fn = c.rumble_observer.load(std::memory_order_acquire);
    if (fn != nullptr) fn(index, low, high, c.rumble_observer_user.load(std::memory_order_acquire));
}

void set_rumble_observer(RumbleObserver fn, void* user) noexcept {
    Core& c = core();
    c.rumble_observer.store(nullptr, std::memory_order_release);
    c.rumble_observer_user.store(user, std::memory_order_release);
    c.rumble_observer.store(fn, std::memory_order_release);
}

void window_deactivated(WindowId window) {
    bool stop_rumble = false;
    {
        Core& c = core();
        std::lock_guard lock(c.mutex);
        c.blurred.insert(window);
        stop_rumble = refresh_pad_mute_locked(c);
    }
    apply_secure_input(window);
    if (stop_rumble) stop_gamepad_rumble();
}

void application_deactivated() {
    std::vector<WindowId> ids;
    bool stop_rumble = false;
    {
        Core& c = core();
        std::lock_guard lock(c.mutex);
        ids.reserve(c.secure_inputs.size());
        for (const auto& [id, _] : c.secure_inputs) {
            c.blurred.insert(id);
            ids.push_back(id);
        }
        for (const WindowId id : c.gated) c.blurred.insert(id);
        stop_rumble = refresh_pad_mute_locked(c);
    }
    for (const WindowId id : ids) apply_secure_input(id);
    if (stop_rumble) stop_gamepad_rumble();
}

void release_window_secure_input(WindowId window) {
    {
        Core& c = core();
        std::lock_guard lock(c.mutex);
        if (const auto it = c.secure_inputs.find(window); it != c.secure_inputs.end()) it->second.want = false;
    }
    apply_secure_input(window);
    bool stop_rumble = false;
    {
        Core& c = core();
        std::lock_guard lock(c.mutex);
        if (const auto it = c.secure_inputs.find(window); it != c.secure_inputs.end() && !it->second.want && !it->second.now)
            c.secure_inputs.erase(it);
        c.gated.erase(window);
        c.blurred.erase(window);
        stop_rumble = refresh_pad_mute_locked(c);
    }
    if (stop_rumble) stop_gamepad_rumble();
}

void release_all_secure_input() {
    std::vector<WindowId> ids;
    {
        Core& c = core();
        std::lock_guard lock(c.mutex);
        ids.reserve(c.secure_inputs.size());
        for (auto& [id, st] : c.secure_inputs) {
            st.want = false;
            ids.push_back(id);
        }
    }
    for (const WindowId id : ids) apply_secure_input(id);
    Core& c = core();
    std::lock_guard lock(c.mutex);
    for (auto it = c.secure_inputs.begin(); it != c.secure_inputs.end();) {
        if (!it->second.want && !it->second.now) it = c.secure_inputs.erase(it);
        else ++it;
    }
    c.gated.clear();
    c.blurred.clear();
    (void)refresh_pad_mute_locked(c);
}

bool injected_mouse_position(WindowId window, float& x, float& y) noexcept {
    Core& c = core();
    std::lock_guard lock(c.mutex);
    const auto it = c.pointer.find(window);
    if (it == c.pointer.end()) return false;
    x = it->second.first;
    y = it->second.second;
    return true;
}

std::string english_key_label(Key k) {
    const int i = static_cast<int>(k);
    if (k >= Key::A && k <= Key::Z) return std::string(1, static_cast<char>('A' + (i - static_cast<int>(Key::A))));
    if (k >= Key::D0 && k <= Key::D9) return std::string(1, static_cast<char>('0' + (i - static_cast<int>(Key::D0))));
    if (k >= Key::F1 && k <= Key::F20) return "F" + std::to_string(i - static_cast<int>(Key::F1) + 1);
    if (k >= Key::Kp0 && k <= Key::Kp9) return "Num " + std::to_string(i - static_cast<int>(Key::Kp0));
    switch (k) {
        case Key::Space: return "Space"; case Key::Apostrophe: return "'"; case Key::Comma: return ","; case Key::Minus: return "-";
        case Key::Period: return "."; case Key::Slash: return "/"; case Key::Semicolon: return ";"; case Key::Equal: return "=";
        case Key::LeftBracket: return "["; case Key::Backslash: return "\\"; case Key::RightBracket: return "]"; case Key::GraveAccent: return "`";
        case Key::Escape: return "Escape"; case Key::Enter: return "Enter"; case Key::Tab: return "Tab"; case Key::Backspace: return "Backspace";
        case Key::Insert: return "Insert"; case Key::Delete: return "Delete"; case Key::Right: return "Right Arrow"; case Key::Left: return "Left Arrow";
        case Key::Down: return "Down Arrow"; case Key::Up: return "Up Arrow"; case Key::PageUp: return "Page Up"; case Key::PageDown: return "Page Down";
        case Key::Home: return "Home"; case Key::End: return "End"; case Key::CapsLock: return "Caps Lock"; case Key::ScrollLock: return "Scroll Lock";
        case Key::NumLock: return "Num Lock"; case Key::PrintScreen: return "Print Screen"; case Key::Pause: return "Pause";
        case Key::KpDecimal: return "Num ."; case Key::KpDivide: return "Num /"; case Key::KpMultiply: return "Num *"; case Key::KpSubtract: return "Num -";
        case Key::KpAdd: return "Num +"; case Key::KpEnter: return "Num Enter"; case Key::KpEqual: return "Num =";
        case Key::LeftShift: return "Left Shift"; case Key::LeftControl: return "Left Control"; case Key::LeftAlt: return "Left Alt"; case Key::LeftSuper: return "Left System";
        case Key::RightShift: return "Right Shift"; case Key::RightControl: return "Right Control"; case Key::RightAlt: return "Right Alt"; case Key::RightSuper: return "Right System";
        case Key::Menu: return "Context Menu";
        default: return {};
    }
}

}  // namespace backend

void stop_gamepad_rumble() {
    const std::uint32_t rumbling = core().rumbling.load(std::memory_order_acquire);
    for (std::uint32_t i = 0; i < kMaxGamepads; ++i)
        if ((rumbling >> i & 1u) != 0) set_gamepad_rumble(i, 0.0f, 0.0f);
}

bool key_down(Key k) noexcept { return read_key_bit(core(), core().published_keys, k); }
bool mouse_down(MouseButton b) noexcept {
    if (b >= MouseButton::Count) return false;
    const std::uint32_t mask = std::uint32_t{1} << static_cast<int>(b);
    return read_snapshot(core(), [mask](const Core& c) noexcept {
        return (c.published_buttons.load(std::memory_order_relaxed) & mask) != 0;
    });
}
const GamepadState& gamepad(std::uint32_t index) noexcept {
    static const GamepadState none;
    Core& c = core();
    const std::uint64_t owner = c.poll_thread.load(std::memory_order_acquire);
    if (owner != 0 && owner != current_thread_id()) {
        if (!c.gamepad_off_thread_reported.exchange(true, std::memory_order_relaxed))
            core::emit(core::Severity::Error, "platform", "platform::gamepad() called off the polling thread; use gamepad_snapshot()");
        return none;
    }
    return index < kMaxGamepads ? c.pads[index] : none;
}
GamepadState gamepad_snapshot(std::uint32_t index) noexcept {
    if (index >= kMaxGamepads) return {};
    Core& c = core();
    std::lock_guard lock(c.mutex);
    return c.pads[index];
}
const GamepadInfo& gamepad_info(std::uint32_t index) noexcept {
    static const GamepadInfo none;
    Core& c = core();
    const std::uint64_t owner = c.poll_thread.load(std::memory_order_acquire);
    if (owner != 0 && owner != current_thread_id()) {
        if (!c.gamepad_info_off_thread_reported.exchange(true, std::memory_order_relaxed))
            core::emit(core::Severity::Error, "platform", "platform::gamepad_info() called off the polling thread; use gamepad_info_snapshot()");
        return none;
    }
    return index < kMaxGamepads ? c.pad_info[index] : none;
}
GamepadInfo gamepad_info_snapshot(std::uint32_t index) noexcept {
    if (index >= kMaxGamepads) return {};
    Core& c = core();
    std::lock_guard lock(c.mutex);
    return c.pad_info[index];
}
JoystickState joystick_snapshot(std::uint32_t index) noexcept {
    if (index >= kMaxJoysticks) return {};
    Core& c = core();
    std::lock_guard lock(c.mutex);
    return c.joysticks[index];
}
bool joystick_pressed(std::uint32_t index, std::uint32_t button) noexcept {
    if (index >= kMaxJoysticks || button >= kMaxJoystickButtons) return false;
    const std::uint32_t mask = std::uint32_t{1} << button;
    return read_snapshot(core(), [index, mask](const Core& c) noexcept {
        return (c.published_joystick_pressed[index].load(std::memory_order_relaxed) & mask) != 0;
    });
}
bool joystick_released(std::uint32_t index, std::uint32_t button) noexcept {
    if (index >= kMaxJoysticks || button >= kMaxJoystickButtons) return false;
    const std::uint32_t mask = std::uint32_t{1} << button;
    return read_snapshot(core(), [index, mask](const Core& c) noexcept {
        return (c.published_joystick_released[index].load(std::memory_order_relaxed) & mask) != 0;
    });
}
DeviceClass active_device_class() noexcept {
    return read_snapshot(core(), [](const Core& c) noexcept {
        return static_cast<DeviceClass>(c.published_active_class.load(std::memory_order_relaxed));
    });
}
DeviceClass pending_active_device_class() noexcept {
    Core& c = core();
    std::lock_guard lock(c.mutex);
    if (c.pending_pin != DeviceClass::None) return c.pending_pin;
    return !c.device_class_reset && c.detected != DeviceClass::None ? c.detected : default_device_class();
}
DeviceClass detected_device_class() noexcept {
    return read_snapshot(core(), [](const Core& c) noexcept {
        return static_cast<DeviceClass>(c.published_detected_class.load(std::memory_order_relaxed));
    });
}
DeviceClass pinned_device_class() noexcept {
    return read_snapshot(core(), [](const Core& c) noexcept {
        return static_cast<DeviceClass>(c.published_pinned_class.load(std::memory_order_relaxed));
    });
}
std::uint32_t active_gamepad() noexcept {
    return read_snapshot(core(), [](const Core& c) noexcept {
        return c.published_active_pad.load(std::memory_order_relaxed);
    });
}
std::uint64_t device_epoch() noexcept {
    return core().published_device_epoch.load(std::memory_order_acquire);
}
void pin_device_class(DeviceClass cls) noexcept {
    if (static_cast<std::uint8_t>(cls) >= static_cast<std::uint8_t>(DeviceClass::Count)) return;
    Core& c = core();
    std::lock_guard lock(c.mutex);
    c.pending_pin = cls;
}
void set_class_from_hardware(bool follows) noexcept {
    Core& c = core();
    std::lock_guard lock(c.mutex);
    c.class_from_hardware = follows;
}
void set_input_timestamp(std::int64_t timestamp_ns) noexcept {
    Core& c = core();
    std::lock_guard lock(c.mutex);
    c.next_input_timestamp = timestamp_ns;
}
std::uint64_t input_frame() noexcept {
    return read_snapshot(core(), [](const Core& c) noexcept {
        return c.published_polls.load(std::memory_order_relaxed);
    });
}

std::uint32_t pointer_count(WindowId window) noexcept {
    Core& c = core();
    std::lock_guard lock(c.mutex);
    enable_pointers(c);
    std::uint32_t count = 0;
    for (std::uint32_t i = 0; i < c.pointers_size; ++i) if (c.pointers[i].window == window) ++count;
    return count;
}

bool pointer_at(WindowId window, std::uint32_t index, std::uint32_t width, std::uint32_t height, float scale, PointerState& out) noexcept {
    Core& c = core();
    std::lock_guard lock(c.mutex);
    enable_pointers(c);
    out = PointerState{};
    for (std::uint32_t i = 0; i < c.pointers_size; ++i) {
        if (c.pointers[i].window != window) continue;
        if (index-- == 0) { out = pointer_pixels(c.pointers[i], width, height, scale); return true; }
    }
    return false;
}

bool pointer_by_id(WindowId window, std::uint64_t id, std::uint32_t width, std::uint32_t height, float scale, PointerState& out) noexcept {
    Core& c = core();
    std::lock_guard lock(c.mutex);
    enable_pointers(c);
    out = PointerState{};
    for (std::uint32_t i = 0; i < c.pointers_size; ++i)
        if (c.pointers[i].window == window && c.pointers[i].id == id) { out = pointer_pixels(c.pointers[i], width, height, scale); return true; }
    return false;
}

bool pointer_at_slot(WindowId window, std::uint32_t slot, std::uint32_t width, std::uint32_t height, float scale, PointerState& out) noexcept {
    out = PointerState{};
    if (slot >= kMaxTouches) return false;
    Core& c = core();
    std::lock_guard lock(c.mutex);
    enable_pointers(c);
    const TouchRef& s = c.touch_slots[slot];
    if (!s.used || s.window != window) return false;
    for (std::uint32_t i = 0; i < c.pointers_size; ++i)
        if (c.pointers[i].window == window && c.pointers[i].id == s.id) { out = pointer_pixels(c.pointers[i], width, height, scale); return true; }
    return false;
}

bool primary_pointer(WindowId window, std::uint32_t width, std::uint32_t height, float scale, PointerState& out) noexcept {
    out = PointerState{};
    Core& c = core();
    std::lock_guard lock(c.mutex);
    enable_pointers(c);
    const TouchRef& s = c.primary_touch;
    if (!s.used || s.window != window) return false;
    for (std::uint32_t i = 0; i < c.pointers_size; ++i)
        if (c.pointers[i].window == window && c.pointers[i].id == s.id) {
            PointerState p = c.pointers[i];
            if (s.ended) {
                // a finger that landed with the same id in this poll has the record by now: the primary's lift is read from here
                if (!finished(p.phase)) p.delta_x = p.delta_y = 0.0f;
                p.phase = s.cancelled ? TouchPhase::Cancelled : TouchPhase::Ended;
                p.x = s.end_x;
                p.y = s.end_y;
                p.pressure = 0.0f;
                p.radius = 0.0f;
            }
            out = pointer_pixels(p, width, height, scale);
            out.tap = s.tap;
            return true;
        }
    return false;
}

std::uint32_t pointer_event_count(WindowId window) noexcept {
    Core& c = core();
    std::lock_guard lock(c.mutex);
    enable_pointers(c);
    std::uint32_t count = 0;
    for (const PointerState& ev : c.pointer_events) if (ev.window == window) ++count;
    return count;
}

bool pointer_event_at(WindowId window, std::uint32_t index, std::uint32_t width, std::uint32_t height, float scale, PointerState& out) noexcept {
    Core& c = core();
    std::lock_guard lock(c.mutex);
    enable_pointers(c);
    out = PointerState{};
    for (const PointerState& ev : c.pointer_events) {
        if (ev.window != window) continue;
        if (index-- == 0) { out = pointer_pixels(ev, width, height, scale); return true; }
    }
    return false;
}

std::span<const TouchPoint> touches() noexcept { return {core().touch_list, core().touch_count}; }
PenState pen_snapshot() noexcept {
    Core& c = core();
    std::lock_guard lock(c.mutex);
    return c.pen_state;
}
bool pen_tip_pressed() noexcept {
    return read_snapshot(core(), [](const Core& c) noexcept { return (c.published_pen_pressed.load(std::memory_order_relaxed) & kPenBitTip) != 0; });
}
bool pen_tip_released() noexcept {
    return read_snapshot(core(), [](const Core& c) noexcept { return (c.published_pen_released.load(std::memory_order_relaxed) & kPenBitTip) != 0; });
}
bool pen_eraser_pressed() noexcept {
    return read_snapshot(core(), [](const Core& c) noexcept { return (c.published_pen_pressed.load(std::memory_order_relaxed) & kPenBitEraser) != 0; });
}
bool pen_eraser_released() noexcept {
    return read_snapshot(core(), [](const Core& c) noexcept { return (c.published_pen_released.load(std::memory_order_relaxed) & kPenBitEraser) != 0; });
}
bool pen_barrel_pressed() noexcept {
    return read_snapshot(core(), [](const Core& c) noexcept { return (c.published_pen_pressed.load(std::memory_order_relaxed) & kPenBitBarrel) != 0; });
}
bool pen_barrel_released() noexcept {
    return read_snapshot(core(), [](const Core& c) noexcept { return (c.published_pen_released.load(std::memory_order_relaxed) & kPenBitBarrel) != 0; });
}
bool pen_upper_pressed() noexcept {
    return read_snapshot(core(), [](const Core& c) noexcept { return (c.published_pen_pressed.load(std::memory_order_relaxed) & kPenBitUpper) != 0; });
}
bool pen_upper_released() noexcept {
    return read_snapshot(core(), [](const Core& c) noexcept { return (c.published_pen_released.load(std::memory_order_relaxed) & kPenBitUpper) != 0; });
}
bool pen_in_range_pressed() noexcept {
    return read_snapshot(core(), [](const Core& c) noexcept { return (c.published_pen_pressed.load(std::memory_order_relaxed) & kPenBitInRange) != 0; });
}
bool pen_in_range_released() noexcept {
    return read_snapshot(core(), [](const Core& c) noexcept { return (c.published_pen_released.load(std::memory_order_relaxed) & kPenBitInRange) != 0; });
}
const MotionState& motion() noexcept { return core().motion_state; }

bool key_pressed(Key k) noexcept { return read_key_bit(core(), core().published_key_pressed, k); }
bool key_released(Key k) noexcept { return read_key_bit(core(), core().published_key_released, k); }
bool any_key_down() noexcept { return any_key_bit(core(), core().published_keys); }
bool any_key_pressed() noexcept { return any_key_bit(core(), core().published_key_pressed); }
bool any_key_released() noexcept { return any_key_bit(core(), core().published_key_released); }
void set_surface_lost_handler(SurfaceLostHandler handler, void* user) noexcept {
    SurfaceLost& h = surface_lost_handler();
    h.fn.store(nullptr);
    h.user.store(user);
    h.fn.store(handler);
}
bool native_key_down(std::uint32_t code) noexcept {
    if (code == 0) return false;
    Core& c = core();
    std::lock_guard lock(c.mutex);
    return native_held(c, code) != nullptr;
}
bool native_key_pressed(std::uint32_t code) noexcept {
    if (code == 0) return false;
    Core& c = core();
    std::lock_guard lock(c.mutex);
    return std::find(c.native_pressed.begin(), c.native_pressed.end(), code) != c.native_pressed.end();
}
bool native_key_released(std::uint32_t code) noexcept {
    if (code == 0) return false;
    Core& c = core();
    std::lock_guard lock(c.mutex);
    return std::find(c.native_released.begin(), c.native_released.end(), code) != c.native_released.end();
}
bool mouse_pressed(MouseButton b) noexcept {
    if (b >= MouseButton::Count) return false;
    const std::uint32_t mask = std::uint32_t{1} << static_cast<int>(b);
    return read_snapshot(core(), [mask](const Core& c) noexcept {
        return (c.published_button_pressed.load(std::memory_order_relaxed) & mask) != 0;
    });
}
bool mouse_released(MouseButton b) noexcept {
    if (b >= MouseButton::Count) return false;
    const std::uint32_t mask = std::uint32_t{1} << static_cast<int>(b);
    return read_snapshot(core(), [mask](const Core& c) noexcept {
        return (c.published_button_released.load(std::memory_order_relaxed) & mask) != 0;
    });
}
void frame_scroll(float& x, float& y) noexcept {
    const auto pair = read_snapshot(core(), [](const Core& c) noexcept {
        return std::pair<float, float>{c.published_scroll_x.load(std::memory_order_relaxed),
                                       c.published_scroll_y.load(std::memory_order_relaxed)};
    });
    x = pair.first;
    y = pair.second;
}
void frame_motion(float& dx, float& dy) noexcept {
    const auto pair = read_snapshot(core(), [](const Core& c) noexcept {
        return std::pair<float, float>{c.published_motion_x.load(std::memory_order_relaxed),
                                       c.published_motion_y.load(std::memory_order_relaxed)};
    });
    dx = pair.first;
    dy = pair.second;
}
std::string_view frame_text() noexcept {
    Core& c = core();
    const std::uint64_t owner = c.poll_thread.load(std::memory_order_acquire);
    if (owner != 0 && owner != current_thread_id()) {
        if (!c.frame_text_off_thread_reported.exchange(true, std::memory_order_relaxed))
            core::emit(core::Severity::Error, "platform", "platform::frame_text() called off the polling thread; use frame_text_copy()");
        return {};
    }
    return c.text;
}
std::string frame_text_copy() {
    Core& c = core();
    std::lock_guard lock(c.mutex);
    return c.text;
}
std::span<const Event> frame_events() noexcept { return core().frame; }

bool pointer_position(WindowId id, float& x, float& y) noexcept {
    Core& c = core();
    std::lock_guard lock(c.mutex);
    const std::pair<float, float>* at = pointer_of(c, id);
    if (at == nullptr) return false;
    x = at->first;
    y = at->second;
    return true;
}

void restart_pointer_motion() noexcept {
    Core& c = core();
    std::lock_guard lock(c.mutex);
    start_places(c);
    c.motion_x = c.motion_y = 0;
    publish_snapshot_locked(c);
}

void suspend_input(bool suspended) {
    Core& c = core();
    bool stop_rumble = false;
    {
        std::lock_guard lock(c.mutex);
        if (c.suspended == suspended) return;
        c.suspended = suspended;
        forget_places(c);
        if (suspended) {
            // what is held now was pressed for whatever showed before
            release_held(c);
            publish_snapshot_locked(c);
        }
        stop_rumble = refresh_pad_mute_locked(c);
    }
    apply_all_secure_inputs();
    if (stop_rumble) stop_gamepad_rumble();
}
void set_input_needs_focus(WindowId id, bool needs) {
    bool stop_rumble = false;
    {
        Core& c = core();
        std::lock_guard lock(c.mutex);
        if (needs) {
            c.gated.insert(id);
            if (has_display() && id != 0 && !window_focused(id)) c.blurred.insert(id);
        } else {
            c.gated.erase(id);
            c.blurred.erase(id);
        }
        stop_rumble = refresh_pad_mute_locked(c);
    }
    if (stop_rumble) stop_gamepad_rumble();
}
void set_ignore_unfocused_gamepads(bool ignore) noexcept {
    Core& c = core();
    std::lock_guard lock(c.mutex);
    c.ignore_unfocused_gamepads.store(ignore, std::memory_order_release);
    (void)refresh_pad_mute_locked(c);
}
bool ignore_unfocused_gamepads() noexcept {
    return core().ignore_unfocused_gamepads.load(std::memory_order_acquire);
}

void set_secure_text_input(WindowId id, bool enabled) {
    {
        Core& c = core();
        std::lock_guard lock(c.mutex);
        c.secure_inputs[id].want = enabled;
    }
    apply_secure_input(id);
    if (!enabled) {
        Core& c = core();
        std::lock_guard lock(c.mutex);
        if (const auto it = c.secure_inputs.find(id); it != c.secure_inputs.end() && !it->second.want && !it->second.now)
            c.secure_inputs.erase(it);
    }
}

bool secure_text_input_active(WindowId id) noexcept {
    Core& c = core();
    std::lock_guard lock(c.mutex);
    const auto it = c.secure_inputs.find(id);
    return it != c.secure_inputs.end() && it->second.now;
}

std::uint32_t secure_text_input_balance() noexcept {
    Core& c = core();
    std::lock_guard lock(c.mutex);
    return c.secure_balance;
}

void secure_text_input_counts(std::uint64_t& enables, std::uint64_t& disables) noexcept {
    Core& c = core();
    std::lock_guard lock(c.mutex);
    enables = c.secure_enables;
    disables = c.secure_disables;
}

bool cursor_captured(WindowId id) noexcept {
    Core& c = core();
    std::lock_guard lock(c.mutex);
    return c.captured.count(id) != 0;
}

void set_cursor_mode(WindowId id, CursorMode mode, bool visible) {
    Core& c = core();
    {
        std::lock_guard lock(c.mutex);
        CursorWish& w = c.cursors[id].want;
        w.mode = mode;
        w.visible = visible;
    }
    apply_cursor(id);
}

CursorMode cursor_mode(WindowId id, bool* visible) noexcept {
    Core& c = core();
    std::lock_guard lock(c.mutex);
    const auto it = c.cursors.find(id);
    if (visible != nullptr) *visible = it == c.cursors.end() || it->second.want.visible;
    return it == c.cursors.end() ? CursorMode::None : it->second.want.mode;
}

void set_cursor_shape(WindowId id, CursorShape shape) {
    if (static_cast<std::uint8_t>(shape) >= static_cast<std::uint8_t>(CursorShape::Count)) shape = CursorShape::Arrow;
    Core& c = core();
    {
        std::lock_guard lock(c.mutex);
        c.cursors[id].want.shape = shape;
    }
    apply_cursor(id);
}

CursorShape cursor_shape(WindowId id) noexcept {
    Core& c = core();
    std::lock_guard lock(c.mutex);
    const auto it = c.cursors.find(id);
    return it == c.cursors.end() ? CursorShape::Arrow : it->second.want.shape;
}

void backend::release_window_cursor(WindowId id) noexcept {
    bool had = false;
    {
        Core& c = core();
        std::lock_guard lock(c.mutex);
        if (const auto it = c.cursors.find(id); it != c.cursors.end()) {
            had = true;
            it->second.want = CursorWish{};
        }
    }
    if (had) apply_cursor(id);
    Core& c = core();
    std::lock_guard lock(c.mutex);
    c.cursors.erase(id);
}

bool post_native_pointer(WindowId window, EventType type, MouseButton button, float x, float y) {
    return window != 0 && backend::native_post_pointer(window, type, button, x, y);
}
bool gamepad_pressed(std::uint32_t index, GamepadButton b) noexcept {
    if (index >= kMaxGamepads || b >= GamepadButton::Count) return false;
    const std::uint32_t mask = std::uint32_t{1} << static_cast<int>(b);
    return read_snapshot(core(), [index, mask](const Core& c) noexcept {
        return (c.published_pad_pressed[index].load(std::memory_order_relaxed) & mask) != 0;
    });
}
bool gamepad_released(std::uint32_t index, GamepadButton b) noexcept {
    if (index >= kMaxGamepads || b >= GamepadButton::Count) return false;
    const std::uint32_t mask = std::uint32_t{1} << static_cast<int>(b);
    return read_snapshot(core(), [index, mask](const Core& c) noexcept {
        return (c.published_pad_released[index].load(std::memory_order_relaxed) & mask) != 0;
    });
}

ContainedInput::ContainedInput(bool contained) noexcept : outer_(t_contained) { t_contained = t_contained || contained; }
ContainedInput::~ContainedInput() { t_contained = outer_; }

void inject_key(WindowId window, Key key, bool down, bool repeat) {
    if (key == Key::Unknown || key >= Key::Count) return;
    Core& c = core();
    std::lock_guard lock(c.mutex);
    c.injected_keys[static_cast<int>(key)] = down;
    Event e;
    e.type = down ? EventType::KeyDown : EventType::KeyUp;
    e.window = window;
    e.key = key;
    e.repeat = down && repeat;
    e.mods = mods_of(c.injected_keys);
    push_locked(c, e);
}

void inject_keyboard_state(WindowId window, std::span<const Key> pressed) {
    bool want[static_cast<int>(Key::Count)] = {};
    for (const Key k : pressed) if (k != Key::Unknown && k < Key::Count) want[static_cast<int>(k)] = true;
    for (int k = 1; k < static_cast<int>(Key::Count); ++k) {
        bool held;
        { Core& c = core(); std::lock_guard lock(c.mutex); held = c.injected_keys[k]; }
        if (held != want[k]) inject_key(window, static_cast<Key>(k), want[k]);
    }
}

void inject_text(WindowId window, std::string_view utf8) {
    Core& c = core();
    std::lock_guard lock(c.mutex);
    for (std::size_t i = 0; i < utf8.size();) {
        const auto b = static_cast<unsigned char>(utf8[i]);
        const std::size_t len = b < 0x80 ? 1 : (b >> 5) == 0x6 ? 2 : (b >> 4) == 0xE ? 3 : (b >> 3) == 0x1E ? 4 : 0;
        std::uint32_t cp = 0xFFFD;
        if (len != 0 && i + len <= utf8.size()) {
            cp = len == 1 ? b : b & (0xFFu >> (len + 1));
            for (std::size_t k = 1; k < len; ++k) {
                const auto cont = static_cast<unsigned char>(utf8[i + k]);
                if ((cont & 0xC0) != 0x80) { cp = 0xFFFD; break; }
                cp = (cp << 6) | (cont & 0x3Fu);
            }
            if ((cp >= 0xD800u && cp <= 0xDFFFu) || cp > 0x10FFFFu) cp = 0xFFFDu;
        }
        i += (len == 0 || i + len > utf8.size()) ? 1 : len;
        Event e;
        e.type = EventType::Text;
        e.window = window;
        e.codepoint = cp;
        push_locked(c, e);
    }
}

namespace {
void inject_move(WindowId window, float x, float y, bool place) {
    Core& c = core();
    std::lock_guard lock(c.mutex);
    const bool locked = c.captured.count(window) != 0;
    Event e;
    e.type = EventType::MouseMove;
    e.window = window;
    e.x = x;
    e.y = y;
    e.pointer_kind = PointerKind::Mouse;
    e.pressure = c.injected_buttons[static_cast<int>(MouseButton::Left)] ? 1.0f : 0.0f;
    e.mods = mods_of(c.injected_keys);
    e.injected = true;
    stamp_move(c, e, locked && !place);
    if (!locked) c.pointer[window] = {x, y};
    push_locked(c, e);
}
}  // namespace

void inject_mouse_move(WindowId window, float x, float y) { inject_move(window, x, y, false); }
void inject_pointer_place(WindowId window, float x, float y) { inject_move(window, x, y, true); }

void restart_injected_pointer() noexcept {
    Core& c = core();
    std::lock_guard lock(c.mutex);
    c.last_place[1].start = true;
}

void inject_mouse_button(WindowId window, MouseButton button, bool down) {
    if (button >= MouseButton::Count) return;
    Core& c = core();
    std::lock_guard lock(c.mutex);
    c.injected_buttons[static_cast<int>(button)] = down;
    Event e;
    e.type = down ? EventType::MouseDown : EventType::MouseUp;
    e.window = window;
    e.button = button;
    e.pointer_kind = PointerKind::Mouse;
    e.pressure = down ? 1.0f : 0.0f;
    if (const std::pair<float, float>* at = pointer_of(c, window)) { e.x = at->first; e.y = at->second; }
    e.mods = mods_of(c.injected_keys);
    push_locked(c, e);
}

void inject_scroll(WindowId window, float dx, float dy) {
    Core& c = core();
    std::lock_guard lock(c.mutex);
    Event e;
    e.type = EventType::MouseScroll;
    e.window = window;
    e.x = dx;
    e.y = dy;
    e.pointer_kind = PointerKind::Mouse;
    e.pressure = 0.0f;
    e.mods = mods_of(c.injected_keys);
    push_locked(c, e);
}

void inject_touch(WindowId window, TouchPhase phase, std::uint32_t finger, float x, float y, float pressure, float radius) {
    Core& c = core();
    std::lock_guard lock(c.mutex);
    Event e;
    if (phase == TouchPhase::Stationary) return;
    e.type = phase == TouchPhase::Began ? EventType::TouchBegan : phase == TouchPhase::Moved ? EventType::TouchMoved
           : phase == TouchPhase::Ended ? EventType::TouchEnded : EventType::TouchCancelled;
    e.window = window;
    e.touch = finger;
    e.x = x;
    e.y = y;
    e.pointer_kind = PointerKind::Touch;
    const bool terminal = phase == TouchPhase::Ended || phase == TouchPhase::Cancelled;
    e.pressure = terminal ? 0.0f : sanitize_pressure(pressure, 1.0f);
    e.radius = terminal ? 0.0f : sanitize_radius(radius);
    e.mods = mods_of(c.injected_keys);
    if (terminal) c.injected_fingers.erase(finger); else c.injected_fingers.insert(finger);
    push_locked(c, e);
}

void inject_pen(WindowId window, const PenInput& input) {
    Core& c = core();
    std::lock_guard lock(c.mutex);
    Event e;
    e.window = window;
    e.touch = input.id;
    e.x = input.x;
    e.y = input.y;
    e.pointer_kind = PointerKind::Pen;
    e.eraser = input.eraser;
    e.barrel = input.barrel;
    e.upper = input.upper;
    e.turn = sanitize_turn(input.turn);
    e.tablet = input.tablet;
    e.tilt_x = sanitize_tilt(input.tilt_x);
    e.tilt_y = sanitize_tilt(input.tilt_y);
    e.mods = mods_of(c.injected_keys);
    if (!input.in_range) {
        if (c.injected_pen_ids.erase(input.id) != 0) {
            Event cancel = e;
            cancel.type = EventType::TouchCancelled;
            cancel.pressure = 0.0f;
            cancel.radius = 0.0f;
            push_locked(c, cancel);
        }
        e.type = EventType::PenLeave;
        e.pressure = 0.0f;
        e.radius = 0.0f;
        c.injected_pen_in_range = false;
        push_locked(c, e);
        return;
    }
    c.injected_pen_in_range = true;
    c.injected_pen_window = window;
    if (input.phase == TouchPhase::Stationary) {
        e.type = EventType::PenHover;
        e.pressure = 0.0f;
        e.radius = sanitize_radius(input.radius);
        push_locked(c, e);
        return;
    }
    const bool terminal = input.phase == TouchPhase::Ended || input.phase == TouchPhase::Cancelled;
    e.type = input.phase == TouchPhase::Began ? EventType::TouchBegan : input.phase == TouchPhase::Moved ? EventType::TouchMoved
           : input.phase == TouchPhase::Ended ? EventType::TouchEnded : EventType::TouchCancelled;
    e.pressure = terminal ? 0.0f : sanitize_pressure(input.pressure, 1.0f);
    e.radius = terminal ? 0.0f : sanitize_radius(input.radius);
    if (terminal) c.injected_pen_ids.erase(input.id); else c.injected_pen_ids.insert(input.id);
    push_locked(c, e);
}

void inject_motion(const MotionState& sample) {
    Core& c = core();
    std::lock_guard lock(c.mutex);
    c.motion_updates.push_back(sample);
    if (c.motion_updates.back().timestamp_ns == 0) c.motion_updates.back().timestamp_ns = monotonic_ns();
    Event e;
    e.type = EventType::Motion;
    push_locked(c, e);
}

std::uint32_t add_virtual_gamepad() noexcept {
    return add_virtual_gamepad(DeviceClass::GamepadGeneric);
}

std::uint32_t add_virtual_gamepad(DeviceClass cls) noexcept {
    if (cls == DeviceClass::None || static_cast<std::uint8_t>(cls) >= static_cast<std::uint8_t>(DeviceClass::Count))
        cls = DeviceClass::GamepadGeneric;
    Core& c = core();
    std::lock_guard lock(c.mutex);
    for (std::uint32_t i = 0; i < kMaxGamepads; ++i) {
        if (c.virtual_pad[i] || c.physical[i].connected || c.pads[i].connected) continue;
        c.virtual_pad[i] = true;
        GamepadState connected;
        connected.connected = true;
        c.pad_updates.push_back({i, connected});
        GamepadInfo info;
        info.device_class = cls;
        info.source = GamepadInfoSource::Injected;
        copy_info_name(info.name, "Virtual gamepad");
        c.info_updates.push_back(InfoUpdate{i, info});
        Event e;
        e.type = EventType::GamepadConnected;
        e.gamepad = i;
        push_locked(c, e);
        return i;
    }
    return kNoGamepad;
}

void remove_virtual_gamepad(std::uint32_t index) noexcept {
    if (index >= kMaxGamepads) return;
    Core& c = core();
    std::lock_guard lock(c.mutex);
    if (!c.virtual_pad[index]) return;
    c.virtual_pad[index] = false;
    std::erase_if(c.info_updates, [index](const InfoUpdate& u) { return u.index == index && u.info.source == GamepadInfoSource::Injected; });
    Event e;
    e.type = EventType::GamepadDisconnected;
    e.gamepad = index;
    push_locked(c, e);
}

bool inject_gamepad_state(std::uint32_t index, const GamepadState& state) {
    if (index >= kMaxGamepads) return false;
    Core& c = core();
    std::lock_guard lock(c.mutex);
    if (!c.virtual_pad[index]) return false;
    GamepadState s = state;
    s.connected = true;
    c.pad_updates.push_back({index, s});
    return true;
}

std::uint32_t add_virtual_joystick() noexcept {
    Core& c = core();
    std::lock_guard lock(c.mutex);
    for (std::uint32_t i = kMaxJoysticks; i-- > 0;) {
        if (c.virtual_joystick[i] || c.physical_joysticks[i].connected || c.joysticks[i].connected) continue;
        c.virtual_joystick[i] = true;
        JoystickState connected;
        connected.connected = true;
        c.joystick_updates.push_back({i, connected});
        return i;
    }
    return kNoJoystick;
}

void remove_virtual_joystick(std::uint32_t index) noexcept {
    if (index >= kMaxJoysticks) return;
    Core& c = core();
    std::lock_guard lock(c.mutex);
    c.virtual_joystick[index] = false;
    std::erase_if(c.joystick_updates, [index](const JoystickUpdate& u) { return u.index == index; });
}

bool inject_joystick_state(std::uint32_t index, const JoystickState& state) {
    if (index >= kMaxJoysticks) return false;
    Core& c = core();
    std::lock_guard lock(c.mutex);
    if (!c.virtual_joystick[index]) return false;
    JoystickState s = state;
    s.connected = true;
    s.stick_x = sanitize_tilt(s.stick_x);
    s.stick_y = sanitize_tilt(s.stick_y);
    s.z = sanitize_tilt(s.z);
    s.twist = sanitize_tilt(s.twist);
    s.hat_x = sanitize_tilt(s.hat_x);
    s.hat_y = sanitize_tilt(s.hat_y);
    c.joystick_updates.push_back({index, s});
    return true;
}

void reset_injected_input() {
    Core& c = core();
    std::lock_guard lock(c.mutex);
    bool up_keys[kKeyCount] = {};
    bool up_buttons[static_cast<int>(MouseButton::Count)] = {};
    std::copy(std::begin(c.injected_keys), std::end(c.injected_keys), std::begin(up_keys));
    std::copy(std::begin(c.injected_buttons), std::end(c.injected_buttons), std::begin(up_buttons));
    publish_snapshot_locked(c, up_keys, up_buttons);
    for (int k = 1; k < static_cast<int>(Key::Count); ++k) {
        if (!c.injected_keys[k]) continue;
        c.injected_keys[k] = false;
        Event e;
        e.type = EventType::KeyUp;
        e.key = static_cast<Key>(k);
        push_locked(c, e);
    }
    for (int b = 0; b < static_cast<int>(MouseButton::Count); ++b) {
        if (!c.injected_buttons[b]) continue;
        c.injected_buttons[b] = false;
        Event e;
        e.type = EventType::MouseUp;
        e.button = static_cast<MouseButton>(b);
        e.pointer_kind = PointerKind::Mouse;
        e.pressure = 0.0f;
        if (const auto it = c.at.find(0); it != c.at.end()) { e.x = it->second.first; e.y = it->second.second; }
        push_locked(c, e);
    }
    for (const std::uint32_t finger : c.injected_fingers) {
        Event e;
        e.type = EventType::TouchCancelled;
        e.touch = finger;
        e.pressure = 0.0f;
        e.radius = 0.0f;
        for (std::uint32_t i = 0; i < c.touch_count; ++i) {
            const TouchPoint& t = c.touch_list[i];
            if (t.id == finger) { e.window = t.window; e.x = t.x; e.y = t.y; e.pointer_kind = t.pointer_kind; break; }
        }
        for (auto it = c.queue.rbegin(); it != c.queue.rend(); ++it) {
            if (it->touch == finger && (it->type == EventType::TouchBegan || it->type == EventType::TouchMoved)) {
                e.window = it->window;
                e.x = it->x;
                e.y = it->y;
                e.pointer_kind = it->pointer_kind;
                break;
            }
        }
        push_locked(c, e);
    }
    c.injected_fingers.clear();
    for (const std::uint32_t pen_id : c.injected_pen_ids) {
        Event e;
        e.type = EventType::TouchCancelled;
        e.window = c.injected_pen_window;
        e.touch = pen_id;
        e.pointer_kind = PointerKind::Pen;
        e.pressure = 0.0f;
        e.radius = 0.0f;
        for (std::uint32_t i = 0; i < c.touch_count; ++i) {
            const TouchPoint& t = c.touch_list[i];
            if (t.id == pen_id) { e.window = t.window; e.x = t.x; e.y = t.y; e.eraser = t.eraser; e.barrel = t.barrel; break; }
        }
        for (auto it = c.queue.rbegin(); it != c.queue.rend(); ++it) {
            if (it->pointer_kind == PointerKind::Pen && it->touch == pen_id && (it->type == EventType::TouchBegan || it->type == EventType::TouchMoved)) {
                e.window = it->window;
                e.x = it->x;
                e.y = it->y;
                e.eraser = it->eraser;
                e.barrel = it->barrel;
                break;
            }
        }
        push_locked(c, e);
    }
    c.injected_pen_ids.clear();
    if (c.injected_pen_in_range) {
        Event leave;
        leave.type = EventType::PenLeave;
        leave.window = c.injected_pen_window;
        leave.pointer_kind = PointerKind::Pen;
        leave.pressure = 0.0f;
        c.injected_pen_in_range = false;
        push_locked(c, leave);
    }
    c.pointer.clear();
    c.motion_updates.clear();
    c.motion_reset = true;
    c.device_class_reset = true;
    c.pad_updates.clear();
    std::erase_if(c.info_updates, [](const InfoUpdate& u) { return u.info.source == GamepadInfoSource::Injected; });
    for (std::uint32_t i = 0; i < kMaxGamepads; ++i) {
        if (!c.virtual_pad[i]) continue;
        c.virtual_pad[i] = false;
        Event e;
        e.type = EventType::GamepadDisconnected;
        e.gamepad = i;
        push_locked(c, e);
    }
    c.joystick_updates.clear();
    std::fill(std::begin(c.virtual_joystick), std::end(c.virtual_joystick), false);
}

void wait_events(double timeout_seconds) {
    if (take_wake() || !(timeout_seconds > 0)) return;
    if (const backend::NativeWait wait = native_wait().load()) {
        wait(timeout_seconds);
        (void)take_wake();  // a wake that ended the native wait is spent: the next wait waits
        return;
    }
    Core& c = core();
    std::unique_lock lock(c.mutex);
    c.waiter.wait_for(lock, std::chrono::duration<double>(timeout_seconds), [&] { return c.woken || !c.queue.empty(); });
    c.woken = false;
}

bool detail::wait_events_woken(double timeout_seconds) noexcept {
    if (take_wake()) return true;
    if (const backend::NativeWait wait = native_wait().load()) {
        const std::int64_t start = monotonic_ns();
        wait(timeout_seconds);
        const bool woken = take_wake();
        return woken || static_cast<double>(monotonic_ns() - start) < timeout_seconds * 1e9 * 0.9;
    }
    Core& c = core();
    std::unique_lock lock(c.mutex);
    const bool woken = c.waiter.wait_for(lock, std::chrono::duration<double>(timeout_seconds), [&] { return c.woken || !c.queue.empty(); });
    c.woken = false;
    return woken;
}

void wake_events() noexcept {
    Core& c = core();
    {
        std::lock_guard lock(c.mutex);
        c.woken = true;
    }
    c.waiter.notify_all();
    if (const backend::NativeWake wake = native_wake().load()) wake();
}

}  // namespace jage::platform
