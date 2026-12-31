#pragma once
#include <algorithm>
#include <charconv>
#include <cstddef>
#include <string_view>

namespace jage::platform::crash_text {

// The limits of a record's text and the readers of its lines, for the server's record and the report (manual 04).
inline constexpr std::size_t kMaxFrames = 64, kMaxModules = 24, kNameBytes = 48, kIdBytes = 32, kIdentityBytes = 80, kProjectBytes = 96, kMaxLines = 32;
inline constexpr std::string_view kSignalNames[] = {"SIGSEGV", "SIGBUS", "SIGILL", "SIGFPE", "SIGABRT", "SIGTRAP", "SIGSYS"};

constexpr bool token_char(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '.' || c == '_' || c == '+' || c == '-';
}

inline bool token(std::string_view text, std::size_t limit) { return !text.empty() && text.size() <= limit && std::all_of(text.begin(), text.end(), token_char); }

inline bool hex_digits(std::string_view text) { return !text.empty() && text.find_first_not_of("0123456789abcdef") == std::string_view::npos; }

struct Lines {
    std::string_view text;
    bool next(std::string_view& line) {
        const std::size_t end = text.find('\n');
        if (end == std::string_view::npos) return false;
        line = text.substr(0, end);
        text.remove_prefix(end + 1);
        return true;
    }
};

// `key` and `count` fields with one blank between them; the last may hold blanks when `rest` is set
inline bool split(std::string_view line, std::string_view key, std::string_view* fields, std::size_t count, bool rest = false) {
    if (!line.starts_with(key) || line.size() <= key.size() || line[key.size()] != ' ') return false;
    line.remove_prefix(key.size() + 1);
    for (std::size_t i = 0; i < count; ++i) {
        const std::size_t space = i + 1 == count ? std::string_view::npos : line.find(' ');
        if (i + 1 < count && space == std::string_view::npos) return false;
        fields[i] = line.substr(0, space);
        if (fields[i].empty() && !(rest && i + 1 == count)) return false;
        if (space != std::string_view::npos) line.remove_prefix(space + 1);
    }
    return rest || fields[count - 1].find(' ') == std::string_view::npos;
}

template <typename T> bool number(std::string_view text, T& out, int base = 10) {
    if (base == 16) {
        if (!text.starts_with("0x") || !hex_digits(text.substr(2)) || text.size() > 18) return false;
        text.remove_prefix(2);
    }
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), out, base);
    return error == std::errc() && end == text.data() + text.size();
}

}  // namespace jage::platform::crash_text
