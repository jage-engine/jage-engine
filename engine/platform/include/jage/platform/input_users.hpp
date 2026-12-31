#pragma once
#include <cstdint>
#include <span>
#include <string_view>
#include "jage/core/fp_strict.hpp"
#include "jage/platform/window.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::platform {

constexpr std::uint32_t kMaxInputUsers = 8;
constexpr std::uint32_t kNoInputUser = 0;

// Devices owned by a local input user or accepted by an action map (manual 04, "Local input users").
enum class InputDeviceMask : std::uint8_t {
    None = 0,
    Keyboard = 1u << 0,
    Mouse = 1u << 1,
    Gamepad = 1u << 2,
    KeyboardMouse = Keyboard | Mouse,
    All = Keyboard | Mouse | Gamepad,
};

[[nodiscard]] constexpr InputDeviceMask operator|(InputDeviceMask a, InputDeviceMask b) noexcept {
    return static_cast<InputDeviceMask>(static_cast<std::uint8_t>(a) | static_cast<std::uint8_t>(b));
}
[[nodiscard]] constexpr InputDeviceMask operator&(InputDeviceMask a, InputDeviceMask b) noexcept {
    return static_cast<InputDeviceMask>(static_cast<std::uint8_t>(a) & static_cast<std::uint8_t>(b));
}
[[nodiscard]] constexpr bool has_device(InputDeviceMask mask, InputDeviceMask bit) noexcept {
    return (static_cast<std::uint8_t>(mask) & static_cast<std::uint8_t>(bit)) != 0;
}

constexpr std::uint32_t gamepad_button_bit(GamepadButton b) noexcept {
    const auto idx = static_cast<std::uint32_t>(b);
    return idx < static_cast<std::uint32_t>(GamepadButton::Count) ? (1u << idx) : 0u;
}

// Device requirement and join triggers for one control scheme.
struct ControlScheme {
    char name[32] = {};
    InputDeviceMask devices = InputDeviceMask::None;
    std::uint32_t join_gamepad_buttons = 0;
    Key join_key = Key::Unknown;
    MouseButton join_mouse_button = MouseButton::Count;
    bool join_any_button = false;

    [[nodiscard]] static ControlScheme gamepad(std::string_view scheme_name = "Gamepad",
                                               std::uint32_t join_buttons = gamepad_button_bit(GamepadButton::A) |
                                                                            gamepad_button_bit(GamepadButton::Start)) noexcept;
    [[nodiscard]] static ControlScheme keyboard_mouse(std::string_view scheme_name = "KeyboardMouse",
                                                      Key key = Key::Enter,
                                                      MouseButton mouse_button = MouseButton::Left) noexcept;
};

enum class UserActionKind : std::uint8_t { Button, Axis };

enum class UserBindingKind : std::uint8_t {
    None,
    Key,
    KeyComposite,
    MouseButton,
    MouseDeltaX,
    MouseDeltaY,
    GamepadButton,
    GamepadAxis,
};

struct UserBinding {
    UserBindingKind kind = UserBindingKind::None;
    Key key = Key::Unknown;
    Key negative_key = Key::Unknown;
    MouseButton mouse_button = MouseButton::Left;
    GamepadButton gamepad_button = GamepadButton::A;
    GamepadAxis gamepad_axis = GamepadAxis::LeftX;
    float scale = 1.0f;
    float dead_zone = 0.15f;

    [[nodiscard]] InputDeviceMask device_mask() const noexcept;
    [[nodiscard]] static UserBinding from_key(Key k, float scale = 1.0f) noexcept;
    [[nodiscard]] static UserBinding from_key_axis(Key negative, Key positive, float scale = 1.0f) noexcept;
    [[nodiscard]] static UserBinding from_mouse_button(MouseButton b, float scale = 1.0f) noexcept;
    [[nodiscard]] static UserBinding from_mouse_delta_x(float scale = 1.0f) noexcept;
    [[nodiscard]] static UserBinding from_mouse_delta_y(float scale = 1.0f) noexcept;
    [[nodiscard]] static UserBinding from_gamepad_button(GamepadButton b, float scale = 1.0f) noexcept;
    [[nodiscard]] static UserBinding from_gamepad_axis(GamepadAxis a, float scale = 1.0f, float dead_zone = 0.15f) noexcept;
};

struct UserAction {
    static constexpr std::uint32_t kMaxBindings = 8;
    char name[32] = {};
    UserActionKind kind = UserActionKind::Button;
    float press_point = 0.5f;
    UserBinding bindings[kMaxBindings] = {};
    std::uint8_t binding_count = 0;
    float value = 0.0f;
    bool pressed = false;
    bool was_pressed = false;
    bool was_released = false;
    bool was_down = false;
    InputDeviceMask active_device = InputDeviceMask::None;
};

// Independent action map owned by one local input user.
struct UserActionMap {
    static constexpr std::uint32_t kMaxActions = 16;
    UserAction actions[kMaxActions] = {};
    std::uint32_t action_count = 0;
    bool enabled = true;
    InputDeviceMask allowed_devices = InputDeviceMask::All;
    std::uint32_t gamepad_slot = kNoGamepad;

    UserAction* add_action(std::string_view name, UserActionKind kind, float press_point = 0.5f) noexcept;
    bool bind(std::string_view action_name, const UserBinding& binding) noexcept;
    bool set_binding(std::string_view action_name, std::uint32_t binding_index, const UserBinding& binding) noexcept;
    [[nodiscard]] UserAction* action(std::string_view name) noexcept;
    [[nodiscard]] const UserAction* action(std::string_view name) const noexcept;
    void reset_edges(bool latch_held) noexcept;
    void sample(float mouse_dx = 0.0f, float mouse_dy = 0.0f) noexcept;
};

enum class JoinRejectReason : std::uint8_t {
    None,
    AlreadyPaired,
    MaxUsersReached,
    NoMatchingScheme,
    DeviceDisconnected,
    InvalidDevice,
};

enum class InputUserEventKind : std::uint8_t {
    Joined,
    Left,
    DeviceLost,
    DeviceRegained,
    JoinRejected,
    SchemeChanged,
};

struct InputUserEvent {
    InputUserEventKind kind = InputUserEventKind::Joined;
    std::uint32_t user_id = kNoInputUser;
    std::uint32_t player_index = 0;
    InputDeviceMask devices = InputDeviceMask::None;
    std::uint32_t gamepad_slot = kNoGamepad;
    JoinRejectReason reject_reason = JoinRejectReason::None;
};

struct InputUser {
    std::uint32_t id = kNoInputUser;
    std::uint32_t index = 0;
    bool active = false;
    bool device_lost = false;
    std::uint32_t scheme_index = 0;
    char scheme_name[32] = {};
    InputDeviceMask paired_devices = InputDeviceMask::None;
    std::uint32_t gamepad_slot = kNoGamepad;
    std::uint16_t gamepad_vendor = 0;
    std::uint16_t gamepad_product = 0;
    std::uint32_t lost_gamepad_slot = kNoGamepad;
    std::uint16_t lost_vendor = 0;
    std::uint16_t lost_product = 0;
    DeviceClass lost_class = DeviceClass::None;
    std::uint64_t lost_order = 0;
    DeviceClass device_class = DeviceClass::None;
    UserActionMap actions;
};

// Local multi-user pairing, join-on-button, device loss/recovery and independent per-user action maps.
class InputUserManager {
public:
    static constexpr std::uint32_t kMaxSchemes = 8;
    static constexpr std::uint32_t kMaxEvents = 64;

    InputUserManager() noexcept;

    void clear_schemes() noexcept;
    bool add_scheme(const ControlScheme& scheme) noexcept;
    [[nodiscard]] std::span<const ControlScheme> schemes() const noexcept;

    void set_template_map(const UserActionMap& map) noexcept;
    [[nodiscard]] const UserActionMap& template_map() const noexcept { return template_map_; }

    void set_joining_enabled(bool enabled) noexcept { joining_enabled_ = enabled; }
    [[nodiscard]] bool joining_enabled() const noexcept { return joining_enabled_; }
    void set_max_users(std::uint32_t max_users) noexcept;
    [[nodiscard]] std::uint32_t max_users() const noexcept { return max_users_; }
    void set_mouse_window(WindowId id) noexcept { mouse_window_ = id; }
    [[nodiscard]] WindowId mouse_window() const noexcept { return mouse_window_; }

    void sync_connected_devices() noexcept;
    void reset() noexcept;

    // Explicit pairing and leave; returns kNoInputUser on rejection and records JoinRejected.
    std::uint32_t join_gamepad(std::uint32_t slot, JoinRejectReason* reason = nullptr) noexcept;
    std::uint32_t join_keyboard_mouse(JoinRejectReason* reason = nullptr) noexcept;
    bool leave(std::uint32_t user_id) noexcept;
    bool switch_scheme(std::uint32_t user_id, std::string_view scheme_name, std::uint32_t gamepad_slot = kNoGamepad,
                       JoinRejectReason* reason = nullptr) noexcept;

    // Zero-allocation per-frame update after poll_events().
    void update(std::span<const Event> polled_events = {}) noexcept;

    [[nodiscard]] std::uint32_t user_count() const noexcept;
    [[nodiscard]] InputUser* user_by_id(std::uint32_t user_id) noexcept;
    [[nodiscard]] const InputUser* user_by_id(std::uint32_t user_id) const noexcept;
    [[nodiscard]] InputUser* user_at_index(std::uint32_t player_index) noexcept;
    [[nodiscard]] const InputUser* user_at_index(std::uint32_t player_index) const noexcept;
    [[nodiscard]] InputUser* user_for_gamepad(std::uint32_t slot) noexcept;
    [[nodiscard]] const InputUser* user_for_gamepad(std::uint32_t slot) const noexcept;
    [[nodiscard]] InputUser* user_for_keyboard_mouse() noexcept;
    [[nodiscard]] const InputUser* user_for_keyboard_mouse() const noexcept;
    [[nodiscard]] std::span<const InputUserEvent> events() const noexcept { return {events_, event_count_}; }

private:
    void push_event(const InputUserEvent& ev) noexcept;
    [[nodiscard]] std::uint32_t find_scheme_for(InputDeviceMask devices) const noexcept;
    [[nodiscard]] std::uint32_t find_scheme_by_name(std::string_view name) const noexcept;
    [[nodiscard]] std::uint32_t find_free_player_index() const noexcept;
    [[nodiscard]] std::uint32_t find_regain_candidate(std::uint32_t slot, const GamepadInfo& info) const noexcept;
    void handle_gamepad_disconnected(std::uint32_t slot) noexcept;
    bool handle_gamepad_connected(std::uint32_t slot) noexcept;
    void check_join_buttons(const bool (&regained_this_frame)[kMaxGamepads]) noexcept;
    std::uint32_t commit_join(std::uint32_t scheme_index, InputDeviceMask devices, std::uint32_t slot, DeviceClass cls,
                              std::uint16_t vendor = 0, std::uint16_t product = 0) noexcept;

    ControlScheme schemes_[kMaxSchemes] = {};
    std::uint32_t scheme_count_ = 0;
    UserActionMap template_map_;
    InputUser users_[kMaxInputUsers] = {};
    InputUserEvent events_[kMaxEvents] = {};
    std::uint32_t event_count_ = 0;
    bool pad_connected_[kMaxGamepads] = {};
    bool joining_enabled_ = true;
    std::uint32_t max_users_ = kMaxInputUsers;
    std::uint32_t next_user_id_ = 1;
    std::uint64_t next_lost_order_ = 1;
    WindowId mouse_window_ = 0;
};

[[nodiscard]] std::string_view input_user_event_name(InputUserEventKind kind) noexcept;
[[nodiscard]] std::string_view join_reject_reason_name(JoinRejectReason reason) noexcept;

}  // namespace jage::platform

JAGE_FP_STRICT_END
