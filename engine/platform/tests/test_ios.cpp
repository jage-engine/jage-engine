// The iOS backend's lifecycle and input tables on recorded UIKit calls, run on every host (manual 04, "iOS").
#include <algorithm>
#include <array>
#include <cmath>
#include <string_view>
#include <utility>
#include <vector>

#include "ios_lifecycle.hpp"
#include "ios_translate.hpp"
#include "jage/platform/backend.hpp"
#include "jage/platform/window.hpp"
#include "jage/test/test.hpp"

namespace p = jage::platform;
namespace i = jage::platform::ios;

namespace {

constexpr p::WindowId kWin = 1;
using T = p::EventType;
using C = i::SceneCall;

std::vector<T> run(i::Lifecycle& life, std::initializer_list<C> calls, std::vector<p::Event>* all = nullptr) {
    std::vector<p::Event> events;
    for (const C c : calls) i::apply_scene_call(life, c, 0, 0, 0.0f, kWin, events);
    std::vector<T> types;
    for (const p::Event& e : events) { types.push_back(e.type); JAGE_CHECK(e.window == kWin); }
    if (all != nullptr) *all = events;
    return types;
}

}  // namespace

JAGE_TEST(ios, the_scene_lifecycle_reaches_the_window_as_a_desktop_window_going_away_and_coming_back) {
    i::Lifecycle life;
    std::vector<p::Event> events;
    // a launch: the scene connects with its view, comes to the foreground and becomes active
    i::apply_scene_call(life, C::Connect, 2360, 1640, 2.0f, kWin, events);
    JAGE_CHECK(events.size() == 1 && events[0].type == T::WindowResize && events[0].width == 2360 && events[0].height == 1640 && events[0].dpi_scale == 2.0f);
    JAGE_CHECK(life.connected && life.suspended() && life.gpu_held());
    events.clear();
    i::initial_events(life, kWin, events);  // a window the engine thread makes before the scene is in front
    JAGE_CHECK(events.size() == 3 && events[0].type == T::WindowResize && events[1].type == T::WindowMinimize && events[2].type == T::WindowBlur);
    JAGE_CHECK((run(life, {C::WillEnterForeground, C::DidBecomeActive}) == std::vector<T>{T::WindowRestore, T::WindowFocus}));
    JAGE_CHECK(!life.suspended() && !life.gpu_held());
    events.clear();
    i::initial_events(life, kWin, events);
    JAGE_CHECK(events.size() == 1 && events[0].type == T::WindowResize);
    // the control centre over the app: inactive, still on screen, so the GPU may draw
    JAGE_CHECK((run(life, {C::WillResignActive}) == std::vector<T>{T::WindowBlur}));
    JAGE_CHECK(life.suspended() && !life.gpu_held());
    JAGE_CHECK((run(life, {C::DidBecomeActive}) == std::vector<T>{T::WindowFocus}));
    // the home gesture: inactive, then the background, where no GPU work may run; back from the app switcher
    JAGE_CHECK((run(life, {C::WillResignActive, C::DidEnterBackground}) == std::vector<T>{T::WindowBlur, T::WindowMinimize}));
    JAGE_CHECK(life.suspended() && life.gpu_held());
    JAGE_CHECK((run(life, {C::WillEnterForeground, C::DidBecomeActive}) == std::vector<T>{T::WindowRestore, T::WindowFocus}));
    JAGE_CHECK(!life.gpu_held());
    // a rotation: one resize at the same scale; a move to a screen of another scale (a Mac window): the scale, then the size
    events.clear();
    i::apply_scene_call(life, C::Layout, 1640, 2360, 2.0f, kWin, events);
    JAGE_CHECK(events.size() == 1 && events[0].type == T::WindowResize && events[0].width == 1640 && events[0].height == 2360);
    events.clear();
    i::apply_scene_call(life, C::Layout, 1640, 2360, 2.0f, kWin, events);
    JAGE_CHECK(events.empty());
    i::apply_scene_call(life, C::Layout, 820, 1180, 1.0f, kWin, events);
    JAGE_CHECK(events.size() == 2 && events[0].type == T::WindowDpiChanged && events[0].dpi_scale == 1.0f && events[1].type == T::WindowResize && events[1].width == 820);
    JAGE_CHECK(run(life, {C::MemoryWarning}) == std::vector<T>{T::LowMemory});
    // the end: the background first, then a quit the game cannot refuse, once
    JAGE_CHECK((run(life, {C::Disconnect}, &events) == std::vector<T>{T::WindowBlur, T::WindowMinimize, T::Quit}));
    JAGE_CHECK(events.back().session_end && life.ended && !life.gpu_held() && !life.gpu_refused());  // ended in front: the quit renders as it likes
    JAGE_CHECK(run(life, {C::Disconnect, C::DidBecomeActive}).empty());
    // the end in the background (a terminate after the home gesture): no hold, GPU work refused, the quit still comes
    i::Lifecycle away;
    i::apply_scene_call(away, C::Connect, 2360, 1640, 2.0f, kWin, events);
    (void)run(away, {C::WillEnterForeground, C::DidBecomeActive, C::WillResignActive, C::DidEnterBackground});
    JAGE_CHECK(away.gpu_held() && !away.gpu_refused());
    JAGE_CHECK((run(away, {C::Disconnect}) == std::vector<T>{T::Quit}));
    JAGE_CHECK(!away.gpu_held() && away.gpu_refused());
}

// Acceptance: the idle timer, set as the scene delegate sets it, is off while the game keeps the screen on and the scene is in the foreground.
JAGE_TEST(ios, the_idle_timer_follows_keep_screen_on_while_the_scene_is_in_the_foreground) {
    i::Lifecycle life;
    bool keep = false, timer_off = false;
    const auto call = [&](C c) {
        std::vector<p::Event> events;
        i::apply_scene_call(life, c, 0, 0, 0.0f, kWin, events);
        if (i::reapplies_idle_timer(c)) timer_off = i::idle_timer_disabled(keep, life);
        return timer_off;
    };
    const auto request = [&](bool on) {
        keep = on;
        timer_off = i::idle_timer_disabled(keep, life);
        return timer_off;
    };
    std::vector<p::Event> events;
    i::apply_scene_call(life, C::Connect, 2360, 1640, 2.0f, kWin, events);
    JAGE_CHECK(!request(true));  // the player asks before the scene is in front: nothing held
    JAGE_CHECK(call(C::WillEnterForeground));
    JAGE_CHECK(call(C::DidBecomeActive));
    JAGE_CHECK(call(C::WillResignActive));  // a system alert or the control centre over the game: still held
    JAGE_CHECK(call(C::DidBecomeActive));
    JAGE_CHECK(!request(false) && request(true));
    JAGE_CHECK(call(C::WillResignActive) && !call(C::DidEnterBackground));  // the home gesture: the system's timeout applies
    JAGE_CHECK(!call(C::Layout) && !call(C::MemoryWarning));
    JAGE_CHECK(call(C::DidBecomeActive));  // back from the background without a foreground call
    JAGE_CHECK(call(C::WillResignActive) && !call(C::DidEnterBackground) && call(C::WillEnterForeground));
    JAGE_CHECK(!call(C::Disconnect));
    JAGE_CHECK(!request(true));
    // the delegate sets the timer after exactly these calls
    for (const C c : {C::Connect, C::Layout, C::MemoryWarning}) JAGE_CHECK(!i::reapplies_idle_timer(c));
    for (const C c : {C::WillEnterForeground, C::DidBecomeActive, C::WillResignActive, C::DidEnterBackground, C::Disconnect}) JAGE_CHECK(i::reapplies_idle_timer(c));
}

// Acceptance: drawable = points x display scale x drawable scale, rounded; the points stay; a scale outside 0.25 to 1 counts as 1.
JAGE_TEST(ios, the_drawable_scale_shrinks_the_drawable_and_keeps_the_points) {
    const auto at = [](double w, double h, double display, float share, std::uint32_t pw, std::uint32_t ph, float scale) {
        const i::DrawableSize d = i::drawable_size(w, h, display, share);
        JAGE_CHECK(d.width == pw && d.height == ph && d.scale == scale);
        JAGE_CHECK(std::lround(d.width / static_cast<double>(d.scale)) == std::lround(w) && std::lround(d.height / static_cast<double>(d.scale)) == std::lround(h));
    };
    // the 11-inch iPad Air in landscape: 1180 x 820 points at 2 pixels per point
    at(1180, 820, 2.0, 1.0f, 2360, 1640, 2.0f);
    at(1180, 820, 2.0, 0.75f, 1770, 1230, 1.5f);
    at(1180, 820, 2.0, 0.6f, 1416, 984, static_cast<float>(2.0 * static_cast<double>(0.6f)));
    at(1180, 820, 2.0, 0.5f, 1180, 820, 1.0f);
    at(1180, 820, 2.0, 0.25f, 590, 410, 0.5f);
    // the 13-inch iPad Air in landscape: 1366 x 1024 points at 2 pixels per point
    at(1366, 1024, 2.0, 1.0f, 2732, 2048, 2.0f);
    at(1366, 1024, 2.0, 0.75f, 2049, 1536, 1.5f);
    at(1366, 1024, 2.0, 0.6f, 1639, 1229, static_cast<float>(2.0 * static_cast<double>(0.6f)));
    at(1366, 1024, 2.0, 0.5f, 1366, 1024, 1.0f);
    // half a pixel rounds away from zero; a Mac window at 1 point per pixel and the low DPI switch
    at(1179, 821, 2.0, 0.75f, 1769, 1232, 1.5f);
    at(640, 360, 1.0, 0.5f, 320, 180, 0.5f);
    // out of range or not a number: the display's own scale; no display scale: 1
    for (const float wrong : {0.2f, 1.5f, 0.0f, -1.0f, std::nanf("")}) at(1180, 820, 2.0, wrong, 2360, 1640, 2.0f);
    at(1180, 820, 0.0, 0.5f, 590, 410, 0.5f);
    JAGE_CHECK(i::drawable_size(0, 0, 2.0, 0.5f).width == 0);
    // the lifecycle takes the reduced drawable like any layout: one resize at the new scale
    i::Lifecycle life;
    std::vector<p::Event> events;
    i::apply_scene_call(life, C::Connect, 2732, 2048, 2.0f, kWin, events);
    events.clear();
    const i::DrawableSize d = i::drawable_size(1366, 1024, 2.0, 0.6f);
    i::apply_scene_call(life, C::Layout, d.width, d.height, d.scale, kWin, events);
    JAGE_CHECK(events.size() == 2 && events[0].type == T::WindowDpiChanged && events[0].dpi_scale == d.scale && events[1].type == T::WindowResize && events[1].width == 1639 && events[1].height == 1229);
    // a touch at that scale arrives in the view's points, as at the display's own scale
    i::TouchTranslator touches;
    i::TouchSample corner;
    corner.touch = 0x1000;
    corner.phase = i::kPhaseBegan;
    corner.type = i::kTouchDirect;
    corner.x = 1365.5f;
    corner.y = 1023.25f;
    events.clear();
    touches.translate(corner, kWin, events);
    JAGE_CHECK(events.size() == 1 && events[0].type == T::TouchBegan && events[0].x == 1365.5f && events[0].y == 1023.25f);
    JAGE_CHECK(p::valid_drawable_scale(0.25f) && p::valid_drawable_scale(1.0f) && !p::valid_drawable_scale(0.249f) && !p::valid_drawable_scale(1.001f));
}

namespace {

i::TouchSample sample(std::uintptr_t touch, std::int32_t phase, float x, float y, std::int32_t type = i::kTouchDirect) {
    i::TouchSample t;
    t.touch = touch;
    t.phase = phase;
    t.type = type;
    t.x = x;
    t.y = y;
    return t;
}

}  // namespace

// Acceptance: every finger keeps one id from its begin to its end, positions stay in points, a lifted finger's id is reused.
JAGE_TEST(ios, touches_keep_their_finger_ids_points_and_pressure_and_reach_the_input_core) {
    std::vector<p::Event> out;
    (void)p::poll_events(out);
    i::TouchTranslator t;
    std::vector<p::Event> events;
    i::TouchSample first = sample(0x1000, i::kPhaseBegan, 100.5f, 200.25f);
    first.force = 2.0f;
    first.maximum_force = 6.6666665f;
    t.translate(first, kWin, events);
    t.translate(sample(0x2000, i::kPhaseBegan, 600.0f, 300.0f), kWin, events);
    t.translate(sample(0x1000, i::kPhaseStationary, 100.5f, 200.25f), kWin, events);  // a stationary finger raises nothing
    t.translate(sample(0x2000, i::kPhaseMoved, 610.0f, 305.0f), kWin, events);
    JAGE_CHECK(events.size() == 3 && t.held() == 2);
    JAGE_CHECK(events[0].type == T::TouchBegan && events[0].touch == 0 && events[0].x == 100.5f && events[0].y == 200.25f && std::abs(events[0].pressure - 0.3f) < 1e-6f);
    JAGE_CHECK(events[1].type == T::TouchBegan && events[1].touch == 1 && events[1].pressure == 1.0f);  // no force sensing: 1 as a desktop touch
    JAGE_CHECK(events[2].type == T::TouchMoved && events[2].touch == 1 && events[2].x == 610.0f);
    for (const p::Event& e : events) { JAGE_CHECK(e.window == kWin && !e.indirect); p::backend::queue_event(e); }
    (void)p::poll_events(out);
    JAGE_CHECK(p::touches().size() == 2 && p::touches()[0].id == 0 && p::touches()[1].x == 610.0f);
    // the first finger lifts; a new finger takes the free id 0, the pencil is a touch with its force; a cancel ends the rest
    events.clear();
    t.translate(sample(0x1000, i::kPhaseEnded, 101.0f, 201.0f), kWin, events);
    t.translate(sample(0x3000, i::kPhaseBegan, 50.0f, 60.0f), kWin, events);
    i::TouchSample pencil = sample(0x4000, i::kPhaseBegan, 70.0f, 80.0f, i::kTouchPencil);
    pencil.force = 9.0f;
    pencil.maximum_force = 4.0f;
    t.translate(pencil, kWin, events);
    t.translate(sample(0x5000, i::kPhaseMoved, 1.0f, 1.0f), kWin, events);  // a touch never begun is dropped
    JAGE_CHECK(events.size() == 3 && events[0].type == T::TouchEnded && events[0].touch == 0 && events[1].type == T::TouchBegan && events[1].touch == 0);
    JAGE_CHECK(events[2].type == T::TouchBegan && events[2].touch == 2 && events[2].pressure == 1.0f);  // force over the maximum is clamped
    for (const p::Event& e : events) p::backend::queue_event(e);
    (void)p::poll_events(out);
    JAGE_CHECK(p::touches().size() == 3);
    events.clear();
    for (const std::uintptr_t touch : {std::uintptr_t{0x2000}, std::uintptr_t{0x3000}, std::uintptr_t{0x4000}}) t.translate(sample(touch, i::kPhaseCancelled, 0.0f, 0.0f), kWin, events);
    JAGE_CHECK(events.size() == 3 && std::all_of(events.begin(), events.end(), [](const p::Event& e) { return e.type == T::TouchCancelled; }) && t.held() == 0);
    for (const p::Event& e : events) p::backend::queue_event(e);
    (void)p::poll_events(out);
    JAGE_CHECK(p::touches().empty());
    // more fingers than the table holds: the ones past it are dropped, and every id stays unique
    events.clear();
    for (std::uintptr_t k = 1; k <= i::TouchTranslator::kCapacity + 3; ++k) t.translate(sample(k, i::kPhaseBegan, 0.0f, 0.0f), kWin, events);
    JAGE_CHECK(events.size() == i::TouchTranslator::kCapacity && events.back().touch == i::TouchTranslator::kCapacity - 1);
    t.forget();
    JAGE_CHECK(t.held() == 0);
}

// Acceptance: a mouse or trackpad on an iPad and the mouse in Mac Catalyst arrive as the mouse, with buttons, hover and scroll.
JAGE_TEST(ios, an_indirect_pointer_arrives_as_the_mouse_with_its_button_hover_and_scroll) {
    i::TouchTranslator t;
    std::vector<p::Event> events;
    i::TouchSample right = sample(0x10, i::kPhaseBegan, 30.0f, 40.0f, i::kTouchIndirectPointer);
    right.buttons = i::kButtonSecondary;
    t.translate(right, kWin, events);
    t.translate(sample(0x10, i::kPhaseMoved, 35.0f, 45.0f, i::kTouchIndirectPointer), kWin, events);
    t.translate(sample(0x10, i::kPhaseEnded, 36.0f, 46.0f, i::kTouchIndirectPointer), kWin, events);
    JAGE_CHECK(events.size() == 5 && events[0].type == T::MouseMove && events[0].x == 30.0f && events[1].type == T::MouseDown && events[1].button == p::MouseButton::Right);
    JAGE_CHECK(events[2].type == T::MouseMove && events[2].y == 45.0f && events[3].type == T::MouseMove && events[4].type == T::MouseUp && events[4].button == p::MouseButton::Right && events[4].x == 36.0f);
    JAGE_CHECK(i::button_from_bit(2) == p::MouseButton::Middle && i::button_from_bit(4) == p::MouseButton::Button5);
    // a click's touch takes no finger id: the next finger is still finger 0
    events.clear();
    t.translate(sample(0x11, i::kPhaseBegan, 1.0f, 1.0f, i::kTouchIndirectPointer), kWin, events);
    t.translate(sample(0x12, i::kPhaseBegan, 2.0f, 2.0f), kWin, events);
    JAGE_CHECK(events.size() == 3 && events[1].button == p::MouseButton::Left && events[2].type == T::TouchBegan && events[2].touch == 0);
    t.translate(sample(0x11, i::kPhaseEnded, 1.0f, 1.0f, i::kTouchIndirectPointer), kWin, events);
    events.clear();
    t.hover(i::kPhaseBegan, 5.0f, 6.0f, kWin, events);
    t.hover(i::kPhaseMoved, 7.0f, 8.0f, kWin, events);
    t.hover(i::kPhaseEnded, 7.0f, 8.0f, kWin, events);
    i::TouchTranslator::scroll(0.0f, 0.0f, kWin, events);
    i::TouchTranslator::scroll(-20.0f, 35.0f, kWin, events);
    JAGE_CHECK(events.size() == 5 && events[0].type == T::MouseEnter && events[1].type == T::MouseMove && events[1].x == 5.0f && events[2].type == T::MouseMove && events[2].y == 8.0f);
    JAGE_CHECK(events[3].type == T::MouseLeave && events[4].type == T::MouseScroll && events[4].x == -2.0f && events[4].y == 3.5f);
    // a trackpad finger that is no pointer (UITouchTypeIndirect) is an indirect touch, as on macOS
    events.clear();
    t.translate(sample(0x13, i::kPhaseBegan, 3.0f, 3.0f, i::kTouchIndirect), kWin, events);
    JAGE_CHECK(events.size() == 1 && events[0].type == T::TouchBegan && events[0].indirect);
}

// Acceptance: a hardware keyboard's HID usages give every Key of the table, the usage itself in native_key, and the modifiers.
JAGE_TEST(ios, the_key_table_maps_every_key_from_its_hid_usage_and_passes_unknown_usages_through_raw) {
    JAGE_CHECK(i::key_from_usage(0x04) == p::Key::A && i::key_from_usage(0x27) == p::Key::D0 && i::key_from_usage(0x28) == p::Key::Enter);
    JAGE_CHECK(i::key_from_usage(0x4C) == p::Key::Delete && i::key_from_usage(0x2A) == p::Key::Backspace && i::key_from_usage(0xE3) == p::Key::LeftSuper);
    std::vector<int> usages;
    std::vector<int> keys;
#define JAGE_IOS_KEY_ROW(name, code, key) JAGE_CHECK(i::key_from_usage(code) == p::Key::key); usages.push_back(code); keys.push_back(static_cast<int>(p::Key::key));
    JAGE_IOS_KEYS(JAGE_IOS_KEY_ROW)
#undef JAGE_IOS_KEY_ROW
    std::sort(usages.begin(), usages.end());
    std::sort(keys.begin(), keys.end());
    JAGE_CHECK(std::adjacent_find(usages.begin(), usages.end()) == usages.end() && std::adjacent_find(keys.begin(), keys.end()) == keys.end());
    JAGE_CHECK(keys.size() == static_cast<std::size_t>(p::Key::Count) - 1);  // every key but Unknown, each once
    p::Event e;
    JAGE_CHECK(!i::translate_press(true, 0, 0, kWin, e));
    JAGE_CHECK(i::translate_press(true, 0x87, i::kModShift | i::kModCommand, kWin, e));  // International1: no Key names it
    JAGE_CHECK(e.type == T::KeyDown && e.key == p::Key::Unknown && e.native_key == 0x87 && e.mods.shift && e.mods.super && !e.mods.control && !e.mods.alt && e.window == kWin);
    JAGE_CHECK(i::translate_press(false, 0x1D, i::kModControl | i::kModAlternate | (1u << 16), kWin, e));  // caps lock's flag is no modifier
    JAGE_CHECK(e.type == T::KeyUp && e.key == p::Key::Z && e.native_key == 0x1D && e.mods.control && e.mods.alt && !e.mods.shift && !e.mods.super);
}

// Acceptance: the orientation and the safe area as UIKit reports them, and the orientations the bundle declares.
JAGE_TEST(ios, the_orientation_the_supported_orientations_and_the_safe_area) {
    JAGE_CHECK(i::orientation_from_interface(i::kInterfacePortrait) == p::ScreenOrientation::Portrait);
    JAGE_CHECK(i::orientation_from_interface(i::kInterfacePortraitUpsideDown) == p::ScreenOrientation::PortraitUpsideDown);
    JAGE_CHECK(i::orientation_from_interface(i::kInterfaceLandscapeLeft) == p::ScreenOrientation::LandscapeLeft);
    JAGE_CHECK(i::orientation_from_interface(i::kInterfaceLandscapeRight) == p::ScreenOrientation::LandscapeRight);
    JAGE_CHECK(i::orientation_from_interface(0) == p::ScreenOrientation::Unknown);
    constexpr std::array<std::string_view, 2> landscapes{"UIInterfaceOrientationLandscapeLeft", "UIInterfaceOrientationLandscapeRight"};
    constexpr std::array<std::string_view, 3> mixed{"UIInterfaceOrientationPortrait", "sideways", "UIInterfaceOrientationPortraitUpsideDown"};
    constexpr std::array<std::string_view, 1> none{"sideways"};
    JAGE_CHECK(i::orientation_mask(landscapes) == (i::kMaskLandscapeLeft | i::kMaskLandscapeRight) && i::kMaskLandscapeLeft == 16 && i::kMaskLandscapeRight == 8);
    JAGE_CHECK(i::orientation_mask(mixed) == (i::kMaskPortrait | i::kMaskPortraitUpsideDown));
    JAGE_CHECK(i::orientation_mask(none) == (i::kMaskLandscapeLeft | i::kMaskLandscapeRight) && i::orientation_mask({}) == i::orientation_mask(landscapes));
    // an iPad in landscape: the home indicator's 20 points at the bottom; a view smaller than its insets keeps them inside it
    const p::SafeArea pad = i::safe_area_in_view(24.0f, 0.0f, 20.0f, 0.0f, 1366.0f, 1024.0f);
    JAGE_CHECK(pad.top == 24.0f && pad.bottom == 20.0f && pad.left == 0.0f && pad.right == 0.0f);
    const p::SafeArea tight = i::safe_area_in_view(30.0f, -5.0f, 30.0f, 50.0f, 40.0f, 50.0f);
    JAGE_CHECK(tight.left == 0.0f && tight.right == 40.0f && tight.top == 30.0f && tight.bottom == 20.0f);
}

// Bug: a portrait-only game's scene stayed landscape on iPadOS 27; the scene is asked for the game's orientations only where it shows another.
JAGE_TEST(ios, the_scene_is_asked_for_the_games_orientations_where_it_shows_another) {
    constexpr std::uint32_t portraits = i::kMaskPortrait | i::kMaskPortraitUpsideDown;
    JAGE_CHECK(i::needs_geometry_request(i::kInterfaceLandscapeLeft, portraits) && i::needs_geometry_request(i::kInterfaceLandscapeRight, portraits));
    JAGE_CHECK(!i::needs_geometry_request(i::kInterfacePortrait, portraits) && !i::needs_geometry_request(i::kInterfacePortraitUpsideDown, portraits));
    JAGE_CHECK(i::needs_geometry_request(0, portraits) && !i::needs_geometry_request(0, i::kMaskAll) && !i::needs_geometry_request(i::kInterfaceLandscapeLeft, i::kMaskAll));
    JAGE_CHECK(i::kMaskAll == 30 && i::mask_names(portraits) == "portrait, portrait upside down" && i::mask_names(0) == "none");
    JAGE_CHECK(i::geometry_request_line(portraits, i::kInterfaceLandscapeLeft, "at connect") == "scene shows landscape left at connect: asked it for the game's orientations portrait, portrait upside down");
    JAGE_CHECK(i::geometry_refused_line(i::kMaskLandscapeRight, "windowed") ==
               "the scene refused the game's orientations landscape right: windowed; the game's view and system controllers take the scene's orientation");
    JAGE_CHECK(i::geometry_answer_line(i::kInterfacePortrait, portraits, true) == "scene orientation portrait, one the game lists, locked");
    JAGE_CHECK(i::geometry_answer_line(i::kInterfaceLandscapeLeft, portraits, false) == "scene orientation landscape left, one the game does not list, not locked");
}

// Bug: a pointer's buttons were read at the click only, so a second button pressed or let go while the first was held went unseen.
JAGE_TEST(ios, buttons_pressed_and_let_go_during_a_click_arrive_as_their_own_downs_and_ups) {
    i::TouchTranslator t;
    std::vector<p::Event> events;
    i::TouchSample in = sample(0x20, i::kPhaseBegan, 10.0f, 10.0f, i::kTouchIndirectPointer);
    in.buttons = i::kButtonPrimary;
    t.translate(in, kWin, events);
    in.phase = i::kPhaseMoved;
    in.buttons = i::kButtonPrimary | i::kButtonSecondary;  // the right button joins
    t.translate(in, kWin, events);
    in.buttons = 0;  // a move without a mask changes no button
    t.translate(in, kWin, events);
    in.buttons = i::kButtonSecondary;  // the left button lets go, the right one stays
    t.translate(in, kWin, events);
    in.phase = i::kPhaseEnded;
    t.translate(in, kWin, events);
    std::vector<std::pair<T, p::MouseButton>> got;
    for (const p::Event& e : events) if (e.type == T::MouseDown || e.type == T::MouseUp) got.emplace_back(e.type, e.button);
    const std::vector<std::pair<T, p::MouseButton>> want{{T::MouseDown, p::MouseButton::Left}, {T::MouseDown, p::MouseButton::Right}, {T::MouseUp, p::MouseButton::Left}, {T::MouseUp, p::MouseButton::Right}};
    JAGE_CHECK(got == want && t.held() == 0);
}

JAGE_TEST(ios, pencil_and_touch_carry_pressure_major_radius_tilt_eraser_and_region_hover) {
    constexpr float kQuarterPi = 0.78539816339744830962f;
    i::TouchTranslator tr;
    std::vector<p::Event> events;

    // Region hover enter, move and exit for Apple Pencil.
    i::TouchSample hov = sample(0x900, i::kPhaseRegionEntered, 40.0f, 50.0f, i::kTouchPencil);
    hov.altitude = kQuarterPi;
    hov.azimuth = 0.0f;  // 45 deg right (+x)
    tr.translate(hov, kWin, events);
    hov.phase = i::kPhaseRegionMoved;
    hov.azimuth = i::kHalfPi;  // 45 deg down (+y)
    tr.translate(hov, kWin, events);
    hov.phase = i::kPhaseRegionExited;
    tr.translate(hov, kWin, events);
    JAGE_CHECK(events.size() == 3 && events[0].type == T::PenHover && events[1].type == T::PenHover && events[2].type == T::PenLeave);
    JAGE_CHECK(events[0].pointer_kind == p::PointerKind::Pen && events[0].pressure == 0.0f &&
               std::fabs(events[0].tilt_x - 0.5f) < 1e-4f && std::fabs(events[0].tilt_y) < 1e-4f);
    JAGE_CHECK(std::fabs(events[1].tilt_x) < 1e-4f && std::fabs(events[1].tilt_y - 0.5f) < 1e-4f && tr.held() == 0);

    // Pencil stroke with force, majorRadius, tilt left/up, eraser flag and zeroed terminal pressure/radius.
    events.clear();
    i::TouchSample pen = sample(0x901, i::kPhaseBegan, 100.0f, 120.0f, i::kTouchPencil);
    pen.force = 2.5f;
    pen.maximum_force = 5.0f;
    pen.major_radius = 6.5f;
    pen.altitude = kQuarterPi;
    pen.azimuth = -i::kHalfPi;  // 45 deg up (-y)
    pen.eraser = true;
    tr.translate(pen, kWin, events);
    pen.phase = i::kPhaseMoved;
    pen.force = 4.0f;
    pen.azimuth = 2.0f * i::kHalfPi;  // 45 deg left (-x)
    tr.translate(pen, kWin, events);
    // Hover-exit cancellation while Pencil is touching is suppressed so active stroke stays alive.
    JAGE_CHECK(tr.pen_in_contact());
    hov.phase = i::kPhaseRegionExited;
    tr.translate(hov, kWin, events);
    JAGE_CHECK(events.size() == 2);
    pen.phase = i::kPhaseEnded;
    tr.translate(pen, kWin, events);
    JAGE_CHECK(!tr.pen_in_contact());
    JAGE_CHECK(events.size() == 3);
    JAGE_CHECK(events[0].type == T::TouchBegan && events[0].pointer_kind == p::PointerKind::Pen && events[0].eraser &&
               std::fabs(events[0].pressure - 0.5f) < 1e-5f && std::fabs(events[0].radius - 6.5f) < 1e-5f &&
               std::fabs(events[0].tilt_x) < 1e-4f && std::fabs(events[0].tilt_y + 0.5f) < 1e-4f);
    JAGE_CHECK(events[1].type == T::TouchMoved && std::fabs(events[1].pressure - 0.8f) < 1e-5f &&
               std::fabs(events[1].tilt_x + 0.5f) < 1e-4f && std::fabs(events[1].tilt_y) < 1e-4f);
    JAGE_CHECK(events[2].type == T::TouchEnded && events[2].pressure == 0.0f && events[2].radius == 0.0f);

    // After lift, region exit emits PenLeave; indirect mouse hover and scroll carry Mouse kind and zero pressure.
    events.clear();
    tr.translate(hov, kWin, events);
    JAGE_CHECK(events.size() == 1 && events[0].type == T::PenLeave && events[0].pressure == 0.0f);
    events.clear();
    tr.hover(i::kPhaseBegan, 12.0f, 34.0f, kWin, events);
    i::TouchTranslator::scroll(0.0f, 10.0f, kWin, events);
    JAGE_CHECK(events.size() == 3 && events[0].pointer_kind == p::PointerKind::Mouse && events[0].pressure == 0.0f &&
               events[1].pointer_kind == p::PointerKind::Mouse && events[1].pressure == 0.0f &&
               events[2].type == T::MouseScroll && events[2].pointer_kind == p::PointerKind::Mouse && events[2].pressure == 0.0f);

    // Finger touch preserves majorRadius in points and upright default yields zero tilt.
    events.clear();
    i::TouchSample finger = sample(0x902, i::kPhaseBegan, 20.0f, 30.0f, i::kTouchDirect);
    finger.major_radius = 18.25f;
    tr.translate(finger, kWin, events);
    JAGE_CHECK(events.size() == 1 && events[0].pointer_kind == p::PointerKind::Touch &&
               std::fabs(events[0].radius - 18.25f) < 1e-5f && events[0].tilt_x == 0.0f && events[0].tilt_y == 0.0f);
    tr.forget();
}
