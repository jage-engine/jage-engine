#include "linux_gamepad_translate.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "jage/core/diagnostics.hpp"
#include "jage/core/saturate.hpp"
#include "jage/platform/backend.hpp"

namespace jage::platform::linux_evdev {
namespace {

float normalize_stick(std::int32_t value, const AbsRange& r) noexcept {
    if (!r.present || r.maximum <= r.minimum) return 0.0f;
    if (r.minimum < 0 && r.maximum > 0) {
        if (value >= 0) {
            const double norm = static_cast<double>(value) / static_cast<double>(r.maximum);
            return std::clamp(static_cast<float>(norm), 0.0f, 1.0f);
        }
        const double norm = static_cast<double>(value) / -static_cast<double>(r.minimum);
        return std::clamp(static_cast<float>(norm), -1.0f, 0.0f);
    }
    const double span = static_cast<double>(r.maximum) - static_cast<double>(r.minimum);
    const double norm = 2.0 * (static_cast<double>(value) - static_cast<double>(r.minimum)) / span - 1.0;
    return std::clamp(static_cast<float>(norm), -1.0f, 1.0f);
}

float normalize_trigger(std::int32_t value, const AbsRange& r) noexcept {
    if (!r.present || r.maximum <= r.minimum) return 0.0f;
    const double span = static_cast<double>(r.maximum) - static_cast<double>(r.minimum);
    const double norm = (static_cast<double>(value) - static_cast<double>(r.minimum)) / span;
    return std::clamp(static_cast<float>(norm), 0.0f, 1.0f);
}

bool has_analog_triggers(const PadTranslator& t) noexcept {
    return (!t.alt_right_stick_z_rz && (t.desc.abs_z.present || t.desc.abs_rz.present)) || t.triggers_on_hat2;
}

void sync_dpad(PadTranslator& t) noexcept {
    t.state.buttons[static_cast<int>(GamepadButton::DpadUp)] = t.dpad_btn[0] || t.dpad_hat[0];
    t.state.buttons[static_cast<int>(GamepadButton::DpadRight)] = t.dpad_btn[1] || t.dpad_hat[1];
    t.state.buttons[static_cast<int>(GamepadButton::DpadDown)] = t.dpad_btn[2] || t.dpad_hat[2];
    t.state.buttons[static_cast<int>(GamepadButton::DpadLeft)] = t.dpad_btn[3] || t.dpad_hat[3];
}

void set_btn(PadTranslator& t, GamepadButton b, bool down) noexcept {
    t.state.buttons[static_cast<int>(b)] = down;
}

void set_axis(PadTranslator& t, GamepadAxis a, float v) noexcept {
    t.state.axes[static_cast<int>(a)] = v;
}

bool apply_key(PadTranslator& t, std::uint16_t code, bool down) noexcept {
    if (t.use_joystick_button_bank) {
        switch (code) {
            case kBtnTrigger: set_btn(t, GamepadButton::Y, down); return true;
            case kBtnThumb: set_btn(t, GamepadButton::B, down); return true;
            case kBtnThumb2: set_btn(t, GamepadButton::A, down); return true;
            case kBtnTop: set_btn(t, GamepadButton::X, down); return true;
            case kBtnTop2: set_btn(t, GamepadButton::LeftBumper, down); return true;
            case kBtnPinkie: set_btn(t, GamepadButton::RightBumper, down); return true;
            case kBtnBase:
                if (!has_analog_triggers(t)) set_axis(t, GamepadAxis::LeftTrigger, down ? 1.0f : 0.0f);
                return true;
            case kBtnBase2:
                if (!has_analog_triggers(t)) set_axis(t, GamepadAxis::RightTrigger, down ? 1.0f : 0.0f);
                return true;
            case kBtnBase3: set_btn(t, GamepadButton::Back, down); return true;
            case kBtnBase4: set_btn(t, GamepadButton::Start, down); return true;
            case kBtnBase5: set_btn(t, GamepadButton::LeftStick, down); return true;
            case kBtnBase6: set_btn(t, GamepadButton::RightStick, down); return true;
            default: break;
        }
    }
    switch (code) {
        case kBtnSouth: set_btn(t, GamepadButton::A, down); return true;
        case kBtnEast: set_btn(t, GamepadButton::B, down); return true;
        case kBtnNorth: set_btn(t, GamepadButton::Y, down); return true;
        case kBtnWest: set_btn(t, GamepadButton::X, down); return true;
        case kBtnTl: set_btn(t, GamepadButton::LeftBumper, down); return true;
        case kBtnTr: set_btn(t, GamepadButton::RightBumper, down); return true;
        case kBtnTl2:
            if (!has_analog_triggers(t)) set_axis(t, GamepadAxis::LeftTrigger, down ? 1.0f : 0.0f);
            return true;
        case kBtnTr2:
            if (!has_analog_triggers(t)) set_axis(t, GamepadAxis::RightTrigger, down ? 1.0f : 0.0f);
            return true;
        case kBtnSelect: set_btn(t, GamepadButton::Back, down); return true;
        case kBtnStart: set_btn(t, GamepadButton::Start, down); return true;
        case kBtnMode: set_btn(t, GamepadButton::Guide, down); return true;
        case kBtnThumbL: set_btn(t, GamepadButton::LeftStick, down); return true;
        case kBtnThumbR: set_btn(t, GamepadButton::RightStick, down); return true;
        case kBtnDpadUp: t.dpad_btn[0] = down; sync_dpad(t); return true;
        case kBtnDpadRight: t.dpad_btn[1] = down; sync_dpad(t); return true;
        case kBtnDpadDown: t.dpad_btn[2] = down; sync_dpad(t); return true;
        case kBtnDpadLeft: t.dpad_btn[3] = down; sync_dpad(t); return true;
        default: return false;
    }
}

// a hat of three steps is a D-pad, whether the device counts them -1 to 1 or 0 to 2
bool is_dpad_hat_axis(const AbsRange& r) noexcept {
    return r.present && static_cast<std::int64_t>(r.maximum) - static_cast<std::int64_t>(r.minimum) == 2;
}

int hat_direction(std::int32_t value, const AbsRange& r) noexcept {
    const std::int64_t middle = static_cast<std::int64_t>(r.minimum) + 1;
    return value < middle ? -1 : (value > middle ? 1 : 0);
}

void set_raw_hat(PadTranslator& t, std::uint8_t negative, std::uint8_t positive, int direction) noexcept {
    t.raw.hat = static_cast<std::uint8_t>(t.raw.hat & ~(negative | positive));
    if (direction < 0) t.raw.hat = static_cast<std::uint8_t>(t.raw.hat | negative);
    if (direction > 0) t.raw.hat = static_cast<std::uint8_t>(t.raw.hat | positive);
}

bool apply_mapped_key(PadTranslator& t, std::uint16_t code, bool down) noexcept {
    for (std::uint32_t i = 0; i < t.desc.raw_button_count; ++i) {
        if (t.desc.raw_buttons[i] != code) continue;
        const std::uint64_t bit = std::uint64_t{1} << i;
        t.raw.buttons = down ? (t.raw.buttons | bit) : (t.raw.buttons & ~bit);
        return true;
    }
    return false;
}

// three steps go by their middle; a wider digital hat is pressed past a third of its travel from 0
int raw_hat_direction(std::int32_t value, const AbsRange& r) noexcept {
    if (is_dpad_hat_axis(r)) return hat_direction(value, r);
    if (value < 0 && (value <= r.minimum || value < r.minimum / 3)) return -1;
    if (value > 0 && (value >= r.maximum || value > r.maximum / 3)) return 1;
    return 0;
}

bool apply_mapped_abs(PadTranslator& t, std::uint16_t code, std::int32_t value) noexcept {
    if (t.desc.has_raw_hat && code == t.desc.raw_hat_code && t.desc.raw_hat_x.present) {
        set_raw_hat(t, controller_map::kHatLeft, controller_map::kHatRight, raw_hat_direction(value, t.desc.raw_hat_x));
        return true;
    }
    if (t.desc.has_raw_hat && code == t.desc.raw_hat_code + 1 && t.desc.raw_hat_y.present) {
        set_raw_hat(t, controller_map::kHatUp, controller_map::kHatDown, raw_hat_direction(value, t.desc.raw_hat_y));
        return true;
    }
    for (std::uint32_t i = 0; i < t.desc.raw_axis_count; ++i) {
        if (t.desc.raw_axes[i] != code) continue;
        t.raw.axes[i] = normalize_stick(value, t.desc.raw_axis_range[i]);
        return true;
    }
    return false;
}

bool apply_abs(PadTranslator& t, std::uint16_t code, std::int32_t value) noexcept {
    switch (code) {
        case kAbsX:
            set_axis(t, GamepadAxis::LeftX, normalize_stick(value, t.desc.abs_x));
            return true;
        case kAbsY:
            set_axis(t, GamepadAxis::LeftY, -normalize_stick(value, t.desc.abs_y));
            return true;
        case kAbsRx:
            if (!t.alt_right_stick_z_rz) set_axis(t, GamepadAxis::RightX, normalize_stick(value, t.desc.abs_rx));
            return true;
        case kAbsRy:
            if (!t.alt_right_stick_z_rz) set_axis(t, GamepadAxis::RightY, -normalize_stick(value, t.desc.abs_ry));
            return true;
        case kAbsZ:
            if (t.alt_right_stick_z_rz) set_axis(t, GamepadAxis::RightX, normalize_stick(value, t.desc.abs_z));
            else if (t.desc.abs_z.present) set_axis(t, GamepadAxis::LeftTrigger, normalize_trigger(value, t.desc.abs_z));
            return true;
        case kAbsRz:
            if (t.alt_right_stick_z_rz) set_axis(t, GamepadAxis::RightY, -normalize_stick(value, t.desc.abs_rz));
            else if (t.desc.abs_rz.present) set_axis(t, GamepadAxis::RightTrigger, normalize_trigger(value, t.desc.abs_rz));
            return true;
        case kAbsHat0X:
            if (!is_dpad_hat_axis(t.desc.abs_hat0x)) return false;
            t.dpad_hat[3] = hat_direction(value, t.desc.abs_hat0x) < 0;
            t.dpad_hat[1] = hat_direction(value, t.desc.abs_hat0x) > 0;
            sync_dpad(t);
            return true;
        case kAbsHat0Y:
            if (!is_dpad_hat_axis(t.desc.abs_hat0y)) return false;
            t.dpad_hat[0] = hat_direction(value, t.desc.abs_hat0y) < 0;
            t.dpad_hat[2] = hat_direction(value, t.desc.abs_hat0y) > 0;
            sync_dpad(t);
            return true;
        case kAbsLeftTriggerHat2:
            if (t.triggers_on_hat2) set_axis(t, GamepadAxis::LeftTrigger, normalize_trigger(value, t.desc.abs_hat2y));
            return true;
        case kAbsRightTriggerHat2:
            if (t.triggers_on_hat2) set_axis(t, GamepadAxis::RightTrigger, normalize_trigger(value, t.desc.abs_hat2x));
            return true;
        default:
            return false;
    }
}

bool is_steam_deck_raw(const DeviceDescriptor& d) noexcept {
    return d.vendor == kVendorValve && d.product == kProductSteamDeck;
}

bool is_steam_input_virtual(const DeviceDescriptor& d) noexcept {
    return d.vendor == kVendorValve && d.product == kProductSteamInputVirtual;
}

std::uint32_t find_free_active(const EvdevSession& s) noexcept {
    for (std::uint32_t i = 0; i < kMaxGamepads; ++i)
        if (!s.active[i].occupied) return i;
    return EvdevSession::kNoSlot;
}

bool add_standby(EvdevSession& s, std::uint32_t node_id, const DeviceDescriptor& desc, bool writable) noexcept {
    for (std::uint32_t i = 0; i < kMaxGamepads; ++i) {
        if (!s.standby[i].occupied) {
            s.standby[i] = EvdevSession::Standby{true, node_id, writable, desc};
            return true;
        }
    }
    return false;
}

void remove_standby_at(EvdevSession& s, std::uint32_t idx) noexcept {
    for (std::uint32_t i = idx + 1; i < kMaxGamepads; ++i) s.standby[i - 1] = s.standby[i];
    s.standby[kMaxGamepads - 1] = EvdevSession::Standby{};
}

void move_active_to_standby(EvdevSession& s, std::uint32_t slot_idx, const EvdevSession::Sink& sink) noexcept {
    EvdevSession::Slot& slot = s.active[slot_idx];
    if (!slot.occupied) return;
    const std::uint32_t node_id = slot.node_id;
    const bool writable = slot.writable;
    const DeviceDescriptor desc = slot.translator.desc;
    slot = EvdevSession::Slot{};
    if (sink.on_disconnect != nullptr) sink.on_disconnect(slot_idx, sink.user);
    if (add_standby(s, node_id, desc, writable)) return;
    // Standby is compacted in arrival order; evict index 0 (oldest) so the displaced active pad is retained.
    remove_standby_at(s, 0);
    s.standby[kMaxGamepads - 1] = EvdevSession::Standby{true, node_id, writable, desc};
}

bool activate_in_slot(EvdevSession& s, std::uint32_t slot_idx, std::uint32_t node_id,
                      const DeviceDescriptor& desc, bool writable, const EvdevSession::Sink& sink) noexcept {
    EvdevSession::Slot& slot = s.active[slot_idx];
    slot.occupied = true;
    slot.node_id = node_id;
    slot.writable = writable;
    slot.translator.configure(desc);
    GamepadInfo info = make_gamepad_info(desc);
    info.rumble = info.rumble && writable;
    if (sink.on_connect != nullptr) sink.on_connect(slot_idx, info, sink.user);
    if (sink.on_state != nullptr) sink.on_state(slot_idx, slot.translator.state, sink.user);
    return true;
}

bool promote_ungrabbed_standby(EvdevSession& s, const EvdevSession::Sink& sink) noexcept {
    bool promoted_any = false;
    std::uint32_t i = 0;
    while (i < kMaxGamepads && s.standby[i].occupied) {
        const bool still_grabbed =
            sink.is_grabbed != nullptr ? sink.is_grabbed(s.standby[i].node_id, sink.user) : s.standby[i].desc.grabbed_by_other;
        if (still_grabbed) {
            ++i;
            continue;
        }
        const std::uint32_t free_slot = find_free_active(s);
        if (free_slot == EvdevSession::kNoSlot) break;
        DeviceDescriptor promoted = s.standby[i].desc;
        promoted.grabbed_by_other = false;
        const std::uint32_t promoted_id = s.standby[i].node_id;
        const bool promoted_writable = s.standby[i].writable;
        remove_standby_at(s, i);
        (void)activate_in_slot(s, free_slot, promoted_id, promoted, promoted_writable, sink);
        promoted_any = true;
    }
    return promoted_any;
}

}  // namespace

controller_map::DeviceId device_id(const DeviceDescriptor& desc) noexcept {
    controller_map::DeviceId id;
    id.host = controller_map::Host::Linux;
    id.bus = desc.bus;
    id.vendor = desc.vendor;
    id.product = desc.product;
    id.version = desc.version;
    // two ids the rows name by another version than the kernel gives
    constexpr std::uint16_t kPaddleKey = 0x2C0;
    const bool doubled_keys = std::find(desc.raw_buttons, desc.raw_buttons + desc.raw_button_count, kPaddleKey) != desc.raw_buttons + desc.raw_button_count;
    if (id.vendor == 0x045E && id.product == 0x0B05 && id.version == 0x0903 && doubled_keys) id.version = 0x0902;
    if (id.vendor == 0x3250 && (id.product == 0x1001 || id.product == 0x1002)) id.version = 0;
    id.crc = desc.name_crc;
    return id;
}

bool mapping_row(const DeviceDescriptor& desc, controller_map::Mapping& out) noexcept {
    if (desc.raw_button_count == 0) return false;
    const controller_map::DeviceId id = device_id(desc);
    const controller_map::Found found = controller_map::find(id, out);
    if (found == controller_map::Found::None) return false;
    if (found == controller_map::Found::ProjectExact) return true;
    // only the pads the tests pin a reading of keep the backend's own
    return !controller_map::reads_built_in(id);
}

bool is_gamepad_device(const DeviceDescriptor& desc) noexcept {
    if (desc.has_accelerometer_prop || desc.has_keyboard_letters) return false;
    if (desc.has_touch_mt && !desc.has_btn_south) return false;
    if (!desc.has_ev_key || !desc.has_ev_abs) return false;
    if (!desc.has_btn_south && !desc.has_joystick_buttons) {
        // a pad of neither button bank is one only when a mapping row names it
        controller_map::Mapping unused;
        return desc.raw_axis_count >= 2 && mapping_row(desc, unused);
    }
    return desc.abs_x.present && desc.abs_y.present;
}

void collect_raw_buttons(DeviceDescriptor& desc, bool (*has)(std::uint16_t code, void* user), void* user) noexcept {
    desc.raw_button_count = 0;
    const auto add = [&](std::uint16_t first, std::uint16_t last) {
        for (std::uint32_t code = first; code <= last && desc.raw_button_count < controller_map::kMaxRawButtons; ++code)
            if (has(static_cast<std::uint16_t>(code), user)) desc.raw_buttons[desc.raw_button_count++] = static_cast<std::uint16_t>(code);
    };
    add(kBtnJoystick, static_cast<std::uint16_t>(kKeyMax - 1));
    add(0, static_cast<std::uint16_t>(kBtnJoystick - 1));
}

bool hat_pair_is_digital(const AbsRange& x, const AbsRange& y) noexcept {
    if (!x.present && !y.present) return false;
    const auto unit = [](const AbsRange& r) { return !r.present || (r.minimum == -1 && r.maximum == 1); };
    const auto plain = [](const AbsRange& r) { return !r.present || !r.analog; };
    return (unit(x) && unit(y)) || (plain(x) && plain(y));
}

bool add_raw_hat(DeviceDescriptor& desc, std::uint16_t code_x, const AbsRange& x, const AbsRange& y) noexcept {
    if (!hat_pair_is_digital(x, y)) return false;
    if (desc.has_raw_hat) return true;
    desc.has_raw_hat = true;
    desc.raw_hat_code = code_x;
    desc.raw_hat_x = x;
    desc.raw_hat_y = y;
    return true;
}

bool add_raw_axis(DeviceDescriptor& desc, std::uint16_t code, const AbsRange& range) noexcept {
    if (desc.raw_axis_count >= controller_map::kMaxRawAxes) return false;
    desc.raw_axes[desc.raw_axis_count] = code;
    desc.raw_axis_range[desc.raw_axis_count] = range;
    ++desc.raw_axis_count;
    return true;
}

bool parse_event_node_id(std::string_view name, std::uint32_t& out) noexcept {
    if (name.size() <= 5u || name.size() > 11u || name.substr(0, 5) != "event") return false;
    if (name.size() > 6u && name[5] == '0') return false;
    std::uint32_t value = 0;
    for (std::size_t i = 5u; i < name.size(); ++i) {
        const char ch = name[i];
        if (ch < '0' || ch > '9') return false;
        value = value * 10u + static_cast<std::uint32_t>(ch - '0');
    }
    out = value;
    return true;
}

void set_name(DeviceDescriptor& desc, std::string_view kernel_name) noexcept {
    kernel_name = kernel_name.substr(0, kernel_name.find('\0'));
    copy_utf8_name(kernel_name, desc.name);
    desc.name_crc = controller_map::crc16(kernel_name);
}

void copy_utf8_name(std::string_view src, char (&dst)[48]) noexcept {
    constexpr std::size_t kMax = sizeof(dst) - 1;
    std::size_t src_pos = 0, dst_pos = 0;
    while (src_pos < src.size() && src[src_pos] != '\0' && dst_pos < kMax) {
        const unsigned char c = static_cast<unsigned char>(src[src_pos]);
        std::size_t len = 0;
        if (c < 0x80u) len = 1;
        else if ((c & 0xE0u) == 0xC0u) len = 2;
        else if ((c & 0xF0u) == 0xE0u) len = 3;
        else if ((c & 0xF8u) == 0xF0u) len = 4;
        if (len == 0 || src_pos + len > src.size() || !core::valid_utf8(src.substr(src_pos, len))) {
            ++src_pos;
            continue;
        }
        if (dst_pos + len > kMax) break;
        std::memcpy(dst + dst_pos, src.data() + src_pos, len);
        dst_pos += len;
        src_pos += len;
    }
    std::memset(dst + dst_pos, 0, sizeof(dst) - dst_pos);
}

GamepadInfo make_gamepad_info(const DeviceDescriptor& desc) noexcept {
    GamepadInfo info;
    info.vendor = desc.vendor;
    info.product = desc.product;
    std::size_t n = 0;
    while (n < sizeof(desc.name) && desc.name[n] != '\0') ++n;
    copy_utf8_name(std::string_view(desc.name, n), info.name);
    info.source = GamepadInfoSource::Table;
    info.device_class = backend::classify_gamepad(desc.vendor, desc.product);
    info.rumble = desc.has_ff_rumble;
    return info;
}

RumbleCommand encode_rumble(bool supports_ff_rumble, bool writable, float low, float high) noexcept {
    RumbleCommand cmd;
    if (!supports_ff_rumble || !writable) return cmd;
    const float cl = (low > 0.0f) ? (low < 1.0f ? low : 1.0f) : 0.0f;
    const float ch = (high > 0.0f) ? (high < 1.0f ? high : 1.0f) : 0.0f;
    cmd.supported = true;
    cmd.strong_magnitude = core::saturate_cast<std::uint16_t>(std::round(cl * 65535.0f));
    cmd.weak_magnitude = core::saturate_cast<std::uint16_t>(std::round(ch * 65535.0f));
    cmd.play = cmd.strong_magnitude != 0 || cmd.weak_magnitude != 0;
    return cmd;
}

void PadTranslator::configure(const DeviceDescriptor& d) noexcept {
    desc = d;
    state = GamepadState{};
    state.connected = true;
    use_joystick_button_bank = !d.has_btn_south && d.has_joystick_buttons;
    alt_right_stick_z_rz = !d.abs_rx.present && !d.abs_ry.present && d.abs_z.present && d.abs_rz.present &&
                           (d.has_btn_tl2 || d.has_btn_tr2 || use_joystick_button_bank);
    const bool z_rz_triggers = !alt_right_stick_z_rz && (d.abs_z.present || d.abs_rz.present);
    triggers_on_hat2 = !z_rz_triggers && (d.abs_hat2x.present || d.abs_hat2y.present);
    syn_dropped = false;
    std::fill(std::begin(dpad_btn), std::end(dpad_btn), false);
    std::fill(std::begin(dpad_hat), std::end(dpad_hat), false);
    raw = controller_map::RawPad{};
    raw.axis_count = d.raw_axis_count;
    mapped = mapping_row(d, mapping);
    if (mapped) {
        for (std::uint32_t i = 0; i < d.raw_axis_count; ++i) (void)apply_mapped_abs(*this, d.raw_axes[i], d.raw_axis_range[i].value);
        if (d.has_raw_hat && d.raw_hat_x.present) (void)apply_mapped_abs(*this, d.raw_hat_code, d.raw_hat_x.value);
        if (d.has_raw_hat && d.raw_hat_y.present) (void)apply_mapped_abs(*this, static_cast<std::uint16_t>(d.raw_hat_code + 1), d.raw_hat_y.value);
        controller_map::apply(mapping, raw, state);
        return;
    }
    if (d.abs_x.present) (void)apply_abs(*this, kAbsX, d.abs_x.value);
    if (d.abs_y.present) (void)apply_abs(*this, kAbsY, d.abs_y.value);
    if (d.abs_rx.present) (void)apply_abs(*this, kAbsRx, d.abs_rx.value);
    if (d.abs_ry.present) (void)apply_abs(*this, kAbsRy, d.abs_ry.value);
    if (d.abs_z.present) (void)apply_abs(*this, kAbsZ, d.abs_z.value);
    if (d.abs_rz.present) (void)apply_abs(*this, kAbsRz, d.abs_rz.value);
    if (d.abs_hat0x.present) (void)apply_abs(*this, kAbsHat0X, d.abs_hat0x.value);
    if (d.abs_hat0y.present) (void)apply_abs(*this, kAbsHat0Y, d.abs_hat0y.value);
    if (d.abs_hat2x.present) (void)apply_abs(*this, kAbsHat2X, d.abs_hat2x.value);
    if (d.abs_hat2y.present) (void)apply_abs(*this, kAbsHat2Y, d.abs_hat2y.value);
}

bool PadTranslator::apply_events(std::span<const RawEvent> events) noexcept {
    bool changed = false;
    for (const RawEvent& ev : events) {
        if (ev.type == kEvSyn) {
            if (ev.code == kSynDropped) syn_dropped = true;
            else if (ev.code == kSynReport) changed = true;
        } else if (ev.type == kEvKey) {
            if (mapped ? apply_mapped_key(*this, ev.code, ev.value != 0) : apply_key(*this, ev.code, ev.value != 0)) changed = true;
        } else if (ev.type == kEvAbs) {
            if (mapped ? apply_mapped_abs(*this, ev.code, ev.value) : apply_abs(*this, ev.code, ev.value)) changed = true;
        }
    }
    if (mapped && changed) controller_map::apply(mapping, raw, state);
    return changed;
}

void PadTranslator::apply_resync(std::span<const std::pair<std::uint16_t, bool>> keys,
                                 std::span<const std::pair<std::uint16_t, std::int32_t>> abs_values) noexcept {
    if (mapped) {
        raw.buttons = 0;
        raw.hat = 0;
        syn_dropped = false;
        for (const auto& [code, down] : keys) (void)apply_mapped_key(*this, code, down);
        for (const auto& [code, value] : abs_values) (void)apply_mapped_abs(*this, code, value);
        controller_map::apply(mapping, raw, state);
        return;
    }
    std::fill(std::begin(state.buttons), std::end(state.buttons), false);
    std::fill(std::begin(dpad_btn), std::end(dpad_btn), false);
    std::fill(std::begin(dpad_hat), std::end(dpad_hat), false);
    if (!has_analog_triggers(*this)) {
        set_axis(*this, GamepadAxis::LeftTrigger, 0.0f);
        set_axis(*this, GamepadAxis::RightTrigger, 0.0f);
    }
    syn_dropped = false;
    for (const auto& [code, down] : keys) (void)apply_key(*this, code, down);
    for (const auto& [code, value] : abs_values) (void)apply_abs(*this, code, value);
}

void EvdevSession::clear() noexcept {
    for (Slot& slot : active) slot = Slot{};
    for (Standby& st : standby) st = Standby{};
}

void EvdevSession::shutdown(const Sink& sink) noexcept {
    for (std::uint32_t i = 0; i < kMaxGamepads; ++i) {
        if (!active[i].occupied) continue;
        active[i] = Slot{};
        if (sink.on_disconnect != nullptr) sink.on_disconnect(i, sink.user);
    }
    for (Standby& st : standby) st = Standby{};
}

bool EvdevSession::connect(std::uint32_t node_id, const DeviceDescriptor& desc, bool writable, const Sink& sink) noexcept {
    if (!is_gamepad_device(desc) || tracks_node(node_id)) return false;
    if (desc.grabbed_by_other || (is_steam_deck_raw(desc) && has_active_steam_input()))
        return add_standby(*this, node_id, desc, writable);
    if (is_steam_input_virtual(desc)) {
        for (std::uint32_t i = 0; i < kMaxGamepads; ++i) {
            if (!active[i].occupied) continue;
            if (is_steam_deck_raw(active[i].translator.desc)) {
                move_active_to_standby(*this, i, sink);
            } else if (!is_steam_input_virtual(active[i].translator.desc) &&
                       sink.is_grabbed != nullptr && sink.is_grabbed(active[i].node_id, sink.user)) {
                active[i].translator.desc.grabbed_by_other = true;
                move_active_to_standby(*this, i, sink);
            }
        }
    }
    const std::uint32_t free_slot = find_free_active(*this);
    if (free_slot == kNoSlot) return false;
    return activate_in_slot(*this, free_slot, node_id, desc, writable, sink);
}

bool EvdevSession::apply_events(std::uint32_t node_id, std::span<const RawEvent> events, const Sink& sink) noexcept {
    const std::uint32_t slot = slot_of(node_id);
    if (slot == kNoSlot) return false;
    if (active[slot].translator.apply_events(events) && sink.on_state != nullptr)
        sink.on_state(slot, active[slot].translator.state, sink.user);
    return true;
}

bool EvdevSession::apply_resync(std::uint32_t node_id, std::span<const std::pair<std::uint16_t, bool>> keys,
                                std::span<const std::pair<std::uint16_t, std::int32_t>> abs_values, const Sink& sink) noexcept {
    const std::uint32_t slot = slot_of(node_id);
    if (slot == kNoSlot) return false;
    active[slot].translator.apply_resync(keys, abs_values);
    if (sink.on_state != nullptr) sink.on_state(slot, active[slot].translator.state, sink.user);
    return true;
}

bool EvdevSession::disconnect(std::uint32_t node_id, const Sink& sink) noexcept {
    for (std::uint32_t i = 0; i < kMaxGamepads; ++i) {
        if (standby[i].occupied && standby[i].node_id == node_id) {
            remove_standby_at(*this, i);
            return true;
        }
    }
    const std::uint32_t slot = slot_of(node_id);
    if (slot == kNoSlot) return false;
    const bool was_steam_input = is_steam_input_virtual(active[slot].translator.desc);
    active[slot] = Slot{};
    if (sink.on_disconnect != nullptr) sink.on_disconnect(slot, sink.user);
    if (was_steam_input && !has_active_steam_input()) {
        (void)promote_ungrabbed_standby(*this, sink);
    }
    return true;
}

bool EvdevSession::reprobe_standby(const Sink& sink) noexcept {
    if (active_count() != 0 || standby_count() == 0 || has_active_steam_input()) return false;
    return promote_ungrabbed_standby(*this, sink);
}

void EvdevSession::remap(const Sink& sink) noexcept {
    for (std::uint32_t i = 0; i < kMaxGamepads; ++i) {
        if (!active[i].occupied) continue;
        const DeviceDescriptor desc = active[i].translator.desc;
        if (!is_gamepad_device(desc)) {
            active[i] = Slot{};
            if (sink.on_disconnect != nullptr) sink.on_disconnect(i, sink.user);
            continue;
        }
        active[i].translator.configure(desc);
        if (sink.on_state != nullptr) sink.on_state(i, active[i].translator.state, sink.user);
    }
}

RumbleCommand EvdevSession::set_rumble(std::uint32_t slot, float low, float high, const Sink& sink) noexcept {
    if (slot >= kMaxGamepads || !active[slot].occupied) return RumbleCommand{};
    const RumbleCommand cmd = encode_rumble(active[slot].translator.desc.has_ff_rumble, active[slot].writable, low, high);
    if (cmd.supported && sink.on_rumble != nullptr) sink.on_rumble(active[slot].node_id, cmd, sink.user);
    return cmd;
}

bool EvdevSession::tracks_node(std::uint32_t node_id) const noexcept {
    if (slot_of(node_id) != kNoSlot) return true;
    for (const Standby& st : standby)
        if (st.occupied && st.node_id == node_id) return true;
    return false;
}

std::uint32_t EvdevSession::slot_of(std::uint32_t node_id) const noexcept {
    for (std::uint32_t i = 0; i < kMaxGamepads; ++i)
        if (active[i].occupied && active[i].node_id == node_id) return i;
    return kNoSlot;
}

std::uint32_t EvdevSession::active_count() const noexcept {
    std::uint32_t n = 0;
    for (const Slot& slot : active) if (slot.occupied) ++n;
    return n;
}

std::uint32_t EvdevSession::standby_count() const noexcept {
    std::uint32_t n = 0;
    for (const Standby& st : standby) if (st.occupied) ++n;
    return n;
}

bool EvdevSession::has_active_steam_input() const noexcept {
    for (std::uint32_t i = 0; i < kMaxGamepads; ++i)
        if (active[i].occupied && is_steam_input_virtual(active[i].translator.desc)) return true;
    return false;
}

bool EvdevSession::any_rumble_capable() const noexcept {
    for (const Slot& slot : active)
        if (slot.occupied && slot.translator.desc.has_ff_rumble && slot.writable) return true;
    return false;
}

void EvdevPollBatch::push_event(const Event& ev) noexcept {
    if (event_count < std::size(events)) events[event_count++] = ev;
}

void EvdevPollBatch::on_connect(std::uint32_t slot, const GamepadInfo& gi) noexcept {
    if (slot >= kMaxGamepads) return;
    info_dirty[slot] = true;
    info[slot] = gi;
    needs_resync[slot] = true;
    Event ev;
    ev.type = EventType::GamepadConnected;
    ev.gamepad = slot;
    push_event(ev);
}

void EvdevPollBatch::on_state(std::uint32_t slot, const GamepadState& gs) noexcept {
    if (slot >= kMaxGamepads) return;
    state_dirty[slot] = true;
    state[slot] = gs;
}

void EvdevPollBatch::on_disconnect(std::uint32_t slot) noexcept {
    if (slot >= kMaxGamepads) return;
    info_dirty[slot] = false;
    info[slot] = GamepadInfo{};
    state_dirty[slot] = true;
    state[slot] = GamepadState{};
    needs_resync[slot] = false;
    Event ev;
    ev.type = EventType::GamepadDisconnected;
    ev.gamepad = slot;
    push_event(ev);
}

EvdevSession::Sink EvdevPollBatch::make_sink() noexcept {
    EvdevSession::Sink sink;
    sink.user = this;
    sink.on_connect = [](std::uint32_t slot, const GamepadInfo& gi, void* user) noexcept {
        static_cast<EvdevPollBatch*>(user)->on_connect(slot, gi);
    };
    sink.on_state = [](std::uint32_t slot, const GamepadState& gs, void* user) noexcept {
        static_cast<EvdevPollBatch*>(user)->on_state(slot, gs);
    };
    sink.on_disconnect = [](std::uint32_t slot, void* user) noexcept {
        static_cast<EvdevPollBatch*>(user)->on_disconnect(slot);
    };
    return sink;
}

void EvdevPollBatch::flush() const {
    for (std::uint32_t i = 0; i < kMaxGamepads; ++i) {
        if (info_dirty[i]) backend::set_gamepad_info(i, info[i]);
        else if (state_dirty[i] && !state[i].connected) backend::set_gamepad_info(i, GamepadInfo{});
        if (state_dirty[i]) backend::set_gamepad(i, state[i]);
    }
    for (std::size_t i = 0; i < event_count; ++i) backend::queue_event(events[i]);
}

}  // namespace jage::platform::linux_evdev
