// Host-runnable tests for the Linux evdev gamepad translator, Steam Input dedup, rumble encoding and 0-alloc poll.
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#include "alloc_hook.hpp"
#include "controller_map.hpp"
#include "linux_gamepad_translate.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/timing.hpp"
#include "jage/platform/backend.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/inject.hpp"
#include "jage/platform/time.hpp"
#include "jage/test/test.hpp"

namespace {

namespace ev = jage::platform::linux_evdev;
namespace p = jage::platform;

ev::DeviceDescriptor make_steam_deck_desc() {
    ev::DeviceDescriptor d;
    d.bus = 0x03;
    d.vendor = ev::kVendorValve;
    d.product = ev::kProductSteamDeck;
    ev::set_name(d, "Valve Software Steam Deck Controller");
    d.has_ev_key = true;
    d.has_ev_abs = true;
    d.has_ev_ff = true;
    d.has_ff_rumble = true;
    d.has_btn_south = true;
    d.abs_x = {-32768, 32767, 0, true};
    d.abs_y = {-32768, 32767, 0, true};
    d.abs_rx = {-32768, 32767, 0, true};
    d.abs_ry = {-32768, 32767, 0, true};
    d.abs_hat0x = {-32767, 32767, 0, true};
    d.abs_hat0y = {-32767, 32767, 0, true};
    d.abs_hat2x = {0, 32767, 0, true};
    d.abs_hat2y = {0, 32767, 0, true};
    return d;
}

ev::DeviceDescriptor make_steam_input_virtual_desc() {
    ev::DeviceDescriptor d = make_steam_deck_desc();
    d.product = ev::kProductSteamInputVirtual;
    ev::set_name(d, "Microsoft Virtual Gamepad");
    d.abs_hat0x = {-1, 1, 0, true};
    d.abs_hat0y = {-1, 1, 0, true};
    d.abs_hat2x = {};
    d.abs_hat2y = {};
    d.abs_z = {0, 255, 0, true};
    d.abs_rz = {0, 255, 0, true};
    return d;
}

ev::DeviceDescriptor make_generic_hid_pad_desc() {
    ev::DeviceDescriptor d;
    d.bus = 0x03;
    d.vendor = 0x0079u;
    d.product = 0x0006u;
    ev::set_name(d, "DragonRise Inc. Generic USB Joystick");
    d.has_ev_key = true;
    d.has_ev_abs = true;
    d.has_ev_ff = false;
    d.has_ff_rumble = false;
    d.has_btn_south = false;
    d.has_joystick_buttons = true;
    d.abs_x = {0, 255, 128, true};
    d.abs_y = {0, 255, 128, true};
    d.abs_z = {0, 255, 128, true};
    d.abs_rz = {0, 255, 128, true};
    d.abs_hat0x = {-1, 1, 0, true};
    d.abs_hat0y = {-1, 1, 0, true};
    return d;
}

struct SessionLog {
    struct ConnectEvent { std::uint32_t slot; p::GamepadInfo info; };
    struct RumbleEvent { std::uint32_t node_id; ev::RumbleCommand cmd; };
    std::vector<ConnectEvent> connects;
    std::vector<std::uint32_t> disconnects;
    std::vector<RumbleEvent> rumbles;
    p::GamepadState last_state[p::kMaxGamepads];
    std::uint32_t state_updates = 0;
    std::uint32_t grabbed_node = 0xFFFFFFFFu;
    bool record_events = true;

    ev::EvdevSession::Sink sink() noexcept {
        return {&on_connect, &on_state, &on_disconnect, &on_rumble, &is_grabbed, this};
    }

    static void on_connect(std::uint32_t slot, const p::GamepadInfo& info, void* user) noexcept {
        auto* self = static_cast<SessionLog*>(user);
        if (self->record_events) self->connects.push_back({slot, info});
    }
    static void on_state(std::uint32_t slot, const p::GamepadState& state, void* user) noexcept {
        auto* self = static_cast<SessionLog*>(user);
        if (slot < p::kMaxGamepads) self->last_state[slot] = state;
        ++self->state_updates;
    }
    static void on_disconnect(std::uint32_t slot, void* user) noexcept {
        auto* self = static_cast<SessionLog*>(user);
        if (slot < p::kMaxGamepads) self->last_state[slot] = p::GamepadState{};
        if (self->record_events) self->disconnects.push_back(slot);
    }
    static void on_rumble(std::uint32_t node_id, const ev::RumbleCommand& cmd, void* user) noexcept {
        auto* self = static_cast<SessionLog*>(user);
        if (self->record_events) self->rumbles.push_back({node_id, cmd});
    }
    static bool is_grabbed(std::uint32_t node_id, void* user) noexcept {
        return static_cast<SessionLog*>(user)->grabbed_node == node_id;
    }
};

}  // namespace

JAGE_TEST(linux_gamepad, steam_deck_recorded_events_and_repeat_semantics) {
    const ev::DeviceDescriptor deck = make_steam_deck_desc();
    JAGE_CHECK(ev::is_gamepad_device(deck));
    const p::GamepadInfo info = ev::make_gamepad_info(deck);
    JAGE_CHECK(info.vendor == ev::kVendorValve && info.product == ev::kProductSteamDeck);
    JAGE_CHECK(info.source == p::GamepadInfoSource::Table && info.device_class == p::DeviceClass::Handheld);
    JAGE_CHECK(std::strcmp(info.name, "Valve Software Steam Deck Controller") == 0);

    ev::PadTranslator t;
    t.configure(deck);
    JAGE_CHECK(t.state.connected && !t.use_joystick_button_bank && !t.alt_right_stick_z_rz && t.triggers_on_hat2);

    // Press each BTN_GAMEPAD button individually so any swapped pair fails.
    const std::pair<std::uint16_t, p::GamepadButton> single_buttons[] = {
        {ev::kBtnSouth, p::GamepadButton::A},
        {ev::kBtnEast, p::GamepadButton::B},
        {ev::kBtnNorth, p::GamepadButton::Y},
        {ev::kBtnWest, p::GamepadButton::X},
        {ev::kBtnTl, p::GamepadButton::LeftBumper},
        {ev::kBtnTr, p::GamepadButton::RightBumper},
        {ev::kBtnSelect, p::GamepadButton::Back},
        {ev::kBtnStart, p::GamepadButton::Start},
        {ev::kBtnMode, p::GamepadButton::Guide},
        {ev::kBtnThumbL, p::GamepadButton::LeftStick},
        {ev::kBtnThumbR, p::GamepadButton::RightStick},
        {ev::kBtnDpadUp, p::GamepadButton::DpadUp},
        {ev::kBtnDpadDown, p::GamepadButton::DpadDown},
        {ev::kBtnDpadLeft, p::GamepadButton::DpadLeft},
        {ev::kBtnDpadRight, p::GamepadButton::DpadRight},
    };
    for (const auto& [code, want] : single_buttons) {
        const ev::RawEvent press[] = {{ev::kEvKey, code, 1}, {ev::kEvSyn, ev::kSynReport, 0}};
        JAGE_CHECK(t.apply_events(press));
        for (int b = 0; b < static_cast<int>(p::GamepadButton::Count); ++b) {
            JAGE_CHECK(t.state.buttons[b] == (b == static_cast<int>(want)));
        }
        const ev::RawEvent release[] = {{ev::kEvKey, code, 0}, {ev::kEvSyn, ev::kSynReport, 0}};
        JAGE_CHECK(t.apply_events(release));
        for (int b = 0; b < static_cast<int>(p::GamepadButton::Count); ++b) JAGE_CHECK(!t.state.buttons[b]);
    }

    // Digital trigger fallback (kBtnTl2 / kBtnTr2) drives triggers when the device has no analog triggers, and is ignored when it does.
    {
        const ev::RawEvent dig_on[] = {{ev::kEvKey, ev::kBtnTl2, 1}, {ev::kEvKey, ev::kBtnTr2, 1}, {ev::kEvSyn, ev::kSynReport, 0}};
        JAGE_CHECK(t.apply_events(dig_on));
        JAGE_CHECK(t.state.axes[static_cast<int>(p::GamepadAxis::LeftTrigger)] == 0.0f);
        JAGE_CHECK(t.state.axes[static_cast<int>(p::GamepadAxis::RightTrigger)] == 0.0f);

        ev::DeviceDescriptor dig = deck;
        dig.abs_hat2x = {};
        dig.abs_hat2y = {};
        dig.abs_z = {};
        dig.abs_rz = {};
        dig.has_btn_tl2 = true;
        dig.has_btn_tr2 = true;
        ev::PadTranslator dt;
        dt.configure(dig);
        JAGE_CHECK(!dt.triggers_on_hat2);
        const ev::RawEvent l_on[] = {{ev::kEvKey, ev::kBtnTl2, 1}, {ev::kEvSyn, ev::kSynReport, 0}};
        JAGE_CHECK(dt.apply_events(l_on));
        JAGE_CHECK(dt.state.axes[static_cast<int>(p::GamepadAxis::LeftTrigger)] == 1.0f);
        JAGE_CHECK(dt.state.axes[static_cast<int>(p::GamepadAxis::RightTrigger)] == 0.0f);
        const ev::RawEvent r_on[] = {{ev::kEvKey, ev::kBtnTl2, 0}, {ev::kEvKey, ev::kBtnTr2, 1}, {ev::kEvSyn, ev::kSynReport, 0}};
        JAGE_CHECK(dt.apply_events(r_on));
        JAGE_CHECK(dt.state.axes[static_cast<int>(p::GamepadAxis::LeftTrigger)] == 0.0f);
        JAGE_CHECK(dt.state.axes[static_cast<int>(p::GamepadAxis::RightTrigger)] == 1.0f);
        const ev::RawEvent both_off[] = {{ev::kEvKey, ev::kBtnTr2, 0}, {ev::kEvSyn, ev::kSynReport, 0}};
        JAGE_CHECK(dt.apply_events(both_off));
        JAGE_CHECK(dt.state.axes[static_cast<int>(p::GamepadAxis::RightTrigger)] == 0.0f);
    }

    // Distinct per-axis values so any X/Y or L/R swap fails; hid-steam HAT0 (-32767..32767) is the left trackpad, not a D-pad.
    const ev::RawEvent batch1[] = {
        {ev::kEvAbs, ev::kAbsX, 32767},
        {ev::kEvAbs, ev::kAbsY, 16384},
        {ev::kEvAbs, ev::kAbsRx, -32768},
        {ev::kEvAbs, ev::kAbsRy, -8192},
        {ev::kEvAbs, ev::kAbsLeftTriggerHat2, 32767},
        {ev::kEvAbs, ev::kAbsRightTriggerHat2, 16384},
        {ev::kEvAbs, ev::kAbsHat0X, -20000},
        {ev::kEvAbs, ev::kAbsHat0Y, 25000},
        {ev::kEvKey, ev::kBtnSouth, 1},
        {ev::kEvKey, ev::kBtnDpadUp, 1},
        {ev::kEvSyn, ev::kSynReport, 0},
    };
    JAGE_CHECK(t.apply_events(batch1));
    JAGE_CHECK(t.state.axes[static_cast<int>(p::GamepadAxis::LeftX)] == 1.0f);
    JAGE_CHECK(std::abs(t.state.axes[static_cast<int>(p::GamepadAxis::LeftY)] + (16384.0f / 32767.0f)) < 1e-4f);
    JAGE_CHECK(t.state.axes[static_cast<int>(p::GamepadAxis::RightX)] == -1.0f);
    JAGE_CHECK(std::abs(t.state.axes[static_cast<int>(p::GamepadAxis::RightY)] - 0.25f) < 1e-4f);
    JAGE_CHECK(t.state.axes[static_cast<int>(p::GamepadAxis::LeftTrigger)] == 1.0f);
    JAGE_CHECK(std::abs(t.state.axes[static_cast<int>(p::GamepadAxis::RightTrigger)] - (16384.0f / 32767.0f)) < 1e-4f);
    JAGE_CHECK(t.state.buttons[static_cast<int>(p::GamepadButton::A)]);
    JAGE_CHECK(t.state.buttons[static_cast<int>(p::GamepadButton::DpadUp)]);
    JAGE_CHECK(!t.state.buttons[static_cast<int>(p::GamepadButton::DpadDown)]);
    JAGE_CHECK(!t.state.buttons[static_cast<int>(p::GamepadButton::DpadLeft)]);
    JAGE_CHECK(!t.state.buttons[static_cast<int>(p::GamepadButton::DpadRight)]);

    // Resyncing a wide-range HAT0 trackpad never injects D-pad presses; a -1..1 HAT0 pad still drives D-pad normally.
    {
        const std::pair<std::uint16_t, bool> no_keys[] = {{ev::kBtnDpadRight, true}};
        const std::pair<std::uint16_t, std::int32_t> tp_abs[] = {{ev::kAbsHat0X, -15000}, {ev::kAbsHat0Y, 15000}};
        ev::PadTranslator rt;
        rt.configure(deck);
        rt.apply_resync(no_keys, tp_abs);
        JAGE_CHECK(rt.state.buttons[static_cast<int>(p::GamepadButton::DpadRight)]);
        JAGE_CHECK(!rt.state.buttons[static_cast<int>(p::GamepadButton::DpadLeft)] &&
                   !rt.state.buttons[static_cast<int>(p::GamepadButton::DpadDown)] &&
                   !rt.state.buttons[static_cast<int>(p::GamepadButton::DpadUp)]);

        ev::PadTranslator hat_tr;
        hat_tr.configure(make_steam_input_virtual_desc());
        const ev::RawEvent hat_ev[] = {{ev::kEvAbs, ev::kAbsHat0X, -1}, {ev::kEvAbs, ev::kAbsHat0Y, 1}, {ev::kEvSyn, ev::kSynReport, 0}};
        JAGE_CHECK(hat_tr.apply_events(hat_ev));
        JAGE_CHECK(hat_tr.state.buttons[static_cast<int>(p::GamepadButton::DpadLeft)] &&
                   hat_tr.state.buttons[static_cast<int>(p::GamepadButton::DpadDown)] &&
                   !hat_tr.state.buttons[static_cast<int>(p::GamepadButton::DpadRight)] &&
                   !hat_tr.state.buttons[static_cast<int>(p::GamepadButton::DpadUp)]);
    }

    // Kernel key-repeat (value == 2) keeps the button pressed until value == 0.
    const ev::RawEvent repeat_batch[] = {
        {ev::kEvKey, ev::kBtnSouth, 2},
        {ev::kEvKey, ev::kBtnDpadUp, 2},
        {ev::kEvSyn, ev::kSynReport, 0},
    };
    JAGE_CHECK(t.apply_events(repeat_batch));
    JAGE_CHECK(t.state.buttons[static_cast<int>(p::GamepadButton::A)]);
    JAGE_CHECK(t.state.buttons[static_cast<int>(p::GamepadButton::DpadUp)]);
    JAGE_CHECK(!t.state.buttons[static_cast<int>(p::GamepadButton::DpadDown)]);

    const ev::RawEvent release_batch[] = {
        {ev::kEvKey, ev::kBtnSouth, 0},
        {ev::kEvKey, ev::kBtnDpadUp, 0},
        {ev::kEvSyn, ev::kSynReport, 0},
    };
    JAGE_CHECK(t.apply_events(release_batch));
    JAGE_CHECK(!t.state.buttons[static_cast<int>(p::GamepadButton::A)]);
    JAGE_CHECK(!t.state.buttons[static_cast<int>(p::GamepadButton::DpadUp)]);

    // Wire EvdevSession sink into input_core and verify active_device_class() becomes Handheld.
    ev::EvdevSession session;
    ev::EvdevSession::Sink core_sink;
    core_sink.on_connect = [](std::uint32_t slot, const p::GamepadInfo& gi, void*) noexcept {
        p::backend::set_gamepad_info(slot, gi);
        p::Event ev;
        ev.type = p::EventType::GamepadConnected;
        ev.gamepad = slot;
        p::backend::queue_event(ev);
    };
    core_sink.on_state = [](std::uint32_t slot, const p::GamepadState& gs, void*) noexcept {
        p::backend::set_gamepad(slot, gs);
    };
    core_sink.on_disconnect = [](std::uint32_t slot, void*) noexcept {
        p::backend::set_gamepad(slot, p::GamepadState{});
        p::Event ev;
        ev.type = p::EventType::GamepadDisconnected;
        ev.gamepad = slot;
        p::backend::queue_event(ev);
    };
    std::vector<p::Event> events;
    p::pin_device_class(p::DeviceClass::None);
    p::reset_injected_input();
    (void)p::poll_events(events);
    JAGE_CHECK(session.connect(1, deck, true, core_sink));
    const ev::RawEvent actuate[] = {{ev::kEvKey, ev::kBtnSouth, 1}, {ev::kEvSyn, ev::kSynReport, 0}};
    JAGE_CHECK(session.apply_events(1, actuate, core_sink));
    (void)p::poll_events(events);
    JAGE_CHECK(p::gamepad_info(0).device_class == p::DeviceClass::Handheld);
    JAGE_CHECK(p::active_device_class() == p::DeviceClass::Handheld);
    JAGE_CHECK(session.disconnect(1, core_sink));
    p::backend::set_gamepad_info(0, p::GamepadInfo{});
    p::reset_injected_input();
    (void)p::poll_events(events);
}

JAGE_TEST(linux_gamepad, steam_input_virtual_pad_classification_and_bidirectional_dedup) {
    JAGE_CHECK(p::backend::classify_gamepad(ev::kVendorValve, ev::kProductSteamInputVirtual) == p::DeviceClass::GamepadLetters);
    JAGE_CHECK(p::backend::classify_gamepad(ev::kVendorValve, ev::kProductSteamDeck) == p::DeviceClass::Handheld);

    const ev::DeviceDescriptor deck = make_steam_deck_desc();
    const ev::DeviceDescriptor steam_virt = make_steam_input_virtual_desc();

    // Order (a): 0x1205 connects first in slot 0, then 0x11FF supersedes it and moves 0x1205 to standby.
    {
        ev::EvdevSession session;
        SessionLog log;
        JAGE_CHECK(session.connect(10, deck, true, log.sink()));
        JAGE_CHECK(session.slot_of(10) == 0 && session.active_count() == 1 && session.standby_count() == 0);
        JAGE_CHECK(log.connects.size() == 1 && log.connects[0].info.device_class == p::DeviceClass::Handheld);

        JAGE_CHECK(session.connect(11, steam_virt, true, log.sink()));
        JAGE_CHECK(session.slot_of(11) == 0 && session.slot_of(10) == ev::EvdevSession::kNoSlot);
        JAGE_CHECK(session.active_count() == 1 && session.standby_count() == 1);
        JAGE_CHECK(log.disconnects.size() == 1 && log.disconnects[0] == 0);
        JAGE_CHECK(log.connects.size() == 2 && log.connects[1].slot == 0 &&
                   log.connects[1].info.device_class == p::DeviceClass::GamepadLetters);

        // Disconnecting 0x11FF restores 0x1205 from standby back into slot 0.
        JAGE_CHECK(session.disconnect(11, log.sink()));
        JAGE_CHECK(session.slot_of(10) == 0 && session.active_count() == 1 && session.standby_count() == 0);
        JAGE_CHECK(log.disconnects.size() == 2 && log.connects.size() == 3 &&
                   log.connects[2].slot == 0 && log.connects[2].info.device_class == p::DeviceClass::Handheld);
    }

    // Order (b): 0x11FF connects first in slot 0, then ungrabbed 0x1205 enters standby directly.
    {
        ev::EvdevSession session;
        SessionLog log;
        JAGE_CHECK(session.connect(20, steam_virt, true, log.sink()));
        JAGE_CHECK(session.slot_of(20) == 0 && session.active_count() == 1 && session.standby_count() == 0);

        JAGE_CHECK(session.connect(21, deck, true, log.sink()));
        JAGE_CHECK(session.slot_of(20) == 0 && session.slot_of(21) == ev::EvdevSession::kNoSlot);
        JAGE_CHECK(session.active_count() == 1 && session.standby_count() == 1);
        JAGE_CHECK(log.connects.size() == 1 && log.disconnects.empty());

        JAGE_CHECK(session.disconnect(20, log.sink()));
        JAGE_CHECK(session.slot_of(21) == 0 && session.active_count() == 1 && session.standby_count() == 0);
        JAGE_CHECK(log.connects.size() == 2 && log.connects[1].info.device_class == p::DeviceClass::Handheld);
    }

    // Grabbed node enters standby, never blocks slot 0, and removing it from standby emits no disconnect.
    {
        ev::EvdevSession session;
        SessionLog log;
        ev::DeviceDescriptor grabbed = make_generic_hid_pad_desc();
        grabbed.grabbed_by_other = true;
        JAGE_CHECK(session.connect(30, grabbed, false, log.sink()));
        JAGE_CHECK(session.active_count() == 0 && session.standby_count() == 1 && log.connects.empty());
        JAGE_CHECK(session.connect(31, steam_virt, true, log.sink()));
        JAGE_CHECK(session.slot_of(31) == 0 && session.active_count() == 1 && session.standby_count() == 1);
        JAGE_CHECK(session.disconnect(30, log.sink()));
        JAGE_CHECK(session.standby_count() == 0 && log.disconnects.empty());
    }
}

JAGE_TEST(linux_gamepad, generic_hid_joystick_pad_unsigned_sticks_and_btn_joystick_bank) {
    const ev::DeviceDescriptor generic = make_generic_hid_pad_desc();
    JAGE_CHECK(ev::is_gamepad_device(generic));
    const p::GamepadInfo info = ev::make_gamepad_info(generic);
    JAGE_CHECK(info.device_class == p::DeviceClass::GamepadGeneric);

    ev::PadTranslator t;
    t.configure(generic);
    JAGE_CHECK(t.use_joystick_button_bank && t.alt_right_stick_z_rz && !t.triggers_on_hat2);
    JAGE_CHECK(std::abs(t.state.axes[static_cast<int>(p::GamepadAxis::LeftX)]) < 0.01f);
    JAGE_CHECK(std::abs(t.state.axes[static_cast<int>(p::GamepadAxis::RightY)]) < 0.01f);

    // Press each BTN_JOYSTICK button individually so any swapped pair fails.
    const std::pair<std::uint16_t, p::GamepadButton> joy_buttons[] = {
        {ev::kBtnTrigger, p::GamepadButton::Y},
        {ev::kBtnThumb, p::GamepadButton::B},
        {ev::kBtnThumb2, p::GamepadButton::A},
        {ev::kBtnTop, p::GamepadButton::X},
        {ev::kBtnTop2, p::GamepadButton::LeftBumper},
        {ev::kBtnPinkie, p::GamepadButton::RightBumper},
        {ev::kBtnBase3, p::GamepadButton::Back},
        {ev::kBtnBase4, p::GamepadButton::Start},
        {ev::kBtnBase5, p::GamepadButton::LeftStick},
        {ev::kBtnBase6, p::GamepadButton::RightStick},
    };
    for (const auto& [code, want] : joy_buttons) {
        const ev::RawEvent press[] = {{ev::kEvKey, code, 1}, {ev::kEvSyn, ev::kSynReport, 0}};
        JAGE_CHECK(t.apply_events(press));
        for (int b = 0; b < static_cast<int>(p::GamepadButton::Count); ++b) {
            JAGE_CHECK(t.state.buttons[b] == (b == static_cast<int>(want)));
        }
        const ev::RawEvent release[] = {{ev::kEvKey, code, 0}, {ev::kEvSyn, ev::kSynReport, 0}};
        JAGE_CHECK(t.apply_events(release));
        for (int b = 0; b < static_cast<int>(p::GamepadButton::Count); ++b) JAGE_CHECK(!t.state.buttons[b]);
    }
    const ev::RawEvent lt_only[] = {{ev::kEvKey, ev::kBtnBase, 1}, {ev::kEvSyn, ev::kSynReport, 0}};
    JAGE_CHECK(t.apply_events(lt_only));
    JAGE_CHECK(t.state.axes[static_cast<int>(p::GamepadAxis::LeftTrigger)] == 1.0f &&
               t.state.axes[static_cast<int>(p::GamepadAxis::RightTrigger)] == 0.0f);
    const ev::RawEvent rt_only[] = {{ev::kEvKey, ev::kBtnBase, 0}, {ev::kEvKey, ev::kBtnBase2, 1}, {ev::kEvSyn, ev::kSynReport, 0}};
    JAGE_CHECK(t.apply_events(rt_only));
    JAGE_CHECK(t.state.axes[static_cast<int>(p::GamepadAxis::LeftTrigger)] == 0.0f &&
               t.state.axes[static_cast<int>(p::GamepadAxis::RightTrigger)] == 1.0f);

    // Distinct per-axis values so any X/Y or L/R stick swap fails, plus -1..1 HAT0 D-pad check.
    const ev::RawEvent stick_batch[] = {
        {ev::kEvAbs, ev::kAbsX, 255},
        {ev::kEvAbs, ev::kAbsY, 192},
        {ev::kEvAbs, ev::kAbsZ, 0},
        {ev::kEvAbs, ev::kAbsRz, 64},
        {ev::kEvAbs, ev::kAbsHat0X, 1},
        {ev::kEvAbs, ev::kAbsHat0Y, -1},
        {ev::kEvSyn, ev::kSynReport, 0},
    };
    JAGE_CHECK(t.apply_events(stick_batch));
    JAGE_CHECK(t.state.axes[static_cast<int>(p::GamepadAxis::LeftX)] == 1.0f);
    JAGE_CHECK(std::abs(t.state.axes[static_cast<int>(p::GamepadAxis::LeftY)] + (2.0f * 192.0f / 255.0f - 1.0f)) < 1e-4f);
    JAGE_CHECK(t.state.axes[static_cast<int>(p::GamepadAxis::RightX)] == -1.0f);
    JAGE_CHECK(std::abs(t.state.axes[static_cast<int>(p::GamepadAxis::RightY)] + (2.0f * 64.0f / 255.0f - 1.0f)) < 1e-4f);
    JAGE_CHECK(t.state.buttons[static_cast<int>(p::GamepadButton::DpadRight)] &&
               t.state.buttons[static_cast<int>(p::GamepadButton::DpadUp)] &&
               !t.state.buttons[static_cast<int>(p::GamepadButton::DpadLeft)] &&
               !t.state.buttons[static_cast<int>(p::GamepadButton::DpadDown)]);

    // Wire EvdevSession sink into input_core and verify single GamepadGeneric Info diagnostic on connect.
    int generic_infos = 0;
    const auto count_generic = [](const jage::core::Diagnostic& d, void* user) {
        if (d.severity == jage::core::Severity::Info &&
            d.message.find("classified as gamepad-generic") != std::string_view::npos) {
            ++(*static_cast<int*>(user));
        }
    };
    jage::core::set_diagnostic_sink(count_generic, &generic_infos);
    ev::EvdevSession session;
    ev::EvdevSession::Sink core_sink;
    core_sink.on_connect = [](std::uint32_t slot, const p::GamepadInfo& gi, void*) noexcept {
        p::backend::set_gamepad_info(slot, gi);
        p::Event ev;
        ev.type = p::EventType::GamepadConnected;
        ev.gamepad = slot;
        p::backend::queue_event(ev);
    };
    core_sink.on_state = [](std::uint32_t slot, const p::GamepadState& gs, void*) noexcept {
        p::backend::set_gamepad(slot, gs);
    };
    core_sink.on_disconnect = [](std::uint32_t slot, void*) noexcept {
        p::backend::set_gamepad(slot, p::GamepadState{});
        p::Event ev;
        ev.type = p::EventType::GamepadDisconnected;
        ev.gamepad = slot;
        p::backend::queue_event(ev);
    };
    std::vector<p::Event> events;
    (void)p::poll_events(events);
    JAGE_CHECK(session.connect(2, generic, false, core_sink));
    (void)p::poll_events(events);
    JAGE_CHECK(p::gamepad_info(0).device_class == p::DeviceClass::GamepadGeneric && generic_infos == 1);
    (void)p::poll_events(events);
    JAGE_CHECK(generic_infos == 1);
    JAGE_CHECK(session.disconnect(2, core_sink));
    p::backend::set_gamepad_info(0, p::GamepadInfo{});
    p::reset_injected_input();
    (void)p::poll_events(events);
    jage::test::install_sink();
}

JAGE_TEST(linux_gamepad, device_filtering_rejects_non_gamepads) {
    ev::DeviceDescriptor keyboard = make_steam_deck_desc();
    keyboard.has_keyboard_letters = true;
    JAGE_CHECK(!ev::is_gamepad_device(keyboard));

    ev::DeviceDescriptor mouse;
    mouse.has_ev_key = true;
    mouse.has_ev_abs = false;
    JAGE_CHECK(!ev::is_gamepad_device(mouse));

    ev::DeviceDescriptor touchpad = make_generic_hid_pad_desc();
    touchpad.has_touch_mt = true;
    JAGE_CHECK(!ev::is_gamepad_device(touchpad));

    ev::DeviceDescriptor accel = make_steam_deck_desc();
    accel.has_accelerometer_prop = true;
    JAGE_CHECK(!ev::is_gamepad_device(accel));
}

JAGE_TEST(linux_gamepad, hotplug_slot_reuse_and_syn_dropped_resync) {
    ev::EvdevSession session;
    SessionLog log;
    const ev::DeviceDescriptor deck = make_steam_deck_desc();
    const ev::DeviceDescriptor generic = make_generic_hid_pad_desc();

    JAGE_CHECK(session.connect(1, deck, true, log.sink()));
    JAGE_CHECK(session.connect(2, generic, false, log.sink()));
    JAGE_CHECK(session.slot_of(1) == 0 && session.slot_of(2) == 1);

    JAGE_CHECK(session.disconnect(1, log.sink()));
    JAGE_CHECK(session.slot_of(1) == ev::EvdevSession::kNoSlot && session.slot_of(2) == 1);
    JAGE_CHECK(session.connect(3, deck, true, log.sink()));
    JAGE_CHECK(session.slot_of(3) == 0);

    const ev::RawEvent press_and_drop[] = {
        {ev::kEvKey, ev::kBtnSouth, 1},
        {ev::kEvKey, ev::kBtnEast, 1},
        {ev::kEvSyn, ev::kSynDropped, 0},
    };
    JAGE_CHECK(session.apply_events(3, press_and_drop, log.sink()));
    JAGE_CHECK(session.active[0].translator.syn_dropped);
    JAGE_CHECK(log.last_state[0].buttons[static_cast<int>(p::GamepadButton::A)]);

    const std::pair<std::uint16_t, bool> keys[] = {{ev::kBtnEast, true}};
    const std::pair<std::uint16_t, std::int32_t> axes[] = {{ev::kAbsX, 0}, {ev::kAbsY, 0}};
    JAGE_CHECK(session.apply_resync(3, keys, axes, log.sink()));
    JAGE_CHECK(!session.active[0].translator.syn_dropped);
    JAGE_CHECK(!log.last_state[0].buttons[static_cast<int>(p::GamepadButton::A)]);
    JAGE_CHECK(log.last_state[0].buttons[static_cast<int>(p::GamepadButton::B)]);
}

JAGE_TEST(linux_gamepad, rumble_encoding_and_session_dispatch) {
    const ev::RumbleCommand half_full = ev::encode_rumble(true, true, 0.5f, 1.0f);
    JAGE_CHECK(half_full.supported && half_full.play && half_full.strong_magnitude == 32768u && half_full.weak_magnitude == 65535u);

    const ev::RumbleCommand stop = ev::encode_rumble(true, true, 0.0f, 0.0f);
    JAGE_CHECK(stop.supported && !stop.play && stop.strong_magnitude == 0u && stop.weak_magnitude == 0u);

    const float nan_v = std::numeric_limits<float>::quiet_NaN();
    const ev::RumbleCommand clamped = ev::encode_rumble(true, true, nan_v, 5.0f);
    JAGE_CHECK(clamped.supported && clamped.play && clamped.strong_magnitude == 0u && clamped.weak_magnitude == 65535u);
    const ev::RumbleCommand neg = ev::encode_rumble(true, true, -2.0f, -1.0f);
    JAGE_CHECK(neg.supported && !neg.play && neg.strong_magnitude == 0u && neg.weak_magnitude == 0u);

    JAGE_CHECK(!ev::encode_rumble(false, true, 1.0f, 1.0f).supported);
    JAGE_CHECK(!ev::encode_rumble(true, false, 1.0f, 1.0f).supported);

    ev::EvdevSession session;
    SessionLog log;
    JAGE_CHECK(session.connect(1, make_steam_deck_desc(), true, log.sink()));
    JAGE_CHECK(session.connect(2, make_generic_hid_pad_desc(), false, log.sink()));
    JAGE_CHECK(session.any_rumble_capable());
    // the slot says whether rumble reaches a motor: FF_RUMBLE on a node opened for writing
    ev::DeviceDescriptor read_only = make_steam_deck_desc();
    read_only.product = 0x1234;
    JAGE_CHECK(session.connect(3, read_only, false, log.sink()));
    JAGE_CHECK(log.connects.size() == 3 && log.connects[0].info.rumble && !log.connects[1].info.rumble && !log.connects[2].info.rumble);

    const ev::RumbleCommand r0 = session.set_rumble(0, 0.5f, 1.0f, log.sink());
    const ev::RumbleCommand r1 = session.set_rumble(1, 1.0f, 1.0f, log.sink());
    JAGE_CHECK(r0.supported && r0.play && log.rumbles.size() == 1 && log.rumbles[0].node_id == 1);
    JAGE_CHECK(!r1.supported && log.rumbles.size() == 1);
}

JAGE_TEST(linux_gamepad, steady_state_poll_allocates_zero_heap_bytes) {
    ev::EvdevSession session;
    SessionLog log;
    log.record_events = false;
    JAGE_CHECK(session.connect(1, make_steam_deck_desc(), true, log.sink()));
    JAGE_CHECK(session.connect(2, make_generic_hid_pad_desc(), false, log.sink()));

    const ev::RawEvent deck_events[] = {
        {ev::kEvAbs, ev::kAbsX, 16384},
        {ev::kEvKey, ev::kBtnSouth, 1},
        {ev::kEvSyn, ev::kSynReport, 0},
    };
    const ev::RawEvent generic_events[] = {
        {ev::kEvAbs, ev::kAbsZ, 200},
        {ev::kEvKey, ev::kBtnThumb2, 1},
        {ev::kEvSyn, ev::kSynReport, 0},
    };
    if (p::alloc_hook::counts()) {
        p::alloc_hook::thread_count = 0;
        p::alloc_hook::thread_watch = true;
    }
    constexpr int kPolls = 100000;
    bool all_ok = true;
    const std::int64_t t0 = p::monotonic_ns();
    const std::int64_t c0 = p::thread_cpu_ns();
    for (int i = 0; i < kPolls; ++i) {
        all_ok &= session.apply_events(1, deck_events, log.sink());
        all_ok &= session.apply_events(2, generic_events, log.sink());
    }
    const std::int64_t c1 = p::thread_cpu_ns();
    const std::int64_t t1 = p::monotonic_ns();
    std::uint64_t allocs = 0;
    if (p::alloc_hook::counts()) {
        p::alloc_hook::thread_watch = false;
        allocs = p::alloc_hook::thread_count;
    }
    const double wall_ns_per_poll = static_cast<double>(t1 - t0) / static_cast<double>(kPolls);
    const double cpu_ns_per_poll = static_cast<double>(c1 - c0) / static_cast<double>(kPolls);
    const double load1 = jage::core::load_average_1min_at_hand();
    std::printf("    evdev_poll_cost: %.1f ns/poll wall (%.1f ns/poll cpu, load1 %.2f) over %d polls (2 pads, 6 events/poll, %llu allocs)\n",
                wall_ns_per_poll, cpu_ns_per_poll, load1, kPolls, static_cast<unsigned long long>(allocs));
    JAGE_CHECK(all_ok);
    JAGE_CHECK(allocs == 0);
}

JAGE_TEST(linux_gamepad, utf8_name_sanitisation_and_full_standby_eviction) {
    // Interior invalid UTF-8 bytes (Latin-1 0xAE, lone 0xE9, overlong 0xC0 0xAF, surrogate 0xED 0xA0 0x80) are dropped cleanly with no embedded NUL.
    ev::DeviceDescriptor bad = make_steam_deck_desc();
    std::memset(bad.name, 0, sizeof(bad.name));
    const char raw_bad[] = "Pad\xAE Caf\xE9 \xC0\xAF\xED\xA0\x80 OK";
    std::memcpy(bad.name, raw_bad, sizeof(raw_bad));
    const p::GamepadInfo info_bad = ev::make_gamepad_info(bad);
    JAGE_CHECK(jage::core::valid_utf8(info_bad.name));
    JAGE_CHECK(std::strcmp(info_bad.name, "Pad Caf  OK") == 0);

    // Valid UTF-8 multi-byte code points survive and truncate on a code-point boundary at byte 47.
    ev::DeviceDescriptor multi = make_steam_deck_desc();
    std::memset(multi.name, 0, sizeof(multi.name));
    for (int i = 0; i < 46; ++i) multi.name[i] = 'a';
    multi.name[46] = '\xC3';
    multi.name[47] = '\0';
    const p::GamepadInfo info_trim = ev::make_gamepad_info(multi);
    JAGE_CHECK(jage::core::valid_utf8(info_trim.name));
    JAGE_CHECK(std::strlen(info_trim.name) == 46);

    ev::DeviceDescriptor accent = make_steam_deck_desc();
    std::memset(accent.name, 0, sizeof(accent.name));
    const char raw_ok[] = "Caf\xC3\xA9 \xE2\x84\xA2 \xF0\x9F\x8E\xAE";
    std::memcpy(accent.name, raw_ok, sizeof(raw_ok));
    const p::GamepadInfo info_ok = ev::make_gamepad_info(accent);
    JAGE_CHECK(jage::core::valid_utf8(info_ok.name));
    JAGE_CHECK(std::strcmp(info_ok.name, raw_ok) == 0);

    // Direct copy_utf8_name over >47 bytes stops cleanly before a split multi-byte sequence at byte 47.
    char long_buf[48] = {};
    const std::string long_src = std::string(46, 'x') + "\xC3\xA9" + "tail";
    ev::copy_utf8_name(long_src, long_buf);
    JAGE_CHECK(jage::core::valid_utf8(long_buf));
    JAGE_CHECK(std::strlen(long_buf) == 46 && long_buf[46] == '\0' && long_buf[47] == '\0');

    // Direct copy_utf8_name stops at an embedded NUL inside a fixed-size EVIOCGNAME buffer.
    char nul_buf[48];
    std::memset(nul_buf, 'Z', sizeof(nul_buf));
    ev::copy_utf8_name(std::string_view("Pad\xC3\0Trailing", 13), nul_buf);
    JAGE_CHECK(jage::core::valid_utf8(nul_buf));
    JAGE_CHECK(std::strcmp(nul_buf, "Pad") == 0 && nul_buf[3] == '\0' && nul_buf[47] == '\0');

    // Full standby table (8 occupied): displacing an active Steam Deck pad evicts the oldest standby entry so the active pad is preserved and restored.
    ev::EvdevSession session;
    SessionLog log;
    const ev::DeviceDescriptor deck = make_steam_deck_desc();
    JAGE_CHECK(session.connect(100, deck, true, log.sink()));
    JAGE_CHECK(session.active_count() == 1 && session.standby_count() == 0);

    ev::DeviceDescriptor grabbed = make_generic_hid_pad_desc();
    grabbed.grabbed_by_other = true;
    for (std::uint32_t i = 0; i < p::kMaxGamepads; ++i) {
        JAGE_CHECK(session.connect(200 + i, grabbed, false, log.sink()));
    }
    JAGE_CHECK(session.standby_count() == p::kMaxGamepads);
    JAGE_CHECK(session.tracks_node(200) && session.tracks_node(207));

    JAGE_CHECK(session.connect(300, make_steam_input_virtual_desc(), true, log.sink()));
    JAGE_CHECK(session.active_count() == 1 && session.slot_of(300) == 0);
    JAGE_CHECK(session.standby_count() == p::kMaxGamepads);
    JAGE_CHECK(!session.tracks_node(200));
    JAGE_CHECK(session.tracks_node(100) && session.tracks_node(201));

    // When Steam Input disconnects, grabbed standby pads stay in standby while the preserved Steam Deck pad returns to active slot 0.
    ev::EvdevSession::Sink grabbed_sink = log.sink();
    grabbed_sink.is_grabbed = [](std::uint32_t node_id, void*) noexcept { return node_id >= 200u && node_id < 200u + p::kMaxGamepads; };
    JAGE_CHECK(session.disconnect(300, grabbed_sink));
    JAGE_CHECK(session.slot_of(100) == 0 && session.active_count() == 1);
    JAGE_CHECK(session.standby_count() == p::kMaxGamepads - 1);

    // Vacating standby[0] compacts standby in age order: refilling with 208 and displacing active 100 and 101 evicts oldest (201, 202), never 208 or 100.
    {
        ev::EvdevSession s2;
        SessionLog log2;
        JAGE_CHECK(s2.connect(100, deck, true, log2.sink()));
        JAGE_CHECK(s2.connect(101, make_generic_hid_pad_desc(), false, log2.sink()));
        for (std::uint32_t i = 0; i < p::kMaxGamepads; ++i) {
            JAGE_CHECK(s2.connect(200 + i, grabbed, false, log2.sink()));
        }
        JAGE_CHECK(s2.disconnect(200, log2.sink()));
        JAGE_CHECK(s2.connect(208, grabbed, false, log2.sink()));
        ev::EvdevSession::Sink s2_sink = log2.sink();
        s2_sink.is_grabbed = [](std::uint32_t node_id, void*) noexcept { return node_id == 101u || node_id >= 200u; };
        JAGE_CHECK(s2.connect(300, make_steam_input_virtual_desc(), true, s2_sink));
        JAGE_CHECK(!s2.tracks_node(201) && !s2.tracks_node(202));
        JAGE_CHECK(s2.tracks_node(203) && s2.tracks_node(208) && s2.tracks_node(100) && s2.tracks_node(101));
        JAGE_CHECK(s2.disconnect(300, s2_sink));
        JAGE_CHECK(s2.slot_of(100) == 0 && s2.active_count() == 1 && s2.standby_count() == p::kMaxGamepads - 1);
    }

    // Vacating standby[0] without refilling before displacing two active pads (100, 101) evicts 201 and keeps 100 and 101.
    {
        ev::EvdevSession s3;
        SessionLog log3;
        JAGE_CHECK(s3.connect(100, deck, true, log3.sink()));
        JAGE_CHECK(s3.connect(101, make_generic_hid_pad_desc(), false, log3.sink()));
        for (std::uint32_t i = 0; i < p::kMaxGamepads; ++i) {
            JAGE_CHECK(s3.connect(200 + i, grabbed, false, log3.sink()));
        }
        JAGE_CHECK(s3.disconnect(200, log3.sink()));
        ev::EvdevSession::Sink s3_sink = log3.sink();
        s3_sink.is_grabbed = [](std::uint32_t node_id, void*) noexcept { return node_id == 101u || node_id >= 200u; };
        JAGE_CHECK(s3.connect(300, make_steam_input_virtual_desc(), true, s3_sink));
        JAGE_CHECK(!s3.tracks_node(201));
        JAGE_CHECK(s3.tracks_node(202) && s3.tracks_node(207) && s3.tracks_node(100) && s3.tracks_node(101));
        JAGE_CHECK(s3.disconnect(300, s3_sink));
        JAGE_CHECK(s3.slot_of(100) == 0 && s3.active_count() == 1);
    }
}

JAGE_TEST(linux_gamepad, parse_event_node_id_and_poll_batch_and_standby_reprobe) {
    // Event node name parser accepts canonical event<N> names and rejects malformed, leading-zero, and overflowing names.
    std::uint32_t id = 999u;
    JAGE_CHECK(ev::parse_event_node_id("event0", id) && id == 0u);
    JAGE_CHECK(ev::parse_event_node_id("event12", id) && id == 12u);
    JAGE_CHECK(ev::parse_event_node_id("event999999", id) && id == 999999u);

    id = 777u;
    const std::string_view bad_names[] = {
        "", "event", "mouse0", "js0", "event-1", "event+1", "event0a", "event 0",
        "event00", "event01", "event1000000",
    };
    for (const std::string_view bad : bad_names) {
        JAGE_CHECK(!ev::parse_event_node_id(bad, id));
        JAGE_CHECK(id == 777u);
    }
    const std::string_view embedded_nul("event0\0x", 8);
    JAGE_CHECK(!ev::parse_event_node_id(embedded_nul, id) && id == 777u);

    // Same-poll connect + disconnect clears info_dirty and leaves no GamepadInfo on the disconnected slot in input_core.
    {
        std::vector<p::Event> events;
        p::pin_device_class(p::DeviceClass::None);
        p::reset_injected_input();
        (void)p::poll_events(events);

        ev::EvdevSession session;
        ev::EvdevPollBatch batch;
        const ev::EvdevSession::Sink sink = batch.make_sink();
        JAGE_CHECK(session.connect(10, make_steam_deck_desc(), true, sink));
        JAGE_CHECK(batch.info_dirty[0] && batch.needs_resync[0]);
        JAGE_CHECK(session.disconnect(10, sink));
        JAGE_CHECK(!batch.info_dirty[0] && batch.info[0].source == p::GamepadInfoSource::None);
        JAGE_CHECK(!batch.needs_resync[0] && batch.state_dirty[0] && !batch.state[0].connected);
        JAGE_CHECK(batch.event_count == 2 && batch.events[0].type == p::EventType::GamepadConnected &&
                   batch.events[1].type == p::EventType::GamepadDisconnected);

        batch.flush();
        (void)p::poll_events(events);
        const p::GamepadInfo after = p::gamepad_info(0);
        JAGE_CHECK(after.source == p::GamepadInfoSource::None && after.device_class == p::DeviceClass::None && after.name[0] == '\0');

        // Separate polls: connect in poll 1, swap to another pad in poll 2, disconnect in poll 3.
        ev::EvdevPollBatch p1;
        JAGE_CHECK(session.connect(11, make_steam_deck_desc(), true, p1.make_sink()));
        p1.flush();
        (void)p::poll_events(events);
        JAGE_CHECK(p::gamepad_info(0).device_class == p::DeviceClass::Handheld);

        ev::EvdevPollBatch p2;
        const ev::EvdevSession::Sink s2 = p2.make_sink();
        JAGE_CHECK(session.disconnect(11, s2));
        JAGE_CHECK(session.connect(12, make_generic_hid_pad_desc(), false, s2));
        JAGE_CHECK(p2.info_dirty[0] && p2.info[0].device_class == p::DeviceClass::GamepadGeneric);
        p2.flush();
        (void)p::poll_events(events);
        JAGE_CHECK(p::gamepad_info(0).device_class == p::DeviceClass::GamepadGeneric);

        ev::EvdevPollBatch p3;
        JAGE_CHECK(session.disconnect(12, p3.make_sink()));
        p3.flush();
        (void)p::poll_events(events);
        JAGE_CHECK(p::gamepad_info(0).source == p::GamepadInfoSource::None);
    }

    // Standby grab re-probe promotes a standby pad once Steam releases EVIOCGRAB after destroying 0x11FF.
    {
        struct GrabProbe {
            ev::EvdevPollBatch batch;
            bool deck_grabbed = true;
            int probe_calls = 0;

            ev::EvdevSession::Sink sink() noexcept {
                ev::EvdevSession::Sink s;
                s.user = this;
                s.on_connect = [](std::uint32_t slot, const p::GamepadInfo& gi, void* u) noexcept {
                    static_cast<GrabProbe*>(u)->batch.on_connect(slot, gi);
                };
                s.on_state = [](std::uint32_t slot, const p::GamepadState& gs, void* u) noexcept {
                    static_cast<GrabProbe*>(u)->batch.on_state(slot, gs);
                };
                s.on_disconnect = [](std::uint32_t slot, void* u) noexcept {
                    static_cast<GrabProbe*>(u)->batch.on_disconnect(slot);
                };
                s.is_grabbed = [](std::uint32_t, void* u) noexcept {
                    auto* self = static_cast<GrabProbe*>(u);
                    ++self->probe_calls;
                    return self->deck_grabbed;
                };
                return s;
            }
        };

        ev::EvdevSession session;
        GrabProbe gp;
        JAGE_CHECK(session.connect(1, make_steam_deck_desc(), true, gp.sink()));
        JAGE_CHECK(session.connect(2, make_steam_input_virtual_desc(), true, gp.sink()));
        JAGE_CHECK(session.active_count() == 1 && session.standby_count() == 1 && session.has_active_steam_input());

        // While Steam Input is active, reprobe_standby does nothing and makes zero grab probes.
        gp.probe_calls = 0;
        JAGE_CHECK(!session.reprobe_standby(gp.sink()));
        JAGE_CHECK(gp.probe_calls == 0);

        // Steam destroys 0x11FF before closing its EVIOCGRAB fd on node 1.
        JAGE_CHECK(session.disconnect(2, gp.sink()));
        JAGE_CHECK(session.active_count() == 0 && session.standby_count() == 1 && !session.has_active_steam_input());

        // Still grabbed: reprobe_standby probes once and keeps node 1 in standby.
        gp.probe_calls = 0;
        gp.batch = ev::EvdevPollBatch{};
        JAGE_CHECK(!session.reprobe_standby(gp.sink()));
        JAGE_CHECK(gp.probe_calls == 1 && session.active_count() == 0 && session.standby_count() == 1);

        // Grab released: reprobe_standby promotes node 1 to slot 0 and requests resync.
        gp.deck_grabbed = false;
        gp.probe_calls = 0;
        gp.batch = ev::EvdevPollBatch{};
        JAGE_CHECK(session.reprobe_standby(gp.sink()));
        JAGE_CHECK(gp.probe_calls == 1 && session.active_count() == 1 && session.standby_count() == 0);
        JAGE_CHECK(session.slot_of(1) == 0 && gp.batch.needs_resync[0] && gp.batch.info_dirty[0]);
        JAGE_CHECK(gp.batch.info[0].device_class == p::DeviceClass::Handheld);
    }

    // Session shutdown emits GamepadDisconnected for every occupied active slot without promoting standby, even after lazy init with no intervening poll.
    {
        std::vector<p::Event> events;
        p::pin_device_class(p::DeviceClass::None);
        p::reset_injected_input();
        (void)p::poll_events(events);

        ev::EvdevSession session;
        ev::EvdevPollBatch init_batch;
        const ev::EvdevSession::Sink init_sink = init_batch.make_sink();
        JAGE_CHECK(session.connect(10, make_steam_input_virtual_desc(), true, init_sink));
        JAGE_CHECK(session.connect(11, make_generic_hid_pad_desc(), false, init_sink));
        JAGE_CHECK(session.connect(12, make_steam_deck_desc(), true, init_sink));
        JAGE_CHECK(session.active_count() == 2 && session.standby_count() == 1);
        init_batch.flush();

        // Shut down immediately before any poll_events(): active slots 0 and 1 emit GamepadDisconnected, standby pad 12 is not promoted.
        ev::EvdevPollBatch shut_batch;
        session.shutdown(shut_batch.make_sink());
        JAGE_CHECK(session.active_count() == 0 && session.standby_count() == 0);
        JAGE_CHECK(shut_batch.event_count == 2);
        JAGE_CHECK(shut_batch.events[0].type == p::EventType::GamepadDisconnected && shut_batch.events[0].gamepad == 0);
        JAGE_CHECK(shut_batch.events[1].type == p::EventType::GamepadDisconnected && shut_batch.events[1].gamepad == 1);
        shut_batch.flush();

        (void)p::poll_events(events);
        int disc_0 = 0, disc_1 = 0;
        for (const p::Event& ev : events) {
            if (ev.type == p::EventType::GamepadDisconnected && ev.gamepad == 0) ++disc_0;
            if (ev.type == p::EventType::GamepadDisconnected && ev.gamepad == 1) ++disc_1;
        }
        JAGE_CHECK(disc_0 == 1 && disc_1 == 1);
        JAGE_CHECK(!p::gamepad(0).connected && !p::gamepad(1).connected);
        JAGE_CHECK(p::gamepad_info(0).source == p::GamepadInfoSource::None &&
                   p::gamepad_info(1).source == p::GamepadInfoSource::None);

        // Active session with intervening poll_events() also emits clean GamepadDisconnected on shutdown.
        ev::EvdevPollBatch b2;
        JAGE_CHECK(session.connect(20, make_steam_deck_desc(), true, b2.make_sink()));
        b2.flush();
        (void)p::poll_events(events);
        JAGE_CHECK(p::gamepad(0).connected && p::gamepad_info(0).device_class == p::DeviceClass::Handheld);

        ev::EvdevPollBatch b3;
        session.shutdown(b3.make_sink());
        b3.flush();
        (void)p::poll_events(events);
        int disc_after = 0;
        for (const p::Event& ev : events) {
            if (ev.type == p::EventType::GamepadDisconnected && ev.gamepad == 0) ++disc_after;
        }
        JAGE_CHECK(disc_after == 1 && !p::gamepad(0).connected && p::gamepad_info(0).source == p::GamepadInfoSource::None);
    }

    // Pad connected in lazy init and unplugged in a poll batch before the first poll_events() clears stale info_updates.
    {
        std::vector<p::Event> events;
        p::pin_device_class(p::DeviceClass::None);
        p::reset_injected_input();
        (void)p::poll_events(events);

        ev::EvdevSession session;
        ev::EvdevPollBatch init_batch;
        JAGE_CHECK(session.connect(30, make_steam_deck_desc(), true, init_batch.make_sink()));
        init_batch.flush();

        ev::EvdevPollBatch poll_batch;
        JAGE_CHECK(session.disconnect(30, poll_batch.make_sink()));
        poll_batch.flush();

        (void)p::poll_events(events);
        JAGE_CHECK(!p::gamepad(0).connected);
        JAGE_CHECK(p::gamepad_info(0).source == p::GamepadInfoSource::None);
        JAGE_CHECK(p::gamepad_info(0).device_class == p::DeviceClass::None);
    }
}

JAGE_TEST(linux_gamepad, a_hat_counted_from_zero_to_two_is_a_dpad) {
    ev::DeviceDescriptor d = make_generic_hid_pad_desc();
    d.abs_hat0x = {0, 2, 1, true};
    d.abs_hat0y = {0, 2, 1, true};
    ev::PadTranslator t;
    t.configure(d);
    const auto held = [&](p::GamepadButton b) { return t.state.buttons[static_cast<int>(b)]; };
    JAGE_CHECK(!held(p::GamepadButton::DpadLeft) && !held(p::GamepadButton::DpadRight) && !held(p::GamepadButton::DpadUp) && !held(p::GamepadButton::DpadDown));
    const ev::RawEvent left_down[] = {{ev::kEvAbs, ev::kAbsHat0X, 0}, {ev::kEvAbs, ev::kAbsHat0Y, 2}, {ev::kEvSyn, ev::kSynReport, 0}};
    JAGE_CHECK(t.apply_events(left_down) && held(p::GamepadButton::DpadLeft) && held(p::GamepadButton::DpadDown) && !held(p::GamepadButton::DpadRight));
    const ev::RawEvent right_up[] = {{ev::kEvAbs, ev::kAbsHat0X, 2}, {ev::kEvAbs, ev::kAbsHat0Y, 0}, {ev::kEvSyn, ev::kSynReport, 0}};
    JAGE_CHECK(t.apply_events(right_up) && held(p::GamepadButton::DpadRight) && held(p::GamepadButton::DpadUp) && !held(p::GamepadButton::DpadLeft));
    const ev::RawEvent rest[] = {{ev::kEvAbs, ev::kAbsHat0X, 1}, {ev::kEvAbs, ev::kAbsHat0Y, 1}, {ev::kEvSyn, ev::kSynReport, 0}};
    JAGE_CHECK(t.apply_events(rest) && !held(p::GamepadButton::DpadRight) && !held(p::GamepadButton::DpadUp));
    // a hat of another count of steps is a surface, not a D-pad
    d.abs_hat0x = {0, 3, 0, true};
    t.configure(d);
    JAGE_CHECK(!t.apply_events(std::span<const ev::RawEvent>(left_down, 1)) && !held(p::GamepadButton::DpadLeft));
}

JAGE_TEST(linux_gamepad, a_pad_of_neither_button_bank_reads_through_a_projects_row) {
    namespace cm = jage::platform::controller_map;
    constexpr std::uint16_t kBtn0 = 0x100, kBtn1 = 0x101, kHappy1 = 0x2C0, kAbsThrottle = 0x06;
    ev::DeviceDescriptor d;
    d.bus = 0x03;
    d.vendor = 0x1234;
    d.product = 0x0BAD;
    ev::set_name(d, "Arcade panel");
    d.has_ev_key = d.has_ev_abs = true;
    d.abs_x = {0, 254, 127, true};
    d.abs_y = {0, 254, 127, true};
    d.abs_hat0x = {0, 2, 1, true};
    // the raw order: the codes from BTN_JOYSTICK up first, then those below it; the axes ascending without the hats
    const std::uint16_t present[] = {kBtn0, kBtn1, kHappy1};
    ev::collect_raw_buttons(d, [](std::uint16_t code, void* user) {
        const auto* codes = static_cast<const std::uint16_t*>(user);
        return code == codes[0] || code == codes[1] || code == codes[2];
    }, const_cast<std::uint16_t*>(present));
    JAGE_CHECK(d.raw_button_count == 3 && d.raw_buttons[0] == kHappy1 && d.raw_buttons[1] == kBtn0 && d.raw_buttons[2] == kBtn1);
    JAGE_CHECK(ev::add_raw_hat(d, ev::kAbsHat0X, d.abs_hat0x, d.abs_hat0y));
    JAGE_CHECK(ev::add_raw_axis(d, ev::kAbsX, d.abs_x) && ev::add_raw_axis(d, ev::kAbsY, d.abs_y) && ev::add_raw_axis(d, kAbsThrottle, {0, 254, 0, true}));

    ev::EvdevSession session;
    SessionLog log;
    JAGE_CHECK(!ev::is_gamepad_device(d) && !session.connect(1, d, false, log.sink()));
    std::string issue;
    JAGE_CHECK(cm::set_project_rows("linux 1234:0bad a:b1,b:b0,leftx:a0,lefty:a1,lefttrigger:a2,dpleft:h0.8,dpright:h0.2\n", issue) == 1 && issue.empty());
    JAGE_CHECK(ev::is_gamepad_device(d) && session.connect(1, d, false, log.sink()) && session.active[0].translator.mapped);
    const p::GamepadState& s = log.last_state[0];
    const int a = static_cast<int>(p::GamepadButton::A), b = static_cast<int>(p::GamepadButton::B);
    const int lx = static_cast<int>(p::GamepadAxis::LeftX), ly = static_cast<int>(p::GamepadAxis::LeftY), lt = static_cast<int>(p::GamepadAxis::LeftTrigger);
    // connected at rest: the throttle's low end is the trigger's rest
    JAGE_CHECK(s.connected && s.axes[lx] == 0.0f && s.axes[ly] == 0.0f && s.axes[lt] == 0.0f && !s.buttons[a]);
    const ev::RawEvent evs[] = {
        {ev::kEvKey, kBtn0, 1}, {ev::kEvAbs, ev::kAbsX, 254}, {ev::kEvAbs, ev::kAbsY, 254}, {ev::kEvAbs, kAbsThrottle, 254},
        {ev::kEvAbs, ev::kAbsHat0X, 2}, {ev::kEvKey, ev::kBtnSouth, 1}, {ev::kEvSyn, ev::kSynReport, 0},
    };
    JAGE_CHECK(session.apply_events(1, evs, log.sink()));
    JAGE_CHECK(s.buttons[a] && !s.buttons[b] && s.axes[lx] == 1.0f && s.axes[ly] == -1.0f && s.axes[lt] == 1.0f &&
               s.buttons[static_cast<int>(p::GamepadButton::DpadRight)] && !s.buttons[static_cast<int>(p::GamepadButton::DpadLeft)]);
    // after lost events the device's own codes are asked again: what is not held is released
    const std::pair<std::uint16_t, bool> keys[] = {{kBtn0, false}, {kHappy1, true}};
    const std::pair<std::uint16_t, std::int32_t> axes[] = {{ev::kAbsX, 0}, {ev::kAbsY, 127}, {kAbsThrottle, 127}, {ev::kAbsHat0X, 1}};
    JAGE_CHECK(session.apply_resync(1, keys, axes, log.sink()));
    JAGE_CHECK(!s.buttons[a] && s.buttons[b] && s.axes[lx] == -1.0f && s.axes[ly] == 0.0f && s.axes[lt] == 0.5f && !s.buttons[static_cast<int>(p::GamepadButton::DpadRight)]);
    // the row goes: the device is no pad any more and its slot ends
    JAGE_CHECK(cm::set_project_rows({}, issue) == 0);
    session.remap(log.sink());
    JAGE_CHECK(session.active_count() == 0 && log.disconnects.size() == 1 && log.disconnects[0] == 0 && !log.last_state[0].connected);
}

JAGE_TEST(linux_gamepad, the_database_reads_a_joystick_bank_pad_and_the_tested_pads_keep_their_own_reading) {
    namespace cm = jage::platform::controller_map;
    if (cm::database().empty()) return;
    constexpr std::uint16_t kBtnTrigger = 0x120;
    const auto with_raw_order = [](ev::DeviceDescriptor d) {
        // twelve buttons from BTN_TRIGGER and the axes X, Y, Z, RZ, as the kernel lists such a pad
        ev::collect_raw_buttons(d, [](std::uint16_t code, void*) { return code >= 0x120 && code < 0x12C; }, nullptr);
        (void)ev::add_raw_axis(d, ev::kAbsX, d.abs_x);
        (void)ev::add_raw_axis(d, ev::kAbsY, d.abs_y);
        (void)ev::add_raw_axis(d, ev::kAbsZ, d.abs_z);
        (void)ev::add_raw_axis(d, ev::kAbsRz, d.abs_rz);
        return d;
    };
    // 046d:c216 version 0x0111: the database's row reads its button 1 as the south button
    ev::DeviceDescriptor listed = make_generic_hid_pad_desc();
    listed.vendor = 0x046D;
    listed.product = 0xC216;
    listed.version = 0x0111;
    listed = with_raw_order(listed);
    const cm::DeviceId id = ev::device_id(listed);
    JAGE_CHECK(id.host == cm::Host::Linux && id.bus == 0x03 && id.version == 0x0111 && id.crc == cm::crc16(listed.name));
    ev::PadTranslator t;
    t.configure(listed);
    const auto held = [&](p::GamepadButton b) { return t.state.buttons[static_cast<int>(b)]; };
    const ev::RawEvent second[] = {{ev::kEvKey, static_cast<std::uint16_t>(kBtnTrigger + 1), 1}, {ev::kEvSyn, ev::kSynReport, 0}};
    JAGE_CHECK(t.mapped && t.apply_events(second) && held(p::GamepadButton::A) && !held(p::GamepadButton::B));
    // without its raw order a descriptor is read as before
    ev::DeviceDescriptor bare = listed;
    bare.raw_button_count = 0;
    t.configure(bare);
    JAGE_CHECK(!t.mapped);

    // 0079:0006 is a pad under test: the database's row of it does not replace the reading the tests pin
    const ev::DeviceDescriptor tested = with_raw_order(make_generic_hid_pad_desc());
    cm::Mapping unused;
    JAGE_CHECK(cm::find(ev::device_id(tested), unused) == cm::Found::Database && !ev::mapping_row(tested, unused));
    // a pasted row that names another version of a pad of the kernel's gamepad layout leaves it alone; one that names it wholly is taken
    ev::DeviceDescriptor deck = make_steam_deck_desc();
    deck.version = 0x0111;
    deck = with_raw_order(deck);
    std::string issue;
    JAGE_CHECK(cm::set_project_rows("03000000de2800000512000010010000,Deck,a:b5,platform:Linux,\n", issue) == 1 && !ev::mapping_row(deck, unused));
    JAGE_CHECK(cm::set_project_rows("03000000de2800000512000011010000,Deck,a:b5,platform:Linux,\n", issue) == 1 && ev::mapping_row(deck, unused) && unused.buttons[0].index == 5);
    JAGE_CHECK(cm::set_project_rows("linux 0079:0006 a:b3\n", issue) == 1 && ev::mapping_row(tested, unused) && unused.buttons[0].index == 3);
    JAGE_CHECK(cm::set_project_rows({}, issue) == 0 && !ev::mapping_row(deck, unused) && !ev::mapping_row(tested, unused));

    // a pad with the kernel's gamepad codes that the tests pin no reading of goes through its row: 054c:05c4 version 0x0111 numbers its
    // buttons from BTN_SOUTH in the order of its report, and the row reads the second of them as the south button
    ev::DeviceDescriptor numbered = make_steam_deck_desc();
    numbered.vendor = 0x054C;
    numbered.product = 0x05C4;
    numbered.version = 0x0111;
    ev::collect_raw_buttons(numbered, [](std::uint16_t code, void*) { return code >= 0x130 && code < 0x13E; }, nullptr);
    (void)ev::add_raw_axis(numbered, ev::kAbsX, numbered.abs_x);
    (void)ev::add_raw_axis(numbered, ev::kAbsY, numbered.abs_y);
    JAGE_CHECK(numbered.has_btn_south && ev::mapping_row(numbered, unused) && unused.buttons[0].index == 1);
    t.configure(numbered);
    const ev::RawEvent east[] = {{ev::kEvKey, 0x131, 1}, {ev::kEvSyn, ev::kSynReport, 0}};
    JAGE_CHECK(t.mapped && t.apply_events(east) && held(p::GamepadButton::A) && !held(p::GamepadButton::B));
    // one no row names keeps the kernel's layout
    numbered.vendor = 0x1234;
    t.configure(numbered);
    JAGE_CHECK(!t.mapped && t.apply_events(east) && held(p::GamepadButton::B) && !held(p::GamepadButton::A));
}

JAGE_TEST(linux_gamepad, a_rows_hat_is_the_first_digital_hat_pair_and_an_analog_pair_counts_as_axes) {
    namespace cm = jage::platform::controller_map;
    const ev::AbsRange none, unit{-1, 1, 0, true}, wide{-127, 127, 0, true}, pressure{0, 255, 0, true, true};
    // a pair from -1 to 1, or one the kernel names no fuzz, flat or resolution for, is digital; one with such a value is two axes
    JAGE_CHECK(ev::hat_pair_is_digital(unit, unit) && ev::hat_pair_is_digital(unit, none) && ev::hat_pair_is_digital(wide, wide) &&
               !ev::hat_pair_is_digital(pressure, pressure) && !ev::hat_pair_is_digital(none, none));
    ev::AbsRange unit_with_flat = unit;
    unit_with_flat.analog = true;
    JAGE_CHECK(ev::hat_pair_is_digital(unit_with_flat, unit_with_flat));
    ev::DeviceDescriptor d;
    d.bus = 0x03;
    d.vendor = 0x1234;
    d.product = 0x0BAE;
    d.has_ev_key = d.has_ev_abs = true;
    d.abs_x = d.abs_y = {0, 254, 127, true};
    ev::collect_raw_buttons(d, [](std::uint16_t code, void*) { return code == 0x120 || code == 0x2FF; }, nullptr);
    // KEY_MAX itself is no button, and the second pair is the row's hat when the first is analog
    JAGE_CHECK(d.raw_button_count == 1 && !ev::add_raw_hat(d, ev::kAbsHat0X, pressure, pressure) && !d.has_raw_hat);
    JAGE_CHECK(ev::add_raw_hat(d, 0x12, wide, wide) && d.has_raw_hat && d.raw_hat_code == 0x12 && ev::add_raw_hat(d, ev::kAbsHat2X, unit, unit) && d.raw_hat_code == 0x12);
    (void)ev::add_raw_axis(d, ev::kAbsX, d.abs_x);
    (void)ev::add_raw_axis(d, ev::kAbsY, d.abs_y);
    (void)ev::add_raw_axis(d, ev::kAbsHat0X, pressure);
    (void)ev::add_raw_axis(d, ev::kAbsHat0Y, pressure);
    std::string issue;
    JAGE_CHECK(cm::set_project_rows("linux 1234:0bae a:b0,leftx:a0,lefty:a1,lefttrigger:a2,righttrigger:a3,dpleft:h0.8,dpright:h0.2,dpup:h0.1,dpdown:h0.4\n", issue) == 1);
    ev::PadTranslator t;
    t.configure(d);
    const auto held = [&](p::GamepadButton b) { return t.state.buttons[static_cast<int>(b)]; };
    const auto axis = [&](p::GamepadAxis a) { return t.state.axes[static_cast<int>(a)]; };
    JAGE_CHECK(t.mapped && axis(p::GamepadAxis::LeftTrigger) == 0.0f);
    // a wide digital hat is pressed past a third of its travel
    const ev::RawEvent some[] = {{ev::kEvAbs, 0x12, -40}, {ev::kEvAbs, 0x13, 43}, {ev::kEvAbs, ev::kAbsHat0X, 255}, {ev::kEvSyn, ev::kSynReport, 0}};
    JAGE_CHECK(t.apply_events(some) && !held(p::GamepadButton::DpadLeft) && held(p::GamepadButton::DpadDown) && axis(p::GamepadAxis::LeftTrigger) == 1.0f);
    const ev::RawEvent more[] = {{ev::kEvAbs, 0x12, -127}, {ev::kEvAbs, 0x13, 0}, {ev::kEvSyn, ev::kSynReport, 0}};
    JAGE_CHECK(t.apply_events(more) && held(p::GamepadButton::DpadLeft) && !held(p::GamepadButton::DpadDown));
    JAGE_CHECK(cm::set_project_rows({}, issue) == 0);

    // two ids the rows name by another version than the kernel gives
    ev::DeviceDescriptor elite;
    elite.bus = 0x05;
    elite.vendor = 0x045E;
    elite.product = 0x0B05;
    elite.version = 0x0903;
    JAGE_CHECK(ev::device_id(elite).version == 0x0903);
    ev::collect_raw_buttons(elite, [](std::uint16_t code, void*) { return code == 0x130 || code == 0x2C0; }, nullptr);
    JAGE_CHECK(ev::device_id(elite).version == 0x0902);
    ev::DeviceDescriptor other;
    other.vendor = 0x3250;
    other.product = 0x1002;
    other.version = 0x0111;
    JAGE_CHECK(ev::device_id(other).version == 0);

    // a row with a check sum is for the kernel's whole name, which is longer than the 47 bytes kept for people
    ev::DeviceDescriptor summed = make_generic_hid_pad_desc();
    summed.bus = 0x03;
    summed.vendor = 0x1234;
    summed.product = 0x0BAF;
    summed.version = 0x0111;
    ev::collect_raw_buttons(summed, [](std::uint16_t code, void*) { return code >= 0x120 && code < 0x12C; }, nullptr);
    (void)ev::add_raw_axis(summed, ev::kAbsX, summed.abs_x);
    (void)ev::add_raw_axis(summed, ev::kAbsY, summed.abs_y);
    constexpr std::string_view kLongName = "Arcade Works Sixteen Button Fight Stick Professional";
    ev::set_name(summed, kLongName);
    JAGE_CHECK(std::strlen(summed.name) == 47 && ev::device_id(summed).crc == 0xC77C && cm::crc16(summed.name) == 0x28B1);
    cm::Mapping row;
    JAGE_CHECK(cm::set_project_rows("03007cc734120000af0b000011010000,Fight Stick,a:b1,platform:Linux,\n", issue) == 1 && issue.empty());
    JAGE_CHECK(ev::mapping_row(summed, row) && row.buttons[0].index == 1);
    ev::set_name(summed, kLongName.substr(0, 47));
    JAGE_CHECK(ev::device_id(summed).crc == 0x28B1 && !ev::mapping_row(summed, row));
    // a name read into a buffer ends at its first zero byte
    ev::set_name(summed, std::string_view("Pad\0rest", 8));
    JAGE_CHECK(ev::device_id(summed).crc == cm::crc16("Pad") && std::strcmp(summed.name, "Pad") == 0);
    JAGE_CHECK(cm::set_project_rows({}, issue) == 0);
}

#if defined(JAGE_TEST_LINUX_EVDEV)

#include <fcntl.h>
#include <linux/input.h>
#include <unistd.h>

#include <cerrno>

#include "linux_gamepads_internal.hpp"

namespace {

int refuse_upload(int, void*) noexcept {
    errno = EPERM;
    return -1;
}

}  // namespace

JAGE_TEST(linux_gamepad, a_refused_effect_upload_says_rumble_false_and_logs_once) {
    int refusals = 0;
    const auto count = [](const jage::core::Diagnostic& d, void* user) {
        if (d.message.find("FF_RUMBLE unsupported") != std::string_view::npos) ++(*static_cast<int*>(user));
    };
    std::vector<p::Event> events;
    p::reset_injected_input();
    (void)p::poll_events(events);
    int ends[2] = {-1, -1};
    JAGE_CHECK(::pipe2(ends, O_NONBLOCK | O_CLOEXEC) == 0);
    ev::DeviceDescriptor deck = make_steam_deck_desc();
    JAGE_CHECK(p::linux_testing::adopt(40, ends[0], deck));
    (void)p::poll_events(events);
    std::uint32_t slot = p::kMaxGamepads;
    for (std::uint32_t i = 0; i < p::kMaxGamepads; ++i)
        if (p::gamepad(i).connected && p::gamepad_info(i).product == deck.product) slot = i;
    JAGE_CHECK(slot < p::kMaxGamepads && p::gamepad_info(slot).rumble);
    const std::uint64_t epoch = p::device_epoch();
    jage::core::set_diagnostic_sink(count, &refusals);
    p::linux_testing::answer_uploads(refuse_upload);
    p::linux_set_gamepad_rumble(slot, 1.0f, 1.0f);
    p::linux_set_gamepad_rumble(slot, 0.5f, 1.0f);
    (void)p::poll_events(events);
    p::linux_testing::answer_uploads(nullptr);
    jage::test::install_sink();
    // the slot says the motors are out of reach, once, and the input core counts the change
    JAGE_CHECK(slot < p::kMaxGamepads && !p::gamepad_info(slot).rumble && p::device_epoch() != epoch);
    JAGE_CHECK(refusals == 1);
    p::linux_testing::forget(40);
    (void)::close(ends[1]);
    p::reset_injected_input();
    (void)p::poll_events(events);
}

// The folder of the devices is opened past a signal as every other folder is.
JAGE_TEST(linux_gamepad, the_device_folder_is_opened_past_a_signal) {
    static int asked;
    asked = 0;
    p::linux_shutdown_gamepads();
    p::detail::set_interrupt_fault([](const char* call) { return std::string_view(call) == "opendir" && ++asked <= 2; });
    p::linux_init_gamepads();
    p::detail::set_interrupt_fault(nullptr);
    std::printf("    %d attempts\n", asked);
    JAGE_CHECK(asked == 3);
}

// A pad's buttons reach the game while its window has the focus, rest without it and are read again on its return; one unplugged is gone.
JAGE_TEST(x11, a_pad_plays_in_the_focused_window_only) {
    if (!jage::test::windows_allowed()) return;
    JAGE_CHECK(p::init());
    p::WindowDesc d;
    d.title = "jage x11 gamepad";
    d.width = 320;
    d.height = 200;
    const p::WindowId w = p::create_window(d);
    p::set_input_needs_focus(w, true);
    std::vector<p::Event> events;
    const auto pump = [&](auto until) {
        for (int round = 0; round < 150 && !until(); ++round) {
            p::wait_events(0.02);
            (void)p::poll_events(events);
        }
        return until();
    };
    JAGE_CHECK(pump([&] { return p::window_focused(w); }));
    int ends[2] = {-1, -1};
    JAGE_CHECK(::pipe2(ends, O_NONBLOCK | O_CLOEXEC) == 0);
    const ev::DeviceDescriptor deck = make_steam_deck_desc();
    JAGE_CHECK(p::linux_testing::adopt(41, ends[0], deck));
    std::uint32_t slot = p::kMaxGamepads;
    JAGE_CHECK(pump([&] {
        for (std::uint32_t i = 0; i < p::kMaxGamepads; ++i) if (p::gamepad(i).connected && p::gamepad_info(i).product == deck.product) slot = i;
        return slot < p::kMaxGamepads;
    }));
    if (slot < p::kMaxGamepads) {
        const auto press = [&](int value) {
            struct input_event e[2] = {};
            e[0].type = EV_KEY;
            e[0].code = BTN_SOUTH;
            e[0].value = value;
            e[1].type = EV_SYN;
            JAGE_CHECK(::write(ends[1], e, sizeof e) == static_cast<ssize_t>(sizeof e));
        };
        const auto south = [&] { return p::gamepad(slot).buttons[static_cast<int>(p::GamepadButton::A)]; };
        press(1);
        JAGE_CHECK(pump(south));
        p::show_window(w, false);
        JAGE_CHECK(pump([&] { return !p::window_focused(w); }) && !south() && p::gamepad(slot).connected);
        p::show_window(w, true);
        p::focus_window(w);
        JAGE_CHECK(pump([&] { return p::window_focused(w); }) && pump(south));
        p::linux_testing::forget(41);
        JAGE_CHECK(pump([&] { return !p::gamepad(slot).connected; }));
    }
    (void)::close(ends[1]);
    p::set_input_needs_focus(w, false);
    p::destroy_window(w);
    p::shutdown();
    (void)p::poll_events(events);
}

#endif
