// Joysticks and the touch slots: the input core, and each backend's claim rule on a stand-in device (manual 04, "Joysticks" and "Touch slots").
#include <array>
#include <cmath>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "android_gamepad.hpp"
#include "controller_map.hpp"
#include "joystick_translate.hpp"
#include "linux_gamepad_translate.hpp"
#include "jage/platform/backend.hpp"
#include "jage/platform/inject.hpp"
#include "jage/platform/pointer.hpp"
#include "jage/platform/window.hpp"
#include "jage/test/test.hpp"

namespace p = jage::platform;
namespace j = jage::platform::joystick;
namespace a = jage::platform::android;

namespace {

void poll_at(std::int64_t timestamp) {
    p::set_input_timestamp(timestamp);
    std::vector<p::Event> events;
    (void)p::poll_events(events);
}

void clear_input() {
    p::reset_injected_input();
    for (std::uint32_t i = 0; i < p::kMaxJoysticks; ++i) p::backend::set_joystick(i, p::JoystickState{});
    poll_at(0);
    poll_at(0);
    (void)p::pointer_count(0);
}

bool slot_id(std::uint32_t slot, std::uint64_t& id) {
    p::PointerState s;
    if (!p::pointer_at_slot(0, slot, 200, 100, 1, s)) return false;
    id = s.id;
    return true;
}

bool primary(p::PointerState& s) { return p::primary_pointer(0, 200, 100, 1, s); }

}  // namespace

JAGE_TEST(input, a_joystick_reports_its_axes_and_one_edge_per_button_change) {
    clear_input();
    p::JoystickState s;
    s.connected = true;
    s.stick_x = 0.5f;
    s.stick_y = -0.25f;
    s.z = 1.0f;
    s.twist = -1.0f;
    s.hat_x = 1.0f;
    s.hat_y = -1.0f;
    s.buttons[0] = true;
    s.buttons[15] = true;
    p::backend::set_joystick(2, s);
    poll_at(1);
    const p::JoystickState got = p::joystick_snapshot(2);
    JAGE_CHECK(got.connected && got.stick_x == 0.5f && got.stick_y == -0.25f && got.z == 1.0f && got.twist == -1.0f);
    JAGE_CHECK(got.hat_x == 1.0f && got.hat_y == -1.0f && got.buttons[0] && got.buttons[15] && !got.buttons[1]);
    JAGE_CHECK(p::joystick_pressed(2, 0) && p::joystick_pressed(2, 15) && !p::joystick_pressed(2, 1) && !p::joystick_released(2, 0));
    JAGE_CHECK(!p::joystick_snapshot(0).connected && !p::joystick_pressed(0, 0));
    poll_at(2);
    JAGE_CHECK(!p::joystick_pressed(2, 0) && p::joystick_snapshot(2).buttons[0]);
    s.buttons[0] = false;
    p::backend::set_joystick(2, s);
    poll_at(3);
    JAGE_CHECK(p::joystick_released(2, 0) && !p::joystick_released(2, 15) && !p::joystick_snapshot(2).buttons[0]);
    JAGE_CHECK(!p::joystick_snapshot(p::kMaxJoysticks).connected && !p::joystick_pressed(2, p::kMaxJoystickButtons));
    clear_input();
}

JAGE_TEST(input, a_virtual_joystick_takes_the_highest_free_slot_and_leaves_with_the_reset) {
    clear_input();
    p::JoystickState hardware;
    hardware.connected = true;
    p::backend::set_joystick(p::kMaxJoysticks - 1, hardware);
    poll_at(1);
    const std::uint32_t slot = p::add_virtual_joystick();
    JAGE_CHECK(slot == p::kMaxJoysticks - 2);
    poll_at(2);
    JAGE_CHECK(p::joystick_snapshot(slot).connected);
    p::JoystickState s;
    s.stick_x = 2.0f;
    s.buttons[3] = true;
    JAGE_CHECK(p::inject_joystick_state(slot, s));
    JAGE_CHECK(!p::inject_joystick_state(p::kMaxJoysticks - 1, s));
    JAGE_CHECK(!p::inject_joystick_state(0, s));
    poll_at(3);
    JAGE_CHECK(p::joystick_snapshot(slot).stick_x == 1.0f && p::joystick_pressed(slot, 3));
    p::reset_injected_input();
    poll_at(4);
    JAGE_CHECK(!p::joystick_snapshot(slot).connected && p::joystick_released(slot, 3));
    JAGE_CHECK(p::joystick_snapshot(p::kMaxJoysticks - 1).connected);
    clear_input();
}

JAGE_TEST(pointers, a_finger_keeps_the_lowest_free_slot_from_landing_through_the_poll_it_lifts_in) {
    clear_input();
    p::inject_touch(0, p::TouchPhase::Began, 70, 10, 10);
    p::inject_touch(0, p::TouchPhase::Began, 71, 20, 10);
    p::inject_touch(0, p::TouchPhase::Began, 72, 30, 10);
    poll_at(100);
    std::uint64_t id = 0;
    JAGE_CHECK(slot_id(0, id) && id == 70);
    JAGE_CHECK(slot_id(1, id) && id == 71);
    JAGE_CHECK(slot_id(2, id) && id == 72);
    JAGE_CHECK(!slot_id(3, id) && !slot_id(p::kMaxTouches, id));
    p::inject_touch(0, p::TouchPhase::Ended, 70, 10, 10);
    poll_at(200);
    p::PointerState s;
    JAGE_CHECK(p::pointer_at_slot(0, 0, 200, 100, 1, s) && s.id == 70 && s.phase == p::TouchPhase::Ended);
    JAGE_CHECK(slot_id(1, id) && id == 71);
    p::inject_touch(0, p::TouchPhase::Began, 73, 40, 10);
    poll_at(300);
    JAGE_CHECK(slot_id(0, id) && id == 73);
    JAGE_CHECK(slot_id(1, id) && id == 71);
    JAGE_CHECK(slot_id(2, id) && id == 72);
    clear_input();
    JAGE_CHECK(!slot_id(0, id) && !slot_id(1, id));
}

JAGE_TEST(pointers, the_primary_touch_passes_to_a_finger_landing_in_the_poll_the_old_one_lifts_in) {
    clear_input();
    p::PointerState s;
    JAGE_CHECK(!primary(s));
    p::inject_touch(0, p::TouchPhase::Began, 80, 10, 10);
    p::inject_touch(0, p::TouchPhase::Began, 81, 50, 10);
    poll_at(100);
    JAGE_CHECK(primary(s) && s.id == 80 && s.phase == p::TouchPhase::Began);
    p::inject_touch(0, p::TouchPhase::Ended, 80, 10, 10);
    p::inject_touch(0, p::TouchPhase::Began, 82, 90, 10);
    poll_at(200);
    JAGE_CHECK(primary(s) && s.id == 80 && s.phase == p::TouchPhase::Ended);
    poll_at(300);
    JAGE_CHECK(primary(s) && s.id == 82);
    p::inject_touch(0, p::TouchPhase::Ended, 82, 90, 10);
    poll_at(400);
    JAGE_CHECK(primary(s) && s.id == 82 && s.phase == p::TouchPhase::Ended);
    poll_at(500);
    JAGE_CHECK(!primary(s));
    p::inject_touch(0, p::TouchPhase::Moved, 81, 55, 10);
    poll_at(600);
    JAGE_CHECK(!primary(s));
    p::inject_touch(0, p::TouchPhase::Began, 83, 20, 20);
    poll_at(700);
    JAGE_CHECK(primary(s) && s.id == 83);
    clear_input();
}

JAGE_TEST(pointers, the_primary_touch_lifts_as_a_tap_only_in_time_and_in_place) {
    clear_input();
    p::PointerState s;
    p::inject_touch(0, p::TouchPhase::Began, 90, 10, 10);
    poll_at(1'000'000);
    JAGE_CHECK(primary(s) && !s.tap);
    p::inject_touch(0, p::TouchPhase::Ended, 90, 14, 10);
    poll_at(1'000'000 + p::kTapNs);
    JAGE_CHECK(primary(s) && s.tap);
    poll_at(2 * p::kTapNs);
    JAGE_CHECK(!primary(s));

    p::inject_touch(0, p::TouchPhase::Began, 91, 10, 10);
    poll_at(10 * p::kTapNs);
    p::inject_touch(0, p::TouchPhase::Ended, 91, 10, 10);
    poll_at(11 * p::kTapNs + 1);
    JAGE_CHECK(primary(s) && !s.tap);
    poll_at(12 * p::kTapNs);

    p::inject_touch(0, p::TouchPhase::Began, 92, 10, 10);
    poll_at(20 * p::kTapNs);
    p::inject_touch(0, p::TouchPhase::Moved, 92, 10 + p::kTapTravel + 1, 10);
    p::inject_touch(0, p::TouchPhase::Moved, 92, 10, 10);
    p::inject_touch(0, p::TouchPhase::Ended, 92, 10, 10);
    poll_at(20 * p::kTapNs + 1000);
    JAGE_CHECK(primary(s) && !s.tap);
    poll_at(21 * p::kTapNs);

    p::inject_touch(0, p::TouchPhase::Began, 93, 10, 10);
    poll_at(30 * p::kTapNs);
    p::inject_touch(0, p::TouchPhase::Cancelled, 93, 10, 10);
    poll_at(30 * p::kTapNs + 1000);
    JAGE_CHECK(primary(s) && !s.tap);
    poll_at(31 * p::kTapNs);

    p::inject_touch(0, p::TouchPhase::Began, 94, 10, 10);
    poll_at(40 * p::kTapNs);
    p::inject_touch(0, p::TouchPhase::Ended, 94, 10 + p::kTapTravel + 1, 10);
    poll_at(40 * p::kTapNs + 1000);
    JAGE_CHECK(primary(s) && !s.tap && s.phase == p::TouchPhase::Ended);
    clear_input();
}

JAGE_TEST(pointers, a_finger_landing_with_the_lifted_primarys_id_in_the_same_poll_leaves_the_lift_and_the_tap_readable) {
    clear_input();
    p::PointerState s;
    p::inject_touch(0, p::TouchPhase::Began, 0, 10, 10);
    poll_at(1'000'000);
    JAGE_CHECK(primary(s) && s.id == 0 && s.phase == p::TouchPhase::Began);
    p::inject_touch(0, p::TouchPhase::Ended, 0, 12, 10);
    p::inject_touch(0, p::TouchPhase::Began, 0, 80, 40);
    p::inject_touch(0, p::TouchPhase::Moved, 0, 120, 40);
    poll_at(2'000'000);
    JAGE_CHECK(primary(s) && s.id == 0 && s.phase == p::TouchPhase::Ended && s.tap && s.x == 12.0f && s.y == 10.0f && s.pressure == 0.0f);
    poll_at(3'000'000);
    JAGE_CHECK(primary(s) && s.id == 0 && !s.tap && s.x == 120.0f && s.phase != p::TouchPhase::Ended);
    p::inject_touch(0, p::TouchPhase::Ended, 0, 120, 40);
    poll_at(4'000'000);
    JAGE_CHECK(primary(s) && s.phase == p::TouchPhase::Ended && !s.tap);
    poll_at(5'000'000);
    JAGE_CHECK(!primary(s));
    clear_input();
}

JAGE_TEST(input, names_sort_as_a_person_counts_and_a_device_keeps_its_slot) {
    JAGE_CHECK(j::natural_less("Button 2", "Button 10") && !j::natural_less("Button 10", "Button 2"));
    JAGE_CHECK(j::natural_less("Button 9", "Button 10") && j::natural_less("Axis 1", "Button 0"));
    JAGE_CHECK(j::natural_less("Button 2", "Button 2 A") && !j::natural_less("Button 2", "Button 2"));
    JAGE_CHECK(j::natural_less("Button 02", "Button 3") && j::natural_less("Button 02", "Button 2") != j::natural_less("Button 2", "Button 02"));
    j::Slots slots;
    JAGE_CHECK(slots.take(40) == 0 && slots.take(41) == 1 && slots.take(40) == 0);
    JAGE_CHECK(slots.release(40) == 0 && slots.find(40) == p::kNoJoystick && slots.take(42) == 0 && slots.find(41) == 1);
    for (std::uint64_t key = 100; key < 100 + p::kMaxJoysticks - 2; ++key) JAGE_CHECK(slots.take(key) != p::kNoJoystick);
    JAGE_CHECK(slots.take(999) == p::kNoJoystick && slots.release(999) == p::kNoJoystick);
}

JAGE_TEST(apple_classes, a_joysticks_elements_are_laid_out_in_natural_name_order) {
    const std::array<std::string_view, 3> pads = {"Direction Pad 2", "Direction Pad 10", "Direction Pad 1"};
    const std::array<j::AppleElement, 4> axes = {j::AppleElement{"Axis 10", false}, {"Axis 2", false}, {"Direction Pad 1 X Axis", true}, {"Axis 1", false}};
    std::array<j::AppleElement, 20> buttons;
    static constexpr std::string_view kNames[20] = {"Button 10", "Button 2", "Button 1", "Button 11", "Button 3", "Button 12", "Button 4",
                                                    "Button 13", "Button 5", "Button 14", "Button 6", "Button 15", "Button 7", "Button 16",
                                                    "Button 8", "Button 17", "Button 9", "Button 18", "Button 19", "Direction Pad 1 Up"};
    for (std::size_t i = 0; i < buttons.size(); ++i) buttons[i] = j::AppleElement{kNames[i], i == 19};
    const j::AppleLayout with_pads = j::apple_layout(pads, axes, buttons);
    JAGE_CHECK(with_pads.stick == 2 && with_pads.hat == 0);
    JAGE_CHECK(with_pads.stick_x == -1 && with_pads.stick_y == -1 && with_pads.z == 3 && with_pads.twist == 1);
    JAGE_CHECK(with_pads.button_count == p::kMaxJoystickButtons);
    JAGE_CHECK(with_pads.buttons[0] == 2 && with_pads.buttons[1] == 1 && with_pads.buttons[2] == 4 && with_pads.buttons[9] == 0 && with_pads.buttons[15] == 13);
    const j::AppleLayout bare = j::apple_layout({}, axes, std::span<const j::AppleElement>(buttons.data(), 2));
    JAGE_CHECK(bare.stick == -1 && bare.hat == -1 && bare.stick_x == 3 && bare.stick_y == 1 && bare.z == 0 && bare.twist == -1);
    JAGE_CHECK(bare.button_count == 2 && bare.buttons[0] == 1 && bare.buttons[1] == 0 && bare.buttons[2] == -1);
}

JAGE_TEST(input, on_windows_a_claimed_pad_is_a_gamepad_only_and_any_other_stick_a_joystick) {
    const std::array<j::UsbId, 2> pads = {j::UsbId{0x045E, 0x028E}, j::UsbId{0x045E, 0x02EA}};
    const j::UsbId pad{0x045E, 0x028E}, stick{0x044F, 0xB10A};
    JAGE_CHECK(!j::win32_is_joystick(pad, pads));
    JAGE_CHECK(j::win32_is_joystick(stick, pads) && j::win32_is_joystick(stick, {}));

    j::Win32Sample sample;
    sample.x = {65535, 0, 65535, true};
    sample.y = {0, 0, 65535, true};
    sample.z = {0, 0, 255, true};
    sample.r = {512, 0, 1023, false};
    sample.buttons = 0x8001u | 0x10000u;
    sample.pov = 4500;
    sample.has_pov = true;
    p::JoystickState s = j::win32_translate(sample);
    JAGE_CHECK(s.connected && s.stick_x == 1.0f && s.stick_y == 1.0f && s.z == -1.0f && s.twist == 0.0f);
    JAGE_CHECK(s.hat_x == 1.0f && s.hat_y == 1.0f && s.buttons[0] && s.buttons[15] && !s.buttons[1]);
    sample.pov = 27000;
    s = j::win32_translate(sample);
    JAGE_CHECK(s.hat_x == -1.0f && s.hat_y == 0.0f);
    sample.pov = 35999;
    s = j::win32_translate(sample);
    JAGE_CHECK(s.hat_x == 0.0f && s.hat_y == 1.0f);
    sample.pov = 0xFFFF;
    s = j::win32_translate(sample);
    JAGE_CHECK(s.hat_x == 0.0f && s.hat_y == 0.0f);
    sample.pov = 0;
    sample.has_pov = false;
    sample.x = {5, 5, 5, true};
    sample.y = {0, 0, 0, false};
    s = j::win32_translate(sample);
    JAGE_CHECK(s.hat_y == 0.0f && s.stick_x == 0.0f && s.stick_y == 0.0f && !std::signbit(s.stick_y));
}

JAGE_TEST(android, a_pad_is_a_gamepad_only_and_a_stick_no_row_names_a_joystick) {
    a::PadDescriptor stick;
    stick.device = 9;
    stick.sources = a::kSourceJoystick;
    stick.vendor = 0x1234;
    stick.product = 0xB10A;
    a::PadDescriptor pad = stick, half_pad = stick, keyboard = stick;
    pad.sources = half_pad.sources = a::kSourceGamepad | a::kSourceJoystick;
    pad.has_south = true;
    keyboard.sources = 0x101;
    JAGE_CHECK(!a::pad_claims(stick) && a::is_joystick(stick));
    JAGE_CHECK(a::pad_claims(pad) && !a::is_joystick(pad));
    JAGE_CHECK(!a::pad_claims(half_pad) && a::is_joystick(half_pad));
    JAGE_CHECK(!a::pad_claims(keyboard) && !a::is_joystick(keyboard));
    std::string issue;
    JAGE_CHECK(p::controller_map::set_project_rows("android 1234:b10a a:b20,leftx:a0,lefty:a1\n", issue) == 1);
    JAGE_CHECK(a::pad_claims(stick) && !a::is_joystick(stick));
    (void)p::controller_map::set_project_rows({}, issue);

    a::JoystickTracker tracker;
    JAGE_CHECK(a::admit_joystick(tracker, 8) == 0 && tracker.states[0].connected);
    JAGE_CHECK(a::admit_joystick(tracker, 9) == 1 && a::admit_joystick(tracker, 8) == 0);

    a::PadMotion motion;
    motion.device = 9;
    motion.axes[a::kSlotX] = 0.5f;
    motion.axes[a::kSlotY] = 0.25f;
    motion.axes[a::kSlotZ] = -1.0f;
    motion.axes[a::kSlotRz] = 2.0f;
    motion.hat_x = -1.0f;
    motion.hat_y = -1.0f;
    JAGE_CHECK(a::joystick_motion(tracker, motion) == 1);
    const p::JoystickState& s = tracker.states[1];
    JAGE_CHECK(s.stick_x == 0.5f && s.stick_y == -0.25f && s.z == -1.0f && s.twist == 1.0f && s.hat_x == -1.0f && s.hat_y == 1.0f);
    motion.axes[a::kSlotZ] = motion.axes[a::kSlotRz] = 0.0f;
    motion.axes[a::kSlotThrottle] = 0.75f;
    motion.axes[a::kSlotRudder] = -0.5f;
    JAGE_CHECK(a::joystick_motion(tracker, motion) == 1 && s.z == 0.75f && s.twist == -0.5f);
    motion.device = 7;
    JAGE_CHECK(a::joystick_motion(tracker, motion) == p::kNoJoystick);

    JAGE_CHECK(a::joystick_key(tracker, {9, a::kPadKey1, true}) == 1 && s.buttons[0]);
    JAGE_CHECK(a::joystick_key(tracker, {9, a::kPadKey16, true}) == 1 && s.buttons[15]);
    JAGE_CHECK(a::joystick_key(tracker, {9, a::kPadKey1, false}) == 1 && !s.buttons[0]);
    JAGE_CHECK(a::joystick_key(tracker, {9, a::kPadKeyA, true}) == p::kNoJoystick && a::joystick_key(tracker, {7, a::kPadKey1, true}) == p::kNoJoystick);

    // a stick that left frees its slot, and the next one starts at rest
    JAGE_CHECK(a::release_joystick(tracker, 7) == p::kNoJoystick && a::release_joystick(tracker, 9) == 1 && !tracker.states[1].connected);
    JAGE_CHECK(a::admit_joystick(tracker, 10) == 1 && s.connected && !s.buttons[15] && s.z == 0.0f);
    for (std::int32_t id = 100; id < 100 + static_cast<std::int32_t>(p::kMaxJoysticks) - 2; ++id) JAGE_CHECK(a::admit_joystick(tracker, id) != p::kNoJoystick);
    JAGE_CHECK(a::admit_joystick(tracker, 200) == p::kNoJoystick);
}

JAGE_TEST(linux_gamepad, a_flight_stick_is_the_gamepad_backends_so_linux_lists_no_joystick) {
    jage::platform::linux_evdev::DeviceDescriptor stick;
    stick.has_ev_key = true;
    stick.has_ev_abs = true;
    stick.has_joystick_buttons = true;
    stick.abs_x = {0, 1023, 512, true};
    stick.abs_y = {0, 1023, 512, true};
    stick.abs_rz = {0, 255, 128, true};
    stick.abs_hat0x = {-1, 1, 0, true};
    stick.abs_hat0y = {-1, 1, 0, true};
    JAGE_CHECK(jage::platform::linux_evdev::is_gamepad_device(stick));
    clear_input();
    JAGE_CHECK(!p::joystick_snapshot(0).connected);
}
