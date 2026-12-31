// FBX binary (7.1 to 7.7) and ASCII (7.x) into the model intermediate, own code; imports land in the same intermediate as glTF.
#include <algorithm>
#include <charconv>
#include <cmath>
#include <initializer_list>
#include <cstring>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <limits>
#include <map>
#include <set>

#include "model_float.hpp"
#include "shape_names.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/model.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/diagnostics.hpp"

namespace jage::assets {
namespace {

using FaceTriangle = std::array<std::size_t, 3>;

bool has_area(const Vec3& a, const Vec3& b, const Vec3& c) {
    const double x = static_cast<double>(b.x) - static_cast<double>(a.x), y = static_cast<double>(b.y) - static_cast<double>(a.y), z = static_cast<double>(b.z) - static_cast<double>(a.z);
    const double u = static_cast<double>(c.x) - static_cast<double>(a.x), v = static_cast<double>(c.y) - static_cast<double>(a.y), w = static_cast<double>(c.z) - static_cast<double>(a.z);
    return x * v != y * u || y * w != z * v || z * u != x * w;
}

bool triangulate_face(const std::vector<Vec3>& points, std::vector<FaceTriangle>& triangles) {
    triangles.clear();
    if (points.size() == 3) {
        if (!has_area(points[0], points[1], points[2])) return false;
        triangles.push_back({0, 1, 2});
        return true;
    }
    std::vector<std::size_t> ring;
    const auto distance = [&](std::size_t i, std::size_t j) {
        const double x = static_cast<double>(points[i].x) - static_cast<double>(points[j].x);
        const double y = static_cast<double>(points[i].y) - static_cast<double>(points[j].y);
        const double z = static_cast<double>(points[i].z) - static_cast<double>(points[j].z);
        return x * x + y * y + z * z;
    };
    for (std::size_t i = 0; i < points.size(); ++i)
        if (ring.empty() || distance(ring.back(), i) != 0) ring.push_back(i);
    if (ring.size() > 1 && distance(ring.front(), ring.back()) == 0) ring.pop_back();
    if (ring.size() < 3) return false;
    double nx = 0, ny = 0, nz = 0;
    for (std::size_t i = 0; i < ring.size(); ++i) {
        const Vec3& a = points[ring[i]];
        const Vec3& b = points[ring[(i + 1) % ring.size()]];
        nx += (static_cast<double>(a.y) - static_cast<double>(b.y)) * (static_cast<double>(a.z) + static_cast<double>(b.z));
        ny += (static_cast<double>(a.z) - static_cast<double>(b.z)) * (static_cast<double>(a.x) + static_cast<double>(b.x));
        nz += (static_cast<double>(a.x) - static_cast<double>(b.x)) * (static_cast<double>(a.y) + static_cast<double>(b.y));
    }
    // Signed area projected on the Newell plane, scaled by the normal length.
    const auto turn = [&](std::size_t i, std::size_t j, std::size_t k) {
        const Vec3& a = points[i];
        const Vec3& b = points[j];
        const Vec3& c = points[k];
        const double x = static_cast<double>(b.x) - static_cast<double>(a.x), y = static_cast<double>(b.y) - static_cast<double>(a.y), z = static_cast<double>(b.z) - static_cast<double>(a.z);
        const double u = static_cast<double>(c.x) - static_cast<double>(a.x), v = static_cast<double>(c.y) - static_cast<double>(a.y), w = static_cast<double>(c.z) - static_cast<double>(a.z);
        return nx * (y * w - z * v) + ny * (z * u - x * w) + nz * (x * v - y * u);
    };
    if (!(nx * nx + ny * ny + nz * nz > 0)) return false;
    if (ring.size() == 4) {
        const auto [a, b, c, d] = std::array{ring[0], ring[1], ring[2], ring[3]};
        const bool ac = turn(a, b, c) > 0 && turn(a, c, d) > 0;
        const bool bd = turn(b, c, d) > 0 && turn(b, d, a) > 0;
        if (!ac && !bd) return false;
        if (bd && (!ac || distance(b, d) < distance(a, c))) triangles = {{a, b, d}, {b, c, d}};
        else triangles = {{a, b, c}, {a, c, d}};
        return true;
    }
    const std::size_t n = ring.size();
    bool convex = true;
    for (std::size_t i = 0; i < n; ++i)
        if (turn(ring[i], ring[(i + 1) % n], ring[(i + 2) % n]) <= 0) { convex = false; break; }
    if (convex) {
        for (std::size_t i = 1; i + 1 < n; ++i) triangles.push_back({ring[0], ring[i], ring[i + 1]});
        return true;
    }
    std::size_t work = 0;
    while (ring.size() > 3) {
        const std::size_t m = ring.size();
        bool found = false;
        for (std::size_t i = 0; i < m; ++i) {
            const auto a = ring[(i + m - 1) % m], b = ring[i], c = ring[(i + 1) % m];
            if (turn(a, b, c) <= 0) continue;
            bool clear = true;
            for (const auto q : ring) {
                if (++work > 16'777'216) return false;
                if (q == a || q == b || q == c) continue;
                if (distance(q, a) == 0 || distance(q, b) == 0 || distance(q, c) == 0) continue;
                if (turn(a, b, q) >= 0 && turn(b, c, q) >= 0 && turn(c, a, q) >= 0) { clear = false; break; }
            }
            if (!clear) continue;
            triangles.push_back({a, b, c});
            ring.erase(ring.begin() + static_cast<std::ptrdiff_t>(i));
            found = true;
            break;
        }
        if (!found) return false;
    }
    if (turn(ring[0], ring[1], ring[2]) <= 0) return false;
    triangles.push_back({ring[0], ring[1], ring[2]});
    return true;
}

struct Prop {
    char type = 0;
    double number = 0;
    std::string str;
    std::vector<double> array;  // numeric arrays as doubles
    std::vector<std::int64_t> iarray;
};
struct Node {
    std::string name;
    std::vector<Prop> props;
    std::vector<Node> children;
    const Node* child(std::string_view n) const { for (const Node& c : children) if (c.name == n) return &c; return nullptr; }
    std::vector<const Node*> all(std::string_view n) const { std::vector<const Node*> out; for (const Node& c : children) if (c.name == n) out.push_back(&c); return out; }
    double num(std::size_t i) const { return i < props.size() ? props[i].number : 0; }
    std::int64_t integer(std::size_t i) const { return i < props.size() && props[i].number >= -9.2e18 && props[i].number <= 9.2e18 ? static_cast<std::int64_t>(props[i].number) : 0; }
    const std::string& text(std::size_t i) const { static const std::string empty; return i < props.size() ? props[i].str : empty; }
};

struct Cursor {
    const std::uint8_t* p;
    std::size_t size, pos = 0;
    bool ok = true;
    template <typename T> T get() { T v{}; if (pos + sizeof(T) > size) { ok = false; return v; } std::memcpy(&v, p + pos, sizeof(T)); pos += sizeof(T); return v; }
};

bool read_array(Cursor& c, Prop& prop, int elem, const char*& why) {
    const std::uint32_t len = c.get<std::uint32_t>(), enc = c.get<std::uint32_t>(), clen = c.get<std::uint32_t>();
    if (!c.ok || clen > c.size - c.pos) { why = "array data past the end of the file"; return false; }
    if (enc > 1) { why = "array with an unknown encoding"; return false; }
    const std::uint64_t bytes = static_cast<std::uint64_t>(len) * static_cast<std::uint64_t>(elem);
    std::vector<std::uint8_t> raw;
    if (enc == 1) { std::string err; if (!zlib_decompress(std::span<const std::uint8_t>(c.p + c.pos, clen), raw, err, static_cast<std::size_t>(bytes))) { why = "zlib array that does not inflate to its element count"; return false; } }
    else raw.assign(c.p + c.pos, c.p + c.pos + clen);
    c.pos += clen;
    if (raw.size() < bytes) { why = "array shorter than its element count"; return false; }
    prop.array.resize(len);
    prop.iarray.clear();
    for (std::uint32_t i = 0; i < len; ++i) {
        const std::uint8_t* e = raw.data() + static_cast<std::size_t>(i) * static_cast<std::size_t>(elem);
        switch (prop.type) {
            case 'f': { float v; std::memcpy(&v, e, 4); prop.array[i] = static_cast<double>(v); break; }
            case 'd': { double v; std::memcpy(&v, e, 8); prop.array[i] = v; break; }
            case 'i': { std::int32_t v; std::memcpy(&v, e, 4); prop.array[i] = v; prop.iarray.push_back(v); break; }
            case 'l': { std::int64_t v; std::memcpy(&v, e, 8); prop.array[i] = static_cast<double>(v); prop.iarray.push_back(v); break; }
            case 'b': prop.array[i] = e[0] != 0; break;
            default: break;
        }
    }
    return true;
}

constexpr int kMaxNodeDepth = 32;

// a record ends after its own properties and inside its parent (`limit`), so the cursor only moves forward
bool read_node(Cursor& c, Node& out, bool wide, bool& is_null, int depth, std::uint64_t limit, const char*& why) {
    std::uint64_t end, nprops, plen;
    if (wide) { end = c.get<std::uint64_t>(); nprops = c.get<std::uint64_t>(); plen = c.get<std::uint64_t>(); }
    else { end = c.get<std::uint32_t>(); nprops = c.get<std::uint32_t>(); plen = c.get<std::uint32_t>(); }
    const std::uint8_t nlen = c.get<std::uint8_t>();
    if (!c.ok) { why = "record header past the end of the file"; return false; }
    if (end == 0 && nprops == 0 && plen == 0 && nlen == 0) { is_null = true; return true; }
    is_null = false;
    if (depth >= kMaxNodeDepth) { why = "nodes nested deeper than 32 levels"; return false; }
    if (static_cast<std::size_t>(nlen) > c.size - c.pos) { why = "name past the end of the file"; return false; }
    out.name.assign(reinterpret_cast<const char*>(c.p + c.pos), nlen);
    c.pos += nlen;
    for (std::uint64_t i = 0; i < nprops; ++i) {
        Prop p;
        p.type = static_cast<char>(c.get<std::uint8_t>());
        switch (p.type) {
            case 'Y': p.number = c.get<std::int16_t>(); break;
            case 'C': p.number = c.get<std::uint8_t>() != 0; break;
            case 'I': p.number = c.get<std::int32_t>(); break;
            case 'F': p.number = static_cast<double>(c.get<float>()); break;
            case 'D': p.number = c.get<double>(); break;
            case 'L': p.number = static_cast<double>(c.get<std::int64_t>()); break;
            case 'f': if (!read_array(c, p, 4, why)) return false; break;
            case 'd': if (!read_array(c, p, 8, why)) return false; break;
            case 'i': if (!read_array(c, p, 4, why)) return false; break;
            case 'l': if (!read_array(c, p, 8, why)) return false; break;
            case 'b': if (!read_array(c, p, 1, why)) return false; break;
            case 'S': case 'R': { const std::uint32_t len = c.get<std::uint32_t>(); if (!c.ok || len > c.size - c.pos) { why = "string past the end of the file"; return false; } p.str.assign(reinterpret_cast<const char*>(c.p + c.pos), len); c.pos += len; break; }
            default: why = "unknown property type"; return false;
        }
        if (!c.ok) { why = "property past the end of the file"; return false; }
        out.props.push_back(std::move(p));
    }
    if (end < c.pos || end > limit) { why = "end offset outside its record or its parent"; return false; }
    while (c.pos < end) {
        Node child;
        bool null_record = false;
        if (!read_node(c, child, wide, null_record, depth + 1, end, why)) return false;
        if (null_record) break;
        out.children.push_back(std::move(child));
    }
    c.pos = static_cast<std::size_t>(end);
    return true;
}

// ASCII FBX 7.x: `Name: value, ... {children}` and `Name: *N { a: v,v,... }` lines into the tree the binary reader builds.
struct AsciiParser {
    std::string_view s;
    std::size_t i = 0;
    std::string error;

    bool fail(const char* what) {
        if (error.empty()) {
            std::size_t line = 1;
            for (std::size_t k = 0; k < i && k < s.size(); ++k) if (s[k] == '\n') ++line;
            error = std::string("fbx: ") + what + " at line " + std::to_string(line);
        }
        return false;
    }
    bool at_end() const { return i >= s.size(); }
    char peek() const { return i < s.size() ? s[i] : '\0'; }
    void skip_blanks() { while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r')) ++i; }
    void skip_space() {  // blanks, newlines and ';' comments
        for (;;) {
            skip_blanks();
            if (i < s.size() && s[i] == '\n') { ++i; continue; }
            if (i < s.size() && s[i] == ';') { while (i < s.size() && s[i] != '\n') ++i; continue; }
            return;
        }
    }
    static bool is_word(char c) { return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_'; }
    static bool is_number_char(char c) { return (c >= '0' && c <= '9') || c == '+' || c == '-' || c == '.' || c == 'e' || c == 'E'; }
    static bool parse_double(std::string_view tok, double& d) {
        if (tok.starts_with('+')) tok.remove_prefix(1);
#if defined(__APPLE__)
        char buf[64];  // the C locale strtod: Apple's libc++ has no floating-point from_chars at the deployment target
        if (tok.size() >= sizeof buf) return false;
        std::memcpy(buf, tok.data(), tok.size());
        buf[tok.size()] = 0;
        char* end = nullptr;
        d = strtod_l(buf, &end, nullptr);
        return end == buf + tok.size();
#else
        const auto r = std::from_chars(tok.data(), tok.data() + tok.size(), d);
        return r.ec == std::errc() && r.ptr == tok.data() + tok.size();
#endif
    }
    bool number_token(double& d, std::int64_t& n, bool& integer) {
        const std::size_t start = i;
        integer = true;
        while (i < s.size() && is_number_char(s[i])) { if (s[i] == '.' || s[i] == 'e' || s[i] == 'E') integer = false; ++i; }
        std::string_view tok = s.substr(start, i - start);
        if (tok.empty()) return fail("expected a number");
        if (integer) {
            std::string_view digits = tok.front() == '+' ? tok.substr(1) : tok;
            const auto r = std::from_chars(digits.data(), digits.data() + digits.size(), n);
            if (r.ec == std::errc() && r.ptr == digits.data() + digits.size()) { d = static_cast<double>(n); return true; }
            integer = false;
        }
        if (!parse_double(tok, d)) return fail("malformed number");
        return true;
    }
    bool parse_string(std::string& out) {
        ++i;  // opening quote
        for (;;) {
            if (i >= s.size()) return fail("unterminated string");
            const char c = s[i++];
            if (c == '"') return true;
            if (c == '\\' && i < s.size() && (s[i] == '"' || s[i] == '\\')) { out += s[i++]; continue; }  // other backslashes stay: Windows paths
            if (c == '&') {
                static constexpr struct { std::string_view name; char ch; } kEntities[] = {{"&quot;", '"'}, {"&amp;", '&'}, {"&apos;", '\''}, {"&lt;", '<'}, {"&gt;", '>'}};
                bool matched = false;
                for (const auto& e : kEntities) if (s.substr(i - 1).starts_with(e.name)) { out += e.ch; i += e.name.size() - 1; matched = true; break; }
                if (matched) continue;
            }
            out += c;
        }
    }
    // one scalar after `Name:`; `*N` only records the array length of the `{ a: ... }` block that follows
    bool parse_value(Node& node, long long& array_count) {
        const char c = peek();
        Prop p;
        if (c == '"') {
            p.type = 'S';
            if (!parse_string(p.str)) return false;
        } else if (c == '*') {
            ++i;
            std::int64_t n = 0;
            double d = 0;
            bool integer = false;
            if (!number_token(d, n, integer) || !integer || n < 0) return fail("malformed array length");
            array_count = n;
            return true;
        } else if (is_number_char(c)) {
            std::int64_t n = 0;
            double d = 0;
            bool integer = false;
            if (!number_token(d, n, integer)) return false;
            p.type = integer ? 'L' : 'D';
            p.number = d;
        } else if (is_word(c)) {
            const std::size_t start = i;
            while (i < s.size() && is_word(s[i])) ++i;
            const char flag = i - start == 1 ? c : '\0';
            if (flag != 'T' && flag != 'Y' && flag != 'C' && flag != 'N' && flag != 'F') { i = start; return fail("unexpected word (flags are T, Y, C, N and F)"); }
            p.type = 'C';
            p.number = flag == 'N' || flag == 'F' ? 0 : 1;
        } else {
            return fail("unexpected character");
        }
        node.props.push_back(std::move(p));
        return true;
    }
    bool parse_array(Node& node, long long count) {
        Prop p;
        p.type = 'd';
        std::vector<std::int64_t> ints;
        bool all_integer = true;
        skip_space();
        if (peek() == 'a') {
            ++i;
            skip_blanks();
            if (peek() != ':') return fail("expected 'a:' in an array block");
            ++i;
        }
        skip_space();
        while (peek() != '}') {
            if (at_end()) return fail("unterminated array block");
            double d = 0;
            std::int64_t n = 0;
            bool integer = false;
            if (!number_token(d, n, integer)) return false;
            p.array.push_back(d);
            if (integer) ints.push_back(n); else all_integer = false;
            skip_space();
            if (peek() == ',') { ++i; skip_space(); }
            else if (peek() != '}') return fail("expected ',' or '}' in an array block");
        }
        ++i;
        if (static_cast<long long>(p.array.size()) != count) return fail("array length differs from its declared count");
        if (all_integer && !p.array.empty()) { p.type = 'l'; p.iarray = std::move(ints); }
        node.props.push_back(std::move(p));
        return true;
    }
    bool parse_block(Node& node, int depth) {
        for (;;) {
            skip_space();
            if (at_end()) return fail("unterminated '{'");
            if (s[i] == '}') { ++i; return true; }
            Node child;
            if (!parse_node(child, depth + 1)) return false;
            node.children.push_back(std::move(child));
        }
    }
    bool parse_node(Node& node, int depth) {
        if (depth >= 32) return fail("nesting deeper than 32 levels");
        const std::size_t start = i;
        while (i < s.size() && is_word(s[i])) ++i;
        if (i == start) return fail("expected a node name");
        node.name.assign(s.substr(start, i - start));
        skip_blanks();
        if (peek() != ':') return fail("expected ':' after the node name");
        ++i;
        skip_blanks();
        long long array_count = -1;
        for (;;) {
            const char c = peek();
            if (at_end() || c == '\n' || c == '{' || c == '}' || c == ';') break;
            // an empty first value (the SDK writes embedded media as "Content: ," and the base64 on the next line)
            if (c == ',') { Prop empty; empty.type = 'S'; node.props.push_back(empty); ++i; skip_space(); continue; }
            if (!parse_value(node, array_count)) return false;
            skip_blanks();
            if (peek() != ',') break;
            ++i;
            skip_space();
        }
        skip_space();
        if (peek() == '{') {
            ++i;
            return array_count >= 0 ? parse_array(node, array_count) : parse_block(node, depth);
        }
        if (array_count >= 0) return fail("array length without its '{' block");
        return true;
    }
};

// "Model::Cube" becomes the binary convention "Cube\0\1Model"; FBX 6.x objects carry no ids and are refused.
bool parse_ascii(std::span<const std::uint8_t> bytes, Node& root, std::string& error) {
    std::string_view text(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    if (text.starts_with("\xEF\xBB\xBF")) text.remove_prefix(3);
    const std::string_view first = text.substr(0, text.find('\n'));
    const std::string_view version = first.substr(6, first.find(' ', 6) == std::string_view::npos ? std::string_view::npos : first.find(' ', 6) - 6);
    if (!version.empty() && version[0] >= '0' && version[0] < '7') { error = "fbx: ASCII FBX " + std::string(version) + " is not supported (its objects carry no ids); export FBX 7.x"; return false; }
    AsciiParser parser;
    parser.s = text;
    for (;;) {
        parser.skip_space();
        if (parser.at_end()) break;
        Node n;
        if (!parser.parse_node(n, 0)) { error = parser.error; return false; }
        root.children.push_back(std::move(n));
    }
    for (Node& objects : root.children) {
        if (objects.name != "Objects") continue;
        for (Node& n : objects.children) {
            if (!n.props.empty() && n.props[0].type == 'S') { error = "fbx: ASCII object '" + n.name + "' has no id (FBX 6.x layout); export FBX 7.x"; return false; }
            if (n.props.size() < 2 || n.props[1].type != 'S') continue;
            std::string& label = n.props[1].str;
            const std::size_t sep = label.find("::");
            if (sep != std::string::npos) label = label.substr(sep + 2) + std::string("\0\1", 2) + label.substr(0, sep);
        }
    }
    return true;
}

// Properties70: P "name" "type" "" "flags" values...
struct Props {
    std::map<std::string, std::vector<double>> values;
    std::map<std::string, std::string> strings;
    void load(const Node& n) {
        const Node* p70 = n.child("Properties70");
        if (p70 == nullptr) return;
        for (const Node& p : p70->children) {
            if (p.name != "P" || p.props.size() < 4) continue;
            std::vector<double> v;
            for (std::size_t i = 4; i < p.props.size(); ++i) { if (p.props[i].type == 'S') strings[p.text(0)] = p.props[i].str; else v.push_back(p.props[i].number); }
            values[p.text(0)] = v;
        }
    }
    double get(const std::string& k, std::size_t i, double def) const { const auto it = values.find(k); return it != values.end() && i < it->second.size() ? it->second[i] : def; }
    bool has(const std::string& k) const { return values.contains(k); }
};
int rotation_order(const Props& p) { const double o = p.get("RotationOrder", 0, 0); return o > -1 && o < 6 ? static_cast<int>(o) : 5; }

Vec4 euler_to_quat(double rx, double ry, double rz, int order) {
    if (!std::isfinite(model_float(rx)) || !std::isfinite(model_float(ry)) || !std::isfinite(model_float(rz)))
        return Vec4{0, 0, 0, std::numeric_limits<float>::infinity()};
    auto axis = [](int a, double deg) { const double h = deg * 3.14159265358979 / 360.0; const double s = jage::core::detmath::sin(h), c = jage::core::detmath::cos(h); return Vec4{model_float(a == 0 ? s : 0), model_float(a == 1 ? s : 0), model_float(a == 2 ? s : 0), model_float(c)}; };
    auto mulq = [](const Vec4& a, const Vec4& b) { return Vec4{a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x, a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z}; };
    const Vec4 qx = axis(0, rx), qy = axis(1, ry), qz = axis(2, rz);
    // FBX rotation orders: 0 XYZ (apply X first: R = Rz * Ry * Rx), 1 XZY, 2 YZX, 3 YXZ, 4 ZXY, 5 ZYX
    switch (order) {
        case 0: return mulq(qz, mulq(qy, qx));
        case 1: return mulq(qy, mulq(qz, qx));
        case 2: return mulq(qx, mulq(qz, qy));
        case 3: return mulq(qz, mulq(qx, qy));
        case 4: return mulq(qy, mulq(qx, qz));
        default: return mulq(qx, mulq(qy, qz));
    }
}
Vec4 quat_mul(const Vec4& a, const Vec4& b) { return Vec4{a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x, a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z}; }

// source: mesa-glu
bool invert4(const float* m, float* inv) {
    float t[16];
    t[0] = m[5] * m[10] * m[15] - m[5] * m[11] * m[14] - m[9] * m[6] * m[15] + m[9] * m[7] * m[14] + m[13] * m[6] * m[11] - m[13] * m[7] * m[10];
    t[4] = -m[4] * m[10] * m[15] + m[4] * m[11] * m[14] + m[8] * m[6] * m[15] - m[8] * m[7] * m[14] - m[12] * m[6] * m[11] + m[12] * m[7] * m[10];
    t[8] = m[4] * m[9] * m[15] - m[4] * m[11] * m[13] - m[8] * m[5] * m[15] + m[8] * m[7] * m[13] + m[12] * m[5] * m[11] - m[12] * m[7] * m[9];
    t[12] = -m[4] * m[9] * m[14] + m[4] * m[10] * m[13] + m[8] * m[5] * m[14] - m[8] * m[6] * m[13] - m[12] * m[5] * m[10] + m[12] * m[6] * m[9];
    t[1] = -m[1] * m[10] * m[15] + m[1] * m[11] * m[14] + m[9] * m[2] * m[15] - m[9] * m[3] * m[14] - m[13] * m[2] * m[11] + m[13] * m[3] * m[10];
    t[5] = m[0] * m[10] * m[15] - m[0] * m[11] * m[14] - m[8] * m[2] * m[15] + m[8] * m[3] * m[14] + m[12] * m[2] * m[11] - m[12] * m[3] * m[10];
    t[9] = -m[0] * m[9] * m[15] + m[0] * m[11] * m[13] + m[8] * m[1] * m[15] - m[8] * m[3] * m[13] - m[12] * m[1] * m[11] + m[12] * m[3] * m[9];
    t[13] = m[0] * m[9] * m[14] - m[0] * m[10] * m[13] - m[8] * m[1] * m[14] + m[8] * m[2] * m[13] + m[12] * m[1] * m[10] - m[12] * m[2] * m[9];
    t[2] = m[1] * m[6] * m[15] - m[1] * m[7] * m[14] - m[5] * m[2] * m[15] + m[5] * m[3] * m[14] + m[13] * m[2] * m[7] - m[13] * m[3] * m[6];
    t[6] = -m[0] * m[6] * m[15] + m[0] * m[7] * m[14] + m[4] * m[2] * m[15] - m[4] * m[3] * m[14] - m[12] * m[2] * m[7] + m[12] * m[3] * m[6];
    t[10] = m[0] * m[5] * m[15] - m[0] * m[7] * m[13] - m[4] * m[1] * m[15] + m[4] * m[3] * m[13] + m[12] * m[1] * m[7] - m[12] * m[3] * m[5];
    t[14] = -m[0] * m[5] * m[14] + m[0] * m[6] * m[13] + m[4] * m[1] * m[14] - m[4] * m[2] * m[13] - m[12] * m[1] * m[6] + m[12] * m[2] * m[5];
    t[3] = -m[1] * m[6] * m[11] + m[1] * m[7] * m[10] + m[5] * m[2] * m[11] - m[5] * m[3] * m[10] - m[9] * m[2] * m[7] + m[9] * m[3] * m[6];
    t[7] = m[0] * m[6] * m[11] - m[0] * m[7] * m[10] - m[4] * m[2] * m[11] + m[4] * m[3] * m[10] + m[8] * m[2] * m[7] - m[8] * m[3] * m[6];
    t[11] = -m[0] * m[5] * m[11] + m[0] * m[7] * m[9] + m[4] * m[1] * m[11] - m[4] * m[3] * m[9] - m[8] * m[1] * m[7] + m[8] * m[3] * m[5];
    t[15] = m[0] * m[5] * m[10] - m[0] * m[6] * m[9] - m[4] * m[1] * m[10] + m[4] * m[2] * m[9] + m[8] * m[1] * m[6] - m[8] * m[2] * m[5];
    const float det = m[0] * t[0] + m[1] * t[4] + m[2] * t[8] + m[3] * t[12];
    if (std::fabs(det) < 1e-12f) return false;
    for (int i = 0; i < 16; ++i) inv[i] = t[i] / det;
    return true;
}
void mul4(const float* a, const float* b, float* out) { for (int c = 0; c < 4; ++c) for (int r = 0; r < 4; ++r) { float s = 0; for (int k = 0; k < 4; ++k) s += a[k * 4 + r] * b[c * 4 + k]; out[c * 4 + r] = s; } }

// a Video's Content: raw bytes in a binary file, base64 text in an ASCII one
std::vector<std::uint8_t> media_bytes(const Node& n) {
    std::string s;
    for (const Prop& p : n.props) { if (p.type == 'R') return std::vector<std::uint8_t>(p.str.begin(), p.str.end()); s += p.str; }
    std::vector<std::uint8_t> out;
    std::uint32_t acc = 0;
    int bits = 0;
    for (const char ch : s) {
        int v = -1;
        if (ch >= 'A' && ch <= 'Z') v = ch - 'A'; else if (ch >= 'a' && ch <= 'z') v = ch - 'a' + 26; else if (ch >= '0' && ch <= '9') v = ch - '0' + 52; else if (ch == '+') v = 62; else if (ch == '/') v = 63;
        if (v < 0) continue;
        acc = (acc << 6) | static_cast<std::uint32_t>(v);
        bits += 6;
        if (bits >= 8) { bits -= 8; out.push_back(static_cast<std::uint8_t>((acc >> bits) & 0xFFu)); }
    }
    return out;
}
struct Obj { const Node* node; std::string type, name, subclass; std::int64_t id; };

std::string_view read_shape_channel(const Obj& ch, const std::map<std::int64_t, Obj>& objs, std::span<const std::int64_t> targets,
                                    std::size_t points, float scale, std::vector<ShapeFrame>& shapes) {
    Props props;
    props.load(*ch.node);
    const Node* percent = ch.node->child("DeformPercent");
    const Node* full = ch.node->child("FullWeights");
    if (targets.empty() || !full || full->props.empty() || full->props[0].array.size() < targets.size()) return "missing or mismatched FullWeights";
    // Blender writes one weight per moved vertex of its one target, its vertex group's
    const auto& weights = full->props[0].array;
    const bool per_vertex = targets.size() == 1 && weights.size() > 1;
    float previous = 0;
    for (std::size_t j = 0; j < targets.size(); ++j) {
        const auto object = objs.find(targets[j]);
        if (object == objs.end()) return "missing geometry";
        const Node& target = *object->second.node;
        const Node* indices = target.child("Indexes");
        const Node* positions = target.child("Vertices");
        if (!indices || indices->props.empty() || !positions || positions->props.empty()) return "missing Indexes or Vertices";
        const auto& ids = indices->props[0].iarray;
        ShapeFrame frame;
        frame.initial = model_float((percent ? percent->num(0) : props.get("DeformPercent", 0, 0)) * 0.01);
        frame.threshold = per_vertex ? 1.0f : model_float(weights[j] * 0.01);
        if (!(frame.threshold > previous) || !std::isfinite(frame.threshold) || !std::isfinite(frame.initial)) return "invalid weights";
        previous = frame.threshold;
        frame.deltas.resize(ids.size());
        for (std::size_t k = 0; k < ids.size(); ++k) {
            if (ids[k] < 0 || static_cast<std::size_t>(ids[k]) >= points) return "invalid index";
            frame.deltas[k].vertex = static_cast<std::uint32_t>(ids[k]);
        }
        auto read_delta = [&](const Node* attr, Vec3 ShapeDelta::*field, float factor) {
            if (!attr) return true;
            if (attr->props.empty() || attr->props[0].array.size() != ids.size() * 3) return false;
            const auto& data = attr->props[0].array;
            for (std::size_t k = 0; k < ids.size(); ++k) {
                auto& d = frame.deltas[k].*field;
                d = {model_float(data[k * 3]) * factor, model_float(data[k * 3 + 1]) * factor, model_float(data[k * 3 + 2]) * factor};
                if (!std::isfinite(d.x) || !std::isfinite(d.y) || !std::isfinite(d.z)) return false;
            }
            return true;
        };
        if (!read_delta(positions, &ShapeDelta::position, scale) || !read_delta(target.child("Normals"), &ShapeDelta::normal, 1)
            || !read_delta(target.child("Tangents"), &ShapeDelta::tangent, 1)) return "invalid stream";
        if (per_vertex && weights.size() == ids.size()) for (std::size_t k = 0; k < ids.size(); ++k) {
            const float share = model_float(weights[k] * 0.01);
            if (!std::isfinite(share)) return "invalid weights";
            for (Vec3* v : {&frame.deltas[k].position, &frame.deltas[k].normal, &frame.deltas[k].tangent}) *v = {v->x * share, v->y * share, v->z * share};
        }
        std::sort(frame.deltas.begin(), frame.deltas.end(), [](const auto& x, const auto& y) { return x.vertex < y.vertex; });
        for (std::size_t k = 1; k < ids.size(); ++k) if (frame.deltas[k].vertex == frame.deltas[k - 1].vertex) return "repeated index";
        shapes.push_back(std::move(frame));
    }
    return {};
}

}  // namespace


bool load_fbx(std::span<const std::uint8_t> bytes, Model& out, std::string& error) {
    Node root;
    root.name = "root";
    const bool binary = bytes.size() >= 27 && std::memcmp(bytes.data(), "Kaydara FBX Binary  ", 20) == 0;
    const bool ascii = bytes.size() >= 6 && (std::memcmp(bytes.data(), "; FBX ", 6) == 0 || (bytes.size() >= 9 && std::memcmp(bytes.data(), "\xEF\xBB\xBF; FBX ", 9) == 0));
    if (!binary && !ascii) { error = "fbx: neither a binary FBX (Kaydara FBX Binary) nor an ASCII FBX (; FBX 7 header)"; return false; }
    if (ascii && !binary) {
        if (!parse_ascii(bytes, root, error)) return false;
    } else {
        std::uint32_t version;
        std::memcpy(&version, bytes.data() + 23, 4);
        const bool wide = version >= 7500;
        Cursor c{bytes.data(), bytes.size(), 27};
        while (c.pos < c.size) {
            Node n;
            bool null_record = false;
            const char* why = "";
            if (!read_node(c, n, wide, null_record, 0, c.size, why)) { error = std::string("fbx: corrupt node record: ") + why; return false; }
            if (null_record) break;
            root.children.push_back(std::move(n));
        }
    }
    const Node* objects = root.child("Objects");
    const Node* connections = root.child("Connections");
    if (objects == nullptr || connections == nullptr) { error = "fbx: no Objects or Connections"; return false; }
    double unit = 1.0;
    if (const Node* gs = root.child("GlobalSettings")) {
        Props p;
        p.load(*gs);
        unit = p.get("UnitScaleFactor", 0, 1.0);
        const auto axis = [&](const char* name, int fallback) { const double v = p.get(name, 0, fallback); return v >= -8 && v <= 8 ? static_cast<int>(v) : -9; };
        // FBX TimeMode 14 takes CustomFrameRate.
        static constexpr double kRates[] = {0, 120, 100, 60, 50, 48, 30, 30, 29.97, 29.97, 25, 24, 1000, 23.976, 0, 96, 72, 59.94};
        const double mode = p.get("TimeMode", 0, 0);
        if (mode == 14) {
            const double rate = p.get("CustomFrameRate", 0, 0);
            if (std::isfinite(rate) && rate > 0) out.frame_rate = rate;
        }
        else if (mode >= 1 && mode <= 17 && mode == std::floor(mode)) out.frame_rate = kRates[static_cast<std::size_t>(mode)];
        out.axes = ModelAxes{axis("UpAxis", 1), axis("UpAxisSign", 1), axis("FrontAxis", 2), axis("FrontAxisSign", 1), axis("CoordAxis", 0), axis("CoordAxisSign", 1)};
    }
    const float scale = model_float(unit * 0.01);  // FBX centimetres to metres
    out.unit_metres = unit * 0.01;
    const Node* creator = root.child("Creator");
    const bool jage_written = creator != nullptr && creator->text(0) == "JAGE";
    // Blender's exporter may keep its own axes (+Z up, -Y front) below the roots; convert_model_space decides per root
    if (creator != nullptr && creator->text(0).starts_with("Blender")) out.content_axes = ModelAxes{2, 1, 1, -1, 0, 1};
    std::map<std::int64_t, Obj> objs;
    for (const Node& n : objects->children) {
        if (n.props.size() < 3) continue;
        Obj o{&n, n.name, n.text(1), n.text(2), n.integer(0)};
        const std::size_t nul = o.name.find('\0');
        if (nul != std::string::npos) o.name = o.name.substr(0, nul);
        // a node's control characters become _ (a tab in a store asset's name)
        if (o.type == "Model") for (char& ch : o.name) if (static_cast<unsigned char>(ch) < 0x20 || ch == 0x7F) ch = '_';
        objs[o.id] = o;
    }
    struct Conn { std::int64_t child, parent; std::string prop; };
    std::vector<Conn> conns;
    for (const Node& n : connections->children) { if (n.name != "C" || n.props.size() < 3) continue; conns.push_back(Conn{n.integer(1), n.integer(2), n.props.size() > 3 ? n.text(3) : ""}); }
    // connections by parent and by child in file order, so a lookup costs its own connections and not the whole list
    std::multimap<std::int64_t, std::size_t> by_parent, by_child;
    for (std::size_t k = 0; k < conns.size(); ++k) { by_parent.emplace(conns[k].parent, k); by_child.emplace(conns[k].child, k); }
    auto children_of = [&](std::int64_t parent, std::string_view type) { std::vector<std::int64_t> out2; for (auto [b, e] = by_parent.equal_range(parent); b != e; ++b) { const Conn& cn = conns[b->second]; const auto it = objs.find(cn.child); if (it != objs.end() && (type.empty() || it->second.type == type)) out2.push_back(cn.child); } return out2; };
    auto parents_of = [&](std::int64_t child, std::string_view type) { std::vector<std::int64_t> out2; for (auto [b, e] = by_child.equal_range(child); b != e; ++b) { const Conn& cn = conns[b->second]; const auto it = objs.find(cn.parent); if (it != objs.end() && (type.empty() || it->second.type == type)) out2.push_back(cn.parent); } return out2; };
    // bind poses (Pose objects of type BindPose): each node's global matrix when the skins were bound
    std::vector<std::map<std::int64_t, std::array<float, 16>>> bind_poses;
    for (const auto& [pid, po] : objs) {
        if (po.type != "Pose" || po.subclass != "BindPose") continue;
        std::map<std::int64_t, std::array<float, 16>> pose;
        for (const Node& pn : po.node->children) {
            if (pn.name != "PoseNode") continue;
            const Node* nn = pn.child("Node");
            const Node* mn = pn.child("Matrix");
            if (nn == nullptr || mn == nullptr || nn->props.empty() || mn->props.empty() || mn->props[0].array.size() != 16) continue;
            std::array<float, 16> m{};
            for (int k = 0; k < 16; ++k) m[static_cast<std::size_t>(k)] = model_float(mn->props[0].array[static_cast<std::size_t>(k)]);
            m[12] *= scale; m[13] *= scale; m[14] *= scale;
            pose[nn->integer(0)] = m;
        }
        if (!pose.empty()) bind_poses.push_back(std::move(pose));
    }
    // the bind global of a node: from the bind pose that also holds `with` (the mesh), else any bind pose holding it
    auto bind_global = [&](std::int64_t node, std::int64_t with, std::array<float, 16>& out_m) {
        const std::map<std::int64_t, std::array<float, 16>>* fallback = nullptr;
        for (const auto& pose : bind_poses) {
            if (!pose.contains(node)) continue;
            if (pose.contains(with)) { out_m = pose.at(node); return true; }
            if (fallback == nullptr) fallback = &pose;
        }
        if (fallback != nullptr) { out_m = fallback->at(node); return true; }
        return false;
    };
    struct ClusterBind {
        std::array<float, 16> link{};
        Mat4 offset;
        bool verified = false;
    };
    std::vector<std::vector<ClusterBind>> cluster_binds;
    std::vector<std::vector<std::array<float, 16>>> skin_binds;  // per skin, per joint: the bind global the inverse bind undoes
    // materials
    std::map<std::int64_t, int> material_index;
    for (const auto& [id, o] : objs) {
        if (o.type != "Material") continue;
        Props p;
        p.load(*o.node);
        MaterialData md;
        md.name = o.name;
        md.base_color = Vec4{model_float(p.get("DiffuseColor", 0, 0.8)), model_float(p.get("DiffuseColor", 1, 0.8)), model_float(p.get("DiffuseColor", 2, 0.8)), 1.0f};
        md.metallic = model_float(p.get("ReflectionFactor", 0, 0.0));
        const double shininess = p.get("Shininess", 0, p.get("ShininessExponent", 0, 0.0));
        md.roughness = model_float(std::clamp(1.0 - std::sqrt(std::max(0.0, shininess)) / 10.0, 0.0, 1.0));
        md.emissive = Vec3{model_float(p.get("EmissiveColor", 0, 0) * p.get("EmissiveFactor", 0, 1)), model_float(p.get("EmissiveColor", 1, 0) * p.get("EmissiveFactor", 0, 1)), model_float(p.get("EmissiveColor", 2, 0) * p.get("EmissiveFactor", 0, 1))};
        for (auto [b, e] = by_parent.equal_range(id); b != e; ++b) {
            const Conn& cn = conns[b->second];
            const auto it = objs.find(cn.child);
            if (it == objs.end() || it->second.type != "Texture") continue;
            std::string file, other;
            const Node* rf = it->second.node->child("RelativeFilename");
            const Node* fn = it->second.node->child("FileName");
            if (rf != nullptr && !rf->text(0).empty()) { file = rf->text(0); if (fn != nullptr) other = fn->text(0); }
            else if (fn != nullptr) file = fn->text(0);
            for (char& ch : file) if (ch == '\\') ch = '/';
            for (char& ch : other) if (ch == '\\') ch = '/';
            // a Video below the texture with Content carries the image in the file (Blender's and Maya's embed media)
            std::vector<std::uint8_t> content;
            for (auto [vb, ve] = by_parent.equal_range(cn.child); vb != ve && content.empty(); ++vb) {
                const auto vit = objs.find(conns[vb->second].child);
                if (vit == objs.end() || vit->second.type != "Video") continue;
                if (const Node* c = vit->second.node->child("Content")) content = media_bytes(*c);
            }
            if (!content.empty()) {
                const auto same = std::find(out.images.begin(), out.images.end(), "embedded:" + file);
                if (same == out.images.end()) { out.images.push_back("embedded:" + file); out.embedded_images.push_back(std::move(content)); out.image_names.push_back({file}); }
                file = "embedded:" + file;
            } else if (std::find(out.images.begin(), out.images.end(), file) == out.images.end()) {
                out.images.push_back(file);
                out.image_names.push_back(other.empty() || other == file ? std::vector<std::string>{file} : std::vector<std::string>{file, other});
            }
            TextureRef ref;
            ref.image = file;
            if (cn.prop == "DiffuseColor") md.base_color_texture = ref;
            else if (cn.prop == "NormalMap" || cn.prop == "Bump") md.normal_texture = ref;
            else if (cn.prop == "EmissiveColor") md.emissive_texture = ref;
            // an opacity map, white opaque as Blender reads it; the import puts it into the base colour map's alpha
            else if (cn.prop == "TransparentColor" || cn.prop == "TransparencyFactor") md.opacity_texture = ref;
            // the layout save_fbx records wins; else a file save_fbx wrote is glTF-packed and another exporter's map is grayscale metallic (Blender, Maya's reflectivity)
            else if (cn.prop == "ReflectionFactor") { md.metallic_roughness_texture = ref; md.metallic_map_gray = p.has("JAGEMetallicMapGray") ? p.get("JAGEMetallicMapGray", 0, 0.0) != 0 : !jage_written; }
        }
        material_index[id] = static_cast<int>(out.materials.size());
        out.materials.push_back(std::move(md));
    }
    // models
    std::map<std::int64_t, int> node_index;
    for (const auto& [id, o] : objs) {
        if (o.type != "Model") continue;
        Props p;
        p.load(*o.node);
        NodeData nd;
        nd.name = o.name;
        nd.bone = o.subclass == "LimbNode" || o.subclass == "Limb" || o.subclass == "Root";
        nd.translation = Vec3{model_float(p.get("Lcl Translation", 0, 0)) * scale, model_float(p.get("Lcl Translation", 1, 0)) * scale, model_float(p.get("Lcl Translation", 2, 0)) * scale};
        nd.scale = Vec3{model_float(p.get("Lcl Scaling", 0, 1)), model_float(p.get("Lcl Scaling", 1, 1)), model_float(p.get("Lcl Scaling", 2, 1))};
        const int order = rotation_order(p);
        Vec4 q = euler_to_quat(p.get("Lcl Rotation", 0, 0), p.get("Lcl Rotation", 1, 0), p.get("Lcl Rotation", 2, 0), order);
        if (p.has("PreRotation")) q = quat_mul(euler_to_quat(p.get("PreRotation", 0, 0), p.get("PreRotation", 1, 0), p.get("PreRotation", 2, 0), 0), q);
        if (p.has("PostRotation")) { Vec4 post = euler_to_quat(p.get("PostRotation", 0, 0), p.get("PostRotation", 1, 0), p.get("PostRotation", 2, 0), 0); post.x = -post.x; post.y = -post.y; post.z = -post.z; q = quat_mul(q, post); }
        nd.rotation = q;
        node_index[id] = static_cast<int>(out.nodes.size());
        out.nodes.push_back(std::move(nd));
    }
    for (const Conn& cn : conns) {
        const auto ci = node_index.find(cn.child), pi = node_index.find(cn.parent);
        if (ci == node_index.end() || !cn.prop.empty()) continue;
        if (pi == node_index.end() || out.nodes[static_cast<std::size_t>(ci->second)].parent >= 0) continue;
        out.nodes[static_cast<std::size_t>(ci->second)].parent = pi->second;
        out.nodes[static_cast<std::size_t>(pi->second)].children.push_back(ci->second);
    }
    {
        std::vector<std::size_t> walk_of(out.nodes.size(), 0);  // the walk up the parents that reached a node first
        for (std::size_t i = 0; i < out.nodes.size(); ++i) {
            for (int p = static_cast<int>(i); p >= 0; p = out.nodes[static_cast<std::size_t>(p)].parent) {
                std::size_t& w = walk_of[static_cast<std::size_t>(p)];
                if (w == i + 1) { error = "fbx: node " + out.nodes[i].name + " is its own ancestor"; return false; }
                if (w != 0) break;
                w = i + 1;
            }
        }
    }
    for (std::size_t i = 0; i < out.nodes.size(); ++i) if (out.nodes[i].parent < 0) out.roots.push_back(static_cast<int>(i));
    // geometry
    bool extra_colors = false;
    std::map<std::int64_t, int> mesh_index;
    std::vector<std::string> former;  // each mesh's name before importer version 7: its geometry's
    std::map<std::int64_t, std::pair<std::int64_t, std::string>> shape_channels;
    std::map<std::int64_t, std::vector<std::int64_t>> geometry_control_point_owner;  // geometry id -> model ids
    for (const auto& [id, o] : objs) {
        if (o.type != "Geometry" || o.subclass != "Mesh") continue;
        const Node* verts = o.node->child("Vertices");
        const Node* pvi = o.node->child("PolygonVertexIndex");
        if (verts == nullptr || pvi == nullptr || verts->props.empty() || pvi->props.empty()) continue;
        const std::vector<double>& v = verts->props[0].array;
        const std::vector<std::int64_t>& idx = pvi->props[0].iarray;
        ShapeNames names;
        std::vector<ShapeFrame> shapes;
        std::map<int, std::vector<std::uint32_t>> control_points;
        for (const auto deformer : children_of(id, "Deformer")) {
            if (objs[deformer].subclass != "BlendShape") continue;
            for (const auto channel : children_of(deformer, "Deformer")) {
                const Obj& ch = objs[channel];
                if (ch.subclass != "BlendShapeChannel") continue;
                const auto first = shapes.size();
                const auto problem = read_shape_channel(ch, objs, children_of(channel, "Geometry"), v.size() / 3, scale, shapes);
                if (!problem.empty()) {
                    shapes.resize(first);
                    core::emit(core::Severity::Warning, "assets", "fbx: skipped shape " + ch.name + " (" + std::string(problem) + ")");
                    continue;
                }
                const auto name = names.add(ch.name);
                for (std::size_t k = first; k < shapes.size(); ++k) shapes[k].name = name;
                const auto owners = parents_of(id, "Model");
                if (!owners.empty()) shape_channels[channel] = {owners.front(), name};
            }
        }
        // polygons
        std::vector<std::vector<std::uint32_t>> polys;
        std::vector<std::uint32_t> cur;
        std::vector<std::uint32_t> poly_of_corner(idx.size());
        for (std::size_t i = 0; i < idx.size(); ++i) {
            std::int64_t k = idx[i];
            const bool last = k < 0;
            if (last) k = ~k;
            if (k < 0 || static_cast<std::uint64_t>(k) >= v.size() / 3) { error = "fbx: polygon index out of range"; return false; }
            cur.push_back(static_cast<std::uint32_t>(k));
            poly_of_corner[i] = static_cast<std::uint32_t>(polys.size());
            if (last) { polys.push_back(cur); cur.clear(); }
        }
        // layer elements
        struct LayerData { std::string mapping, reference; std::vector<double> data; std::vector<std::int64_t> index; int comps = 0; bool present = false; };
        auto parse_layer = [&](const Node* le, const char* data_key, const char* index_key, int comps) {
            LayerData l;
            if (le == nullptr) return l;
            l.present = true;
            l.comps = comps;
            if (const Node* m = le->child("MappingInformationType")) l.mapping = m->text(0);
            if (const Node* r = le->child("ReferenceInformationType")) l.reference = r->text(0);
            if (const Node* d = le->child(data_key); d != nullptr && !d->props.empty()) l.data = d->props[0].array;
            if (const Node* ix = le->child(index_key); ix != nullptr && !ix->props.empty()) l.index = ix->props[0].iarray;
            return l;
        };
        auto layer = [&](const char* name, const char* data_key, const char* index_key, int comps) {
            return parse_layer(o.node->child(name), data_key, index_key, comps);
        };
        const auto color_layers = o.node->all("LayerElementColor");
        extra_colors |= color_layers.size() > 1;
        const Node* first_color = color_layers.empty() ? nullptr : color_layers.front();
        const char* color_index = first_color != nullptr && first_color->child("ColorIndex") == nullptr ? "ColorsIndex" : "ColorIndex";
        LayerData colors = parse_layer(first_color, "Colors", color_index, 4);
        if (colors.mapping == "ByControlPoint") colors.mapping = "ByVertice";
        if (colors.reference == "Index") colors.reference = "IndexToDirect";
        const LayerData normals = layer("LayerElementNormal", "Normals", "NormalsIndex", 3);
        std::array<LayerData, 4> uv_layers;
        {
            const std::vector<const Node*> nodes = o.node->all("LayerElementUV");
            std::vector<const Node*> overflow;
            for (const Node* le : nodes) {
                const std::int64_t layer_idx = !le->props.empty() ? le->integer(0) : -1;
                if (layer_idx >= 0 && layer_idx < 4) {
                    if (!uv_layers[static_cast<std::size_t>(layer_idx)].present)
                        uv_layers[static_cast<std::size_t>(layer_idx)] = parse_layer(le, "UV", "UVIndex", 2);
                    else
                        overflow.push_back(le);
                } else if (layer_idx < 0) {
                    overflow.push_back(le);
                }
            }
            for (const Node* le : overflow) {
                for (LayerData& slot : uv_layers) {
                    if (!slot.present) { slot = parse_layer(le, "UV", "UVIndex", 2); break; }
                }
            }
        }
        const LayerData mats = layer("LayerElementMaterial", "Materials", "Materials", 1);
        auto fetch = [&](const LayerData& l, std::size_t corner, std::uint32_t control_point, std::uint32_t poly, float* out3) -> bool {
            if (!l.present || l.data.empty()) return false;
            std::size_t element;
            if (l.mapping == "ByPolygonVertex") element = corner;
            else if (l.mapping == "ByVertice" || l.mapping == "ByVertex") element = control_point;
            else if (l.mapping == "ByPolygon") element = poly;
            else element = 0;
            if (l.reference == "IndexToDirect" && !l.index.empty()) {
                if (element >= l.index.size() || l.index[element] < 0) return false;
                element = static_cast<std::size_t>(l.index[element]);
            }
            if (element >= l.data.size() / static_cast<std::size_t>(l.comps)) return false;
            for (int k = 0; k < l.comps; ++k) out3[k] = model_float(l.data[element * static_cast<std::size_t>(l.comps) + static_cast<std::size_t>(k)]);
            return true;
        };
        // material per polygon
        // a slot outside the model's materials, negative included, is a polygon without a material
        auto material_of = [&](std::uint32_t poly) -> int {
            if (!mats.present) return 0;
            const Node* le = o.node->child("LayerElementMaterial");
            const Node* mnode = le != nullptr ? le->child("Materials") : nullptr;
            if (mnode == nullptr || mnode->props.empty()) return 0;
            const std::vector<std::int64_t>& arr = mnode->props[0].iarray;
            const std::int64_t slot = mats.mapping == "ByPolygon" && poly < arr.size() ? arr[poly] : arr.empty() ? 0 : arr[0];
            return slot >= 0 && slot <= std::numeric_limits<int>::max() ? static_cast<int>(slot) : -1;
        };
        // skin: every cluster's weights per control point, the eight largest kept and normalised
        std::vector<std::array<std::uint16_t, 8>> joints;
        std::vector<std::array<float, 8>> weights;
        SkinData skin;
        bool has_skin = false, wide_skin = false;
        for (const std::int64_t deformer : children_of(id, "Deformer")) {
            if (objs[deformer].subclass != "Skin") continue;
            has_skin = true;
            skin.name = objs[deformer].name;
            const std::size_t ncp = v.size() / 3;
            joints.assign(ncp, {});
            weights.assign(ncp, {});
            for (const std::int64_t cluster : children_of(deformer, "Deformer")) {
                const Obj& co = objs[cluster];
                if (co.subclass != "Cluster") continue;
                const std::vector<std::int64_t> links = children_of(cluster, "Model");
                if (links.empty() || !node_index.contains(links[0])) continue;
                if (skin.joints.size() > 0xFFFF) { error = "fbx: skin " + skin.name + " has more than 65536 joints"; return false; }
                const std::uint16_t joint = static_cast<std::uint16_t>(skin.joints.size());
                skin.joints.push_back(node_index[links[0]]);
                Mat4 ib;
                // the joint's and the mesh's bind globals: the file's BindPose first, else the cluster's TransformLink and Transform
                const std::vector<std::int64_t> mesh_models = parents_of(id, "Model");
                const std::int64_t mesh_model = mesh_models.empty() ? 0 : mesh_models[0];
                std::array<float, 16> link{}, mesh{};
                bool has_link = bind_global(links[0], mesh_model, link), has_mesh = mesh_model != 0 && bind_global(mesh_model, links[0], mesh);
                const Node* tl = co.node->child("TransformLink");
                const Node* tr = co.node->child("Transform");
                if (cluster_binds.size() <= out.skins.size()) cluster_binds.resize(out.skins.size() + 1);
                ClusterBind& pair = cluster_binds[out.skins.size()].emplace_back();
                if (has_mesh && tl && tr && !tl->props.empty() && !tr->props.empty() &&
                    tl->props[0].array.size() == 16 && tr->props[0].array.size() == 16) {
                    for (std::size_t k = 0; k < 16; ++k) {
                        const float unit_factor = k >= 12 && k < 15 ? scale : 1.0f;
                        pair.link[k] = model_float(tl->props[0].array[k]) * unit_factor;
                        pair.offset.m[k] = model_float(tr->props[0].array[k]) * unit_factor;
                    }
                    float product[16], check[16];
                    mul4(pair.link.data(), pair.offset.m, product);
                    pair.verified = invert4(pair.link.data(), check) && invert4(pair.offset.m, check);
                    for (std::size_t k = 0; k < 16; ++k)
                        if (!std::isfinite(product[k]) || std::fabs(product[k] - mesh[k]) > 1e-4f * std::max(1.0f, std::fabs(mesh[k]))) pair.verified = false;
                }
                if (!has_link && tl != nullptr && tl->props.size() > 0 && tl->props[0].array.size() == 16) {
                    for (int k = 0; k < 16; ++k) link[static_cast<std::size_t>(k)] = model_float(tl->props[0].array[static_cast<std::size_t>(k)]);
                    link[12] *= scale; link[13] *= scale; link[14] *= scale;
                    has_link = true;
                }
                if (!has_mesh && tr != nullptr && !tr->props.empty() && tr->props[0].array.size() == 16) {
                    for (int k = 0; k < 16; ++k) mesh[static_cast<std::size_t>(k)] = model_float(tr->props[0].array[static_cast<std::size_t>(k)]);
                    mesh[12] *= scale; mesh[13] *= scale; mesh[14] *= scale;
                    has_mesh = true;
                }
                float inv[16];
                if (has_link && invert4(link.data(), inv)) {
                    if (has_mesh) mul4(inv, mesh.data(), ib.m);
                    else std::memcpy(ib.m, inv, sizeof inv);
                }
                if (skin_binds.size() <= out.skins.size()) skin_binds.resize(out.skins.size() + 1);
                skin_binds[out.skins.size()].push_back(has_link ? link : std::array<float, 16>{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1});
                skin.inverse_bind.push_back(ib);
                const Node* ixn = co.node->child("Indexes");
                const Node* wn = co.node->child("Weights");
                if (ixn == nullptr || wn == nullptr || ixn->props.empty() || wn->props.empty()) continue;
                for (std::size_t k = 0; k < ixn->props[0].iarray.size() && k < wn->props[0].array.size(); ++k) {
                    const std::size_t cp = static_cast<std::size_t>(ixn->props[0].iarray[k]);
                    if (cp >= ncp) continue;
                    const float w = model_float(wn->props[0].array[k]);
                    if (!(w > 0)) continue;
                    std::size_t slot = 8;
                    for (std::size_t s2 = 0; s2 < 8; ++s2) if (weights[cp][s2] == 0) { slot = s2; break; }
                    if (slot == 8) { slot = 0; for (std::size_t s2 = 1; s2 < 8; ++s2) if (weights[cp][s2] < weights[cp][slot]) slot = s2; if (weights[cp][slot] >= w) continue; }
                    joints[cp][slot] = joint;
                    weights[cp][slot] = w;
                }
            }
            for (std::size_t cp = 0; cp < weights.size(); ++cp) {
                // largest first: the first four are the best four-influence approximation
                std::array<std::size_t, 8> order{0, 1, 2, 3, 4, 5, 6, 7};
                std::stable_sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) { return weights[cp][a] > weights[cp][b]; });
                std::array<std::uint16_t, 8> j{};
                std::array<float, 8> w{};
                float sum = 0;
                for (std::size_t k = 0; k < 8; ++k) { j[k] = joints[cp][order[k]]; w[k] = weights[cp][order[k]]; sum += w[k]; }
                if (sum > 0) for (float& x : w) x /= sum;
                if (w[4] > 0) wide_skin = true;
                joints[cp] = j;
                weights[cp] = w;
            }
        }
        // named after its node, the name a modelling tool shows; a geometry no node holds keeps its own name
        std::string mesh_name = o.name;
        for (const std::int64_t m : parents_of(id, "Model")) if (!objs[m].name.empty()) { mesh_name = objs[m].name; break; }
        former.push_back(o.name.empty() ? mesh_name : o.name);
        // Split each material at normal, UV and RGBA seams.
        const std::vector<std::int64_t> model_mats = [&] { std::vector<std::int64_t> ms; for (const std::int64_t m : parents_of(id, "Model")) for (const std::int64_t mt : children_of(m, "Material")) ms.push_back(mt); return ms; }();
        std::map<int, MeshPrimitive> prims;
        std::map<int, std::map<std::string, std::uint32_t>> dedup;
        // smoothing: a group mask per polygon, or a smooth flag per edge (Edges names each edge's first polygon vertex)
        std::vector<std::uint32_t> poly_groups;
        std::map<std::pair<std::uint32_t, std::uint32_t>, bool> smooth_edge;
        if (const Node* sm = o.node->child("LayerElementSmoothing")) {
            const Node* m = sm->child("MappingInformationType");
            const Node* d = sm->child("Smoothing");
            const std::string mapping = m != nullptr ? m->text(0) : std::string();
            const std::vector<std::int64_t>* data = d != nullptr && !d->props.empty() ? &d->props[0].iarray : nullptr;
            if (data != nullptr && mapping == "ByPolygon" && data->size() == polys.size())
                for (const std::int64_t g : *data) poly_groups.push_back(static_cast<std::uint32_t>(g));
            const Node* en = o.node->child("Edges");
            if (data != nullptr && mapping == "ByEdge" && en != nullptr && !en->props.empty() && en->props[0].iarray.size() == data->size()) {
                std::vector<std::size_t> first(polys.size() + 1, 0);
                for (std::size_t q = 0; q < polys.size(); ++q) first[q + 1] = first[q] + polys[q].size();
                const std::vector<std::int64_t>& edges = en->props[0].iarray;
                for (std::size_t e = 0; e < edges.size(); ++e) {
                    if (edges[e] < 0 || static_cast<std::uint64_t>(edges[e]) >= idx.size()) continue;
                    const std::size_t c = static_cast<std::size_t>(edges[e]);
                    const std::uint32_t q = poly_of_corner[c];
                    if (q >= polys.size()) continue;  // a corner of a trailing polygon without its terminator
                    const std::size_t at = c - first[q], n = polys[q].size();
                    const std::uint32_t a2 = polys[q][at], b2 = polys[q][(at + 1) % n];
                    smooth_edge[{std::min(a2, b2), std::max(a2, b2)}] = (*data)[e] != 0;
                }
            }
        }
        std::vector<Vec3> points;
        std::vector<FaceTriangle> triangles;
        std::size_t dropped = 0, fans = 0;
        bool repaired = false;
        const auto coordinate = [&](double value) {
            const float scaled = model_float(value) * scale;
            if (std::isfinite(scaled)) return scaled;
            repaired = true;
            return 0.0f;
        };
        std::size_t corner = 0;
        for (std::size_t pi2 = 0; pi2 < polys.size(); ++pi2) {
            const std::vector<std::uint32_t>& poly = polys[pi2];
            if (poly.size() < 3) { corner += poly.size(); continue; }
            points.clear();
            for (const std::size_t cp : poly)
                points.push_back({coordinate(v[cp * 3]), coordinate(v[cp * 3 + 1]), coordinate(v[cp * 3 + 2])});
            if (!triangulate_face(points, triangles)) {
                triangles.clear();
                for (std::size_t k = 1; k + 1 < points.size(); ++k)
                    if (has_area(points[0], points[k], points[k + 1])) triangles.push_back({0, k, k + 1});
                if (triangles.empty()) { ++dropped; corner += poly.size(); continue; }
                ++fans;
            }
            const int mslot = material_of(static_cast<std::uint32_t>(pi2));
            MeshPrimitive& prim = prims[mslot];
            if (prim.name.empty()) { prim.name = mesh_name; const int gm = mslot >= 0 && static_cast<std::size_t>(mslot) < model_mats.size() && material_index.contains(model_mats[static_cast<std::size_t>(mslot)]) ? material_index[model_mats[static_cast<std::size_t>(mslot)]] : -1; prim.material = gm; }
            std::vector<std::uint32_t> local;
            for (std::size_t k = 0; k < poly.size(); ++k, ++corner) {
                const std::uint32_t cp = poly[k];
                float n[3] = {0, 0, 0};
                float uv[4][2] = {{0, 0}, {0, 0}, {0, 0}, {0, 0}};
                bool huv[4] = {false, false, false, false};
                float color[4]{};
                const bool hc = fetch(colors, corner, cp, static_cast<std::uint32_t>(pi2), color);
                const bool hn = fetch(normals, corner, cp, static_cast<std::uint32_t>(pi2), n);
                for (std::size_t c = 0; c < 4; ++c) huv[c] = fetch(uv_layers[c], corner, cp, static_cast<std::uint32_t>(pi2), uv[c]);
                char key_buf[224];
                int nlen = std::snprintf(key_buf, sizeof key_buf, "%u|%.4f,%.4f,%.4f|%.5f,%.5f", cp, static_cast<double>(n[0]), static_cast<double>(n[1]), static_cast<double>(n[2]), static_cast<double>(uv[0][0]), static_cast<double>(uv[0][1]));
                for (std::size_t c = 1; c < 4 && nlen > 0 && static_cast<std::size_t>(nlen) < sizeof key_buf; ++c) {
                    if (!uv_layers[c].present) continue;
                    nlen += std::snprintf(key_buf + nlen, sizeof key_buf - static_cast<std::size_t>(nlen), "|%zu:%.5f,%.5f", c, static_cast<double>(uv[c][0]), static_cast<double>(uv[c][1]));
                }
                std::string key(key_buf);
                if (hc) key.append(reinterpret_cast<const char*>(color), sizeof color);
                auto& dm = dedup[mslot];
                const auto it = dm.find(key);
                std::uint32_t vi;
                if (it != dm.end()) vi = it->second;
                else {
                    vi = static_cast<std::uint32_t>(prim.positions.size());
                    dm[key] = vi;
                    if (!shapes.empty()) control_points[mslot].push_back(cp);
                    prim.positions.push_back(points[k]);
                    if (hc) prim.colors.push_back({color[0], color[1], color[2], color[3]});
                    if (hn) prim.normals.push_back(Vec3{n[0], n[1], n[2]});
                    // FBX UVs are bottom-up
                    if (huv[0]) prim.uv0.push_back(Vec2{uv[0][0], 1.0f - uv[0][1]});
                    if (huv[1]) prim.uv1.push_back(Vec2{uv[1][0], 1.0f - uv[1][1]});
                    if (huv[2]) prim.uv2.push_back(Vec2{uv[2][0], 1.0f - uv[2][1]});
                    if (huv[3]) prim.uv3.push_back(Vec2{uv[3][0], 1.0f - uv[3][1]});
                    if (has_skin) {
                        for (std::size_t s2 = 0; s2 < 4; ++s2) { prim.joints.push_back(joints[cp][s2]); prim.weights.push_back(weights[cp][s2]); }
                        if (wide_skin) for (std::size_t s2 = 4; s2 < 8; ++s2) { prim.joints1.push_back(joints[cp][s2]); prim.weights1.push_back(weights[cp][s2]); }
                    }
                }
                local.push_back(vi);
            }
            auto hard = [&](std::size_t from, std::size_t to) -> std::uint8_t {
                if (to != (from + 1) % poly.size() && from != (to + 1) % poly.size()) return 0;
                const auto it = smooth_edge.find({std::min(poly[from], poly[to]), std::max(poly[from], poly[to])});
                return it != smooth_edge.end() && !it->second ? 1 : 0;
            };
            for (const auto& [a, b, c] : triangles) {
                prim.indices.push_back(local[a]); prim.indices.push_back(local[b]); prim.indices.push_back(local[c]);
                if (!poly_groups.empty()) prim.smoothing_groups.push_back(poly_groups[pi2]);
                if (!smooth_edge.empty()) { prim.hard_edges.push_back(hard(a, b)); prim.hard_edges.push_back(hard(b, c)); prim.hard_edges.push_back(hard(c, a)); }
            }
        }
        if (repaired) {
            out.issues.push_back("mesh " + mesh_name + ": a vertex position holds a value that is no finite float; it reads as 0");
            core::emit(core::Severity::Warning, "assets", "fbx: " + out.issues.back());
        }
        if (fans != 0) {
            out.issues.push_back("fbx: " + mesh_name + ": used a triangle fan for " + std::to_string(fans) + " polygons that could not be clipped");
            core::emit(core::Severity::Warning, "assets", out.issues.back());
        }
        if (dropped != 0) {
            out.dropped_polygons += dropped;
            out.issues.push_back("fbx: " + mesh_name + ": dropped " + std::to_string(dropped) + " degenerate polygons");
            core::emit(core::Severity::Warning, "assets", out.issues.back());
        }
        MeshData md;
        md.name = mesh_name;
        int pcount = 0;
        for (auto& [slot, prim] : prims) {
            if (!shapes.empty()) remap_shapes(shapes, control_points[slot], prim);
            prim.name = prims.size() > 1 ? mesh_name + "." + std::to_string(pcount++) : mesh_name;
            if (prim.colors.size() != prim.positions.size()) prim.colors.clear();
            if (prim.normals.size() != prim.positions.size()) prim.normals.clear();
            if (prim.uv0.size() != prim.positions.size()) prim.uv0.clear();
            if (prim.uv1.size() != prim.positions.size()) prim.uv1.clear();
            if (prim.uv2.size() != prim.positions.size()) prim.uv2.clear();
            if (prim.uv3.size() != prim.positions.size()) prim.uv3.clear();
            if (!prim.positions.empty()) {
                prim.bounds_min = prim.bounds_max = prim.positions[0];
                for (const Vec3& p : prim.positions) { prim.bounds_min.x = std::min(prim.bounds_min.x, p.x); prim.bounds_min.y = std::min(prim.bounds_min.y, p.y); prim.bounds_min.z = std::min(prim.bounds_min.z, p.z); prim.bounds_max.x = std::max(prim.bounds_max.x, p.x); prim.bounds_max.y = std::max(prim.bounds_max.y, p.y); prim.bounds_max.z = std::max(prim.bounds_max.z, p.z); }
            }
            if (prim.normals.empty()) {
                prim.normals.assign(prim.positions.size(), Vec3{});
                for (std::size_t i = 0; i + 2 < prim.indices.size(); i += 3) {
                    const Vec3 &a = prim.positions[prim.indices[i]], &b = prim.positions[prim.indices[i + 1]], &cc = prim.positions[prim.indices[i + 2]];
                    const Vec3 e1{b.x - a.x, b.y - a.y, b.z - a.z}, e2{cc.x - a.x, cc.y - a.y, cc.z - a.z};
                    const Vec3 nn{e1.y * e2.z - e1.z * e2.y, e1.z * e2.x - e1.x * e2.z, e1.x * e2.y - e1.y * e2.x};
                    for (int k = 0; k < 3; ++k) { Vec3& d = prim.normals[prim.indices[i + static_cast<std::size_t>(k)]]; d.x += nn.x; d.y += nn.y; d.z += nn.z; }
                }
                for (Vec3& nn : prim.normals) { const float l = std::sqrt(nn.x * nn.x + nn.y * nn.y + nn.z * nn.z); if (l > 1e-8f) { nn.x /= l; nn.y /= l; nn.z /= l; } else nn = Vec3{0, 0, 1}; }
            }
            generate_tangents(prim);
            md.primitives.push_back(std::move(prim));
        }
        mesh_index[id] = static_cast<int>(out.meshes.size());
        out.meshes.push_back(std::move(md));
        if (has_skin) { out.skins.push_back(std::move(skin)); for (const std::int64_t m : parents_of(id, "Model")) if (node_index.contains(m)) out.nodes[static_cast<std::size_t>(node_index[m])].skin = static_cast<int>(out.skins.size() - 1); }
        for (const std::int64_t m : parents_of(id, "Model")) if (node_index.contains(m)) out.nodes[static_cast<std::size_t>(node_index[m])].mesh = mesh_index[id];
    }
    if (extra_colors) {
        out.issues.emplace_back("fbx: multiple vertex colour layers, using the first layer of each mesh");
        core::emit(core::Severity::Warning, "assets", out.issues.back());
    }
    // nodes of one name on different geometries: the second mesh is "<name> 2", the third "<name> 3", so their sub-asset ids and derivations stay apart
    {
        std::map<std::string, int> count, seen;
        std::set<std::string> taken;
        for (const MeshData& md : out.meshes) { ++count[md.name]; taken.insert(md.name); }
        std::map<std::string, std::string> named;  // a repeated name and the meshes it became
        for (MeshData& md : out.meshes) {
            if (count[md.name] < 2) continue;
            const std::string base = md.name;
            if (seen[base]++ == 0) { named[base] = base; continue; }
            std::string name;
            for (int k = seen[base];; ++k) if (taken.insert(name = base + " " + std::to_string(k)).second) break;
            md.name = name;
            for (std::size_t i = 0; i < md.primitives.size(); ++i) md.primitives[i].name = md.primitives.size() > 1 ? name + "." + std::to_string(i) : name;
            named[base] += ", " + name;
        }
        for (const auto& [base, list] : named) core::emit(core::Severity::Warning, "assets", "fbx: " + std::to_string(count[base]) + " nodes named " + base + " hold different geometries: their meshes are " + list);
    }
    for (std::size_t i = 0; i < out.meshes.size() && i < former.size(); ++i) if (former[i] != out.meshes[i].name) out.renamed_meshes.emplace_back(former[i], out.meshes[i].name);
    // animation: stacks -> layers -> curve nodes -> curves
    constexpr double kTicks = 46186158000.0;
    for (const auto& [sid, so] : objs) {
        if (so.type != "AnimationStack") continue;
        ClipData clip;
        clip.name = so.name;
        // the take's span on the file's timeline (the stack's LocalStart and LocalStop, else its Takes entry's LocalTime)
        Props stack;
        stack.load(*so.node);
        double start = stack.get("LocalStart", 0, 0) / kTicks;
        double stop = stack.has("LocalStop") ? stack.get("LocalStop", 0, 0) / kTicks : std::numeric_limits<double>::infinity();
        if (!stack.has("LocalStart") && !stack.has("LocalStop"))
            if (const Node* takes = root.child("Takes"))
                for (const Node* take : takes->all("Take"))
                    if (take->text(0) == so.name)
                        if (const Node* lt = take->child("LocalTime"); lt != nullptr && lt->props.size() >= 2) { start = lt->num(0) / kTicks; stop = lt->num(1) / kTicks; }
        // a span is a finite start at or before its stop; anything else plays the keys as they lie
        const bool span = std::isfinite(start) && !(stop < start);
        if (!span) { start = 0; stop = std::numeric_limits<double>::infinity(); }
        for (const std::int64_t layer : children_of(sid, "AnimationLayer")) {
            for (const std::int64_t cn : children_of(layer, "AnimationCurveNode")) {
                // which model property does this curve node drive?
                std::int64_t model = -1;
                std::string prop;
                for (const Conn& c2 : conns) if (c2.child == cn && node_index.contains(c2.parent)) { model = c2.parent; prop = c2.prop; }
                std::string shape;
                for (const Conn& link : conns) if (link.child == cn && link.prop == "DeformPercent" && shape_channels.contains(link.parent)) {
                    model = shape_channels.at(link.parent).first;
                    shape = shape_channels.at(link.parent).second;
                }
                if (model < 0) continue;
                Props np;
                np.load(*objs[cn].node);
                std::map<std::string, const Node*> curves;
                for (const Conn& c2 : conns) if (c2.parent == cn && objs.contains(c2.child) && objs[c2.child].type == "AnimationCurve") curves[c2.prop] = objs[c2.child].node;
                std::vector<double> keys;
                auto curve_times = [&](const Node* cv) { if (cv == nullptr) return; const Node* kt = cv->child("KeyTime"); if (kt != nullptr && !kt->props.empty()) for (const std::int64_t t : kt->props[0].iarray) keys.push_back(static_cast<double>(t) / kTicks); };
                for (const auto& [k, cv] : curves) curve_times(cv);
                if (keys.empty()) continue;
                const auto same_time = [](double a, double b) { return std::fabs(a - b) < 1e-6; };
                std::sort(keys.begin(), keys.end());
                keys.erase(std::unique(keys.begin(), keys.end(), same_time), keys.end());
                // the keys inside the span and both its ends, so every channel covers the take's whole length
                std::vector<double> times;
                for (const double t : keys) if (t >= start - 1e-6 && t <= stop + 1e-6) times.push_back(std::min(std::max(t, start), stop));
                times.push_back(start);
                if (std::isfinite(stop)) times.push_back(stop);
                std::sort(times.begin(), times.end());
                times.erase(std::unique(times.begin(), times.end(), same_time), times.end());
                // a key's interpolation (KeyAttrFlags through KeyAttrRefCount): constant (0x2) holds its value to the next key
                const auto constant = [](const Node* cv, std::size_t key) {
                    const Node* fl = cv->child("KeyAttrFlags");
                    const Node* rc = cv->child("KeyAttrRefCount");
                    if (fl == nullptr || rc == nullptr || fl->props.empty() || rc->props.empty()) return false;
                    const auto at = [](const Prop& pr, std::size_t i) { return i < pr.iarray.size() ? pr.iarray[i] : i < pr.array.size() ? static_cast<std::int64_t>(pr.array[i]) : 0; };
                    const std::size_t n = std::max(rc->props[0].iarray.size(), rc->props[0].array.size());
                    std::size_t first = 0;
                    for (std::size_t g = 0; g < n; ++g) {
                        const std::int64_t count = at(rc->props[0], g);
                        if (count <= 0) continue;
                        if (key < first + static_cast<std::size_t>(count)) return (at(fl->props[0], g) & 0x2) != 0;
                        first += static_cast<std::size_t>(count);
                    }
                    return false;
                };
                // the last key at or before t, by bisection
                const auto key_before = [](const std::vector<std::int64_t>& ts, double t) {
                    std::size_t i = 0, hi = ts.size() - 1;
                    while (i < hi) { const std::size_t mid = i + (hi - i + 1) / 2; if (static_cast<double>(ts[mid]) / kTicks <= t) i = mid; else hi = mid - 1; }
                    return i;
                };
                const auto held = [&](const char* key, double t) {
                    const auto it = curves.find(key);
                    const Node* kt = it != curves.end() ? it->second->child("KeyTime") : nullptr;
                    return kt != nullptr && !kt->props.empty() && !kt->props[0].iarray.empty() && constant(it->second, key_before(kt->props[0].iarray, t));
                };
                auto sample = [&](const char* key, double t, double def) {
                    const auto it = curves.find(key);
                    if (it == curves.end()) return np.get(key, 0, def);
                    const Node* kt = it->second->child("KeyTime");
                    const Node* kv = it->second->child("KeyValueFloat");
                    if (kt == nullptr || kv == nullptr || kt->props.empty() || kv->props.empty() || kt->props[0].iarray.empty() || kv->props[0].array.empty()) return def;
                    const auto& ts = kt->props[0].iarray;
                    const auto& vs = kv->props[0].array;
                    const std::size_t i = key_before(ts, t);
                    if (i >= vs.size()) return vs.back();
                    if (i + 1 >= ts.size() || i + 1 >= vs.size() || constant(it->second, i)) return vs[i];
                    const double t0 = static_cast<double>(ts[i]) / kTicks, t1 = static_cast<double>(ts[i + 1]) / kTicks;
                    const double f = t1 > t0 ? std::clamp((t - t0) / (t1 - t0), 0.0, 1.0) : 0.0;
                    return vs[i] + (vs[i + 1] - vs[i]) * f;
                };
                AnimationChannel ch;
                ch.node = node_index[model];
                if (!shape.empty() && !curves.empty()) {
                    ch.shape = shape;
                    ch.path = AnimationChannel::Path::Weights;
                    for (const double t : times) {
                        ch.times.push_back(model_float(t - start));
                        ch.values.push_back(model_float(sample(curves.begin()->first.c_str(), t, 0) * 0.01));
                        clip.duration = std::max(clip.duration, ch.times.back());
                    }
                    clip.channels.push_back(std::move(ch));
                    continue;
                }
                Props mp;
                mp.load(*objs[model].node);
                const int order = rotation_order(mp);
                if (prop == "Lcl Translation") ch.path = AnimationChannel::Path::Translation;
                else if (prop == "Lcl Rotation") ch.path = AnimationChannel::Path::Rotation;
                else if (prop == "Lcl Scaling") ch.path = AnimationChannel::Path::Scale;
                else continue;
                const auto rotation_at = [&](double t) {
                    Vec4 q = euler_to_quat(sample("d|X", t, 0), sample("d|Y", t, 0), sample("d|Z", t, 0), order);
                    if (mp.has("PreRotation")) q = quat_mul(euler_to_quat(mp.get("PreRotation", 0, 0), mp.get("PreRotation", 1, 0), mp.get("PreRotation", 2, 0), 0), q);
                    if (mp.has("PostRotation")) { Vec4 post = euler_to_quat(mp.get("PostRotation", 0, 0), mp.get("PostRotation", 1, 0), mp.get("PostRotation", 2, 0), 0); post.x = -post.x; post.y = -post.y; post.z = -post.z; q = quat_mul(q, post); }
                    return q;
                };
                for (const double t : times) {
                    ch.times.push_back(model_float(t - start));
                    if (ch.path == AnimationChannel::Path::Rotation) {
                        // an end between two keys turns between their rotations, as the runtime does, never through mixed Euler angles
                        Vec4 q = rotation_at(t);
                        const auto next = std::lower_bound(keys.begin(), keys.end(), t - 1e-6);
                        const bool stepped = held("d|X", t) || held("d|Y", t) || held("d|Z", t);
                        if (!stepped && next != keys.end() && next != keys.begin() && !same_time(*next, t)) {
                            const double t0 = *(next - 1), t1 = *next;
                            const float f = static_cast<float>((t - t0) / (t1 - t0));
                            const Vec4 a0 = rotation_at(t0);
                            Vec4 a1 = rotation_at(t1);
                            if (a0.x * a1.x + a0.y * a1.y + a0.z * a1.z + a0.w * a1.w < 0) a1 = Vec4{-a1.x, -a1.y, -a1.z, -a1.w};
                            q = Vec4{a0.x + (a1.x - a0.x) * f, a0.y + (a1.y - a0.y) * f, a0.z + (a1.z - a0.z) * f, a0.w + (a1.w - a0.w) * f};
                            const float len = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
                            if (len > 0) q = Vec4{q.x / len, q.y / len, q.z / len, q.w / len};
                        }
                        ch.values.insert(ch.values.end(), {q.x, q.y, q.z, q.w});
                        clip.duration = std::max(clip.duration, model_float(t - start));
                        continue;
                    }
                    const double x = sample("d|X", t, 0), y = sample("d|Y", t, 0), z = sample("d|Z", t, 0);
                    if (ch.path == AnimationChannel::Path::Translation) ch.values.insert(ch.values.end(), {model_float(x) * scale, model_float(y) * scale, model_float(z) * scale});
                    else ch.values.insert(ch.values.end(), {model_float(x), model_float(y), model_float(z)});
                    clip.duration = std::max(clip.duration, model_float(t - start));
                }
                clip.channels.push_back(std::move(ch));
            }
        }
        if (!clip.channels.empty()) out.clips.push_back(std::move(clip));
    }
    // Check suspect bind poses against the exported motion.
    if (!out.skins.empty()) {
        std::vector<std::int64_t> ids(out.nodes.size());
        for (const auto& [id, index] : node_index) ids[static_cast<std::size_t>(index)] = id;
        std::map<int, std::vector<Vec3>> starts;
        for (const ClipData& clip : out.clips) for (const AnimationChannel& ch : clip.channels)
            if (ch.path == AnimationChannel::Path::Translation && ch.values.size() >= 3)
                starts[ch.node].push_back({ch.values[0], ch.values[1], ch.values[2]});
        std::vector<std::array<float, 16>> global(out.nodes.size());
        std::vector<char> done(out.nodes.size(), 0);
        std::function<const std::array<float, 16>&(int)> world = [&](int i) -> const std::array<float, 16>& {
            auto& g = global[static_cast<std::size_t>(i)];
            if (done[static_cast<std::size_t>(i)]) return g;
            const NodeData& nd = out.nodes[static_cast<std::size_t>(i)];
            const float x = nd.rotation.x, y = nd.rotation.y, z = nd.rotation.z, w = nd.rotation.w;
            const float local[16] = {(1 - 2 * (y * y + z * z)) * nd.scale.x, 2 * (x * y + z * w) * nd.scale.x, 2 * (x * z - y * w) * nd.scale.x, 0,
                                     2 * (x * y - z * w) * nd.scale.y, (1 - 2 * (x * x + z * z)) * nd.scale.y, 2 * (y * z + x * w) * nd.scale.y, 0,
                                     2 * (x * z + y * w) * nd.scale.z, 2 * (y * z - x * w) * nd.scale.z, (1 - 2 * (x * x + y * y)) * nd.scale.z, 0,
                                     nd.translation.x, nd.translation.y, nd.translation.z, 1};
            if (nd.parent >= 0) mul4(world(nd.parent).data(), local, g.data()); else std::memcpy(g.data(), local, sizeof local);
            done[static_cast<std::size_t>(i)] = 1;
            return g;
        };
        auto distance = [](const std::array<float, 16>& a, const std::array<float, 16>& b) { const float dx = a[12] - b[12], dy = a[13] - b[13], dz = a[14] - b[14]; return std::sqrt(dx * dx + dy * dy + dz * dz); };
        for (std::size_t n = 0; n < out.nodes.size(); ++n) {
            const int s = out.nodes[n].skin;
            if (s < 0 || static_cast<std::size_t>(s) >= out.skins.size() || static_cast<std::size_t>(s) >= skin_binds.size()) continue;
            SkinData& sk = out.skins[static_cast<std::size_t>(s)];
            const std::vector<std::array<float, 16>>& binds = skin_binds[static_cast<std::size_t>(s)];
            if (binds.size() != sk.joints.size()) continue;
            // each joint's bone to its nearest joint ancestor: lengths at bind and at rest
            std::vector<std::pair<float, float>> bones;
            for (std::size_t j = 0; j < sk.joints.size(); ++j) {
                int p = out.nodes[static_cast<std::size_t>(sk.joints[j])].parent;
                std::size_t pj = sk.joints.size();
                while (p >= 0 && pj == sk.joints.size()) { for (std::size_t k = 0; k < sk.joints.size(); ++k) if (sk.joints[k] == p) pj = k; if (pj == sk.joints.size()) p = out.nodes[static_cast<std::size_t>(p)].parent; }
                if (pj == sk.joints.size()) continue;
                bones.emplace_back(distance(binds[j], binds[pj]), distance(world(sk.joints[j]), world(sk.joints[pj])));
            }
            float longest = 0;
            std::vector<float> ratios;
            for (const auto& [bind, rest] : bones) { longest = std::max(longest, rest); if (rest > 1e-6f && bind > 1e-6f) ratios.push_back(bind / rest); }
            if (ratios.empty()) continue;
            std::nth_element(ratios.begin(), ratios.begin() + static_cast<std::ptrdiff_t>(ratios.size() / 2), ratios.end());
            const float common = ratios[ratios.size() / 2];
            float worst = 0;
            for (const auto& [bind, rest] : bones) if (rest > 0.01f * longest) worst = std::max(worst, std::fabs(bind / common - rest) / rest);
            if (worst <= 0.05f) continue;
            const auto& pairs = cluster_binds[static_cast<std::size_t>(s)];
            const bool verified = pairs.size() == sk.joints.size() && std::all_of(pairs.begin(), pairs.end(), [](const ClusterBind& b) { return b.verified; });
            double rest_error = 0, link_error = 0;
            std::size_t scaled_votes = 0, scaled_samples = 0;
            if (verified) for (std::size_t j = 0; j < sk.joints.size(); ++j) {
                const auto keys = starts.find(sk.joints[j]);
                if (keys == starts.end()) continue;
                const NodeData& nd = out.nodes[static_cast<std::size_t>(sk.joints[j])];
                std::array<float, 16> local = pairs[j].link;
                bool scaled = false;
                if (nd.parent >= 0) {
                    std::array<float, 16> parent_bind{};
                    const auto parent = std::find(sk.joints.begin(), sk.joints.end(), nd.parent);
                    if (parent != sk.joints.end()) parent_bind = pairs[static_cast<std::size_t>(parent - sk.joints.begin())].link;
                    else if (!bind_global(ids[static_cast<std::size_t>(nd.parent)], ids[n], parent_bind)) continue;
                    float inv[16];
                    if (!invert4(parent_bind.data(), inv)) continue;
                    mul4(inv, pairs[j].link.data(), local.data());
                    const auto& parent_rest = world(nd.parent);
                    const auto size = [](const auto& a) { return std::sqrt(a[0] * a[0] + a[1] * a[1] + a[2] * a[2]); };
                    scaled = std::fabs(size(parent_rest) - size(parent_bind)) > 0.05f * size(parent_bind);
                }
                for (const Vec3& key : keys->second) {
                    const auto apart = [&key](float x, float y, float z) { return std::sqrt((x - key.x) * (x - key.x) + (y - key.y) * (y - key.y) + (z - key.z) * (z - key.z)); };
                    const float dr = apart(nd.translation.x, nd.translation.y, nd.translation.z);
                    const float dl = apart(local[12], local[13], local[14]);
                    rest_error += static_cast<double>(dr);
                    link_error += static_cast<double>(dl);
                    if (scaled && dr + dl > 1e-5f) { ++scaled_samples; if (2 * dl < dr) ++scaled_votes; }
                }
            }
            if (rest_error > 1e-5 && (2 * link_error < rest_error || (link_error < rest_error && 2 * scaled_votes > scaled_samples))) {
                for (std::size_t j = 0; j < pairs.size(); ++j) sk.inverse_bind[j] = pairs[j].offset;
                core::emit(core::Severity::Warning, "assets", "fbx: skin " + sk.name + " on " + out.nodes[n].name +
                           ": cluster links reproduce the mesh bind and fit the clip starts better than the rest pose, using cluster offsets");
                continue;
            }
            char line[200];
            std::snprintf(line, sizeof line, "fbx: skin %s: its bind globals do not describe the node tree's skeleton (a bone %.0f%% off): inverse binds from the rest pose", sk.name.c_str(), static_cast<double>(worst * 100));
            core::emit(core::Severity::Warning, "assets", line);
            const std::array<float, 16> mesh = world(static_cast<int>(n));
            for (std::size_t j = 0; j < sk.joints.size() && j < sk.inverse_bind.size(); ++j) {
                float inv[16];
                if (invert4(world(sk.joints[j]).data(), inv)) mul4(inv, mesh.data(), sk.inverse_bind[j].m);
            }
        }
    }
    keep_finite_numbers(out, "fbx");
    return true;
}

}  // namespace jage::assets
