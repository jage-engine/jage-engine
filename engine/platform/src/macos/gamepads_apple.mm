// GameController pads into the input core, for macOS and iOS alike: one mapping to the engine's gamepad, and the controllers
// without an extended profile as joysticks (manual 04, window.hpp).
#import <Foundation/Foundation.h>
#import <GameController/GameController.h>

#include <algorithm>
#include <cstring>
#include <string_view>
#include <vector>

#include "../common/apple_symbol_class.hpp"
#include "../common/joystick_translate.hpp"
#include "macos_internal.hpp"
#include "jage/platform/backend.hpp"
#include "jage/platform/window.hpp"

namespace jage::platform {
namespace {

void copy_utf8_name(char (&dst)[48], NSString* src) noexcept {
    std::memset(dst, 0, sizeof(dst));
    if (src == nil) return;
    const char* utf8 = src.UTF8String;
    if (utf8 == nullptr) return;
    const std::string_view sv(utf8);
    std::size_t n = std::min(sv.size(), sizeof(dst) - 1);
    while (n > 0 && n < sv.size() && (static_cast<unsigned char>(sv[n]) & 0xC0u) == 0x80u) --n;
    if (n > 0) std::memcpy(dst, sv.data(), n);
    dst[n] = '\0';
}

void report_apple_gamepad_info(std::uint32_t slot, GCController* pad) {
    if (slot >= kMaxGamepads || pad == nil || pad.extendedGamepad == nil) return;
    NSString* sym = nil;
    if (@available(macOS 11.0, iOS 14.0, *)) sym = pad.extendedGamepad.buttonA.unmappedSfSymbolsName;
    const char* sym_utf8 = sym != nil ? sym.UTF8String : nullptr;
    GamepadInfo info;
    info.device_class = class_from_south_symbol(sym_utf8 != nullptr ? std::string_view(sym_utf8) : std::string_view{});
    info.source = GamepadInfoSource::System;
    copy_utf8_name(info.name, pad.vendorName);
    if (@available(macOS 11.0, iOS 14.0, *)) info.rumble = pad.haptics != nil;
    backend::set_gamepad_info(slot, info);
}

const void* g_slot_controllers[kMaxGamepads] = {};

// A joystick's elements as its slot reads them every poll; looked up once, when the controller takes the slot.
struct JoystickSlot {
    GCController* controller = nil;
    GCControllerDirectionPad* stick = nil;
    GCControllerDirectionPad* hat = nil;
    GCControllerAxisInput* stick_x = nil;
    GCControllerAxisInput* stick_y = nil;
    GCControllerAxisInput* z = nil;
    GCControllerAxisInput* twist = nil;
    GCControllerButtonInput* buttons[kMaxJoystickButtons] = {};
    bool seen = false;
};
JoystickSlot g_joysticks[kMaxJoysticks];
// Controllers that could not be bound, by address and never dereferenced: not looked at again while they stay connected.
struct Refused {
    const void* controller = nullptr;
    bool seen = false;
};
Refused g_refused[kMaxJoysticks];

// The elements of a kind once each, whatever number of names a profile lists one under, with the first of its names in natural order.
template <typename Element>
void distinct_elements(NSDictionary* named, std::vector<Element*>& elements, std::vector<NSString*>& names) {
    for (NSString* name in named) {
        Element* element = named[name];
        const auto at = std::find(elements.begin(), elements.end(), element);
        if (at == elements.end()) { elements.push_back(element); names.push_back(name); continue; }
        const std::size_t known = static_cast<std::size_t>(at - elements.begin());
        if (joystick::natural_less(name.UTF8String, names[known].UTF8String)) names[known] = name;
    }
}

// Binds a controller the gamepad list does not take to a free slot; false when it has no element to read or no slot is free.
bool bind_joystick(GCController* controller) {
    GCPhysicalInputProfile* profile = controller.physicalInputProfile;
    if (profile == nil) return false;
    std::vector<GCControllerDirectionPad*> pads;
    std::vector<GCControllerAxisInput*> axes;
    std::vector<GCControllerButtonInput*> buttons;
    std::vector<NSString*> pad_names, axis_names, button_names;
    distinct_elements(profile.dpads, pads, pad_names);
    distinct_elements(profile.axes, axes, axis_names);
    distinct_elements(profile.buttons, buttons, button_names);
    if (pads.empty() && axes.empty() && buttons.empty()) return false;
    std::vector<std::string_view> pad_list;
    std::vector<joystick::AppleElement> axis_list, button_list;
    for (NSString* name : pad_names) pad_list.emplace_back(name.UTF8String);
    const auto of_pad = [&](id element) {
        for (GCControllerDirectionPad* pad : pads)
            if (element == pad.xAxis || element == pad.yAxis || element == pad.up || element == pad.down || element == pad.left || element == pad.right) return true;
        return false;
    };
    for (std::size_t i = 0; i < axes.size(); ++i) axis_list.push_back({axis_names[i].UTF8String, of_pad(axes[i])});
    for (std::size_t i = 0; i < buttons.size(); ++i) button_list.push_back({button_names[i].UTF8String, of_pad(buttons[i])});
    const joystick::AppleLayout layout = joystick::apple_layout(pad_list, axis_list, button_list);
    for (JoystickSlot& slot : g_joysticks) {
        if (slot.controller != nil) continue;
        slot = JoystickSlot{};
        slot.controller = controller;
        slot.seen = true;
        if (layout.stick >= 0) slot.stick = pads[static_cast<std::size_t>(layout.stick)];
        if (layout.hat >= 0) slot.hat = pads[static_cast<std::size_t>(layout.hat)];
        if (layout.stick_x >= 0) slot.stick_x = axes[static_cast<std::size_t>(layout.stick_x)];
        if (layout.stick_y >= 0) slot.stick_y = axes[static_cast<std::size_t>(layout.stick_y)];
        if (layout.z >= 0) slot.z = axes[static_cast<std::size_t>(layout.z)];
        if (layout.twist >= 0) slot.twist = axes[static_cast<std::size_t>(layout.twist)];
        for (std::uint32_t b = 0; b < layout.button_count; ++b) slot.buttons[b] = buttons[static_cast<std::size_t>(layout.buttons[b])];
        return true;
    }
    return false;
}

float hat_step(float v) noexcept { return v > 0.5f ? 1.0f : v < -0.5f ? -1.0f : 0.0f; }

JoystickState read_joystick(const JoystickSlot& slot) {
    JoystickState s;
    s.connected = true;
    if (slot.stick != nil) { s.stick_x = slot.stick.xAxis.value; s.stick_y = slot.stick.yAxis.value; }
    if (slot.stick_x != nil) s.stick_x = slot.stick_x.value;
    if (slot.stick_y != nil) s.stick_y = slot.stick_y.value;
    if (slot.z != nil) s.z = slot.z.value;
    if (slot.twist != nil) s.twist = slot.twist.value;
    if (slot.hat != nil) { s.hat_x = hat_step(slot.hat.xAxis.value); s.hat_y = hat_step(slot.hat.yAxis.value); }
    for (std::uint32_t b = 0; b < kMaxJoystickButtons; ++b) s.buttons[b] = slot.buttons[b] != nil && slot.buttons[b].pressed;
    return s;
}

// Every connected controller the gamepad list does not take is a joystick, each in the slot it took first.
void poll_joysticks(NSArray<GCController*>* controllers) {
    for (JoystickSlot& slot : g_joysticks) slot.seen = false;
    for (Refused& r : g_refused) r.seen = false;
    for (GCController* controller in controllers) {
        if (apple_gamepad_claims(controller)) continue;
        const void* address = (__bridge const void*)controller;
        bool known = false;
        for (JoystickSlot& slot : g_joysticks) {
            if (slot.controller == controller) { slot.seen = known = true; break; }
        }
        for (Refused& r : g_refused) {
            if (r.controller == address) { r.seen = known = true; break; }
        }
        if (known || bind_joystick(controller)) continue;
        for (Refused& r : g_refused) {
            if (r.controller == nullptr) { r = Refused{address, true}; break; }
        }
    }
    for (Refused& r : g_refused) if (!r.seen) r = Refused{};
    for (std::uint32_t i = 0; i < kMaxJoysticks; ++i) {
        JoystickSlot& slot = g_joysticks[i];
        if (slot.controller != nil && !slot.seen) slot = JoystickSlot{};
        backend::set_joystick(i, slot.controller != nil ? read_joystick(slot) : JoystickState{});
    }
}

}  // namespace

bool apple_gamepad_claims(GCController* controller) { return controller != nil && controller.extendedGamepad != nil; }

void apple_handle_controller_connect(id obj, NSArray<GCController*>* controllers) {
    if (obj == nil || controllers == nil || ![obj isKindOfClass:[GCController class]]) return;
    const NSUInteger at = [controllers indexOfObject:obj];
    if (at == NSNotFound || at >= kMaxGamepads) return;
    const auto slot = static_cast<std::uint32_t>(at);
    GCController* pad = static_cast<GCController*>(obj);
    if (!apple_gamepad_claims(pad)) return;
    g_slot_controllers[slot] = (__bridge const void*)pad;
    report_apple_gamepad_info(slot, pad);
    Event ev;
    ev.type = EventType::GamepadConnected;
    ev.gamepad = slot;
    backend::queue_event(ev);
}

void apple_handle_controller_disconnect(id obj) {
    if (obj == nil) return;
    const void* ptr = (__bridge const void*)obj;
    for (std::uint32_t i = 0; i < kMaxGamepads; ++i) {
        if (g_slot_controllers[i] == ptr) {
            g_slot_controllers[i] = nullptr;
            Event ev;
            ev.type = EventType::GamepadDisconnected;
            ev.gamepad = i;
            backend::queue_event(ev);
            return;
        }
    }
}

void apple_watch_gamepads() {
    static bool watching = false;  // the main thread's: one pair of observers per process
    if (watching) return;
    watching = true;
    @autoreleasepool {
        GCController.shouldMonitorBackgroundEvents = YES;  // pads report in the background
        NSArray<GCController*>* initial = GCController.controllers;
        for (NSUInteger i = 0; i < initial.count && i < kMaxGamepads; ++i) {
            GCController* pad = initial[i];
            if (pad.extendedGamepad != nil) {
                g_slot_controllers[i] = (__bridge const void*)pad;
                report_apple_gamepad_info(static_cast<std::uint32_t>(i), pad);
            }
        }
        [[NSNotificationCenter defaultCenter] addObserverForName:GCControllerDidConnectNotification object:nil queue:[NSOperationQueue mainQueue] usingBlock:^(NSNotification* n) {
            apple_handle_controller_connect(n.object, GCController.controllers);
        }];
        [[NSNotificationCenter defaultCenter] addObserverForName:GCControllerDidDisconnectNotification object:nil queue:[NSOperationQueue mainQueue] usingBlock:^(NSNotification* n) {
            apple_handle_controller_disconnect(n.object);
        }];
    }
}

void apple_rest_gamepads() {
    for (std::uint32_t i = 0; i < kMaxGamepads; ++i) {
        g_slot_controllers[i] = nullptr;
        backend::set_gamepad(i, GamepadState{});
    }
    for (std::uint32_t i = 0; i < kMaxJoysticks; ++i) {
        g_joysticks[i] = JoystickSlot{};
        g_refused[i] = Refused{};
        backend::set_joystick(i, JoystickState{});
    }
}

void apple_poll_gamepads() {
    @autoreleasepool {
        apple_poll_controllers(GCController.controllers);
    }
}

void apple_poll_controllers(NSArray<GCController*>* pads) {
    poll_joysticks(pads);
    for (std::uint32_t i = 0; i < kMaxGamepads; ++i) {
        GamepadState g;
        if (i >= pads.count || !apple_gamepad_claims(pads[i])) {
            g_slot_controllers[i] = nullptr;
            backend::set_gamepad(i, g);
            continue;
        }
        GCController* pad = pads[i];
        const void* ptr = (__bridge const void*)pad;
        if (g_slot_controllers[i] != ptr) {
            g_slot_controllers[i] = ptr;
            report_apple_gamepad_info(i, pad);
        }
        GCExtendedGamepad* p = pad.extendedGamepad;
        g.connected = true;
        g.buttons[static_cast<int>(GamepadButton::A)] = p.buttonA.pressed;
        g.buttons[static_cast<int>(GamepadButton::B)] = p.buttonB.pressed;
        g.buttons[static_cast<int>(GamepadButton::X)] = p.buttonX.pressed;
        g.buttons[static_cast<int>(GamepadButton::Y)] = p.buttonY.pressed;
        g.buttons[static_cast<int>(GamepadButton::LeftBumper)] = p.leftShoulder.pressed;
        g.buttons[static_cast<int>(GamepadButton::RightBumper)] = p.rightShoulder.pressed;
        g.buttons[static_cast<int>(GamepadButton::Back)] = p.buttonOptions.pressed;
        g.buttons[static_cast<int>(GamepadButton::Start)] = p.buttonMenu.pressed;
        g.buttons[static_cast<int>(GamepadButton::Guide)] = p.buttonHome != nil && p.buttonHome.pressed;
        g.buttons[static_cast<int>(GamepadButton::LeftStick)] = p.leftThumbstickButton != nil && p.leftThumbstickButton.pressed;
        g.buttons[static_cast<int>(GamepadButton::RightStick)] = p.rightThumbstickButton != nil && p.rightThumbstickButton.pressed;
        g.buttons[static_cast<int>(GamepadButton::DpadUp)] = p.dpad.up.pressed;
        g.buttons[static_cast<int>(GamepadButton::DpadRight)] = p.dpad.right.pressed;
        g.buttons[static_cast<int>(GamepadButton::DpadDown)] = p.dpad.down.pressed;
        g.buttons[static_cast<int>(GamepadButton::DpadLeft)] = p.dpad.left.pressed;
        g.axes[static_cast<int>(GamepadAxis::LeftX)] = p.leftThumbstick.xAxis.value;
        g.axes[static_cast<int>(GamepadAxis::LeftY)] = p.leftThumbstick.yAxis.value;
        g.axes[static_cast<int>(GamepadAxis::RightX)] = p.rightThumbstick.xAxis.value;
        g.axes[static_cast<int>(GamepadAxis::RightY)] = p.rightThumbstick.yAxis.value;
        g.axes[static_cast<int>(GamepadAxis::LeftTrigger)] = p.leftTrigger.value;
        g.axes[static_cast<int>(GamepadAxis::RightTrigger)] = p.rightTrigger.value;
        backend::set_gamepad(i, g);
    }
}

}  // namespace jage::platform
