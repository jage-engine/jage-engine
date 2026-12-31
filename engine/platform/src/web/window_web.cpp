// The page's canvas as the one window (manual 04, "Web"): DOM events from the page's main thread run on the thread that called init().
#include <emscripten/em_asm.h>
#include <emscripten/html5.h>
#include <emscripten/threading.h>

#include <atomic>
#include <cstring>
#include <mutex>

#include "web_translate.hpp"
#include "jage/platform/app_icon.hpp"
#include "jage/platform/app_menu.hpp"
#include "jage/platform/backend.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/web.hpp"
#include "jage/platform/window.hpp"

// EM_ASM names its arguments $0, $1
#pragma clang diagnostic ignored "-Wdollar-in-identifier-extension"

namespace jage::platform {
namespace {

constexpr WindowId kWindow = 1;

struct Canvas {
    std::mutex mutex;
    bool present = false, created = false, visible = true, focused = true, fullscreen = false, locked = false;
    double css_width = 0, css_height = 0, ratio = 1.0;
    std::uint32_t width = 1, height = 1;
    float mouse_x = 0, mouse_y = 0;
    bool pads[kMaxGamepads] = {};
};

Canvas& canvas() {
    static Canvas c;
    return c;
}

Modifiers mods_of(bool shift, bool control, bool alt, bool meta) noexcept {
    Modifiers m;
    m.shift = shift;
    m.control = control;
    m.alt = alt;
    m.super = meta;
    return m;
}

Event window_event(EventType type) noexcept {
    Event e;
    e.type = type;
    e.window = kWindow;
    return e;
}

void measure_and_resize() {
    Canvas& c = canvas();
    double w = 0, h = 0;
    if (emscripten_get_element_css_size(web::canvas_selector(), &w, &h) != EMSCRIPTEN_RESULT_SUCCESS) return;
    const double ratio = emscripten_get_device_pixel_ratio();
    std::uint32_t pw = 1, ph = 1;
    web::framebuffer_from_css(w, h, ratio, pw, ph);
    bool changed = false;
    {
        const std::lock_guard lock(c.mutex);
        changed = pw != c.width || ph != c.height || ratio != c.ratio;
        c.css_width = w;
        c.css_height = h;
        c.ratio = ratio;
        c.width = pw;
        c.height = ph;
    }
    (void)emscripten_set_canvas_element_size(web::canvas_selector(), static_cast<int>(pw), static_cast<int>(ph));
    if (!changed) return;
    Event e = window_event(EventType::WindowResize);
    e.width = pw;
    e.height = ph;
    e.dpi_scale = static_cast<float>(ratio);
    backend::queue_event(e);
}

bool on_key(int type, const EmscriptenKeyboardEvent* k, void*) {
    Event e = window_event(type == EMSCRIPTEN_EVENT_KEYDOWN ? EventType::KeyDown : EventType::KeyUp);
    e.key = web::key_from_code(k->code);
    e.native_key = k->keyCode;
    e.repeat = k->repeat;
    e.mods = mods_of(k->shiftKey, k->ctrlKey, k->altKey, k->metaKey);
    backend::queue_event(e);
    if (type != EMSCRIPTEN_EVENT_KEYDOWN) return true;
    if (const std::uint32_t cp = web::text_from_key(k->key, k->ctrlKey, k->metaKey); cp != 0) {
        Event t = window_event(EventType::Text);
        t.codepoint = cp;
        backend::queue_event(t);
    }
    return true;
}

bool on_mouse(int type, const EmscriptenMouseEvent* m, void*) {
    Canvas& c = canvas();
    Event e = window_event(EventType::MouseMove);
    e.pointer_kind = PointerKind::Mouse;
    e.pressure = 0.0f;
    e.mods = mods_of(m->shiftKey, m->ctrlKey, m->altKey, m->metaKey);
    bool locked = false;
    {
        const std::lock_guard lock(c.mutex);
        locked = c.locked;
        c.mouse_x = static_cast<float>(m->targetX);
        c.mouse_y = static_cast<float>(m->targetY);
    }
    e.x = locked && type == EMSCRIPTEN_EVENT_MOUSEMOVE ? static_cast<float>(m->movementX) : static_cast<float>(m->targetX);
    e.y = locked && type == EMSCRIPTEN_EVENT_MOUSEMOVE ? static_cast<float>(m->movementY) : static_cast<float>(m->targetY);
    switch (type) {
        case EMSCRIPTEN_EVENT_MOUSEDOWN: e.type = EventType::MouseDown; break;
        case EMSCRIPTEN_EVENT_MOUSEUP: e.type = EventType::MouseUp; break;
        case EMSCRIPTEN_EVENT_MOUSEENTER: e.type = EventType::MouseEnter; break;
        case EMSCRIPTEN_EVENT_MOUSELEAVE: e.type = EventType::MouseLeave; break;
        default: break;
    }
    if ((e.type == EventType::MouseDown || e.type == EventType::MouseUp) && !web::mouse_button_from_dom(m->button, e.button)) return true;
    backend::queue_event(e);
    return true;
}

bool on_wheel(int, const EmscriptenWheelEvent* w, void*) {
    Event e = window_event(EventType::MouseScroll);
    e.pointer_kind = PointerKind::Mouse;
    e.pressure = 0.0f;
    const web::Scroll s = web::scroll_from_wheel(w->deltaX, w->deltaY, static_cast<int>(w->deltaMode));
    e.x = s.x;
    e.y = s.y;
    e.mods = mods_of(w->mouse.shiftKey, w->mouse.ctrlKey, w->mouse.altKey, w->mouse.metaKey);
    backend::queue_event(e);
    return true;
}

bool on_touch(int type, const EmscriptenTouchEvent* t, void*) {
    EventType kind = EventType::TouchMoved;
    if (type == EMSCRIPTEN_EVENT_TOUCHSTART) kind = EventType::TouchBegan;
    else if (type == EMSCRIPTEN_EVENT_TOUCHEND) kind = EventType::TouchEnded;
    else if (type == EMSCRIPTEN_EVENT_TOUCHCANCEL) kind = EventType::TouchCancelled;
    for (int i = 0; i < t->numTouches; ++i) {
        const EmscriptenTouchPoint& p = t->touches[i];
        if (!p.isChanged) continue;
        Event e = window_event(kind);
        e.touch = static_cast<std::uint32_t>(p.identifier);
        e.x = static_cast<float>(p.targetX);
        e.y = static_cast<float>(p.targetY);
        e.pointer_kind = PointerKind::Touch;
        e.pressure = kind == EventType::TouchEnded || kind == EventType::TouchCancelled ? 0.0f : 1.0f;
        backend::queue_event(e);
    }
    return true;
}

bool on_resize(int, const EmscriptenUiEvent*, void*) {
    measure_and_resize();
    return true;
}

bool on_focus(int type, const EmscriptenFocusEvent*, void*) {
    Canvas& c = canvas();
    const bool focused = type == EMSCRIPTEN_EVENT_FOCUS;
    {
        const std::lock_guard lock(c.mutex);
        if (c.focused == focused) return true;
        c.focused = focused;
    }
    if (!focused) backend::window_deactivated(kWindow);
    backend::queue_event(window_event(focused ? EventType::WindowFocus : EventType::WindowBlur));
    return true;
}

bool on_visibility(int, const EmscriptenVisibilityChangeEvent* v, void*) {
    Canvas& c = canvas();
    const bool visible = !v->hidden;
    bool focused = false;
    {
        const std::lock_guard lock(c.mutex);
        if (c.visible == visible) return true;
        c.visible = visible;
        focused = c.focused;
    }
    // a hidden tab is a minimised window that lost the focus: the player holds the game unless it runs in the background
    backend::queue_event(window_event(visible ? EventType::WindowRestore : EventType::WindowMinimize));
    if (focused) backend::queue_event(window_event(visible ? EventType::WindowFocus : EventType::WindowBlur));
    return true;
}

bool on_fullscreen(int, const EmscriptenFullscreenChangeEvent* f, void*) {
    {
        const std::lock_guard lock(canvas().mutex);
        canvas().fullscreen = f->isFullscreen;
    }
    measure_and_resize();
    return true;
}

bool on_pointer_lock(int, const EmscriptenPointerlockChangeEvent* p, void*) {
    {
        const std::lock_guard lock(canvas().mutex);
        canvas().locked = p->isActive;
    }
    backend::note_cursor_captured(kWindow, p->isActive);
    return true;
}

void poll_gamepads() {
    if (emscripten_sample_gamepad_data() != EMSCRIPTEN_RESULT_SUCCESS) return;
    const int count = emscripten_get_num_gamepads();
    Canvas& c = canvas();
    for (std::uint32_t i = 0; i < kMaxGamepads; ++i) {
        if (backend::gamepad_slot_is_virtual(i)) continue;
        EmscriptenGamepadEvent g{};
        const bool there = static_cast<int>(i) < count && emscripten_get_gamepad_status(static_cast<int>(i), &g) == EMSCRIPTEN_RESULT_SUCCESS && g.connected;
        web::StandardPad pad;
        pad.connected = there;
        if (there) {
            pad.standard = std::strcmp(g.mapping, "standard") == 0;
            pad.button_count = g.numButtons;
            pad.axis_count = g.numAxes;
            for (int b = 0; b < web::kStandardButtons && b < g.numButtons; ++b) { pad.buttons[b] = g.analogButton[b]; pad.pressed[b] = g.digitalButton[b]; }
            for (int a = 0; a < web::kStandardAxes && a < g.numAxes; ++a) pad.axes[a] = g.axis[a];
        }
        if (there != c.pads[i]) {
            c.pads[i] = there;
            GamepadInfo info;
            if (there) {
                info.source = GamepadInfoSource::System;
                if (web::gamepad_ids_from_name(g.id, info.vendor, info.product)) info.device_class = backend::classify_gamepad(info.vendor, info.product);
                else info.device_class = DeviceClass::GamepadGeneric;
                std::strncpy(info.name, g.id, sizeof info.name - 1);
            }
            backend::set_gamepad_info(i, info);
        }
        backend::set_gamepad(i, web::gamepad_from_standard(pad));
    }
}

void native_wait(double timeout_seconds) {
    const std::int64_t end = monotonic_ns() + static_cast<std::int64_t>(timeout_seconds * 1e9);
    do {
        emscripten_current_thread_process_queued_calls();
        sleep_ns(1'000'000);
    } while (monotonic_ns() < end);
}

void native_wake() noexcept {}

}  // namespace

bool init() {
    Canvas& c = canvas();
    // the page's main thread answers; under Node there is no document
    const int found = MAIN_THREAD_EM_ASM_INT({ return typeof document === 'object' && document.querySelector(UTF8ToString($0)) ? 1 : 0; }, web::canvas_selector());
    c.present = found != 0;
    if (!c.present) return false;
    const pthread_t here = EM_CALLBACK_THREAD_CONTEXT_CALLING_THREAD;
    const char* target = web::canvas_selector();
    emscripten_set_keydown_callback_on_thread(EMSCRIPTEN_EVENT_TARGET_WINDOW, nullptr, true, &on_key, here);
    emscripten_set_keyup_callback_on_thread(EMSCRIPTEN_EVENT_TARGET_WINDOW, nullptr, true, &on_key, here);
    emscripten_set_mousedown_callback_on_thread(target, nullptr, true, &on_mouse, here);
    emscripten_set_mouseup_callback_on_thread(EMSCRIPTEN_EVENT_TARGET_WINDOW, nullptr, true, &on_mouse, here);
    emscripten_set_mousemove_callback_on_thread(target, nullptr, true, &on_mouse, here);
    emscripten_set_mouseenter_callback_on_thread(target, nullptr, true, &on_mouse, here);
    emscripten_set_mouseleave_callback_on_thread(target, nullptr, true, &on_mouse, here);
    emscripten_set_wheel_callback_on_thread(target, nullptr, true, &on_wheel, here);
    emscripten_set_touchstart_callback_on_thread(target, nullptr, true, &on_touch, here);
    emscripten_set_touchmove_callback_on_thread(target, nullptr, true, &on_touch, here);
    emscripten_set_touchend_callback_on_thread(target, nullptr, true, &on_touch, here);
    emscripten_set_touchcancel_callback_on_thread(target, nullptr, true, &on_touch, here);
    emscripten_set_resize_callback_on_thread(EMSCRIPTEN_EVENT_TARGET_WINDOW, nullptr, true, &on_resize, here);
    emscripten_set_focus_callback_on_thread(EMSCRIPTEN_EVENT_TARGET_WINDOW, nullptr, true, &on_focus, here);
    emscripten_set_blur_callback_on_thread(EMSCRIPTEN_EVENT_TARGET_WINDOW, nullptr, true, &on_focus, here);
    emscripten_set_visibilitychange_callback_on_thread(nullptr, true, &on_visibility, here);
    emscripten_set_fullscreenchange_callback_on_thread(EMSCRIPTEN_EVENT_TARGET_DOCUMENT, nullptr, true, &on_fullscreen, here);
    emscripten_set_pointerlockchange_callback_on_thread(EMSCRIPTEN_EVENT_TARGET_DOCUMENT, nullptr, true, &on_pointer_lock, here);
    backend::set_native_wait(&native_wait, &native_wake);
    return true;
}

bool apply_app_icon() { return false; }
std::size_t app_icon_representations() noexcept { return 0; }
std::vector<AppMenuItem> application_menu_items(std::string_view) { return {}; }
AppIdentity app_identity() { return {}; }

void shutdown() noexcept {
    if (canvas().present) emscripten_html5_remove_all_event_listeners();
    backend::set_native_wait(nullptr, nullptr);
    backend::release_all_secure_input();
    canvas().created = false;
}

bool has_display() noexcept { return canvas().present; }

WindowId create_window(const WindowDesc& desc) {
    Canvas& c = canvas();
    if (backend::host_refused(desc) || !c.present || c.created) return 0;
    c.created = true;
    set_window_title(kWindow, desc.title);
    measure_and_resize();
    Event e = window_event(EventType::WindowResize);
    {
        const std::lock_guard lock(c.mutex);
        e.width = c.width;
        e.height = c.height;
        e.dpi_scale = static_cast<float>(c.ratio);
    }
    backend::queue_event(e);
    return kWindow;
}

bool window_hosted(WindowId) noexcept { return false; }

void destroy_window(WindowId id) noexcept {
    if (id != kWindow) return;
    canvas().created = false;
    backend::release_window_cursor(id);
    backend::release_window_secure_input(id);
}

void set_window_title(WindowId id, std::string_view title) {
    if (id != kWindow || !canvas().present) return;
    const std::string copy(title);
    MAIN_THREAD_EM_ASM({ document.title = UTF8ToString($0); }, copy.c_str());
}

// the page lays the canvas out; the game asks the page's code for another size
void set_window_size(WindowId, std::uint32_t, std::uint32_t) {}
void set_window_position(WindowId, std::int32_t, std::int32_t) {}

void framebuffer_size(WindowId id, std::uint32_t& w, std::uint32_t& h) noexcept {
    Canvas& c = canvas();
    if (id != kWindow || !c.created) { w = h = 0; return; }
    const std::lock_guard lock(c.mutex);
    w = c.width;
    h = c.height;
}

float dpi_scale(WindowId) noexcept {
    const std::lock_guard lock(canvas().mutex);
    return static_cast<float>(canvas().ratio);
}

NativeSurface native_surface(WindowId id) noexcept {
    NativeSurface s;
    if (id == kWindow && canvas().created) s.layer_or_hwnd = const_cast<char*>(web::canvas_selector());
    return s;
}

void show_window(WindowId, bool) {}

bool window_state(WindowId id, WindowState& out) {
    if (id != kWindow || !canvas().created) return false;
    const std::lock_guard lock(canvas().mutex);
    out = WindowState{};
    out.width = static_cast<std::uint32_t>(canvas().css_width);
    out.height = static_cast<std::uint32_t>(canvas().css_height);
    out.visible = canvas().visible;
    out.occluded = !canvas().visible;
    out.key = canvas().focused;
    out.app_active = canvas().focused;
    out.scale = static_cast<float>(canvas().ratio);
    out.display = "page";
    return true;
}

void set_window_background(WindowId, float, float, float) {}
void focus_window(WindowId) {}

bool window_focused(WindowId id) noexcept {
    const std::lock_guard lock(canvas().mutex);
    return id == kWindow && canvas().focused && canvas().visible;
}

void set_window_mode(WindowId id, WindowMode mode, std::uint32_t, std::uint32_t) {
    if (id == kWindow) web::request_fullscreen(mode == WindowMode::FullScreenWindow || mode == WindowMode::ExclusiveFullScreen);
}

WindowMode window_mode(WindowId) noexcept {
    const std::lock_guard lock(canvas().mutex);
    return canvas().fullscreen ? WindowMode::FullScreenWindow : WindowMode::Windowed;
}

std::vector<DisplayResolution> display_resolutions(WindowId) { return {}; }
std::vector<DisplayInfo> displays() { return {}; }

std::size_t poll_events(std::vector<Event>& out) {
    emscripten_current_thread_process_queued_calls();
    if (canvas().present) poll_gamepads();
    return backend::drain_events(out);
}

void mouse_position(WindowId id, float& x, float& y) noexcept {
    if (backend::injected_mouse_position(id, x, y)) return;
    const std::lock_guard lock(canvas().mutex);
    x = canvas().mouse_x;
    y = canvas().mouse_y;
}

std::string key_label(Key k) { return backend::english_key_label(k); }
std::string keyboard_layout() { return {}; }
void set_cursor_visible(bool) {}

void set_cursor_captured(WindowId id, bool captured) {
    if (id == kWindow) web::request_pointer_lock(captured);  // granted later or never: on_pointer_lock says when it holds
    else backend::note_cursor_captured(id, captured);
}

void set_gamepad_rumble(std::uint32_t index, float low, float high) { backend::filter_gamepad_rumble(index, low, high); }
bool clipboard_text(std::string&) { return false; }
void set_clipboard_text(std::string_view) {}
bool set_clipboard_picture(const ClipboardPicture&, std::string& error) { error = "this system's clipboard takes no pictures from JAGE"; return false; }

}  // namespace jage::platform
