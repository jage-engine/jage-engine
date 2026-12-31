#include "android_gamepad.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <iterator>

#include "jage/core/saturate.hpp"
#include "jage/platform/backend.hpp"

namespace jage::platform::android {
namespace {

using Slot = PadSession::Slot;

bool has_axis(const PadDescriptor& d, PadAxisSlot slot) noexcept { return (d.axes & (std::uint64_t{1} << slot)) != 0; }
bool analog_left_trigger(const PadDescriptor& d) noexcept { return has_axis(d, kSlotLTrigger) || has_axis(d, kSlotBrake); }
bool analog_right_trigger(const PadDescriptor& d) noexcept { return has_axis(d, kSlotRTrigger) || has_axis(d, kSlotGas); }
// a row reads every axis from -1 to 1 over the range the system names: a trigger's 0 to 1 becomes -1 to 1
float row_value(const PadAxisRange& r, float v) noexcept {
    return r.span > 0.0f ? std::clamp((v - r.minimum) / r.span * 2.0f - 1.0f, -1.0f, 1.0f) : std::clamp(v, -1.0f, 1.0f);
}

void set_button(Slot& s, GamepadButton b, bool down) noexcept { s.state.buttons[static_cast<int>(b)] = down; }
void set_axis(Slot& s, GamepadAxis a, float v) noexcept { s.state.axes[static_cast<int>(a)] = std::clamp(v, -1.0f, 1.0f); }
float up_positive(float v) noexcept { return v != 0.0f ? -v : 0.0f; }

void sync_dpad(Slot& s) noexcept {
    set_button(s, GamepadButton::DpadUp, s.dpad_key[0] || s.dpad_hat[0]);
    set_button(s, GamepadButton::DpadRight, s.dpad_key[1] || s.dpad_hat[1]);
    set_button(s, GamepadButton::DpadDown, s.dpad_key[2] || s.dpad_hat[2]);
    set_button(s, GamepadButton::DpadLeft, s.dpad_key[3] || s.dpad_hat[3]);
}

void configure(Slot& s, const PadDescriptor& desc) noexcept {
    s = Slot{};
    s.occupied = true;
    s.desc = desc;
    s.state.connected = true;
    s.mapped = controller_map::find(pad_device_id(desc), s.mapping) != controller_map::Found::None;
    if (!s.mapped) return;
    // every axis at the system's 0: a trigger rests at the low end of the row's range
    std::uint32_t rank = 0;
    for (std::uint32_t i = 0; i < kPadAxisCount && rank < controller_map::kMaxRawAxes; ++i) {
        if ((desc.axes & (std::uint64_t{1} << i)) == 0) continue;
        s.raw.axes[rank++] = row_value(desc.range[i], 0.0f);
    }
    s.raw.axis_count = static_cast<std::uint8_t>(rank);
    controller_map::apply(s.mapping, s.raw, s.state);
}

bool apply_key(Slot& s, std::int32_t keycode, bool down) noexcept {
    const std::uint32_t raw = s.mapped ? pad_row_button(keycode) : pad_raw_button(keycode);
    if (raw == kNoRawButton) return keycode == kPadKeyDpadCenter;
    if (s.mapped) {
        const std::uint64_t bit = std::uint64_t{1} << raw;
        s.key_buttons = down ? (s.key_buttons | bit) : (s.key_buttons & ~bit);
        s.raw.buttons = s.key_buttons | s.hat_buttons;
        controller_map::apply(s.mapping, s.raw, s.state);
        return true;
    }
    switch (keycode) {
        case kPadKeyA: set_button(s, GamepadButton::A, down); break;
        case kPadKeyB: set_button(s, GamepadButton::B, down); break;
        case kPadKeyX: set_button(s, GamepadButton::X, down); break;
        case kPadKeyY: set_button(s, GamepadButton::Y, down); break;
        case kPadKeyL1: set_button(s, GamepadButton::LeftBumper, down); break;
        case kPadKeyR1: set_button(s, GamepadButton::RightBumper, down); break;
        case kPadKeyThumbL: set_button(s, GamepadButton::LeftStick, down); break;
        case kPadKeyThumbR: set_button(s, GamepadButton::RightStick, down); break;
        case kPadKeyStart: set_button(s, GamepadButton::Start, down); break;
        case kPadKeySelect: set_button(s, GamepadButton::Back, down); break;
        case kPadKeyMode: set_button(s, GamepadButton::Guide, down); break;
        case kPadKeyL2: if (!analog_left_trigger(s.desc)) set_axis(s, GamepadAxis::LeftTrigger, down ? 1.0f : 0.0f); break;
        case kPadKeyR2: if (!analog_right_trigger(s.desc)) set_axis(s, GamepadAxis::RightTrigger, down ? 1.0f : 0.0f); break;
        case kPadKeyDpadUp: s.dpad_key[0] = down; sync_dpad(s); break;
        case kPadKeyDpadRight: s.dpad_key[1] = down; sync_dpad(s); break;
        case kPadKeyDpadDown: s.dpad_key[2] = down; sync_dpad(s); break;
        case kPadKeyDpadLeft: s.dpad_key[3] = down; sync_dpad(s); break;
        default: break;  // a key only a row names
    }
    return true;
}

// a hat axis rounded to its step: from half its travel on the positive side, past half on the negative
[[nodiscard]] int hat_step(float v) noexcept { return v >= 0.5f ? 1 : (v < -0.5f ? -1 : 0); }

void apply_motion(Slot& s, const PadMotion& m) noexcept {
    if (s.mapped) {
        std::uint32_t rank = 0;
        for (std::uint32_t i = 0; i < kPadAxisCount && rank < controller_map::kMaxRawAxes; ++i) {
            if ((s.desc.axes & (std::uint64_t{1} << i)) == 0) continue;
            s.raw.axes[rank++] = row_value(s.desc.range[i], m.axes[i]);
        }
        const int x = s.desc.has_hat ? hat_step(m.hat_x) : 0, y = s.desc.has_hat ? hat_step(m.hat_y) : 0;
        s.hat_buttons = (y < 0 ? std::uint64_t{1} << 11 : 0) | (y > 0 ? std::uint64_t{1} << 12 : 0) | (x < 0 ? std::uint64_t{1} << 13 : 0) | (x > 0 ? std::uint64_t{1} << 14 : 0);
        s.raw.buttons = s.key_buttons | s.hat_buttons;
        s.raw.hat = static_cast<std::uint8_t>((y < 0 ? controller_map::kHatUp : 0) | (x > 0 ? controller_map::kHatRight : 0) | (y > 0 ? controller_map::kHatDown : 0) | (x < 0 ? controller_map::kHatLeft : 0));
        controller_map::apply(s.mapping, s.raw, s.state);
        return;
    }
    set_axis(s, GamepadAxis::LeftX, m.axes[kSlotX]);
    set_axis(s, GamepadAxis::LeftY, up_positive(m.axes[kSlotY]));
    const bool z_stick = has_axis(s.desc, kSlotZ) && has_axis(s.desc, kSlotRz);
    set_axis(s, GamepadAxis::RightX, z_stick ? m.axes[kSlotZ] : m.axes[kSlotRx]);
    set_axis(s, GamepadAxis::RightY, up_positive(z_stick ? m.axes[kSlotRz] : m.axes[kSlotRy]));
    if (analog_left_trigger(s.desc)) set_axis(s, GamepadAxis::LeftTrigger, std::max({0.0f, m.axes[kSlotLTrigger], m.axes[kSlotBrake]}));
    if (analog_right_trigger(s.desc)) set_axis(s, GamepadAxis::RightTrigger, std::max({0.0f, m.axes[kSlotRTrigger], m.axes[kSlotGas]}));
    s.dpad_hat[0] = hat_step(m.hat_y) < 0;
    s.dpad_hat[1] = hat_step(m.hat_x) > 0;
    s.dpad_hat[2] = hat_step(m.hat_y) > 0;
    s.dpad_hat[3] = hat_step(m.hat_x) < 0;
    sync_dpad(s);
}

bool same_state(const GamepadState& a, const GamepadState& b) noexcept {
    return std::equal(std::begin(a.buttons), std::end(a.buttons), std::begin(b.buttons)) && std::equal(std::begin(a.axes), std::end(a.axes), std::begin(b.axes));
}

}  // namespace

std::uint32_t pad_button_mask(std::span<const bool> has, bool hat) noexcept {
    // the bit of each of kPadMaskKeys: the button's number in a row, 32 and up fill the mask
    constexpr std::uint8_t kBit[kPadMaskKeyCount] = {0, 1, 2, 3, 4, 6, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 4, 0, 15, 16, 17, 18,
                                                     20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32, 32, 32, 32};
    std::uint32_t mask = hat ? 0x7800u : 0u;
    for (std::uint32_t i = 0; i < kPadMaskKeyCount && i < has.size(); ++i)
        if (has[i]) mask |= kBit[i] < 32 ? std::uint32_t{1} << kBit[i] : 0xFFFFFFFFu;
    return mask;
}

std::uint16_t pad_axis_mask(const PadDescriptor& desc) noexcept {
    std::uint32_t count = 0;
    for (std::uint32_t i = 0; i < kPadAxisCount; ++i) count += static_cast<std::uint32_t>((desc.axes >> i) & 1u);
    std::uint32_t mask = (count >= 2 ? 0x0003u : 0u) | (count >= 4 ? 0x000Cu : 0u) | (count >= 6 ? 0x0030u : 0u);
    if (has_axis(desc, kSlotZ) && (has_axis(desc, kSlotRx) || has_axis(desc, kSlotRy))) mask |= 0x8000u;
    return static_cast<std::uint16_t>(mask);
}

controller_map::DeviceId pad_device_id(const PadDescriptor& desc) noexcept {
    controller_map::DeviceId id;
    id.host = controller_map::Host::Android;
    if (desc.vendor == 0 || desc.product == 0) return id;  // the rows name such a device by its text, which is not read
    id.bus = 0x0005;
    id.vendor = desc.vendor;
    id.product = desc.product;
    id.version = static_cast<std::uint16_t>(desc.button_mask & 0xFFFFu);
    id.tail = pad_axis_mask(desc);
    return id;
}

bool pad_claims(const PadDescriptor& desc) noexcept {
    const bool gamepad = (desc.sources & kSourceGamepad) == kSourceGamepad;
    const bool joystick = (desc.sources & kSourceJoystick) == kSourceJoystick;
    if (gamepad && desc.has_south) return true;
    controller_map::Mapping unused;
    return (gamepad || joystick) && controller_map::find(pad_device_id(desc), unused) != controller_map::Found::None;
}

std::uint32_t pad_raw_button(std::int32_t keycode) noexcept {
    switch (keycode) {
        case kPadKeyA: return 0;
        case kPadKeyB: return 1;
        case kPadKeyX: return 2;
        case kPadKeyY: return 3;
        case kPadKeySelect: return 4;
        case kPadKeyMode: return 5;
        case kPadKeyStart: return 6;
        case kPadKeyThumbL: return 7;
        case kPadKeyThumbR: return 8;
        case kPadKeyL1: return 9;
        case kPadKeyR1: return 10;
        case kPadKeyDpadUp: return 11;
        case kPadKeyDpadDown: return 12;
        case kPadKeyDpadLeft: return 13;
        case kPadKeyDpadRight: return 14;
        case kPadKeyL2: return 15;
        case kPadKeyR2: return 16;
        case kPadKeyC: return 17;
        case kPadKeyZ: return 18;
        default: break;
    }
    if (keycode >= kPadKey1 && keycode <= kPadKey16) return 20u + static_cast<std::uint32_t>(keycode - kPadKey1);
    return kNoRawButton;
}

GamepadInfo pad_info(const PadDescriptor& desc) noexcept {
    GamepadInfo info;
    info.vendor = desc.vendor;
    info.product = desc.product;
    std::memcpy(info.name, desc.name, sizeof info.name);
    info.name[sizeof info.name - 1] = '\0';
    info.source = GamepadInfoSource::Table;
    info.device_class = backend::classify_gamepad(desc.vendor, desc.product);
    info.rumble = desc.vibrators > 0;
    return info;
}

PadRumble encode_pad_rumble(const PadDescriptor& desc, float low, float high) noexcept {
    PadRumble r;
    if (desc.vibrators == 0) return r;
    const float l = std::clamp(low, 0.0f, 1.0f), h = std::clamp(high, 0.0f, 1.0f);
    r.supported = true;
    r.device = desc.device;
    r.count = desc.vibrators > 1 ? std::uint8_t{2} : std::uint8_t{1};
    r.amplitude[0] = core::saturate_cast<std::uint8_t>(std::round((r.count == 1 ? std::max(l, h) : l) * 255.0f));
    r.amplitude[1] = r.count == 1 ? std::uint8_t{0} : core::saturate_cast<std::uint8_t>(std::round(h * 255.0f));
    return r;
}

std::uint32_t pad_row_button(std::int32_t keycode) noexcept {
    if (keycode == kPadKeyBack) return 4;
    if (keycode == kPadKeyMenu) return 6;
    if (keycode == kPadKeyDpadCenter) return 0;
    return pad_raw_button(keycode);
}

bool PadSession::has_free_slot(const pads::Sink& sink) const noexcept {
    for (std::uint32_t i = 0; i < kMaxGamepads; ++i)
        if (!slots[i].occupied && !sink.taken(i)) return true;
    return false;
}

bool PadSession::connect(const PadDescriptor& desc, const pads::Sink& sink) noexcept {
    if (!pad_claims(desc) || slot_of(desc.device) != kNoSlot) return false;
    for (std::uint32_t i = 0; i < kMaxGamepads; ++i) {
        if (slots[i].occupied || sink.taken(i)) continue;
        configure(slots[i], desc);
        sink.connect(i, pad_info(desc));
        sink.state(i, slots[i].state);
        return true;
    }
    return false;
}

bool PadSession::disconnect(std::int32_t device, const pads::Sink& sink) noexcept {
    const std::uint32_t slot = slot_of(device);
    if (slot == kNoSlot) return false;
    slots[slot] = Slot{};
    sink.disconnect(slot);
    return true;
}

bool PadSession::key(const PadKey& event, const pads::Sink& sink) noexcept {
    const std::uint32_t slot = slot_of(event.device);
    if (slot == kNoSlot) return false;
    const GamepadState before = slots[slot].state;
    if (!apply_key(slots[slot], event.keycode, event.down)) return false;
    if (!same_state(before, slots[slot].state)) sink.state(slot, slots[slot].state);
    return true;
}

bool PadSession::motion(const PadMotion& sample, const pads::Sink& sink) noexcept {
    const std::uint32_t slot = slot_of(sample.device);
    if (slot == kNoSlot) return false;
    const GamepadState before = slots[slot].state;
    apply_motion(slots[slot], sample);
    if (!same_state(before, slots[slot].state)) sink.state(slot, slots[slot].state);
    return true;
}

void PadSession::retain(std::span<const std::int32_t> devices, const pads::Sink& sink) noexcept {
    for (std::uint32_t i = 0; i < kMaxGamepads; ++i) {
        if (!slots[i].occupied || std::find(devices.begin(), devices.end(), slots[i].desc.device) != devices.end()) continue;
        slots[i] = Slot{};
        sink.disconnect(i);
    }
}

void PadSession::remap(const pads::Sink& sink) noexcept {
    for (std::uint32_t i = 0; i < kMaxGamepads; ++i) {
        if (!slots[i].occupied) continue;
        const PadDescriptor desc = slots[i].desc;
        if (!pad_claims(desc)) {
            slots[i] = Slot{};
            sink.disconnect(i);
            continue;
        }
        configure(slots[i], desc);
        sink.state(i, slots[i].state);
    }
}

void PadSession::shutdown(const pads::Sink& sink) noexcept {
    for (std::uint32_t i = 0; i < kMaxGamepads; ++i) {
        if (!slots[i].occupied) continue;
        slots[i] = Slot{};
        sink.disconnect(i);
    }
}

PadRumble PadSession::rumble(std::uint32_t slot, float low, float high) const noexcept {
    if (slot >= kMaxGamepads || !slots[slot].occupied) return PadRumble{};
    return encode_pad_rumble(slots[slot].desc, low, high);
}

std::uint32_t PadSession::slot_of(std::int32_t device) const noexcept {
    for (std::uint32_t i = 0; i < kMaxGamepads; ++i)
        if (slots[i].occupied && slots[i].desc.device == device) return i;
    return kNoSlot;
}

std::uint32_t PadSession::count() const noexcept {
    std::uint32_t n = 0;
    for (const Slot& s : slots) n += s.occupied ? 1u : 0u;
    return n;
}

bool PadSession::any_vibrator() const noexcept {
    for (const Slot& s : slots)
        if (s.occupied && s.desc.vibrators != 0) return true;
    return false;
}

bool is_joystick(const PadDescriptor& desc) noexcept { return (desc.sources & kSourceJoystick) == kSourceJoystick && !pad_claims(desc); }

std::uint32_t admit_joystick(JoystickTracker& tracker, std::int32_t device) noexcept {
    const auto key = static_cast<std::uint64_t>(device);
    if (const std::uint32_t slot = tracker.slots.find(key); slot != kNoJoystick) return slot;
    const std::uint32_t slot = tracker.slots.take(key);
    if (slot == kNoJoystick) return slot;
    tracker.states[slot] = JoystickState{};
    tracker.states[slot].connected = true;
    return slot;
}

std::uint32_t release_joystick(JoystickTracker& tracker, std::int32_t device) noexcept {
    const std::uint32_t slot = tracker.slots.release(static_cast<std::uint64_t>(device));
    if (slot != kNoJoystick) tracker.states[slot] = JoystickState{};
    return slot;
}

std::uint32_t joystick_motion(JoystickTracker& tracker, const PadMotion& motion) noexcept {
    const std::uint32_t slot = tracker.slots.find(static_cast<std::uint64_t>(motion.device));
    if (slot == kNoJoystick) return slot;
    const auto axis = [](float v) { return std::isfinite(v) ? std::clamp(v, -1.0f, 1.0f) : 0.0f; };
    JoystickState& s = tracker.states[slot];
    s.stick_x = axis(motion.axes[kSlotX]);
    s.stick_y = axis(0.0f - motion.axes[kSlotY]);
    s.z = axis(motion.axes[kSlotZ] + motion.axes[kSlotThrottle]);
    s.twist = axis(motion.axes[kSlotRz] + motion.axes[kSlotRudder]);
    s.hat_x = axis(motion.hat_x);
    s.hat_y = axis(0.0f - motion.hat_y);
    return slot;
}

std::uint32_t joystick_key(JoystickTracker& tracker, const PadKey& key) noexcept {
    if (key.keycode < kPadKey1 || key.keycode > kPadKey16) return kNoJoystick;
    const std::uint32_t slot = tracker.slots.find(static_cast<std::uint64_t>(key.device));
    if (slot != kNoJoystick) tracker.states[slot].buttons[key.keycode - kPadKey1] = key.down;
    return slot;
}

}  // namespace jage::platform::android
