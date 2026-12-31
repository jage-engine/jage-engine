// The Android backend's translation tables: activity commands, keys, touches and the asset index (manual 04, "Android").
#include "android_translate.hpp"
#include "jage/core/saturate.hpp"
#include "jage/platform/backend.hpp"

#include <algorithm>
#include <cmath>

namespace jage::platform::android {
namespace {

Event window_event(EventType type, WindowId window) {
    Event e;
    e.type = type;
    e.window = window;
    return e;
}

Event resize_event(WindowId window, std::uint32_t width, std::uint32_t height, float scale) {
    Event e = window_event(EventType::WindowResize, window);
    e.width = width;
    e.height = height;
    e.dpi_scale = scale;
    return e;
}

std::string_view parent_of(std::string_view path) {
    const std::size_t slash = path.rfind('/');
    return slash == std::string_view::npos ? std::string_view() : path.substr(0, slash);
}

std::string_view name_of(std::string_view path) {
    const std::size_t slash = path.rfind('/');
    return slash == std::string_view::npos ? path : path.substr(slash + 1);
}

bool valid_relative(std::string_view path) {
    if (path.empty() || path.size() > AssetIndex::kMaxPath || path.front() == '/' || path.back() == '/') return false;
    if (path.find('\\') != std::string_view::npos || path.find('\0') != std::string_view::npos) return false;
    std::size_t start = 0;
    while (start <= path.size()) {
        const std::size_t end = std::min(path.find('/', start), path.size());
        const std::string_view part = path.substr(start, end - start);
        if (part.empty() || part == "." || part == "..") return false;
        start = end + 1;
    }
    return true;
}

bool sorted_contains(const std::vector<std::string>& list, std::string_view value) {
    const auto it = std::lower_bound(list.begin(), list.end(), value, [](const std::string& a, std::string_view b) { return std::string_view(a) < b; });
    return it != list.end() && *it == value;
}

bool is_pen_sample(const PointerSample& p, std::int32_t source) noexcept {
    if (p.tool_type == kToolTypeStylus || p.tool_type == kToolTypeEraser) return true;
    return p.tool_type == kToolTypeUnknown && (source & kSourceStylus) == kSourceStylus;
}

void compute_tilt(float tilt, float orientation, float& tx, float& ty) noexcept {
    constexpr float kHalfPi = 1.57079632679489661923f;
    const float t = std::isfinite(tilt) ? std::clamp(tilt, 0.0f, kHalfPi) : 0.0f;
    if (!(t > 0.0f)) {
        tx = 0.0f;
        ty = 0.0f;
        return;
    }
    const float o = std::isfinite(orientation) ? orientation : 0.0f;
    const float st = std::sin(t);
    const float ct = std::cos(t);
    // AOSP AXIS_ORIENTATION points along the stylus tip (0 = tip up / cap leans +y down, -pi/2 = tip left / cap leans +x right).
    const float vx = -st * std::sin(o);
    const float vy = st * std::cos(o);
    tx = std::clamp(std::atan2(vx, ct) / kHalfPi, -1.0f, 1.0f);
    ty = std::clamp(std::atan2(vy, ct) / kHalfPi, -1.0f, 1.0f);
    if (tx == 0.0f) tx = 0.0f;
    if (ty == 0.0f) ty = 0.0f;
}

}  // namespace

float dpi_scale_from_density(std::int32_t density) noexcept {
    if (density <= kDensityDefault || density >= kDensityAny) return 1.0f;
    return static_cast<float>(density) / static_cast<float>(kDensityMedium);
}

std::int64_t unwrap_tick32(std::int32_t tick_ns, std::int64_t now_ns) noexcept {
    const auto delta = static_cast<std::int32_t>(static_cast<std::uint32_t>(tick_ns) - static_cast<std::uint32_t>(now_ns));
    return now_ns + static_cast<std::int64_t>(delta);
}

std::int64_t unwrap_tick(long tick_ns, std::int64_t now_ns) noexcept {
    if constexpr (sizeof(long) < sizeof(std::int64_t)) return unwrap_tick32(static_cast<std::int32_t>(tick_ns), now_ns);
    else { (void)now_ns; return static_cast<std::int64_t>(tick_ns); }
}

std::int64_t period_ns_from_refresh_hz(float hz) noexcept {
    if (!std::isfinite(hz) || hz < 1.0f || hz > 1000.0f) return 0;
    return core::saturate_cast<std::int64_t>(std::round(1'000'000'000.0 / static_cast<double>(hz)));
}

void apply_command(Lifecycle& s, Command command, std::uint32_t width, std::uint32_t height, float scale, WindowId window, std::vector<Event>& out) {
    const bool was_visible = s.visible();
    const bool rescaled = scale > 0.0f && scale != s.scale;
    if (scale > 0.0f) s.scale = scale;
    switch (command) {
        case Command::InitWindow:
            s.surface = true;
            s.width = width;
            s.height = height;
            out.push_back(resize_event(window, width, height, s.scale));
            break;
        case Command::TermWindow:
            s.surface = false;  // the size stays: the game's screen is as large as before while nothing is drawn
            break;
        case Command::WindowResized: case Command::ContentRectChanged: case Command::ConfigChanged: case Command::WindowRedrawNeeded:
            if (rescaled) {
                Event d = window_event(EventType::WindowDpiChanged, window);
                d.dpi_scale = s.scale;
                out.push_back(d);
            }
            if (s.surface && width != 0 && height != 0 && (rescaled || width != s.width || height != s.height)) {
                s.width = width;
                s.height = height;
                out.push_back(resize_event(window, width, height, s.scale));
            }
            break;
        case Command::GainedFocus:
            if (!s.focused) { s.focused = true; out.push_back(window_event(EventType::WindowFocus, window)); }
            break;
        case Command::LostFocus:
            if (s.focused) { s.focused = false; out.push_back(window_event(EventType::WindowBlur, window)); }
            break;
        case Command::Start: s.started = true; break;
        case Command::Resume: s.resumed = true; break;
        case Command::Pause: s.resumed = false; break;
        case Command::Stop: case Command::Destroy:
            s.started = s.resumed = false;
            if (s.focused) { s.focused = false; out.push_back(window_event(EventType::WindowBlur, window)); }
            break;
        case Command::LowMemory: out.push_back(window_event(EventType::LowMemory, window)); break;
        case Command::InputChanged: case Command::SaveState: break;
    }
    if (was_visible && !s.visible()) out.push_back(window_event(EventType::WindowMinimize, window));
    if (!was_visible && s.visible()) out.push_back(window_event(EventType::WindowRestore, window));
    if (command == Command::Destroy && !s.destroyed) {
        s.destroyed = true;
        Event q = window_event(EventType::Quit, window);
        q.session_end = true;  // the system ends the activity; the game cannot refuse
        out.push_back(q);
    }
}

void apply_display(Lifecycle& s, std::int32_t width_points, std::int32_t height_points) noexcept {
    if (s.surface || width_points <= 0 || height_points <= 0) return;
    const auto pixels = [&](std::int32_t points) { return core::saturate_cast<std::uint32_t>(std::round(static_cast<float>(points) * s.scale)); };
    const std::uint32_t w = pixels(width_points), h = pixels(height_points);
    if (s.width != 0 && s.height != 0 && (s.width > s.height) == (w > h)) return;
    s.width = w;
    s.height = h;
}

bool initial_event(const Lifecycle& state, WindowId window, Event& out) {
    if (state.visible()) return false;
    out = window_event(EventType::WindowMinimize, window);
    return true;
}

void apply_activity_command(Activity& activity, Command command, std::uint32_t width, std::uint32_t height, float scale, WindowId window, std::vector<Event>& out) {
    apply_command(activity.life, command, width, height, scale, window, activity.running ? out : activity.held);
}

void begin_game(Activity& activity) {
    std::vector<Event> stale;
    (void)backend::drain_events(stale);
    for (const Event& e : activity.held) backend::queue_event(e);
    activity.held.clear();
    activity.running = true;
}

void ActivityTurns::arrive(const void* activity) {
    const std::lock_guard lock(mutex_);
    if (std::find(order_.begin(), order_.end(), activity) == order_.end()) order_.push_back(activity);
}

void ActivityTurns::leave(const void* activity) {
    const std::lock_guard lock(mutex_);
    order_.erase(std::remove(order_.begin(), order_.end(), activity), order_.end());
}

bool ActivityTurns::holds(const void* activity) const {
    const std::lock_guard lock(mutex_);
    return !order_.empty() && order_.front() == activity;
}

Key key_from_keycode(std::int32_t keycode) noexcept {
    switch (keycode) {
#define JAGE_ANDROID_KEY_CASE(name, code, key) case code: return Key::key;
        JAGE_ANDROID_KEYS(JAGE_ANDROID_KEY_CASE)
#undef JAGE_ANDROID_KEY_CASE
        default: return Key::Unknown;
    }
}

Modifiers modifiers_from_meta(std::int32_t meta) noexcept {
    Modifiers m;
    m.shift = (meta & kMetaShift) != 0;
    m.alt = (meta & kMetaAlt) != 0;
    m.control = (meta & kMetaCtrl) != 0;
    m.super = (meta & kMetaMeta) != 0;
    return m;
}

bool translate_key(const KeyInput& in, WindowId window, Event& out) noexcept {
    if (in.action != kKeyActionDown && in.action != kKeyActionUp) return false;
    if (in.keycode <= 0) return false;  // KEYCODE_UNKNOWN names no key
    out = Event{};
    out.type = in.action == kKeyActionDown ? EventType::KeyDown : EventType::KeyUp;
    out.window = window;
    out.key = key_from_keycode(in.keycode);
    out.native_key = static_cast<std::uint32_t>(in.keycode);
    out.repeat = in.action == kKeyActionDown && in.repeat > 0;
    out.back = in.keycode == kKeycodeBack;
    out.mods = modifiers_from_meta(in.meta);
    return true;
}

bool key_goes_on_to_the_system(std::int32_t keycode) noexcept {
    return keycode == kKeycodeVolumeUp || keycode == kKeycodeVolumeDown || keycode == kKeycodeVolumeMute;
}

bool translate_motion(const MotionInput& in, WindowId window, std::vector<Event>& out) {
    const bool touch = (in.source & kSourceTouchscreen) == kSourceTouchscreen || (in.source & kSourceStylus) == kSourceStylus;
    if (!touch) return false;
    const std::int32_t action = in.action & kMotionActionMask;
    const auto index = static_cast<std::size_t>((in.action & kMotionPointerIndexMask) >> kMotionPointerIndexShift);
    const float scale = in.scale > 0.0f ? in.scale : 1.0f;
    const auto push = [&](EventType type, const PointerSample& p) {
        Event e;
        e.type = type;
        e.window = window;
        e.touch = static_cast<std::uint32_t>(p.id);
        e.x = p.x / scale;
        e.y = p.y / scale;
        const bool pen = is_pen_sample(p, in.source);
        const bool contact = type == EventType::TouchBegan || type == EventType::TouchMoved;
        e.pointer_kind = pen ? PointerKind::Pen : PointerKind::Touch;
        e.pressure = contact ? (std::isfinite(p.pressure) ? std::clamp(p.pressure, 0.0f, 1.0f) : 1.0f) : 0.0f;
        const float major = std::isfinite(p.touch_major) && p.touch_major > 0.0f ? p.touch_major : 0.0f;
        const float minor = std::isfinite(p.touch_minor) && p.touch_minor > 0.0f ? p.touch_minor : 0.0f;
        e.radius = contact ? 0.5f * std::max(major, minor) / scale : 0.0f;
        if (pen) {
            e.eraser = p.tool_type == kToolTypeEraser;
            e.barrel = (in.button_state & (kButtonStylusPrimary | kButtonStylusSecondary)) != 0;
            compute_tilt(p.tilt, p.orientation, e.tilt_x, e.tilt_y);
        }
        out.push_back(e);
    };
    switch (action) {
        case kMotionDown: case kMotionPointerDown:
            if (index < in.pointers.size()) push(EventType::TouchBegan, in.pointers[index]);
            return true;
        case kMotionUp: case kMotionPointerUp:
            if (index < in.pointers.size()) push(EventType::TouchEnded, in.pointers[index]);
            return true;
        case kMotionMove: {
            const std::size_t count = in.pointers.size();
            if (in.history_count > 0 && count > 0 && in.history.size() >= in.history_count * count) {
                for (std::size_t h = 0; h < in.history_count; ++h)
                    for (std::size_t i = 0; i < count; ++i)
                        push(EventType::TouchMoved, in.history[h * count + i]);
            }
            for (const PointerSample& p : in.pointers) push(EventType::TouchMoved, p);
            return true;
        }
        case kMotionCancel:
            for (const PointerSample& p : in.pointers) push(EventType::TouchCancelled, p);
            return true;
        case kMotionHoverEnter: case kMotionHoverMove: {
            bool any = false;
            for (const PointerSample& p : in.pointers) {
                if (!is_pen_sample(p, in.source)) continue;
                push(EventType::PenHover, p);
                any = true;
            }
            return any;
        }
        case kMotionHoverExit: {
            bool any = false;
            for (const PointerSample& p : in.pointers) {
                if (!is_pen_sample(p, in.source)) continue;
                push(EventType::PenLeave, p);
                any = true;
            }
            return any;
        }
        default: return false;
    }
}

bool AssetIndex::parse(std::string_view text, std::string& error) {
    files_.clear();
    directories_.clear();
    std::size_t start = 0;
    while (start < text.size()) {
        std::size_t end = text.find('\n', start);
        if (end == std::string_view::npos) end = text.size();
        std::string_view line = text.substr(start, end - start);
        start = end + 1;
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        if (line.empty()) continue;
        if (!valid_relative(line)) { error = "asset index: not a relative path below assets/: '" + std::string(line.substr(0, 64)) + "'"; return false; }
        if (files_.size() == kMaxEntries) { error = "asset index: more than " + std::to_string(kMaxEntries) + " entries"; return false; }
        files_.emplace_back(line);
    }
    std::sort(files_.begin(), files_.end());
    files_.erase(std::unique(files_.begin(), files_.end()), files_.end());
    for (const std::string& f : files_)
        for (std::string_view p = parent_of(f); !p.empty(); p = parent_of(p)) directories_.emplace_back(p);
    std::sort(directories_.begin(), directories_.end());
    directories_.erase(std::unique(directories_.begin(), directories_.end()), directories_.end());
    for (const std::string& d : directories_)
        if (sorted_contains(files_, d)) { error = "asset index: '" + d + "' is a file and a directory"; files_.clear(); directories_.clear(); return false; }
    return true;
}

bool AssetIndex::has_file(std::string_view relative) const { return sorted_contains(files_, relative); }

bool AssetIndex::has_directory(std::string_view relative) const { return relative.empty() || sorted_contains(directories_, relative); }

bool AssetIndex::list(std::string_view relative, std::vector<FileInfo>& out) const {
    out.clear();
    if (!has_directory(relative)) return false;
    const auto add = [&](const std::vector<std::string>& from, bool directory) {
        for (const std::string& path : from) {
            if (parent_of(path) != relative) continue;
            FileInfo info;
            info.name = std::string(name_of(path));
            info.directory = directory;
            out.push_back(std::move(info));
        }
    };
    add(directories_, true);
    add(files_, false);
    std::sort(out.begin(), out.end(), [](const FileInfo& a, const FileInfo& b) { return a.name < b.name; });
    return true;
}

std::vector<std::string> command_line(std::span<const std::string> intent_arguments, bool debuggable, bool development_key) {
    std::vector<std::string> out{"jage"};
    const bool accepted = debuggable || development_key;
    for (std::size_t i = 0; accepted && i < intent_arguments.size() && i < kMaxIntentArguments; ++i) {
        const std::string& word = intent_arguments[i];
        std::string& kept = out.emplace_back();
        kept.reserve(word.size());
        for (std::size_t k = 0; k < word.size(); ++k)
            if (word[k] != '\\' || k + 1 >= word.size() || word[k + 1] != ',') kept.push_back(word[k]);
    }
    return out;
}

SafeArea safe_area_from_insets(const std::int32_t (&pixels)[4], const Lifecycle& state) noexcept {
    const float scale = state.scale > 0.0f ? state.scale : 1.0f;
    const float width = static_cast<float>(state.width) / scale, height = static_cast<float>(state.height) / scale;
    const auto inset = [scale](std::int32_t px, float room) { return std::clamp(static_cast<float>(px) / scale, 0.0f, std::max(0.0f, room)); };
    SafeArea a;
    a.left = inset(pixels[0], width);
    a.right = inset(pixels[2], width - a.left);
    a.top = inset(pixels[1], height);
    a.bottom = inset(pixels[3], height - a.top);
    return a;
}

ScreenOrientation orientation_from_rotation(std::int32_t rotation, bool display_wide) noexcept {
    if (rotation < 0 || rotation > 3) return ScreenOrientation::Unknown;
    const bool natural_wide = display_wide == (rotation % 2 == 0);
    // A display wide at rotation 0 has its portrait at rotation 3, as the window manager's default rotation table says.
    switch ((rotation + (natural_wide ? 1 : 0)) % 4) {
        case 0: return ScreenOrientation::Portrait;
        case 1: return ScreenOrientation::LandscapeRight;
        case 2: return ScreenOrientation::PortraitUpsideDown;
        default: return ScreenOrientation::LandscapeLeft;
    }
}

void apply_shell_view(const ShellView& view, const Lifecycle& state, WindowState& out) noexcept {
    out.safe_area = safe_area_from_insets(view.insets, state);
    out.orientation = orientation_from_rotation(view.rotation, view.display_wide);
}

}  // namespace jage::platform::android
