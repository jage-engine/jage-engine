#pragma once
// What the Android backend makes of a gamepad's key and motion events (manual 04, "Gamepads on Android"); no Android header needed.
#include <cstdint>
#include <span>

#include "../common/controller_map.hpp"
#include "../common/gamepad_sink.hpp"
#include "../common/joystick_translate.hpp"
#include "jage/platform/window.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::platform::android {

// android/input.h and android/keycodes.h; the Android build asserts each value.
inline constexpr std::int32_t kSourceClassButton = 0x00000001, kSourceClassJoystick = 0x00000010;
inline constexpr std::int32_t kSourceDpad = 0x00000201, kSourceGamepad = 0x00000401, kSourceJoystick = 0x01000010;
inline constexpr std::int32_t kPadKeyBack = 4, kPadKeyMenu = 82;
inline constexpr std::int32_t kPadKeyDpadUp = 19, kPadKeyDpadDown = 20, kPadKeyDpadLeft = 21, kPadKeyDpadRight = 22, kPadKeyDpadCenter = 23;
inline constexpr std::int32_t kPadKeyA = 96, kPadKeyB = 97, kPadKeyC = 98, kPadKeyX = 99, kPadKeyY = 100, kPadKeyZ = 101;
inline constexpr std::int32_t kPadKeyL1 = 102, kPadKeyR1 = 103, kPadKeyL2 = 104, kPadKeyR2 = 105, kPadKeyThumbL = 106, kPadKeyThumbR = 107;
inline constexpr std::int32_t kPadKeyStart = 108, kPadKeySelect = 109, kPadKeyMode = 110, kPadKey1 = 188, kPadKey16 = 203;
inline constexpr std::int32_t kAxisX = 0, kAxisY = 1, kAxisZ = 11, kAxisRx = 12, kAxisRy = 13, kAxisRz = 14, kAxisHatX = 15, kAxisHatY = 16;
inline constexpr std::int32_t kAxisLTrigger = 17, kAxisRTrigger = 18, kAxisThrottle = 19, kAxisRudder = 20, kAxisWheel = 21, kAxisGas = 22, kAxisBrake = 23;

// Every axis of a joystick source but the hat's two, in the raw order of the community's rows: by number, Z after RY and the brake before the gas.
inline constexpr std::int32_t kPadAxes[] = {kAxisX, kAxisY, 2, 3, 4, 5, 6, 7, 8, 9, 10, kAxisRx, kAxisRy, kAxisZ, kAxisRz, kAxisLTrigger, kAxisRTrigger,
                                            kAxisThrottle, kAxisRudder, kAxisWheel, kAxisBrake, kAxisGas, 24, 25, 26, 27, 28, 29, 30, 31,
                                            32, 33, 34, 35, 36, 37, 38, 39, 40, 41, 42, 43, 44, 45, 46, 47};
inline constexpr std::uint32_t kPadAxisCount = 46;
enum PadAxisSlot : std::uint32_t {
    kSlotX = 0, kSlotY = 1, kSlotRx = 11, kSlotRy = 12, kSlotZ = 13, kSlotRz = 14, kSlotLTrigger = 15, kSlotRTrigger = 16,
    kSlotThrottle = 17, kSlotRudder = 18, kSlotWheel = 19, kSlotBrake = 20, kSlotGas = 21, kSlotGeneric1 = 30
};

// The keys whose presence makes the button mask of a device's id, and the bit each sets (pad_button_mask): the community's scheme.
inline constexpr std::int32_t kPadMaskKeys[] = {
    kPadKeyA, kPadKeyB, kPadKeyX, kPadKeyY, kPadKeyBack, kPadKeyMenu, kPadKeyMode, kPadKeyStart, kPadKeyThumbL, kPadKeyThumbR, kPadKeyL1, kPadKeyR1,
    kPadKeyDpadUp, kPadKeyDpadDown, kPadKeyDpadLeft, kPadKeyDpadRight, kPadKeySelect, kPadKeyDpadCenter, kPadKeyL2, kPadKeyR2, kPadKeyC, kPadKeyZ,
    kPadKey1, kPadKey1 + 1, kPadKey1 + 2, kPadKey1 + 3, kPadKey1 + 4, kPadKey1 + 5, kPadKey1 + 6, kPadKey1 + 7, kPadKey1 + 8, kPadKey1 + 9, kPadKey1 + 10, kPadKey1 + 11,
    kPadKey1 + 12, kPadKey1 + 13, kPadKey1 + 14, kPadKey1 + 15};
inline constexpr std::uint32_t kPadMaskKeyCount = 38;

// What the system says of one axis: its low end and its span. A stick runs from -1 over 2, a trigger from 0 over 1.
struct PadAxisRange {
    float minimum = -1.0f, span = 2.0f;
};

// InputDevice as the session needs it: its id, sources, bus ids, name, keys, which of kPadAxes it reports with their ranges, its vibrators.
struct PadDescriptor {
    std::int32_t device = 0;
    std::int32_t sources = 0;
    std::uint16_t vendor = 0, product = 0;
    char name[48] = {};
    bool has_south = false;
    bool has_hat = false;            // it reports AXIS_HAT_X and AXIS_HAT_Y: a hat to a row
    std::uint32_t button_mask = 0;   // pad_button_mask of its keys and its hat
    std::uint64_t axes = 0;          // bit i: kPadAxes[i]
    PadAxisRange range[kPadAxisCount];
    std::uint8_t vibrators = 0;
};

struct PadKey {
    std::int32_t device = 0;
    std::int32_t keycode = 0;
    bool down = false;
};

struct PadMotion {
    std::int32_t device = 0;
    float axes[kPadAxisCount] = {};  // by kPadAxes; -1 to 1, triggers 0 to 1
    float hat_x = 0, hat_y = 0;
};

// What a rumble call asks of the device's vibrators: an amplitude of 0 stops one.
struct PadRumble {
    bool supported = false;
    std::int32_t device = 0;
    std::uint8_t count = 0;
    std::uint8_t amplitude[2] = {};  // 0 to 255: the heavy motor, then the light one; one vibrator takes the stronger of the two
};

// The button mask of a device's id: `has[i]` says whether it has kPadMaskKeys[i]; a hat counts as the four D-pad keys.
[[nodiscard]] std::uint32_t pad_button_mask(std::span<const bool> has, bool hat) noexcept;
// The axis mask of a device's id: two, four and six axes set a pair of bits each, Z with RX or RY the top bit.
[[nodiscard]] std::uint16_t pad_axis_mask(const PadDescriptor& desc) noexcept;
// The device's fields as the community's rows name them: Bluetooth as the bus whatever the link, the masks where other backends have a version.
[[nodiscard]] controller_map::DeviceId pad_device_id(const PadDescriptor& desc) noexcept;
// The one predicate: a device with the gamepad source and the south button, or a gamepad or joystick device a mapping row names.
[[nodiscard]] bool pad_claims(const PadDescriptor& desc) noexcept;
// The raw button of a key code in a mapping row, kNoRawButton for a key no row can name.
inline constexpr std::uint32_t kNoRawButton = 0xFFFFFFFFu;
[[nodiscard]] std::uint32_t pad_raw_button(std::int32_t keycode) noexcept;
// The button a key is to a row: pad_raw_button, and the system's Back as Select, Menu as Start and the D-pad's centre as the south button.
[[nodiscard]] std::uint32_t pad_row_button(std::int32_t keycode) noexcept;
[[nodiscard]] GamepadInfo pad_info(const PadDescriptor& desc) noexcept;
[[nodiscard]] PadRumble encode_pad_rumble(const PadDescriptor& desc, float low, float high) noexcept;

// Host-testable slot manager: a device takes the lowest free slot when it connects and keeps it until it leaves.
struct PadSession {
    struct Slot {
        bool occupied = false;
        bool mapped = false;
        PadDescriptor desc;
        controller_map::Mapping mapping;
        controller_map::RawPad raw;
        std::uint64_t key_buttons = 0, hat_buttons = 0;  // a row counts the hat as the D-pad's four buttons
        GamepadState state;
        bool dpad_key[4] = {}, dpad_hat[4] = {};
    };
    static constexpr std::uint32_t kNoSlot = 0xFFFFFFFFu;
    Slot slots[kMaxGamepads];

    bool connect(const PadDescriptor& desc, const pads::Sink& sink) noexcept;
    // Whether a slot is free that no virtual gamepad holds.
    [[nodiscard]] bool has_free_slot(const pads::Sink& sink) const noexcept;
    bool disconnect(std::int32_t device, const pads::Sink& sink) noexcept;
    // True when the event was a pad's own and is consumed.
    bool key(const PadKey& event, const pads::Sink& sink) noexcept;
    bool motion(const PadMotion& sample, const pads::Sink& sink) noexcept;
    // Ends every pad whose device is not in the system's list.
    void retain(std::span<const std::int32_t> devices, const pads::Sink& sink) noexcept;
    // Looks every pad's row up again and neutralises its state: the project's rows changed.
    void remap(const pads::Sink& sink) noexcept;
    void shutdown(const pads::Sink& sink) noexcept;
    [[nodiscard]] PadRumble rumble(std::uint32_t slot, float low, float high) const noexcept;
    [[nodiscard]] std::uint32_t slot_of(std::int32_t device) const noexcept;
    [[nodiscard]] std::uint32_t count() const noexcept;
    [[nodiscard]] bool any_vibrator() const noexcept;
};

// Joysticks (manual 04, "Joysticks"): a device with the joystick source that pad_claims leaves, so none is in both lists.
[[nodiscard]] bool is_joystick(const PadDescriptor& desc) noexcept;
struct JoystickTracker {
    joystick::Slots slots;  // by the system's device id
    JoystickState states[kMaxJoysticks] = {};
};
// Each answers the device's slot, kNoJoystick without one. A new device takes the lowest free slot, connected and at rest.
[[nodiscard]] std::uint32_t admit_joystick(JoystickTracker& tracker, std::int32_t device) noexcept;
std::uint32_t release_joystick(JoystickTracker& tracker, std::int32_t device) noexcept;
// Y and the hat's Y turned so that up is positive; z is Z plus the throttle and twist RZ plus the rudder, a device having one of each.
[[nodiscard]] std::uint32_t joystick_motion(JoystickTracker& tracker, const PadMotion& motion) noexcept;
// The keys BUTTON_1 to BUTTON_16 are buttons 0 to 15; kNoJoystick for another key, which goes on as a key.
[[nodiscard]] std::uint32_t joystick_key(JoystickTracker& tracker, const PadKey& key) noexcept;

}  // namespace jage::platform::android

JAGE_FP_STRICT_END
