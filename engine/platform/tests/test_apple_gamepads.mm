// Tests for Apple GameController connect and disconnect slot bounds (manual 04, "Controllers").
#import <Foundation/Foundation.h>
#import <GameController/GameController.h>

#include <cstdint>
#include <vector>

#include "alloc_hook.hpp"
#include "macos_internal.hpp"
#include "jage/platform/backend.hpp"
#include "jage/platform/inject.hpp"
#include "jage/platform/window.hpp"
#include "jage/test/test.hpp"

namespace {
namespace p = jage::platform;

std::vector<std::uint32_t> collect_events(p::EventType type) {
    std::vector<p::Event> events;
    (void)p::backend::drain_events(events);
    std::vector<std::uint32_t> slots;
    for (const p::Event& ev : events) {
        if (ev.type == type) slots.push_back(ev.gamepad);
    }
    return slots;
}

}  // namespace

JAGE_TEST(apple_classes, ninth_controller_emits_no_connect_or_disconnect_event) {
    @autoreleasepool {
        std::vector<p::Event> drain;
        p::apple_rest_gamepads();
        p::reset_injected_input();
        (void)p::backend::drain_events(drain);

        NSMutableArray<GCController*>* pads = [NSMutableArray arrayWithCapacity:p::kMaxGamepads + 1];
        for (std::uint32_t i = 0; i < p::kMaxGamepads + 1; ++i) {
            GCController* pad = [GCController controllerWithExtendedGamepad];
            JAGE_CHECK(pad != nil);
            if (pad != nil) [pads addObject:pad];
        }
        JAGE_CHECK(pads.count == p::kMaxGamepads + 1);

        // First kMaxGamepads controllers claim slots 0..7 and emit one connect event each.
        for (std::uint32_t i = 0; i < p::kMaxGamepads; ++i) {
            p::apple_handle_controller_connect(pads[i], pads);
        }
        const std::vector<std::uint32_t> connected = collect_events(p::EventType::GamepadConnected);
        JAGE_CHECK(connected.size() == p::kMaxGamepads);
        for (std::uint32_t i = 0; i < p::kMaxGamepads && i < connected.size(); ++i) {
            JAGE_CHECK(connected[i] == i);
            JAGE_CHECK(p::gamepad_info(i).source == p::GamepadInfoSource::System);
        }

        // Ninth controller (index == kMaxGamepads) has no free slot and must emit no connect event.
        p::apple_handle_controller_connect(pads[p::kMaxGamepads], pads);
        JAGE_CHECK(collect_events(p::EventType::GamepadConnected).empty());

        // A controller absent from GCController.controllers (NSNotFound) must also emit no connect event.
        GCController* unattached = [GCController controllerWithExtendedGamepad];
        JAGE_CHECK(unattached != nil);
        p::apple_handle_controller_connect(unattached, pads);
        JAGE_CHECK(collect_events(p::EventType::GamepadConnected).empty());

        // Disconnecting the untracked ninth controller emits no disconnect event.
        p::apple_handle_controller_disconnect(pads[p::kMaxGamepads]);
        JAGE_CHECK(collect_events(p::EventType::GamepadDisconnected).empty());

        // Disconnecting a tracked slot emits its exact slot index and nothing else.
        p::apple_handle_controller_disconnect(pads[3]);
        const std::vector<std::uint32_t> disconnected = collect_events(p::EventType::GamepadDisconnected);
        JAGE_CHECK(disconnected.size() == 1 && disconnected[0] == 3);

        // Tear down remaining tracked slots so no state leaks to later suites.
        for (std::uint32_t i = 0; i < p::kMaxGamepads; ++i) {
            if (i != 3) p::apple_handle_controller_disconnect(pads[i]);
        }
        p::apple_rest_gamepads();
        (void)p::backend::drain_events(drain);
    }
}

JAGE_TEST(apple_classes, controller_without_extended_gamepad_emits_no_connect_or_disconnect_event) {
    @autoreleasepool {
        std::vector<p::Event> drain;
        p::apple_rest_gamepads();
        p::reset_injected_input();
        (void)p::backend::drain_events(drain);

        GCController* micro = [GCController controllerWithMicroGamepad];
        JAGE_CHECK(micro != nil);
        JAGE_CHECK(micro != nil && micro.extendedGamepad == nil);
        if (micro != nil) {
            NSArray<GCController*>* pads = @[micro];
            p::apple_handle_controller_connect(micro, pads);
            JAGE_CHECK(collect_events(p::EventType::GamepadConnected).empty());
            JAGE_CHECK(p::gamepad_info(0).source == p::GamepadInfoSource::None);
            p::apple_handle_controller_disconnect(micro);
            JAGE_CHECK(collect_events(p::EventType::GamepadDisconnected).empty());
        }
        p::apple_rest_gamepads();
        (void)p::backend::drain_events(drain);
    }
}

JAGE_TEST(apple_classes, an_extended_controller_is_a_gamepad_only_and_any_other_one_a_joystick) {
    @autoreleasepool {
        std::vector<p::Event> drain;
        p::apple_rest_gamepads();
        p::reset_injected_input();
        (void)p::backend::drain_events(drain);

        GCController* stick = [GCController controllerWithMicroGamepad];
        GCController* pad = [GCController controllerWithExtendedGamepad];
        GCController* second_stick = [GCController controllerWithMicroGamepad];
        JAGE_CHECK(stick != nil && pad != nil && second_stick != nil);
        if (stick != nil && pad != nil && second_stick != nil) {
            JAGE_CHECK(!p::apple_gamepad_claims(stick) && p::apple_gamepad_claims(pad) && !p::apple_gamepad_claims(nil));
            p::apple_poll_controllers(@[stick, pad, second_stick]);
            (void)p::backend::drain_events(drain);
            JAGE_CHECK(!p::gamepad_snapshot(0).connected && p::gamepad_snapshot(1).connected && !p::gamepad_snapshot(2).connected);
            JAGE_CHECK(p::joystick_snapshot(0).connected && p::joystick_snapshot(1).connected && !p::joystick_snapshot(2).connected);

            NSArray<GCController*>* steady = @[pad, second_stick];
            p::apple_poll_controllers(steady);
            if (p::alloc_hook::counts()) {
                p::alloc_hook::thread_count = 0;
                p::alloc_hook::thread_watch = true;
            }
            p::apple_poll_controllers(steady);
            if (p::alloc_hook::counts()) {
                p::alloc_hook::thread_watch = false;
                JAGE_CHECK(p::alloc_hook::thread_count == 0);
            }
            (void)p::backend::drain_events(drain);
            JAGE_CHECK(p::gamepad_snapshot(0).connected && !p::gamepad_snapshot(1).connected);
            JAGE_CHECK(!p::joystick_snapshot(0).connected && p::joystick_snapshot(1).connected);
        }
        p::apple_rest_gamepads();
        (void)p::backend::drain_events(drain);
        JAGE_CHECK(!p::joystick_snapshot(1).connected && !p::gamepad_snapshot(0).connected);
    }
}
