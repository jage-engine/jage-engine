#include "jage/ui/window_host.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <utility>

#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/saturate.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/app_menu.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/desktop.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/start_window.hpp"
#include "jage/platform/time.hpp"
#include "jage/text/unicode.hpp"
#include "jage/ui/text_layout.hpp"

namespace jage::ui {
namespace {

std::string lower(std::string_view s) { std::string o(s); for (char& c : o) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c))); return o; }

Key map_key(platform::Key k) {
    using P = platform::Key;
    switch (k) {
        case P::Tab: return Key::Tab; case P::Enter: case P::KpEnter: return Key::Enter; case P::Escape: return Key::Escape; case P::Space: return Key::Space;
        case P::Backspace: return Key::Backspace; case P::Delete: return Key::Delete; case P::Left: return Key::Left; case P::Right: return Key::Right;
        case P::Up: return Key::Up; case P::Down: return Key::Down; case P::Home: return Key::Home; case P::End: return Key::End;
        case P::PageUp: return Key::PageUp; case P::PageDown: return Key::PageDown; case P::A: return Key::A; case P::C: return Key::C; case P::V: return Key::V;
        case P::X: return Key::X; case P::Z: return Key::Z; case P::Y: return Key::Y; case P::D: return Key::D; case P::F: return Key::F; case P::N: return Key::N;
        default: return k >= P::F1 && k <= P::F12 ? static_cast<Key>(static_cast<int>(Key::F1) + static_cast<int>(k) - static_cast<int>(P::F1)) : Key::None;
    }
}

std::string key_name(platform::Key k) {
    using P = platform::Key;
    if (k >= P::A && k <= P::Z) return std::string(1, static_cast<char>('a' + (static_cast<int>(k) - static_cast<int>(P::A))));
    if (k >= P::D0 && k <= P::D9) return std::string(1, static_cast<char>('0' + (static_cast<int>(k) - static_cast<int>(P::D0))));
    if (k >= P::F1 && k <= P::F12) return "f" + std::to_string(static_cast<int>(k) - static_cast<int>(P::F1) + 1);
    if (k >= P::Kp0 && k <= P::Kp9) return "numpad" + std::to_string(static_cast<int>(k) - static_cast<int>(P::Kp0));
    switch (k) { case P::Delete: return "delete"; case P::Escape: return "escape"; case P::Space: return "space"; case P::Enter: return "enter"; case P::Backspace: return "backspace"; case P::Tab: return "tab"; case P::End: return "end"; case P::Home: return "home"; case P::Equal: return "+"; case P::Minus: return "-"; case P::Comma: return ","; case P::LeftBracket: return "["; case P::RightBracket: return "]";
        case P::Period: return "."; case P::Slash: return "/"; case P::Semicolon: return ";"; case P::Apostrophe: return "'"; case P::Backslash: return "\\"; case P::GraveAccent: return "`"; default: return {}; }
}

std::uint32_t to_pixels(std::uint32_t points, float dpi) { return static_cast<std::uint32_t>(core::saturate_cast<long>(std::round(static_cast<double>(points) * static_cast<double>(dpi)))); }

// the files another program drags over a window, as the payload its document sees
DragData files_of_drag() {
    DragData d;
    d.type = "files";
    d.items = platform::dragged_files();
    d.label = d.items.size() == 1 ? std::string(platform::file_name(d.items.front())) : std::to_string(d.items.size()) + " files";
    return d;
}

// A part of a shortcut's text that names a mouse button ("left mouse", "leftmouse"), as Shortcut::key has it; empty for another.
std::string_view mouse_button(std::string_view part) noexcept {
    for (const std::string_view name : {"left mouse", "middle mouse", "right mouse"})
        if (part == name || (part.ends_with("mouse") && part.substr(0, part.size() - 5) == name.substr(0, name.size() - 6))) return name;
    return {};
}

PointerButton pointer_button(platform::MouseButton b) { return b == platform::MouseButton::Left ? PointerButton::Left : b == platform::MouseButton::Right ? PointerButton::Right : PointerButton::Middle; }

}  // namespace

bool mouse_shortcut(const Shortcut& s) noexcept { return s.key.size() > 6 && s.key.ends_with(" mouse"); }

bool parse_shortcut(std::string_view text, Shortcut& out) {
    out = Shortcut{};
    if (text.empty()) return false;
    std::size_t start = 0;
    while (start <= text.size()) {
        std::size_t plus = text.find('+', start);
        if (plus == start) plus = text.find('+', start + 1);  // "Ctrl++"
        const std::string_view part = text.substr(start, plus == std::string_view::npos ? std::string_view::npos : plus - start);
        const std::string l = lower(part);
        if (l == "ctrl" || l == "cmd" || l == "control" || l == "command") out.ctrl = true;
        else if (l == "shift") out.shift = true;
        else if (l == "alt" || l == "option") out.alt = true;
        else if (const std::string_view mouse = mouse_button(l); !mouse.empty()) { if (out.held.empty()) out.held = std::move(out.key); out.key = mouse; }
        else if (!part.empty() && mouse_shortcut(out)) out.held = l;
        else if (!part.empty()) out.key = l.starts_with("numpad ") && l.size() == 8 ? "numpad" + l.substr(7) : l;
        if (plus == std::string_view::npos) break;
        start = plus + 1;
    }
    return !out.key.empty() && !out.held.ends_with(" mouse");
}

std::string shortcut_text(const Shortcut& s, bool mac) {
    std::string t;
    if (s.ctrl) t += mac ? "Cmd+" : "Ctrl+";
    if (s.shift) t += "Shift+";
    if (s.alt) t += mac ? "Option+" : "Alt+";
    if (!s.held.empty()) t += shortcut_text(Shortcut{false, false, false, s.held}, mac) + "+";
    std::string key = s.key;
    if (key.starts_with("numpad") && key.size() == 7) key = "Numpad " + key.substr(6);
    else if (!key.empty()) key[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(key[0])));
    if (mouse_shortcut(s)) key[key.size() - 5] = 'M';
    return t + key;
}

std::string shortcut_label(const Shortcut& s, bool mac) {
    Shortcut shown = s;
    if (mac && s.key == "delete" && !s.shift && !s.alt) shown.key = "backspace";  // the delete key of every Mac keyboard
    if (!s.held.empty()) shown.held = shortcut_label(Shortcut{false, false, false, s.held}, mac);
    std::string sign;
    if (s.key.size() == 1)
        for (int k = static_cast<int>(platform::Key::Unknown) + 1; k < static_cast<int>(platform::Key::Escape) && sign.empty(); ++k)
            if (key_name(static_cast<platform::Key>(k)) == s.key) sign = platform::shortcut_key_label(static_cast<platform::Key>(k));
    if (!sign.empty() && sign != "=") shown.key = sign;  // the "=" key is named by its "+"
    return shortcut_text(shown, mac);
}

bool shortcut_of(const platform::Event& e, Shortcut& out) {
    out = Shortcut{};
    out.ctrl = e.mods.control || e.mods.super;
    out.shift = e.mods.shift;
    out.alt = e.mods.alt;
    out.key = key_name(platform::shortcut_key(e));
    return !out.key.empty();
}

std::string chrome_font_path(std::string_view directory, bool installed_fallback) {
    const std::string library = platform::join(directory.empty() ? engine_font_directory() : std::string(directory), kChromeLatinFont);
    if (platform::exists(library)) return library;
    if (!installed_fallback) return {};
    for (const char* sys : {"/System/Library/Fonts/Supplemental/Arial.ttf", "/Library/Fonts/Arial.ttf", "C:/Windows/Fonts/arial.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf"}) if (platform::exists(sys)) return sys;
    return {};
}

bool load_chrome_fonts(FontSet& fonts, std::string_view subsystem, std::string& error, std::string_view directory, bool installed_fallback) {
    const std::string folder = directory.empty() ? engine_font_directory() : std::string(directory);
    const std::string file = chrome_font_path(folder, installed_fallback);
    std::vector<std::uint8_t> bytes;
    if (file.empty()) { error = "no chrome font " + std::string(kChromeLatinFont) + " in " + folder + (installed_fallback ? " and no installed font" : ""); return false; }
    const platform::EngineRootAccess system(platform::EngineRoot::System, platform::parent_path(file), false);  // the installed fallback
    if (!platform::read_file(file, bytes)) { error = "cannot read the chrome font " + file; return false; }
    const std::string_view scripts[] = {"latin", "latin-ext", "greek", "cyrillic"};
    if (!load_font_face(fonts, "Roboto", bytes, scripts, 32, error)) return false;
    const std::string arabic = platform::join(folder, kChromeArabicFont);
    const std::string_view ar[] = {"arabic"};
    std::string arabic_error;
    if (!platform::read_file(arabic, bytes) || !load_font_face(fonts, "NotoNaskhArabic", bytes, ar, 32, arabic_error)) core::emit(core::Severity::Warning, subsystem, "no Arabic face for the chrome: " + arabic + (arabic_error.empty() ? "" : " (" + arabic_error + ")"));
    else core::emit(core::Severity::Trace, subsystem, "chrome faces: Roboto " + file + ", NotoNaskhArabic " + arabic);
    std::string defaults_error;
    std::vector<std::string> missing;
    (void)load_default_fonts(fonts, defaults_error, directory, &missing);  // CJK, Thai and emoji for names and chat: read when a character needs them
    if (!missing.empty()) core::emit(core::Severity::Warning, subsystem, missing_default_fonts_text(directory, missing));
    return true;
}

WindowHost::WindowHost(WindowHostDesc desc) : desc_(std::move(desc)) {}

WindowHost::~WindowHost() {
    close_windows();
    renderer_.reset();
    painter_.reset();
    device_.reset();
    if (platform_up_) platform::shutdown();
}

void WindowHost::close_windows() {
    for (auto& w : windows_) { if (w->swapchain.valid() && device_) device_->destroy_swapchain(w->swapchain); w->doc.reset(); if (w->window != 0) { platform::set_file_drops(w->window, platform::FileDrops::Off); platform::destroy_window(w->window); } }
    windows_.clear();
}

void WindowHost::make_document(HostWindow& w) {
    w.doc = std::make_unique<Document>();
    w.doc->set_window(w.window);
    w.doc->set_draws_tooltip(false);
    w.doc->set_measure(painter_->measure());
    w.doc->set_caret_locator(painter_->caret_locator());
    for (const auto& [name, text] : sheets_) (void)w.doc->add_stylesheet(text, name);
}

void WindowHost::create_surface(HostWindow& w, const std::string& title, std::uint32_t width, std::uint32_t height) {
    platform::WindowDesc desc;
    desc.title = title;
    desc.width = width; desc.height = height;
    desc.positioned = w.positioned;
    desc.x = w.x; desc.y = w.y;
    w.window = platform::create_window(desc);
    if (w.window == 0) return;
    if (windows_.empty()) platform::raise_start_window(platform::native_surface(w.window));  // the main window has no picture yet
    constexpr std::int64_t kFramedWithinNs = 2'000'000'000;
    if (desc_.fits_work_area && windows_.empty() && !platform::fit_to_work_area(w.window, width, height)) fits_until_ns_ = platform::monotonic_ns() + kFramedWithinNs;
    platform::framebuffer_size(w.window, w.width, w.height);
    w.dpi = platform::dpi_scale(w.window);
    if (platform::WindowState st; platform::window_state(w.window, st)) {
        w.x = st.x; w.y = st.y; w.display = st.display; w.positioned = true;
    }
    make_swapchain(w);
    if (desc_.file_drops) platform::set_file_drops(w.window, platform::FileDrops::Refuse);
}

void WindowHost::make_swapchain(HostWindow& w) {
    rhi::SwapchainDesc sd;
    sd.surface = platform::native_surface(w.window);
    sd.width = w.width; sd.height = w.height;
    sd.vsync_count = static_cast<std::uint32_t>(platform::vsync_count());
    w.vsync_applied = platform::vsync_count();
    w.swapchain = device_->create_swapchain(sd);
}

bool WindowHost::open_device(std::string& error) {
    rhi::DeviceDesc dd;
    dd.name = desc_.device_name;
    device_ = rhi::create_device(dd);
    // a window on the null device would stay empty
    if (!device_ || (!desc_.headless && device_->capabilities().backend == rhi::Backend::Null)) { error = rhi::no_native_device_message(); return false; }
    return true;
}

bool WindowHost::open_renderer(std::string& error) {
    if (device_->capabilities().backend == rhi::Backend::Null) return true;
    renderer_ = std::make_unique<CanvasRenderer>(*device_, rhi::Format::BGRA8Unorm);
    if (!renderer_->valid()) { error = renderer_->error(); return false; }
    renderer_->register_fonts(*fonts_);
    return true;
}

bool WindowHost::renew_device(std::string& error) {
    for (auto& w : windows_) if (w->swapchain.valid() && device_) { device_->destroy_swapchain(w->swapchain); w->swapchain = {}; }
    renderer_.reset();
    device_.reset();
    if (!open_device(error)) return false;
    // a graphics system that still refuses work says so at the first submit
    device_->wait(rhi::QueueType::Graphics, device_->submit(rhi::QueueType::Graphics, {}));
    if (error = device_->lost_reason(); !error.empty() || !open_renderer(error)) return false;
    for (auto& w : windows_) {
        if (w->window != 0) {
            sync_framebuffer(*w);
            make_swapchain(*w);
            if (!w->swapchain.valid()) { error = "a window got no swapchain on the new device"; return false; }
        }
        w->dirty = true;
    }
    return true;
}

HostWindow* WindowHost::other_window(const HostWindow& from, float& x, float& y) {
    if (from.window == 0 || (x >= 0 && y >= 0 && x < static_cast<float>(from.points_width()) && y < static_cast<float>(from.points_height()))) return nullptr;
    float sx = x, sy = y;
    if (!platform::window_to_screen(from.window, sx, sy)) return nullptr;
    for (auto& w : windows_) {
        float wx = sx, wy = sy;
        if (w.get() == &from || w->closed || !platform::screen_to_window(w->window, wx, wy)) continue;
        if (wx < 0 || wy < 0 || wx >= static_cast<float>(w->points_width()) || wy >= static_cast<float>(w->points_height())) continue;
        x = wx;
        y = wy;
        return w.get();
    }
    return nullptr;
}

bool WindowHost::init(std::string& error, const std::function<void(HostStart)>& starts) {
    const auto begins = [&starts](HostStart part) { if (starts) starts(part); };
    if (!desc_.headless) {
        if (!platform::init() || !platform::has_display()) { error = "no display: use --headless"; return false; }
        platform_up_ = true;
    }
    begins(HostStart::Device);
    if (!open_device(error)) return false;
    begins(HostStart::Interface);
    fonts_ = std::make_shared<FontSet>();
    if (!load_chrome_fonts(*fonts_, desc_.subsystem, error, desc_.font_directory, desc_.installed_font_fallback)) return false;
    painter_ = std::make_unique<Painter>(fonts_);
    if (!open_renderer(error)) return false;
    for (const std::string& path : desc_.stylesheets) {
        std::string text;
        if (!platform::read_text(path, text)) { error = "cannot read the stylesheet " + path; return false; }
        sheets_.emplace_back(std::string(platform::file_name(path)), std::move(text));
    }
    begins(HostStart::Window);
    auto w = std::make_unique<HostWindow>();
    if (!desc_.headless) {
        create_surface(*w, desc_.title, desc_.width, desc_.height);
        if (w->window == 0) { error = "cannot create the main window"; return false; }
        const platform::AppIdentity id = platform::app_identity();
        if (!id.bundle_id.empty() || !id.activation_policy.empty()) {
            core::emit(core::Severity::Info, desc_.subsystem,
                       "app identity: bundle=" + id.bundle_id + " menu=" + id.menu_title + " policy=" + id.activation_policy +
                       " dock_icon_applied=" + (id.dock_icon_applied ? "1" : "0") +
                       " restorable_windows=" + (id.restorable_windows ? "1" : "0") +
                       " unexpected_windows=" + std::to_string(id.unexpected_windows));
        }
    }
    make_document(*w);
    windows_.push_back(std::move(w));
    return true;
}

HostWindow& WindowHost::open_window(const std::string& title, std::uint32_t width, std::uint32_t height,
                                    bool positioned, std::int32_t x, std::int32_t y) {
    auto w = std::make_unique<HostWindow>();
    w->dpi = windows_.front()->dpi;
    w->positioned = positioned;
    w->x = x; w->y = y;
    w->width = to_pixels(width, w->dpi); w->height = to_pixels(height, w->dpi);
    if (!desc_.headless) create_surface(*w, title, width, height);
    make_document(*w);
    windows_.push_back(std::move(w));
    return *windows_.back();
}

void WindowHost::close_window(std::size_t index) {
    if (index == 0 || index >= windows_.size()) return;
    HostWindow& w = *windows_[index];
    if (w.swapchain.valid()) device_->destroy_swapchain(w.swapchain);
    if (w.window != 0) { platform::set_file_drops(w.window, platform::FileDrops::Off); platform::destroy_window(w.window); }
    windows_.erase(windows_.begin() + static_cast<std::ptrdiff_t>(index));
}

std::string WindowHost::theme_text() const {
    std::string out;
    for (std::size_t i = 0; i < sheets_.size(); ++i) out += (i == 0 ? "" : "\n") + sheets_[i].second;
    return out;
}

// The size is in points: a window reports its framebuffer in pixels back, headless the pixels follow the set scale.
void WindowHost::set_size(std::uint32_t width, std::uint32_t height) {
    if (windows_.empty()) return;
    HostWindow& w = *windows_.front();
    fits_until_ns_ = 0;
    if (w.window != 0) { platform::set_window_size(w.window, width, height); sync_framebuffer(w); }
    else { w.width = to_pixels(width, w.dpi); w.height = to_pixels(height, w.dpi); }
    w.dirty = true;
}

void WindowHost::set_dpi(float scale) {
    if (windows_.empty() || !(scale > 0) || windows_.front()->window != 0) return;
    HostWindow& w = *windows_.front();
    const std::uint32_t pw = w.points_width(), ph = w.points_height();
    w.dpi = scale;
    w.width = to_pixels(pw, scale); w.height = to_pixels(ph, scale);
    w.dirty = true;
}

void WindowHost::sync_framebuffer(HostWindow& w) {
    std::uint32_t fw = 0, fh = 0;
    platform::framebuffer_size(w.window, fw, fh);
    w.dpi = platform::dpi_scale(w.window);
    if (fw == 0 || fh == 0) return;
    if ((fw != w.width || fh != w.height) && w.swapchain.valid()) device_->resize_swapchain(w.swapchain, fw, fh);
    w.width = fw; w.height = fh;
}

bool beyond_windows(std::span<const Rect> windows, float x, float y, float margin) noexcept {
    if (windows.empty()) return false;
    float left = windows.front().x, top = windows.front().y, right = left + windows.front().width, bottom = top + windows.front().height;
    for (const Rect& r : windows) { left = std::min(left, r.x); top = std::min(top, r.y); right = std::max(right, r.x + r.width); bottom = std::max(bottom, r.y + r.height); }
    return x < left - margin || y < top - margin || x >= right + margin || y >= bottom + margin;
}

void WindowHost::send_files_out() {
    for (auto& w : windows_) {
        if (w->files_out.empty()) continue;
        std::string error;
        if (!platform::drag_files_out(w->window, std::exchange(w->files_out, {}), error)) core::emit(core::Severity::Info, desc_.subsystem, "the files were not dragged out: " + error);
    }
}

void WindowHost::poll_events() {
    send_files_out();
    std::vector<platform::Event> events;
    platform::poll_events(events);
    for (const platform::Event& e : events) handle_event(e);
    if (fits_until_ns_ != 0 && !windows_.empty() && (platform::fit_to_work_area(windows_.front()->window, desc_.width, desc_.height) || platform::monotonic_ns() > fits_until_ns_)) fits_until_ns_ = 0;
}

bool WindowHost::run_shortcut(const platform::Event& e) {
    Shortcut pressed;
    if (!shortcut_of(e, pressed)) return false;
    // while Control holds the left button as the right one it is part of that button, and a key pressed with it is the plain key
    if (control_held_ && e.mods.control && !e.mods.super) pressed.ctrl = false;
    return hooks_.shortcut && hooks_.shortcut(pressed);
}

// Resizes bring the framebuffer in pixels and the scale; the document stays in points, as the mouse positions are.
void WindowHost::handle_event(const platform::Event& e) {
    HostWindow* w = nullptr;
    for (auto& cand : windows_) if (cand->window == e.window) { w = cand.get(); break; }
    if (w != nullptr) { handle_event(*w, e); return; }
    if (hooks_.event && hooks_.event(nullptr, e)) return;
    if (e.type == platform::EventType::Quit) quit_ = true;
}

// A pen does in the windows what the mouse does; whoever takes a pen's own events, as a running game does, has them first.
void WindowHost::handle_event(HostWindow& target, const platform::Event& e) {
    if (platform::pen_event(e) && !pen_.presses() && hooks_.event && hooks_.event(&target, e)) return;
    std::vector<platform::Event> events;
    pen_.take(e, platform::cursor_captured(e.window), events);
    for (const platform::Event& event : events) route(target, event);
    if (!pen_.presses() && std::exchange(target.blur_waits, false)) target.doc->window_blur();
}

// The one place a tablet's curve is laid over the pressure: the event, and with it a recorded stroke, keeps what the pen sent.
PointerEvent WindowHost::with_pen(PointerEvent p, const platform::Event& e) const {
    if (e.pointer_kind != platform::PointerKind::Pen) return p;
    p.pointer_type = PointerType::Pen;
    p.raw_pressure = e.pressure;
    p.pressure = pen_.presses() && hooks_.pressure ? hooks_.pressure(e.tablet, e.pressure) : e.pressure;
    p.radius = e.radius;
    p.tilt_x = e.tilt_x;
    p.tilt_y = e.tilt_y;
    p.turn = e.turn;
    p.eraser = e.eraser;
    p.barrel = e.barrel;
    p.upper = e.upper;
    return p;
}

void WindowHost::route(HostWindow& target, const platform::Event& e) {
    HostWindow* w = &target;
#if defined(__APPLE__)
    // Control and a click are the right button on a Mac
    if (e.type == platform::EventType::MouseDown && e.button == platform::MouseButton::Left) control_press_ = e.mods.control && !e.mods.super;
    if (e.button == platform::MouseButton::Left && (e.type == platform::EventType::MouseDown || e.type == platform::EventType::MouseUp)) control_held_ = control_press_ && e.type == platform::EventType::MouseDown;
    if (e.type == platform::EventType::WindowBlur) control_held_ = false;
#endif
    if (hooks_.event && hooks_.event(w, e)) return;
    if (e.type == platform::EventType::Quit) { quit_ = true; return; }
    w->dirty = true;  // input paints its window once, whatever it changed
    Document& doc = *w->doc;
    const float sx = e.x, sy = e.y;
    const PointerButton button = pointer_button(pressed_button(e));
    const bool command = e.mods.super || (e.mods.control && !(control_press_ && e.button == platform::MouseButton::Left));  // Control that makes the left button the right one is part of it
    switch (e.type) {
        case platform::EventType::WindowClose: if (w == windows_.front().get()) quit_ = true; else w->closed = true; break;
        case platform::EventType::WindowMoved:
            if (platform::WindowState st; w->window != 0 && platform::window_state(w->window, st)) {
                w->x = st.x; w->y = st.y; w->display = st.display;
            } else {
                w->x = core::saturate_cast<std::int32_t>(std::round(e.x));
                w->y = core::saturate_cast<std::int32_t>(std::round(e.y));
            }
            w->positioned = true;
            break;
        case platform::EventType::WindowResize:
            w->width = e.width; w->height = e.height;
            if (e.dpi_scale > 0) w->dpi = e.dpi_scale;
            if (w->swapchain.valid()) device_->resize_swapchain(w->swapchain, e.width, e.height);
            if (platform::WindowState st; w->window != 0 && platform::window_state(w->window, st)) {
                w->x = st.x; w->y = st.y; w->display = st.display;
            }
            doc.set_size(static_cast<float>(w->points_width()), static_cast<float>(w->points_height()));
            break;
        case platform::EventType::WindowDpiChanged: if (e.dpi_scale > 0 && w->window != 0) { sync_framebuffer(*w); doc.set_size(static_cast<float>(w->points_width()), static_cast<float>(w->points_height())); } break;
        case platform::EventType::WindowBlur:  // the ups that follow it click nothing
            w->blur_waits = pen_.presses() && pen_.window() == e.window;  // nothing ends the drag of a pen but the pen
            if (!w->blur_waits) doc.window_blur();
            w->files_out.clear();
            sync_cursor(*w);
            break;
        case platform::EventType::WindowFocus: w->blur_waits = false; doc.window_focus(); sync_cursor(*w); break;
        case platform::EventType::MouseLeave: doc.pointer_leave(); sync_cursor(*w); break;
        case platform::EventType::MouseEnter: sync_cursor(*w); break;
        case platform::EventType::TouchCancelled: if (e.pointer_kind == platform::PointerKind::Pen) doc.pointer_cancel(0); break;  // a pen that was lost: the drag keeps what it did
        case platform::EventType::MouseMove:
            doc.pointer_move(with_pen(PointerEvent{sx, sy, PointerButton::None, 0, 0, 1, e.mods.shift, e.mods.control || e.mods.super, e.mods.alt}, e));
            if (const DragData* data = doc.drag().data(); data != nullptr && windows_.size() > 1) {
                // a drag that left its window goes on in the one under it
                float x = sx, y = sy;
                HostWindow* other = other_window(*w, x, y);
                for (auto& cand : windows_) if (cand.get() != w && cand.get() != other && cand->doc->drag().active()) { cand->doc->drag().leave(); cand->dirty = true; }
                if (other != nullptr) { (void)other->doc->drag().hover(*data, PointerEvent{x, y, PointerButton::None, 0, 0, 1, e.mods.shift, e.mods.control || e.mods.super, e.mods.alt}); other->dirty = true; }
            }
            if (const DragData* data = doc.drag().data(); data != nullptr && doc.drag().carries() && !data->files.empty()) {
                // beyond the box around the program's windows the files go on as a drag of the system, which no frame of this one follows
                std::vector<Rect> boxes{Rect{0, 0, static_cast<float>(w->points_width()), static_cast<float>(w->points_height())}};
                float px = sx, py = sy;
                const bool on_screen = platform::window_to_screen(w->window, px, py);
                for (auto& cand : windows_) {
                    float cx = px, cy = py;
                    if (cand.get() == w || cand->closed || !on_screen || !platform::screen_to_window(cand->window, cx, cy)) continue;
                    boxes.push_back(Rect{sx - cx, sy - cy, static_cast<float>(cand->points_width()), static_cast<float>(cand->points_height())});
                }
                if (beyond_windows(boxes, sx, sy, Drag::kOutside)) {
                    w->files_out = data->files;
                    doc.drag().cancel();
                    if (desc_.headless) send_files_out();
                }
            }
            sync_cursor(*w);
            break;
        case platform::EventType::FileDragMove: case platform::EventType::FileDrop: {
            const DragData data = files_of_drag();
            const PointerEvent at{sx, sy, PointerButton::None, 0, 0, 1, e.mods.shift, e.mods.control || e.mods.super, e.mods.alt};
            if (e.type == platform::EventType::FileDrop) { if (!doc.drag().drop(data, at)) doc.drag().leave(); platform::set_file_drops(w->window, platform::FileDrops::Refuse); }
            else platform::set_file_drops(w->window, doc.drag().hover(data, at) ? platform::FileDrops::Accept : platform::FileDrops::Refuse);
            break;
        }
        case platform::EventType::FileDragLeave: doc.drag().leave(); break;
        case platform::EventType::MouseDown: doc.pointer_down(with_pen(PointerEvent{sx, sy, button, 0, 0, 1, e.mods.shift, command, e.mods.alt}, e)); sync_cursor(*w); break;
        case platform::EventType::MouseUp:
            if (button == PointerButton::Left) w->files_out.clear();  // released before the system got them
            if (const DragData* data = doc.drag().data(); data != nullptr && button == PointerButton::Left && windows_.size() > 1) {
                float x = sx, y = sy;
                if (HostWindow* other = other_window(*w, x, y); other != nullptr) {
                    const DragData carried = *data;
                    doc.drag().cancel();
                    if (!other->doc->drag().drop(carried, PointerEvent{x, y, PointerButton::None, 0, 0, 1, e.mods.shift, e.mods.control || e.mods.super, e.mods.alt})) other->doc->drag().leave();
                    other->dirty = true;
                    sync_cursor(*w);
                    break;
                }
            }
            doc.pointer_up(with_pen(PointerEvent{sx, sy, button, 0, 0, 1, e.mods.shift, command, e.mods.alt}, e));
            sync_cursor(*w);
            break;
        case platform::EventType::MouseScroll: { float mx, my; platform::mouse_position(w->window, mx, my); doc.pointer_wheel(PointerEvent{mx, my, PointerButton::None, e.x * 20, e.y * 20, 1, e.mods.shift, e.mods.control || e.mods.super, e.mods.alt}); break; }
        case platform::EventType::KeyDown: {
            const platform::Key pressed = platform::shortcut_key(e);
            if (doc.drag().active()) { doc.key_down(KeyEvent{map_key(pressed)}); break; }
            if (doc.menu().is_open()) { const bool took = doc.key_down(KeyEvent{map_key(pressed), e.mods.shift, e.mods.control || e.mods.super, e.mods.alt, e.repeat}); if (took || doc.menu().is_open()) break; }
            if (doc.has_open_dropdown()) { const bool took = doc.key_down(KeyEvent{map_key(pressed), e.mods.shift, e.mods.control || e.mods.super, e.mods.alt, e.repeat}); if (took || doc.has_open_dropdown()) break; }
            const bool text_focus = doc.focused() != nullptr && doc.focused()->text_field();
            // outside a text field a shortcut wins: chords and function keys always, single keys when one matches
            const bool chord = e.mods.control || e.mods.super || pressed == platform::Key::Delete || pressed == platform::Key::Escape || (pressed >= platform::Key::F1 && pressed <= platform::Key::F12);
            KeyEvent key{map_key(pressed), e.mods.shift, e.mods.control || e.mods.super, e.mods.alt, e.repeat};
            // the focused panel's own keys go before the shortcuts, and a key it takes as text is none
            if (!text_focus && doc.offer_key(key)) break;
            key.offered = !text_focus && doc.focused() != nullptr;
            const bool typed = doc.takes_text() && !chord && !e.mods.alt && key_name(pressed).size() == 1;
            if (!text_focus && !typed && (run_shortcut(e) || chord)) break;
            // a field keeps the chords it edits with (copy, paste, cut, undo, select all, word and line moves); the others stay shortcuts
            const bool edits = pressed == platform::Key::A || pressed == platform::Key::C || pressed == platform::Key::V || pressed == platform::Key::X || pressed == platform::Key::Y || pressed == platform::Key::Z ||
                               pressed == platform::Key::Delete || map_key(pressed) == Key::Backspace || (map_key(pressed) >= Key::Left && map_key(pressed) <= Key::PageDown);
            const bool held = e.mods.control || e.mods.super;
            // a shortcut from a field commits its typing first, so Cmd+S saves what was typed
            if (text_focus && held && !edits) { (void)doc.commit_text(); if (run_shortcut(e)) break; }
            const bool taken = doc.key_down(key);
            // an edit chord the field left (Cmd+Z with none of its own typing to undo) runs as the shortcut
            if (text_focus && held && edits && !taken && key.key != Key::Backspace) { (void)doc.commit_text(); (void)run_shortcut(e); }
            break;
        }
        case platform::EventType::Text: { std::string utf8; text::utf8_append(utf8, static_cast<char32_t>(e.codepoint)); doc.text_input(utf8); break; }
        default: break;
    }
}

// The tooltip of what the pointer rests on (its own or an ancestor's) after kTooltipDelay, below it and inside the window.
bool WindowHost::update_tooltip(HostWindow& w, float dt) {
    Document& doc = *w.doc;
    const Element* source = nullptr;
    for (const Element* e = doc.under_pointer(); e != nullptr && source == nullptr; e = e->parent()) if (!e->tooltip().empty()) source = e;
    Element* tip = nullptr;  // the host adds it to the root, so no walk of the tree finds it
    for (const ElementPtr& c : doc.root().children()) if (c->name() == "tooltip") tip = c.get();
    const bool moved = source != w.tip_source;
    if (moved) { w.tip_source = source; w.tip_time = 0; }
    else if (source != nullptr) w.tip_time += static_cast<double>(dt);
    if (source == nullptr || w.tip_time < static_cast<double>(kTooltipDelay)) { if (tip == nullptr) return false; doc.release(tip); (void)doc.root().remove(tip); return true; }
    const std::string text = source->tooltip();
    const Rect r = source->box().world, was = std::exchange(w.tip_over, r);
    const bool stands = r.x == was.x && r.y == was.y && r.height == was.height;
    if (tip != nullptr && !moved && stands && tip->text() == text) return false;  // shown and placed: an unchanged tooltip paints nothing new
    if (tip == nullptr) {
        tip = &doc.root().add(make_element("Label"));
        tip->set_name("tooltip");
        tip->set_attribute("class", desc_.tooltip_class);
        tip->set_text(text);
        tip->set_picking(false);
    } else if (tip->text() != text) tip->set_text(text);
    tip->set_inline_property("left", std::to_string(r.x));
    tip->set_inline_property("top", std::to_string(r.y + r.height + 4));
    (void)doc.update();
    const Rect t = tip->box().world;
    const float width = static_cast<float>(w.points_width()), height = static_cast<float>(w.points_height());
    if (t.x + t.width > width - 4) tip->set_inline_property("left", std::to_string(std::max(4.0f, width - 4 - t.width)));
    if (t.y + t.height > height - 4) tip->set_inline_property("top", std::to_string(std::max(4.0f, r.y - 4 - t.height)));
    return true;
}

void WindowHost::sync_cursor(HostWindow& w) {
    const platform::CursorShape shape = w.doc != nullptr ? w.doc->cursor_shape() : platform::CursorShape::Arrow;
    if (w.cursor_synced && w.cursor_shape == shape) return;
    w.cursor_shape = shape;
    w.cursor_synced = true;
    platform::set_cursor_shape(w.window, shape);
}

// The faces of the first character Roboto lacks and of the first emoji: 13.4 MB (manual 13, "Window host").
constexpr std::string_view kFacesAhead[] = {"NotoSansSC", "NotoColorEmoji"};

bool WindowHost::present(HostWindow& w, float dt, bool force) {
    JAGE_PROFILE_ZONE("ui.present", "ui");
    if (!faces_ahead_ && repaints_ != 0 && !platform::batch_mode()) faces_ahead_ = fonts_->read_ahead(kFacesAhead);
    w.doc->set_size(static_cast<float>(w.points_width()), static_cast<float>(w.points_height()));  // the document lays out in the window's points
    bool paint = w.dirty || force;
    fonts_->set_clock(!desc_.headless && jobs::started() && !platform::batch_mode() ? GlyphClock::Wall : GlyphClock::Fixed);
    if (fonts_->clock() == GlyphClock::Wall) {
        fonts_->place_finished();
        if (lay_out_new_faces(w) || (w.text_waits && (w.text_revision != fonts_->revision() || painter_->text_became_ready()))) paint = true;
    }
    if (update_tooltip(w, dt)) paint = true;
    if (w.doc->update(dt)) paint = true;
    sync_cursor(w);
    w.dirty = paint && !desc_.headless && device_ != nullptr && !device_->takes_work();
    if (w.dirty) rests_ = true;
    if (!paint || w.dirty) return false;
    painted_ = true;
    ++repaints_;
    if (!desc_.headless) render(w);
    return true;
}

bool WindowHost::frame(float dt) {
    if (!desc_.headless) poll_events();
    begin_pass();
    for (auto& w : windows_) (void)present(*w, dt, false);
    return !quit_;
}

double WindowHost::idle_wait(double heartbeat) const {
    if (painted_ || quit_) return 0;
    if (rests_) return std::min(heartbeat, 1.0 / 60);
    double wait = heartbeat;
    for (const auto& w : windows_) {
        if (w->dirty || w->doc->has_active_transitions()) return 0;
        if (w->doc->drag().active()) wait = std::min(wait, 1.0 / 60);  // a list scrolls at its edge and a resting pointer opens folders
        if (w->text_waits) wait = std::min(wait, 1.0 / 60);  // its letters come from jobs, not from an event
        wait = std::min(wait, w->doc->menu().wait());
        if (w->tip_source != nullptr && w->tip_time < static_cast<double>(kTooltipDelay)) wait = std::min(wait, static_cast<double>(kTooltipDelay) - w->tip_time);
    }
    return wait;
}

bool WindowHost::lay_out_new_faces(HostWindow& w) {
    if (fonts_->clock() == GlyphClock::Fixed || w.face_revision == fonts_->face_revision()) return false;
    w.face_revision = fonts_->face_revision();
    w.doc->root().mark_layout_dirty();
    return true;
}

void WindowHost::render(HostWindow& w) {
    w.text_waits = false;
    if (!renderer_ || !w.swapchain.valid()) return;
    DrawList list;
    if (hooks_.before_paint) hooks_.before_paint(w);
    if (fonts_->clock() == GlyphClock::Fixed) fonts_->settle();  // without jobs, or in a batch run, the paint has every glyph
    painter_->paint(*w.doc, list);
    if (hooks_.after_paint) hooks_.after_paint(w, list);
    w.text_waits = painter_->texts_waiting() != 0 || list.text_waiting();
    w.text_revision = fonts_->revision();
    renderer_->sync_fonts();
    if (hooks_.upload) hooks_.upload(*renderer_, false);
    if (hooks_.begin_frame) hooks_.begin_frame(); else device_->begin_frame();
    renderer_->begin_frame();
    if (hooks_.in_frame) hooks_.in_frame(*renderer_);
    const rhi::TextureHandle image = device_->acquire_image(w.swapchain);
    rhi::CommandList* cl = device_->create_command_list(rhi::QueueType::Graphics, "ui-window");
    cl->begin();
    (void)renderer_->textures().record(*cl, rhi::FrameUploads::Mode::Unbounded);  // a window of the host is no frame of play: its images in this frame
    const rhi::TextureBarrier to_rt[] = {{image, rhi::ResourceState::Present, rhi::ResourceState::RenderTarget}};
    cl->barrier(to_rt, {});
    rhi::RenderPassDesc rp;
    rp.name = "ui-window";
    rp.color_count = 1;
    rp.colors[0].texture = image;
    rp.colors[0].clear[0] = desc_.clear.r; rp.colors[0].clear[1] = desc_.clear.g; rp.colors[0].clear[2] = desc_.clear.b; rp.colors[0].clear[3] = desc_.clear.a;
    cl->begin_render_pass(rp);
    renderer_->render(list, *cl, w.points_width(), w.points_height(), w.width, w.height);  // the layout in points over the framebuffer's pixels
    cl->end_render_pass();
    const rhi::TextureBarrier to_present[] = {{image, rhi::ResourceState::RenderTarget, rhi::ResourceState::Present}};
    cl->barrier(to_present, {});
    cl->end();
    rhi::CommandList* lists[] = {cl};
    (void)device_->submit(rhi::QueueType::Graphics, lists);
    if (w.vsync_applied != platform::vsync_count()) { w.vsync_applied = platform::vsync_count(); device_->set_vsync_count(w.swapchain, static_cast<std::uint32_t>(w.vsync_applied)); }
    device_->present(w.swapchain);
    if (hooks_.end_frame) hooks_.end_frame(); else device_->end_frame();
    device_->destroy_command_list(cl);
}

bool WindowHost::screenshot(HostWindow& w, std::vector<std::uint8_t>& out, std::string& error) {
    if (!device_ || device_->capabilities().backend == rhi::Backend::Null) { error = "no native backend"; return false; }
    fonts_->settle();
    (void)lay_out_new_faces(w);
    w.dirty = w.dirty || w.text_waits;  // the picture takes the letters the window waits for
    const PictureScope picture;
    (void)w.doc->update();
    if (hooks_.before_paint) hooks_.before_paint(w);
    painter_->fonts().settle();
    {
        DrawList warm;
        painter_->paint(*w.doc, warm);
        if (hooks_.after_paint) hooks_.after_paint(w, warm);
    }
    if (hooks_.before_picture) hooks_.before_picture(w);
    return render_document_to_image(*device_, *w.doc, *painter_, w.width, w.height, out, error, desc_.clear, [&](CanvasRenderer& r) {
        if (hooks_.upload) hooks_.upload(r, true);
    }, w.dpi, renderer_ ? renderer_->shared_textures() : nullptr);
}

}  // namespace jage::ui
