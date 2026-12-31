// A tile's apron: two samples beyond each edge, copied from the neighbours (manual 42, "Apron").
#include <algorithm>
#include <array>
#include <cstring>

#include "jage/physics/physics.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/scene/terrain.hpp"
#include "jage/terrain/files_behind.hpp"
#include "jage/terrain/terrain.hpp"
#include "jage/terrain/edit.hpp"

namespace jage::terrain {

namespace {

std::uint32_t slot(std::uint32_t v, std::uint32_t s) noexcept { return v <= 2 ? v : 3 + (v - (s - 3)); }
bool edge(std::uint32_t v, std::uint32_t s) noexcept { return v <= 2 || v + 3 >= s; }

}  // namespace

void TileEdges::read(std::span<const float> heights, std::uint32_t s) {
    samples = s;
    cols.assign(6 * static_cast<std::size_t>(s), 0.0f);
    rows.assign(6 * static_cast<std::size_t>(s), 0.0f);
    const std::uint32_t at[6] = {0, 1, 2, s - 3, s - 2, s - 1};
    for (std::uint32_t k = 0; k < 6; ++k)
        for (std::uint32_t i = 0; i < s; ++i) {
            cols[k * s + i] = heights[static_cast<std::size_t>(i) * s + at[k]];
            rows[k * s + i] = heights[static_cast<std::size_t>(at[k]) * s + i];
        }
}

float TileEdges::at(std::uint32_t x, std::uint32_t z) const noexcept {
    return edge(x, samples) ? cols[slot(x, samples) * samples + z] : rows[slot(z, samples) * samples + x];
}

void apron_ring(const TileEdges& own, const TileEdges* const (&neighbours)[9], std::vector<float>& ring) {
    const std::int64_t s = own.samples, a = kApron, m = s + 2 * a;
    ring.clear();
    ring.reserve(static_cast<std::size_t>(m * m - s * s));
    // the sample a tile holds at a position of the (s + 4)^2 grid: the tile itself or any neighbour whose samples cover it
    const auto held = [&](std::int64_t x, std::int64_t z, float& v) {
        if (x < -a || z < -a || x >= s + a || z >= s + a) return false;
        for (std::int64_t oz = -1; oz <= 1; ++oz)
            for (std::int64_t ox = -1; ox <= 1; ++ox) {
                const std::int64_t px = x - ox * (s - 1), pz = z - oz * (s - 1);
                if (px < 0 || pz < 0 || px >= s || pz >= s) continue;
                const TileEdges* n = ox == 0 && oz == 0 ? &own : neighbours[(oz + 1) * 3 + ox + 1];
                if (n == nullptr || n->samples != own.samples) continue;
                v = n->at(static_cast<std::uint32_t>(px), static_cast<std::uint32_t>(pz));
                return true;
            }
        return false;
    };
    // where no tile holds a position, the nearest held one along z, else along x, else diagonally: a rule of the world position alone,
    // so every tile whose shape reaches it copies the same value (the world edge clamps by it too)
    static constexpr std::int8_t kNear[16][2] = {{-1, -1}, {-1, 1}, {1, -1}, {1, 1}, {-2, -1}, {-2, 1}, {-1, -2}, {-1, 2}, {1, -2}, {1, 2}, {2, -1}, {2, 1}, {-2, -2}, {-2, 2}, {2, -2}, {2, 2}};
    for (std::int64_t j = 0; j < m; ++j)
        for (std::int64_t i = 0; i < m; ++i) {
            const std::int64_t x = i - a, z = j - a;
            if (x >= 0 && x < s && z >= 0 && z < s) continue;
            float v = 0;
            bool found = held(x, z, v);
            for (std::int64_t d = 1; d <= 2 && !found; ++d) found = held(x, z - d, v) || held(x, z + d, v);
            for (std::int64_t d = 1; d <= 2 && !found; ++d) found = held(x - d, z, v) || held(x + d, z, v);
            for (std::size_t k = 0; k < 16 && !found; ++k) found = held(x + kNear[k][1], z + kNear[k][0], v);
            if (!found) v = own.at(static_cast<std::uint32_t>(std::clamp<std::int64_t>(x, 0, s - 1)), static_cast<std::uint32_t>(std::clamp<std::int64_t>(z, 0, s - 1)));
            ring.push_back(v);
        }
}

void with_apron(std::span<const float> heights, std::uint32_t samples, std::span<const float> ring, std::vector<float>& out) {
    const std::uint32_t m = samples + 2 * kApron;
    out.resize(static_cast<std::size_t>(m) * m);
    std::size_t r = 0;
    for (std::uint32_t j = 0; j < m; ++j) {
        const bool inside = j >= kApron && j < samples + kApron;
        float* row = out.data() + static_cast<std::size_t>(j) * m;
        if (!inside) { std::memcpy(row, ring.data() + r, m * sizeof(float)); r += m; continue; }
        std::memcpy(row, ring.data() + r, kApron * sizeof(float));
        std::memcpy(row + kApron, heights.data() + static_cast<std::size_t>(j - kApron) * samples, samples * sizeof(float));
        std::memcpy(row + kApron + samples, ring.data() + r + kApron, kApron * sizeof(float));
        r += 2 * kApron;
    }
}

core::Sha256 apron_digest(std::span<const float> ring) {
    return core::sha256(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(ring.data()), ring.size() * sizeof(float)));
}

core::Sha256 apron_digest(std::span<const float> ring, std::span<const std::uint8_t> no_collision) {
    if (no_collision.empty()) return apron_digest(ring);
    core::Sha256Stream s;
    s.update(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(ring.data()), ring.size() * sizeof(float)));
    s.update(no_collision);
    return s.finish();
}

bool apron_holes(std::string_view chunks_dir, const scene::WorldGrid& grid, std::uint32_t x, std::uint32_t z, std::uint32_t samples, std::vector<std::uint8_t>& ring, std::string& error, const platform::ResolvedRoot* root) {
    ring.clear();
    std::vector<std::uint8_t> files[9];
    std::span<const std::uint8_t> neighbours[9];
    std::vector<std::uint8_t> cut;
    for (int dz = -1; dz <= 1; ++dz)
        for (int dx = -1; dx <= 1; ++dx) {
            const std::int64_t nx = static_cast<std::int64_t>(x) + dx, nz = static_cast<std::int64_t>(z) + dz;
            if ((dx == 0 && dz == 0) || nx < 0 || nz < 0 || nx >= grid.count_x || nz >= grid.count_z) continue;
            const int k = (dz + 1) * 3 + dx + 1;
            const std::string key = grid.key_of(static_cast<std::uint32_t>(nx), static_cast<std::uint32_t>(nz));
            // a chunk without a tile has no quads, as for the validator
            std::string tile, holes;
            if (!platform::checked_child(root, chunks_dir, key + "/" + std::string(scene::kTerrainFile), tile, error) || !platform::checked_child(root, chunks_dir, key + "/" + std::string(scene::kHolesFile), holes, error)) return false;
            if (!platform::exists(tile) || !read_tile_file(holes, files[k])) continue;
            std::uint32_t count = 0;
            if (!scene::check_holes(files[k], samples - 1, cut, count, error)) { error = key + ": " + std::string(scene::kHolesFile) + ": " + error; return false; }
            neighbours[k] = std::span<const std::uint8_t>(files[k]).last((static_cast<std::size_t>(samples - 1) * (samples - 1) + 7) / 8);
        }
    physics::terrain_apron_holes(samples, neighbours, ring);
    return true;
}

void field_paint(std::span<const std::uint8_t> surface, std::uint32_t samples, std::vector<std::uint8_t>& out) {
    out.clear();
    const std::int64_t wide = static_cast<std::int64_t>(samples) + 1, n = static_cast<std::int64_t>(samples) + 2 * kApron - 1;
    if (samples < 4 || surface.size() != static_cast<std::size_t>(wide * wide)) return;
    out.resize(static_cast<std::size_t>(n * n));
    for (std::int64_t zz = 0; zz < n; ++zz)
        for (std::int64_t xx = 0; xx < n; ++xx) {
            const std::int64_t sx = std::clamp<std::int64_t>(xx - static_cast<std::int64_t>(kApron) + 1, 0, wide - 1), sz = std::clamp<std::int64_t>(zz - static_cast<std::int64_t>(kApron) + 1, 0, wide - 1);
            const std::uint8_t v = surface[static_cast<std::size_t>(sz * wide + sx)];
            out[static_cast<std::size_t>(zz * n + xx)] = v == kCutQuad ? std::uint8_t{0} : v;
        }
}

bool apron_paint(std::string_view chunks_dir, const scene::WorldGrid& grid, std::uint32_t x, std::uint32_t z, std::uint32_t samples, std::vector<std::uint8_t>& out, std::string& error, const platform::ResolvedRoot* root) {
    out.clear();
    if (samples < 4) return true;
    const std::uint32_t q = samples - 1;
    struct Files { std::vector<std::uint8_t> paint, holes, cut; std::uint32_t count = 0; };
    std::array<Files, 9> files;
    std::array<TileSurface, 9> surfaces{};
    bool any = false;
    // the tile, then its neighbours in SurfaceNeighbours order
    static constexpr int kOffsets[9][2] = {{0, 0}, {-1, 0}, {1, 0}, {0, -1}, {0, 1}, {-1, -1}, {1, -1}, {-1, 1}, {1, 1}};
    for (std::size_t k = 0; k < 9; ++k) {
        const std::int64_t nx = static_cast<std::int64_t>(x) + kOffsets[k][0], nz = static_cast<std::int64_t>(z) + kOffsets[k][1];
        if (nx < 0 || nz < 0 || nx >= grid.count_x || nz >= grid.count_z) continue;
        const std::string key = grid.key_of(static_cast<std::uint32_t>(nx), static_cast<std::uint32_t>(nz));
        std::string tile, paint, holes;
        if (!platform::checked_child(root, chunks_dir, key + "/" + std::string(scene::kTerrainFile), tile, error) || !platform::checked_child(root, chunks_dir, key + "/" + std::string(scene::kPaintFile), paint, error) ||
            !platform::checked_child(root, chunks_dir, key + "/" + std::string(scene::kHolesFile), holes, error))
            return false;
        if (!platform::exists(tile)) continue;
        surfaces[k].present = true;
        if (read_tile_file(paint, files[k].paint)) {
            std::span<const std::uint8_t> indices;
            if (!scene::check_paint(files[k].paint, q, 0, indices, error)) { error = key + ": " + std::string(scene::kPaintFile) + ": " + error; return false; }
            surfaces[k].paint = indices;
            any = true;
        }
        if (read_tile_file(holes, files[k].holes)) {
            if (!scene::check_holes(files[k].holes, q, files[k].cut, files[k].count, error)) { error = key + ": " + std::string(scene::kHolesFile) + ": " + error; return false; }
            surfaces[k].cut = files[k].cut;
        }
    }
    if (!any) return true;
    SurfaceNeighbours neighbours{};
    for (std::size_t k = 0; k < 8; ++k) neighbours[k] = surfaces[k + 1];
    std::vector<std::uint8_t> quads;
    if (!surface_quads(surfaces[0], neighbours, q, quads, error)) return false;
    field_paint(quads, samples, out);
    return true;
}

bool apron_heights(std::string_view chunks_dir, const scene::WorldGrid& grid, std::uint32_t x, std::uint32_t z, std::span<const float> heights, std::uint32_t samples, std::vector<float>& out,
                   core::Sha256& digest, std::string& error, const platform::ResolvedRoot* root, const scene::WorldTerrain* bake) {
    std::string own_dir;
    if (!platform::checked_child(root, chunks_dir, grid.key_of(x, z), own_dir, error)) return false;
    std::vector<float> composed(heights.begin(), heights.end());
    if (!compose_heights(own_dir, samples, composed, error, root, bake)) return false;
    TileEdges own;
    own.read(composed, samples);
    TileEdges edges[9];
    const TileEdges* neighbours[9] = {};
    std::vector<std::uint8_t> bytes;
    for (int dz = -1; dz <= 1; ++dz)
        for (int dx = -1; dx <= 1; ++dx) {
            const std::int64_t nx = static_cast<std::int64_t>(x) + dx, nz = static_cast<std::int64_t>(z) + dz;
            if ((dx == 0 && dz == 0) || nx < 0 || nz < 0 || nx >= grid.count_x || nz >= grid.count_z) continue;
            const std::string key = grid.key_of(static_cast<std::uint32_t>(nx), static_cast<std::uint32_t>(nz));
            std::string file;
            if (!platform::checked_child(root, chunks_dir, key + "/" + std::string(scene::kTerrainFile), file, error)) return false;
            if (!platform::read_file(file, bytes)) continue;
            scene::HeightsHead head;
            if (!scene::check_heights(bytes, head, error)) { error = key + ": " + std::string(scene::kTerrainFile) + ": " + error; return false; }
            if (head.samples != samples) { error = key + ": " + std::to_string(head.samples) + " samples per axis beside a tile of " + std::to_string(samples); return false; }
            const int k = (dz + 1) * 3 + dx + 1;
            std::vector<float> values(static_cast<std::size_t>(samples) * samples);
            std::memcpy(values.data(), bytes.data() + sizeof head, values.size() * sizeof(float));
            if (!compose_heights(platform::parent_path(file), samples, values, error, root, bake)) return false;
            edges[k].read(values, samples);
            neighbours[k] = &edges[k];
        }
    std::vector<float> ring;
    apron_ring(own, neighbours, ring);
    digest = apron_digest(ring);
    with_apron(composed, samples, ring, out);
    return true;
}

}  // namespace jage::terrain
