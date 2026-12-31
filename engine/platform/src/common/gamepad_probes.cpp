// The test-scene probe of the gamepad backends: mapping rows, the Android and the Raw Input session through the input core.
#include <cstring>
#include <initializer_list>
#include <vector>

#include "../android/android_gamepad.hpp"
#include "../win32/win32_hid_gamepad.hpp"
#include "../win32/win32_hid_rumble.hpp"
#include "controller_map.hpp"
#include "gamepad_sink.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/probes.hpp"
#include "jage/platform/backend.hpp"
#include "jage/platform/inject.hpp"
#include "jage/platform/window.hpp"

namespace jage::platform {
namespace {

bool check(bool ok, const char* what) {
    if (!ok) core::emit(core::Severity::Error, "platform", what);
    return ok;
}

bool down(std::uint32_t slot, GamepadButton b) { return gamepad(slot).buttons[static_cast<int>(b)]; }
float axis(std::uint32_t slot, GamepadAxis a) { return gamepad(slot).axes[static_cast<int>(a)]; }

}  // namespace

bool probe_gamepad_backends() {
    bool ok = true;
    std::vector<Event> events;
    reset_injected_input();
    (void)poll_events(events);
    const pads::Sink sink = pads::core_sink();

    // a project's row wins over the database's and goes with the next call
    const controller_map::DeviceId listed{controller_map::Host::Windows, 0x0003, 0x046D, 0xC216, 0, 0, 0};
    const int south = static_cast<int>(GamepadButton::A);
    const bool carried = !controller_map::database().empty();  // an external platform's build carries no database
    controller_map::Mapping row;
    ok &= check(!carried || (controller_map::find(listed, row) == controller_map::Found::Database && row.buttons[south].index == 1),
                "the database holds the row of the pad 046d:c216 on the Raw Input backend");
    ok &= check(backend::set_controller_mappings("windows 046d:c216 a:b7,leftx:a0,lefty:a1\n") == 1 &&
                controller_map::find(listed, row) == controller_map::Found::ProjectExact && row.buttons[south].index == 7,
                "a project's row replaces the database's");
    ok &= check(backend::set_controller_mappings({}) == 0 && controller_map::find(listed, row) == (carried ? controller_map::Found::Database : controller_map::Found::None),
                "without the project's rows the database's row is back");

    // Android: a pad with the system's button codes, connected, read and gone with the system's device list
    android::PadSession pad_session;
    android::PadDescriptor pad;
    pad.device = 7;
    pad.sources = android::kSourceGamepad | android::kSourceJoystick;
    pad.vendor = 0x1234;
    pad.product = 0x2C40;
    pad.has_south = true;
    pad.has_hat = true;
    pad.vibrators = 2;
    pad.axes = (1u << android::kSlotX) | (1u << android::kSlotY) | (1u << android::kSlotZ) | (1u << android::kSlotRz) | (1u << android::kSlotLTrigger) | (1u << android::kSlotRTrigger);
    std::strcpy(pad.name, "Probe pad");
    ok &= check(pad_session.connect(pad, sink) && pad_session.slot_of(7) == 0, "an Android pad takes the lowest free slot");
    android::PadMotion motion;
    motion.device = 7;
    motion.axes[android::kSlotY] = -1.0f;
    motion.axes[android::kSlotLTrigger] = 1.0f;
    motion.hat_x = 1.0f;
    ok &= check(pad_session.key(android::PadKey{7, android::kPadKeyA, true}, sink) && pad_session.motion(motion, sink), "the pad's key and motion events are its own");
    (void)poll_events(events);
    ok &= check(gamepad(0).connected && down(0, GamepadButton::A) && axis(0, GamepadAxis::LeftY) == 1.0f && axis(0, GamepadAxis::LeftTrigger) == 1.0f &&
                down(0, GamepadButton::DpadRight), "the Android pad reads the south button, the stick away, the trigger and the hat");
    const android::PadRumble rumble = pad_session.rumble(0, 0.5f, 1.0f);
    android::PadDescriptor silent = pad;
    silent.vibrators = 0;
    ok &= check(rumble.supported && rumble.count == 2 && rumble.amplitude[0] == 128 && rumble.amplitude[1] == 255 && !android::encode_pad_rumble(silent, 1.0f, 1.0f).supported,
                "Android rumble drives the pad's two vibrators and is unsupported without one");
    const std::int32_t none[] = {1};
    pad_session.retain(none, sink);
    (void)poll_events(events);
    ok &= check(pad_session.count() == 0 && !gamepad(0).connected, "a pad that left the system's list frees its slot");

    // Windows: a pad XInput does not report arrives, reports and leaves; XInput's own is not read twice
    hid::Session hid_session;
    hid::Descriptor stick;
    stick.device = 0x1234;
    stick.vendor = 0x1234;
    stick.product = 0x0043;
    stick.usage_page = hid::kPageDesktop;
    stick.usage = hid::kUsageGamepad;
    stick.button_count = 12;
    for (const std::uint16_t usage : {hid::kUsageX, hid::kUsageY, hid::kUsageZ, hid::kUsageRz}) (void)hid::add_axis(stick, usage, 0, 255);
    stick.has_hat = true;
    stick.hat_minimum = 0;
    stick.hat_maximum = 7;
    hid::Descriptor xinput_pad = stick;
    xinput_pad.device = 0x99;
    xinput_pad.xinput = hid::path_is_xinput("\\\\?\\HID#VID_045E&PID_028E&IG_00#8&1");
    ok &= check(xinput_pad.xinput && !hid_session.connect(xinput_pad, sink), "a HID interface XInput reports is not read a second time");
    ok &= check(hid_session.connect(stick, sink) && hid_session.slot_of(0x1234) == hid::kFirstSlot, "a pad XInput does not report takes the first slot above XInput's");
    hid::Report report;
    report.buttons = 1u << 1;
    report.has_hat = true;
    report.axes[0] = 255;
    report.axes[1] = 0;
    report.axes[2] = 128;
    report.axes[3] = 128;
    report.hat = 6;
    ok &= check(hid_session.report(0x1234, report, sink), "the pad's input report is its own");
    (void)poll_events(events);
    const std::uint32_t slot = hid::kFirstSlot;
    ok &= check(gamepad(slot).connected && down(slot, GamepadButton::A) && axis(slot, GamepadAxis::LeftX) == 1.0f && axis(slot, GamepadAxis::LeftY) == 1.0f &&
                axis(slot, GamepadAxis::RightX) == 0.0f && down(slot, GamepadButton::DpadLeft) && !gamepad_info(slot).rumble,
                "the pad reads the layout of a gamepad no row names and says it has no rumble");
    std::uint8_t out[hid::kMaxOutputReport];
    constexpr std::uint8_t kHeader = 0xA2;
    const bool built = hid::shapes_second_report(hid::Link::Bluetooth, {0, 65535}, out) == 78;
    const std::uint32_t crc = hid::crc32(out, 74, hid::crc32(&kHeader, 1));
    ok &= check(hid::rumble_family(0x054C, 0x0CE6) == hid::RumbleFamily::ShapesSecond && built && out[0] == 0x31 && out[5] == 0x7F &&
                    out[74] == (crc & 0xFFu) && out[77] == (crc >> 24),
                "a pad with a known output report gets its rumble report, the Bluetooth one with its CRC");
    ok &= check(hid_session.disconnect(0x1234, sink), "the pad's removal ends its slot");
    (void)poll_events(events);
    ok &= check(!gamepad(slot).connected && hid_session.connect(stick, sink) && hid_session.slot_of(0x1234) == slot, "a pad plugged in again takes the freed slot");
    hid_session.shutdown(sink);
    reset_injected_input();
    (void)poll_events(events);
    return ok;
}

}  // namespace jage::platform

JAGE_TEST_SCENE_PROBE("gamepad_backends", "platform", &jage::platform::probe_gamepad_backends);
