#pragma once
// Pure Linux evdev gamepad translator and slot manager; compiles on every host without Linux kernel headers.
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <utility>

#include "../common/controller_map.hpp"
#include "jage/platform/window.hpp"

namespace jage::platform::linux_evdev {

// Subset of Linux <linux/input-event-codes.h> constants (static_assert-verified in gamepads_linux.cpp on Linux).
inline constexpr std::uint16_t kEvSyn = 0x00, kEvKey = 0x01, kEvAbs = 0x03, kEvFf = 0x15;
inline constexpr std::uint16_t kSynReport = 0x00, kSynDropped = 0x03;

// BTN_JOYSTICK bank (generic HID joystick gamepads without BTN_SOUTH).
inline constexpr std::uint16_t kBtnTrigger = 0x120, kBtnThumb = 0x121, kBtnThumb2 = 0x122, kBtnTop = 0x123;
inline constexpr std::uint16_t kBtnTop2 = 0x124, kBtnPinkie = 0x125, kBtnBase = 0x126, kBtnBase2 = 0x127;
inline constexpr std::uint16_t kBtnBase3 = 0x128, kBtnBase4 = 0x129, kBtnBase5 = 0x12A, kBtnBase6 = 0x12B;

// BTN_GAMEPAD bank (Linux Gamepad Specification).
inline constexpr std::uint16_t kBtnSouth = 0x130, kBtnEast = 0x131, kBtnNorth = 0x133, kBtnWest = 0x134;
inline constexpr std::uint16_t kBtnTl = 0x136, kBtnTr = 0x137, kBtnTl2 = 0x138, kBtnTr2 = 0x139;
inline constexpr std::uint16_t kBtnSelect = 0x13A, kBtnStart = 0x13B, kBtnMode = 0x13C;
inline constexpr std::uint16_t kBtnThumbL = 0x13D, kBtnThumbR = 0x13E;
inline constexpr std::uint16_t kBtnDpadUp = 0x220, kBtnDpadDown = 0x221, kBtnDpadLeft = 0x222, kBtnDpadRight = 0x223;

// ABS axes (sticks, triggers, D-pad hat, hid-steam HAT2 triggers).
inline constexpr std::uint16_t kAbsX = 0x00, kAbsY = 0x01, kAbsZ = 0x02, kAbsRx = 0x03, kAbsRy = 0x04, kAbsRz = 0x05;
inline constexpr std::uint16_t kAbsHat0X = 0x10, kAbsHat0Y = 0x11, kAbsHat2X = 0x14, kAbsHat2Y = 0x15;
inline constexpr std::uint16_t kAbsLeftTriggerHat2 = kAbsHat2Y, kAbsRightTriggerHat2 = kAbsHat2X;

inline constexpr std::uint16_t kVendorValve = 0x28DEu;
inline constexpr std::uint16_t kProductSteamDeck = 0x1205u;
inline constexpr std::uint16_t kProductSteamInputVirtual = 0x11FFu;

struct RawEvent {
    std::uint16_t type = 0, code = 0;
    std::int32_t value = 0;
};

struct AbsRange {
    std::int32_t minimum = 0, maximum = 0, value = 0;
    bool present = false;
    bool analog = false;  // the kernel names a fuzz, a flat or a resolution for it
};

struct DeviceDescriptor {
    std::uint16_t bus = 0, vendor = 0, product = 0, version = 0;
    char name[48] = {};
    std::uint16_t name_crc = 0;  // crc16 of the kernel's whole name, which `name` may cut
    bool has_ev_key = false, has_ev_abs = false, has_ev_ff = false, has_ff_rumble = false;
    bool has_btn_south = false;
    bool has_joystick_buttons = false;
    bool has_keyboard_letters = false;
    bool has_touch_mt = false;
    bool has_accelerometer_prop = false;
    bool has_btn_tl2 = false, has_btn_tr2 = false;
    bool grabbed_by_other = false;
    AbsRange abs_x, abs_y, abs_z, abs_rx, abs_ry, abs_rz, abs_hat0x, abs_hat0y, abs_hat2x, abs_hat2y;
    // The raw order of a mapping row (manual 04, "Controller mappings"): the key codes from BTN_JOYSTICK up, then those below it;
    // the ABS codes but the hats', ascending.
    std::uint16_t raw_buttons[controller_map::kMaxRawButtons] = {};
    std::uint16_t raw_axes[controller_map::kMaxRawAxes] = {};
    AbsRange raw_axis_range[controller_map::kMaxRawAxes];
    bool has_raw_hat = false;       // a row's hat: the first hat pair that is digital
    std::uint16_t raw_hat_code = 0; // its x axis; the y axis is the next code
    AbsRange raw_hat_x, raw_hat_y;
    std::uint8_t raw_button_count = 0, raw_axis_count = 0;
};

inline constexpr std::uint16_t kBtnMisc = 0x100, kBtnJoystick = 0x120, kKeyMax = 0x2FF, kAbsHat3Y = 0x17, kAbsMax = 0x3F;
// Fills the raw button order from the device's key codes; `has` answers whether it reports a code.
void collect_raw_buttons(DeviceDescriptor& desc, bool (*has)(std::uint16_t code, void* user), void* user) noexcept;
// A hat pair is digital when its axes run from -1 to 1 or the kernel names no fuzz, flat or resolution for them.
[[nodiscard]] bool hat_pair_is_digital(const AbsRange& x, const AbsRange& y) noexcept;
// One of the four hat pairs, called in their order before the axes: true when it is digital, and the first such pair is the row's hat.
bool add_raw_hat(DeviceDescriptor& desc, std::uint16_t code_x, const AbsRange& x, const AbsRange& y) noexcept;
// Appends an ABS code to the raw axes; the caller adds them ascending and leaves the digital hat pairs out. False when the list is full.
bool add_raw_axis(DeviceDescriptor& desc, std::uint16_t code, const AbsRange& range) noexcept;

struct RumbleCommand {
    bool supported = false;
    bool play = false;
    std::uint16_t strong_magnitude = 0;
    std::uint16_t weak_magnitude = 0;
};

[[nodiscard]] bool is_gamepad_device(const DeviceDescriptor& desc) noexcept;
// The device's fields as the community's rows name them.
[[nodiscard]] controller_map::DeviceId device_id(const DeviceDescriptor& desc) noexcept;
// The row the device is read through, if it is: an exact project row always, another row unless the pad is one the tests pin the backend's own reading of.
[[nodiscard]] bool mapping_row(const DeviceDescriptor& desc, controller_map::Mapping& out) noexcept;
[[nodiscard]] bool parse_event_node_id(std::string_view name, std::uint32_t& out) noexcept;
void copy_utf8_name(std::string_view src, char (&dst)[48]) noexcept;
// The kernel's name of a device: `name` for people and the check sum of all its bytes for the rows.
void set_name(DeviceDescriptor& desc, std::string_view kernel_name) noexcept;
[[nodiscard]] GamepadInfo make_gamepad_info(const DeviceDescriptor& desc) noexcept;
[[nodiscard]] RumbleCommand encode_rumble(bool supports_ff_rumble, bool writable, float low, float high) noexcept;

struct PadTranslator {
    DeviceDescriptor desc;
    GamepadState state;
    bool use_joystick_button_bank = false;
    bool alt_right_stick_z_rz = false;
    bool triggers_on_hat2 = false;
    bool syn_dropped = false;
    bool mapped = false;  // a mapping row names the device: its raw buttons, axes and hat go through `mapping`
    controller_map::Mapping mapping;
    controller_map::RawPad raw;
    bool dpad_btn[4] = {};
    bool dpad_hat[4] = {};

    void configure(const DeviceDescriptor& d) noexcept;
    bool apply_events(std::span<const RawEvent> events) noexcept;
    void apply_resync(std::span<const std::pair<std::uint16_t, bool>> keys,
                      std::span<const std::pair<std::uint16_t, std::int32_t>> abs_values) noexcept;
};

// Host-testable evdev slot manager: 8 active slots plus standby dedup for grabbed and Steam Input nodes.
struct EvdevSession {
    struct Sink {
        void (*on_connect)(std::uint32_t slot, const GamepadInfo& info, void* user) noexcept = nullptr;
        void (*on_state)(std::uint32_t slot, const GamepadState& state, void* user) noexcept = nullptr;
        void (*on_disconnect)(std::uint32_t slot, void* user) noexcept = nullptr;
        void (*on_rumble)(std::uint32_t node_id, const RumbleCommand& cmd, void* user) noexcept = nullptr;
        bool (*is_grabbed)(std::uint32_t node_id, void* user) noexcept = nullptr;
        void* user = nullptr;
    };

    struct Slot {
        bool occupied = false;
        std::uint32_t node_id = 0;
        bool writable = false;
        PadTranslator translator;
    };

    struct Standby {
        bool occupied = false;
        std::uint32_t node_id = 0;
        bool writable = false;
        DeviceDescriptor desc;
    };

    static constexpr std::uint32_t kNoSlot = 0xFFFFFFFFu;
    Slot active[kMaxGamepads];
    Standby standby[kMaxGamepads];

    void clear() noexcept;
    void shutdown(const Sink& sink) noexcept;
    bool connect(std::uint32_t node_id, const DeviceDescriptor& desc, bool writable, const Sink& sink) noexcept;
    bool apply_events(std::uint32_t node_id, std::span<const RawEvent> events, const Sink& sink) noexcept;
    bool apply_resync(std::uint32_t node_id, std::span<const std::pair<std::uint16_t, bool>> keys,
                      std::span<const std::pair<std::uint16_t, std::int32_t>> abs_values, const Sink& sink) noexcept;
    bool disconnect(std::uint32_t node_id, const Sink& sink) noexcept;
    bool reprobe_standby(const Sink& sink) noexcept;
    // Looks every active pad's row up again and neutralises its state: the project's rows changed.
    void remap(const Sink& sink) noexcept;
    RumbleCommand set_rumble(std::uint32_t slot, float low, float high, const Sink& sink) noexcept;

    [[nodiscard]] bool tracks_node(std::uint32_t node_id) const noexcept;
    [[nodiscard]] std::uint32_t slot_of(std::uint32_t node_id) const noexcept;
    [[nodiscard]] std::uint32_t active_count() const noexcept;
    [[nodiscard]] std::uint32_t standby_count() const noexcept;
    [[nodiscard]] bool has_active_steam_input() const noexcept;
    [[nodiscard]] bool any_rumble_capable() const noexcept;
};

// Fixed-size poll batch populated under the evdev mutex and flushed into input_core after unlocking.
struct EvdevPollBatch {
    bool info_dirty[kMaxGamepads] = {};
    GamepadInfo info[kMaxGamepads];
    bool state_dirty[kMaxGamepads] = {};
    GamepadState state[kMaxGamepads];
    bool needs_resync[kMaxGamepads] = {};
    Event events[32];
    std::size_t event_count = 0;

    void push_event(const Event& ev) noexcept;
    void on_connect(std::uint32_t slot, const GamepadInfo& gi) noexcept;
    void on_state(std::uint32_t slot, const GamepadState& gs) noexcept;
    void on_disconnect(std::uint32_t slot) noexcept;
    [[nodiscard]] EvdevSession::Sink make_sink() noexcept;
    void flush() const;
};

}  // namespace jage::platform::linux_evdev
