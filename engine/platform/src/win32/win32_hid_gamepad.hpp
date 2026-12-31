#pragma once
// Pure translation of a HID gamepad's capabilities and input reports into GamepadState (manual 04, "Gamepads XInput does not drive"); no <windows.h> needed.
#include <cstdint>
#include <string_view>

#include "../common/controller_map.hpp"
#include "../common/gamepad_sink.hpp"
#include "jage/platform/window.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::platform::hid {

// HID usage tables: the generic desktop page, its joystick, gamepad, axis and hat usages, and the button page.
inline constexpr std::uint16_t kPageDesktop = 0x01, kPageButton = 0x09;
inline constexpr std::uint16_t kUsageJoystick = 0x04, kUsageGamepad = 0x05;
inline constexpr std::uint16_t kUsageX = 0x30, kUsageY = 0x31, kUsageZ = 0x32, kUsageRx = 0x33, kUsageRy = 0x34, kUsageRz = 0x35;
inline constexpr std::uint16_t kUsageSlider = 0x36, kUsageDial = 0x37, kUsageHat = 0x39;
inline constexpr std::uint32_t kMaxAxes = 8, kMaxButtons = 64;
// XInput reports its pads in slots 0 to 3; the pads read here take the lowest free slot above them.
inline constexpr std::uint32_t kFirstSlot = 4;

// The pads whose motors the backend drives, each through its own output report (manual 04, "Rumble through HID output reports").
enum class RumbleFamily : std::uint8_t { None, ShapesFirst, ShapesSecond, MirroredHd };
enum class Link : std::uint8_t { Usb, Bluetooth };

struct AxisCaps {
    std::uint16_t usage = 0;
    std::int32_t minimum = 0, maximum = 0;
};

// A HID device as its report descriptor and the system describe it. `axes` hold the device's X to Dial usages in the order of their usage.
struct Descriptor {
    std::uint64_t device = 0;  // the system's handle
    std::uint16_t vendor = 0, product = 0;
    std::uint16_t usage_page = 0, usage = 0;
    char name[48] = {};
    bool xinput = false;  // its interface path carries "IG_": XInput reports it
    std::uint8_t button_count = 0;
    std::uint8_t axis_count = 0;
    AxisCaps axes[kMaxAxes];
    bool has_hat = false;
    std::int32_t hat_minimum = 0, hat_maximum = 0;
    RumbleFamily rumble = RumbleFamily::None;  // by vendor and product
    Link link = Link::Usb;                     // by the interface path
    std::uint16_t output_length = 0;           // the longest output report with its id, as the system writes it
};

struct Report {
    bool has_buttons = true;         // the report carries the buttons
    std::uint64_t buttons = 0;       // bit i: the button of usage i + 1 is down
    std::uint32_t axis_mask = 0xFF;  // bit i: the report carries axes[i]
    std::int32_t axes[kMaxAxes] = {};  // by Descriptor::axes, in the device's logical units
    bool has_hat = false;            // the report carries the hat
    std::int32_t hat = 0;            // outside the hat's range: centred
};

[[nodiscard]] bool path_is_xinput(std::string_view interface_path) noexcept;
// Adds an axis in the order of the usages; false for another usage, a usage twice or a full list.
bool add_axis(Descriptor& desc, std::uint16_t usage, std::int32_t minimum, std::int32_t maximum) noexcept;
// A report field of `bits` bits whose logical minimum is negative, as a signed value.
[[nodiscard]] std::int32_t sign_extend(std::uint32_t raw, std::uint32_t bits) noexcept;
// The hat's directions as controller_map's bits: eight steps clockwise from up, or four.
[[nodiscard]] std::uint8_t hat_bits(std::int32_t value, std::int32_t minimum, std::int32_t maximum) noexcept;
// The one predicate: a device XInput does not report that is a gamepad by its usage, or a joystick by its usage that a mapping row names.
[[nodiscard]] bool claims(const Descriptor& desc) noexcept;
// rumble: the family has a known output report and the system writes one that long (rumble_reaches)
[[nodiscard]] GamepadInfo make_info(const Descriptor& desc) noexcept;
// The device's fields as the community's rows name them: bus USB whatever the link, vendor, product, version 0.
[[nodiscard]] controller_map::DeviceId device_id(const Descriptor& desc) noexcept;
// The buttons and the hat of a pad no row names: the layout most pads of this kind share. Its axes go by their usage (default_mapping).
inline constexpr std::string_view kDefaultBindings =
    "a:b1,b:b2,x:b0,y:b3,leftshoulder:b4,rightshoulder:b5,lefttrigger:b6,righttrigger:b7,back:b8,start:b9,leftstick:b10,rightstick:b11,"
    "dpup:h0.1,dpright:h0.2,dpdown:h0.4,dpleft:h0.8";
// kDefaultBindings with X and Y as the left stick, Z and Rz as the right one, else Rx and Ry; beside Z and Rz, Rx and Ry are the triggers.
[[nodiscard]] controller_map::Mapping default_mapping(const Descriptor& desc) noexcept;

// Host-testable slot manager: arrivals, removals and input reports of the HID devices the backend claims.
struct Session {
    struct Slot {
        bool occupied = false;
        Descriptor desc;
        controller_map::Mapping mapping;
        bool mapped = false;  // a row names the device; else default_mapping
        Report last;          // each field as the newest report that carried it gave it
        std::uint32_t seen_axes = 0;  // bit i: a report carried axes[i]
        GamepadState state;
    };
    static constexpr std::uint32_t kNoSlot = 0xFFFFFFFFu;
    Slot slots[kMaxGamepads];

    bool connect(const Descriptor& desc, const pads::Sink& sink) noexcept;
    bool disconnect(std::uint64_t device, const pads::Sink& sink) noexcept;
    bool report(std::uint64_t device, const Report& input, const pads::Sink& sink) noexcept;
    void remap(const pads::Sink& sink) noexcept;
    void shutdown(const pads::Sink& sink) noexcept;
    [[nodiscard]] std::uint32_t slot_of(std::uint64_t device) const noexcept;
    [[nodiscard]] std::uint32_t count() const noexcept;
};

}  // namespace jage::platform::hid

JAGE_FP_STRICT_END
