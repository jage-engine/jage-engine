// The input service: the platform's keyboard, mouse and gamepads with the edges of the input frame, and injection (chapter 04).
#include <atomic>
#include <cctype>
#include <cstring>
#include <string>
#include <unordered_set>
#include <vector>

#include "internal.hpp"
#include "jage/core/profiler.hpp"
#include "jage/platform/inject.hpp"
#include "jage/platform/pen.hpp"
#include "jage/platform/pointer.hpp"
#include "jage/platform/window.hpp"
#include "jage/ui/input_glyphs.hpp"

namespace jage::scripting::bindings::detail {
namespace {

using platform::Key;

std::atomic<bool> g_input_loading{false};
std::atomic<bool> g_input_closed{false};
std::atomic<bool> g_input_overlay{false};
// loading game code or a game view without play focus: every read is at rest
bool blocked() noexcept { return g_input_loading.load(std::memory_order_acquire) || g_input_closed.load(std::memory_order_acquire) || g_input_overlay.load(std::memory_order_acquire); }
std::atomic<std::uint32_t> g_post_load_class{0};

struct Injected {
    float x = 0, y = 0;
    std::uint32_t buttons = 0;
    bool moved = false;
};
Injected& injected() {
    static Injected i;
    return i;
}

bool valid_key(std::uint32_t k) { return k > 0 && k < static_cast<std::uint32_t>(Key::Count); }

void poll() {
    static std::vector<platform::Event> events;
    events.clear();
    (void)platform::poll_events(events);
}
std::int32_t key(std::uint32_t k, std::uint32_t query) {
    if (blocked()) return 0;
    if (k == 0) {  // any key
        switch (query) {
            case JAGE_INPUT_DOWN: return platform::any_key_down() ? 1 : 0;
            case JAGE_INPUT_PRESSED: return platform::any_key_pressed() ? 1 : 0;
            case JAGE_INPUT_RELEASED: return platform::any_key_released() ? 1 : 0;
            case JAGE_INPUT_TEXT_ENTRY: return host().text_entry.load(std::memory_order_relaxed) ? 1 : 0;
            default: return 0;
        }
    }
    if (!valid_key(k)) return 0;
    const auto pk = static_cast<Key>(k);
    switch (query) {
        case JAGE_INPUT_DOWN: return platform::key_down(pk) ? 1 : 0;
        case JAGE_INPUT_PRESSED: return platform::key_pressed(pk) ? 1 : 0;
        case JAGE_INPUT_RELEASED: return platform::key_released(pk) ? 1 : 0;
        default: return 0;
    }
}
std::int32_t native_key(std::uint32_t code, std::uint32_t query) {
    if (blocked()) return 0;
    switch (query) {
        case JAGE_INPUT_DOWN: return platform::native_key_down(code) ? 1 : 0;
        case JAGE_INPUT_PRESSED: return platform::native_key_pressed(code) ? 1 : 0;
        case JAGE_INPUT_RELEASED: return platform::native_key_released(code) ? 1 : 0;
        default: return 0;
    }
}
std::int32_t mouse_button(std::uint32_t b, std::uint32_t query) {
    if (blocked()) return 0;
    if (b >= static_cast<std::uint32_t>(platform::MouseButton::Count)) return 0;
    const auto pb = static_cast<platform::MouseButton>(b);
    switch (query) {
        case JAGE_INPUT_DOWN: return platform::mouse_down(pb) ? 1 : 0;
        case JAGE_INPUT_PRESSED: return platform::mouse_pressed(pb) ? 1 : 0;
        case JAGE_INPUT_RELEASED: return platform::mouse_released(pb) ? 1 : 0;
        default: return 0;
    }
}
void pointer(JagePointerState* out) {
    if (out == nullptr) return;
    *out = JagePointerState{};
    if (blocked()) return;
    // where the window's events placed the pointer; the system's cursor before the first one
    if (!platform::pointer_position(host().window, out->x, out->y)) platform::mouse_position(host().window, out->x, out->y);
    platform::frame_motion(out->delta_x, out->delta_y);
    view_point(out->x, out->y);
    const float dpi = pointer_scale();  // points to pixels
    out->x *= dpi;
    out->y *= dpi;
    out->delta_x *= dpi * view_scale();
    out->delta_y *= dpi * view_scale();
    platform::frame_scroll(out->scroll_x, out->scroll_y);
    for (std::uint32_t b = 0; b < static_cast<std::uint32_t>(platform::MouseButton::Count); ++b) {
        const auto pb = static_cast<platform::MouseButton>(b);
        if (platform::mouse_down(pb)) out->down |= 1u << b;
        if (platform::mouse_pressed(pb)) out->pressed |= 1u << b;
        if (platform::mouse_released(pb)) out->released |= 1u << b;
    }
}
std::uint32_t touch_count() {
    if (blocked()) return 0;
    return platform::pointer_count(host().window);
}

static_assert(sizeof(JageTouchState) == 72);
static_assert(sizeof(JagePenState) == 56);
static_assert(JAGE_POINTER_MOUSE == static_cast<std::uint32_t>(platform::PointerKind::Mouse));
static_assert(JAGE_POINTER_TOUCH == static_cast<std::uint32_t>(platform::PointerKind::Touch));
static_assert(JAGE_POINTER_PEN == static_cast<std::uint32_t>(platform::PointerKind::Pen));

void fill_touch_state(const platform::PointerState& p, JageTouchState& out) noexcept {
    out.id = p.id;
    out.timestamp_ns = p.timestamp_ns;
    out.phase = static_cast<std::uint32_t>(p.phase);
    out.flags = (ui_holds_contact(p.id) ? JAGE_TOUCH_HELD_BY_UI : 0u) |
                (p.eraser ? JAGE_TOUCH_ERASER : 0u) |
                (p.barrel ? JAGE_TOUCH_BARREL : 0u) |
                (p.upper ? JAGE_TOUCH_UPPER : 0u);
    out.x = p.x;
    out.y = p.y;
    out.normalized_x = p.normalized_x;
    out.normalized_y = p.normalized_y;
    out.delta_x = p.delta_x;
    out.delta_y = p.delta_y;
    out.pressure = p.pressure;
    out.radius = p.radius;
    out.tilt_x = p.tilt_x;
    out.tilt_y = p.tilt_y;
    out.pointer_type = static_cast<std::uint32_t>(p.pointer_kind);
    out.turn = p.turn;
}

// a contact in a game view's target pixels
void view_touch(JageTouchState& out) noexcept {
    if (host().view_scale <= 0) return;
    view_pixels(out.x, out.y);
    out.delta_x *= view_scale();
    out.delta_y *= view_scale();
    out.radius *= view_scale();
    if (host().width > 0) out.normalized_x = out.x / static_cast<float>(host().width);
    if (host().height > 0) out.normalized_y = out.y / static_cast<float>(host().height);
}

std::int32_t touch_read(std::uint64_t key, bool by_id, JageTouchState* out) {
    if (out == nullptr) return 0;
    *out = JageTouchState{};
    if (blocked()) return 0;
    platform::PointerState p;
    const Host& h = host();
    const bool found = by_id ? platform::pointer_by_id(h.window, key, h.width, h.height, pointer_scale(), p)
                            : platform::pointer_at(h.window, static_cast<std::uint32_t>(key), h.width, h.height, pointer_scale(), p);
    if (!found) return 0;
    fill_touch_state(p, *out);
    view_touch(*out);
    return 1;
}
std::int32_t touch_at(std::uint32_t index, JageTouchState* out) { return touch_read(index, false, out); }
std::int32_t touch_by_id(std::uint64_t id, JageTouchState* out) { return touch_read(id, true, out); }
void inject_touch(std::uint32_t id, std::uint32_t phase, float x, float y) {
    if (phase > static_cast<std::uint32_t>(platform::TouchPhase::Cancelled)) return;
    const float scale = pointer_scale();
    float wx = x / scale, wy = y / scale;
    unview_point(wx, wy);
    platform::inject_touch(host().window, static_cast<platform::TouchPhase>(phase), id, wx, wy);
}
std::uint32_t touch_event_count() {
    if (blocked()) return 0;
    return platform::pointer_event_count(host().window);
}
std::int32_t touch_event_at(std::uint32_t index, JageTouchState* out) {
    if (out == nullptr) return 0;
    *out = JageTouchState{};
    if (blocked()) return 0;
    platform::PointerState p;
    const Host& h = host();
    if (!platform::pointer_event_at(h.window, index, h.width, h.height, pointer_scale(), p)) return 0;
    fill_touch_state(p, *out);
    view_touch(*out);
    return 1;
}
void inject_touch_sample(std::uint32_t id, std::uint32_t phase, float x, float y, float pressure, float radius) {
    if (phase > static_cast<std::uint32_t>(platform::TouchPhase::Cancelled)) return;
    const float scale = pointer_scale();
    float wx = x / scale, wy = y / scale;
    unview_point(wx, wy);
    platform::inject_touch(host().window, static_cast<platform::TouchPhase>(phase), id, wx, wy, pressure, radius / scale / view_scale());
}
void pen(JagePenState* out) {
    if (out == nullptr) return;
    *out = JagePenState{};
    if (blocked()) return;
    const platform::PenState s = platform::pen_snapshot();
    const float dpi = pointer_scale();
    out->flags = (s.in_range ? JAGE_PEN_IN_RANGE : 0u) |
                 (s.tip ? JAGE_PEN_TIP : 0u) |
                 (s.contact && s.eraser ? JAGE_PEN_ERASER : 0u) |
                 (s.eraser ? JAGE_PEN_INVERTED : 0u) |
                 (s.barrel ? JAGE_PEN_BARREL : 0u) |
                 (s.upper ? JAGE_PEN_UPPER : 0u);
    out->pressed = (platform::pen_in_range_pressed() ? JAGE_PEN_IN_RANGE : 0u) |
                   (platform::pen_tip_pressed() ? JAGE_PEN_TIP : 0u) |
                   (platform::pen_eraser_pressed() ? JAGE_PEN_ERASER : 0u) |
                   (platform::pen_barrel_pressed() ? JAGE_PEN_BARREL : 0u) |
                   (platform::pen_upper_pressed() ? JAGE_PEN_UPPER : 0u);
    out->released = (platform::pen_in_range_released() ? JAGE_PEN_IN_RANGE : 0u) |
                    (platform::pen_tip_released() ? JAGE_PEN_TIP : 0u) |
                    (platform::pen_eraser_released() ? JAGE_PEN_ERASER : 0u) |
                    (platform::pen_barrel_released() ? JAGE_PEN_BARREL : 0u) |
                    (platform::pen_upper_released() ? JAGE_PEN_UPPER : 0u);
    out->id = s.id;
    float px = s.x, py = s.y;
    view_point(px, py);
    out->x = px * dpi;
    out->y = py * dpi;
    out->delta_x = s.delta_x * dpi * view_scale();
    out->delta_y = s.delta_y * dpi * view_scale();
    out->pressure = s.pressure;
    out->radius = s.radius * dpi * view_scale();
    out->tilt_x = s.tilt_x;
    out->tilt_y = s.tilt_y;
    out->turn = s.turn;
    out->tablet = s.tablet;
}
std::uint32_t tablet(scripting::TextOutput out, std::uint32_t id) {
    const platform::PenTablet t = platform::pen_tablet(id);
    return copy_out(t.key + "\n" + t.name, out);
}
void inject_pen(const JagePenState* state, std::uint32_t phase) {
    if (state == nullptr || phase > static_cast<std::uint32_t>(platform::TouchPhase::Stationary)) return;
    const float dpi = pointer_scale();
    platform::PenInput in;
    in.phase = static_cast<platform::TouchPhase>(phase);
    in.id = state->id;
    in.x = state->x / dpi;
    in.y = state->y / dpi;
    unview_point(in.x, in.y);
    in.pressure = state->pressure;
    in.radius = state->radius / dpi / view_scale();
    in.tilt_x = state->tilt_x;
    in.tilt_y = state->tilt_y;
    in.eraser = (state->flags & (JAGE_PEN_ERASER | JAGE_PEN_INVERTED)) != 0;
    in.barrel = (state->flags & JAGE_PEN_BARREL) != 0;
    in.upper = (state->flags & JAGE_PEN_UPPER) != 0;
    in.turn = state->turn;
    in.tablet = state->tablet;
    in.in_range = (state->flags & JAGE_PEN_IN_RANGE) != 0;
    platform::inject_pen(host().window, in);
}

void gamepad(std::uint32_t index, JageGamepadState* out) {
    if (out == nullptr) return;
    *out = JageGamepadState{};
    if (blocked()) return;
    if (index >= platform::kMaxGamepads) return;
    const platform::GamepadState g = platform::gamepad_snapshot(index);
    out->connected = g.connected ? 1 : 0;
    const bool ignore_unfocused = platform::ignore_unfocused_gamepads();
    const bool muted = (host().focused == 0 && ignore_unfocused);
    if (!ignore_unfocused) {
        for (auto& slot : host().blur_released_pad_buttons) slot.store(0u, std::memory_order_release);
        host().blur_released_frame.store(Host::kNoBlurFrame, std::memory_order_release);
    }
    if (muted) {
        const std::uint64_t blur_frame = host().blur_released_frame.load(std::memory_order_acquire);
        if (blur_frame != Host::kNoBlurFrame && platform::input_frame() == blur_frame) {
            for (std::uint32_t b = 0; b < static_cast<std::uint32_t>(platform::GamepadButton::Count); ++b) {
                const auto gb = static_cast<platform::GamepadButton>(b);
                if (platform::gamepad_released(index, gb)) out->released |= 1u << b;
            }
            out->released |= host().blur_released_pad_buttons[index].load(std::memory_order_acquire);
        }
        return;
    }
    for (std::uint32_t b = 0; b < static_cast<std::uint32_t>(platform::GamepadButton::Count); ++b) {
        const auto gb = static_cast<platform::GamepadButton>(b);
        if (g.buttons[b]) out->down |= 1u << b;
        if (platform::gamepad_pressed(index, gb)) out->pressed |= 1u << b;
        if (platform::gamepad_released(index, gb)) out->released |= 1u << b;
    }
    out->left_x = g.axes[static_cast<int>(platform::GamepadAxis::LeftX)];
    out->left_y = g.axes[static_cast<int>(platform::GamepadAxis::LeftY)];
    out->right_x = g.axes[static_cast<int>(platform::GamepadAxis::RightX)];
    out->right_y = g.axes[static_cast<int>(platform::GamepadAxis::RightY)];
    out->left_trigger = g.axes[static_cast<int>(platform::GamepadAxis::LeftTrigger)];
    out->right_trigger = g.axes[static_cast<int>(platform::GamepadAxis::RightTrigger)];
}
std::uint32_t text(scripting::TextOutput out) {
    if (blocked()) return copy_out({}, out);
    return copy_out(platform::frame_text_copy(), out);
}

// A key by a character ("q", "1") or a name ("Escape", "Space", "F5", "LeftShift").
std::uint32_t key_label(std::uint32_t key, char* out, std::uint32_t cap) {
    return valid_key(key) ? copy_out(platform::key_label(static_cast<Key>(key)), out, cap) : 0;
}
std::uint32_t keyboard_layout(char* out, std::uint32_t cap) { return copy_out(platform::keyboard_layout(), out, cap); }

std::uint32_t key_named(const char* name, std::uint32_t n) {
    std::string s(view(name, n));
    // a character: the key the current layout prints it on
    if (s.size() == 1 && static_cast<unsigned char>(s[0]) > 32) {
        std::string upper = s;
        upper[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(upper[0])));
        for (std::uint32_t k = 1; k < static_cast<std::uint32_t>(Key::Count); ++k)
            if (platform::key_label(static_cast<Key>(k)) == upper) return k;
    }
    if (s.size() == 1) {
        const char c = static_cast<char>(std::tolower(static_cast<unsigned char>(s[0])));
        if (c >= 'a' && c <= 'z') return static_cast<std::uint32_t>(Key::A) + static_cast<std::uint32_t>(c - 'a');
        if (c >= '0' && c <= '9') return static_cast<std::uint32_t>(Key::D0) + static_cast<std::uint32_t>(c - '0');
        if (c == ' ') return static_cast<std::uint32_t>(Key::Space);
    }
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    static const std::pair<const char*, Key> names[] = {
        {"space", Key::Space}, {"escape", Key::Escape}, {"enter", Key::Enter}, {"return", Key::Enter}, {"tab", Key::Tab}, {"backspace", Key::Backspace},
        {"delete", Key::Delete}, {"insert", Key::Insert}, {"left", Key::Left}, {"right", Key::Right}, {"up", Key::Up}, {"down", Key::Down},
        {"home", Key::Home}, {"end", Key::End}, {"pageup", Key::PageUp}, {"pagedown", Key::PageDown}, {"leftshift", Key::LeftShift},
        {"rightshift", Key::RightShift}, {"leftcontrol", Key::LeftControl}, {"rightcontrol", Key::RightControl}, {"leftalt", Key::LeftAlt},
        {"rightalt", Key::RightAlt}, {"minus", Key::Minus}, {"equal", Key::Equal}, {"comma", Key::Comma}, {"period", Key::Period}, {"slash", Key::Slash}};
    for (const auto& [text, k] : names) if (s == text) return static_cast<std::uint32_t>(k);
    if (s.size() >= 2 && s[0] == 'f') {
        const int f = std::atoi(s.c_str() + 1);
        if (f >= 1 && f <= 20) return static_cast<std::uint32_t>(Key::F1) + static_cast<std::uint32_t>(f - 1);
    }
    return 0;
}
void inject_keys(const std::uint32_t* keys, std::uint32_t count) {
    std::vector<Key> held;
    for (std::uint32_t i = 0; i < count && keys != nullptr; ++i) if (valid_key(keys[i])) held.push_back(static_cast<Key>(keys[i]));
    platform::inject_keyboard_state(host().window, held);
}
void inject_text(const char* t, std::uint32_t n) { platform::inject_text(host().window, view(t, n)); }
void inject_pointer(const JagePointerState* s) {
    if (s == nullptr) return;
    Injected& in = injected();
    const float dpi = pointer_scale();  // pixels to points
    if (!in.moved || s->x != in.x || s->y != in.y) {
        float wx = s->x / dpi, wy = s->y / dpi;
        unview_point(wx, wy);
        platform::inject_pointer_place(host().window, wx, wy);
        in.x = s->x;
        in.y = s->y;
        in.moved = true;
    }
    for (std::uint32_t b = 0; b < static_cast<std::uint32_t>(platform::MouseButton::Count); ++b) {
        const bool want = (s->down & (1u << b)) != 0, had = (in.buttons & (1u << b)) != 0;
        if (want != had) platform::inject_mouse_button(host().window, static_cast<platform::MouseButton>(b), want);
    }
    in.buttons = s->down;
    if (s->scroll_x != 0 || s->scroll_y != 0) platform::inject_scroll(host().window, s->scroll_x, s->scroll_y);
}
std::uint32_t add_gamepad() { return platform::add_virtual_gamepad(); }
void remove_gamepad(std::uint32_t index) { platform::remove_virtual_gamepad(index); }
std::int32_t inject_gamepad(std::uint32_t index, const JageGamepadState* s) {
    if (s == nullptr) return 0;
    platform::GamepadState g;
    g.connected = true;
    for (std::uint32_t b = 0; b < static_cast<std::uint32_t>(platform::GamepadButton::Count); ++b) g.buttons[b] = (s->down & (1u << b)) != 0;
    g.axes[static_cast<int>(platform::GamepadAxis::LeftX)] = s->left_x;
    g.axes[static_cast<int>(platform::GamepadAxis::LeftY)] = s->left_y;
    g.axes[static_cast<int>(platform::GamepadAxis::RightX)] = s->right_x;
    g.axes[static_cast<int>(platform::GamepadAxis::RightY)] = s->right_y;
    g.axes[static_cast<int>(platform::GamepadAxis::LeftTrigger)] = s->left_trigger;
    g.axes[static_cast<int>(platform::GamepadAxis::RightTrigger)] = s->right_trigger;
    return platform::inject_gamepad_state(index, g) ? 1 : 0;
}
void reset_injected() {
    platform::reset_injected_input();
    injected() = Injected{};
}
void rumble(std::uint32_t index, float low, float high) {
    const auto vibration = setting_hooks().vibration;
    const float gain = host().focused == 0 ? 0.0f : vibration ? vibration() : 1.0f;
    if (gain == 0) { platform::set_gamepad_rumble(index, 0.0f, 0.0f); return; }
    platform::set_gamepad_rumble(index, low * gain, high * gain);
}
void set_cursor(std::uint32_t mode, std::int32_t visible) {
    host().cursor_mode = mode <= JAGE_CURSOR_CONFINED ? mode : JAGE_CURSOR_NONE;
    host().cursor_visible = visible != 0;
    input_apply_cursor();
}
std::uint32_t cursor(std::int32_t* visible) {
    if (visible != nullptr) *visible = host().cursor_visible ? 1 : 0;
    return host().cursor_mode;
}

std::uint32_t frame_presses(JageInputPress* out, std::uint32_t capacity) {
    JAGE_PROFILE_ZONE("input.presses", "input");
    if (blocked() || capacity == 0) return 0;
    std::uint32_t count = 0;
    const auto emit = [&](std::uint32_t kind, std::uint32_t code, std::uint32_t slot) {
        if (count >= capacity) return;
        if (out != nullptr) out[count] = JageInputPress{kind, code, slot, count};
        ++count;
    };
    const std::uint32_t window = host().window;
    for (const platform::Event& e : platform::frame_events()) {
        if (e.window != window) continue;
        if (e.type == platform::EventType::KeyDown) {
            if (e.repeat) continue;
            if (e.key != Key::Unknown) emit(JAGE_PRESS_KEY, static_cast<std::uint32_t>(e.key), 0u);
            else if (e.native_key != 0) emit(JAGE_PRESS_NATIVE_KEY, e.native_key, 0u);
        } else if (e.type == platform::EventType::MouseDown) {
            emit(JAGE_PRESS_MOUSE_BUTTON, static_cast<std::uint32_t>(e.button), 0u);
        }
    }
    if (!(host().focused == 0 && platform::ignore_unfocused_gamepads())) {
        for (std::uint32_t slot = 0; slot < platform::kMaxGamepads; ++slot) {
            for (std::uint32_t b = 0; b < static_cast<std::uint32_t>(platform::GamepadButton::Count); ++b) {
                if (platform::gamepad_pressed(slot, static_cast<platform::GamepadButton>(b)))
                    emit(JAGE_PRESS_PAD_BUTTON, b, slot);
            }
        }
    }
    return count;
}

std::uint32_t rebind_gate = 0;
std::unordered_set<const void*> screen_holds;

void set_gate(std::uint32_t reasons) {
    constexpr std::uint32_t all = JAGE_INPUT_GATE_KEYS | JAGE_INPUT_GATE_MOUSE_BUTTONS;
    rebind_gate = reasons & all;
    const auto bits = screen_holds.empty() ? rebind_gate : all;
    const std::uint32_t prev = host().input_gate.exchange(bits, std::memory_order_relaxed);
    if ((prev & JAGE_INPUT_GATE_MOUSE_BUTTONS) == 0 && (bits & JAGE_INPUT_GATE_MOUSE_BUTTONS) != 0)
        ui_cancel_mouse_pointers();
}

static_assert(sizeof(JageGamepadInfo) == 72);
static_assert(JAGE_DEVICE_CLASS_NONE == static_cast<std::uint32_t>(platform::DeviceClass::None));
static_assert(JAGE_DEVICE_CLASS_KEYBOARD_MOUSE == static_cast<std::uint32_t>(platform::DeviceClass::KeyboardMouse));
static_assert(JAGE_DEVICE_CLASS_TOUCH == static_cast<std::uint32_t>(platform::DeviceClass::Touch));
static_assert(JAGE_DEVICE_CLASS_GAMEPAD_GENERIC == static_cast<std::uint32_t>(platform::DeviceClass::GamepadGeneric));
static_assert(JAGE_DEVICE_CLASS_GAMEPAD_LETTERS == static_cast<std::uint32_t>(platform::DeviceClass::GamepadLetters));
static_assert(JAGE_DEVICE_CLASS_GAMEPAD_SHAPES == static_cast<std::uint32_t>(platform::DeviceClass::GamepadShapes));
static_assert(JAGE_DEVICE_CLASS_GAMEPAD_LETTERS_MIRRORED == static_cast<std::uint32_t>(platform::DeviceClass::GamepadLettersMirrored));

static_assert(JAGE_DEVICE_CLASS_HANDHELD == static_cast<std::uint32_t>(platform::DeviceClass::Handheld));
static_assert(JAGE_DEVICE_CLASS_PLATFORM_OWN == static_cast<std::uint32_t>(platform::DeviceClass::PlatformOwn));
static_assert(JAGE_GAMEPAD_SOURCE_NONE == static_cast<std::uint32_t>(platform::GamepadInfoSource::None));
static_assert(JAGE_GAMEPAD_SOURCE_SYSTEM == static_cast<std::uint32_t>(platform::GamepadInfoSource::System));
static_assert(JAGE_GAMEPAD_SOURCE_TABLE == static_cast<std::uint32_t>(platform::GamepadInfoSource::Table));
static_assert(JAGE_GAMEPAD_SOURCE_STORE == static_cast<std::uint32_t>(platform::GamepadInfoSource::Store));
static_assert(JAGE_GAMEPAD_SOURCE_INJECTED == static_cast<std::uint32_t>(platform::GamepadInfoSource::Injected));

void gamepad_info(std::uint32_t index, JageGamepadInfo* out) {
    if (out == nullptr) return;
    *out = JageGamepadInfo{};
    if (blocked()) return;
    if (index >= platform::kMaxGamepads) return;
    const platform::GamepadInfo info = platform::gamepad_info_snapshot(index);
    out->device_class = static_cast<std::uint32_t>(info.device_class);
    out->variant = info.variant;
    out->source = static_cast<std::uint32_t>(info.source);
    out->vendor = info.vendor;
    out->product = info.product;
    std::memcpy(out->name, info.name, sizeof(out->name));
    out->name[sizeof(out->name) - 1] = '\0';
    out->rumble = info.rumble ? 1u : 0u;
}

std::uint64_t device_state(std::uint32_t query) {
    if (blocked())
        return query == JAGE_DEVICE_ACTIVE_GAMEPAD ? static_cast<std::uint64_t>(platform::kNoGamepad) : 0ULL;
    switch (query) {
        case JAGE_DEVICE_ACTIVE_CLASS: return static_cast<std::uint64_t>(platform::active_device_class());
        case JAGE_DEVICE_DETECTED_CLASS: return static_cast<std::uint64_t>(platform::detected_device_class());
        case JAGE_DEVICE_PINNED_CLASS: return static_cast<std::uint64_t>(platform::pinned_device_class());
        case JAGE_DEVICE_ACTIVE_GAMEPAD: return static_cast<std::uint64_t>(platform::active_gamepad());
        case JAGE_DEVICE_EPOCH: return platform::device_epoch();
        case JAGE_DEVICE_POST_LOAD_CLASS: return g_post_load_class.load(std::memory_order_acquire);
        case JAGE_DEVICE_KEY_LABEL_EPOCH: return ui::key_label_epoch();
        default: return 0ULL;
    }
}

void pin_class(std::uint32_t device_class) {
    if (device_class < static_cast<std::uint32_t>(platform::DeviceClass::Count))
        platform::pin_device_class(static_cast<platform::DeviceClass>(device_class));
}

std::uint32_t add_gamepad_class(std::uint32_t device_class) {
    const auto cls = device_class < static_cast<std::uint32_t>(platform::DeviceClass::Count)
                         ? static_cast<platform::DeviceClass>(device_class)
                         : platform::DeviceClass::GamepadGeneric;
    return platform::add_virtual_gamepad(cls);
}

}  // namespace

void input_loading(bool loading) noexcept {
    const bool was = g_input_loading.exchange(loading, std::memory_order_acq_rel);
    if (loading) g_post_load_class.store(0, std::memory_order_release);
    else if (was) g_post_load_class.store(static_cast<std::uint32_t>(platform::pending_active_device_class()), std::memory_order_release);
}
void input_close(bool closed) noexcept { g_input_closed.store(closed, std::memory_order_release); }
void input_overlay(bool active) noexcept { g_input_overlay.store(active, std::memory_order_release); }
bool input_is_closed() noexcept { return g_input_closed.load(std::memory_order_acquire); }
void input_clear_gate() noexcept { set_gate(0); }
void input_reset() noexcept {
    screen_holds.clear();
    g_input_overlay.store(false, std::memory_order_release);
    input_clear_gate();
    host().text_entry.store(false, std::memory_order_relaxed);
    g_post_load_class.store(0, std::memory_order_release);
}

void input_apply_cursor() {
    const Host& h = host();
    const platform::CursorMode m = h.cursor_held ? platform::CursorMode::None : h.cursor_mode == JAGE_CURSOR_LOCKED ? platform::CursorMode::Locked
                                 : h.cursor_mode == JAGE_CURSOR_CONFINED ? platform::CursorMode::Confined : platform::CursorMode::None;
    platform::set_cursor_mode(h.window, m, h.cursor_held || h.cursor_visible);
}

std::int32_t touch_at_slot(std::uint32_t slot, JageTouchState* out) {
    if (out == nullptr) return 0;
    *out = JageTouchState{};
    if (blocked()) return 0;
    platform::PointerState p;
    const Host& h = host();
    if (!platform::pointer_at_slot(h.window, slot, h.width, h.height, pointer_scale(), p)) return 0;
    fill_touch_state(p, *out);
    view_touch(*out);
    return 1;
}
std::int32_t primary_touch(JageTouchState* out) {
    if (out == nullptr) return 0;
    *out = JageTouchState{};
    if (blocked()) return 0;
    platform::PointerState p;
    const Host& h = host();
    if (!platform::primary_pointer(h.window, h.width, h.height, pointer_scale(), p)) return 0;
    fill_touch_state(p, *out);
    view_touch(*out);
    if (p.tap) out->flags |= JAGE_TOUCH_TAP;
    return 1;
}

static_assert(sizeof(JageJoystickState) == 40 && platform::kMaxJoystickButtons == 16);
void joystick(std::uint32_t index, JageJoystickState* out) {
    if (out == nullptr) return;
    *out = JageJoystickState{};
    if (blocked()) return;
    if (index >= platform::kMaxJoysticks) return;
    const platform::JoystickState j = platform::joystick_snapshot(index);
    out->connected = j.connected ? 1u : 0u;
    if (host().focused == 0 && platform::ignore_unfocused_gamepads()) return;
    for (std::uint32_t b = 0; b < platform::kMaxJoystickButtons; ++b) {
        if (j.buttons[b]) out->down |= 1u << b;
        if (platform::joystick_pressed(index, b)) out->pressed |= 1u << b;
        if (platform::joystick_released(index, b)) out->released |= 1u << b;
    }
    out->stick_x = j.stick_x;
    out->stick_y = j.stick_y;
    out->z = j.z;
    out->twist = j.twist;
    out->hat_x = j.hat_x;
    out->hat_y = j.hat_y;
}
std::uint32_t add_joystick() { return platform::add_virtual_joystick(); }
void remove_joystick(std::uint32_t index) { platform::remove_virtual_joystick(index); }
std::int32_t inject_joystick(std::uint32_t index, const JageJoystickState* s) {
    if (s == nullptr) return 0;
    platform::JoystickState j;
    for (std::uint32_t b = 0; b < platform::kMaxJoystickButtons; ++b) j.buttons[b] = (s->down & (1u << b)) != 0;
    j.stick_x = s->stick_x;
    j.stick_y = s->stick_y;
    j.z = s->z;
    j.twist = s->twist;
    j.hat_x = s->hat_x;
    j.hat_y = s->hat_y;
    return platform::inject_joystick_state(index, j) ? 1 : 0;
}

void fill_input(JageApi& t) {
    t.input_poll = serialized<&poll>();
    t.input_key = &key;
    t.input_mouse_button = &mouse_button;
    t.input_pointer = serialized<&pointer>();
    t.input_gamepad = serialized<&gamepad>();
    t.input_text = serialized<&scripting::TextCalls<&text>::copy>();
    t.input_text_snapshot = serialized<&scripting::TextCalls<&text>::snapshot>();
    t.input_key_named = serialized<&key_named>();
    t.input_key_label = serialized<&key_label>();
    t.input_keyboard_layout = serialized<&keyboard_layout>();
    t.input_inject_keys = serialized<&inject_keys>();
    t.input_inject_text = serialized<&inject_text>();
    t.input_inject_pointer = serialized<&inject_pointer>();
    t.input_add_gamepad = serialized<&add_gamepad>();
    t.input_remove_gamepad = serialized<&remove_gamepad>();
    t.input_inject_gamepad = serialized<&inject_gamepad>();
    t.input_reset_injected = serialized<&reset_injected>();
    t.input_set_rumble = serialized<&rumble>();
    t.input_set_cursor = serialized<&set_cursor>();
    t.input_cursor = serialized<&cursor>();
    t.input_native_key = serialized<&native_key>();
    t.input_frame_presses = serialized<&frame_presses>();
    t.input_set_gate = serialized<&set_gate>();
    t.input_gamepad_info = serialized<&gamepad_info>();
    t.input_device_state = &device_state;
    t.input_pin_class = serialized<&pin_class>();
    t.input_add_gamepad_class = serialized<&add_gamepad_class>();
    t.input_touch_count = serialized<&touch_count>();
    t.input_touch_at = serialized<&touch_at>();
    t.input_touch_by_id = serialized<&touch_by_id>();
    t.input_inject_touch = serialized<&inject_touch>();
    t.input_pen = serialized<&pen>();
    t.input_inject_pen = serialized<&inject_pen>();
    t.input_tablet_snapshot = serialized<&scripting::TextCalls<&tablet>::snapshot>();
    t.input_touch_event_count = serialized<&touch_event_count>();
    t.input_touch_event_at = serialized<&touch_event_at>();
    t.input_inject_touch_sample = serialized<&inject_touch_sample>();
    t.input_joystick = serialized<&joystick>();
    t.input_add_joystick = serialized<&add_joystick>();
    t.input_remove_joystick = serialized<&remove_joystick>();
    t.input_inject_joystick = serialized<&inject_joystick>();
    t.input_touch_at_slot = serialized<&touch_at_slot>();
    t.input_primary_touch = serialized<&primary_touch>();
}

}  // namespace jage::scripting::bindings::detail

namespace jage::scripting::bindings {

void hold_screen_input(const void* owner, bool held) {
    const auto lock = lock_services();
    if (held) detail::screen_holds.insert(owner);
    else detail::screen_holds.erase(owner);
    detail::set_gate(detail::rebind_gate);
}

bool screen_input_held() {
    const auto lock = lock_services();
    return !detail::screen_holds.empty();
}

}  // namespace jage::scripting::bindings
