// Host-runnable tests of the controller mapping rows, the Android gamepad session and the Raw Input gamepad session.
#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdint>
#include <iterator>
#include <cstring>
#include <initializer_list>
#include <string>
#include <vector>

#include "android_gamepad.hpp"
#include "controller_map.hpp"
#include "gamepad_sink.hpp"
#include "jage/core/third_party.hpp"
#include "jage/platform/backend.hpp"
#include "jage/platform/inject.hpp"
#include "jage/platform/window.hpp"
#include "jage/test/test.hpp"
#include "win32_hid_gamepad.hpp"
#include "win32_hid_rumble.hpp"

namespace {

namespace p = jage::platform;
namespace cm = jage::platform::controller_map;
namespace an = jage::platform::android;
namespace hid = jage::platform::hid;

constexpr int kA = static_cast<int>(p::GamepadButton::A), kB = static_cast<int>(p::GamepadButton::B), kX = static_cast<int>(p::GamepadButton::X);
constexpr int kY = static_cast<int>(p::GamepadButton::Y), kBack = static_cast<int>(p::GamepadButton::Back), kStart = static_cast<int>(p::GamepadButton::Start);
constexpr int kLb = static_cast<int>(p::GamepadButton::LeftBumper), kUp = static_cast<int>(p::GamepadButton::DpadUp);
constexpr int kRight = static_cast<int>(p::GamepadButton::DpadRight), kDown = static_cast<int>(p::GamepadButton::DpadDown), kLeft = static_cast<int>(p::GamepadButton::DpadLeft);
constexpr int kLx = static_cast<int>(p::GamepadAxis::LeftX), kLy = static_cast<int>(p::GamepadAxis::LeftY), kRx = static_cast<int>(p::GamepadAxis::RightX);
constexpr int kRy = static_cast<int>(p::GamepadAxis::RightY), kLt = static_cast<int>(p::GamepadAxis::LeftTrigger), kRt = static_cast<int>(p::GamepadAxis::RightTrigger);

// What a session told its sink, in order.
struct Log {
    std::vector<std::string> lines;
    p::GamepadState state[p::kMaxGamepads];
    p::GamepadInfo info[p::kMaxGamepads];
    [[nodiscard]] p::pads::Sink sink() {
        p::pads::Sink s;
        s.user = this;
        s.on_connect = [](std::uint32_t slot, const p::GamepadInfo& gi, void* user) noexcept {
            auto* log = static_cast<Log*>(user);
            log->info[slot] = gi;
            log->lines.push_back("connect " + std::to_string(slot));
        };
        s.on_state = [](std::uint32_t slot, const p::GamepadState& gs, void* user) noexcept { static_cast<Log*>(user)->state[slot] = gs; };
        s.on_disconnect = [](std::uint32_t slot, void* user) noexcept {
            auto* log = static_cast<Log*>(user);
            log->state[slot] = p::GamepadState{};
            log->lines.push_back("disconnect " + std::to_string(slot));
        };
        return s;
    }
};

// Clears the project's rows when a test ends.
struct ProjectRows {
    explicit ProjectRows(std::string_view rows) { taken = cm::set_project_rows(rows, issue); }
    ~ProjectRows() {
        std::string ignored;
        (void)cm::set_project_rows({}, ignored);
    }
    std::size_t taken = 0;
    std::string issue;
};

bool has_event(const std::vector<p::Event>& events, p::EventType type, std::uint32_t slot) {
    for (const p::Event& e : events)
        if (e.type == type && e.gamepad == slot) return true;
    return false;
}

// The keys of a pad with every usual button: with a hat its button mask is 0xFFFF in the low half.
std::uint32_t usual_button_mask(bool with_right_stick_press) {
    bool has[an::kPadMaskKeyCount] = {};
    for (const std::int32_t key : {an::kPadKeyA, an::kPadKeyB, an::kPadKeyX, an::kPadKeyY, an::kPadKeySelect, an::kPadKeyMode, an::kPadKeyStart, an::kPadKeyThumbL,
                                   an::kPadKeyL1, an::kPadKeyR1, an::kPadKeyL2, an::kPadKeyR2}) {
        for (std::uint32_t i = 0; i < an::kPadMaskKeyCount; ++i)
            if (an::kPadMaskKeys[i] == key) has[i] = true;
    }
    has[9] = with_right_stick_press;
    return an::pad_button_mask(has, true);
}

// A pad the database holds no row of: the system's button codes, Z and RZ, the brake and the gas.
an::PadDescriptor standard_pad(std::int32_t device) {
    an::PadDescriptor d;
    d.device = device;
    d.sources = an::kSourceGamepad | an::kSourceJoystick;
    d.vendor = 0x1234;
    d.product = 0x2C40;
    d.has_south = true;
    d.has_hat = true;
    d.button_mask = usual_button_mask(true);
    d.axes = (1u << an::kSlotX) | (1u << an::kSlotY) | (1u << an::kSlotZ) | (1u << an::kSlotRz) | (1u << an::kSlotBrake) | (1u << an::kSlotGas);
    d.range[an::kSlotBrake] = d.range[an::kSlotGas] = an::PadAxisRange{0.0f, 1.0f};
    std::strcpy(d.name, "Recorded pad");
    return d;
}

// The pad 054c:05c4, of which the database holds four rows for Android that differ in the masks of its keys and axes.
an::PadDescriptor listed_pad(std::int32_t device, bool right_stick_press, bool rx_ry) {
    an::PadDescriptor d = standard_pad(device);
    d.vendor = 0x054C;
    d.product = 0x05C4;
    d.button_mask = usual_button_mask(right_stick_press);
    d.axes = (1u << an::kSlotX) | (1u << an::kSlotY) | (1u << an::kSlotZ) | (1u << an::kSlotRz);
    d.axes |= rx_ry ? (1u << an::kSlotRx) | (1u << an::kSlotRy) : (1u << an::kSlotLTrigger) | (1u << an::kSlotRTrigger);
    for (const an::PadAxisSlot slot : {an::kSlotRx, an::kSlotRy, an::kSlotLTrigger, an::kSlotRTrigger}) d.range[slot] = an::PadAxisRange{0.0f, 1.0f};
    return d;
}

// The pad 046d:c216, a joystick by its usage that the database's row makes a pad: twelve buttons, X Y Z Rz and an eight-step hat.
hid::Descriptor listed_usb_pad(std::uint64_t device) {
    hid::Descriptor d;
    d.device = device;
    d.vendor = 0x046D;
    d.product = 0xC216;
    d.usage_page = hid::kPageDesktop;
    d.usage = hid::kUsageJoystick;
    d.button_count = 12;
    for (const std::uint16_t usage : {hid::kUsageRz, hid::kUsageX, hid::kUsageZ, hid::kUsageY}) (void)hid::add_axis(d, usage, 0, 255);
    d.has_hat = true;
    d.hat_minimum = 0;
    d.hat_maximum = 7;
    std::strcpy(d.name, "Logitech Dual Action");
    return d;
}

hid::Report resting_report() {
    hid::Report r;
    for (std::int32_t& a : r.axes) a = 128;
    r.has_hat = true;
    r.hat = 8;
    return r;
}

}  // namespace

JAGE_TEST(controller_map, a_row_binds_buttons_axes_halves_and_the_hat) {
    cm::Mapping m;
    JAGE_CHECK(cm::parse_bindings("a:b0,b:b63,x:h0.8,y:+a3,back:-a3,leftx:a0,lefty:a1,rightx:a2~,+righty:b5,-righty:b6,lefttrigger:a4,righttrigger:+a5,start:a6,", m));
    cm::RawPad raw;
    raw.buttons = (std::uint64_t{1} << 63) | (std::uint64_t{1} << 5);
    raw.hat = cm::kHatLeft | cm::kHatUp;
    raw.axes[0] = 0.5f;
    raw.axes[1] = 0.25f;
    raw.axes[2] = 1.0f;
    raw.axes[3] = -0.75f;
    raw.axes[4] = 0.0f;
    raw.axes[5] = -1.0f;
    raw.axes[6] = 0.5f;
    p::GamepadState s;
    s.connected = true;
    cm::apply(m, raw, s);
    JAGE_CHECK(s.connected && !s.buttons[kA] && s.buttons[kB] && s.buttons[kX] && !s.buttons[kY] && s.buttons[kBack] && s.buttons[kStart]);
    // a row's y grows towards the player, the state's away; a second source per direction makes an axis of two buttons
    JAGE_CHECK(s.axes[kLx] == 0.5f && s.axes[kLy] == -0.25f && s.axes[kRx] == -1.0f && s.axes[kRy] == -1.0f);
    // a whole axis as a trigger rests at its low end, a half axis at its middle
    JAGE_CHECK(s.axes[kLt] == 0.5f && s.axes[kRt] == 0.0f);
    raw = cm::RawPad{};
    cm::apply(m, raw, s);
    JAGE_CHECK(s.axes[kLy] == 0.0f && !std::signbit(s.axes[kLy]) && s.axes[kRy] == 0.0f && !std::signbit(s.axes[kRy]) && !s.buttons[kB]);
}

JAGE_TEST(controller_map, a_value_a_name_cannot_take_refuses_the_row_and_an_unknown_name_is_left_out) {
    cm::Mapping m;
    JAGE_CHECK(cm::parse_bindings("a:b0,paddle1:b9,touchpad:b13,platform:Linux,crc:1a2b", m) && m.buttons[kA].kind == cm::Source::Kind::Button);
    for (const char* bad : {"a:b64", "a:c0", "a:", "a", "leftx:a16", "dpup:h1.1", "dpup:h0.0", "dpup:h0.16", "+lefttrigger:b0", "+a:b0", "paddle1:b9", ""}) {
        JAGE_CHECK(!cm::parse_bindings(bad, m));
    }
}

JAGE_TEST(controller_map, a_devices_id_is_written_as_the_databases_rows_write_it) {
    // 030000004c050000c405000011010000 and 050000004c050000c4050000fffe3f80 are rows of the pinned file
    const auto hex = [](const cm::DeviceId& id) {
        std::uint8_t bytes[16];
        cm::guid_of(id, bytes);
        std::string out;
        for (const std::uint8_t b : bytes) {
            out += "0123456789abcdef"[b >> 4];
            out += "0123456789abcdef"[b & 15];
        }
        return out;
    };
    JAGE_CHECK(hex(cm::DeviceId{cm::Host::Linux, 0x0003, 0x054C, 0x05C4, 0x0111, 0, 0}) == "030000004c050000c405000011010000");
    JAGE_CHECK(hex(cm::DeviceId{cm::Host::Android, 0x0005, 0x054C, 0x05C4, 0xFEFF, 0x803F, 0x1234}) == "050000004c050000c4050000fffe3f80");
    JAGE_CHECK(cm::crc16("123456789") == 0xBB3D && cm::crc16("") == 0);
}

JAGE_TEST(controller_map, the_pinned_database_reads_whole_and_names_no_device_twice) {
    if (cm::database().empty()) return;  // an external platform's build carries none
    const cm::DatabaseCensus c = cm::census_database();
    JAGE_CHECK(cm::database().size() == 616963 && c.rows == 2302 && c.standard == 1677);
#if !defined(__APPLE__)
    const auto names = jage::core::third_party_names();
    JAGE_CHECK(std::find(names.begin(), names.end(), std::string_view("SDL_GameControllerDB")) != names.end());
#endif
    // five rows bind a button past the 64 a backend counts: those seven bindings are left out and the rows stay
    JAGE_CHECK(c.unreadable == 0 && c.repeated == 0 && c.first_issue == 0 && c.beyond == 7);
    cm::Mapping m;
    JAGE_CHECK(cm::find(cm::DeviceId{cm::Host::Linux, 0x0005, 0x045E, 0x02E3, 0x0902, 0, 0}, m) == cm::Found::Database && m.buttons[kA].index == 0 &&
               m.buttons[static_cast<int>(p::GamepadButton::Back)].kind == cm::Source::Kind::None);
}

JAGE_TEST(controller_map, a_row_is_found_by_the_whole_id_and_else_by_all_but_the_version) {
    if (cm::database().empty()) return;
    cm::Mapping m;
    // three rows of 054c:05c4 on Linux, told apart by the version: 0x8100 and 0x8111 read button 0 as the south button, 0x0111 button 1
    cm::DeviceId pad{cm::Host::Linux, 0x0003, 0x054C, 0x05C4, 0x0111, 0, 0};
    JAGE_CHECK(cm::find(pad, m) == cm::Found::Database && m.buttons[kA].index == 1 && m.axes[kRx].index == 2);
    pad.version = 0x8111;
    JAGE_CHECK(cm::find(pad, m) == cm::Found::Database && m.buttons[kA].index == 0 && m.axes[kRx].index == 3);
    // a version no row has: the first row of the device
    pad.version = 0x7777;
    JAGE_CHECK(cm::find(pad, m) == cm::Found::Database && m.buttons[kA].index == 0);
    // another bus, another backend and an unknown device have no row
    pad.bus = 0x0006;
    JAGE_CHECK(cm::find(pad, m) == cm::Found::None);
    JAGE_CHECK(cm::find(cm::DeviceId{cm::Host::Windows, 0x0003, 0x054C, 0x05C4, 0, 0, 0}, m) == cm::Found::Database && m.buttons[kA].index == 1);
    JAGE_CHECK(cm::find(cm::DeviceId{cm::Host::Windows, 0x0003, 0x1234, 0x0BAD, 0, 0, 0}, m) == cm::Found::None && cm::find(cm::DeviceId{}, m) == cm::Found::None);
    // a check sum written into a row's id is its crc field: 0300004b4c0500005f0e000011010000 is for the device whose name sums to 0x4b00
    cm::DeviceId summed{cm::Host::Linux, 0x0003, 0x054C, 0x0E5F, 0x0111, 0, 0x4B00};
    JAGE_CHECK(cm::find(summed, m) == cm::Found::Database && m.buttons[kA].index == 1);
    summed.crc = 0x1234;
    JAGE_CHECK(cm::find(summed, m) == cm::Found::None);
    // only the pads under test keep their backend's own reading
    JAGE_CHECK(cm::reads_built_in(cm::DeviceId{cm::Host::Linux, 0x0003, 0x28DE, 0x1205, 0, 0, 0}) && cm::reads_built_in(cm::DeviceId{cm::Host::Linux, 0x0003, 0x28DE, 0x11FF, 0, 0, 0}) &&
               !cm::reads_built_in(cm::DeviceId{cm::Host::Linux, 0x0003, 0x054C, 0x05C4, 0x8111, 0, 0}) && !cm::reads_built_in(cm::DeviceId{cm::Host::Android, 0x0005, 0x28DE, 0x1205, 0, 0, 0}));
    JAGE_CHECK(cm::reads_built_in(cm::DeviceId{cm::Host::Linux, 0x0003, 0x0079, 0x0006, 0x0107, 0, 0}) && !cm::reads_built_in(pad) &&
               !cm::reads_built_in(cm::DeviceId{cm::Host::Windows, 0x0003, 0x0079, 0x0006, 0, 0, 0}));
}

JAGE_TEST(controller_map, a_projects_rows_win_over_the_database_newest_first_and_go_with_the_next_call) {
    cm::Mapping m;
    const cm::DeviceId dual{cm::Host::Windows, 0x0003, 0x046D, 0xC216, 0, 0, 0};
    const cm::DeviceId wired{cm::Host::Linux, 0x0003, 0x054C, 0x05C4, 0x0111, 0, 0x4242};
    const std::uint64_t before = cm::generation();
    {
        // the engine's form, the community's form for this backend, for another one and for a system the tree has no backend of
        const ProjectRows rows("# pads of the arcade cabinet\n"
                               "windows 046d:c216 a:b9\n"
                               "\n"
                               "any 1234:abcd a:b1\r\n"
                               "030000006d04000016c2000000000000,Dual Action,a:b5,platform:Windows,\n"
                               "030000004c050000c405000000810000,Pad of another version,a:b7,platform:Linux,\n"
                               "030000004c050000c405000011010000,Pad of another name,a:b6,crc:9999,platform:Linux,\n"
                               "03000000341200007856000000000000,Other pad,a:b4,platform:Mac OS X,\n"
                               "windows 0079 a:b1\n"
                               "linux 0079:0006 a:x1\n");
        JAGE_CHECK(rows.taken == 5 && rows.issue.find("controller mapping 9 is no row") != std::string::npos);
        JAGE_CHECK(cm::generation() == before + 1);
        // the later of two rows of one device, both exact
        JAGE_CHECK(cm::find(dual, m) == cm::Found::ProjectExact && m.buttons[kA].index == 5);
        JAGE_CHECK(cm::find(cm::DeviceId{cm::Host::Android, 0x0005, 0x1234, 0xABCD, 0, 0, 0}, m) == cm::Found::ProjectExact && m.buttons[kA].index == 1);
        // a pasted row of another version is no exact row, and one with a check sum is for the device of that name only
        JAGE_CHECK(cm::find(wired, m) == cm::Found::Project && m.buttons[kA].index == 7);
        cm::DeviceId named = wired;
        named.crc = 0x9999;
        JAGE_CHECK(cm::find(named, m) == cm::Found::ProjectExact && m.buttons[kA].index == 6);
    }
    JAGE_CHECK(cm::generation() == before + 2 && cm::find(cm::DeviceId{cm::Host::Android, 0x0005, 0x1234, 0xABCD, 0, 0, 0}, m) == cm::Found::None);
    // the text of the rows is kept, so a run that sets its own can hand the earlier ones back
    JAGE_CHECK(p::backend::controller_mappings().empty() && p::backend::set_controller_mappings("any 1234:abcd a:b3\n") == 1 && p::backend::controller_mappings() == "any 1234:abcd a:b3\n");
    JAGE_CHECK(p::backend::set_controller_mappings({}) == 0 && p::backend::controller_mappings().empty());
    if (!cm::database().empty()) JAGE_CHECK(cm::find(dual, m) == cm::Found::Database && m.buttons[kA].index == 1);
}

JAGE_TEST(android_gamepad, recorded_events_of_a_pad_read_as_the_gamepad_state) {
    Log log;
    const p::pads::Sink sink = log.sink();
    an::PadSession session;
    JAGE_CHECK(session.connect(standard_pad(5), sink) && log.lines == std::vector<std::string>{"connect 0"});
    JAGE_CHECK(log.info[0].vendor == 0x1234 && log.info[0].product == 0x2C40 && std::string(log.info[0].name) == "Recorded pad" &&
               log.info[0].device_class == p::DeviceClass::GamepadGeneric && log.state[0].connected);
    const struct { std::int32_t keycode; int button; } keys[] = {
        {an::kPadKeyA, kA}, {an::kPadKeyB, kB}, {an::kPadKeyX, kX}, {an::kPadKeyY, kY}, {an::kPadKeyL1, kLb},
        {an::kPadKeyR1, static_cast<int>(p::GamepadButton::RightBumper)}, {an::kPadKeyThumbL, static_cast<int>(p::GamepadButton::LeftStick)},
        {an::kPadKeyThumbR, static_cast<int>(p::GamepadButton::RightStick)}, {an::kPadKeyStart, kStart}, {an::kPadKeySelect, kBack},
        {an::kPadKeyMode, static_cast<int>(p::GamepadButton::Guide)}, {an::kPadKeyDpadUp, kUp}, {an::kPadKeyDpadRight, kRight},
        {an::kPadKeyDpadDown, kDown}, {an::kPadKeyDpadLeft, kLeft},
    };
    for (const auto& k : keys) {
        JAGE_CHECK(session.key(an::PadKey{5, k.keycode, true}, sink));
        int held = 0;
        for (const bool b : log.state[0].buttons) held += b ? 1 : 0;
        JAGE_CHECK(log.state[0].buttons[k.button] && held == 1);
        JAGE_CHECK(session.key(an::PadKey{5, k.keycode, false}, sink) && !log.state[0].buttons[k.button]);
    }
    an::PadMotion m;
    m.device = 5;
    m.axes[an::kSlotX] = -1.0f;
    m.axes[an::kSlotY] = 0.5f;
    m.axes[an::kSlotZ] = 0.25f;
    m.axes[an::kSlotRz] = -0.75f;
    m.axes[an::kSlotBrake] = 0.5f;
    m.axes[an::kSlotGas] = 1.0f;
    m.hat_x = -1.0f;
    m.hat_y = 1.0f;
    JAGE_CHECK(session.motion(m, sink));
    const p::GamepadState& s = log.state[0];
    JAGE_CHECK(s.axes[kLx] == -1.0f && s.axes[kLy] == -0.5f && s.axes[kRx] == 0.25f && s.axes[kRy] == 0.75f && s.axes[kLt] == 0.5f && s.axes[kRt] == 1.0f);
    JAGE_CHECK(s.buttons[kLeft] && s.buttons[kDown] && !s.buttons[kUp] && !s.buttons[kRight]);
    // the trigger keys of a pad with trigger axes change nothing: the axis is the trigger
    JAGE_CHECK(session.key(an::PadKey{5, an::kPadKeyL2, true}, sink) && log.state[0].axes[kLt] == 0.5f);
    // a key that is no pad's key and an event of another device go on
    JAGE_CHECK(!session.key(an::PadKey{5, 24, true}, sink) && !session.key(an::PadKey{6, an::kPadKeyA, true}, sink));
    m.device = 6;
    JAGE_CHECK(!session.motion(m, sink));

    // a pad without trigger axes: its trigger keys are the triggers, and with RX and RY but no Z and RZ those are the right stick
    an::PadDescriptor digital = standard_pad(9);
    digital.axes = (1u << an::kSlotX) | (1u << an::kSlotY) | (1u << an::kSlotRx) | (1u << an::kSlotRy);
    JAGE_CHECK(session.connect(digital, sink) && session.slot_of(9) == 1);
    JAGE_CHECK(session.key(an::PadKey{9, an::kPadKeyR2, true}, sink) && log.state[1].axes[kRt] == 1.0f && log.state[1].axes[kLt] == 0.0f);
    an::PadMotion r;
    r.device = 9;
    r.axes[an::kSlotRx] = 1.0f;
    r.axes[an::kSlotRy] = 1.0f;
    JAGE_CHECK(session.motion(r, sink) && log.state[1].axes[kRx] == 1.0f && log.state[1].axes[kRy] == -1.0f && log.state[1].axes[kRt] == 1.0f);
}

JAGE_TEST(android_gamepad, the_masks_of_a_devices_id_follow_its_keys_and_axes) {
    bool all[an::kPadMaskKeyCount], none[an::kPadMaskKeyCount] = {};
    for (bool& b : all) b = true;
    // the numbered buttons 13 to 16 have no bit of their own and fill the mask; a hat counts as the D-pad's four keys
    JAGE_CHECK(an::pad_button_mask(all, false) == 0xFFFFFFFFu && an::pad_button_mask(none, false) == 0 && an::pad_button_mask(none, true) == 0x7800u);
    JAGE_CHECK((usual_button_mask(true) & 0xFFFFu) == 0xFFFFu && (usual_button_mask(false) & 0xFFFFu) == 0xFEFFu);
    bool back_and_menu[an::kPadMaskKeyCount] = {};
    back_and_menu[4] = back_and_menu[5] = true;
    JAGE_CHECK(an::pad_button_mask(back_and_menu, false) == ((1u << 4) | (1u << 6)));
    an::PadDescriptor d;
    d.axes = (1u << an::kSlotX);
    JAGE_CHECK(an::pad_axis_mask(d) == 0);
    d.axes |= 1u << an::kSlotY;
    JAGE_CHECK(an::pad_axis_mask(d) == 0x0003);
    d.axes |= (1u << an::kSlotZ) | (1u << an::kSlotRz);
    JAGE_CHECK(an::pad_axis_mask(d) == 0x000F);
    d.axes |= (std::uint64_t{1} << an::kSlotGeneric1) | (std::uint64_t{1} << 2);
    JAGE_CHECK(an::pad_axis_mask(d) == 0x003F);
    d.axes |= 1u << an::kSlotRx;
    JAGE_CHECK(an::pad_axis_mask(d) == 0x803F);
    // no id without both bus ids: the rows name such a device by its text
    d.vendor = 0x054C;
    JAGE_CHECK(an::pad_device_id(d).vendor == 0);
    d.product = 0x05C4;
    d.button_mask = 0x1234FEFFu;
    const cm::DeviceId id = an::pad_device_id(d);
    JAGE_CHECK(id.host == cm::Host::Android && id.bus == 0x0005 && id.vendor == 0x054C && id.product == 0x05C4 && id.version == 0xFEFF && id.tail == 0x803F);
}

JAGE_TEST(android_gamepad, the_databases_row_of_a_pad_depends_on_its_keys_and_axes) {
    if (cm::database().empty()) return;
    Log log;
    const p::pads::Sink sink = log.sink();
    an::PadSession session;
    // ffff3f00: every usual key, Z and RZ as the right stick, the trigger axes
    JAGE_CHECK(session.connect(listed_pad(3, true, false), sink) && session.slots[0].mapped);
    // fffe3f80: no right stick press, RX and RY beside Z and RZ: the row's south button is button 1 and its triggers are RX and RY
    JAGE_CHECK(session.connect(listed_pad(4, false, true), sink) && session.slots[1].mapped);
    JAGE_CHECK(log.state[0].axes[kLt] == 0.0f && log.state[1].axes[kLt] == 0.0f && log.state[1].axes[kRx] == 0.0f);
    JAGE_CHECK(session.key(an::PadKey{3, an::kPadKeyA, true}, sink) && log.state[0].buttons[kA] && !log.state[0].buttons[kB]);
    JAGE_CHECK(session.key(an::PadKey{4, an::kPadKeyA, true}, sink) && !log.state[1].buttons[kA] && session.key(an::PadKey{4, an::kPadKeyB, true}, sink) && log.state[1].buttons[kA]);
    an::PadMotion m;
    m.device = 3;
    m.axes[an::kSlotX] = 1.0f;
    m.axes[an::kSlotY] = -1.0f;
    m.axes[an::kSlotZ] = -1.0f;
    m.axes[an::kSlotRz] = 1.0f;
    m.axes[an::kSlotLTrigger] = 0.5f;
    m.axes[an::kSlotRTrigger] = 1.0f;
    m.hat_y = -1.0f;
    JAGE_CHECK(session.motion(m, sink));
    const p::GamepadState& s = log.state[0];
    // to a row the system's Back is Select, Menu is Start and the D-pad's centre the south button; without a row Back stays the system's
    JAGE_CHECK(an::pad_row_button(an::kPadKeyBack) == 4 && an::pad_row_button(an::kPadKeyMenu) == 6 && an::pad_row_button(an::kPadKeyDpadCenter) == 0 &&
               an::pad_row_button(an::kPadKeyL2) == 15 && an::pad_row_button(an::kPadKey1) == 20 && an::pad_raw_button(an::kPadKeyBack) == an::kNoRawButton);
    JAGE_CHECK(session.key(an::PadKey{3, an::kPadKeyBack, true}, sink) && log.state[0].buttons[static_cast<int>(p::GamepadButton::Back)] && session.key(an::PadKey{3, an::kPadKeyBack, false}, sink));
    // the hat is the D-pad's four buttons to a row
    JAGE_CHECK(s.axes[kLx] == 1.0f && s.axes[kLy] == 1.0f && s.axes[kRx] == -1.0f && s.axes[kRy] == -1.0f && s.axes[kLt] == 0.5f && s.axes[kRt] == 1.0f && s.buttons[kUp] && s.buttons[kA]);
    m = an::PadMotion{};
    m.device = 4;
    m.axes[an::kSlotRx] = 1.0f;
    m.axes[an::kSlotZ] = 1.0f;
    m.axes[an::kSlotRz] = 1.0f;
    JAGE_CHECK(session.motion(m, sink) && log.state[1].axes[kLt] == 1.0f && log.state[1].axes[kRt] == 0.0f && log.state[1].axes[kRx] == 1.0f && log.state[1].axes[kRy] == -1.0f);

    // the system's layout of a pad may name no trigger axis: two axes it numbers itself are the row's fifth and sixth
    an::PadDescriptor numbered = listed_pad(5, true, false);
    numbered.axes = (1u << an::kSlotX) | (1u << an::kSlotY) | (1u << an::kSlotZ) | (1u << an::kSlotRz) | (std::uint64_t{1} << an::kSlotGeneric1) | (std::uint64_t{1} << (an::kSlotGeneric1 + 1));
    numbered.range[an::kSlotGeneric1] = numbered.range[an::kSlotGeneric1 + 1] = an::PadAxisRange{0.0f, 1.0f};
    JAGE_CHECK(an::pad_axis_mask(numbered) == 0x003F && session.connect(numbered, sink) && session.slots[2].mapped && log.state[2].axes[kLt] == 0.0f);
    m = an::PadMotion{};
    m.device = 5;
    m.axes[an::kSlotGeneric1 + 1] = 1.0f;
    JAGE_CHECK(session.motion(m, sink) && log.state[2].axes[kLt] == 0.0f && log.state[2].axes[kRt] == 1.0f);
    // a row's axis the device does not have is never pressed: four axes leave the row's triggers at rest
    cm::Mapping row;
    cm::RawPad four;
    four.axis_count = 4;
    p::GamepadState read;
    JAGE_CHECK(cm::parse_bindings("lefttrigger:a4,righttrigger:a5~,rightx:a6,+lefty:+a7", row));
    cm::apply(row, four, read);
    JAGE_CHECK(read.axes[kLt] == 0.0f && read.axes[kRt] == 0.0f && read.axes[kRx] == 0.0f && read.axes[kLy] == 0.0f);
}

JAGE_TEST(android_gamepad, a_device_is_a_pad_by_its_south_button_or_by_a_row) {
    an::PadDescriptor keyboard;
    keyboard.sources = 0x101 | an::kSourceDpad;
    keyboard.has_south = false;
    an::PadDescriptor flight_stick = standard_pad(4);
    flight_stick.sources = an::kSourceJoystick;
    flight_stick.has_south = false;
    flight_stick.vendor = 0x1234;
    flight_stick.product = 0xB10A;
    an::PadDescriptor remote = standard_pad(8);
    remote.sources = an::kSourceDpad;
    JAGE_CHECK(an::pad_claims(standard_pad(1)) && !an::pad_claims(keyboard) && !an::pad_claims(flight_stick) && !an::pad_claims(remote));
    Log log;
    an::PadSession session;
    JAGE_CHECK(!session.connect(flight_stick, log.sink()) && session.count() == 0 && log.lines.empty());
    // a project's row makes the stick a pad, and a pad that is connected takes a changed row at the remap
    const ProjectRows rows("android 1234:b10a a:b20,leftx:a0,lefty:a1\nandroid 1234:2c40 a:b1,b:b0\n");
    JAGE_CHECK(rows.taken == 2 && an::pad_claims(flight_stick) && session.connect(flight_stick, log.sink()) && session.connect(standard_pad(1), log.sink()));
    JAGE_CHECK(session.key(an::PadKey{1, an::kPadKeyB, true}, log.sink()) && log.state[1].buttons[kA] && !log.state[1].buttons[kB]);
    std::string ignored;
    (void)cm::set_project_rows({}, ignored);
    session.remap(log.sink());
    JAGE_CHECK(session.count() == 1 && session.slot_of(1) == 1 && !session.slots[1].mapped && !log.state[1].buttons[kA]);
    JAGE_CHECK(log.lines == (std::vector<std::string>{"connect 0", "connect 1", "disconnect 0"}));
}

JAGE_TEST(android_gamepad, a_pad_takes_the_lowest_free_slot_and_leaves_with_the_systems_device_list) {
    std::vector<p::Event> events;
    p::reset_injected_input();
    (void)p::poll_events(events);
    const p::pads::Sink sink = p::pads::core_sink();
    an::PadSession session;
    JAGE_CHECK(session.connect(standard_pad(11), sink) && session.connect(standard_pad(12), sink) && !session.connect(standard_pad(12), sink));
    JAGE_CHECK(session.key(an::PadKey{12, an::kPadKeyA, true}, sink));
    (void)p::poll_events(events);
    JAGE_CHECK(has_event(events, p::EventType::GamepadConnected, 0) && has_event(events, p::EventType::GamepadConnected, 1));
    JAGE_CHECK(p::gamepad(0).connected && p::gamepad(1).connected && p::gamepad_pressed(1, p::GamepadButton::A) && !p::gamepad(0).buttons[kA]);
    JAGE_CHECK(std::string(p::gamepad_info(1).name) == "Recorded pad" && p::gamepad_info(1).source == p::GamepadInfoSource::Table);
    // device 11 is pulled: the list no longer holds it, its slot ends and device 12 keeps slot 1
    const std::int32_t listed[] = {2, 12};
    session.retain(listed, sink);
    (void)p::poll_events(events);
    JAGE_CHECK(has_event(events, p::EventType::GamepadDisconnected, 0) && !p::gamepad(0).connected && p::gamepad(1).buttons[kA]);
    JAGE_CHECK(p::gamepad_info(0).device_class == p::DeviceClass::None && session.slot_of(12) == 1 && session.count() == 1);
    // the next pad takes the freed slot; a slot a virtual gamepad holds is passed over
    JAGE_CHECK(session.connect(standard_pad(13), sink) && session.slot_of(13) == 0);
    for (std::int32_t device = 20; device < 25; ++device) JAGE_CHECK(session.connect(standard_pad(device), sink));
    const std::uint32_t virtual_slot = p::add_virtual_gamepad();
    JAGE_CHECK(virtual_slot == p::kMaxGamepads - 1 && session.count() == 7 && !session.connect(standard_pad(30), sink));
    p::remove_virtual_gamepad(virtual_slot);
    JAGE_CHECK(session.connect(standard_pad(30), sink) && session.slot_of(30) == virtual_slot);
    session.shutdown(sink);
    (void)p::poll_events(events);
    JAGE_CHECK(!p::gamepad(0).connected && !p::gamepad(1).connected && has_event(events, p::EventType::GamepadDisconnected, 1));
}

JAGE_TEST(android_gamepad, rumble_reaches_the_pads_vibrators_or_reports_unsupported) {
    Log log;
    an::PadSession session;
    an::PadDescriptor two = standard_pad(1), one = standard_pad(2), none = standard_pad(3);
    two.vibrators = 2;
    one.vibrators = 1;
    JAGE_CHECK(session.connect(two, log.sink()) && session.connect(one, log.sink()) && session.connect(none, log.sink()) && session.any_vibrator());
    // the slot says whether rumble reaches a vibrator
    JAGE_CHECK(log.info[0].rumble && log.info[1].rumble && !log.info[2].rumble);
    const an::PadRumble both = session.rumble(0, 0.25f, 2.0f);
    JAGE_CHECK(both.supported && both.device == 1 && both.count == 2 && both.amplitude[0] == 64 && both.amplitude[1] == 255);
    // one vibrator plays the stronger motor; zero stops it
    const an::PadRumble single = session.rumble(1, 0.2f, 0.6f);
    JAGE_CHECK(single.supported && single.device == 2 && single.count == 1 && single.amplitude[0] == 153);
    JAGE_CHECK(session.rumble(1, 0.0f, -1.0f).supported && session.rumble(1, 0.0f, -1.0f).amplitude[0] == 0);
    JAGE_CHECK(!session.rumble(2, 1.0f, 1.0f).supported && !session.rumble(3, 1.0f, 1.0f).supported && !session.rumble(p::kMaxGamepads, 1.0f, 1.0f).supported);
}

JAGE_TEST(hid_gamepad, a_report_field_reads_signed_and_a_hat_in_eight_or_four_steps) {
    JAGE_CHECK(hid::sign_extend(0xFFFF, 16) == -1 && hid::sign_extend(0x8000, 16) == -32768 && hid::sign_extend(0x7FFF, 16) == 32767);
    JAGE_CHECK(hid::sign_extend(0x3FF, 10) == -1 && hid::sign_extend(0x1FF, 10) == 511 && hid::sign_extend(0x80000000u, 32) == INT32_MIN);
    using namespace cm;
    JAGE_CHECK(hid::hat_bits(0, 0, 7) == kHatUp && hid::hat_bits(1, 0, 7) == (kHatUp | kHatRight) && hid::hat_bits(7, 0, 7) == (kHatLeft | kHatUp));
    JAGE_CHECK(hid::hat_bits(5, 1, 8) == kHatDown && hid::hat_bits(8, 0, 7) == 0 && hid::hat_bits(0, 1, 8) == 0 && hid::hat_bits(15, 0, 7) == 0);
    JAGE_CHECK(hid::hat_bits(3, 0, 3) == kHatLeft && hid::hat_bits(1, 0, 3) == kHatRight && hid::hat_bits(2, 0, 5) == 0);
    // a descriptor's widest range is no hat and overflows nothing
    JAGE_CHECK(hid::hat_bits(0, INT32_MIN, INT32_MAX) == 0 && hid::hat_bits(INT32_MAX, INT32_MIN, INT32_MAX) == 0);
}

JAGE_TEST(hid_gamepad, only_a_pad_xinput_does_not_report_is_claimed) {
    if (cm::database().empty()) return;  // the pad is one by the database's row
    JAGE_CHECK(hid::path_is_xinput("\\\\?\\HID#VID_045E&PID_028E&IG_00#7&2f2&0&0000#{4d1e55b2-f16f-11cf-88cb-001111000030}"));
    // every pad with a vendor and a product id is a USB one to the rows, whatever its link: none of the file's rows for Windows names another bus
    const cm::DeviceId id = hid::device_id(listed_usb_pad(2));
    JAGE_CHECK(id.host == cm::Host::Windows && id.bus == 0x0003 && id.vendor == 0x046D && id.product == 0xC216 && id.version == 0 && id.tail == 0 && id.crc == 0);
    JAGE_CHECK(hid::path_is_xinput("\\\\?\\hid#vid_045e&pid_02ff&ig_01#a") && !hid::path_is_xinput("\\\\?\\HID#VID_0079&PID_0006#7&1&0&0000#{4d1e55b2}") && !hid::path_is_xinput("IG"));
    hid::Descriptor pad = listed_usb_pad(1);
    JAGE_CHECK(hid::claims(pad));
    hid::Descriptor xinput = pad;
    xinput.xinput = true;
    hid::Descriptor flight_stick = pad;
    flight_stick.vendor = 0x1234;
    flight_stick.product = 0xB10A;
    hid::Descriptor gamepad_usage = flight_stick;
    gamepad_usage.usage = hid::kUsageGamepad;
    hid::Descriptor mouse = pad;
    mouse.usage = 0x02;
    hid::Descriptor no_buttons = gamepad_usage;
    no_buttons.button_count = 0;
    // a joystick by its usage stays one unless a row names it; a gamepad by its usage needs no row
    JAGE_CHECK(!hid::claims(xinput) && !hid::claims(flight_stick) && hid::claims(gamepad_usage) && !hid::claims(mouse) && !hid::claims(no_buttons));
    // the axes are kept by their usage whatever order the descriptor names them in, and none twice
    JAGE_CHECK(pad.axis_count == 4 && pad.axes[0].usage == hid::kUsageX && pad.axes[1].usage == hid::kUsageY && pad.axes[2].usage == hid::kUsageZ && pad.axes[3].usage == hid::kUsageRz);
    JAGE_CHECK(!hid::add_axis(pad, hid::kUsageZ, 0, 1) && !hid::add_axis(pad, hid::kUsageHat, 0, 7) && pad.axis_count == 4);
}

JAGE_TEST(hid_gamepad, a_pad_xinput_does_not_report_arrives_reports_leaves_and_comes_back) {
    if (cm::database().empty()) return;  // the pad is one by the database's row
    std::vector<p::Event> events;
    p::reset_injected_input();
    (void)p::poll_events(events);
    const p::pads::Sink sink = p::pads::core_sink();
    const std::uint32_t slot = hid::kFirstSlot;
    hid::Session session;
    JAGE_CHECK(session.connect(listed_usb_pad(0xA1), sink) && session.slot_of(0xA1) == slot && !session.connect(listed_usb_pad(0xA1), sink));
    (void)p::poll_events(events);
    JAGE_CHECK(has_event(events, p::EventType::GamepadConnected, slot) && p::gamepad(slot).connected);
    JAGE_CHECK(p::gamepad_info(slot).vendor == 0x046D && p::gamepad_info(slot).product == 0xC216 && std::string(p::gamepad_info(slot).name) == "Logitech Dual Action");

    hid::Report r = resting_report();
    r.buttons = (1u << 1) | (1u << 9) | (1u << 6);
    r.axes[0] = 0;
    r.axes[1] = 255;
    r.axes[2] = 255;
    r.axes[3] = 0;
    r.hat = 3;
    JAGE_CHECK(session.report(0xA1, r, sink) && !session.report(0xB2, r, sink));
    (void)p::poll_events(events);
    const p::GamepadState& s = p::gamepad(slot);
    JAGE_CHECK(p::gamepad_pressed(slot, p::GamepadButton::A) && s.buttons[kStart] && !s.buttons[kB] && s.axes[kLt] == 1.0f && s.axes[kRt] == 0.0f);
    JAGE_CHECK(s.axes[kLx] == -1.0f && s.axes[kLy] == -1.0f && s.axes[kRx] == 1.0f && s.axes[kRy] == 1.0f && s.buttons[kRight] && s.buttons[kDown] && !s.buttons[kUp]);
    JAGE_CHECK(session.report(0xA1, resting_report(), sink));
    (void)p::poll_events(events);
    JAGE_CHECK(p::gamepad_released(slot, p::GamepadButton::A) && p::gamepad(slot).axes[kLx] == 0.0f && p::gamepad(slot).axes[kRy] == 0.0f && !p::gamepad(slot).buttons[kRight]);
    // a pad without a known output report says so: rumble is unsupported for its slot
    JAGE_CHECK(!p::gamepad_info(slot).rumble);

    // pulled with a button held: the slot ends released, and a second pad that stays keeps its own slot
    r = resting_report();
    r.buttons = 1u << 1;
    JAGE_CHECK(session.connect(listed_usb_pad(0xC3), sink) && session.slot_of(0xC3) == slot + 1 && session.report(0xA1, r, sink));
    (void)p::poll_events(events);
    JAGE_CHECK(session.disconnect(0xA1, sink) && !session.disconnect(0xA1, sink));
    (void)p::poll_events(events);
    JAGE_CHECK(has_event(events, p::EventType::GamepadDisconnected, slot) && !p::gamepad(slot).connected && !p::gamepad(slot).buttons[kA] && p::gamepad(slot + 1).connected);
    JAGE_CHECK(p::gamepad_info(slot).device_class == p::DeviceClass::None);
    // plugged in again: the system gives a new handle, the pad takes the freed slot
    JAGE_CHECK(session.connect(listed_usb_pad(0xD4), sink) && session.slot_of(0xD4) == slot);
    (void)p::poll_events(events);
    JAGE_CHECK(has_event(events, p::EventType::GamepadConnected, slot) && p::gamepad(slot).connected);
    // four pads fill the slots above XInput's and a fifth has none; virtual pads fill from slot 0 up and a virtual slot above XInput's is passed over
    JAGE_CHECK(session.connect(listed_usb_pad(0xE5), sink));
    std::uint32_t virtual_slots[5] = {};
    for (std::uint32_t k = 0; k < 5; ++k) virtual_slots[k] = p::add_virtual_gamepad();
    JAGE_CHECK(virtual_slots[0] == 0 && virtual_slots[1] == 1 && virtual_slots[2] == 2 && virtual_slots[3] == 3 &&
               virtual_slots[4] == p::kMaxGamepads - 1 && !session.connect(listed_usb_pad(0xF6), sink) && session.count() == 3);
    for (std::uint32_t k = 0; k < 5; ++k) p::remove_virtual_gamepad(virtual_slots[k]);
    JAGE_CHECK(session.connect(listed_usb_pad(0xF6), sink) && !session.connect(listed_usb_pad(0x17), sink) && session.count() == 4);
    session.shutdown(sink);
    (void)p::poll_events(events);
    JAGE_CHECK(session.count() == 0 && !p::gamepad(slot).connected && !p::gamepad(p::kMaxGamepads - 1).connected);
}

JAGE_TEST(hid_gamepad, a_gamepad_no_row_names_reads_the_common_layout_and_a_projects_row_remaps_it) {
    Log log;
    hid::Session session;
    hid::Descriptor pad = listed_usb_pad(0x21);
    pad.vendor = 0x1234;
    pad.product = 0x0042;
    pad.usage = hid::kUsageGamepad;
    pad.axes[0] = hid::AxisCaps{hid::kUsageX, -32768, 32767};
    pad.hat_minimum = 1;
    pad.hat_maximum = 8;
    JAGE_CHECK(session.connect(pad, log.sink()));
    hid::Report r = resting_report();
    r.buttons = 1u << 1;
    r.axes[0] = -32768;
    r.hat = 1;
    JAGE_CHECK(session.report(0x21, r, log.sink()));
    const p::GamepadState& s = log.state[hid::kFirstSlot];
    JAGE_CHECK(s.buttons[kA] && !s.buttons[kX] && s.axes[kLx] == -1.0f && s.axes[kLy] == 0.0f && s.buttons[kUp] && !s.buttons[kRight]);
    r.axes[0] = 0;
    r.hat = 0;
    JAGE_CHECK(session.report(0x21, r, log.sink()) && s.axes[kLx] == 0.0f && !s.buttons[kUp]);
    {
        // a pad that sends its buttons and its axes in two reports: each keeps what the other does not carry
        hid::Report keys;
        keys.axis_mask = 0;
        hid::Report sticks = resting_report();
        sticks.has_buttons = false;
        sticks.has_hat = false;
        sticks.axes[0] = -32768;
        hid::Report hat = sticks;
        hat.axis_mask = 0;
        hat.has_hat = true;
        hat.hat = 1;
        JAGE_CHECK(s.buttons[kA] && session.report(0x21, sticks, log.sink()) && s.axes[kLx] == -1.0f && s.buttons[kA]);
        JAGE_CHECK(session.report(0x21, keys, log.sink()) && !s.buttons[kA] && s.axes[kLx] == -1.0f);
        JAGE_CHECK(session.report(0x21, hat, log.sink()) && s.buttons[kUp] && s.axes[kLx] == -1.0f);
        sticks.axes[0] = 0;
        JAGE_CHECK(session.report(0x21, sticks, log.sink()) && s.buttons[kUp] && s.axes[kLx] == 0.0f);
        hat.hat = 0;
        JAGE_CHECK(session.report(0x21, hat, log.sink()) && !s.buttons[kUp] && s.axes[kLx] == 0.0f);
    }
    {
        // a row may name the buttons 33 to 64 too
        const ProjectRows wide("windows 1234:0042 a:b40\n");
        session.remap(log.sink());
        hid::Report high = resting_report();
        high.buttons = std::uint64_t{1} << 40;
        JAGE_CHECK(session.report(0x21, high, log.sink()) && s.buttons[kA] && session.report(0x21, resting_report(), log.sink()) && !s.buttons[kA]);
    }
    {
        const ProjectRows rows("windows 1234:0042 x:b1,leftx:a0,lefty:a1\n");
        session.remap(log.sink());
        r.buttons = 1u << 1;
        JAGE_CHECK(session.report(0x21, r, log.sink()) && s.buttons[kX] && !s.buttons[kA]);
    }
    session.remap(log.sink());
    JAGE_CHECK(session.report(0x21, r, log.sink()) && s.buttons[kA] && !s.buttons[kX]);
}

JAGE_TEST(hid_gamepad, a_gamepad_no_row_names_takes_its_sticks_and_triggers_by_the_axes_usages) {
    Log log;
    hid::Session session;
    // X Y Z Rx Ry Rz: Z and Rz are the right stick, Rx and Ry the triggers, which rest at their low end
    hid::Descriptor six;
    six.device = 0x31;
    six.vendor = 0x1234;
    six.product = 0x0043;
    six.usage_page = hid::kPageDesktop;
    six.usage = hid::kUsageGamepad;
    six.button_count = 12;
    for (const std::uint16_t usage : {hid::kUsageX, hid::kUsageY, hid::kUsageZ, hid::kUsageRx, hid::kUsageRy, hid::kUsageRz}) (void)hid::add_axis(six, usage, 0, 255);
    JAGE_CHECK(session.connect(six, log.sink()) && !session.slots[hid::kFirstSlot].mapped);
    // a first report that carries the buttons only: an axis no report gave yet is at rest
    hid::Report keys_only;
    keys_only.axis_mask = 0;
    JAGE_CHECK(session.report(0x31, keys_only, log.sink()) && log.state[hid::kFirstSlot].axes[kLx] == 0.0f && log.state[hid::kFirstSlot].axes[kRy] == 0.0f && log.state[hid::kFirstSlot].axes[kLt] == 0.0f);
    hid::Report r;
    const std::int32_t rest[] = {128, 128, 128, 0, 0, 128};
    std::copy(std::begin(rest), std::end(rest), r.axes);
    JAGE_CHECK(session.report(0x31, r, log.sink()));
    const p::GamepadState& s = log.state[hid::kFirstSlot];
    JAGE_CHECK(s.axes[kLx] == 0.0f && s.axes[kLy] == 0.0f && s.axes[kRx] == 0.0f && s.axes[kRy] == 0.0f && s.axes[kLt] == 0.0f && s.axes[kRt] == 0.0f);
    r.axes[2] = 255;
    r.axes[5] = 0;
    r.axes[3] = 255;
    JAGE_CHECK(session.report(0x31, r, log.sink()) && s.axes[kRx] == 1.0f && s.axes[kRy] == 1.0f && s.axes[kLt] == 1.0f && s.axes[kRt] == 0.0f);

    // X Y Rx Ry: without Z and Rz the right stick is Rx and Ry, and the triggers are the buttons 7 and 8
    hid::Descriptor four = six;
    four.device = 0x32;
    four.axis_count = 0;
    for (const std::uint16_t usage : {hid::kUsageX, hid::kUsageY, hid::kUsageRx, hid::kUsageRy}) (void)hid::add_axis(four, usage, 0, 255);
    JAGE_CHECK(session.connect(four, log.sink()));
    hid::Report q;
    q.axes[0] = q.axes[1] = q.axes[3] = 128;
    q.axes[2] = 0;
    q.buttons = 1u << 7;
    const p::GamepadState& t = log.state[hid::kFirstSlot + 1];
    JAGE_CHECK(session.report(0x32, q, log.sink()) && t.axes[kRx] == -1.0f && t.axes[kRy] == 0.0f && t.axes[kRt] == 1.0f && t.axes[kLt] == 0.0f);
}

namespace {

hid::Descriptor shapes_pad(std::uint16_t product, hid::Link link) {
    hid::Descriptor d;
    d.device = 0x51;
    d.vendor = 0x054C;
    d.product = product;
    d.usage_page = hid::kPageDesktop;
    d.usage = hid::kUsageGamepad;
    d.button_count = 14;
    for (const std::uint16_t usage : {hid::kUsageX, hid::kUsageY, hid::kUsageZ, hid::kUsageRz, hid::kUsageRx, hid::kUsageRy}) (void)hid::add_axis(d, usage, 0, 255);
    d.has_hat = true;
    d.hat_maximum = 7;
    d.rumble = hid::rumble_family(d.vendor, d.product);
    d.link = link;
    d.output_length = link == hid::Link::Bluetooth ? 547 : 64;
    return d;
}

std::vector<std::uint8_t> bytes(const std::uint8_t (&out)[hid::kMaxOutputReport], std::uint32_t size) { return {out, out + size}; }

std::vector<std::uint8_t> zero_tail(std::vector<std::uint8_t> head, std::size_t size, std::initializer_list<std::uint8_t> crc = {}) {
    head.resize(size - crc.size(), 0);
    head.insert(head.end(), crc.begin(), crc.end());
    return head;
}

}  // namespace

JAGE_TEST(hid_gamepad, the_three_families_take_rumble_and_every_other_pad_says_unsupported) {
    using F = hid::RumbleFamily;
    JAGE_CHECK(hid::rumble_family(0x054C, 0x05C4) == F::ShapesFirst && hid::rumble_family(0x054C, 0x09CC) == F::ShapesFirst && hid::rumble_family(0x054C, 0x0BA0) == F::ShapesFirst);
    JAGE_CHECK(hid::rumble_family(0x054C, 0x0CE6) == F::ShapesSecond && hid::rumble_family(0x054C, 0x0DF2) == F::ShapesSecond && hid::rumble_family(0x057E, 0x2009) == F::MirroredHd);
    // the same vendors' other pads, another vendor with the same product and a generic pad have no known report
    JAGE_CHECK(hid::rumble_family(0x054C, 0x0268) == F::None && hid::rumble_family(0x057E, 0x2006) == F::None && hid::rumble_family(0x1234, 0x09CC) == F::None && hid::rumble_family(0x046D, 0xC216) == F::None);
    JAGE_CHECK(hid::link_of("\\\\?\\HID#{00001124-0000-1000-8000-00805F9B34FB}_VID&0002054c_PID&09cc#9&1&0000#{4d1e55b2-f16f-11cf-88cb-001111000030}") == hid::Link::Bluetooth);
    JAGE_CHECK(hid::link_of("\\\\?\\HID#VID_054C&PID_09CC&MI_03#8&1&0&0000#{4d1e55b2-f16f-11cf-88cb-001111000030}") == hid::Link::Usb && hid::link_of("") == hid::Link::Usb);

    Log log;
    hid::Session session;
    hid::Descriptor usb = shapes_pad(0x09CC, hid::Link::Usb);
    JAGE_CHECK(session.connect(usb, log.sink()) && log.info[hid::kFirstSlot].rumble);
    // the system writes shorter output reports than the family's: unsupported, never a write that cannot arrive
    hid::Descriptor short_output = shapes_pad(0x0CE6, hid::Link::Bluetooth);
    short_output.device = 0x52;
    short_output.output_length = 64;
    hid::Descriptor generic = listed_usb_pad(0x53);
    generic.usage = hid::kUsageGamepad;
    JAGE_CHECK(!hid::rumble_reaches(short_output) && session.connect(short_output, log.sink()) && !log.info[hid::kFirstSlot + 1].rumble);
    JAGE_CHECK(session.connect(generic, log.sink()) && !log.info[hid::kFirstSlot + 2].rumble);
    hid::Descriptor mirrored = listed_usb_pad(0x54);
    mirrored.usage = hid::kUsageGamepad;
    mirrored.vendor = 0x057E;
    mirrored.product = 0x2009;
    mirrored.rumble = hid::rumble_family(mirrored.vendor, mirrored.product);
    mirrored.output_length = 64;
    JAGE_CHECK(session.connect(mirrored, log.sink()) && log.info[hid::kFirstSlot + 3].rumble);
    JAGE_CHECK(hid::amplitude(-1.0f) == 0 && hid::amplitude(0.5f) == 32768 && hid::amplitude(2.0f) == 65535);
}

JAGE_TEST(hid_gamepad, the_shapes_reports_are_built_byte_for_byte_with_the_bluetooth_crc) {
    const char nine[] = "123456789";
    JAGE_CHECK(hid::crc32(reinterpret_cast<const std::uint8_t*>(nine), 9) == 0xCBF43926u);
    std::uint8_t out[hid::kMaxOutputReport];
    const hid::Amplitudes half_full{32768, 65535};
    // first family, USB: report 5, motors valid, a reserved pair, light then heavy motor, 32 bytes
    JAGE_CHECK(bytes(out, hid::shapes_first_report(hid::Link::Usb, half_full, out)) == zero_tail({0x05, 0x01, 0x00, 0x00, 0xFF, 0x80}, 32));
    // Bluetooth: report 17, HID and CRC flags with a 4 ms input interval, the same fields two bytes later, the CRC of 0xA2 and the first 74 bytes at the end of 78
    JAGE_CHECK(bytes(out, hid::shapes_first_report(hid::Link::Bluetooth, half_full, out)) == zero_tail({0x11, 0xC4, 0x00, 0x01, 0x00, 0x00, 0xFF, 0x80}, 78, {0x71, 0xF5, 0x49, 0xAE}));
    JAGE_CHECK(bytes(out, hid::shapes_first_report(hid::Link::Bluetooth, {}, out)) == zero_tail({0x11, 0xC4, 0x00, 0x01}, 78, {0x37, 0x89, 0xFE, 0x89}));
    // second family, USB: report 2, compatible vibration and haptics select, a second flag byte, light then heavy motor halved, 48 bytes
    JAGE_CHECK(bytes(out, hid::shapes_second_report(hid::Link::Usb, half_full, out)) == zero_tail({0x02, 0x03, 0x00, 0x7F, 0x40}, 48));
    // Bluetooth: report 49, the sequence byte, the tag 0x10, then the USB fields, the CRC at the end of 78
    JAGE_CHECK(bytes(out, hid::shapes_second_report(hid::Link::Bluetooth, half_full, out)) == zero_tail({0x31, 0x00, 0x10, 0x03, 0x00, 0x7F, 0x40}, 78, {0x3E, 0x70, 0xD8, 0x5E}));
}

JAGE_TEST(hid_gamepad, the_mirrored_pads_hd_rumble_is_encoded_from_the_published_table) {
    std::uint8_t actuator[4];
    // both bands at rest: 320 Hz and 160 Hz with amplitude 0
    hid::mirrored_actuator({}, actuator);
    JAGE_CHECK(actuator[0] == 0x00 && actuator[1] == 0x01 && actuator[2] == 0x40 && actuator[3] == 0x40);
    // full strength is the table's row 100 (high band 0xC8, low band 00 72); half is row 68 (0x88, 00 62)
    hid::mirrored_actuator({65535, 65535}, actuator);
    JAGE_CHECK(actuator[0] == 0x00 && actuator[1] == 0xC9 && actuator[2] == 0x40 && actuator[3] == 0x72);
    hid::mirrored_actuator({32768, 32768}, actuator);
    JAGE_CHECK(actuator[1] == 0x89 && actuator[2] == 0x40 && actuator[3] == 0x62);
    // an odd row sets the low band's top bit (row 1: 80 40); a strength between two rows takes the upper (0.229 is row 32: 0x40, 00 50)
    hid::mirrored_actuator({511, 0}, actuator);
    JAGE_CHECK(actuator[1] == 0x01 && actuator[2] == 0xC0 && actuator[3] == 0x40);
    hid::mirrored_actuator({hid::amplitude(0.229f), hid::amplitude(0.229f)}, actuator);
    JAGE_CHECK(actuator[1] == 0x41 && actuator[2] == 0x40 && actuator[3] == 0x50);
    std::uint8_t out[hid::kMaxOutputReport];
    // rumble only: report 16, the packet number, both actuators alike
    JAGE_CHECK(bytes(out, hid::mirrored_rumble_report({32768, 65535}, 0x13, out)) == std::vector<std::uint8_t>({0x10, 0x03, 0x00, 0xC9, 0x40, 0x62, 0x00, 0xC9, 0x40, 0x62}));
    // a subcommand carries the current rumble before its id and argument: the motors on
    JAGE_CHECK(bytes(out, hid::mirrored_subcommand_report({}, 2, 0x48, 0x01, out)) == std::vector<std::uint8_t>({0x01, 0x02, 0x00, 0x01, 0x40, 0x40, 0x00, 0x01, 0x40, 0x40, 0x48, 0x01}));
    JAGE_CHECK(bytes(out, hid::mirrored_usb_command(0x02, out)) == std::vector<std::uint8_t>({0x80, 0x02}));
}

namespace {

// next() and, when it returned a report, written(): what the writer does with one channel at one time
std::uint32_t step(hid::RumbleChannel& c, hid::Amplitudes wanted, std::int64_t now, bool closing, std::uint8_t (&out)[hid::kMaxOutputReport], std::int64_t& wake, bool ok = true) {
    const std::uint32_t size = c.next(wanted, now, closing, out, wake);
    if (size != 0) c.written(ok, now);
    return size;
}

}  // namespace

JAGE_TEST(hid_gamepad, the_writer_sends_on_a_change_retries_a_failed_write_and_stops_the_motors_when_closing) {
    std::uint8_t out[hid::kMaxOutputReport];
    std::int64_t wake = 0;
    // shapes: nothing before a change, one report per change, the motors stopped when closing
    hid::RumbleChannel shapes;
    shapes.family = hid::RumbleFamily::ShapesFirst;
    JAGE_CHECK(step(shapes, {}, 0, false, out, wake) == 0 && wake == hid::kNoWake);
    JAGE_CHECK(step(shapes, {0, 65535}, 1, false, out, wake) == 32 && out[4] == 0xFF && step(shapes, {0, 65535}, 2, false, out, wake) == 0);
    // a stop report that fails is due again until one reaches the pad
    JAGE_CHECK(step(shapes, {0, 65535}, 3, true, out, wake, false) == 32 && out[4] == 0x00);
    JAGE_CHECK(step(shapes, {0, 65535}, 4, true, out, wake) == 32 && out[4] == 0x00 && step(shapes, {0, 65535}, 5, true, out, wake) == 0 && wake == hid::kNoWake);
}

JAGE_TEST(hid_gamepad, the_second_shapes_family_sends_on_a_change_and_stops_when_closing) {
    std::uint8_t out[hid::kMaxOutputReport];
    std::int64_t wake = 0;
    hid::RumbleChannel second;
    second.family = hid::RumbleFamily::ShapesSecond;
    second.link = hid::Link::Bluetooth;
    JAGE_CHECK(step(second, {}, 0, false, out, wake) == 0 && wake == hid::kNoWake);
    JAGE_CHECK(step(second, {65535, 32768}, 1, false, out, wake) == 78 && out[0] == 0x31 && out[5] == 0x40 && out[6] == 0x7F);
    JAGE_CHECK(step(second, {65535, 32768}, 2, false, out, wake) == 0);
    JAGE_CHECK(step(second, {65535, 32768}, 3, true, out, wake) == 78 && out[5] == 0x00 && out[6] == 0x00 && step(second, {}, 4, true, out, wake) == 0);
}

JAGE_TEST(hid_gamepad, a_write_counts_by_its_report_and_a_pad_out_of_reach_is_no_refusal) {
    // the system may answer a padded write with the length of the report itself
    JAGE_CHECK(hid::write_outcome(true, 78, 78, 547, 0) == hid::WriteOutcome::Written);
    JAGE_CHECK(hid::write_outcome(true, 547, 78, 547, 0) == hid::WriteOutcome::Written);
    JAGE_CHECK(hid::write_outcome(true, 10, 78, 547, 0) == hid::WriteOutcome::Refused);
    // removed, asleep, a cancelled write: out of reach; an invalid request or function: refused
    for (const std::uint32_t gone : {1167u, 1617u, 31u, 995u, 21u, 6u, hid::kWriteTimedOut})
        JAGE_CHECK(hid::write_outcome(false, 0, 78, 547, gone) == hid::WriteOutcome::Unreachable);
    for (const std::uint32_t refused : {1u, 50u, 87u, 1784u}) JAGE_CHECK(hid::write_outcome(false, 0, 78, 547, refused) == hid::WriteOutcome::Refused);

    std::int64_t retry = 0;
    // a pad unplugged while it rumbles: retried at 10 ms, then every 500 ms, never refused; after 20 it says rumble false
    hid::WriteHealth unplugged;
    JAGE_CHECK(unplugged.after(hid::WriteOutcome::Unreachable, false, retry) == hid::WriteHealth::Next::Retry && retry == 10'000'000);
    JAGE_CHECK(unplugged.after(hid::WriteOutcome::Unreachable, false, retry) == hid::WriteHealth::Next::Retry && retry == 10'000'000);
    JAGE_CHECK(unplugged.after(hid::WriteOutcome::Unreachable, false, retry) == hid::WriteHealth::Next::Retry && retry == 500'000'000);
    hid::WriteHealth::Next next = hid::WriteHealth::Next::Go;
    for (int i = 3; i < 20; ++i) next = unplugged.after(hid::WriteOutcome::Unreachable, false, retry);
    JAGE_CHECK(next == hid::WriteHealth::Next::GiveUp);
    // at shutdown three in a row end the pad's writes quietly
    hid::WriteHealth closing;
    (void)closing.after(hid::WriteOutcome::Unreachable, true, retry);
    (void)closing.after(hid::WriteOutcome::Unreachable, true, retry);
    JAGE_CHECK(closing.after(hid::WriteOutcome::Unreachable, true, retry) == hid::WriteHealth::Next::Quiet);
    // three refusals in a row are remembered; a success in between starts the count again
    hid::WriteHealth refusing;
    JAGE_CHECK(refusing.after(hid::WriteOutcome::Refused, false, retry) == hid::WriteHealth::Next::Retry);
    JAGE_CHECK(refusing.after(hid::WriteOutcome::Refused, false, retry) == hid::WriteHealth::Next::Retry);
    JAGE_CHECK(refusing.after(hid::WriteOutcome::Written, false, retry) == hid::WriteHealth::Next::Go);
    JAGE_CHECK(refusing.after(hid::WriteOutcome::Refused, false, retry) == hid::WriteHealth::Next::Retry);
    JAGE_CHECK(refusing.after(hid::WriteOutcome::Refused, false, retry) == hid::WriteHealth::Next::Retry);
    JAGE_CHECK(refusing.after(hid::WriteOutcome::Refused, false, retry) == hid::WriteHealth::Next::Refuse);
}

JAGE_TEST(hid_gamepad, the_mirrored_pad_takes_sdls_setup_waits_for_its_replies_and_is_paced) {
    std::uint8_t out[hid::kMaxOutputReport];
    std::int64_t wake = 0;
    const std::int64_t ms = 1'000'000;
    // its replies: report 0x81 names a USB command, report 0x21 a subcommand with its acknowledge bit
    const std::uint8_t handshake[] = {0x81, 0x02};
    std::uint8_t vibration[16] = {0x21};
    vibration[13] = 0x80;
    vibration[14] = 0x48;
    JAGE_CHECK(hid::mirrored_reply(handshake, 2) == hid::kReplyHandshake && hid::mirrored_reply(vibration, sizeof vibration) == hid::kReplyVibration);
    const std::uint8_t high_speed[] = {0x81, 0x03};
    std::uint8_t input_mode[16] = {0x21};
    input_mode[13] = 0x80;
    input_mode[14] = 0x03;
    JAGE_CHECK(hid::mirrored_reply(high_speed, 2) == hid::kReplyHighSpeed && hid::mirrored_reply(input_mode, sizeof input_mode) == hid::kReplyInputMode);
    vibration[13] = 0x00;
    JAGE_CHECK(hid::mirrored_reply(vibration, sizeof vibration) == 0 && hid::mirrored_reply(handshake, 1) == 0);

    // USB: 80 02, 80 03, 80 02, 80 04, 48 01, 03 3F, 80 04, each but 80 04 after its reply
    hid::RumbleChannel pro;
    pro.family = hid::RumbleFamily::MirroredHd;
    const std::uint32_t answer[] = {hid::kReplyHandshake, hid::kReplyHighSpeed, hid::kReplyHandshake, 0, hid::kReplyVibration, hid::kReplyInputMode, 0};
    std::vector<std::vector<std::uint8_t>> sent;
    std::int64_t now = 0;
    for (int i = 0; i < 40 && sent.size() < 7; ++i) {
        const std::uint32_t size = step(pro, {}, now, false, out, wake);
        if (size != 0) {
            sent.push_back(bytes(out, size));
            pro.replies |= answer[sent.size() - 1];
        }
        now = wake == hid::kNoWake ? now + ms : wake;
    }
    JAGE_CHECK(sent.size() == 7 && pro.setup == 7 && !pro.failed);
    JAGE_CHECK(sent[0] == std::vector<std::uint8_t>({0x80, 0x02}) && sent[1] == std::vector<std::uint8_t>({0x80, 0x03}) && sent[2] == std::vector<std::uint8_t>({0x80, 0x02}) && sent[3] == std::vector<std::uint8_t>({0x80, 0x04}));
    JAGE_CHECK(sent[4].size() == 12 && sent[4][0] == 0x01 && sent[4][1] == 0x00 && sent[4][10] == 0x48 && sent[4][11] == 0x01);
    JAGE_CHECK(sent[5].size() == 12 && sent[5][1] == 0x01 && sent[5][10] == 0x03 && sent[5][11] == 0x3F && sent[6] == std::vector<std::uint8_t>({0x80, 0x04}));
    JAGE_CHECK(step(pro, {}, now + 100 * ms, false, out, wake) == 0 && wake == hid::kNoWake);
    now += 100 * ms;
    // a change within 30 ms of the last report waits for the gap; a rumble repeats every 50 ms while it plays
    JAGE_CHECK(step(pro, {65535, 0}, now, false, out, wake) == 10 && out[0] == 0x10 && out[1] == 0x02 && out[5] == 0x72);
    JAGE_CHECK(step(pro, {65535, 65535}, now + 10 * ms, false, out, wake) == 0 && wake == now + 30 * ms);
    // a steady rumble sleeps straight to its repeat, not to the 30 ms gap first
    JAGE_CHECK(step(pro, {65535, 0}, now + 10 * ms, false, out, wake) == 0 && wake == now + 50 * ms);
    JAGE_CHECK(step(pro, {65535, 0}, now + 30 * ms, false, out, wake) == 0 && wake == now + 50 * ms);
    JAGE_CHECK(step(pro, {65535, 0}, now + 50 * ms, false, out, wake) == 10 && out[1] == 0x03);
    // closing within the gap waits for it, then stops both actuators
    JAGE_CHECK(step(pro, {65535, 0}, now + 60 * ms, true, out, wake) == 0 && wake == now + 80 * ms);
    JAGE_CHECK(step(pro, {65535, 0}, now + 80 * ms, true, out, wake) == 10 && out[2] == 0x00 && out[3] == 0x01 && out[4] == 0x40 && out[5] == 0x40);
    JAGE_CHECK(step(pro, {65535, 0}, now + 300 * ms, true, out, wake) == 0 && wake == hid::kNoWake);

    // USB, a pad that answers neither high speed nor the second handshake: each is sent five times, then the setup goes on
    hid::RumbleChannel quiet;
    quiet.family = hid::RumbleFamily::MirroredHd;
    std::vector<std::vector<std::uint8_t>> quiet_sent;
    now = 0;
    for (int i = 0; i < 200 && quiet.setup < 7 && !quiet.failed; ++i) {
        const std::uint32_t size = step(quiet, {}, now, false, out, wake);
        if (size != 0) {
            quiet_sent.push_back(bytes(out, size));
            if (quiet_sent.back() == std::vector<std::uint8_t>({0x80, 0x02}) && quiet_sent.size() == 1) quiet.replies |= hid::kReplyHandshake;
            if (size == 12) quiet.replies |= out[10] == 0x48 ? hid::kReplyVibration : hid::kReplyInputMode;
        }
        now = wake == hid::kNoWake ? now + ms : wake;
    }
    std::size_t high_speeds = 0, handshakes = 0;
    for (const auto& r : quiet_sent) {
        high_speeds += r == std::vector<std::uint8_t>({0x80, 0x03}) ? 1u : 0u;
        handshakes += r == std::vector<std::uint8_t>({0x80, 0x02}) ? 1u : 0u;
    }
    JAGE_CHECK(!quiet.failed && quiet.setup == 7 && high_speeds == 5 && handshakes == 6 && quiet_sent.size() == 15);

    // Bluetooth: 48 01 and 03 3F; a step without a reply is sent again after 100 ms, five times, then the pad takes no rumble
    hid::RumbleChannel wireless;
    wireless.family = hid::RumbleFamily::MirroredHd;
    wireless.link = hid::Link::Bluetooth;
    JAGE_CHECK(step(wireless, {}, 0, false, out, wake) == 12 && out[10] == 0x48);
    JAGE_CHECK(step(wireless, {}, 50 * ms, false, out, wake) == 0 && wake == 100 * ms);
    int writes = 1;
    for (std::int64_t t = 100 * ms; t <= 1000 * ms; t += 100 * ms) writes += step(wireless, {}, t, false, out, wake) != 0 ? 1 : 0;
    JAGE_CHECK(writes == 5 && wireless.failed && step(wireless, {65535, 65535}, 2000 * ms, false, out, wake) == 0);
}

namespace {

// a Bluetooth input report's CRC: 0xA1, the input header, and its first 74 bytes
void seal(std::uint8_t (&report)[78]) {
    constexpr std::uint8_t kHeader = 0xA1;
    const std::uint32_t crc = hid::crc32(report, 74, hid::crc32(&kHeader, 1));
    for (std::uint32_t i = 0; i < 4; ++i) report[74 + i] = static_cast<std::uint8_t>(crc >> (8u * i));
}

}  // namespace

JAGE_TEST(hid_gamepad, the_shapes_pads_own_bluetooth_reports_read_as_their_first_report) {
    Log log;
    hid::Session session;
    hid::Descriptor first = shapes_pad(0x09CC, hid::Link::Bluetooth);
    JAGE_CHECK(session.connect(first, log.sink()));
    // report 17: HID data flag, a second header byte, then left stick, right stick, hat with square to triangle, L1 to R3, the PS key, the triggers
    std::uint8_t report[78] = {0x11, 0xC0, 0x00, 0x00, 0xFF, 0x80, 0x80, 0x22, 0x20, 0x01, 0xFF, 0x00};
    seal(report);
    hid::Report r;
    JAGE_CHECK(hid::read_vendor_report(first, report, sizeof report, r));
    JAGE_CHECK(r.axis_mask == 0x3F && r.axes[0] == 0 && r.axes[1] == 255 && r.axes[2] == 128 && r.axes[3] == 255 && r.axes[4] == 0 && r.axes[5] == 128);
    // cross (button 2), options (10) and PS (13); hat 2 is right
    JAGE_CHECK(r.buttons == ((1u << 1) | (1u << 9) | (1u << 12)) && r.has_hat && r.hat == 2);
    JAGE_CHECK(session.report(first.device, r, log.sink()) && log.state[hid::kFirstSlot].buttons[kA] && log.state[hid::kFirstSlot].buttons[kRight] && log.state[hid::kFirstSlot].axes[kLx] == -1.0f);
    // not read: a report whose CRC fails, one without the HID data flag, a short one, the first report the descriptor reads
    report[8] = 0x00;
    JAGE_CHECK(!hid::read_vendor_report(first, report, sizeof report, r));
    report[8] = 0x20;
    report[1] = 0x40;
    seal(report);
    JAGE_CHECK(!hid::read_vendor_report(first, report, sizeof report, r));
    report[1] = 0xC0;
    seal(report);
    JAGE_CHECK(hid::read_vendor_report(first, report, sizeof report, r) && !hid::read_vendor_report(first, report, 77, r));
    report[0] = 0x01;
    JAGE_CHECK(!hid::read_vendor_report(first, report, sizeof report, r));

    // report 49: one header byte, sticks, triggers, a counter, hat with the four, L1 to R3, PS, touchpad and mute
    hid::Descriptor second = shapes_pad(0x0CE6, hid::Link::Bluetooth);
    std::uint8_t state[78] = {0x31, 0x01, 0x80, 0x80, 0x00, 0xFF, 0x40, 0xC0, 0x07, 0x88, 0x00, 0x04};
    seal(state);
    JAGE_CHECK(hid::read_vendor_report(second, state, sizeof state, r));
    JAGE_CHECK(r.axes[0] == 128 && r.axes[2] == 0 && r.axes[3] == 64 && r.axes[4] == 192 && r.axes[5] == 255 && r.hat == 8);
    // triangle (4), the hat centred, nothing of L1 to R3, mute (15)
    JAGE_CHECK(r.buttons == ((1u << 3) | (1u << 14)));
    state[74] ^= 0x01;
    JAGE_CHECK(!hid::read_vendor_report(second, state, sizeof state, r));
    // a pad of another family does not read either form
    state[74] ^= 0x01;
    JAGE_CHECK(!hid::read_vendor_report(listed_usb_pad(0x55), state, sizeof state, r));
    // a report of these ids that is not read is dropped, not read through the descriptor
    JAGE_CHECK(hid::vendor_report_id(first, 0x11) && hid::vendor_report_id(second, 0x31) && !hid::vendor_report_id(first, 0x01));
    hid::Descriptor mirrored = listed_usb_pad(0x2009);
    mirrored.rumble = hid::RumbleFamily::MirroredHd;
    JAGE_CHECK(hid::vendor_report_id(mirrored, 0x81) && hid::vendor_report_id(mirrored, 0x21) && !hid::vendor_report_id(mirrored, 0x3F));
    JAGE_CHECK(!hid::vendor_report_id(listed_usb_pad(0x55), 0x11));
}
