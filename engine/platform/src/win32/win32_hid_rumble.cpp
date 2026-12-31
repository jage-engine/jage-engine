#include "win32_hid_rumble.hpp"

#include <cmath>
#include <cstring>
#include <iterator>

#include "jage/core/saturate.hpp"

namespace jage::platform::hid {
namespace {

constexpr std::uint16_t kVendorShapes = 0x054C, kVendorMirrored = 0x057E;
constexpr std::uint16_t kShapesFirst[] = {0x05C4, 0x09CC, 0x0BA0};
constexpr std::uint16_t kShapesSecond[] = {0x0CE6, 0x0DF2};
constexpr std::uint16_t kMirroredHd = 0x2009;

// The amplitude column of the mirrored pad's published rumble table in millionths; row i is high band byte 2i and low band 0x40 + i/2.
constexpr std::uint32_t kMirroredAmplitude[101] = {
    0,      7843,   11823,  14061,  16720,  19885,  23648,  28123,  33442,  39771,  47296,  56246,  66886,  79542,  94592,
    112491, 117471, 122671, 128102, 133774, 139697, 145882, 152341, 159085, 166129, 173484, 181166, 189185, 197561, 206308,
    215442, 224982, 229908, 234943, 240087, 245345, 250715, 256206, 261816, 267549, 273407, 279394, 285514, 291765, 298154,
    304681, 311353, 318171, 325138, 332258, 339534, 346969, 354566, 362331, 370265, 378372, 386657, 395124, 403777, 412619,
    421652, 430885, 440321, 449964, 459817, 469885, 480174, 490689, 501433, 512413, 523633, 535100, 546816, 558790, 571027,
    583530, 596307, 609365, 622708, 636344, 650279, 664518, 679069, 693939, 709133, 724662, 740529, 756745, 773316, 790249,
    807554, 825237, 843307, 861772, 880643, 899928, 919633, 939771, 960348, 981378, 1002867};

// high band 320 Hz and low band 160 Hz by the table's frequency rule, round(log2(f / 10) * 32): 0xA0 and 0x80 before their offsets
constexpr std::uint16_t kHighBand = (0xA0 - 0x60) * 4;
constexpr std::uint8_t kLowBand = 0x80 - 0x40;

constexpr std::uint8_t kSubcommandInputMode = 0x03, kSimpleInputMode = 0x3F, kSubcommandVibration = 0x48;
constexpr std::uint8_t kUsbHandshake = 0x02, kUsbHighSpeed = 0x03, kUsbOnly = 0x04;

struct Step {
    bool usb_command = false;  // a report 0x80, else a subcommand report 0x01
    std::uint8_t command = 0, argument = 0;
    std::uint32_t reply = 0;  // 0: the pad sends none
    bool required = false;    // without its reply the pad takes no rumble
};
constexpr Step kUsbSetup[] = {
    {true, kUsbHandshake, 0, kReplyHandshake, true},
    {true, kUsbHighSpeed, 0, kReplyHighSpeed, false},
    {true, kUsbHandshake, 0, kReplyHandshake, false},
    {true, kUsbOnly, 0, 0, true},
    {false, kSubcommandVibration, 0x01, kReplyVibration, true},
    {false, kSubcommandInputMode, kSimpleInputMode, kReplyInputMode, true},
    {true, kUsbOnly, 0, 0, true},
};
constexpr Step kBluetoothSetup[] = {
    {false, kSubcommandVibration, 0x01, kReplyVibration, true},
    {false, kSubcommandInputMode, kSimpleInputMode, kReplyInputMode, true},
};

const Step& setup_step(Link link, std::uint32_t i) noexcept { return link == Link::Usb ? kUsbSetup[i] : kBluetoothSetup[i]; }

// a Bluetooth input report of 78 bytes ends in the CRC of 0xA1, the input transaction header, and its first 74 bytes
bool input_crc_holds(const std::uint8_t* data) noexcept {
    constexpr std::uint8_t kHeader = 0xA1;
    const std::uint32_t crc = crc32(data, 74, crc32(&kHeader, 1));
    std::uint32_t stated = 0;
    for (std::uint32_t i = 0; i < 4; ++i) stated |= static_cast<std::uint32_t>(data[74 + i]) << (8u * i);
    return crc == stated;
}

std::uint32_t mirrored_row(std::uint16_t a) noexcept {
    std::uint32_t row = 0;
    while (row < 100 && std::uint64_t{a} * 1'000'000u > std::uint64_t{kMirroredAmplitude[row]} * 65535u) ++row;
    return row;
}

void put_crc(std::uint8_t (&out)[kMaxOutputReport], std::uint32_t size) noexcept {
    // the Bluetooth transaction header of an output report, 0xA2, leads the sum
    constexpr std::uint8_t kHeader = 0xA2;
    const std::uint32_t crc = crc32(out, size - 4u, crc32(&kHeader, 1));
    for (std::uint32_t i = 0; i < 4; ++i) out[size - 4u + i] = static_cast<std::uint8_t>(crc >> (8u * i));
}

std::uint8_t motor_byte(std::uint16_t a) noexcept { return static_cast<std::uint8_t>(a >> 8); }

void put_axis(const Descriptor& desc, std::uint16_t usage, std::int32_t value, Report& out) noexcept {
    for (std::uint32_t i = 0; i < desc.axis_count; ++i) {
        if (desc.axes[i].usage != usage) continue;
        out.axes[i] = value;
        out.axis_mask |= 1u << i;
    }
}

}  // namespace

RumbleFamily rumble_family(std::uint16_t vendor, std::uint16_t product) noexcept {
    if (vendor == kVendorShapes) {
        for (const std::uint16_t p : kShapesFirst)
            if (p == product) return RumbleFamily::ShapesFirst;
        for (const std::uint16_t p : kShapesSecond)
            if (p == product) return RumbleFamily::ShapesSecond;
    }
    if (vendor == kVendorMirrored && product == kMirroredHd) return RumbleFamily::MirroredHd;
    return RumbleFamily::None;
}

Link link_of(std::string_view interface_path) noexcept {
    constexpr std::string_view kService = "00001124-0000-1000-8000-00805f9b34fb";
    for (std::size_t at = 0; at + kService.size() <= interface_path.size(); ++at) {
        std::size_t i = 0;
        while (i < kService.size()) {
            char c = interface_path[at + i];
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
            if (c != kService[i]) break;
            ++i;
        }
        if (i == kService.size()) return Link::Bluetooth;
    }
    return Link::Usb;
}

std::uint32_t output_report_size(RumbleFamily family, Link link) noexcept {
    switch (family) {
        case RumbleFamily::ShapesFirst: return link == Link::Bluetooth ? 78u : 32u;
        case RumbleFamily::ShapesSecond: return link == Link::Bluetooth ? 78u : 48u;
        case RumbleFamily::MirroredHd: return 12u;
        case RumbleFamily::None: break;
    }
    return 0;
}

bool rumble_reaches(const Descriptor& desc) noexcept {
    const std::uint32_t size = output_report_size(desc.rumble, desc.link);
    return size > 0 && desc.output_length >= size;
}

std::uint16_t amplitude(float strength) noexcept {
    const float s = strength > 0.0f ? (strength < 1.0f ? strength : 1.0f) : 0.0f;
    return core::saturate_cast<std::uint16_t>(std::round(s * 65535.0f));
}

std::uint32_t crc32(const std::uint8_t* data, std::size_t size, std::uint32_t crc) noexcept {
    std::uint32_t c = ~crc;
    for (std::size_t i = 0; i < size; ++i) {
        c ^= data[i];
        for (int bit = 0; bit < 8; ++bit) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
    }
    return ~c;
}

std::uint32_t shapes_first_report(Link link, Amplitudes a, std::uint8_t (&out)[kMaxOutputReport]) noexcept {
    std::memset(out, 0, sizeof out);
    const std::uint32_t size = output_report_size(RumbleFamily::ShapesFirst, link);
    // after the id (and on Bluetooth the HID and CRC flags and an audio byte): the valid flags, motors only, a reserved pair, light, heavy
    const std::uint32_t at = link == Link::Bluetooth ? 3u : 1u;
    out[0] = link == Link::Bluetooth ? 0x11 : 0x05;
    if (link == Link::Bluetooth) out[1] = 0xC4;  // HID data, CRC, an input report every 4 ms
    out[at] = 0x01;
    out[at + 3] = motor_byte(a.high);
    out[at + 4] = motor_byte(a.low);
    if (link == Link::Bluetooth) put_crc(out, size);
    return size;
}

std::uint32_t shapes_second_report(Link link, Amplitudes a, std::uint8_t (&out)[kMaxOutputReport]) noexcept {
    std::memset(out, 0, sizeof out);
    const std::uint32_t size = output_report_size(RumbleFamily::ShapesSecond, link);
    // after the id (and on Bluetooth the sequence byte and the tag 0x10): compatible vibration and haptics select, a second flag byte,
    // light, heavy; that mode plays twice as strong as the other families' motors, so each byte is halved
    const std::uint32_t at = link == Link::Bluetooth ? 3u : 1u;
    out[0] = link == Link::Bluetooth ? 0x31 : 0x02;
    if (link == Link::Bluetooth) out[2] = 0x10;
    out[at] = 0x03;
    out[at + 2] = static_cast<std::uint8_t>(motor_byte(a.high) >> 1);
    out[at + 3] = static_cast<std::uint8_t>(motor_byte(a.low) >> 1);
    if (link == Link::Bluetooth) put_crc(out, size);
    return size;
}

void mirrored_actuator(Amplitudes a, std::uint8_t (&out)[4]) noexcept {
    const std::uint32_t high = mirrored_row(a.high), low = mirrored_row(a.low);
    const auto high_amp = static_cast<std::uint8_t>(2u * high);
    const auto low_amp = static_cast<std::uint16_t>(((low & 1u) << 15) | (0x40u + low / 2u));
    out[0] = static_cast<std::uint8_t>(kHighBand & 0xFFu);
    out[1] = static_cast<std::uint8_t>(high_amp | ((kHighBand >> 8) & 0x01u));
    out[2] = static_cast<std::uint8_t>(kLowBand | ((low_amp >> 8) & 0x80u));
    out[3] = static_cast<std::uint8_t>(low_amp & 0xFFu);
}

std::uint32_t mirrored_rumble_report(Amplitudes a, std::uint8_t counter, std::uint8_t (&out)[kMaxOutputReport]) noexcept {
    std::memset(out, 0, sizeof out);
    out[0] = 0x10;
    out[1] = static_cast<std::uint8_t>(counter & 0x0Fu);
    std::uint8_t actuator[4];
    mirrored_actuator(a, actuator);
    std::memcpy(out + 2, actuator, 4);
    std::memcpy(out + 6, actuator, 4);
    return 10;
}

std::uint32_t mirrored_subcommand_report(Amplitudes a, std::uint8_t counter, std::uint8_t command, std::uint8_t argument, std::uint8_t (&out)[kMaxOutputReport]) noexcept {
    (void)mirrored_rumble_report(a, counter, out);
    out[0] = 0x01;
    out[10] = command;
    out[11] = argument;
    return 12;
}

std::uint32_t mirrored_usb_command(std::uint8_t command, std::uint8_t (&out)[kMaxOutputReport]) noexcept {
    std::memset(out, 0, sizeof out);
    out[0] = 0x80;
    out[1] = command;
    return 2;
}

std::uint32_t mirrored_setup_steps(Link link) noexcept { return static_cast<std::uint32_t>(link == Link::Usb ? std::size(kUsbSetup) : std::size(kBluetoothSetup)); }

std::uint32_t mirrored_reply(const std::uint8_t* data, std::size_t size) noexcept {
    // report 0x81 answers a USB command by its number; report 0x21 a subcommand, its acknowledge bit at 13 and its id at 14
    if (size >= 2 && data[0] == 0x81) return data[1] == kUsbHandshake ? kReplyHandshake : data[1] == kUsbHighSpeed ? kReplyHighSpeed : 0u;
    if (size >= 15 && data[0] == 0x21 && (data[13] & 0x80u) != 0)
        return data[14] == kSubcommandVibration ? kReplyVibration : data[14] == kSubcommandInputMode ? kReplyInputMode : 0u;
    return 0;
}

WriteOutcome write_outcome(bool completed, std::uint32_t written, std::uint32_t report_size, std::uint32_t buffer_size, std::uint32_t system_error) noexcept {
    if (completed) return written >= report_size && written <= buffer_size ? WriteOutcome::Written : WriteOutcome::Refused;
    // not connected, removed, general failure, aborted, not ready, a closed handle, cancelled after the wait
    constexpr std::uint32_t kGone[] = {1167u, 1617u, 31u, 995u, 21u, 6u, kWriteTimedOut};
    for (const std::uint32_t e : kGone)
        if (system_error == e) return WriteOutcome::Unreachable;
    return WriteOutcome::Refused;
}

WriteHealth::Next WriteHealth::after(WriteOutcome outcome, bool closing, std::int64_t& retry_ns) noexcept {
    constexpr std::uint32_t kRefusals = 3, kQuickRetries = 3, kUnreachableLimit = 20;
    constexpr std::int64_t kQuickNs = 10'000'000, kSlowNs = 500'000'000;
    retry_ns = kQuickNs;
    if (outcome == WriteOutcome::Written) {
        refused = 0;
        unreachable = 0;
        return Next::Go;
    }
    if (outcome == WriteOutcome::Refused) {
        unreachable = 0;
        return ++refused >= kRefusals ? Next::Refuse : Next::Retry;
    }
    refused = 0;
    ++unreachable;
    if (closing && unreachable >= kQuickRetries) return Next::Quiet;
    if (unreachable >= kUnreachableLimit) return Next::GiveUp;
    if (unreachable >= kQuickRetries) retry_ns = kSlowNs;
    return Next::Retry;
}

std::uint32_t RumbleChannel::next(Amplitudes wanted, std::int64_t now_ns, bool closing, std::uint8_t (&out)[kMaxOutputReport], std::int64_t& wake_ns) noexcept {
    wake_ns = kNoWake;
    pending_ = Pending::None;
    if (closing) wanted = Amplitudes{};
    const bool changed = !(wanted == sent);
    if (family == RumbleFamily::ShapesFirst || family == RumbleFamily::ShapesSecond) {
        if (!changed) return 0;
        pending_ = Pending::Rumble;
        pending_amplitudes_ = wanted;
        pending_counts_ = false;
        return family == RumbleFamily::ShapesFirst ? shapes_first_report(link, wanted, out) : shapes_second_report(link, wanted, out);
    }
    if (family != RumbleFamily::MirroredHd || failed) return 0;
    const std::uint32_t steps = mirrored_setup_steps(link);
    if (!closing && setup < steps && awaiting != 0) {
        if ((replies & awaiting) != 0) {
            ++setup;
            attempts = 0;
            awaiting = 0;
        } else if (now_ns - last_ns < kReplyWaitNs) {
            wake_ns = last_ns + kReplyWaitNs;
            return 0;
        } else if (attempts >= kReplyAttempts) {
            if (setup_step(link, setup).required) {
                failed = true;
                return 0;
            }
            ++setup;
            attempts = 0;
            awaiting = 0;
        }
    }
    const bool setting_up = !closing && setup < steps;
    const bool playing = sent.low != 0 || sent.high != 0;
    if (!setting_up && !changed && !playing) return 0;
    if (!setting_up && !changed && now_ns - last_ns < kMirroredRefreshNs) {
        wake_ns = last_ns + kMirroredRefreshNs;
        return 0;
    }
    if (wrote && now_ns - last_ns < kMirroredSpacingNs) {
        wake_ns = last_ns + kMirroredSpacingNs;
        return 0;
    }
    if (setting_up) {
        const Step& step = setup_step(link, setup);
        replies &= ~step.reply;
        pending_ = Pending::Setup;
        pending_counts_ = !step.usb_command;
        return step.usb_command ? mirrored_usb_command(step.command, out) : mirrored_subcommand_report(sent, counter, step.command, step.argument, out);
    }
    pending_ = Pending::Rumble;
    pending_amplitudes_ = wanted;
    pending_counts_ = true;
    return mirrored_rumble_report(wanted, counter, out);
}

void RumbleChannel::written(bool ok, std::int64_t now_ns) noexcept {
    const Pending was = pending_;
    pending_ = Pending::None;
    if (!ok || was == Pending::None) return;
    wrote = true;
    last_ns = now_ns;
    if (pending_counts_) counter = static_cast<std::uint8_t>((counter + 1u) & 0x0Fu);
    if (was == Pending::Rumble) {
        sent = pending_amplitudes_;
        return;
    }
    ++attempts;
    awaiting = setup_step(link, setup).reply;
    if (awaiting == 0) {
        ++setup;
        attempts = 0;
    }
}

bool vendor_report_id(const Descriptor& desc, std::uint8_t id) noexcept {
    switch (desc.rumble) {
        case RumbleFamily::ShapesFirst: return id == 0x11;
        case RumbleFamily::ShapesSecond: return id == 0x31;
        case RumbleFamily::MirroredHd: return id == 0x81 || id == 0x21;
        case RumbleFamily::None: break;
    }
    return false;
}

bool read_vendor_report(const Descriptor& desc, const std::uint8_t* data, std::size_t size, Report& out) noexcept {
    // the state after the id and its header: sticks, then the first family's hat and buttons before its triggers, the second's after them
    // both forms are 78 bytes with a CRC; the first family's says in its second byte whether it carries HID data
    std::size_t at = 0;
    if (desc.rumble == RumbleFamily::ShapesFirst && size >= 78 && data[0] == 0x11 && (data[1] & 0x80u) != 0) at = 3;
    else if (desc.rumble == RumbleFamily::ShapesSecond && size >= 78 && data[0] == 0x31) at = 2;
    else return false;
    if (!input_crc_holds(data)) return false;
    const std::uint8_t* s = data + at;
    const bool first = desc.rumble == RumbleFamily::ShapesFirst;
    const std::uint8_t* keys = first ? s + 4 : s + 7;
    out = Report{};
    out.axis_mask = 0;
    put_axis(desc, kUsageX, s[0], out);
    put_axis(desc, kUsageY, s[1], out);
    put_axis(desc, kUsageZ, s[2], out);
    put_axis(desc, kUsageRz, s[3], out);
    put_axis(desc, kUsageRx, first ? s[7] : s[4], out);
    put_axis(desc, kUsageRy, first ? s[8] : s[5], out);
    // the buttons follow the hat's four bits: fourteen on the first family, fifteen on the second
    const std::uint32_t bits = static_cast<std::uint32_t>(keys[0]) | (static_cast<std::uint32_t>(keys[1]) << 8) | (static_cast<std::uint32_t>(keys[2]) << 16);
    out.buttons = (bits >> 4) & (first ? 0x3FFFu : 0x7FFFu);
    out.has_hat = desc.has_hat;
    out.hat = static_cast<std::int32_t>(keys[0] & 0x0Fu);
    return true;
}

}  // namespace jage::platform::hid
