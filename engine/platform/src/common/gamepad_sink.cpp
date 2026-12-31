#include "gamepad_sink.hpp"

#include "jage/platform/backend.hpp"

namespace jage::platform::pads {

Sink core_sink() noexcept {
    Sink sink;
    sink.on_connect = [](std::uint32_t slot, const GamepadInfo& info, void*) noexcept {
        backend::set_gamepad_info(slot, info);
        Event e;
        e.type = EventType::GamepadConnected;
        e.gamepad = slot;
        backend::queue_event(e);
    };
    sink.on_state = [](std::uint32_t slot, const GamepadState& state, void*) noexcept { backend::set_gamepad(slot, state); };
    sink.on_disconnect = [](std::uint32_t slot, void*) noexcept {
        backend::set_gamepad(slot, GamepadState{});
        backend::set_gamepad_info(slot, GamepadInfo{});
        Event e;
        e.type = EventType::GamepadDisconnected;
        e.gamepad = slot;
        backend::queue_event(e);
    };
    sink.is_taken = [](std::uint32_t slot, void*) noexcept { return backend::gamepad_slot_is_virtual(slot); };
    return sink;
}

}  // namespace jage::platform::pads
