// The terrain renderer's CPU side (manual 15, "Terrain"): the bake with its apron, the surface map, the node pyramid, the LOD ranges,
// the selection, the vertex model, the world tiles of the harness.
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>

#include "jage/core/diagnostics.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/scene/synthetic.hpp"
#include "jage/terrain/edit.hpp"
#include "jage/terrain/files_behind.hpp"
#include "jage/terrain/render.hpp"
#include "jage/terrain/terrain.hpp"

namespace jage::terrain {

std::atomic<std::uint64_t>& render_tile_bytes() noexcept {
    static constinit std::atomic<std::uint64_t> bytes{0};
    return bytes;
}
JAGE_MEMORY_POOL("terrain-tiles", "terrain", "the heights, height pyramids and surfaces of the terrain's tiles on the processor", core::MemoryKind::Heap,
                 []() noexcept -> std::uint64_t { return render_tile_bytes().load(std::memory_order_relaxed); });

bool tile_levels(std::uint32_t samples, std::uint32_t& levels, std::string& error) {
    const std::uint32_t quads = samples > 1 ? samples - 1 : 0;
    if (quads < kPatchQuads || quads % kPatchQuads != 0 || !std::has_single_bit(quads / kPatchQuads)) {
        error = "the terrain draws tiles whose quads per axis are " + std::to_string(kPatchQuads) + " times a power of two (9, 17, 33, ... 513, 1025 samples); this world has " + std::to_string(samples);
        return false;
    }
    levels = std::min(static_cast<std::uint32_t>(std::countr_zero(quads / kPatchQuads)) + 1u, kMaxLevels);
    return true;
}

namespace {
// the node pyramid from the codes: level 0 from the samples (edges included), each level above from its four children
// The node heights over the samples (x0, z0) to (x1, z1) of the tile, both included: level 0 from the codes, each level above from its children.
void node_heights(const scene::WorldTerrain& t, RenderTile& out, std::uint32_t x0, std::uint32_t z0, std::uint32_t x1, std::uint32_t z1) noexcept {
    const std::uint32_t n0 = out.nodes(0);
    // a node's far edge belongs to its neighbour as well
    std::uint32_t ax = (x0 == 0 ? 0 : (x0 - 1) / kPatchQuads), az = (z0 == 0 ? 0 : (z0 - 1) / kPatchQuads);
    std::uint32_t bx = std::min(x1 / kPatchQuads, n0 - 1), bz = std::min(z1 / kPatchQuads, n0 - 1);
    for (std::uint32_t nz = az; nz <= bz; ++nz)
        for (std::uint32_t nx = ax; nx <= bx; ++nx) {
            std::uint16_t lo = 0xFFFF, hi = 0;
            for (std::uint32_t z = nz * kPatchQuads; z <= (nz + 1) * kPatchQuads; ++z)
                for (std::uint32_t x = nx * kPatchQuads; x <= (nx + 1) * kPatchQuads; ++x) { const std::uint16_t c = out.code(static_cast<int>(x), static_cast<int>(z)); lo = std::min(lo, c); hi = std::max(hi, c); }
            out.lo[nz * n0 + nx] = code_height(t, lo);
            out.hi[nz * n0 + nx] = code_height(t, hi);
        }
    for (std::uint32_t l = 1; l < out.levels; ++l) {
        const std::uint32_t nl = out.nodes(l), nc = out.nodes(l - 1);
        ax /= 2; az /= 2; bx /= 2; bz /= 2;
        for (std::uint32_t nz = az; nz <= bz; ++nz)
            for (std::uint32_t nx = ax; nx <= bx; ++nx) {
                float lo = std::numeric_limits<float>::max(), hi = -lo;
                for (std::uint32_t q = 0; q < 4; ++q) {
                    const std::uint32_t c = out.level_first[l - 1] + (nz * 2 + (q >> 1)) * nc + nx * 2 + (q & 1);
                    lo = std::min(lo, out.lo[c]); hi = std::max(hi, out.hi[c]);
                }
                out.lo[out.level_first[l] + nz * nl + nx] = lo;
                out.hi[out.level_first[l] + nz * nl + nx] = hi;
            }
    }
}

void node_pyramid(const scene::WorldTerrain& t, RenderTile& out) {
    std::uint32_t first = 0;
    for (std::uint32_t l = 0; l < out.levels; ++l) { out.level_first[l] = first; first += out.nodes(l) * out.nodes(l); }
    out.lo.assign(first, 0.0f);
    out.hi.assign(first, 0.0f);
    node_heights(t, out, 0, 0, out.samples - 1, out.samples - 1);
}

// a node holds a cut quad of its own tile: level 0 from the quads, each level above from its four children
void cut_pyramid(RenderTile& out) {
    const std::uint32_t q = out.samples - 1;
    const std::size_t stride = static_cast<std::size_t>(q) + 2;
    out.cut_quads = 0;
    for (std::size_t z = 1; z <= q; ++z)
        for (std::size_t x = 1; x <= q; ++x) if (out.surface[z * stride + x] == kCutQuad) ++out.cut_quads;
    out.node_cut.assign(out.lo.size(), 0);
    const std::uint32_t n0 = out.nodes(0);
    for (std::uint32_t nz = 0; nz < n0; ++nz)
        for (std::uint32_t nx = 0; nx < n0; ++nx) {
            std::uint8_t cut = 0;
            for (std::uint32_t z = nz * kPatchQuads; z < (nz + 1) * kPatchQuads && cut == 0; ++z)
                for (std::uint32_t x = nx * kPatchQuads; x < (nx + 1) * kPatchQuads; ++x) if (out.quad(static_cast<int>(x), static_cast<int>(z)) == kCutQuad) { cut = 1; break; }
            out.node_cut[nz * n0 + nx] = cut;
        }
    for (std::uint32_t l = 1; l < out.levels; ++l) {
        const std::uint32_t nl = out.nodes(l), nc = out.nodes(l - 1);
        for (std::uint32_t nz = 0; nz < nl; ++nz)
            for (std::uint32_t nx = 0; nx < nl; ++nx) {
                std::uint8_t cut = 0;
                for (std::uint32_t k = 0; k < 4; ++k) cut |= out.node_cut[out.level_first[l - 1] + (nz * 2 + (k >> 1)) * nc + nx * 2 + (k & 1)];
                out.node_cut[out.level_first[l] + nz * nl + nx] = cut;
            }
    }
}
}  // namespace

bool bake_tile(const scene::WorldTerrain& t, std::uint32_t cx, std::uint32_t cz, std::span<const float> heights, const Neighbours& neighbours, RenderTile& out, std::string& error) {
    const std::uint32_t n = t.samples;
    if (heights.size() != static_cast<std::size_t>(n) * n) { error = "a tile of " + std::to_string(heights.size()) + " heights, the world has " + std::to_string(n) + " x " + std::to_string(n); return false; }
    out = RenderTile{};
    if (!tile_levels(n, out.levels, error)) return false;
    out.cx = cx; out.cz = cz; out.samples = n;
    // the apron by the world position of each sample, the rule the physics apron takes (manual 42, "Apron")
    static constexpr int kIndex[3][3] = {{4, 2, 5}, {0, -1, 1}, {6, 3, 7}};
    TileEdges own, edges[8];
    own.read(heights, n);
    const TileEdges* around[9] = {};
    for (int oz = -1; oz <= 1; ++oz)
        for (int ox = -1; ox <= 1; ++ox) {
            if (ox == 0 && oz == 0) continue;
            const std::size_t k = static_cast<std::size_t>(kIndex[oz + 1][ox + 1]);
            if (neighbours[k].size() != heights.size()) continue;
            edges[k].read(neighbours[k], n);
            around[(oz + 1) * 3 + ox + 1] = &edges[k];
        }
    std::vector<float> ring, wide;
    apron_ring(own, around, ring);
    with_apron(heights, n, ring, wide);
    const std::size_t stride = static_cast<std::size_t>(n) + 2, m = static_cast<std::size_t>(n) + 2 * kApron, skip = kApron - 1;
    out.codes.resize(stride * stride);
    for (std::size_t z = 0; z < stride; ++z)
        for (std::size_t x = 0; x < stride; ++x) out.codes[z * stride + x] = height_code(t, wide[(z + skip) * m + x + skip]);
    node_pyramid(t, out);
    return true;
}

bool bake_surface(const TileSurface& own, const SurfaceNeighbours& neighbours, RenderTile& out, std::string& error) {
    const std::uint32_t q = out.samples - 1;
    if (out.levels == 0) { error = "bake_surface takes a tile bake_tile made"; return false; }
    if (!surface_quads(own, neighbours, q, out.surface, error) || !surface_blend(own, neighbours, q, out.blend, error)) return false;
    cut_pyramid(out);
    out.count();
    return true;
}

bool tile_from_codes(const scene::WorldTerrain& t, std::uint32_t cx, std::uint32_t cz, std::span<const std::uint16_t> codes, std::uint32_t apron, std::span<const std::uint8_t> quads, RenderTile& out,
                     std::string& error, std::span<const std::uint16_t> blend) {
    const std::uint32_t n = t.samples, wide = n + 2 * apron, side = n + 2;
    if (apron == 0 || codes.size() != static_cast<std::size_t>(wide) * wide) { error = "a tile's codes of " + std::to_string(codes.size()) + " samples, not (" + std::to_string(n) + " + 2 x " + std::to_string(apron) + ")^2"; return false; }
    if (quads.size() != static_cast<std::size_t>(n + 1) * (n + 1)) { error = "a tile's surface map of " + std::to_string(quads.size()) + " quads, not " + std::to_string(n + 1) + "^2"; return false; }
    if (!blend.empty() && blend.size() != quads.size()) { error = "a tile's second layers of " + std::to_string(blend.size()) + " quads, not " + std::to_string(quads.size()); return false; }
    out = RenderTile{};
    if (!tile_levels(n, out.levels, error)) return false;
    out.cx = cx; out.cz = cz; out.samples = n;
    // the inner ring of the apron and the tile
    out.codes.resize(static_cast<std::size_t>(side) * side);
    const std::size_t skip = apron - 1;
    for (std::size_t z = 0; z < side; ++z) std::memcpy(out.codes.data() + z * side, codes.data() + (z + skip) * wide + skip, side * sizeof(std::uint16_t));
    node_pyramid(t, out);
    out.surface.assign(quads.begin(), quads.end());
    out.blend.assign(blend.begin(), blend.end());
    out.node_cut.assign(out.lo.size(), 0);
    cut_pyramid(out);
    out.count();
    return true;
}

void update_tile_codes(const scene::WorldTerrain& t, const TileRect& rect, std::span<const std::uint16_t> codes, std::uint32_t apron, RenderTile& tile) noexcept {
    const std::int32_t n = static_cast<std::int32_t>(tile.samples), side = n + 2, a = static_cast<std::int32_t>(apron), wide = n + 2 * a;
    if (a < 1 || codes.size() != static_cast<std::size_t>(wide) * static_cast<std::size_t>(wide)) return;
    const std::int32_t x0 = std::max(rect.x0, -1), z0 = std::max(rect.z0, -1), x1 = std::min(rect.x1, n), z1 = std::min(rect.z1, n);
    if (x0 > x1 || z0 > z1) return;
    for (std::int32_t z = z0; z <= z1; ++z)
        std::memcpy(tile.codes.data() + static_cast<std::size_t>(z + 1) * static_cast<std::size_t>(side) + static_cast<std::size_t>(x0 + 1),
                    codes.data() + static_cast<std::size_t>(z + a) * static_cast<std::size_t>(wide) + static_cast<std::size_t>(x0 + a), static_cast<std::size_t>(x1 - x0 + 1) * sizeof(std::uint16_t));
    const auto inside = [n](std::int32_t v) { return static_cast<std::uint32_t>(std::clamp(v, 0, n - 1)); };
    if (x1 >= 0 && z1 >= 0 && x0 < n && z0 < n) node_heights(t, tile, inside(x0), inside(z0), inside(x1), inside(z1));
}

void update_tile_surface(const TileRect& rect, std::span<const std::uint8_t> quads, RenderTile& tile, std::span<const std::uint16_t> blend) noexcept {
    const std::int32_t q = static_cast<std::int32_t>(tile.samples) - 1, side = q + 2;
    const std::size_t count = static_cast<std::size_t>(side) * static_cast<std::size_t>(side);
    const std::int32_t x0 = std::max(rect.x0, -1), z0 = std::max(rect.z0, -1), x1 = std::min(rect.x1, q), z1 = std::min(rect.z1, q);
    if (quads.size() != count || x0 > x1 || z0 > z1) return;
    if (tile.surface.size() != count) tile.surface.assign(count, 0);
    if (blend.size() == count && tile.blend.size() != count) tile.blend.assign(count, 0);
    bool cuts = false;
    for (std::int32_t z = z0; z <= z1; ++z) {
        const std::size_t at = static_cast<std::size_t>(z + 1) * static_cast<std::size_t>(side) + static_cast<std::size_t>(x0 + 1), width = static_cast<std::size_t>(x1 - x0 + 1);
        for (std::size_t i = at; i < at + width; ++i) cuts = cuts || (tile.surface[i] == kCutQuad) != (quads[i] == kCutQuad);
        std::memcpy(tile.surface.data() + at, quads.data() + at, width);
        if (blend.size() == count) std::copy_n(blend.begin() + static_cast<std::ptrdiff_t>(at), width, tile.blend.begin() + static_cast<std::ptrdiff_t>(at));
        else if (!tile.blend.empty()) std::fill_n(tile.blend.begin() + static_cast<std::ptrdiff_t>(at), width, std::uint16_t{0});
    }
    if (cuts) cut_pyramid(tile);
}

std::uint64_t tile_upload_bytes(std::uint32_t samples) noexcept {
    return static_cast<std::uint64_t>(samples + 2) * (samples + 2) * 2u + static_cast<std::uint64_t>(samples + 1) * (samples + 1);
}

schema::Vec3 sample_normal(const RenderTile& tile, float quantum, float spacing, int x, int z) noexcept {
    const int dx = static_cast<int>(tile.code(x - 1, z)) - static_cast<int>(tile.code(x + 1, z));
    const int dz = static_cast<int>(tile.code(x, z - 1)) - static_cast<int>(tile.code(x, z + 1));
    return {static_cast<float>(dx) * quantum, spacing + spacing, static_cast<float>(dz) * quantum};
}

LodRanges lod_ranges(float lod_distance, std::uint32_t levels, bool lod, bool morph_top, bool below) {
    LodRanges r;
    r.levels = std::min(levels, kMaxLevels);
    r.lod = lod;
    constexpr float kNever = 3.0e38f;
    for (std::uint32_t l = 0; l < kMaxLevels; ++l) {
        r.range[l] = std::ldexp(lod_distance, static_cast<int>(l));
        const float prev = l == 0 ? (below ? r.range[0] * 0.5f : 0.0f) : r.range[l - 1];
        r.morph_end[l] = r.range[l] * kMorphMargin;
        r.morph_start[l] = prev + (1.0f - kMorphShare) * (r.range[l] - prev);
        // the coarsest level has nothing to morph into, nor has any level without the LOD
        if (!lod || (l + 1 >= r.levels && !morph_top)) { r.morph_start[l] = kNever; r.morph_end[l] = kNever; }
    }
    return r;
}

SampleFrame sample_frame_world(const scene::WorldTerrain& t, const scene::WorldGrid& g, const core::Vec3d& render_origin) {
    SampleFrame f;
    const double spacing = static_cast<double>(static_cast<float>(g.cell) / static_cast<float>(t.samples - 1));
    f.spacing = static_cast<float>(spacing);
    f.quantum = static_cast<float>(t.quantum);
    f.base = static_cast<float>(t.base - render_origin.y);
    f.height_shift = static_cast<float>(-render_origin.y);
    const double ox = std::round((render_origin.x - g.origin_x) / spacing), oz = std::round((render_origin.z - g.origin_z) / spacing);
    f.origin_x = static_cast<std::int32_t>(ox);
    f.origin_z = static_cast<std::int32_t>(oz);
    f.offset_x = static_cast<float>(g.origin_x + ox * spacing - render_origin.x);
    f.offset_z = static_cast<float>(g.origin_z + oz * spacing - render_origin.z);
    return f;
}

SampleFrame sample_frame(const scene::WorldTerrain& t, const scene::WorldGrid& g, const schema::Vec3& render_origin) {
    return sample_frame_world(t, g, core::Vec3d{static_cast<double>(render_origin.x), static_cast<double>(render_origin.y), static_cast<double>(render_origin.z)});
}

namespace {
struct Selector {
    const SampleFrame& f;
    const LodRanges& r;
    schema::Vec3 cam;
    std::vector<TerrainNode>& out;
    const FarCover* cover = nullptr;
    std::uint32_t clamped = 0;
    std::uint32_t flat = 0;  // without the LOD: the level whose node is one near chunk
    // 2: every near chunk under the node draws (or lies past the grid), 1: some, 0: none
    int covered(const RenderTile& t, std::uint32_t level, std::uint32_t nx, std::uint32_t nz) const {
        const std::uint32_t span = kPatchQuads << level, cs = cover->chunk_samples;
        const std::uint32_t gx = t.cx * (t.samples - 1) + nx * span, gz = t.cz * (t.samples - 1) + nz * span;
        std::uint32_t yes = 0, all = 0;
        for (std::uint32_t z = gz / cs; z <= (gz + span - 1) / cs; ++z)
            for (std::uint32_t x = gx / cs; x <= (gx + span - 1) / cs; ++x, ++all)
                if (x >= cover->count_x || z >= cover->count_z || (*cover->drawn)[static_cast<std::size_t>(z) * cover->count_x + x] != 0) ++yes;
        return yes == 0 ? 0 : yes == all ? 2 : 1;
    }
    float x_of(std::int32_t global) const { return static_cast<float>(global - f.origin_x) * f.spacing + f.offset_x; }
    float z_of(std::int32_t global) const { return static_cast<float>(global - f.origin_z) * f.spacing + f.offset_z; }
    TerrainNode node(const RenderTile& t, std::uint32_t slot, std::uint32_t level, std::uint32_t nx, std::uint32_t nz) const {
        TerrainNode n;
        n.slot = slot; n.level = level;
        n.chunk_x = static_cast<std::int32_t>(t.cx * (t.samples - 1)); n.chunk_z = static_cast<std::int32_t>(t.cz * (t.samples - 1));
        const std::uint32_t span = kPatchQuads << level;
        n.local_x = nx * span; n.local_z = nz * span;
        const std::uint32_t i = t.level_first[level] + nz * t.nodes(level) + nx;
        n.lo = {x_of(n.chunk_x + static_cast<std::int32_t>(n.local_x)), t.lo[i] + f.height_shift, z_of(n.chunk_z + static_cast<std::int32_t>(n.local_z))};
        n.hi = {x_of(n.chunk_x + static_cast<std::int32_t>(n.local_x + span)), t.hi[i] + f.height_shift, z_of(n.chunk_z + static_cast<std::int32_t>(n.local_z + span))};
        n.cut = i < t.node_cut.size() && t.node_cut[i] != 0;
        return n;
    }
    bool reaches(const TerrainNode& n, float radius) const {
        const float dx = std::max({n.lo.x - cam.x, 0.0f, cam.x - n.hi.x}), dy = std::max({n.lo.y - cam.y, 0.0f, cam.y - n.hi.y}), dz = std::max({n.lo.z - cam.z, 0.0f, cam.z - n.hi.z});
        return dx * dx + dy * dy + dz * dz <= radius * radius;
    }
    // Strugar's selection: a node outside its own range is left to its parent, which draws that quadrant at its own level;
    // under a cover a node the near terrain draws is skipped, one drawn in part splits, its children drawn whole
    bool select(const RenderTile& t, std::uint32_t slot, std::uint32_t level, std::uint32_t nx, std::uint32_t nz, bool forced = false) {
        TerrainNode n = node(t, slot, level, nx, nz);
        const int cov = cover != nullptr ? covered(t, level, nx, nz) : 0;
        if (cov == 2) return true;
        if (!r.lod) {
            if (level > flat) { for (std::uint32_t q = 0; q < 4; ++q) (void)select(t, slot, level - 1, nx * 2 + (q & 1), nz * 2 + (q >> 1), true); }
            else out.push_back(n);
            return true;
        }
        if (!forced && level + 1 < t.levels && !reaches(n, r.range[level])) return false;
        if (cov == 1 && level > 0) {
            for (std::uint32_t q = 0; q < 4; ++q) (void)select(t, slot, level - 1, nx * 2 + (q & 1), nz * 2 + (q >> 1), true);
            return true;
        }
        if (level == 0 || !reaches(n, r.range[level - 1])) {
            if (cover != nullptr && level == 0 && reaches(n, cover->finer)) ++clamped;
            out.push_back(n);
            return true;
        }
        std::uint32_t mask = 0;
        for (std::uint32_t q = 0; q < 4; ++q) if (!select(t, slot, level - 1, nx * 2 + (q & 1), nz * 2 + (q >> 1))) mask |= 1u << q;
        if (mask != 0) { n.mask = mask; out.push_back(n); }
        return true;
    }
};
}  // namespace

void select_nodes(std::span<const RenderTile* const> tiles, const SampleFrame& frame, const LodRanges& ranges, const schema::Vec3& camera, std::vector<TerrainNode>& out, const FarCover* cover,
                  std::uint32_t* clamped) {
    out.clear();
    Selector s{frame, ranges, camera, out};
    s.cover = cover;
    if (cover != nullptr && cover->chunk_samples >= kPatchQuads) s.flat = static_cast<std::uint32_t>(std::countr_zero(cover->chunk_samples / kPatchQuads));
    for (std::uint32_t slot = 0; slot < tiles.size(); ++slot) {
        const RenderTile* t = tiles[slot];
        if (t == nullptr || t->levels == 0) continue;
        const std::uint32_t top = std::min(t->levels, ranges.levels) - 1, n = t->nodes(top);
        for (std::uint32_t nz = 0; nz < n; ++nz)
            for (std::uint32_t nx = 0; nx < n; ++nx) {
                if (!ranges.lod && cover == nullptr) { out.push_back(s.node(*t, slot, top, nx, nz)); continue; }
                (void)s.select(*t, slot, top, nx, nz);
            }
    }
    if (clamped != nullptr) *clamped = s.clamped;
}

void select_uniform(std::span<const RenderTile* const> tiles, const SampleFrame& frame, std::uint32_t level, std::vector<TerrainNode>& out) {
    out.clear();
    const LodRanges ranges = lod_ranges(1, kMaxLevels, false);
    Selector s{frame, ranges, {}, out};
    for (std::uint32_t slot = 0; slot < tiles.size(); ++slot) {
        const RenderTile* t = tiles[slot];
        if (t == nullptr || t->levels == 0) continue;
        const std::uint32_t l = std::min(level, t->levels - 1), n = t->nodes(l);
        for (std::uint32_t nz = 0; nz < n; ++nz)
            for (std::uint32_t nx = 0; nx < n; ++nx) out.push_back(s.node(*t, slot, l, nx, nz));
    }
}

const TerrainNode* node_at(std::span<const TerrainNode> nodes, std::uint32_t slot, float x, float z) noexcept {
    for (const TerrainNode& n : nodes) {
        if (n.slot != slot || x < n.lo.x || x > n.hi.x || z < n.lo.z || z > n.hi.z) continue;
        const std::uint32_t q = (x > (n.lo.x + n.hi.x) * 0.5f ? 1u : 0u) + (z > (n.lo.z + n.hi.z) * 0.5f ? 2u : 0u);
        if ((n.mask >> q) & 1u) return &n;
    }
    return nullptr;
}

schema::Vec3 vertex_position(const RenderTile& tile, const TerrainNode& node, const SampleFrame& f, const LodRanges& ranges, const schema::Vec3& camera, std::uint32_t i, std::uint32_t j, std::uint32_t* steps) {
    const int step = 1 << node.level;
    int cx = static_cast<int>(node.local_x) + static_cast<int>(i) * step, cz = static_cast<int>(node.local_z) + static_cast<int>(j) * step;
    const auto height = [&](int x, int z) { return f.base + static_cast<float>(tile.code(x, z)) * f.quantum; };
    const auto rel_x = [&](int x) { return static_cast<float>(node.chunk_x + x - f.origin_x); };
    const auto rel_z = [&](int z) { return static_cast<float>(node.chunk_z + z - f.origin_z); };
    // the samples an odd vertex collapses through while each one morphs, up to the first that does not (the shader's chain)
    int chain_x[kMaxLevels], chain_z[kMaxLevels];
    float ks[kMaxLevels], hs[kMaxLevels];
    std::uint32_t n = 0;
    const std::uint32_t top = std::min(kMaxLevels, static_cast<std::uint32_t>(std::countr_zero(tile.samples - 1)));
    for (std::uint32_t l = node.level; ranges.lod && l < top; ++l) {
        const int ox = (cx >> l) & 1, oz = (cz >> l) & 1;
        if (ox == 0 && oz == 0) continue;
        const float h0 = height(cx, cz);
        const float dx = rel_x(cx) * f.spacing + f.offset_x - camera.x, dy = h0 - camera.y, dz = rel_z(cz) * f.spacing + f.offset_z - camera.z;
        const float d = std::sqrt(dx * dx + dy * dy + dz * dz);
        const float start = ranges.morph_start[l], end = ranges.morph_end[l];
        const float inv = end > start ? 1.0f / (end - start) : 0.0f;
        const float k = std::clamp((d - start) * inv, 0.0f, 1.0f);
        if (!(k > 0.0f)) break;
        chain_x[n] = cx; chain_z[n] = cz; ks[n] = k; hs[n] = h0; ++n;
        cx -= ox << l; cz -= oz << l;
    }
    if (steps != nullptr) *steps = n;
    float sx = rel_x(cx), sz = rel_z(cz), h = height(cx, cz);
    for (std::uint32_t m = n; m-- > 0;) {
        const float rx = rel_x(chain_x[m]), rz = rel_z(chain_z[m]), k = ks[m];
        if (k >= 1.0f) continue;
        sx = rx - (rx - sx) * k;
        sz = rz - (rz - sz) * k;
        h = hs[m] + (h - hs[m]) * k;
    }
    return {sx * f.spacing + f.offset_x, h, sz * f.spacing + f.offset_z};
}

bool WorldTiles::open(const scene::Project& project, std::string_view world, std::string& error) {
    const scene::DocumentEntry* entry = project.document(world);
    if (entry == nullptr || entry->kind != "world") { error = "no world named " + std::string(world) + " in project.json"; return false; }
    if (!project.scene_path(world, "", dir_, error)) return false;
    root_ = project.resolved_root();
    height_ = nullptr;
    quads_ = nullptr;
    scene::Document doc;
    std::vector<scene::Issue> issues;
    if (!project.load_document(world, doc, issues, error) || doc.kind() != scene::DocumentKind::World) { error = std::string(world) + " is not a world document"; return false; }
    if (!doc.terrain().set) { error = std::string(world) + " has no terrain block"; return false; }
    terrain_ = doc.terrain();
    grid_ = doc.grid();
    cached_.clear();
    std::uint32_t levels = 0;
    return tile_levels(terrain_.samples, levels, error);
}

bool WorldTiles::open_function(const scene::WorldTerrain& t, const scene::WorldGrid& g, HeightFn height, const void* user, std::string& error) {
    terrain_ = t;
    grid_ = g;
    height_ = height;
    user_ = user;
    quads_ = nullptr;
    dir_.clear();
    root_.reset();
    cached_.clear();
    std::uint32_t levels = 0;
    return tile_levels(terrain_.samples, levels, error);
}

namespace {
float generator_height(std::int64_t sx, std::int64_t sz, const void* user) { return scene::synthetic_terrain_height(sx, sz, *static_cast<const std::uint64_t*>(user)); }
std::uint8_t generator_paint(std::int64_t qx, std::int64_t qz, const void* user) {
    const WorldTiles& w = *static_cast<const WorldTiles*>(user);
    return scene::synthetic_terrain_paint(qx, qz, w.synthetic_seed(), w.synthetic_layers());
}
}  // namespace

bool WorldTiles::open_synthetic(std::uint32_t count_x, std::uint32_t count_z, std::uint32_t cell, std::uint32_t samples, std::uint64_t seed, std::string& error, std::uint32_t layers) {
    scene::WorldTerrain t;
    t.set = true;
    t.samples = samples;
    t.quantum = 1.0 / 1024.0;
    scene::WorldGrid g;
    g.cell = cell;
    g.count_x = count_x;
    g.count_z = count_z;
    for (std::uint32_t i = 0; i < layers; ++i) { char name[16]; std::snprintf(name, sizeof name, "layer-%03u", i); t.layers.emplace_back(name); }
    seed_ = seed;
    layers_ = layers;
    if (!open_function(t, g, &generator_height, &seed_, error)) return false;
    if (layers != 0) set_quads(&generator_paint, this);
    return true;
}

const std::vector<float>* WorldTiles::heights(std::uint32_t cx, std::uint32_t cz) {
    Cached* c = load(cx, cz);
    return c != nullptr && c->present ? &c->heights : nullptr;
}
const std::vector<std::uint8_t>* WorldTiles::quads(std::uint32_t cx, std::uint32_t cz) {
    Cached* c = load(cx, cz);
    return c != nullptr && c->present ? &c->quads : nullptr;
}

WorldTiles::Cached* WorldTiles::load(std::uint32_t cx, std::uint32_t cz) {
    if (cx >= grid_.count_x || cz >= grid_.count_z) return nullptr;
    ++clock_;
    for (Cached& c : cached_) if (c.cx == cx && c.cz == cz) { c.used = clock_; return &c; }
    Cached c{cx, cz, clock_, {}, {}, {}, false};
    std::vector<std::uint8_t> bytes;
    scene::HeightsHead head;
    std::string error;
    const std::string key = "chunks/" + grid_.key_of(cx, cz) + "/";
    std::string file;
    if (height_ == nullptr && !platform::checked_child(root_.get(), dir_, key + std::string(scene::kTerrainFile), file, error)) {
        core::emit(core::Severity::Warning, "terrain", "tile " + grid_.key_of(cx, cz) + " left flat: " + error);
        file.clear();
    }
    if (height_ != nullptr) {
        const std::uint32_t n = terrain_.samples;
        c.heights.resize(static_cast<std::size_t>(n) * n);
        const std::int64_t x0 = static_cast<std::int64_t>(cx) * (n - 1), z0 = static_cast<std::int64_t>(cz) * (n - 1);
        for (std::uint32_t z = 0; z < n; ++z)
            for (std::uint32_t x = 0; x < n; ++x) c.heights[static_cast<std::size_t>(z) * n + x] = height_(x0 + x, z0 + z, user_);
        c.present = true;
    } else if (platform::read_file(file, bytes) && scene::check_heights(bytes, head, error) && head.samples == terrain_.samples) {
        c.heights.resize(static_cast<std::size_t>(head.samples) * head.samples);
        std::memcpy(c.heights.data(), bytes.data() + sizeof(scene::HeightsHead), c.heights.size() * sizeof(float));
        if (!compose_heights(platform::parent_path(file), head.samples, c.heights, error, root_.get(), &terrain_)) core::emit(core::Severity::Warning, "terrain", "tile " + grid_.key_of(cx, cz) + " drawn without its sculpt layer: " + error);
        c.present = true;
    }
    // the quads: the world layer of each, kCutQuad where cut
    const std::uint32_t q = terrain_.samples - 1;
    c.quads.assign(static_cast<std::size_t>(q) * q, 0);
    if (c.present && blends_ != nullptr) {
        const std::int64_t x0 = static_cast<std::int64_t>(cx) * q, z0 = static_cast<std::int64_t>(cz) * q;
        c.blend.resize(c.quads.size());
        for (std::uint32_t z = 0; z < q; ++z)
            for (std::uint32_t x = 0; x < q; ++x) c.blend[static_cast<std::size_t>(z) * q + x] = blends_(x0 + x, z0 + z, blends_user_);
    }
    if (c.present && quads_ != nullptr) {
        const std::int64_t x0 = static_cast<std::int64_t>(cx) * q, z0 = static_cast<std::int64_t>(cz) * q;
        for (std::uint32_t z = 0; z < q; ++z)
            for (std::uint32_t x = 0; x < q; ++x) c.quads[static_cast<std::size_t>(z) * q + x] = quads_(x0 + x, z0 + z, quads_user_);
    } else if (c.present && height_ == nullptr) {
        std::string paint_path, holes_path, refused;
        const bool paint_ok = platform::checked_child(root_.get(), dir_, key + std::string(scene::kPaintFile), paint_path, refused);
        if (!paint_ok) core::emit(core::Severity::Warning, "terrain", "tile " + grid_.key_of(cx, cz) + " left unpainted: " + refused);
        const bool holes_ok = platform::checked_child(root_.get(), dir_, key + std::string(scene::kHolesFile), holes_path, refused);
        if (!holes_ok) core::emit(core::Severity::Warning, "terrain", "tile " + grid_.key_of(cx, cz) + " left without holes: " + refused);
        std::vector<std::uint8_t> paint_file, holes_file, cut;
        std::span<const std::uint8_t> paint;
        std::uint32_t cut_count = 0;
        std::string ignored;
        if (paint_ok && read_tile_file(paint_path, paint_file) && scene::check_paint(paint_file, q, static_cast<std::uint32_t>(terrain_.layers.size()), paint, ignored)) std::copy(paint.begin(), paint.end(), c.quads.begin());
        std::string blend_path;
        std::vector<std::uint8_t> blend_file;
        if (!platform::checked_child(root_.get(), dir_, key + std::string(scene::kBlendFile), blend_path, refused)) core::emit(core::Severity::Warning, "terrain", "tile " + grid_.key_of(cx, cz) + " left without its soft borders: " + refused);
        else if (read_tile_file(blend_path, blend_file) && !scene::check_blend(blend_file, q, static_cast<std::uint32_t>(terrain_.layers.size()), c.blend, ignored)) core::emit(core::Severity::Warning, "terrain", "tile " + grid_.key_of(cx, cz) + " left without its soft borders: " + ignored);
        if (holes_ok && read_tile_file(holes_path, holes_file) && scene::check_holes(holes_file, q, cut, cut_count, ignored))
            for (std::size_t i = 0; i < cut.size() && i < c.quads.size(); ++i) if (cut[i] != 0) c.quads[i] = kCutQuad;
    }
    if (cached_.size() >= std::max(cache, 9u)) {
        const auto oldest = std::min_element(cached_.begin(), cached_.end(), [](const Cached& a, const Cached& b) { return a.used < b.used; });
        *oldest = std::move(c);
        return &*oldest;
    }
    cached_.push_back(std::move(c));
    return &cached_.back();
}

bool WorldTiles::bake(std::uint32_t cx, std::uint32_t cz, RenderTile& out, std::string& error) {
    static constexpr int kDx[8] = {-1, 1, 0, 0, -1, 1, -1, 1}, kDz[8] = {0, 0, -1, 1, -1, -1, 1, 1};
    // the neighbours first: the eviction never drops the tile itself while it is read
    std::array<std::vector<float>, 8> copies;
    Neighbours nb{};
    for (int k = 0; k < 8; ++k) {
        const std::int64_t x = static_cast<std::int64_t>(cx) + kDx[k], z = static_cast<std::int64_t>(cz) + kDz[k];
        if (x < 0 || z < 0) continue;
        if (const std::vector<float>* h = heights(static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(z))) { copies[static_cast<std::size_t>(k)] = *h; nb[static_cast<std::size_t>(k)] = copies[static_cast<std::size_t>(k)]; }
    }
    std::array<std::vector<std::uint8_t>, 8> quad_copies;
    SurfaceNeighbours snb{};
    for (int k = 0; k < 8; ++k) {
        const std::int64_t x = static_cast<std::int64_t>(cx) + kDx[k], z = static_cast<std::int64_t>(cz) + kDz[k];
        if (x < 0 || z < 0) continue;
        if (const std::vector<std::uint8_t>* q = quads(static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(z))) { quad_copies[static_cast<std::size_t>(k)] = *q; snb[static_cast<std::size_t>(k)] = TileSurface{true, quad_copies[static_cast<std::size_t>(k)], {}}; }
    }
    std::array<std::vector<std::uint16_t>, 8> blend_copies;
    for (int k = 0; k < 8; ++k) {
        const std::int64_t x = static_cast<std::int64_t>(cx) + kDx[k], z = static_cast<std::int64_t>(cz) + kDz[k];
        if (x < 0 || z < 0 || !snb[static_cast<std::size_t>(k)].present) continue;
        if (const Cached* c = load(static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(z)); c != nullptr && !c->blend.empty()) { blend_copies[static_cast<std::size_t>(k)] = c->blend; snb[static_cast<std::size_t>(k)].blend = blend_copies[static_cast<std::size_t>(k)]; }
    }
    const std::vector<float>* own = heights(cx, cz);
    if (own == nullptr) { error = "chunk " + grid_.key_of(cx, cz) + " has no " + std::string(scene::kTerrainFile) + " of " + std::to_string(terrain_.samples) + " samples"; return false; }
    const std::vector<float> own_heights = *own;
    const std::vector<std::uint8_t> own_quads = *quads(cx, cz);
    const std::vector<std::uint16_t> own_blend = load(cx, cz)->blend;
    return bake_tile(terrain_, cx, cz, own_heights, nb, out, error) && bake_surface(TileSurface{true, own_quads, {}, own_blend}, snb, out, error);
}

}  // namespace jage::terrain
