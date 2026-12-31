// The Android backend's translation on recorded activity commands, key and motion events, run on every host (manual 04, "Android").
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <limits>
#include <string>
#include <thread>
#include <vector>

#include "android_translate.hpp"
#include "android_data.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/system_font.hpp"
#include "jage/platform/backend.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/window.hpp"
#include "jage/test/test.hpp"

namespace p = jage::platform;
namespace a = jage::platform::android;

namespace {

constexpr p::WindowId kWin = 1;

struct Step {
    a::Command command;
    std::uint32_t width, height;
};

std::vector<p::EventType> run(a::Lifecycle& life, std::initializer_list<Step> steps, std::vector<p::Event>* all = nullptr) {
    std::vector<p::Event> events;
    for (const Step& s : steps) a::apply_command(life, s.command, s.width, s.height, 1.0f, kWin, events);
    std::vector<p::EventType> types;
    for (const p::Event& e : events) { types.push_back(e.type); JAGE_CHECK(e.window == kWin); }
    if (all != nullptr) *all = events;
    return types;
}

using T = p::EventType;
using C = a::Command;

}  // namespace

JAGE_TEST(android, the_activity_lifecycle_reaches_the_window_as_a_desktop_window_going_away_and_coming_back) {
    a::Lifecycle life;
    p::Event first;
    JAGE_CHECK(a::initial_event(life, kWin, first) && first.type == T::WindowMinimize);  // created before the surface exists
    // a launch as native_app_glue reports it: onStart, onResume, the input queue, the surface, the focus
    std::vector<p::Event> events;
    JAGE_CHECK((run(life, {{C::Start, 0, 0}, {C::Resume, 0, 0}, {C::InputChanged, 0, 0}, {C::InitWindow, 1080, 2408}, {C::GainedFocus, 1080, 2408}}, &events)
                == std::vector<T>{T::WindowResize, T::WindowRestore, T::WindowFocus}));
    JAGE_CHECK(events[0].width == 1080 && events[0].height == 2408 && events[0].dpi_scale == 1.0f);
    JAGE_CHECK(life.visible() && life.focused && life.resumed);
    JAGE_CHECK(!a::initial_event(life, kWin, first));
    // the home button: onPause, focus lost, surface destroyed, state saved, onStop
    JAGE_CHECK((run(life, {{C::Pause, 1080, 2408}, {C::LostFocus, 1080, 2408}, {C::TermWindow, 0, 0}, {C::SaveState, 0, 0}, {C::Stop, 0, 0}})
                == std::vector<T>{T::WindowBlur, T::WindowMinimize}));
    JAGE_CHECK(!life.visible() && !life.surface && life.width == 1080 && life.height == 2408);
    // back from the task list: the new surface comes with its size, then the window is restored and focused
    JAGE_CHECK((run(life, {{C::Start, 0, 0}, {C::Resume, 0, 0}, {C::InitWindow, 1080, 2408}, {C::GainedFocus, 1080, 2408}})
                == std::vector<T>{T::WindowResize, T::WindowRestore, T::WindowFocus}));
    // a rotation the activity handles itself (configChanges): one resize, whichever command brings the new size first
    JAGE_CHECK((run(life, {{C::ConfigChanged, 2408, 1080}, {C::WindowResized, 2408, 1080}, {C::ContentRectChanged, 2408, 1080}, {C::WindowRedrawNeeded, 2408, 1080}}, &events)
                == std::vector<T>{T::WindowResize}));
    JAGE_CHECK(events[0].width == 2408 && events[0].height == 1080);
    JAGE_CHECK(run(life, {{C::LowMemory, 2408, 1080}}) == std::vector<T>{T::LowMemory});
    // the surface may go while the activity stays started (a dialog over it, multi-window): hidden, still focused
    JAGE_CHECK((run(life, {{C::TermWindow, 0, 0}}) == std::vector<T>{T::WindowMinimize}));
    JAGE_CHECK((run(life, {{C::InitWindow, 2408, 1080}}) == std::vector<T>{T::WindowResize, T::WindowRestore}));
    // the end: a stop with the focus still held takes it, then destroy is a quit the game cannot refuse
    JAGE_CHECK((run(life, {{C::Pause, 2408, 1080}, {C::TermWindow, 0, 0}, {C::Stop, 0, 0}, {C::Destroy, 0, 0}}, &events)
                == std::vector<T>{T::WindowMinimize, T::WindowBlur, T::Quit}));
    JAGE_CHECK(events.back().session_end && life.destroyed);
    JAGE_CHECK(run(life, {{C::Destroy, 0, 0}}).empty());
}

JAGE_TEST(android, a_window_without_a_surface_has_the_displays_size_and_keeps_the_size_a_surface_left) {
    a::Lifecycle life;
    std::vector<p::Event> events;
    const auto apply = [&](C c, std::uint32_t w, std::uint32_t h) { a::apply_command(life, c, w, h, 1.5f, kWin, events); };
    // started with the screen off: onStart and onResume, then onPause and onStop, no surface in between
    apply(C::Start, 0, 0);
    a::apply_display(life, 1280, 800);
    for (const C c : {C::Resume, C::Pause, C::Stop}) apply(c, 0, 0);
    JAGE_CHECK(events.empty() && !life.visible() && !life.surface && life.width == 1920 && life.height == 1200);
    a::apply_display(life, 0, 0);  // a configuration that names no screen changes nothing
    JAGE_CHECK(life.width == 1920 && life.height == 1200);
    // the screen comes on and the keyguard goes: the surface brings its own size, the system's bars taken off
    for (const C c : {C::Start, C::Resume}) apply(c, 0, 0);
    apply(C::InitWindow, 1920, 1128);
    apply(C::GainedFocus, 1920, 1128);
    JAGE_CHECK(events.size() == 3 && events[0].type == T::WindowResize && events[0].width == 1920 && events[0].height == 1128 && events[1].type == T::WindowRestore);
    a::apply_display(life, 1280, 800);
    JAGE_CHECK(life.width == 1920 && life.height == 1128);
    // the screen goes off again: the surface is taken, its size stays, also against the display's of the same turn
    events.clear();
    for (const C c : {C::Pause, C::LostFocus, C::TermWindow, C::Stop}) apply(c, 0, 0);
    a::apply_display(life, 1280, 800);
    JAGE_CHECK(!life.surface && life.width == 1920 && life.height == 1128);
    JAGE_CHECK((events.size() == 2 && events[0].type == T::WindowBlur && events[1].type == T::WindowMinimize));
    // the display turned while the screen was off: the display's size until the new surface names its own
    a::apply_display(life, 800, 1280);
    JAGE_CHECK(life.width == 1200 && life.height == 1920);
    events.clear();
    for (const C c : {C::Start, C::Resume}) apply(c, 0, 0);
    apply(C::InitWindow, 1200, 1848);
    JAGE_CHECK(events.size() == 2 && events[0].type == T::WindowResize && events[0].width == 1200 && events[0].height == 1848 && life.visible());
}

// Acceptance: the shell's bar and cutout insets reach the game as the safe area in points, kept inside the window.
JAGE_TEST(android, the_shells_insets_are_the_safe_area_in_points_inside_the_window) {
    a::Lifecycle life;
    std::vector<p::Event> events;
    a::apply_command(life, C::InitWindow, 1080, 2400, 2.5f, kWin, events);
    const std::int32_t cutout[4] = {0, 120, 0, 0};
    const p::SafeArea top = a::safe_area_from_insets(cutout, life);
    JAGE_CHECK(top.left == 0.0f && top.top == 48.0f && top.right == 0.0f && top.bottom == 0.0f);
    const std::int32_t bars[4] = {0, 120, 0, 60};
    const p::SafeArea both = a::safe_area_from_insets(bars, life);
    JAGE_CHECK(both.top == 48.0f && both.bottom == 24.0f);
    const std::int32_t wild[4] = {-5, 9000, 2000, 50};
    const p::SafeArea kept = a::safe_area_from_insets(wild, life);
    JAGE_CHECK(kept.left == 0.0f && kept.right == 432.0f && kept.top == 960.0f && kept.bottom == 0.0f);
}

// Acceptance: the display's rotation is Screen.Orientation in UIKit's names on a tall and a wide natural display, and each new shell view replaces it.
JAGE_TEST(android, the_display_rotation_is_the_orientation_in_uikits_names_and_follows_each_shell_view) {
    using O = p::ScreenOrientation;
    JAGE_CHECK(a::orientation_from_rotation(0, false) == O::Portrait && a::orientation_from_rotation(1, true) == O::LandscapeRight);
    JAGE_CHECK(a::orientation_from_rotation(2, false) == O::PortraitUpsideDown && a::orientation_from_rotation(3, true) == O::LandscapeLeft);
    JAGE_CHECK(a::orientation_from_rotation(0, true) == O::LandscapeRight && a::orientation_from_rotation(1, false) == O::PortraitUpsideDown);
    JAGE_CHECK(a::orientation_from_rotation(2, true) == O::LandscapeLeft && a::orientation_from_rotation(3, false) == O::Portrait);
    JAGE_CHECK(a::orientation_from_rotation(-1, false) == O::Unknown && a::orientation_from_rotation(4, true) == O::Unknown);
    a::Lifecycle life;
    std::vector<p::Event> events;
    a::apply_command(life, C::InitWindow, 2400, 1080, 2.5f, kWin, events);
    a::PublishedShellView published;
    p::WindowState state;
    a::apply_shell_view(published.read(), life, state);
    JAGE_CHECK(state.orientation == O::Unknown && state.safe_area.left == 0.0f);
    a::ShellView view;
    view.insets[0] = 120;
    view.rotation = 1;
    view.display_wide = true;
    published.publish(view);
    a::apply_shell_view(published.read(), life, state);
    JAGE_CHECK(state.orientation == O::LandscapeRight && state.safe_area.left == 48.0f && state.safe_area.right == 0.0f);
    view.insets[0] = 0;
    view.insets[2] = 120;
    view.rotation = 3;
    published.publish(view);
    a::apply_shell_view(published.read(), life, state);
    JAGE_CHECK(state.orientation == O::LandscapeLeft && state.safe_area.left == 0.0f && state.safe_area.right == 48.0f);
}

JAGE_TEST(android, the_events_of_the_lifecycle_drive_the_input_core_as_a_desktop_window_does) {
    std::vector<p::Event> out;
    (void)p::poll_events(out);
    a::Lifecycle life;
    std::vector<p::Event> events;
    for (const C c : {C::Start, C::InitWindow, C::GainedFocus}) a::apply_command(life, c, 720, 1280, 1.0f, kWin, events);
    for (const p::Event& e : events) p::backend::queue_event(e);
    a::KeyInput down;
    down.keycode = 1015;
    p::Event key;
    JAGE_CHECK(a::translate_key(down, kWin, key));
    p::backend::queue_event(key);
    const std::array<a::PointerSample, 1> finger{{{0, 10.0f, 20.0f, 0.5f}}};
    a::MotionInput touch;
    touch.pointers = finger;
    JAGE_CHECK(a::translate_motion(touch, kWin, events));
    p::backend::queue_event(events.back());
    (void)p::poll_events(out);
    JAGE_CHECK(p::native_key_down(1015) && p::native_key_pressed(1015) && p::touches().size() == 1);
    // the home button: the focus goes, and with it the held key and the finger, as at a desktop window's blur
    events.clear();
    a::apply_command(life, C::LostFocus, 720, 1280, 1.0f, kWin, events);
    a::apply_command(life, C::TermWindow, 0, 0, 1.0f, kWin, events);
    for (const p::Event& e : events) p::backend::queue_event(e);
    (void)p::poll_events(out);
    JAGE_CHECK(!p::native_key_down(1015) && p::native_key_released(1015) && p::touches().empty());
    std::size_t ups = 0, cancels = 0, minimized = 0;
    for (const p::Event& e : out) {
        if (e.type == T::KeyUp && e.native_key == 1015) ++ups;
        if (e.type == T::TouchCancelled && e.touch == 0) ++cancels;
        if (e.type == T::WindowMinimize) ++minimized;
    }
    JAGE_CHECK(ups == 1 && cancels == 1 && minimized == 1);
}

// A second start in a process the system kept: the first game ended, its destroy's Quit stayed queued, and the next game read it first.
JAGE_TEST(android, a_later_activity_in_the_process_starts_without_the_quit_and_the_state_the_one_before_left) {
    std::vector<p::Event> out;
    (void)p::poll_events(out);
    a::Activity first;
    a::begin_game(first);
    std::vector<p::Event> events;
    for (const C c : {C::Start, C::Resume, C::InitWindow, C::GainedFocus}) a::apply_activity_command(first, c, 1080, 2400, 1.0f, kWin, events);
    a::KeyInput down;
    down.keycode = 1015;
    p::Event key;
    JAGE_CHECK(a::translate_key(down, kWin, key));
    events.push_back(key);
    for (const p::Event& e : events) p::backend::queue_event(e);
    (void)p::poll_events(out);
    JAGE_CHECK(p::native_key_down(1015));
    // jage_android_main returned; android_main finishes the activity and reads its last commands, which no game polls
    events.clear();
    for (const C c : {C::Pause, C::LostFocus, C::TermWindow, C::Stop, C::Destroy}) a::apply_activity_command(first, c, 0, 0, 1.0f, kWin, events);
    for (const p::Event& e : events) p::backend::queue_event(e);
    JAGE_CHECK(first.life.destroyed && !events.empty() && events.back().type == T::Quit);
    a::Activity second;
    a::begin_game(second);
    JAGE_CHECK(!second.life.destroyed && !second.life.started && !second.life.surface && second.life.width == 0 && second.life.height == 0);
    JAGE_CHECK(!p::native_key_down(1015));
    events.clear();
    for (const C c : {C::Start, C::Resume, C::InitWindow, C::GainedFocus}) a::apply_activity_command(second, c, 1080, 2400, 1.0f, kWin, events);
    for (const p::Event& e : events) p::backend::queue_event(e);
    (void)p::poll_events(out);
    std::vector<T> types;
    for (const p::Event& e : out) types.push_back(e.type);
    JAGE_CHECK((types == std::vector<T>{T::WindowResize, T::WindowRestore, T::WindowFocus}));
    // the later activity's own destroy still ends its game
    events.clear();
    a::apply_activity_command(second, C::Destroy, 0, 0, 1.0f, kWin, events);
    JAGE_CHECK(!events.empty() && events.back().type == T::Quit && events.back().session_end);
}

// A new activity while the one before is finishing (a cleared task): the new one waits for the turn and keeps its commands to itself,
// so the first one's destroy still reaches the first game, which ends, and the second game begins with the second activity's state.
JAGE_TEST(android, a_second_activity_waits_for_the_first_ones_game_to_end_and_its_commands_reach_only_its_own_state) {
    std::vector<p::Event> out;
    (void)p::poll_events(out);
    a::ActivityTurns turns;
    a::Activity first, second;
    turns.arrive(&first);
    JAGE_CHECK(turns.holds(&first));
    a::begin_game(first);
    std::vector<p::Event> events;
    for (const C c : {C::Start, C::Resume, C::InitWindow, C::GainedFocus, C::Pause, C::LostFocus}) a::apply_activity_command(first, c, 1080, 2400, 1.0f, kWin, events);
    for (const p::Event& e : events) p::backend::queue_event(e);
    (void)p::poll_events(out);
    turns.arrive(&second);
    JAGE_CHECK(turns.holds(&first) && !turns.holds(&second));
    events.clear();
    for (const C c : {C::Start, C::Resume, C::InitWindow, C::GainedFocus}) a::apply_activity_command(second, c, 1080, 2400, 1.0f, kWin, events);
    JAGE_CHECK(events.empty() && second.held.size() == 3 && second.life.visible() && second.life.focused && !first.life.focused);
    for (const C c : {C::TermWindow, C::Stop, C::Destroy}) a::apply_activity_command(first, c, 0, 0, 1.0f, kWin, events);
    for (const p::Event& e : events) p::backend::queue_event(e);
    (void)p::poll_events(out);
    JAGE_CHECK(!out.empty() && out.back().type == T::Quit && out.back().session_end);
    JAGE_CHECK(first.life.destroyed && !second.life.destroyed && second.life.visible());
    turns.leave(&first);
    JAGE_CHECK(turns.holds(&second));
    a::begin_game(second);
    JAGE_CHECK(second.held.empty() && second.running);
    (void)p::poll_events(out);
    std::vector<T> types;
    for (const p::Event& e : out) types.push_back(e.type);
    JAGE_CHECK((types == std::vector<T>{T::WindowResize, T::WindowRestore, T::WindowFocus}));
    turns.leave(&second);
    JAGE_CHECK(!turns.holds(&second));
}

JAGE_TEST(android, the_key_table_maps_android_key_codes_and_passes_unknown_codes_through_raw) {
    JAGE_CHECK(a::key_from_keycode(29) == p::Key::A && a::key_from_keycode(54) == p::Key::Z);
    JAGE_CHECK(a::key_from_keycode(7) == p::Key::D0 && a::key_from_keycode(16) == p::Key::D9);
    JAGE_CHECK(a::key_from_keycode(4) == p::Key::Escape && a::key_from_keycode(111) == p::Key::Escape);  // Back and Escape
    JAGE_CHECK(a::key_from_keycode(66) == p::Key::Enter && a::key_from_keycode(67) == p::Key::Backspace && a::key_from_keycode(112) == p::Key::Delete);
    JAGE_CHECK(a::key_from_keycode(19) == p::Key::Up && a::key_from_keycode(22) == p::Key::Right);
    JAGE_CHECK(a::key_from_keycode(131) == p::Key::F1 && a::key_from_keycode(142) == p::Key::F12);
    JAGE_CHECK(a::key_from_keycode(144) == p::Key::Kp0 && a::key_from_keycode(160) == p::Key::KpEnter && a::key_from_keycode(161) == p::Key::KpEqual);
    JAGE_CHECK(a::key_from_keycode(59) == p::Key::LeftShift && a::key_from_keycode(118) == p::Key::RightSuper);
    // every row of the table names a key, and no two rows give one code
    std::vector<int> codes;
#define JAGE_ANDROID_KEY_ROW(name, code, key) JAGE_CHECK(a::key_from_keycode(code) == p::Key::key); codes.push_back(code);
    JAGE_ANDROID_KEYS(JAGE_ANDROID_KEY_ROW)
#undef JAGE_ANDROID_KEY_ROW
    std::sort(codes.begin(), codes.end());
    JAGE_CHECK(codes.size() == 106 && std::adjacent_find(codes.begin(), codes.end()) == codes.end());
    // the device's programmable key: no Key names it, the event carries its code
    a::KeyInput in;
    in.keycode = 1015;
    p::Event e;
    JAGE_CHECK(a::translate_key(in, kWin, e));
    JAGE_CHECK(e.type == T::KeyDown && e.key == p::Key::Unknown && e.native_key == 1015 && !e.repeat && e.window == kWin);
    in.repeat = 3;
    JAGE_CHECK(a::translate_key(in, kWin, e) && e.repeat);
    in.action = a::kKeyActionUp;
    in.repeat = 0;
    JAGE_CHECK(a::translate_key(in, kWin, e) && e.type == T::KeyUp && e.native_key == 1015);
    // a named key keeps its raw code beside it, and the meta state gives the modifiers
    a::KeyInput letter;
    letter.keycode = 29;
    letter.meta = a::kMetaShift | a::kMetaCtrl | 0x40;  // shift, control and the left shift bit
    JAGE_CHECK(a::translate_key(letter, kWin, e) && e.key == p::Key::A && e.native_key == 29 && e.mods.shift && e.mods.control && !e.mods.alt && !e.mods.super);
    letter.meta = a::kMetaAlt | a::kMetaMeta;
    JAGE_CHECK(a::translate_key(letter, kWin, e) && e.mods.alt && e.mods.super && !e.mods.shift);
    // KEYCODE_UNKNOWN and the multiple action carry no key; the volume keys go on to the system after the game saw them
    a::KeyInput none;
    none.keycode = 0;
    JAGE_CHECK(!a::translate_key(none, kWin, e));
    a::KeyInput multiple;
    multiple.keycode = 29;
    multiple.action = 2;
    JAGE_CHECK(!a::translate_key(multiple, kWin, e));
    JAGE_CHECK(a::key_goes_on_to_the_system(24) && a::key_goes_on_to_the_system(25) && a::key_goes_on_to_the_system(164));
    JAGE_CHECK(!a::key_goes_on_to_the_system(1015) && !a::key_goes_on_to_the_system(4));
}

JAGE_TEST(android, a_raw_key_code_reaches_game_code_through_the_input_frame) {
    std::vector<p::Event> out;
    (void)p::poll_events(out);
    a::KeyInput in;
    in.keycode = 1015;
    p::Event down, repeat, up;
    JAGE_CHECK(a::translate_key(in, kWin, down));
    in.repeat = 1;
    JAGE_CHECK(a::translate_key(in, kWin, repeat));
    in.action = a::kKeyActionUp;
    JAGE_CHECK(a::translate_key(in, kWin, up));
    p::backend::queue_event(down);
    (void)p::poll_events(out);
    JAGE_CHECK(p::native_key_down(1015) && p::native_key_pressed(1015) && !p::native_key_released(1015));
    JAGE_CHECK(!p::native_key_down(1016) && !p::key_down(p::Key::Unknown));
    JAGE_CHECK(out.size() == 1 && p::frame_events().size() == 1 && p::frame_events()[0].native_key == 1015);
    p::backend::queue_event(repeat);
    (void)p::poll_events(out);
    JAGE_CHECK(p::native_key_down(1015) && !p::native_key_pressed(1015));  // a repeat is no new press
    p::backend::queue_event(up);
    (void)p::poll_events(out);
    JAGE_CHECK(!p::native_key_down(1015) && p::native_key_released(1015));
    (void)p::poll_events(out);
    JAGE_CHECK(!p::native_key_released(1015));
    // a press and release between two polls reads as both; a named key keeps both states
    p::backend::queue_event(down);
    p::backend::queue_event(up);
    a::KeyInput back;
    back.keycode = 4;
    p::Event back_down;
    JAGE_CHECK(a::translate_key(back, kWin, back_down));
    p::backend::queue_event(back_down);
    (void)p::poll_events(out);
    JAGE_CHECK(p::native_key_pressed(1015) && p::native_key_released(1015) && !p::native_key_down(1015));
    JAGE_CHECK(p::key_down(p::Key::Escape) && p::native_key_down(4) && p::native_key_pressed(4));
    // a blur releases the named key once, with its code
    p::Event blur;
    blur.type = T::WindowBlur;
    blur.window = kWin;
    p::backend::queue_event(blur);
    (void)p::poll_events(out);
    std::size_t ups = 0;
    for (const p::Event& e : out) if (e.type == T::KeyUp) { ++ups; JAGE_CHECK(e.key == p::Key::Escape && e.native_key == 4); }
    JAGE_CHECK(ups == 1 && !p::key_down(p::Key::Escape) && !p::native_key_down(4) && p::native_key_released(4));
}

JAGE_TEST(android, touches_keep_their_pointer_ids_pixel_positions_and_pressure) {
    std::vector<p::Event> out;
    (void)p::poll_events(out);
    // two fingers as a touchscreen reports them: down, a second down at index 1, a move of both, the first up, the second up
    const std::array<a::PointerSample, 1> first{{{0, 100.5f, 2000.25f, 0.4f}}};
    const std::array<a::PointerSample, 2> both{{{0, 100.5f, 2000.25f, 0.4f}, {1, 900.0f, 300.0f, 1.4f}}};
    const std::array<a::PointerSample, 2> moved{{{0, 110.0f, 1990.0f, 0.5f}, {1, 905.0f, 310.0f, 0.9f}}};
    const std::array<a::PointerSample, 1> second{{{1, 910.0f, 320.0f, 0.8f}}};
    std::vector<p::Event> events;
    a::MotionInput m;
    m.action = a::kMotionDown;
    m.pointers = first;
    JAGE_CHECK(a::translate_motion(m, kWin, events));
    m.action = a::kMotionPointerDown | (1 << a::kMotionPointerIndexShift);
    m.pointers = both;
    JAGE_CHECK(a::translate_motion(m, kWin, events));
    m.action = a::kMotionMove;
    m.pointers = moved;
    JAGE_CHECK(a::translate_motion(m, kWin, events));
    JAGE_CHECK(events.size() == 4);
    JAGE_CHECK(events[0].type == T::TouchBegan && events[0].touch == 0 && events[0].x == 100.5f && events[0].y == 2000.25f && events[0].pressure == 0.4f);
    JAGE_CHECK(events[1].type == T::TouchBegan && events[1].touch == 1 && events[1].x == 900.0f && events[1].pressure == 1.0f);  // pressure over 1 is clamped
    JAGE_CHECK(events[2].type == T::TouchMoved && events[2].touch == 0 && events[3].type == T::TouchMoved && events[3].touch == 1 && events[3].y == 310.0f);
    for (const p::Event& e : events) { JAGE_CHECK(e.window == kWin && !e.indirect); p::backend::queue_event(e); }
    (void)p::poll_events(out);
    JAGE_CHECK(p::touches().size() == 2 && p::touches()[0].id == 0 && p::touches()[1].x == 905.0f);
    events.clear();
    m.action = a::kMotionPointerUp;  // index 0: the first finger
    m.pointers = moved;
    JAGE_CHECK(a::translate_motion(m, kWin, events));
    m.action = a::kMotionUp;
    m.pointers = second;
    JAGE_CHECK(a::translate_motion(m, kWin, events));
    JAGE_CHECK(events.size() == 2 && events[0].type == T::TouchEnded && events[0].touch == 0 && events[1].type == T::TouchEnded && events[1].touch == 1 && events[1].x == 910.0f);
    p::backend::queue_event(events[0]);
    (void)p::poll_events(out);
    JAGE_CHECK(p::touches().size() == 1 && p::touches()[0].id == 1);
    p::backend::queue_event(events[1]);
    (void)p::poll_events(out);
    JAGE_CHECK(p::touches().empty());
    // a cancel ends every finger; a stylus is a touch; a mouse, a hover and a scroll go on to the system
    events.clear();
    m.action = a::kMotionCancel;
    m.pointers = both;
    JAGE_CHECK(a::translate_motion(m, kWin, events) && events.size() == 2 && events[0].type == T::TouchCancelled && events[1].touch == 1);
    events.clear();
    m.action = a::kMotionDown;
    m.pointers = first;
    m.source = a::kSourceStylus;
    JAGE_CHECK(a::translate_motion(m, kWin, events) && events.size() == 1);
    m.source = 0x00002002;  // AINPUT_SOURCE_MOUSE
    JAGE_CHECK(!a::translate_motion(m, kWin, events) && events.size() == 1);
    m.source = a::kSourceTouchscreen;
    m.action = 7;  // AMOTION_EVENT_ACTION_HOVER_MOVE
    JAGE_CHECK(!a::translate_motion(m, kWin, events) && events.size() == 1);
    m.action = a::kMotionPointerDown | (5 << a::kMotionPointerIndexShift);  // an index past the pointers is dropped
    JAGE_CHECK(a::translate_motion(m, kWin, events) && events.size() == 1);
}

JAGE_TEST(android, the_asset_index_gives_folders_and_listings_the_asset_manager_cannot) {
    a::AssetIndex index;
    std::string error;
    JAGE_CHECK(index.parse("project.json\nscenes/main.scene\r\nscenes/levels/one.scene\n\nshaders/pack.bin\nscenes/main.scene\n", error));
    JAGE_CHECK(index.size() == 4);
    JAGE_CHECK(index.has_file("scenes/main.scene") && !index.has_file("scenes") && !index.has_file("missing"));
    JAGE_CHECK(index.has_directory("") && index.has_directory("scenes") && index.has_directory("scenes/levels") && !index.has_directory("project.json"));
    std::vector<p::FileInfo> list;
    JAGE_CHECK(index.list("", list) && list.size() == 3);
    JAGE_CHECK(list[0].name == "project.json" && !list[0].directory && list[1].name == "scenes" && list[1].directory && list[2].name == "shaders");
    JAGE_CHECK(index.list("scenes", list) && list.size() == 2 && list[0].name == "levels" && list[0].directory && list[1].name == "main.scene");
    JAGE_CHECK(!index.list("project.json", list) && !index.list("nothing", list));
    // what is not a relative path below assets/ is refused, and the index is empty afterwards
    for (const char* bad : {"/etc/passwd\n", "a/../b\n", "./a\n", "a//b\n", "a/\n", "a\\b\n", "a\na/b\n"}) {
        a::AssetIndex refused;
        JAGE_CHECK(!refused.parse(bad, error) && !error.empty() && refused.size() == 0);
    }
    a::AssetIndex long_path;
    JAGE_CHECK(!long_path.parse(std::string(a::AssetIndex::kMaxPath + 1, 'x'), error));
}

JAGE_TEST(android, the_surface_lost_handler_runs_while_the_surface_is_still_there) {
    struct Seen { p::WindowId id = 0; int calls = 0; } seen;
    p::set_surface_lost_handler([](p::WindowId id, void* user) { auto* s = static_cast<Seen*>(user); s->id = id; ++s->calls; }, &seen);
    p::backend::surface_lost(kWin);
    JAGE_CHECK(seen.calls == 1 && seen.id == kWin);
    p::set_surface_lost_handler(nullptr, nullptr);
    p::backend::surface_lost(kWin);
    JAGE_CHECK(seen.calls == 1);
}

// The loader's and the game's threads read the lifecycle while the window's thread applies the activity's commands: each read is
// one published state, never the size of one surface with the state of another (ThreadSanitizer runs this nightly).
JAGE_TEST(android, the_lifecycle_other_threads_read_is_one_published_state) {
    a::Lifecycle life;
    a::PublishedLifecycle shared;
    std::atomic<bool> done{false};
    std::atomic<int> torn{0}, reads{0};
    std::thread reader([&] {
        while (!done.load(std::memory_order_acquire)) {
            const a::Lifecycle l = shared.read();
            const bool sized = (l.width == 1080 && l.height == 2408) || (l.width == 2408 && l.height == 1080);
            if (!sized && (l.surface || l.width != 0 || l.height != 0)) torn.fetch_add(1);
            if (l.scale != 1.0f && l.scale != 2.625f) torn.fetch_add(1);
            reads.fetch_add(1);
        }
    });
    std::vector<p::Event> events;
    const auto apply = [&](C c, std::uint32_t w, std::uint32_t h, float scale) {
        a::apply_command(life, c, w, h, scale, kWin, events);
        shared.publish(life);
    };
    apply(C::Start, 0, 0, 2.625f);
    for (int i = 0; i < 2000; ++i) {
        apply(C::InitWindow, 1080, 2408, 2.625f);
        apply(C::GainedFocus, 1080, 2408, 2.625f);
        apply(C::WindowResized, 2408, 1080, 2.625f);
        apply(C::LostFocus, 2408, 1080, 2.625f);
        apply(C::TermWindow, 0, 0, 2.625f);
        events.clear();
    }
    while (reads.load() < 100) std::this_thread::yield();
    done.store(true, std::memory_order_release);
    reader.join();
    JAGE_CHECK(torn.load() == 0 && reads.load() >= 100);
    const a::Lifecycle last = shared.read();
    JAGE_CHECK(!last.surface && last.width == 2408 && last.height == 1080 && last.started && last.scale == 2.625f);
}

// Acceptance: the display's density gives the pixels per point, a point being a pixel at 160 dpi, and touches arrive in points.
JAGE_TEST(android, the_density_scales_points_and_touches_arrive_in_points) {
    JAGE_CHECK(a::dpi_scale_from_density(a::kDensityMedium) == 1.0f && a::dpi_scale_from_density(420) == 2.625f && a::dpi_scale_from_density(480) == 3.0f);
    for (const std::int32_t none : {a::kDensityDefault, a::kDensityAny, a::kDensityNone, -5}) JAGE_CHECK(a::dpi_scale_from_density(none) == 1.0f);
    a::Lifecycle life;
    std::vector<p::Event> events;
    a::apply_command(life, C::Start, 0, 0, 2.625f, kWin, events);
    a::apply_command(life, C::InitWindow, 1080, 2408, 2.625f, kWin, events);
    const auto resize = std::find_if(events.begin(), events.end(), [](const p::Event& e) { return e.type == p::EventType::WindowResize; });
    JAGE_CHECK(resize != events.end() && resize->width == 1080 && resize->height == 2408 && resize->dpi_scale == 2.625f && life.scale == 2.625f);
    // a changed display size setting: the scale changes at the same pixels
    events.clear();
    a::apply_command(life, C::ConfigChanged, 1080, 2408, 3.0f, kWin, events);
    JAGE_CHECK(events.size() == 2 && events[0].type == p::EventType::WindowDpiChanged && events[0].dpi_scale == 3.0f && events[1].type == p::EventType::WindowResize && events[1].dpi_scale == 3.0f);
    events.clear();
    a::apply_command(life, C::ConfigChanged, 1080, 2408, 3.0f, kWin, events);
    JAGE_CHECK(events.empty());
    // a touch at the screen's bottom right corner, in pixels, reaches the game in points
    const std::array<a::PointerSample, 1> corner{{{0, 1080.0f, 2408.0f, 1.0f}}};
    a::MotionInput m;
    m.pointers = corner;
    m.scale = life.scale;
    JAGE_CHECK(a::translate_motion(m, kWin, events) && events.size() == 1 && events[0].x == 360.0f && std::abs(events[0].y - 802.6667f) < 0.001f);
}

// A frame paced to N refreshes starts at the first display tick N periods after the tick the frame before started at.
JAGE_TEST(android, a_paced_frame_starts_at_the_tick_its_vblanks_after_the_frame_before) {
    constexpr std::int64_t period = 16'666'667, start = 1'000'000'000;
    JAGE_CHECK(!a::tick_starts_frame(start, start, period, 1));
    JAGE_CHECK(a::tick_starts_frame(start + period, start, period, 1));
    JAGE_CHECK(a::tick_starts_frame(start + period - 2'000'000, start, period, 1));
    // two refreshes: the tick after one period waits, the second starts the frame
    JAGE_CHECK(!a::tick_starts_frame(start + period, start, period, 2) && a::tick_starts_frame(start + 2 * period, start, period, 2));
    // a frame that overran starts at the next tick, still on the display's cadence
    JAGE_CHECK(a::tick_starts_frame(start + 3 * period, start, period, 2));
    // before the refresh rate is known any newer tick starts it, and an old one never
    JAGE_CHECK(a::tick_starts_frame(start + 1, start, 0, 4) && !a::tick_starts_frame(start - period, start, 0, 1));
}

// Between callbacks a frame starts on the measured cadence, and an overrun one at the next tick whose callback is not past.
JAGE_TEST(android, frames_between_callbacks_start_on_the_measured_cadence) {
    constexpr std::int64_t period = 16'830'000, start = 2'000'000'000, delay = 740'000;
    JAGE_CHECK(a::predicted_tick(start, period, 1, start + 5'000'000, delay) == start + period);
    JAGE_CHECK(a::predicted_tick(start, period, 2, start + 5'000'000, delay) == start + 2 * period);
    // done 0.3 ms after the next tick: its callback would still come, so the frame takes that tick
    JAGE_CHECK(a::predicted_tick(start, period, 1, start + period + 300'000, delay) == start + period);
    JAGE_CHECK(a::predicted_tick(start, period, 1, start + period + 1'000'000, delay) == start + 2 * period);
    // 31 refreshes of 16.83 ms measured against the nominal 16.67 ms period
    JAGE_CHECK(a::measured_period(start, start + 31 * period, 16'666'667) == period);
    JAGE_CHECK(a::measured_period(start, start, 16'666'667) == 16'666'667 && a::measured_period(start, start + period, 0) == 0);
}

// AChoreographer_postFrameCallback passes a `long` tick (32-bit on ARMv7, wrapping every 4.29 s): unwrap_tick32 recovers the 64-bit ns across wraps and at both range ends.
JAGE_TEST(android, choreographer_tick_unwraps_32bit_wraps_and_converts_refresh_rate) {
    // Forward wrap across 2^32 (now just below wrap, tick just after) and backward wrap (now just after, tick just before).
    const std::int64_t before_wrap = (std::int64_t{1} << 32) - 256;
    const std::int64_t after_wrap = (std::int64_t{1} << 32) + 512;
    JAGE_CHECK(a::unwrap_tick32(static_cast<std::int32_t>(static_cast<std::uint32_t>(after_wrap)), before_wrap) == after_wrap);
    JAGE_CHECK(a::unwrap_tick32(static_cast<std::int32_t>(static_cast<std::uint32_t>(before_wrap)), after_wrap) == before_wrap);
    // Signed 32-bit wrap across 0x7FFF'FFFF -> 0x8000'0000 and huge uptime (100 days).
    const std::int64_t sign_lo = std::int64_t{0x7FFF'FF00LL};
    const std::int64_t sign_hi = std::int64_t{0x8000'0100LL};
    JAGE_CHECK(a::unwrap_tick32(static_cast<std::int32_t>(static_cast<std::uint32_t>(sign_hi)), sign_lo) == sign_hi);
    JAGE_CHECK(a::unwrap_tick32(static_cast<std::int32_t>(static_cast<std::uint32_t>(sign_lo)), sign_hi) == sign_lo);
    const std::int64_t uptime = 8'640'000'000'000'000LL;  // 100 days in ns
    const std::int64_t max_fwd = std::numeric_limits<std::int32_t>::max();
    const std::int64_t max_bwd = std::numeric_limits<std::int32_t>::min();
    for (const std::int64_t base : {std::int64_t{0}, before_wrap, after_wrap, uptime}) {
        for (const std::int64_t delta : {max_bwd, std::int64_t{-16'666'667}, std::int64_t{-1}, std::int64_t{0}, std::int64_t{1}, std::int64_t{16'666'667}, max_fwd}) {
            const std::int64_t expected = base + delta;
            const auto tick32 = static_cast<std::int32_t>(static_cast<std::uint32_t>(expected));
            JAGE_CHECK(a::unwrap_tick32(tick32, base) == expected);
        }
    }
    // On 64-bit long (arm64, macOS, Linux), unwrap_tick returns the full 64-bit tick unchanged; on 32-bit long (ARMv7, Windows) it unwraps around now.
    if constexpr (sizeof(long) >= sizeof(std::int64_t)) {
        const std::int64_t far_tick = uptime + 10'000'000'000LL;
        JAGE_CHECK(a::unwrap_tick(static_cast<long>(far_tick), uptime) == far_tick);
    } else {
        const std::int64_t expected = uptime + 16'666'667;
        JAGE_CHECK(a::unwrap_tick(static_cast<long>(static_cast<std::int32_t>(static_cast<std::uint32_t>(expected))), uptime) == expected);
    }
    JAGE_CHECK(a::period_ns_from_refresh_hz(60.0f) == 16'666'667);
    JAGE_CHECK(a::period_ns_from_refresh_hz(90.0f) == 11'111'111);
    JAGE_CHECK(a::period_ns_from_refresh_hz(120.0f) == 8'333'333);
    JAGE_CHECK(a::period_ns_from_refresh_hz(0.0f) == 0 && a::period_ns_from_refresh_hz(-60.0f) == 0 && a::period_ns_from_refresh_hz(0.5f) == 0);
    JAGE_CHECK(a::period_ns_from_refresh_hz(2000.0f) == 0 && a::period_ns_from_refresh_hz(std::numeric_limits<float>::quiet_NaN()) == 0);
    JAGE_CHECK(a::period_ns_from_refresh_hz(std::numeric_limits<float>::infinity()) == 0);
}

// am start --esa jage.args a,b,--,c gives the array {a, b, --, c}: the player's options before "--", the game's words after it, kept when
// the app is debuggable or the runtime trusts the development key; a release-keyed, non-debuggable app ignores them, whoever started it
JAGE_TEST(android, the_intent_arguments_are_the_process_command_line_unless_the_runtime_is_release_keyed) {
    const std::vector<std::string> intent = {"--java-report", "continue", "--java-bounds", "member=150,named=100,resolution=2000", "--", "--java-smoke", "--java-bounds", "member=300,raw=46"};
    const std::vector<std::string> line = a::command_line(intent, true, true);
    JAGE_CHECK(line.size() == intent.size() + 1 && line[0] == "jage" && std::equal(intent.begin(), intent.end(), line.begin() + 1));
    JAGE_CHECK(a::command_line(intent, true, false) == line && a::command_line(intent, false, true) == line);
    JAGE_CHECK((a::command_line(intent, false, false) == std::vector<std::string>{"jage"}));
    p::set_process_arguments(line);
    const std::vector<std::string> seen = p::process_arguments();
    p::set_process_arguments({});
    JAGE_CHECK(seen == line);
    const auto dashes = std::find(seen.begin(), seen.end(), "--");
    JAGE_CHECK(dashes != seen.end() && std::find(dashes, seen.end(), "--java-smoke") != seen.end());
    JAGE_CHECK(p::process_arguments() == p::detail::system_process_arguments() && !p::process_arguments().empty());
    // am start --esa splits at a comma without a backslash before it and keeps the backslash (Intent.parseCommandArgs)
    const std::vector<std::string> escaped = {"--java-bounds", "member=150\\,named=100\\,resolution=2000", "a\\b", "end\\", "x\\\\,y"};
    JAGE_CHECK((a::command_line(escaped, false, true) == std::vector<std::string>{"jage", "--java-bounds", "member=150,named=100,resolution=2000", "a\\b", "end\\", "x\\,y"}));
    const std::vector<std::string> many(a::kMaxIntentArguments + 5, "x");
    JAGE_CHECK(a::command_line(many, true, false).size() == a::kMaxIntentArguments + 1);
}

JAGE_TEST(android, stylus_and_touch_carry_pressure_radius_tilt_eraser_hover_and_history) {
    constexpr float kQuarterPi = 0.78539816339744830962f;
    constexpr float kHalfPi = 1.57079632679489661923f;
    std::vector<p::Event> events;

    // Stylus hover enter, move, exit produce PenHover/PenLeave; AOSP AXIS_ORIENTATION points along tip (-pi/2 => +x right, 0 => +y down).
    a::PointerSample stylus;
    stylus.id = 4;
    stylus.x = 200.0f;
    stylus.y = 100.0f;
    stylus.pressure = 0.0f;
    stylus.tool_type = a::kToolTypeStylus;
    stylus.tilt = kQuarterPi;
    stylus.orientation = -kHalfPi;  // tip left => cap tilted 45 deg right (+x)
    a::MotionInput m;
    m.source = a::kSourceStylus;
    m.scale = 2.0f;
    m.pointers = {&stylus, 1};
    m.action = a::kMotionHoverEnter;
    JAGE_CHECK(a::translate_motion(m, kWin, events) && events.size() == 1);
    JAGE_CHECK(events[0].type == T::PenHover && events[0].pointer_kind == p::PointerKind::Pen && events[0].x == 100.0f && events[0].y == 50.0f);
    JAGE_CHECK(events[0].pressure == 0.0f && std::fabs(events[0].tilt_x - 0.5f) < 1e-4f && std::fabs(events[0].tilt_y) < 1e-4f);

    events.clear();
    stylus.orientation = 0.0f;  // tip up => cap tilted 45 deg down (+y)
    m.action = a::kMotionHoverMove;
    JAGE_CHECK(a::translate_motion(m, kWin, events) && events.size() == 1);
    JAGE_CHECK(std::fabs(events[0].tilt_x) < 1e-4f && std::fabs(events[0].tilt_y - 0.5f) < 1e-4f);

    events.clear();
    m.action = a::kMotionHoverExit;
    JAGE_CHECK(a::translate_motion(m, kWin, events) && events.size() == 1 && events[0].type == T::PenLeave);

    // Eraser contact with historical move slices oldest to newest, touch major/minor radius and barrel button.
    events.clear();
    a::PointerSample hist[2];
    hist[0] = {4, 210.0f, 110.0f, 0.3f, a::kToolTypeEraser, 16.0f, 10.0f, kQuarterPi, 2.0f * kHalfPi};  // tip down => cap up (-y)
    hist[1] = {4, 220.0f, 120.0f, 0.6f, a::kToolTypeEraser, 20.0f, 12.0f, kQuarterPi, kHalfPi};         // tip right => cap left (-x)
    a::PointerSample cur{4, 230.0f, 130.0f, 0.9f, a::kToolTypeEraser, 24.0f, 16.0f, 0.0f, 0.0f};        // upright
    m.action = a::kMotionMove;
    m.button_state = a::kButtonStylusSecondary;
    m.pointers = {&cur, 1};
    m.history = hist;
    m.history_count = 2;
    JAGE_CHECK(a::translate_motion(m, kWin, events) && events.size() == 3);
    JAGE_CHECK(events[0].x == 105.0f && std::fabs(events[0].pressure - 0.3f) < 1e-5f && std::fabs(events[0].radius - 4.0f) < 1e-5f &&
               events[0].eraser && events[0].barrel && std::fabs(events[0].tilt_y + 0.5f) < 1e-4f);
    JAGE_CHECK(events[1].x == 110.0f && std::fabs(events[1].pressure - 0.6f) < 1e-5f && std::fabs(events[1].radius - 5.0f) < 1e-5f &&
               std::fabs(events[1].tilt_x + 0.5f) < 1e-4f);
    JAGE_CHECK(events[2].x == 115.0f && std::fabs(events[2].pressure - 0.9f) < 1e-5f && std::fabs(events[2].radius - 6.0f) < 1e-5f &&
               events[2].tilt_x == 0.0f && events[2].tilt_y == 0.0f);

    // Terminal UP zeros pressure and radius; non-finite contact pressure falls back to 1.0f; finger touch carries touchMajor radius.
    events.clear();
    m.history = {};
    m.history_count = 0;
    m.action = a::kMotionUp;
    JAGE_CHECK(a::translate_motion(m, kWin, events) && events.size() == 1 && events[0].type == T::TouchEnded && events[0].pressure == 0.0f && events[0].radius == 0.0f);

    events.clear();
    a::PointerSample finger{2, 80.0f, 60.0f, std::numeric_limits<float>::quiet_NaN(), a::kToolTypeFinger, 32.0f, 20.0f, 0.0f, 0.0f};
    m.source = a::kSourceTouchscreen;
    m.button_state = 0;
    m.action = a::kMotionDown;
    m.pointers = {&finger, 1};
    JAGE_CHECK(a::translate_motion(m, kWin, events) && events.size() == 1 && events[0].pointer_kind == p::PointerKind::Touch &&
               events[0].pressure == 1.0f && std::fabs(events[0].radius - 8.0f) < 1e-5f && !events[0].eraser);
}

JAGE_TEST(android, a_lift_and_a_cancel_reach_the_input_frame_at_their_own_positions_after_every_batched_sample) {
    std::vector<p::Event> out;
    (void)p::poll_events(out);
    // a fast swipe of finger 0 beside finger 1: a batch of two historical samples, then the lift far from the last move, then a cancel
    const std::array<a::PointerSample, 2> down{{{0, 200.0f, 300.0f}, {1, 600.0f, 300.0f}}};
    const std::array<a::PointerSample, 4> history{{{0, 300.0f, 320.0f}, {1, 600.0f, 310.0f}, {0, 400.0f, 340.0f}, {1, 600.0f, 320.0f}}};
    const std::array<a::PointerSample, 2> moved{{{0, 500.0f, 360.0f}, {1, 600.0f, 330.0f}}};
    const std::array<a::PointerSample, 2> lift{{{0, 900.0f, 450.0f}, {1, 610.0f, 340.0f}}};
    const std::array<a::PointerSample, 1> cancel{{{1, 640.0f, 380.0f}}};
    std::vector<p::Event> events;
    a::MotionInput m;
    m.scale = 2.0f;
    m.action = a::kMotionDown;
    m.pointers = std::span<const a::PointerSample>(down).first(1);
    JAGE_CHECK(a::translate_motion(m, kWin, events));
    m.action = a::kMotionPointerDown | (1 << a::kMotionPointerIndexShift);
    m.pointers = down;
    JAGE_CHECK(a::translate_motion(m, kWin, events));
    m.action = a::kMotionMove;
    m.pointers = moved;
    m.history = history;
    m.history_count = 2;
    JAGE_CHECK(a::translate_motion(m, kWin, events));
    m.history = {};
    m.history_count = 0;
    m.action = a::kMotionPointerUp;
    m.pointers = lift;
    JAGE_CHECK(a::translate_motion(m, kWin, events));
    m.action = a::kMotionCancel;
    m.pointers = cancel;
    JAGE_CHECK(a::translate_motion(m, kWin, events));
    for (const p::Event& e : events) p::backend::queue_event(e);
    (void)p::poll_events(out);
    const auto frame = p::frame_events();
    std::vector<float> finger0;
    for (const p::Event& e : frame) if (e.type == T::TouchMoved && e.touch == 0) finger0.push_back(e.x);
    JAGE_CHECK((finger0 == std::vector<float>{150.0f, 200.0f, 250.0f}));
    JAGE_CHECK(frame.size() == 10 && frame[8].type == T::TouchEnded && frame[8].touch == 0 && frame[8].x == 450.0f && frame[8].y == 225.0f);
    JAGE_CHECK(frame.size() == 10 && frame[9].type == T::TouchCancelled && frame[9].touch == 1 && frame[9].x == 320.0f && frame[9].y == 190.0f);
}

JAGE_TEST(android, persistent_data_moves_the_old_product_folder_once) {
    const jage::test::TempDir files("android-data");
    const std::string old = files.child("Old Product");
    JAGE_CHECK(p::create_directories(p::join(old, "settings")));
    JAGE_CHECK(p::write_text(p::join(old, "settings/stars"), "42"));
    JAGE_CHECK(p::write_text(p::join(old, "player.log"), "run"));
    const std::string path = a::persistent_directory(files.path(), "New Product");
    JAGE_CHECK(!path.empty());
    JAGE_CHECK(!p::exists(old));
    std::string text;
    JAGE_CHECK(p::read_text(p::join(path, "settings/stars"), text) && text == "42");
    JAGE_CHECK(p::canonical_path(path) == p::canonical_path(a::persistent_directory(p::canonical_path(files.path()), "Third Product")));
    JAGE_CHECK(p::create_directories(old));
    JAGE_CHECK(p::write_text(p::join(old, "untouched"), "old"));
    JAGE_CHECK(a::persistent_directory(files.path(), "Old Product") == path);
    JAGE_CHECK(p::exists(p::join(old, "untouched")));
}

JAGE_TEST(android, persistent_data_takes_the_folder_the_player_wrote_last_and_leaves_foreign_folders) {
    const jage::test::TempDir files("android-data-choice");
    JAGE_CHECK(p::create_directories(files.child("First")) && p::create_directories(files.child("Second")));
    JAGE_CHECK(p::write_text(files.child("First/player.log"), "older") && p::write_text(files.child("Second/player-prev.log"), "newer"));
    JAGE_CHECK(p::set_modified_time(files.child("First/player.log"), 1'000'000'000'000'000'000LL));
    JAGE_CHECK(p::set_modified_time(files.child("Second/player-prev.log"), 1'700'000'000'000'000'000LL));
    JAGE_CHECK(p::create_directories(files.child("datastore")) && p::write_text(files.child("datastore/library"), "foreign"));
    JAGE_CHECK(p::create_directories(files.child("sdk")) && p::write_text(files.child("sdk/preferences.json"), "{}"));
    JAGE_CHECK(p::write_text(files.child("sdk/run-state.json"), "{}") && p::write_text(files.child("sdk/graphics.json"), "{}"));
    const std::string path = a::persistent_directory(files.path(), "First");
    JAGE_CHECK(!path.empty() && p::exists(p::join(path, "player-prev.log")));
    JAGE_CHECK(p::exists(files.child("First/player.log")) && p::exists(files.child("datastore/library")) && p::exists(files.child("sdk/preferences.json")));
    JAGE_CHECK(!p::exists(files.child("Second")));
    const jage::test::TempDir foreign("android-data-foreign");
    JAGE_CHECK(p::create_directories(foreign.child("datastore")) && p::write_text(foreign.child("datastore/library"), "foreign"));
    const std::string fresh = a::persistent_directory(foreign.path(), "Product");
    JAGE_CHECK(!fresh.empty() && !p::exists(p::join(fresh, "library")) && p::exists(foreign.child("datastore/library")));
}

JAGE_TEST(android, persistent_data_takes_the_product_name_only_on_a_tie) {
    const jage::test::TempDir files("android-data-tie");
    JAGE_CHECK(p::create_directories(files.child("A")) && p::write_text(files.child("A/player.log"), "stale"));
    JAGE_CHECK(p::create_directories(files.child("B")) && p::write_text(files.child("B/player.log"), "current"));
    JAGE_CHECK(p::set_modified_time(files.child("A/player.log"), 1'000'000'000'000'000'000LL));
    JAGE_CHECK(p::set_modified_time(files.child("B/player.log"), 1'700'000'000'000'000'000LL));
    std::string text;
    const std::string path = a::persistent_directory(files.path(), "A");
    JAGE_CHECK(!path.empty() && p::read_text(p::join(path, "player.log"), text) && text == "current");
    JAGE_CHECK(p::exists(files.child("A/player.log")));
    const jage::test::TempDir tied("android-data-tied");
    JAGE_CHECK(p::create_directories(tied.child("A")) && p::write_text(tied.child("A/player.log"), "product"));
    JAGE_CHECK(p::create_directories(tied.child("B")) && p::write_text(tied.child("B/player.log"), "other"));
    JAGE_CHECK(p::set_modified_time(tied.child("A/player.log"), 1'700'000'000'000'000'000LL));
    JAGE_CHECK(p::set_modified_time(tied.child("B/player.log"), 1'700'000'000'000'000'000LL));
    const std::string tie = a::persistent_directory(tied.path(), "B");
    JAGE_CHECK(!tie.empty() && p::read_text(p::join(tie, "player.log"), text) && text == "other");
}

JAGE_TEST(android, persistent_data_ignores_the_default_name_as_a_product_and_follows_no_link) {
    const jage::test::TempDir files("android-data-default");
    JAGE_CHECK(p::create_directories(files.child("Game")) && p::write_text(files.child("Game/player.log"), "game"));
    JAGE_CHECK(p::create_directories(files.child("jage/installs")) && p::write_text(files.child("jage/player.log"), "failed start"));
    JAGE_CHECK(p::set_modified_time(files.child("Game/player.log"), 1'000'000'000'000'000'000LL));
    const std::string path = a::persistent_directory(files.path(), "jage");
    std::string text;
    JAGE_CHECK(!path.empty() && p::read_text(p::join(path, "player.log"), text) && text == "game");
    JAGE_CHECK(p::exists(files.child("jage/player.log")) && p::is_directory(files.child("jage/installs")));
    const jage::test::TempDir linked("android-data-link");
    JAGE_CHECK(p::create_directory_link(files.child("jage"), linked.child("Old")));
    const std::string own = a::persistent_directory(linked.path(), "Old");
    JAGE_CHECK(!own.empty() && !p::exists(p::join(own, "player.log")));
    JAGE_CHECK(p::exists(files.child("jage/player.log")));
    const jage::test::TempDir redirected("android-data-redirected");
    JAGE_CHECK(p::create_directory_link(path, redirected.child("jage-persistent")));
    JAGE_CHECK(a::persistent_directory(redirected.path(), "New").empty());
}

JAGE_TEST(android, persistent_data_keeps_the_cache_separate_and_requires_a_package_root) {
    const jage::test::TempDir files("android-data-cache");
    JAGE_CHECK(p::create_directories(files.child("cache")));
    JAGE_CHECK(p::write_text(files.child("cache/player.log"), "cached"));
    const std::string path = a::persistent_directory(files.path(), "Product");
    JAGE_CHECK(!path.empty() && p::is_directory(path));
    JAGE_CHECK(p::exists(files.child("cache/player.log")));
    JAGE_CHECK(!p::exists(p::join(path, "player.log")));
    JAGE_CHECK(a::persistent_directory({}, "Product").empty());
    JAGE_CHECK(a::persistent_directory(files.child("missing"), "Product").empty());
    const jage::test::TempDir conflict("android-data-conflict");
    JAGE_CHECK(p::write_text(conflict.child("jage-persistent"), "keep"));
    JAGE_CHECK(a::persistent_directory(conflict.path(), "Product").empty());
    std::string text;
    JAGE_CHECK(p::read_text(conflict.child("jage-persistent"), text) && text == "keep");
}

JAGE_TEST(android, persistent_data_retries_after_a_busy_migration_without_losing_the_source) {
    const jage::test::TempDir files("android-data-busy");
    JAGE_CHECK(p::create_directories(files.child("Old")));
    JAGE_CHECK(p::write_text(files.child("Old/player.log"), "saved"));
    p::FileLock lock;
    JAGE_CHECK(lock.acquire(files.child(".jage-persistent.lock")));
    JAGE_CHECK(a::persistent_directory(files.path(), "New").empty());
    JAGE_CHECK(p::exists(files.child("Old/player.log")));
    JAGE_CHECK(!p::exists(files.child("jage-persistent")));
    lock.release();
    const std::string path = a::persistent_directory(files.path(), "New");
    std::string text;
    JAGE_CHECK(!path.empty() && p::read_text(p::join(path, "player.log"), text) && text == "saved");
    JAGE_CHECK(!p::exists(files.child("Old")));
}

JAGE_TEST(android, persistent_data_keeps_engine_installs_when_migrating_a_product) {
    const jage::test::TempDir files("android-data-installs");
    JAGE_CHECK(p::create_directories(files.child("jage/installs")));
    JAGE_CHECK(p::write_text(files.child("jage/installs/release"), "verified"));
    JAGE_CHECK(p::create_directories(files.child("Old Product")));
    JAGE_CHECK(p::write_text(files.child("Old Product/player.log"), "42"));
    const std::string path = a::persistent_directory(files.path(), "New Product");
    std::string text;
    JAGE_CHECK(!path.empty() && p::read_text(p::join(path, "player.log"), text) && text == "42");
    JAGE_CHECK(p::read_text(files.child("jage/installs/release"), text) && text == "verified");
    JAGE_CHECK(!p::exists(files.child("Old Product")));
}

JAGE_TEST(android, persistent_data_moves_a_jage_products_data_without_moving_its_engine_installs) {
    const jage::test::TempDir files("android-data-shared");
    JAGE_CHECK(p::create_directories(files.child("jage/installs")));
    JAGE_CHECK(p::write_text(files.child("jage/installs/release"), "verified"));
    JAGE_CHECK(p::write_text(files.child("jage/preferences.json"), "saved") && p::write_text(files.child("jage/player.log"), "run"));
    const std::string path = a::persistent_directory(files.path(), "Renamed");
    std::string text;
    JAGE_CHECK(!path.empty() && p::read_text(p::join(path, "preferences.json"), text) && text == "saved");
    JAGE_CHECK(!p::exists(files.child("jage/preferences.json")));
    JAGE_CHECK(p::read_text(files.child("jage/installs/release"), text) && text == "verified");
    JAGE_CHECK(a::persistent_directory(files.path(), "Again") == path);
    JAGE_CHECK(!p::exists(files.child(".jage-persistent-migration")));
}

JAGE_TEST(android, persistent_data_finishes_an_interrupted_shared_folder_migration) {
    const jage::test::TempDir files("android-data-interrupted");
    JAGE_CHECK(p::create_directories(files.child("jage/installs")));
    JAGE_CHECK(p::write_text(files.child("jage/preferences.json"), "saved"));
    JAGE_CHECK(p::create_directories(files.child(".jage-persistent-migration/settings")));
    JAGE_CHECK(p::write_text(files.child(".jage-persistent-migration/settings/stars"), "42"));
    const std::string path = a::persistent_directory(files.path(), "Renamed");
    std::string text;
    JAGE_CHECK(!path.empty() && p::read_text(p::join(path, "preferences.json"), text) && text == "saved");
    JAGE_CHECK(p::read_text(p::join(path, "settings/stars"), text) && text == "42");
    JAGE_CHECK(p::is_directory(files.child("jage/installs")));
    JAGE_CHECK(!p::exists(files.child(".jage-persistent-migration")));
}

// player.android_data_folder: a folder an earlier release named stays where it is, and one without the setting takes the present name with its saves
JAGE_TEST(android, persistent_data_keeps_a_folder_the_project_names_and_renames_it_without_the_setting) {
    const jage::test::TempDir files("android-data-named");
    JAGE_CHECK(p::create_directories(files.child("game-persistent")) && p::write_text(files.child("game-persistent/player.log"), "run") && p::write_text(files.child("game-persistent/save"), "42"));
    const std::string kept = a::persistent_directory(files.path(), "Game", nullptr, "game-persistent");
    std::string text;
    JAGE_CHECK(!kept.empty() && p::file_name(kept) == "game-persistent" && p::read_text(p::join(kept, "save"), text) && text == "42" && !p::exists(files.child("jage-persistent")));
    const std::string moved = a::persistent_directory(files.path(), "Game");
    JAGE_CHECK(p::file_name(moved) == p::kPersistentFolder && p::read_text(p::join(moved, "save"), text) && text == "42" && !p::exists(files.child("game-persistent")));
    for (const char* bad : {"", ".hidden", "a/b", "..", "cache", "a b"}) JAGE_CHECK(!p::valid_android_data_folder(bad));
    JAGE_CHECK(p::valid_android_data_folder("jage-persistent") && p::valid_android_data_folder("Game_1.0"));
}


JAGE_TEST(android, fonts_xml_parses_variable_weight_and_separate_bold_files) {
    const auto all_exist = [](std::string_view) -> bool { return true; };
    const auto none_exist = [](std::string_view) -> bool { return false; };
    const char* const variable_xml = R"xml(<?xml version="1.0" encoding="utf-8"?>
<familyset version="23">
    <family name="sans-serif">
        <font weight="400" style="normal">Roboto-Regular.ttf
          <axis tag="ital" stylevalue="0" />
          <axis tag="wdth" stylevalue="100" />
          <axis tag="wght" stylevalue="400" />
        </font>
        <font weight="700" style="normal">Roboto-Regular.ttf
          <axis tag="ital" stylevalue="0" />
          <axis tag="wdth" stylevalue="100" />
          <axis tag="wght" stylevalue="700" />
        </font>
    </family>
</familyset>)xml";
    p::SystemFont sys;
    JAGE_CHECK(p::parse_android_fonts_xml(variable_xml, "/system/fonts", sys, all_exist));
    JAGE_CHECK(sys.family == "sans-serif" && sys.regular == "/system/fonts/Roboto-Regular.ttf" && sys.bold.empty());
    JAGE_CHECK(sys.regular_weight == 400.0f && sys.bold_weight == 700.0f && !sys.optical_size && !sys.apply_tracking);
    JAGE_CHECK(!p::parse_android_fonts_xml(variable_xml, "/system/fonts", sys, none_exist));

    const char* const legacy_xml = R"xml(<familyset version="21">
    <family name="sans-serif">
        <font weight="400" style="normal">Roboto-Regular.ttf</font>
        <font weight="700" style="normal">Roboto-Bold.ttf</font>
    </family>
</familyset>)xml";
    JAGE_CHECK(p::parse_android_fonts_xml(legacy_xml, "/system/fonts", sys, all_exist));
    JAGE_CHECK(sys.regular == "/system/fonts/Roboto-Regular.ttf" && sys.bold == "/system/fonts/Roboto-Bold.ttf" && sys.bold_weight == 0.0f);
    JAGE_CHECK(!p::parse_android_fonts_xml("<familyset></familyset>", "/system/fonts", sys, all_exist));
}
