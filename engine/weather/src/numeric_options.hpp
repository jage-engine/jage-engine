#pragma once
#include <cerrno>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::weather::detail {

template <typename T>
bool parse_number(std::string_view text, T& out) {
    if (text.empty() || text.find_first_not_of("0123456789+-.eE") != std::string_view::npos) return false;
    const std::string s(text);
    char* end = nullptr;
    errno = 0;
    const double value = std::strtod(s.c_str(), &end);
    if (end != s.c_str() + s.size() || errno == ERANGE || !std::isfinite(value)) return false;
    if constexpr (std::is_integral_v<T>) {
        // Keep all digits of a seed beyond the exact integer range of a double.
        if (text.front() == '+') text.remove_prefix(1);
        const char* last = text.data() + text.size();
        const auto result = std::from_chars(text.data(), last, out);
        return result.ec == std::errc{} && result.ptr == last;
    } else {
        if (std::abs(value) > static_cast<double>(std::numeric_limits<T>::max())) return false;
        out = static_cast<T>(value);
        return value == 0 || out != 0;
    }
}

struct NumericOptions {
    std::span<const std::string_view> args;

    std::string_view value(std::string_view name, std::string_view fallback) const {
        for (std::size_t i = 0; i < args.size(); ++i)
            if (args[i] == name) return i + 1 < args.size() ? args[i + 1] : std::string_view{};
        return fallback;
    }

    template <typename T>
    bool read(const char* name, T& out) const {
        for (std::size_t i = 0; i < args.size(); ++i) {
            if (args[i] != name) continue;
            if (i + 1 < args.size() && parse_number(args[i + 1], out)) return true;
            std::printf("%s takes a number\n", name);
            return false;
        }
        return true;
    }
};

}  // namespace jage::weather::detail

JAGE_FP_STRICT_END
