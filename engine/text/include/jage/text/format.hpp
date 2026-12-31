#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// Numbers and Gregorian dates per language in .NET's format strings (manual 12, "Number and date formats").
namespace jage::text {

struct NumberSymbols {
    std::string_view decimal, group, minus, plus, percent, per_mille, nan, infinity;  // UTF-8, CLDR latn symbols
    std::uint8_t primary_group = 3, secondary_group = 3, decimals = 3;                // decimals: N and F without digits
};

struct CalendarNames {
    std::array<std::string_view, 12> months, months_abbreviated;                    // stand-alone: no d or dd near the month
    std::array<std::string_view, 12> months_genitive, months_abbreviated_genitive;  // format context
    std::array<std::string_view, 7> days, days_abbreviated;                         // Sunday first
    std::string_view am, pm, date_separator, time_separator;
    std::string_view short_date, short_time;  // in .NET's letters
    std::int16_t year_offset = 0;             // th: the Buddhist era, as .NET's th culture counts
};

struct LanguageFormat {
    std::string_view code;  // empty for the invariant row
    NumberSymbols number;
    CalendarNames calendar;
};

// The closest row by language_match_score (the base row on a tie, a Spanish region by its decimal sign), else the invariant row; static storage.
[[nodiscard]] const LanguageFormat& language_format(std::string_view code) noexcept;
[[nodiscard]] const LanguageFormat& invariant_format() noexcept;
[[nodiscard]] std::span<const LanguageFormat> language_formats() noexcept;  // the 31 Steam languages, sorted by code

enum class FormatError : std::uint8_t { None = 0, BadFormat, BadDate, TooSmall };
struct FormatResult {
    std::size_t length = 0;  // TooSmall: the size needed
    FormatError error = FormatError::None;
};
struct CivilTime {
    std::int32_t year = 1;
    std::uint8_t month = 1, day = 1, hour = 0, minute = 0, second = 0;
};

// The span calls allocate nothing; on TooSmall the bytes in out are unspecified.
[[nodiscard]] FormatResult format_number(const LanguageFormat& language, std::int64_t value, std::string_view format, std::span<char> out) noexcept;
[[nodiscard]] FormatResult format_number(const LanguageFormat& language, std::uint64_t value, std::string_view format, std::span<char> out) noexcept;
[[nodiscard]] FormatResult format_number(const LanguageFormat& language, double value, std::string_view format, std::span<char> out) noexcept;
[[nodiscard]] FormatResult format_number(const LanguageFormat& language, float value, std::string_view format, std::span<char> out) noexcept;
[[nodiscard]] FormatResult format_date(const LanguageFormat& language, const CivilTime& when, std::string_view format, std::span<char> out) noexcept;

// Owning conveniences; false on BadFormat or BadDate, out then empty.
[[nodiscard]] bool format_number(std::string_view language, std::int64_t value, std::string_view format, std::string& out);
[[nodiscard]] bool format_number(std::string_view language, std::uint64_t value, std::string_view format, std::string& out);
[[nodiscard]] bool format_number(std::string_view language, double value, std::string_view format, std::string& out);
[[nodiscard]] bool format_number(std::string_view language, float value, std::string_view format, std::string& out);
[[nodiscard]] bool format_date(std::string_view language, const CivilTime& when, std::string_view format, std::string& out);

// Whether a number format prints the number: a standard form, or a pattern with an unquoted 0 or #.
[[nodiscard]] bool format_prints_digits(std::string_view format) noexcept;

// One Warning (subsystem text) per refused format string, for the first 256 of them; any thread. True when this call reported it.
bool report_refused_format(std::string_view format, std::string_view where);

}  // namespace jage::text

JAGE_FP_STRICT_END
