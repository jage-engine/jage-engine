#include "relief.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>
#include <queue>

#include "jage/core/saturate.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/diagnostics.hpp"

namespace jage::terrain::detail {
namespace {
std::uint32_t bits(float v) noexcept { return std::bit_cast<std::uint32_t>(v); }
float box_distance2(const schema::Vec3& lo, const schema::Vec3& hi, const schema::Vec3& p) noexcept {
    const float dx = std::max({lo.x - p.x, 0.0f, p.x - hi.x}), dy = std::max({lo.y - p.y, 0.0f, p.y - hi.y}), dz = std::max({lo.z - p.z, 0.0f, p.z - hi.z});
    return dx * dx + dy * dy + dz * dz;
}
// A quadrant of a node's box: bit 0 along x, bit 1 along z
void quadrant(const schema::Vec3& lo, const schema::Vec3& hi, std::uint32_t q, schema::Vec3& qlo, schema::Vec3& qhi) noexcept {
    const float mx = (lo.x + hi.x) * 0.5f, mz = (lo.z + hi.z) * 0.5f;
    qlo = {(q & 1u) != 0 ? mx : lo.x, lo.y, (q >> 1) != 0 ? mz : lo.z};
    qhi = {(q & 1u) != 0 ? hi.x : mx, hi.y, (q >> 1) != 0 ? hi.z : mz};
}
}  // namespace

ReliefPlan relief_plan(double spacing, float finest, float distance, float lod_distance) noexcept {
    ReliefPlan p;
    if (!(spacing > 0) || !(finest > 0) || !(distance > 0)) return p;
    while (p.rings < kReliefRings && spacing / static_cast<double>(1u << p.rings) > static_cast<double>(finest) * 1.0001) ++p.rings;
    p.rings = std::max(p.rings, 1u);
    p.fine = static_cast<float>(spacing / static_cast<double>(1u << p.rings));
    // a ring reaches as far as its window holds points, less the tile it scrolls by and the next one's filter
    constexpr float kPoints = static_cast<float>(kReliefSide / 2 - 2 * kReliefTile);
    p.distance = std::min({distance, lod_distance * (1.0f - kMorphShare), kPoints * p.step(p.rings - 1)});
    float before = 0;
    for (std::uint32_t u = 0; u < p.rings; ++u) {
        p.range[u] = std::min(kPoints * p.step(u), p.distance);
        if (p.range[u] <= before) { p.morph_start[u] = p.morph_start[u - 1]; p.morph_inverse[u] = p.morph_inverse[u - 1]; continue; }
        p.morph_start[u] = before + (1.0f - kMorphShare) * (p.range[u] - before);
        p.morph_inverse[u] = 1.0f / (p.range[u] * kMorphMargin - p.morph_start[u]);
        before = p.range[u];
    }
    p.fade_start = p.distance * 0.7f;
    p.fade_inverse = 1.0f / (p.distance * 0.27f);
    const auto nearest = [&](float metres) {
        std::uint32_t at = 0;
        for (std::uint32_t u = 1; u < p.rings; ++u) if (std::fabs(std::log2(p.step(u) / metres)) < std::fabs(std::log2(p.step(at) / metres))) at = u;
        return at;
    };
    p.water_ring = nearest(0.125f);
    p.near_ring = nearest(0.03125f);
    return p;
}

DetailPlan detail_plan(double spacing, std::uint32_t steps, float distance) noexcept {
    DetailPlan p;
    if (!(spacing > 0) || steps == 0) return p;
    while (p.below < 12 && spacing / static_cast<double>(1u << p.below) > 0.0041) ++p.below;
    p.levels = steps > 1 ? kDetailLevels : 0;  // one step: the heights where layers meet, no field
    p.steps = steps;
    p.fine = static_cast<float>(spacing / static_cast<double>(1u << p.below));
    const float reach = std::min({distance, 12.0f, p.fine * static_cast<float>(1u << (kDetailLevels - 1)) * static_cast<float>(kDetailSide / 2 - 4 * kReliefTile)});
    p.fade_start = reach * 0.6f;
    p.fade_inverse = 1.0f / (reach * 0.4f);
    return p;
}

void relief_words(const ReliefPlan& p, std::span<std::uint32_t> out) noexcept {
    out[3] = p.rings; out[5] = kReliefSide; out[6] = bits(p.fine); out[7] = bits(p.fade_start); out[8] = bits(p.fade_inverse);
    for (std::uint32_t u = 0; u < kReliefRings; ++u) { out[9 + 2 * u] = bits(p.morph_start[u]); out[10 + 2 * u] = bits(p.morph_inverse[u]); }
}

namespace {
struct Splitter {
    const ReliefPlan& p;
    std::uint32_t first;
    float reach;
    schema::Vec3 eye;
    std::vector<TerrainNode>& out;
    // `x`, `z`: the node's corner in the finest ring's points
    void ring(const TerrainNode& from, std::uint32_t u, std::uint32_t x, std::uint32_t z, std::uint32_t mask, const schema::Vec3& lo, const schema::Vec3& hi) {
        if (u > first)
            for (std::uint32_t q = 0; q < 4; ++q) {
                if (((mask >> q) & 1u) == 0) continue;
                schema::Vec3 qlo, qhi;
                quadrant(lo, hi, q, qlo, qhi);
                if (box_distance2(qlo, qhi, eye) > p.range[u - 1] * p.range[u - 1]) continue;
                mask &= ~(1u << q);
                const std::uint32_t half = (kReliefQuads / 2) << u;
                ring(from, u - 1, x + (q & 1u) * half, z + (q >> 1) * half, 0xF, qlo, qhi);
            }
        if (mask == 0) return;
        TerrainNode n = from;
        n.level = u; n.mask = mask;
        n.local_x = x / (kPatchQuads << u); n.local_z = z / (kPatchQuads << u);
        n.lo = {lo.x, lo.y - reach, lo.z}; n.hi = {hi.x, hi.y + reach, hi.z};
        out.push_back(n);
    }
};
}  // namespace

void relief_nodes(std::span<const TerrainNode> from, const ReliefPlan& p, std::uint32_t first, float steps_to, float reach, const schema::Vec3& eye, const ReliefPatches* patches, bool field, ReliefNodes& out) {
    out.clear();
    Splitter s{p, first, reach, eye, out.rings};
    const float far = field && p.rings != 0 && first < p.rings ? p.range[p.rings - 1] : -1.0f;
    for (const TerrainNode& n : from) {
        std::uint32_t mask = n.mask;
        if (n.level == 0 && far > 0 && box_distance2(n.lo, n.hi, eye) <= far * far) {
            std::uint32_t near = 0;
            for (std::uint32_t q = 0; q < 4; ++q) {
                if (((mask >> q) & 1u) == 0) continue;
                schema::Vec3 qlo, qhi;
                quadrant(n.lo, n.hi, q, qlo, qhi);
                if (box_distance2(qlo, qhi, eye) <= far * far) near |= 1u << q;
            }
            if (near != 0) s.ring(n, p.rings - 1, n.local_x << p.rings, n.local_z << p.rings, near, n.lo, n.hi);
            mask &= ~near;
            if (mask == 0) continue;
        }
        TerrainNode rest = n;
        rest.mask = mask;
        const std::int32_t span = static_cast<std::int32_t>(kPatchQuads << n.level);
        if (box_distance2(n.lo, n.hi, eye) < steps_to * steps_to || (patches != nullptr && patches->holds(n.level, (n.chunk_x + static_cast<std::int32_t>(n.local_x)) / span, (n.chunk_z + static_cast<std::int32_t>(n.local_z)) / span))) {
            rest.level = p.rings + n.level;
            rest.local_x /= kPatchQuads << n.level;
            rest.local_z /= kPatchQuads << n.level;
            out.flat.push_back(rest);
        } else out.plain.push_back(rest);
    }
}

void relief_flood(std::span<const float> h, std::span<const float> water, std::uint32_t side, std::vector<float>& level, std::vector<float>& depth, std::vector<float>& share) {
    const std::size_t n = static_cast<std::size_t>(side) * side;
    level.assign(n, 0);
    depth.assign(n, 0);
    share.assign(n, 0);
    if (h.size() != n || side < 3) return;
    std::vector<std::uint8_t> drains(n, 0), closed;
    for (std::uint32_t i = 0; i < side; ++i) for (const std::size_t c : {std::size_t{i}, n - side + i, std::size_t{i} * side, std::size_t{i} * side + side - 1}) drains[c] = 1;
    for (std::size_t c = 0; c < n; ++c) if (!(h[c] > -1.0e30f)) drains[c] = 1;
    const auto around = [&](std::size_t c, auto&& visit) {
        const std::int64_t x = static_cast<std::int64_t>(c % side), z = static_cast<std::int64_t>(c / side), s = side;
        for (std::int64_t dz = -1; dz <= 1; ++dz)
            for (std::int64_t dx = -1; dx <= 1; ++dx)
                if ((dx != 0 || dz != 0) && x + dx >= 0 && z + dz >= 0 && x + dx < s && z + dz < s) visit(static_cast<std::size_t>((z + dz) * s + x + dx));
    };
    using Cell = std::pair<float, std::uint32_t>;
    std::vector<std::uint32_t> pit, basin;
    std::vector<std::uint8_t> seen;
    for (int round = 0; round < 6; ++round) {
        std::priority_queue<Cell, std::vector<Cell>, std::greater<>> open;
        closed.assign(n, 0);
        for (std::size_t c = 0; c < n; ++c) if (drains[c] != 0) { level[c] = h[c]; closed[c] = 1; open.emplace(h[c], static_cast<std::uint32_t>(c)); }
        pit.clear();
        while (!open.empty() || !pit.empty()) {
            std::uint32_t c;
            if (!pit.empty()) { c = pit.back(); pit.pop_back(); }
            else { c = open.top().second; open.pop(); }
            around(c, [&](std::size_t to) {
                if (closed[to] != 0) return;
                closed[to] = 1;
                if (h[to] <= level[c]) { level[to] = level[c]; pit.push_back(static_cast<std::uint32_t>(to)); }
                else { level[to] = h[to]; open.emplace(h[to], static_cast<std::uint32_t>(to)); }
            });
        }
        // each hollow whole: its floor, and a drain there where it is too deep to be a puddle
        bool again = false;
        seen.assign(n, 0);
        std::fill(depth.begin(), depth.end(), 0.0f);
        for (std::size_t first = 0; first < n; ++first) {
            if (seen[first] != 0 || !(level[first] > h[first])) continue;
            basin.assign(1, static_cast<std::uint32_t>(first));
            seen[first] = 1;
            std::uint32_t floor = static_cast<std::uint32_t>(first);
            for (std::size_t k = 0; k < basin.size(); ++k) {
                if (h[basin[k]] < h[floor]) floor = basin[k];
                around(basin[k], [&](std::size_t to) { if (seen[to] == 0 && level[to] > h[to] && level[to] == level[first]) { seen[to] = 1; basin.push_back(static_cast<std::uint32_t>(to)); } });
            }
            const float deep = level[first] - h[floor];
            if (deep > kReliefBasinDepth && round < 5) { drains[floor] = 1; again = true; }
            const bool holds = deep <= kReliefBasinDepth && deep >= kReliefBasinFloor;
            // a shallow hollow dries first
            const float t = std::clamp((deep - 0.02f) / 0.04f, 0.0f, 1.0f), own = water.size() == n ? water[floor] * t * t * (3 - 2 * t) : 0.0f;
            for (const std::uint32_t c : basin) { share[c] = holds ? own : 0.0f; if (holds) depth[c] = deep; else level[c] = h[c]; }
        }
        if (!again) break;
    }
    // the level carried up the shore, so a finer ring finds its own waterline between the points
    std::vector<std::pair<std::uint32_t, std::uint32_t>> shore;
    for (int step = 0; step < 2; ++step) {
        shore.clear();
        for (std::size_t c = 0; c < n; ++c) {
            if (depth[c] > 0) continue;
            std::uint32_t from = 0xFFFFFFFFu;
            around(c, [&](std::size_t to) { if (depth[to] > 0 && h[c] >= level[to] && (from == 0xFFFFFFFFu || level[to] > level[from])) from = static_cast<std::uint32_t>(to); });
            if (from != 0xFFFFFFFFu) shore.emplace_back(static_cast<std::uint32_t>(c), from);
        }
        for (const auto& [to, from] : shore) { level[to] = level[from]; depth[to] = depth[from]; share[to] = share[from]; }
    }
}

bool ReliefPatches::holds(std::uint32_t level, std::int32_t x, std::int32_t z) const noexcept {
    if (level >= kMaxLevels) return false;
    const std::uint64_t key = (static_cast<std::uint64_t>(static_cast<std::uint32_t>(x)) << 32) | static_cast<std::uint32_t>(z);
    return std::binary_search(nodes_[level].begin(), nodes_[level].end(), key);
}

void relief_changed(std::span<const PatchPieces> before, std::span<const TileRect> rects_before, std::span<const PatchPieces> now, std::span<const TileRect> rects, std::vector<TileRect>& out) {
    std::vector<std::uint32_t> order(before.size());
    for (std::uint32_t k = 0; k < order.size(); ++k) order[k] = k;
    std::ranges::sort(order, [&](std::uint32_t a, std::uint32_t b) { return before[a].key != before[b].key ? before[a].key < before[b].key : a < b; });
    std::vector<std::uint8_t> kept(before.size(), 0);
    const auto put = [&](const PatchPieces& p, std::span<const TileRect> from) {
        const auto part = from.subspan(p.first, p.count);
        out.insert(out.end(), part.begin(), part.end());
    };
    std::uint32_t top = 0;
    for (const PatchPieces& p : now) {
        auto at = std::lower_bound(order.begin(), order.end(), p.key, [&](std::uint32_t k, std::uint64_t key) { return before[k].key < key; });
        while (at != order.end() && before[*at].key == p.key && kept[*at] != 0) ++at;
        if (at == order.end() || before[*at].key != p.key) { put(p, rects); continue; }
        kept[*at] = 1;
        if (*at < top) put(p, rects);  // it lies over one that lay over it
        top = std::max(top, *at);
    }
    for (std::uint32_t k = 0; k < before.size(); ++k) if (kept[k] == 0) put(before[k], rects_before);
}

namespace {
// The places of a window's tiles between two corners
template <typename F> void window_tiles(const std::array<std::int32_t, 2>& at, std::int32_t side, const TileRect& tiles, F&& f) {
    for (std::int32_t z = std::max(tiles.z0, at[1]); z <= std::min(tiles.z1, at[1] + side - 1); ++z)
        for (std::int32_t x = std::max(tiles.x0, at[0]); x <= std::min(tiles.x1, at[0] + side - 1); ++x)
            f(static_cast<std::size_t>((z & (side - 1)) * side + (x & (side - 1))), x, z);
}
}  // namespace

bool relief_mark(ReliefField& f, const TileRect& a) {
    bool any = false;
    static_assert(kReliefTile == 8);
    const auto tiles = [&](std::uint32_t below) {
        const auto tile = [&](std::int32_t q) { return static_cast<std::int32_t>((static_cast<std::int64_t>(q) * (std::int64_t{1} << below)) >> 3); };
        return TileRect{tile(a.x0), tile(a.z0), tile(a.x1), tile(a.z1)};
    };
    for (std::uint32_t u = 0; u < f.plan.rings; ++u)
        window_tiles(f.at[u], static_cast<std::int32_t>(kReliefTiles), tiles(f.plan.rings - u), [&](std::size_t c, std::int32_t x, std::int32_t z) {
            auto& h = f.held[u][c];
            if (h[0] == x && h[1] == z) { h = {INT32_MIN, INT32_MIN}; f.stale[u] = true; any = true; }
        });
    // the fine field keeps what it holds until its tiles are made anew
    for (std::uint32_t u = 0; u < f.fine.levels; ++u)
        window_tiles(f.detail_at[u], static_cast<std::int32_t>(kDetailTiles), tiles(f.fine.below - u), [&](std::size_t c, std::int32_t x, std::int32_t z) {
            const auto& h = f.detail_held[u][c];
            if (h[0] == x && h[1] == z) { f.detail_old[u][c] = 1; f.detail_open[u] = true; any = true; }
        });
    return any;
}

std::size_t relief_place(std::span<const std::unique_ptr<ReliefField>> fields, std::uint64_t camera, bool primary, std::uint32_t now) noexcept {
    std::size_t held = 0, oldest = kReliefFree;
    for (std::size_t k = 0; k < fields.size(); ++k) {
        if (!fields[k]->raised() || fields[k]->camera == camera) continue;
        ++held;
        if (oldest == kReliefFree || fields[k]->used < fields[oldest]->used) oldest = k;
    }
    if (held < kReliefCameras) return kReliefFree;
    return primary || now - fields[oldest]->used > 1 ? oldest : kReliefFull;
}

void ReliefPatches::release(rhi::Device& dev) {
    if (buffer.valid()) dev.destroy(buffer);
    buffer = {};
    index = 0;
    reach = water = 0;
    bytes = 0;
    rects.clear();
    laid.clear();
    for (auto& n : nodes_) n.clear();
}

bool ReliefPatches::build(renderer::Renderer& rnd, const scene::WorldTerrain& t, const scene::WorldGrid& g, std::span<const renderer::GroundPatchDraw> patches) {
    rhi::Device& dev = rnd.device();
    release(dev);
    if (t.samples < 2) return false;
    const double spacing = g.cell / static_cast<double>(t.samples - 1);
    constexpr float kCell = 2.0f;
    constexpr double kMostCells = 1 << 20;  // 4 km2 of ground under patches
    std::vector<std::uint32_t> pieces, records;
    std::int32_t anchor[2] = {0, 0};
    bool anchored = false;
    struct Place { std::int32_t x, z; std::uint32_t piece; };
    std::vector<Place> places;
    const auto alias = [&](std::uint32_t map) {
        if (map == 0) return 0u;
        const std::uint32_t a = dev.bindless_alias(map, rhi::kBindlessGlobalWindow);
        return a == rhi::kInvalidBindless ? 0u : a;
    };
    for (const renderer::GroundPatchDraw& d : patches) {
        const renderer::GpuMaterial* m = rnd.materials().record(d.material);
        if (m == nullptr || d.cuts.size() < 2) continue;
        double wide = 0;
        for (std::size_t k = 0; k + 1 < d.cuts.size(); ++k) {
            const renderer::GroundPatchCut &a = d.cuts[k], &b = d.cuts[k + 1];
            const auto cells = [](double from, double to, float x, float y) {
                const double w = static_cast<double>(std::fabs(x)), e = static_cast<double>(std::fabs(y)), cell = static_cast<double>(kCell);
                return std::floor(std::max(from + w, to + e) / cell) - std::floor(std::min(from - w, to - e) / cell) + 1.0;
            };
            wide += cells(a.middle.x, b.middle.x, a.side.x, b.side.x) * cells(a.middle.z, b.middle.z, a.side.y, b.side.y);
        }
        if (!(static_cast<double>(places.size()) + wide <= kMostCells)) {
            core::emit(core::Severity::Warning, "terrain", "ground patch " + std::to_string(&d - patches.data()) + " is not drawn: the patches would cover more than 4 square kilometres; make it narrower or shorter");
            continue;
        }
        if (!anchored) {
            // whole chunks, as the shader counts from them
            const double cell = g.cell;
            anchor[0] = core::saturate_cast<std::int32_t>(std::floor((d.cuts[0].middle.x - g.origin_x) / cell)) * static_cast<std::int32_t>(t.samples - 1);
            anchor[1] = core::saturate_cast<std::int32_t>(std::floor((d.cuts[0].middle.z - g.origin_z) / cell)) * static_cast<std::int32_t>(t.samples - 1);
            anchored = true;
        }
        const std::uint32_t record = static_cast<std::uint32_t>(records.size() / kPatchWords), first_rect = static_cast<std::uint32_t>(rects.size());
        std::uint32_t r[kPatchWords] = {};
        r[0] = alias(m->base_map); r[1] = alias(m->bump_map); r[2] = alias(m->metallic_gloss_map); r[3] = alias(m->occlusion_map);
        r[4] = alias(m->parallax_map); r[5] = m->sampler;
        r[6] = bits(d.depth); r[7] = bits(d.level); r[8] = bits(std::max(d.edge, 0.01f)); r[9] = bits(1.0f / std::max(d.repeat, 0.01f));
        r[10] = bits(d.ends ? d.cuts.back().along : 0.0f); r[11] = bits(std::clamp(d.water, 0.0f, 1.0f));
        r[12] = bits(m->base_color[0]); r[13] = bits(m->base_color[1]); r[14] = bits(m->base_color[2]); r[15] = bits(m->metallic);
        r[16] = bits(m->smoothness); r[17] = bits(m->normal_scale); r[18] = bits(m->occlusion_strength);
        r[20] = ((m->features & renderer::GpuMaterial::kFeatureParallaxRed) != 0 ? 1u : 0u) | ((m->flags & renderer::kAlphaClip) != 0 ? 2u : 0u) |
            ((m->features & renderer::GpuMaterial::kFeatureParallaxMask) != 0 ? 4u : 0u);
        records.insert(records.end(), r, r + kPatchWords);
        // of the images the heights read the height map alone, and the colour's alpha where it cuts the patch out
        const auto mips = [&](std::uint32_t map) { return rnd.textures().mip_count(rnd.textures().key_of(map)); };
        std::uint64_t key = r[20];
        for (std::uint32_t k = 4; k < 12; ++k) key = core::hash_combine(key, r[k]);
        key = core::hash_combine(key, mips(m->parallax_map));
        if ((r[20] & 2u) != 0) key = core::hash_combine(core::hash_combine(key, r[0]), mips(m->base_map));
        for (const renderer::GroundPatchCut& c : d.cuts) {
            for (const double v : {c.middle.x, c.middle.z}) key = core::hash_combine(key, std::bit_cast<std::uint64_t>(v));
            for (const float v : {c.side.x, c.side.y, c.along}) key = core::hash_combine(key, bits(v));
        }
        reach = std::max(reach, d.depth * std::max(d.level, 1.0f - d.level));
        water = std::max(water, std::clamp(d.water, 0.0f, 1.0f));
        const auto local = [&](const renderer::GroundPatchCut& c, float* out) {
            out[0] = static_cast<float>(c.middle.x - g.origin_x - static_cast<double>(anchor[0]) * spacing);
            out[1] = static_cast<float>(c.middle.z - g.origin_z - static_cast<double>(anchor[1]) * spacing);
        };
        for (std::size_t k = 0; k + 1 < d.cuts.size(); ++k) {
            float a[2], b[2];
            local(d.cuts[k], a);
            local(d.cuts[k + 1], b);
            const schema::Vec2 na = d.cuts[k].side, nb = d.cuts[k + 1].side;
            const std::uint32_t piece = static_cast<std::uint32_t>(pieces.size() / kPieceWords);
            for (const float v : {a[0], a[1], b[0], b[1], na.x, na.y, nb.x, nb.y, d.cuts[k].along, d.cuts[k + 1].along}) pieces.push_back(bits(v));
            pieces.push_back(record);
            pieces.push_back(0);
            const float x0 = std::min({a[0] - std::fabs(na.x), b[0] - std::fabs(nb.x)}), x1 = std::max({a[0] + std::fabs(na.x), b[0] + std::fabs(nb.x)});
            const float z0 = std::min({a[1] - std::fabs(na.y), b[1] - std::fabs(nb.y)}), z1 = std::max({a[1] + std::fabs(na.y), b[1] + std::fabs(nb.y)});
            for (std::int32_t z = core::saturate_cast<std::int32_t>(std::floor(z0 / kCell)); z <= core::saturate_cast<std::int32_t>(std::floor(z1 / kCell)); ++z)
                for (std::int32_t x = core::saturate_cast<std::int32_t>(std::floor(x0 / kCell)); x <= core::saturate_cast<std::int32_t>(std::floor(x1 / kCell)); ++x) places.push_back({x, z, piece});
            const auto sample = [&](float v, int axis, bool up) { const double q = static_cast<double>(v) / spacing; return anchor[axis] + core::saturate_cast<std::int32_t>(up ? std::ceil(q) : std::floor(q)); };
            const TileRect rect{sample(x0, 0, false), sample(z0, 1, false), sample(x1, 0, true), sample(z1, 1, true)};
            rects.push_back(rect);
            for (std::uint32_t l = 0; l < kMaxLevels; ++l) {
                const std::int32_t span = static_cast<std::int32_t>(kPatchQuads << l);
                for (std::int32_t z = std::max(rect.z0 - 1, 0) / span; z <= std::max(rect.z1 + 1, 0) / span; ++z)
                    for (std::int32_t x = std::max(rect.x0 - 1, 0) / span; x <= std::max(rect.x1 + 1, 0) / span; ++x)
                        nodes_[l].push_back((static_cast<std::uint64_t>(static_cast<std::uint32_t>(x)) << 32) | static_cast<std::uint32_t>(z));
            }
        }
        laid.push_back({key, first_rect, static_cast<std::uint32_t>(rects.size()) - first_rect});
    }
    if (pieces.empty()) return false;
    for (auto& n : nodes_) { std::ranges::sort(n); n.erase(std::ranges::unique(n).begin(), n.end()); }
    // the pieces by their cell, in the patches' order; the cells in a table with free places between them
    std::stable_sort(places.begin(), places.end(), [](const Place& a, const Place& b) { return a.x != b.x ? a.x < b.x : a.z < b.z; });
    std::uint32_t cells = 0;
    for (std::size_t k = 0; k < places.size(); ++k) if (k == 0 || places[k].x != places[k - 1].x || places[k].z != places[k - 1].z) ++cells;
    std::uint32_t size = 16;
    while (size < cells * 3) size *= 2;
    std::vector<std::uint32_t> table, list;
    for (bool placed = false; !placed; size *= 2) {
        table.assign(static_cast<std::size_t>(size) * 4, 0);
        list.clear();
        placed = true;
        for (std::size_t k = 0; k < places.size() && placed;) {
            std::size_t end = k;
            const std::uint32_t first = static_cast<std::uint32_t>(list.size());
            while (end < places.size() && places[end].x == places[k].x && places[end].z == places[k].z) list.push_back(places[end++].piece);
            const std::uint32_t h = static_cast<std::uint32_t>(places[k].x) * 0x9E3779B1u ^ static_cast<std::uint32_t>(places[k].z) * 0x85EBCA77u;
            std::uint32_t at = (h ^ (h >> 15)) & (size - 1);
            placed = false;
            for (std::uint32_t probe = 0; probe < 16 && !placed; ++probe, at = (at + 1) & (size - 1)) {
                if (table[at * 4 + 3] != 0) continue;
                table[at * 4] = static_cast<std::uint32_t>(places[k].x); table[at * 4 + 1] = static_cast<std::uint32_t>(places[k].z);
                table[at * 4 + 2] = first; table[at * 4 + 3] = static_cast<std::uint32_t>(end - k);
                placed = true;
            }
            k = end;
        }
        if (placed) break;
    }
    std::vector<std::uint32_t> words(kPatchHead, 0);
    words[0] = static_cast<std::uint32_t>(table.size() / 4) - 1;
    words[1] = static_cast<std::uint32_t>(words.size());
    words.insert(words.end(), table.begin(), table.end());
    words[2] = static_cast<std::uint32_t>(words.size());
    words.insert(words.end(), list.begin(), list.end());
    words[3] = static_cast<std::uint32_t>(words.size());
    words.insert(words.end(), pieces.begin(), pieces.end());
    words[4] = static_cast<std::uint32_t>(words.size());
    words.insert(words.end(), records.begin(), records.end());
    words[5] = std::bit_cast<std::uint32_t>(anchor[0]); words[6] = std::bit_cast<std::uint32_t>(anchor[1]); words[7] = bits(1.0f / kCell);
    words.resize((words.size() + 3) & ~std::size_t{3}, 0);
    rhi::BufferDesc bd;
    bd.size = words.size() * 4;
    bd.usage = rhi::BufferUsage::Storage | rhi::BufferUsage::Bindless;
    bd.name = "terrain-patches";
    buffer = dev.create_buffer(bd, {reinterpret_cast<const std::uint8_t*>(words.data()), words.size() * 4});
    if (!buffer.valid()) { core::emit(core::Severity::Warning, "terrain", "the ground patches' buffer was not made: they are not drawn"); release(dev); return false; }
    index = dev.bindless_index(buffer) + 1u;
    bytes = bd.size;
    return true;
}

}  // namespace jage::terrain::detail
