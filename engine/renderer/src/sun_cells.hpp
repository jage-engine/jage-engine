// source: own, manual 15 "Sun shadow cache"
#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <utility>
#include <vector>

#include "jage/core/saturate.hpp"
#include "jage/renderer/renderer.hpp"
#include "slot_marks.hpp"

namespace jage::renderer::sun_cells {

inline float vdot(const schema::Vec3& a, const schema::Vec3& b) { return a.x * b.x + a.y * b.y + a.z * b.z; }

// A sun level's column: its square across the light (axes ax, ay) around cx, cy, and the depths along the light its casters may take.
struct LevelColumn {
    float cx = 0, cy = 0, half = 0, z0 = 0, z1 = 0;
};
inline LevelColumn column_of(const schema::Vec3& at, const schema::Vec3& ax, const schema::Vec3& ay, const schema::Vec3& dir, float radius, std::uint32_t res, std::uint32_t filter, float shadow_distance) {
    const float texel = 2 * radius / static_cast<float>(std::max(1u, res));
    const float coarse = texel * static_cast<float>(std::max(1u, res / 8));
    const float extra = std::max(shadow_distance, radius * 2);
    const float cz = vdot(at, dir);
    return {vdot(at, ax), vdot(at, ay), radius + texel * (static_cast<float>(filter) + 3.5f), cz - radius - extra - 2 * coarse, cz + radius + 2 * coarse};
}

inline bool finite_box(const local_shadows::Box& b) {
    return std::fabs(b.lo.x) < 1e30f && std::fabs(b.lo.y) < 1e30f && std::fabs(b.lo.z) < 1e30f && std::fabs(b.hi.x) < 1e30f && std::fabs(b.hi.y) < 1e30f && std::fabs(b.hi.z) < 1e30f;
}

// A level's column in a 16 x 16 grid of cells across the light: per cell the nearest and deepest depth along the light of the boxes meeting it.
// A caster and the receiver its shadow falls on share their place across the light, so both lie in one cell.
struct LevelCells {
    static constexpr int kCells = 16;
    LevelColumn column;
    std::array<float, kCells * kCells> lo{}, hi{};
    bool unbounded = false;  // a box without bounds meets it
    schema::Vec3 ax{}, ay{}, dir{};
    LevelCells(const LevelColumn& c, const schema::Vec3& x, const schema::Vec3& y, const schema::Vec3& d) : column(c), ax(x), ay(y), dir(d) {
        lo.fill(std::numeric_limits<float>::max());
        hi.fill(-std::numeric_limits<float>::max());
    }
    [[nodiscard]] bool matches(const LevelColumn& c, const schema::Vec3& x, const schema::Vec3& y, const schema::Vec3& d) const {
        return std::memcmp(&column, &c, sizeof(c)) == 0 && std::memcmp(&ax, &x, sizeof(x)) == 0 &&
               std::memcmp(&ay, &y, sizeof(y)) == 0 && std::memcmp(&dir, &d, sizeof(d)) == 0;
    }
    [[nodiscard]] float cell() const { return 2 * column.half / kCells; }
    // the cells a box's square across the light covers, false when it misses the column; its centre and extent along the light
    bool covers(const local_shadows::Box& b, int& i0, int& i1, int& j0, int& j1, float& pz, float& ez) const {
        const schema::Vec3 c{(b.lo.x + b.hi.x) * 0.5f, (b.lo.y + b.hi.y) * 0.5f, (b.lo.z + b.hi.z) * 0.5f}, e{(b.hi.x - b.lo.x) * 0.5f, (b.hi.y - b.lo.y) * 0.5f, (b.hi.z - b.lo.z) * 0.5f};
        const auto extent = [&](const schema::Vec3& a) { return std::fabs(e.x * a.x) + std::fabs(e.y * a.y) + std::fabs(e.z * a.z); };
        const float px = vdot(c, ax), ex = extent(ax), py = vdot(c, ay), ey = extent(ay);
        pz = vdot(c, dir);
        ez = extent(dir);
        const LevelColumn& L = column;
        if (px + ex < L.cx - L.half || px - ex > L.cx + L.half || py + ey < L.cy - L.half || py - ey > L.cy + L.half || pz + ez < L.z0 || pz - ez > L.z1) return false;
        const float x0 = L.cx - L.half, y0 = L.cy - L.half, w = cell();
        i0 = std::clamp(core::saturate_cast<int>(std::floor((px - ex - x0) / w)), 0, kCells - 1);
        i1 = std::clamp(core::saturate_cast<int>(std::floor((px + ex - x0) / w)), 0, kCells - 1);
        j0 = std::clamp(core::saturate_cast<int>(std::floor((py - ey - y0) / w)), 0, kCells - 1);
        j1 = std::clamp(core::saturate_cast<int>(std::floor((py + ey - y0) / w)), 0, kCells - 1);
        return true;
    }
    void add(const local_shadows::Box& b) {
        if (!finite_box(b)) { unbounded = true; return; }
        int i0 = 0, i1 = 0, j0 = 0, j1 = 0;
        float pz = 0, ez = 0;
        if (!covers(b, i0, i1, j0, j1, pz, ez)) return;
        const float bl[3] = {b.lo.x, b.lo.y, b.lo.z}, bh[3] = {b.hi.x, b.hi.y, b.hi.z};
        const float axv[3] = {ax.x, ax.y, ax.z}, ayv[3] = {ay.x, ay.y, ay.z}, dv[3] = {dir.x, dir.y, dir.z};
        const float x0 = column.cx - column.half, y0 = column.cy - column.half, w = cell();
        for (int j = j0; j <= j1; ++j)
            for (int i = i0; i <= i1; ++i) {
                // the depths the box takes over the cell: each world axis bounds a point of the cell's line along the light, at the cell's corners
                float zmin = std::max(pz - ez, column.z0), zmax = std::min(pz + ez, column.z1);
                for (int k = 0; k < 3; ++k) {
                    if (std::fabs(dv[k]) < 1e-6f) continue;
                    float near_k = std::numeric_limits<float>::max(), far_k = -std::numeric_limits<float>::max();
                    for (const float x : {x0 + w * static_cast<float>(i), x0 + w * static_cast<float>(i + 1)})
                        for (const float y : {y0 + w * static_cast<float>(j), y0 + w * static_cast<float>(j + 1)}) {
                            const float q = x * axv[k] + y * ayv[k];
                            const float a = (bl[k] - q) / dv[k], z = (bh[k] - q) / dv[k];
                            near_k = std::min(near_k, std::min(a, z));
                            far_k = std::max(far_k, std::max(a, z));
                        }
                    zmin = std::max(zmin, near_k);
                    zmax = std::min(zmax, far_k);
                }
                if (zmin > zmax) continue;
                const std::size_t at = static_cast<std::size_t>(j * kCells + i);
                lo[at] = std::min(lo[at], zmin);
                hi[at] = std::max(hi[at], zmax);
            }
    }
    // the largest depth span of one cell: no caster-to-receiver distance along the light in the level exceeds it
    [[nodiscard]] float span() const {
        if (unbounded) return column.z1 - column.z0;
        float d = 0;
        for (std::size_t k = 0; k < lo.size(); ++k) if (hi[k] >= lo[k]) d = std::max(d, hi[k] - lo[k]);
        return d;
    }
    // how far along the light below a box's nearest point its shadow can fall: to the deepest depth of the cells under it
    [[nodiscard]] float below(const local_shadows::Box& b) const {
        if (unbounded || !finite_box(b)) return column.z1 - column.z0;
        int i0 = 0, i1 = 0, j0 = 0, j1 = 0;
        float pz = 0, ez = 0;
        if (!covers(b, i0, i1, j0, j1, pz, ez)) return 0;
        float deepest = pz + ez;
        for (int j = j0; j <= j1; ++j) for (int i = i0; i <= i1; ++i) deepest = std::max(deepest, hi[static_cast<std::size_t>(j * kCells + i)]);
        return deepest - (pz - ez);
    }
};

// The boxes of what the sun's casters stand over, receivers that never cast included: one per store slot, made again where the slot changed.
struct ReachBoxes {
    static constexpr local_shadows::Box kAbsent{{1, 1, 1}, {-1, -1, -1}};
    std::vector<local_shadows::Box> slots;
    SlotMarks apart;            // the slots the resting depths leave out: they moved lately, or came since the depths were made
    SlotMarks moved, moved_before;  // those that moved in this span of frames and in the one before
    std::vector<local_shadows::Box> loose;  // this frame's boxes beside the resting ones: the slots apart, and what draws without a slot
    std::uint64_t revision = 1;  // of the boxes at rest
    std::uint64_t span = 0;      // the frame the span began in
    std::size_t held = 0;        // the slots with a box
    bool lost = false;           // a box at rest moved or left

    [[nodiscard]] static bool absent(const local_shadows::Box& b) noexcept { return std::memcmp(&b, &kAbsent, sizeof b) == 0; }
    // `moves`: its caster is known to move, though its box is new here
    void put(std::uint32_t slot, const local_shadows::Box& box, bool moves = false) {
        local_shadows::Box& was = slots[slot];
        if (std::memcmp(&was, &box, sizeof box) == 0) return;
        const bool came = absent(was), left = absent(box);
        if (!apart.has(slot)) lost = lost || !came;
        apart.put(slot, !left);
        if ((!came || moves) && !left) moved.set(slot);
        if (came) ++held;
        if (left) --held;
        was = box;
    }
    void resize(std::uint32_t count) {
        for (std::uint32_t slot = count; slot < slots.size(); ++slot) put(slot, kAbsent);
        slots.resize(count, kAbsent);
    }
    // The slots apart into `loose`; those at rest again join the resting depths when these are made again anyway, or when they grew to a sixteenth of them.
    void gather(std::uint64_t frame, std::uint64_t rest_frames) {
        if (frame - span >= rest_frames) { std::swap(moved, moved_before); moved.none(); span = frame; }
        const auto lately = [&](std::uint32_t slot) { return moved.has(slot) || moved_before.has(slot); };
        std::size_t quiet = 0;
        if (!lost) apart.each([&](std::uint32_t slot) { quiet += lately(slot) ? 0u : 1u; });
        if (lost || quiet * 16 > held) {
            apart.each([&](std::uint32_t slot) { if (!lately(slot)) apart.clear(slot); });
            ++revision;
            lost = false;
        }
        loose.clear();
        apart.each([&](std::uint32_t slot) { loose.push_back(slots[slot]); });
    }
    [[nodiscard]] std::uint64_t list_bytes() const noexcept {
        return (slots.capacity() + loose.capacity()) * sizeof(local_shadows::Box) + (apart.words.capacity() + moved.words.capacity() + moved_before.words.capacity()) * sizeof(std::uint64_t);
    }
    template <class Fn>
    void at_rest(Fn&& fn) const { for (std::uint32_t slot = 0; slot < slots.size(); ++slot) if (!absent(slots[slot]) && !apart.has(slot)) fn(slots[slot]); }
};

struct BlendGrid {
    std::unique_ptr<LevelCells> rest, cells;  // the depths of the boxes at rest, and with this frame's other boxes
    std::uint64_t revision = 0;

    // Whether the resting depths were made again.
    bool update(const LevelColumn& column, const schema::Vec3& right, const schema::Vec3& up, const schema::Vec3& dir, const ReachBoxes& boxes) {
        const bool kept = rest && revision == boxes.revision && rest->matches(column, right, up, dir);
        if (!kept) {
            rest = std::make_unique<LevelCells>(column, right, up, dir);
            boxes.at_rest([&](const local_shadows::Box& b) { rest->add(b); });
            revision = boxes.revision;
        }
        if (cells) *cells = *rest;
        else cells = std::make_unique<LevelCells>(*rest);
        for (const auto& b : boxes.loose) cells->add(b);
        return !kept;
    }
};

// The shadow hull includes the box itself, whatever the depths below it.
inline bool touches_band(const local_shadows::Box& b, const schema::Vec3& eye, float inner, float outer) {
    if (!finite_box(b)) return true;
    const auto near_axis = [](float p, float a, float z) { return std::clamp(p, a, z) - p; };
    const auto far_axis = [](float p, float a, float z) { return std::max(std::fabs(a - p), std::fabs(z - p)); };
    const auto distance = [&](auto axis) {
        const schema::Vec3 v{axis(eye.x, b.lo.x, b.hi.x), axis(eye.y, b.lo.y, b.hi.y), axis(eye.z, b.lo.z, b.hi.z)};
        return std::sqrt(vdot(v, v));
    };
    return distance(near_axis) <= outer && distance(far_axis) >= inner;
}

}  // namespace jage::renderer::sun_cells
