// A ray through a BoxTree, nearest boxes first.
// source: ize2013, own, manual 62 "The tree"
#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

#include "jage/trace/box_tree.hpp"
#include "jage/trace/vector.hpp"

#if defined(__ARM_NEON) && (defined(__aarch64__) || defined(_M_ARM64))
#include <arm_neon.h>
#define JAGE_TRACE_NEON 1
#elif defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#define JAGE_TRACE_SSE 1
#endif

namespace jage::trace::detail {

#if defined(JAGE_TRACE_NEON)
using Four = float32x4_t;
inline Four load(const float* p) noexcept { return vld1q_f32(p); }
inline Four all(float v) noexcept { return vdupq_n_f32(v); }
inline Four along(Four box, Four from, Four inverse) noexcept { return vmulq_f32(vsubq_f32(box, from), inverse); }
inline Four times(Four a, Four b) noexcept { return vmulq_f32(a, b); }
inline Four least(Four a, Four b) noexcept { return vminq_f32(a, b); }
inline Four most(Four a, Four b) noexcept { return vmaxq_f32(a, b); }
inline void store(float* p, Four a) noexcept { vst1q_f32(p, a); }
inline std::uint32_t not_above(Four a, Four b) noexcept {
    alignas(16) static constexpr std::uint32_t kBits[4] = {1, 2, 4, 8};
    return vaddvq_u32(vandq_u32(vcleq_f32(a, b), vld1q_u32(kBits)));
}
#elif defined(JAGE_TRACE_SSE)
using Four = __m128;
inline Four load(const float* p) noexcept { return _mm_load_ps(p); }
inline Four all(float v) noexcept { return _mm_set1_ps(v); }
inline Four along(Four box, Four from, Four inverse) noexcept { return _mm_mul_ps(_mm_sub_ps(box, from), inverse); }
inline Four times(Four a, Four b) noexcept { return _mm_mul_ps(a, b); }
inline Four least(Four a, Four b) noexcept { return _mm_min_ps(a, b); }
inline Four most(Four a, Four b) noexcept { return _mm_max_ps(a, b); }
inline void store(float* p, Four a) noexcept { _mm_store_ps(p, a); }
inline std::uint32_t not_above(Four a, Four b) noexcept { return static_cast<std::uint32_t>(_mm_movemask_ps(_mm_cmple_ps(a, b))); }
#else
struct Four { float v[4]; };
inline Four load(const float* p) noexcept { return {{p[0], p[1], p[2], p[3]}}; }
inline Four all(float v) noexcept { return {{v, v, v, v}}; }
template <typename F> inline Four each(Four a, Four b, const F& f) noexcept { return {{f(a.v[0], b.v[0]), f(a.v[1], b.v[1]), f(a.v[2], b.v[2]), f(a.v[3], b.v[3])}}; }
inline Four times(Four a, Four b) noexcept { return each(a, b, [](float x, float y) { return x * y; }); }
inline Four along(Four box, Four from, Four inverse) noexcept { return times(each(box, from, [](float x, float y) { return x - y; }), inverse); }
inline Four least(Four a, Four b) noexcept { return each(a, b, [](float x, float y) { return x < y ? x : y; }); }
inline Four most(Four a, Four b) noexcept { return each(a, b, [](float x, float y) { return x > y ? x : y; }); }
inline void store(float* p, Four a) noexcept { for (int i = 0; i < 4; ++i) p[i] = a.v[i]; }
inline std::uint32_t not_above(Four a, Four b) noexcept { std::uint32_t m = 0; for (int i = 0; i < 4; ++i) m |= a.v[i] <= b.v[i] ? 1u << i : 0u; return m; }
#endif

// Calls leaf(first, count) for every leaf the ray o + t d meets with 0 <= t <= best; `leaf` may lower `best` and ends the walk with true.
template <typename Leaf>
void walk(const BoxTree& tree, Vec3 o, Vec3 d, const double& best, const Leaf& leaf) {
    const auto nodes = tree.nodes();
    const double widest = std::max({std::fabs(d.x), std::fabs(d.y), std::fabs(d.z)});
    if (nodes.empty() || !(widest > 0) || !(widest < 1e300) || !(best >= 0)) return;
    const std::array<double, 3> from{o.x, o.y, o.z}, dir{d.x, d.y, d.z};
    const double pad = static_cast<double>(tree.pad());
    double start = 0, end = best;
    for (std::size_t c = 0; c < 3; ++c) {
        const double lo = static_cast<double>(tree.bounds().lo[c]) - pad, hi = static_cast<double>(tree.bounds().hi[c]) + pad;
        if (dir[c] == 0) { if (!(from[c] >= lo && from[c] <= hi)) return; continue; }
        const double a = (lo - from[c]) / dir[c], b = (hi - from[c]) / dir[c];
        start = std::max(start, std::min(a, b));
        end = std::min(end, std::max(a, b));
        if (!(start <= end)) return;
    }
    // from the edge of the tree on, in steps of the widest axis: floats hold that without losing a box
    std::array<Four, 3> at, inverse;
    std::array<bool, 3> up{};
    for (std::size_t c = 0; c < 3; ++c) {
        double v = dir[c] / widest;
        if (std::fabs(v) < 1e-12) v = std::signbit(v) ? -1e-12 : 1e-12;
        up[c] = v > 0;
        at[c] = all(static_cast<float>(from[c] + dir[c] * start));
        inverse[c] = all(static_cast<float>(1 / v));
    }
    const auto room = [&] { return static_cast<float>(std::min(1e37, (best - start) * widest * (1 + 1e-6))); };
    struct Entry { std::uint32_t first, count; float near; };
    std::array<Entry, static_cast<std::size_t>(BoxTree::kDepth) * 3 + 4> stack;
    std::size_t depth = 0;
    stack[depth++] = {0, 0, 0};
    float limit = room();
    const Four zero = all(0), slack = all(1.000001f);
    while (depth > 0) {
        const Entry e = stack[--depth];
        if (e.near > limit) continue;
        if (e.count > 0) {
            if (leaf(e.first, e.count)) return;
            limit = room();
            continue;
        }
        const BoxTree::Node& n = nodes[e.first];
        Four near = zero, far = all(limit);
        for (std::size_t c = 0; c < 3; ++c) {
            near = most(near, along(load(up[c] ? n.lo[c] : n.hi[c]), at[c], inverse[c]));
            far = least(far, along(load(up[c] ? n.hi[c] : n.lo[c]), at[c], inverse[c]));
        }
        std::uint32_t met = not_above(near, times(far, slack));
        alignas(16) std::array<float, 4> t;
        store(t.data(), near);
        // the nearest child ends on top
        const std::size_t base = depth;
        for (std::uint32_t c = 0; c < 4; ++c) {
            if ((met >> c & 1u) == 0) continue;
            const Entry next{n.first[c], n.count[c], t[c]};
            std::size_t k = depth++;
            for (; k > base && stack[k - 1].near < next.near; --k) stack[k] = stack[k - 1];
            stack[k] = next;
        }
    }
}

}  // namespace jage::trace::detail
