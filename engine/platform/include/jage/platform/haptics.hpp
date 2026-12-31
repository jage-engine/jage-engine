#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// The device's own haptics, a phone's vibrator or Taptic Engine (manual 04, "Device haptics"): Android and iOS; elsewhere NotSupported.
namespace jage::platform::haptics {

enum class Backend : std::uint8_t { System, Null };  // System: the platform's own; Null: records what it is asked, for tests
// Off: the system's touch-feedback setting is off, and a game's haptics follow it
enum class Status : std::uint8_t { Ok, NotSupported, Off, InvalidRequest };
enum class Kind : std::uint8_t { Impact, Selection, Notification, Vibrate };
enum class Impact : std::uint8_t { Light, Medium, Heavy };
enum class Notification : std::uint8_t { Success, Warning, Error };

[[nodiscard]] std::string_view status_name(Status s) noexcept;  // "ok", "not-supported", "off", "invalid-request"
[[nodiscard]] std::string_view kind_name(Kind k) noexcept;      // "impact", "selection", "notification", "vibrate"

inline constexpr std::uint32_t kMaxVibrateMs = 5000;

struct Availability {
    bool available = false;
    bool off = false;          // available, but the system's touch-feedback setting is off
    std::string_view backend;  // "android", "ios", "null", "none"
    std::string reason;        // why there is none, or why it is off; one line
};

// What a backend plays: style is the Impact or Notification as a number (0 for the others), ms the length of a Vibrate.
struct Play {
    Kind kind = Kind::Impact;
    std::uint8_t style = 0;
    std::uint32_t ms = 0;
};

// One thread at a time, the consumer (the frame thread or a tool's main thread); none of them waits for the device.
void select(Backend b);
[[nodiscard]] Backend selected() noexcept;
[[nodiscard]] Availability availability();
[[nodiscard]] Availability system_availability();  // the system backend's, whatever is selected (Capability::Haptics)
[[nodiscard]] Status impact(Impact strength);
[[nodiscard]] Status selection();  // the tick of a value that changed: a picker's step, a stamp
[[nodiscard]] Status notification(Notification type);
[[nodiscard]] Status vibrate(float seconds);  // more than 0, at most kMaxVibrateMs; else InvalidRequest
void shutdown();  // drops the system backend; a later call makes it again

// The check vibrate makes, without a backend: the length rounded to whole milliseconds, at least 1.
[[nodiscard]] Status check_vibrate(float seconds, std::uint32_t& ms, std::string& error);

}  // namespace jage::platform::haptics

namespace jage::platform::haptics::null_backend {  // tests and `Haptics.Null` of the C# surface

struct Config {
    bool available = true;
    bool off = false;
    std::string reason;  // why it is missing or off
};
void configure(const Config& c);  // also forgets what was played
inline constexpr std::size_t kMaxPlayed = 256;
[[nodiscard]] std::vector<Play> played();  // the last kMaxPlayed plays accepted while selected, oldest first

}  // namespace jage::platform::haptics::null_backend

JAGE_FP_STRICT_END
