#include "jage/platform/input_users.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "jage/core/profiler.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::platform {
namespace {

void copy_name(char (&dst)[32], std::string_view src) noexcept {
    const std::size_t n = std::min(src.size(), sizeof(dst) - 1u);
    if (n > 0) std::memcpy(dst, src.data(), n);
    dst[n] = '\0';
}

bool name_equals(const char (&buf)[32], std::string_view sv) noexcept {
    return std::string_view(buf) == sv;
}

float apply_dead_zone(float v, float dead_zone) noexcept {
    if (!std::isfinite(v)) return 0.0f;
    const float dz = dead_zone < 0.0f ? 0.15f : std::clamp(dead_zone, 0.0f, 0.99f);
    const float a = std::fabs(v);
    if (a <= dz) return 0.0f;
    const float scaled = std::min(1.0f, (a - dz) / (1.0f - dz));
    return v < 0.0f ? -scaled : scaled;
}

bool is_trigger_axis(GamepadAxis a) noexcept {
    return a == GamepadAxis::LeftTrigger || a == GamepadAxis::RightTrigger;
}

float read_binding(const UserBinding& b, std::uint32_t pad_slot, float mouse_dx, float mouse_dy, int edge_mode) noexcept {
    // edge_mode: 0 = held, 1 = pressed this poll, 2 = released this poll.
    const auto read_btn = [edge_mode](bool down, bool pressed, bool released) noexcept -> float {
        if (edge_mode == 2 && released) return 0.0f;
        if (edge_mode == 1 && pressed) return 1.0f;
        return down ? 1.0f : 0.0f;
    };
    switch (b.kind) {
        case UserBindingKind::None:
            return 0.0f;
        case UserBindingKind::Key:
            return read_btn(key_down(b.key), key_pressed(b.key), key_released(b.key)) * b.scale;
        case UserBindingKind::KeyComposite: {
            const float pos = read_btn(key_down(b.key), key_pressed(b.key), key_released(b.key));
            const float neg = read_btn(key_down(b.negative_key), key_pressed(b.negative_key), key_released(b.negative_key));
            return (pos - neg) * b.scale;
        }
        case UserBindingKind::MouseButton:
            return read_btn(mouse_down(b.mouse_button), mouse_pressed(b.mouse_button), mouse_released(b.mouse_button)) * b.scale;
        case UserBindingKind::MouseDeltaX:
            return mouse_dx * b.scale;
        case UserBindingKind::MouseDeltaY:
            return mouse_dy * b.scale;
        case UserBindingKind::GamepadButton: {
            if (pad_slot >= kMaxGamepads) return 0.0f;
            const GamepadState& gs = gamepad(pad_slot);
            if (!gs.connected) return 0.0f;
            const auto idx = static_cast<std::size_t>(b.gamepad_button);
            if (idx >= static_cast<std::size_t>(GamepadButton::Count)) return 0.0f;
            return read_btn(gs.buttons[idx], gamepad_pressed(pad_slot, b.gamepad_button),
                            gamepad_released(pad_slot, b.gamepad_button)) *
                   b.scale;
        }
        case UserBindingKind::GamepadAxis: {
            if (pad_slot >= kMaxGamepads) return 0.0f;
            const GamepadState& gs = gamepad(pad_slot);
            if (!gs.connected) return 0.0f;
            const auto idx = static_cast<std::size_t>(b.gamepad_axis);
            if (idx >= static_cast<std::size_t>(GamepadAxis::Count)) return 0.0f;
            const float raw = gs.axes[idx];
            if (is_trigger_axis(b.gamepad_axis)) {
                const float clamped = std::max(0.0f, raw);
                return (b.dead_zone > 0.0f && clamped < b.dead_zone ? 0.0f : clamped) * b.scale;
            }
            return apply_dead_zone(raw, b.dead_zone) * b.scale;
        }
    }
    return 0.0f;
}

bool any_gamepad_button_pressed(std::uint32_t slot, std::uint32_t button_mask, bool any_button) noexcept {
    if (slot >= kMaxGamepads || !gamepad(slot).connected) return false;
    for (std::uint32_t b = 0; b < static_cast<std::uint32_t>(GamepadButton::Count); ++b) {
        if (!any_button && ((button_mask & (1u << b)) == 0u)) continue;
        if (gamepad_pressed(slot, static_cast<GamepadButton>(b))) return true;
    }
    return false;
}

bool km_join_pressed(const ControlScheme& scheme) noexcept {
    if (scheme.join_any_button) {
        if (any_key_pressed()) return true;
        for (std::uint8_t b = 0; b < static_cast<std::uint8_t>(MouseButton::Count); ++b) {
            if (mouse_pressed(static_cast<MouseButton>(b))) return true;
        }
        return false;
    }
    if (scheme.join_key != Key::Unknown && key_pressed(scheme.join_key)) return true;
    if (scheme.join_mouse_button != MouseButton::Count && mouse_pressed(scheme.join_mouse_button)) return true;
    return false;
}

}  // namespace

ControlScheme ControlScheme::gamepad(std::string_view scheme_name, std::uint32_t join_buttons) noexcept {
    ControlScheme s{};
    copy_name(s.name, scheme_name);
    s.devices = InputDeviceMask::Gamepad;
    s.join_gamepad_buttons = join_buttons;
    return s;
}

ControlScheme ControlScheme::keyboard_mouse(std::string_view scheme_name, Key key, MouseButton mouse_button) noexcept {
    ControlScheme s{};
    copy_name(s.name, scheme_name);
    s.devices = InputDeviceMask::KeyboardMouse;
    s.join_key = key;
    s.join_mouse_button = mouse_button;
    return s;
}

InputDeviceMask UserBinding::device_mask() const noexcept {
    switch (kind) {
        case UserBindingKind::Key:
        case UserBindingKind::KeyComposite:
            return InputDeviceMask::Keyboard;
        case UserBindingKind::MouseButton:
        case UserBindingKind::MouseDeltaX:
        case UserBindingKind::MouseDeltaY:
            return InputDeviceMask::Mouse;
        case UserBindingKind::GamepadButton:
        case UserBindingKind::GamepadAxis:
            return InputDeviceMask::Gamepad;
        case UserBindingKind::None:
            return InputDeviceMask::None;
    }
    return InputDeviceMask::None;
}

UserBinding UserBinding::from_key(Key k, float scale) noexcept {
    UserBinding b{};
    b.kind = UserBindingKind::Key;
    b.key = k;
    b.scale = scale;
    return b;
}

UserBinding UserBinding::from_key_axis(Key negative, Key positive, float scale) noexcept {
    UserBinding b{};
    b.kind = UserBindingKind::KeyComposite;
    b.negative_key = negative;
    b.key = positive;
    b.scale = scale;
    return b;
}

UserBinding UserBinding::from_mouse_button(MouseButton mb, float scale) noexcept {
    UserBinding b{};
    b.kind = UserBindingKind::MouseButton;
    b.mouse_button = mb;
    b.scale = scale;
    return b;
}

UserBinding UserBinding::from_mouse_delta_x(float scale) noexcept {
    UserBinding b{};
    b.kind = UserBindingKind::MouseDeltaX;
    b.scale = scale;
    return b;
}

UserBinding UserBinding::from_mouse_delta_y(float scale) noexcept {
    UserBinding b{};
    b.kind = UserBindingKind::MouseDeltaY;
    b.scale = scale;
    return b;
}

UserBinding UserBinding::from_gamepad_button(GamepadButton gb, float scale) noexcept {
    UserBinding b{};
    b.kind = UserBindingKind::GamepadButton;
    b.gamepad_button = gb;
    b.scale = scale;
    return b;
}

UserBinding UserBinding::from_gamepad_axis(GamepadAxis ga, float scale, float dead_zone) noexcept {
    UserBinding b{};
    b.kind = UserBindingKind::GamepadAxis;
    b.gamepad_axis = ga;
    b.scale = scale;
    b.dead_zone = dead_zone;
    return b;
}

UserAction* UserActionMap::add_action(std::string_view name, UserActionKind kind, float press_point) noexcept {
    if (name.empty()) return nullptr;
    if (UserAction* existing = action(name)) return existing;
    if (action_count >= kMaxActions) return nullptr;
    UserAction& a = actions[action_count++];
    a = UserAction{};
    copy_name(a.name, name);
    a.kind = kind;
    a.press_point = press_point > 0.0f ? press_point : 0.5f;
    return &a;
}

bool UserActionMap::bind(std::string_view action_name, const UserBinding& binding) noexcept {
    UserAction* a = action(action_name);
    if (!a || a->binding_count >= UserAction::kMaxBindings) return false;
    a->bindings[a->binding_count++] = binding;
    return true;
}

bool UserActionMap::set_binding(std::string_view action_name, std::uint32_t binding_index, const UserBinding& binding) noexcept {
    UserAction* a = action(action_name);
    if (!a || binding_index >= a->binding_count) return false;
    a->bindings[binding_index] = binding;
    return true;
}

UserAction* UserActionMap::action(std::string_view name) noexcept {
    for (std::uint32_t i = 0; i < action_count; ++i) {
        if (name_equals(actions[i].name, name)) return &actions[i];
    }
    return nullptr;
}

const UserAction* UserActionMap::action(std::string_view name) const noexcept {
    for (std::uint32_t i = 0; i < action_count; ++i) {
        if (name_equals(actions[i].name, name)) return &actions[i];
    }
    return nullptr;
}

void UserActionMap::reset_edges(bool latch_held) noexcept {
    for (std::uint32_t i = 0; i < action_count; ++i) {
        UserAction& a = actions[i];
        float best = 0.0f;
        InputDeviceMask dev = InputDeviceMask::None;
        if (latch_held && enabled && allowed_devices != InputDeviceMask::None) {
            for (std::uint32_t bi = 0; bi < a.binding_count; ++bi) {
                const UserBinding& b = a.bindings[bi];
                const InputDeviceMask bm = b.device_mask();
                if (!has_device(allowed_devices, bm)) continue;
                const float v = read_binding(b, gamepad_slot, 0.0f, 0.0f, 0);
                if (std::fabs(v) > std::fabs(best)) {
                    best = v;
                    dev = bm;
                }
            }
        }
        a.value = a.kind == UserActionKind::Button ? std::fabs(best) : best;
        a.pressed = latch_held && std::fabs(a.value) >= a.press_point;
        a.was_down = a.pressed;
        a.was_pressed = false;
        a.was_released = false;
        a.active_device = a.pressed ? dev : InputDeviceMask::None;
    }
}

void UserActionMap::sample(float mouse_dx, float mouse_dy) noexcept {
    const bool live = enabled && allowed_devices != InputDeviceMask::None;
    for (std::uint32_t i = 0; i < action_count; ++i) {
        UserAction& a = actions[i];
        float best = 0.0f;
        float pressed_v = 0.0f;
        float released_v = 0.0f;
        InputDeviceMask dev = InputDeviceMask::None;
        if (live) {
            for (std::uint32_t bi = 0; bi < a.binding_count; ++bi) {
                const UserBinding& b = a.bindings[bi];
                const InputDeviceMask bm = b.device_mask();
                if (!has_device(allowed_devices, bm)) continue;
                const float v = read_binding(b, gamepad_slot, mouse_dx, mouse_dy, 0);
                if (std::fabs(v) > std::fabs(best)) {
                    best = v;
                    dev = bm;
                }
                pressed_v = std::max(pressed_v, std::fabs(read_binding(b, gamepad_slot, mouse_dx, mouse_dy, 1)));
                released_v = std::max(released_v, std::fabs(read_binding(b, gamepad_slot, mouse_dx, mouse_dy, 2)));
            }
        }
        a.value = a.kind == UserActionKind::Button ? std::fabs(best) : best;
        const bool down = std::fabs(a.value) >= a.press_point;
        a.pressed = down;
        a.was_pressed = live && pressed_v >= a.press_point && (!a.was_down || (released_v < a.press_point && down));
        a.was_released = live && ((a.was_down && released_v < a.press_point) || (!a.was_down && pressed_v >= a.press_point && !down));
        a.was_down = down;
        a.active_device = dev;
    }
}

InputUserManager::InputUserManager() noexcept {
    (void)add_scheme(ControlScheme::gamepad());
    (void)add_scheme(ControlScheme::keyboard_mouse());
    sync_connected_devices();
}

void InputUserManager::clear_schemes() noexcept { scheme_count_ = 0; }

bool InputUserManager::add_scheme(const ControlScheme& scheme) noexcept {
    if (scheme.name[0] == '\0' || scheme.devices == InputDeviceMask::None) return false;
    if (scheme_count_ >= kMaxSchemes) return false;
    schemes_[scheme_count_++] = scheme;
    return true;
}

std::span<const ControlScheme> InputUserManager::schemes() const noexcept { return {schemes_, scheme_count_}; }

void InputUserManager::set_template_map(const UserActionMap& map) noexcept { template_map_ = map; }

void InputUserManager::set_max_users(std::uint32_t max_users) noexcept {
    max_users_ = std::clamp(max_users, 1u, kMaxInputUsers);
}

void InputUserManager::sync_connected_devices() noexcept {
    for (std::uint32_t i = 0; i < kMaxGamepads; ++i) pad_connected_[i] = gamepad(i).connected;
}

void InputUserManager::reset() noexcept {
    for (std::uint32_t i = 0; i < kMaxInputUsers; ++i) users_[i] = InputUser{};
    event_count_ = 0;
    next_user_id_ = 1;
    next_lost_order_ = 1;
    sync_connected_devices();
}

void InputUserManager::push_event(const InputUserEvent& ev) noexcept {
    if (event_count_ < kMaxEvents) events_[event_count_++] = ev;
}

std::uint32_t InputUserManager::find_scheme_for(InputDeviceMask devices) const noexcept {
    for (std::uint32_t i = 0; i < scheme_count_; ++i) {
        if (schemes_[i].devices == devices) return i;
    }
    return kMaxSchemes;
}

std::uint32_t InputUserManager::find_scheme_by_name(std::string_view name) const noexcept {
    for (std::uint32_t i = 0; i < scheme_count_; ++i) {
        if (name_equals(schemes_[i].name, name)) return i;
    }
    return kMaxSchemes;
}

std::uint32_t InputUserManager::find_free_player_index() const noexcept {
    for (std::uint32_t i = 0; i < max_users_; ++i) {
        if (!users_[i].active) return i;
    }
    return kMaxInputUsers;
}

std::uint32_t InputUserManager::find_regain_candidate(std::uint32_t slot, const GamepadInfo& info) const noexcept {
    std::uint32_t best = kMaxInputUsers;
    int best_tier = 0;
    std::uint64_t best_order = ~0ull;
    const bool has_ids = info.vendor != 0 || info.product != 0;
    for (std::uint32_t i = 0; i < kMaxInputUsers; ++i) {
        const InputUser& u = users_[i];
        if (!u.active || !u.device_lost || !has_device(u.paired_devices, InputDeviceMask::Gamepad)) continue;
        int tier = 1;
        if (u.lost_gamepad_slot == slot) tier = 2;
        if (has_ids && u.lost_vendor == info.vendor && u.lost_product == info.product && u.lost_class == info.device_class) {
            tier = u.lost_gamepad_slot == slot ? 4 : 3;
        }
        if (tier > best_tier || (tier == best_tier && u.lost_order < best_order)) {
            best_tier = tier;
            best_order = u.lost_order;
            best = i;
        }
    }
    return best;
}

std::uint32_t InputUserManager::commit_join(std::uint32_t scheme_index, InputDeviceMask devices, std::uint32_t slot,
                                            DeviceClass cls, std::uint16_t vendor, std::uint16_t product) noexcept {
    const std::uint32_t idx = find_free_player_index();
    if (idx >= max_users_) return kNoInputUser;
    InputUser& u = users_[idx];
    u = InputUser{};
    u.id = next_user_id_++;
    u.index = idx;
    u.active = true;
    u.device_lost = false;
    u.scheme_index = scheme_index;
    copy_name(u.scheme_name, schemes_[scheme_index].name);
    u.paired_devices = devices;
    u.gamepad_slot = slot;
    u.gamepad_vendor = vendor;
    u.gamepad_product = product;
    u.device_class = cls;
    u.actions = template_map_;
    u.actions.enabled = true;
    u.actions.allowed_devices = devices;
    u.actions.gamepad_slot = slot;
    u.actions.reset_edges(true);
    push_event({InputUserEventKind::Joined, u.id, u.index, devices, slot, JoinRejectReason::None});
    return u.id;
}

std::uint32_t InputUserManager::join_gamepad(std::uint32_t slot, JoinRejectReason* reason) noexcept {
    const auto fail = [&](JoinRejectReason r, std::uint32_t owner_id = kNoInputUser, std::uint32_t owner_idx = 0) {
        if (reason) *reason = r;
        push_event({InputUserEventKind::JoinRejected, owner_id, owner_idx, InputDeviceMask::Gamepad, slot, r});
        return kNoInputUser;
    };
    if (slot >= kMaxGamepads) return fail(JoinRejectReason::InvalidDevice);
    if (!gamepad(slot).connected) return fail(JoinRejectReason::DeviceDisconnected);
    if (const InputUser* owner = user_for_gamepad(slot)) return fail(JoinRejectReason::AlreadyPaired, owner->id, owner->index);
    const std::uint32_t scheme_idx = find_scheme_for(InputDeviceMask::Gamepad);
    if (scheme_idx >= scheme_count_) return fail(JoinRejectReason::NoMatchingScheme);
    if (find_free_player_index() >= max_users_) return fail(JoinRejectReason::MaxUsersReached);
    const GamepadInfo info = gamepad_info_snapshot(slot);
    const DeviceClass cls = info.device_class != DeviceClass::None ? info.device_class : DeviceClass::GamepadGeneric;
    if (reason) *reason = JoinRejectReason::None;
    return commit_join(scheme_idx, InputDeviceMask::Gamepad, slot, cls, info.vendor, info.product);
}

std::uint32_t InputUserManager::join_keyboard_mouse(JoinRejectReason* reason) noexcept {
    const auto fail = [&](JoinRejectReason r, std::uint32_t owner_id = kNoInputUser, std::uint32_t owner_idx = 0) {
        if (reason) *reason = r;
        push_event({InputUserEventKind::JoinRejected, owner_id, owner_idx, InputDeviceMask::KeyboardMouse, kNoGamepad, r});
        return kNoInputUser;
    };
    if (const InputUser* owner = user_for_keyboard_mouse()) return fail(JoinRejectReason::AlreadyPaired, owner->id, owner->index);
    const std::uint32_t scheme_idx = find_scheme_for(InputDeviceMask::KeyboardMouse);
    if (scheme_idx >= scheme_count_) return fail(JoinRejectReason::NoMatchingScheme);
    if (find_free_player_index() >= max_users_) return fail(JoinRejectReason::MaxUsersReached);
    if (reason) *reason = JoinRejectReason::None;
    return commit_join(scheme_idx, InputDeviceMask::KeyboardMouse, kNoGamepad, DeviceClass::KeyboardMouse);
}

bool InputUserManager::leave(std::uint32_t user_id) noexcept {
    InputUser* u = user_by_id(user_id);
    if (!u) return false;
    const InputUserEvent ev{InputUserEventKind::Left, u->id, u->index, u->paired_devices, u->gamepad_slot, JoinRejectReason::None};
    u->actions.enabled = false;
    u->actions.allowed_devices = InputDeviceMask::None;
    u->actions.gamepad_slot = kNoGamepad;
    u->actions.reset_edges(false);
    *u = InputUser{};
    push_event(ev);
    return true;
}

bool InputUserManager::switch_scheme(std::uint32_t user_id, std::string_view scheme_name, std::uint32_t gamepad_slot,
                                     JoinRejectReason* reason) noexcept {
    const auto fail = [&](JoinRejectReason r) {
        if (reason) *reason = r;
        return false;
    };
    InputUser* u = user_by_id(user_id);
    if (!u) return fail(JoinRejectReason::InvalidDevice);
    const std::uint32_t scheme_idx = find_scheme_by_name(scheme_name);
    if (scheme_idx >= scheme_count_) return fail(JoinRejectReason::NoMatchingScheme);
    const ControlScheme& target = schemes_[scheme_idx];
    const bool wants_pad = has_device(target.devices, InputDeviceMask::Gamepad);
    const bool wants_km = has_device(target.devices, InputDeviceMask::Keyboard) || has_device(target.devices, InputDeviceMask::Mouse);
    GamepadInfo pad_info{};
    if (wants_pad) {
        if (gamepad_slot >= kMaxGamepads) return fail(JoinRejectReason::InvalidDevice);
        if (!gamepad(gamepad_slot).connected) return fail(JoinRejectReason::DeviceDisconnected);
        if (const InputUser* owner = user_for_gamepad(gamepad_slot); owner && owner->id != u->id)
            return fail(JoinRejectReason::AlreadyPaired);
        pad_info = gamepad_info_snapshot(gamepad_slot);
    }
    if (wants_km) {
        if (const InputUser* owner = user_for_keyboard_mouse(); owner && owner->id != u->id)
            return fail(JoinRejectReason::AlreadyPaired);
    }
    if (wants_pad) {
        u->gamepad_slot = gamepad_slot;
        u->gamepad_vendor = pad_info.vendor;
        u->gamepad_product = pad_info.product;
        u->device_class = pad_info.device_class != DeviceClass::None ? pad_info.device_class : DeviceClass::GamepadGeneric;
    } else {
        u->gamepad_slot = kNoGamepad;
        u->gamepad_vendor = 0;
        u->gamepad_product = 0;
        u->device_class = DeviceClass::KeyboardMouse;
    }
    u->scheme_index = scheme_idx;
    copy_name(u->scheme_name, target.name);
    u->paired_devices = target.devices;
    u->device_lost = false;
    u->lost_gamepad_slot = kNoGamepad;
    u->actions.allowed_devices = target.devices;
    u->actions.gamepad_slot = u->gamepad_slot;
    u->actions.reset_edges(true);
    push_event({InputUserEventKind::SchemeChanged, u->id, u->index, u->paired_devices, u->gamepad_slot, JoinRejectReason::None});
    if (reason) *reason = JoinRejectReason::None;
    return true;
}

void InputUserManager::handle_gamepad_disconnected(std::uint32_t slot) noexcept {
    if (slot >= kMaxGamepads) return;
    pad_connected_[slot] = false;
    InputUser* u = user_for_gamepad(slot);
    if (!u || u->device_lost) return;
    const GamepadInfo info = gamepad_info_snapshot(slot);
    const bool had_ids = u->gamepad_vendor != 0 || u->gamepad_product != 0;
    u->device_lost = true;
    u->lost_gamepad_slot = slot;
    u->lost_vendor = had_ids ? u->gamepad_vendor : info.vendor;
    u->lost_product = had_ids ? u->gamepad_product : info.product;
    u->gamepad_vendor = 0;
    u->gamepad_product = 0;
    u->lost_class = u->device_class;
    u->lost_order = next_lost_order_++;
    u->gamepad_slot = kNoGamepad;
    u->actions.allowed_devices = InputDeviceMask::None;
    u->actions.gamepad_slot = kNoGamepad;
    u->actions.reset_edges(false);
    push_event({InputUserEventKind::DeviceLost, u->id, u->index, InputDeviceMask::Gamepad, slot, JoinRejectReason::None});
}

bool InputUserManager::handle_gamepad_connected(std::uint32_t slot) noexcept {
    if (slot >= kMaxGamepads) return false;
    pad_connected_[slot] = true;
    if (user_for_gamepad(slot) != nullptr) return false;
    const GamepadInfo info = gamepad_info_snapshot(slot);
    const std::uint32_t cand = find_regain_candidate(slot, info);
    if (cand >= kMaxInputUsers) return false;
    InputUser& u = users_[cand];
    u.device_lost = false;
    u.gamepad_slot = slot;
    u.gamepad_vendor = info.vendor;
    u.gamepad_product = info.product;
    u.lost_gamepad_slot = kNoGamepad;
    u.device_class = info.device_class != DeviceClass::None ? info.device_class : DeviceClass::GamepadGeneric;
    u.actions.gamepad_slot = slot;
    u.actions.allowed_devices = u.paired_devices;
    u.actions.reset_edges(true);
    push_event({InputUserEventKind::DeviceRegained, u.id, u.index, InputDeviceMask::Gamepad, slot, JoinRejectReason::None});
    return true;
}

void InputUserManager::check_join_buttons(const bool (&regained_this_frame)[kMaxGamepads]) noexcept {
    const std::uint32_t pad_scheme = find_scheme_for(InputDeviceMask::Gamepad);
    if (pad_scheme < scheme_count_) {
        const ControlScheme& s = schemes_[pad_scheme];
        for (std::uint32_t slot = 0; slot < kMaxGamepads; ++slot) {
            if (regained_this_frame[slot]) continue;
            if (!any_gamepad_button_pressed(slot, s.join_gamepad_buttons, s.join_any_button)) continue;
            (void)join_gamepad(slot, nullptr);
        }
    }
    const std::uint32_t km_scheme = find_scheme_for(InputDeviceMask::KeyboardMouse);
    if (km_scheme < scheme_count_ && km_join_pressed(schemes_[km_scheme])) {
        (void)join_keyboard_mouse(nullptr);
    }
}

void InputUserManager::update(std::span<const Event> polled_events) noexcept {
    JAGE_PROFILE_ZONE("platform.input_users_update", "platform");
    event_count_ = 0;

    bool saw_disc[kMaxGamepads] = {};
    bool saw_conn[kMaxGamepads] = {};
    bool regained[kMaxGamepads] = {};

    for (const Event& e : polled_events) {
        if (e.type == EventType::GamepadDisconnected && e.gamepad < kMaxGamepads) saw_disc[e.gamepad] = true;
        else if (e.type == EventType::GamepadConnected && e.gamepad < kMaxGamepads) saw_conn[e.gamepad] = true;
    }

    for (std::uint32_t slot = 0; slot < kMaxGamepads; ++slot) {
        const bool now_conn = gamepad(slot).connected;
        if (saw_disc[slot] || (pad_connected_[slot] && !now_conn) || (!now_conn && user_for_gamepad(slot) != nullptr)) {
            handle_gamepad_disconnected(slot);
        }
    }
    for (std::uint32_t slot = 0; slot < kMaxGamepads; ++slot) {
        const bool now_conn = gamepad(slot).connected;
        if (now_conn && (saw_conn[slot] || !pad_connected_[slot])) {
            regained[slot] = handle_gamepad_connected(slot);
        }
    }

    if (joining_enabled_) check_join_buttons(regained);

    float mouse_dx = 0.0f;
    float mouse_dy = 0.0f;
    frame_motion(mouse_dx, mouse_dy);

    for (std::uint32_t i = 0; i < kMaxInputUsers; ++i) {
        InputUser& u = users_[i];
        if (!u.active) continue;
        if (u.device_lost) continue;
        u.actions.sample(mouse_dx, mouse_dy);
    }
}

std::uint32_t InputUserManager::user_count() const noexcept {
    std::uint32_t n = 0;
    for (std::uint32_t i = 0; i < kMaxInputUsers; ++i) {
        if (users_[i].active) ++n;
    }
    return n;
}

InputUser* InputUserManager::user_by_id(std::uint32_t user_id) noexcept {
    if (user_id == kNoInputUser) return nullptr;
    for (std::uint32_t i = 0; i < kMaxInputUsers; ++i) {
        if (users_[i].active && users_[i].id == user_id) return &users_[i];
    }
    return nullptr;
}

const InputUser* InputUserManager::user_by_id(std::uint32_t user_id) const noexcept {
    if (user_id == kNoInputUser) return nullptr;
    for (std::uint32_t i = 0; i < kMaxInputUsers; ++i) {
        if (users_[i].active && users_[i].id == user_id) return &users_[i];
    }
    return nullptr;
}

InputUser* InputUserManager::user_at_index(std::uint32_t player_index) noexcept {
    if (player_index >= kMaxInputUsers || !users_[player_index].active) return nullptr;
    return &users_[player_index];
}

const InputUser* InputUserManager::user_at_index(std::uint32_t player_index) const noexcept {
    if (player_index >= kMaxInputUsers || !users_[player_index].active) return nullptr;
    return &users_[player_index];
}

InputUser* InputUserManager::user_for_gamepad(std::uint32_t slot) noexcept {
    if (slot >= kMaxGamepads) return nullptr;
    for (std::uint32_t i = 0; i < kMaxInputUsers; ++i) {
        if (users_[i].active && !users_[i].device_lost && users_[i].gamepad_slot == slot) return &users_[i];
    }
    return nullptr;
}

const InputUser* InputUserManager::user_for_gamepad(std::uint32_t slot) const noexcept {
    if (slot >= kMaxGamepads) return nullptr;
    for (std::uint32_t i = 0; i < kMaxInputUsers; ++i) {
        if (users_[i].active && !users_[i].device_lost && users_[i].gamepad_slot == slot) return &users_[i];
    }
    return nullptr;
}

InputUser* InputUserManager::user_for_keyboard_mouse() noexcept {
    for (std::uint32_t i = 0; i < kMaxInputUsers; ++i) {
        if (users_[i].active && !users_[i].device_lost &&
            (has_device(users_[i].paired_devices, InputDeviceMask::Keyboard) ||
             has_device(users_[i].paired_devices, InputDeviceMask::Mouse))) {
            return &users_[i];
        }
    }
    return nullptr;
}

const InputUser* InputUserManager::user_for_keyboard_mouse() const noexcept {
    for (std::uint32_t i = 0; i < kMaxInputUsers; ++i) {
        if (users_[i].active && !users_[i].device_lost &&
            (has_device(users_[i].paired_devices, InputDeviceMask::Keyboard) ||
             has_device(users_[i].paired_devices, InputDeviceMask::Mouse))) {
            return &users_[i];
        }
    }
    return nullptr;
}

std::string_view input_user_event_name(InputUserEventKind kind) noexcept {
    switch (kind) {
        case InputUserEventKind::Joined: return "joined";
        case InputUserEventKind::Left: return "left";
        case InputUserEventKind::DeviceLost: return "device-lost";
        case InputUserEventKind::DeviceRegained: return "device-regained";
        case InputUserEventKind::JoinRejected: return "join-rejected";
        case InputUserEventKind::SchemeChanged: return "scheme-changed";
    }
    return "";
}

std::string_view join_reject_reason_name(JoinRejectReason reason) noexcept {
    switch (reason) {
        case JoinRejectReason::None: return "none";
        case JoinRejectReason::AlreadyPaired: return "already-paired";
        case JoinRejectReason::MaxUsersReached: return "max-users-reached";
        case JoinRejectReason::NoMatchingScheme: return "no-matching-scheme";
        case JoinRejectReason::DeviceDisconnected: return "device-disconnected";
        case JoinRejectReason::InvalidDevice: return "invalid-device";
    }
    return "";
}

}  // namespace jage::platform

JAGE_FP_STRICT_END
