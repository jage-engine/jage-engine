// source: own, manual 15 "Cluster list buffers"
#include "cluster_lists.hpp"

#include <algorithm>
#include <bit>
#include <cmath>

#include "jage/core/detmath.hpp"
#include "jage/renderer/renderer.hpp"

namespace jage::renderer {
namespace {

constexpr std::uint32_t kMaxLights = 64;  // common.slang kMaxLightsPerCluster
constexpr float kFoldCosine = 0.5f;

struct F3 { float x = 0, y = 0, z = 0; };
F3 add(F3 a, F3 b) noexcept { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
F3 sub(F3 a, F3 b) noexcept { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
F3 scale(F3 a, float s) noexcept { return {a.x * s, a.y * s, a.z * s}; }
F3 fmin3(F3 a, F3 b) noexcept { return {std::min(a.x, b.x), std::min(a.y, b.y), std::min(a.z, b.z)}; }
F3 fmax3(F3 a, F3 b) noexcept { return {std::max(a.x, b.x), std::max(a.y, b.y), std::max(a.z, b.z)}; }
float dot(F3 a, F3 b) noexcept { return a.x * b.x + a.y * b.y + a.z * b.z; }
float saturate(float v) noexcept { return std::min(std::max(v, 0.0f), 1.0f); }

// Slang's column-major float4x4: m[i] is row i, element (r, c) at c * 4 + r
float at(const float* m, int r, int c) noexcept { return m[c * 4 + r]; }
F3 transform(const float* m, F3 p) noexcept {
    F3 o;
    o.x = at(m, 0, 0) * p.x + at(m, 0, 1) * p.y + at(m, 0, 2) * p.z + at(m, 0, 3) * 1.0f;
    o.y = at(m, 1, 0) * p.x + at(m, 1, 1) * p.y + at(m, 1, 2) * p.z + at(m, 1, 3) * 1.0f;
    o.z = at(m, 2, 0) * p.x + at(m, 2, 1) * p.y + at(m, 2, 2) * p.z + at(m, 2, 3) * 1.0f;
    return o;
}

struct Light {
    F3 position; float range;
    F3 direction; float type;
    F3 color; float intensity;
    float spot[4];
    std::uint32_t mask;
};
Light light_at(const ClusterInputs& in, std::uint32_t i) noexcept {
    const float* r = in.lights.data() + static_cast<std::size_t>(i) * 16;
    Light l{};
    l.position = {r[0], r[1], r[2]}; l.range = r[3];
    l.direction = {r[4], r[5], r[6]}; l.type = r[7];
    l.color = {r[8], r[9], r[10]}; l.intensity = r[11];
    for (int k = 0; k < 4; ++k) l.spot[k] = r[12 + k];
    l.mask = std::bit_cast<std::uint32_t>(r[14]);
    return l;
}

F3 unproject(const ClusterInputs& in, float px, float py, float view_depth) noexcept {
    const float nx = px / in.viewport[0] * 2.0f - 1.0f, ny = 1.0f - py / in.viewport[1] * 2.0f;
    const float* p = in.projection;
    if (at(p, 3, 3) > 0.5f) return {nx / at(p, 0, 0), ny / at(p, 1, 1), -view_depth};
    const float tan_half = 1.0f / at(p, 1, 1);
    const float aspect = at(p, 1, 1) / at(p, 0, 0);
    return {nx * tan_half * aspect * view_depth, ny * tan_half * view_depth, -view_depth};
}

float lamp_distance2(const ClusterInputs& in, F3 position) noexcept {
    const F3 d = sub(position, {in.position[0], in.position[1], in.position[2]});
    return std::max(dot(d, d), 1e-6f);
}

float lamp_reach(float d2, float range) noexcept {
    return saturate(5.0f * (1.0f - d2 / std::max(range * range, 1e-6f)));
}

float lamp_score(const ClusterInputs& in, const Light& light, F3 lo, F3 hi) noexcept {
    if (light.type < 0.5f) return 0.0f;
    const F3 vp = transform(in.view, light.position);
    const F3 delta = sub(vp, fmin3(fmax3(vp, lo), hi));
    return lamp_reach(dot(delta, delta), light.range) / lamp_distance2(in, light.position);
}

bool light_before(const ClusterInputs& in, std::uint32_t a, std::uint32_t b, float score_a, float score_b) noexcept {
    const Light la = light_at(in, a), lb = light_at(in, b);
    const bool da = la.type < 0.5f, db = lb.type < 0.5f;
    if (da != db) return da;
    if (score_a != score_b) return score_a > score_b;
    if (!da) {
        const F3 cam{in.position[0], in.position[1], in.position[2]};
        const F3 ca = sub(la.position, cam), cb = sub(lb.position, cam);
        const float xa = dot(ca, ca), xb = dot(cb, cb);
        if (xa != xb) return xa < xb;
    }
    if (la.intensity != lb.intensity) return la.intensity > lb.intensity;
    const float va[13] = {la.position.x, la.position.y, la.position.z, la.range, la.direction.x, la.direction.y, la.direction.z, la.type, la.color.x, la.color.y, la.color.z, la.spot[0], la.spot[1]};
    const float vb[13] = {lb.position.x, lb.position.y, lb.position.z, lb.range, lb.direction.x, lb.direction.y, lb.direction.z, lb.type, lb.color.x, lb.color.y, lb.color.z, lb.spot[0], lb.spot[1]};
    for (int k = 0; k < 13; ++k) if (va[k] != vb[k]) return va[k] < vb[k];
    if (la.mask != lb.mask) return la.mask < lb.mask;
    return a < b;
}

F3 fold_irradiance(const ClusterInputs& in, const Light& light, F3 lo, F3 hi) noexcept {
    const F3 color = scale(scale(light.color, light.intensity), kFoldCosine);
    if (light.type < 0.5f) return color;
    const float* m = in.view;
    const F3 v = sub(scale(add(lo, hi), 0.5f), F3{at(m, 0, 3), at(m, 1, 3), at(m, 2, 3)});
    const F3 row0{at(m, 0, 0), at(m, 0, 1), at(m, 0, 2)}, row1{at(m, 1, 0), at(m, 1, 1), at(m, 1, 2)}, row2{at(m, 2, 0), at(m, 2, 1), at(m, 2, 2)};
    const F3 w = add(add(scale(row0, v.x), scale(row1, v.y)), scale(row2, v.z));
    const F3 to_light = sub(light.position, w);
    const F3 half_extent = scale(sub(hi, lo), 0.5f);
    const float reach = std::min(half_extent.x, std::min(half_extent.y, half_extent.z));
    const float d2 = std::max(dot(to_light, to_light), reach * reach);
    const float dist = std::sqrt(dot(to_light, to_light));
    const float range = std::max(light.range, 1e-3f);
    const float q = d2 / (range * range);
    const float window = saturate(1.0f - q * q);
    float shape = window * window;
    const float h = std::max(std::sqrt(dot(half_extent, half_extent)), 1e-3f);
    const float qn = std::max(dist - h, 0.0f) * std::max(dist - h, 0.0f) / (range * range);
    const float wn = saturate(1.0f - qn * qn);
    const float share = std::min(range / h, 1.0f);
    shape = std::max(shape, wn * wn * share * share * share * saturate(4.0f * (1.0f - range / h)));
    float falloff = shape / std::max(d2, 6.103515625e-5f);
    if (light.type > 1.5f) {
        const float len = std::max(dist, 1e-4f);
        const F3 l{to_light.x / len, to_light.y / len, to_light.z / len};
        const float cone = saturate((dot(scale(l, -1.0f), light.direction) - light.spot[0]) / std::max(light.spot[1] - light.spot[0], 1e-4f));
        falloff *= cone * cone;
    }
    return scale(color, falloff);
}

F3 rotate_by_quat(const float q[4], F3 v) noexcept {
    const F3 twice{q[0] * 2.0f, q[1] * 2.0f, q[2] * 2.0f};
    const float xx = q[0] * twice.x, yy = q[1] * twice.y, zz = q[2] * twice.z;
    const float xy = q[0] * twice.y, xz = q[0] * twice.z, yz = q[1] * twice.z;
    const float wx = q[3] * twice.x, wy = q[3] * twice.y, wz = q[3] * twice.z;
    const F3 row0{1.0f - (yy + zz), xy - wz, xz + wy}, row1{xy + wz, 1.0f - (xx + zz), yz - wx}, row2{xz - wy, yz + wx, 1.0f - (xx + yy)};
    return {dot(row0, v), dot(row1, v), dot(row2, v)};
}

bool reaches(const ClusterInputs& in, const Light& light, F3 lo, F3 hi) noexcept {
    if (light.type < 0.5f) return true;
    const F3 vp = transform(in.view, light.position);
    const F3 closest = fmin3(fmax3(vp, lo), hi);
    const F3 delta = sub(closest, vp);
    return dot(delta, delta) <= light.range * light.range;
}

float nearby_cutoff(std::span<const std::uint32_t> out, std::uint32_t cx, std::uint32_t cy, std::uint32_t cz,
                    std::uint32_t gx, std::uint32_t gy, std::uint32_t gz, std::uint32_t radius) noexcept {
    float cutoff = 0;
    for (auto z = std::max(cz, radius) - radius; z <= std::min(cz + radius, gz - 1); ++z) {
        for (auto y = std::max(cy, radius) - radius; y <= std::min(cy + radius, gy - 1); ++y) {
            const std::size_t row = (z * gy + y) * gx;
            for (auto x = std::max(cx, radius) - radius; x <= std::min(cx + radius, gx - 1); ++x) {
                cutoff = std::max(cutoff, std::bit_cast<float>(out[(row + x + 1) * kClusterStride - 1]));
            }
        }
    }
    return cutoff;
}

void share_lamps(const ClusterInputs& in, std::span<std::uint32_t> out, std::size_t base, F3 lo, F3 hi, float cutoff) noexcept {
    const std::size_t f = base + 1 + kMaxLights;
    F3 fold{std::bit_cast<float>(out[f]), std::bit_cast<float>(out[f + 1]), std::bit_cast<float>(out[f + 2])};
    const std::uint32_t count = out[base] & 0xFFFFu;
    for (std::uint32_t j = 0; j < count && cutoff > 0; ++j) {
        const auto index = out[base + 1 + j];
        const Light light = light_at(in, index);
        if (light.type >= 0.5f) {
            const F3 delta = sub(transform(in.view, light.position), scale(add(lo, hi), 0.5f));
            const float reach = lamp_reach(dot(delta, delta), light.range);
            const float kept = saturate(6.0f * (1.0f - cutoff * lamp_distance2(in, light.position) / std::max(reach, 1e-8f)));
            fold = add(fold, scale(fold_irradiance(in, light, lo, hi), 1.0f - kept));
        }
        auto k = j;
        while (k > 0 && out[base + k] > index) {
            out[base + 1 + k] = out[base + k];
            --k;
        }
        out[base + 1 + k] = index;
    }
    out[f] = std::bit_cast<std::uint32_t>(fold.x);
    out[f + 1] = std::bit_cast<std::uint32_t>(fold.y);
    out[f + 2] = std::bit_cast<std::uint32_t>(fold.z);
    out[f + 3] = std::bit_cast<std::uint32_t>(cutoff);
    out[base] |= kClusterShareBit;
    if (fold.x > 0 || fold.y > 0 || fold.z > 0) out[base] |= kClusterFoldBit;
}

void cull_one(const ClusterInputs& in, std::uint32_t cluster, std::span<std::uint32_t> out, std::span<std::uint32_t> probes_out) noexcept {
    const bool fold_on = in.fold;
    const auto gx = static_cast<std::uint32_t>(in.cluster[0]), gy = static_cast<std::uint32_t>(in.cluster[1]), gz = static_cast<std::uint32_t>(in.cluster[2]);
    const std::uint32_t cx = cluster % gx, cy = (cluster / gx) % gy, cz = cluster / (gx * gy);
    const float near = in.viewport[2], far = in.viewport[3];
    const float z0 = near * core::detmath::powf(far / near, static_cast<float>(cz) / static_cast<float>(gz));
    const float z1 = near * core::detmath::powf(far / near, static_cast<float>(cz + 1) / static_cast<float>(gz));
    float p0x = static_cast<float>(cx) / static_cast<float>(gx) * in.viewport[0], p0y = static_cast<float>(cy) / static_cast<float>(gy) * in.viewport[1];
    float p1x = static_cast<float>(cx + 1) / static_cast<float>(gx) * in.viewport[0], p1y = static_cast<float>(cy + 1) / static_cast<float>(gy) * in.viewport[1];
    if (in.cluster[3] > 0.0f) { p0x -= in.cluster[3]; p0y -= in.cluster[3]; p1x += in.cluster[3]; p1y += in.cluster[3]; }
    const F3 a = unproject(in, p0x, p0y, z0), b = unproject(in, p1x, p1y, z0), c = unproject(in, p0x, p0y, z1), d = unproject(in, p1x, p1y, z1);
    const F3 lo = fmin3(fmin3(a, b), fmin3(c, d)), hi = fmax3(fmax3(a, b), fmax3(c, d));
    const std::size_t base = static_cast<std::size_t>(cluster) * kClusterStride;
    if (in.share_pass) {
        const float cutoff = nearby_cutoff(out, cx, cy, cz, gx, gy, gz, 1);
        if (cutoff > 0 || nearby_cutoff(out, cx, cy, cz, gx, gy, gz, 2) > 0) share_lamps(in, out, base, lo, hi, cutoff);
        return;
    }
    float omitted = 0;
    std::uint32_t count = 0;
    const std::uint32_t limit = std::min(in.light_limit & 0xFFFFu, kMaxLights);
    const bool main_only = (in.light_limit & 0x80000000u) != 0u;
    std::uint32_t others = 0;
    bool over = false;
    F3 fold{};
    for (std::uint32_t i = 0; i < in.light_count && count < kMaxLights; ++i) {
        const bool is_main = i + 1u == in.main_light;
        if (!fold_on && !is_main && main_only) continue;
        const Light light = light_at(in, i);
        if (!reaches(in, light, lo, hi)) continue;
        if (fold_on && !is_main && (main_only || light.spot[3] < -0.5f)) { fold = add(fold, fold_irradiance(in, light, lo, hi)); continue; }
        if (!is_main && others >= limit) { over = true; break; }
        out[base + 1 + count] = i; ++count; if (!is_main) ++others;
    }
    if (over || (count == kMaxLights && in.light_count > kMaxLights)) {
        std::uint32_t sel[kMaxLights] = {};
        float scores[kMaxLights] = {};
        std::uint32_t chosen = 0;
        bool has_main = false;
        std::uint32_t main_index = 0;
        const std::uint32_t room = in.main_light != 0u ? std::min(limit, kMaxLights - 1u) : limit;
        fold = F3{};
        for (std::uint32_t i = 0; i < in.light_count; ++i) {
            const bool is_main = i + 1u == in.main_light;
            if (!fold_on && !is_main && main_only) continue;
            const Light light = light_at(in, i);
            if (!reaches(in, light, lo, hi)) continue;
            if (is_main) { has_main = true; main_index = i; continue; }
            if (fold_on && (main_only || light.spot[3] < -0.5f)) { fold = add(fold, fold_irradiance(in, light, lo, hi)); continue; }
            const float score = fold_on ? lamp_score(in, light, lo, hi) : 0.0f;
            std::uint32_t pos = chosen;
            while (pos > 0 && light_before(in, i, sel[pos - 1u], score, scores[pos - 1u])) --pos;
            if (chosen == room && fold_on) {
                omitted = std::max(omitted, pos == room ? score : scores[room - 1u]);
                fold = add(fold, fold_irradiance(in, light_at(in, pos == room ? i : sel[room - 1u]), lo, hi));
            }
            if (pos == room) continue;
            const std::uint32_t last = std::min(chosen, room - 1u);
            for (std::uint32_t k = last; k > pos; --k) { sel[k] = sel[k - 1u]; scores[k] = scores[k - 1u]; }
            sel[pos] = i;
            scores[pos] = score;
            chosen = std::min(chosen + 1u, room);
        }
        if (has_main) { sel[chosen] = main_index; ++chosen; }
        for (std::uint32_t s = 1u; s < chosen && omitted == 0; ++s) {
            const std::uint32_t v = sel[s];
            std::uint32_t t = s;
            while (t > 0u && sel[t - 1u] > v) { sel[t] = sel[t - 1u]; --t; }
            sel[t] = v;
        }
        count = chosen;
        for (std::uint32_t k = 0; k < chosen; ++k) out[base + 1 + k] = sel[k];
    }
    if (fold_on && (fold.x > 0.0f || fold.y > 0.0f || fold.z > 0.0f)) {
        const std::size_t f = base + 1u + kMaxLights;
        out[f] = std::bit_cast<std::uint32_t>(fold.x); out[f + 1] = std::bit_cast<std::uint32_t>(fold.y); out[f + 2] = std::bit_cast<std::uint32_t>(fold.z);
        count |= kClusterFoldBit;
    }
    out[base + kClusterStride - 1] = std::bit_cast<std::uint32_t>(omitted);
    out[base] = count;
    const std::size_t probe_base = static_cast<std::size_t>(cluster) * (kMaxVisibleReflectionProbes + 1);
    std::uint32_t probes = 0;
    for (std::uint32_t k = 0; k < in.probe_count && probes < kMaxVisibleReflectionProbes; ++k) {
        const GpuReflectionProbe& p = in.probes[k];
        const F3 bmax{p.box_max[0], p.box_max[1], p.box_max[2]}, bmin{p.box_min[0], p.box_min[1], p.box_min[2]};
        const F3 centre = scale(add(bmin, bmax), 0.5f), extents = scale(sub(bmax, bmin), 0.5f);
        const bool turned = in.rotation || p.box_min[3] >= kPlanarProbeRecord;
        const float q[4] = {turned ? -p.rotation[0] : 0.0f, turned ? -p.rotation[1] : 0.0f, turned ? -p.rotation[2] : 0.0f, turned ? p.rotation[3] : 1.0f};
        F3 vlo{1e30f, 1e30f, 1e30f}, vhi{-1e30f, -1e30f, -1e30f};
        for (std::uint32_t k2 = 0; k2 < 8u; ++k2) {
            const F3 sign{static_cast<float>((k2 << 1u) & 2u) - 1.0f, static_cast<float>(k2 & 2u) - 1.0f, static_cast<float>((k2 >> 1u) & 2u) - 1.0f};
            const F3 corner{extents.x * sign.x, extents.y * sign.y, extents.z * sign.z};
            const F3 v = transform(in.view, add(rotate_by_quat(q, corner), centre));
            vlo = fmin3(vlo, v); vhi = fmax3(vhi, v);
        }
        if (vlo.x <= hi.x && vlo.y <= hi.y && vlo.z <= hi.z && vhi.x >= lo.x && vhi.y >= lo.y && vhi.z >= lo.z) { probes_out[probe_base + 1 + probes] = k; ++probes; }
    }
    probes_out[probe_base] = probes;
}

}  // namespace

void cluster_lists_cpu(const ClusterInputs& in, std::span<std::uint32_t> light_lists, std::span<std::uint32_t> probe_lists, std::uint32_t first, std::uint32_t end) noexcept {
    for (std::uint32_t c = first; c < end; ++c) cull_one(in, c, light_lists, probe_lists);
}

}  // namespace jage::renderer
