#include "jage/text/format.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstring>
#include <mutex>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/text/language.hpp"

namespace jage::text {
namespace data {
extern const LanguageFormat kInvariantFormat;
extern const LanguageFormat kLanguageFormats[];
extern const std::size_t kLanguageFormatCount;
}  // namespace data

namespace {

// Writes what fits and counts everything, so a too-small span still learns the size it needs.
class Out {
public:
    explicit Out(std::span<char> buffer) noexcept : buffer_(buffer) {}
    void put(char c) noexcept {
        if (size_ < buffer_.size()) buffer_[size_] = c;
        ++size_;
    }
    void put(std::string_view s) noexcept {
        if (size_ < buffer_.size()) std::memcpy(buffer_.data() + size_, s.data(), std::min(s.size(), buffer_.size() - size_));
        size_ += s.size();
    }
    void put_front(std::string_view s) noexcept {
        const std::size_t cap = buffer_.size();
        const std::size_t end = std::min(size_ + s.size(), cap);
        for (std::size_t i = end; i > s.size(); --i) buffer_[i - 1] = buffer_[i - 1 - s.size()];
        std::memcpy(buffer_.data(), s.data(), std::min(s.size(), cap));
        size_ += s.size();
    }
    [[nodiscard]] std::size_t size() const noexcept { return size_; }
    [[nodiscard]] FormatResult result() const noexcept { return {size_, size_ > buffer_.size() ? FormatError::TooSmall : FormatError::None}; }

private:
    std::span<char> buffer_;
    std::size_t size_ = 0;
};

constexpr FormatResult kBad{0, FormatError::BadFormat};

// A value as .NET's number buffer holds it: 0.d1d2... times 10^scale, no trailing zeros; count 0 is zero.
struct Decimal {
    char digits[24] = {};
    int count = 0, scale = 0;
    bool negative = false, floating = false;
};

Decimal from_integer(bool negative, std::uint64_t m) noexcept {
    Decimal d;
    d.negative = negative;
    char tmp[24];
    int n = 0;
    while (m != 0) { tmp[n++] = static_cast<char>('0' + m % 10); m /= 10; }
    d.scale = n;
    for (int i = 0; i < n; ++i) d.digits[i] = tmp[n - 1 - i];
    d.count = n;
    while (d.count > 0 && d.digits[d.count - 1] == '0') --d.count;
    return d;
}

// Significant digits of a finite float or double from to_chars scientific text ("d.ddde+XX").
template <typename T> Decimal from_floating(T v, int precision) noexcept {
    Decimal d;
    d.floating = true;
    d.negative = std::signbit(v);
    if (v == 0) return d;
    char text[64];
    const T magnitude = std::fabs(v);
    const auto r = precision < 0 ? std::to_chars(text, text + sizeof text, magnitude, std::chars_format::scientific)
                                 : std::to_chars(text, text + sizeof text, magnitude, std::chars_format::scientific, precision);
    const std::string_view s(text, static_cast<std::size_t>(r.ptr - text));
    const std::size_t e = s.find('e');
    for (std::size_t i = 0; i < e && d.count < 20; ++i) if (s[i] != '.') d.digits[d.count++] = s[i];
    int exponent = 0;
    (void)std::from_chars(s.data() + e + (s[e + 1] == '+' ? 2 : 1), s.data() + s.size(), exponent);
    d.scale = exponent + 1;
    while (d.count > 0 && d.digits[d.count - 1] == '0') --d.count;
    return d;
}

// .NET's RoundNumber for a custom format: keep pos digits, half away from zero on the digit string.
void round_digits(Decimal& d, int pos) noexcept {
    int i = 0;
    while (i < pos && i < d.count) ++i;
    if (i == pos && i < d.count && d.digits[i] >= '5') {
        while (i > 0 && d.digits[i - 1] == '9') --i;
        if (i > 0) ++d.digits[i - 1];
        else { ++d.scale; d.digits[0] = '1'; i = 1; }
    } else {
        while (i > 0 && d.digits[i - 1] == '0') --i;
    }
    if (i == 0) {
        if (!d.floating) d.negative = false;
        d.scale = 0;
    }
    d.count = i;
}

bool is_group_boundary(const NumberSymbols& s, std::size_t from_right) noexcept {
    if (s.primary_group == 0 || from_right < s.primary_group) return false;
    if (from_right == s.primary_group) return true;
    return s.secondary_group != 0 && (from_right - s.primary_group) % s.secondary_group == 0;
}

// The integer digits with the language's groups, then the fraction.
void put_fixed(Out& out, const NumberSymbols& s, bool negative, std::string_view integer, std::string_view fraction, bool grouped) noexcept {
    if (negative) out.put(s.minus);
    for (std::size_t i = 0; i < integer.size(); ++i) {
        out.put(integer[i]);
        if (grouped && i + 1 < integer.size() && is_group_boundary(s, integer.size() - 1 - i)) out.put(s.group);
    }
    if (!fraction.empty()) { out.put(s.decimal); out.put(fraction); }
}

struct Standard {
    char letter = 0;  // 'N', 'F', 'G'; 0 for a custom pattern
    int digits = -1;  // -1: none given
    bool valid = true;
};

// .NET reads a letter followed by digits only as a standard format; anything longer is a custom pattern.
Standard parse_standard(std::string_view f) noexcept {
    Standard st;
    if (f.empty()) { st.letter = 'G'; return st; }
    const char c = f[0];
    if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'))) return st;
    for (std::size_t i = 1; i < f.size(); ++i) if (f[i] < '0' || f[i] > '9') return st;
    if (f.size() > 1) {
        if (f.size() > 3) { st.letter = 'X'; st.valid = false; return st; }
        st.digits = 0;
        for (std::size_t i = 1; i < f.size(); ++i) st.digits = st.digits * 10 + (f[i] - '0');
    }
    const char u = static_cast<char>(c >= 'a' ? c - 32 : c);
    st.letter = u;
    st.valid = (u == 'N' || u == 'F') ? st.digits <= 20 : (u == 'G' && st.digits < 0);
    return st;
}

bool put_special(Out& out, const NumberSymbols& s, double v) noexcept {
    if (std::isnan(v)) { out.put(s.nan); return true; }
    if (std::isinf(v)) { if (v < 0) out.put(s.minus); out.put(s.infinity); return true; }
    return false;
}

// .NET's general form of the shortest round-trip digits: fixed while -5 < exponent < max(digits, limit), else d.dddE+XX.
void put_general(Out& out, const NumberSymbols& s, const Decimal& d, int limit) noexcept {
    if (d.negative) out.put(s.minus);
    if (d.count == 0) { out.put('0'); return; }
    const int scale = d.scale;
    if (scale > std::max(d.count, limit) || scale < -3) {
        out.put(d.digits[0]);
        if (d.count > 1) { out.put(s.decimal); out.put(std::string_view(d.digits + 1, static_cast<std::size_t>(d.count - 1))); }
        out.put('E');
        int e = scale - 1;
        if (e < 0) { out.put(s.minus); e = -e; } else out.put(s.plus);
        char exp[8];
        const auto r = std::to_chars(exp, exp + sizeof exp, e);
        if (r.ptr - exp < 2) out.put('0');
        out.put(std::string_view(exp, static_cast<std::size_t>(r.ptr - exp)));
        return;
    }
    if (scale <= 0) {
        out.put('0');
        out.put(s.decimal);
        for (int i = scale; i < 0; ++i) out.put('0');
        out.put(std::string_view(d.digits, static_cast<std::size_t>(d.count)));
        return;
    }
    for (int i = 0; i < scale; ++i) out.put(i < d.count ? d.digits[i] : '0');
    if (d.count > scale) { out.put(s.decimal); out.put(std::string_view(d.digits + scale, static_cast<std::size_t>(d.count - scale))); }
}

// The start of section k (0, 1, 2) as .NET's FindSection: 0 when it is absent or empty.
std::size_t find_section(std::string_view f, int k) noexcept {
    if (k == 0) return 0;
    std::size_t i = 0;
    while (i < f.size()) {
        const char c = f[i++];
        if (c == '\'' || c == '"') { while (i < f.size() && f[i++] != c) {} }
        else if (c == '\\') { if (i < f.size()) ++i; }
        else if (c == ';') {
            if (--k != 0) continue;
            return i < f.size() && f[i] != ';' ? i : 0;
        }
    }
    return 0;
}

// A custom numeric pattern (manual 12): .NET's sections, placeholders, grouping, scaling and literals.
FormatResult put_custom(Out& out, const NumberSymbols& s, Decimal d, std::string_view f) noexcept {
    std::size_t section = find_section(f, d.count == 0 ? 2 : d.negative ? 1 : 0);
    int digit_count = 0, decimal_pos = -1, first_digit = 0x7FFFFFFF, last_digit = 0, thousand_pos = -1, thousand_count = 0;
    bool thousand_seps = false;
    while (true) {
        digit_count = 0; decimal_pos = -1; first_digit = 0x7FFFFFFF; last_digit = 0; thousand_pos = -1; thousand_count = 0;
        thousand_seps = false;
        int scale_adjust = 0;
        std::size_t i = section;
        while (i < f.size() && f[i] != ';') {
            const char c = f[i++];
            switch (c) {
                case '#': ++digit_count; break;
                case '0': if (first_digit == 0x7FFFFFFF) first_digit = digit_count; ++digit_count; last_digit = digit_count; break;
                case '.': if (decimal_pos < 0) decimal_pos = digit_count; break;
                case ',':
                    if (digit_count > 0 && decimal_pos < 0) {
                        if (thousand_pos >= 0) {
                            if (thousand_pos == digit_count) { ++thousand_count; break; }
                            thousand_seps = true;
                        }
                        thousand_pos = digit_count;
                        thousand_count = 1;
                    }
                    break;
                case '%': scale_adjust += 2; break;
                case '\'': case '"': while (i < f.size() && f[i++] != c) {} break;
                case '\\': if (i < f.size()) ++i; break;
                case 'E': case 'e':
                    if ((i < f.size() && f[i] == '0') || (i + 1 < f.size() && (f[i] == '+' || f[i] == '-') && f[i + 1] == '0')) return kBad;
                    break;
                default:
                    if (static_cast<unsigned char>(c) == 0xE2 && i + 1 < f.size() && static_cast<unsigned char>(f[i]) == 0x80 && static_cast<unsigned char>(f[i + 1]) == 0xB0) {
                        scale_adjust += 3;
                        i += 2;
                    }
                    break;
            }
        }
        if (decimal_pos < 0) decimal_pos = digit_count;
        if (thousand_pos >= 0) {
            if (thousand_pos == decimal_pos) scale_adjust -= thousand_count * 3;
            else thousand_seps = true;
        }
        if (d.count != 0) {
            d.scale += scale_adjust;
            round_digits(d, d.scale + digit_count - decimal_pos);
            if (d.count == 0) {
                const std::size_t zero = find_section(f, 2);
                if (zero != section) { section = zero; continue; }
            }
        } else {
            if (!d.floating) d.negative = false;
            d.scale = 0;
        }
        break;
    }
    first_digit = first_digit < decimal_pos ? decimal_pos - first_digit : 0;
    last_digit = last_digit > decimal_pos ? decimal_pos - last_digit : 0;
    int dig_pos = std::max(d.scale, decimal_pos);
    int adjust = d.scale - decimal_pos;
    // group boundaries, highest first, as .NET precomputes them
    std::int16_t seps[400];
    int sep_count = -1;
    if (thousand_seps && !s.group.empty() && s.primary_group != 0) {
        int total = s.primary_group, size = s.primary_group;
        const int digits_out = dig_pos + (adjust < 0 ? adjust : 0);
        const int needed = std::max(first_digit, digits_out);
        while (needed > total && size != 0 && sep_count + 1 < 400) {
            seps[++sep_count] = static_cast<std::int16_t>(total);
            size = s.secondary_group;
            total += size;
        }
    }
    const bool sign_first = d.negative && section == 0 && d.scale != 0;
    if (sign_first) out.put(s.minus);
    const std::size_t body_start = out.size();
    bool decimal_written = false;
    int di = 0;
    auto group_after = [&]() noexcept {
        if (thousand_seps && dig_pos > 1 && sep_count >= 0 && dig_pos == seps[sep_count] + 1) { out.put(s.group); --sep_count; }
    };
    std::size_t i = section;
    while (i < f.size() && f[i] != ';') {
        const char c = f[i++];
        if (adjust > 0 && (c == '#' || c == '0' || c == '.')) {
            while (adjust > 0) {
                out.put(di < d.count ? d.digits[di++] : '0');
                group_after();
                --dig_pos;
                --adjust;
            }
        }
        switch (c) {
            case '#': case '0': {
                char ch = 0;
                if (adjust < 0) { ++adjust; ch = dig_pos <= first_digit ? '0' : 0; }
                else ch = di < d.count ? d.digits[di++] : dig_pos > last_digit ? '0' : 0;
                if (ch != 0) { out.put(ch); group_after(); }
                --dig_pos;
                break;
            }
            case '.':
                if (dig_pos != 0 || decimal_written) break;
                if (last_digit < 0 || (decimal_pos < digit_count && di < d.count)) { out.put(s.decimal); decimal_written = true; }
                break;
            case ',': break;
            case '%': out.put(s.percent); break;
            case '\'': case '"':
                while (i < f.size() && f[i] != c) out.put(f[i++]);
                if (i < f.size()) ++i;
                break;
            case '\\': if (i < f.size()) out.put(f[i++]); break;
            default:
                if (static_cast<unsigned char>(c) == 0xE2 && i + 1 < f.size() && static_cast<unsigned char>(f[i]) == 0x80 && static_cast<unsigned char>(f[i + 1]) == 0xB0) {
                    out.put(s.per_mille);
                    i += 2;
                } else out.put(c);
                break;
        }
    }
    if (d.negative && section == 0 && !sign_first && out.size() > body_start) out.put_front(s.minus);
    return out.result();
}

template <typename T> FormatResult format_floating(const LanguageFormat& language, T value, std::string_view format, std::span<char> span, int custom_digits, int general_limit) noexcept {
    const NumberSymbols& s = language.number;
    const Standard st = parse_standard(format);
    if (!st.valid) return kBad;
    Out out(span);
    if (put_special(out, s, static_cast<double>(value))) return out.result();
    if (st.letter == 'G') {
        put_general(out, s, from_floating(value, -1), general_limit);
        return out.result();
    }
    if (st.letter == 'N' || st.letter == 'F') {
        const int k = st.digits < 0 ? s.decimals : st.digits;
        char text[400];
        const auto r = std::to_chars(text, text + sizeof text, std::fabs(value), std::chars_format::fixed, k);
        const std::string_view t(text, static_cast<std::size_t>(r.ptr - text));
        const std::size_t dot = t.find('.');
        put_fixed(out, s, std::signbit(value), t.substr(0, dot), dot == std::string_view::npos ? std::string_view() : t.substr(dot + 1), st.letter == 'N');
        return out.result();
    }
    return put_custom(out, s, from_floating(value, custom_digits - 1), format);
}

FormatResult format_integer(const LanguageFormat& language, bool negative, std::uint64_t magnitude, std::string_view format, std::span<char> span) noexcept {
    const NumberSymbols& s = language.number;
    const Standard st = parse_standard(format);
    if (!st.valid) return kBad;
    Out out(span);
    if (st.letter == 0) return put_custom(out, s, from_integer(negative, magnitude), format);
    char digits[24];
    const auto r = std::to_chars(digits, digits + sizeof digits, magnitude);
    const std::string_view integer(digits, static_cast<std::size_t>(r.ptr - digits));
    if (st.letter == 'G') { put_fixed(out, s, negative, integer, {}, false); return out.result(); }
    const int k = st.digits < 0 ? s.decimals : st.digits;
    static constexpr char kZeros[] = "00000000000000000000";
    put_fixed(out, s, negative, integer, std::string_view(kZeros, static_cast<std::size_t>(k)), st.letter == 'N');
    return out.result();
}

// Dates.

constexpr bool leap(std::int32_t y) noexcept { return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0; }
constexpr int month_days(std::int32_t y, int m) noexcept { return m == 2 ? (leap(y) ? 29 : 28) : (m == 4 || m == 6 || m == 9 || m == 11) ? 30 : 31; }

// 0 Sunday, from the proleptic Gregorian day number.
int weekday(std::int32_t y, int m, int d) noexcept {
    y -= m <= 2 ? 1 : 0;
    const std::int64_t era = (y >= 0 ? y : y - 399) / 400;
    const std::int64_t yoe = y - era * 400;
    const std::int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const std::int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    const std::int64_t days = era * 146097 + doe - 719468;
    return static_cast<int>(((days + 4) % 7 + 7) % 7);
}

void put_number(Out& out, std::int64_t v, int width) noexcept {
    char text[24];
    const auto r = std::to_chars(text, text + sizeof text, v);
    for (std::int64_t i = r.ptr - text; i < width; ++i) out.put('0');
    out.put(std::string_view(text, static_cast<std::size_t>(r.ptr - text)));
}

std::size_t repeat(std::string_view f, std::size_t i) noexcept {
    std::size_t j = i;
    while (j < f.size() && f[j] == f[i]) ++j;
    return j - i;
}

// .NET's IsUseGenitiveForm: the nearest run of 'd' before the month, else after it, is one or two long.
bool genitive(std::string_view f, std::size_t at, std::size_t length) noexcept {
    std::size_t i = at;
    while (i > 0 && f[i - 1] != 'd') --i;
    if (i > 0) {
        std::size_t run = 0;
        while (i > 0 && f[i - 1] == 'd') { --i; ++run; }
        if (run <= 2) return true;
    }
    i = at + length;
    while (i < f.size() && f[i] != 'd') ++i;
    if (i < f.size()) {
        std::size_t run = 0;
        while (i < f.size() && f[i] == 'd') { ++i; ++run; }
        if (run <= 2) return true;
    }
    return false;
}

std::string_view first_code_point(std::string_view s) noexcept {
    if (s.empty()) return s;
    const unsigned char c = static_cast<unsigned char>(s[0]);
    const std::size_t n = c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
    return s.substr(0, std::min(n, s.size()));
}

bool put_date_pattern(Out& out, const CalendarNames& c, const CivilTime& t, std::string_view f) noexcept {
    const std::int64_t year = static_cast<std::int64_t>(t.year) + c.year_offset;
    std::size_t i = 0;
    while (i < f.size()) {
        const char ch = f[i];
        std::size_t n = 1;
        switch (ch) {
            case 'd':
                n = repeat(f, i);
                if (n <= 2) put_number(out, t.day, static_cast<int>(n));
                else out.put(n == 3 ? c.days_abbreviated[static_cast<std::size_t>(weekday(t.year, t.month, t.day))] : c.days[static_cast<std::size_t>(weekday(t.year, t.month, t.day))]);
                break;
            case 'M': {
                n = repeat(f, i);
                const std::size_t m = static_cast<std::size_t>(t.month - 1);
                if (n <= 2) put_number(out, t.month, static_cast<int>(n));
                else if (genitive(f, i, n)) out.put(n == 3 ? c.months_abbreviated_genitive[m] : c.months_genitive[m]);
                else out.put(n == 3 ? c.months_abbreviated[m] : c.months[m]);
                break;
            }
            case 'y':
                n = repeat(f, i);
                if (n <= 2) put_number(out, year % 100, static_cast<int>(n));
                else put_number(out, year, static_cast<int>(n));
                break;
            case 'h': n = repeat(f, i); put_number(out, t.hour % 12 == 0 ? 12 : t.hour % 12, static_cast<int>(std::min<std::size_t>(n, 2))); break;
            case 'H': n = repeat(f, i); put_number(out, t.hour, static_cast<int>(std::min<std::size_t>(n, 2))); break;
            case 'm': n = repeat(f, i); put_number(out, t.minute, static_cast<int>(std::min<std::size_t>(n, 2))); break;
            case 's': n = repeat(f, i); put_number(out, t.second, static_cast<int>(std::min<std::size_t>(n, 2))); break;
            case 't': {
                n = repeat(f, i);
                const std::string_view designator = t.hour < 12 ? c.am : c.pm;
                out.put(n == 1 ? first_code_point(designator) : designator);
                break;
            }
            case ':': out.put(c.time_separator); break;
            case '/': out.put(c.date_separator); break;
            case '\'': case '"': {
                std::size_t j = i + 1;
                bool closed = false;
                while (j < f.size()) {
                    if (f[j] == '\\' && j + 1 < f.size()) { out.put(f[j + 1]); j += 2; continue; }
                    if (f[j] == ch) { closed = true; break; }
                    out.put(f[j++]);
                }
                if (!closed) return false;
                n = j + 1 - i;
                break;
            }
            case '\\':
                if (i + 1 >= f.size()) return false;
                out.put(f[i + 1]);
                n = 2;
                break;
            case '%':
                if (i + 1 >= f.size() || f[i + 1] == '%') return false;
                if (!put_date_pattern(out, c, t, f.substr(i + 1, 1))) return false;
                n = 2;
                break;
            case 'f': case 'F': case 'g': case 'z': case 'K': return false;
            default: out.put(ch); break;
        }
        i += n;
    }
    return true;
}

constinit thread_local const LanguageFormat* t_last_row = nullptr;
constinit thread_local char t_last_code[32] = {};
constinit thread_local std::size_t t_last_length = 0;

// The Spanish regions CLDR writes with a decimal point, as es-419 does; every other region has Spain's comma.
bool spanish_with_point(std::string_view code) noexcept {
    for (const std::string_view region : {"BR", "BZ", "CU", "DO", "GT", "HN", "MX", "NI", "PA", "PE", "PR", "SV", "US"})
        if (code.size() > 3 && language_equal_ascii(code.substr(code.find_last_of("-_") + 1), region)) return true;
    return false;
}

const LanguageFormat& lookup(std::string_view code) noexcept {
    for (std::size_t i = 0; i < data::kLanguageFormatCount; ++i) if (language_equal_ascii(data::kLanguageFormats[i].code, code)) return data::kLanguageFormats[i];
    const std::string_view base = code.substr(0, code.find_first_of("-_"));
    if (language_equal_ascii(base, "no") || language_equal_ascii(base, "nn")) return language_format("nb");
    if (language_equal_ascii(base, "es") && spanish_with_point(code)) return language_format("es-419");
    int best = 0;
    const LanguageFormat* row = &data::kInvariantFormat;
    for (std::size_t i = 0; i < data::kLanguageFormatCount; ++i) {
        const LanguageFormat& r = data::kLanguageFormats[i];
        const int score = language_match_score(code, r.code);
        if (score > best || (score == best && score > 0 && r.code.size() < row->code.size())) { best = score; row = &r; }
    }
    return *row;
}

template <typename F> bool owning(F&& format, std::string& out) {
    out.resize(64);
    FormatResult r = format(std::span<char>(out));
    if (r.error == FormatError::TooSmall) { out.resize(r.length); r = format(std::span<char>(out)); }
    if (r.error != FormatError::None) { out.clear(); return false; }
    out.resize(r.length);
    return true;
}

}  // namespace

const LanguageFormat& invariant_format() noexcept { return data::kInvariantFormat; }
std::span<const LanguageFormat> language_formats() noexcept { return {data::kLanguageFormats, data::kLanguageFormatCount}; }

const LanguageFormat& language_format(std::string_view code) noexcept {
    if (code.empty()) return data::kInvariantFormat;
    if (t_last_row != nullptr && t_last_length == code.size() && std::memcmp(t_last_code, code.data(), code.size()) == 0) return *t_last_row;
    const LanguageFormat& row = lookup(code);
    if (code.size() <= sizeof t_last_code) {
        std::memcpy(t_last_code, code.data(), code.size());
        t_last_length = code.size();
        t_last_row = &row;
    }
    return row;
}

FormatResult format_number(const LanguageFormat& language, std::int64_t value, std::string_view format, std::span<char> span) noexcept {
    const std::uint64_t bits = static_cast<std::uint64_t>(value);
    return format_integer(language, value < 0, value < 0 ? 0 - bits : bits, format, span);
}

FormatResult format_number(const LanguageFormat& language, std::uint64_t value, std::string_view format, std::span<char> span) noexcept {
    return format_integer(language, false, value, format, span);
}

FormatResult format_number(const LanguageFormat& language, double value, std::string_view format, std::span<char> out) noexcept {
    return format_floating(language, value, format, out, 15, 17);
}

FormatResult format_number(const LanguageFormat& language, float value, std::string_view format, std::span<char> out) noexcept {
    return format_floating(language, value, format, out, 7, 9);
}

FormatResult format_date(const LanguageFormat& language, const CivilTime& when, std::string_view format, std::span<char> span) noexcept {
    if (when.year < 1 || when.year > 9999 || when.month < 1 || when.month > 12 || when.day < 1 || when.day > month_days(when.year, when.month) || when.hour > 23 ||
        when.minute > 59 || when.second > 59)
        return {0, FormatError::BadDate};
    const CalendarNames& c = language.calendar;
    Out out(span);
    bool ok = false;
    if (format.size() == 1) {
        switch (format[0]) {
            case 'd': ok = put_date_pattern(out, c, when, c.short_date); break;
            case 't': ok = put_date_pattern(out, c, when, c.short_time); break;
            case 'g': ok = put_date_pattern(out, c, when, c.short_date); out.put(' '); ok = ok && put_date_pattern(out, c, when, c.short_time); break;
            default: break;
        }
    } else if (!format.empty()) ok = put_date_pattern(out, c, when, format);
    return ok ? out.result() : kBad;
}

bool format_number(std::string_view language, std::int64_t value, std::string_view format, std::string& out) {
    const LanguageFormat& row = language_format(language);
    return owning([&](std::span<char> s) { return format_number(row, value, format, s); }, out);
}
bool format_number(std::string_view language, std::uint64_t value, std::string_view format, std::string& out) {
    const LanguageFormat& row = language_format(language);
    return owning([&](std::span<char> s) { return format_number(row, value, format, s); }, out);
}
bool format_number(std::string_view language, double value, std::string_view format, std::string& out) {
    const LanguageFormat& row = language_format(language);
    return owning([&](std::span<char> s) { return format_number(row, value, format, s); }, out);
}
bool format_number(std::string_view language, float value, std::string_view format, std::string& out) {
    const LanguageFormat& row = language_format(language);
    return owning([&](std::span<char> s) { return format_number(row, value, format, s); }, out);
}
bool format_date(std::string_view language, const CivilTime& when, std::string_view format, std::string& out) {
    const LanguageFormat& row = language_format(language);
    return owning([&](std::span<char> s) { return format_date(row, when, format, s); }, out);
}

bool format_prints_digits(std::string_view f) noexcept {
    if (parse_standard(f).letter != 0) return true;
    for (std::size_t i = 0; i < f.size(); ++i) {
        const char c = f[i];
        if (c == '0' || c == '#') return true;
        if (c == '\\') ++i;
        else if (c == '\'' || c == '"') i = std::min(f.find(c, i + 1), f.size());
    }
    return false;
}

bool report_refused_format(std::string_view format, std::string_view where) {
    static constexpr std::size_t kReported = 256;
    static std::mutex mutex;
    static std::vector<std::string> seen;
    bool last = false;
    {
        const std::lock_guard lock(mutex);
        if (seen.size() == kReported || std::find(seen.begin(), seen.end(), format) != seen.end()) return false;
        seen.emplace_back(format);
        last = seen.size() == kReported;
    }
    core::emit(core::Severity::Warning, "text", std::string(where) + ": \"" + std::string(format) + "\" is no format the engine formats (manual 12, \"Number and date formats\")" +
                                                    (last ? "; further refused formats are not reported" : ""));
    return true;
}

}  // namespace jage::text
