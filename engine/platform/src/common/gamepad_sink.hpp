#pragma once
// What a gamepad session reports: a slot's identity, its state and its end; core_sink() hands them to the input core on the polling thread.
#include <cstdint>

#include "jage/platform/window.hpp"

namespace jage::platform::pads {

struct Sink {
    void (*on_connect)(std::uint32_t slot, const GamepadInfo& info, void* user) noexcept = nullptr;
    void (*on_state)(std::uint32_t slot, const GamepadState& state, void* user) noexcept = nullptr;
    void (*on_disconnect)(std::uint32_t slot, void* user) noexcept = nullptr;
    bool (*is_taken)(std::uint32_t slot, void* user) noexcept = nullptr;  // another source holds the slot: a virtual pad
    void* user = nullptr;

    void connect(std::uint32_t slot, const GamepadInfo& info) const noexcept { if (on_connect != nullptr) on_connect(slot, info, user); }
    void state(std::uint32_t slot, const GamepadState& s) const noexcept { if (on_state != nullptr) on_state(slot, s, user); }
    void disconnect(std::uint32_t slot) const noexcept { if (on_disconnect != nullptr) on_disconnect(slot, user); }
    [[nodiscard]] bool taken(std::uint32_t slot) const noexcept { return is_taken != nullptr && is_taken(slot, user); }
};

// set_gamepad_info, set_gamepad and the GamepadConnected and GamepadDisconnected events of the backend contract.
[[nodiscard]] Sink core_sink() noexcept;

}  // namespace jage::platform::pads
