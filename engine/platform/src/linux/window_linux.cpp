// window.hpp and the backend hooks of the Linux desktop over the window system that is open, and the evdev gamepads beside it.
#include <atomic>
#include <memory>

#include "file_chooser.hpp"
#include "linux_gamepads_internal.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/platform/app_icon.hpp"
#include "jage/platform/app_menu.hpp"
#include "jage/platform/backend.hpp"
#include "jage/platform/desktop.hpp"
#include "jage/platform/termination.hpp"
#include "jage/platform/window.hpp"
#include "window_system.hpp"

namespace jage::platform {
namespace {

std::unique_ptr<linux_desktop::WindowSystem> g_system;  // the polling thread's, from init() to shutdown()
std::atomic<linux_desktop::WindowSystem*> g_waker{nullptr};
WindowId g_next_id = 1;

// Null without a display and once the server closed the connection: every call is a no-op then.
linux_desktop::WindowSystem* active() noexcept { return g_system && g_system->alive() ? g_system.get() : nullptr; }

void native_wait(double timeout_seconds) {
    if (linux_desktop::WindowSystem* s = active(); s != nullptr) s->wait(timeout_seconds);
}
void native_wake() noexcept {
    if (linux_desktop::WindowSystem* s = g_waker.load(std::memory_order_acquire); s != nullptr) s->wake();
}

// ---- file choosers ----

FileDialogState locked_while_open(linux_desktop::WindowSystem& s, FileDialogState state) {
    s.lock_input(state == FileDialogState::Open, linux_desktop::chooser_pid());
    return state;
}
void end_question() noexcept {
    linux_desktop::end_chooser();
    if (auto* s = active()) s->lock_input(false, 0);
}
FileDialogState begin_question(FileDialogKind kind, const FileDialogDesc& desc, std::vector<std::string>&) {
    auto* s = active();
    if (s == nullptr) return FileDialogState::Unavailable;
    (void)s->take_escape();
    return locked_while_open(*s, linux_desktop::begin_chooser(kind, desc, reinterpret_cast<unsigned long>(s->surface(desc.parent != 0 ? desc.parent : s->focused_window()).layer_or_hwnd)));
}
FileDialogState poll_question(std::vector<std::string>& out) {
    auto* s = active();
    if (s == nullptr || s->take_escape()) { end_question(); return FileDialogState::Cancelled; }
    return locked_while_open(*s, linux_desktop::poll_chooser(out));
}
// The question of a caller that waits for the answer: the server's requests are answered and events queue up meanwhile, a request to end cancels it.
backend::DialogOutcome question_answered(FileDialogKind kind, const FileDialogDesc& desc, std::vector<std::string>& out) {
    const std::uint32_t ends = termination_count();
    FileDialogState state = begin_question(kind, desc, out);
    while (state == FileDialogState::Open) {
        constexpr double kLook = 0.05;
        if (auto* s = active()) { s->wait(kLook); s->poll(); }
        if (termination_count() != ends) { end_question(); return backend::DialogOutcome::Cancelled; }
        state = poll_question(out);
    }
    if (state == FileDialogState::Unavailable) return backend::DialogOutcome::Unavailable;
    return state == FileDialogState::Answered ? backend::DialogOutcome::Accepted : backend::DialogOutcome::Cancelled;
}
backend::DialogOutcome one_answered(FileDialogKind kind, const FileDialogDesc& desc, std::string& out) {
    std::vector<std::string> paths;
    const backend::DialogOutcome outcome = question_answered(kind, desc, paths);
    if (outcome == backend::DialogOutcome::Accepted) out = std::move(paths.front());
    return outcome;
}

}  // namespace

bool init() {
    if (active() != nullptr) return true;
    std::string why;
    g_system = linux_desktop::open_x11(why);
    if (!g_system) {
        core::emit(core::Severity::Info, "platform", "no window system: " + why);
        return false;
    }
    g_waker.store(g_system.get(), std::memory_order_release);
    backend::set_native_wait(&native_wait, &native_wake);
    backend::set_file_dialog_hooks({&begin_question, &poll_question, &end_question});
    return true;
}

void shutdown() noexcept {
    backend::release_all_secure_input();
    backend::set_file_dialog_hooks({});
    backend::set_native_wait(nullptr, nullptr);
    g_waker.store(nullptr, std::memory_order_release);
    g_system.reset();
    linux_shutdown_gamepads();
}

bool has_display() noexcept { return active() != nullptr; }

bool apply_app_icon() { return app_icon_representations() != 0; }  // every window carries it from its creation
std::size_t app_icon_representations() noexcept { const auto* s = active(); return s != nullptr ? s->icon_images() : 0; }
std::vector<AppMenuItem> application_menu_items(std::string_view) { return {}; }
AppIdentity app_identity() { return {}; }

WindowId create_window(const WindowDesc& desc) {
    auto* s = active();
    if (s == nullptr || batch_mode() || backend::host_refused(desc)) return 0;  // batch mode opens no windows
    const WindowId id = g_next_id++;
    return s->create(id, desc) ? id : 0;
}
bool window_hosted(WindowId) noexcept { return false; }
void destroy_window(WindowId id) noexcept {
    backend::release_window_cursor(id);
    backend::release_window_secure_input(id);
    if (auto* s = active()) s->destroy(id);
}
void set_window_title(WindowId id, std::string_view title) { if (auto* s = active()) s->set_title(id, title); }
void set_window_size(WindowId id, std::uint32_t width, std::uint32_t height) { if (auto* s = active()) s->set_size(id, width, height); }
void set_window_position(WindowId id, std::int32_t x, std::int32_t y) { if (auto* s = active()) s->set_position(id, x, y); }
void framebuffer_size(WindowId id, std::uint32_t& width, std::uint32_t& height) noexcept {
    width = height = 0;
    if (const auto* s = active()) s->framebuffer_size(id, width, height);
}
float dpi_scale(WindowId id) noexcept { const auto* s = active(); return s != nullptr ? s->scale(id) : 1.0f; }
NativeSurface native_surface(WindowId id) noexcept { const auto* s = active(); return s != nullptr ? s->surface(id) : NativeSurface{}; }
void show_window(WindowId id, bool show) { if (auto* s = active()) s->show(id, show); }
bool window_state(WindowId id, WindowState& out) { auto* s = active(); return s != nullptr && s->state(id, out); }
bool window_place(WindowId id, WindowPlace& out) { auto* s = active(); return s != nullptr && s->stands(id, out); }
void set_window_background(WindowId id, float r, float g, float b) { if (auto* s = active()) s->set_background(id, r, g, b); }
void focus_window(WindowId id) { if (auto* s = active()) s->focus(id); }
bool window_focused(WindowId id) noexcept { const auto* s = active(); return s != nullptr && s->focused(id); }
void set_window_mode(WindowId id, WindowMode mode, std::uint32_t width, std::uint32_t height) { if (auto* s = active()) s->set_mode(id, mode, width, height); }
WindowMode window_mode(WindowId id) noexcept { const auto* s = active(); return s != nullptr ? s->mode(id) : WindowMode::Windowed; }
std::vector<DisplayResolution> display_resolutions(WindowId id) { auto* s = active(); return s != nullptr ? s->resolutions(id) : std::vector<DisplayResolution>{}; }
std::vector<DisplayInfo> displays() { auto* s = active(); return s != nullptr ? s->displays() : std::vector<DisplayInfo>{}; }

std::size_t poll_events(std::vector<Event>& out) {
    if (auto* s = active()) s->poll();
    linux_poll_gamepads();
    return backend::drain_events(out);
}

void mouse_position(WindowId id, float& x, float& y) noexcept {
    x = y = 0;
    if (backend::injected_mouse_position(id, x, y)) return;
    if (auto* s = active()) s->mouse_position(id, x, y);
}

// a printable key: the character the current layout gives it, upper case
std::string key_label(Key k) {
    const bool printable = (k > Key::Space && k <= Key::Z) || (k >= Key::LeftBracket && k <= Key::GraveAccent);
    if (auto* s = active(); s != nullptr && printable)
        if (std::string label = s->key_label(k); !label.empty()) return label;
    return backend::english_key_label(k);
}
std::string keyboard_layout() { auto* s = active(); return s != nullptr ? s->layout() : std::string(); }

void set_cursor_visible(bool visible) { if (auto* s = active()) s->set_cursor_visible(visible); }
void set_cursor_captured(WindowId id, bool captured) {
    backend::note_cursor_captured(id, captured);
    if (auto* s = active()) s->set_captured(id, captured);
}
void set_gamepad_rumble(std::uint32_t index, float low, float high) {
    backend::filter_gamepad_rumble(index, low, high);
    linux_set_gamepad_rumble(index, low, high);
}
void set_file_drops(WindowId id, FileDrops mode) { if (auto* s = active()) s->set_file_drops(id, mode); }
bool clipboard_text(std::string& out) { auto* s = active(); return s != nullptr && s->clipboard(out); }
void set_clipboard_text(std::string_view text) { if (auto* s = active()) s->set_clipboard(text); }
bool set_clipboard_picture(const ClipboardPicture& picture, std::string& error) {
    auto* s = active();
    if (s != nullptr && s->set_clipboard_png(picture.png)) return true;
    error = s == nullptr ? "no window system runs" : "X11 did not give this process the clipboard";
    return false;
}

namespace backend {

void native_confine_cursor(WindowId id, bool confined) { if (auto* s = active()) s->set_confined(id, confined); }
void native_set_cursor_shape(WindowId id, CursorShape shape) { if (auto* s = active()) s->set_shape(id, shape); }
bool native_cursor_hidden() noexcept { const auto* s = active(); return s != nullptr && s->cursor_hidden(); }
bool native_cursor_matches_shape(WindowId id) noexcept { const auto* s = active(); return s == nullptr || s->shape_shown(id, cursor_shape(id)); }
void native_set_secure_input(WindowId id, bool enabled) { if (auto* s = active()) s->set_secure(id, enabled); }
bool native_post_pointer(WindowId id, EventType type, MouseButton button, float x, float y) { auto* s = active(); return s != nullptr && s->post_pointer(id, type, button, x, y); }

DialogOutcome native_open_file(const FileDialogDesc& desc, std::vector<std::string>& out) { return question_answered(FileDialogKind::Open, desc, out); }
DialogOutcome native_save_file(const FileDialogDesc& desc, std::string& out) { return one_answered(FileDialogKind::Save, desc, out); }
DialogOutcome native_pick_folder(const FileDialogDesc& desc, std::string& out) { return one_answered(FileDialogKind::Folder, desc, out); }
bool native_message_box(const MessageBoxDesc& desc, bool, MessageResult& out) {
    return linux_desktop::x11_message_box(desc, reinterpret_cast<unsigned long>(native_surface(desc.parent).layer_or_hwnd), out);
}

CapabilityInfo native_capability(Capability c) {
    switch (c) {
        case Capability::Touch: case Capability::MotionSensors: return {false, "null", "no touch or motion hardware layer on this backend"};
        case Capability::Haptics: return linux_haptics_capability();
        case Capability::FileDialogs: return active() != nullptr ? CapabilityInfo{true, "portal, zenity, kdialog", ""} : CapabilityInfo{false, "null", "no display in this session"};
        default: return {false, "null", "unknown capability"};
    }
}

}  // namespace backend

}  // namespace jage::platform
