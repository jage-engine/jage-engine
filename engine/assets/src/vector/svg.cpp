#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <map>
#include <memory>
#include <string>

#include "jage/assets/assets.hpp"
#include "jage/assets/vector.hpp"
#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/probes.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/json.hpp"
#include "jage/core/saturate.hpp"
#include "jage/platform/file.hpp"
#include "svg_internal.hpp"

// Bit-exact across platforms: no fused multiply-adds here, trigonometry from core::detmath (libm differs by ulps).
#if defined(__clang__)
#pragma STDC FP_CONTRACT OFF
#pragma clang fp contract(off)
#elif defined(_MSC_VER)
#pragma fp_contract(off)
#else
#pragma STDC FP_CONTRACT OFF
#endif

namespace jage::assets {
namespace {
namespace dm = core::detmath;

// the length of (dx, dy): sqrt is exactly rounded everywhere, std::hypot is libm and differs between platforms
inline double seg_len(double dx, double dy) { return std::sqrt(dx * dx + dy * dy); }
float fsin(float a) { return static_cast<float>(dm::sin(static_cast<double>(a))); }
float fcos(float a) { return static_cast<float>(dm::cos(static_cast<double>(a))); }
float ftan(float a) { return static_cast<float>(dm::tan(static_cast<double>(a))); }

// ---- a minimal XML reader: elements, attributes, nesting; entities for quotes and ampersands
using svgx::XmlNode;

using svgx::kMaxXmlDepth;  // elements nest at most this deep; every pass over the tree uses explicit stacks

bool parse_xml(std::string_view s, XmlNode& root, std::string& error) {
    std::vector<XmlNode*> stack;
    std::size_t i = 0;
    auto skip_ws = [&] { while (i < s.size() && (s[i] == ' ' || s[i] == '\n' || s[i] == '\r' || s[i] == '\t')) ++i; };
    auto decode = [](std::string v) { std::string o; for (std::size_t k = 0; k < v.size(); ++k) { if (v[k] == '&') { if (v.compare(k, 5, "&amp;") == 0) { o += '&'; k += 4; continue; } if (v.compare(k, 4, "&lt;") == 0) { o += '<'; k += 3; continue; } if (v.compare(k, 4, "&gt;") == 0) { o += '>'; k += 3; continue; } if (v.compare(k, 6, "&quot;") == 0) { o += '"'; k += 5; continue; } if (v.compare(k, 6, "&apos;") == 0) { o += '\''; k += 5; continue; } } o += v[k]; } return o; };
    while (i < s.size()) {
        const std::size_t lt = s.find('<', i);
        if (lt == std::string_view::npos) break;
        if (!stack.empty() && lt > i) stack.back()->text += decode(std::string(s.substr(i, lt - i)));  // character data (the <style> content)
        i = lt + 1;
        if (i >= s.size()) { error = "svg: unterminated tag"; return false; }
        if (s.compare(i, 8, "![CDATA[") == 0) { const std::size_t e = s.find("]]>", i); if (e == std::string_view::npos) { error = "svg: unterminated CDATA"; return false; } if (!stack.empty()) stack.back()->text += std::string(s.substr(i + 8, e - i - 8)); i = e + 3; continue; }
        if (s.compare(i, 3, "!--") == 0) { const std::size_t e = s.find("-->", i); if (e == std::string_view::npos) { error = "svg: unterminated comment"; return false; } i = e + 3; continue; }
        if (s.compare(i, 1, "?") == 0 || s.compare(i, 1, "!") == 0) { const std::size_t e = s.find('>', i); if (e == std::string_view::npos) { error = "svg: unterminated declaration"; return false; } i = e + 1; continue; }
        if (s[i] == '/') { const std::size_t e = s.find('>', i); if (e == std::string_view::npos || stack.empty()) { error = "svg: stray closing tag"; return false; } stack.pop_back(); i = e + 1; continue; }
        XmlNode node;
        const std::size_t ns = i;
        while (i < s.size() && !(s[i] == ' ' || s[i] == '>' || s[i] == '/' || s[i] == '\n' || s[i] == '\t' || s[i] == '\r')) ++i;
        node.name = std::string(s.substr(ns, i - ns));
        bool self_closing = false;
        while (true) {
            skip_ws();
            if (i >= s.size()) { error = "svg: unterminated tag"; return false; }
            if (s[i] == '/') { self_closing = true; ++i; continue; }
            if (s[i] == '>') { ++i; break; }
            const std::size_t ks = i;
            while (i < s.size() && s[i] != '=' && s[i] != ' ' && s[i] != '>' && s[i] != '/') ++i;
            std::string key(s.substr(ks, i - ks));
            skip_ws();
            std::string value;
            if (i < s.size() && s[i] == '=') {
                ++i;
                skip_ws();
                if (i < s.size() && (s[i] == '"' || s[i] == '\'')) { const char q = s[i++]; const std::size_t vs = i; while (i < s.size() && s[i] != q) ++i; value = decode(std::string(s.substr(vs, i - vs))); ++i; }
            }
            node.attrs.emplace_back(std::move(key), std::move(value));
        }
        if (stack.size() >= kMaxXmlDepth) { error = "svg: elements nested too deeply"; return false; }
        XmlNode* parent = stack.empty() ? nullptr : stack.back();
        if (parent == nullptr) { root = std::move(node); if (!self_closing) stack.push_back(&root); if (self_closing) break; }
        else { parent->children.push_back(std::move(node)); if (!self_closing) stack.push_back(&parent->children.back()); }
    }
    return !root.name.empty();
}

// ---- transforms (row-major 2x3: x' = a x + c y + e, y' = b x + d y + f)
struct M { float a = 1, b = 0, c = 0, d = 1, e = 0, f = 0; };
M mul(const M& p, const M& q) { return M{p.a * q.a + p.c * q.b, p.b * q.a + p.d * q.b, p.a * q.c + p.c * q.d, p.b * q.c + p.d * q.d, p.a * q.e + p.c * q.f + p.e, p.b * q.e + p.d * q.f + p.f}; }
VecPoint apply(const M& m, float x, float y) { return VecPoint{m.a * x + m.c * y + m.e, m.b * x + m.d * y + m.f}; }

std::vector<float> numbers(std::string_view s) {
    std::vector<float> out;
    std::size_t i = 0;
    while (i < s.size()) {
        while (i < s.size() && (s[i] == ' ' || s[i] == ',' || s[i] == '\n' || s[i] == '\t' || s[i] == '\r')) ++i;
        if (i >= s.size()) break;
        float v = 0;
        const std::size_t n = svgx::parse_number(s.substr(i), v);
        if (n == 0) { ++i; continue; }
        out.push_back(v);
        i += n;
    }
    return out;
}

// A function argument of a transform list: a number and the unit written after it (lower case, may be empty or %).
struct TArg { float v = 0; std::string unit; };

bool transform_args(std::string_view args, std::vector<TArg>& out) {
    out.clear();
    std::size_t k = 0;
    while (k < args.size()) {
        while (k < args.size() && (args[k] == ' ' || args[k] == ',' || args[k] == '\t' || args[k] == '\n' || args[k] == '\r')) ++k;
        if (k >= args.size()) break;
        TArg a;
        const std::size_t n = svgx::parse_number(args.substr(k), a.v);
        if (n == 0) return false;
        k += n;
        const std::size_t us = k;
        while (k < args.size() && ((args[k] >= 'a' && args[k] <= 'z') || (args[k] >= 'A' && args[k] <= 'Z') || args[k] == '%')) ++k;
        for (std::size_t q = us; q < k; ++q) a.unit += args[q] >= 'A' && args[q] <= 'Z' ? static_cast<char>(args[q] - 'A' + 'a') : args[q];
        out.push_back(std::move(a));
        if (out.size() > 8) return false;
    }
    return true;
}
// a length in px; `ref` is what 100% is
bool length_px(const TArg& a, float ref, float& out) {
    const std::string& u = a.unit;
    if (u.empty() || u == "px") out = a.v;
    else if (u == "%") out = a.v / 100.0f * ref;
    else if (u == "pt") out = a.v * (4.0f / 3.0f);
    else if (u == "pc" || u == "em" || u == "rem") out = a.v * 16.0f;
    else if (u == "in") out = a.v * 96.0f;
    else if (u == "cm") out = a.v * (96.0f / 2.54f);
    else if (u == "mm") out = a.v * (96.0f / 25.4f);
    else if (u == "q") out = a.v * (96.0f / 101.6f);
    else if (u == "ex" || u == "ch") out = a.v * 8.0f;
    else return false;
    return true;
}
// an angle in degrees; the CSS transform property writes angles with units (SVG attributes never do)
bool angle_deg(const TArg& a, float& out) {
    const std::string& u = a.unit;
    if (u.empty() || u == "deg") out = a.v;
    else if (u == "grad") out = a.v * 0.9f;
    else if (u == "turn") out = a.v * 360.0f;
    else if (u == "rad") out = a.v * (180.0f / 3.14159265f);
    else return false;
    return true;
}

// The matrix of a transform list; translate percentages refer to the reference box `ref_w` x `ref_h`.
M parse_transform(std::string_view t, float ref_w = 0, float ref_h = 0) {
    M m;
    std::size_t i = 0;
    while (i < t.size()) {
        const std::size_t open = t.find('(', i);
        if (open == std::string_view::npos) break;
        const std::size_t close = t.find(')', open);
        if (close == std::string_view::npos) break;
        std::string name(t.substr(i, open - i));
        name.erase(std::remove_if(name.begin(), name.end(), [](char c) { return c == ' ' || c == ',' || c == '\t' || c == '\n' || c == '\r'; }), name.end());
        std::vector<TArg> v;
        M n;
        if (transform_args(t.substr(open + 1, close - open - 1), v) && !v.empty()) {
            float x = 0, y = 0, deg = 0;
            if (name == "translate" || name == "translateX" || name == "translateY") {
                const bool ok0 = length_px(v[0], name == "translateY" ? ref_h : ref_w, x), ok1 = v.size() > 1 && name == "translate" ? length_px(v[1], ref_h, y) : true;
                if (ok0 && ok1) { if (name == "translateY") n.f = x; else { n.e = x; n.f = name == "translate" && v.size() > 1 ? y : 0; } }
            } else if (name == "scale") { n.a = v[0].v; n.d = v.size() > 1 ? v[1].v : v[0].v; }
            else if (name == "scaleX") n.a = v[0].v;
            else if (name == "scaleY") n.d = v[0].v;
            else if (name == "rotate" || name == "rotateZ") {
                if (angle_deg(v[0], deg)) {
                    const float r = deg * 3.14159265f / 180.0f;
                    n.a = fcos(r); n.b = fsin(r); n.c = -fsin(r); n.d = fcos(r);
                    if (v.size() >= 3) { const M t1{1, 0, 0, 1, v[1].v, v[2].v}, t2{1, 0, 0, 1, -v[1].v, -v[2].v}; n = mul(mul(t1, n), t2); }
                }
            } else if (name == "matrix" && v.size() >= 6) { n = M{v[0].v, v[1].v, v[2].v, v[3].v, v[4].v, v[5].v}; }
            else if (name == "skewX") { if (angle_deg(v[0], deg)) n.c = ftan(deg * 3.14159265f / 180.0f); }
            else if (name == "skewY") { if (angle_deg(v[0], deg)) n.b = ftan(deg * 3.14159265f / 180.0f); }
            else if (name == "skew") {
                if (angle_deg(v[0], deg)) n.c = ftan(deg * 3.14159265f / 180.0f);
                if (v.size() > 1 && angle_deg(v[1], deg)) n.b = ftan(deg * 3.14159265f / 180.0f);
            }
        }
        m = mul(m, n);
        i = close + 1;
    }
    return m;
}

bool ieq(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) { const char x = a[i] >= 'A' && a[i] <= 'Z' ? static_cast<char>(a[i] - 'A' + 'a') : a[i], y = b[i] >= 'A' && b[i] <= 'Z' ? static_cast<char>(b[i] - 'A' + 'a') : b[i]; if (x != y) return false; }
    return true;
}

// opacity, fill-opacity, stroke-opacity and stop-opacity: a number or a percentage, clamped to 0..1 (SVG 2 painting 13.4.3).
bool parse_opacity(std::string_view v, float& out) {
    const auto n = numbers(v);
    if (n.empty() || std::isnan(n[0])) return false;
    out = std::clamp(v.find('%') != std::string_view::npos ? n[0] / 100.0f : n[0], 0.0f, 1.0f);
    return true;
}

// A <length-percentage> or <number> (a user unit): the value in px, or the percentage.
struct LenVal { float v = 0; bool pct = false; };
// The length at the start of `s`; the number of characters used, 0 when `s` does not start with one.
std::size_t parse_len(std::string_view s, LenVal& out) {
    float f = 0;
    const std::size_t n = svgx::parse_number(s, f);
    if (n == 0 || !std::isfinite(f)) return 0;
    std::size_t k = n;
    while (k < s.size() && ((s[k] >= 'a' && s[k] <= 'z') || (s[k] >= 'A' && s[k] <= 'Z') || s[k] == '%')) ++k;
    TArg a;
    a.v = f;
    for (std::size_t q = n; q < k; ++q) a.unit += s[q] >= 'A' && s[q] <= 'Z' ? static_cast<char>(s[q] - 'A' + 'a') : s[q];
    if (a.unit == "%") { out = LenVal{f, true}; return k; }
    float px = 0;
    if (!length_px(a, 0, px)) return 0;
    out = LenVal{px, false};
    return k;
}
// A list of lengths separated by commas and white space; false when any item is malformed.
bool parse_len_list(std::string_view s, std::vector<LenVal>& out, std::size_t max_items) {
    out.clear();
    std::size_t i = 0;
    while (i < s.size()) {
        while (i < s.size() && (s[i] == ' ' || s[i] == ',' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r')) ++i;
        if (i >= s.size()) break;
        LenVal l;
        const std::size_t n = parse_len(s.substr(i), l);
        if (n == 0 || out.size() >= max_items) return false;
        out.push_back(l);
        i += n;
    }
    return true;
}

// A <paint> value (SVG 2 painting 13.2); currentColor stays a keyword until the painting element resolves it.
struct Paint {
    enum class Kind : std::uint8_t { Color, Current, Ref } kind = Kind::Color;
    std::uint32_t rgba = 0x000000FF;  // Color
    std::string expr;                 // Color: a colour function that contains currentcolor, evaluated where the paint is used
    std::string id;                   // Ref: the fragment id, empty when the url is not a local #id
    bool fallback_current = false;    // Ref: the fallback is currentColor
    std::uint32_t fallback = 0;       // Ref: the fallback colour, 0 = none
    std::string fallback_expr;        // Ref: the fallback is a colour function that contains currentcolor
};

struct Style {
    Paint fill, stroke;
    std::uint32_t color = 0x000000FF;  // the `color` property: the colour currentColor resolves to
    float fill_opacity = 1, stroke_opacity = 1;
    LenVal stroke_width{1, false}; bool even_odd = false; bool hidden = false;  // hidden: visibility is not visible
    VecCap cap = VecCap::Butt; VecJoin join = VecJoin::Miter; float miter_limit = 4;  // stroke-linecap, -linejoin, -miterlimit
    std::vector<LenVal> dashes; LenVal dash_offset{0, false};                         // stroke-dasharray (empty: none), -dashoffset
    bool clip_even_odd = false;       // clip-rule
    bool linear_filters = true;       // color-interpolation-filters: linearRGB (the initial value) or sRGB
    bool linear_interp = false;       // color-interpolation, used by the luminance of a mask
    float opacity = 1;      // opacity composed down the tree: this element's times its ancestors'
    float own_opacity = 1;  // the opacity property of this element alone (not inherited)
    // properties that are not inherited
    bool display_none = false;
    bool overflow_visible = false;
    std::string transform;  // the transform property or attribute, a transform list
    svgx::CssColor stop_color;
    float stop_opacity = 1;
    std::string clip_path, mask, filter;  // the property values, empty for none
    svgx::CssColor flood_color;           // black
    float flood_opacity = 1;
    svgx::CssColor lighting_color{0xFFFFFFFFu, false, {}};
    bool mask_alpha = false;              // mask-type: alpha
    LenVal origin_x{0, false}, origin_y{0, false};  // transform-origin (SVG elements start at 0 0)
    enum class TBox : std::uint8_t { View, Fill, Stroke } tbox = TBox::View;  // transform-box
    Style() { stroke.rgba = 0; }
};

// url(#id) [fallback]: false when the value is malformed.
bool parse_paint_url(std::string_view s, Paint& out) {
    if (s.compare(0, 4, "url(") != 0) return false;
    const std::size_t close = s.find(')');
    if (close == std::string_view::npos) return false;
    std::string_view ref = svgx::trim(s.substr(4, close - 4));
    if (ref.size() >= 2 && (ref.front() == '"' || ref.front() == '\'') && ref.back() == ref.front()) ref = svgx::trim(ref.substr(1, ref.size() - 2));
    Paint p;
    p.kind = Paint::Kind::Ref;
    p.id = ref.empty() || ref.front() != '#' ? std::string() : std::string(ref.substr(1));
    p.rgba = 0;
    const std::string_view rest = svgx::trim(s.substr(close + 1));
    if (!rest.empty() && !ieq(rest, "none")) {
        svgx::CssColor c;
        if (!svgx::parse_css_color(rest, c)) return false;
        p.fallback_current = c.current;
        p.fallback = c.current ? 0 : c.rgba;
        p.fallback_expr = c.expr;
    }
    out = std::move(p);
    return true;
}

bool parse_paint(std::string_view value, Paint& out) {
    value = svgx::trim(value);
    if (value.empty()) return false;
    if (value.compare(0, 4, "url(") == 0) return parse_paint_url(value, out);
    if (ieq(value, "none")) { out = Paint{}; out.rgba = 0; return true; }
    svgx::CssColor c;
    if (!svgx::parse_css_color(value, c)) return false;
    out = Paint{};
    if (c.current) out.kind = Paint::Kind::Current; else { out.rgba = c.rgba; out.expr = c.expr; }
    return true;
}

// A supported transform list (matrix, translate[XY], scale[XY], rotate, skew[XY]); rotate3d() and perspective() are not.
bool valid_transform_list(std::string_view t) {
    std::size_t i = 0;
    bool any = false;
    while (true) {
        while (i < t.size() && (t[i] == ' ' || t[i] == ',' || t[i] == '\t' || t[i] == '\n' || t[i] == '\r')) ++i;
        if (i >= t.size()) return any;
        const std::size_t name_start = i;
        while (i < t.size() && ((t[i] >= 'a' && t[i] <= 'z') || (t[i] >= 'A' && t[i] <= 'Z') || (t[i] >= '0' && t[i] <= '9'))) ++i;
        const std::string_view name = t.substr(name_start, i - name_start);
        while (i < t.size() && t[i] == ' ') ++i;
        if (i >= t.size() || t[i] != '(') return false;
        const std::size_t close = t.find(')', i);
        if (close == std::string_view::npos) return false;
        std::vector<TArg> args;
        if (!transform_args(t.substr(i + 1, close - i - 1), args)) return false;
        const std::size_t count = args.size();
        float scratch = 0;
        auto lengths_ok = [&](std::size_t from, std::size_t to) { for (std::size_t k = from; k < to && k < count; ++k) if (!length_px(args[k], 0, scratch)) return false; return true; };
        auto angle_ok = [&](std::size_t k) { return k < count && angle_deg(args[k], scratch); };
        auto plain = [&](std::size_t from, std::size_t to) { for (std::size_t k = from; k < to && k < count; ++k) if (!args[k].unit.empty()) return false; return true; };
        bool ok = false;
        if (name == "matrix") ok = count == 6 && plain(0, 6);
        else if (name == "translate") ok = (count == 1 || count == 2) && lengths_ok(0, count);
        else if (name == "translateX" || name == "translateY") ok = count == 1 && lengths_ok(0, 1);
        else if (name == "scale") ok = (count == 1 || count == 2) && plain(0, count);
        else if (name == "scaleX" || name == "scaleY") ok = count == 1 && plain(0, 1);
        else if (name == "rotate") ok = (count == 1 && angle_ok(0)) || (count == 3 && angle_ok(0) && plain(1, 3));
        else if (name == "rotateZ") ok = count == 1 && angle_ok(0);
        else if (name == "skewX" || name == "skewY") ok = count == 1 && angle_ok(0);
        else if (name == "skew") ok = (count == 1 && angle_ok(0)) || (count == 2 && angle_ok(0) && angle_ok(1));
        if (!ok) return false;
        any = true;
        i = close + 1;
    }
}

// url(#id), url("#id") or url('#id') at the start of `s`: the id (empty if not a local #id) and the characters used.
bool parse_url(std::string_view s, std::string& id, std::size_t& used) {
    if (s.size() < 5 || !ieq(s.substr(0, 4), "url(")) return false;
    const std::size_t close = s.find(')');
    if (close == std::string_view::npos) return false;
    std::string_view ref = svgx::trim(s.substr(4, close - 4));
    if (ref.size() >= 2 && (ref.front() == '"' || ref.front() == '\'') && ref.back() == ref.front()) ref = svgx::trim(ref.substr(1, ref.size() - 2));
    id = ref.empty() || ref.front() != '#' ? std::string() : std::string(ref.substr(1));
    used = close + 1;
    return true;
}

// The CSS filter functions of Filter Effects 1 section 13 and url() references, as the list `filter` holds.
struct FilterItem {
    enum class Kind : std::uint8_t { Url, Blur, DropShadow, Grayscale, Sepia, Saturate, HueRotate, Invert, Opacity, Brightness, Contrast } kind = Kind::Url;
    std::string id;             // Url
    float amount = 0;           // the number of the function; blur: the standard deviation in px; hue-rotate: degrees
    float dx = 0, dy = 0;       // drop-shadow offsets in px
    bool has_color = false;
    svgx::CssColor color;       // drop-shadow
};

bool parse_filter_list(std::string_view s, std::vector<FilterItem>& out) {
    out.clear();
    s = svgx::trim(s);
    std::size_t i = 0;
    while (i < s.size()) {
        while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r')) ++i;
        if (i >= s.size()) break;
        if (out.size() >= 16) return false;
        FilterItem item;
        std::size_t used = 0;
        if (parse_url(s.substr(i), item.id, used)) { item.kind = FilterItem::Kind::Url; out.push_back(std::move(item)); i += used; continue; }
        const std::size_t open = s.find('(', i);
        if (open == std::string_view::npos) return false;
        const std::size_t close = s.find(')', open);
        if (close == std::string_view::npos) return false;
        std::string name;
        for (std::size_t k = i; k < open; ++k) name += s[k] >= 'A' && s[k] <= 'Z' ? static_cast<char>(s[k] - 'A' + 'a') : s[k];
        const std::string_view body = svgx::trim(s.substr(open + 1, close - open - 1));
        i = close + 1;
        // an <number> or <percentage>; empty means the default
        auto amount = [&](float def, bool nonneg, float& dst) {
            if (body.empty()) { dst = def; return true; }
            float f = 0;
            const std::size_t n = svgx::parse_number(body, f);
            if (n == 0 || !std::isfinite(f)) return false;
            if (n < body.size()) { if (body.substr(n) != "%") return false; f /= 100.0f; }
            if (nonneg && f < 0) return false;
            dst = f;
            return true;
        };
        using K = FilterItem::Kind;
        if (name == "blur") {
            LenVal l;
            if (body.empty()) item.amount = 0;
            else { if (parse_len(body, l) != body.size() || l.pct || l.v < 0) return false; item.amount = l.v; }
            item.kind = K::Blur;
        } else if (name == "hue-rotate") {
            float deg = 0;
            if (!body.empty()) {
                std::vector<TArg> a;
                if (!transform_args(body, a) || a.size() != 1) return false;
                if (!angle_deg(a[0], deg)) return false;
            }
            item.amount = deg; item.kind = K::HueRotate;
        } else if (name == "drop-shadow") {
            // [ <color>? && <length>{2,3} ] in any order
            std::vector<LenVal> lens;
            std::string color_text;
            std::size_t k = 0;
            while (k < body.size()) {
                while (k < body.size() && (body[k] == ' ' || body[k] == '\t' || body[k] == '\n' || body[k] == '\r')) ++k;
                if (k >= body.size()) break;
                LenVal l;
                const std::size_t n = parse_len(body.substr(k), l);
                if (n > 0 && !l.pct) { lens.push_back(l); k += n; continue; }
                int depth = 0;
                std::size_t e = k;
                while (e < body.size() && (depth > 0 || !(body[e] == ' ' || body[e] == '\t'))) { if (body[e] == '(') ++depth; else if (body[e] == ')') --depth; ++e; }
                if (!color_text.empty()) return false;
                color_text = std::string(body.substr(k, e - k));
                k = e;
            }
            if (lens.size() < 2 || lens.size() > 3 || (lens.size() == 3 && lens[2].v < 0)) return false;
            if (!color_text.empty()) { if (!svgx::parse_css_color(color_text, item.color)) return false; item.has_color = true; }
            item.dx = lens[0].v; item.dy = lens[1].v; item.amount = lens.size() == 3 ? lens[2].v : 0.0f; item.kind = K::DropShadow;
        } else if (name == "grayscale") { if (!amount(1, true, item.amount)) return false; item.kind = K::Grayscale; }
        else if (name == "sepia") { if (!amount(1, true, item.amount)) return false; item.kind = K::Sepia; }
        else if (name == "saturate") { if (!amount(1, true, item.amount)) return false; item.kind = K::Saturate; }
        else if (name == "invert") { if (!amount(1, true, item.amount)) return false; item.kind = K::Invert; }
        else if (name == "opacity") { if (!amount(1, true, item.amount)) return false; item.kind = K::Opacity; }
        else if (name == "brightness") { if (!amount(1, true, item.amount)) return false; item.kind = K::Brightness; }
        else if (name == "contrast") { if (!amount(1, true, item.amount)) return false; item.kind = K::Contrast; }
        else return false;
        out.push_back(std::move(item));
    }
    return !out.empty();
}

// clip-path: none | <url> | <basic-shape> || <geometry-box>. Returns false for a value that is none of these.
bool valid_clip_path(std::string_view v) {
    std::string id;
    std::size_t used = 0;
    if (parse_url(v, id, used)) return svgx::trim(v.substr(used)).empty();
    static constexpr std::string_view boxes[] = {"fill-box", "stroke-box", "view-box", "border-box", "padding-box", "content-box", "margin-box"};
    static constexpr std::string_view shapes[] = {"inset", "circle", "ellipse", "polygon", "path"};
    bool any_shape = false, any_box = false;
    std::size_t i = 0;
    while (i < v.size()) {
        while (i < v.size() && (v[i] == ' ' || v[i] == '\t' || v[i] == '\n' || v[i] == '\r')) ++i;
        if (i >= v.size()) break;
        std::size_t e = i;
        while (e < v.size() && (std::isalnum(static_cast<unsigned char>(v[e])) != 0 || v[e] == '-')) ++e;
        const std::string_view word = v.substr(i, e - i);
        if (e < v.size() && v[e] == '(') {
            int depth = 0;
            std::size_t q = e;
            for (; q < v.size(); ++q) { if (v[q] == '(') ++depth; else if (v[q] == ')' && --depth == 0) break; }
            if (q >= v.size() || any_shape) return false;
            bool known = false;
            for (const std::string_view sh : shapes) if (ieq(word, sh)) known = true;
            if (!known) return false;
            any_shape = true;
            i = q + 1;
        } else {
            bool known = false;
            for (const std::string_view b : boxes) if (ieq(word, b)) known = true;
            if (!known || any_box) return false;
            any_box = true;
            i = e;
        }
    }
    return any_shape || any_box;
}

// transform-origin (CSS Transforms 1 section 5): one to three values, keywords as percentages. The z offset is dropped.
bool parse_origin(std::string_view v, LenVal& ox, LenVal& oy) {
    std::vector<std::string_view> w;
    std::size_t i = 0;
    while (i < v.size()) {
        while (i < v.size() && (v[i] == ' ' || v[i] == '\t' || v[i] == '\n' || v[i] == '\r')) ++i;
        if (i >= v.size()) break;
        const std::size_t st = i;
        while (i < v.size() && !(v[i] == ' ' || v[i] == '\t' || v[i] == '\n' || v[i] == '\r')) ++i;
        w.push_back(v.substr(st, i - st));
    }
    if (w.empty() || w.size() > 3) return false;
    // 0 = horizontal keyword, 1 = vertical keyword, 2 = centre (either), 3 = a length
    auto classify = [&](std::string_view t, LenVal& out) {
        if (ieq(t, "left")) { out = LenVal{0, true}; return 0; }
        if (ieq(t, "right")) { out = LenVal{100, true}; return 0; }
        if (ieq(t, "top")) { out = LenVal{0, true}; return 1; }
        if (ieq(t, "bottom")) { out = LenVal{100, true}; return 1; }
        if (ieq(t, "center")) { out = LenVal{50, true}; return 2; }
        if (parse_len(t, out) == t.size()) return 3;
        return -1;
    };
    LenVal a, b;
    const int ca = classify(w[0], a);
    if (ca < 0) return false;
    if (w.size() == 3) { LenVal z; if (classify(w[2], z) != 3 || z.pct) return false; }
    if (w.size() == 1) {
        ox = ca == 1 ? LenVal{50, true} : a;
        oy = ca == 1 ? a : LenVal{50, true};
        return true;
    }
    const int cb = classify(w[1], b);
    if (cb < 0) return false;
    if (ca == 1 || cb == 0) { if (ca == 0 || cb == 1 || ca == 3 || cb == 3) return false; ox = b; oy = a; return true; }  // vertical first, or horizontal second: keywords in the other order
    if (ca == 3 || ca == 2 || ca == 0) { if (cb == 0) return false; ox = a; oy = b; return true; }
    return false;
}

// Applies one declaration to an element whose parent has style `parent`; false when the value is invalid for the property.
bool apply_property(std::string_view name, std::string_view raw, Style& st, const Style& parent) {
    const std::string_view v = svgx::trim(raw);
    if (v.empty()) return false;
    const bool inherit = ieq(v, "inherit"), initial = ieq(v, "initial"), unset = ieq(v, "unset");
    const Style def;
    // CSS-wide keywords: inherited properties take the parent's value for inherit and unset, every property takes its initial value for initial
    auto wide = [&](auto Style::*field, bool is_inherited) {
        if (initial || (unset && !is_inherited)) { st.*field = def.*field; return true; }
        if (inherit || unset) { st.*field = parent.*field; return true; }
        return false;
    };
    const bool is_wide = inherit || initial || unset;
    if (name == "fill") { if (is_wide) return wide(&Style::fill, true); return parse_paint(v, st.fill); }
    if (name == "stroke") { if (is_wide) return wide(&Style::stroke, true); return parse_paint(v, st.stroke); }
    if (name == "color") {
        if (is_wide) return wide(&Style::color, true);
        svgx::CssColor c;
        if (!svgx::parse_css_color(v, c)) return false;
        st.color = svgx::resolve_css_color(c, parent.color);  // currentColor in `color` is the inherited colour
        return true;
    }
    if (name == "stroke-width") {
        if (is_wide) return wide(&Style::stroke_width, true);
        LenVal l;
        if (parse_len(v, l) != v.size() || !(l.v >= 0)) return false;
        st.stroke_width = l;
        return true;
    }
    if (name == "stroke-linecap") {
        if (is_wide) return wide(&Style::cap, true);
        if (ieq(v, "butt")) st.cap = VecCap::Butt; else if (ieq(v, "round")) st.cap = VecCap::Round; else if (ieq(v, "square")) st.cap = VecCap::Square; else return false;
        return true;
    }
    if (name == "stroke-linejoin") {
        if (is_wide) return wide(&Style::join, true);
        if (ieq(v, "miter")) st.join = VecJoin::Miter; else if (ieq(v, "miter-clip")) st.join = VecJoin::MiterClip; else if (ieq(v, "round")) st.join = VecJoin::Round;
        else if (ieq(v, "bevel")) st.join = VecJoin::Bevel; else if (ieq(v, "arcs")) st.join = VecJoin::Arcs; else return false;
        return true;
    }
    if (name == "stroke-miterlimit") {
        if (is_wide) return wide(&Style::miter_limit, true);
        float f = 0;
        const std::size_t n = svgx::parse_number(v, f);
        if (n == 0 || n != v.size() || !std::isfinite(f) || f < 0) return false;  // a negative value is invalid and ignored
        st.miter_limit = f;
        return true;
    }
    if (name == "stroke-dasharray") {
        if (is_wide) return wide(&Style::dashes, true);
        if (ieq(v, "none")) { st.dashes.clear(); return true; }
        std::vector<LenVal> list;
        if (!parse_len_list(v, list, 256) || list.empty()) return false;
        for (const LenVal& l : list) if (!(l.v >= 0)) return false;  // a negative value makes the list invalid
        st.dashes = std::move(list);
        return true;
    }
    if (name == "stroke-dashoffset") {
        if (is_wide) return wide(&Style::dash_offset, true);
        LenVal l;
        if (parse_len(v, l) != v.size()) return false;
        st.dash_offset = l;
        return true;
    }
    if (name == "clip-rule") {
        if (is_wide) return wide(&Style::clip_even_odd, true);
        if (ieq(v, "evenodd")) st.clip_even_odd = true; else if (ieq(v, "nonzero")) st.clip_even_odd = false; else return false;
        return true;
    }
    if (name == "color-interpolation-filters") {
        if (is_wide) return wide(&Style::linear_filters, true);
        if (ieq(v, "linearrgb")) st.linear_filters = true; else if (ieq(v, "srgb") || ieq(v, "auto")) st.linear_filters = false; else return false;
        return true;
    }
    if (name == "color-interpolation") {
        if (is_wide) return wide(&Style::linear_interp, true);
        if (ieq(v, "linearrgb")) st.linear_interp = true; else if (ieq(v, "srgb") || ieq(v, "auto")) st.linear_interp = false; else return false;
        return true;
    }
    // the properties of masking, filters and transforms are not inherited either: inherit takes the parent's own value
    auto wide_own = [&](auto Style::*field) {
        if (initial || unset) { st.*field = def.*field; return true; }
        st.*field = parent.*field;
        return true;
    };
    if (name == "clip-path") {
        if (is_wide) return wide_own(&Style::clip_path);
        if (ieq(v, "none")) { st.clip_path.clear(); return true; }
        if (!valid_clip_path(v)) return false;
        st.clip_path = std::string(v);
        return true;
    }
    if (name == "mask") {
        if (is_wide) return wide_own(&Style::mask);
        if (ieq(v, "none")) { st.mask.clear(); return true; }
        st.mask = std::string(v);  // a mask reference is used when it is a url(); other mask layers are not drawn
        return true;
    }
    if (name == "filter") {
        if (is_wide) return wide_own(&Style::filter);
        if (ieq(v, "none")) { st.filter.clear(); return true; }
        std::vector<FilterItem> items;
        if (!parse_filter_list(v, items)) return false;
        st.filter = std::string(v);
        return true;
    }
    if (name == "mask-type") {
        if (is_wide) return wide_own(&Style::mask_alpha);
        if (ieq(v, "alpha")) st.mask_alpha = true; else if (ieq(v, "luminance")) st.mask_alpha = false; else return false;
        return true;
    }
    if (name == "flood-color") {
        if (is_wide) return wide_own(&Style::flood_color);
        return svgx::parse_css_color(v, st.flood_color);
    }
    if (name == "flood-opacity") {
        if (is_wide) return wide_own(&Style::flood_opacity);
        return parse_opacity(v, st.flood_opacity);
    }
    if (name == "lighting-color") {
        if (is_wide) return wide_own(&Style::lighting_color);
        return svgx::parse_css_color(v, st.lighting_color);
    }
    if (name == "transform-origin") {
        if (initial || unset) { st.origin_x = def.origin_x; st.origin_y = def.origin_y; return true; }
        if (inherit) { st.origin_x = parent.origin_x; st.origin_y = parent.origin_y; return true; }
        return parse_origin(v, st.origin_x, st.origin_y);
    }
    if (name == "transform-box") {
        if (is_wide) return wide_own(&Style::tbox);
        if (ieq(v, "view-box")) st.tbox = Style::TBox::View;
        else if (ieq(v, "fill-box") || ieq(v, "content-box")) st.tbox = Style::TBox::Fill;      // an SVG element has no CSS box: content-box is fill-box
        else if (ieq(v, "stroke-box") || ieq(v, "border-box")) st.tbox = Style::TBox::Stroke;   // and border-box is stroke-box
        else return false;
        return true;
    }
    if (name == "fill-rule") {
        if (is_wide) return wide(&Style::even_odd, true);
        if (ieq(v, "evenodd")) st.even_odd = true; else if (ieq(v, "nonzero")) st.even_odd = false; else return false;
        return true;
    }
    if (name == "fill-opacity") { if (is_wide) return wide(&Style::fill_opacity, true); return parse_opacity(v, st.fill_opacity); }
    if (name == "stroke-opacity") { if (is_wide) return wide(&Style::stroke_opacity, true); return parse_opacity(v, st.stroke_opacity); }
    if (name == "visibility") {
        if (is_wide) return wide(&Style::hidden, true);
        if (ieq(v, "visible")) st.hidden = false; else if (ieq(v, "hidden") || ieq(v, "collapse")) st.hidden = true; else return false;
        return true;
    }
    // properties that are not inherited: inherit takes the parent's computed value, initial and unset the initial one
    if (name == "opacity") {
        if (initial || unset) { st.own_opacity = 1; return true; }
        if (inherit) { st.own_opacity = parent.own_opacity; return true; }
        return parse_opacity(v, st.own_opacity);
    }
    if (name == "display") {
        if (initial || unset) { st.display_none = false; return true; }
        if (inherit) { st.display_none = parent.display_none; return true; }
        if (ieq(v, "none")) { st.display_none = true; return true; }
        for (const char c : v) if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '-' || c == ' ')) return false;
        st.display_none = false;
        return true;
    }
    if (name == "overflow") {
        if (initial || unset) { st.overflow_visible = false; return true; }
        if (inherit) { st.overflow_visible = parent.overflow_visible; return true; }
        if (ieq(v, "visible") || ieq(v, "auto")) st.overflow_visible = true; else if (ieq(v, "hidden") || ieq(v, "scroll") || ieq(v, "clip")) st.overflow_visible = false; else return false;
        return true;
    }
    if (name == "stop-color") {
        if (initial || unset) { st.stop_color = svgx::CssColor{}; return true; }
        if (inherit) { st.stop_color = parent.stop_color; return true; }
        return svgx::parse_css_color(v, st.stop_color);
    }
    if (name == "stop-opacity") {
        if (initial || unset) { st.stop_opacity = 1; return true; }
        if (inherit) { st.stop_opacity = parent.stop_opacity; return true; }
        return parse_opacity(v, st.stop_opacity);
    }
    if (name == "transform") {
        if (initial || unset || ieq(v, "none")) { st.transform.clear(); return true; }
        if (inherit) { st.transform = parent.transform; return true; }
        if (!valid_transform_list(v)) return false;  // an unsupported function makes the declaration invalid, the next lower one applies
        st.transform = std::string(v);
        return true;
    }
    return true;  // not a property of this reader: nothing to apply
}

// @supports (name: value): the property is one this reader applies and the value is valid for it.
bool declaration_is_supported(std::string_view name, std::string_view value) {
    static constexpr std::string_view known[] = {"color", "fill", "stroke", "stroke-width", "fill-rule", "fill-opacity", "stroke-opacity", "visibility", "opacity", "display", "overflow", "stop-color", "stop-opacity", "transform",
        "stroke-linecap", "stroke-linejoin", "stroke-miterlimit", "stroke-dasharray", "stroke-dashoffset", "clip-path", "clip-rule", "mask", "mask-type", "filter", "flood-color", "flood-opacity", "lighting-color", "color-interpolation", "color-interpolation-filters", "transform-origin", "transform-box"};
    bool found = false;
    for (const std::string_view k : known) if (k == name) found = true;
    if (!found) return false;
    Style st;
    const Style parent;
    return apply_property(name, value, st, parent);
}

bool is_presentation_attribute(std::string_view k) {
    static constexpr std::string_view names[] = {"fill", "stroke", "stroke-width", "fill-rule", "opacity", "fill-opacity", "stroke-opacity", "display", "visibility", "color", "stop-color", "stop-opacity", "overflow", "transform",
        "stroke-linecap", "stroke-linejoin", "stroke-miterlimit", "stroke-dasharray", "stroke-dashoffset", "clip-path", "clip-rule", "mask", "mask-type", "filter", "flood-color", "flood-opacity", "lighting-color", "color-interpolation", "color-interpolation-filters", "transform-origin"};
    for (const std::string_view n : names) if (k == n) return true;
    return false;
}

// The cascade (CSS Cascade 4 6.1): presentation attributes, sheet rules, style attribute, then !important sheet and style.
Style cascade_style(const svgx::Stylesheet& sheet, const XmlNode& n, const XmlNode* scope, const Style& parent) {
    Style st = parent;
    st.display_none = false; st.overflow_visible = false; st.transform.clear(); st.stop_color = svgx::CssColor{}; st.stop_opacity = 1; st.own_opacity = 1;
    st.clip_path.clear(); st.mask.clear(); st.filter.clear(); st.flood_color = svgx::CssColor{}; st.flood_opacity = 1; st.lighting_color = svgx::CssColor{0xFFFFFFFFu, false, {}}; st.mask_alpha = false;
    st.origin_x = LenVal{0, false}; st.origin_y = LenVal{0, false}; st.tbox = Style::TBox::View;
    struct Cand { std::uint32_t layer; std::uint32_t spec; std::uint64_t order; std::string_view name, value; };
    std::vector<Cand> cands;
    std::uint64_t order = 0;
    for (const auto& [k, val] : n.attrs) if (is_presentation_attribute(k)) cands.push_back(Cand{0, 0, order++, k, val});
    std::vector<svgx::MatchedDeclaration> matched;
    sheet.matching(n, scope, matched);
    for (const svgx::MatchedDeclaration& m : matched) cands.push_back(Cand{m.decl->important ? 3u : 1u, m.specificity, m.order, m.decl->name, m.decl->value});
    std::vector<svgx::Declaration> inline_decls;
    if (const std::string* css = n.attr("style")) inline_decls = svgx::parse_declarations(*css);
    for (const svgx::Declaration& d : inline_decls) cands.push_back(Cand{d.important ? 4u : 2u, 0, order++, d.name, d.value});
    std::stable_sort(cands.begin(), cands.end(), [](const Cand& a, const Cand& b) { return a.layer != b.layer ? a.layer < b.layer : a.spec != b.spec ? a.spec < b.spec : a.order < b.order; });
    static constexpr std::string_view props[] = {"color", "fill", "stroke", "stroke-width", "fill-rule", "fill-opacity", "stroke-opacity", "visibility", "opacity", "display", "overflow", "stop-color", "stop-opacity", "transform",
        "stroke-linecap", "stroke-linejoin", "stroke-miterlimit", "stroke-dasharray", "stroke-dashoffset", "clip-path", "clip-rule", "mask", "mask-type", "filter", "flood-color", "flood-opacity", "lighting-color", "color-interpolation", "color-interpolation-filters", "transform-origin", "transform-box"};
    for (const std::string_view prop : props)
        for (std::size_t k = cands.size(); k-- > 0;)
            if (cands[k].name == prop && apply_property(prop, cands[k].value, st, parent)) break;
    st.opacity = parent.opacity * st.own_opacity;  // opacity composes down the tree: a group's opacity multiplies into every path inside it
    return st;
}

// Bounding box in the element's user space with the exact extremes of curves and arcs; stroke excluded (coords 8.11).
struct Box {
    float x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f;
    void add(float x, float y) { x0 = std::min(x0, x); x1 = std::max(x1, x); y0 = std::min(y0, y); y1 = std::max(y1, y); }
};
void quadratic_roots_in_unit(float a, float b, float c, float roots[2], int& n) {  // a t^2 + b t + c = 0, roots in (0, 1)
    n = 0;
    auto take = [&](float t) { if (t > 0.0f && t < 1.0f) roots[n++] = t; };
    if (std::fabs(a) < 1e-12f) { if (std::fabs(b) > 1e-12f) take(-c / b); return; }
    const float disc = b * b - 4 * a * c;
    if (disc < 0) return;
    const float sq = std::sqrt(disc);
    take((-b + sq) / (2 * a)); take((-b - sq) / (2 * a));
}
void cubic_extremes(Box* box, VecPoint p0, VecPoint p1, VecPoint p2, VecPoint p3) {
    if (box == nullptr) return;
    for (int axis = 0; axis < 2; ++axis) {
        const float a0 = axis == 0 ? p0.x : p0.y, a1 = axis == 0 ? p1.x : p1.y, a2 = axis == 0 ? p2.x : p2.y, a3 = axis == 0 ? p3.x : p3.y;
        // derivative / 3 = a t^2 + b t + c
        const float d0 = a1 - a0, d1 = a2 - a1, d2 = a3 - a2;
        float roots[2]; int n;
        quadratic_roots_in_unit(d0 - 2 * d1 + d2, 2 * (d1 - d0), d0, roots, n);
        for (int k = 0; k < n; ++k) { const float t = roots[k], u = 1 - t; box->add(u * u * u * p0.x + 3 * u * u * t * p1.x + 3 * u * t * t * p2.x + t * t * t * p3.x, u * u * u * p0.y + 3 * u * u * t * p1.y + 3 * u * t * t * p2.y + t * t * t * p3.y); }
    }
}
void quad_extremes(Box* box, VecPoint p0, VecPoint p1, VecPoint p2) {
    if (box == nullptr) return;
    for (int axis = 0; axis < 2; ++axis) {
        const float a0 = axis == 0 ? p0.x : p0.y, a1 = axis == 0 ? p1.x : p1.y, a2 = axis == 0 ? p2.x : p2.y;
        float roots[2]; int n;
        quadratic_roots_in_unit(0, 2 * (a0 - 2 * a1 + a2), 2 * (a1 - a0), roots, n);  // derivative: 2 (1-t)(p1-p0) + 2 t (p2-p1)
        for (int k = 0; k < n; ++k) { const float t = roots[k], u = 1 - t; box->add(u * u * p0.x + 2 * u * t * p1.x + t * t * p2.x, u * u * p0.y + 2 * u * t * p1.y + t * t * p2.y); }
    }
}
// ---- curves are kept as segments: lines, quadratics and cubics; an elliptical arc becomes cubics
constexpr double kPi = 3.14159265358979323846;
// Arcs are cut into pieces of at most 22.5 degrees, one cubic each (control distance 4/3 tan(piece / 4)).
constexpr double kArcPiece = kPi / 8;

VecSegment make_line(VecPoint to) { VecSegment s; s.kind = VecSegKind::Line; s.end = to; return s; }
VecSegment make_quad(VecPoint c, VecPoint to) { VecSegment s; s.kind = VecSegKind::Quad; s.c1 = c; s.end = to; return s; }
VecSegment make_cubic(VecPoint c1, VecPoint c2, VecPoint to) { VecSegment s; s.kind = VecSegKind::Cubic; s.c1 = c1; s.c2 = c2; s.end = to; return s; }

// Appends the arc of the ellipse from `theta1` over `dtheta` as cubics; the last one ends exactly at `end`.
void append_ellipse_arc(VecContour& c, double cx, double cy, double rx, double ry, double phi, double theta1, double dtheta, VecPoint end) {
    const double cp = dm::cos(phi), sp = dm::sin(phi);
    const int pieces = std::max(1, jage::core::saturate_cast<int>(std::ceil(std::fabs(dtheta) / kArcPiece - 1e-9)));
    const double step = dtheta / pieces, k = 4.0 / 3.0 * dm::tan(step / 4);
    auto point = [&](double ux, double uy) { const double ex = rx * ux, ey = ry * uy; return VecPoint{static_cast<float>(cp * ex - sp * ey + cx), static_cast<float>(sp * ex + cp * ey + cy)}; };
    for (int i = 0; i < pieces; ++i) {
        const double t0 = theta1 + step * i, t1 = t0 + step;
        const double c0 = dm::cos(t0), s0 = dm::sin(t0), c1 = dm::cos(t1), s1 = dm::sin(t1);
        c.segments.push_back(make_cubic(point(c0 - k * s0, s0 + k * c0), point(c1 + k * s1, s1 - k * c1), i == pieces - 1 ? end : point(c1, s1)));
    }
}

// SVG 2 paths F.6: an arc by end points, radii, rotation and flags; zero radii make a line, too-small radii are scaled up.
void append_arc(VecContour& c, VecPoint p0, float rxf, float ryf, float rot, bool large, bool sweep, VecPoint p1, Box* box) {
    double rx = std::fabs(static_cast<double>(rxf)), ry = std::fabs(static_cast<double>(ryf));
    if (p0.x == p1.x && p0.y == p1.y) return;  // SVG 2 9.5.1: identical end points omit the segment, before any radius test
    if (rx == 0 || ry == 0) { c.segments.push_back(make_line(p1)); return; }
    const double phi = static_cast<double>(rot) * kPi / 180.0, cp = dm::cos(phi), sp = dm::sin(phi);
    const double p0x = static_cast<double>(p0.x), p0y = static_cast<double>(p0.y), p1x = static_cast<double>(p1.x), p1y = static_cast<double>(p1.y);
    const double dx = (p0x - p1x) / 2, dy = (p0y - p1y) / 2;
    const double x1 = cp * dx + sp * dy, y1 = -sp * dx + cp * dy;
    const double lambda = (x1 * x1) / (rx * rx) + (y1 * y1) / (ry * ry);
    if (lambda > 1) { rx *= std::sqrt(lambda); ry *= std::sqrt(lambda); }
    const double num = std::max(0.0, rx * rx * ry * ry - rx * rx * y1 * y1 - ry * ry * x1 * x1), den = rx * rx * y1 * y1 + ry * ry * x1 * x1;
    double coef = den > 0 ? std::sqrt(num / den) : 0;
    if (large == sweep) coef = -coef;
    const double cx1 = coef * rx * y1 / ry, cy1 = -coef * ry * x1 / rx;
    const double cx = cp * cx1 - sp * cy1 + (p0x + p1x) / 2, cy = sp * cx1 + cp * cy1 + (p0y + p1y) / 2;
    auto ang = [](double ux, double uy, double vx, double vy) { const double d = std::sqrt((ux * ux + uy * uy) * (vx * vx + vy * vy)); double a = dm::acos(std::clamp((ux * vx + uy * vy) / (d > 0 ? d : 1), -1.0, 1.0)); if (ux * vy - uy * vx < 0) a = -a; return a; };
    const double theta1 = ang(1, 0, (x1 - cx1) / rx, (y1 - cy1) / ry);
    double dtheta = ang((x1 - cx1) / rx, (y1 - cy1) / ry, (-x1 - cx1) / rx, (-y1 - cy1) / ry);
    if (!sweep && dtheta > 0) dtheta -= 2 * kPi; else if (sweep && dtheta < 0) dtheta += 2 * kPi;
    if (box != nullptr) {
        const double cands[4] = {dm::atan2(-ry * sp, rx * cp), dm::atan2(-ry * sp, rx * cp) + kPi, dm::atan2(ry * cp, rx * sp), dm::atan2(ry * cp, rx * sp) + kPi};
        for (const double tc : cands) {
            double delta = dtheta >= 0 ? tc - theta1 : theta1 - tc;
            delta = delta - 2 * kPi * std::floor(delta / (2 * kPi));
            if (delta <= std::fabs(dtheta)) { const double ex = rx * dm::cos(tc), ey = ry * dm::sin(tc); box->add(static_cast<float>(cp * ex - sp * ey + cx), static_cast<float>(sp * ex + cp * ey + cy)); }
        }
    }
    append_ellipse_arc(c, cx, cy, rx, ry, phi, theta1, dtheta, p1);
}

// Applies the transform to every control point: an affine map of a Bezier is the Bezier of the mapped control points.
void transform_contour(VecContour& c, const M& m) {
    c.start = apply(m, c.start.x, c.start.y);
    for (VecSegment& s : c.segments) {
        if (s.kind != VecSegKind::Line) s.c1 = apply(m, s.c1.x, s.c1.y);
        if (s.kind == VecSegKind::Cubic) s.c2 = apply(m, s.c2.x, s.c2.y);
        s.end = apply(m, s.end.x, s.end.y);
    }
}

}  // namespace

static bool parse_path_box(std::string_view d, const float* mtx, std::vector<VecContour>& contours, Box* box) {
    const M m = mtx != nullptr ? M{mtx[0], mtx[1], mtx[2], mtx[3], mtx[4], mtx[5]} : M{};
    VecContour raw;  // the current contour in user space; it exists once `started`
    bool started = false, moved = false;
    VecPoint cur{0, 0}, start{0, 0}, last_ctrl{0, 0};
    auto begin = [&] { raw = VecContour{}; raw.start = cur; started = true; };
    auto emit_contour = [&](bool close) {
        if (started && raw.segments.empty() && close) raw.segments.push_back(make_line(raw.start));  // "M x y Z" is a subpath of zero length: it draws a dot with round or square caps
        if (started && !raw.segments.empty()) {
            if (box != nullptr) { box->add(raw.start.x, raw.start.y); for (const VecSegment& s : raw.segments) box->add(s.end.x, s.end.y); }
            raw.closed = close;
            transform_contour(raw, m);
            contours.push_back(std::move(raw));
        }
        raw = VecContour{};
        started = false;
    };
    std::size_t i = 0;
    char cmd = 0;
    char last_cmd = 0;
    while (i < d.size()) {
        while (i < d.size() && (d[i] == ' ' || d[i] == ',' || d[i] == '\n' || d[i] == '\t' || d[i] == '\r')) ++i;
        if (i >= d.size()) break;
        const bool letter = std::isalpha(static_cast<unsigned char>(d[i])) != 0;
        if (letter) cmd = d[i++];
        else if (cmd == 0 || cmd == 'Z' || cmd == 'z') return false;  // a closepath takes no operands to repeat
        else if (cmd == 'M') cmd = 'L'; else if (cmd == 'm') cmd = 'l';
        auto num = [&](float& v) { while (i < d.size() && (d[i] == ' ' || d[i] == ',' || d[i] == '\n' || d[i] == '\t' || d[i] == '\r')) ++i; if (i >= d.size()) return false; const std::size_t n = svgx::parse_number(d.substr(i), v); if (n == 0) return false; i += n; return true; };
        auto flag = [&](bool& v) { while (i < d.size() && (d[i] == ' ' || d[i] == ',')) ++i; if (i >= d.size()) return false; v = d[i++] == '1'; return true; };
        const bool rel = std::islower(static_cast<unsigned char>(cmd)) != 0;
        const char up = static_cast<char>(std::toupper(static_cast<unsigned char>(cmd)));
        float x, y, x1, y1, x2, y2;
        if (!moved && up != 'M') return false;  // SVG 2 9.3.3: a path must start with a moveto, otherwise nothing is rendered
        switch (up) {
            case 'M': if (!num(x) || !num(y)) return false; emit_contour(false); cur = rel ? VecPoint{cur.x + x, cur.y + y} : VecPoint{x, y}; start = cur; begin(); moved = true; last_cmd = 'M'; break;
            case 'L': if (!num(x) || !num(y)) return false; cur = rel ? VecPoint{cur.x + x, cur.y + y} : VecPoint{x, y}; raw.segments.push_back(make_line(cur)); last_cmd = 'L'; break;
            case 'H': if (!num(x)) return false; cur.x = rel ? cur.x + x : x; raw.segments.push_back(make_line(cur)); last_cmd = 'L'; break;
            case 'V': if (!num(y)) return false; cur.y = rel ? cur.y + y : y; raw.segments.push_back(make_line(cur)); last_cmd = 'L'; break;
            case 'C': { if (!num(x1) || !num(y1) || !num(x2) || !num(y2) || !num(x) || !num(y)) return false; const VecPoint p1 = rel ? VecPoint{cur.x + x1, cur.y + y1} : VecPoint{x1, y1}, p2 = rel ? VecPoint{cur.x + x2, cur.y + y2} : VecPoint{x2, y2}, p3 = rel ? VecPoint{cur.x + x, cur.y + y} : VecPoint{x, y}; raw.segments.push_back(make_cubic(p1, p2, p3)); cubic_extremes(box, cur, p1, p2, p3); last_ctrl = p2; cur = p3; last_cmd = 'C'; break; }
            case 'S': { if (!num(x2) || !num(y2) || !num(x) || !num(y)) return false; const VecPoint p1 = last_cmd == 'C' ? VecPoint{2 * cur.x - last_ctrl.x, 2 * cur.y - last_ctrl.y} : cur; const VecPoint p2 = rel ? VecPoint{cur.x + x2, cur.y + y2} : VecPoint{x2, y2}, p3 = rel ? VecPoint{cur.x + x, cur.y + y} : VecPoint{x, y}; raw.segments.push_back(make_cubic(p1, p2, p3)); cubic_extremes(box, cur, p1, p2, p3); last_ctrl = p2; cur = p3; last_cmd = 'C'; break; }
            case 'Q': { if (!num(x1) || !num(y1) || !num(x) || !num(y)) return false; const VecPoint p1 = rel ? VecPoint{cur.x + x1, cur.y + y1} : VecPoint{x1, y1}, p2 = rel ? VecPoint{cur.x + x, cur.y + y} : VecPoint{x, y}; raw.segments.push_back(make_quad(p1, p2)); quad_extremes(box, cur, p1, p2); last_ctrl = p1; cur = p2; last_cmd = 'Q'; break; }
            case 'T': { if (!num(x) || !num(y)) return false; const VecPoint p1 = last_cmd == 'Q' ? VecPoint{2 * cur.x - last_ctrl.x, 2 * cur.y - last_ctrl.y} : cur; const VecPoint p2 = rel ? VecPoint{cur.x + x, cur.y + y} : VecPoint{x, y}; raw.segments.push_back(make_quad(p1, p2)); quad_extremes(box, cur, p1, p2); last_ctrl = p1; cur = p2; last_cmd = 'Q'; break; }
            case 'A': { float rx, ry, rot; bool large, sweep; if (!num(rx) || !num(ry) || !num(rot) || !flag(large) || !flag(sweep) || !num(x) || !num(y)) return false; const VecPoint p1 = rel ? VecPoint{cur.x + x, cur.y + y} : VecPoint{x, y}; append_arc(raw, cur, rx, ry, rot, large, sweep, p1, box); cur = p1; last_cmd = 'A'; break; }
            case 'Z': emit_contour(true); cur = start; begin(); last_cmd = 'Z'; break;
            default: return false;
        }
    }
    emit_contour(false);
    return true;
}

bool parse_path_data(std::string_view d, const float* mtx, std::vector<VecContour>& contours) { return parse_path_box(d, mtx, contours, nullptr); }

// ---- flattening: curves become polylines at rasterisation time, within a tolerance in the units of the contours
namespace {
constexpr int kMaxCurveSteps = 1024;  // per curve: bounds the points one curve of a hostile document can produce

// Steps n so that n equal parameter steps stay within `tol` (chord deviation <= h^2 / 8 of the second derivative).
int curve_steps(double second_difference, double factor, double tol) {
    const double n = std::ceil(std::sqrt(factor * second_difference / tol));
    if (!(n >= 1)) return 1;
    return n > kMaxCurveSteps ? kMaxCurveSteps : static_cast<int>(n);
}
double norm2(double x, double y) { return std::sqrt(x * x + y * y); }
// The signed curvature at a Bezier end from its control points (SVG 2 painting 13.5.8); zero where `a` and `b` coincide.
double end_curvature(double ax, double ay, double bx, double by, double cx, double cy, double k) {
    const double ux = bx - ax, uy = by - ay, l = norm2(ux, uy);
    if (!(l > 1e-12)) return 0.0;
    const double r = k * (ux * (cy - by) - uy * (cx - bx)) / (l * l * l);
    return std::isfinite(r) ? r : 0.0;
}
}  // namespace

void flatten_contours(std::span<const VecContour> contours, float tolerance, VecPolylines& out, std::size_t* limit_points, bool replace) {
    const double tol = tolerance > 0 && std::isfinite(tolerance) ? static_cast<double>(tolerance) : 0.1;
    auto steps = [&](int wanted) {  // the point budget turns every curve into a chord once it is spent
        if (limit_points == nullptr) return wanted;
        if (*limit_points <= static_cast<std::size_t>(wanted)) { *limit_points = 0; return 1; }
        *limit_points -= static_cast<std::size_t>(wanted);
        return wanted;
    };
    const std::size_t base = replace ? 0 : out.contours.size();
    const std::size_t total = base + contours.size();
    out.contours.resize(total); out.corner.resize(total); out.curvature.resize(total); out.closed.resize(total);
    for (std::size_t ci = 0; ci < contours.size(); ++ci) {
        const VecContour& c = contours[ci];
        std::vector<VecPoint>& poly = out.contours[base + ci];
        std::vector<std::uint8_t>& flags = out.corner[base + ci];  // 1 for the start and end points of segments (a stroke joins there), 0 inside a curve
        std::vector<VecCurvature>& curv = out.curvature[base + ci];  // the curvature of the segments that end and start at each point
        poly.clear(); flags.clear(); curv.clear();
        poly.push_back(c.start);
        flags.push_back(1);
        curv.push_back(VecCurvature{});
        VecPoint p0 = c.start;
        for (const VecSegment& s : c.segments) {
            const double ax = static_cast<double>(p0.x), ay = static_cast<double>(p0.y), bx = static_cast<double>(s.c1.x), by = static_cast<double>(s.c1.y);
            const double cx = static_cast<double>(s.c2.x), cy = static_cast<double>(s.c2.y), ex = static_cast<double>(s.end.x), ey = static_cast<double>(s.end.y);
            double k_start = 0, k_end = 0;
            if (s.kind == VecSegKind::Quad) {
                k_start = end_curvature(ax, ay, bx, by, ex, ey, 0.5);
                k_end = -end_curvature(ex, ey, bx, by, ax, ay, 0.5);  // seen from the end the path runs backwards: the sign flips
            } else if (s.kind == VecSegKind::Cubic) {
                k_start = end_curvature(ax, ay, bx, by, cx, cy, 2.0 / 3.0);
                k_end = -end_curvature(ex, ey, cx, cy, bx, by, 2.0 / 3.0);
            }
            double t_start[2] = {0, 0}, t_end[2] = {0, 0};
            if (s.kind != VecSegKind::Line) {  // the tangents at the ends of a curve: towards the first control point that differs
                const double sx[3] = {bx - ax, (s.kind == VecSegKind::Cubic ? cx : ex) - ax, ex - ax}, sy[3] = {by - ay, (s.kind == VecSegKind::Cubic ? cy : ey) - ay, ey - ay};
                const double fx[3] = {ex - (s.kind == VecSegKind::Cubic ? cx : bx), ex - bx, ex - ax}, fy[3] = {ey - (s.kind == VecSegKind::Cubic ? cy : by), ey - by, ey - ay};
                for (int q = 0; q < 3; ++q) { const double l = norm2(sx[q], sy[q]); if (l > 1e-12) { t_start[0] = sx[q] / l; t_start[1] = sy[q] / l; break; } }
                for (int q = 0; q < 3; ++q) { const double l = norm2(fx[q], fy[q]); if (l > 1e-12) { t_end[0] = fx[q] / l; t_end[1] = fy[q] / l; break; } }
            }
            curv.back().out = k_start;
            curv.back().tout[0] = t_start[0]; curv.back().tout[1] = t_start[1];
            if (s.kind == VecSegKind::Quad) {
                const int n = steps(curve_steps(norm2(ax - 2.0 * bx + ex, ay - 2.0 * by + ey), 0.25, tol));
                for (int k = 1; k < n; ++k) {
                    const double t = static_cast<double>(k) / n, u = 1 - t;
                    poly.push_back(VecPoint{static_cast<float>(u * u * ax + 2 * u * t * bx + t * t * ex), static_cast<float>(u * u * ay + 2 * u * t * by + t * t * ey)});
                    flags.push_back(0);
                    curv.push_back(VecCurvature{});
                }
            } else if (s.kind == VecSegKind::Cubic) {
                const double d1 = norm2(ax - 2.0 * bx + cx, ay - 2.0 * by + cy), d2 = norm2(bx - 2.0 * cx + ex, by - 2.0 * cy + ey);
                const int n = steps(curve_steps(std::max(d1, d2), 0.75, tol));
                for (int k = 1; k < n; ++k) {
                    const double t = static_cast<double>(k) / n, u = 1 - t;
                    const double b0 = u * u * u, b1 = 3 * u * u * t, b2 = 3 * u * t * t, b3 = t * t * t;
                    poly.push_back(VecPoint{static_cast<float>(b0 * ax + b1 * bx + b2 * cx + b3 * ex), static_cast<float>(b0 * ay + b1 * by + b2 * cy + b3 * ey)});
                    flags.push_back(0);
                    curv.push_back(VecCurvature{});
                }
            }
            poly.push_back(s.end);
            flags.push_back(1);
            curv.push_back(VecCurvature{});
            curv.back().in = k_end;
            curv.back().tin[0] = t_end[0]; curv.back().tin[1] = t_end[1];
            p0 = s.end;
        }
        out.closed[base + ci] = c.closed;
    }
}

VecPolylines flatten_vector_path(const VecPath& path, float scale_x, float scale_y, float tolerance_px) {
    float scale = std::max(std::fabs(scale_x), std::fabs(scale_y));
    if (!(scale > 0) || !std::isfinite(scale)) scale = 1;
    VecPolylines out;
    flatten_contours(path.contours, tolerance_px / scale, out);
    return out;
}

namespace {

// ---- document context, paint servers (SVG 2 section 14) resolved against the referencing element, and the tree walk
struct Ctx {
    VectorDocument* doc = nullptr;
    std::vector<VecPath>* out = nullptr;         // where finished paths go: the document, or the pattern tile being built
    svgx::Stylesheet sheet;
    svgx::MediaEnv media;                        // what @media and <style media> are evaluated against
    std::map<std::string, const XmlNode*> ids;  // first element wins for duplicate ids
    float vw = 100, vh = 100;                    // the nearest viewport, for percentages in userSpaceOnUse
    std::int32_t clip = -1;                      // viewport clip of the content being walked
    std::vector<VecPoint> clip_poly;             // the polygon behind `clip`, empty when nothing clips
    std::vector<const XmlNode*> use_stack;       // <use> targets being instantiated, for cycles
    std::vector<const XmlNode*> pattern_stack;   // patterns being built, for cycles
    std::size_t instances = 0;                   // <use> instantiations and pattern builds so far (bounds exponential documents)
    std::map<const XmlNode*, Style> styles;      // the document-tree style of an element, computed once (computed_style)
    // a pattern built for the same element, transform, bounding box (when it matters) and viewport is built once
    std::map<std::pair<const XmlNode*, std::array<float, 12>>, std::int32_t> pattern_cache;
    std::vector<VecLayer>* layers = nullptr;     // the layer table that goes with `out`; null where layers cannot exist (pattern tiles, clip paths)
    bool in_clip = false;                        // building the shapes of a clipPath: geometry only
    int measuring = 0;                           // above 0: drawing only to measure a bounding box
    std::size_t measure_steps = 0;               // paths drawn to measure, bounded per document
    // a clipPath built for the same element, matrix, bounding box (when there is one) and viewport is built once
    std::map<std::pair<const XmlNode*, std::array<float, 13>>, std::int32_t> clip_cache;
    std::size_t clip_shapes = 0;                 // shapes of all clip paths built so far (bounded per document)
    std::size_t image_bytes = 0;                 // bytes of the images that feImage elements carry, bounded per document
    std::vector<const XmlNode*> effect_stack;    // clipPath, mask and filter elements being built, for reference cycles
    std::size_t effect_depth = 0;                // elements with clip-path, mask or filter being drawn inside each other
};

constexpr std::size_t kMaxUseDepth = 32;
constexpr std::size_t kMaxInstances = 65536;

void collect_ids(const XmlNode& root, Ctx& c) {
    std::vector<const XmlNode*> all;
    svgx::preorder(root, all);
    for (const XmlNode* n : all) if (const std::string* id = n->attr("id")) c.ids.emplace(*id, n);
}

// Every <style> element in document order feeds one cascade (SVG 2 styling 6.2): type absent or text/css, media absent or all/screen.
void collect_styles(const XmlNode& root, Ctx& c) {
    std::vector<const XmlNode*> all;
    svgx::preorder(root, all);
    for (const XmlNode* n : all) {
        if (n->name != "style") continue;
        const std::string* type = n->attr("type");
        const std::string* media = n->attr("media");
        if ((type == nullptr || svgx::style_type_is_css(*type)) && (media == nullptr || svgx::media_matches(*media, c.media))) c.sheet.add(n->text, c.media);
    }
}

// The style an element has in the tree: the cascade run from the root down, iteratively, so a deep tree is a loop.
const Style& computed_style(Ctx& c, const XmlNode& n) {
    const auto hit = c.styles.find(&n);
    if (hit != c.styles.end()) return hit->second;
    std::vector<const XmlNode*> chain;  // n and the ancestors without a style, nearest first
    const Style* above = nullptr;       // the style of the nearest ancestor that has one
    for (const XmlNode* e = &n; e != nullptr; e = e->parent) {
        const auto f = c.styles.find(e);
        if (f != c.styles.end()) { above = &f->second; break; }
        chain.push_back(e);
    }
    for (std::size_t k = chain.size(); k-- > 0;) {
        const Style parent = above != nullptr ? *above : Style();
        above = &c.styles.emplace(chain[k], cascade_style(c.sheet, *chain[k], nullptr, parent)).first->second;
    }
    return *above;
}

bool is_gradient_element(const XmlNode& n) { return n.name == "linearGradient" || n.name == "radialGradient"; }
bool is_pattern_element(const XmlNode& n) { return n.name == "pattern"; }

bool invert(const M& m, M& out) {
    const float det = m.a * m.d - m.b * m.c;
    if (!(std::fabs(det) > 1e-12f) || !std::isfinite(det)) return false;
    out.a = m.d / det; out.b = -m.b / det; out.c = -m.c / det; out.d = m.a / det;
    out.e = -(out.a * m.e + out.c * m.f); out.f = -(out.b * m.e + out.d * m.f);
    return true;
}

// The element itself followed by its href templates (14.1.1): local #id targets of the same family, each at most once.
std::vector<const XmlNode*> template_chain(const Ctx& c, const XmlNode& g, bool (*accept)(const XmlNode&)) {
    std::vector<const XmlNode*> chain{&g};
    while (chain.size() < 32) {
        const std::string* h = chain.back()->attr("href");
        if (h == nullptr) h = chain.back()->attr("xlink:href");
        if (h == nullptr || h->size() < 2 || (*h)[0] != '#') break;
        const auto it = c.ids.find(h->substr(1));
        if (it == c.ids.end() || !accept(*it->second) || std::find(chain.begin(), chain.end(), it->second) != chain.end()) break;
        chain.push_back(it->second);
    }
    return chain;
}

// An attribute not given on the element comes from the nearest template that gives it.
const std::string* chain_attr(const std::vector<const XmlNode*>& chain, const char* name) {
    for (const XmlNode* n : chain) if (const std::string* a = n->attr(name)) return a;
    return nullptr;
}

struct Len { float v = 0; bool pct = false; };
Len chain_len(const std::vector<const XmlNode*>& chain, const char* name, Len def) {
    const std::string* a = chain_attr(chain, name);
    if (a == nullptr) return def;
    const auto v = numbers(*a);
    return v.empty() ? def : Len{v[0], a->find('%') != std::string::npos};
}
// objectBoundingBox: a percentage is a fraction of the unit box; userSpaceOnUse: a percentage of the viewport.
float resolve_len(Len l, bool user, float viewport) { return l.pct ? (user ? l.v / 100.0f * viewport : l.v / 100.0f) : l.v; }

// 14.1.1: an element with child elements other than descriptive ones keeps its own content, else it takes its template's.
bool has_own_content(const XmlNode& n) {
    for (const XmlNode& ch : n.children) if (ch.name != "desc" && ch.name != "title" && ch.name != "metadata") return true;
    return false;
}

// Stops come from the first element of the chain that has content (14.2.4), folded into one RGBA each.
std::vector<VecStop> chain_stops(Ctx& c, const std::vector<const XmlNode*>& chain) {
    for (const XmlNode* n : chain) {
        if (!has_own_content(*n)) continue;
        std::vector<VecStop> stops;
        float prev = 0;
        for (const XmlNode& ch : n->children) {
            if (ch.name != "stop") continue;
            float off = 0;
            if (const std::string* a = ch.attr("offset")) { const auto v = numbers(*a); if (!v.empty()) off = a->find('%') != std::string::npos ? v[0] / 100.0f : v[0]; }
            off = std::max(std::clamp(off, 0.0f, 1.0f), prev);
            prev = off;
            const Style& s = computed_style(c, ch);
            std::uint32_t color = svgx::resolve_css_color(s.stop_color, s.color);
            color = (color & 0xFFFFFF00u) | static_cast<std::uint32_t>(jage::core::saturate_cast<long>(std::round(static_cast<float>(color & 0xFF) * s.stop_opacity)));
            stops.push_back(VecStop{off, color});
        }
        return stops;
    }
    return {};
}

enum class ServerResult { Invalid, None, Ok };
// Resolves url(#id); Invalid: no supported paint server (the fallback applies), None: a valid gradient that paints nothing.
ServerResult build_gradient(Ctx& c, const std::string& id, const M& m, const Box& box, VecGradient& out) {
    const auto it = c.ids.find(id);
    if (it == c.ids.end() || !is_gradient_element(*it->second)) return ServerResult::Invalid;
    const std::vector<const XmlNode*> chain = template_chain(c, *it->second, &is_gradient_element);
    std::vector<VecStop> stops = chain_stops(c, chain);
    if (stops.empty()) return ServerResult::None;
    const std::string* units = chain_attr(chain, "gradientUnits");
    const bool user = units != nullptr && *units == "userSpaceOnUse";
    M gt;
    if (const std::string* t = chain_attr(chain, "gradientTransform")) gt = parse_transform(*t);
    M base = m;
    if (!user) {  // the bounding box is the exact geometry in the element's user space, stroke excluded
        if (!(box.x1 - box.x0 > 0) || !(box.y1 - box.y0 > 0)) return ServerResult::None;  // 8.11: objectBoundingBox with no width or height is ignored
        base = mul(m, M{box.x1 - box.x0, 0, 0, box.y1 - box.y0, box.x0, box.y0});
    }
    const M g = mul(base, gt);
    M probe;
    if (!invert(g, probe)) return ServerResult::None;
    out = VecGradient{};
    out.stops = std::move(stops);
    out.matrix[0] = g.a; out.matrix[1] = g.b; out.matrix[2] = g.c; out.matrix[3] = g.d; out.matrix[4] = g.e; out.matrix[5] = g.f;
    out.spread = VecSpread::Pad;
    if (const std::string* s = chain_attr(chain, "spreadMethod")) { if (*s == "reflect") out.spread = VecSpread::Reflect; else if (*s == "repeat") out.spread = VecSpread::Repeat; }
    const float diag = std::sqrt((c.vw * c.vw + c.vh * c.vh) / 2.0f);
    if (it->second->name == "linearGradient") {
        out.radial = false;
        out.x1 = resolve_len(chain_len(chain, "x1", Len{0, false}), user, c.vw);
        out.y1 = resolve_len(chain_len(chain, "y1", Len{0, false}), user, c.vh);
        out.x2 = resolve_len(chain_len(chain, "x2", Len{100, true}), user, c.vw);
        out.y2 = resolve_len(chain_len(chain, "y2", Len{0, false}), user, c.vh);
    } else {
        out.radial = true;
        out.cx = resolve_len(chain_len(chain, "cx", Len{50, true}), user, c.vw);
        out.cy = resolve_len(chain_len(chain, "cy", Len{50, true}), user, c.vh);
        out.r = resolve_len(chain_len(chain, "r", Len{50, true}), user, diag);
        // 1.1 section 13.2.3: without fx and fy the focal point coincides with the centre
        const std::string* hasfx = chain_attr(chain, "fx");
        const std::string* hasfy = chain_attr(chain, "fy");
        out.fx = hasfx != nullptr ? resolve_len(chain_len(chain, "fx", Len{50, true}), user, c.vw) : out.cx;
        out.fy = hasfy != nullptr ? resolve_len(chain_len(chain, "fy", Len{50, true}), user, c.vh) : out.cy;
        out.fr = resolve_len(chain_len(chain, "fr", Len{0, false}), user, diag);
        if (out.r < 0 || out.fr < 0) return ServerResult::None;  // a negative value is an error
    }
    return ServerResult::Ok;
}

std::uint32_t scale_alpha(std::uint32_t rgba, float factor) {
    return (rgba & 0xFFFFFF00u) | static_cast<std::uint32_t>(jage::core::saturate_cast<long>(std::round(static_cast<float>(rgba & 0xFF) * std::clamp(factor, 0.0f, 1.0f))));
}

// ---- viewports (SVG 2 coords 8.2 and 8.7)
struct Par { int ax = 1, ay = 1; bool none = false; bool slice = false; };  // ax, ay: 0 min, 1 mid, 2 max

Par parse_par(const std::string* attr) {
    Par par;
    if (attr == nullptr) return par;
    std::vector<std::string> tok;
    std::size_t i = 0;
    const std::string& s = *attr;
    while (i < s.size()) {
        while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r')) ++i;
        const std::size_t st = i;
        while (i < s.size() && !(s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r')) ++i;
        if (i > st) tok.push_back(s.substr(st, i - st));
    }
    std::size_t k = 0;
    if (k < tok.size() && tok[k] == "defer") ++k;
    if (k >= tok.size()) return par;
    const std::string& a = tok[k];
    if (a == "none") par.none = true;
    else if (a.size() == 8 && a[0] == 'x' && a[4] == 'Y') {
        auto pos = [](const std::string& w, int& out) { if (w == "Min") out = 0; else if (w == "Mid") out = 1; else if (w == "Max") out = 2; else return false; return true; };
        Par t;
        if (!pos(a.substr(1, 3), t.ax) || !pos(a.substr(5, 3), t.ay)) return Par{};
        par.ax = t.ax; par.ay = t.ay;
    } else return par;
    if (k + 1 < tok.size() && tok[k + 1] == "slice") par.slice = true;
    return par;
}

// viewBox: 0 absent or invalid (a negative size is an error, the attribute is ignored), 1 usable, 2 zero size (disables rendering)
int parse_view_box(const std::string* attr, float vb[4]) {
    if (attr == nullptr) return 0;
    const auto v = numbers(*attr);
    if (v.size() != 4 || !(v[2] >= 0) || !(v[3] >= 0)) return 0;
    for (int i = 0; i < 4; ++i) vb[i] = v[static_cast<std::size_t>(i)];
    return v[2] == 0 || v[3] == 0 ? 2 : 1;
}

// 8.2 "Computing the equivalent transform of an SVG viewport"
M viewbox_transform(const float vb[4], float ex, float ey, float ew, float eh, const Par& par) {
    float sx = ew / vb[2], sy = eh / vb[3];
    if (!par.none) { if (par.slice) { sx = sy = std::max(sx, sy); } else { sx = sy = std::min(sx, sy); } }
    float tx = ex - vb[0] * sx, ty = ey - vb[1] * sy;
    const float ax = static_cast<float>(par.ax) / 2.0f, ay = static_cast<float>(par.ay) / 2.0f;
    if (!par.none) { tx += (ew - vb[2] * sx) * ax; ty += (eh - vb[3] * sy) * ay; }
    return M{sx, 0, 0, sy, tx, ty};
}

// Sutherland-Hodgman clip of a polygon by a convex polygon; per contour it keeps the winding inside the clipper.
std::vector<VecPoint> clip_convex(const std::vector<VecPoint>& subject, const std::vector<VecPoint>& clipper) {
    const std::size_t n = clipper.size();
    if (n < 3) return {};
    float area = 0;
    for (std::size_t i = 0; i < n; ++i) { const VecPoint &a = clipper[i], &b = clipper[(i + 1) % n]; area += a.x * b.y - b.x * a.y; }
    if (!(std::fabs(area) > 1e-9f)) return {};
    const float sgn = area > 0 ? 1.0f : -1.0f;
    std::vector<VecPoint> out = subject;
    for (std::size_t i = 0; i < n && !out.empty(); ++i) {
        const VecPoint a = clipper[i], b = clipper[(i + 1) % n];
        auto side = [&](const VecPoint& p) { return sgn * ((b.x - a.x) * (p.y - a.y) - (b.y - a.y) * (p.x - a.x)); };
        std::vector<VecPoint> in = std::move(out);
        out.clear();
        for (std::size_t j = 0; j < in.size(); ++j) {
            const VecPoint cur = in[j], prev = in[(j + in.size() - 1) % in.size()];
            const float sc = side(cur), sp = side(prev);
            auto cross_point = [&] { const float t = sp / (sp - sc); return VecPoint{prev.x + (cur.x - prev.x) * t, prev.y + (cur.y - prev.y) * t}; };
            if (sc >= 0) { if (sp < 0) out.push_back(cross_point()); out.push_back(cur); }
            else if (sp >= 0) out.push_back(cross_point());
        }
    }
    return out.size() >= 3 ? out : std::vector<VecPoint>{};
}

// The tree walk is a loop over an explicit stack (run_walk below); a builder inside a builder is the only nesting left.
void walk_children(const XmlNode& parent, const M& m, const Style& st, Ctx& ctx, const XmlNode* scope);
void walk_one_element(const XmlNode& n, const M& parent, const Style& st, Ctx& ctx, const XmlNode* scope);

// Builds pattern `id`'s tile for an element with bounding box `box` under `m`; Invalid: not a pattern, None: paints nothing.
ServerResult build_pattern(Ctx& c, const std::string& id, const M& m, const Box& box, std::int32_t& index) {
    const auto it = c.ids.find(id);
    if (it == c.ids.end() || !is_pattern_element(*it->second)) return ServerResult::Invalid;
    const XmlNode* node = it->second;
    if (std::find(c.pattern_stack.begin(), c.pattern_stack.end(), node) != c.pattern_stack.end()) return ServerResult::None;
    if (c.pattern_stack.size() >= kMaxUseDepth) return ServerResult::None;  // patterns inside patterns nest only so deep
    if (!svgx::stack_has(svgx::kBuildLevelBytes)) return ServerResult::None;  // no stack left for another level: the paint is none
    const std::vector<const XmlNode*> chain = template_chain(c, *node, &is_pattern_element);
    const XmlNode* owner = nullptr;
    for (const XmlNode* n : chain) if (has_own_content(*n)) { owner = n; break; }
    if (owner == nullptr) return ServerResult::None;
    const std::string* pu = chain_attr(chain, "patternUnits");
    const std::string* cu = chain_attr(chain, "patternContentUnits");
    const bool tile_user = pu != nullptr && *pu == "userSpaceOnUse";           // patternUnits default: objectBoundingBox
    const bool content_bbox = cu != nullptr && *cu == "objectBoundingBox";    // patternContentUnits default: userSpaceOnUse
    const float bw = box.x1 - box.x0, bh = box.y1 - box.y0;
    const bool bbox_matters = !tile_user || content_bbox;
    if (bbox_matters && (!(bw > 0) || !(bh > 0))) return ServerResult::None;
    // the same pattern for the same transform, box and viewport is built once; builds inside a pattern are not shared
    const bool top_level = c.pattern_stack.empty();
    const std::array<float, 12> key{m.a, m.b, m.c, m.d, m.e, m.f, bbox_matters ? box.x0 : 0.0f, bbox_matters ? box.y0 : 0.0f, bbox_matters ? box.x1 : 0.0f, bbox_matters ? box.y1 : 0.0f, c.vw, c.vh};
    if (top_level) { const auto hit = c.pattern_cache.find({node, key}); if (hit != c.pattern_cache.end()) { index = hit->second; return ServerResult::Ok; } }
    float tx = resolve_len(chain_len(chain, "x", Len{0, false}), tile_user, c.vw), ty = resolve_len(chain_len(chain, "y", Len{0, false}), tile_user, c.vh);
    float tw = resolve_len(chain_len(chain, "width", Len{0, false}), tile_user, c.vw), th = resolve_len(chain_len(chain, "height", Len{0, false}), tile_user, c.vh);
    if (!tile_user) { tx = box.x0 + tx * bw; ty = box.y0 + ty * bh; tw *= bw; th *= bh; }
    if (!(tw > 0) || !(th > 0) || !std::isfinite(tw) || !std::isfinite(th)) return ServerResult::None;  // zero disables rendering, negative is an error
    M pt;
    if (const std::string* t = chain_attr(chain, "patternTransform")) pt = parse_transform(*t);
    const M tile_to_doc = mul(mul(m, pt), M{1, 0, 0, 1, tx, ty});
    M probe;
    if (!invert(tile_to_doc, probe)) return ServerResult::None;
    if (c.instances >= kMaxInstances) return ServerResult::None;  // every build counts against the budget the <use> instances share
    ++c.instances;
    // content coordinates to tile coordinates: a viewBox fits into the tile, otherwise the content units decide
    float vb[4];
    const int vbk = parse_view_box(chain_attr(chain, "viewBox"), vb);
    if (vbk == 2) return ServerResult::None;
    M content;
    if (vbk == 1) content = viewbox_transform(vb, 0, 0, tw, th, parse_par(chain_attr(chain, "preserveAspectRatio")));
    else if (content_bbox) content = M{bw, 0, 0, bh, 0, 0};
    // the content inherits from the pattern's own ancestors, not from the element that references it
    Style base = computed_style(c, *owner);
    base.opacity = 1;
    VecPattern pat;
    pat.width = tw; pat.height = th;
    pat.matrix[0] = tile_to_doc.a; pat.matrix[1] = tile_to_doc.b; pat.matrix[2] = tile_to_doc.c; pat.matrix[3] = tile_to_doc.d; pat.matrix[4] = tile_to_doc.e; pat.matrix[5] = tile_to_doc.f;
    std::vector<VecPath>* const saved_out = c.out;
    std::vector<VecLayer>* const saved_layers = c.layers;
    const std::int32_t saved_clip = c.clip;
    std::vector<VecPoint> saved_poly = std::move(c.clip_poly);
    const float saved_vw = c.vw, saved_vh = c.vh;
    c.out = &pat.paths; c.layers = nullptr; c.clip = -1; c.clip_poly.clear();
    c.vw = vbk == 1 ? vb[2] : tw; c.vh = vbk == 1 ? vb[3] : th;
    c.pattern_stack.push_back(node);
    walk_children(*owner, content, base, c, nullptr);
    c.pattern_stack.pop_back();
    c.out = saved_out; c.layers = saved_layers; c.clip = saved_clip; c.clip_poly = std::move(saved_poly); c.vw = saved_vw; c.vh = saved_vh;
    index = static_cast<std::int32_t>(c.doc->patterns.size());
    c.doc->patterns.push_back(std::move(pat));
    if (top_level) c.pattern_cache[{node, key}] = index;
    return ServerResult::Ok;
}

// ---- the walk
float length_attr(const XmlNode& n, const char* key, float def, float reference) {
    const std::string* a = n.attr(key);
    if (a == nullptr) return def;
    const auto v = numbers(*a);
    if (v.empty()) return def;
    return a->find('%') != std::string::npos ? v[0] / 100.0f * reference : v[0];
}

// The exact bounding box (curve extremes, stroke excluded) of paths [first, last) in the user space mapped by `to_user`.
Box paths_box(const std::vector<VecPath>& paths, std::size_t first, std::size_t last, const M& to_user) {
    Box b;
    for (std::size_t i = first; i < last && i < paths.size(); ++i) {
        for (const VecContour& c : paths[i].contours) {
            VecPoint prev = apply(to_user, c.start.x, c.start.y);
            b.add(prev.x, prev.y);
            for (const VecSegment& sg : c.segments) {
                const VecPoint e = apply(to_user, sg.end.x, sg.end.y);
                if (sg.kind == VecSegKind::Quad) { const VecPoint c1 = apply(to_user, sg.c1.x, sg.c1.y); quad_extremes(&b, prev, c1, e); }
                else if (sg.kind == VecSegKind::Cubic) { const VecPoint c1 = apply(to_user, sg.c1.x, sg.c1.y), c2 = apply(to_user, sg.c2.x, sg.c2.y); cubic_extremes(&b, prev, c1, c2, e); }
                b.add(e.x, e.y);
                prev = e;
            }
        }
    }
    return b;
}
bool box_valid(const Box& b) { return b.x1 >= b.x0 && b.y1 >= b.y0 && std::isfinite(b.x0) && std::isfinite(b.y0) && std::isfinite(b.x1) && std::isfinite(b.y1); }

constexpr std::size_t kMaxEffectDepth = 32;       // layers (one per filter, or one for a mask) and clips of elements nested inside each other
constexpr std::size_t kMaxImageBytes = std::size_t{1} << 26;  // the image files of all feImage elements of one document
constexpr std::size_t kMaxClipShapes = std::size_t{1} << 18;  // shapes of all the clip paths of one document: more clip paths are not built (their elements are not drawn)
constexpr std::size_t kMaxEffectNesting = 16;     // clipPath, mask and filter elements built inside each other (a mask inside a mask, a clipPath refined by a clipPath)
constexpr std::size_t kMaxMeasureSteps = 1u << 16;  // paths drawn only to measure a transform-box in one document


// What the walk does after the geometry of an element is drawn.
enum class DrawNext { Done, Children, Use, Viewport };

// The element's shape as paths in ctx.out, and what is left to walk: children, a use target, a nested svg, or nothing.
DrawNext draw_geometry(const XmlNode& n, const M& m, const Style& st, Ctx& ctx) {
    const float mtx[6] = {m.a, m.b, m.c, m.d, m.e, m.f};
    const bool no_fill = n.name == "line" || n.name == "polyline";  // open shapes have no fill
    auto push = [&](std::vector<VecContour>&& contours, const Box& box) {
        if (contours.empty() || st.hidden) return;
        VecPath p;
        const float scale = std::sqrt(std::fabs(m.a * m.d - m.b * m.c));
        const float diag = std::sqrt((ctx.vw * ctx.vw + ctx.vh * ctx.vh) / 2.0f);
        if (ctx.in_clip) {  // a clipPath uses the geometry alone: fill, stroke and opacity do not matter, clip-rule picks the winding rule
            p.contours = std::move(contours);
            p.fill = 0xFFFFFFFFu; p.stroke = 0; p.even_odd = st.clip_even_odd; p.opacity = 1; p.clip = -1;
            ctx.out->push_back(std::move(p));
            return;
        }
        const float width_user = st.stroke_width.pct ? st.stroke_width.v / 100.0f * diag : st.stroke_width.v;
        if (ctx.measuring > 0) {  // only the geometry and whether it has a stroke matter
            p.contours = std::move(contours);
            p.fill = 0; p.stroke = st.stroke.kind == Paint::Kind::Color && (st.stroke.rgba & 255) == 0 ? 0u : 0xFFFFFFFFu;
            p.stroke_width = width_user * scale;
            ctx.out->push_back(std::move(p));
            return;
        }
        // a solid paint folds its opacity into the colour; a gradient or pattern keeps the opacity beside its index
        auto resolve = [&](const Paint& paint, float paint_opacity, std::uint32_t& out_solid, std::int32_t& gradient, std::int32_t& pattern, float& server_opacity) {
            gradient = -1; pattern = -1; server_opacity = 1;
            if (paint.kind != Paint::Kind::Ref) { out_solid = scale_alpha(paint.kind == Paint::Kind::Current ? st.color : paint.expr.empty() ? paint.rgba : svgx::resolve_css_color(svgx::CssColor{paint.rgba, false, paint.expr}, st.color), paint_opacity); return; }
            const std::uint32_t fallback = scale_alpha(paint.fallback_current ? st.color : paint.fallback_expr.empty() ? paint.fallback : svgx::resolve_css_color(svgx::CssColor{paint.fallback, false, paint.fallback_expr}, st.color), paint_opacity);  // SVG 2 13.2: fallback, or no paint
            const auto target = ctx.ids.find(paint.id);
            ServerResult r = ServerResult::Invalid;
            if (target != ctx.ids.end() && is_gradient_element(*target->second)) {
                VecGradient g;
                r = build_gradient(ctx, paint.id, m, box, g);
                if (r == ServerResult::Ok) { gradient = static_cast<std::int32_t>(ctx.doc->gradients.size()); ctx.doc->gradients.push_back(std::move(g)); }
            } else if (target != ctx.ids.end() && is_pattern_element(*target->second)) {
                r = build_pattern(ctx, paint.id, m, box, pattern);
            }
            out_solid = r == ServerResult::Invalid ? fallback : 0;
            if (r == ServerResult::Ok) server_opacity = paint_opacity;
        };
        if (no_fill) p.fill = 0; else resolve(st.fill, st.fill_opacity, p.fill, p.fill_gradient, p.fill_pattern, p.fill_gradient_opacity);
        resolve(st.stroke, st.stroke_opacity, p.stroke, p.stroke_gradient, p.stroke_pattern, p.stroke_gradient_opacity);
        p.contours = std::move(contours);
        p.stroke_width = width_user * scale; p.even_odd = st.even_odd; p.opacity = st.opacity;
        if (!std::isfinite(p.stroke_width)) p.stroke_width = 0;  // an overflowing width draws nothing
        p.clip = ctx.clip;
        p.cap = st.cap; p.join = st.join; p.miter_limit = st.miter_limit;
        // the dash pattern in document units; pathLength scales the dash lengths by length / authorlength, as browsers do
        if (!st.dashes.empty() && scale > 0) {
            float factor = scale;
            if (const std::string* pl = n.attr("pathLength")) {
                const auto v = numbers(*pl);
                if (!v.empty() && v[0] > 0) {
                    VecPolylines flat;
                    flatten_contours(p.contours, 0.05f, flat);
                    double total = 0;
                    for (const auto& poly : flat.contours) for (std::size_t k = 1; k < poly.size(); ++k) total += seg_len(static_cast<double>(poly[k].x - poly[k - 1].x), static_cast<double>(poly[k].y - poly[k - 1].y));
                    for (std::size_t ci = 0; ci < flat.contours.size(); ++ci) if (flat.closed[ci] && flat.contours[ci].size() > 1) total += seg_len(static_cast<double>(flat.contours[ci].front().x - flat.contours[ci].back().x), static_cast<double>(flat.contours[ci].front().y - flat.contours[ci].back().y));
                    if (total > 0) factor = static_cast<float>(total / static_cast<double>(v[0]));
                }
            }
            float sum = 0;
            for (const LenVal& l : st.dashes) { const float len = (l.pct ? l.v / 100.0f * diag : l.v) * factor; p.dashes.push_back(len); sum += len; }
            if (p.dashes.size() % 2 == 1) { const std::size_t n0 = p.dashes.size(); for (std::size_t k = 0; k < n0; ++k) p.dashes.push_back(p.dashes[k]); sum *= 2; }
            if (!(sum > 0) || !std::isfinite(sum)) p.dashes.clear();  // all zero (or overflowing): a solid line
            else {
                p.dash_offset = (st.dash_offset.pct ? st.dash_offset.v / 100.0f * diag : st.dash_offset.v) * factor;
                if (!std::isfinite(p.dash_offset)) p.dash_offset = 0;
                for (const float d : p.dashes) if (!std::isfinite(d)) { p.dashes.clear(); p.dash_offset = 0; break; }
            }
        }
        ctx.out->push_back(std::move(p));
    };
    // geometry attributes: a percentage is of the nearest viewport (axis 0: width, 1: height, 2: the normalised diagonal, SVG 2 coords 8.9)
    auto attr_f = [&](const char* k, float def = 0, int axis = -1) {
        const std::string* v = n.attr(k);
        if (v == nullptr) return def;
        const auto nums = numbers(*v);
        if (nums.empty()) return def;
        if (axis >= 0 && v->find('%') != std::string::npos) return nums[0] / 100.0f * (axis == 0 ? ctx.vw : axis == 1 ? ctx.vh : std::sqrt((ctx.vw * ctx.vw + ctx.vh * ctx.vh) / 2.0f));
        return nums[0];
    };
    const std::string& tag = n.name;
    if (tag == "path") { if (const std::string* d = n.attr("d")) { std::vector<VecContour> c; Box box; if (parse_path_box(*d, mtx, c, &box)) push(std::move(c), box); } }
    else if (tag == "rect") {
        const float x = attr_f("x", 0, 0), y = attr_f("y", 0, 1), w = attr_f("width", 0, 0), h = attr_f("height", 0, 1);
        float rx = attr_f("rx", -1, 0), ry = attr_f("ry", -1, 1);
        if (rx < 0) rx = ry < 0 ? 0 : ry; if (ry < 0) ry = rx;
        rx = std::min(rx, w / 2); ry = std::min(ry, h / 2);
        if (w > 0 && h > 0) {
            VecContour c;
            c.closed = true;
            if (rx <= 0 || ry <= 0) {
                c.start = {x, y};
                for (const VecPoint q : {VecPoint{x + w, y}, VecPoint{x + w, y + h}, VecPoint{x, y + h}}) c.segments.push_back(make_line(q));
            } else {  // the straight sides with a quarter ellipse (cubics) at each corner
                c.start = {x + rx, y};
                c.segments.push_back(make_line({x + w - rx, y}));
                append_arc(c, {x + w - rx, y}, rx, ry, 0, false, true, {x + w, y + ry}, nullptr);
                c.segments.push_back(make_line({x + w, y + h - ry}));
                append_arc(c, {x + w, y + h - ry}, rx, ry, 0, false, true, {x + w - rx, y + h}, nullptr);
                c.segments.push_back(make_line({x + rx, y + h}));
                append_arc(c, {x + rx, y + h}, rx, ry, 0, false, true, {x, y + h - ry}, nullptr);
                c.segments.push_back(make_line({x, y + ry}));
                append_arc(c, {x, y + ry}, rx, ry, 0, false, true, {x + rx, y}, nullptr);
            }
            transform_contour(c, m);
            Box box;
            box.add(x, y); box.add(x + w, y + h);
            std::vector<VecContour> cs;
            cs.push_back(std::move(c));
            push(std::move(cs), box);
        }
    } else if (tag == "circle" || tag == "ellipse") {
        const float cx = attr_f("cx", 0, 0), cy = attr_f("cy", 0, 1);
        const float rx = tag == "circle" ? attr_f("r", 0, 2) : attr_f("rx", 0, 0), ry = tag == "circle" ? attr_f("r", 0, 2) : attr_f("ry", 0, 1);
        if (rx > 0 && ry > 0) {
            VecContour c;
            c.closed = true;
            c.start = {cx + rx, cy};
            append_ellipse_arc(c, static_cast<double>(cx), static_cast<double>(cy), static_cast<double>(rx), static_cast<double>(ry), 0, 0, 2 * kPi, c.start);
            transform_contour(c, m);
            std::vector<VecContour> cs;
            cs.push_back(std::move(c));
            Box box;
            box.add(cx - rx, cy - ry); box.add(cx + rx, cy + ry);
            push(std::move(cs), box);
        }
    } else if (tag == "line") {
        const float lx1 = attr_f("x1", 0, 0), ly1 = attr_f("y1", 0, 1), lx2 = attr_f("x2", 0, 0), ly2 = attr_f("y2", 0, 1);
        VecContour c;
        c.start = apply(m, lx1, ly1);
        c.segments.push_back(make_line(apply(m, lx2, ly2)));
        std::vector<VecContour> cs;
        cs.push_back(std::move(c));
        Box box;
        box.add(lx1, ly1); box.add(lx2, ly2);
        push(std::move(cs), box);
    } else if (tag == "polyline" || tag == "polygon") {
        if (const std::string* pts = n.attr("points")) {
            const std::vector<float> v = numbers(*pts);
            VecContour c;
            c.closed = tag == "polygon";
            Box box;
            for (std::size_t k = 0; k + 1 < v.size(); k += 2) {
                const VecPoint q = apply(m, v[k], v[k + 1]);
                if (k == 0) c.start = q; else c.segments.push_back(make_line(q));
                box.add(v[k], v[k + 1]);
            }
            if (!c.segments.empty()) { std::vector<VecContour> cs; cs.push_back(std::move(c)); push(std::move(cs), box); }
        }
    } else if (tag == "use") return DrawNext::Use;
    else if (tag == "svg") return DrawNext::Viewport;
    if (ctx.in_clip) return DrawNext::Done;  // inside a clipPath only shapes (and use of shapes) count
    if (tag == "defs" || tag == "clipPath" || tag == "mask" || tag == "symbol" || tag == "marker" || tag == "pattern" || tag == "linearGradient" || tag == "radialGradient" || tag == "style" || tag == "script" || tag == "metadata" || tag == "title" || tag == "desc" || tag == "filter" || tag == "foreignObject") return DrawNext::Done;
    return DrawNext::Children;
}


enum class EffectResult { Ok, NotRendered };

// What an element with clip-path, mask or filter needs, found before its content is drawn.
struct EffectScope {
    bool active = false;
    std::size_t first = 0;               // the first path of the element's content
    std::size_t layer_first = 0;         // the first layer slot reserved (outermost) for it
    std::size_t layer_count = 0;
    const XmlNode* clip = nullptr;       // the clipPath element
    std::string shape;                   // or a basic shape
    const XmlNode* mask = nullptr;
    std::vector<FilterItem> filters;
    std::vector<const XmlNode*> filter_nodes;  // the filter element of each url() item, null for a function
    float opacity = 1;                   // the opacity of the element, applied by the outermost layer
    std::size_t depth = 0;               // what the element adds to Ctx::effect_depth
};

// An element on which clip-path, mask or filter can take effect: containers and graphics elements.
bool can_have_effects(const XmlNode& n) {
    static constexpr std::string_view none[] = {"defs", "clipPath", "mask", "filter", "marker", "pattern", "symbol", "linearGradient", "radialGradient", "style", "script", "metadata", "title", "desc", "foreignObject", "stop"};
    for (const std::string_view v : none) if (n.name == v) return false;
    return true;
}

const XmlNode* find_element(Ctx& c, const std::string& id, std::string_view tag) {
    const auto it = c.ids.find(id);
    return it != c.ids.end() && it->second->name == tag ? it->second : nullptr;
}
bool on_effect_stack(const Ctx& c, const XmlNode* n) { return std::find(c.effect_stack.begin(), c.effect_stack.end(), n) != c.effect_stack.end(); }

// Reads clip-path, mask and filter references; false: not drawn (CSS Masking 1 7.1: a missing mask is transparent black).
bool begin_effects(Ctx& c, const Style& st, EffectScope& es) {
    es = EffectScope{};
    if (c.measuring > 0 || (st.clip_path.empty() && st.mask.empty() && st.filter.empty())) return true;
    if (c.effect_depth >= kMaxEffectDepth) return false;  // an element this deep inside others with effects is not drawn
    if (!st.clip_path.empty()) {
        std::string id;
        std::size_t used = 0;
        if (parse_url(st.clip_path, id, used)) {
            es.clip = find_element(c, id, "clipPath");
            if (es.clip != nullptr && on_effect_stack(c, es.clip)) return false;
        } else es.shape = st.clip_path;
    }
    if (!st.mask.empty() && c.layers != nullptr) {
        const std::size_t at = st.mask.find("url(");
        std::string id;
        std::size_t used = 0;
        if (at != std::string::npos && parse_url(std::string_view(st.mask).substr(at), id, used)) {
            es.mask = find_element(c, id, "mask");
            if (es.mask == nullptr || on_effect_stack(c, es.mask)) return false;
        }
    }
    if (!st.filter.empty() && c.layers != nullptr && parse_filter_list(st.filter, es.filters)) {
        bool ok = true;
        for (const FilterItem& f : es.filters) {
            const XmlNode* node = nullptr;
            if (f.kind == FilterItem::Kind::Url) {
                node = find_element(c, f.id, "filter");
                if (node == nullptr) ok = false;
                else if (on_effect_stack(c, node)) return false;
            }
            es.filter_nodes.push_back(node);
        }
        if (!ok) { es.filters.clear(); es.filter_nodes.clear(); }  // a reference to something that is no filter drops the whole chain
    }
    es.layer_count = !es.filters.empty() ? es.filters.size() : (es.mask != nullptr ? 1 : 0);
    es.layer_first = c.layers != nullptr ? c.layers->size() : 0;  // the layers made inside the element start here (also when the element has none itself)
    if (es.layer_count > 0) {
        for (std::size_t i = 0; i < es.layer_count; ++i) { VecLayer l; l.first = static_cast<std::uint32_t>(c.out->size()); c.layers->push_back(std::move(l)); }
        es.opacity = st.opacity;
    }
    es.first = c.out->size();
    es.active = es.clip != nullptr || !es.shape.empty() || es.layer_count > 0;
    es.depth = std::max<std::size_t>(es.layer_count, 1);
    if (es.active) c.effect_depth += es.depth;
    return true;
}

// The clip index goes on every path of the range outside a layer and on the top-level layers (after their filter).
void attach_clip(Ctx& c, std::size_t first, std::size_t last, std::size_t layer_first, std::int32_t idx) {
    std::vector<VecLayer> none;
    std::vector<VecLayer>& layers = c.layers != nullptr ? *c.layers : none;
    std::size_t li = layer_first, i = first;
    while (i < last) {
        if (li < layers.size() && layers[li].first == i && layers[li].count > 0) {
            layers[li].clip_paths.push_back(idx);
            const std::size_t end = static_cast<std::size_t>(layers[li].first) + layers[li].count;
            ++li;
            while (li < layers.size() && layers[li].first < end) ++li;
            i = end;
        } else {
            (*c.out)[i].clip_paths.push_back(idx);
            ++i;
        }
    }
}

// The viewport rectangle of x, y, width, height (user space or fractions of the box) as a quadrilateral in document space.
std::vector<VecPoint> rect_quad(const M& m, float x, float y, float w, float h) {
    return {apply(m, x, y), apply(m, x + w, y), apply(m, x + w, y + h), apply(m, x, y + h)};
}

// clipPath element -> VecClipPath (CSS Masking 1 6.1); `m` maps the referencing element's user space to document space.
EffectResult build_clip(Ctx& c, const XmlNode& cp, const M& m, const Box& box, bool have_box, std::int32_t& index) {
    if (c.effect_stack.size() >= kMaxEffectNesting || !svgx::stack_has(svgx::kBuildLevelBytes)) return EffectResult::NotRendered;
    const std::pair<const XmlNode*, std::array<float, 13>> key{&cp, {m.a, m.b, m.c, m.d, m.e, m.f, have_box ? box.x0 : 0.0f, have_box ? box.y0 : 0.0f, have_box ? box.x1 : 0.0f, have_box ? box.y1 : 0.0f, c.vw, c.vh, have_box ? 1.0f : 0.0f}};
    if (const auto hit = c.clip_cache.find(key); hit != c.clip_cache.end()) { index = hit->second; return EffectResult::Ok; }
    if (c.instances >= kMaxInstances) return EffectResult::NotRendered;
    ++c.instances;
    VecClipPath clip;
    const std::string* units = cp.attr("clipPathUnits");
    const bool bbox_units = units != nullptr && *units == "objectBoundingBox";
    Style base = computed_style(c, cp);  // properties inherit into the clipPath from its ancestors, not from the referencing element
    const std::string own_clip = base.clip_path;  // the clip-path of the clipPath element itself
    M cm = m;
    if (!base.transform.empty()) cm = mul(cm, parse_transform(base.transform, c.vw, c.vh));
    bool empty = false;
    if (bbox_units) {
        if (!have_box || !(box.x1 - box.x0 > 0) || !(box.y1 - box.y0 > 0)) empty = true;
        else cm = mul(cm, M{box.x1 - box.x0, 0, 0, box.y1 - box.y0, box.x0, box.y0});
    }
    if (!empty) {
        base.opacity = 1; base.clip_path.clear(); base.mask.clear(); base.filter.clear();
        std::vector<VecPath>* const saved_out = c.out;
        std::vector<VecLayer>* const saved_layers = c.layers;
        const std::int32_t saved_clip = c.clip;
        std::vector<VecPoint> saved_poly = std::move(c.clip_poly);
        const bool saved_in_clip = c.in_clip;
        c.out = &clip.shapes; c.layers = nullptr; c.clip = -1; c.clip_poly.clear(); c.in_clip = true;
        c.effect_stack.push_back(&cp);
        walk_children(cp, cm, base, c, nullptr);
        c.effect_stack.pop_back();
        c.out = saved_out; c.layers = saved_layers; c.clip = saved_clip; c.clip_poly = std::move(saved_poly); c.in_clip = saved_in_clip;
    }
    // a clip-path on the clipPath element itself intersects (CSS Masking 1 6.1)
    if (!own_clip.empty()) {
        std::string id;
        std::size_t used = 0;
        if (parse_url(own_clip, id, used)) {
            const XmlNode* other = find_element(c, id, "clipPath");
            if (other != nullptr) {
                if (on_effect_stack(c, other) || other == &cp) return EffectResult::NotRendered;
                c.effect_stack.push_back(&cp);
                std::int32_t inner = -1;
                const EffectResult r = build_clip(c, *other, m, box, have_box, inner);
                c.effect_stack.pop_back();
                if (r != EffectResult::Ok) return r;
                clip.clip_paths.push_back(inner);
            }
        }
    }
    c.clip_shapes += clip.shapes.size();
    if (c.clip_shapes > kMaxClipShapes) return EffectResult::NotRendered;
    index = static_cast<std::int32_t>(c.doc->clip_paths.size());
    c.doc->clip_paths.push_back(std::move(clip));
    c.clip_cache.emplace(key, index);
    return EffectResult::Ok;
}

// A basic shape of clip-path (CSS Shapes 1) as a one-shape clip path; the default reference box is the stroke-box.
EffectResult build_shape_clip(Ctx& c, std::string_view text, const M& m, const Box& box, bool have_box, float stroke_half, std::int32_t& index) {
    // the reference box
    enum class RefBox { Fill, Stroke, View } ref = RefBox::Stroke;
    std::string_view shape_text;
    {
        std::size_t i = 0;
        while (i < text.size()) {
            while (i < text.size() && (text[i] == ' ' || text[i] == '\t' || text[i] == '\n' || text[i] == '\r')) ++i;
            if (i >= text.size()) break;
            std::size_t e = i;
            while (e < text.size() && (std::isalnum(static_cast<unsigned char>(text[e])) != 0 || text[e] == '-')) ++e;
            const std::string_view word = text.substr(i, e - i);
            if (e < text.size() && text[e] == '(') {
                int depth = 0;
                std::size_t q = e;
                for (; q < text.size(); ++q) { if (text[q] == '(') ++depth; else if (text[q] == ')' && --depth == 0) break; }
                shape_text = text.substr(i, q + 1 - i);
                i = q + 1;
            } else {
                if (ieq(word, "fill-box") || ieq(word, "padding-box") || ieq(word, "content-box")) ref = RefBox::Fill;
                else if (ieq(word, "view-box")) ref = RefBox::View;
                else ref = RefBox::Stroke;
                i = e;
            }
        }
    }
    float bx = 0, by = 0, bw = 0, bh = 0;
    if (ref == RefBox::View) { bw = c.vw; bh = c.vh; }
    else if (have_box) {
        const float pad = ref == RefBox::Stroke ? stroke_half : 0;
        bx = box.x0 - pad; by = box.y0 - pad; bw = box.x1 - box.x0 + 2 * pad; bh = box.y1 - box.y0 + 2 * pad;
    }
    VecClipPath clip;
    VecPath shape;
    shape.fill = 0xFFFFFFFFu;
    shape.stroke = 0;
    auto add_contour = [&](std::vector<VecPoint> pts) {
        VecContour ct;
        ct.closed = true;
        if (pts.size() < 3) return;
        ct.start = apply(m, pts[0].x, pts[0].y);
        for (std::size_t i = 1; i < pts.size(); ++i) ct.segments.push_back(make_line(apply(m, pts[i].x, pts[i].y)));
        shape.contours.push_back(std::move(ct));
    };
    if (!shape_text.empty()) {
        const std::size_t open = shape_text.find('(');
        std::string name;
        for (std::size_t k = 0; k < open; ++k) name += shape_text[k] >= 'A' && shape_text[k] <= 'Z' ? static_cast<char>(shape_text[k] - 'A' + 'a') : shape_text[k];
        std::string_view body = svgx::trim(shape_text.substr(open + 1, shape_text.size() - open - 2));
        // words separated by white space (commas stay inside the words they follow)
        auto words = [](std::string_view s) { std::vector<std::string_view> w; std::size_t i = 0; while (i < s.size()) { while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r')) ++i; if (i >= s.size()) break; const std::size_t st = i; while (i < s.size() && !(s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r')) ++i; w.push_back(s.substr(st, i - st)); } return w; };
        auto resolve = [&](const LenVal& l, float reference) { return l.pct ? l.v / 100.0f * reference : l.v; };
        auto position = [&](const std::vector<std::string_view>& w, std::size_t from, float& px, float& py) {  // [ at <position> ]
            LenVal ox{50, true}, oy{50, true};
            std::string joined;
            for (std::size_t k = from; k < w.size(); ++k) { if (!joined.empty()) joined += ' '; joined += std::string(w[k]); }
            if (!joined.empty() && !parse_origin(joined, ox, oy)) return false;
            px = bx + resolve(ox, bw); py = by + resolve(oy, bh);
            return true;
        };
        const float diag = std::sqrt((bw * bw + bh * bh) / 2.0f);
        if (name == "inset") {
            const std::vector<std::string_view> w = words(body);
            std::vector<LenVal> off;
            std::size_t k = 0;
            for (; k < w.size() && !ieq(w[k], "round"); ++k) { LenVal l; if (parse_len(w[k], l) != w[k].size()) return EffectResult::Ok; off.push_back(l); }
            if (off.empty() || off.size() > 4) return EffectResult::Ok;
            LenVal t = off[0], r = off.size() > 1 ? off[1] : off[0], b = off.size() > 2 ? off[2] : off[0], l = off.size() > 3 ? off[3] : (off.size() > 1 ? off[1] : off[0]);
            float rad[4] = {0, 0, 0, 0};  // top-left, top-right, bottom-right, bottom-left (circular)
            if (k < w.size()) {
                std::vector<LenVal> rs;
                for (++k; k < w.size(); ++k) { LenVal q; if (parse_len(w[k], q) != w[k].size()) return EffectResult::Ok; rs.push_back(q); }
                if (rs.empty() || rs.size() > 4) return EffectResult::Ok;
                for (int i = 0; i < 4; ++i) {
                    const std::size_t pick = rs.size() == 1 ? 0 : rs.size() == 2 ? static_cast<std::size_t>(i % 2) : rs.size() == 3 ? static_cast<std::size_t>(i == 3 ? 1 : i) : static_cast<std::size_t>(i);
                    rad[i] = std::max(0.0f, resolve(rs[pick], bw));
                }
            }
            const float x0 = bx + resolve(l, bw), y0 = by + resolve(t, bh), x1 = bx + bw - resolve(r, bw), y1 = by + bh - resolve(b, bh);
            if (!(x1 > x0) || !(y1 > y0)) { index = static_cast<std::int32_t>(c.doc->clip_paths.size()); c.doc->clip_paths.push_back(VecClipPath{}); return EffectResult::Ok; }
            // scale the radii down when two of them overlap on a side (CSS Backgrounds 3 section 5.5)
            float f = 1;
            const float wd = x1 - x0, hd = y1 - y0;
            auto fit = [&](float sum, float side) { if (sum > side && sum > 0) f = std::min(f, side / sum); };
            fit(rad[0] + rad[1], wd); fit(rad[3] + rad[2], wd); fit(rad[0] + rad[3], hd); fit(rad[1] + rad[2], hd);
            for (float& q : rad) q *= f;
            VecContour ct;
            ct.closed = true;
            auto corner = [&](VecContour& cc, double cx, double cy, double rr, double a0) {  // a quarter circle from angle a0 (radians) to a0 + 90 degrees
                if (rr <= 0) return;
                append_ellipse_arc(cc, cx, cy, rr, rr, 0, a0, kPi / 2, VecPoint{static_cast<float>(cx + rr * dm::cos(a0 + kPi / 2)), static_cast<float>(cy + rr * dm::sin(a0 + kPi / 2))});
            };
            const double X0 = static_cast<double>(x0), Y0 = static_cast<double>(y0), X1 = static_cast<double>(x1), Y1 = static_cast<double>(y1);
            ct.start = VecPoint{static_cast<float>(X0 + static_cast<double>(rad[0])), static_cast<float>(Y0)};
            ct.segments.push_back(make_line(VecPoint{static_cast<float>(X1 - static_cast<double>(rad[1])), static_cast<float>(Y0)}));
            corner(ct, X1 - static_cast<double>(rad[1]), Y0 + static_cast<double>(rad[1]), static_cast<double>(rad[1]), -kPi / 2);
            ct.segments.push_back(make_line(VecPoint{static_cast<float>(X1), static_cast<float>(Y1 - static_cast<double>(rad[2]))}));
            corner(ct, X1 - static_cast<double>(rad[2]), Y1 - static_cast<double>(rad[2]), static_cast<double>(rad[2]), 0);
            ct.segments.push_back(make_line(VecPoint{static_cast<float>(X0 + static_cast<double>(rad[3])), static_cast<float>(Y1)}));
            corner(ct, X0 + static_cast<double>(rad[3]), Y1 - static_cast<double>(rad[3]), static_cast<double>(rad[3]), kPi / 2);
            ct.segments.push_back(make_line(VecPoint{static_cast<float>(X0), static_cast<float>(Y0 + static_cast<double>(rad[0]))}));
            corner(ct, X0 + static_cast<double>(rad[0]), Y0 + static_cast<double>(rad[0]), static_cast<double>(rad[0]), kPi);
            transform_contour(ct, m);
            shape.contours.push_back(std::move(ct));
        } else if (name == "circle" || name == "ellipse") {
            std::vector<std::string_view> w = words(body);
            std::size_t at_pos = w.size();
            for (std::size_t k = 0; k < w.size(); ++k) if (ieq(w[k], "at")) { at_pos = k; break; }
            float cx = bx + bw / 2, cy = by + bh / 2;
            if (at_pos < w.size() && !position(w, at_pos + 1, cx, cy)) return EffectResult::Ok;
            auto radius = [&](std::string_view t, float reference, float near_side, float far_side, float& out) {
                if (ieq(t, "closest-side")) { out = near_side; return true; }
                if (ieq(t, "farthest-side")) { out = far_side; return true; }
                LenVal l;
                if (parse_len(t, l) != t.size() || l.v < 0) return false;
                out = resolve(l, reference);
                return true;
            };
            float rx = 0, ry = 0;
            const float left = cx - bx, right = bx + bw - cx, top = cy - by, bottom = by + bh - cy;
            if (name == "circle") {
                const float near_side = std::min({std::fabs(left), std::fabs(right), std::fabs(top), std::fabs(bottom)}), far_side = std::max({std::fabs(left), std::fabs(right), std::fabs(top), std::fabs(bottom)});
                if (at_pos == 0) rx = near_side;
                else if (!radius(w[0], diag, near_side, far_side, rx)) return EffectResult::Ok;
                ry = rx;
            } else {
                const float nx = std::min(std::fabs(left), std::fabs(right)), fx = std::max(std::fabs(left), std::fabs(right)), ny = std::min(std::fabs(top), std::fabs(bottom)), fy = std::max(std::fabs(top), std::fabs(bottom));
                if (at_pos == 0) { rx = nx; ry = ny; }
                else if (at_pos >= 2) { if (!radius(w[0], bw, nx, fx, rx) || !radius(w[1], bh, ny, fy, ry)) return EffectResult::Ok; }
                else return EffectResult::Ok;
            }
            if (rx > 0 && ry > 0) {
                VecContour ct;
                ct.closed = true;
                ct.start = VecPoint{cx + rx, cy};
                append_ellipse_arc(ct, static_cast<double>(cx), static_cast<double>(cy), static_cast<double>(rx), static_cast<double>(ry), 0, 0, 2 * kPi, ct.start);
                transform_contour(ct, m);
                shape.contours.push_back(std::move(ct));
            }
        } else if (name == "polygon") {
            std::string_view rest = body;
            if (ieq(rest.substr(0, 7), "evenodd") || ieq(rest.substr(0, 7), "nonzero")) {
                shape.even_odd = ieq(rest.substr(0, 7), "evenodd");
                rest = svgx::trim(rest.substr(7));
                if (!rest.empty() && rest.front() == ',') rest = svgx::trim(rest.substr(1));
            }
            std::vector<VecPoint> pts;
            std::size_t start = 0;
            while (start <= rest.size()) {
                const std::size_t comma = rest.find(',', start);
                const std::string_view pair = svgx::trim(rest.substr(start, comma == std::string_view::npos ? std::string_view::npos : comma - start));
                start = comma == std::string_view::npos ? rest.size() + 1 : comma + 1;
                if (pair.empty()) continue;
                const std::vector<std::string_view> w = words(pair);
                LenVal lx, ly;
                if (w.size() != 2 || parse_len(w[0], lx) != w[0].size() || parse_len(w[1], ly) != w[1].size()) return EffectResult::Ok;
                pts.push_back(VecPoint{bx + resolve(lx, bw), by + resolve(ly, bh)});
                if (pts.size() > 4096) return EffectResult::Ok;
            }
            add_contour(std::move(pts));
        } else if (name == "path") {
            std::string_view rest = body;
            if (ieq(rest.substr(0, 7), "evenodd") || ieq(rest.substr(0, 7), "nonzero")) {
                shape.even_odd = ieq(rest.substr(0, 7), "evenodd");
                rest = svgx::trim(rest.substr(7));
                if (!rest.empty() && rest.front() == ',') rest = svgx::trim(rest.substr(1));
            }
            if (rest.size() >= 2 && (rest.front() == '"' || rest.front() == '\'') && rest.back() == rest.front()) rest = rest.substr(1, rest.size() - 2);
            const M pm = mul(m, M{1, 0, 0, 1, bx, by});
            const float mt[6] = {pm.a, pm.b, pm.c, pm.d, pm.e, pm.f};
            std::vector<VecContour> cs;
            if (parse_path_data(rest, mt, cs)) for (VecContour& ct : cs) { ct.closed = true; shape.contours.push_back(std::move(ct)); }
        }
    }
    clip.shapes.push_back(std::move(shape));
    index = static_cast<std::int32_t>(c.doc->clip_paths.size());
    c.doc->clip_paths.push_back(std::move(clip));
    return EffectResult::Ok;
}

// mask element -> VecMask (CSS Masking 1 section 9)
EffectResult build_mask(Ctx& c, const XmlNode& mk, const M& m, const Box& box, bool have_box, std::int32_t& index) {
    if (c.instances >= kMaxInstances || c.effect_stack.size() >= kMaxEffectNesting || !svgx::stack_has(svgx::kBuildLevelBytes)) return EffectResult::NotRendered;
    ++c.instances;
    const std::string* mu = mk.attr("maskUnits");
    const std::string* cu = mk.attr("maskContentUnits");
    const bool region_bbox = mu == nullptr || *mu != "userSpaceOnUse";        // maskUnits: objectBoundingBox is the default
    const bool content_bbox = cu != nullptr && *cu == "objectBoundingBox";    // maskContentUnits: userSpaceOnUse is the default
    const bool box_ok = have_box && box.x1 - box.x0 > 0 && box.y1 - box.y0 > 0;
    if ((region_bbox || content_bbox) && !box_ok) return EffectResult::NotRendered;
    const float bw = box.x1 - box.x0, bh = box.y1 - box.y0;
    auto region_value = [&](const char* key, Len def, bool horizontal) {
        const std::string* a = mk.attr(key);
        Len l = def;
        if (a != nullptr) { const auto v = numbers(*a); if (!v.empty()) l = Len{v[0], a->find('%') != std::string::npos}; }
        return region_bbox ? l.v / (l.pct ? 100.0f : 1.0f) * (horizontal ? bw : bh) + 0.0f : (l.pct ? l.v / 100.0f * (horizontal ? c.vw : c.vh) : l.v);
    };
    float x = region_value("x", Len{-10, true}, true), y = region_value("y", Len{-10, true}, false), w = region_value("width", Len{120, true}, true), h = region_value("height", Len{120, true}, false);
    if (region_bbox) { x += box.x0; y += box.y0; }
    if (!(w > 0) || !(h > 0) || !std::isfinite(x) || !std::isfinite(y) || !std::isfinite(w) || !std::isfinite(h)) return EffectResult::NotRendered;
    VecMask mask;
    Style base = computed_style(c, mk);
    mask.alpha = base.mask_alpha;
    mask.linear_rgb = base.linear_interp;
    base.opacity = 1; base.clip_path.clear(); base.mask.clear(); base.filter.clear();
    M cm = m;
    if (content_bbox) cm = mul(cm, M{bw, 0, 0, bh, box.x0, box.y0});
    std::vector<VecPoint> quad = rect_quad(m, x, y, w, h);
    std::vector<VecPath>* const saved_out = c.out;
    std::vector<VecLayer>* const saved_layers = c.layers;
    const std::int32_t saved_clip = c.clip;
    std::vector<VecPoint> saved_poly = std::move(c.clip_poly);
    const bool saved_in_clip = c.in_clip;
    c.out = &mask.paths; c.layers = &mask.layers; c.in_clip = false;
    c.clip_poly = quad;
    c.clip = static_cast<std::int32_t>(c.doc->clips.size());
    c.doc->clips.push_back(std::move(quad));
    c.effect_stack.push_back(&mk);
    walk_children(mk, cm, base, c, nullptr);
    c.effect_stack.pop_back();
    c.out = saved_out; c.layers = saved_layers; c.clip = saved_clip; c.clip_poly = std::move(saved_poly); c.in_clip = saved_in_clip;
    index = static_cast<std::int32_t>(c.doc->masks.size());
    c.doc->masks.push_back(std::move(mask));
    return EffectResult::Ok;
}

// ---- base64 (the data URIs of feImage and the stored image bytes)
bool base64_decode(std::string_view in, std::vector<std::uint8_t>& out, std::size_t limit) {
    out.clear();
    std::uint32_t acc = 0;
    int bits = 0;
    for (const char ch : in) {
        int v;
        if (ch >= 'A' && ch <= 'Z') v = ch - 'A';
        else if (ch >= 'a' && ch <= 'z') v = ch - 'a' + 26;
        else if (ch >= '0' && ch <= '9') v = ch - '0' + 52;
        else if (ch == '+' || ch == '-') v = 62;
        else if (ch == '/' || ch == '_') v = 63;
        else if (ch == '=') break;
        else if (ch == ' ' || ch == '\n' || ch == '\r' || ch == '\t') continue;
        else return false;
        acc = (acc << 6) | static_cast<std::uint32_t>(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (out.size() >= limit) return false;
            out.push_back(static_cast<std::uint8_t>((acc >> bits) & 255));
        }
    }
    return true;
}

std::string base64_encode(const std::vector<std::uint8_t>& in) {
    static const char* const kDigits = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((in.size() + 2) / 3 * 4);
    for (std::size_t i = 0; i < in.size(); i += 3) {
        const std::uint32_t b = (static_cast<std::uint32_t>(in[i]) << 16) | (i + 1 < in.size() ? static_cast<std::uint32_t>(in[i + 1]) << 8 : 0u) | (i + 2 < in.size() ? static_cast<std::uint32_t>(in[i + 2]) : 0u);
        out.push_back(kDigits[(b >> 18) & 63]);
        out.push_back(kDigits[(b >> 12) & 63]);
        out.push_back(i + 1 < in.size() ? kDigits[(b >> 6) & 63] : '=');
        out.push_back(i + 2 < in.size() ? kDigits[b & 63] : '=');
    }
    return out;
}

// ---- filter elements (Filter Effects 1 section 7 and 9)
VecFilterPrimitive make_primitive(VecFilterOp op, bool linear) { VecFilterPrimitive p; p.op = op; p.linear_rgb = linear; return p; }

std::uint32_t flood_rgba(const Style& st) {
    const std::uint32_t base = svgx::resolve_css_color(st.flood_color, st.color);
    return scale_alpha(base, st.flood_opacity);
}

// The filters of Filter Effects 1 section 13 as a primitive chain over a region that covers any canvas.
void make_function_filter(const FilterItem& item, const Style& st, VecFilter& f) {
    using K = FilterItem::Kind;
    f.x = f.y = -1.0e6f; f.width = f.height = 2.0e6f;
    auto add = [&](VecFilterPrimitive&& p) { p.inputs = {-1}; f.primitives.push_back(std::move(p)); };  // each function reads the SourceGraphic
    const float a = item.amount;
    switch (item.kind) {
        case K::Blur: { VecFilterPrimitive p = make_primitive(VecFilterOp::Blur, false); p.v = {a, a}; add(std::move(p)); break; }
        case K::DropShadow: {
            VecFilterPrimitive p = make_primitive(VecFilterOp::DropShadow, false);
            p.v = {a, a, item.dx, item.dy};
            p.rgba = item.has_color ? svgx::resolve_css_color(item.color, st.color) : st.color;
            add(std::move(p));
            break;
        }
        case K::Grayscale: case K::Sepia: {
            const float k = 1.0f - std::min(a, 1.0f);
            VecFilterPrimitive p = make_primitive(VecFilterOp::ColorMatrix, false);
            if (item.kind == K::Grayscale) p.v = {0.2126f + 0.7874f * k, 0.7152f - 0.7152f * k, 0.0722f - 0.0722f * k, 0, 0, 0.2126f - 0.2126f * k, 0.7152f + 0.2848f * k, 0.0722f - 0.0722f * k, 0, 0, 0.2126f - 0.2126f * k, 0.7152f - 0.7152f * k, 0.0722f + 0.9278f * k, 0, 0, 0, 0, 0, 1, 0};
            else p.v = {0.393f + 0.607f * k, 0.769f - 0.769f * k, 0.189f - 0.189f * k, 0, 0, 0.349f - 0.349f * k, 0.686f + 0.314f * k, 0.168f - 0.168f * k, 0, 0, 0.272f - 0.272f * k, 0.534f - 0.534f * k, 0.131f + 0.869f * k, 0, 0, 0, 0, 0, 1, 0};
            p.mode = 0;
            add(std::move(p));
            break;
        }
        case K::Saturate: { VecFilterPrimitive p = make_primitive(VecFilterOp::ColorMatrix, false); p.mode = 1; p.v = {a}; add(std::move(p)); break; }
        case K::HueRotate: { VecFilterPrimitive p = make_primitive(VecFilterOp::ColorMatrix, false); p.mode = 2; p.v = {a}; add(std::move(p)); break; }
        case K::Invert: {
            const float t = std::min(a, 1.0f);
            VecFilterPrimitive p = make_primitive(VecFilterOp::ComponentTransfer, false);
            for (int ch = 0; ch < 3; ++ch) { p.v.push_back(1); p.v.push_back(2); p.v.push_back(t); p.v.push_back(1 - t); }
            p.v.push_back(0); p.v.push_back(0);
            add(std::move(p));
            break;
        }
        case K::Opacity: {
            VecFilterPrimitive p = make_primitive(VecFilterOp::ComponentTransfer, false);
            for (int ch = 0; ch < 3; ++ch) { p.v.push_back(0); p.v.push_back(0); }
            p.v.push_back(1); p.v.push_back(2); p.v.push_back(0); p.v.push_back(std::min(a, 1.0f));
            add(std::move(p));
            break;
        }
        case K::Brightness: case K::Contrast: {
            VecFilterPrimitive p = make_primitive(VecFilterOp::ComponentTransfer, false);
            for (int ch = 0; ch < 3; ++ch) { p.v.push_back(3); p.v.push_back(2); p.v.push_back(a); p.v.push_back(item.kind == K::Contrast ? -(0.5f * a) + 0.5f : 0.0f); }
            p.v.push_back(0); p.v.push_back(0);
            add(std::move(p));
            break;
        }
        case K::Url: break;
    }
}

// number-optional-number: one or two numbers; the second defaults to the first
bool number_pair(const std::string* a, float def, float& x, float& y) {
    x = def; y = def;
    if (a == nullptr) return true;
    const auto v = numbers(*a);
    if (v.empty() || v.size() > 2) return false;
    x = v[0]; y = v.size() > 1 ? v[1] : v[0];
    return true;
}

// filter element -> VecFilter; NotRendered when the filter is in error (no primitive, empty region, too many primitives).
EffectResult build_filter(Ctx& c, const XmlNode& fe, const M& m, const Box& box, bool have_box, VecFilter& out) {
    if (c.instances >= kMaxInstances || c.effect_stack.size() >= kMaxEffectNesting || !svgx::stack_has(svgx::kBuildLevelBytes)) return EffectResult::NotRendered;
    ++c.instances;
    const std::vector<const XmlNode*> chain = template_chain(c, fe, [](const XmlNode& n) { return n.name == "filter"; });
    const std::string* fu = chain_attr(chain, "filterUnits");
    const std::string* pu = chain_attr(chain, "primitiveUnits");
    const bool region_bbox = fu == nullptr || *fu != "userSpaceOnUse";
    const bool prim_bbox = pu != nullptr && *pu == "objectBoundingBox";
    const bool box_ok = have_box && box.x1 - box.x0 > 0 && box.y1 - box.y0 > 0;
    if ((region_bbox || prim_bbox) && !box_ok) return EffectResult::NotRendered;
    const float bw = box.x1 - box.x0, bh = box.y1 - box.y0;
    out = VecFilter{};
    out.matrix[0] = m.a; out.matrix[1] = m.b; out.matrix[2] = m.c; out.matrix[3] = m.d; out.matrix[4] = m.e; out.matrix[5] = m.f;
    auto region_value = [&](const char* key, Len def, bool horizontal) {
        const Len l = chain_len(chain, key, def);
        if (region_bbox) return l.v / (l.pct ? 100.0f : 1.0f) * (horizontal ? bw : bh);
        return l.pct ? l.v / 100.0f * (horizontal ? c.vw : c.vh) : l.v;
    };
    out.x = region_value("x", Len{-10, true}, true); out.y = region_value("y", Len{-10, true}, false);
    out.width = region_value("width", Len{120, true}, true); out.height = region_value("height", Len{120, true}, false);
    if (region_bbox) { out.x += box.x0; out.y += box.y0; }
    if (!(out.width > 0) || !(out.height > 0) || !std::isfinite(out.x) || !std::isfinite(out.y) || !std::isfinite(out.width) || !std::isfinite(out.height)) return EffectResult::NotRendered;
    // the primitives come from the first element of the chain that has any
    const XmlNode* owner = nullptr;
    for (const XmlNode* n : chain) {
        for (const XmlNode& ch : n->children) if (ch.name.size() > 2 && ch.name.compare(0, 2, "fe") == 0) { owner = n; break; }
        if (owner != nullptr) break;
    }
    if (owner == nullptr) return EffectResult::NotRendered;  // no filter primitive tree: the element is not rendered
    std::vector<std::pair<std::string, std::int32_t>> names;  // result names so far
    auto resolve_input = [&](const std::string* in) -> std::int32_t {
        const std::int32_t previous = out.primitives.empty() ? -1 : static_cast<std::int32_t>(out.primitives.size()) - 1;
        if (in == nullptr) return previous;
        const std::string& v = *in;
        if (v == "SourceGraphic") return -1;
        if (v == "SourceAlpha") return -2;
        if (v == "BackgroundImage" || v == "BackgroundAlpha" || v == "FillPaint" || v == "StrokePaint") return -3;
        for (std::size_t i = names.size(); i-- > 0;) if (names[i].first == v) return names[i].second;
        return previous;  // a reference to a result that does not exist is as if none was given
    };
    for (const XmlNode& pe : owner->children) {
        if (pe.name.size() <= 2 || pe.name.compare(0, 2, "fe") != 0) continue;
        if (out.primitives.size() >= svgx::kMaxFilterPrimitives) return EffectResult::NotRendered;
        const Style pst = computed_style(c, pe);
        VecFilterPrimitive p;
        p.linear_rgb = pst.linear_filters;
        auto num = [&](const char* key, float def) { const std::string* a = pe.attr(key); if (a == nullptr) return def; const auto v = numbers(*a); return v.empty() ? def : v[0]; };
        auto px_scale = [&](float v, bool horizontal) { return prim_bbox ? v * (horizontal ? bw : bh) : v; };
        const std::string& tag = pe.name;
        bool known = true;
        if (tag == "feGaussianBlur") {
            p.op = VecFilterOp::Blur;
            float sx = 0, sy = 0;
            if (!number_pair(pe.attr("stdDeviation"), 0, sx, sy)) { sx = sy = 0; }
            if (sx < 0 || sy < 0) sx = sy = 0;  // a negative value disables the primitive (Filter Effects 9.14)
            p.v = {px_scale(sx, true), px_scale(sy, false)};
            const std::string* em = pe.attr("edgeMode");
            p.mode = em != nullptr && *em == "duplicate" ? 1 : em != nullptr && *em == "wrap" ? 2 : 0;
            p.inputs = {resolve_input(pe.attr("in"))};
        } else if (tag == "feOffset") {
            p.op = VecFilterOp::Offset;
            p.v = {px_scale(num("dx", 0), true), px_scale(num("dy", 0), false)};
            p.inputs = {resolve_input(pe.attr("in"))};
        } else if (tag == "feFlood") {
            p.op = VecFilterOp::Flood;
            p.rgba = flood_rgba(pst);
        } else if (tag == "feComposite") {
            p.op = VecFilterOp::Composite;
            const std::string* op = pe.attr("operator");
            static constexpr std::string_view names_[] = {"over", "in", "out", "atop", "xor", "lighter", "arithmetic"};
            p.mode = 0;
            if (op != nullptr) for (int i = 0; i < 7; ++i) if (*op == names_[i]) p.mode = i;
            p.v = {num("k1", 0), num("k2", 0), num("k3", 0), num("k4", 0)};
            p.inputs = {resolve_input(pe.attr("in")), resolve_input(pe.attr("in2"))};
        } else if (tag == "feMerge") {
            p.op = VecFilterOp::Merge;
            for (const XmlNode& node : pe.children) if (node.name == "feMergeNode") p.inputs.push_back(resolve_input(node.attr("in")));
            if (p.inputs.size() > 64) p.inputs.resize(64);
            if (p.inputs.empty()) { p.op = VecFilterOp::Flood; p.rgba = 0; }  // nothing to merge: transparent black
        } else if (tag == "feColorMatrix") {
            p.op = VecFilterOp::ColorMatrix;
            const std::string* type = pe.attr("type");
            std::vector<float> vals;
            if (const std::string* vs = pe.attr("values")) vals = numbers(*vs);
            if (type != nullptr && *type == "saturate") { p.mode = 1; p.v = {vals.empty() ? 1.0f : vals[0]}; }
            else if (type != nullptr && *type == "hueRotate") { p.mode = 2; p.v = {vals.empty() ? 0.0f : vals[0]}; }
            else if (type != nullptr && *type == "luminanceToAlpha") { p.mode = 3; }
            else { p.mode = 0; if (vals.size() == 20) p.v = vals; else p.v = {1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 1, 0}; }  // a matrix needs 20 values, otherwise the identity
            p.inputs = {resolve_input(pe.attr("in"))};
        } else if (tag == "feBlend") {
            p.op = VecFilterOp::Blend;
            static constexpr std::string_view modes[] = {"normal", "multiply", "screen", "overlay", "darken", "lighten", "color-dodge", "color-burn", "hard-light", "soft-light", "difference", "exclusion", "hue", "saturation", "color", "luminosity"};
            const std::string* md = pe.attr("mode");
            p.mode = 0;
            if (md != nullptr) for (int i = 0; i < 16; ++i) if (*md == modes[i]) p.mode = i;
            p.inputs = {resolve_input(pe.attr("in")), resolve_input(pe.attr("in2"))};
        } else if (tag == "feDropShadow") {
            p.op = VecFilterOp::DropShadow;
            float sx = 2, sy = 2;
            if (!number_pair(pe.attr("stdDeviation"), 2, sx, sy)) { sx = sy = 2; }
            if (sx < 0 || sy < 0) sx = sy = 0;
            p.v = {px_scale(sx, true), px_scale(sy, false), px_scale(num("dx", 2), true), px_scale(num("dy", 2), false)};
            p.rgba = flood_rgba(pst);
            p.inputs = {resolve_input(pe.attr("in"))};
        } else if (tag == "feComponentTransfer") {
            p.op = VecFilterOp::ComponentTransfer;
            const XmlNode* fn[4] = {nullptr, nullptr, nullptr, nullptr};
            for (const XmlNode& ch : pe.children) {
                if (ch.name == "feFuncR") fn[0] = &ch; else if (ch.name == "feFuncG") fn[1] = &ch; else if (ch.name == "feFuncB") fn[2] = &ch; else if (ch.name == "feFuncA") fn[3] = &ch;  // the last of a kind wins
            }
            for (int k = 0; k < 4; ++k) {
                if (fn[k] == nullptr) { p.v.push_back(0); p.v.push_back(0); continue; }
                const std::string* type = fn[k]->attr("type");
                auto fnum = [&](const char* key, float def) { const std::string* a = fn[k]->attr(key); if (a == nullptr) return def; const auto v = numbers(*a); return v.empty() ? def : v[0]; };
                std::vector<float> table;
                if (const std::string* tv = fn[k]->attr("tableValues")) table = numbers(*tv);
                if (table.size() > 256) table.resize(256);
                if (type != nullptr && (*type == "table" || *type == "discrete") && !table.empty()) {
                    p.v.push_back(*type == "table" ? 1.0f : 2.0f); p.v.push_back(static_cast<float>(table.size()));
                    p.v.insert(p.v.end(), table.begin(), table.end());
                } else if (type != nullptr && *type == "linear") { p.v.push_back(3); p.v.push_back(2); p.v.push_back(fnum("slope", 1)); p.v.push_back(fnum("intercept", 0)); }
                else if (type != nullptr && *type == "gamma") { p.v.push_back(4); p.v.push_back(3); p.v.push_back(fnum("amplitude", 1)); p.v.push_back(fnum("exponent", 1)); p.v.push_back(fnum("offset", 0)); }
                else { p.v.push_back(0); p.v.push_back(0); }
            }
            p.inputs = {resolve_input(pe.attr("in"))};
        } else if (tag == "feMorphology") {
            p.op = VecFilterOp::Morphology;
            float rx = 0, ry = 0;
            if (!number_pair(pe.attr("radius"), 0, rx, ry)) { rx = ry = 0; }
            if (rx < 0 || ry < 0) rx = ry = 0;
            const std::string* op = pe.attr("operator");
            p.mode = op != nullptr && *op == "dilate" ? 1 : 0;
            p.v = {px_scale(rx, true), px_scale(ry, false)};
            p.inputs = {resolve_input(pe.attr("in"))};
        } else if (tag == "feTile") {
            p.op = VecFilterOp::Tile;
            p.inputs = {resolve_input(pe.attr("in"))};
        } else if (tag == "feConvolveMatrix") {
            p.op = VecFilterOp::ConvolveMatrix;
            float ox = 3, oy = 3;
            bool ok = number_pair(pe.attr("order"), 3, ox, oy) && ox >= 1 && oy >= 1 && ox == std::floor(ox) && oy == std::floor(oy) && ox <= 32 && oy <= 32;
            std::vector<float> kernel;
            if (const std::string* kv = pe.attr("kernelMatrix")) kernel = numbers(*kv);
            ok = ok && kernel.size() == static_cast<std::size_t>(ox * oy);
            float tx = std::floor(ox / 2), ty = std::floor(oy / 2);
            if (pe.attr("targetX") != nullptr) tx = num("targetX", tx);
            if (pe.attr("targetY") != nullptr) ty = num("targetY", ty);
            ok = ok && tx >= 0 && tx < ox && ty >= 0 && ty < oy && tx == std::floor(tx) && ty == std::floor(ty);
            float sum = 0;
            for (const float kvv : kernel) sum += kvv;
            float divisor = num("divisor", 0);
            if (divisor == 0) divisor = sum == 0 ? 1.0f : sum;
            const std::string* em = pe.attr("edgeMode");
            p.mode = em != nullptr && *em == "none" ? 0 : em != nullptr && *em == "wrap" ? 2 : 1;
            const std::string* pa = pe.attr("preserveAlpha");
            p.inputs = {resolve_input(pe.attr("in"))};
            if (!ok) { p.op = VecFilterOp::Flood; p.rgba = 0; p.inputs.clear(); }  // an invalid matrix makes a transparent result
            else { p.v = {ox, oy, divisor, num("bias", 0), tx, ty, pa != nullptr && *pa == "true" ? 1.0f : 0.0f}; p.v.insert(p.v.end(), kernel.begin(), kernel.end()); }
        } else if (tag == "feDisplacementMap") {
            p.op = VecFilterOp::DisplacementMap;
            auto channel = [&](const char* key) { const std::string* a = pe.attr(key); return a == nullptr ? 3 : *a == "R" ? 0 : *a == "G" ? 1 : *a == "B" ? 2 : 3; };
            p.mode = channel("xChannelSelector") + 4 * channel("yChannelSelector");
            p.v = {num("scale", 0) * (prim_bbox ? (bw + bh) / 2.0f : 1.0f)};
            p.inputs = {resolve_input(pe.attr("in")), resolve_input(pe.attr("in2"))};
        } else if (tag == "feTurbulence") {
            p.op = VecFilterOp::Turbulence;
            float fx = 0, fy = 0;
            bool ok = number_pair(pe.attr("baseFrequency"), 0, fx, fy) && fx >= 0 && fy >= 0;
            const std::string* type = pe.attr("type");
            const std::string* st2 = pe.attr("stitchTiles");
            p.mode = (type != nullptr && *type == "fractalNoise" ? 1 : 0) + (st2 != nullptr && *st2 == "stitch" ? 2 : 0);
            const float oct = num("numOctaves", 1);
            ok = ok && oct >= 0;
            p.v = {fx, fy, oct, std::trunc(num("seed", 0))};
            if (!ok) { p.op = VecFilterOp::Flood; p.rgba = 0; p.v.clear(); p.mode = 0; }
        } else if (tag == "feDiffuseLighting" || tag == "feSpecularLighting") {
            // Filter Effects 1 9.10 and 9.19: the alpha of the input is a height map lit by the one light source child
            const bool diffuse = tag == "feDiffuseLighting";
            const XmlNode* light = nullptr;
            for (const XmlNode& ch : pe.children) if (ch.name == "feDistantLight" || ch.name == "fePointLight" || ch.name == "feSpotLight") { light = &ch; break; }
            const float constant = num(diffuse ? "diffuseConstant" : "specularConstant", 1.0f);
            const float exponent = diffuse ? 0.0f : num("specularExponent", 1.0f);
            float kx = 0, ky = 0;
            const bool has_kernel = number_pair(pe.attr("kernelUnitLength"), 0, kx, ky) && kx > 0 && ky > 0;  // zero or negative: the default (a device pixel)
            auto lnum = [&](const char* key, float def) { const std::string* a = light->attr(key); if (a == nullptr) return def; const auto v = numbers(*a); return v.empty() ? def : v[0]; };
            const float diag = std::sqrt((bw * bw + bh * bh) / 2.0f);
            auto lx = [&](float v) { return prim_bbox ? box.x0 + v * bw : v; };
            auto ly = [&](float v) { return prim_bbox ? box.y0 + v * bh : v; };
            auto lz = [&](float v) { return prim_bbox ? v * diag : v; };
            if (light == nullptr || !(constant >= 0) || !std::isfinite(constant) || !std::isfinite(exponent)) {
                p.op = VecFilterOp::Flood; p.rgba = 0;  // no light source, or a negative constant: a transparent result
            } else {
                p.op = diffuse ? VecFilterOp::DiffuseLighting : VecFilterOp::SpecularLighting;
                p.inputs = {resolve_input(pe.attr("in"))};
                p.rgba = svgx::resolve_css_color(pst.lighting_color, pst.color) | 0xFFu;  // the alpha of the colour does not matter
                p.v = {num("surfaceScale", 1.0f), constant, std::clamp(exponent, 1.0f, 128.0f), has_kernel ? px_scale(kx, true) : 0.0f, has_kernel ? px_scale(ky, false) : 0.0f};
                if (light->name == "feDistantLight") { p.v.push_back(0); p.v.push_back(lnum("azimuth", 0)); p.v.push_back(lnum("elevation", 0)); }
                else if (light->name == "fePointLight") { p.v.push_back(1); p.v.push_back(lx(lnum("x", 0))); p.v.push_back(ly(lnum("y", 0))); p.v.push_back(lz(lnum("z", 0))); }
                else {
                    p.v.push_back(2); p.v.push_back(lx(lnum("x", 0))); p.v.push_back(ly(lnum("y", 0))); p.v.push_back(lz(lnum("z", 0)));
                    p.v.push_back(lx(lnum("pointsAtX", 0))); p.v.push_back(ly(lnum("pointsAtY", 0))); p.v.push_back(lz(lnum("pointsAtZ", 0)));
                    const float spot = lnum("specularExponent", 1);
                    p.v.push_back(spot > 0 ? spot : 1.0f);  // a spot exponent of zero or less is as if 1
                    p.v.push_back(light->attr("limitingConeAngle") != nullptr ? std::fabs(lnum("limitingConeAngle", 0)) : -1.0f);
                }
            }
        } else if (tag == "feImage") {
            // Filter Effects 1 9.15: a document element (href="#id") rendered like `use`, or a data-URI image; else nothing.
            p.op = VecFilterOp::Image;
            p.linear_rgb = false;  // color-interpolation-filters has no effect on feImage
            const Par par = parse_par(pe.attr("preserveAspectRatio"));
            p.mode = par.none ? 18 : par.ax + 3 * par.ay + (par.slice ? 9 : 0);
            const std::string* href = pe.attr("href");
            if (href == nullptr) href = pe.attr("xlink:href");
            if (href != nullptr && href->size() >= 2 && (*href)[0] == '#') {
                const auto target_it = c.ids.find(href->substr(1));
                const XmlNode* target = target_it == c.ids.end() ? nullptr : target_it->second;
                bool usable = target != nullptr && c.instances < kMaxInstances && c.use_stack.size() < kMaxUseDepth && c.effect_stack.size() < kMaxEffectNesting && svgx::stack_has(svgx::kBuildLevelBytes);
                if (usable) for (const XmlNode* a = &fe; a != nullptr; a = a->parent) if (a == target) usable = false;
                if (usable && std::find(c.use_stack.begin(), c.use_stack.end(), target) != c.use_stack.end()) usable = false;
                if (usable) {
                    ++c.instances;
                    VecMask holder;  // the content goes into the masks table, whose entries are exactly paths and layers
                    M cm = m;
                    if (prim_bbox) cm = mul(cm, M{bw, 0, 0, bh, box.x0, box.y0});
                    std::vector<VecPath>* const saved_out = c.out;
                    std::vector<VecLayer>* const saved_layers = c.layers;
                    const std::int32_t saved_clip = c.clip;
                    std::vector<VecPoint> saved_poly = std::move(c.clip_poly);
                    const bool saved_in_clip = c.in_clip;
                    c.out = &holder.paths; c.layers = &holder.layers; c.in_clip = false; c.clip = -1; c.clip_poly.clear();
                    c.effect_stack.push_back(&fe);
                    c.use_stack.push_back(target);
                    const Style tst = cascade_style(c.sheet, *target, target, pst);
                    if (!tst.display_none) walk_one_element(*target, cm, tst, c, target);
                    c.use_stack.pop_back();
                    c.effect_stack.pop_back();
                    c.out = saved_out; c.layers = saved_layers; c.clip = saved_clip; c.clip_poly = std::move(saved_poly); c.in_clip = saved_in_clip;
                    p.content = static_cast<std::int32_t>(c.doc->masks.size());
                    c.doc->masks.push_back(std::move(holder));
                }
            } else if (href != nullptr && href->compare(0, 5, "data:") == 0) {
                const std::size_t comma = href->find(',');
                if (comma != std::string::npos && href->substr(0, comma).find(";base64") != std::string::npos && c.image_bytes < kMaxImageBytes) {
                    std::vector<std::uint8_t> bytes;
                    if (base64_decode(std::string_view(*href).substr(comma + 1), bytes, kMaxImageBytes - c.image_bytes) && !bytes.empty()) { c.image_bytes += bytes.size(); p.data = std::move(bytes); }
                }
            }
        } else {
            known = false;
        }
        if (!known) {
            continue;  // something that is no filter primitive
        }
        for (const float v : p.v) if (!std::isfinite(v)) { p.op = VecFilterOp::Flood; p.rgba = 0; p.v.clear(); p.inputs.clear(); p.mode = 0; break; }  // an overflowing number
        // the primitive subregion
        const struct { const char* key; std::uint8_t bit; bool horizontal; } edges[4] = {{"x", 1, true}, {"y", 2, false}, {"width", 4, true}, {"height", 8, false}};
        for (int k = 0; k < 4; ++k) {
            const std::string* a = pe.attr(edges[k].key);
            if (a == nullptr) continue;
            const auto v = numbers(*a);
            if (v.empty()) continue;
            const bool pct = a->find('%') != std::string::npos;
            float val;
            if (prim_bbox) val = (pct ? v[0] / 100.0f : v[0]) * (edges[k].horizontal ? bw : bh) + (k == 0 ? box.x0 : k == 1 ? box.y0 : 0.0f);
            else val = pct ? v[0] / 100.0f * (edges[k].horizontal ? c.vw : c.vh) : v[0];  // FE1 9.4: percentages of the nearest viewport, not of the filter region
            if (!std::isfinite(val)) continue;
            (k == 0 ? p.x : k == 1 ? p.y : k == 2 ? p.width : p.height) = val;
            p.set = static_cast<std::uint8_t>(p.set | edges[k].bit);
        }
        if (const std::string* r = pe.attr("result")) names.emplace_back(*r, static_cast<std::int32_t>(out.primitives.size()));
        out.primitives.push_back(std::move(p));
    }
    if (out.primitives.empty()) return EffectResult::NotRendered;
    return EffectResult::Ok;
}

// Resolves clip, mask and filter against the object bounding box of the content drawn into [es.first, ...).
void end_effects(Ctx& c, EffectScope& es, const Style& st, const M& m) {
    if (!es.active) return;
    c.effect_depth -= es.depth;
    std::vector<VecPath>& out = *c.out;
    const std::size_t last = out.size();
    auto abandon = [&] {  // the element is not rendered
        out.resize(es.first);
        if (c.layers != nullptr && c.layers->size() > es.layer_first) c.layers->resize(es.layer_first);
    };
    if (last == es.first) { if (c.layers != nullptr && c.layers->size() > es.layer_first) c.layers->resize(es.layer_first); return; }  // nothing to clip, mask or filter
    if (!std::isfinite(m.a) || !std::isfinite(m.b) || !std::isfinite(m.c) || !std::isfinite(m.d) || !std::isfinite(m.e) || !std::isfinite(m.f)) { abandon(); return; }
    M inv;
    const bool have_inv = invert(m, inv);
    Box box;
    if (have_inv) box = paths_box(out, es.first, last, inv);
    const bool have_box = have_inv && box_valid(box);
    // stroke-box of the basic shape: the fill box grown by half the widest stroke
    float stroke_half = 0;
    if (!es.shape.empty()) {
        const float sc = std::sqrt(std::fabs(m.a * m.d - m.b * m.c));
        for (std::size_t i = es.first; i < last && sc > 0; ++i) if ((out[i].stroke & 255) != 0 || out[i].stroke_gradient >= 0 || out[i].stroke_pattern >= 0) stroke_half = std::max(stroke_half, out[i].stroke_width / sc / 2);
    }
    std::int32_t clip_idx = -1;
    if (es.clip != nullptr) {
        if (build_clip(c, *es.clip, m, box, have_box, clip_idx) != EffectResult::Ok) { abandon(); return; }
    } else if (!es.shape.empty()) {
        if (build_shape_clip(c, es.shape, m, box, have_box, stroke_half, clip_idx) != EffectResult::Ok) { abandon(); return; }
    }
    if (es.layer_count == 0) {
        if (clip_idx >= 0) attach_clip(c, es.first, last, es.layer_first, clip_idx);
        return;
    }
    std::int32_t mask_idx = -1;
    if (es.mask != nullptr && build_mask(c, *es.mask, m, box, have_box, mask_idx) != EffectResult::Ok) { abandon(); return; }
    std::vector<std::int32_t> filter_idx;
    for (std::size_t i = 0; i < es.filters.size(); ++i) {
        VecFilter f;
        if (es.filters[i].kind == FilterItem::Kind::Url) {
            if (build_filter(c, *es.filter_nodes[i], m, box, have_box, f) != EffectResult::Ok) { abandon(); return; }
        } else make_function_filter(es.filters[i], st, f);
        if (f.primitives.empty()) { abandon(); return; }
        // filter functions work in the user space of the element too
        if (es.filters[i].kind != FilterItem::Kind::Url) { f.matrix[0] = m.a; f.matrix[1] = m.b; f.matrix[2] = m.c; f.matrix[3] = m.d; f.matrix[4] = m.e; f.matrix[5] = m.f; }
        filter_idx.push_back(static_cast<std::int32_t>(c.doc->filters.size()));
        c.doc->filters.push_back(std::move(f));
    }
    std::vector<VecLayer>& layers = *c.layers;
    const std::uint32_t count = static_cast<std::uint32_t>(last - es.first);
    for (std::size_t i = 0; i < es.layer_count; ++i) {
        VecLayer& l = layers[es.layer_first + i];
        l.first = static_cast<std::uint32_t>(es.first);
        l.count = count;
        // the first filter of the list is applied first, so it belongs to the innermost layer (the last slot)
        if (!filter_idx.empty()) l.filter = filter_idx[es.layer_count - 1 - i];
    }
    VecLayer& outer = layers[es.layer_first];
    outer.mask = mask_idx;
    outer.opacity = es.opacity;
    if (clip_idx >= 0) outer.clip_paths.push_back(clip_idx);
}

// ---- the tree walk: one loop over an explicit stack of tasks walks a tree of any depth
struct WalkTask {
    // Measured: a transform-box measuring has drawn `n` into `scratch`; the walk of `n` goes on (`cont`).
    enum class Kind : std::uint8_t { Children, Draw, Measured, EndEffects, UsePop, ViewportRestore } kind = Kind::Children;
    enum class Cont : std::uint8_t { Element, Viewport } cont = Cont::Element;
    const XmlNode* n = nullptr;
    const XmlNode* scope = nullptr;
    std::size_t next = 0;          // Children: the next child
    M m;
    Style st;
    // Measured
    std::vector<VecPath>* saved_out = nullptr;
    std::vector<VecLayer>* saved_layers = nullptr;
    std::unique_ptr<std::vector<VecPath>> scratch;
    bool with_stroke = false;
    float use_w = -1, use_h = -1;  // the width and height of the use element that placed a symbol or svg
    EffectScope es;                // EndEffects
    // ViewportRestore
    std::int32_t saved_clip = -1;
    std::vector<VecPoint> saved_poly;
    float saved_vw = 0, saved_vh = 0;
};
using WalkTasks = std::vector<WalkTask>;

// The element's matrix (CSS Transforms 1 section 2): the transform about the origin of the reference box `bx by bw bh`.
M transform_in_box(const M& parent, const Style& st, float bx, float by, float bw, float bh) {
    const bool origin_zero = st.origin_x.v == 0 && st.origin_y.v == 0;
    const M t = parse_transform(st.transform, bw, bh);
    if (origin_zero && bx == 0 && by == 0) return mul(parent, t);
    const float ox = (st.origin_x.pct ? st.origin_x.v / 100.0f * bw : st.origin_x.v) + bx, oy = (st.origin_y.pct ? st.origin_y.v / 100.0f * bh : st.origin_y.v) + by;
    return mul(parent, mul(mul(M{1, 0, 0, 1, ox, oy}, t), M{1, 0, 0, 1, -ox, -oy}));
}

void push_draw(WalkTasks& tasks, const XmlNode& n, const M& m, const Style& st, const XmlNode* scope) {
    WalkTask t;
    t.kind = WalkTask::Kind::Draw;
    t.n = &n; t.m = m; t.st = st; t.scope = scope;
    tasks.push_back(std::move(t));
}

// The wrapping of an element's content in the clip, mask and filter it asks for, once its own matrix `m` is known.
void element_with_matrix(const XmlNode& n, const M& m, const Style& st, Ctx& ctx, const XmlNode* scope, WalkTasks& tasks) {
    EffectScope es;
    if (!can_have_effects(n)) { push_draw(tasks, n, m, st, scope); return; }
    if (!begin_effects(ctx, st, es)) return;
    if (!es.active) { push_draw(tasks, n, m, st, scope); return; }
    Style inner = st;
    if (es.layer_count > 0) inner.opacity = 1;  // the layer applies the opacity to the element as a whole
    WalkTask end;
    end.kind = WalkTask::Kind::EndEffects;
    end.m = m; end.st = st; end.es = std::move(es);
    tasks.push_back(std::move(end));
    push_draw(tasks, n, m, inner, scope);
}

// A nested <svg> or <use>d <symbol>: a viewport with a fitted viewBox, clipped unless overflow is visible.
void begin_viewport(const XmlNode& node, const M& m, const Style& st, Ctx& ctx, const XmlNode* scope, float use_w, float use_h, WalkTasks& tasks) {
    const float x = length_attr(node, "x", 0, ctx.vw), y = length_attr(node, "y", 0, ctx.vh);
    float w = use_w >= 0 ? use_w : length_attr(node, "width", ctx.vw, ctx.vw), h = use_h >= 0 ? use_h : length_attr(node, "height", ctx.vh, ctx.vh);
    if (w < 0) w = ctx.vw;
    if (h < 0) h = ctx.vh;
    if (!(w > 0) || !(h > 0)) return;  // a zero size disables rendering
    float vb[4];
    const int vbk = parse_view_box(node.attr("viewBox"), vb);
    if (vbk == 2) return;
    const Par par = parse_par(node.attr("preserveAspectRatio"));
    // symbol refX and refY (SVG 2 5.4.1) are in the symbol's content coordinates, after viewBox and preserveAspectRatio
    float ox = x, oy = y;
    if (node.name == "symbol") {
        const auto ref = [&](const char* key, float& out) { const std::string* a = node.attr(key); if (a == nullptr) return false; const auto v = numbers(*a); if (v.empty()) return false; out = v[0]; return true; };
        float rx = 0, ry = 0;
        const bool has_x = ref("refX", rx), has_y = ref("refY", ry);
        if (has_x || has_y) {
            const M at = vbk == 1 ? viewbox_transform(vb, x, y, w, h, par) : M{1, 0, 0, 1, x, y};
            const VecPoint pr = apply(at, rx, ry);
            if (has_x) ox = x + (x - pr.x);
            if (has_y) oy = y + (y - pr.y);
        }
    }
    const M inner = vbk == 1 ? mul(m, viewbox_transform(vb, ox, oy, w, h, par)) : mul(m, M{1, 0, 0, 1, ox, oy});
    WalkTask restore;
    restore.kind = WalkTask::Kind::ViewportRestore;
    restore.saved_clip = ctx.clip;
    restore.saved_poly = ctx.clip_poly;
    restore.saved_vw = ctx.vw; restore.saved_vh = ctx.vh;
    if (!st.overflow_visible) {
        std::vector<VecPoint> quad{apply(m, ox, oy), apply(m, ox + w, oy), apply(m, ox + w, oy + h), apply(m, ox, oy + h)};
        if (!ctx.clip_poly.empty()) quad = clip_convex(ctx.clip_poly, quad);
        if (quad.size() < 3) return;
        ctx.clip_poly = quad;
        ctx.clip = static_cast<std::int32_t>(ctx.doc->clips.size());
        ctx.doc->clips.push_back(std::move(quad));
    }
    ctx.vw = vbk == 1 ? vb[2] : w; ctx.vh = vbk == 1 ? vb[3] : h;
    tasks.push_back(std::move(restore));
    WalkTask kids;
    kids.kind = WalkTask::Kind::Children;
    kids.n = &node; kids.m = inner; kids.st = st; kids.scope = scope;
    tasks.push_back(std::move(kids));
}

// What follows once the matrix of `n` is known: the element with its effects (Cont::Element) or a viewport (Cont::Viewport).
void continue_with_matrix(WalkTask::Cont cont, const XmlNode& n, const M& m, const Style& st, Ctx& ctx, const XmlNode* scope, float use_w, float use_h, WalkTasks& tasks) {
    if (cont == WalkTask::Cont::Element) element_with_matrix(n, m, st, ctx, scope, tasks);
    else begin_viewport(n, m, st, ctx, scope, use_w, use_h, tasks);
}

// The matrix of `n`; transform-box fill-box or stroke-box first draws the geometry into a scratch list.
void start_transform(WalkTask::Cont cont, const XmlNode& n, const M& parent, const Style& st, Ctx& ctx, const XmlNode* scope, float use_w, float use_h, WalkTasks& tasks) {
    if (st.transform.empty()) { continue_with_matrix(cont, n, parent, st, ctx, scope, use_w, use_h, tasks); return; }
    if (st.tbox == Style::TBox::View) { continue_with_matrix(cont, n, transform_in_box(parent, st, 0, 0, ctx.vw, ctx.vh), st, ctx, scope, use_w, use_h, tasks); return; }
    if (ctx.measure_steps >= kMaxMeasureSteps) { continue_with_matrix(cont, n, transform_in_box(parent, st, 0, 0, 0, 0), st, ctx, scope, use_w, use_h, tasks); return; }
    WalkTask done;
    done.kind = WalkTask::Kind::Measured;
    done.cont = cont;
    done.n = &n; done.m = parent; done.st = st; done.scope = scope; done.use_w = use_w; done.use_h = use_h;
    done.with_stroke = st.tbox == Style::TBox::Stroke;
    done.saved_out = ctx.out; done.saved_layers = ctx.layers;
    done.scratch = std::make_unique<std::vector<VecPath>>();
    ctx.out = done.scratch.get(); ctx.layers = nullptr; ++ctx.measuring;
    tasks.push_back(std::move(done));
    Style inner = st;
    inner.transform.clear();
    push_draw(tasks, n, M{}, inner, scope);
}

// SVG 2 struct 5.5: the instance follows the use element's transform and translate(x, y); cycles are not rendered.
void begin_use(const XmlNode& n, const M& m, const Style& st, Ctx& ctx, WalkTasks& tasks) {
    const std::string* h = n.attr("href");
    if (h == nullptr) h = n.attr("xlink:href");
    if (h == nullptr || h->size() < 2 || (*h)[0] != '#') return;
    const auto it = ctx.ids.find(h->substr(1));
    if (it == ctx.ids.end()) return;
    const XmlNode* target = it->second;
    for (const XmlNode* a = &n; a != nullptr; a = a->parent) if (a == target) return;
    if (std::find(ctx.use_stack.begin(), ctx.use_stack.end(), target) != ctx.use_stack.end()) return;
    if (ctx.use_stack.size() >= kMaxUseDepth || ctx.instances >= kMaxInstances) return;
    const M mu = mul(m, M{1, 0, 0, 1, length_attr(n, "x", 0, ctx.vw), length_attr(n, "y", 0, ctx.vh)});
    ++ctx.instances;
    ctx.use_stack.push_back(target);
    WalkTask pop;
    pop.kind = WalkTask::Kind::UsePop;
    tasks.push_back(std::move(pop));
    const Style tst = cascade_style(ctx.sheet, *target, target, st);
    if (tst.display_none) return;
    if (target->name == "symbol" || target->name == "svg") {
        auto size = [&](const char* key, float reference) { const std::string* a = n.attr(key); if (a == nullptr) return -1.0f; const auto v = numbers(*a); if (v.empty() || v[0] < 0) return -1.0f; return a->find('%') != std::string::npos ? v[0] / 100.0f * reference : v[0]; };
        const float uw = size("width", ctx.vw), uh = size("height", ctx.vh);
        start_transform(WalkTask::Cont::Viewport, *target, mu, tst, ctx, target, uw, uh, tasks);
    } else start_transform(WalkTask::Cont::Element, *target, mu, tst, ctx, target, -1, -1, tasks);
}

void run_walk(Ctx& ctx, WalkTasks& tasks) {
    while (!tasks.empty()) {
        if (tasks.back().kind == WalkTask::Kind::Children) {
            WalkTask& top = tasks.back();
            if (top.next >= top.n->children.size()) { tasks.pop_back(); continue; }
            const XmlNode& ch = top.n->children[top.next++];
            const Style cs = cascade_style(ctx.sheet, ch, top.scope, top.st);
            if (cs.display_none) continue;
            const M parent = top.m;
            const XmlNode* scope = top.scope;
            start_transform(WalkTask::Cont::Element, ch, parent, cs, ctx, scope, -1, -1, tasks);  // pushes: `top` is not used after this
            continue;
        }
        WalkTask t = std::move(tasks.back());
        tasks.pop_back();
        switch (t.kind) {
            case WalkTask::Kind::Children: break;
            case WalkTask::Kind::Draw: {
                switch (draw_geometry(*t.n, t.m, t.st, ctx)) {
                    case DrawNext::Done: break;
                    case DrawNext::Children: {
                        WalkTask kids;
                        kids.kind = WalkTask::Kind::Children;
                        kids.n = t.n; kids.m = t.m; kids.st = std::move(t.st); kids.scope = t.scope;
                        tasks.push_back(std::move(kids));
                        break;
                    }
                    case DrawNext::Use: begin_use(*t.n, t.m, t.st, ctx, tasks); break;
                    case DrawNext::Viewport: begin_viewport(*t.n, t.m, t.st, ctx, t.scope, -1, -1, tasks); break;
                }
                break;
            }
            case WalkTask::Kind::Measured: {
                --ctx.measuring;
                ctx.out = t.saved_out; ctx.layers = t.saved_layers;
                const std::vector<VecPath>& scratch = *t.scratch;
                ctx.measure_steps += scratch.size() + 1;
                Box b = paths_box(scratch, 0, scratch.size(), M{});
                float bx = 0, by = 0, bw = 0, bh = 0;  // no geometry, or too many measurements: the box of nothing
                if (box_valid(b)) {
                    if (t.with_stroke) {
                        float half = 0;
                        for (const VecPath& p : scratch) if ((p.stroke & 255) != 0) half = std::max(half, p.stroke_width / 2);
                        b.x0 -= half; b.y0 -= half; b.x1 += half; b.y1 += half;
                    }
                    bx = b.x0; by = b.y0; bw = b.x1 - b.x0; bh = b.y1 - b.y0;
                }
                continue_with_matrix(t.cont, *t.n, transform_in_box(t.m, t.st, bx, by, bw, bh), t.st, ctx, t.scope, t.use_w, t.use_h, tasks);
                break;
            }
            case WalkTask::Kind::EndEffects: end_effects(ctx, t.es, t.st, t.m); break;
            case WalkTask::Kind::UsePop: ctx.use_stack.pop_back(); break;
            case WalkTask::Kind::ViewportRestore: ctx.clip = t.saved_clip; ctx.clip_poly = std::move(t.saved_poly); ctx.vw = t.saved_vw; ctx.vh = t.saved_vh; break;
        }
    }
}

void walk_children(const XmlNode& parent, const M& m, const Style& st, Ctx& ctx, const XmlNode* scope) {
    WalkTasks tasks;
    WalkTask t;
    t.kind = WalkTask::Kind::Children;
    t.n = &parent; t.m = m; t.st = st; t.scope = scope;
    tasks.push_back(std::move(t));
    run_walk(ctx, tasks);
}

void walk_one_element(const XmlNode& n, const M& parent, const Style& st, Ctx& ctx, const XmlNode* scope) {
    WalkTasks tasks;
    start_transform(WalkTask::Cont::Element, n, parent, st, ctx, scope, -1, -1, tasks);
    run_walk(ctx, tasks);
}

}  // namespace

static bool parse_svg_body(std::string_view text, VectorDocument& out, std::string& error) {
    XmlNode root;
    if (!parse_xml(text, root, error)) { if (error.empty()) error = "svg: not XML"; return false; }
    if (root.name != "svg") { error = "svg: root is not <svg>"; return false; }
    svgx::link_parents(root);
    out = VectorDocument{};
    float vx = 0, vy = 0, vw = 0, vh = 0;
    if (const std::string* vb = root.attr("viewBox")) { const auto v = numbers(*vb); if (v.size() == 4) { vx = v[0]; vy = v[1]; vw = v[2]; vh = v[3]; } }
    if (vw <= 0 || vh <= 0) {
        const auto ws = root.attr("width") != nullptr ? numbers(*root.attr("width")) : std::vector<float>{};
        const auto hs = root.attr("height") != nullptr ? numbers(*root.attr("height")) : std::vector<float>{};
        vw = ws.empty() ? 100 : ws[0];
        vh = hs.empty() ? 100 : hs[0];
    }
    out.width = vw; out.height = vh;
    M m{1, 0, 0, 1, -vx, -vy};
    Ctx ctx;
    ctx.doc = &out; ctx.out = &out.paths; ctx.vw = vw; ctx.vh = vh;
    ctx.media.width = vw; ctx.media.height = vh;
    ctx.media.declaration_supported = &declaration_is_supported;
    ctx.layers = &out.layers;
    collect_ids(root, ctx);
    collect_styles(root, ctx);
    // the root element carries presentation too (fill="none" stroke="currentColor" on the <svg> is how icon sets work)
    const Style root_style = cascade_style(ctx.sheet, root, nullptr, Style());
    if (root_style.display_none) return true;
    // clip-path, mask and filter on the root element apply to the whole drawing
    EffectScope es;
    if (!begin_effects(ctx, root_style, es)) return true;
    Style inner = root_style;
    if (es.layer_count > 0) inner.opacity = 1;
    walk_children(root, m, inner, ctx, nullptr);
    end_effects(ctx, es, root_style, m);
    return true;
}

bool parse_svg(std::string_view text, VectorDocument& out, std::string& error) {
    bool ok = false;
    svgx::on_full_stack([&] { ok = parse_svg_body(text, out, error); });
    return ok;
}

namespace {

using core::json::Value;

Value matrix_value(const float* m) {
    core::json::Array a;
    for (int i = 0; i < 6; ++i) a.emplace_back(static_cast<double>(m[i]));
    return Value(std::move(a));
}

Value path_value(const VecPath& p) {
    core::json::Object o;
    o.emplace_back("fill", Value(static_cast<std::int64_t>(p.fill)));
    o.emplace_back("stroke", Value(static_cast<std::int64_t>(p.stroke)));
    o.emplace_back("stroke_width", Value(static_cast<double>(p.stroke_width)));
    o.emplace_back("even_odd", Value(p.even_odd));
    o.emplace_back("opacity", Value(static_cast<double>(p.opacity)));
    o.emplace_back("fill_gradient", Value(static_cast<std::int64_t>(p.fill_gradient)));
    o.emplace_back("stroke_gradient", Value(static_cast<std::int64_t>(p.stroke_gradient)));
    o.emplace_back("fill_gradient_opacity", Value(static_cast<double>(p.fill_gradient_opacity)));
    o.emplace_back("stroke_gradient_opacity", Value(static_cast<double>(p.stroke_gradient_opacity)));
    o.emplace_back("fill_pattern", Value(static_cast<std::int64_t>(p.fill_pattern)));
    o.emplace_back("stroke_pattern", Value(static_cast<std::int64_t>(p.stroke_pattern)));
    o.emplace_back("clip", Value(static_cast<std::int64_t>(p.clip)));
    o.emplace_back("cap", Value(static_cast<std::int64_t>(p.cap)));
    o.emplace_back("join", Value(static_cast<std::int64_t>(p.join)));
    o.emplace_back("miter_limit", Value(static_cast<double>(p.miter_limit)));
    {
        core::json::Array dashes;
        for (const float d : p.dashes) dashes.emplace_back(static_cast<double>(d));
        o.emplace_back("dashes", Value(std::move(dashes)));
    }
    o.emplace_back("dash_offset", Value(static_cast<double>(p.dash_offset)));
    {
        core::json::Array cps;
        for (const std::int32_t k : p.clip_paths) cps.emplace_back(static_cast<std::int64_t>(k));
        o.emplace_back("clip_paths", Value(std::move(cps)));
    }
    core::json::Array cs;
    for (const VecContour& contour : p.contours) {
        core::json::Object c;
        c.emplace_back("closed", Value(contour.closed));
        core::json::Array start;
        start.emplace_back(static_cast<double>(contour.start.x)); start.emplace_back(static_cast<double>(contour.start.y));
        c.emplace_back("start", Value(std::move(start)));
        // one letter per segment (L line, Q quadratic, C cubic) and the points they consume: 1, 2 and 3 pairs
        std::string kinds;
        core::json::Array pts;
        auto add = [&](VecPoint v) { pts.emplace_back(static_cast<double>(v.x)); pts.emplace_back(static_cast<double>(v.y)); };
        for (const VecSegment& seg : contour.segments) {
            if (seg.kind == VecSegKind::Line) { kinds += 'L'; add(seg.end); }
            else if (seg.kind == VecSegKind::Quad) { kinds += 'Q'; add(seg.c1); add(seg.end); }
            else { kinds += 'C'; add(seg.c1); add(seg.c2); add(seg.end); }
        }
        c.emplace_back("kinds", Value(std::move(kinds)));
        c.emplace_back("points", Value(std::move(pts)));
        cs.emplace_back(std::move(c));
    }
    o.emplace_back("contours", Value(std::move(cs)));
    return Value(std::move(o));
}

Value int_list(const std::vector<std::int32_t>& v) {
    core::json::Array a;
    for (const std::int32_t k : v) a.emplace_back(static_cast<std::int64_t>(k));
    return Value(std::move(a));
}
Value float_list(const std::vector<float>& v) {
    core::json::Array a;
    for (const float k : v) a.emplace_back(static_cast<double>(k));
    return Value(std::move(a));
}
Value layer_value(const VecLayer& l) {
    core::json::Object o;
    o.emplace_back("first", Value(static_cast<std::int64_t>(l.first)));
    o.emplace_back("count", Value(static_cast<std::int64_t>(l.count)));
    o.emplace_back("filter", Value(static_cast<std::int64_t>(l.filter)));
    o.emplace_back("mask", Value(static_cast<std::int64_t>(l.mask)));
    o.emplace_back("clip_paths", int_list(l.clip_paths));
    o.emplace_back("opacity", Value(static_cast<double>(l.opacity)));
    return Value(std::move(o));
}
Value filter_value(const VecFilter& f) {
    core::json::Object o;
    o.emplace_back("matrix", matrix_value(f.matrix));
    o.emplace_back("x", Value(static_cast<double>(f.x)));
    o.emplace_back("y", Value(static_cast<double>(f.y)));
    o.emplace_back("width", Value(static_cast<double>(f.width)));
    o.emplace_back("height", Value(static_cast<double>(f.height)));
    core::json::Array prims;
    for (const VecFilterPrimitive& p : f.primitives) {
        core::json::Object q;
        q.emplace_back("op", Value(static_cast<std::int64_t>(p.op)));
        q.emplace_back("inputs", int_list(p.inputs));
        q.emplace_back("x", Value(static_cast<double>(p.x)));
        q.emplace_back("y", Value(static_cast<double>(p.y)));
        q.emplace_back("width", Value(static_cast<double>(p.width)));
        q.emplace_back("height", Value(static_cast<double>(p.height)));
        q.emplace_back("set", Value(static_cast<std::int64_t>(p.set)));
        q.emplace_back("linear_rgb", Value(p.linear_rgb));
        q.emplace_back("mode", Value(static_cast<std::int64_t>(p.mode)));
        q.emplace_back("rgba", Value(static_cast<std::int64_t>(p.rgba)));
        q.emplace_back("v", float_list(p.v));
        q.emplace_back("content", Value(static_cast<std::int64_t>(p.content)));
        q.emplace_back("data", Value(base64_encode(p.data)));
        prims.emplace_back(Value(std::move(q)));
    }
    o.emplace_back("primitives", Value(std::move(prims)));
    return Value(std::move(o));
}

}  // namespace

std::vector<std::uint8_t> serialize_vector(const VectorDocument& doc) {
    core::json::Object root;
    root.emplace_back("width", Value(static_cast<double>(doc.width)));
    root.emplace_back("height", Value(static_cast<double>(doc.height)));
    core::json::Array gradients;
    for (const VecGradient& g : doc.gradients) {
        core::json::Object o;
        o.emplace_back("radial", Value(g.radial));
        o.emplace_back("x1", Value(static_cast<double>(g.x1)));
        o.emplace_back("y1", Value(static_cast<double>(g.y1)));
        o.emplace_back("x2", Value(static_cast<double>(g.x2)));
        o.emplace_back("y2", Value(static_cast<double>(g.y2)));
        o.emplace_back("cx", Value(static_cast<double>(g.cx)));
        o.emplace_back("cy", Value(static_cast<double>(g.cy)));
        o.emplace_back("r", Value(static_cast<double>(g.r)));
        o.emplace_back("fx", Value(static_cast<double>(g.fx)));
        o.emplace_back("fy", Value(static_cast<double>(g.fy)));
        o.emplace_back("fr", Value(static_cast<double>(g.fr)));
        o.emplace_back("matrix", matrix_value(g.matrix));
        o.emplace_back("spread", Value(static_cast<std::int64_t>(g.spread)));
        core::json::Array stops;
        for (const VecStop& s : g.stops) {
            core::json::Object so;
            so.emplace_back("offset", Value(static_cast<double>(s.offset)));
            so.emplace_back("rgba", Value(static_cast<std::int64_t>(s.rgba)));
            stops.emplace_back(std::move(so));
        }
        o.emplace_back("stops", Value(std::move(stops)));
        gradients.emplace_back(std::move(o));
    }
    root.emplace_back("gradients", Value(std::move(gradients)));
    core::json::Array clips;
    for (const std::vector<VecPoint>& poly : doc.clips) {
        core::json::Array pts;
        for (const VecPoint& v : poly) { pts.emplace_back(static_cast<double>(v.x)); pts.emplace_back(static_cast<double>(v.y)); }
        clips.emplace_back(std::move(pts));
    }
    root.emplace_back("clips", Value(std::move(clips)));
    core::json::Array patterns;
    for (const VecPattern& pat : doc.patterns) {
        core::json::Object o;
        o.emplace_back("width", Value(static_cast<double>(pat.width)));
        o.emplace_back("height", Value(static_cast<double>(pat.height)));
        o.emplace_back("matrix", matrix_value(pat.matrix));
        core::json::Array ps;
        for (const VecPath& p : pat.paths) ps.emplace_back(path_value(p));
        o.emplace_back("paths", Value(std::move(ps)));
        patterns.emplace_back(std::move(o));
    }
    root.emplace_back("patterns", Value(std::move(patterns)));
    core::json::Array clip_paths;
    for (const VecClipPath& cp : doc.clip_paths) {
        core::json::Object o;
        core::json::Array shapes;
        for (const VecPath& sh : cp.shapes) shapes.emplace_back(path_value(sh));
        o.emplace_back("shapes", Value(std::move(shapes)));
        o.emplace_back("clip_paths", int_list(cp.clip_paths));
        clip_paths.emplace_back(Value(std::move(o)));
    }
    root.emplace_back("clip_paths", Value(std::move(clip_paths)));
    core::json::Array filters;
    for (const VecFilter& f : doc.filters) filters.emplace_back(filter_value(f));
    root.emplace_back("filters", Value(std::move(filters)));
    core::json::Array masks;
    for (const VecMask& mk : doc.masks) {
        core::json::Object o;
        o.emplace_back("alpha", Value(mk.alpha));
        o.emplace_back("linear_rgb", Value(mk.linear_rgb));
        core::json::Array ps, ls;
        for (const VecPath& pp : mk.paths) ps.emplace_back(path_value(pp));
        for (const VecLayer& l : mk.layers) ls.emplace_back(layer_value(l));
        o.emplace_back("paths", Value(std::move(ps)));
        o.emplace_back("layers", Value(std::move(ls)));
        masks.emplace_back(Value(std::move(o)));
    }
    root.emplace_back("masks", Value(std::move(masks)));
    core::json::Array paths;
    for (const VecPath& p : doc.paths) paths.emplace_back(path_value(p));
    root.emplace_back("paths", Value(std::move(paths)));
    core::json::Array layers;
    for (const VecLayer& l : doc.layers) layers.emplace_back(layer_value(l));
    root.emplace_back("layers", Value(std::move(layers)));
    const std::string text = "JAGEVEC5" + core::json::write(Value(std::move(root)));
    return std::vector<std::uint8_t>(text.begin(), text.end());
}

namespace {
// Typed member access for the intermediate reader: a missing key or a value of the wrong type is a malformed blob.
using JsonType = core::json::Type;
const core::json::Value* member(const core::json::Value& v, const char* key, JsonType type) {
    if (v.type() != JsonType::Object) return nullptr;
    const core::json::Value* f = v.find(key);
    if (f == nullptr) return nullptr;
    if (type == JsonType::Double ? !f->is_number() : f->type() != type) return nullptr;
    return f;
}
// A number a float holds; the writer writes finite floats only, so a wider one is refused.
bool float_number(const core::json::Value& e) { return e.is_number() && std::fabs(e.as_double()) <= static_cast<double>(std::numeric_limits<float>::max()); }
bool to_float(const core::json::Value& e, float& out) { if (!float_number(e)) return false; out = static_cast<float>(e.as_double()); return true; }
bool read_float(const core::json::Value& v, const char* key, float& out) { const core::json::Value* f = member(v, key, JsonType::Double); return f != nullptr && to_float(*f, out); }
bool read_uint(const core::json::Value& v, const char* key, std::uint32_t& out) { const core::json::Value* f = member(v, key, JsonType::Int); if (f == nullptr || f->as_int() < 0 || f->as_int() > 0xFFFFFFFFll) return false; out = static_cast<std::uint32_t>(f->as_int()); return true; }
bool read_bool(const core::json::Value& v, const char* key, bool& out) { const core::json::Value* f = member(v, key, JsonType::Bool); if (f == nullptr) return false; out = f->as_bool(); return true; }
bool read_matrix(const core::json::Value& v, float* out) {
    const core::json::Value* m = member(v, "matrix", JsonType::Array);
    if (m == nullptr || m->as_array().size() != 6) return false;
    for (std::size_t i = 0; i < 6; ++i) if (!to_float(m->as_array()[i], out[i])) return false;
    return true;
}
// An index into a table of `limit` entries, or -1 for none.
bool read_index(const core::json::Value& v, const char* key, std::size_t limit, std::int32_t& out) {
    const core::json::Value* f = member(v, key, JsonType::Int);
    if (f == nullptr || f->as_int() < -1 || f->as_int() >= static_cast<std::int64_t>(limit)) return false;
    out = static_cast<std::int32_t>(f->as_int());
    return true;
}

// The sizes of the tables a path may index.
struct ReadLimits { std::size_t gradients = 0, patterns = 0, clips = 0, clip_paths = 0; };

// an array of numbers
bool read_floats(const core::json::Value& v, const char* key, std::vector<float>& out, std::size_t max) {
    const core::json::Value* a = member(v, key, JsonType::Array);
    if (a == nullptr || a->as_array().size() > max) return false;
    out.clear();
    for (const core::json::Value& e : a->as_array()) { float f = 0; if (!to_float(e, f)) return false; out.push_back(f); }
    return true;
}
// an array of integers in [lo, hi)
bool read_ints(const core::json::Value& v, const char* key, std::vector<std::int32_t>& out, std::int64_t lo, std::int64_t hi, std::size_t max) {
    const core::json::Value* a = member(v, key, JsonType::Array);
    if (a == nullptr || a->as_array().size() > max) return false;
    out.clear();
    for (const core::json::Value& e : a->as_array()) { if (e.type() != JsonType::Int || e.as_int() < lo || e.as_int() >= hi) return false; out.push_back(static_cast<std::int32_t>(e.as_int())); }
    return true;
}

bool read_path(const core::json::Value& pv, const ReadLimits& lim, VecPath& p) {
    const std::size_t gradients = lim.gradients, patterns = lim.patterns, clips = lim.clips;
    if (!read_uint(pv, "fill", p.fill) || !read_uint(pv, "stroke", p.stroke) || !read_float(pv, "stroke_width", p.stroke_width) || !read_bool(pv, "even_odd", p.even_odd) || !read_float(pv, "opacity", p.opacity)) return false;
    if (!read_index(pv, "fill_gradient", gradients, p.fill_gradient) || !read_index(pv, "stroke_gradient", gradients, p.stroke_gradient)) return false;
    if (!read_float(pv, "fill_gradient_opacity", p.fill_gradient_opacity) || !read_float(pv, "stroke_gradient_opacity", p.stroke_gradient_opacity)) return false;
    if (!read_index(pv, "fill_pattern", patterns, p.fill_pattern) || !read_index(pv, "stroke_pattern", patterns, p.stroke_pattern) || !read_index(pv, "clip", clips, p.clip)) return false;
    std::uint32_t cap = 0, join = 0;
    if (!read_uint(pv, "cap", cap) || cap > 2 || !read_uint(pv, "join", join) || join > 4) return false;
    p.cap = static_cast<VecCap>(cap); p.join = static_cast<VecJoin>(join);
    if (!read_float(pv, "miter_limit", p.miter_limit) || !(p.miter_limit >= 0) || !std::isfinite(p.miter_limit) || !read_float(pv, "dash_offset", p.dash_offset) || !std::isfinite(p.dash_offset)) return false;
    if (!read_floats(pv, "dashes", p.dashes, 256) || p.dashes.size() % 2 != 0) return false;
    for (const float d : p.dashes) if (!(d >= 0)) return false;
    if (!read_ints(pv, "clip_paths", p.clip_paths, 0, static_cast<std::int64_t>(lim.clip_paths), 64)) return false;
    if (!std::isfinite(p.stroke_width) || !std::isfinite(p.opacity)) return false;
    const core::json::Value* cs = member(pv, "contours", JsonType::Array);
    if (cs == nullptr) return false;
    for (const core::json::Value& cv : cs->as_array()) {
        const core::json::Value* pts = member(cv, "points", JsonType::Array);
        bool closed = false;
        if (pts == nullptr || !read_bool(cv, "closed", closed)) return false;
        const auto& arr = pts->as_array();
        for (const core::json::Value& v : arr) if (!float_number(v)) return false;
        auto point = [&](std::size_t at) { return VecPoint{static_cast<float>(arr[at].as_double()), static_cast<float>(arr[at + 1].as_double())}; };
        VecContour contour;
        contour.closed = closed;
        const core::json::Value* start = member(cv, "start", JsonType::Array);
        const core::json::Value* kinds = member(cv, "kinds", JsonType::String);
        if (start == nullptr || kinds == nullptr || start->as_array().size() != 2 || !float_number(start->as_array()[0]) || !float_number(start->as_array()[1])) return false;
        contour.start = VecPoint{static_cast<float>(start->as_array()[0].as_double()), static_cast<float>(start->as_array()[1].as_double())};
        std::size_t at = 0;
        for (const char k : kinds->as_string()) {
            const std::size_t need = k == 'L' ? 2 : k == 'Q' ? 4 : k == 'C' ? 6 : 0;
            if (need == 0 || at + need > arr.size()) return false;
            if (k == 'L') contour.segments.push_back(make_line(point(at)));
            else if (k == 'Q') contour.segments.push_back(make_quad(point(at), point(at + 2)));
            else contour.segments.push_back(make_cubic(point(at), point(at + 2), point(at + 4)));
            at += need;
        }
        if (at != arr.size()) return false;
        p.contours.push_back(std::move(contour));
    }
    return true;
}
}  // namespace

namespace {
// A layer table (CSS Masking 1 section 2 as the intermediate stores it): ranges of the painter-order list that nest properly.
bool read_layers(const core::json::Value& arr, std::size_t path_count, std::size_t filters, std::size_t masks, std::size_t clip_paths, std::vector<VecLayer>& out) {
    if (arr.type() != JsonType::Array) return false;
    std::vector<std::uint64_t> open_ends;  // the ends of the layers that contain the next one
    std::uint64_t prev_first = 0;
    for (const core::json::Value& lv : arr.as_array()) {
        VecLayer l;
        std::uint32_t first = 0, count = 0;
        if (!read_uint(lv, "first", first) || !read_uint(lv, "count", count) || !read_float(lv, "opacity", l.opacity) || !(l.opacity >= 0 && l.opacity <= 1)) return false;
        std::vector<std::int32_t> one;
        const core::json::Value* f = member(lv, "filter", JsonType::Int);
        const core::json::Value* m = member(lv, "mask", JsonType::Int);
        if (f == nullptr || m == nullptr || f->as_int() < -1 || f->as_int() >= static_cast<std::int64_t>(filters) || m->as_int() < -1 || m->as_int() >= static_cast<std::int64_t>(masks)) return false;
        l.filter = static_cast<std::int32_t>(f->as_int());
        l.mask = static_cast<std::int32_t>(m->as_int());
        if (!read_ints(lv, "clip_paths", l.clip_paths, 0, static_cast<std::int64_t>(clip_paths), 64)) return false;
        if (count == 0 || static_cast<std::uint64_t>(first) + count > path_count || first < prev_first) return false;
        while (!open_ends.empty() && open_ends.back() <= first) open_ends.pop_back();
        const std::uint64_t end = static_cast<std::uint64_t>(first) + count;
        if (!open_ends.empty() && end > open_ends.back()) return false;  // it starts inside a layer and ends outside it
        open_ends.push_back(end);
        if (open_ends.size() > 64) return false;  // layers nested deeper than the reader ever produces (each level holds a layer buffer)
        prev_first = first;
        l.first = first; l.count = count;
        out.push_back(std::move(l));
    }
    return true;
}

// The integer a float parameter names when it truncates into [lo, hi]; tested before the cast, which overflows outside int.
bool int_param(float v, int lo, int hi, int& out) {
    if (!(v > static_cast<float>(lo) - 1.0f && v < static_cast<float>(hi) + 1.0f)) return false;
    out = static_cast<int>(v);
    return out >= lo && out <= hi;
}

// Whether a filter primitive has the inputs and parameters its operation reads (the rasteriser trusts nothing else).
bool valid_primitive(const VecFilterPrimitive& p, std::size_t index) {
    for (const std::int32_t in : p.inputs) if (in < -3 || in >= static_cast<std::int32_t>(index)) return false;
    if (p.inputs.size() > 64) return false;
    const std::size_t n = p.inputs.size();
    const std::size_t vs = p.v.size();
    for (const float v : p.v) if (!std::isfinite(v)) return false;
    if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.width) || !std::isfinite(p.height) || p.set > 15) return false;
    switch (p.op) {
        case VecFilterOp::Blur: return n == 1 && vs == 2 && p.mode >= 0 && p.mode <= 2;
        case VecFilterOp::Offset: return n == 1 && vs == 2;
        case VecFilterOp::Flood: return n == 0;
        case VecFilterOp::Composite: return n == 2 && vs == 4 && p.mode >= 0 && p.mode <= 6;
        case VecFilterOp::Merge: return n >= 1;
        case VecFilterOp::ColorMatrix: return n == 1 && p.mode >= 0 && p.mode <= 3 && vs == (p.mode == 0 ? 20u : p.mode == 3 ? 0u : 1u);
        case VecFilterOp::Blend: return n == 2 && vs == 0 && p.mode >= 0 && p.mode <= 15;
        case VecFilterOp::DropShadow: return n == 1 && vs == 4;
        case VecFilterOp::ComponentTransfer: {
            if (n != 1) return false;
            std::size_t at = 0;
            for (int c = 0; c < 4; ++c) {
                if (at + 2 > vs) return false;
                int type = 0, cnt = 0;
                if (!int_param(p.v[at], 0, 4, type) || !int_param(p.v[at + 1], 0, 256, cnt)) return false;
                const std::size_t params = type == 1 || type == 2 ? static_cast<std::size_t>(cnt) : type == 3 ? 2u : type == 4 ? 3u : 0u;
                if ((type == 3 && cnt != 2) || (type == 4 && cnt != 3) || (type == 0 && cnt != 0)) return false;
                at += 2 + params;
                if (at > vs) return false;
            }
            return at == vs;
        }
        case VecFilterOp::Morphology: return n == 1 && vs == 2 && (p.mode == 0 || p.mode == 1);
        case VecFilterOp::Tile: return n == 1;
        case VecFilterOp::ConvolveMatrix: {
            if (n != 1 || vs < 7 || p.mode < 0 || p.mode > 2) return false;
            int ox = 0, oy = 0, tx = 0, ty = 0;
            if (!int_param(p.v[0], 1, 32, ox) || !int_param(p.v[1], 1, 32, oy) || vs != 7 + static_cast<std::size_t>(ox) * static_cast<std::size_t>(oy)) return false;
            return int_param(p.v[4], 0, ox - 1, tx) && int_param(p.v[5], 0, oy - 1, ty);
        }
        case VecFilterOp::DisplacementMap: return n == 2 && vs == 1 && p.mode >= 0 && p.mode < 16;
        case VecFilterOp::Turbulence: return n == 0 && vs == 4 && p.mode >= 0 && p.mode <= 3;
        case VecFilterOp::DiffuseLighting: case VecFilterOp::SpecularLighting: {
            if (n != 1 || vs < 6) return false;
            int type = 0;
            if (!int_param(p.v[5], 0, 2, type) || vs != 6 + kVecLightValues[type]) return false;
            return p.v[1] >= 0 && p.v[2] >= 1 && p.v[2] <= 128 && p.v[3] >= 0 && p.v[4] >= 0;
        }
        case VecFilterOp::Image: return n == 0 && vs == 0 && (p.mode >= 0 && p.mode <= 18) && p.content >= -1 && (p.content < 0 || p.data.empty()) && p.data.size() <= kMaxImageBytes;
    }
    return false;
}

bool read_filter(const core::json::Value& fv, VecFilter& f) {
    const core::json::Value* m = member(fv, "matrix", JsonType::Array);
    if (m == nullptr || !read_matrix(fv, f.matrix)) return false;
    if (!read_float(fv, "x", f.x) || !read_float(fv, "y", f.y) || !read_float(fv, "width", f.width) || !read_float(fv, "height", f.height)) return false;
    for (int i = 0; i < 6; ++i) if (!std::isfinite(f.matrix[i])) return false;
    if (!std::isfinite(f.x) || !std::isfinite(f.y) || !std::isfinite(f.width) || !std::isfinite(f.height)) return false;
    const core::json::Value* prims = member(fv, "primitives", JsonType::Array);
    if (prims == nullptr || prims->as_array().empty() || prims->as_array().size() > svgx::kMaxFilterPrimitives) return false;
    for (const core::json::Value& pv : prims->as_array()) {
        VecFilterPrimitive p;
        std::uint32_t op = 0, set = 0, rgba = 0;
        const core::json::Value* mode = member(pv, "mode", JsonType::Int);
        if (!read_uint(pv, "op", op) || op > static_cast<std::uint32_t>(VecFilterOp::Image) || !read_uint(pv, "set", set) || !read_uint(pv, "rgba", rgba) || mode == nullptr || mode->as_int() < -1000000 || mode->as_int() > 1000000) return false;
        p.op = static_cast<VecFilterOp>(op); p.set = static_cast<std::uint8_t>(std::min(set, 255u)); p.rgba = rgba; p.mode = static_cast<std::int32_t>(mode->as_int());
        if (!read_float(pv, "x", p.x) || !read_float(pv, "y", p.y) || !read_float(pv, "width", p.width) || !read_float(pv, "height", p.height) || !read_bool(pv, "linear_rgb", p.linear_rgb)) return false;
        if (!read_ints(pv, "inputs", p.inputs, -3, 1 << 20, 64) || !read_floats(pv, "v", p.v, 4096)) return false;
        const core::json::Value* content = member(pv, "content", JsonType::Int);
        const core::json::Value* data = member(pv, "data", JsonType::String);
        if (content == nullptr || data == nullptr || content->as_int() < -1 || content->as_int() > (1 << 20)) return false;
        p.content = static_cast<std::int32_t>(content->as_int());
        if (!base64_decode(data->as_string(), p.data, kMaxImageBytes)) return false;
        if (!valid_primitive(p, f.primitives.size())) return false;
        f.primitives.push_back(std::move(p));
    }
    return true;
}
}  // namespace

// Counting brackets outside strings keeps a hostile blob from reaching the JSON parser's own limit of 256 levels.
namespace {
constexpr int kMaxBlobNesting = 24;
bool blob_nesting_within(std::string_view s, int limit) {
    int depth = 0;
    bool in_string = false;
    for (std::size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (in_string) { if (c == '\\') ++i; else if (c == '"') in_string = false; continue; }
        if (c == '"') in_string = true;
        else if (c == '[' || c == '{') { if (++depth > limit) return false; }
        else if (c == ']' || c == '}') --depth;
    }
    return true;
}
}  // namespace

static bool deserialize_vector_body(std::span<const std::uint8_t> b, VectorDocument& out) {
    // A blob with a missing or mistyped key or an index outside its table is rejected, never dereferenced.
    if (b.size() < 8 || std::memcmp(b.data(), "JAGEVEC5", 8) != 0) return false;
    core::json::Value root;
    core::json::ParseError err;
    const std::string_view json(reinterpret_cast<const char*>(b.data() + 8), b.size() - 8);
    if (!blob_nesting_within(json, kMaxBlobNesting)) return false;
    if (!core::json::parse(json, root, err)) return false;
    VectorDocument doc;
    if (!read_float(root, "width", doc.width) || !read_float(root, "height", doc.height)) return false;
    const core::json::Value* gs = member(root, "gradients", JsonType::Array);
    if (gs == nullptr) return false;
    for (const core::json::Value& gv : gs->as_array()) {
        VecGradient g;
        if (!read_bool(gv, "radial", g.radial)) return false;
        if (!read_float(gv, "x1", g.x1) || !read_float(gv, "y1", g.y1) || !read_float(gv, "x2", g.x2) || !read_float(gv, "y2", g.y2)) return false;
        if (!read_float(gv, "cx", g.cx) || !read_float(gv, "cy", g.cy) || !read_float(gv, "r", g.r)) return false;
        if (!read_float(gv, "fx", g.fx) || !read_float(gv, "fy", g.fy) || !read_float(gv, "fr", g.fr)) return false;
        if (!read_matrix(gv, g.matrix)) return false;
        std::uint32_t spread = 0;
        if (!read_uint(gv, "spread", spread) || spread > 2) return false;
        g.spread = static_cast<VecSpread>(spread);
        const core::json::Value* stops = member(gv, "stops", JsonType::Array);
        if (stops == nullptr) return false;
        for (const core::json::Value& sv : stops->as_array()) {
            VecStop s;
            if (!read_float(sv, "offset", s.offset) || !read_uint(sv, "rgba", s.rgba)) return false;
            g.stops.push_back(s);
        }
        if (g.stops.empty()) return false;
        doc.gradients.push_back(std::move(g));
    }
    const core::json::Value* cl = member(root, "clips", JsonType::Array);
    if (cl == nullptr) return false;
    for (const core::json::Value& cv : cl->as_array()) {
        if (cv.type() != JsonType::Array || cv.as_array().size() % 2 != 0 || cv.as_array().size() < 6) return false;
        std::vector<VecPoint> poly;
        const auto& arr = cv.as_array();
        for (std::size_t i = 0; i < arr.size(); i += 2) {
            if (!float_number(arr[i]) || !float_number(arr[i + 1])) return false;
            poly.push_back(VecPoint{static_cast<float>(arr[i].as_double()), static_cast<float>(arr[i + 1].as_double())});
        }
        doc.clips.push_back(std::move(poly));
    }
    // clip paths first: they refer only to clip paths stored before them, and everything else may refer to them
    const core::json::Value* cps = member(root, "clip_paths", JsonType::Array);
    if (cps == nullptr) return false;
    std::vector<int> depth;
    for (const core::json::Value& cv : cps->as_array()) {
        VecClipPath cp;
        const std::size_t own = doc.clip_paths.size();
        const core::json::Value* shapes = member(cv, "shapes", JsonType::Array);
        if (shapes == nullptr || !read_ints(cv, "clip_paths", cp.clip_paths, 0, static_cast<std::int64_t>(own), 64)) return false;
        ReadLimits lim{doc.gradients.size(), 0, doc.clips.size(), own};
        int d = 1;
        for (const std::int32_t k : cp.clip_paths) d = std::max(d, depth[static_cast<std::size_t>(k)] + 1);
        for (const core::json::Value& sv : shapes->as_array()) {
            VecPath shape;
            if (!read_path(sv, lim, shape)) return false;
            for (const std::int32_t k : shape.clip_paths) d = std::max(d, depth[static_cast<std::size_t>(k)] + 1);
            cp.shapes.push_back(std::move(shape));
        }
        if (d > 64) return false;  // a clip path nested deeper than the reader ever produces
        depth.push_back(d);
        doc.clip_paths.push_back(std::move(cp));
    }
    const ReadLimits all{doc.gradients.size(), 0, doc.clips.size(), doc.clip_paths.size()};
    const core::json::Value* ps = member(root, "patterns", JsonType::Array);
    if (ps == nullptr) return false;
    for (const core::json::Value& pv : ps->as_array()) {
        VecPattern pat;
        if (!read_float(pv, "width", pat.width) || !read_float(pv, "height", pat.height) || !read_matrix(pv, pat.matrix)) return false;
        if (!(pat.width > 0) || !(pat.height > 0)) return false;
        const core::json::Value* paths = member(pv, "paths", JsonType::Array);
        if (paths == nullptr) return false;
        // a pattern may only use patterns defined before it, so a blob cannot contain a reference cycle
        for (const core::json::Value& pathv : paths->as_array()) {
            VecPath p;
            if (!read_path(pathv, ReadLimits{all.gradients, doc.patterns.size(), all.clips, all.clip_paths}, p)) return false;
            pat.paths.push_back(std::move(p));
        }
        doc.patterns.push_back(std::move(pat));
    }
    const core::json::Value* fs = member(root, "filters", JsonType::Array);
    if (fs == nullptr) return false;
    for (const core::json::Value& fv : fs->as_array()) {
        VecFilter f;
        if (!read_filter(fv, f)) return false;
        doc.filters.push_back(std::move(f));
    }
    const core::json::Value* ms = member(root, "masks", JsonType::Array);
    if (ms == nullptr) return false;
    std::vector<int> mask_depths;
    for (const core::json::Value& mv : ms->as_array()) {
        VecMask mk;
        if (!read_bool(mv, "alpha", mk.alpha) || !read_bool(mv, "linear_rgb", mk.linear_rgb)) return false;
        const core::json::Value* paths = member(mv, "paths", JsonType::Array);
        const core::json::Value* layers = member(mv, "layers", JsonType::Array);
        if (paths == nullptr || layers == nullptr) return false;
        for (const core::json::Value& pathv : paths->as_array()) {
            VecPath p;
            if (!read_path(pathv, ReadLimits{all.gradients, doc.patterns.size(), all.clips, all.clip_paths}, p)) return false;
            mk.paths.push_back(std::move(p));
        }
        // a mask may only use masks stored before it, and a chain of masks is only so long (each level holds a mask buffer)
        if (!read_layers(*layers, mk.paths.size(), doc.filters.size(), doc.masks.size(), doc.clip_paths.size(), mk.layers)) return false;
        int mask_depth = 1;
        for (const VecLayer& l : mk.layers) if (l.mask >= 0) mask_depth = std::max(mask_depth, mask_depths[static_cast<std::size_t>(l.mask)] + 1);
        if (mask_depth > 16) return false;
        mask_depths.push_back(mask_depth);
        doc.masks.push_back(std::move(mk));
    }
    // an feImage refers to the masks table for the content of the element it shows
    for (const VecFilter& f : doc.filters) for (const VecFilterPrimitive& fp : f.primitives) if (fp.content >= static_cast<std::int32_t>(doc.masks.size())) return false;
    const core::json::Value* paths = member(root, "paths", JsonType::Array);
    if (paths == nullptr) return false;
    for (const core::json::Value& pv : paths->as_array()) {
        VecPath p;
        if (!read_path(pv, ReadLimits{all.gradients, doc.patterns.size(), all.clips, all.clip_paths}, p)) return false;
        doc.paths.push_back(std::move(p));
    }
    const core::json::Value* ls = member(root, "layers", JsonType::Array);
    if (ls == nullptr || !read_layers(*ls, doc.paths.size(), doc.filters.size(), doc.masks.size(), doc.clip_paths.size(), doc.layers)) return false;
    out = std::move(doc);
    return true;
}

bool deserialize_vector(std::span<const std::uint8_t> b, VectorDocument& out) {
    bool ok = false;
    svgx::on_full_stack([&] { ok = deserialize_vector_body(b, out); });
    return ok;
}

namespace {

// ---- gradient evaluation (SVG 2 section 14.2)
void stop_color(const VecStop& s, float o[4]) {
    o[0] = static_cast<float>(s.rgba >> 24) / 255.0f; o[1] = static_cast<float>((s.rgba >> 16) & 255) / 255.0f;
    o[2] = static_cast<float>((s.rgba >> 8) & 255) / 255.0f; o[3] = static_cast<float>(s.rgba & 255) / 255.0f;
}

// Colour at t in 0..1: end stops clamp, linear in unpremultiplied sRGB between; at equal offsets the later stop wins.
void color_at(const std::vector<VecStop>& stops, float t, float o[4]) {
    std::size_t hi = 0;
    while (hi < stops.size() && stops[hi].offset <= t) ++hi;
    if (hi == 0) { stop_color(stops.front(), o); return; }
    if (hi == stops.size()) { stop_color(stops.back(), o); return; }
    float a[4], b[4];
    stop_color(stops[hi - 1], a); stop_color(stops[hi], b);
    const float f = (t - stops[hi - 1].offset) / (stops[hi].offset - stops[hi - 1].offset);
    for (int i = 0; i < 4; ++i) o[i] = a[i] + (b[i] - a[i]) * f;
}

// Weighted average by offset of the colours over 0..1 (SVG 2 14.2.3: focal point on the end circle, repeat, outside).
void average_color(const std::vector<VecStop>& stops, float o[4]) {
    for (int i = 0; i < 4; ++i) o[i] = 0;
    float prev_off = 0;
    float prev[4];
    stop_color(stops.front(), prev);
    auto segment = [&](float off, const float c[4]) { const float w = off - prev_off; for (int i = 0; i < 4; ++i) o[i] += (prev[i] + c[i]) * 0.5f * w; prev_off = off; for (int i = 0; i < 4; ++i) prev[i] = c[i]; };
    for (const VecStop& s : stops) { float c[4]; stop_color(s, c); segment(s.offset, c); }
    segment(1.0f, prev);
}

float apply_spread(float t, VecSpread s) {
    switch (s) {
        case VecSpread::Repeat: return t - std::floor(t);
        case VecSpread::Reflect: { const float u = t - 2.0f * std::floor(t / 2.0f); return u > 1.0f ? 2.0f - u : u; }
        default: return std::clamp(t, 0.0f, 1.0f);
    }
}

}  // namespace

bool evaluate_gradient(const VecGradient& g, float x, float y, float rgba[4]) {
    if (g.stops.empty()) return false;
    const float* m = g.matrix;
    const float det = m[0] * m[3] - m[1] * m[2];
    if (!(std::fabs(det) > 1e-12f)) return false;
    const float ia = m[3] / det, ib = -m[1] / det, ic = -m[2] / det, id = m[0] / det;
    const float ie = -(ia * m[4] + ic * m[5]), iff = -(ib * m[4] + id * m[5]);
    const float gx = ia * x + ic * y + ie, gy = ib * x + id * y + iff;
    float t = 0;
    if (!g.radial) {
        const float dx = g.x2 - g.x1, dy = g.y2 - g.y1, l2 = dx * dx + dy * dy;
        if (!(l2 > 0)) { stop_color(g.stops.back(), rgba); return true; }  // x1 = x2 and y1 = y2: the last stop (14.2.2.2)
        t = ((gx - g.x1) * dx + (gy - g.y1) * dy) / l2;
    } else {
        if (g.r == 0) { stop_color(g.stops.back(), rgba); return true; }  // 1.1 13.2.3: r = 0 paints the last stop
        if (g.fx == g.cx && g.fy == g.cy && g.fr == g.r) return false;  // 14.2.3.2: identical start and end circle, no gradient is drawn
        // Two-circle gradient from the focal circle (offset 0) to the end circle (offset 1): the largest s with radius >= 0.
        const float dx = g.cx - g.fx, dy = g.cy - g.fy, dr = g.r - g.fr;
        const float px = gx - g.fx, py = gy - g.fy;
        const float a = dx * dx + dy * dy - dr * dr;
        const float b = px * dx + py * dy + g.fr * dr;
        const float c = px * px + py * py - g.fr * g.fr;
        const bool on_edge = std::fabs(a) <= 1e-6f * (dx * dx + dy * dy + dr * dr + 1e-12f);
        bool found = false;
        float s = 0;
        auto valid = [&](float v) { return g.fr + v * dr >= 0; };
        if (on_edge) {
            if (std::fabs(b) > 1e-12f) { s = c / (2.0f * b); found = valid(s); }
        } else {
            const float disc = b * b - a * c;
            if (disc >= 0) {
                const float sq = std::sqrt(disc);
                const float s1 = (b + sq) / a, s2 = (b - sq) / a;
                const float hi = std::max(s1, s2), lo = std::min(s1, s2);
                if (valid(hi)) { s = hi; found = true; } else if (valid(lo)) { s = lo; found = true; }
            }
        }
        if (!found) {
            if (on_edge && g.spread == VecSpread::Repeat) { average_color(g.stops, rgba); return true; }
            return false;
        }
        t = s;
    }
    color_at(g.stops, apply_spread(t, g.spread), rgba);
    return true;
}

namespace {

// ---- rasterisation: curves are flattened in device space first, then filled and stroked from those polylines
using Flat = VecPolylines;

constexpr std::size_t kMaxFlatPoints = std::size_t{1} << 24;  // points one rasterisation may spend on curve subdivision and strokes
constexpr std::uint64_t kMaxLayerWork = std::uint64_t{1} << 30;   // units of pixel work one rasterisation may spend on layers and filters
constexpr std::uint64_t kMaxLayerBytes = std::uint64_t{1} << 29;  // bytes of live layer buffers
constexpr int kLayerWorkPerPixel = 6;                             // allocating, clearing, compositing

// Point tests for pattern content, which is sampled per point through the inverse tile matrix.
bool fill_hit(const Flat& f, bool even_odd, float x, float y) {
    int w = 0;
    for (const auto& c : f.contours) for (std::size_t i = 0; i < c.size(); ++i) {
        const VecPoint &a = c[i], &b = c[(i + 1) % c.size()];
        if ((a.y <= y) != (b.y <= y)) { const float t = (y - a.y) / (b.y - a.y); if (a.x + t * (b.x - a.x) > x) w += b.y > a.y ? 1 : -1; }
    }
    return even_odd ? (w & 1) != 0 : w != 0;
}

// A viewport clip: the point lies inside the convex polygon (an index outside the table clips nothing).
bool in_clip(const VectorDocument& doc, std::int32_t clip, float x, float y) {
    if (clip < 0 || static_cast<std::size_t>(clip) >= doc.clips.size()) return true;
    const std::vector<VecPoint>& poly = doc.clips[static_cast<std::size_t>(clip)];
    int crossings = 0;
    for (std::size_t i = 0; i < poly.size(); ++i) {
        const VecPoint &a = poly[i], &b = poly[(i + 1) % poly.size()];
        if ((a.y <= y) != (b.y <= y)) { const float t = (y - a.y) / (b.y - a.y); if (a.x + t * (b.x - a.x) > x) ++crossings; }
    }
    return (crossings & 1) != 0;
}

struct Paint4 { float r = 0, g = 0, b = 0, a = 0; };

// Per-pattern data for sampling: the inverse of the tile matrix, the flattened content, its stroke outlines and bounds.
struct PathBounds { float x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f; };
struct PatternCache { bool valid = false; float inv[6] = {1, 0, 0, 1, 0, 0}; std::vector<Flat> flat; std::vector<Flat> stroke; std::vector<PathBounds> bounds; };
// The flattened shapes of one clip path, in the tolerance of the space of the paths that use it.
struct ClipFlats { std::vector<Flat> shapes; };
struct RasterCache { std::vector<PatternCache> patterns; std::vector<ClipFlats> clips; };

// The outline polygons of the stroke of a path whose centre line is `f`; tolerance as for the flattening.
Flat stroke_outline(const VecPath& p, const Flat& f, float tolerance, std::size_t* budget) {
    svgx::StrokeParams sp;
    sp.width = p.stroke_width; sp.cap = p.cap; sp.join = p.join; sp.miter_limit = p.miter_limit;
    sp.dashes = p.dashes.empty() ? nullptr : p.dashes.data(); sp.dash_count = p.dashes.size(); sp.dash_offset = p.dash_offset;
    sp.tolerance = tolerance;
    Flat out;
    svgx::stroke_polylines(f, sp, budget, out);
    return out;
}

bool has_stroke_paint(const VecPath& p) { return p.stroke_gradient >= 0 || p.stroke_pattern >= 0 || (p.stroke & 255) != 0; }
bool has_fill_paint(const VecPath& p) { return p.fill_gradient >= 0 || p.fill_pattern >= 0 || (p.fill & 255) != 0; }

PathBounds bounds_of(const Flat& f) {
    PathBounds b;
    for (const auto& c : f.contours) for (const VecPoint& v : c) { b.x0 = std::min(b.x0, v.x); b.x1 = std::max(b.x1, v.x); b.y0 = std::min(b.y0, v.y); b.y1 = std::max(b.y1, v.y); }
    return b;
}

// The largest singular value of the linear part of a 6 element matrix: how far it stretches a vector at most.
float max_stretch(const float* m) {
    const double a = static_cast<double>(m[0]), b = static_cast<double>(m[1]), c = static_cast<double>(m[2]), d = static_cast<double>(m[3]);
    const double s = a * a + b * b + c * c + d * d, det = a * d - b * c;
    const double r = std::sqrt(std::max(0.0, s * s - 4 * det * det));
    return static_cast<float>(std::sqrt((s + r) / 2));
}

// Flattens each pattern's content with the tolerance of its own space; one descending pass sees uses before patterns.
RasterCache build_cache(const VectorDocument& doc, float device_scale, std::size_t& budget) {
    RasterCache cache;
    cache.patterns.resize(doc.patterns.size());
    std::vector<float> space(doc.patterns.size(), 0.0f);
    auto note = [&](std::int32_t index, float user_scale) {
        if (index < 0 || static_cast<std::size_t>(index) >= doc.patterns.size()) return;
        float& s = space[static_cast<std::size_t>(index)];
        s = std::max(s, user_scale * max_stretch(doc.patterns[static_cast<std::size_t>(index)].matrix));
    };
    for (const VecPath& p : doc.paths) { note(p.fill_pattern, device_scale); note(p.stroke_pattern, device_scale); }
    for (const VecMask& mk : doc.masks) for (const VecPath& p : mk.paths) { note(p.fill_pattern, device_scale); note(p.stroke_pattern, device_scale); }
    for (std::size_t i = doc.patterns.size(); i-- > 0;) {
        if (!(space[i] > 0)) space[i] = device_scale * max_stretch(doc.patterns[i].matrix);
        for (const VecPath& p : doc.patterns[i].paths) { note(p.fill_pattern, space[i]); note(p.stroke_pattern, space[i]); }
    }
    // the scale of the space each clip path lives in
    std::vector<float> clip_scale(doc.clip_paths.size(), 0.0f);
    auto note_clip = [&](const std::vector<std::int32_t>& list, float scale) { for (const std::int32_t k : list) if (k >= 0 && static_cast<std::size_t>(k) < clip_scale.size()) clip_scale[static_cast<std::size_t>(k)] = std::max(clip_scale[static_cast<std::size_t>(k)], scale); };
    for (const VecPath& p : doc.paths) note_clip(p.clip_paths, device_scale);
    for (const VecLayer& l : doc.layers) note_clip(l.clip_paths, device_scale);
    for (const VecMask& mk : doc.masks) { for (const VecPath& p : mk.paths) note_clip(p.clip_paths, device_scale); for (const VecLayer& l : mk.layers) note_clip(l.clip_paths, device_scale); }
    for (std::size_t i = 0; i < doc.patterns.size(); ++i) for (const VecPath& p : doc.patterns[i].paths) note_clip(p.clip_paths, space[i]);
    for (std::size_t k = doc.clip_paths.size(); k-- > 0;) {
        if (!(clip_scale[k] > 0)) clip_scale[k] = device_scale;
        note_clip(doc.clip_paths[k].clip_paths, clip_scale[k]);
        for (const VecPath& sh : doc.clip_paths[k].shapes) note_clip(sh.clip_paths, clip_scale[k]);
    }
    for (std::size_t i = 0; i < doc.patterns.size(); ++i) {
        const VecPattern& pat = doc.patterns[i];
        const float* m = pat.matrix;
        const float det = m[0] * m[3] - m[1] * m[2];
        PatternCache& pc = cache.patterns[i];
        if (std::fabs(det) > 1e-12f && std::isfinite(det) && pat.width > 0 && pat.height > 0) {
            pc.valid = true;
            pc.inv[0] = m[3] / det; pc.inv[1] = -m[1] / det; pc.inv[2] = -m[2] / det; pc.inv[3] = m[0] / det;
            pc.inv[4] = -(pc.inv[0] * m[4] + pc.inv[2] * m[5]); pc.inv[5] = -(pc.inv[1] * m[4] + pc.inv[3] * m[5]);
        }
        const float tol = space[i] > 0 && std::isfinite(space[i]) ? kVecFlattenTolerance / space[i] : kVecFlattenTolerance;
        for (const VecPath& p : pat.paths) {
            Flat f;
            flatten_contours(p.contours, tol, f, &budget);
            Flat st;
            if (has_stroke_paint(p)) st = stroke_outline(p, f, tol, &budget);
            PathBounds b = bounds_of(f);
            if (has_stroke_paint(p)) { const PathBounds sb = bounds_of(st); b.x0 = std::min(b.x0, sb.x0); b.y0 = std::min(b.y0, sb.y0); b.x1 = std::max(b.x1, sb.x1); b.y1 = std::max(b.y1, sb.y1); }
            pc.bounds.push_back(b);
            pc.flat.push_back(std::move(f));
            pc.stroke.push_back(std::move(st));
        }
    }
    cache.clips.resize(doc.clip_paths.size());
    for (std::size_t k = 0; k < doc.clip_paths.size(); ++k) {
        const float tol = clip_scale[k] > 0 && std::isfinite(clip_scale[k]) ? kVecFlattenTolerance / clip_scale[k] : kVecFlattenTolerance;
        for (const VecPath& sh : doc.clip_paths[k].shapes) {
            Flat f;
            flatten_contours(sh.contours, tol, f, &budget);
            cache.clips[k].shapes.push_back(std::move(f));
        }
    }
    return cache;
}

bool composite_paths(const VectorDocument& doc, const RasterCache& rc, const std::vector<VecPath>& paths, const std::vector<Flat>& flats, const std::vector<Flat>& strokes, const std::vector<PathBounds>& bounds, float x, float y, float out[4], int depth);

// Whether a point lies inside a clip path: inside some shape (and its own clips) and inside the clip paths it is clipped by.
bool clip_hit(const VectorDocument& doc, const RasterCache& rc, std::int32_t k, float x, float y, int depth = 0) {
    if (k < 0 || static_cast<std::size_t>(k) >= doc.clip_paths.size() || depth > 64) return false;
    if (depth > 0 && (depth & 7) == 0 && !svgx::stack_has(svgx::kSampleLevelBytes)) return false;  // at most 64 deep (the reader makes 16); the stack is checked every 8 levels
    const VecClipPath& cp = doc.clip_paths[static_cast<std::size_t>(k)];
    const ClipFlats& cf = rc.clips[static_cast<std::size_t>(k)];
    bool any = false;
    for (std::size_t i = 0; i < cp.shapes.size() && !any; ++i) {
        if (!fill_hit(cf.shapes[i], cp.shapes[i].even_odd, x, y)) continue;
        bool all = true;
        for (const std::int32_t c : cp.shapes[i].clip_paths) if (!clip_hit(doc, rc, c, x, y, depth + 1)) { all = false; break; }
        any = all;
    }
    if (!any) return false;
    for (const std::int32_t c : cp.clip_paths) if (!clip_hit(doc, rc, c, x, y, depth + 1)) return false;
    return true;
}

// Straight-alpha colour of one paint at a point; `depth` counts nested patterns (the reader builds at most 32 deep).
bool paint_sample(const VectorDocument& doc, const RasterCache& rc, std::int32_t gradient, std::int32_t pattern, float server_opacity, std::uint32_t solid, float x, float y, float rgba[4], int depth) {
    if (gradient >= 0 && static_cast<std::size_t>(gradient) < doc.gradients.size()) {
        if (!evaluate_gradient(doc.gradients[static_cast<std::size_t>(gradient)], x, y, rgba)) return false;
        rgba[3] *= server_opacity;
        return true;
    }
    if (pattern >= 0 && static_cast<std::size_t>(pattern) < doc.patterns.size()) {
        // SVG 2 14.3: the tiling is the infinite grid of tile-sized rectangles from the tile origin; the sample lands in one tile
        if (depth >= 32 || (depth > 0 && !svgx::stack_has(svgx::kSampleLevelBytes))) return false;
        const PatternCache& pc = rc.patterns[static_cast<std::size_t>(pattern)];
        if (!pc.valid) return false;
        const VecPattern& pat = doc.patterns[static_cast<std::size_t>(pattern)];
        float u = pc.inv[0] * x + pc.inv[2] * y + pc.inv[4], v = pc.inv[1] * x + pc.inv[3] * y + pc.inv[5];
        u -= pat.width * std::floor(u / pat.width);
        v -= pat.height * std::floor(v / pat.height);
        if (!composite_paths(doc, rc, pat.paths, pc.flat, pc.stroke, pc.bounds, u, v, rgba, depth + 1)) return false;
        rgba[3] *= server_opacity;
        return true;
    }
    rgba[0] = static_cast<float>(solid >> 24) / 255.0f; rgba[1] = static_cast<float>((solid >> 16) & 255) / 255.0f;
    rgba[2] = static_cast<float>((solid >> 8) & 255) / 255.0f; rgba[3] = static_cast<float>(solid & 255) / 255.0f;
    return rgba[3] > 0;
}

// Paints in order over each other at one point (fill, then stroke, each with the path opacity); used for a pattern tile.
bool composite_paths(const VectorDocument& doc, const RasterCache& rc, const std::vector<VecPath>& paths, const std::vector<Flat>& flats, const std::vector<Flat>& strokes, const std::vector<PathBounds>& bounds, float x, float y, float out[4], int depth) {
    float acc[4] = {0, 0, 0, 0};  // premultiplied
    for (std::size_t i = 0; i < paths.size(); ++i) {
        const VecPath& p = paths[i];
        const PathBounds& b = bounds[i];
        if (x < b.x0 || x > b.x1 || y < b.y0 || y > b.y1 || !in_clip(doc, p.clip, x, y)) continue;
        bool clipped = false;
        for (const std::int32_t k : p.clip_paths) if (!clip_hit(doc, rc, k, x, y)) { clipped = true; break; }
        if (clipped) continue;
        auto layer = [&](bool has, bool hit, std::int32_t gradient, std::int32_t pattern, float server_opacity, std::uint32_t solid) {
            if (!has || !hit) return;
            float c[4];
            if (!paint_sample(doc, rc, gradient, pattern, server_opacity, solid, x, y, c, depth)) return;
            const float a = c[3] * p.opacity;
            for (int k = 0; k < 3; ++k) acc[k] = c[k] * a + acc[k] * (1 - a);
            acc[3] = a + acc[3] * (1 - a);
        };
        const bool has_fill = has_fill_paint(p);
        const bool has_stroke = has_stroke_paint(p);
        layer(has_fill, has_fill && fill_hit(flats[i], p.even_odd, x, y), p.fill_gradient, p.fill_pattern, p.fill_gradient_opacity, p.fill);
        layer(has_stroke, has_stroke && fill_hit(strokes[i], false, x, y), p.stroke_gradient, p.stroke_pattern, p.stroke_gradient_opacity, p.stroke);
    }
    if (!(acc[3] > 0)) return false;
    out[0] = acc[0] / acc[3]; out[1] = acc[1] / acc[3]; out[2] = acc[2] / acc[3]; out[3] = acc[3];
    return true;
}

// ---- scanline coverage of the top-level paths: each sub-scanline is decided once from the edges that cross it
struct ScanEdge { float ax, ay, bx, by, lo, hi; };  // directed a to b; the scanlines [lo, hi) that need it

class ScanMask {
public:
    // The polygons of `f` closed implicitly, even-odd or nonzero (a stroke's polygons wind alike: nonzero is their union).
    ScanMask(const Flat& f, bool even_odd, float sx, int x0, int x1)
        : even_odd_(even_odd), sx_(sx), x0_(x0), cols_(static_cast<std::size_t>(std::max(0, x1 - x0)) * 4) {
        for (std::size_t ci = 0; ci < f.contours.size(); ++ci) {
            const auto& c = f.contours[ci];
            if (c.empty()) continue;
            for (std::size_t i = 0; i < c.size(); ++i) {
                const VecPoint &a = c[i], &b = c[(i + 1) % c.size()];
                if (!std::isfinite(a.x) || !std::isfinite(a.y) || !std::isfinite(b.x) || !std::isfinite(b.y)) continue;  // a non-finite edge of a hostile document paints nothing and must not break the ordering
                if (a.y == b.y) continue;  // horizontal edges never cross a scanline
                edges_.push_back(ScanEdge{a.x, a.y, b.x, b.y, std::min(a.y, b.y), std::max(a.y, b.y)});
            }
        }
        std::stable_sort(edges_.begin(), edges_.end(), [](const ScanEdge& p, const ScanEdge& q) { return p.lo < q.lo; });
        mask_.assign(cols_ * 4, 0);
    }
    // The samples of the pixel row `py` for the four sub-scanlines; rows must be asked for in ascending order.
    void row(int py, float sy) {
        std::fill(mask_.begin(), mask_.end(), std::uint8_t{0});
        for (int yy = 0; yy < 4; ++yy) {
            const float y = (static_cast<float>(py) + (static_cast<float>(yy) + 0.5f) / 4) / sy;
            subrow(y, mask_.data() + static_cast<std::size_t>(yy) * cols_);
        }
    }
    [[nodiscard]] bool hit(int px, int xx, int yy) const { return mask_[static_cast<std::size_t>(yy) * cols_ + static_cast<std::size_t>(px - x0_) * 4 + static_cast<std::size_t>(xx)] != 0; }
    [[nodiscard]] bool empty() const { return edges_.empty(); }

private:
    // The x of sample column u (an absolute index, four per pixel), as the shader computes it.
    [[nodiscard]] float sample_x(long u) const { return (static_cast<float>(u >> 2) + (static_cast<float>(u & 3) + 0.5f) / 4) / sx_; }
    // The first column in this mask's range whose x is >= c (strict: > c); the end of the range when there is none.
    [[nodiscard]] long first_column(float c, bool strict) const {
        const long lo = static_cast<long>(x0_) * 4, hi = lo + static_cast<long>(cols_);
        if (std::isnan(c)) return lo;
        const float g = std::clamp(c * sx_ * 4 - 0.5f, static_cast<float>(lo) - 2, static_cast<float>(hi) + 2);
        long u = std::clamp(jage::core::saturate_cast<long>(std::floor(g)), lo, hi);
        auto before = [&](long k) { return strict ? sample_x(k) <= c : sample_x(k) < c; };  // column k is left of the answer
        while (u > lo && !before(u - 1)) --u;
        while (u < hi && before(u)) ++u;
        return u;
    }
    void mark(float from, float to, std::uint8_t* row) const {
        const long a = first_column(from, false), b = first_column(to, false);
        const long lo = static_cast<long>(x0_) * 4;
        for (long u = a; u < b; ++u) row[u - lo] = 1;
    }
    void subrow(float y, std::uint8_t* row) {
        while (next_ < edges_.size() && edges_[next_].lo <= y) active_.push_back(next_++);
        active_.erase(std::remove_if(active_.begin(), active_.end(), [&](std::size_t e) { return edges_[e].hi <= y; }), active_.end());
        crossings_.clear();
        for (const std::size_t e : active_) {
            const ScanEdge& s = edges_[e];
            const float t = (y - s.ay) / (s.by - s.ay);
            const float xc = s.ax + t * (s.bx - s.ax);
            if (std::isfinite(xc)) crossings_.emplace_back(xc, s.by > s.ay ? 1 : -1);  // a non-finite edge of a hostile document paints nothing
        }
        std::sort(crossings_.begin(), crossings_.end());
        // winding on [c(k-1), c(k)) is the sum of the crossing directions from k on; zero left of the first crossing
        int w = 0;
        for (const auto& c : crossings_) w += c.second;
        for (std::size_t k = 1; k < crossings_.size(); ++k) {
            w -= crossings_[k - 1].second;
            if (even_odd_ ? (w & 1) != 0 : w != 0) mark(crossings_[k - 1].first, crossings_[k].first, row);
        }
    }
    bool even_odd_;
    float sx_;
    int x0_;
    std::size_t cols_;
    std::vector<ScanEdge> edges_;
    std::size_t next_ = 0;
    std::vector<std::size_t> active_;
    std::vector<std::pair<float, int>> crossings_;
    std::vector<std::uint8_t> mask_;
};

// The colour of one pixel for a paint: 4x4 supersampled, gradients and patterns averaged alpha-weighted over covered samples.
template <class Hit>
bool shade_pixel(const VectorDocument& doc, const RasterCache& rc, std::int32_t gradient, std::int32_t pattern, float server_opacity, std::uint32_t solid, std::int32_t clip, float sx, float sy, float px, float py, Hit&& hit, Paint4& out) {
    const bool server = (gradient >= 0 && static_cast<std::size_t>(gradient) < doc.gradients.size()) || (pattern >= 0 && static_cast<std::size_t>(pattern) < doc.patterns.size());
    int hits = 0;
    float sum[4] = {0, 0, 0, 0};
    for (int yy = 0; yy < 4; ++yy) for (int xx = 0; xx < 4; ++xx) {
        if (!hit(xx, yy)) continue;
        const float x = (px + (static_cast<float>(xx) + 0.5f) / 4) / sx, y = (py + (static_cast<float>(yy) + 0.5f) / 4) / sy;
        if (!in_clip(doc, clip, x, y)) continue;
        ++hits;
        float c[4];
        if (server && paint_sample(doc, rc, gradient, pattern, server_opacity, solid, x, y, c, 0)) {
            sum[0] += c[0] * c[3]; sum[1] += c[1] * c[3]; sum[2] += c[2] * c[3]; sum[3] += c[3];
        }
    }
    if (hits == 0) return false;
    if (server) {
        if (!(sum[3] > 0)) return false;
        out = Paint4{sum[0] / sum[3], sum[1] / sum[3], sum[2] / sum[3], sum[3] / 16.0f};
        return true;
    }
    out = Paint4{static_cast<float>(solid >> 24) / 255.0f, static_cast<float>((solid >> 16) & 255) / 255.0f, static_cast<float>((solid >> 8) & 255) / 255.0f, static_cast<float>(solid & 255) / 255.0f * static_cast<float>(hits) / 16.0f};
    return true;
}

// ---- the targets paths are drawn into: the final 8-bit image, or a float layer
struct ByteTarget {
    Image& img;
    std::uint32_t width, height;
    [[nodiscard]] svgx::PixelRect rect() const { return svgx::PixelRect{0, 0, static_cast<int>(width), static_cast<int>(height)}; }
    void blend(int xi, int yi, const Paint4& src, float opacity) {
        const float a = src.a * opacity;
        if (a <= 0) return;
        const std::uint32_t x = static_cast<std::uint32_t>(xi), y = static_cast<std::uint32_t>(yi);
        std::uint8_t* d = img.pixels.data() + (static_cast<std::size_t>(y) * width + x) * 4;
        const float da = static_cast<float>(d[3]) / 255.0f;
        const float oa = a + da * (1 - a);
        const float s[3] = {src.r, src.g, src.b};
        for (int c = 0; c < 3; ++c) { const float dc = static_cast<float>(d[c]) / 255.0f; d[c] = static_cast<std::uint8_t>(jage::core::saturate_cast<long>(std::round((s[c] * a + dc * da * (1 - a)) / (oa > 0 ? oa : 1) * 255))); }
        d[3] = static_cast<std::uint8_t>(jage::core::saturate_cast<long>(std::round(oa * 255)));
    }
};
struct LayerTarget {
    svgx::FloatImage& img;
    [[nodiscard]] svgx::PixelRect rect() const { return img.r; }
    void blend(int x, int y, const Paint4& src, float opacity) {
        const float a = src.a * opacity;
        if (a <= 0) return;
        float* d = img.at(x, y);
        d[0] = src.r * a + d[0] * (1 - a);
        d[1] = src.g * a + d[1] * (1 - a);
        d[2] = src.b * a + d[2] * (1 - a);
        d[3] = a + d[3] * (1 - a);
    }
};

// Per-clip-path 4x4 sample coverage, built once: sixteen bits per pixel, bit yy * 4 + xx for column xx of sub-scanline yy.
struct ClipCoverage {
    svgx::PixelRect rect;
    std::vector<std::uint16_t> bits;
    [[nodiscard]] std::uint16_t at(int px, int py) const {
        if (px < rect.x0 || px >= rect.x1 || py < rect.y0 || py >= rect.y1) return 0;
        return bits[static_cast<std::size_t>(py - rect.y0) * static_cast<std::size_t>(rect.x1 - rect.x0) + static_cast<std::size_t>(px - rect.x0)];
    }
    [[nodiscard]] bool hit(int px, int py, int xx, int yy) const { return ((at(px, py) >> (yy * 4 + xx)) & 1) != 0; }
};

struct Raster {
    const VectorDocument& doc;
    const RasterCache& cache;
    float sx, sy, device_scale;
    int width, height;
    std::size_t budget;           // points left for flattening and strokes
    svgx::FilterLimits limits;    // work and bytes left for layers and filters
    std::vector<std::unique_ptr<ClipCoverage>> clip_cov = {};  // by clip path index, built on first use
    int content_depth = 0;                                 // feImage contents being drawn inside each other
    std::vector<std::uint8_t> clip_state = {};             // 0 not built, 1 built, 2 not buildable (a budget is spent, or the index is bad)
};

// The coverage of one clip path whose clip paths are all built (see clip_coverage); false when its memory or work is not there.
bool build_clip_coverage(Raster& r, std::size_t ki) {
    const VectorDocument& doc = r.doc;
    const VecClipPath& cp = doc.clip_paths[ki];
    const ClipFlats& cf = r.cache.clips[ki];
    // the clip paths this one is clipped by are built already (clip_coverage builds them first)
    std::vector<std::vector<const ClipCoverage*>> shape_clips(cp.shapes.size());
    std::vector<const ClipCoverage*> refine;
    for (std::size_t i = 0; i < cp.shapes.size(); ++i) for (const std::int32_t c : cp.shapes[i].clip_paths) shape_clips[i].push_back(r.clip_cov[static_cast<std::size_t>(c)].get());
    for (const std::int32_t c : cp.clip_paths) refine.push_back(r.clip_cov[static_cast<std::size_t>(c)].get());
    // the pixels each shape can reach (its bounds, inside the canvas and inside the coverage of its own clips)
    auto sat = [](float v) { return static_cast<int>(std::clamp(std::isnan(v) ? 0.0f : v, -1e8f, 1e8f)); };
    auto meet = [](svgx::PixelRect a, const svgx::PixelRect& b) { a.x0 = std::max(a.x0, b.x0); a.y0 = std::max(a.y0, b.y0); a.x1 = std::min(a.x1, b.x1); a.y1 = std::min(a.y1, b.y1); return a; };
    std::vector<svgx::PixelRect> reach(cp.shapes.size());
    svgx::PixelRect all{r.width, r.height, 0, 0};
    std::uint64_t work = 0;
    for (std::size_t i = 0; i < cp.shapes.size(); ++i) {
        float xmin = 1e9f, ymin = 1e9f, xmax = -1e9f, ymax = -1e9f;
        std::uint64_t edges = 0;
        for (const auto& c : cf.shapes[i].contours) { edges += c.size(); for (const VecPoint& v : c) { xmin = std::min(xmin, v.x); xmax = std::max(xmax, v.x); ymin = std::min(ymin, v.y); ymax = std::max(ymax, v.y); } }
        svgx::PixelRect sb{};
        if (xmin <= xmax && ymin <= ymax) sb = meet(svgx::PixelRect{sat(xmin * r.sx) - 1, sat(ymin * r.sy) - 1, sat(xmax * r.sx) + 2, sat(ymax * r.sy) + 2}, svgx::PixelRect{0, 0, r.width, r.height});
        for (const ClipCoverage* cc : shape_clips[i]) sb = meet(sb, cc->rect);
        if (sb.empty()) { reach[i] = svgx::PixelRect{}; continue; }
        reach[i] = sb;
        all.x0 = std::min(all.x0, sb.x0); all.y0 = std::min(all.y0, sb.y0); all.x1 = std::max(all.x1, sb.x1); all.y1 = std::max(all.y1, sb.y1);
        work += static_cast<std::uint64_t>(sb.x1 - sb.x0) * static_cast<std::uint64_t>(sb.y1 - sb.y0) + edges * 4;
    }
    for (const ClipCoverage* cc : refine) all = meet(all, cc->rect);
    auto cov = std::make_unique<ClipCoverage>();
    if (!all.empty()) {
        const std::uint64_t px = static_cast<std::uint64_t>(all.x1 - all.x0) * static_cast<std::uint64_t>(all.y1 - all.y0);
        work += px * 2;
        if (r.limits.bytes < px * 2 || r.limits.work < work) { r.limits.work = 0; return false; }
        r.limits.bytes -= px * 2;
        r.limits.work -= work;
        cov->rect = all;
        cov->bits.assign(static_cast<std::size_t>(px), 0);
        const std::size_t w = static_cast<std::size_t>(all.x1 - all.x0);
        for (std::size_t i = 0; i < cp.shapes.size(); ++i) {
            const svgx::PixelRect sb = meet(reach[i], all);
            if (sb.empty()) continue;
            ScanMask sm(cf.shapes[i], cp.shapes[i].even_odd, r.sx, sb.x0, sb.x1);
            if (sm.empty()) continue;
            for (int y = sb.y0; y < sb.y1; ++y) {
                sm.row(y, r.sy);
                for (int x = sb.x0; x < sb.x1; ++x) {
                    std::uint16_t m = 0;
                    for (int yy = 0; yy < 4; ++yy) for (int xx = 0; xx < 4; ++xx) if (sm.hit(x, xx, yy)) m = static_cast<std::uint16_t>(m | (1u << (yy * 4 + xx)));
                    if (m == 0) continue;
                    for (const ClipCoverage* cc : shape_clips[i]) m = static_cast<std::uint16_t>(m & cc->at(x, y));
                    cov->bits[static_cast<std::size_t>(y - all.y0) * w + static_cast<std::size_t>(x - all.x0)] = static_cast<std::uint16_t>(cov->bits[static_cast<std::size_t>(y - all.y0) * w + static_cast<std::size_t>(x - all.x0)] | m);
                }
            }
        }
        for (const ClipCoverage* cc : refine) {
            for (int y = all.y0; y < all.y1; ++y) for (int x = all.x0; x < all.x1; ++x) {
                std::uint16_t& b = cov->bits[static_cast<std::size_t>(y - all.y0) * w + static_cast<std::size_t>(x - all.x0)];
                b = static_cast<std::uint16_t>(b & cc->at(x, y));
            }
        }
    }
    r.clip_cov[ki] = std::move(cov);
    r.clip_state[ki] = 1;
    return true;
}

// The coverage of clip path `k`, nullptr when it cannot be built; nested clip paths build depth first on an explicit stack.
const ClipCoverage* clip_coverage(Raster& r, std::int32_t k) {
    const VectorDocument& doc = r.doc;
    struct Frame { std::size_t ki; int depth; std::size_t dep; };  // dep: how many of its clip paths are handled
    // a clip path's clip paths in the order they are built: those of its shapes, then its own
    auto dep_at = [&](const VecClipPath& cp, std::size_t n, std::int32_t& out) {
        for (const VecPath& shape : cp.shapes) {
            if (n < shape.clip_paths.size()) { out = shape.clip_paths[n]; return true; }
            n -= shape.clip_paths.size();
        }
        if (n < cp.clip_paths.size()) { out = cp.clip_paths[n]; return true; }
        return false;
    };
    auto enter = [&](std::int32_t c, int depth, std::vector<Frame>& stack) {  // false: this chain cannot be built
        if (c < 0 || static_cast<std::size_t>(c) >= doc.clip_paths.size() || depth > 64) return false;
        const std::size_t ci = static_cast<std::size_t>(c);
        if (r.clip_state.size() < doc.clip_paths.size()) { r.clip_state.resize(doc.clip_paths.size(), 0); r.clip_cov.resize(doc.clip_paths.size()); }
        if (r.clip_state[ci] == 1) return true;
        if (r.clip_state[ci] == 2) return false;
        r.clip_state[ci] = 2;  // set while building: a cycle fails instead of looping
        stack.push_back(Frame{ci, depth, 0});
        return true;
    };
    std::vector<Frame> stack;
    if (!enter(k, 0, stack)) return nullptr;
    while (!stack.empty()) {
        Frame& f = stack.back();
        std::int32_t c = 0;
        if (dep_at(doc.clip_paths[f.ki], f.dep, c)) {
            ++f.dep;
            if (!enter(c, f.depth + 1, stack)) return nullptr;  // `f` is not used after the push
            continue;
        }
        if (!build_clip_coverage(r, f.ki)) return nullptr;
        stack.pop_back();
    }
    return r.clip_cov[static_cast<std::size_t>(k)].get();
}

// Draws one path into the target: fill, then stroke.
template <class Target>
void draw_path(Raster& r, const VecPath& p, Target& tgt) {
    const VectorDocument& doc = r.doc;
    Flat flat;
    flatten_contours(p.contours, kVecFlattenTolerance / r.device_scale, flat, &r.budget);
    const bool has_fill = has_fill_paint(p), has_stroke = has_stroke_paint(p) && p.stroke_width > 0;
    Flat outline;
    if (has_stroke) outline = stroke_outline(p, flat, kVecFlattenTolerance / r.device_scale, &r.budget);
    // bounds in pixels
    float xmin = 1e9f, ymin = 1e9f, xmax = -1e9f, ymax = -1e9f;
    auto grow = [&](const Flat& f) { for (const auto& c : f.contours) for (const VecPoint& v : c) { xmin = std::min(xmin, v.x); xmax = std::max(xmax, v.x); ymin = std::min(ymin, v.y); ymax = std::max(ymax, v.y); } };
    if (has_fill) grow(flat);
    if (has_stroke) grow(outline);
    auto sat = [](float v) { return static_cast<int>(std::clamp(std::isnan(v) ? 0.0f : v, -1e8f, 1e8f)); };  // a hostile coordinate must not overflow the cast
    const svgx::PixelRect area = tgt.rect();
    const int x0 = std::max(area.x0, std::max(0, sat(xmin * r.sx) - 1)), y0 = std::max(area.y0, std::max(0, sat(ymin * r.sy) - 1));
    const int x1 = std::min(area.x1, std::min(r.width, sat(xmax * r.sx) + 2)), y1 = std::min(area.y1, std::min(r.height, sat(ymax * r.sy) + 2));
    if (x0 >= x1 || y0 >= y1) return;
    ScanMask fill_mask(flat, p.even_odd, r.sx, x0, has_fill ? x1 : x0), stroke_mask(outline, false, r.sx, x0, has_stroke ? x1 : x0);
    std::vector<const ClipCoverage*> clips;
    for (const std::int32_t k : p.clip_paths) {
        const ClipCoverage* cc = clip_coverage(r, k);
        if (cc == nullptr) return;  // a clip that cannot be built clips everything
        clips.push_back(cc);
    }
    auto clipped_in = [&](int x, int y, int xx, int yy) { for (const ClipCoverage* c : clips) if (!c->hit(x, y, xx, yy)) return false; return true; };
    for (int y = y0; y < y1; ++y) {
        if (has_fill) fill_mask.row(y, r.sy);
        if (has_stroke) stroke_mask.row(y, r.sy);
        for (int x = x0; x < x1; ++x) {
            Paint4 c;
            if (has_fill && shade_pixel(doc, r.cache, p.fill_gradient, p.fill_pattern, p.fill_gradient_opacity, p.fill, p.clip, r.sx, r.sy, static_cast<float>(x), static_cast<float>(y), [&](int xx, int yy) { return fill_mask.hit(x, xx, yy) && clipped_in(x, y, xx, yy); }, c)) tgt.blend(x, y, c, p.opacity);
            if (has_stroke && shade_pixel(doc, r.cache, p.stroke_gradient, p.stroke_pattern, p.stroke_gradient_opacity, p.stroke, p.clip, r.sx, r.sy, static_cast<float>(x), static_cast<float>(y), [&](int xx, int yy) { return stroke_mask.hit(x, xx, yy) && clipped_in(x, y, xx, yy); }, c)) tgt.blend(x, y, c, p.opacity);
        }
    }
}

// The device pixels a group of paths can reach: control points grown by the stroke (up to its miter limit), inside the canvas.
svgx::PixelRect paths_pixels(const Raster& r, const std::vector<VecPath>& paths, std::size_t lo, std::size_t hi) {
    double x0 = 1e300, y0 = 1e300, x1 = -1e300, y1 = -1e300;
    for (std::size_t i = lo; i < hi && i < paths.size(); ++i) {
        const VecPath& p = paths[i];
        const double pad = has_stroke_paint(p) ? static_cast<double>(p.stroke_width) * std::max(1.5, static_cast<double>(p.miter_limit)) : 0.0;
        auto add = [&](const VecPoint& v) {
            if (!std::isfinite(v.x) || !std::isfinite(v.y)) return;
            x0 = std::min(x0, static_cast<double>(v.x) - pad); x1 = std::max(x1, static_cast<double>(v.x) + pad);
            y0 = std::min(y0, static_cast<double>(v.y) - pad); y1 = std::max(y1, static_cast<double>(v.y) + pad);
        };
        for (const VecContour& c : p.contours) { add(c.start); for (const VecSegment& sg : c.segments) { if (sg.kind != VecSegKind::Line) add(sg.c1); if (sg.kind == VecSegKind::Cubic) add(sg.c2); add(sg.end); } }
    }
    if (!(x1 >= x0) || !(y1 >= y0)) return svgx::PixelRect{};
    auto clampi = [](double v) { return static_cast<int>(std::clamp(v, -1e8, 1e8)); };
    svgx::PixelRect out{clampi(std::floor(x0 * static_cast<double>(r.sx)) - 1), clampi(std::floor(y0 * static_cast<double>(r.sy)) - 1), clampi(std::ceil(x1 * static_cast<double>(r.sx)) + 1), clampi(std::ceil(y1 * static_cast<double>(r.sy)) + 1)};
    out.x0 = std::max(out.x0, 0); out.y0 = std::max(out.y0, 0); out.x1 = std::min(out.x1, r.width); out.y1 = std::min(out.y1, r.height);
    return out;
}

bool take_layer(Raster& r, svgx::FloatImage& img, const svgx::PixelRect& rect) {
    if (rect.empty()) return false;
    const std::uint64_t px = static_cast<std::uint64_t>(rect.x1 - rect.x0) * static_cast<std::uint64_t>(rect.y1 - rect.y0);
    if (r.limits.bytes < px * 16 || r.limits.work < px * kLayerWorkPerPixel) return false;
    r.limits.bytes -= px * 16;
    r.limits.work -= px * kLayerWorkPerPixel;
    img.r = rect;
    img.px.assign(static_cast<std::size_t>(px) * 4, 0.0f);
    return true;
}
void give_back(Raster& r, svgx::FloatImage& img) {
    r.limits.bytes += static_cast<std::uint64_t>(img.px.size()) * 4;
    std::vector<float>().swap(img.px);
}

// Draws paths [lo, hi) and the layers starting there into `bytes` or `image`; `li` is the next layer index.
void render_into(Raster& r, const std::vector<VecPath>& paths, const std::vector<VecLayer>& layers, std::size_t& li, std::size_t lo, std::size_t hi, ByteTarget* bytes, svgx::FloatImage* image);

// feImage content (stored in the masks table) drawn into the filter's buffer; nesting bounded by depth and the stack.
struct ContentHost final : svgx::FilterHost {
    Raster& r;
    explicit ContentHost(Raster& raster) : r(raster) {}
    bool render_content(std::int32_t index, svgx::FloatImage& img) override {
        if (index < 0 || static_cast<std::size_t>(index) >= r.doc.masks.size() || r.content_depth >= 8) return true;  // nothing to show
        if (!svgx::stack_has(svgx::kRasterLevelBytes)) return false;  // no stack left for another level: the filtered element is not drawn
        ++r.content_depth;
        const VecMask& mk = r.doc.masks[static_cast<std::size_t>(index)];
        std::size_t li = 0;
        render_into(r, mk.paths, mk.layers, li, 0, mk.paths.size(), nullptr, &img);
        --r.content_depth;
        return true;
    }
};

// ---- layers and the paths between them: one loop over an explicit stack of Items and Layer tasks draws all of it
struct RenderTask {
    enum class Kind : std::uint8_t { Items, Layer } kind = Kind::Items;
    ByteTarget* bytes = nullptr;               // the target of an Items task, or the target a Layer task composites onto:
    svgx::FloatImage* image = nullptr;         // the final image, or a float buffer
    const std::vector<VecPath>* paths = nullptr;
    const std::vector<VecLayer>* layers = nullptr;
    std::size_t* li = nullptr;
    std::size_t i = 0, hi = 0;                 // Items: the paths still to draw are [i, hi)
    std::size_t my = 0, layer_hi = 0;          // Layer: its index in `layers` and the end of its paths
    const VecFilter* filter = nullptr;
    double fm[6] = {1, 0, 0, 1, 0, 0};
    std::unique_ptr<svgx::FloatImage> buf;     // Layer: the content, then the result
    std::unique_ptr<svgx::FloatImage> mask_buf;
    std::unique_ptr<std::size_t> mask_li;
    bool masking = false;                      // Layer: the content of its mask is being drawn
};
using RenderTasks = std::vector<RenderTask>;

[[nodiscard]] svgx::PixelRect target_rect(const RenderTask& t) { return t.bytes != nullptr ? t.bytes->rect() : t.image->r; }

// The layer at `layers[my]` inside `paths` (`li` is already past it): false when nothing is drawn, else its tasks are pushed.
bool begin_layer(Raster& r, RenderTasks& tasks, const RenderTask& in, std::size_t my) {
    const std::vector<VecPath>& paths = *in.paths;
    const std::vector<VecLayer>& layers = *in.layers;
    const VecLayer& layer = layers[my];
    const std::size_t lo = layer.first, hi = std::min(paths.size(), static_cast<std::size_t>(layer.first) + layer.count);
    svgx::PixelRect rect = paths_pixels(r, paths, lo, hi);
    const VecFilter* filter = layer.filter >= 0 && static_cast<std::size_t>(layer.filter) < r.doc.filters.size() ? &r.doc.filters[static_cast<std::size_t>(layer.filter)] : nullptr;
    double fm[6] = {1, 0, 0, 1, 0, 0};
    if (filter != nullptr) {
        // user space to device pixels: the matrix of the filter, then the scale of the rasterisation
        const float* m = filter->matrix;
        fm[0] = static_cast<double>(r.sx) * static_cast<double>(m[0]); fm[1] = static_cast<double>(r.sy) * static_cast<double>(m[1]);
        fm[2] = static_cast<double>(r.sx) * static_cast<double>(m[2]); fm[3] = static_cast<double>(r.sy) * static_cast<double>(m[3]);
        fm[4] = static_cast<double>(r.sx) * static_cast<double>(m[4]); fm[5] = static_cast<double>(r.sy) * static_cast<double>(m[5]);
        svgx::PixelRect region;
        if (!svgx::filter_region_pixels(*filter, fm, target_rect(in), region)) return false;  // an empty region: nothing is drawn
        rect = region;  // content outside it does not reach the filter, and the result cannot leave it
    } else {
        const svgx::PixelRect area = target_rect(in);
        rect = svgx::PixelRect{std::max(rect.x0, area.x0), std::max(rect.y0, area.y0), std::min(rect.x1, area.x1), std::min(rect.y1, area.y1)};
    }
    auto buf = std::make_unique<svgx::FloatImage>();
    if (!take_layer(r, *buf, rect)) return false;
    RenderTask layer_task;
    layer_task.kind = RenderTask::Kind::Layer;
    layer_task.bytes = in.bytes; layer_task.image = in.image;
    layer_task.paths = in.paths; layer_task.layers = in.layers; layer_task.li = in.li;
    layer_task.my = my; layer_task.layer_hi = hi;
    layer_task.filter = filter;
    for (int k = 0; k < 6; ++k) layer_task.fm[k] = fm[k];
    layer_task.buf = std::move(buf);
    RenderTask content;
    content.kind = RenderTask::Kind::Items;
    content.image = layer_task.buf.get();
    content.paths = in.paths; content.layers = in.layers; content.li = in.li;
    content.i = lo; content.hi = hi;
    tasks.push_back(std::move(layer_task));
    tasks.push_back(std::move(content));
    return true;
}

// Composites the finished layer onto its target, and gives its memory back.
void finish_layer(Raster& r, RenderTask& t) {
    const VecLayer& layer = (*t.layers)[t.my];
    svgx::FloatImage& buf = *t.buf;
    auto composite = [&](auto& tgt) {
        for (int y = buf.r.y0; y < buf.r.y1; ++y) for (int x = buf.r.x0; x < buf.r.x1; ++x) {
            const float* d = buf.at(x, y);
            const float a = d[3];
            if (!(a > 0)) continue;
            tgt.blend(x, y, Paint4{std::min(1.0f, d[0] / a), std::min(1.0f, d[1] / a), std::min(1.0f, d[2] / a), std::min(1.0f, a)}, layer.opacity);
        }
    };
    if (t.bytes != nullptr) composite(*t.bytes);
    else { LayerTarget lt{*t.image}; composite(lt); }
    give_back(r, buf);
}

void run_render(Raster& r, RenderTasks& tasks) {
    while (!tasks.empty()) {
        if (tasks.back().kind == RenderTask::Kind::Items) {
            RenderTask& t = tasks.back();
            const std::vector<VecPath>& paths = *t.paths;
            const std::vector<VecLayer>& layers = *t.layers;
            std::size_t& li = *t.li;
            bool started = false;
            while (t.i < t.hi && t.i < paths.size()) {
                if (li < layers.size() && static_cast<std::size_t>(layers[li].first) == t.i && layers[li].count > 0) {
                    const std::size_t my = li++;
                    t.i = std::min(t.hi, static_cast<std::size_t>(layers[my].first) + layers[my].count);
                    if (begin_layer(r, tasks, t, my)) { started = true; break; }  // pushes: `t` is not used after this
                    while (li < layers.size() && static_cast<std::size_t>(layers[li].first) < std::min(paths.size(), static_cast<std::size_t>(layers[my].first) + layers[my].count)) ++li;  // nothing of it is drawn; skip the layers inside
                } else {
                    if (t.bytes != nullptr) draw_path(r, paths[t.i], *t.bytes);
                    else { LayerTarget lt{*t.image}; draw_path(r, paths[t.i], lt); }
                    ++t.i;
                }
            }
            if (!started) tasks.pop_back();
            continue;
        }
        RenderTask& t = tasks.back();
        const VecLayer& layer = (*t.layers)[t.my];
        svgx::FloatImage& buf = *t.buf;
        if (!t.masking) {
            // the content is drawn: the layers nested inside are behind us
            const std::vector<VecLayer>& layers = *t.layers;
            while (*t.li < layers.size() && static_cast<std::size_t>(layers[*t.li].first) < t.layer_hi) ++*t.li;
            bool ok = true;
            if (t.filter != nullptr) {
                svgx::FloatImage out;
                ContentHost host{r};
                if (svgx::apply_filter(*t.filter, t.fm, buf, out, r.limits, &host)) { give_back(r, buf); buf = std::move(out); }
                else ok = false;
            }
            // the clip paths of the layer cut the result with the 4x4 sample grid of the rasteriser
            if (ok) for (const std::int32_t k : layer.clip_paths) {
                const ClipCoverage* cm = clip_coverage(r, k);
                if (cm == nullptr) { ok = false; break; }
                for (int y = buf.r.y0; y < buf.r.y1; ++y) {
                    for (int x = buf.r.x0; x < buf.r.x1; ++x) {
                        int hits = 0;
                        for (int yy = 0; yy < 4; ++yy) for (int xx = 0; xx < 4; ++xx) hits += cm->hit(x, y, xx, yy) ? 1 : 0;
                        if (hits == 16) continue;
                        float* d = buf.at(x, y);
                        const float f = static_cast<float>(hits) / 16.0f;
                        d[0] *= f; d[1] *= f; d[2] *= f; d[3] *= f;
                    }
                }
            }
            // the mask: its content drawn into a buffer of the same pixels, then its alpha or luminance times the layer
            if (ok && layer.mask >= 0 && static_cast<std::size_t>(layer.mask) < r.doc.masks.size()) {
                const VecMask& mk = r.doc.masks[static_cast<std::size_t>(layer.mask)];
                auto mb = std::make_unique<svgx::FloatImage>();
                if (take_layer(r, *mb, buf.r)) {
                    t.mask_buf = std::move(mb);
                    t.mask_li = std::make_unique<std::size_t>(0);
                    t.masking = true;
                    RenderTask content;
                    content.kind = RenderTask::Kind::Items;
                    content.image = t.mask_buf.get();
                    content.paths = &mk.paths; content.layers = &mk.layers; content.li = t.mask_li.get();
                    content.i = 0; content.hi = mk.paths.size();
                    tasks.push_back(std::move(content));  // `t` is not used after this
                    continue;
                }
                ok = false;  // no memory or time left for the mask: the element is not drawn (a mask of nothing is transparent)
            }
            if (ok) finish_layer(r, t); else give_back(r, buf);
            tasks.pop_back();
            continue;
        }
        // the content of the mask is drawn
        const VecMask& mk = r.doc.masks[static_cast<std::size_t>(layer.mask)];
        svgx::FloatImage& mb = *t.mask_buf;
        for (int y = buf.r.y0; y < buf.r.y1; ++y) for (int x = buf.r.x0; x < buf.r.x1; ++x) {
            const float* m = mb.at(x, y);
            float v = m[3];
            if (!mk.alpha) {
                // luminance of the non-premultiplied colour, in linearRGB when asked, times the alpha (CSS Masking 1 7.10.1, which names the SVG 1.1 coefficients 0.2125, 0.7154 and 0.0721)
                float c[3] = {0, 0, 0};
                if (m[3] > 0) for (int k = 0; k < 3; ++k) c[k] = m[k] / m[3];
                if (mk.linear_rgb) for (float& q : c) q = svgx::srgb_to_linear(q);
                v = (0.2125f * c[0] + 0.7154f * c[1] + 0.0721f * c[2]) * m[3];
            }
            v = std::clamp(v, 0.0f, 1.0f);
            float* d = buf.at(x, y);
            d[0] *= v; d[1] *= v; d[2] *= v; d[3] *= v;
        }
        give_back(r, mb);
        finish_layer(r, t);
        tasks.pop_back();
    }
}

void render_into(Raster& r, const std::vector<VecPath>& paths, const std::vector<VecLayer>& layers, std::size_t& li, std::size_t lo, std::size_t hi, ByteTarget* bytes, svgx::FloatImage* image) {
    RenderTasks tasks;
    RenderTask t;
    t.kind = RenderTask::Kind::Items;
    t.bytes = bytes; t.image = image;
    t.paths = &paths; t.layers = &layers; t.li = &li;
    t.i = lo; t.hi = hi;
    tasks.push_back(std::move(t));
    run_render(r, tasks);
}

}  // namespace

Image rasterize_vector(const VectorDocument& doc, std::uint32_t width, std::uint32_t height) { return svgx::rasterize_vector_limited(doc, width, height, kMaxLayerWork, kMaxLayerBytes); }

namespace svgx {
static Image rasterize_body(const VectorDocument& doc, std::uint32_t width, std::uint32_t height, std::uint64_t layer_work, std::uint64_t layer_bytes, RasterStats* stats) {
    Image img;
    img.width = width; img.height = height; img.format = PixelFormat::RGBA8; img.srgb = true;
    img.pixels.assign(static_cast<std::size_t>(width) * height * 4, 0);
    const float sx = doc.width > 0 ? static_cast<float>(width) / doc.width : 1, sy = doc.height > 0 ? static_cast<float>(height) / doc.height : 1;
    float device_scale = std::max(std::fabs(sx), std::fabs(sy));
    if (!(device_scale > 0) || !std::isfinite(device_scale)) device_scale = 1;
    std::size_t budget = kMaxFlatPoints;
    const RasterCache cache = build_cache(doc, device_scale, budget);
    Raster r{doc, cache, sx, sy, device_scale, static_cast<int>(width), static_cast<int>(height), budget, svgx::FilterLimits{layer_work, layer_bytes}};
    ByteTarget target{img, width, height};
    std::size_t li = 0;
    render_into(r, doc.paths, doc.layers, li, 0, doc.paths.size(), &target, nullptr);
    if (stats != nullptr) { stats->work = layer_work - r.limits.work; stats->filter_work = r.limits.filter_work; }
    return img;
}

Image rasterize_vector_limited(const VectorDocument& doc, std::uint32_t width, std::uint32_t height, std::uint64_t layer_work, std::uint64_t layer_bytes, RasterStats* stats) {
    Image img;
    on_full_stack([&] { img = rasterize_body(doc, width, height, layer_work, layer_bytes, stats); });
    return img;
}
}  // namespace svgx

namespace {

void import_vector(const ImportInput& in, ImportOutput& out) {
    VectorDocument doc;
    std::string error;
    if (!parse_svg(std::string_view(reinterpret_cast<const char*>(in.bytes.data()), in.bytes.size()), doc, error)) { out.error = error; return; }
    if (const std::string file = platform::join(in.intermediate_dir, "vector.bin"); !platform::write_file(file, serialize_vector(doc))) { out.error = "cannot write the intermediate: " + platform::write_failure(file); return; }
    out.kind = Kind::Vector;
    out.files = {"vector.bin"};
    core::json::Object meta;
    meta.emplace_back("width", core::json::Value(static_cast<double>(doc.width)));
    meta.emplace_back("height", core::json::Value(static_cast<double>(doc.height)));
    meta.emplace_back("paths", core::json::Value(static_cast<std::int64_t>(doc.paths.size())));
    out.metadata = core::json::Value(std::move(meta));
}

int cmd_svg_render(std::span<const std::string_view> args) {
    if (args.size() < 2) { std::printf("usage: jage svg-render <file.svg> <out.png> [--width 256]\n"); return 2; }
    std::string text;
    VectorDocument doc;
    std::string error;
    if (!platform::read_text(args[0], text) || !parse_svg(text, doc, error)) { std::printf("cannot parse: %s\n", error.c_str()); return 1; }
    std::uint32_t w = 256;
    for (std::size_t i = 2; i + 1 < args.size(); ++i) if (args[i] == "--width") w = static_cast<std::uint32_t>(std::atoi(std::string(args[i + 1]).c_str()));
    const std::uint32_t h = std::max(1u, static_cast<std::uint32_t>(jage::core::saturate_cast<long>(std::round(static_cast<double>(w) * static_cast<double>(doc.height) / static_cast<double>(doc.width > 0 ? doc.width : 1)))));
    const Image img = rasterize_vector(doc, w, h);
    if (!platform::write_file(args[1], encode_png(img))) { std::printf("cannot write %s: %s\n", std::string(args[1]).c_str(), platform::write_failure(args[1]).c_str()); return 1; }
    std::printf("%s: %.0fx%.0f units, %zu paths, rendered %ux%u\n", std::string(args[0]).c_str(), static_cast<double>(doc.width), static_cast<double>(doc.height), doc.paths.size(), w, h);
    return 0;
}

// Test-scene probe: a small icon with a clip path, a luminance mask, an offset filter, a square-capped stroke.
bool probe_vector_clip_mask_filter() {
    const char* text =
        "<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"0 0 100 100\"><defs><clipPath id=\"c\"><circle cx=\"25\" cy=\"25\" r=\"20\"/></clipPath>"
        "<mask id=\"m\" maskUnits=\"userSpaceOnUse\" x=\"0\" y=\"0\" width=\"100\" height=\"100\"><rect x=\"50\" width=\"50\" height=\"50\" fill=\"#808080\"/></mask>"
        "<filter id=\"f\" filterUnits=\"userSpaceOnUse\" x=\"0\" y=\"0\" width=\"100\" height=\"100\" color-interpolation-filters=\"sRGB\"><feOffset dx=\"10\" dy=\"10\"/></filter></defs>"
        "<rect width=\"50\" height=\"50\" fill=\"#f00\" clip-path=\"url(#c)\"/><rect x=\"50\" width=\"50\" height=\"50\" fill=\"#0f0\" mask=\"url(#m)\"/>"
        "<rect y=\"50\" width=\"20\" height=\"20\" fill=\"#00f\" filter=\"url(#f)\"/><path d=\"M60 80 H90\" stroke=\"#000\" stroke-width=\"10\" stroke-linecap=\"square\" fill=\"none\"/>"
        "<rect x=\"0\" y=\"90\" width=\"10\" height=\"10\" fill=\"color-mix(in srgb, red, blue)\"/></svg>";
    VectorDocument doc;
    std::string error;
    if (!parse_svg(text, doc, error)) { core::emit(core::Severity::Error, "assets", "vector probe: the document does not parse"); return false; }
    const Image img = rasterize_vector(doc, 100, 100);
    auto at = [&](std::uint32_t x, std::uint32_t y) { return img.pixels.data() + (static_cast<std::size_t>(y) * 100 + x) * 4; };
    auto is = [&](std::uint32_t x, std::uint32_t y, int r, int g, int b, int a) {
        const std::uint8_t* c = at(x, y);
        return std::abs(c[0] - r) <= 1 && std::abs(c[1] - g) <= 1 && std::abs(c[2] - b) <= 1 && std::abs(c[3] - a) <= 1;
    };
    const struct { const char* what; bool pass; } checks[] = {
        {"clip path keeps the inside of its circle", is(25, 25, 255, 0, 0, 255)},
        {"clip path removes the corner", at(2, 2)[3] == 0},
        {"a grey luminance mask is half", is(75, 25, 0, 255, 0, 128)},
        {"nothing below the masked rect", at(75, 60)[3] == 0},
        {"the filter moves the square by 10, 10", is(20, 70, 0, 0, 255, 255)},
        {"the square is gone from where it was", at(5, 55)[3] == 0},
        {"the square cap reaches 5 units before the line", is(55, 80, 0, 0, 0, 255)},
        {"and no further", at(54, 80)[3] == 0},
        {"color-mix(in srgb, red, blue) rounds 127.5 up", is(5, 95, 128, 0, 128, 255)},
    };
    bool ok = true;
    for (const auto& c : checks) if (!c.pass) { ok = false; core::emit(core::Severity::Error, "assets", std::string("vector probe: ") + c.what); }
    return ok;
}

}  // namespace

void register_vector_importer() {
    register_importer(Importer{"vector", {".svg"}, 6, Kind::Vector, &import_vector});
}

}  // namespace jage::assets

JAGE_TEST_SCENE_PROBE("vector-clip-mask-filter", "assets", &jage::assets::probe_vector_clip_mask_filter);
JAGE_COMMAND("svg-render", "assets", "parse an SVG and rasterise it to a PNG at a width", "<file.svg> <out.png> [--width 256]", &jage::assets::cmd_svg_render, None,
             {.values = "width", .first = 2});
