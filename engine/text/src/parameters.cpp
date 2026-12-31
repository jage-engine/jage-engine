#include "jage/text/parameters.hpp"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <span>

#include "jage/text/format.hpp"

namespace jage::text {
namespace {
struct Placeholder { std::size_t start = 0, length = 0; std::string name, format; bool plural_marker = false; };

bool is_name_char(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-' || c == '/' || static_cast<unsigned char>(c) >= 0x80; }

bool parse_simple(std::string_view text, std::size_t start, std::size_t end, Placeholder& p) {
    if (end <= start) return false;
    const std::size_t colon = text.substr(0, end).find(':', start);
    const std::size_t head_end = colon == std::string_view::npos ? end : colon;
    std::size_t head_start = start;
    p.plural_marker = false;
    if (text[head_start] == '#') { p.plural_marker = true; ++head_start; }
    if (head_end <= head_start) return false;
    for (std::size_t i = head_start; i < head_end; ++i) if (!is_name_char(text[i])) return false;
    p.name = std::string(text.substr(head_start, head_end - head_start));
    p.format = colon == std::string_view::npos ? std::string() : std::string(text.substr(colon + 1, end - colon - 1));
    return true;
}

bool next(std::string_view text, std::size_t& index, Placeholder& p) {
    while (index < text.size()) {
        const std::size_t open = text.find('{', index);
        if (open == std::string_view::npos || open + 1 >= text.size()) { index = text.size(); return false; }
        if (text[open + 1] == '[') {
            const std::size_t end = text.find("]}", open + 2);
            if (end == std::string_view::npos) { index = text.size(); return false; }
            const std::size_t nested = text.find("{[", open + 2);
            if (nested != std::string_view::npos && nested < end) { index = nested; continue; }
            index = end + 2;
            const bool marker = text[open + 2] == '#' && end > open + 2;
            const std::size_t name_start = open + (marker ? 3 : 2);
            if (end > name_start) { p = Placeholder{}; p.start = open; p.length = end + 2 - open; p.name = std::string(text.substr(name_start, end - name_start)); p.plural_marker = marker; return true; }
            continue;
        }
        const std::size_t close = text.find('}', open + 1);
        if (close == std::string_view::npos) { index = text.size(); return false; }
        Placeholder simple;
        if (parse_simple(text, open + 1, close, simple)) { simple.start = open; simple.length = close + 1 - open; p = simple; index = close + 1; return true; }
        index = open + 1;
    }
    return false;
}

// The language's decimal separator and minus in invariant digits ("-0.5").
std::string localized(std::string_view text, const NumberSymbols& s) {
    std::string out;
    for (const char c : text) {
        if (c == '.') out += s.decimal;
        else if (c == '-') out += s.minus;
        else out += c;
    }
    return out;
}

// {x} of a double: the I2 form, %.15g digits.
std::string general15(double v, const NumberSymbols& s) {
    char buf[64];
    const auto r = std::to_chars(buf, buf + sizeof buf, v, std::chars_format::general, 15);
    return localized(std::string_view(buf, static_cast<std::size_t>(r.ptr - buf)), s);
}

// {x} of a float: its own shortest digits, a whole number written out.
std::string general_single(float v, const NumberSymbols& s) {
    if (!std::isfinite(v)) return general15(static_cast<double>(v), s);
    char buf[64];
    const auto shortest = std::to_chars(buf, buf + sizeof buf, std::fabs(v), std::chars_format::scientific);
    const std::string_view text(buf, static_cast<std::size_t>(shortest.ptr - buf));
    const std::size_t e = text.find('e');
    int exponent = 0;
    (void)std::from_chars(text.data() + e + (text[e + 1] == '+' ? 2 : 1), text.data() + text.size(), exponent);
    const int digits = std::min(std::max(e > 1 ? static_cast<int>(e) - 1 : 1, exponent + 1), 15);
    const auto r = std::to_chars(buf, buf + sizeof buf, static_cast<double>(v), std::chars_format::general, digits);
    return localized(std::string_view(buf, static_cast<std::size_t>(r.ptr - buf)), s);
}

double as_double(const ParameterValue& value) {
    if (const auto* i = std::get_if<std::int64_t>(&value)) return static_cast<double>(*i);
    if (const auto* f = std::get_if<float>(&value)) return static_cast<double>(*f);
    return std::get<double>(value);
}

FormatResult format_value(const LanguageFormat& row, const ParameterValue& value, std::string_view format, std::span<char> out) {
    if (const auto* i = std::get_if<std::int64_t>(&value)) return format_number(row, *i, format, out);
    if (const auto* f = std::get_if<float>(&value)) return format_number(row, *f, format, out);
    return format_number(row, std::get<double>(value), format, out);
}

std::string engine_number(const LanguageFormat& row, const ParameterValue& value, std::string_view format, bool& ok) {
    std::string out(64, '\0');
    FormatResult r = format_value(row, value, format, std::span<char>(out));
    if (r.error == FormatError::TooSmall) { out.resize(r.length); r = format_value(row, value, format, std::span<char>(out)); }
    ok = r.error == FormatError::None;
    out.resize(ok ? r.length : 0);
    return out;
}

// The digits of a printf width or precision; a number past any limit stays at 1000.
int parse_count(std::string_view format, std::size_t& i) {
    int n = 0;
    for (; i < format.size() && format[i] >= '0' && format[i] <= '9'; ++i) n = std::min(n * 10 + (format[i] - '0'), 1000);
    return n;
}

// %x of a number: an integer's bits, a floating value cut toward zero, 0 outside both 64-bit ranges.
std::uint64_t hex_bits(const ParameterValue& value) {
    if (const auto* i = std::get_if<std::int64_t>(&value)) return static_cast<std::uint64_t>(*i);
    const double v = as_double(value);
    if (v >= 0 && v < 0x1p64) return static_cast<std::uint64_t>(v);
    return v < 0 && v >= -0x1p63 ? static_cast<std::uint64_t>(static_cast<std::int64_t>(v)) : 0;
}

// The printf subset of term placeholders ("%d", "%.2f", "%5.1e", "%x"): flags skipped, width pads with spaces, what follows the conversion ignored.
bool printf_number(const LanguageFormat& row, const ParameterValue& value, std::string_view format, std::string& out) {
    std::size_t i = 1;
    while (i < format.size() && (format[i] == '0' || format[i] == '-' || format[i] == '+' || format[i] == ' ')) ++i;
    const std::size_t width = static_cast<std::size_t>(parse_count(format, i));
    int precision = -1;
    if (i < format.size() && format[i] == '.') precision = parse_count(format, ++i);
    if (width > 256 || precision > 20) return false;
    const char conv = i < format.size() ? format[i] : 'g';
    char buf[400];
    const auto written = [&](std::to_chars_result r) { return std::string_view(buf, static_cast<std::size_t>(r.ptr - buf)); };
    std::string text;
    bool ok = true;
    switch (conv) {
        case 'd': case 'i':
            if (std::holds_alternative<std::int64_t>(value)) text = engine_number(row, value, "", ok);
            else text = engine_number(row, ParameterValue(std::isfinite(as_double(value)) ? std::trunc(as_double(value)) + 0.0 : 0.0), "F0", ok);
            break;
        case 'x': case 'X':
            text = written(std::to_chars(buf, buf + sizeof buf, hex_bits(value), 16));
            if (conv == 'X') for (char& c : text) if (c >= 'a' && c <= 'f') c = static_cast<char>(c - 32);
            break;
        case 'f': case 'F': text = engine_number(row, value, "F" + std::to_string(precision < 0 ? 6 : precision), ok); break;
        case 'e': case 'E':
            text = localized(written(std::to_chars(buf, buf + sizeof buf, as_double(value), std::chars_format::scientific, precision < 0 ? 6 : precision)), row.number);
            if (conv == 'E') for (char& c : text) if (c == 'e') c = 'E';
            break;
        case 'g': text = localized(written(std::to_chars(buf, buf + sizeof buf, as_double(value), std::chars_format::general, precision < 0 ? 15 : precision)), row.number); break;
        default: return false;
    }
    if (!ok) return false;
    if (text.size() < width) text.insert(0, width - text.size(), ' ');
    out = std::move(text);
    return true;
}

std::string plain(const ParameterValue& value, const NumberSymbols& s) {
    if (const auto* i = std::get_if<std::int64_t>(&value)) return std::to_string(*i);
    if (const auto* f = std::get_if<float>(&value)) return general_single(*f, s);
    return general15(std::get<double>(value), s);
}

std::string convert(const ParameterValue& value, const std::string& format, const std::function<std::string(std::string_view)>& localize_term, bool localize_string_values, const LanguageFormat& row) {
    if (const auto* t = std::get_if<LocalizedTerm>(&value)) { if (localize_term) { const std::string s = localize_term(t->term); return s.empty() ? t->term : s; } return t->term; }
    if (const auto* s = std::get_if<std::string>(&value)) { if (localize_string_values && localize_term) { const std::string l = localize_term(*s); return l.empty() ? *s : l; } return *s; }
    if (format.empty()) return plain(value, row.number);
    std::string out;
    bool ok = false;
    if (format[0] == '%') ok = printf_number(row, value, format, out);
    else if (format_prints_digits(format)) out = engine_number(row, value, format, ok);
    if (ok) return out;
    (void)report_refused_format(format, "term placeholder");
    return plain(value, row.number);
}
}  // namespace

bool Parameters::get(std::string_view name, ParameterValue& value) const {
    const auto it = named_.find(name);
    if (it != named_.end()) { value = it->second; return true; }
    if (!name.empty() && name.size() <= 9) {
        bool digits = true;
        for (const char c : name) if (c < '0' || c > '9') { digits = false; break; }
        std::size_t index = 0;
        if (digits && std::from_chars(name.data(), name.data() + name.size(), index).ec == std::errc{} && index < indexed_.size()) { value = indexed_[index]; return true; }
    }
    return false;
}

bool parameter_resolve(std::string_view name, const Parameters* local, const std::vector<const Parameters*>& globals, ParameterValue& value) {
    if (local != nullptr && local->get(name, value)) return true;
    for (const Parameters* g : globals) if (g != nullptr && g->get(name, value)) return true;
    return false;
}

bool parameter_number(const ParameterValue& value, PluralOperands& operands) {
    if (const auto* i = std::get_if<std::int64_t>(&value)) { operands = PluralOperands::from_integer(*i); return true; }
    if (const auto* d = std::get_if<double>(&value)) { if (std::isnan(*d) || std::isinf(*d) || std::fabs(*d) >= 1e15) return false; operands = PluralOperands::from_double(*d); return true; }
    if (const auto* f = std::get_if<float>(&value)) { if (!std::isfinite(*f) || std::fabs(*f) >= 1e15f) return false; (void)PluralOperands::parse(general_single(*f, invariant_format().number), operands); return true; }
    if (const auto* s = std::get_if<std::string>(&value)) return PluralOperands::parse(*s, operands);
    return false;
}

bool parameter_i2_integer(const ParameterValue& value, PluralOperands& operands) {
    std::int64_t number = 0;
    if (const auto* i = std::get_if<std::int64_t>(&value)) number = *i;
    else if (const auto* s = std::get_if<std::string>(&value)) {
        std::string_view t = *s;
        while (!t.empty() && (t.front() == ' ' || t.front() == '\t')) t.remove_prefix(1);
        while (!t.empty() && (t.back() == ' ' || t.back() == '\t')) t.remove_suffix(1);
        if (t.empty()) return false;
        bool negative = false;
        if (t[0] == '-' || t[0] == '+') { negative = t[0] == '-'; t.remove_prefix(1); }
        if (t.empty() || t.size() > 10) return false;
        for (const char c : t) { if (c < '0' || c > '9') return false; number = number * 10 + (c - '0'); }
        if (negative) number = -number;
    } else if (std::holds_alternative<double>(value) || std::holds_alternative<float>(value)) {
        return parameter_i2_integer(ParameterValue(plain(value, invariant_format().number)), operands);
    } else return false;
    if (number < INT32_MIN || number > INT32_MAX) return false;
    operands = PluralOperands::from_integer(number);
    return true;
}

void parameter_scan_plural_count(std::string_view text, const Parameters* local, const std::vector<const Parameters*>& globals, bool marker_priority, PluralCountScan& scan) {
    if (text.empty() || text.find('{') == std::string_view::npos) return;
    std::size_t index = 0;
    Placeholder p;
    while (next(text, index, p)) {
        ParameterValue value;
        if (!parameter_resolve(p.name, local, globals, value)) continue;
        PluralOperands marked;
        if (marker_priority && p.plural_marker && !scan.has_marked && parameter_number(value, marked)) { scan.marked = marked; scan.has_marked = true; }
        PluralOperands integer;
        if (parameter_i2_integer(value, integer)) { scan.integer = integer; scan.has_integer = true; }
    }
}

std::string parameter_apply(std::string_view text, const Parameters* local, const std::vector<const Parameters*>& globals, const std::function<std::string(std::string_view)>& localize_term, bool localize_string_values, std::string_view language) {
    if (text.empty() || text.find('{') == std::string_view::npos) return std::string(text);
    std::string out;
    bool any = false;
    const LanguageFormat* row = nullptr;
    std::size_t copied = 0, index = 0;
    Placeholder p;
    while (next(text, index, p)) {
        ParameterValue value;
        if (!parameter_resolve(p.name, local, globals, value)) continue;
        any = true;
        out.append(text.substr(copied, p.start - copied));
        if (row == nullptr) row = &language_format(language);
        out += convert(value, p.format, localize_term, localize_string_values, *row);
        copied = p.start + p.length;
    }
    if (!any) return std::string(text);
    out.append(text.substr(copied));
    return out;
}

std::vector<std::string> parameter_referenced_names(std::string_view text) {
    std::vector<std::string> names;
    std::size_t index = 0;
    Placeholder p;
    while (next(text, index, p)) if (std::find(names.begin(), names.end(), p.name) == names.end()) names.push_back(p.name);
    return names;
}

}  // namespace jage::text
