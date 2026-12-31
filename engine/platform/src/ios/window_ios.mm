// iOS backend of window.hpp: the scene's one window on its CAMetalLayer, read by the engine thread from the copy the main thread keeps (manual 04, "iOS").
#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>

#include <cmath>
#include <string>

#include "../macos/macos_internal.hpp"
#include "ios_internal.hpp"
#include "jage/core/apple_system.hpp"
#include "jage/core/saturate.hpp"
#include "jage/platform/app_icon.hpp"
#include "jage/platform/app_menu.hpp"
#include "jage/platform/backend.hpp"
#include "jage/platform/haptics.hpp"
#include "jage/platform/window.hpp"

namespace jage::platform {
namespace {

struct View {
    ios::Lifecycle life;
    void* layer = nullptr;
    bool created = false, mac = false, gone = false;
    double max_hz = 60.0;
    SafeArea safe_area;
    ScreenOrientation orientation = ScreenOrientation::Unknown;
    double width_points = 0, height_points = 0;
};

View read_view() {
    ios::Shared& s = ios::shared();
    const std::lock_guard guard(s.lock);
    return View{s.life, s.layer, s.window_created, s.catalyst_window, s.surface_gone, s.max_hz, s.safe_area, s.orientation, s.width_points, s.height_points};
}

bool ours(WindowId id) { return id == ios::kWindow && read_view().created; }

}  // namespace

bool init() { return read_view().layer != nullptr; }
bool apply_app_icon() { return false; }  // the bundle's icon is the system's
std::size_t app_icon_representations() noexcept { return 0; }
std::vector<AppMenuItem> application_menu_items(std::string_view) { return {}; }
AppIdentity app_identity() { return {}; }
void shutdown() noexcept { backend::release_all_secure_input(); }
bool has_display() noexcept { return read_view().layer != nullptr; }

bool window_hosted(WindowId) noexcept { return false; }

WindowId create_window(const WindowDesc& desc) {
    if (backend::host_refused(desc)) return 0;
    {
        // the state and its events under the main thread's lock: no lifecycle call lands between them
        ios::Shared& s = ios::shared();
        const std::lock_guard guard(s.lock);
        if (s.layer == nullptr || s.window_created || s.surface_gone) return 0;  // one window: the scene's
        s.window_created = true;
        s.publish_focus();
        // the window's scale before its first drawable: the main thread's next layout finds the same size
        s.high_dpi = desc.high_dpi;
        s.drawable_scale = valid_drawable_scale(desc.drawable_scale) ? desc.drawable_scale : 1.0f;
        std::vector<Event> events;
        const ios::DrawableSize d = s.drawable();
        if (d.width != 0 && d.height != 0) ios::apply_scene_call(s.life, ios::SceneCall::Layout, d.width, d.height, d.scale, ios::kWindow, events);
        events.clear();
        ios::initial_events(s.life, ios::kWindow, events);
        for (const Event& e : events) backend::queue_event(e);
    }
    ios::request_window_size(desc.width, desc.height);
    if (!desc.title.empty()) ios::request_window_title(std::string(desc.title));
    return ios::kWindow;
}

void destroy_window(WindowId id) noexcept {
    if (id != ios::kWindow) return;
    backend::release_window_cursor(id);
    backend::release_window_secure_input(id);
    ios::Shared& s = ios::shared();
    const std::lock_guard guard(s.lock);
    s.window_created = false;
    s.publish_focus();
}

void set_window_title(WindowId id, std::string_view title) {
    if (ours(id)) ios::request_window_title(std::string(title));
}

void set_window_size(WindowId id, std::uint32_t width, std::uint32_t height) {
    if (ours(id)) ios::request_window_size(width, height);
}
void set_window_position(WindowId, std::int32_t, std::int32_t) {}

void framebuffer_size(WindowId id, std::uint32_t& w, std::uint32_t& h) noexcept {
    const View v = read_view();
    const bool mine = id == ios::kWindow && v.created;
    w = mine ? v.life.width : 0;
    h = mine ? v.life.height : 0;
}

float dpi_scale(WindowId) noexcept { return read_view().life.scale; }

NativeSurface native_surface(WindowId id) noexcept {
    const View v = read_view();
    NativeSurface s;
    if (id == ios::kWindow && v.created && !v.gone) s.layer_or_hwnd = v.layer;  // CAMetalLayer; null once the scene ended
    return s;
}

void show_window(WindowId, bool) {}

bool window_state(WindowId id, WindowState& out) {
    const View v = read_view();
    if (id != ios::kWindow || !v.created) return false;
    out = WindowState{};
    out.visible = v.life.foreground;
    out.key = v.life.active;
    out.app_active = v.life.active;
    out.occluded = !v.life.foreground;
    out.width = core::saturate_cast<std::uint32_t>(std::round(v.width_points));
    out.height = core::saturate_cast<std::uint32_t>(std::round(v.height_points));
    out.scale = v.life.scale;
    out.display = v.mac ? "main" : "built-in";
    out.safe_area = v.safe_area;
    out.orientation = v.orientation;
    return true;
}

void set_window_background(WindowId, float, float, float) {}  // before the first frame the launch screen shows
void focus_window(WindowId) {}
bool window_focused(WindowId id) noexcept { return id == ios::kWindow && ios::shared().focused.load(std::memory_order_acquire); }
void set_window_mode(WindowId, WindowMode, std::uint32_t, std::uint32_t) {}
WindowMode window_mode(WindowId) noexcept { return read_view().mac ? WindowMode::Windowed : WindowMode::FullScreenWindow; }

std::vector<DisplayResolution> display_resolutions(WindowId id) {
    const View v = read_view();
    if (id != ios::kWindow || !v.created || v.life.width == 0) return {};
    return {DisplayResolution{v.life.width, v.life.height, static_cast<float>(v.max_hz)}};
}
std::vector<DisplayInfo> displays() {
    const View v = read_view();
    if (!v.created || v.width_points <= 0 || v.height_points <= 0) return {};
    return {DisplayInfo{v.mac ? "main" : "built-in", 0, 0, core::saturate_cast<std::uint32_t>(std::round(v.width_points)),
                        core::saturate_cast<std::uint32_t>(std::round(v.height_points)), v.life.scale, true}};
}

// the main thread queues every event as UIKit calls it: the engine thread owns no system queue, so wait_events waits on the input core's
std::size_t poll_events(std::vector<Event>& out) {
    bool lost = false;
    {
        ios::Shared& s = ios::shared();
        const std::lock_guard guard(s.lock);
        lost = s.surface_gone && s.window_created && !s.surface_lost_run;
        if (lost) s.surface_lost_run = true;
    }
    // the scene ended: its swapchains go on this thread, the one that draws, before the Quit is drained
    if (lost) backend::surface_lost(ios::kWindow);
    return backend::drain_events(out);
}

void mouse_position(WindowId id, float& x, float& y) noexcept { if (!backend::injected_mouse_position(id, x, y)) x = y = 0; }
std::string key_label(Key k) { return backend::english_key_label(k); }
std::string keyboard_layout() { return {}; }
void set_cursor_visible(bool) {}
void set_cursor_captured(WindowId id, bool captured) { backend::note_cursor_captured(id, captured); }
// GameController's objects are the main thread's, which polls them
void set_gamepad_rumble(std::uint32_t index, float low, float high) {
    backend::filter_gamepad_rumble(index, low, high);
    dispatch_async(dispatch_get_main_queue(), ^{ macos_set_rumble(index, low, high); });
}
bool clipboard_text(std::string&) { return false; }
void set_clipboard_text(std::string_view) {}
bool set_clipboard_picture(const ClipboardPicture&, std::string& error) { error = "this system's clipboard takes no pictures from JAGE"; return false; }

namespace backend {

DialogOutcome native_open_file(const FileDialogDesc&, std::vector<std::string>&) { return DialogOutcome::Unavailable; }
DialogOutcome native_save_file(const FileDialogDesc&, std::string&) { return DialogOutcome::Unavailable; }
DialogOutcome native_pick_folder(const FileDialogDesc&, std::string&) { return DialogOutcome::Unavailable; }
bool native_message_box(const MessageBoxDesc& desc, bool fatal, MessageResult& result) {
    if (!fatal || desc.buttons != MessageButtons::Ok || !has_display()) return false;
    NSString* title = [[NSString alloc] initWithBytes:desc.title.data() length:desc.title.size() encoding:NSUTF8StringEncoding];
    NSString* message = [[NSString alloc] initWithBytes:desc.text.data() length:desc.text.size() encoding:NSUTF8StringEncoding];
    if (!title || !message) return false;
    dispatch_async(dispatch_get_main_queue(), ^{
        UIViewController* root = (__bridge UIViewController*)ios::root_view_controller();
        while (root.presentedViewController) root = root.presentedViewController;
        UIAlertController* alert = [UIAlertController alertControllerWithTitle:title message:message preferredStyle:UIAlertControllerStyleAlert];
        [alert addAction:[UIAlertAction actionWithTitle:@"OK" style:UIAlertActionStyleDefault handler:nil]];
        [root presentViewController:alert animated:YES completion:nil];
    });
    result = MessageResult::Ok;
    return true;
}
bool native_post_pointer(WindowId, EventType, MouseButton, float, float) { return false; }
void native_confine_cursor(WindowId, bool) {}
void native_set_cursor_shape(WindowId, CursorShape) {}
bool native_cursor_hidden() noexcept { return false; }
bool native_cursor_matches_shape(WindowId) noexcept { return true; }
void native_set_secure_input(WindowId, bool enabled) { ios::request_secure_text_input(enabled); }
bool macos_secure_event_input_held() noexcept { return false; }

CapabilityInfo native_capability(Capability c) {
    switch (c) {
        case Capability::Touch:
#if JAGE_OS_CATALYST
            return {false, "null", "a Mac has no touch screen: the mouse arrives as the mouse (manual 04, \"iOS\")"};
#else
            return has_display() ? CapabilityInfo{true, "uikit", ""} : CapabilityInfo{false, "null", "no scene"};
#endif
        case Capability::MotionSensors: return {false, "null", "the iOS layer reads no motion sensors"};
        case Capability::Haptics:
            if (haptics::system_availability().available) return {true, "uikit", ""};
            if (ios::shared().haptics.load(std::memory_order_acquire)) return {true, "corehaptics", ""};
            return {false, "null", "no Taptic Engine the game may drive (none, or player.haptics is false) and no connected controller has haptics"};
        case Capability::FileDialogs: return {false, "null", "the iOS layer has no file dialogs"};
        default: return {false, "null", "unknown capability"};
    }
}

}  // namespace backend
}  // namespace jage::platform
