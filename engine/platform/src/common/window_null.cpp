// Headless backend: init() reports no display, every window call is a safe no-op; injected input still flows.
#include "jage/platform/app_icon.hpp"
#include "jage/platform/app_menu.hpp"
#include "jage/platform/backend.hpp"
#include "jage/platform/window.hpp"

namespace jage::platform {

bool init() { return false; }
bool apply_app_icon() { return false; }
std::size_t app_icon_representations() noexcept { return 0; }
std::vector<AppMenuItem> application_menu_items(std::string_view) { return {}; }
AppIdentity app_identity() { return {}; }
void shutdown() noexcept { backend::release_all_secure_input(); }
bool has_display() noexcept { return false; }
WindowId create_window(const WindowDesc& desc) { (void)backend::host_refused(desc); return 0; }
bool window_hosted(WindowId) noexcept { return false; }
void destroy_window(WindowId id) noexcept { backend::release_window_cursor(id); backend::release_window_secure_input(id); }
void set_window_title(WindowId, std::string_view) {}
void set_window_size(WindowId, std::uint32_t, std::uint32_t) {}
void set_window_position(WindowId, std::int32_t, std::int32_t) {}
void framebuffer_size(WindowId, std::uint32_t& w, std::uint32_t& h) noexcept { w = h = 0; }
float dpi_scale(WindowId) noexcept { return 1.0f; }
NativeSurface native_surface(WindowId) noexcept { return {}; }
void show_window(WindowId, bool) {}
bool window_state(WindowId, WindowState&) { return false; }
void set_window_background(WindowId, float, float, float) {}
void focus_window(WindowId) {}
bool window_focused(WindowId) noexcept { return false; }
void set_window_mode(WindowId, WindowMode, std::uint32_t, std::uint32_t) {}
WindowMode window_mode(WindowId) noexcept { return WindowMode::Windowed; }
std::vector<DisplayResolution> display_resolutions(WindowId) { return {}; }
std::vector<DisplayInfo> displays() { return {}; }
std::size_t poll_events(std::vector<Event>& out) { return backend::drain_events(out); }
void mouse_position(WindowId id, float& x, float& y) noexcept { if (!backend::injected_mouse_position(id, x, y)) x = y = 0; }
std::string key_label(Key k) { return backend::english_key_label(k); }
std::string keyboard_layout() { return {}; }
void set_cursor_visible(bool) {}
void set_cursor_captured(WindowId id, bool captured) { backend::note_cursor_captured(id, captured); }
void set_gamepad_rumble(std::uint32_t index, float low, float high) { backend::filter_gamepad_rumble(index, low, high); }
bool clipboard_text(std::string&) { return false; }
void set_clipboard_text(std::string_view) {}
bool set_clipboard_picture(const ClipboardPicture&, std::string& error) { error = "this system's clipboard takes no pictures from JAGE"; return false; }

}  // namespace jage::platform
