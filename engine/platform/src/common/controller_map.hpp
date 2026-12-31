#pragma once
// Controller mappings (manual 04, "Controller mappings"): a pad's raw buttons, axes and hat onto GamepadState, from the tree's table and a project's rows.
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include "jage/platform/window.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::platform::controller_map {

// The backend a row is for; Any is a project row without one.
enum class Host : std::uint8_t { Linux, Windows, Android, Any };

inline constexpr std::uint32_t kMaxRawButtons = 64, kMaxRawAxes = 16;
inline constexpr std::uint8_t kHatUp = 1, kHatRight = 2, kHatDown = 4, kHatLeft = 8;

// What a backend reads from a device before any mapping: the order of buttons and axes is the backend's (manual 04).
struct RawPad {
    std::uint64_t buttons = 0;     // bit i: raw button i is down
    float axes[kMaxRawAxes] = {};  // -1 to 1 over the device's range, a stick's y positive towards the player
    std::uint8_t axis_count = kMaxRawAxes;  // the device's raw axes: a source that names one past them is never pressed
    std::uint64_t absent_axes = 0;  // bit i: raw axis i has no value yet and is never pressed
    std::uint8_t hat = 0;          // kHatUp | kHatRight | kHatDown | kHatLeft
};

struct Source {
    enum class Kind : std::uint8_t { None, Button, Axis, AxisPositive, AxisNegative, Hat };
    Kind kind = Kind::None;
    std::uint8_t index = 0;  // the button or axis; a hat's direction bits
    bool invert = false;
};

struct Mapping {
    Source buttons[static_cast<int>(GamepadButton::Count)];
    Source axes[static_cast<int>(GamepadAxis::Count)];
    Source halves[4][2];  // a stick axis made of two sources: [LeftX..RightY][positive, negative]
};

// What names a device in the community's rows: the fields of its 16-byte id, each low byte first (manual 04, "Controller mappings").
struct DeviceId {
    Host host = Host::Any;
    std::uint16_t bus = 0;      // bytes 0, 1: 3 USB, 5 Bluetooth
    std::uint16_t vendor = 0;   // bytes 4, 5
    std::uint16_t product = 0;  // bytes 8, 9
    std::uint16_t version = 0;  // bytes 12, 13; on Android the mask of the buttons the device has
    std::uint16_t tail = 0;     // bytes 14, 15; on Android the mask of its axes
    std::uint16_t crc = 0;      // crc16 of the device's name, compared with a row's crc: field only
};

// Where a device's row came from. Exact: a project row in the engine's form, or a community row equal in all 16 bytes.
enum class Found : std::uint8_t { None, Database, Project, ProjectExact };

// "a:b0,leftx:a0,lefttrigger:+a2,dpup:h0.1,+lefty:b12": false for a value a known name cannot take or a text that binds nothing.
// With `beyond`, a binding to a button past kMaxRawButtons is left out and counted there; without it such a row is refused.
[[nodiscard]] bool parse_bindings(std::string_view text, Mapping& out, std::uint32_t* beyond = nullptr) noexcept;
// The 16 bytes of the device's id as the community's rows write them, bytes 2 and 3 zero.
void guid_of(const DeviceId& id, std::uint8_t out[16]) noexcept;
// The check sum the rows' crc: field holds (CRC-16 with the polynomial 0xA001, start 0).
[[nodiscard]] std::uint16_t crc16(std::string_view text) noexcept;
// The row of a device: the project's rows, the newest first, then the database. A row equal in all 16 bytes wins over one equal but for the version.
[[nodiscard]] Found find(const DeviceId& id, Mapping& out) noexcept;
// True for a pad under test that its backend's own translation reads: only an exact project row replaces that.
[[nodiscard]] bool reads_built_in(const DeviceId& id) noexcept;
// Writes every button and axis of `out`; `connected` stays.
void apply(const Mapping& mapping, const RawPad& raw, GamepadState& out) noexcept;
// Replaces the project's rows; returns how many it took and names the first line it refused in `issue`.
std::size_t set_project_rows(std::string_view text, std::string& issue);
// The text the project's rows were last read from.
[[nodiscard]] std::string project_text();
// Counts the changes of the project's rows: a backend that sees it move looks its pads' rows up again.
[[nodiscard]] std::uint64_t generation() noexcept;

// The pinned database file as it was fetched; empty in a build that carries none.
[[nodiscard]] std::string_view database() noexcept;
struct DatabaseCensus {
    std::size_t rows = 0;        // lines that are neither empty nor a comment
    std::size_t standard = 0;    // rows of a backend of this tree whose id has the bus, vendor, product form
    std::size_t unreadable = 0;  // of those, rows whose bindings parse_bindings refuses
    std::size_t beyond = 0;      // bindings of those rows to a button past kMaxRawButtons, which are left out
    std::size_t repeated = 0;    // of those, rows whose id and backend an earlier row has
    std::size_t first_issue = 0; // the line of the first unreadable or repeated row, from 1
};
[[nodiscard]] DatabaseCensus census_database();

}  // namespace jage::platform::controller_map

JAGE_FP_STRICT_END
