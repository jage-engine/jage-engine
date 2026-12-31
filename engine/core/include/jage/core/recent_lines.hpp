#pragma once
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/diagnostics.hpp"

namespace jage::core {

// The last diagnostics of this process for its crash record, cleaned of names and foreign paths as they come in (manual 02, "The last lines").

struct LineName {
    std::string_view text, shown;
};
struct LineRules {
    std::span<const LineName> folders;  // a path below `text` reads `shown` and the rest
    std::span<const LineName> words;    // people and machines, as whole words from three letters on
};

inline constexpr std::size_t kRecentLines = 32, kRecentLineBytes = 480, kRecentSubsystemBytes = 24;

// From now on emit keeps every line from Info on; a later call changes the rules for the lines after it.
void keep_recent_lines(const LineRules& rules);
void stop_recent_lines() noexcept;
// `name` as text may have it: its accents joined and apart, and each percent-encoded.
[[nodiscard]] std::vector<std::string> name_forms(std::string_view name);

// While one lives on a thread, that thread's lines are the game's own: counted, never kept. So is a line from a file outside the engine's sources.
class GameLineScope {
public:
    GameLineScope() noexcept;
    ~GameLineScope();
    GameLineScope(const GameLineScope&) = delete;
    GameLineScope& operator=(const GameLineScope&) = delete;

private:
    bool before_;
};

[[nodiscard]] bool in_game_line() noexcept;  // whether one lives on this thread

// While one lives on a thread, that thread's kept lines read `shown` for `text`: the name of a headset or a display ("Mara's AirPods").
struct RecentLineName {
    RecentLineName(std::string_view text, std::string_view shown) noexcept;
    ~RecentLineName();
    RecentLineName(const RecentLineName&) = delete;
    RecentLineName& operator=(const RecentLineName&) = delete;
    const LineName name;
    const RecentLineName* const before;
};

struct RecentLine {
    std::int64_t time_ns = 0;  // steady clock
    Severity severity = Severity::Info;
    std::size_t subsystem_size = 0, text_size = 0;
    char subsystem[kRecentSubsystemBytes] = {}, text[kRecentLineBytes] = {};
};
// Lines so far; the last kRecentLines of them, by number from 0, are read with recent_line. Both are async-signal-safe.
[[nodiscard]] std::uint64_t recent_line_count() noexcept;
// False for a line that is gone or being written.
[[nodiscard]] bool recent_line(std::uint64_t number, RecentLine& out) noexcept;
[[nodiscard]] std::uint64_t game_lines_left_out() noexcept;
[[nodiscard]] std::int64_t recent_lines_clock_ns() noexcept;

// `line` as a record keeps it, at most out.size() bytes; returns the bytes written.
std::size_t clean_line(std::string_view line, const LineRules& rules, std::span<char> out) noexcept;

namespace detail {
// `file`: the source that emits it, null for the engine's own
void keep_line(Severity severity, std::string_view subsystem, std::string_view message, const char* file = nullptr) noexcept;
}  // namespace detail

}  // namespace jage::core
