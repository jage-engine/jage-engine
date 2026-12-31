// The iOS input tables as plain functions: compiled on every platform, so platform.ios runs them on the host (manual 04, "iOS").
#include "ios_translate.hpp"

#include <algorithm>
#include <array>
#include <utility>
#include <cmath>

namespace jage::platform::ios {
namespace {

Event pointer_event(EventType type, WindowId window, float x, float y) {
    Event e;
    e.type = type;
    e.window = window;
    e.x = x;
    e.y = y;
    return e;
}

void compute_tilt(float altitude, float azimuth, float& tx, float& ty) noexcept {
    const float alt = std::isfinite(altitude) ? std::clamp(altitude, 0.0f, kHalfPi) : kHalfPi;
    const float az = std::isfinite(azimuth) ? azimuth : 0.0f;
    const float ca = std::cos(alt);
    const float sa = std::sin(alt);
    const float vx = ca * std::cos(az);
    const float vy = ca * std::sin(az);
    tx = std::clamp(std::atan2(vx, sa) / kHalfPi, -1.0f, 1.0f);
    ty = std::clamp(std::atan2(vy, sa) / kHalfPi, -1.0f, 1.0f);
    if (tx == 0.0f) tx = 0.0f;
    if (ty == 0.0f) ty = 0.0f;
}

}  // namespace

MouseButton button_from_bit(std::uint32_t bit) noexcept {
    constexpr MouseButton kButtons[kMouseButtonBits] = {MouseButton::Left, MouseButton::Right, MouseButton::Middle, MouseButton::Button4, MouseButton::Button5};
    return bit < kMouseButtonBits ? kButtons[bit] : MouseButton::Left;
}

float pressure_from_force(float force, float maximum_force) noexcept {
    if (!(maximum_force > 0.0f)) return 1.0f;
    return std::clamp(force / maximum_force, 0.0f, 1.0f);
}

TouchTranslator::Slot* TouchTranslator::find(std::uintptr_t touch) noexcept {
    for (Slot& s : slots_)
        if (s.used && s.touch == touch) return &s;
    return nullptr;
}

// The lowest id no finger down holds, as Android's pointer ids: a lifted finger's id is free for the next.
TouchTranslator::Slot* TouchTranslator::begin(std::uintptr_t touch) noexcept {
    if (Slot* known = find(touch)) return known;
    for (std::uint32_t id = 0; id < kCapacity; ++id) {
        const bool taken = std::any_of(slots_.begin(), slots_.end(), [&](const Slot& s) { return s.used && !s.mouse && s.id == id; });
        if (taken) continue;
        for (Slot& s : slots_) {
            if (s.used) continue;
            s = Slot{touch, id, true, false, 0};
            return &s;
        }
    }
    return nullptr;
}

void TouchTranslator::translate(const TouchSample& in, WindowId window, std::vector<Event>& out) {
    if (in.type == kTouchIndirectPointer) {
        Slot* s = in.phase == kPhaseBegan ? begin(in.touch) : find(in.touch);
        if (s == nullptr) return;
        const std::uint32_t known = (1u << kMouseButtonBits) - 1;
        std::uint32_t now = s->buttons;
        if (in.phase == kPhaseBegan) {
            s->mouse = true;
            now = (in.buttons & known) != 0 ? in.buttons & known : kButtonPrimary;  // a click without a mask is the primary button
        } else if (in.phase == kPhaseEnded || in.phase == kPhaseCancelled) {
            now = 0;
        } else if ((in.buttons & known) != 0) {
            now = in.buttons & known;  // a mask of 0 while the touch lasts says nothing: the buttons stay
        }
        if (in.phase != kPhaseStationary) {
            Event mv = pointer_event(EventType::MouseMove, window, in.x, in.y);
            mv.pointer_kind = PointerKind::Mouse;
            mv.pressure = now != 0 ? 1.0f : 0.0f;
            out.push_back(mv);
        }
        for (std::uint32_t bit = 0; bit < kMouseButtonBits; ++bit) {
            const bool was = (s->buttons & (1u << bit)) != 0, is = (now & (1u << bit)) != 0;
            if (was == is) continue;
            Event e = pointer_event(is ? EventType::MouseDown : EventType::MouseUp, window, in.x, in.y);
            e.button = button_from_bit(bit);
            e.pointer_kind = PointerKind::Mouse;
            e.pressure = is ? 1.0f : 0.0f;
            out.push_back(e);
        }
        s->buttons = now;
        if (now == 0) *s = Slot{};
        return;
    }
    const bool pen = in.type == kTouchPencil;
    if (in.phase == kPhaseRegionEntered || in.phase == kPhaseRegionMoved || in.phase == kPhaseRegionExited) {
        if (!pen || pen_in_contact()) return;
        Event e = pointer_event(in.phase == kPhaseRegionExited ? EventType::PenLeave : EventType::PenHover, window, in.x, in.y);
        if (Slot* s = find(in.touch)) e.touch = s->id;
        e.pointer_kind = PointerKind::Pen;
        e.pressure = 0.0f;
        e.radius = 0.0f;
        e.eraser = in.eraser;
        compute_tilt(in.altitude, in.azimuth, e.tilt_x, e.tilt_y);
        out.push_back(e);
        return;
    }
    EventType type = EventType::None;
    switch (in.phase) {
        case kPhaseBegan: type = EventType::TouchBegan; break;
        case kPhaseMoved: type = EventType::TouchMoved; break;
        case kPhaseEnded: type = EventType::TouchEnded; break;
        case kPhaseCancelled: type = EventType::TouchCancelled; break;
        default: return;  // stationary: the input core keeps the finger where it was
    }
    Slot* s = type == EventType::TouchBegan ? begin(in.touch) : find(in.touch);
    if (s == nullptr || s->mouse) return;
    if (type == EventType::TouchBegan) s->pen = pen;
    const bool terminal = type == EventType::TouchEnded || type == EventType::TouchCancelled;
    Event e = pointer_event(type, window, in.x, in.y);
    e.touch = s->id;
    e.pointer_kind = pen ? PointerKind::Pen : PointerKind::Touch;
    e.pressure = terminal ? 0.0f : pressure_from_force(in.force, in.maximum_force);
    e.radius = !terminal && std::isfinite(in.major_radius) && in.major_radius > 0.0f ? in.major_radius : 0.0f;
    e.indirect = in.type == kTouchIndirect;
    if (pen) {
        e.eraser = in.eraser;
        compute_tilt(in.altitude, in.azimuth, e.tilt_x, e.tilt_y);
    }
    out.push_back(e);
    if (terminal) *s = Slot{};
}

void TouchTranslator::hover(std::int32_t phase, float x, float y, WindowId window, std::vector<Event>& out) const {
    const auto mouse_ev = [&](EventType t) {
        Event e = pointer_event(t, window, x, y);
        e.pointer_kind = PointerKind::Mouse;
        e.pressure = 0.0f;
        return e;
    };
    if (phase == kPhaseBegan) out.push_back(mouse_ev(EventType::MouseEnter));
    if (phase == kPhaseBegan || phase == kPhaseMoved) out.push_back(mouse_ev(EventType::MouseMove));
    if (phase == kPhaseEnded || phase == kPhaseCancelled) out.push_back(mouse_ev(EventType::MouseLeave));
}

// Points of a precise scroll, scaled as the macOS backend scales a trackpad's scrollingDelta.
void TouchTranslator::scroll(float dx, float dy, WindowId window, std::vector<Event>& out) {
    if (dx == 0.0f && dy == 0.0f) return;
    Event e = pointer_event(EventType::MouseScroll, window, dx * 0.1f, dy * 0.1f);
    e.pointer_kind = PointerKind::Mouse;
    e.pressure = 0.0f;
    out.push_back(e);
}

std::size_t TouchTranslator::held() const noexcept {
    return static_cast<std::size_t>(std::count_if(slots_.begin(), slots_.end(), [](const Slot& s) { return s.used; }));
}

bool TouchTranslator::pen_in_contact() const noexcept {
    return std::any_of(slots_.begin(), slots_.end(), [](const Slot& s) { return s.used && s.pen; });
}

void TouchTranslator::forget() noexcept { slots_.fill(Slot{}); }

Key key_from_usage(std::uint32_t usage) noexcept {
    switch (usage) {
#define JAGE_IOS_KEY_CASE(name, code, key) case code: return Key::key;
        JAGE_IOS_KEYS(JAGE_IOS_KEY_CASE)
#undef JAGE_IOS_KEY_CASE
        default: return Key::Unknown;
    }
}

Modifiers modifiers_from_flags(std::uint32_t flags) noexcept {
    Modifiers m;
    m.shift = (flags & kModShift) != 0;
    m.control = (flags & kModControl) != 0;
    m.alt = (flags & kModAlternate) != 0;
    m.super = (flags & kModCommand) != 0;
    return m;
}

bool translate_press(bool down, std::uint32_t usage, std::uint32_t flags, WindowId window, Event& out) noexcept {
    if (usage == 0) return false;
    out = Event{};
    out.type = down ? EventType::KeyDown : EventType::KeyUp;
    out.window = window;
    out.key = key_from_usage(usage);
    out.native_key = usage;
    out.mods = modifiers_from_flags(flags);
    return true;
}

ScreenOrientation orientation_from_interface(std::int32_t interface_orientation) noexcept {
    switch (interface_orientation) {
        case kInterfacePortrait: return ScreenOrientation::Portrait;
        case kInterfacePortraitUpsideDown: return ScreenOrientation::PortraitUpsideDown;
        case kInterfaceLandscapeLeft: return ScreenOrientation::LandscapeLeft;
        case kInterfaceLandscapeRight: return ScreenOrientation::LandscapeRight;
        default: return ScreenOrientation::Unknown;
    }
}

std::uint32_t orientation_mask(std::span<const std::string_view> names) noexcept {
    std::uint32_t mask = 0;
    for (const std::string_view n : names) {
        if (n == "UIInterfaceOrientationPortrait") mask |= kMaskPortrait;
        else if (n == "UIInterfaceOrientationPortraitUpsideDown") mask |= kMaskPortraitUpsideDown;
        else if (n == "UIInterfaceOrientationLandscapeLeft") mask |= kMaskLandscapeLeft;
        else if (n == "UIInterfaceOrientationLandscapeRight") mask |= kMaskLandscapeRight;
    }
    return mask != 0 ? mask : kMaskLandscapeLeft | kMaskLandscapeRight;
}

bool needs_geometry_request(std::int32_t interface_orientation, std::uint32_t mask) noexcept {
    if ((mask & kMaskAll) == kMaskAll) return false;
    if (interface_orientation < kInterfacePortrait || interface_orientation > kInterfaceLandscapeLeft) return true;
    return (mask & (1u << interface_orientation)) == 0;
}

std::string mask_names(std::uint32_t mask) {
    static constexpr std::array<std::pair<std::uint32_t, std::string_view>, 4> kNames{{
        {kMaskPortrait, "portrait"}, {kMaskPortraitUpsideDown, "portrait upside down"}, {kMaskLandscapeLeft, "landscape left"}, {kMaskLandscapeRight, "landscape right"}}};
    std::string out;
    for (const auto& [bit, name] : kNames) {
        if ((mask & bit) == 0) continue;
        if (!out.empty()) out += ", ";
        out += name;
    }
    return out.empty() ? std::string("none") : out;
}

namespace {
std::string_view interface_name(std::int32_t interface_orientation) noexcept {
    switch (interface_orientation) {
        case kInterfacePortrait: return "portrait";
        case kInterfacePortraitUpsideDown: return "portrait upside down";
        case kInterfaceLandscapeLeft: return "landscape left";
        case kInterfaceLandscapeRight: return "landscape right";
        default: return "an unknown orientation";
    }
}
}  // namespace

std::string geometry_request_line(std::uint32_t mask, std::int32_t interface_orientation, std::string_view when) {
    return "scene shows " + std::string(interface_name(interface_orientation)) + " " + std::string(when) + ": asked it for the game's orientations " + mask_names(mask);
}

std::string geometry_refused_line(std::uint32_t mask, std::string_view error) {
    return "the scene refused the game's orientations " + mask_names(mask) + ": " + std::string(error) +
           "; the game's view and system controllers take the scene's orientation";
}

std::string geometry_answer_line(std::int32_t interface_orientation, std::uint32_t mask, bool locked) {
    const bool listed = !needs_geometry_request(interface_orientation, mask);
    return "scene orientation " + std::string(interface_name(interface_orientation)) + (listed ? ", one the game lists" : ", one the game does not list") +
           (locked ? ", locked" : ", not locked");
}

SafeArea safe_area_in_view(float top, float left, float bottom, float right, float width, float height) noexcept {
    const auto inset = [](float v, float room) { return std::clamp(v, 0.0f, std::max(0.0f, room)); };
    SafeArea a;
    a.left = inset(left, width);
    a.right = inset(right, width - a.left);
    a.top = inset(top, height);
    a.bottom = inset(bottom, height - a.top);
    return a;
}

}  // namespace jage::platform::ios
