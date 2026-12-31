#include "jage/platform/input_users.hpp"

#include <cmath>
#include <cstdio>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/probes.hpp"
#include "jage/platform/inject.hpp"
#include "jage/platform/window.hpp"

namespace jage::platform {
namespace {

struct ScenarioSummary {
    bool passed = false;
    std::uint32_t joined_users = 0;
    bool duplicate_rejected = false;
    bool bindings_isolated = false;
    bool lost_and_regained = false;
    bool leave_and_rejoin = false;
    bool keyboard_mouse_combined = false;
    std::string failure;
};

UserActionMap make_probe_template() noexcept {
    UserActionMap m;
    (void)m.add_action("Jump", UserActionKind::Button);
    (void)m.bind("Jump", UserBinding::from_gamepad_button(GamepadButton::A));
    (void)m.bind("Jump", UserBinding::from_key(Key::Space));
    (void)m.add_action("Fire", UserActionKind::Button);
    (void)m.bind("Fire", UserBinding::from_gamepad_button(GamepadButton::RightBumper));
    (void)m.bind("Fire", UserBinding::from_mouse_button(MouseButton::Left));
    return m;
}

bool has_event(std::span<const InputUserEvent> evs, InputUserEventKind kind, std::uint32_t user_id = kNoInputUser) noexcept {
    for (const InputUserEvent& e : evs) {
        if (e.kind == kind && (user_id == kNoInputUser || e.user_id == user_id)) return true;
    }
    return false;
}

ScenarioSummary run_input_users_scenario() {
    ScenarioSummary out{};
    std::vector<Event> events;
    const auto fail = [&](std::string_view why) -> ScenarioSummary {
        out.passed = false;
        out.failure = std::string(why);
        reset_injected_input();
        (void)poll_events(events);
        return out;
    };

    reset_injected_input();
    (void)poll_events(events);

    const std::uint32_t pad0 = add_virtual_gamepad(DeviceClass::GamepadLetters);
    const std::uint32_t pad1 = add_virtual_gamepad(DeviceClass::GamepadShapes);
    if (pad0 == kNoGamepad || pad1 == kNoGamepad || pad0 == pad1) return fail("could not add two virtual gamepads");
    (void)poll_events(events);

    InputUserManager mgr;
    mgr.set_template_map(make_probe_template());

    // Join user 1 on pad0 South press, then user 2 on pad1 Start press.
    GamepadState p0{};
    p0.buttons[static_cast<int>(GamepadButton::A)] = true;
    (void)inject_gamepad_state(pad0, p0);
    (void)poll_events(events);
    mgr.update(events);
    const InputUser* u0 = mgr.user_for_gamepad(pad0);
    if (!u0 || mgr.user_count() != 1 || !has_event(mgr.events(), InputUserEventKind::Joined, u0->id))
        return fail("first virtual pad did not join on South");
    const std::uint32_t u0_id = u0->id;

    GamepadState p1{};
    p1.buttons[static_cast<int>(GamepadButton::Start)] = true;
    (void)inject_gamepad_state(pad0, GamepadState{});
    (void)inject_gamepad_state(pad1, p1);
    (void)poll_events(events);
    mgr.update(events);
    const InputUser* u1 = mgr.user_for_gamepad(pad1);
    if (!u1 || mgr.user_count() != 2 || u1->id == u0_id || !has_event(mgr.events(), InputUserEventKind::Joined, u1->id))
        return fail("second virtual pad did not join on Start");
    const std::uint32_t u1_id = u1->id;
    out.joined_users = mgr.user_count();

    // Reject a second join on an already-paired pad.
    (void)inject_gamepad_state(pad0, p0);
    (void)inject_gamepad_state(pad1, GamepadState{});
    (void)poll_events(events);
    mgr.update(events);
    bool saw_reject = false;
    for (const InputUserEvent& e : mgr.events()) {
        if (e.kind == InputUserEventKind::JoinRejected && e.reject_reason == JoinRejectReason::AlreadyPaired && e.gamepad_slot == pad0)
            saw_reject = true;
    }
    if (!saw_reject || mgr.user_count() != 2) return fail("paired pad second join was not rejected");
    out.duplicate_rejected = true;

    // Rebind user 0 Jump from A to B without affecting user 1.
    mgr.set_joining_enabled(false);
    if (!mgr.user_by_id(u0_id)->actions.set_binding("Jump", 0, UserBinding::from_gamepad_button(GamepadButton::B)))
        return fail("could not rebind user 0 Jump");
    (void)inject_gamepad_state(pad0, GamepadState{});
    (void)inject_gamepad_state(pad1, GamepadState{});
    (void)poll_events(events);
    mgr.update(events);

    GamepadState p0_b{};
    p0_b.buttons[static_cast<int>(GamepadButton::B)] = true;
    GamepadState p1_a{};
    p1_a.buttons[static_cast<int>(GamepadButton::A)] = true;
    (void)inject_gamepad_state(pad0, p0_b);
    (void)inject_gamepad_state(pad1, p1_a);
    (void)poll_events(events);
    mgr.update(events);
    const UserAction* u0_jump = mgr.user_by_id(u0_id)->actions.action("Jump");
    const UserAction* u1_jump = mgr.user_by_id(u1_id)->actions.action("Jump");
    if (!u0_jump || !u1_jump || !u0_jump->was_pressed || !u1_jump->was_pressed)
        return fail("rebound user 0 and original user 1 did not both trigger Jump");
    (void)inject_gamepad_state(pad0, p0);
    (void)inject_gamepad_state(pad1, p0_b);
    (void)poll_events(events);
    mgr.update(events);
    if (mgr.user_by_id(u0_id)->actions.action("Jump")->pressed || mgr.user_by_id(u1_id)->actions.action("Jump")->pressed)
        return fail("old or foreign binding leaked across users");
    out.bindings_isolated = true;

    // Unplug pad0 and verify DeviceLost on u0 only while u1 continues normally, then reconnect pad0 for DeviceRegained.
    remove_virtual_gamepad(pad0);
    (void)inject_gamepad_state(pad1, p1_a);
    (void)poll_events(events);
    mgr.update(events);
    if (!has_event(mgr.events(), InputUserEventKind::DeviceLost, u0_id) ||
        has_event(mgr.events(), InputUserEventKind::DeviceLost, u1_id) ||
        !mgr.user_by_id(u0_id)->device_lost || mgr.user_by_id(u1_id)->device_lost ||
        !mgr.user_by_id(u1_id)->actions.action("Jump")->was_pressed) {
        return fail("device lost did not isolate to u0 while u1 stayed active");
    }
    const std::uint32_t pad0_back = add_virtual_gamepad(DeviceClass::GamepadLetters);
    (void)poll_events(events);
    mgr.update(events);
    if (pad0_back == kNoGamepad || !has_event(mgr.events(), InputUserEventKind::DeviceRegained, u0_id) ||
        mgr.user_by_id(u0_id)->device_lost || mgr.user_by_id(u0_id)->gamepad_slot != pad0_back) {
        return fail("reconnected pad did not regain u0");
    }
    (void)inject_gamepad_state(pad0_back, p0_b);
    (void)inject_gamepad_state(pad1, GamepadState{});
    (void)poll_events(events);
    mgr.update(events);
    if (!mgr.user_by_id(u0_id)->actions.action("Jump")->was_pressed || mgr.user_by_id(u1_id)->actions.action("Jump")->pressed)
        return fail("regained pad did not route rebound Jump to u0");
    out.lost_and_regained = true;

    // Leave and rejoin on pad0_back.
    if (!mgr.leave(u0_id) || mgr.user_count() != 1) return fail("leave failed for u0");
    (void)inject_gamepad_state(pad0_back, GamepadState{});
    (void)poll_events(events);
    mgr.update(events);
    mgr.set_joining_enabled(true);
    (void)inject_gamepad_state(pad0_back, p0);
    (void)poll_events(events);
    mgr.update(events);
    const InputUser* u0_rejoined = mgr.user_for_gamepad(pad0_back);
    if (!u0_rejoined || u0_rejoined->id == u0_id || mgr.user_count() != 2 ||
        !has_event(mgr.events(), InputUserEventKind::Joined, u0_rejoined->id)) {
        return fail("rejoin after leave failed");
    }
    out.leave_and_rejoin = true;

    // Combined Keyboard + Mouse scheme joins on Enter, rejects mouse second join, and receives both Space and Left click.
    inject_key(0, Key::Enter, true);
    (void)poll_events(events);
    mgr.update(events);
    const InputUser* km = mgr.user_for_keyboard_mouse();
    if (!km || mgr.user_count() != 3 || km->paired_devices != InputDeviceMask::KeyboardMouse)
        return fail("keyboard-mouse user did not join on Enter");
    const std::uint32_t km_id = km->id;

    inject_key(0, Key::Enter, false);
    inject_mouse_button(0, MouseButton::Left, true);
    (void)poll_events(events);
    mgr.update(events);
    bool km_rejected = false;
    for (const InputUserEvent& e : mgr.events()) {
        if (e.kind == InputUserEventKind::JoinRejected && e.reject_reason == JoinRejectReason::AlreadyPaired &&
            e.devices == InputDeviceMask::KeyboardMouse) {
            km_rejected = true;
        }
    }
    if (!km_rejected || mgr.user_count() != 3 || !mgr.user_by_id(km_id)->actions.action("Fire")->was_pressed ||
        mgr.user_by_id(u1_id)->actions.action("Fire")->pressed) {
        return fail("combined keyboard-mouse scheme failed mouse isolation or duplicate rejection");
    }
    inject_mouse_button(0, MouseButton::Left, false);
    inject_key(0, Key::Space, true);
    (void)poll_events(events);
    mgr.update(events);
    if (!mgr.user_by_id(km_id)->actions.action("Jump")->was_pressed || mgr.user_by_id(u1_id)->actions.action("Jump")->pressed)
        return fail("keyboard Space did not route exclusively to keyboard-mouse user");
    out.keyboard_mouse_combined = true;
    out.joined_users = mgr.user_count();
    out.passed = true;

    reset_injected_input();
    (void)poll_events(events);
    return out;
}

bool probe_input_users() {
    const ScenarioSummary s = run_input_users_scenario();
    core::set_probe_metric("input_users.joined", s.joined_users);
    core::set_probe_metric("input_users.passed", s.passed ? 1u : 0u);
    if (!s.passed) core::emit(core::Severity::Error, "platform", "probe input_users: " + s.failure);
    return s.passed;
}

int cmd_input_users(std::span<const std::string_view> args) {
    bool do_check = false;
    bool json = false;
    for (const std::string_view a : args) {
        if (a == "check") do_check = true;
        else if (a == "--json") json = true;
        else {
            core::emit(core::Severity::Error, "platform", "input-users: unknown argument " + std::string(a));
            return 2;
        }
    }
    if (!do_check) {
        core::emit(core::Severity::Error, "platform", "input-users: expected subcommand check");
        return 2;
    }
    const ScenarioSummary s = run_input_users_scenario();
    if (json) {
        std::printf(
            "{\"passed\":%s,\"joined_users\":%u,\"duplicate_rejected\":%s,\"bindings_isolated\":%s,"
            "\"lost_and_regained\":%s,\"leave_and_rejoin\":%s,\"keyboard_mouse_combined\":%s,\"failure\":\"%s\"}\n",
            s.passed ? "true" : "false", s.joined_users, s.duplicate_rejected ? "true" : "false",
            s.bindings_isolated ? "true" : "false", s.lost_and_regained ? "true" : "false",
            s.leave_and_rejoin ? "true" : "false", s.keyboard_mouse_combined ? "true" : "false",
            s.failure.c_str());
    } else {
        std::printf("input-users check: %s (users=%u)\n", s.passed ? "ok" : ("fail: " + s.failure).c_str(), s.joined_users);
    }
    return s.passed ? 0 : 1;
}

}  // namespace
}  // namespace jage::platform

JAGE_COMMAND("input-users", "platform",
             "verify local input user join, paired device recovery, control schemes and per-user action maps",
             "check [--json]", &jage::platform::cmd_input_users, None,
             {.flags = "json"});
JAGE_TEST_SCENE_PROBE("input_users", "platform", &jage::platform::probe_input_users);
