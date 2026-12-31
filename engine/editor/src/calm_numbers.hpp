#pragma once
// Numbers as a person reads them: no digit a 32 bit float does not carry, no rounding rest of a step.
#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>

#include "jage/core/json.hpp"

namespace jage::editor {
// a 32 bit field's number with the fewest digits that read back as the same float
[[nodiscard]] inline double tidy(double v) {
    const float f = static_cast<float>(v);
    return f == 0 ? 0.0 : std::isfinite(f) ? std::strtod(core::json::shortest_number(f).c_str(), nullptr) : v;
}
// a command stores a 32 bit field's number as the float's own digits (0.6000000238418579), a file as the short ones (0.6): the short ones
[[nodiscard]] inline double short_form(double v) { return static_cast<double>(static_cast<float>(v)) == v ? tidy(v) : v; }
// parts of a step below a millionth of its largest are rounding: such an axis stays as it is
inline void drop_noise(double* v) {
    const double most = std::max({std::fabs(v[0]), std::fabs(v[1]), std::fabs(v[2])});
    for (int i = 0; i < 3; ++i) if (std::fabs(v[i]) <= most * 1e-6) v[i] = 0;
}
// a number's text with `digits` significant digits; -0 is 0
[[nodiscard]] inline std::string calm_number(double v, int digits) {
    if (!std::isfinite(v)) return core::json::shortest_number(v);
    char buf[48];
    (void)std::snprintf(buf, sizeof buf, "%.*g", digits, v);
    const double shown = std::strtod(buf, nullptr);
    return shown == 0 ? "0" : core::json::shortest_number(shown);
}
// The text in at most `chars` characters: decimals go first and an ellipsis stands where digits are missing. The whole part is never cut:
// when it does not fit, the exponent form shows, and the ellipsis alone in the smallest box.
[[nodiscard]] inline std::string cut_number(const std::string& calm, std::size_t chars) {
    constexpr const char* kMore = "\xE2\x80\xA6";
    if (calm.size() <= chars || chars == 0) return calm;
    const auto part = [&](const std::string& digits, std::size_t keep, const std::string& exponent) {
        std::string out = digits.substr(0, keep);
        if (out.back() == '.') out.pop_back();
        return out + kMore + exponent;
    };
    std::string zeros;
    if (const std::size_t dot = calm.find('.'); dot != std::string::npos && calm.find('e') == std::string::npos && chars > dot) {
        const std::string out = part(calm, std::max(chars - 1, dot), {});
        if (out.find_first_of("123456789") != std::string::npos) return out;
        zeros = out;
    }
    char buf[48];
    const auto r = std::to_chars(buf, buf + sizeof buf, std::strtod(calm.c_str(), nullptr), std::chars_format::scientific);
    const std::string text(buf, r.ptr);
    const std::size_t e = text.find('e');
    if (e == std::string::npos) return calm;
    const std::string digits = text.substr(0, e), exponent = "e" + std::to_string(std::atoi(text.c_str() + e + 1));
    if (digits.size() + exponent.size() <= chars) return digits + exponent;
    const std::size_t first = digits[0] == '-' ? 2 : 1;
    if (chars >= first + 1 + exponent.size()) return part(digits, chars - 1 - exponent.size(), exponent);
    return zeros.empty() ? kMore : zeros;
}
// the text of a number that moves: always three decimals, so nothing jumps
[[nodiscard]] inline std::string moving_number(double v) {
    char buf[400];
    (void)std::snprintf(buf, sizeof buf, "%.3f", v);
    return std::string_view(buf) == "-0.000" ? "0.000" : buf;
}
}  // namespace jage::editor
