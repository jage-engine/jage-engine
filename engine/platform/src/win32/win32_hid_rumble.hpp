#pragma once
// Rumble of the HID pads XInput does not drive: their output reports, built from the motor strengths, and their own input reports (manual 04, "Rumble through HID output reports"); no <windows.h> needed.
#include <cstddef>
#include <cstdint>
#include <string_view>

#include "jage/core/fp_strict.hpp"
#include "win32_hid_gamepad.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::platform::hid {

inline constexpr std::uint32_t kMaxOutputReport = 78;
inline constexpr std::int64_t kNoWake = INT64_MAX;
// the mirrored pad drops reports that come closer than this, and its motors stop unless a report repeats within the refresh
inline constexpr std::int64_t kMirroredSpacingNs = 30'000'000, kMirroredRefreshNs = 50'000'000;

// The heavy (low) and the light (high) motor, 0 to 65535.
struct Amplitudes {
    std::uint16_t low = 0, high = 0;
    friend bool operator==(const Amplitudes&, const Amplitudes&) = default;
};

[[nodiscard]] RumbleFamily rumble_family(std::uint16_t vendor, std::uint16_t product) noexcept;
// Bluetooth when the interface path names the HID service of Bluetooth classic, else USB.
[[nodiscard]] Link link_of(std::string_view interface_path) noexcept;
// The length of the longest report the family takes on the link, 0 for a pad without one.
[[nodiscard]] std::uint32_t output_report_size(RumbleFamily family, Link link) noexcept;
// The pad has a known output report and the system writes one that long.
[[nodiscard]] bool rumble_reaches(const Descriptor& desc) noexcept;
// A strength of 0 to 1, clamped, in 65536 steps.
[[nodiscard]] std::uint16_t amplitude(float strength) noexcept;
// CRC-32 (reflected, polynomial 0xEDB88320) continued from `crc`, the result of the bytes before.
[[nodiscard]] std::uint32_t crc32(const std::uint8_t* data, std::size_t size, std::uint32_t crc = 0) noexcept;

// Each writes the report with its id into `out` and returns its length.
std::uint32_t shapes_first_report(Link link, Amplitudes a, std::uint8_t (&out)[kMaxOutputReport]) noexcept;
std::uint32_t shapes_second_report(Link link, Amplitudes a, std::uint8_t (&out)[kMaxOutputReport]) noexcept;
// One actuator's four bytes: the high band at 320 Hz with the light motor's strength, the low band at 160 Hz with the heavy one's.
void mirrored_actuator(Amplitudes a, std::uint8_t (&out)[4]) noexcept;
std::uint32_t mirrored_rumble_report(Amplitudes a, std::uint8_t counter, std::uint8_t (&out)[kMaxOutputReport]) noexcept;
std::uint32_t mirrored_subcommand_report(Amplitudes a, std::uint8_t counter, std::uint8_t command, std::uint8_t argument, std::uint8_t (&out)[kMaxOutputReport]) noexcept;
std::uint32_t mirrored_usb_command(std::uint8_t command, std::uint8_t (&out)[kMaxOutputReport]) noexcept;
// The mirrored pad's setup after it arrives, SDL's order: over USB handshake, high speed, handshake, USB only; on both links the
// motors on and the simple input report; over USB USB only again. Each but USB only waits for its reply.
[[nodiscard]] std::uint32_t mirrored_setup_steps(Link link) noexcept;
inline constexpr std::uint32_t kReplyHandshake = 1u << 0, kReplyHighSpeed = 1u << 1, kReplyVibration = 1u << 2, kReplyInputMode = 1u << 3;
// The setup reply an input report of the mirrored pad carries as its bit above, 0 for none.
[[nodiscard]] std::uint32_t mirrored_reply(const std::uint8_t* data, std::size_t size) noexcept;
inline constexpr std::int64_t kReplyWaitNs = 100'000'000;
inline constexpr std::uint32_t kReplyAttempts = 5;

// What one write says of the pad: the report reached it, the pad refuses such reports, or it is out of reach at the moment
// (removed, asleep, a write the writer cancelled), which is no refusal.
enum class WriteOutcome : std::uint8_t { Written, Refused, Unreachable };
inline constexpr std::uint32_t kWriteTimedOut = 0xFFFFFFFFu;  // the system error of a write the writer cancelled
[[nodiscard]] WriteOutcome write_outcome(bool completed, std::uint32_t written, std::uint32_t report_size, std::uint32_t buffer_size, std::uint32_t system_error) noexcept;

// What the writer does after a write to one pad, from the failures in a row.
struct WriteHealth {
    enum class Next : std::uint8_t { Go, Retry, Quiet, GiveUp, Refuse };
    std::uint32_t refused = 0;
    std::uint32_t unreachable = 0;
    // Go: the next report; Retry: the same one again after `retry_ns`; Quiet: this pad takes nothing more and says nothing;
    // GiveUp: it says rumble false while it stays; Refuse: that too, and so does the same pad when it comes back.
    Next after(WriteOutcome outcome, bool closing, std::int64_t& retry_ns) noexcept;
};

// What the writer sends to one pad: the reports due when the wanted strengths change, paced as the family needs.
struct RumbleChannel {
    RumbleFamily family = RumbleFamily::None;
    Link link = Link::Usb;
    std::uint32_t setup = 0;     // setup steps done
    std::uint32_t attempts = 0;  // writes of the current step
    std::uint32_t awaiting = 0;  // the reply bit the current step waits for
    std::uint32_t replies = 0;   // reply bits arrived
    bool failed = false;         // a setup step the pad needs got no reply
    std::uint8_t counter = 0;    // the mirrored pad's packet number, 0 to 15
    Amplitudes sent;
    bool wrote = false;
    std::int64_t last_ns = 0;
    // The report due at `now_ns` and its length, 0 for none; `wake_ns` is when to ask again without a change, kNoWake for never.
    // Closing skips what is left of the setup and stops the motors. Nothing counts as sent before written() says so.
    std::uint32_t next(Amplitudes wanted, std::int64_t now_ns, bool closing, std::uint8_t (&out)[kMaxOutputReport], std::int64_t& wake_ns) noexcept;
    // The report next() returned reached the system, or not: a report that did not is due again.
    void written(bool ok, std::int64_t now_ns) noexcept;

private:
    enum class Pending : std::uint8_t { None, Setup, Rumble };
    Pending pending_ = Pending::None;
    Amplitudes pending_amplitudes_;
    bool pending_counts_ = false;
};

// A report a pad of the two shapes families sends in its own form once it took a Bluetooth output report, read into the fields
// its descriptor names for its first report; false for every other report, one without HID data and one whose CRC fails.
bool read_vendor_report(const Descriptor& desc, const std::uint8_t* data, std::size_t size, Report& out) noexcept;
// A report id only the pad's own forms and setup replies use: dropped when not read, never read through the descriptor.
[[nodiscard]] bool vendor_report_id(const Descriptor& desc, std::uint8_t id) noexcept;

}  // namespace jage::platform::hid

JAGE_FP_STRICT_END
