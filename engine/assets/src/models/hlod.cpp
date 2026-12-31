#include "jage/assets/hlod.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <map>
#include <tuple>

#include "jage/core/file_format.hpp"
#include "jage/core/saturate.hpp"
#include "jage/core/profiler.hpp"

// No fused multiply-adds: every operation rounds on its own, so a bake gives the same bytes on every compiler and CPU.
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

Vec3 transform_point(const Mat4& m, const Vec3& p) noexcept {
    return {(m.m[0] * p.x + m.m[4] * p.y) + (m.m[8] * p.z + m.m[12]), (m.m[1] * p.x + m.m[5] * p.y) + (m.m[9] * p.z + m.m[13]), (m.m[2] * p.x + m.m[6] * p.y) + (m.m[10] * p.z + m.m[14])};
}
Vec3 sub3(const Vec3& a, const Vec3& b) noexcept { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
Vec3 cross(const Vec3& a, const Vec3& b) noexcept { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
double length3(const Vec3& v) noexcept { const double x = static_cast<double>(v.x), y = static_cast<double>(v.y), z = static_cast<double>(v.z); return std::sqrt(x * x + y * y + z * z); }

// The cofactor matrix of the upper 3x3 with the determinant's sign: normals map through it as through the inverse transpose
struct NormalMatrix { float c[9]; };
NormalMatrix normal_matrix(const Mat4& m) noexcept {
    const float a00 = m.m[0], a01 = m.m[4], a02 = m.m[8], a10 = m.m[1], a11 = m.m[5], a12 = m.m[9], a20 = m.m[2], a21 = m.m[6], a22 = m.m[10];
    NormalMatrix n{};
    n.c[0] = a11 * a22 - a12 * a21; n.c[1] = a12 * a20 - a10 * a22; n.c[2] = a10 * a21 - a11 * a20;
    n.c[3] = a02 * a21 - a01 * a22; n.c[4] = a00 * a22 - a02 * a20; n.c[5] = a01 * a20 - a00 * a21;
    n.c[6] = a01 * a12 - a02 * a11; n.c[7] = a02 * a10 - a00 * a12; n.c[8] = a00 * a11 - a01 * a10;
    const float det = a00 * n.c[0] + a01 * n.c[1] + a02 * n.c[2];
    if (det < 0.0f) for (float& v : n.c) v = -v;
    return n;
}
Vec3 apply(const NormalMatrix& n, const Vec3& v) noexcept { return {(n.c[0] * v.x + n.c[1] * v.y) + n.c[2] * v.z, (n.c[3] * v.x + n.c[4] * v.y) + n.c[5] * v.z, (n.c[6] * v.x + n.c[7] * v.y) + n.c[8] * v.z}; }

// per output vertex: the area-weighted sums of the samples that collapsed into it
// the cosine of the angle within which a vertex's triangles share one normal: 60 degrees
constexpr double kHlodCreaseCos = 0.5;
struct Accum { double w = 0, albedo[3] = {0, 0, 0}, normal[3] = {0, 0, 0}, metallic = 0, smoothness = 0, occlusion = 0, emission[3] = {0, 0, 0}, bare = 0, dry = 0; };
void add_scaled(Accum& a, const Accum& b, double s) noexcept {
    a.w += b.w * s;
    for (int k = 0; k < 3; ++k) { a.albedo[k] += b.albedo[k] * s; a.normal[k] += b.normal[k] * s; a.emission[k] += b.emission[k] * s; }
    a.metallic += b.metallic * s; a.smoothness += b.smoothness * s; a.occlusion += b.occlusion * s; a.bare += b.bare * s; a.dry += b.dry * s;
}

void put(std::vector<std::uint8_t>& o, const void* p, std::size_t n) { const auto* b = static_cast<const std::uint8_t*>(p); o.insert(o.end(), b, b + n); }
void put_u32(std::vector<std::uint8_t>& o, std::uint32_t v) { put(o, &v, 4); }
void put_i32(std::vector<std::uint8_t>& o, std::int32_t v) { put(o, &v, 4); }
void put_f32(std::vector<std::uint8_t>& o, float v) { put(o, &v, 4); }
template <typename T> T get(std::span<const std::uint8_t> b, std::size_t p) noexcept { T v; std::memcpy(&v, b.data() + p, sizeof(T)); return v; }
constexpr std::size_t kHeaderBytes = 8 + 4 + 4 + 4 + 4 + 4 + 32 + 4 + 8 + 4 + 4 + 24 + 4 + 4 + 4 + 4;
bool finite3(const float* v) noexcept { return std::isfinite(v[0]) && std::isfinite(v[1]) && std::isfinite(v[2]); }

}  // namespace

bool valid_hlod_settings(const HlodSettings& s, std::string& error) {
    if (!(s.cell_size >= 1.0f && s.cell_size <= 65536.0f)) { error = "hlod: the cell size must be from 1 to 65536 m"; return false; }
    if (s.triangle_budget < 12 || s.triangle_budget > (1u << 22)) { error = "hlod: the triangle budget must be from 12 to 4194304"; return false; }
    if (s.samples_per_triangle < 1 || s.samples_per_triangle > 256) { error = "hlod: samples per triangle must be from 1 to 256"; return false; }
    return true;
}

void prepare_hlod_source(const ImpostorPart& part, const HlodSettings& settings, HlodSource& out) {
    out.part = &part;
    out.takes_snow = part.surface.takes_snow;
    out.takes_rain = part.surface.takes_rain;
    out.samples.clear();
    const MeshPrimitive& m = part.mesh;
    double area = 0;
    std::size_t tris = 0;
    for (std::size_t t = 0; t + 2 < m.indices.size(); t += 3) {
        if (m.indices[t] >= m.positions.size() || m.indices[t + 1] >= m.positions.size() || m.indices[t + 2] >= m.positions.size()) continue;
        area += 0.5 * length3(cross(sub3(m.positions[m.indices[t + 1]], m.positions[m.indices[t]]), sub3(m.positions[m.indices[t + 2]], m.positions[m.indices[t]])));
        ++tris;
    }
    if (!(area > 0.0)) return;
    // a spacing that gives the source about samples_per_triangle samples a triangle, within 512 and 32768 samples
    const double target = std::clamp(static_cast<double>(tris) * settings.samples_per_triangle, 512.0, 32768.0);
    sample_surface(part, static_cast<float>(std::sqrt(2.0 * area / target)), out.samples);
}

void hlod_cell_of(double x, double z, float cell_size, std::int32_t& cell_x, std::int32_t& cell_z) noexcept {
    const double s = cell_size > 0.0f ? static_cast<double>(cell_size) : 1.0;
    const double fx = std::floor(x / s), fz = std::floor(z / s);
    cell_x = static_cast<std::int32_t>(std::clamp(std::isfinite(fx) ? fx : 0.0, -2147483648.0, 2147483647.0));
    cell_z = static_cast<std::int32_t>(std::clamp(std::isfinite(fz) ? fz : 0.0, -2147483648.0, 2147483647.0));
}

std::string hlod_cell_file(std::int32_t cell_x, std::int32_t cell_z) {
    char name[48];
    std::snprintf(name, sizeof name, "c%d_%d.jagehlod", static_cast<int>(cell_x), static_cast<int>(cell_z));
    return name;
}

bool bake_hlod_cell(std::span<const HlodSource> sources, std::span<const HlodInstance> instances, std::int32_t cell_x, std::int32_t cell_z, const HlodSettings& settings, const core::Sha256& digest, HlodProxy& out, std::string& error) {
    JAGE_PROFILE_ZONE("hlod-bake-cell", "assets");
    out = HlodProxy{};
    out.cell_x = cell_x; out.cell_z = cell_z;
    out.cell_size = settings.cell_size;
    out.triangle_budget = settings.triangle_budget;
    out.digest = digest;
    out.members = static_cast<std::uint32_t>(instances.size());
    bool any_geometry = false, any_receive = false;
    for (const HlodInstance& in : instances) {
        if (in.source >= sources.size() || sources[in.source].part == nullptr) { error = "hlod: an instance names no source"; return false; }
        out.layers |= in.layers;
        out.casts = out.casts || in.casts;
        if (in.geometry) { any_geometry = true; if (in.receive_shadows) any_receive = true; }
    }
    out.receive_shadows = !any_geometry || any_receive;
    // merge in world space, welded by position so that no vertex is an attribute seam the simplifier would lock
    MeshPrimitive merged;
    merged.name = "hlod";
    std::map<std::array<float, 3>, std::uint32_t> weld;
    std::vector<std::vector<std::uint32_t>> local_to_merged(instances.size());
    for (std::size_t i = 0; i < instances.size(); ++i) {
        const HlodInstance& in = instances[i];
        if (!in.geometry) continue;
        const MeshPrimitive& m = sources[in.source].part->mesh;
        std::vector<std::uint32_t>& map = local_to_merged[i];
        map.resize(m.positions.size());
        for (std::size_t v = 0; v < m.positions.size(); ++v) {
            const Vec3 p = transform_point(in.world, m.positions[v]);
            const auto [it, fresh] = weld.try_emplace(std::array<float, 3>{p.x, p.y, p.z}, static_cast<std::uint32_t>(merged.positions.size()));
            if (fresh) merged.positions.push_back(p);
            map[v] = it->second;
        }
        const float* wm = in.world.m;
        const float wdet = wm[0] * (wm[5] * wm[10] - wm[6] * wm[9]) - wm[4] * (wm[1] * wm[10] - wm[2] * wm[9]) + wm[8] * (wm[1] * wm[6] - wm[2] * wm[5]);
        const bool flip_winding = wdet < 0.0f;
        for (std::size_t t = 0; t + 2 < m.indices.size(); t += 3) {
            if (m.indices[t] >= map.size() || m.indices[t + 1] >= map.size() || m.indices[t + 2] >= map.size()) continue;
            const std::uint32_t a = map[m.indices[t]], b = map[m.indices[t + 1]], c = map[m.indices[t + 2]];
            ++out.source_triangles;
            if (a == b || b == c || a == c) continue;
            if (flip_winding) { merged.indices.push_back(a); merged.indices.push_back(c); merged.indices.push_back(b); }
            else { merged.indices.push_back(a); merged.indices.push_back(b); merged.indices.push_back(c); }
        }
    }
    if (!merged.positions.empty()) {
        merged.bounds_min = merged.bounds_max = merged.positions[0];
        for (const Vec3& p : merged.positions) {
            merged.bounds_min = {std::min(merged.bounds_min.x, p.x), std::min(merged.bounds_min.y, p.y), std::min(merged.bounds_min.z, p.z)};
            merged.bounds_max = {std::max(merged.bounds_max.x, p.x), std::max(merged.bounds_max.y, p.y), std::max(merged.bounds_max.z, p.z)};
        }
    }
    std::vector<std::uint32_t> kept;
    float moved = 0;
    const MeshPrimitive simple = simplify(merged, settings.triangle_budget, 1.0f, moved, &kept);
    out.max_error = moved;
    // the material: each sample to the output vertex its nearest corner collapsed into, weighted by its world area, and there to
    // the cluster of samples whose normal is within kHlodCreaseCos of its own, so that a box keeps its edges
    const std::size_t no = simple.positions.size();
    std::vector<std::vector<Accum>> clusters(no);
    for (std::size_t i = 0; i < instances.size(); ++i) {
        const HlodInstance& in = instances[i];
        if (!in.geometry) continue;
        const HlodSource& src = sources[in.source];
        const MeshPrimitive& m = src.part->mesh;
        const NormalMatrix nm = normal_matrix(in.world);
        std::uint32_t last_triangle = 0xFFFFFFFFu;
        double ratio = 0;
        for (const SurfaceSample& s : src.samples) {
            if (static_cast<std::size_t>(s.triangle) + 2 >= m.indices.size()) continue;
            const std::uint32_t i0 = m.indices[s.triangle], i1 = m.indices[s.triangle + 1], i2 = m.indices[s.triangle + 2];
            if (i0 >= m.positions.size() || i1 >= m.positions.size() || i2 >= m.positions.size()) continue;
            if (s.triangle != last_triangle) {
                last_triangle = s.triangle;
                const double local = length3(cross(sub3(m.positions[i1], m.positions[i0]), sub3(m.positions[i2], m.positions[i0])));
                const Vec3 w0 = transform_point(in.world, m.positions[i0]), w1 = transform_point(in.world, m.positions[i1]), w2 = transform_point(in.world, m.positions[i2]);
                ratio = local > 0.0 ? length3(cross(sub3(w1, w0), sub3(w2, w0))) / local : 0.0;
            }
            // the corners from the nearest: a corner the simplification left without a triangle passes its samples on
            const std::uint32_t corners[3] = {i0, i1, i2};
            int order[3] = {0, 1, 2};
            std::stable_sort(order, order + 3, [&](int x, int y) { return s.barycentric[x] > s.barycentric[y]; });
            std::uint32_t o = 0xFFFFFFFFu;
            for (int k = 0; k < 3 && o == 0xFFFFFFFFu; ++k) o = kept[local_to_merged[i][corners[order[k]]]];
            if (o >= no) continue;
            const double w = static_cast<double>(s.area) * ratio;
            if (!(w > 0.0)) continue;
            const Vec3 n = apply(nm, s.normal);
            const double nl = length3(n);
            std::vector<Accum>& cs = clusters[o];
            std::size_t c = 0;
            for (; c < cs.size(); ++c) {
                const double cl = std::sqrt(cs[c].normal[0] * cs[c].normal[0] + cs[c].normal[1] * cs[c].normal[1] + cs[c].normal[2] * cs[c].normal[2]);
                if (!(nl > 0.0) || !(cl > 0.0) || (cs[c].normal[0] * static_cast<double>(n.x) + cs[c].normal[1] * static_cast<double>(n.y) + cs[c].normal[2] * static_cast<double>(n.z)) / (cl * nl) >= kHlodCreaseCos) break;
            }
            if (c == cs.size()) cs.emplace_back();
            Accum& a = cs[c];
            a.w += w;
            for (int k = 0; k < 3; ++k) { a.albedo[k] += w * static_cast<double>(s.albedo[k]); a.emission[k] += w * static_cast<double>(s.emission[k]); }
            if (nl > 0.0) { a.normal[0] += w * static_cast<double>(n.x) / nl; a.normal[1] += w * static_cast<double>(n.y) / nl; a.normal[2] += w * static_cast<double>(n.z) / nl; }
            a.metallic += w * static_cast<double>(s.metallic); a.smoothness += w * static_cast<double>(s.smoothness); a.occlusion += w * static_cast<double>(s.occlusion);
            if (!src.takes_snow) a.bare += w;
            if (!src.takes_rain) a.dry += w;
        }
    }
    // a vertex per cluster; each triangle corner takes its vertex's cluster nearest the triangle's normal
    std::vector<std::uint32_t> first(no + 1, 0), split_source;
    std::vector<Accum> acc;
    for (std::uint32_t v = 0; v < no; ++v) {
        first[v] = static_cast<std::uint32_t>(acc.size());
        if (clusters[v].empty()) acc.emplace_back();
        for (const Accum& c : clusters[v]) acc.push_back(c);
        while (split_source.size() < acc.size()) split_source.push_back(v);
    }
    first[no] = static_cast<std::uint32_t>(acc.size());
    const std::size_t nv = acc.size();
    std::vector<std::uint32_t> corner_vertex(simple.indices.size());
    std::vector<Vec3> geometric(nv, Vec3{0, 0, 0});
    for (std::size_t t = 0; t + 2 < simple.indices.size(); t += 3) {
        const Vec3 f = cross(sub3(simple.positions[simple.indices[t + 1]], simple.positions[simple.indices[t]]), sub3(simple.positions[simple.indices[t + 2]], simple.positions[simple.indices[t]]));
        for (std::size_t k = 0; k < 3; ++k) {
            const std::uint32_t v = simple.indices[t + k];
            std::uint32_t best = first[v];
            double best_dot = -1e300;
            for (std::uint32_t g = first[v]; g < first[v + 1]; ++g) {
                const double d = acc[g].normal[0] * static_cast<double>(f.x) + acc[g].normal[1] * static_cast<double>(f.y) + acc[g].normal[2] * static_cast<double>(f.z);
                const double gl = std::sqrt(acc[g].normal[0] * acc[g].normal[0] + acc[g].normal[1] * acc[g].normal[1] + acc[g].normal[2] * acc[g].normal[2]);
                const double score = gl > 0.0 ? d / gl : -1e299;
                if (score > best_dot) { best_dot = score; best = g; }
            }
            corner_vertex[t + k] = best;
            geometric[best] = Vec3{geometric[best].x + f.x, geometric[best].y + f.y, geometric[best].z + f.z};
        }
    }
    // a vertex no sample reached takes the mean of its neighbours that have one, ring by ring
    std::vector<std::vector<std::uint32_t>> neighbours(nv);
    for (std::size_t t = 0; t + 2 < corner_vertex.size(); t += 3)
        for (int k = 0; k < 3; ++k) { const std::uint32_t a = corner_vertex[t + static_cast<std::size_t>(k)], b = corner_vertex[t + static_cast<std::size_t>((k + 1) % 3)]; neighbours[a].push_back(b); neighbours[b].push_back(a); }
    for (int ring = 0; ring < 16; ++ring) {
        std::vector<std::uint32_t> empty;
        for (std::uint32_t v = 0; v < nv; ++v) if (!(acc[v].w > 0.0)) empty.push_back(v);
        if (empty.empty()) break;
        std::vector<Accum> filled(empty.size());
        for (std::size_t e = 0; e < empty.size(); ++e) {
            std::size_t count = 0;
            for (const std::uint32_t n : neighbours[empty[e]]) if (acc[n].w > 0.0) ++count;
            for (const std::uint32_t n : neighbours[empty[e]]) if (acc[n].w > 0.0) add_scaled(filled[e], acc[n], 1.0 / (acc[n].w * static_cast<double>(count)));
        }
        for (std::size_t e = 0; e < empty.size(); ++e) acc[empty[e]] = filled[e];
    }
    // the vertices; where the samples' normals cancel, the summed normals of the vertex's triangles
    out.vertices.resize(nv);
    for (std::size_t v = 0; v < nv; ++v) {
        HlodVertex& hv = out.vertices[v];
        const Vec3& p = simple.positions[split_source[v]];
        hv.position[0] = p.x; hv.position[1] = p.y; hv.position[2] = p.z;
        const Accum& a = acc[v];
        const double inv = a.w > 0.0 ? 1.0 / a.w : 0.0;
        double n[3] = {a.normal[0] * inv, a.normal[1] * inv, a.normal[2] * inv};
        double nl = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
        if (!(nl > 1e-3)) { n[0] = static_cast<double>(geometric[v].x); n[1] = static_cast<double>(geometric[v].y); n[2] = static_cast<double>(geometric[v].z); nl = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]); }
        if (nl > 0.0) for (int k = 0; k < 3; ++k) hv.normal[k] = static_cast<float>(n[k] / nl);
        if (a.w > 0.0) {
            for (int k = 0; k < 3; ++k) { hv.base_color[k] = linear_to_srgb8(static_cast<float>(std::clamp(a.albedo[k] * inv, 0.0, 1.0))); hv.emission[k] = static_cast<float>(std::max(0.0, a.emission[k] * inv)); }
            hv.metallic = static_cast<float>(std::clamp(a.metallic * inv, 0.0, 1.0));
            hv.smoothness = static_cast<float>(std::clamp(a.smoothness * inv, 0.0, 1.0));
            hv.occlusion = static_cast<float>(std::clamp(a.occlusion * inv, 0.0, 1.0));
            const auto takes = [&](double refused) { return core::saturate_cast<std::uint32_t>(15.0 - std::floor(std::clamp(refused * inv, 0.0, 1.0) * 15.0 + 0.5)); };
            hv.base_color[3] = static_cast<std::uint8_t>(takes(a.bare) << 4u | takes(a.dry));
        }
    }
    out.indices = corner_vertex;
    if (nv != 0) {
        for (int k = 0; k < 3; ++k) { out.bounds_min[k] = out.vertices[0].position[k]; out.bounds_max[k] = out.vertices[0].position[k]; }
        for (const HlodVertex& hv : out.vertices) for (int k = 0; k < 3; ++k) { out.bounds_min[k] = std::min(out.bounds_min[k], hv.position[k]); out.bounds_max[k] = std::max(out.bounds_max[k], hv.position[k]); }
    }
    return true;
}

std::vector<std::uint8_t> serialize_hlod(const HlodProxy& p) {
    std::vector<std::uint8_t> out(reinterpret_cast<const std::uint8_t*>("JAGEHLD1"), reinterpret_cast<const std::uint8_t*>("JAGEHLD1") + 8);
    out.reserve(kHeaderBytes + p.vertices.size() * kHlodVertexBytes + p.indices.size() * 4 + p.member_ids.size() * 8);
    put_u32(out, kHlodBakeVersion);
    put_i32(out, p.cell_x); put_i32(out, p.cell_z);
    put_f32(out, p.cell_size);
    put_u32(out, p.triangle_budget);
    put(out, p.digest.bytes.data(), 32);
    put_u32(out, p.members);
    put(out, &p.source_triangles, 8);
    put_u32(out, p.layers);
    put_u32(out, (p.casts ? 1u : 0u) | (p.receive_shadows ? 0u : 2u));
    for (int k = 0; k < 3; ++k) put_f32(out, p.bounds_min[k]);
    for (int k = 0; k < 3; ++k) put_f32(out, p.bounds_max[k]);
    put_f32(out, p.max_error);
    put_u32(out, static_cast<std::uint32_t>(p.vertices.size()));
    put_u32(out, static_cast<std::uint32_t>(p.indices.size()));
    put_u32(out, static_cast<std::uint32_t>(p.member_ids.size()));
    for (const HlodVertex& v : p.vertices) {
        for (int k = 0; k < 3; ++k) put_f32(out, v.position[k]);
        for (int k = 0; k < 3; ++k) put_f32(out, v.normal[k]);
        put(out, v.base_color, 4);
        put_f32(out, v.metallic); put_f32(out, v.smoothness); put_f32(out, v.occlusion);
        for (int k = 0; k < 3; ++k) put_f32(out, v.emission[k]);
    }
    for (const std::uint32_t i : p.indices) put_u32(out, i);
    for (const std::uint64_t id : p.member_ids) put(out, &id, 8);
    return out;
}

bool hlod_digest(std::span<const std::uint8_t> b, core::Sha256& out) {
    if (b.size() < kHeaderBytes || std::memcmp(b.data(), "JAGEHLD1", 8) != 0 || get<std::uint32_t>(b, 8) != kHlodBakeVersion) return false;
    std::memcpy(out.bytes.data(), b.data() + 28, 32);
    return true;
}

bool deserialize_hlod(std::span<const std::uint8_t> b, HlodProxy& out, std::string& error) {
    out = HlodProxy{};
    if (b.size() < kHeaderBytes || std::memcmp(b.data(), "JAGEHLD1", 8) != 0) { error = "not a far-field proxy (JAGEHLD1)"; return false; }
    if (get<std::uint32_t>(b, 8) != kHlodBakeVersion) { error = "far-field proxy of another bake version: bake the scene again"; return false; }
    std::size_t p = 12;
    out.cell_x = get<std::int32_t>(b, p); p += 4;
    out.cell_z = get<std::int32_t>(b, p); p += 4;
    out.cell_size = get<float>(b, p); p += 4;
    out.triangle_budget = get<std::uint32_t>(b, p); p += 4;
    std::memcpy(out.digest.bytes.data(), b.data() + p, 32); p += 32;
    out.members = get<std::uint32_t>(b, p); p += 4;
    out.source_triangles = get<std::uint64_t>(b, p); p += 8;
    out.layers = get<std::uint32_t>(b, p); p += 4;
    const std::uint32_t flags = get<std::uint32_t>(b, p); p += 4;
    for (int k = 0; k < 3; ++k) { out.bounds_min[k] = get<float>(b, p); p += 4; }
    for (int k = 0; k < 3; ++k) { out.bounds_max[k] = get<float>(b, p); p += 4; }
    out.max_error = get<float>(b, p); p += 4;
    const std::uint32_t vertex_count = get<std::uint32_t>(b, p); p += 4;
    const std::uint32_t index_count = get<std::uint32_t>(b, p); p += 4;
    const std::uint32_t id_count = get<std::uint32_t>(b, p); p += 4;
    if (flags > 3u || !(out.cell_size >= 1.0f && out.cell_size <= 65536.0f) || !finite3(out.bounds_min) || !finite3(out.bounds_max) || !std::isfinite(out.max_error)) { error = "far-field proxy header out of range"; return false; }
    out.casts = (flags & 1u) != 0u;
    out.receive_shadows = (flags & 2u) == 0u;
    // the counts must fill the rest of the file exactly
    const std::size_t rest = b.size() - p;
    const std::size_t vertex_bytes = static_cast<std::size_t>(vertex_count) * kHlodVertexBytes, index_bytes = static_cast<std::size_t>(index_count) * 4, id_bytes = static_cast<std::size_t>(id_count) * 8;
    if (vertex_count > rest / kHlodVertexBytes || index_count > (rest - vertex_bytes) / 4 || id_count > (rest - vertex_bytes - index_bytes) / 8 || vertex_bytes + index_bytes + id_bytes != rest) { error = "far-field proxy: the vertex, index and member counts do not match the file"; return false; }
    if (id_count > out.members) { error = "far-field proxy: more member ids than members"; return false; }
    if (index_count % 3 != 0) { error = "far-field proxy: the index count is no whole triangle list"; return false; }
    out.vertices.resize(vertex_count);
    for (HlodVertex& v : out.vertices) {
        for (int k = 0; k < 3; ++k) { v.position[k] = get<float>(b, p); p += 4; }
        for (int k = 0; k < 3; ++k) { v.normal[k] = get<float>(b, p); p += 4; }
        std::memcpy(v.base_color, b.data() + p, 4); p += 4;
        v.metallic = get<float>(b, p); p += 4; v.smoothness = get<float>(b, p); p += 4; v.occlusion = get<float>(b, p); p += 4;
        for (int k = 0; k < 3; ++k) { v.emission[k] = get<float>(b, p); p += 4; }
        if (!finite3(v.position) || !finite3(v.normal) || !finite3(v.emission) || !std::isfinite(v.metallic) || !std::isfinite(v.smoothness) || !std::isfinite(v.occlusion)) { error = "far-field proxy: a vertex is not finite"; return false; }
    }
    out.indices.resize(index_count);
    for (std::uint32_t& i : out.indices) {
        i = get<std::uint32_t>(b, p);
        p += 4;
    }
    if (!hlod_triangles_valid(out.indices, out.vertices.size())) { error = "far-field proxy: an index past the vertices"; return false; }
    out.member_ids.resize(id_count);
    for (std::uint64_t& id : out.member_ids) {
        id = get<std::uint64_t>(b, p);
        p += 8;
    }
    for (std::size_t i = 0; i < out.member_ids.size(); ++i)
        if (out.member_ids[i] == 0 || (i > 0 && out.member_ids[i] <= out.member_ids[i - 1])) { error = "far-field proxy: member ids are not ascending stable ids"; return false; }
    return true;
}

bool hlod_triangles_valid(std::span<const std::uint32_t> indices, std::size_t vertices) noexcept {
    if (indices.size() % 3 != 0) return false;
    return std::all_of(indices.begin(), indices.end(), [vertices](std::uint32_t i) { return i < vertices; });
}

core::json::Value hlod_index_json(const HlodIndex& index) {
    using core::json::Value;
    core::json::Object o;
    o.emplace_back("format", Value("jage-hlod-index"));
    o.emplace_back("version", Value(static_cast<std::int64_t>(kHlodIndexVersion)));
    o.emplace_back("bake_version", Value(static_cast<std::int64_t>(kHlodBakeVersion)));
    o.emplace_back("cell_size", Value(static_cast<double>(index.settings.cell_size)));
    o.emplace_back("triangle_budget", Value(static_cast<std::int64_t>(index.settings.triangle_budget)));
    o.emplace_back("samples_per_triangle", Value(static_cast<std::int64_t>(index.settings.samples_per_triangle)));
    if (index.has_frame) {
        core::json::Array frame;
        for (const double v : index.frame_ecef) frame.emplace_back(v);
        o.emplace_back("frame_ecef", Value(std::move(frame)));
    }
    if (index.has_chunk) o.emplace_back("chunk", Value(index.chunk.hex()));
    if (index.has_sources) {
        core::json::Array sources;
        for (const std::string& src : index.sources) sources.emplace_back(src);
        o.emplace_back("sources", Value(std::move(sources)));
    }
    core::json::Array cells;
    for (const HlodIndexCell& c : index.cells) {
        core::json::Object e;
        e.emplace_back("x", Value(static_cast<std::int64_t>(c.x)));
        e.emplace_back("z", Value(static_cast<std::int64_t>(c.z)));
        e.emplace_back("file", Value(c.file));
        e.emplace_back("digest", Value(c.digest.hex()));
        e.emplace_back("members", Value(static_cast<std::int64_t>(c.members)));
        e.emplace_back("triangles", Value(static_cast<std::int64_t>(c.triangles)));
        core::json::Array lo, hi;
        for (int k = 0; k < 3; ++k) { lo.emplace_back(static_cast<double>(c.bounds_min[k])); hi.emplace_back(static_cast<double>(c.bounds_max[k])); }
        e.emplace_back("bounds_min", Value(std::move(lo)));
        e.emplace_back("bounds_max", Value(std::move(hi)));
        cells.emplace_back(std::move(e));
    }
    o.emplace_back("cells", Value(std::move(cells)));
    return Value(std::move(o));
}

bool parse_hlod_index(const core::json::Value& v, HlodIndex& out, std::string& error) {
    using core::json::Type;
    out = HlodIndex{};
    auto number = [&](const core::json::Value& o, const char* key, double lo, double hi, double& r) {
        const core::json::Value* f = o.find(key);
        if (f == nullptr || !f->is_number() || !(f->as_double() >= lo && f->as_double() <= hi)) { error = std::string("hlod index: ") + key + " missing or out of range"; return false; }
        r = f->as_double();
        return true;
    };
    const core::json::Value* format = v.type() == Type::Object ? v.find("format") : nullptr;
    if (format == nullptr || format->type() != Type::String || format->as_string() != "jage-hlod-index") { error = "hlod index: not a jage-hlod-index"; return false; }
    if (std::string newer; core::newer_format(v, "jage-hlod-index", newer)) { error = "hlod index: " + newer; return false; }
    double version = 0, bake = 0, size = 0, budget = 0, samples = 0;
    if (!number(v, "version", 0, 1e9, version) || !number(v, "bake_version", 0, 1e9, bake) || !number(v, "cell_size", 1, 65536, size) || !number(v, "triangle_budget", 12, 4194304, budget) || !number(v, "samples_per_triangle", 1, 256, samples)) return false;
    if (version != kHlodIndexVersion || bake != kHlodBakeVersion) { error = "hlod index of another version: bake the scene again"; return false; }
    out.settings.cell_size = static_cast<float>(size);
    out.settings.triangle_budget = static_cast<std::uint32_t>(budget);
    out.settings.samples_per_triangle = static_cast<std::uint32_t>(samples);
    if (const core::json::Value* frame = v.find("frame_ecef")) {
        if (frame->type() != Type::Array || frame->as_array().size() != 3) { error = "hlod index: frame_ecef is no triple"; return false; }
        for (std::size_t k = 0; k < 3; ++k) {
            const core::json::Value& e = frame->as_array()[k];
            if (!e.is_number() || !std::isfinite(e.as_double())) { error = "hlod index: frame_ecef is not finite"; return false; }
            out.frame_ecef[k] = e.as_double();
        }
        out.has_frame = true;
    }
    if (const core::json::Value* chunk = v.find("chunk")) {
        if (chunk->type() != Type::String || chunk->as_string().size() != 64) { error = "hlod index: the chunk digest is not 64 hex digits"; return false; }
        for (std::size_t k = 0; k < 32; ++k) {
            unsigned byte = 0;
            if (std::sscanf(chunk->as_string().c_str() + k * 2, "%2x", &byte) != 1) { error = "hlod index: the chunk digest is not hex"; return false; }
            out.chunk.bytes[k] = static_cast<std::uint8_t>(byte);
        }
        out.has_chunk = true;
    }
    if (const core::json::Value* sources = v.find("sources")) {
        if (sources->type() != Type::Array) { error = "hlod index: sources is no array"; return false; }
        for (const core::json::Value& src : sources->as_array()) {
            if (src.type() != Type::String || src.as_string().empty()) { error = "hlod index: a source is no path"; return false; }
            out.sources.push_back(src.as_string());
        }
        out.has_sources = true;
    }
    const core::json::Value* cells = v.find("cells");
    if (cells == nullptr || cells->type() != Type::Array) { error = "hlod index: cells missing"; return false; }
    for (const core::json::Value& c : cells->as_array()) {
        HlodIndexCell cell;
        double x = 0, z = 0, members = 0, triangles = 0;
        if (c.type() != Type::Object || !number(c, "x", -2147483648.0, 2147483647.0, x) || !number(c, "z", -2147483648.0, 2147483647.0, z) || !number(c, "members", 0, 4294967295.0, members) || !number(c, "triangles", 0, 4294967295.0, triangles)) { if (error.empty()) error = "hlod index: a cell is no object"; return false; }
        cell.x = static_cast<std::int32_t>(x); cell.z = static_cast<std::int32_t>(z);
        cell.members = static_cast<std::uint32_t>(members); cell.triangles = static_cast<std::uint32_t>(triangles);
        const core::json::Value* file = c.find("file");
        const core::json::Value* digest = c.find("digest");
        if (file == nullptr || file->type() != Type::String || file->as_string() != hlod_cell_file(cell.x, cell.z)) { error = "hlod index: a cell's file is not its address"; return false; }
        cell.file = file->as_string();
        if (digest == nullptr || digest->type() != Type::String || digest->as_string().size() != 64) { error = "hlod index: a cell's digest is not 64 hex digits"; return false; }
        for (std::size_t k = 0; k < 32; ++k) {
            unsigned byte = 0;
            if (std::sscanf(digest->as_string().c_str() + k * 2, "%2x", &byte) != 1) { error = "hlod index: a cell's digest is not hex"; return false; }
            cell.digest.bytes[k] = static_cast<std::uint8_t>(byte);
        }
        for (const char* key : {"bounds_min", "bounds_max"}) {
            const core::json::Value* a = c.find(key);
            if (a == nullptr || a->type() != Type::Array || a->as_array().size() != 3) { error = std::string("hlod index: a cell's ") + key + " is no triple"; return false; }
            for (int k = 0; k < 3; ++k) {
                const core::json::Value& e = a->as_array()[static_cast<std::size_t>(k)];
                if (!e.is_number() || !std::isfinite(e.as_double())) { error = std::string("hlod index: a cell's ") + key + " is not finite"; return false; }
                (std::string_view(key) == "bounds_min" ? cell.bounds_min : cell.bounds_max)[k] = static_cast<float>(e.as_double());
            }
        }
        if (!out.cells.empty() && !(std::tie(out.cells.back().x, out.cells.back().z) < std::tie(cell.x, cell.z))) { error = "hlod index: the cells are not ordered by x then z, or repeat"; return false; }
        out.cells.push_back(std::move(cell));
    }
    return true;
}

}  // namespace jage::assets
