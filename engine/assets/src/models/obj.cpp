// Wavefront OBJ and MTL reader, own code from the public format descriptions (manual 10, "Wavefront OBJ").
#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <map>
#include <string>
#include <unordered_map>
#include <utility>

#include "jage/assets/model.hpp"
#include "jage/core/sha256.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/resolved_root.hpp"

namespace jage::assets {
namespace {

constexpr std::size_t kEarClipCorners = 64;  // a concave polygon with more corners is fanned: ear clipping is quadratic

bool blank(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\f' || c == '\v'; }
std::string_view trim(std::string_view s) {
    while (!s.empty() && blank(s.front())) s.remove_prefix(1);
    while (!s.empty() && blank(s.back())) s.remove_suffix(1);
    return s;
}
std::vector<std::string_view> split(std::string_view s) {
    std::vector<std::string_view> out;
    for (std::size_t i = 0; i < s.size();) {
        while (i < s.size() && blank(s[i])) ++i;
        const std::size_t start = i;
        while (i < s.size() && !blank(s[i])) ++i;
        if (i > start) out.push_back(s.substr(start, i - start));
    }
    return out;
}
std::string lower(std::string_view s) { std::string o(s); for (char& c : o) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a'); return o; }

// A decimal number of digits, sign, point and exponent only, so every platform accepts the same tokens; an underflow reads 0.
bool parse_double(std::string_view tok, double& d) {
    if (tok.empty() || tok.size() >= 64 || !std::all_of(tok.begin(), tok.end(), [](char c) { return (c >= '0' && c <= '9') || c == '+' || c == '-' || c == '.' || c == 'e' || c == 'E'; })) return false;
    if (tok.front() == '+') tok.remove_prefix(1);
#if defined(__APPLE__)
    char buf[64];  // the C locale strtod: Apple's libc++ has no floating-point from_chars at the deployment target
    std::memcpy(buf, tok.data(), tok.size());
    buf[tok.size()] = 0;
    char* end = nullptr;
    d = strtod_l(buf, &end, nullptr);
    return end == buf + tok.size() && !tok.empty();
#else
    const auto r = std::from_chars(tok.data(), tok.data() + tok.size(), d);
    if (r.ec == std::errc::result_out_of_range && r.ptr == tok.data() + tok.size()) {
        const std::size_t e = tok.find_first_of("eE");
        const bool tiny = (e != std::string_view::npos && e + 1 < tok.size() && tok[e + 1] == '-') || tok.find_first_not_of("+-0.") == std::string_view::npos || tok.substr(0, tok.find_first_of("123456789")).find('.') != std::string_view::npos;
        d = tiny ? 0.0 : std::numeric_limits<double>::infinity();
        return true;
    }
    return r.ec == std::errc() && r.ptr == tok.data() + tok.size();
#endif
}
bool parse_float(std::string_view tok, float& f) {
    double d = 0;
    if (!parse_double(tok, d) || !(std::fabs(d) <= static_cast<double>(std::numeric_limits<float>::max()))) return false;
    f = static_cast<float>(d);
    return true;
}

// One logical line at a time: CR, LF and CRLF end a line, a backslash before the end joins the next one.
struct Lines {
    std::string_view s;
    std::size_t i = 0, number = 0;
    std::string joined;
    explicit Lines(std::span<const std::uint8_t> bytes) : s(reinterpret_cast<const char*>(bytes.data()), bytes.size()) {
        if (s.size() >= 3 && static_cast<unsigned char>(s[0]) == 0xEF && static_cast<unsigned char>(s[1]) == 0xBB && static_cast<unsigned char>(s[2]) == 0xBF) i = 3;
    }
    bool next(std::string_view& line, std::size_t& at) {
        if (i >= s.size()) return false;
        joined.clear();
        at = number + 1;
        for (;;) {
            const std::size_t start = i;
            while (i < s.size() && s[i] != '\n' && s[i] != '\r') ++i;
            std::string_view part = s.substr(start, i - start);
            if (i < s.size() && s[i] == '\r') ++i;
            if (i < s.size() && s[i] == '\n') ++i;
            ++number;
            std::string_view t = part;
            while (!t.empty() && blank(t.back())) t.remove_suffix(1);
            if (!t.empty() && t.back() == '\\' && i < s.size()) { joined.append(t.substr(0, t.size() - 1)); joined.push_back(' '); continue; }
            if (joined.empty()) { line = part; return true; }
            joined.append(part);
            line = joined;
            return true;
        }
    }
};

// The rest of a statement after its keyword, comments and white space removed at both ends.
std::string_view rest_of(std::string_view line, std::string_view keyword) {
    const std::size_t k = line.find(keyword);
    return trim(line.substr(k + keyword.size()));
}

// A path as a file names it: forward slashes; an absolute one or one that leaves the folder is read by its file name, `outside` says so.
std::string recorded_path(std::string_view written, bool& outside) {
    std::string p(written);
    std::replace(p.begin(), p.end(), '\\', '/');
    const bool absolute = p.starts_with("/") || (p.size() > 1 && p[1] == ':');
    std::string n = platform::normalize(p);
    outside = absolute || n == ".." || n.starts_with("../") || n.empty();
    if (outside) n = std::string(platform::file_name(p));
    return n;
}

std::string library_path(std::string_view written, bool& outside) {
    const auto slash = written.find_last_of("/\\");
    const auto leaf = slash == std::string_view::npos ? written : written.substr(slash + 1);
    if (leaf.empty() || leaf == "." || leaf == ".." || written.find('\0') != std::string_view::npos) return {};
    const std::string path = recorded_path(written, outside);
    std::string folded, error;
    if (platform::is_absolute(path, platform::PathForm::Windows) || !platform::fold_relative(path, folded, error)) return {};
    return folded;
}

struct TextureStatement { std::string path; Vec2 offset{0, 0}, scale{1, 1}; float bump = 1; bool has_bump = false; };

// map_* options, then the file name, which may hold spaces; `error` names the option a number is missing for.
bool parse_texture(std::string_view rest, TextureStatement& out, std::string& error) {
    std::array<float, 3> o{0, 0, 0}, sc{1, 1, 1};
    for (;;) {
        rest = trim(rest);
        if (rest.empty() || rest.front() != '-') break;
        std::size_t end = 0;
        while (end < rest.size() && !blank(rest[end])) ++end;
        const std::string option = lower(rest.substr(0, end));
        // a lone '-' or a negative number is the file name, as is any option this reader does not know
        int args = 0;
        bool vec = false;
        if (option == "-o" || option == "-s" || option == "-t") vec = true;
        else if (option == "-mm") args = 2;
        else if (option == "-blendu" || option == "-blendv" || option == "-cc" || option == "-clamp" || option == "-bm" || option == "-boost" || option == "-texres" || option == "-imfchan" || option == "-type") args = 1;
        else break;
        rest = trim(rest.substr(end));
        std::vector<float> values;
        for (int k = 0; vec ? k < 3 : k < args; ++k) {
            std::size_t e = 0;
            while (e < rest.size() && !blank(rest[e])) ++e;
            const std::string_view tok = rest.substr(0, e);
            float f = 0;
            const bool numeric = parse_float(tok, f);
            if (vec && (!numeric || (k > 0 && e == rest.size()))) { if (k == 0) { error = "the texture option " + option + " without a number"; return false; } break; }
            if (!vec && tok.empty()) { error = "the texture option " + option + " without its value"; return false; }
            if (numeric) values.push_back(f);
            rest = trim(rest.substr(e));
        }
        if (option == "-o") for (std::size_t k = 0; k < values.size(); ++k) o[k] = values[k];
        if (option == "-s") for (std::size_t k = 0; k < values.size(); ++k) sc[k] = values[k];
        if (option == "-bm") { if (values.empty()) { error = "the texture option -bm without a number"; return false; } out.bump = values[0]; out.has_bump = true; }
    }
    if (rest.empty()) { error = "a texture statement without a file name"; return false; }
    out.path = std::string(rest);
    // OBJ texture coordinates grow up the image, JAGE's down: the transform turns with them
    out.offset = Vec2{o[0], 1.0f - o[1] - sc[1]};
    out.scale = Vec2{sc[0], sc[1]};
    return true;
}

struct MtlMaterial {
    MaterialData data;
    TextureStatement kd, bump, ke, pm, d;
    TextureStatement pr;
    bool has_kd = false, has_bump = false, bump_is_norm = false, has_ke = false, has_pm = false, has_d = false, has_ke_color = false, has_pr = false;
    std::string library;
};

// MTL: Kd, d, Tr, Ns, Pr, Pm, Ke and the maps the material holds; the first definition of a name wins, statements before any newmtl are skipped.
bool parse_mtl(std::span<const std::uint8_t> bytes, const std::string& library, std::map<std::string, MtlMaterial>& out, std::string& error) {
    Lines lines(bytes);
    std::string_view line;
    std::size_t at = 0;
    MtlMaterial ignored;
    MtlMaterial* cur = &ignored;
    const auto fail = [&](const std::string& what) { error = "mtl " + library + ": line " + std::to_string(at) + ": " + what; return false; };
    while (lines.next(line, at)) {
        const std::string_view t = trim(line);
        if (t.empty() || t.front() == '#') continue;
        const std::vector<std::string_view> tok = split(t);
        const std::string key = lower(tok[0]);
        if (key == "newmtl") {
            const std::string name(rest_of(t, tok[0]));
            if (name.empty()) return fail("newmtl without a name");
            const auto [it, fresh] = out.try_emplace(name);
            cur = fresh ? &it->second : &ignored;
            if (fresh) { cur->data.name = name; cur->data.metallic = 0; cur->data.roughness = 1; cur->library = library; }
            continue;
        }
        MaterialData& m = cur->data;
        const auto numbers = [&](std::size_t lo, std::size_t hi, std::array<float, 3>& v, std::size_t& n) {
            n = 0;
            for (std::size_t k = 1; k < tok.size() && n < hi; ++k) { if (tok[k].front() == '#') break; if (!parse_float(tok[k], v[n])) return false; ++n; }
            return n >= lo;
        };
        std::array<float, 3> v{0, 0, 0};
        std::size_t n = 0;
        if (key == "kd" || key == "ke" || key == "ka" || key == "ks" || key == "tf") {
            if (tok.size() > 1 && (lower(tok[1]) == "spectral" || lower(tok[1]) == "xyz")) { if (key == "kd") return fail("Kd " + std::string(tok[1]) + " colours are not read: give Kd r g b"); continue; }
            if (!numbers(1, 3, v, n)) return fail(std::string(tok[0]) + " needs one to three numbers");
            if (n == 1) v[1] = v[2] = v[0];
            if (key == "kd") { m.base_color.x = v[0]; m.base_color.y = v[1]; m.base_color.z = v[2]; }
            if (key == "ke") { m.emissive = Vec3{v[0], v[1], v[2]}; cur->has_ke_color = v[0] != 0 || v[1] != 0 || v[2] != 0; }
        } else if (key == "d" || key == "tr") {
            std::size_t first = 1;
            if (key == "d" && tok.size() > 2 && lower(tok[1]) == "-halo") first = 2;
            float f = 0;
            if (tok.size() <= first || !parse_float(tok[first], f)) return fail(std::string(tok[0]) + " needs a number");
            m.base_color.w = std::clamp(key == "d" ? f : 1.0f - f, 0.0f, 1.0f);
        } else if (key == "ns" || key == "pr" || key == "pm" || key == "ni" || key == "illum" || key == "pc" || key == "pcr" || key == "aniso" || key == "anisor" || key == "ps") {
            if (!numbers(1, 3, v, n)) return fail(std::string(tok[0]) + " needs a number");
            if (key == "ns") m.roughness = static_cast<float>(std::clamp(1.0 - std::sqrt(std::max(0.0, static_cast<double>(v[0]))) / 30.0, 0.0, 1.0));
            if (key == "pr") m.roughness = std::clamp(v[0], 0.0f, 1.0f);
            if (key == "pm") m.metallic = std::clamp(v[0], 0.0f, 1.0f);
        } else if (key.starts_with("map_") || key == "bump" || key == "norm" || key == "disp" || key == "decal" || key == "refl") {
            TextureStatement ts;
            std::string why;
            if (!parse_texture(rest_of(t, tok[0]), ts, why)) return fail(why);
            if (key == "map_kd") { cur->kd = ts; cur->has_kd = true; }
            else if (key == "norm" || key == "map_norm") { cur->bump = ts; cur->has_bump = true; cur->bump_is_norm = true; }
            else if ((key == "map_bump" || key == "bump") && !cur->bump_is_norm) { cur->bump = ts; cur->has_bump = true; }
            else if (key == "map_ke") { cur->ke = ts; cur->has_ke = true; }
            else if (key == "map_pm") { cur->pm = ts; cur->has_pm = true; }
            else if (key == "map_d") { cur->d = ts; cur->has_d = true; }
            else if (key == "map_pr") { cur->pr = ts; cur->has_pr = true; }
        }
    }
    return true;
}

struct Corner { std::int64_t v = -1, t = -1, n = -1; };
struct CornerHash { std::size_t operator()(const Corner& c) const noexcept { return std::hash<std::int64_t>()(c.v * 1000003 ^ c.t * 7919 ^ c.n); } };
struct CornerEq { bool operator()(const Corner& a, const Corner& b) const noexcept { return a.v == b.v && a.t == b.t && a.n == b.n; } };

struct PrimBuild {
    int material = -1;
    std::vector<Corner> src;  // the file's corner per vertex
    std::vector<std::uint32_t> indices, groups;
    std::unordered_map<Corner, std::uint32_t, CornerHash, CornerEq> at;
    bool any_uv = false, missing_normal = false;
};
struct MeshBuild { std::string name; std::vector<PrimBuild> prims; };

struct V2 { double x, y; };
double cross2(V2 o, V2 a, V2 b) { return (a.x - o.x) * (b.y - o.y) - (a.y - o.y) * (b.x - o.x); }

// The polygon's triangles as corner numbers: a convex one as a fan from its first corner, a concave one by ear clipping in its plane.
void triangulate(const std::vector<Vec3>& pts, std::vector<std::array<std::uint32_t, 3>>& out) {
    const std::size_t n = pts.size();
    out.clear();
    const auto fan = [&] { for (std::uint32_t k = 1; k + 1 < n; ++k) out.push_back({0, k, k + 1}); };
    if (n == 3) { out.push_back({0, 1, 2}); return; }
    double nx = 0, ny = 0, nz = 0;  // Newell's normal
    for (std::size_t i = 0; i < n; ++i) {
        const Vec3& a = pts[i];
        const Vec3& b = pts[(i + 1) % n];
        const double ax0 = static_cast<double>(a.x), ay0 = static_cast<double>(a.y), az0 = static_cast<double>(a.z), bx = static_cast<double>(b.x), by = static_cast<double>(b.y), bz = static_cast<double>(b.z);
        nx += (ay0 - by) * (az0 + bz);
        ny += (az0 - bz) * (ax0 + bx);
        nz += (ax0 - bx) * (ay0 + by);
    }
    const double ax = std::fabs(nx), ay = std::fabs(ny), az = std::fabs(nz);
    if (ax == 0 && ay == 0 && az == 0) { fan(); return; }
    // drop the dominant axis, keeping the polygon counter-clockwise in the plane
    std::vector<V2> p(n);
    for (std::size_t i = 0; i < n; ++i) {
        const double x = static_cast<double>(pts[i].x), y = static_cast<double>(pts[i].y), z = static_cast<double>(pts[i].z);
        if (az >= ax && az >= ay) p[i] = nz > 0 ? V2{x, y} : V2{y, x};
        else if (ax >= ay) p[i] = nx > 0 ? V2{y, z} : V2{z, y};
        else p[i] = ny > 0 ? V2{z, x} : V2{x, z};
    }
    bool convex = true;
    for (std::size_t i = 0; i < n && convex; ++i) convex = cross2(p[(i + n - 1) % n], p[i], p[(i + 1) % n]) >= 0;
    if (convex || n > kEarClipCorners) { fan(); return; }
    std::vector<std::uint32_t> left(n);
    for (std::uint32_t i = 0; i < n; ++i) left[i] = i;
    std::size_t miss = 0;
    for (std::size_t i = 1; left.size() > 3;) {
        const std::size_t m = left.size();
        i %= m;
        const std::uint32_t a = left[(i + m - 1) % m], b = left[i], c = left[(i + 1) % m];
        bool ear = cross2(p[a], p[b], p[c]) > 0;
        for (std::size_t k = 0; k < m && ear; ++k) {
            const std::uint32_t q = left[k];
            const auto at_corner = [&](std::uint32_t x) { return p[q].x == p[x].x && p[q].y == p[x].y; };
            if (q == a || q == b || q == c || at_corner(a) || at_corner(b) || at_corner(c)) continue;
            ear = !(cross2(p[a], p[b], p[q]) >= 0 && cross2(p[b], p[c], p[q]) >= 0 && cross2(p[c], p[a], p[q]) >= 0);
        }
        if (ear) { out.push_back({a, b, c}); left.erase(left.begin() + static_cast<std::ptrdiff_t>(i)); miss = 0; continue; }
        if (++miss > m) {  // no ear left (a self-crossing outline): the rest as a fan
            for (std::size_t k = 1; k + 1 < left.size(); ++k) out.push_back({left[0], left[k], left[k + 1]});
            return;
        }
        ++i;
    }
    out.push_back({left[0], left[1], left[2]});
}

}  // namespace

bool is_obj_path(std::string_view path) noexcept {
    return path.size() > 4 && path[path.size() - 4] == '.' && (path[path.size() - 3] | 0x20) == 'o' && (path[path.size() - 2] | 0x20) == 'b' && (path[path.size() - 1] | 0x20) == 'j';
}

bool load_obj(std::span<const std::uint8_t> bytes, const ObjFileReader& read, Model& out, std::string& error) {
    out = Model{};
    std::vector<Vec3> positions, normals;
    std::vector<Vec2> uvs;
    std::vector<Vec4> colors;  // per position, filled once any vertex carries a colour
    std::vector<MeshBuild> meshes;
    std::map<std::string, std::size_t> mesh_of;
    std::vector<std::string> material_names;  // by first use
    std::map<std::string, int> material_of;
    std::vector<std::string> libraries;
    std::map<std::uint64_t, std::uint32_t> group_bits;
    std::string name = "default";
    int material = -1;
    std::uint32_t group = 0;
    bool groups_seen = false, no_material = false;
    std::size_t lines_left = 0, points_left = 0, freeform_left = 0;
    MeshBuild* mesh = nullptr;
    Lines lines(bytes);
    std::string_view line;
    std::size_t at = 0;
    const auto fail = [&](const std::string& what) { error = "obj: line " + std::to_string(at) + ": " + what; return false; };
    std::vector<Corner> poly;
    std::vector<Vec3> poly_pos;
    std::vector<std::array<std::uint32_t, 3>> tris;
    while (lines.next(line, at)) {
        std::string_view t = trim(line);
        if (t.empty() || t.front() == '#') continue;
        // names may hold '#': only statements of numbers end at a comment
        if (const std::string_view first = t.substr(0, std::min(t.find_first_of(" \t"), t.size())); first == "v" || first == "vt" || first == "vn" || first == "f" || first == "fo" || first == "s")
            t = trim(t.substr(0, t.find('#')));
        const std::vector<std::string_view> tok = split(t);
        const std::string_view key = tok[0];
        if (key == "v") {
            if (tok.size() != 4 && tok.size() != 5 && tok.size() != 7 && tok.size() != 8) return fail("v needs x y z, x y z w, x y z r g b or x y z r g b a");
            std::array<float, 7> f{0, 0, 0, 1, 1, 1, 1};
            for (std::size_t k = 1; k < tok.size(); ++k) if (!parse_float(tok[k], f[k - 1])) return fail("not a finite number: " + std::string(tok[k]));
            positions.push_back(Vec3{f[0], f[1], f[2]});
            if (tok.size() >= 7) {
                if (colors.empty() && positions.size() > 1) colors.assign(positions.size() - 1, Vec4{1, 1, 1, 1});
                colors.push_back(Vec4{f[3], f[4], f[5], tok.size() == 8 ? f[6] : 1.0f});
            } else if (!colors.empty()) colors.push_back(Vec4{1, 1, 1, 1});
        } else if (key == "vt") {
            if (tok.size() < 2 || tok.size() > 4) return fail("vt needs u, u v or u v w");
            float u = 0, v = 0, w = 0;
            if (!parse_float(tok[1], u) || (tok.size() > 2 && !parse_float(tok[2], v)) || (tok.size() > 3 && !parse_float(tok[3], w))) return fail("not a finite number in vt");
            uvs.push_back(Vec2{u, 1.0f - v});  // OBJ texture coordinates grow up the image
        } else if (key == "vn") {
            if (tok.size() != 4) return fail("vn needs x y z");
            Vec3 n;
            if (!parse_float(tok[1], n.x) || !parse_float(tok[2], n.y) || !parse_float(tok[3], n.z)) return fail("not a finite number in vn");
            normals.push_back(n);
        } else if (key == "f" || key == "fo") {
            if (tok.size() < 4) return fail("a face of fewer than three corners");
            poly.clear();
            poly_pos.clear();
            for (std::size_t k = 1; k < tok.size(); ++k) {
                Corner c;
                std::string_view rest = tok[k];
                std::int64_t* slot[3] = {&c.v, &c.t, &c.n};
                const std::size_t counts[3] = {positions.size(), uvs.size(), normals.size()};
                const char* what[3] = {"vertex", "texture coordinate", "normal"};
                for (int part = 0; part < 3; ++part) {
                    const std::size_t slash = rest.find('/');
                    const std::string_view num = rest.substr(0, slash);
                    if (!num.empty()) {
                        std::int64_t idx = 0;
                        const std::string_view digits = num.front() == '+' ? num.substr(1) : num;
                        const auto r = std::from_chars(digits.data(), digits.data() + digits.size(), idx);
                        if (r.ec != std::errc() || r.ptr != digits.data() + digits.size()) return fail("malformed face corner " + std::string(tok[k]));
                        const std::int64_t count = static_cast<std::int64_t>(counts[part]);
                        const std::int64_t resolved = idx > 0 ? idx - 1 : idx < 0 && idx >= -count ? count + idx : -1;
                        if (idx == 0 || resolved < 0 || resolved >= count) return fail(std::string(what[part]) + " index " + std::string(num) + " of face corner " + std::string(tok[k]) + " is outside the " + std::to_string(count) + " defined before it");
                        *slot[part] = resolved;
                    } else if (part == 0) return fail("face corner " + std::string(tok[k]) + " without a vertex index");
                    if (slash == std::string_view::npos) break;
                    rest = rest.substr(slash + 1);
                    if (part == 2) return fail("malformed face corner " + std::string(tok[k]));
                }
                poly.push_back(c);
                poly_pos.push_back(positions[static_cast<std::size_t>(c.v)]);
            }
            if (mesh == nullptr) {
                const auto [it, fresh] = mesh_of.try_emplace(name, meshes.size());
                if (fresh) meshes.push_back(MeshBuild{name, {}});
                mesh = &meshes[it->second];
            }
            if (material < 0) no_material = true;
            auto pit = std::find_if(mesh->prims.begin(), mesh->prims.end(), [&](const PrimBuild& b) { return b.material == material; });
            if (pit == mesh->prims.end()) { mesh->prims.emplace_back(); mesh->prims.back().material = material; pit = mesh->prims.end() - 1; }
            PrimBuild& prim = *pit;
            std::vector<std::uint32_t> local;
            local.reserve(poly.size());
            for (const Corner& c : poly) {
                const auto [it, fresh] = prim.at.try_emplace(c, static_cast<std::uint32_t>(prim.src.size()));
                if (fresh) {
                    if (prim.src.size() >= std::numeric_limits<std::uint32_t>::max()) return fail("more than 4294967295 vertices in one primitive");
                    prim.src.push_back(c);
                }
                prim.any_uv = prim.any_uv || c.t >= 0;
                prim.missing_normal = prim.missing_normal || c.n < 0;
                local.push_back(it->second);
            }
            triangulate(poly_pos, tris);
            for (const auto& tri : tris) {
                for (const std::uint32_t k : tri) prim.indices.push_back(local[k]);
                prim.groups.push_back(group);
            }
        } else if (key == "o" || key == "g") {
            name = std::string(rest_of(t, key));
            if (name.empty()) name = "default";
            mesh = nullptr;
        } else if (key == "s") {
            if (tok.size() < 2) return fail("s needs a group number or off");
            const std::string g = lower(tok[1]);
            std::uint64_t number = 0;
            if (g == "off") number = 0;
            else if (const auto r = std::from_chars(tok[1].data(), tok[1].data() + tok[1].size(), number); r.ec != std::errc() || r.ptr != tok[1].data() + tok[1].size()) return fail("s needs a group number or off: " + std::string(tok[1]));
            groups_seen = true;
            if (number == 0) group = 0;
            else group = group_bits.try_emplace(number, std::uint32_t{1} << (group_bits.size() % 32)).first->second;
        } else if (key == "usemtl") {
            const std::string m(rest_of(t, key));
            if (m.empty()) { material = -1; continue; }
            const auto [it, fresh] = material_of.try_emplace(m, static_cast<int>(material_names.size()));
            if (fresh) material_names.push_back(m);
            material = it->second;
        } else if (key == "mtllib") {
            const std::string_view all = rest_of(t, key);
            if (all.empty()) return fail("mtllib without a file name");
            libraries.emplace_back(all);
        } else if (key == "l") ++lines_left;
        else if (key == "p") ++points_left;
        else if (key == "curv" || key == "curv2" || key == "surf" || key == "cstype") ++freeform_left;
    }
    if (lines_left > 0) out.issues.push_back("obj: " + std::to_string(lines_left) + " line elements (l) left out: a model holds triangles");
    if (points_left > 0) out.issues.push_back("obj: " + std::to_string(points_left) + " point elements (p) left out: a model holds triangles");
    if (freeform_left > 0) out.issues.push_back("obj: " + std::to_string(freeform_left) + " free-form curves and surfaces left out: a model holds triangles");

    // the libraries, each read once in the order the file names them
    std::map<std::string, MtlMaterial> library;
    for (const std::string& written : libraries) {
        std::vector<std::string> names{written};
        std::string probed_rel;
        std::vector<std::uint8_t> probed_data;
        bool has_probed = false;
        // a name with blanks that opens no file is a list of files
        if (written.find_first_of(" \t") != std::string::npos) {
            bool outside = false;
            std::vector<std::uint8_t> probe;
            const std::string rel = library_path(written, outside);
            if (!outside && !rel.empty() && read != nullptr && read(rel, probe)) {
                probed_rel = rel;
                probed_data = std::move(probe);
                has_probed = true;
            } else {
                if (!outside && !rel.empty() && std::none_of(out.external_file_hashes.begin(), out.external_file_hashes.end(), [&](const Model::ExternalFileHash& h) { return h.file == rel; })) {
                    out.external_file_hashes.push_back(Model::ExternalFileHash{rel, false, {}});
                }
                names.clear();
                for (const std::string_view w : split(written)) names.emplace_back(w);
            }
        }
        for (const std::string& n : names) {
            bool outside = false;
            const std::string rel = library_path(n, outside);
            if (rel.empty()) {
                out.issues.push_back("obj: mtllib " + n + " has no usable file name: its materials import white");
                continue;
            }
            if (std::find(out.external_files.begin(), out.external_files.end(), rel) != out.external_files.end()) continue;
            out.external_files.push_back(rel);
            if (outside) out.issues.push_back("obj: mtllib " + n + " leaves the model's folder: read by its file name " + rel + " beside the model");
            std::vector<std::uint8_t> data;
            const bool ok_read = has_probed && rel == probed_rel ? (data = std::move(probed_data), has_probed = false, true) : (read != nullptr && read(rel, data));
            if (!ok_read) {
                out.external_file_hashes.push_back(Model::ExternalFileHash{rel, false, {}});
                out.issues.push_back("obj: material library " + rel + " not found beside the model: its materials import white");
                continue;
            }
            out.external_file_hashes.push_back(Model::ExternalFileHash{rel, true, core::sha256(data)});
            if (!parse_mtl(data, rel, library, error)) return false;
        }
    }

    // materials in the order of first use; faces without usemtl hold none, unless the file has vertex colours to show
    const bool tinted = !colors.empty();
    int default_material = -1;
    if (tinted && no_material) {
        const auto [it, fresh] = material_of.try_emplace("default", static_cast<int>(material_names.size()));
        if (fresh) material_names.push_back("default");
        default_material = it->second;
    }
    for (const std::string& mname : material_names) {
        const auto it = library.find(mname);
        MaterialData md;
        md.name = mname;
        md.metallic = 0;
        md.roughness = 1;
        if (it == library.end()) {
            if (!(tinted && mname == "default" && default_material >= 0)) out.issues.push_back("obj: material " + mname + " is in no material library: imported white");
        } else {
            const MtlMaterial& mm = it->second;
            md = mm.data;
            const std::string dir(platform::parent_path(mm.library));
            const auto image = [&](const TextureStatement& ts, TextureRef& ref) {
                bool outside = false;
                const std::string rec = recorded_path(ts.path, outside);
                std::vector<std::string> recorded{std::string(ts.path)};
                std::replace(recorded[0].begin(), recorded[0].end(), '\\', '/');
                if (!dir.empty() && !outside) recorded.push_back(platform::normalize(dir + "/" + rec));
                const auto found = std::find(out.images.begin(), out.images.end(), rec);
                if (found == out.images.end()) { out.images.push_back(rec); out.image_names.push_back(recorded); }
                ref.image = rec;
                ref.uv_offset = ts.offset;
                ref.uv_scale = ts.scale;
            };
            if (mm.has_kd) image(mm.kd, md.base_color_texture);
            if (mm.has_bump) { image(mm.bump, md.normal_texture); if (mm.bump.has_bump) md.normal_scale = mm.bump.bump; }
            if (mm.has_ke) { image(mm.ke, md.emissive_texture); if (!mm.has_ke_color) md.emissive = Vec3{1, 1, 1}; }
            if (mm.has_pm) { image(mm.pm, md.metallic_roughness_texture); md.metallic_map_gray = true; md.metallic = 1; }
            // a roughness map multiplies a factor of 1; the import packs it with the metallic map
            if (mm.has_pr) { image(mm.pr, md.roughness_texture); md.roughness = 1; }
            if (md.base_color.w < 1) md.alpha = MaterialData::Alpha::Blend;
            if (mm.has_d) {
                bool o1 = false, o2 = false;
                // another image than the base colour map's goes into its alpha at import
                if (!(mm.has_kd && recorded_path(mm.d.path, o1) == recorded_path(mm.kd.path, o2))) image(mm.d, md.opacity_texture);
                else if (md.alpha == MaterialData::Alpha::Opaque) md.alpha = MaterialData::Alpha::Mask;
            }
        }
        md.vertex_colors = tinted;
        out.materials.push_back(std::move(md));
    }

    // meshes: one per object or group name, one primitive per material, each a root node
    ModelImportSettings smooth;
    for (MeshBuild& mb : meshes) {
        MeshData md;
        md.name = mb.name;
        bool calculate = false;
        for (std::size_t pi = 0; pi < mb.prims.size(); ++pi) {
            PrimBuild& b = mb.prims[pi];
            MeshPrimitive p;
            p.name = mb.prims.size() > 1 ? mb.name + "." + std::to_string(pi) : mb.name;
            p.material = b.material < 0 ? default_material : b.material;
            p.positions.reserve(b.src.size());
            for (const Corner& c : b.src) p.positions.push_back(positions[static_cast<std::size_t>(c.v)]);
            if (b.any_uv) for (const Corner& c : b.src) p.uv0.push_back(c.t >= 0 ? uvs[static_cast<std::size_t>(c.t)] : Vec2{0, 1});
            if (!b.missing_normal) for (const Corner& c : b.src) p.normals.push_back(normals[static_cast<std::size_t>(c.n)]);
            if (tinted) for (const Corner& c : b.src) p.colors.push_back(colors[static_cast<std::size_t>(c.v)]);
            p.indices = std::move(b.indices);
            if (groups_seen) p.smoothing_groups = std::move(b.groups);
            calculate = calculate || b.missing_normal;
            md.primitives.push_back(std::move(p));
        }
        if (calculate) {
            std::vector<std::vector<std::uint32_t>> kept;
            for (const MeshPrimitive& p : md.primitives) kept.push_back(p.smoothing_groups);
            calculate_normals(md, smooth);
            for (std::size_t pi = 0; pi < md.primitives.size(); ++pi) md.primitives[pi].smoothing_groups = std::move(kept[pi]);
        }
        for (MeshPrimitive& p : md.primitives) {
            if (!p.positions.empty()) {
                p.bounds_min = p.bounds_max = p.positions[0];
                for (const Vec3& q : p.positions) {
                    p.bounds_min = Vec3{std::min(p.bounds_min.x, q.x), std::min(p.bounds_min.y, q.y), std::min(p.bounds_min.z, q.z)};
                    p.bounds_max = Vec3{std::max(p.bounds_max.x, q.x), std::max(p.bounds_max.y, q.y), std::max(p.bounds_max.z, q.z)};
                }
            }
            generate_tangents(p);
        }
        NodeData node;
        node.name = mb.name;
        node.mesh = static_cast<int>(out.meshes.size());
        out.roots.push_back(static_cast<int>(out.nodes.size()));
        out.nodes.push_back(std::move(node));
        out.meshes.push_back(std::move(md));
    }
    return true;
}

bool load_obj(std::span<const std::uint8_t> bytes, std::string_view base_dir, Model& out, std::string& error) {
    const platform::ResolvedRoot folder{std::string(base_dir)};
    const ObjFileReader read = [&](const std::string& relative, std::vector<std::uint8_t>& data) {
        std::string full, why;
        if (base_dir.empty()) full = relative;
        else if (!folder.inside(relative, full, why)) return false;
        return platform::read_file(full, data);
    };
    return load_obj(bytes, read, out, error);
}

bool load_model_source(std::span<const std::uint8_t> bytes, std::string_view path, Model& out, std::string& error) {
    const bool fbx = (bytes.size() > 20 && std::memcmp(bytes.data(), "Kaydara FBX Binary", 18) == 0) || (bytes.size() > 6 && std::memcmp(bytes.data(), "; FBX ", 6) == 0);
    if (fbx) return load_fbx(bytes, out, error);
    if (is_obj_path(path)) return load_obj(bytes, platform::parent_path(path), out, error);
    return load_gltf(bytes, platform::parent_path(path), out, error);
}

}  // namespace jage::assets
