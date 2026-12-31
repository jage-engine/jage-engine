// The number and date format rows of the ABI table (manual 12, "Number and date formats"): jage::text's formatter in every profile.
#include <cstring>
#include <string>
#include <string_view>

#include "jage/scripting/abi.h"
#include "jage/scripting/scripting.hpp"
#include "jage/text/format.hpp"

namespace jage::scripting {
namespace {

namespace t = text;

constexpr std::uint32_t kBadFormat = 0xFFFFFFFFu, kBadDate = 0xFFFFFFFEu;

std::string_view view(const char* text, std::uint32_t length) { return text != nullptr ? std::string_view(text, length) : std::string_view(); }

// Without localisation there is no language in effect: the invariant row.
std::uint32_t no_language(char*, std::uint32_t) { return 0; }

const t::LanguageFormat& row(const char* language, std::uint32_t length) {
    if (language != nullptr && length != 0) return t::language_format(std::string_view(language, length));
    char code[64];
    const std::uint32_t n = api().text_format_language(code, sizeof code);
    return n != 0 && n <= sizeof code ? t::language_format(std::string_view(code, n)) : t::invariant_format();
}

// Formats into a local buffer first, so a caller's too-small buffer stays untouched and nothing is allocated.
template <typename F> std::uint32_t answer(F&& format, std::string_view pattern, char* out, std::uint32_t capacity) {
    char local[1024];
    t::FormatResult r = format(std::span<char>(local));
    if (r.error == t::FormatError::BadFormat) { (void)t::report_refused_format(pattern, "C# format"); return kBadFormat; }
    if (r.error == t::FormatError::BadDate) return kBadDate;
    if (r.error == t::FormatError::TooSmall) {
        if (out == nullptr || capacity < r.length) return static_cast<std::uint32_t>(r.length);
        r = format(std::span<char>(out, capacity));
        return static_cast<std::uint32_t>(r.length);
    }
    if (out != nullptr && r.length <= capacity) std::memcpy(out, local, r.length);
    return static_cast<std::uint32_t>(r.length);
}

std::uint32_t format_integer(const char* language, std::uint32_t ln, std::int64_t value, const char* format, std::uint32_t fn, char* out, std::uint32_t capacity) {
    const t::LanguageFormat& r = row(language, ln);
    const std::string_view f = view(format, fn);
    return answer([&](std::span<char> s) { return t::format_number(r, value, f, s); }, f, out, capacity);
}
std::uint32_t format_unsigned(const char* language, std::uint32_t ln, std::uint64_t value, const char* format, std::uint32_t fn, char* out, std::uint32_t capacity) {
    const t::LanguageFormat& r = row(language, ln);
    const std::string_view f = view(format, fn);
    return answer([&](std::span<char> s) { return t::format_number(r, value, f, s); }, f, out, capacity);
}
std::uint32_t format_double(const char* language, std::uint32_t ln, double value, const char* format, std::uint32_t fn, char* out, std::uint32_t capacity) {
    const t::LanguageFormat& r = row(language, ln);
    const std::string_view f = view(format, fn);
    return answer([&](std::span<char> s) { return t::format_number(r, value, f, s); }, f, out, capacity);
}
std::uint32_t format_single(const char* language, std::uint32_t ln, float value, const char* format, std::uint32_t fn, char* out, std::uint32_t capacity) {
    const t::LanguageFormat& r = row(language, ln);
    const std::string_view f = view(format, fn);
    return answer([&](std::span<char> s) { return t::format_number(r, value, f, s); }, f, out, capacity);
}
std::uint32_t format_date(const char* language, std::uint32_t ln, std::int32_t year, std::uint32_t month, std::uint32_t day, std::uint32_t hour, std::uint32_t minute, std::uint32_t second,
                          const char* format, std::uint32_t fn, char* out, std::uint32_t capacity) {
    if (month > 255 || day > 255 || hour > 255 || minute > 255 || second > 255) return kBadDate;
    const t::CivilTime when{year, static_cast<std::uint8_t>(month), static_cast<std::uint8_t>(day), static_cast<std::uint8_t>(hour), static_cast<std::uint8_t>(minute), static_cast<std::uint8_t>(second)};
    const t::LanguageFormat& r = row(language, ln);
    const std::string_view f = view(format, fn);
    return answer([&](std::span<char> s) { return t::format_date(r, when, f, s); }, f, out, capacity);
}

}  // namespace

void fill_text_format_rows(JageApi& table) {
    table.text_format_integer = &format_integer;
    table.text_format_unsigned = &format_unsigned;
    table.text_format_double = &format_double;
    table.text_format_single = &format_single;
    table.text_format_date = &format_date;
    table.text_format_language = &no_language;
}

}  // namespace jage::scripting
