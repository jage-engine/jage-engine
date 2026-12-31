// Model import settings: imported, calculated or dropped normals and tangents (manual 10, "Model import settings").
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdio>
#include <map>
#include <numeric>
#include <utility>

#include "jage/assets/model.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/platform/file.hpp"

namespace jage::assets {
namespace {

using core::json::Value;

template <typename E, std::size_t N>
bool parse_name(const Value& o, const char* key, const std::array<const char*, N>& names, E& out, std::string& error) {
    const Value* v = o.find(key);
    if (v == nullptr) return true;
    if (v->type() == core::json::Type::String)
        for (std::size_t i = 0; i < N; ++i) if (v->as_string() == names[i]) { out = static_cast<E>(i); return true; }
    error = std::string("model import setting ") + key + " is not one of";
    for (std::size_t i = 0; i < N; ++i) error += std::string(i == 0 ? " " : ", ") + names[i];
    return false;
}

constexpr std::array<const char*, 3> kNormals{"import", "calculate", "none"};
constexpr std::array<const char*, 2> kTextures{"import", "skip"};
constexpr std::array<const char*, 2> kImpostor{"off", "whole"};
constexpr std::array<const char*, 4> kWeighting{"unweighted", "area", "angle", "area_and_angle"};
constexpr std::array<const char*, 4> kSmoothing{"prefer_groups", "groups", "angle", "none"};
constexpr std::array<const char*, 3> kTangents{"import", "calculate", "none"};
constexpr std::array<const char*, 6> kUnits{"file", "m", "cm", "mm", "in", "ft"};
constexpr std::array<double, 6> kUnitMetres{0, 1, 0.01, 0.001, 0.0254, 0.3048};
constexpr std::array<const char*, 3> kAxes{"file", "y_up", "z_up"};
constexpr std::array<const char*, 2> kFaces{"file", "match_normals"};
constexpr std::array<const char*, 3> kContacts{"off", "find", "solve"};

struct V { double x = 0, y = 0, z = 0; };
V sub(const Vec3& a, const Vec3& b) { return {static_cast<double>(a.x) - static_cast<double>(b.x), static_cast<double>(a.y) - static_cast<double>(b.y), static_cast<double>(a.z) - static_cast<double>(b.z)}; }
V cross(const V& a, const V& b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
double dot(const V& a, const V& b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
double len(const V& a) { return std::sqrt(dot(a, a)); }

constexpr double kClear = 0.25;  // the cosine beyond which a triangle clearly lies with or against its normals

// The cosine between a triangle and the sum of its corner normals; false: it has no area or no direction.
bool facing(const MeshPrimitive& p, std::size_t i, double& cosine) {
    const std::size_t a = p.indices[i], b = p.indices[i + 1], c = p.indices[i + 2];
    const V face = cross(sub(p.positions[b], p.positions[a]), sub(p.positions[c], p.positions[a]));
    V normal;
    for (const std::size_t v : {a, b, c}) { normal.x += static_cast<double>(p.normals[v].x); normal.y += static_cast<double>(p.normals[v].y); normal.z += static_cast<double>(p.normals[v].z); }
    const double size = len(face) * len(normal);
    if (!(size > 0)) return false;
    cosine = dot(face, normal) / size;
    return true;
}

struct Winding {
    std::size_t faces = 0, against = 0;
    // foliage that holds each triangle twice has one half against its normals
    [[nodiscard]] bool reversed() const { return against * 4 > faces * 3; }
};
Winding winding_of(const MeshPrimitive& p) {
    Winding w;
    if (p.normals.empty() || !primitive_consistent(p)) return w;
    for (std::size_t i = 0; i + 2 < p.indices.size(); i += 3) {
        double cosine = 0;
        if (!facing(p, i, cosine)) continue;
        ++w.faces;
        if (cosine < -kClear) ++w.against;
    }
    return w;
}

// Turns a primitive wound against its normals; a triangle that clearly lies with them stays.
void match_normals(MeshPrimitive& p) {
    if (!winding_of(p).reversed()) return;
    for (std::size_t i = 0; i + 2 < p.indices.size(); i += 3) {
        double cosine = 0;
        if (facing(p, i, cosine) && cosine > kClear) continue;
        std::swap(p.indices[i + 1], p.indices[i + 2]);
        if (p.hard_edges.size() == p.indices.size()) std::swap(p.hard_edges[i], p.hard_edges[i + 2]);
    }
}

// the welded position of a vertex: its exact coordinates, -0 as 0
std::array<std::uint32_t, 3> weld_key(const Vec3& p) {
    auto bits = [](float f) { return std::bit_cast<std::uint32_t>(f == 0.0f ? 0.0f : f); };
    return {bits(p.x), bits(p.y), bits(p.z)};
}

std::uint32_t find(std::vector<std::uint32_t>& parent, std::uint32_t i) {
    while (parent[i] != i) { parent[i] = parent[parent[i]]; i = parent[i]; }
    return i;
}

}  // namespace

void calculate_normals(MeshData& md, const ModelImportSettings& s) {
    struct Tri { std::size_t prim; std::array<std::uint32_t, 3> v; std::array<std::uint32_t, 3> w; V unit; double area = 0; std::array<double, 3> angle{}; std::uint32_t groups = 0; std::array<bool, 3> hard{}; };
    std::vector<Tri> tris;
    std::map<std::array<std::uint32_t, 3>, std::uint32_t> welded;
    bool has_groups = false;
    for (std::size_t pi = 0; pi < md.primitives.size(); ++pi) {
        const MeshPrimitive& p = md.primitives[pi];
        const std::size_t count = p.indices.size() / 3;
        const bool groups = p.smoothing_groups.size() == count, edges = p.hard_edges.size() == count * 3;
        has_groups = has_groups || groups || edges;
        for (std::size_t t = 0; t < count; ++t) {
            Tri tri;
            tri.prim = pi;
            bool valid = true;
            for (std::size_t k = 0; k < 3; ++k) {
                tri.v[k] = p.indices[t * 3 + k];
                if (tri.v[k] >= p.positions.size()) { valid = false; break; }
                tri.w[k] = welded.emplace(weld_key(p.positions[tri.v[k]]), static_cast<std::uint32_t>(welded.size())).first->second;
            }
            if (!valid) continue;
            const Vec3 &a = p.positions[tri.v[0]], &b = p.positions[tri.v[1]], &c = p.positions[tri.v[2]];
            const V n = cross(sub(b, a), sub(c, a));
            const double l = len(n);
            tri.area = l * 0.5;
            tri.unit = l > 0 ? V{n.x / l, n.y / l, n.z / l} : V{};
            for (std::size_t k = 0; k < 3; ++k) {
                const Vec3& o = p.positions[tri.v[k]];
                const V e1 = sub(p.positions[tri.v[(k + 1) % 3]], o), e2 = sub(p.positions[tri.v[(k + 2) % 3]], o);
                const double d = len(e1) * len(e2);
                tri.angle[k] = d > 0 ? core::detmath::acos(std::clamp(dot(e1, e2) / d, -1.0, 1.0)) : 0.0;
                tri.hard[k] = edges && p.hard_edges[t * 3 + k] != 0;
            }
            tri.groups = groups ? p.smoothing_groups[t] : 0xFFFFFFFFu;
            tris.push_back(tri);
        }
    }
    const SmoothingSource source = s.smoothing == SmoothingSource::PreferGroups ? (has_groups ? SmoothingSource::Groups : SmoothingSource::Angle) : s.smoothing;
    const double min_cos = core::detmath::cos(static_cast<double>(std::clamp(s.smoothing_angle, 0.0f, 180.0f)) * 3.14159265358979323846 / 180.0);
    // corners joined across every soft edge; a welded edge is keyed by its two welded positions, lower first
    std::vector<std::uint32_t> parent(tris.size() * 3);
    std::iota(parent.begin(), parent.end(), 0u);
    std::map<std::pair<std::uint32_t, std::uint32_t>, std::vector<std::pair<std::uint32_t, std::uint32_t>>> edges;  // -> (triangle, corner the edge starts at)
    for (std::size_t t = 0; t < tris.size(); ++t)
        for (std::uint32_t k = 0; k < 3; ++k) {
            const std::uint32_t a = tris[t].w[k], b = tris[t].w[(k + 1) % 3];
            if (a != b) edges[{std::min(a, b), std::max(a, b)}].emplace_back(static_cast<std::uint32_t>(t), k);
        }
    auto soft = [&](const Tri& t1, std::uint32_t k1, const Tri& t2, std::uint32_t k2) {
        if (t1.area <= 0 || t2.area <= 0) return false;
        switch (source) {
            case SmoothingSource::None: return true;
            case SmoothingSource::Groups: return !t1.hard[k1] && !t2.hard[k2] && (t1.groups & t2.groups) != 0;
            default: return dot(t1.unit, t2.unit) >= min_cos;
        }
    };
    auto corner_at = [&](std::uint32_t t, std::uint32_t welded_id) {
        for (std::uint32_t k = 0; k < 3; ++k) if (tris[t].w[k] == welded_id) return t * 3 + k;
        return t * 3;
    };
    // a non-manifold edge pairs each face with the next kEdgePairs faces only: a crafted fan stays linear
    constexpr std::size_t kEdgePairs = 16;
    for (const auto& [key, list] : edges)
        for (std::size_t i = 0; i < list.size(); ++i)
            for (std::size_t j = i + 1; j < list.size() && j <= i + kEdgePairs; ++j) {
                const auto [t1, k1] = list[i];
                const auto [t2, k2] = list[j];
                if (!soft(tris[t1], k1, tris[t2], k2)) continue;
                for (const std::uint32_t w : {key.first, key.second}) {
                    const std::uint32_t r1 = find(parent, corner_at(t1, w)), r2 = find(parent, corner_at(t2, w));
                    if (r1 != r2) parent[std::max(r1, r2)] = std::min(r1, r2);
                }
            }
    // each set of joined corners: the weighted sum of its faces' normals
    std::vector<V> sum(parent.size());
    for (std::size_t c = 0; c < parent.size(); ++c) {
        const Tri& t = tris[c / 3];
        const double angle = t.angle[c % 3];
        const double w = s.weighting == NormalWeighting::Unweighted ? 1.0 : s.weighting == NormalWeighting::Area ? t.area : s.weighting == NormalWeighting::Angle ? angle : t.area * angle;
        V& d = sum[find(parent, static_cast<std::uint32_t>(c))];
        d.x += t.unit.x * w; d.y += t.unit.y * w; d.z += t.unit.z * w;
    }
    // vertices again: one per old vertex and normal
    std::vector<MeshPrimitive> out(md.primitives.size());
    std::vector<std::vector<std::uint32_t>> sources(md.primitives.size());
    std::vector<std::map<std::pair<std::uint32_t, std::array<std::uint32_t, 3>>, std::uint32_t>> made(md.primitives.size());
    for (std::size_t pi = 0; pi < md.primitives.size(); ++pi) {
        const MeshPrimitive& p = md.primitives[pi];
        MeshPrimitive& q = out[pi];
        q.name = p.name; q.material = p.material; q.bounds_min = p.bounds_min; q.bounds_max = p.bounds_max;
    }
    for (std::size_t c = 0; c < parent.size(); ++c) {
        const Tri& t = tris[c / 3];
        const MeshPrimitive& p = md.primitives[t.prim];
        MeshPrimitive& q = out[t.prim];
        const V& n = sum[find(parent, static_cast<std::uint32_t>(c))];
        const double l = len(n);
        const V u = l > 0 ? V{n.x / l, n.y / l, n.z / l} : (t.area > 0 ? t.unit : V{0, 1, 0});
        const Vec3 nf{static_cast<float>(u.x), static_cast<float>(u.y), static_cast<float>(u.z)};
        const std::uint32_t v = t.v[c % 3];
        const auto [it, fresh] = made[t.prim].emplace(std::make_pair(v, weld_key(nf)), static_cast<std::uint32_t>(q.positions.size()));
        if (fresh) {
            q.positions.push_back(p.positions[v]);
            if (!p.shapes.empty()) sources[t.prim].push_back(v);
            q.normals.push_back(nf);
            if (p.uv0.size() == p.positions.size()) q.uv0.push_back(p.uv0[v]);
            if (p.uv1.size() == p.positions.size()) q.uv1.push_back(p.uv1[v]);
            if (p.uv2.size() == p.positions.size()) q.uv2.push_back(p.uv2[v]);
            if (p.uv3.size() == p.positions.size()) q.uv3.push_back(p.uv3[v]);
            if (p.colors.size() == p.positions.size()) q.colors.push_back(p.colors[v]);
            if (p.joints.size() == p.positions.size() * 4) for (std::size_t k = 0; k < 4; ++k) { q.joints.push_back(p.joints[v * 4 + k]); q.weights.push_back(p.weights[v * 4 + k]); }
            if (p.joints1.size() == p.positions.size() * 4) for (std::size_t k = 0; k < 4; ++k) { q.joints1.push_back(p.joints1[v * 4 + k]); q.weights1.push_back(p.weights1[v * 4 + k]); }
        }
        q.indices.push_back(it->second);
    }
    for (std::size_t i = 0; i < out.size(); ++i) remap_shapes(md.primitives[i].shapes, sources[i], out[i]);
    md.primitives = std::move(out);
}

namespace {

constexpr std::array<const char*, 12> kTakeKeys{"loop", "root_travel", "loop_pose", "cycle_offset", "bake_rotation", "bake_height", "bake_xz", "speed", "warp", "markers", "contacts", "sample_rate"};

bool parse_rate(const Value& v, const std::string& name, std::string& error) {
    if (v.is_number() && v.as_double() >= 0 && v.as_double() <= 240 && std::trunc(v.as_double()) == v.as_double()) return true;
    error = name + " takes a whole number from 0 to 240 (0 follows the source)";
    return false;
}

bool parse_take(const std::string& take, const Value& v, TakeImportSettings& out, std::string& error) {
    out.take = take;
    if (v.type() != core::json::Type::Object) { error = "model import setting clips." + take + " is no object"; return false; }
    for (const auto& [key, value] : v.as_object()) {
        if (std::find_if(kTakeKeys.begin(), kTakeKeys.end(), [&](const char* k) { return key == k; }) == kTakeKeys.end()) {
            error = "model import setting clips." + take + " has no key " + key + " (loop, root_travel, loop_pose, cycle_offset, bake_rotation, bake_height, bake_xz, speed, warp, markers, contacts, sample_rate)";
            return false;
        }
        const std::string name = "model import setting clips." + take + "." + key;
        if (key == "loop") {
            if (value.type() == core::json::Type::Bool) out.loop = value.as_bool() ? TakeLoop::On : TakeLoop::Off;
            else if (value.type() == core::json::Type::String && value.as_string() == "auto") out.loop = TakeLoop::Auto;
            else { error = name + " takes auto, true or false"; return false; }
        } else if (key == "warp") {
            std::string why;
            if (!warp_windows_from_json(value, out.settings.warp, why)) { error = name + ": " + why; return false; }
        } else if (key == "markers") {
            std::string why;
            if (!take_markers_from_json(value, out.settings.markers, why)) { error = name + ": " + why; return false; }
        } else if (key == "contacts") {
            const auto is = value.type() == core::json::Type::String ? std::ranges::find(kContacts, value.as_string()) : kContacts.end();
            if (is == kContacts.end()) { error = name + " is off, find or solve"; return false; }
            out.contacts = static_cast<ModelContacts>(is - kContacts.begin());
        } else if (key == "sample_rate") {
            if (!parse_rate(value, name, error)) return false;
            out.settings.sample_rate = static_cast<int>(value.as_int());
        } else if (key == "root_travel") {
            if (value.type() != core::json::Type::String || (value.as_string() != "in_place" && value.as_string() != "root_motion")) { error = name + " is in_place or root_motion"; return false; }
            out.settings.root_motion = value.as_string() == "root_motion";
        } else if (key == "cycle_offset" || key == "speed") {
            const bool cycle = key == "cycle_offset";
            if (!value.is_number() || (cycle ? !(value.as_double() >= 0.0 && value.as_double() <= 1.0) : !(value.as_double() > 0.0 && value.as_double() <= 100.0))) {
                error = name + (cycle ? " is no number from 0 to 1" : " is no number above 0 and up to 100");
                return false;
            }
            (cycle ? out.settings.cycle_offset : out.settings.speed) = static_cast<float>(value.as_double());
        } else {
            if (value.type() != core::json::Type::Bool) { error = name + " takes true or false"; return false; }
            bool& flag = key == "loop_pose" ? out.settings.loop_pose : key == "bake_rotation" ? out.settings.bake_rotation : key == "bake_height" ? out.settings.bake_height : out.settings.bake_xz;
            flag = value.as_bool();
        }
    }
    return true;
}

}  // namespace

namespace {
// Whether a channel of vectors ever leaves its first value, by more than a hundredth of a millimetre.
bool moves(const AnimationChannel& c) {
    const bool cubic = c.interpolation == AnimationChannel::Interpolation::CubicSpline;
    const std::size_t stride = cubic ? 9 : 3, at = cubic ? 3 : 0;
    for (std::size_t i = 0; i < c.values.size() / stride * stride; ++i) {
        const std::size_t part = i % stride;
        const bool value = part >= at && part < at + 3;
        if (std::fabs(c.values[i] - (value ? c.values[part] : 0.0f)) > 1e-5f) return true;
    }
    return false;
}
}  // namespace

std::vector<char> take_way_channels(const Model& m, const ClipData& clip) {
    const std::size_t count = m.nodes.size();
    const auto node = [&](int n) { return n >= 0 && static_cast<std::size_t>(n) < count; };
    std::vector<char> bone(count, 0), above(count, 0);
    for (std::size_t i = 0; i < count; ++i) bone[i] = m.nodes[i].bone ? 1 : 0;
    for (const SkinData& s : m.skins) for (const int j : s.joints) if (node(j)) bone[static_cast<std::size_t>(j)] = 1;
    for (std::size_t i = 0; i < count; ++i) if (bone[i] != 0) for (int n = static_cast<int>(i); node(n) && above[static_cast<std::size_t>(n)] == 0; n = m.nodes[static_cast<std::size_t>(n)].parent) above[static_cast<std::size_t>(n)] = 1;
    std::vector<char> rank(clip.channels.size(), 0);
    char best = 1;
    for (std::size_t i = 0; i < rank.size(); ++i) {
        const AnimationChannel& c = clip.channels[i];
        if (c.path != AnimationChannel::Path::Translation || !node(c.node)) continue;
        const auto at = static_cast<std::size_t>(c.node);
        rank[i] = static_cast<char>(1 + (bone[at] != 0 || moves(c) ? 1 : 0) + (above[at] != 0 ? 2 : 0));
        best = std::max(best, rank[i]);
    }
    for (char& r : rank) r = r == best ? 1 : 0;
    return rank;
}

int take_root(const Model& m, const ClipData& clip) {
    const std::vector<char> way = take_way_channels(m, clip);
    int root = -1, depth = 0;
    for (std::size_t i = 0; i < way.size(); ++i) {
        if (way[i] == 0) continue;
        const int node = clip.channels[i].node;
        int d = 0;
        for (int n = m.nodes[static_cast<std::size_t>(node)].parent; n >= 0 && static_cast<std::size_t>(n) < m.nodes.size() && d < 1024; n = m.nodes[static_cast<std::size_t>(n)].parent) ++d;
        if (root < 0 || d < depth) { root = node; depth = d; }
    }
    return root;
}

bool take_is_cycle(const Model& m, const ClipData& clip, std::string* differs) {
    // the root's travel is set aside when the take animates more than it (a walk); a take that only moves the root is that move
    int root = take_root(m, clip);
    if (std::none_of(clip.channels.begin(), clip.channels.end(), [&](const AnimationChannel& c) { return c.times.size() > 1 && !(c.node == root && c.path == AnimationChannel::Path::Translation); })) root = -2;
    bool keyed = false;
    for (const AnimationChannel& c : clip.channels) {
        const std::size_t keys = c.times.size();
        if (keys < 2) continue;
        const std::size_t stride = c.interpolation == AnimationChannel::Interpolation::CubicSpline ? 3 : 1;
        const std::size_t n = c.values.size() / (keys * stride);
        if (n == 0) continue;
        keyed = true;
        if (c.path == AnimationChannel::Path::Translation && c.node == root) continue;  // the root's travel: in place or root motion
        const std::size_t at = stride == 3 ? n : 0;
        const float* first = c.values.data() + at;
        const float* last = c.values.data() + (keys - 1) * stride * n + at;
        bool same = true;
        if (c.path == AnimationChannel::Path::Rotation && n == 4) {
            double dot = 0, a2 = 0, b2 = 0;
            for (int k = 0; k < 4; ++k) {
                dot += static_cast<double>(first[k]) * static_cast<double>(last[k]);
                a2 += static_cast<double>(first[k]) * static_cast<double>(first[k]);
                b2 += static_cast<double>(last[k]) * static_cast<double>(last[k]);
            }
            same = a2 > 0 && b2 > 0 && std::fabs(dot) >= 0.9999905 * std::sqrt(a2 * b2);  // cos of a quarter degree: half the angle
        } else {
            for (std::size_t i = 0; i < n; ++i) same = same && std::fabs(first[i] - last[i]) <= 1e-3f;
        }
        if (same) continue;
        if (differs != nullptr) {
            static constexpr const char* kPaths[] = {"translation", "rotation", "scale", "weights"};
            const std::string node = c.node >= 0 && static_cast<std::size_t>(c.node) < m.nodes.size() ? m.nodes[static_cast<std::size_t>(c.node)].name : std::string("?");
            *differs = node + " " + kPaths[static_cast<std::size_t>(c.path) & 3u];
        }
        return false;
    }
    return keyed;
}

namespace {
constexpr std::array<const char*, 12> kWarpKeys{"target", "start", "end", "min_scale", "max_scale", "max_offset", "max_turn", "pin", "pin_offset", "pin_start", "pin_end", "pin_blend"};
bool warp_vec(const Value& v, float out[3]) {
    if (v.type() != core::json::Type::Array || v.as_array().size() != 3) return false;
    for (std::size_t i = 0; i < 3; ++i) {
        if (!v.as_array()[i].is_number() || !std::isfinite(v.as_array()[i].as_double())) return false;
        out[i] = static_cast<float>(v.as_array()[i].as_double());
    }
    return true;
}
Value warp_vec_out(const float v[3]) { return Value(core::json::Array{Value(static_cast<double>(v[0])), Value(static_cast<double>(v[1])), Value(static_cast<double>(v[2]))}); }
}  // namespace

bool take_markers_from_json(const Value& v, std::vector<TakeMarker>& out, std::string& error) {
    out.clear();
    if (v.type() != core::json::Type::Array || v.as_array().size() > 4096) { error = "markers is no array of at most 4096 markers"; return false; }
    for (const Value& m : v.as_array()) {
        const Value *time = m.type() == core::json::Type::Object ? m.find("time") : nullptr, *name = m.type() == core::json::Type::Object ? m.find("name") : nullptr;
        if (time == nullptr || name == nullptr || !time->is_number() || !(time->as_double() >= 0.0 && time->as_double() <= 86400.0) || name->type() != core::json::Type::String || name->as_string().empty()) {
            error = "marker " + std::to_string(out.size()) + " has no time in seconds from 0 on and no name";
            return false;
        }
        out.push_back(TakeMarker{static_cast<float>(time->as_double()), name->as_string()});
    }
    return true;
}
Value take_markers_to_json(const std::vector<TakeMarker>& markers) {
    core::json::Array out;
    for (const TakeMarker& m : markers) out.emplace_back(core::json::Object{{"time", Value(static_cast<double>(m.time))}, {"name", Value(m.name)}});
    return Value(std::move(out));
}

bool warp_windows_from_json(const Value& v, std::vector<WarpWindow>& out, std::string& error) {
    out.clear();
    if (v.type() != core::json::Type::Array) { error = "warp is no array of windows"; return false; }
    for (const Value& w : v.as_array()) {
        const std::string at = "warp window " + std::to_string(out.size());
        if (w.type() != core::json::Type::Object) { error = at + " is no object"; return false; }
        WarpWindow win;
        for (const auto& [key, x] : w.as_object()) {
            if (std::find_if(kWarpKeys.begin(), kWarpKeys.end(), [&](const char* k) { return key == k; }) == kWarpKeys.end()) {
                error = at + " has no key " + key + " (target, start, end, min_scale, max_scale, max_offset, max_turn, pin, pin_offset, pin_start, pin_end, pin_blend)";
                return false;
            }
            if (key == "target" || key == "pin") {
                if (x.type() != core::json::Type::String) { error = at + ": " + key + " is no name"; return false; }
                (key == "target" ? win.target : win.pin) = x.as_string();
            } else if (key == "min_scale" || key == "max_scale" || key == "pin_offset") {
                if (!warp_vec(x, key == "min_scale" ? win.min_scale : key == "max_scale" ? win.max_scale : win.pin_offset)) { error = at + ": " + key + " is no array of three numbers"; return false; }
            } else {
                if (!x.is_number() || !std::isfinite(x.as_double())) { error = at + ": " + key + " is no number"; return false; }
                const auto f = static_cast<float>(x.as_double());
                float& field = key == "start" ? win.start : key == "end" ? win.end : key == "max_offset" ? win.max_offset : key == "max_turn" ? win.max_turn : key == "pin_start" ? win.pin_start : key == "pin_end" ? win.pin_end : win.pin_blend;
                field = f;
            }
        }
        if (win.target.empty()) { error = at + " names no target"; return false; }
        if (!(win.start >= 0) || !(win.end > win.start)) { error = at + ": start must be 0 or more and end after it"; return false; }
        for (int i = 0; i < 3; ++i) if (!(win.min_scale[i] <= win.max_scale[i])) { error = at + ": min_scale must not exceed max_scale"; return false; }
        if (!(win.max_offset >= 0)) { error = at + ": max_offset must be 0 or more"; return false; }
        if (!(win.max_turn >= 0 && win.max_turn <= 180)) { error = at + ": max_turn must lie from 0 to 180 degrees"; return false; }
        if (!(win.pin_blend >= 0)) { error = at + ": pin_blend must be 0 or more"; return false; }
        if (!win.pin.empty() && !(win.pin_start >= win.start && win.pin_end <= win.end && win.pin_start <= win.pin_end)) { error = at + ": the pin's time must lie in the window"; return false; }
        for (std::size_t k = 0; k < out.size(); ++k) {
            if (!(win.start < out[k].end && out[k].start < win.end)) continue;
            char why[160];
            std::snprintf(why, sizeof why, ": %.3f-%.3f s overlaps warp window %zu (%.3f-%.3f s); the windows of a clip must not overlap", static_cast<double>(win.start), static_cast<double>(win.end), k,
                          static_cast<double>(out[k].start), static_cast<double>(out[k].end));
            error = at + why;
            return false;
        }
        out.push_back(std::move(win));
    }
    return true;
}

Value warp_windows_to_json(const std::vector<WarpWindow>& windows) {
    core::json::Array a;
    for (const WarpWindow& w : windows) {
        core::json::Object o;
        o.emplace_back("target", Value(w.target));
        o.emplace_back("start", Value(static_cast<double>(w.start)));
        o.emplace_back("end", Value(static_cast<double>(w.end)));
        o.emplace_back("min_scale", warp_vec_out(w.min_scale));
        o.emplace_back("max_scale", warp_vec_out(w.max_scale));
        o.emplace_back("max_offset", Value(static_cast<double>(w.max_offset)));
        o.emplace_back("max_turn", Value(static_cast<double>(w.max_turn)));
        if (!w.pin.empty()) {
            o.emplace_back("pin", Value(w.pin));
            o.emplace_back("pin_offset", warp_vec_out(w.pin_offset));
            o.emplace_back("pin_start", Value(static_cast<double>(w.pin_start)));
            o.emplace_back("pin_end", Value(static_cast<double>(w.pin_end)));
            o.emplace_back("pin_blend", Value(static_cast<double>(w.pin_blend)));
        }
        a.emplace_back(std::move(o));
    }
    return Value(std::move(a));
}

ModelContacts contacts_of_take(const ModelImportSettings& s, std::string_view take) noexcept {
    for (const TakeImportSettings& t : s.takes) if (t.take == take && t.contacts) return *t.contacts;
    return s.contacts;
}

bool parse_model_import_settings(const Value& import_settings, ModelImportSettings& out, std::string& error) {
    out = ModelImportSettings{};
    if (import_settings.type() != core::json::Type::Object) return true;
    if (!parse_name(import_settings, "normals", kNormals, out.normals, error) || !parse_name(import_settings, "normal_weighting", kWeighting, out.weighting, error) ||
        !parse_name(import_settings, "smoothing", kSmoothing, out.smoothing, error) || !parse_name(import_settings, "tangents", kTangents, out.tangents, error) ||
        !parse_name(import_settings, "unit", kUnits, out.unit, error) || !parse_name(import_settings, "axes", kAxes, out.axes, error) ||
        !parse_name(import_settings, "textures", kTextures, out.textures, error) || !parse_name(import_settings, "faces", kFaces, out.faces, error) ||
        !parse_name(import_settings, "contacts", kContacts, out.contacts, error) || !parse_name(import_settings, "impostor", kImpostor, out.impostor, error)) return false;
    if (const Value* lods = import_settings.find("generate_lods")) {
        if (lods->type() != core::json::Type::Bool) { error = "generate_lods takes true or false"; return false; }
        out.generate_lods = lods->as_bool();
    }
    if (const Value* rate = import_settings.find("sample_rate")) {
        if (!parse_rate(*rate, "model import setting sample_rate", error)) return false;
        out.sample_rate = static_cast<int>(rate->as_int());
    }
    if (const Value* f = import_settings.find("scale_factor")) {
        if (!f->is_number() || !(f->as_double() > 0.0 && f->as_double() <= 1.0e6)) { error = "model import setting scale_factor is no number above 0 and up to 1000000"; return false; }
        out.scale_factor = f->as_double();
    }
    if (const Value* a = import_settings.find("smoothing_angle")) {
        if (!a->is_number() || !(a->as_double() >= 0.0 && a->as_double() <= 180.0)) { error = "model import setting smoothing_angle is no angle from 0 to 180 degrees"; return false; }
        out.smoothing_angle = static_cast<float>(a->as_double());
    }
    if (const Value* r = import_settings.find("rig")) {
        if (r->type() != core::json::Type::String || r->as_string().empty()) { error = "model import setting rig is no skeleton profile name, auto or none"; return false; }
        out.rig = r->as_string() == "auto" ? std::string() : r->as_string();
    }
    if (const Value* rm = import_settings.find("texture_remap")) {
        if (rm->type() != core::json::Type::Object) { error = "model import setting texture_remap is no object of texture paths"; return false; }
        for (const auto& [from, v] : rm->as_object()) {
            if (from.empty()) { error = "model import setting texture_remap has an empty texture key"; return false; }
            if (v.type() == core::json::Type::Null) { out.texture_remap.push_back(TextureRemap{from, std::string()}); continue; }
            if (v.type() != core::json::Type::String) { error = "model import setting texture_remap target for " + from + " must be a relative path string or null"; return false; }
            if (v.as_string().empty()) { out.texture_remap.push_back(TextureRemap{from, std::string()}); continue; }
            std::string folded, why;
            if (!platform::fold_relative(v.as_string(), folded, why) || folded.empty()) {
                error = "model import setting texture_remap target for " + from + " must be a relative path inside assets/: " + why;
                return false;
            }
            out.texture_remap.push_back(TextureRemap{from, std::move(folded)});
        }
        std::sort(out.texture_remap.begin(), out.texture_remap.end(), [](const TextureRemap& a, const TextureRemap& b) { return a.from < b.from; });
    }
    if (const Value* c = import_settings.find("clips")) {
        if (c->type() != core::json::Type::Object) { error = "model import setting clips is no object of takes"; return false; }
        for (const auto& [take, v] : c->as_object()) {
            out.takes.emplace_back();
            if (!parse_take(take, v, out.takes.back(), error)) return false;
        }
    }
    return true;
}

void write_model_import_settings(const ModelImportSettings& s, core::json::Object& o) {
    o.emplace_back("generate_lods", Value(s.generate_lods));
    o.emplace_back("faces", Value(kFaces[static_cast<std::size_t>(s.faces)]));
    o.emplace_back("normals", Value(kNormals[static_cast<std::size_t>(s.normals)]));
    o.emplace_back("normal_weighting", Value(kWeighting[static_cast<std::size_t>(s.weighting)]));
    o.emplace_back("smoothing", Value(kSmoothing[static_cast<std::size_t>(s.smoothing)]));
    o.emplace_back("smoothing_angle", Value(static_cast<double>(s.smoothing_angle)));
    o.emplace_back("tangents", Value(kTangents[static_cast<std::size_t>(s.tangents)]));
    o.emplace_back("scale_factor", Value(s.scale_factor));
    o.emplace_back("unit", Value(kUnits[static_cast<std::size_t>(s.unit)]));
    o.emplace_back("axes", Value(kAxes[static_cast<std::size_t>(s.axes)]));
    o.emplace_back("textures", Value(kTextures[static_cast<std::size_t>(s.textures)]));
    if (!s.texture_remap.empty()) {
        core::json::Object remap;
        for (const TextureRemap& r : s.texture_remap) remap.emplace_back(r.from, Value(r.to));
        o.emplace_back("texture_remap", Value(std::move(remap)));
    }
    if (!s.rig.empty()) o.emplace_back("rig", Value(s.rig));
    if (s.sample_rate != 0) o.emplace_back("sample_rate", Value(s.sample_rate));
    if (s.contacts != ModelContacts::Off) o.emplace_back("contacts", Value(kContacts[static_cast<std::size_t>(s.contacts)]));
    if (s.impostor != ModelImpostorMode::Off) o.emplace_back("impostor", Value(kImpostor[static_cast<std::size_t>(s.impostor)]));
    if (s.takes.empty()) return;
    core::json::Object clips;
    for (const TakeImportSettings& t : s.takes) {
        core::json::Object c;
        c.emplace_back("loop", t.loop == TakeLoop::Auto ? Value("auto") : Value(t.loop == TakeLoop::On));
        c.emplace_back("root_travel", Value(t.settings.root_motion ? "root_motion" : "in_place"));
        c.emplace_back("loop_pose", Value(t.settings.loop_pose));
        c.emplace_back("cycle_offset", Value(static_cast<double>(t.settings.cycle_offset)));
        c.emplace_back("bake_rotation", Value(t.settings.bake_rotation));
        c.emplace_back("bake_height", Value(t.settings.bake_height));
        c.emplace_back("bake_xz", Value(t.settings.bake_xz));
        c.emplace_back("speed", Value(static_cast<double>(t.settings.speed)));
        if (!t.settings.warp.empty()) c.emplace_back("warp", warp_windows_to_json(t.settings.warp));
        if (!t.settings.markers.empty()) c.emplace_back("markers", take_markers_to_json(t.settings.markers));
        if (t.settings.sample_rate) c.emplace_back("sample_rate", Value(*t.settings.sample_rate));
        if (t.contacts) c.emplace_back("contacts", Value(kContacts[static_cast<std::size_t>(*t.contacts)]));
        clips.emplace_back(t.take, Value(std::move(c)));
    }
    o.emplace_back("clips", Value(std::move(clips)));
}

void apply_model_import_settings(Model& m, const ModelImportSettings& s, std::vector<std::string>* warnings) {
    for (MeshData& md : m.meshes) {
        if (s.faces == ModelFaces::MatchNormals) for (MeshPrimitive& p : md.primitives) match_normals(p);
        if (s.normals == NormalMode::Calculate) calculate_normals(md, s);
        for (MeshPrimitive& p : md.primitives) {
            p.generate_lods = s.generate_lods;
            p.smoothing_groups.clear();
            p.hard_edges.clear();
            if (s.normals == NormalMode::None) { p.normals.clear(); p.tangents.clear(); continue; }
            if (s.tangents == TangentMode::None) p.tangents.clear();
            else if (s.tangents == TangentMode::Calculate || s.normals == NormalMode::Calculate || p.tangents.size() != p.positions.size()) generate_tangents(p);
        }
    }
    const double unit = s.unit == ModelUnit::File || m.unit_metres <= 0 ? 1.0 : kUnitMetres[static_cast<std::size_t>(s.unit)] / m.unit_metres;
    ModelAxes from;
    if (!model_axes_of(m, s.axes, from)) from = ModelAxes{};
    convert_model_space(m, from, unit * s.scale_factor);
    for (ClipData& c : m.clips) {
        const auto t = std::find_if(s.takes.begin(), s.takes.end(), [&](const TakeImportSettings& x) { return x.take == c.name; });
        const TakeLoop mode = t != s.takes.end() ? t->loop : TakeLoop::Auto;
        c.settings = t != s.takes.end() ? t->settings : TakeSettings{};
        c.settings.model_sample_rate = s.sample_rate;
        c.decision = TakeDecision{};
        std::string differs;
        const bool cycle = take_is_cycle(m, c, &differs);
        c.settings.loop = mode == TakeLoop::Auto ? cycle : mode == TakeLoop::On;
        // the root's travel from its first to its last key
        const int root = take_root(m, c);
        c.decision.root = root;
        AnimationChannel* travel = nullptr;
        for (AnimationChannel& ch : c.channels) if (ch.node == root && root >= 0 && ch.path == AnimationChannel::Path::Translation && ch.times.size() > 1) travel = &ch;
        if (travel != nullptr) {
            const std::size_t keys = travel->times.size(), stride = travel->interpolation == AnimationChannel::Interpolation::CubicSpline ? 3 : 1, at = stride == 3 ? 3 : 0;
            if (travel->values.size() >= keys * stride * 3) {
                const float* first = travel->values.data() + at;
                const float* last = travel->values.data() + (keys - 1) * stride * 3 + at;
                c.decision.travel = Vec3{last[0] - first[0], last[1] - first[1], last[2] - first[2]};
            }
        }
        const Vec3 d = c.decision.travel;
        const double dx = static_cast<double>(d.x), dy = static_cast<double>(d.y), dz = static_cast<double>(d.z), metres = std::sqrt(dx * dx + dy * dy + dz * dz);
        const std::string root_name = root >= 0 && static_cast<std::size_t>(root) < m.nodes.size() ? m.nodes[static_cast<std::size_t>(root)].name : std::string();
        char travelled[160];
        std::snprintf(travelled, sizeof travelled, "%s travels %.3f m", root_name.c_str(), metres);
        if (mode != TakeLoop::Auto) c.decision.reason = c.settings.loop ? "set to loop" : "set to play once";
        else if (cycle) c.decision.reason = metres > 1e-3 ? std::string("loops: its ends match except the root, ") + travelled : "loops: its ends match";
        else c.decision.reason = differs.empty() ? "plays once: one key per channel" : "plays once: its ends differ at " + differs;
        // a looping take with root travel plays in place unless it keeps the travel for root motion
        if (c.settings.loop && metres > 1e-3 && travel != nullptr) {
            if (c.settings.root_motion) c.decision.reason += "; the travel stays for root motion";
            else {
                const std::size_t keys = travel->times.size(), stride = travel->interpolation == AnimationChannel::Interpolation::CubicSpline ? 3 : 1, at = stride == 3 ? 3 : 0;
                const float t0 = travel->times.front(), span = travel->times.back() - t0;
                for (std::size_t k = 0; k < keys && span > 0; ++k) {
                    const float f = (travel->times[k] - t0) / span;
                    float* v = travel->values.data() + k * stride * 3 + at;
                    v[0] -= d.x * f; v[1] -= d.y * f; v[2] -= d.z * f;
                    if (stride == 3) for (std::size_t tg : {std::size_t{0}, std::size_t{6}}) { float* g = travel->values.data() + k * 9 + tg; g[0] -= d.x / span; g[1] -= d.y / span; g[2] -= d.z / span; }
                }
                c.decision.travel_removed = true;
                c.decision.reason += "; the travel is removed (in place)";
            }
        }
    }
    if (warnings != nullptr)
        for (const TakeImportSettings& t : s.takes)
            if (std::none_of(m.clips.begin(), m.clips.end(), [&](const ClipData& c) { return c.name == t.take; })) warnings->push_back("the import settings name a take " + t.take + " the file does not have");
}

std::size_t report_reversed_meshes(Model& m, std::string_view reader) {
    std::size_t named = 0;
    for (const MeshData& md : m.meshes) {
        Winding all;
        bool reversed = false;
        for (const MeshPrimitive& p : md.primitives) {
            if (p.material >= 0 && static_cast<std::size_t>(p.material) < m.materials.size() && m.materials[static_cast<std::size_t>(p.material)].double_sided) continue;
            const Winding own = winding_of(p);
            all.faces += own.faces;
            all.against += own.against;
            reversed = reversed || own.reversed();
        }
        if (!reversed) continue;
        ++named;
        const std::string what = "mesh " + md.name + ": " + std::to_string(all.against * 100 / all.faces) + " % of its triangles (" + std::to_string(all.against) + " of " + std::to_string(all.faces) +
                                 ") wind against their normals, so it shows its inside; set the model's import setting faces to match_normals, or turn the faces outwards in the modelling program "
                                 "(Blender: Mesh, Normals, Recalculate Outside) and export it again";
        m.issues.push_back(what);
        core::emit(core::Severity::Warning, "assets", std::string(reader) + ": " + what);
    }
    return named;
}

}  // namespace jage::assets
