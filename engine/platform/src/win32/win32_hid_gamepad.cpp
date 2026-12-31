#include "win32_hid_gamepad.hpp"

#include <algorithm>
#include <cstring>

#include "jage/platform/backend.hpp"
#include "win32_hid_rumble.hpp"

namespace jage::platform::hid {
namespace {

// -1 to 1 around the range's middle step, the upper of the two where the count of steps is even: 128 of 0 to 255 is the rest
float normalize(std::int32_t value, const AxisCaps& caps) noexcept {
    const std::int64_t lo = caps.minimum, hi = caps.maximum;
    if (hi <= lo) return 0.0f;
    const std::int64_t centre = lo + (hi - lo + 1) / 2;
    const std::int64_t v = std::clamp<std::int64_t>(value, lo, hi);
    if (v >= centre) return hi > centre ? static_cast<float>(static_cast<double>(v - centre) / static_cast<double>(hi - centre)) : 0.0f;
    return static_cast<float>(static_cast<double>(v - centre) / static_cast<double>(centre - lo));
}

void configure(Session::Slot& s, const Descriptor& desc) noexcept {
    s = Session::Slot{};
    s.occupied = true;
    s.desc = desc;
    s.state.connected = true;
    s.mapped = controller_map::find(device_id(desc), s.mapping) != controller_map::Found::None;
    if (!s.mapped) s.mapping = default_mapping(desc);
}

void translate(Session::Slot& s, const Report& report) noexcept {
    // a pad may send its fields in several reports: what one does not carry keeps its last value
    if (report.has_buttons) s.last.buttons = report.buttons;
    for (std::uint32_t i = 0; i < s.desc.axis_count; ++i) {
        if (((report.axis_mask >> i) & 1u) == 0) continue;
        s.last.axes[i] = report.axes[i];
        s.seen_axes |= 1u << i;
    }
    if (report.has_hat) {
        s.last.has_hat = true;
        s.last.hat = report.hat;
    }
    controller_map::RawPad raw;
    raw.buttons = s.last.buttons;
    raw.axis_count = static_cast<std::uint8_t>(s.desc.axis_count);
    raw.absent_axes = ~std::uint64_t{s.seen_axes} & ((std::uint64_t{1} << s.desc.axis_count) - 1u);
    for (std::uint32_t i = 0; i < s.desc.axis_count; ++i) raw.axes[i] = normalize(s.last.axes[i], s.desc.axes[i]);
    if (s.desc.has_hat && s.last.has_hat) raw.hat = hat_bits(s.last.hat, s.desc.hat_minimum, s.desc.hat_maximum);
    controller_map::apply(s.mapping, raw, s.state);
}

}  // namespace

bool path_is_xinput(std::string_view interface_path) noexcept {
    for (std::size_t i = 0; i + 3 <= interface_path.size(); ++i) {
        const char a = interface_path[i], b = interface_path[i + 1];
        if ((a == 'I' || a == 'i') && (b == 'G' || b == 'g') && interface_path[i + 2] == '_') return true;
    }
    return false;
}

controller_map::DeviceId device_id(const Descriptor& desc) noexcept {
    controller_map::DeviceId id;
    id.host = controller_map::Host::Windows;
    id.bus = 0x0003;  // the rows name every pad with a vendor and a product id as a USB one, whatever its link
    id.vendor = desc.vendor;
    id.product = desc.product;
    return id;
}

controller_map::Mapping default_mapping(const Descriptor& desc) noexcept {
    controller_map::Mapping m;
    (void)controller_map::parse_bindings(kDefaultBindings, m);
    const auto axis = [&desc](std::uint16_t usage) noexcept {
        controller_map::Source s;
        for (std::uint32_t i = 0; i < desc.axis_count; ++i) {
            if (desc.axes[i].usage != usage) continue;
            s.kind = controller_map::Source::Kind::Axis;
            s.index = static_cast<std::uint8_t>(i);
        }
        return s;
    };
    const auto bind = [&m](GamepadAxis target, const controller_map::Source& s) noexcept {
        if (s.kind != controller_map::Source::Kind::None) m.axes[static_cast<int>(target)] = s;
    };
    const controller_map::Source z = axis(kUsageZ), rz = axis(kUsageRz), rx = axis(kUsageRx), ry = axis(kUsageRy);
    const bool z_stick = z.kind != controller_map::Source::Kind::None && rz.kind != controller_map::Source::Kind::None;
    bind(GamepadAxis::LeftX, axis(kUsageX));
    bind(GamepadAxis::LeftY, axis(kUsageY));
    bind(GamepadAxis::RightX, z_stick ? z : rx);
    bind(GamepadAxis::RightY, z_stick ? rz : ry);
    if (z_stick && rx.kind != controller_map::Source::Kind::None && ry.kind != controller_map::Source::Kind::None) {
        bind(GamepadAxis::LeftTrigger, rx);
        bind(GamepadAxis::RightTrigger, ry);
    }
    return m;
}

bool add_axis(Descriptor& desc, std::uint16_t usage, std::int32_t minimum, std::int32_t maximum) noexcept {
    if (usage < kUsageX || usage > kUsageDial || desc.axis_count >= kMaxAxes) return false;
    std::uint32_t at = 0;
    while (at < desc.axis_count && desc.axes[at].usage < usage) ++at;
    if (at < desc.axis_count && desc.axes[at].usage == usage) return false;
    for (std::uint32_t i = desc.axis_count; i > at; --i) desc.axes[i] = desc.axes[i - 1];
    desc.axes[at] = AxisCaps{usage, minimum, maximum};
    ++desc.axis_count;
    return true;
}

std::int32_t sign_extend(std::uint32_t raw, std::uint32_t bits) noexcept {
    if (bits == 0 || bits >= 32) return static_cast<std::int32_t>(raw);
    const std::uint32_t sign = std::uint32_t{1} << (bits - 1);
    const std::uint32_t value = raw & ((sign << 1) - 1u);
    return static_cast<std::int32_t>(value ^ sign) - static_cast<std::int32_t>(sign);
}

std::uint8_t hat_bits(std::int32_t value, std::int32_t minimum, std::int32_t maximum) noexcept {
    using namespace controller_map;
    if (value < minimum || value > maximum) return 0;
    const std::int64_t step = static_cast<std::int64_t>(value) - minimum, span = static_cast<std::int64_t>(maximum) - minimum;
    if (span == 7) {
        constexpr std::uint8_t kEight[] = {kHatUp, kHatUp | kHatRight, kHatRight, kHatRight | kHatDown, kHatDown, kHatDown | kHatLeft, kHatLeft, kHatLeft | kHatUp};
        return kEight[step];
    }
    if (span == 3) {
        constexpr std::uint8_t kFour[] = {kHatUp, kHatRight, kHatDown, kHatLeft};
        return kFour[step];
    }
    return 0;
}

bool claims(const Descriptor& desc) noexcept {
    if (desc.xinput || desc.usage_page != kPageDesktop || desc.button_count == 0 || desc.axis_count < 2) return false;
    if (desc.usage == kUsageGamepad) return true;
    controller_map::Mapping unused;
    return desc.usage == kUsageJoystick && controller_map::find(device_id(desc), unused) != controller_map::Found::None;
}

GamepadInfo make_info(const Descriptor& desc) noexcept {
    GamepadInfo info;
    info.vendor = desc.vendor;
    info.product = desc.product;
    std::memcpy(info.name, desc.name, sizeof info.name);
    info.name[sizeof info.name - 1] = '\0';
    info.source = GamepadInfoSource::Table;
    info.device_class = backend::classify_gamepad(desc.vendor, desc.product);
    info.rumble = rumble_reaches(desc);
    return info;
}

bool Session::connect(const Descriptor& desc, const pads::Sink& sink) noexcept {
    if (!claims(desc) || slot_of(desc.device) != kNoSlot) return false;
    for (std::uint32_t i = kFirstSlot; i < kMaxGamepads; ++i) {
        if (slots[i].occupied || sink.taken(i)) continue;
        configure(slots[i], desc);
        sink.connect(i, make_info(desc));
        sink.state(i, slots[i].state);
        return true;
    }
    return false;
}

bool Session::disconnect(std::uint64_t device, const pads::Sink& sink) noexcept {
    const std::uint32_t slot = slot_of(device);
    if (slot == kNoSlot) return false;
    slots[slot] = Slot{};
    sink.disconnect(slot);
    return true;
}

bool Session::report(std::uint64_t device, const Report& input, const pads::Sink& sink) noexcept {
    const std::uint32_t slot = slot_of(device);
    if (slot == kNoSlot) return false;
    translate(slots[slot], input);
    sink.state(slot, slots[slot].state);
    return true;
}

void Session::remap(const pads::Sink& sink) noexcept {
    for (std::uint32_t i = 0; i < kMaxGamepads; ++i) {
        if (!slots[i].occupied) continue;
        const Descriptor desc = slots[i].desc;
        if (!claims(desc)) {
            slots[i] = Slot{};
            sink.disconnect(i);
            continue;
        }
        configure(slots[i], desc);
        sink.state(i, slots[i].state);
    }
}

void Session::shutdown(const pads::Sink& sink) noexcept {
    for (std::uint32_t i = 0; i < kMaxGamepads; ++i) {
        if (!slots[i].occupied) continue;
        slots[i] = Slot{};
        sink.disconnect(i);
    }
}

std::uint32_t Session::slot_of(std::uint64_t device) const noexcept {
    for (std::uint32_t i = 0; i < kMaxGamepads; ++i)
        if (slots[i].occupied && slots[i].desc.device == device) return i;
    return kNoSlot;
}

std::uint32_t Session::count() const noexcept {
    std::uint32_t n = 0;
    for (const Slot& s : slots) n += s.occupied ? 1u : 0u;
    return n;
}

}  // namespace jage::platform::hid
