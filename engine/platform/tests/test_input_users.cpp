#include "jage/platform/input_users.hpp"

#include <cmath>
#include <cstdio>
#include <vector>

#include "alloc_hook.hpp"
#include "gamepad_sink.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/timing.hpp"
#include "jage/platform/inject.hpp"
#include "jage/platform/time.hpp"
#include "jage/test/test.hpp"

namespace {
namespace p = jage::platform;

p::UserActionMap make_game_map() noexcept {
    p::UserActionMap m;
    (void)m.add_action("Jump", p::UserActionKind::Button);
    (void)m.bind("Jump", p::UserBinding::from_gamepad_button(p::GamepadButton::A));
    (void)m.bind("Jump", p::UserBinding::from_key(p::Key::Space));
    (void)m.add_action("Fire", p::UserActionKind::Button);
    (void)m.bind("Fire", p::UserBinding::from_gamepad_button(p::GamepadButton::RightBumper));
    (void)m.bind("Fire", p::UserBinding::from_mouse_button(p::MouseButton::Left));
    (void)m.add_action("MoveX", p::UserActionKind::Axis);
    (void)m.bind("MoveX", p::UserBinding::from_gamepad_axis(p::GamepadAxis::LeftX));
    (void)m.bind("MoveX", p::UserBinding::from_key_axis(p::Key::A, p::Key::D));
    (void)m.add_action("LookX", p::UserActionKind::Axis);
    (void)m.bind("LookX", p::UserBinding::from_mouse_delta_x());
    (void)m.add_action("LookY", p::UserActionKind::Axis);
    (void)m.bind("LookY", p::UserBinding::from_mouse_delta_y());
    return m;
}

bool saw_event(std::span<const p::InputUserEvent> evs, p::InputUserEventKind kind, std::uint32_t user_id = p::kNoInputUser,
               p::JoinRejectReason reject = p::JoinRejectReason::None) noexcept {
    for (const p::InputUserEvent& e : evs) {
        if (e.kind != kind) continue;
        if (user_id != p::kNoInputUser && e.user_id != user_id) continue;
        if (kind == p::InputUserEventKind::JoinRejected && reject != p::JoinRejectReason::None && e.reject_reason != reject)
            continue;
        return true;
    }
    return false;
}

JAGE_TEST(input_users, two_virtual_pads_join_reject_duplicate_isolate_bindings_recover_and_rejoin) {
    std::vector<p::Event> events;
    p::reset_injected_input();
    (void)p::poll_events(events);

    const std::uint32_t pad0 = p::add_virtual_gamepad(p::DeviceClass::GamepadLetters);
    const std::uint32_t pad1 = p::add_virtual_gamepad(p::DeviceClass::GamepadShapes);
    JAGE_CHECK(pad0 != p::kNoGamepad && pad1 != p::kNoGamepad && pad0 != pad1);
    (void)p::poll_events(events);

    p::InputUserManager mgr;
    mgr.set_template_map(make_game_map());

    // User 1 joins on pad0 South press; join press does not fire an in-game Jump press edge on the join frame.
    p::GamepadState p0_a{};
    p0_a.buttons[static_cast<int>(p::GamepadButton::A)] = true;
    JAGE_CHECK(p::inject_gamepad_state(pad0, p0_a));
    (void)p::poll_events(events);
    mgr.update(events);
    const p::InputUser* u0 = mgr.user_for_gamepad(pad0);
    JAGE_CHECK(u0 != nullptr && mgr.user_count() == 1);
    JAGE_CHECK(u0->index == 0 && u0->device_class == p::DeviceClass::GamepadLetters);
    JAGE_CHECK(std::string_view(u0->scheme_name) == "Gamepad");
    JAGE_CHECK(saw_event(mgr.events(), p::InputUserEventKind::Joined, u0->id));
    JAGE_CHECK(!u0->actions.action("Jump")->was_pressed);
    const std::uint32_t u0_id = u0->id;

    // Release pad0 and join User 2 on pad1 Start press.
    p::GamepadState p1_start{};
    p1_start.buttons[static_cast<int>(p::GamepadButton::Start)] = true;
    JAGE_CHECK(p::inject_gamepad_state(pad0, p::GamepadState{}));
    JAGE_CHECK(p::inject_gamepad_state(pad1, p1_start));
    (void)p::poll_events(events);
    mgr.update(events);
    const p::InputUser* u1 = mgr.user_for_gamepad(pad1);
    JAGE_CHECK(u1 != nullptr && mgr.user_count() == 2);
    JAGE_CHECK(u1->index == 1 && u1->id != u0_id && u1->device_class == p::DeviceClass::GamepadShapes);
    JAGE_CHECK(saw_event(mgr.events(), p::InputUserEventKind::Joined, u1->id));
    const std::uint32_t u1_id = u1->id;

    // A second join button press on already-paired pad0 is rejected, and explicit join on pad1 is rejected.
    JAGE_CHECK(p::inject_gamepad_state(pad0, p0_a));
    JAGE_CHECK(p::inject_gamepad_state(pad1, p::GamepadState{}));
    (void)p::poll_events(events);
    mgr.update(events);
    JAGE_CHECK(mgr.user_count() == 2);
    JAGE_CHECK(saw_event(mgr.events(), p::InputUserEventKind::JoinRejected, u0_id, p::JoinRejectReason::AlreadyPaired));
    JAGE_CHECK(mgr.user_by_id(u0_id)->actions.action("Jump")->was_pressed);
    JAGE_CHECK(!mgr.user_by_id(u1_id)->actions.action("Jump")->pressed);

    p::JoinRejectReason explicit_reason = p::JoinRejectReason::None;
    JAGE_CHECK(mgr.join_gamepad(pad1, &explicit_reason) == p::kNoInputUser);
    JAGE_CHECK(explicit_reason == p::JoinRejectReason::AlreadyPaired);

    // Rebind u0's Jump to East (B) and verify u1 still uses South (A) independently.
    mgr.set_joining_enabled(false);
    JAGE_CHECK(mgr.user_by_id(u0_id)->actions.set_binding("Jump", 0, p::UserBinding::from_gamepad_button(p::GamepadButton::B)));
    JAGE_CHECK(p::inject_gamepad_state(pad0, p::GamepadState{}));
    JAGE_CHECK(p::inject_gamepad_state(pad1, p::GamepadState{}));
    (void)p::poll_events(events);
    mgr.update(events);

    p::GamepadState p0_b{};
    p0_b.buttons[static_cast<int>(p::GamepadButton::B)] = true;
    p0_b.axes[static_cast<int>(p::GamepadAxis::LeftX)] = 0.75f;
    p::GamepadState p1_a{};
    p1_a.buttons[static_cast<int>(p::GamepadButton::A)] = true;
    p1_a.axes[static_cast<int>(p::GamepadAxis::LeftX)] = -0.60f;
    JAGE_CHECK(p::inject_gamepad_state(pad0, p0_b));
    JAGE_CHECK(p::inject_gamepad_state(pad1, p1_a));
    (void)p::poll_events(events);
    mgr.update(events);
    JAGE_CHECK(mgr.user_by_id(u0_id)->actions.action("Jump")->was_pressed);
    JAGE_CHECK(mgr.user_by_id(u1_id)->actions.action("Jump")->was_pressed);
    JAGE_CHECK(mgr.user_by_id(u0_id)->actions.action("MoveX")->value > 0.5f);
    JAGE_CHECK(mgr.user_by_id(u1_id)->actions.action("MoveX")->value < -0.4f);

    // Press old binding A on pad0 and new u0 binding B on pad1: neither should trigger Jump.
    JAGE_CHECK(p::inject_gamepad_state(pad0, p0_a));
    JAGE_CHECK(p::inject_gamepad_state(pad1, p0_b));
    (void)p::poll_events(events);
    mgr.update(events);
    JAGE_CHECK(!mgr.user_by_id(u0_id)->actions.action("Jump")->pressed);
    JAGE_CHECK(!mgr.user_by_id(u1_id)->actions.action("Jump")->pressed);

    // Unplug pad0: u0 receives DeviceLost (and reads neutral) while u1 keeps receiving its own pad1 actions.
    p::remove_virtual_gamepad(pad0);
    JAGE_CHECK(p::inject_gamepad_state(pad1, p1_a));
    (void)p::poll_events(events);
    mgr.update(events);
    JAGE_CHECK(saw_event(mgr.events(), p::InputUserEventKind::DeviceLost, u0_id));
    JAGE_CHECK(!saw_event(mgr.events(), p::InputUserEventKind::DeviceLost, u1_id));
    JAGE_CHECK(mgr.user_by_id(u0_id)->device_lost && mgr.user_by_id(u0_id)->gamepad_slot == p::kNoGamepad);
    JAGE_CHECK(!mgr.user_by_id(u0_id)->actions.action("Jump")->pressed);
    JAGE_CHECK(!mgr.user_by_id(u1_id)->device_lost && mgr.user_by_id(u1_id)->actions.action("Jump")->was_pressed);

    // Reconnect virtual pad: u0 regains it with its rebound Jump intact, u1 unaffected.
    const std::uint32_t pad0_back = p::add_virtual_gamepad(p::DeviceClass::GamepadLetters);
    JAGE_CHECK(pad0_back != p::kNoGamepad);
    (void)p::poll_events(events);
    mgr.update(events);
    JAGE_CHECK(saw_event(mgr.events(), p::InputUserEventKind::DeviceRegained, u0_id));
    JAGE_CHECK(!saw_event(mgr.events(), p::InputUserEventKind::DeviceRegained, u1_id));
    JAGE_CHECK(!mgr.user_by_id(u0_id)->device_lost && mgr.user_by_id(u0_id)->gamepad_slot == pad0_back);

    JAGE_CHECK(p::inject_gamepad_state(pad0_back, p0_b));
    JAGE_CHECK(p::inject_gamepad_state(pad1, p::GamepadState{}));
    (void)p::poll_events(events);
    mgr.update(events);
    JAGE_CHECK(mgr.user_by_id(u0_id)->actions.action("Jump")->was_pressed);
    JAGE_CHECK(!mgr.user_by_id(u1_id)->actions.action("Jump")->pressed);

    // u0 leaves; pad0_back is freed, and pressing South rejoins a fresh user id on index 0 with template bindings.
    JAGE_CHECK(mgr.leave(u0_id));
    JAGE_CHECK(mgr.user_count() == 1 && mgr.user_by_id(u0_id) == nullptr);
    JAGE_CHECK(saw_event(mgr.events(), p::InputUserEventKind::Left, u0_id));
    JAGE_CHECK(p::inject_gamepad_state(pad0_back, p::GamepadState{}));
    (void)p::poll_events(events);
    mgr.update(events);

    mgr.set_joining_enabled(true);
    JAGE_CHECK(p::inject_gamepad_state(pad0_back, p0_a));
    (void)p::poll_events(events);
    mgr.update(events);
    const p::InputUser* u2 = mgr.user_for_gamepad(pad0_back);
    JAGE_CHECK(u2 != nullptr && u2->id != u0_id && u2->id != u1_id && u2->index == 0 && mgr.user_count() == 2);
    JAGE_CHECK(saw_event(mgr.events(), p::InputUserEventKind::Joined, u2->id));
    const std::uint32_t u2_id = u2->id;

    // Release and press South: fresh user has default South binding, not u0's former B binding.
    JAGE_CHECK(p::inject_gamepad_state(pad0_back, p::GamepadState{}));
    (void)p::poll_events(events);
    mgr.update(events);
    JAGE_CHECK(p::inject_gamepad_state(pad0_back, p0_a));
    (void)p::poll_events(events);
    mgr.update(events);
    JAGE_CHECK(mgr.user_by_id(u2_id)->actions.action("Jump")->was_pressed);
    JAGE_CHECK(!mgr.user_by_id(u1_id)->actions.action("Jump")->pressed);

    p::reset_injected_input();
    (void)p::poll_events(events);
}

JAGE_TEST(input_users, keyboard_and_mouse_act_as_one_combined_scheme_isolated_from_gamepads) {
    std::vector<p::Event> events;
    p::reset_injected_input();
    (void)p::poll_events(events);

    const std::uint32_t pad = p::add_virtual_gamepad(p::DeviceClass::GamepadLetters);
    JAGE_CHECK(pad != p::kNoGamepad);
    (void)p::poll_events(events);

    p::InputUserManager mgr;
    mgr.set_template_map(make_game_map());

    // Join gamepad user on pad and keyboard+mouse user on Enter.
    p::GamepadState pad_a{};
    pad_a.buttons[static_cast<int>(p::GamepadButton::A)] = true;
    JAGE_CHECK(p::inject_gamepad_state(pad, pad_a));
    p::inject_key(0, p::Key::Enter, true);
    (void)p::poll_events(events);
    mgr.update(events);
    JAGE_CHECK(mgr.user_count() == 2);
    const p::InputUser* pad_u = mgr.user_for_gamepad(pad);
    const p::InputUser* km_u = mgr.user_for_keyboard_mouse();
    JAGE_CHECK(pad_u != nullptr && km_u != nullptr && pad_u->id != km_u->id);
    JAGE_CHECK(std::string_view(km_u->scheme_name) == "KeyboardMouse");
    JAGE_CHECK(km_u->paired_devices == p::InputDeviceMask::KeyboardMouse);
    JAGE_CHECK(km_u->gamepad_slot == p::kNoGamepad);
    const std::uint32_t pad_id = pad_u->id;
    const std::uint32_t km_id = km_u->id;

    // Pressing mouse Left while joining is enabled rejects a second K/M join (Mouse is already paired with Keyboard)
    // and routes Fire + mouse delta exclusively to km_u.
    JAGE_CHECK(p::inject_gamepad_state(pad, p::GamepadState{}));
    p::inject_key(0, p::Key::Enter, false);
    p::inject_mouse_move(0, 100.0f, 50.0f);
    (void)p::poll_events(events);
    mgr.update(events);

    p::inject_mouse_move(0, 125.0f, 50.0f);
    p::inject_mouse_button(0, p::MouseButton::Left, true);
    p::inject_key(0, p::Key::Space, true);
    p::inject_key(0, p::Key::D, true);
    (void)p::poll_events(events);
    mgr.update(events);
    JAGE_CHECK(mgr.user_count() == 2);
    JAGE_CHECK(saw_event(mgr.events(), p::InputUserEventKind::JoinRejected, km_id, p::JoinRejectReason::AlreadyPaired));
    JAGE_CHECK(mgr.user_by_id(km_id)->actions.action("Jump")->was_pressed);
    JAGE_CHECK(mgr.user_by_id(km_id)->actions.action("Fire")->was_pressed);
    JAGE_CHECK(mgr.user_by_id(km_id)->actions.action("MoveX")->value > 0.9f);
    JAGE_CHECK(std::fabs(mgr.user_by_id(km_id)->actions.action("LookX")->value - 25.0f) < 0.01f);
    // Gamepad user receives NONE of keyboard or mouse input.
    JAGE_CHECK(!mgr.user_by_id(pad_id)->actions.action("Jump")->pressed);
    JAGE_CHECK(!mgr.user_by_id(pad_id)->actions.action("Fire")->pressed);
    JAGE_CHECK(std::fabs(mgr.user_by_id(pad_id)->actions.action("MoveX")->value) < 1e-5f);

    // Now press gamepad South + RightBumper: only pad_u receives them, km_u stays clean.
    p::inject_mouse_button(0, p::MouseButton::Left, false);
    p::inject_key(0, p::Key::Space, false);
    p::inject_key(0, p::Key::D, false);
    p::GamepadState pad_act{};
    pad_act.buttons[static_cast<int>(p::GamepadButton::A)] = true;
    pad_act.buttons[static_cast<int>(p::GamepadButton::RightBumper)] = true;
    JAGE_CHECK(p::inject_gamepad_state(pad, pad_act));
    (void)p::poll_events(events);
    mgr.update(events);
    JAGE_CHECK(mgr.user_by_id(pad_id)->actions.action("Jump")->was_pressed);
    JAGE_CHECK(mgr.user_by_id(pad_id)->actions.action("Fire")->was_pressed);
    JAGE_CHECK(!mgr.user_by_id(km_id)->actions.action("Jump")->pressed);
    JAGE_CHECK(!mgr.user_by_id(km_id)->actions.action("Fire")->pressed);

    // Leave K/M user, then rejoin by Mouse Left click alone -> pairs both Keyboard and Mouse again.
    JAGE_CHECK(mgr.leave(km_id));
    JAGE_CHECK(p::inject_gamepad_state(pad, p::GamepadState{}));
    (void)p::poll_events(events);
    mgr.update(events);
    p::inject_mouse_button(0, p::MouseButton::Left, true);
    (void)p::poll_events(events);
    mgr.update(events);
    const p::InputUser* km2 = mgr.user_for_keyboard_mouse();
    JAGE_CHECK(km2 != nullptr && km2->id != km_id && km2->paired_devices == p::InputDeviceMask::KeyboardMouse);

    p::reset_injected_input();
    (void)p::poll_events(events);
}

JAGE_TEST(input_users, steady_state_update_allocates_zero_heap_bytes_and_reports_cost) {
    std::vector<p::Event> events;
    p::reset_injected_input();
    (void)p::poll_events(events);

    const std::uint32_t pad0 = p::add_virtual_gamepad(p::DeviceClass::GamepadLetters);
    const std::uint32_t pad1 = p::add_virtual_gamepad(p::DeviceClass::GamepadShapes);
    (void)p::poll_events(events);

    p::InputUserManager mgr;
    mgr.set_template_map(make_game_map());
    JAGE_CHECK(mgr.join_gamepad(pad0) != p::kNoInputUser);
    JAGE_CHECK(mgr.join_gamepad(pad1) != p::kNoInputUser);
    JAGE_CHECK(mgr.join_keyboard_mouse() != p::kNoInputUser);
    mgr.set_joining_enabled(false);
    mgr.update(events);

    constexpr int kIters = 100000;
    p::alloc_hook::thread_count = 0;
    p::alloc_hook::thread_watch = true;
    const std::int64_t t0 = p::monotonic_ns();
    const std::int64_t c0 = p::thread_cpu_ns();
    for (int i = 0; i < kIters; ++i) mgr.update({});
    const std::int64_t t1 = p::monotonic_ns();
    const std::int64_t c1 = p::thread_cpu_ns();
    p::alloc_hook::thread_watch = false;
    const std::uint64_t allocs = p::alloc_hook::thread_count;

    const double wall_ns = static_cast<double>(t1 - t0) / static_cast<double>(kIters);
    const double cpu_ns = static_cast<double>(c1 - c0) / static_cast<double>(kIters);
    std::printf("  input_users cost (3 users, 4 actions): %.1f ns/update wall, %.1f ns/update cpu (load1=%.2f, allocs=%llu)\n",
                wall_ns, cpu_ns, jage::core::load_average_1min_at_hand(),
                static_cast<unsigned long long>(allocs));
    if (p::alloc_hook::counts()) JAGE_CHECK(allocs == 0);

    p::reset_injected_input();
    (void)p::poll_events(events);
}

JAGE_TEST(input_users, two_lost_pads_with_usb_ids_recover_to_their_owners_after_disconnect_clears_info) {
    std::vector<p::Event> events;
    p::reset_injected_input();
    (void)p::poll_events(events);

    const p::pads::Sink sink = p::pads::core_sink();
    p::GamepadInfo info0{};
    info0.device_class = p::DeviceClass::GamepadLetters;
    info0.vendor = 0x045eu;
    info0.product = 0x02eau;
    p::GamepadInfo info1{};
    info1.device_class = p::DeviceClass::GamepadShapes;
    info1.vendor = 0x054cu;
    info1.product = 0x0ce6u;
    p::GamepadState live{};
    live.connected = true;

    sink.connect(0, info0);
    sink.state(0, live);
    sink.connect(1, info1);
    sink.state(1, live);
    (void)p::poll_events(events);

    p::InputUserManager mgr;
    mgr.set_template_map(make_game_map());
    mgr.set_joining_enabled(false);
    const std::uint32_t u0 = mgr.join_gamepad(0);
    const std::uint32_t u1 = mgr.join_gamepad(1);
    JAGE_CHECK(u0 != p::kNoInputUser && u1 != p::kNoInputUser && u0 != u1);

    // Disconnecting clears GamepadInfo on both slots before update() runs, matching Apple and Linux backends.
    sink.disconnect(0);
    sink.disconnect(1);
    (void)p::poll_events(events);
    mgr.update(events);
    JAGE_CHECK(mgr.user_by_id(u0)->device_lost && mgr.user_by_id(u1)->device_lost);
    JAGE_CHECK(mgr.user_by_id(u0)->lost_vendor == 0x045eu && mgr.user_by_id(u0)->lost_product == 0x02eau);
    JAGE_CHECK(mgr.user_by_id(u1)->lost_vendor == 0x054cu && mgr.user_by_id(u1)->lost_product == 0x0ce6u);

    // User 1's pad comes back first in slot 0 (lowest slot); USB ids must return it to user 1, not user 0.
    sink.connect(0, info1);
    sink.state(0, live);
    (void)p::poll_events(events);
    mgr.update(events);
    JAGE_CHECK(!mgr.user_by_id(u1)->device_lost && mgr.user_by_id(u1)->gamepad_slot == 0);
    JAGE_CHECK(mgr.user_by_id(u0)->device_lost);

    // User 0's pad comes back in slot 1 and returns to user 0.
    sink.connect(1, info0);
    sink.state(1, live);
    (void)p::poll_events(events);
    mgr.update(events);
    JAGE_CHECK(!mgr.user_by_id(u0)->device_lost && mgr.user_by_id(u0)->gamepad_slot == 1);

    sink.disconnect(0);
    sink.disconnect(1);
    (void)p::poll_events(events);
}

JAGE_TEST(input_users, captured_pointer_delivers_relative_mouse_delta_to_keyboard_mouse_user) {
    std::vector<p::Event> events;
    p::reset_injected_input();
    p::set_cursor_captured(0, false);
    (void)p::poll_events(events);

    p::InputUserManager mgr;
    mgr.set_template_map(make_game_map());
    mgr.set_joining_enabled(false);
    const std::uint32_t km = mgr.join_keyboard_mouse();
    JAGE_CHECK(km != p::kNoInputUser);

    p::set_cursor_captured(0, true);
    p::inject_mouse_move(0, 14.5f, -6.25f);
    (void)p::poll_events(events);
    mgr.update(events);
    JAGE_CHECK(std::fabs(mgr.user_by_id(km)->actions.action("LookX")->value - 14.5f) < 0.01f);
    JAGE_CHECK(std::fabs(mgr.user_by_id(km)->actions.action("LookY")->value + 6.25f) < 0.01f);

    p::set_cursor_captured(0, false);
    p::reset_injected_input();
    (void)p::poll_events(events);
}

JAGE_TEST(input_users, update_emits_named_profiler_zone_platform_input_users_update) {
    jage::core::ProfilerConsumer consumer;
    jage::core::reset();
    p::InputUserManager mgr;
    mgr.set_joining_enabled(false);
    mgr.update({});
    const jage::core::Capture cap = jage::core::capture();
    bool found = false;
    for (const jage::core::Zone& z : cap.zones) {
        if (z.name == "platform.input_users_update" && z.subsystem == "platform") { found = true; break; }
    }
    JAGE_CHECK(found);
}

JAGE_TEST(input_users, switch_scheme_rejects_keyboard_mouse_conflict_for_hybrid_scheme) {
    std::vector<p::Event> events;
    p::reset_injected_input();
    (void)p::poll_events(events);

    const std::uint32_t pad0 = p::add_virtual_gamepad(p::DeviceClass::GamepadLetters);
    const std::uint32_t pad1 = p::add_virtual_gamepad(p::DeviceClass::GamepadShapes);
    JAGE_CHECK(pad0 != p::kNoGamepad && pad1 != p::kNoGamepad);
    (void)p::poll_events(events);

    p::InputUserManager mgr;
    p::ControlScheme hybrid = p::ControlScheme::gamepad("Hybrid");
    hybrid.devices = p::InputDeviceMask::All;
    JAGE_CHECK(mgr.add_scheme(hybrid));
    mgr.set_joining_enabled(false);

    const std::uint32_t km_u = mgr.join_keyboard_mouse();
    const std::uint32_t pad_u = mgr.join_gamepad(pad0);
    JAGE_CHECK(km_u != p::kNoInputUser && pad_u != p::kNoInputUser);

    // Switching the gamepad user to a hybrid scheme that includes KeyboardMouse must fail while km_u owns the keyboard.
    p::JoinRejectReason reason = p::JoinRejectReason::None;
    JAGE_CHECK(!mgr.switch_scheme(pad_u, "Hybrid", pad0, &reason));
    JAGE_CHECK(reason == p::JoinRejectReason::AlreadyPaired);
    JAGE_CHECK(std::string_view(mgr.user_by_id(pad_u)->scheme_name) == "Gamepad");

    // Switching km_u (who already owns K/M) to Hybrid on free pad1 succeeds, and pad_u still cannot take KeyboardMouse.
    JAGE_CHECK(mgr.switch_scheme(km_u, "Hybrid", pad1, &reason) && reason == p::JoinRejectReason::None);
    JAGE_CHECK(!mgr.switch_scheme(pad_u, "KeyboardMouse", p::kNoGamepad, &reason));
    JAGE_CHECK(reason == p::JoinRejectReason::AlreadyPaired);

    p::reset_injected_input();
    (void)p::poll_events(events);
}

}  // namespace
