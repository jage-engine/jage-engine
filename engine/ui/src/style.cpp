#include "jage/ui/style.hpp"
#include "jage/core/json.hpp"
#include "jage/text/segmentation.hpp"
#include "jage/text/unicode.hpp"
#include "jage/ui/vocabulary.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace jage::ui {
namespace {
// a mask is one grapheme cluster that does not join a copy of itself and draws something
bool mask_glyph(char32_t cp) {
    const char32_t twice[2] = {cp, cp};
    std::vector<std::uint8_t> breaks;
    text::grapheme_boundaries(twice, breaks);
    if (breaks.size() != 3 || breaks[1] == 0) return false;
    const text::GraphemeBreak gb = text::grapheme_break(cp);
    if (gb == text::GraphemeBreak::Control || gb == text::GraphemeBreak::CR || gb == text::GraphemeBreak::LF || gb == text::GraphemeBreak::Extend) return false;
    const text::LineBreakProperties lb = text::line_break_properties(cp);
    if (lb.mark || lb.unassigned || cp == 0xFFFD) return false;
    const bool space = cp == 0x20 || cp == 0xA0 || cp == 0x1680 || (cp >= 0x2000 && cp <= 0x200A) || cp == 0x202F || cp == 0x205F || cp == 0x3000;
    const bool filler = cp == 0x115F || cp == 0x1160 || cp == 0x3164 || cp == 0xFFA0;  // default-ignorable letters
    return !space && !filler;
}
std::string_view trim(std::string_view s) { while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\n' || s.front() == '\r')) s.remove_prefix(1); while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\n' || s.back() == '\r')) s.remove_suffix(1); return s; }
// The next word of `s` from `i` on, split at spaces and tabs (and commas when asked) outside parentheses; false past the last.
bool next_word(std::string_view s, std::size_t& i, std::string_view& word, bool commas = false) {
    const auto gap = [commas](char c) { return c == ' ' || c == '\t' || (commas && c == ','); };
    while (i < s.size() && gap(s[i])) ++i;
    if (i >= s.size()) return false;
    std::size_t j = i;
    int depth = 0;
    while (j < s.size() && (depth > 0 || !gap(s[j]))) { if (s[j] == '(') ++depth; else if (s[j] == ')') --depth; ++j; }
    word = s.substr(i, j - i);
    i = j;
    return true;
}
// The words of a value read in place: all of them counted, the first eight and the last kept (no value of a property has more).
struct Words {
    static constexpr std::size_t kKept = 8;
    std::string_view kept[kKept];
    std::string_view last;
    std::size_t count = 0;
    [[nodiscard]] std::size_t size() const noexcept { return count; }
    [[nodiscard]] bool empty() const noexcept { return count == 0; }
    [[nodiscard]] std::string_view operator[](std::size_t i) const noexcept { return i < kKept ? kept[i] : std::string_view(); }
    [[nodiscard]] std::string_view back() const noexcept { return last; }
};
Words words(std::string_view s, bool commas = false) {
    Words out;
    std::size_t i = 0;
    std::string_view w;
    while (next_word(s, i, w, commas)) {
        if (out.count < Words::kKept) out.kept[out.count] = w;
        out.last = w;
        ++out.count;
    }
    return out;
}
// a finite number at the text's start in any locale and the rest after it ("12px": 12 and "px"); NaN and infinity are no number
bool lead_number(std::string_view s, float& out, std::string_view& rest) {
    std::size_t n = 0;
    while (n < s.size() && std::string_view("+-.0123456789eE").find(s[n]) != std::string_view::npos) ++n;
    for (; n > 0; --n) {
        double d = 0;
        if (core::json::read_number(s.substr(0, n), d) && std::fabs(d) <= 3.4028234663852886e38) {
            out = static_cast<float>(d);
            rest = s.substr(n);
            return true;
        }
    }
    return false;
}
bool parse_float(std::string_view s, float& out) { std::string_view rest; return lead_number(s, out, rest) && (rest.empty() || rest == "px"); }
int hex(char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; }

bool parse_sides(std::string_view value, float out[4]) {
    const Words w = words(value);
    float v[4];
    if (w.empty() || w.size() > 4) return false;
    for (std::size_t i = 0; i < w.size(); ++i) if (!parse_float(w[i], v[i])) return false;
    if (w.size() == 1) { out[0] = out[1] = out[2] = out[3] = v[0]; }
    else if (w.size() == 2) { out[0] = out[2] = v[0]; out[1] = out[3] = v[1]; }
    else if (w.size() == 3) { out[0] = v[0]; out[1] = out[3] = v[1]; out[2] = v[2]; }
    else { out[0] = v[0]; out[1] = v[1]; out[2] = v[2]; out[3] = v[3]; }
    return true;
}
bool parse_length_sides(std::string_view value, Length out[4]) {
    const Words w = words(value);
    Length v[4];
    if (w.empty() || w.size() > 4) return false;
    for (std::size_t i = 0; i < w.size(); ++i) if (!parse_length(w[i], v[i])) return false;
    if (w.size() == 1) { out[0] = out[1] = out[2] = out[3] = v[0]; }
    else if (w.size() == 2) { out[0] = out[2] = v[0]; out[1] = out[3] = v[1]; }
    else if (w.size() == 3) { out[0] = v[0]; out[1] = out[3] = v[1]; out[2] = v[2]; }
    else { out[0] = v[0]; out[1] = v[1]; out[2] = v[2]; out[3] = v[3]; }
    return true;
}
// padding takes pixels or a percentage, never auto
bool parse_padding_sides(std::string_view value, Length out[4]) {
    Length v[4];
    if (!parse_length_sides(value, v)) return false;
    for (const Length& l : v) if (l.is_auto()) return false;
    for (int i = 0; i < 4; ++i) out[i] = v[i];
    return true;
}
bool parse_padding(std::string_view value, Length& out) { Length v; if (!parse_length(value, v) || v.is_auto()) return false; out = v; return true; }
void set_padding(ComputedStyle& s, int side, const Length& l) {
    s.padding_declared[side] = l;
    s.padding[side] = l.unit == LengthUnit::Px ? l.value : 0;
}
template <typename E> bool parse_word(PropertyId id, std::string_view text, E& out) {
    for (const WordValue& w : property_info(id)->words) if (w.name == text) { out = static_cast<E>(w.value); return true; }
    return false;
}

}  // namespace

std::uint32_t Color::packed() const noexcept {
    auto c = [](float v) { return std::isnan(v) ? 0u : static_cast<std::uint32_t>(std::clamp(v, 0.0f, 1.0f) * 255.0f + 0.5f); };
    return c(r) | (c(g) << 8) | (c(b) << 16) | (c(a) << 24);
}

bool parse_color(std::string_view text, Color& out) {
    text = trim(text);
    if (text.empty()) return false;
    if (text[0] == '#') {
        const std::string_view h = text.substr(1);
        if (h.size() == 3 || h.size() == 4) {
            int v[4] = {0, 0, 0, 15};
            for (std::size_t i = 0; i < h.size(); ++i) { v[i] = hex(h[i]); if (v[i] < 0) return false; }
            out = Color{static_cast<float>(v[0] * 17) / 255.0f, static_cast<float>(v[1] * 17) / 255.0f, static_cast<float>(v[2] * 17) / 255.0f, static_cast<float>(v[3] * 17) / 255.0f};
            return true;
        }
        if (h.size() == 6 || h.size() == 8) {
            int v[4] = {0, 0, 0, 255};
            for (std::size_t i = 0; i < h.size() / 2; ++i) { const int a = hex(h[i * 2]), b = hex(h[i * 2 + 1]); if (a < 0 || b < 0) return false; v[i] = a * 16 + b; }
            out = Color{static_cast<float>(v[0]) / 255.0f, static_cast<float>(v[1]) / 255.0f, static_cast<float>(v[2]) / 255.0f, static_cast<float>(v[3]) / 255.0f};
            return true;
        }
        return false;
    }
    if (text.starts_with("rgb(") || text.starts_with("rgba(")) {
        const std::size_t open = text.find('('), close = text.rfind(')');
        if (close == std::string_view::npos) return false;
        const Words w = words(text.substr(open + 1, close - open - 1), true);
        if (w.size() != 3 && w.size() != 4) return false;
        float v[4] = {0, 0, 0, 1};
        for (std::size_t i = 0; i < w.size(); ++i) { if (!parse_float(w[i], v[i])) return false; if (i < 3) v[i] /= 255.0f; }
        out = Color{v[0], v[1], v[2], v[3]};
        return true;
    }
    if (text == "transparent") { out = Color::transparent(); return true; }
    for (const ColorName& n : color_names()) if (text == n.name) { out = Color{static_cast<float>((n.rgb >> 16) & 255) / 255.0f, static_cast<float>((n.rgb >> 8) & 255) / 255.0f, static_cast<float>(n.rgb & 255) / 255.0f, 1}; return true; }
    return false;
}

std::string color_text(const Color& c) {
    char buf[16];
    const std::uint32_t p = c.packed();
    if ((p >> 24) == 255) std::snprintf(buf, sizeof buf, "#%02x%02x%02x", p & 255, (p >> 8) & 255, (p >> 16) & 255);
    else std::snprintf(buf, sizeof buf, "#%02x%02x%02x%02x", p & 255, (p >> 8) & 255, (p >> 16) & 255, p >> 24);
    return buf;
}

bool parse_length(std::string_view text, Length& out) {
    text = trim(text);
    if (text == "auto") { out = Length{}; return true; }
    if (!text.empty() && text.back() == '%') { float v; if (!parse_float(text.substr(0, text.size() - 1), v)) return false; out = Length::percent(v); return true; }
    float v;
    if (!parse_float(text, v)) return false;
    out = Length::px(v);
    return true;
}

void resolve_corner_radii(const float in[4], float width, float height, float out[4]) noexcept {
    if (in == nullptr || width <= 0 || height <= 0) { out[0] = out[1] = out[2] = out[3] = 0; return; }
    for (int i = 0; i < 4; ++i) out[i] = std::max(0.0f, in[i]);
    float f = 1.0f;
    if (out[0] + out[1] > width) f = std::min(f, width / (out[0] + out[1]));
    if (out[2] + out[3] > width) f = std::min(f, width / (out[2] + out[3]));
    if (out[0] + out[3] > height) f = std::min(f, height / (out[0] + out[3]));
    if (out[1] + out[2] > height) f = std::min(f, height / (out[1] + out[2]));
    for (int i = 0; i < 4; ++i) out[i] *= f;
}

void inner_corner_radii(const float outer[4], const float widths[4], float box_width, float box_height, float rx[4], float ry[4]) noexcept {
    const float pw = std::max(0.0f, box_width - widths[1] - widths[3]);
    const float ph = std::max(0.0f, box_height - widths[0] - widths[2]);
    if (outer == nullptr || pw <= 0 || ph <= 0) {
        for (int i = 0; i < 4; ++i) { rx[i] = 0; ry[i] = 0; }
        return;
    }
    rx[0] = std::max(0.0f, outer[0] - widths[3]); ry[0] = std::max(0.0f, outer[0] - widths[0]);
    rx[1] = std::max(0.0f, outer[1] - widths[1]); ry[1] = std::max(0.0f, outer[1] - widths[0]);
    rx[2] = std::max(0.0f, outer[2] - widths[1]); ry[2] = std::max(0.0f, outer[2] - widths[2]);
    rx[3] = std::max(0.0f, outer[3] - widths[3]); ry[3] = std::max(0.0f, outer[3] - widths[2]);
    float f = 1.0f;
    if (rx[0] + rx[1] > pw) f = std::min(f, pw / (rx[0] + rx[1]));
    if (rx[2] + rx[3] > pw) f = std::min(f, pw / (rx[2] + rx[3]));
    if (ry[0] + ry[3] > ph) f = std::min(f, ph / (ry[0] + ry[3]));
    if (ry[1] + ry[2] > ph) f = std::min(f, ph / (ry[1] + ry[2]));
    for (int i = 0; i < 4; ++i) { rx[i] *= f; ry[i] *= f; }
}

namespace {

bool parse_flex_value(std::string_view value, float& grow, float& shrink, Length& basis) {
    const Words w = words(value);
    if (w.empty() || w.size() > 3) return false;
    if (w.size() == 1 && w[0] == "none") { grow = 0; shrink = 0; basis = Length{}; return true; }
    if (w.size() == 1 && w[0] == "auto") { grow = 1; shrink = 1; basis = Length{}; return true; }
    float f = 0;
    if (!parse_float(w[0], f)) return false;
    grow = f;
    shrink = 1;
    basis = w.size() == 1 ? Length::px(0) : Length{};
    if (w.size() >= 2) { if (parse_float(w[1], f)) shrink = f; else if (!parse_length(w[1], basis)) return false; }
    if (w.size() == 3 && !parse_length(w[2], basis)) return false;
    return true;
}

bool parse_border_colors(std::string_view value, Color out[4]) {
    const Words w = words(value);
    Color v[4];
    if (w.empty() || w.size() > 4) return false;
    for (std::size_t i = 0; i < w.size(); ++i) if (!parse_color(w[i], v[i])) return false;
    const std::size_t pick[4][4] = {{0, 0, 0, 0}, {0, 1, 0, 1}, {0, 1, 2, 1}, {0, 1, 2, 3}};
    for (std::size_t i = 0; i < 4; ++i) out[i] = v[pick[w.size() - 1][i]];
    return true;
}

std::string parse_background_image_value(std::string_view value) {
    std::string out = value == "none" ? std::string() : std::string(trim(value));
    if (out.size() >= 2 && (out.front() == '"' || out.front() == '\'')) out = out.substr(1, out.size() - 2);
    if (out.starts_with("url(") && out.size() >= 5) {
        out = out.substr(4, out.size() - 5);
        if (out.size() >= 2 && (out.front() == '"' || out.front() == '\'')) out = out.substr(1, out.size() - 2);
    }
    return out;
}

std::string parse_sound_value(std::string_view value) {
    const std::string_view t = trim(value);
    if (t.empty() || t == "none") return {};
    return parse_background_image_value(t);
}

std::string parse_sound_bus_value(std::string_view value) {
    std::string out(trim(value));
    if (out.size() >= 2 && (out.front() == '"' || out.front() == '\'')) out = out.substr(1, out.size() - 2);
    const std::string_view t = trim(out);
    if (t.empty() || t == "none" || t == "default") return {};
    return std::string(t);
}

void set_sound_field(SharedUiSounds& dst, std::string UiStyleSounds::* field, std::uint8_t bit, std::string_view value) {
    if (dst.ptr && dst.ptr.get()->*field == value && (dst.ptr->declared & bit) != 0) return;
    UiStyleSounds next = dst.ptr ? *dst.ptr : UiStyleSounds{};
    next.*field = std::string(value);
    next.declared |= bit;
    dst.ptr = std::make_shared<const UiStyleSounds>(std::move(next));
}

void inherit_sound_field(SharedUiSounds& dst, const SharedUiSounds& parent, std::string UiStyleSounds::* field, std::uint8_t bit) {
    if (dst.ptr == parent.ptr) return;
    const std::string_view pval = parent.ptr ? std::string_view(parent.ptr.get()->*field) : std::string_view{};
    const bool pdecl = parent.ptr && (parent.ptr->declared & bit) != 0;
    const std::string_view dval = dst.ptr ? std::string_view(dst.ptr.get()->*field) : std::string_view{};
    const bool ddecl = dst.ptr && (dst.ptr->declared & bit) != 0;
    if (pval == dval && pdecl == ddecl) return;
    UiStyleSounds next = dst.ptr ? *dst.ptr : UiStyleSounds{};
    next.*field = std::string(pval);
    if (pdecl) next.declared |= bit;
    else next.declared &= static_cast<std::uint8_t>(~bit);
    if (next.empty()) dst.reset();
    else dst.ptr = std::make_shared<const UiStyleSounds>(std::move(next));
}

bool parse_background_size_value(std::string_view value, float out[2]) {
    const Words w = words(value);
    if (w.empty() || w.size() > 2) return false;
    float v[2] = {0, 0};
    for (std::size_t i = 0; i < w.size(); ++i) if (w[i] != "auto" && (!parse_float(w[i], v[i]) || v[i] < 0)) return false;
    out[0] = v[0];
    out[1] = w.size() == 2 ? v[1] : v[0];
    return true;
}

bool parse_background_repeat_value(std::string_view value, std::uint8_t& bits) {
    return parse_word(PropertyId::BackgroundRepeat, trim(value), bits);
}

bool parse_background_slice_repeat_value(std::string_view value, std::uint8_t& packed) {
    const Words w = words(value);
    if (w.empty() || w.size() > 2) return false;
    SliceRepeat v[2] = {SliceRepeat::Stretch, SliceRepeat::Stretch};
    for (std::size_t i = 0; i < w.size(); ++i) {
        if (!parse_word(PropertyId::BackgroundSliceRepeat, w[i], v[i])) return false;
    }
    if (w.size() == 1) v[1] = v[0];
    packed = static_cast<std::uint8_t>(static_cast<std::uint8_t>(v[0]) | (static_cast<std::uint8_t>(v[1]) << 2));
    return true;
}

bool parse_rotate_value(std::string_view value, float& out) {
    float v = 0;
    std::string_view after;
    if (!lead_number(value, v, after)) return value == "none" ? (out = 0, true) : false;
    const std::string_view unit = trim(after);
    if (unit.empty() || unit == "deg") out = v;
    else if (unit == "rad") out = v * 57.29577951f;
    else if (unit == "turn") out = v * 360.0f;
    else if (unit == "grad") out = v * 0.9f;
    else return false;
    return true;
}

bool parse_scale_value(std::string_view value, float out[2]) {
    if (trim(value) == "none") { out[0] = out[1] = 1; return true; }
    float f3[3] = {1, 1, 1};
    int n = 0;
    std::string_view rest = trim(value);
    while (!rest.empty() && n < 3) {
        const std::size_t space = rest.find(' ');
        float v = 0;
        std::string_view after;
        if (!lead_number(rest.substr(0, space), v, after)) return false;
        const std::string_view unit = trim(after);
        if (unit == "%") f3[n++] = v / 100.0f;
        else if (unit.empty()) f3[n++] = v;
        else return false;
        rest = space == std::string_view::npos ? std::string_view() : trim(rest.substr(space + 1));
    }
    if (n == 0 || !rest.empty()) return false;
    out[0] = f3[0];
    out[1] = n == 1 ? f3[0] : f3[1];
    return true;
}

bool parse_tooltip_delay_value(std::string_view value, float& out) {
    const bool ms = value.ends_with("ms"), seconds = !ms && value.ends_with("s");
    const std::string text(value.substr(0, value.size() - (ms ? 2 : seconds ? 1 : 0)));
    char* end = nullptr;
    const float delay = std::strtof(text.c_str(), &end);
    if (end == text.c_str() || *end != '\0' || !std::isfinite(delay) || delay < 0) return false;
    out = ms ? delay / 1000.0f : delay;
    return true;
}

bool parse_transform_origin_value(std::string_view value, Length out[2]) {
    const std::size_t space = value.find(' ');
    Length x, y = Length::percent(50);
    if (!parse_length(value.substr(0, space), x) || x.is_auto()) return false;
    if (space != std::string_view::npos && (!parse_length(trim(value.substr(space + 1)), y) || y.is_auto())) return false;
    if (!std::isfinite(x.value) || !std::isfinite(y.value)) return false;
    out[0] = x;
    out[1] = y;
    return true;
}

bool parse_translate_value(std::string_view value, Length out[2]) {
    if (value == "none") { out[0] = out[1] = Length::px(0); return true; }
    const std::size_t space = value.find(' ');
    Length x, y = Length::px(0);
    if (!parse_length(value.substr(0, space), x)) return false;
    if (space != std::string_view::npos && !parse_length(trim(value.substr(space + 1)), y)) return false;
    out[0] = x;
    out[1] = y;
    return true;
}

std::string parse_font_family_value(std::string_view value) {
    std::string out(trim(value));
    if (out.size() >= 2 && (out.front() == '"' || out.front() == '\'')) out = out.substr(1, out.size() - 2);
    return out;
}

bool parse_font_style_value(std::string_view value, std::uint8_t& flags, FontStyle& style, int& weight) {
    std::uint8_t word = 0;  // bit 0: italic, bit 1: bold
    if (!parse_word(PropertyId::FontStyle, value, word)) return false;
    flags = word == 0 ? std::uint8_t{3} : word;  // normal sets both, the others what they name
    if ((flags & 1u) != 0) style = (word & 1u) != 0 ? FontStyle::Italic : FontStyle::Normal;
    if ((flags & 2u) != 0) weight = (word & 2u) != 0 ? 700 : 400;
    return true;
}

bool parse_font_weight_value(std::string_view value, int& out) {
    if (value == "bold") { out = 700; return true; }
    if (value == "normal") { out = 400; return true; }
    float f = 0;
    if (!parse_float(value, f)) return false;
    out = static_cast<int>(std::clamp(f, 1.0f, 1000.0f));
    return true;
}

bool parse_line_height_value(std::string_view value, float& out) {
    if (value == "normal") { out = 0; return true; }
    if (value == "font-metrics") { out = -1; return true; }
    return parse_float(value, out);
}

bool parse_text_shadow_value(std::string_view value, bool& enabled, float offset[2], std::uint8_t& flags, Color& color) {
    if (value == "none") { enabled = false; flags = 0; return true; }
    const Words w = words(value);
    if (w.size() < 2) return false;
    float x = 0, y = 0;
    if (!parse_float(w[0], x) || !parse_float(w[1], y)) return false;
    enabled = true;
    offset[0] = x;
    offset[1] = y;
    flags = 0;
    if (w.size() >= 3) {
        if (!parse_color(w.back(), color)) return false;
        flags = 1;
    }
    return true;
}

bool parse_text_outline_value(std::string_view value, float& width, std::uint8_t& flags, Color& color) {
    const Words w = words(value);
    if (w.empty() || !parse_float(w[0], width)) return false;
    flags = 0;
    if (w.size() > 1) {
        if (!parse_color(w[1], color)) return false;
        flags = 1;
    }
    return true;
}

bool parse_password_mask_value(std::string_view value, char32_t& out) {
    std::string_view v = trim(value);
    if (v.size() >= 2 && (v.front() == '"' || v.front() == '\'') && v.back() == v.front()) v = v.substr(1, v.size() - 2);
    std::vector<char32_t> cps;
    text::utf8_decode(v, cps);
    if (cps.size() != 1 || !mask_glyph(cps[0])) return false;
    out = cps[0];
    return true;
}

// the entries are written over the list's own elements and the rest cut, so a var() transition reuses its strings
bool parse_transitions_value(std::string_view value, std::vector<Transition>& out) {
    std::size_t n = 0;
    if (value == "none") { out.clear(); return true; }
    std::size_t start = 0;
    while (start <= value.size()) {
        std::size_t comma = value.find(',', start);
        if (comma == std::string_view::npos) comma = value.size();
        const std::string_view entry = value.substr(start, comma - start);
        std::size_t at = 0;
        std::string_view first;
        if (next_word(entry, at, first)) {
            if (n == out.size()) out.emplace_back();
            Transition& t = out[n++];
            t.property.assign(first);
            t.duration = 0;
            t.delay = 0;
            t.easing = Transition{}.easing;
            for (std::string_view item; next_word(entry, at, item);) {
                float secs = 0;
                if (item.ends_with("ms") && parse_float(item.substr(0, item.size() - 2), secs)) { (t.duration == 0 ? t.duration : t.delay) = secs / 1000.0f; continue; }
                if (item.ends_with("s") && parse_float(item.substr(0, item.size() - 1), secs)) { (t.duration == 0 ? t.duration : t.delay) = secs; continue; }
                if (item == "none" || !parse_word(PropertyId::Transition, item, t.easing)) { out.resize(n - 1); return false; }  // the entries before the bad one stay, as before
            }
        }
        start = comma + 1;
    }
    out.resize(n);
    return true;
}


bool split_top_level(std::string_view text, char sep, std::vector<std::string_view>& out) {
    out.clear();
    int depth = 0;
    std::size_t start = 0;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char ch = text[i];
        if (ch == '(') ++depth;
        else if (ch == ')') { if (--depth < 0) return false; }
        else if (ch == sep && depth == 0) {
            out.push_back(trim(text.substr(start, i - start)));
            start = i + 1;
        }
    }
    if (depth != 0) return false;
    out.push_back(trim(text.substr(start)));
    return true;
}

bool tokenize_top_level(std::string_view text, std::vector<std::string_view>& out) {
    out.clear();
    int depth = 0;
    std::size_t i = 0;
    while (i < text.size()) {
        while (i < text.size() && (text[i] == ' ' || text[i] == '\t' || text[i] == '\n' || text[i] == '\r')) ++i;
        if (i >= text.size()) break;
        const std::size_t start = i;
        while (i < text.size()) {
            const char ch = text[i];
            if (ch == '(') ++depth;
            else if (ch == ')') { if (--depth < 0) return false; }
            else if (depth == 0 && (ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r')) break;
            ++i;
        }
        out.push_back(text.substr(start, i - start));
    }
    return depth == 0;
}

bool parse_strict_int(std::string_view text, std::int32_t& out) {
    text = trim(text);
    if (text.empty()) return false;
    std::size_t i = 0;
    if (text[0] == '+' || text[0] == '-') ++i;
    if (i >= text.size()) return false;
    for (std::size_t k = i; k < text.size(); ++k) if (text[k] < '0' || text[k] > '9') return false;
    const std::string buf(text);
    char* end = nullptr;
    const long long v = std::strtoll(buf.c_str(), &end, 10);
    if (end == buf.c_str() || *end != '\0' || v < -2147483648LL || v > 2147483647LL) return false;
    out = static_cast<std::int32_t>(v);
    return true;
}

bool parse_aspect_ratio_value(std::string_view value, float& out) {
    value = trim(value);
    if (value == "auto") { out = 0.0f; return true; }
    const std::size_t slash = value.find('/');
    if (slash == std::string_view::npos) {
        float w = 0;
        if (!parse_float(value, w) || !(w > 0.0f) || !std::isfinite(w)) return false;
        out = w;
        return true;
    }
    if (value.find('/', slash + 1) != std::string_view::npos) return false;
    float w = 0, h = 0;
    if (!parse_float(trim(value.substr(0, slash)), w) || !parse_float(trim(value.substr(slash + 1)), h)) return false;
    if (!(w > 0.0f) || !(h > 0.0f) || !std::isfinite(w) || !std::isfinite(h)) return false;
    out = w / h;
    return std::isfinite(out) && out > 0.0f;
}

bool parse_gap_length(std::string_view value, Length& out) {
    value = trim(value);
    if (value == "normal") { out = Length::px(0); return true; }
    Length l;
    if (!parse_length(value, l) || l.is_auto() || l.value < 0.0f || !std::isfinite(l.value)) return false;
    out = l;
    return true;
}

bool parse_gap_value(std::string_view value, Length out[2]) {
    const Words w = words(value);
    if (w.empty() || w.size() > 2) return false;
    if (!parse_gap_length(w[0], out[0])) return false;
    if (w.size() == 2) return parse_gap_length(w[1], out[1]);
    out[1] = out[0];
    return true;
}

bool parse_z_index_value(std::string_view value, std::uint8_t& is_auto, std::int32_t& out) {
    value = trim(value);
    if (value == "auto") { is_auto = 1; out = 0; return true; }
    if (!parse_strict_int(value, out)) return false;
    is_auto = 0;
    return true;
}

bool parse_px_only(std::string_view tok, float& out) {
    tok = trim(tok);
    if (tok.empty()) return false;
    if (tok.ends_with("px")) return parse_float(tok.substr(0, tok.size() - 2), out) && std::isfinite(out);
    float v = 0;
    if (parse_float(tok, v) && std::isfinite(v)) { out = v; return true; }
    return false;
}

bool parse_box_shadow_value(std::string_view value, std::vector<BoxShadow>& out) {
    out.clear();
    value = trim(value);
    if (value == "none") return true;
    std::vector<std::string_view> items;
    if (!split_top_level(value, ',', items) || items.empty()) return false;
    std::vector<std::string_view> tokens;
    for (const std::string_view item : items) {
        if (item.empty() || !tokenize_top_level(item, tokens) || tokens.empty()) return false;
        BoxShadow bs;
        bool seen_inset = false, seen_color = false, lengths_done = false;
        float lens[4] = {0, 0, 0, 0};
        int nlen = 0;
        for (const std::string_view tok : tokens) {
            if (tok == "inset") {
                if (seen_inset) return false;
                if (nlen > 0) lengths_done = true;
                seen_inset = true;
                bs.inset = true;
                continue;
            }
            float px = 0;
            if (parse_px_only(tok, px)) {
                if (lengths_done || nlen >= 4) return false;
                lens[nlen++] = px;
                continue;
            }
            Color col;
            if (parse_color(tok, col)) {
                if (seen_color) return false;
                if (nlen > 0) lengths_done = true;
                seen_color = true;
                bs.color = col;
                bs.has_color = true;
                continue;
            }
            return false;
        }
        if (nlen < 2 || lens[2] < 0.0f) return false;
        bs.offset_x = lens[0];
        bs.offset_y = lens[1];
        bs.blur = lens[2];
        bs.spread = lens[3];
        out.push_back(bs);
    }
    return !out.empty();
}

bool parse_angle_deg(std::string_view tok, float& deg) {
    tok = trim(tok);
    float v = 0;
    std::string_view after;
    if (!lead_number(tok, v, after) || !std::isfinite(v)) return false;
    const std::string_view unit = trim(after);
    if (unit == "deg" || (unit.empty() && v == 0.0f)) { deg = v; return true; }
    if (unit == "rad") { deg = v * 57.29577951f; return true; }
    if (unit == "turn") { deg = v * 360.0f; return true; }
    if (unit == "grad") { deg = v * 0.9f; return true; }
    return false;
}

bool parse_gradient_stop(std::string_view item, std::vector<GradientStop>& out) {
    std::vector<std::string_view> tokens;
    if (item.empty() || !tokenize_top_level(item, tokens) || tokens.empty() || tokens.size() > 3) return false;
    Color col;
    if (!parse_color(tokens[0], col)) return false;
    if (tokens.size() == 1) {
        out.push_back(GradientStop{col, -1.0f, false, false});
        return true;
    }
    for (std::size_t i = 1; i < tokens.size(); ++i) {
        const std::string_view pt = tokens[i];
        float v = 0;
        if (pt.ends_with("%") && parse_float(pt.substr(0, pt.size() - 1), v) && std::isfinite(v)) {
            out.push_back(GradientStop{col, v / 100.0f, true, false});
        } else if (pt.ends_with("px") && parse_float(pt.substr(0, pt.size() - 2), v) && std::isfinite(v)) {
            out.push_back(GradientStop{col, v, true, true});
        } else if (pt == "0") {
            out.push_back(GradientStop{col, 0.0f, true, false});
        } else {
            return false;
        }
    }
    return true;
}

bool parse_radial_pos_token(std::string_view tok, Length& out, int& axis_hint) {
    axis_hint = 0;
    if (tok == "left") { out = Length::percent(0); axis_hint = 1; return true; }
    if (tok == "right") { out = Length::percent(100); axis_hint = 1; return true; }
    if (tok == "top") { out = Length::percent(0); axis_hint = 2; return true; }
    if (tok == "bottom") { out = Length::percent(100); axis_hint = 2; return true; }
    if (tok == "center") { out = Length::percent(50); axis_hint = 0; return true; }
    Length l;
    if (parse_length(tok, l) && !l.is_auto() && std::isfinite(l.value)) { out = l; return true; }
    return false;
}

bool is_gradient_syntax(std::string_view value) {
    value = trim(value);
    return value.starts_with("linear-gradient(") || value.starts_with("repeating-linear-gradient(") ||
           value.starts_with("radial-gradient(") || value.starts_with("repeating-radial-gradient(");
}

bool parse_gradient_value(std::string_view value, BackgroundGradient& out) {
    out = BackgroundGradient{};
    value = trim(value);
    std::size_t open = 0;
    if (value.starts_with("linear-gradient(")) { out.kind = GradientKind::Linear; out.repeating = false; open = 15; }
    else if (value.starts_with("repeating-linear-gradient(")) { out.kind = GradientKind::Linear; out.repeating = true; open = 25; }
    else if (value.starts_with("radial-gradient(")) { out.kind = GradientKind::Radial; out.repeating = false; open = 15; }
    else if (value.starts_with("repeating-radial-gradient(")) { out.kind = GradientKind::Radial; out.repeating = true; open = 25; }
    else return false;
    if (value.back() != ')') return false;
    int depth = 0;
    for (std::size_t i = open; i < value.size(); ++i) {
        if (value[i] == '(') ++depth;
        else if (value[i] == ')') {
            --depth;
            if (depth == 0 && i + 1 != value.size()) return false;
            if (depth < 0) return false;
        }
    }
    if (depth != 0) return false;
    const std::string_view inner = trim(value.substr(open + 1, value.size() - open - 2));
    std::vector<std::string_view> parts;
    if (!split_top_level(inner, ',', parts) || parts.size() < 2) return false;
    std::size_t stop_start = 0;
    if (out.kind == GradientKind::Linear) {
        const std::string_view p0 = parts[0];
        float deg = 180.0f;
        if (p0.starts_with("to ") || p0.starts_with("to\t")) {
            std::vector<std::string_view> toks;
            if (!tokenize_top_level(p0, toks) || toks.size() < 2 || toks.size() > 3 || toks[0] != "to") return false;
            std::int8_t tx = 0, ty = 0;
            for (std::size_t k = 1; k < toks.size(); ++k) {
                if (toks[k] == "left") { if (tx != 0) return false; tx = -1; }
                else if (toks[k] == "right") { if (tx != 0) return false; tx = 1; }
                else if (toks[k] == "top") { if (ty != 0) return false; ty = -1; }
                else if (toks[k] == "bottom") { if (ty != 0) return false; ty = 1; }
                else return false;
            }
            out.to_x = tx;
            out.to_y = ty;
            if (tx == 0 && ty == -1) out.angle_deg = 0.0f;
            else if (tx == 1 && ty == 0) out.angle_deg = 90.0f;
            else if (tx == 0 && ty == 1) out.angle_deg = 180.0f;
            else if (tx == -1 && ty == 0) out.angle_deg = 270.0f;
            else if (tx == 1 && ty == -1) out.angle_deg = 45.0f;
            else if (tx == 1 && ty == 1) out.angle_deg = 135.0f;
            else if (tx == -1 && ty == 1) out.angle_deg = 225.0f;
            else out.angle_deg = 315.0f;
            stop_start = 1;
        } else if (parse_angle_deg(p0, deg)) {
            out.angle_deg = deg;
            stop_start = 1;
        }
    } else {
        std::vector<std::string_view> toks;
        if (!tokenize_top_level(parts[0], toks) || toks.empty()) return false;
        Color test_col;
        const bool starts_with_color = parse_color(toks[0], test_col);
        if (!starts_with_color) {
            bool seen_shape = false, seen_extent = false, seen_at = false;
            std::size_t i = 0;
            while (i < toks.size()) {
                const std::string_view tk = toks[i];
                if (tk == "at") {
                    if (seen_at || i + 1 >= toks.size() || toks.size() - (i + 1) > 2) return false;
                    seen_at = true;
                    Length a, b;
                    int ha = 0, hb = 0;
                    if (!parse_radial_pos_token(toks[i + 1], a, ha)) return false;
                    if (i + 2 < toks.size()) {
                        if (!parse_radial_pos_token(toks[i + 2], b, hb)) return false;
                        if (ha == 2 && hb == 1) { out.center_x = b; out.center_y = a; }
                        else if (ha == 2 && hb == 2) return false;
                        else if (ha == 1 && hb == 1) return false;
                        else { out.center_x = a; out.center_y = b; }
                    } else {
                        if (ha == 2) { out.center_x = Length::percent(50); out.center_y = a; }
                        else { out.center_x = a; out.center_y = Length::percent(50); }
                    }
                    break;
                }
                if (tk == "circle") { if (seen_shape) return false; seen_shape = true; out.radial_shape = RadialShape::Circle; ++i; continue; }
                if (tk == "ellipse") { if (seen_shape) return false; seen_shape = true; out.radial_shape = RadialShape::Ellipse; ++i; continue; }
                if (tk == "closest-side") { if (seen_extent) return false; seen_extent = true; out.radial_extent = RadialExtent::ClosestSide; ++i; continue; }
                if (tk == "farthest-side") { if (seen_extent) return false; seen_extent = true; out.radial_extent = RadialExtent::FarthestSide; ++i; continue; }
                if (tk == "closest-corner") { if (seen_extent) return false; seen_extent = true; out.radial_extent = RadialExtent::ClosestCorner; ++i; continue; }
                if (tk == "farthest-corner") { if (seen_extent) return false; seen_extent = true; out.radial_extent = RadialExtent::FarthestCorner; ++i; continue; }
                return false;
            }
            stop_start = 1;
        }
    }
    if (parts.size() - stop_start < 2) return false;
    for (std::size_t i = stop_start; i < parts.size(); ++i) if (!parse_gradient_stop(parts[i], out.stops)) return false;
    return out.stops.size() >= 2;
}

bool parse_grid_breadth(std::string_view tok, GridBreadth& out, bool allow_fr) {
    tok = trim(tok);
    if (tok == "auto") { out = GridBreadth{GridTrackUnit::Auto, 0}; return true; }
    if (tok == "min-content") { out = GridBreadth{GridTrackUnit::MinContent, 0}; return true; }
    if (tok == "max-content") { out = GridBreadth{GridTrackUnit::MaxContent, 0}; return true; }
    float v = 0;
    if (tok.ends_with("fr")) {
        if (!allow_fr || !parse_float(tok.substr(0, tok.size() - 2), v) || v < 0.0f || !std::isfinite(v)) return false;
        out = GridBreadth{GridTrackUnit::Fr, v};
        return true;
    }
    if (tok.ends_with("%")) {
        if (!parse_float(tok.substr(0, tok.size() - 1), v) || v < 0.0f || !std::isfinite(v)) return false;
        out = GridBreadth{GridTrackUnit::Percent, v};
        return true;
    }
    if (tok.ends_with("px")) {
        if (!parse_float(tok.substr(0, tok.size() - 2), v) || v < 0.0f || !std::isfinite(v)) return false;
        out = GridBreadth{GridTrackUnit::Px, v};
        return true;
    }
    if (tok == "0") { out = GridBreadth{GridTrackUnit::Px, 0}; return true; }
    return false;
}

bool parse_grid_track(std::string_view tok, GridTrack& out) {
    tok = trim(tok);
    if (tok.starts_with("minmax(") && tok.ends_with(")")) {
        std::vector<std::string_view> args;
        if (!split_top_level(tok.substr(7, tok.size() - 8), ',', args) || args.size() != 2) return false;
        if (!parse_grid_breadth(args[0], out.min_breadth, false)) return false;
        if (!parse_grid_breadth(args[1], out.max_breadth, true)) return false;
        out.is_minmax = true;
        return true;
    }
    GridBreadth b;
    if (!parse_grid_breadth(tok, b, true)) return false;
    out.min_breadth = b;
    out.max_breadth = b;
    out.is_minmax = false;
    return true;
}

bool parse_grid_track_list(std::string_view value, GridTrackList& out, bool allow_repeat) {
    out = GridTrackList{};
    value = trim(value);
    if (value == "none") return true;
    std::vector<std::string_view> tokens;
    if (!tokenize_top_level(value, tokens) || tokens.empty()) return false;
    constexpr std::size_t kMaxTracks = 256;
    for (const std::string_view tok : tokens) {
        if (tok.starts_with("repeat(") && tok.ends_with(")")) {
            if (!allow_repeat) return false;
            std::vector<std::string_view> args;
            if (!split_top_level(tok.substr(7, tok.size() - 8), ',', args) || args.size() != 2) return false;
            std::vector<std::string_view> inner_tokens;
            if (!tokenize_top_level(args[1], inner_tokens) || inner_tokens.empty()) return false;
            std::vector<GridTrack> pattern;
            for (const std::string_view it : inner_tokens) {
                if (it.starts_with("repeat(")) return false;
                GridTrack tr;
                if (!parse_grid_track(it, tr)) return false;
                pattern.push_back(tr);
            }
            if (args[0] == "auto-fill" || args[0] == "auto-fit") {
                if (out.auto_repeat != GridRepeatMode::None) return false;
                out.auto_repeat = args[0] == "auto-fill" ? GridRepeatMode::AutoFill : GridRepeatMode::AutoFit;
                out.repeat_tracks = std::move(pattern);
            } else {
                std::int32_t count = 0;
                if (!parse_strict_int(args[0], count) || count <= 0 || count > static_cast<std::int32_t>(kMaxTracks)) return false;
                std::vector<GridTrack>& dst = out.auto_repeat == GridRepeatMode::None ? out.before : out.after;
                if (dst.size() + static_cast<std::size_t>(count) * pattern.size() > kMaxTracks) return false;
                for (std::int32_t c = 0; c < count; ++c) dst.insert(dst.end(), pattern.begin(), pattern.end());
            }
            continue;
        }
        GridTrack tr;
        if (!parse_grid_track(tok, tr)) return false;
        std::vector<GridTrack>& dst = out.auto_repeat == GridRepeatMode::None ? out.before : out.after;
        if (dst.size() >= kMaxTracks) return false;
        dst.push_back(tr);
    }
    return !out.empty();
}

bool parse_grid_auto_flow_value(std::string_view value, GridAutoFlow& out) {
    const Words w = words(value);
    if (w.empty() || w.size() > 2) return false;
    if (w.size() == 1) {
        if (w[0] == "row") { out = GridAutoFlow::Row; return true; }
        if (w[0] == "column") { out = GridAutoFlow::Column; return true; }
        if (w[0] == "dense") { out = GridAutoFlow::RowDense; return true; }
        return false;
    }
    if ((w[0] == "row" && w[1] == "dense") || (w[0] == "dense" && w[1] == "row")) { out = GridAutoFlow::RowDense; return true; }
    if ((w[0] == "column" && w[1] == "dense") || (w[0] == "dense" && w[1] == "column")) { out = GridAutoFlow::ColumnDense; return true; }
    return false;
}

// lines and spans past the largest template clamp, as CSS Grid 2 section 5.4 allows
constexpr std::int32_t kMaxGridSpan = 256, kMaxGridLine = kMaxGridSpan + 1;

bool parse_grid_line_value(std::string_view value, GridLine& out) {
    const Words w = words(value);
    if (w.empty() || w.size() > 2) return false;
    if (w.size() == 1) {
        if (w[0] == "auto") { out = GridLine{GridLineKind::Auto, 0}; return true; }
        if (w[0] == "span") { out = GridLine{GridLineKind::Span, 1}; return true; }
        std::int32_t n = 0;
        if (!parse_strict_int(w[0], n) || n == 0) return false;
        out = GridLine{GridLineKind::Line, std::clamp(n, -kMaxGridLine, kMaxGridLine)};
        return true;
    }
    if (w[0] == "span" || w[1] == "span") {
        std::int32_t n = 0;
        if (!parse_strict_int(w[0] == "span" ? w[1] : w[0], n) || n <= 0) return false;
        out = GridLine{GridLineKind::Span, std::min(n, kMaxGridSpan)};
        return true;
    }
    return false;
}

bool parse_grid_span_value(std::string_view value, GridLine& start, GridLine& end) {
    const std::size_t slash = value.find('/');
    if (slash == std::string_view::npos) {
        if (!parse_grid_line_value(value, start)) return false;
        end = GridLine{GridLineKind::Auto, 0};
        return true;
    }
    if (value.find('/', slash + 1) != std::string_view::npos) return false;
    return parse_grid_line_value(value.substr(0, slash), start) && parse_grid_line_value(value.substr(slash + 1), end);
}

// `note` names a word that is taken and does nothing: a cursor, or a property to move, that there is not.
void note_cursor(std::string_view value, std::string* note) {
    const auto same = [&](const WordValue& w) {
        return std::ranges::equal(w.name, value, {}, {}, [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; });
    };
    if (note != nullptr && std::ranges::none_of(property_info(PropertyId::Cursor)->words, same)) *note = "there is no cursor " + std::string(value) + ", so the arrow shows";
}
void note_transitions(std::span<const Transition> list, std::string* note) {
    for (const Transition& t : list)
        if (note != nullptr && parse_property_id(t.property) == PropertyId::Unknown) { *note = "transition moves " + t.property + ", which is no property"; return; }
}

// nine-slice insets: a negative one is 0, and `note` says so
bool parse_background_slice(std::string_view value, float out[4], std::string* note) {
    if (!parse_sides(value, out)) return false;
    bool negative = false;
    for (int i = 0; i < 4; ++i) if (out[i] < 0) { out[i] = 0; negative = true; }
    if (negative && note != nullptr) *note = "negative background-slice treated as 0: " + std::string(trim(value));
    return true;
}

}  // namespace

namespace {
struct ShorthandPart { std::string_view longhand, shorthand; std::uint8_t index; };
constexpr ShorthandPart kShorthandParts[] = {
    {"margin-top", "margin", 0}, {"margin-right", "margin", 1}, {"margin-bottom", "margin", 2}, {"margin-left", "margin", 3},
    {"padding-top", "padding", 0}, {"padding-right", "padding", 1}, {"padding-bottom", "padding", 2}, {"padding-left", "padding", 3},
    {"border-top-width", "border-width", 0}, {"border-right-width", "border-width", 1}, {"border-bottom-width", "border-width", 2}, {"border-left-width", "border-width", 3},
    {"border-top-color", "border-color", 0}, {"border-right-color", "border-color", 1}, {"border-bottom-color", "border-color", 2}, {"border-left-color", "border-color", 3},
    {"border-top-left-radius", "border-radius", 0}, {"border-top-right-radius", "border-radius", 1}, {"border-bottom-right-radius", "border-radius", 2}, {"border-bottom-left-radius", "border-radius", 3},
    {"flex-grow", "flex", 0}, {"flex-shrink", "flex", 1}, {"flex-basis", "flex", 2},
    {"row-gap", "gap", 0}, {"column-gap", "gap", 1},
    {"grid-column-start", "grid-column", 0}, {"grid-column-end", "grid-column", 1}, {"grid-row-start", "grid-row", 0}, {"grid-row-end", "grid-row", 1}};

// The word of a shorthand's value that one of its properties takes; a null view for a value the shorthand refuses.
std::string_view shorthand_part(const ShorthandPart& part, std::string_view value) {
    const Words w = words(value);
    if (part.shorthand == "flex") {
        float grow = 0, shrink = 0;
        Length basis;
        if (!parse_flex_value(value, grow, shrink, basis)) return {};
        if (w[0] == "none" || w[0] == "auto") return part.index == 2 ? "auto" : w[0] == "none" ? "0" : "1";
        const bool second_is_shrink = w.size() >= 2 && parse_float(w[1], shrink);
        if (part.index == 0) return w[0];
        if (part.index == 1) return second_is_shrink ? w[1] : "1";
        return w.size() == 1 ? "0" : w.size() == 3 ? w[2] : second_is_shrink ? "auto" : w[1];
    }
    if (part.shorthand == "gap") {
        Length gaps[2];
        return parse_gap_value(value, gaps) ? w[std::min<std::size_t>(part.index, w.size() - 1)] : std::string_view();
    }
    if (part.shorthand == "grid-column" || part.shorthand == "grid-row") {
        GridLine start, end;
        if (!parse_grid_span_value(value, start, end)) return {};
        const std::size_t slash = value.find('/');
        return part.index == 0 ? trim(value.substr(0, slash)) : slash == std::string_view::npos ? "auto" : trim(value.substr(slash + 1));
    }
    float numbers[4];
    Length lengths[4];
    Color colors[4];
    const bool read = part.shorthand == "margin" ? parse_length_sides(value, lengths) : part.shorthand == "padding" ? parse_padding_sides(value, lengths)
                      : part.shorthand == "border-color" ? parse_border_colors(value, colors) : parse_sides(value, numbers);
    constexpr std::size_t kPick[4][4] = {{0, 0, 0, 0}, {0, 1, 0, 1}, {0, 1, 2, 1}, {0, 1, 2, 3}};
    return read ? w[kPick[w.size() - 1][part.index]] : std::string_view();
}
}  // namespace

std::string_view declared_value(std::span<const Declaration> declarations, std::string_view property) {
    const auto part = std::ranges::find(kShorthandParts, property, &ShorthandPart::longhand);
    for (std::size_t i = declarations.size(); i-- > 0;) {
        const Declaration& d = declarations[i];
        const std::string_view value = d.source.empty() ? d.value : d.source;
        if (d.property == property) return value;
        if (part == std::end(kShorthandParts) || d.property != part->shorthand) continue;
        if (value.find("var(") != std::string_view::npos) return value;
        if (const std::string_view word = shorthand_part(*part, value); word.data() != nullptr) return word;
    }
    return {};
}

bool compile_declaration(std::string_view property, std::string_view value, bool has_var, CompiledDeclaration& out,
                         std::vector<std::string>& strings, std::vector<std::vector<Transition>>& transitions, std::string* note,
                         CompiledExtras* extras) {
    out = CompiledDeclaration{};
    const PropertyId id = parse_property_id(property);
    if (id == PropertyId::Unknown) return false;
    out.property = id;
    if (has_var) {
        out.kind = SetterKind::Var;
        out.data.var = {static_cast<std::uint32_t>(strings.size()), 0};
        strings.emplace_back(value);
        return true;
    }
    value = trim(value);
    if (value == "inherit") {
        if (!property_info(id)->takes_inherit) return false;
        out.kind = SetterKind::Inherit;
        return true;
    }
    out.kind = SetterKind::Typed;
    switch (id) {
        case PropertyId::Display:
        case PropertyId::Position:
        case PropertyId::FlexDirection:
        case PropertyId::FlexWrap:
        case PropertyId::JustifyContent:
        case PropertyId::AlignItems:
        case PropertyId::AlignSelf:
        case PropertyId::AlignContent:
        case PropertyId::BackgroundScale:
        case PropertyId::Overflow:
        case PropertyId::Visibility:
        case PropertyId::TextAlign:
        case PropertyId::VerticalAlign:
        case PropertyId::WhiteSpace:
        case PropertyId::TextOverflow:
        case PropertyId::OverflowWrap:
        case PropertyId::LineBreak:
        case PropertyId::Direction:
        case PropertyId::JustifyItems:
        case PropertyId::JustifySelf: return parse_word(id, value, out.enum_value);
        case PropertyId::Width:
        case PropertyId::Height:
        case PropertyId::MinWidth:
        case PropertyId::MinHeight:
        case PropertyId::Left:
        case PropertyId::Top:
        case PropertyId::Right:
        case PropertyId::Bottom:
        case PropertyId::MarginTop:
        case PropertyId::MarginRight:
        case PropertyId::MarginBottom:
        case PropertyId::MarginLeft:
        case PropertyId::FlexBasis: return parse_length(value, out.data.l4[0]);
        case PropertyId::MaxWidth:
        case PropertyId::MaxHeight: if (value == "none") { out.data.l4[0] = Length{}; return true; } return parse_length(value, out.data.l4[0]);
        case PropertyId::Margin: return parse_length_sides(value, out.data.l4);
        case PropertyId::Padding: return parse_padding_sides(value, out.data.l4);
        case PropertyId::PaddingTop:
        case PropertyId::PaddingRight:
        case PropertyId::PaddingBottom:
        case PropertyId::PaddingLeft: return parse_padding(value, out.data.l4[0]);
        case PropertyId::BorderWidth:
        case PropertyId::BorderRadius: return parse_sides(value, out.data.f4);
        case PropertyId::BackgroundSlice: return parse_background_slice(value, out.data.f4, note);
        case PropertyId::BorderTopWidth:
        case PropertyId::BorderRightWidth:
        case PropertyId::BorderBottomWidth:
        case PropertyId::BorderLeftWidth:
        case PropertyId::BorderTopLeftRadius:
        case PropertyId::BorderTopRightRadius:
        case PropertyId::BorderBottomRightRadius:
        case PropertyId::BorderBottomLeftRadius:
        case PropertyId::FlexGrow:
        case PropertyId::FlexShrink:
        case PropertyId::FontSize:
        case PropertyId::LetterSpacing: return parse_float(value, out.data.f4[0]);
        case PropertyId::Flex: return parse_flex_value(value, out.data.flex.grow, out.data.flex.shrink, out.data.flex.basis);
        case PropertyId::BackgroundColor:
        case PropertyId::BorderTopColor:
        case PropertyId::BorderRightColor:
        case PropertyId::BorderBottomColor:
        case PropertyId::BorderLeftColor:
        case PropertyId::Tint:
        case PropertyId::Color:
        case PropertyId::TextOutlineColor: return parse_color(value, out.data.c4[0]);
        case PropertyId::BorderColor: return parse_border_colors(value, out.data.c4);
        case PropertyId::BackgroundImage: {
            if (is_gradient_syntax(value)) {
                BackgroundGradient g;
                if (!parse_gradient_value(value, g)) return false;
                if (extras != nullptr) {
                    out.flags = 1;
                    out.data.aux = static_cast<std::uint32_t>(extras->gradients.size());
                    extras->gradients.push_back(std::move(g));
                } else {
                    out.flags = 2;
                    out.data.aux = static_cast<std::uint32_t>(strings.size());
                    strings.emplace_back(value);
                }
                return true;
            }
            out.flags = 0;
            out.data.aux = static_cast<std::uint32_t>(strings.size());
            strings.push_back(parse_background_image_value(value));
            return true;
        }
        case PropertyId::BackgroundSliceScale: return parse_float(value, out.data.f4[0]) && out.data.f4[0] >= 0;
        case PropertyId::BackgroundSliceRepeat: return parse_background_slice_repeat_value(value, out.enum_value);
        case PropertyId::BackgroundSize: return parse_background_size_value(value, out.data.f4);
        case PropertyId::BackgroundRepeat: return parse_background_repeat_value(value, out.enum_value);
        case PropertyId::Opacity: if (!parse_float(value, out.data.f4[0])) return false; out.data.f4[0] = std::clamp(out.data.f4[0], 0.0f, 1.0f); return true;
        case PropertyId::Rotate: return parse_rotate_value(value, out.data.f4[0]);
        case PropertyId::Translate: return parse_translate_value(value, out.data.l4);
        case PropertyId::Scale: return parse_scale_value(value, out.data.f4);
        case PropertyId::TransformOrigin: return parse_transform_origin_value(value, out.data.l4);
        case PropertyId::TooltipDelay: return parse_tooltip_delay_value(value, out.data.f4[0]);
        case PropertyId::FontFamily: out.data.aux = static_cast<std::uint32_t>(strings.size()); strings.push_back(parse_font_family_value(value)); return true;
        case PropertyId::FontStyle: return parse_font_style_value(value, out.flags, out.data.font_style.style, out.data.font_style.weight);
        case PropertyId::FontWeight: return parse_font_weight_value(value, out.data.i);
        case PropertyId::LineHeight: return parse_line_height_value(value, out.data.f4[0]);
        case PropertyId::Lang: out.data.aux = static_cast<std::uint32_t>(strings.size()); strings.emplace_back(value); return true;
        case PropertyId::Cursor: note_cursor(value, note); out.data.aux = static_cast<std::uint32_t>(strings.size()); strings.emplace_back(value); return true;
        case PropertyId::SoundFocus:
        case PropertyId::SoundPress:
        case PropertyId::SoundConfirm:
        case PropertyId::SoundCancel: out.data.aux = static_cast<std::uint32_t>(strings.size()); strings.push_back(parse_sound_value(value)); return true;
        case PropertyId::SoundBus: out.data.aux = static_cast<std::uint32_t>(strings.size()); strings.push_back(parse_sound_bus_value(value)); return true;
        case PropertyId::TextShadow: return parse_text_shadow_value(value, out.data.text_shadow.enabled, out.data.text_shadow.offset, out.flags, out.data.text_shadow.color);
        case PropertyId::TextOutline: return parse_text_outline_value(value, out.data.text_outline.width, out.flags, out.data.text_outline.color);
        case PropertyId::PasswordMask: return parse_password_mask_value(value, out.data.cp);
        case PropertyId::Transition: {
            std::vector<Transition> parsed;
            if (!parse_transitions_value(value, parsed)) return false;
            note_transitions(parsed, note);
            out.data.aux = static_cast<std::uint32_t>(transitions.size());
            transitions.push_back(std::move(parsed));
            return true;
        }
        case PropertyId::AspectRatio: return parse_aspect_ratio_value(value, out.data.f4[0]);
        case PropertyId::Gap: return parse_gap_value(value, out.data.l4);
        case PropertyId::RowGap:
        case PropertyId::ColumnGap: return parse_gap_length(value, out.data.l4[0]);
        case PropertyId::ZIndex: return parse_z_index_value(value, out.flags, out.data.i);
        case PropertyId::BoxShadow: {
            std::vector<BoxShadow> parsed;
            if (!parse_box_shadow_value(value, parsed)) return false;
            if (extras != nullptr) {
                out.flags = 1;
                out.data.aux = static_cast<std::uint32_t>(extras->box_shadows.size());
                extras->box_shadows.push_back(std::move(parsed));
            } else {
                out.flags = 0;
                out.data.aux = static_cast<std::uint32_t>(strings.size());
                strings.emplace_back(value);
            }
            return true;
        }
        case PropertyId::GridTemplateColumns:
        case PropertyId::GridTemplateRows:
        case PropertyId::GridAutoColumns:
        case PropertyId::GridAutoRows: {
            GridTrackList parsed;
            const bool allow_repeat = id == PropertyId::GridTemplateColumns || id == PropertyId::GridTemplateRows;
            if (!parse_grid_track_list(value, parsed, allow_repeat)) return false;
            if (extras != nullptr) {
                out.flags = 1;
                out.data.aux = static_cast<std::uint32_t>(extras->grid_tracks.size());
                extras->grid_tracks.push_back(std::move(parsed));
            } else {
                out.flags = 0;
                out.data.aux = static_cast<std::uint32_t>(strings.size());
                strings.emplace_back(value);
            }
            return true;
        }
        case PropertyId::GridAutoFlow: { GridAutoFlow v; if (!parse_grid_auto_flow_value(value, v)) return false; out.enum_value = static_cast<std::uint8_t>(v); return true; }
        case PropertyId::GridColumn:
        case PropertyId::GridRow: return parse_grid_span_value(value, out.data.grid_span.start, out.data.grid_span.end);
        case PropertyId::GridColumnStart:
        case PropertyId::GridColumnEnd:
        case PropertyId::GridRowStart:
        case PropertyId::GridRowEnd: return parse_grid_line_value(value, out.data.grid_span.start);
        case PropertyId::Unknown: return false;
    }
    return false;
}

void apply_compiled(ComputedStyle& s, const CompiledDeclaration& d, const ComputedStyle& parent,
                    std::span<const std::string> strings, std::span<const std::vector<Transition>> transitions,
                    const CompiledExtras* extras) {
    if (d.kind == SetterKind::Inherit) {
        switch (d.property) {
            case PropertyId::Color: s.color = parent.color; break;
            case PropertyId::FontSize: s.font_size = parent.font_size; break;
            case PropertyId::FontFamily: s.font_family = parent.font_family; break;
            case PropertyId::TextAlign: s.text_align = parent.text_align; break;
            case PropertyId::VerticalAlign: s.vertical_align = parent.vertical_align; break;
            case PropertyId::LineHeight: s.line_height = parent.line_height; break;
            case PropertyId::SoundFocus: inherit_sound_field(s.sounds, parent.sounds, &UiStyleSounds::focus, 1u); break;
            case PropertyId::SoundPress: inherit_sound_field(s.sounds, parent.sounds, &UiStyleSounds::press, 2u); break;
            case PropertyId::SoundConfirm: inherit_sound_field(s.sounds, parent.sounds, &UiStyleSounds::confirm, 4u); break;
            case PropertyId::SoundCancel: inherit_sound_field(s.sounds, parent.sounds, &UiStyleSounds::cancel, 8u); break;
            case PropertyId::SoundBus: inherit_sound_field(s.sounds, parent.sounds, &UiStyleSounds::bus, 16u); break;
            default: break;
        }
        return;
    }
    if (d.kind != SetterKind::Typed) return;
    switch (d.property) {
        case PropertyId::Display: s.display = static_cast<Display>(d.enum_value); break;
        case PropertyId::Position: s.position = static_cast<Position>(d.enum_value); break;
        case PropertyId::Width: s.width = d.data.l4[0]; break;
        case PropertyId::Height: s.height = d.data.l4[0]; break;
        case PropertyId::MinWidth: s.min_width = d.data.l4[0]; break;
        case PropertyId::MinHeight: s.min_height = d.data.l4[0]; break;
        case PropertyId::MaxWidth: s.max_width = d.data.l4[0]; break;
        case PropertyId::MaxHeight: s.max_height = d.data.l4[0]; break;
        case PropertyId::Left: s.left = d.data.l4[0]; break;
        case PropertyId::Top: s.top = d.data.l4[0]; break;
        case PropertyId::Right: s.right = d.data.l4[0]; break;
        case PropertyId::Bottom: s.bottom = d.data.l4[0]; break;
        case PropertyId::Margin: for (int i = 0; i < 4; ++i) s.margin[i] = d.data.l4[i]; break;
        case PropertyId::MarginTop: s.margin[0] = d.data.l4[0]; break;
        case PropertyId::MarginRight: s.margin[1] = d.data.l4[0]; break;
        case PropertyId::MarginBottom: s.margin[2] = d.data.l4[0]; break;
        case PropertyId::MarginLeft: s.margin[3] = d.data.l4[0]; break;
        case PropertyId::Padding: for (int i = 0; i < 4; ++i) set_padding(s, i, d.data.l4[i]); break;
        case PropertyId::PaddingTop: set_padding(s, 0, d.data.l4[0]); break;
        case PropertyId::PaddingRight: set_padding(s, 1, d.data.l4[0]); break;
        case PropertyId::PaddingBottom: set_padding(s, 2, d.data.l4[0]); break;
        case PropertyId::PaddingLeft: set_padding(s, 3, d.data.l4[0]); break;
        case PropertyId::BorderWidth: for (int i = 0; i < 4; ++i) s.border_width[i] = d.data.f4[i]; break;
        case PropertyId::BorderTopWidth: s.border_width[0] = d.data.f4[0]; break;
        case PropertyId::BorderRightWidth: s.border_width[1] = d.data.f4[0]; break;
        case PropertyId::BorderBottomWidth: s.border_width[2] = d.data.f4[0]; break;
        case PropertyId::BorderLeftWidth: s.border_width[3] = d.data.f4[0]; break;
        case PropertyId::BorderRadius: for (int i = 0; i < 4; ++i) s.border_radius[i] = d.data.f4[i]; break;
        case PropertyId::BorderTopLeftRadius: s.border_radius[0] = d.data.f4[0]; break;
        case PropertyId::BorderTopRightRadius: s.border_radius[1] = d.data.f4[0]; break;
        case PropertyId::BorderBottomRightRadius: s.border_radius[2] = d.data.f4[0]; break;
        case PropertyId::BorderBottomLeftRadius: s.border_radius[3] = d.data.f4[0]; break;
        case PropertyId::FlexDirection: s.flex_direction = static_cast<FlexDirection>(d.enum_value); break;
        case PropertyId::FlexWrap: s.flex_wrap = static_cast<FlexWrap>(d.enum_value); break;
        case PropertyId::JustifyContent: s.justify_content = static_cast<Justify>(d.enum_value); break;
        case PropertyId::AlignItems: s.align_items = static_cast<Align>(d.enum_value); break;
        case PropertyId::AlignSelf: s.align_self = static_cast<Align>(d.enum_value); break;
        case PropertyId::AlignContent: s.align_content = static_cast<AlignContent>(d.enum_value); break;
        case PropertyId::FlexGrow: s.flex_grow = d.data.f4[0]; break;
        case PropertyId::FlexShrink: s.flex_shrink = d.data.f4[0]; break;
        case PropertyId::FlexBasis: s.flex_basis = d.data.l4[0]; break;
        case PropertyId::Flex: s.flex_grow = d.data.flex.grow; s.flex_shrink = d.data.flex.shrink; s.flex_basis = d.data.flex.basis; break;
        case PropertyId::BackgroundColor: s.background_color = d.data.c4[0]; break;
        case PropertyId::BorderColor: for (int i = 0; i < 4; ++i) s.border_color[i] = d.data.c4[i]; break;
        case PropertyId::BorderTopColor: s.border_color[0] = d.data.c4[0]; break;
        case PropertyId::BorderRightColor: s.border_color[1] = d.data.c4[0]; break;
        case PropertyId::BorderBottomColor: s.border_color[2] = d.data.c4[0]; break;
        case PropertyId::BorderLeftColor: s.border_color[3] = d.data.c4[0]; break;
        case PropertyId::BackgroundImage:
            if (d.flags == 1 && extras != nullptr) { s.background_image.clear(); s.background_gradient = extras->gradients[d.data.aux]; }
            else if (d.flags == 2) { s.background_image.clear(); (void)parse_gradient_value(strings[d.data.aux], s.background_gradient); }
            else { s.background_gradient = BackgroundGradient{}; s.background_image = strings[d.data.aux]; }
            break;
        case PropertyId::BackgroundSlice: for (int i = 0; i < 4; ++i) s.background_slice[i] = d.data.f4[i]; s.background_slice_set = true; break;
        case PropertyId::BackgroundSliceScale: s.background_slice_scale = d.data.f4[0]; break;
        case PropertyId::BackgroundSliceRepeat: s.background_slice_repeat[0] = static_cast<SliceRepeat>(d.enum_value & 3u); s.background_slice_repeat[1] = static_cast<SliceRepeat>((d.enum_value >> 2) & 3u); break;
        case PropertyId::BackgroundSize: s.background_size[0] = d.data.f4[0]; s.background_size[1] = d.data.f4[1]; break;
        case PropertyId::BackgroundRepeat: s.background_repeat[0] = (d.enum_value & 1u) != 0; s.background_repeat[1] = (d.enum_value & 2u) != 0; break;
        case PropertyId::BackgroundScale: s.background_scale = static_cast<ScaleMode>(d.enum_value); break;
        case PropertyId::Tint: s.tint = d.data.c4[0]; break;
        case PropertyId::Opacity: s.opacity = d.data.f4[0]; break;
        case PropertyId::Rotate: s.rotate = d.data.f4[0]; break;
        case PropertyId::Translate: s.translate_x = d.data.l4[0]; s.translate_y = d.data.l4[1]; break;
        case PropertyId::Scale: s.scale_x = d.data.f4[0]; s.scale_y = d.data.f4[1]; break;
        case PropertyId::TransformOrigin: s.transform_origin_x = d.data.l4[0]; s.transform_origin_y = d.data.l4[1]; break;
        case PropertyId::TooltipDelay: s.tooltip_delay = d.data.f4[0]; break;
        case PropertyId::Overflow: s.overflow = static_cast<Overflow>(d.enum_value); break;
        case PropertyId::Visibility: s.visibility = static_cast<Visibility>(d.enum_value); break;
        case PropertyId::Color: s.color = d.data.c4[0]; break;
        case PropertyId::FontSize: s.font_size = d.data.f4[0]; break;
        case PropertyId::FontFamily: s.font_family = strings[d.data.aux]; break;
        case PropertyId::FontStyle:
            if ((d.flags & 1u) != 0) s.font_style = d.data.font_style.style;
            if ((d.flags & 2u) != 0) s.font_weight = d.data.font_style.weight;
            break;
        case PropertyId::FontWeight: s.font_weight = d.data.i; break;
        case PropertyId::LineHeight: s.line_height = d.data.f4[0]; break;
        case PropertyId::LetterSpacing: s.letter_spacing = d.data.f4[0]; break;
        case PropertyId::TextAlign: s.text_align = static_cast<TextAlign>(d.enum_value); break;
        case PropertyId::VerticalAlign: s.vertical_align = static_cast<VerticalAlign>(d.enum_value); break;
        case PropertyId::WhiteSpace: s.white_space = static_cast<WhiteSpace>(d.enum_value); break;
        case PropertyId::TextOverflow: s.text_overflow = static_cast<TextOverflow>(d.enum_value); break;
        case PropertyId::OverflowWrap: s.overflow_wrap = static_cast<OverflowWrap>(d.enum_value); break;
        case PropertyId::LineBreak: s.line_break = static_cast<LineBreakMode>(d.enum_value); break;
        case PropertyId::Lang: s.language = strings[d.data.aux]; break;
        case PropertyId::Direction: s.direction = static_cast<TextDirection>(d.enum_value); break;
        case PropertyId::TextShadow:
            s.text_shadow = d.data.text_shadow.enabled;
            if (d.data.text_shadow.enabled) {
                s.text_shadow_offset[0] = d.data.text_shadow.offset[0];
                s.text_shadow_offset[1] = d.data.text_shadow.offset[1];
                if ((d.flags & 1u) != 0) s.text_shadow_color = d.data.text_shadow.color;
            }
            break;
        case PropertyId::TextOutline:
            s.text_outline = d.data.text_outline.width;
            if ((d.flags & 1u) != 0) s.text_outline_color = d.data.text_outline.color;
            break;
        case PropertyId::TextOutlineColor: s.text_outline_color = d.data.c4[0]; break;
        case PropertyId::PasswordMask: s.password_mask = d.data.cp; break;
        case PropertyId::Transition: s.transitions = transitions[d.data.aux]; break;
        case PropertyId::Cursor: s.cursor = strings[d.data.aux]; break;
        case PropertyId::SoundFocus: set_sound_field(s.sounds, &UiStyleSounds::focus, 1u, strings[d.data.aux]); break;
        case PropertyId::SoundPress: set_sound_field(s.sounds, &UiStyleSounds::press, 2u, strings[d.data.aux]); break;
        case PropertyId::SoundConfirm: set_sound_field(s.sounds, &UiStyleSounds::confirm, 4u, strings[d.data.aux]); break;
        case PropertyId::SoundCancel: set_sound_field(s.sounds, &UiStyleSounds::cancel, 8u, strings[d.data.aux]); break;
        case PropertyId::SoundBus: set_sound_field(s.sounds, &UiStyleSounds::bus, 16u, strings[d.data.aux]); break;
        case PropertyId::AspectRatio: s.aspect_ratio = d.data.f4[0]; break;
        case PropertyId::Gap: s.row_gap = d.data.l4[0]; s.column_gap = d.data.l4[1]; break;
        case PropertyId::RowGap: s.row_gap = d.data.l4[0]; break;
        case PropertyId::ColumnGap: s.column_gap = d.data.l4[0]; break;
        case PropertyId::ZIndex: s.z_index_auto = d.flags != 0; s.z_index = d.data.i; break;
        case PropertyId::BoxShadow:
            if (d.flags == 1 && extras != nullptr) s.box_shadows = extras->box_shadows[d.data.aux];
            else (void)parse_box_shadow_value(strings[d.data.aux], s.box_shadows);
            break;
        case PropertyId::GridTemplateColumns:
            if (d.flags == 1 && extras != nullptr) s.grid_template_columns = extras->grid_tracks[d.data.aux];
            else (void)parse_grid_track_list(strings[d.data.aux], s.grid_template_columns, true);
            break;
        case PropertyId::GridTemplateRows:
            if (d.flags == 1 && extras != nullptr) s.grid_template_rows = extras->grid_tracks[d.data.aux];
            else (void)parse_grid_track_list(strings[d.data.aux], s.grid_template_rows, true);
            break;
        case PropertyId::GridAutoColumns:
            if (d.flags == 1 && extras != nullptr) s.grid_auto_columns = extras->grid_tracks[d.data.aux].before;
            else { GridTrackList tmp; if (parse_grid_track_list(strings[d.data.aux], tmp, false)) s.grid_auto_columns = std::move(tmp.before); }
            break;
        case PropertyId::GridAutoRows:
            if (d.flags == 1 && extras != nullptr) s.grid_auto_rows = extras->grid_tracks[d.data.aux].before;
            else { GridTrackList tmp; if (parse_grid_track_list(strings[d.data.aux], tmp, false)) s.grid_auto_rows = std::move(tmp.before); }
            break;
        case PropertyId::GridAutoFlow: s.grid_auto_flow = static_cast<GridAutoFlow>(d.enum_value); break;
        case PropertyId::GridColumn: s.grid_column_start = d.data.grid_span.start; s.grid_column_end = d.data.grid_span.end; break;
        case PropertyId::GridColumnStart: s.grid_column_start = d.data.grid_span.start; break;
        case PropertyId::GridColumnEnd: s.grid_column_end = d.data.grid_span.start; break;
        case PropertyId::GridRow: s.grid_row_start = d.data.grid_span.start; s.grid_row_end = d.data.grid_span.end; break;
        case PropertyId::GridRowStart: s.grid_row_start = d.data.grid_span.start; break;
        case PropertyId::GridRowEnd: s.grid_row_end = d.data.grid_span.start; break;
        case PropertyId::JustifyItems: s.justify_items = static_cast<Align>(d.enum_value); break;
        case PropertyId::JustifySelf: s.justify_self = static_cast<Align>(d.enum_value); break;
        case PropertyId::Unknown: break;
    }
}

bool apply_property(ComputedStyle& s, PropertyId property, std::string_view value, const ComputedStyle& parent, std::string* note) {
    value = trim(value);
    if (value == "inherit") {
        switch (property) {
            case PropertyId::Color: s.color = parent.color; return true;
            case PropertyId::FontSize: s.font_size = parent.font_size; return true;
            case PropertyId::FontFamily: s.font_family = parent.font_family; return true;
            case PropertyId::TextAlign: s.text_align = parent.text_align; return true;
            case PropertyId::VerticalAlign: s.vertical_align = parent.vertical_align; return true;
            case PropertyId::LineHeight: s.line_height = parent.line_height; return true;
            case PropertyId::SoundFocus: inherit_sound_field(s.sounds, parent.sounds, &UiStyleSounds::focus, 1u); return true;
            case PropertyId::SoundPress: inherit_sound_field(s.sounds, parent.sounds, &UiStyleSounds::press, 2u); return true;
            case PropertyId::SoundConfirm: inherit_sound_field(s.sounds, parent.sounds, &UiStyleSounds::confirm, 4u); return true;
            case PropertyId::SoundCancel: inherit_sound_field(s.sounds, parent.sounds, &UiStyleSounds::cancel, 8u); return true;
            case PropertyId::SoundBus: inherit_sound_field(s.sounds, parent.sounds, &UiStyleSounds::bus, 16u); return true;
            default: return false;
        }
    }
    float f = 0;
    Color c;
    switch (property) {
        case PropertyId::Display: return parse_word(property, value, s.display);
        case PropertyId::Position: return parse_word(property, value, s.position);
        case PropertyId::Width: return parse_length(value, s.width);
        case PropertyId::Height: return parse_length(value, s.height);
        case PropertyId::MinWidth: return parse_length(value, s.min_width);
        case PropertyId::MinHeight: return parse_length(value, s.min_height);
        case PropertyId::MaxWidth: if (value == "none") { s.max_width = Length{}; return true; } return parse_length(value, s.max_width);
        case PropertyId::MaxHeight: if (value == "none") { s.max_height = Length{}; return true; } return parse_length(value, s.max_height);
        case PropertyId::Left: return parse_length(value, s.left);
        case PropertyId::Top: return parse_length(value, s.top);
        case PropertyId::Right: return parse_length(value, s.right);
        case PropertyId::Bottom: return parse_length(value, s.bottom);
        case PropertyId::Margin: return parse_length_sides(value, s.margin);
        case PropertyId::MarginTop: return parse_length(value, s.margin[0]);
        case PropertyId::MarginRight: return parse_length(value, s.margin[1]);
        case PropertyId::MarginBottom: return parse_length(value, s.margin[2]);
        case PropertyId::MarginLeft: return parse_length(value, s.margin[3]);
        case PropertyId::Padding: { Length v[4]; if (!parse_padding_sides(value, v)) return false; for (int i = 0; i < 4; ++i) set_padding(s, i, v[i]); return true; }
        case PropertyId::PaddingTop:
        case PropertyId::PaddingRight:
        case PropertyId::PaddingBottom:
        case PropertyId::PaddingLeft: {
            Length v;
            if (!parse_padding(value, v)) return false;
            set_padding(s, property == PropertyId::PaddingTop ? 0 : property == PropertyId::PaddingRight ? 1 : property == PropertyId::PaddingBottom ? 2 : 3, v);
            return true;
        }
        case PropertyId::BorderWidth: return parse_sides(value, s.border_width);
        case PropertyId::BorderTopWidth: if (!parse_float(value, f)) return false; s.border_width[0] = f; return true;
        case PropertyId::BorderRightWidth: if (!parse_float(value, f)) return false; s.border_width[1] = f; return true;
        case PropertyId::BorderBottomWidth: if (!parse_float(value, f)) return false; s.border_width[2] = f; return true;
        case PropertyId::BorderLeftWidth: if (!parse_float(value, f)) return false; s.border_width[3] = f; return true;
        case PropertyId::BorderRadius: return parse_sides(value, s.border_radius);
        case PropertyId::BorderTopLeftRadius: if (!parse_float(value, f)) return false; s.border_radius[0] = f; return true;
        case PropertyId::BorderTopRightRadius: if (!parse_float(value, f)) return false; s.border_radius[1] = f; return true;
        case PropertyId::BorderBottomRightRadius: if (!parse_float(value, f)) return false; s.border_radius[2] = f; return true;
        case PropertyId::BorderBottomLeftRadius: if (!parse_float(value, f)) return false; s.border_radius[3] = f; return true;
        case PropertyId::FlexDirection: return parse_word(property, value, s.flex_direction);
        case PropertyId::FlexWrap: return parse_word(property, value, s.flex_wrap);
        case PropertyId::JustifyContent: return parse_word(property, value, s.justify_content);
        case PropertyId::AlignItems: return parse_word(property, value, s.align_items);
        case PropertyId::AlignSelf: return parse_word(property, value, s.align_self);
        case PropertyId::AlignContent: return parse_word(property, value, s.align_content);
        case PropertyId::FlexGrow: if (!parse_float(value, f)) return false; s.flex_grow = f; return true;
        case PropertyId::FlexShrink: if (!parse_float(value, f)) return false; s.flex_shrink = f; return true;
        case PropertyId::FlexBasis: return parse_length(value, s.flex_basis);
        case PropertyId::Flex: return parse_flex_value(value, s.flex_grow, s.flex_shrink, s.flex_basis);
        case PropertyId::BackgroundColor: if (!parse_color(value, c)) return false; s.background_color = c; return true;
        case PropertyId::BorderColor: return parse_border_colors(value, s.border_color);
        case PropertyId::BorderTopColor: if (!parse_color(value, c)) return false; s.border_color[0] = c; return true;
        case PropertyId::BorderRightColor: if (!parse_color(value, c)) return false; s.border_color[1] = c; return true;
        case PropertyId::BorderBottomColor: if (!parse_color(value, c)) return false; s.border_color[2] = c; return true;
        case PropertyId::BorderLeftColor: if (!parse_color(value, c)) return false; s.border_color[3] = c; return true;
        case PropertyId::BackgroundImage: {
            if (is_gradient_syntax(value)) {
                BackgroundGradient g;
                if (!parse_gradient_value(value, g)) return false;
                s.background_image.clear();
                s.background_gradient = std::move(g);
                return true;
            }
            s.background_gradient = BackgroundGradient{};
            s.background_image = parse_background_image_value(value);
            return true;
        }
        case PropertyId::BackgroundSlice: if (!parse_background_slice(value, s.background_slice, note)) return false; s.background_slice_set = true; return true;
        case PropertyId::BackgroundSliceScale: if (!parse_float(value, f) || f < 0) return false; s.background_slice_scale = f; return true;
        case PropertyId::BackgroundSliceRepeat: { std::uint8_t packed = 0; if (!parse_background_slice_repeat_value(value, packed)) return false; s.background_slice_repeat[0] = static_cast<SliceRepeat>(packed & 3u); s.background_slice_repeat[1] = static_cast<SliceRepeat>((packed >> 2) & 3u); return true; }
        case PropertyId::BackgroundSize: return parse_background_size_value(value, s.background_size);
        case PropertyId::BackgroundRepeat: { std::uint8_t bits = 0; if (!parse_background_repeat_value(value, bits)) return false; s.background_repeat[0] = (bits & 1u) != 0; s.background_repeat[1] = (bits & 2u) != 0; return true; }
        case PropertyId::BackgroundScale: return parse_word(property, value, s.background_scale);
        case PropertyId::Tint: if (!parse_color(value, c)) return false; s.tint = c; return true;
        case PropertyId::Opacity: if (!parse_float(value, f)) return false; s.opacity = std::clamp(f, 0.0f, 1.0f); return true;
        case PropertyId::Rotate: return parse_rotate_value(value, s.rotate);
        case PropertyId::Translate: { Length xy[2]; if (!parse_translate_value(value, xy)) return false; s.translate_x = xy[0]; s.translate_y = xy[1]; return true; }
        case PropertyId::Scale: { float xy[2]; if (!parse_scale_value(value, xy)) return false; s.scale_x = xy[0]; s.scale_y = xy[1]; return true; }
        case PropertyId::TransformOrigin: { Length xy[2]; if (!parse_transform_origin_value(value, xy)) return false; s.transform_origin_x = xy[0]; s.transform_origin_y = xy[1]; return true; }
        case PropertyId::TooltipDelay: return parse_tooltip_delay_value(value, s.tooltip_delay);
        case PropertyId::Overflow: return parse_word(property, value, s.overflow);
        case PropertyId::Visibility: return parse_word(property, value, s.visibility);
        case PropertyId::Color: if (!parse_color(value, c)) return false; s.color = c; return true;
        case PropertyId::FontSize: if (!parse_float(value, f)) return false; s.font_size = f; return true;
        case PropertyId::FontFamily: s.font_family = parse_font_family_value(value); return true;
        case PropertyId::FontStyle: {
            std::uint8_t flags = 0; FontStyle fs = FontStyle::Normal; int fw = 400;
            if (!parse_font_style_value(value, flags, fs, fw)) return false;
            if ((flags & 1u) != 0) s.font_style = fs;
            if ((flags & 2u) != 0) s.font_weight = fw;
            return true;
        }
        case PropertyId::FontWeight: return parse_font_weight_value(value, s.font_weight);
        case PropertyId::LineHeight: return parse_line_height_value(value, s.line_height);
        case PropertyId::LetterSpacing: if (!parse_float(value, f)) return false; s.letter_spacing = f; return true;
        case PropertyId::TextAlign: return parse_word(property, value, s.text_align);
        case PropertyId::VerticalAlign: return parse_word(property, value, s.vertical_align);
        case PropertyId::WhiteSpace: return parse_word(property, value, s.white_space);
        case PropertyId::TextOverflow: return parse_word(property, value, s.text_overflow);
        case PropertyId::OverflowWrap: return parse_word(property, value, s.overflow_wrap);
        case PropertyId::LineBreak: return parse_word(property, value, s.line_break);
        case PropertyId::Lang: s.language = std::string(value); return true;
        case PropertyId::Direction: return parse_word(property, value, s.direction);
        case PropertyId::TextShadow: {
            bool en = false; float off[2] = {0, 0}; std::uint8_t flags = 0; Color col;
            if (!parse_text_shadow_value(value, en, off, flags, col)) return false;
            s.text_shadow = en;
            if (en) { s.text_shadow_offset[0] = off[0]; s.text_shadow_offset[1] = off[1]; if ((flags & 1u) != 0) s.text_shadow_color = col; }
            return true;
        }
        case PropertyId::TextOutline: {
            float w = 0; std::uint8_t flags = 0; Color col;
            if (!parse_text_outline_value(value, w, flags, col)) return false;
            s.text_outline = w;
            if ((flags & 1u) != 0) s.text_outline_color = col;
            return true;
        }
        case PropertyId::TextOutlineColor: if (!parse_color(value, c)) return false; s.text_outline_color = c; return true;
        case PropertyId::PasswordMask: return parse_password_mask_value(value, s.password_mask);
        case PropertyId::Transition:
            if (!parse_transitions_value(value, s.transitions)) return false;
            note_transitions(s.transitions, note);
            return true;
        case PropertyId::Cursor: note_cursor(value, note); s.cursor = std::string(value); return true;
        case PropertyId::SoundFocus: set_sound_field(s.sounds, &UiStyleSounds::focus, 1u, parse_sound_value(value)); return true;
        case PropertyId::SoundPress: set_sound_field(s.sounds, &UiStyleSounds::press, 2u, parse_sound_value(value)); return true;
        case PropertyId::SoundConfirm: set_sound_field(s.sounds, &UiStyleSounds::confirm, 4u, parse_sound_value(value)); return true;
        case PropertyId::SoundCancel: set_sound_field(s.sounds, &UiStyleSounds::cancel, 8u, parse_sound_value(value)); return true;
        case PropertyId::SoundBus: set_sound_field(s.sounds, &UiStyleSounds::bus, 16u, parse_sound_bus_value(value)); return true;
        case PropertyId::AspectRatio: return parse_aspect_ratio_value(value, s.aspect_ratio);
        case PropertyId::Gap: { Length g[2]; if (!parse_gap_value(value, g)) return false; s.row_gap = g[0]; s.column_gap = g[1]; return true; }
        case PropertyId::RowGap: return parse_gap_length(value, s.row_gap);
        case PropertyId::ColumnGap: return parse_gap_length(value, s.column_gap);
        case PropertyId::ZIndex: { std::uint8_t a = 1; std::int32_t z = 0; if (!parse_z_index_value(value, a, z)) return false; s.z_index_auto = a != 0; s.z_index = z; return true; }
        case PropertyId::BoxShadow: return parse_box_shadow_value(value, s.box_shadows);
        case PropertyId::GridTemplateColumns: return parse_grid_track_list(value, s.grid_template_columns, true);
        case PropertyId::GridTemplateRows: return parse_grid_track_list(value, s.grid_template_rows, true);
        case PropertyId::GridAutoColumns: { GridTrackList tmp; if (!parse_grid_track_list(value, tmp, false)) return false; s.grid_auto_columns = std::move(tmp.before); return true; }
        case PropertyId::GridAutoRows: { GridTrackList tmp; if (!parse_grid_track_list(value, tmp, false)) return false; s.grid_auto_rows = std::move(tmp.before); return true; }
        case PropertyId::GridAutoFlow: return parse_grid_auto_flow_value(value, s.grid_auto_flow);
        case PropertyId::GridColumn: return parse_grid_span_value(value, s.grid_column_start, s.grid_column_end);
        case PropertyId::GridColumnStart: return parse_grid_line_value(value, s.grid_column_start);
        case PropertyId::GridColumnEnd: return parse_grid_line_value(value, s.grid_column_end);
        case PropertyId::GridRow: return parse_grid_span_value(value, s.grid_row_start, s.grid_row_end);
        case PropertyId::GridRowStart: return parse_grid_line_value(value, s.grid_row_start);
        case PropertyId::GridRowEnd: return parse_grid_line_value(value, s.grid_row_end);
        case PropertyId::JustifyItems: return parse_word(property, value, s.justify_items);
        case PropertyId::JustifySelf: return parse_word(property, value, s.justify_self);
        case PropertyId::Unknown: return false;
    }
    return false;
}

bool apply_declaration(ComputedStyle& s, std::string_view property, std::string_view value, const ComputedStyle& parent) {
    const PropertyId id = parse_property_id(property);
    return id != PropertyId::Unknown && apply_property(s, id, value, parent);
}

platform::CursorShape parse_cursor_shape(std::string_view value) noexcept {
    while (!value.empty() && std::isspace(static_cast<unsigned char>(value.front()))) value.remove_prefix(1);
    while (!value.empty() && std::isspace(static_cast<unsigned char>(value.back()))) value.remove_suffix(1);
    char buf[32];
    if (value.empty() || value.size() >= sizeof(buf)) return platform::CursorShape::Arrow;
    for (std::size_t i = 0; i < value.size(); ++i) buf[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(value[i])));
    const std::string_view k(buf, value.size());
    platform::CursorShape shape = platform::CursorShape::Arrow;
    (void)parse_word(PropertyId::Cursor, k, shape);
    return shape;
}

}  // namespace jage::ui
