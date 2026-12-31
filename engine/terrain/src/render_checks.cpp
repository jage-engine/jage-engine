// The acceptance checks of the terrain's drawing and layers (manual 15, "Terrain"): cracks at every border, twin tiles, normals, a grazing
// sun, the layer blend at the borders, holes in every pass.
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <tuple>

#include "jage/core/saturate.hpp"
#include "jage/core/hash.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/components.hpp"
#include "jage/terrain/render.hpp"
#include "jage/terrain/terrain.hpp"
#include "render_internal.hpp"

namespace jage::terrain {
namespace rn = renderer;

namespace {

constexpr std::int64_t kRidgeWall = 515;
constexpr float kRidgeEye = 470.0f, kRidgeEyeHeight = 250.0f;

bool covered(const std::vector<std::uint8_t>& px, std::size_t i) { return px[i * 4] != 255 || px[i * 4 + 1] != 0 || px[i * 4 + 2] != 255; }

// the levels both tiles show at a border point, from the renderer's own last selection
std::pair<int, int> levels_at(const TerrainRenderer& tr, std::uint32_t slot_f, std::uint32_t slot_c, const schema::Vec3& p, const schema::Vec3& toward_c, const schema::Vec3& origin) {
    const std::vector<TerrainNode>& nodes = tr.last_nodes();
    const float fx = p.x - origin.x - toward_c.x * 0.25f, fz = p.z - origin.z - toward_c.z * 0.25f;
    const float cx = p.x - origin.x + toward_c.x * 0.25f, cz = p.z - origin.z + toward_c.z * 0.25f;
    const TerrainNode* f = node_at(nodes, slot_f, fx, fz);
    const TerrainNode* c = node_at(nodes, slot_c, cx, cz);
    return {f != nullptr ? static_cast<int>(f->level) : -1, c != nullptr ? static_cast<int>(c->level) : -1};
}
// the pixels within 3 of a border's samples projected through the stage's camera (aimed from `eye` at `at`)
std::vector<std::uint8_t> border_band(detail::Stage& stage, const schema::Vec3& eye, const schema::Vec3& at, const RenderTile& t, bool along_x, std::uint32_t edge, WorldTiles& tiles,
                                      std::uint32_t width, std::uint32_t height) {
    std::vector<std::uint8_t> band(static_cast<std::size_t>(width) * height, 0);
    const scene::WorldGrid& g = tiles.grid();
    const float spacing = static_cast<float>(g.cell) / static_cast<float>(t.samples - 1);
    const schema::Vec3 fwd = detail::unit({at.x - eye.x, at.y - eye.y, at.z - eye.z});
    const schema::Vec3 right = detail::unit(detail::cross(fwd, {0, 1, 0})), up = detail::cross(right, fwd);
    const float fov = stage.world.get<rn::Camera>(stage.camera)->fov * 3.14159265f / 180.0f;
    const float ty = std::tan(fov * 0.5f), tx = ty * static_cast<float>(width) / static_cast<float>(height);
    const auto project = [&](std::uint32_t k, float& px, float& py) {
        const std::uint32_t x = along_x ? edge : k, z = along_x ? k : edge;
        const schema::Vec3 w{static_cast<float>(g.origin_x) + static_cast<float>(t.cx) * static_cast<float>(g.cell) + static_cast<float>(x) * spacing,
                             code_height(tiles.terrain(), t.code(static_cast<int>(x), static_cast<int>(z))),
                             static_cast<float>(g.origin_z) + static_cast<float>(t.cz) * static_cast<float>(g.cell) + static_cast<float>(z) * spacing};
        const schema::Vec3 d{w.x - eye.x, w.y - eye.y, w.z - eye.z};
        const float depth = d.x * fwd.x + d.y * fwd.y + d.z * fwd.z;
        if (depth < 0.5f) return false;
        px = ((d.x * right.x + d.y * right.y + d.z * right.z) / (depth * tx) + 1.0f) * 0.5f * static_cast<float>(width);
        py = (1.0f - (d.x * up.x + d.y * up.y + d.z * up.z) / (depth * ty)) * 0.5f * static_cast<float>(height);
        return true;
    };
    for (std::uint32_t k = 0; k + 1 < t.samples; ++k) {
        float ax = 0, ay = 0, bx = 0, by = 0;
        if (!project(k, ax, ay) || !project(k + 1, bx, by)) continue;
        const float len = std::max(std::fabs(bx - ax), std::fabs(by - ay));
        if (len > 4.0f * static_cast<float>(width)) continue;
        const int steps = static_cast<int>(len * 2.0f) + 1;
        for (int i = 0; i <= steps; ++i) {
            const float f = static_cast<float>(i) / static_cast<float>(steps), x = ax + (bx - ax) * f, y = ay + (by - ay) * f;
            for (int oy = -3; oy <= 3; ++oy)
                for (int ox = -3; ox <= 3; ++ox) {
                    const int X = static_cast<int>(x) + ox, Y = static_cast<int>(y) + oy;
                    if (X >= 0 && Y >= 0 && X < static_cast<int>(width) && Y < static_cast<int>(height)) band[static_cast<std::size_t>(Y) * width + static_cast<std::size_t>(X)] = 1;
                }
        }
    }
    return band;
}

// the walls on ground of 0 to 4 m steps, so a T-junction there opens a crack the check sees
float ridge_wall(std::int64_t sx, std::int64_t sz, const void* user) {
    (void)user;
    return sx == kRidgeWall || sz == kRidgeWall ? 200.0f : static_cast<float>(((sx * 37 + sz * 61) % 17 + 17) % 17) * 0.25f;
}

// 2 x 2 tiles with a 200 m wall on the first odd row and column past the x and z borders, seen from above the corner: the nodes holding the
// wall draw fine, the ground beside them two levels coarser, and the border vertices morph through several levels
bool ridge_view(rhi::Device& dev, const CrackOptions& o, CrackReport& out, std::string& error) {
    scene::WorldTerrain t;
    t.set = true; t.samples = 513; t.quantum = 1.0 / 256.0; t.layers = {"a"};
    scene::WorldGrid g;
    g.cell = 512.0; g.count_x = g.count_z = 2;
    WorldTiles tiles;
    if (!tiles.open_function(t, g, &ridge_wall, nullptr, error)) return false;
    rn::Renderer rnd(dev);
    if (!rnd.init(error)) return false;
    std::unique_ptr<TerrainRenderer> tr = TerrainRenderer::create(rnd, t, g, 4, TerrainMaterial{}, error);
    if (tr == nullptr) return false;
    tr->set_morph(o.morph);
    for (std::uint32_t k = 0; k < 4; ++k) {
        RenderTile tile;
        if (!tiles.bake(k % 2, k / 2, tile, error) || !tr->add(std::move(tile), error)) return false;
    }
    detail::Stage stage;
    detail::stage_view(stage, detail::kClearColor, 35.0f, 4000.0f);
    rn::RenderSettings s = detail::check_settings(o.width, o.height);
    const schema::Vec3 eye{kRidgeEye, kRidgeEyeHeight, kRidgeEye}, at{512, 0, 512};
    detail::aim(stage, eye, at);
    std::vector<std::uint8_t> frame, fine, coarse;
    tr->set_uniform_level(-1);
    if (!rnd.render_to_image(stage.world, s, frame, error)) return false;
    // what the frame drew, from the renderer's own selection
    const schema::Vec3& origin = rnd.render_origin();
    const SampleFrame f = sample_frame(t, g, origin);
    const LodRanges ranges = lod_ranges(s.terrain_lod_distance, kMaxLevels, true);
    const schema::Vec3 cam{eye.x - origin.x, eye.y - origin.y, eye.z - origin.z};
    const std::vector<TerrainNode>& nodes = tr->last_nodes();
    std::set<std::uint32_t> drawn_slots;
    std::uint32_t lo_level = kMaxLevels, hi_level = 0;
    for (const TerrainNode& n : nodes) {
        drawn_slots.insert(n.slot);
        lo_level = std::min(lo_level, n.level);
        hi_level = std::max(hi_level, n.level);
        const RenderTile& tile = *tr->slots()[n.slot];
        for (std::uint32_t j = 0; j <= kPatchQuads; ++j)
            for (std::uint32_t i = 0; i <= kPatchQuads; ++i) {
                const std::int64_t gx = n.chunk_x + static_cast<std::int64_t>(n.local_x + (i << n.level)), gz = n.chunk_z + static_cast<std::int64_t>(n.local_z + (j << n.level));
                if (gx != 512 && gz != 512) continue;
                std::uint32_t steps = 0;
                (void)vertex_position(tile, n, f, ranges, cam, i, j, &steps);
                if (steps >= 2) ++out.ridge_long_chains[gx == 512 ? 0 : 1];
            }
        // each side's midpoint a quarter metre outside: the node there two levels coarser
        const float span = static_cast<float>(kPatchQuads << n.level);
        const float x0 = static_cast<float>(n.chunk_x + static_cast<std::int32_t>(n.local_x)), z0 = static_cast<float>(n.chunk_z + static_cast<std::int32_t>(n.local_z));
        const float probes[4][2] = {{x0 - 0.25f, z0 + span * 0.5f}, {x0 + span + 0.25f, z0 + span * 0.5f}, {x0 + span * 0.5f, z0 - 0.25f}, {x0 + span * 0.5f, z0 + span + 0.25f}};
        for (const auto& pr : probes) {
            if (pr[0] < 0 || pr[1] < 0 || pr[0] > 1024 || pr[1] > 1024) continue;
            const std::uint32_t slot = tr->slot_of(static_cast<std::uint32_t>(pr[0] / 512.0f), static_cast<std::uint32_t>(pr[1] / 512.0f));
            const TerrainNode* other = node_at(nodes, slot, pr[0] - origin.x, pr[1] - origin.z);
            if (other != nullptr && other->level == n.level + 2) ++out.ridge_two_apart;
        }
    }
    out.ridge_tiles = static_cast<std::uint32_t>(drawn_slots.size());
    tr->set_uniform_level(static_cast<int>(lo_level));
    if (!rnd.render_to_image(stage.world, s, fine, error)) return false;
    tr->set_uniform_level(static_cast<int>(hi_level));
    if (!rnd.render_to_image(stage.world, s, coarse, error)) return false;
    tr->set_uniform_level(-1);
    std::vector<std::uint8_t> band(static_cast<std::size_t>(s.width) * s.height, 0);
    const RenderTile& sw = *tr->tile(0, 0);
    const RenderTile& ne = *tr->tile(1, 1);
    for (const auto& [tile, along_x, edge] : {std::tuple{&sw, true, 512u}, std::tuple{&sw, false, 512u}, std::tuple{&ne, true, 0u}, std::tuple{&ne, false, 0u}}) {
        const std::vector<std::uint8_t> b = border_band(stage, eye, at, *tile, along_x, edge, tiles, s.width, s.height);
        for (std::size_t i = 0; i < band.size(); ++i) band[i] = static_cast<std::uint8_t>(band[i] | b[i]);
    }
    for (std::size_t i = 0; i < frame.size() / 4; ++i) {
        if (band[i] == 0 || !covered(fine, i) || !covered(coarse, i)) continue;
        ++out.ridge_covered;
        if (covered(frame, i)) continue;
        if (i >= s.width && covered(frame, i - s.width)) ++out.ridge_cracks;
        else ++out.ridge_silhouette;
    }
    if (out.ridge_cracks != 0 && out.failures.size() < 8) out.failures.push_back("ridge view: " + std::to_string(out.ridge_cracks) + " crack pixels");
    if (const std::string gpu = rhi::gpu_error_text(dev); !gpu.empty()) { error = gpu; return false; }
    return true;
}
}  // namespace

bool check_cracks(rhi::Device& dev, WorldTiles& tiles, const CrackOptions& o, CrackReport& out, std::string& error) {
    out = CrackReport{};
    const std::int64_t t0 = platform::monotonic_ns();
    if (o.ridge && !ridge_view(dev, o, out, error)) return false;
    rn::Renderer rnd(dev);
    if (!rnd.init(error)) return false;
    const scene::WorldGrid& g = tiles.grid();
    TerrainMaterial m;
    std::unique_ptr<TerrainRenderer> tr = TerrainRenderer::create(rnd, tiles.terrain(), g, 8, m, error);
    if (tr == nullptr) return false;
    tr->set_morph(o.morph);
    detail::Stage stage;
    detail::stage_view(stage, detail::kClearColor, 35.0f, 4000.0f);
    rn::RenderSettings s = detail::check_settings(o.width, o.height);
    const float cell = static_cast<float>(g.cell), spacing = cell / static_cast<float>(tiles.terrain().samples - 1);
    const std::uint32_t nx = g.count_x, nz = g.count_z;
    struct Border { std::uint32_t ax, az, bx, bz; bool along_x; };
    std::vector<Border> borders;
    for (std::uint32_t z = 0; z < nz; ++z) for (std::uint32_t x = 0; x + 1 < nx; ++x) borders.push_back({x, z, x + 1, z, true});
    for (std::uint32_t x = 0; x < nx; ++x) for (std::uint32_t z = 0; z + 1 < nz; ++z) borders.push_back({x, z, x, z + 1, false});
    if (o.borders != 0 && borders.size() > o.borders) borders.resize(o.borders);
    const std::uint32_t pair_views = o.pairs && !borders.empty() ? 6u : 0u;
    const LodRanges ranges = lod_ranges(s.terrain_lod_distance, kMaxLevels, true);
    std::vector<std::uint8_t> frame, fine, coarse;
    for (std::size_t bi = 0; bi < borders.size() + pair_views; ++bi) {
        const Border& b = borders[bi < borders.size() ? bi : (bi - borders.size()) % borders.size()];
        const std::uint64_t key[2] = {o.seed, bi};
        const std::uint64_t h = core::xxh64(key, sizeof key, 7);
        const std::uint32_t level = bi < borders.size() ? static_cast<std::uint32_t>(h % 6) : static_cast<std::uint32_t>(bi - borders.size());
        const bool a_fine = ((h >> 8) & 1u) == 0;
        const std::uint32_t fx = a_fine ? b.ax : b.bx, fz = a_fine ? b.az : b.bz, cx = a_fine ? b.bx : b.ax, cz = a_fine ? b.bz : b.az;
        for (std::uint32_t z = 0; z < nz; ++z) for (std::uint32_t x = 0; x < nx; ++x) if ((x != fx || z != fz) && (x != cx || z != cz) && tr->resident(x, z)) tr->remove(x, z);
        for (const std::array<std::uint32_t, 2> c : {std::array<std::uint32_t, 2>{fx, fz}, std::array<std::uint32_t, 2>{cx, cz}}) {
            if (tr->resident(c[0], c[1])) continue;
            RenderTile t;
            if (!tiles.bake(c[0], c[1], t, error) || !tr->add(std::move(t), error)) return false;
        }
        // the border point: seeded along the border, the camera on the fine side looking across
        const float along = (0.25f + 0.5f * static_cast<float>((h >> 16) % 1024) / 1024.0f) * cell;
        const schema::Vec3 toward_c = b.along_x ? schema::Vec3{static_cast<float>(cx) - static_cast<float>(fx), 0, 0} : schema::Vec3{0, 0, static_cast<float>(cz) - static_cast<float>(fz)};
        const float bx = static_cast<float>(g.origin_x) + (b.along_x ? static_cast<float>(b.bx) * cell : static_cast<float>(b.ax) * cell + along);
        const float bz = static_cast<float>(g.origin_z) + (b.along_x ? static_cast<float>(b.az) * cell + along : static_cast<float>(b.bz) * cell);
        const RenderTile& ft = *tr->tile(fx, fz);
        const int sx = jage::core::saturate_cast<int>(std::round((bx - static_cast<float>(g.origin_x)) / spacing)) - static_cast<int>(fx * (ft.samples - 1));
        const int sz = jage::core::saturate_cast<int>(std::round((bz - static_cast<float>(g.origin_z)) / spacing)) - static_cast<int>(fz * (ft.samples - 1));
        const float ground = code_height(tiles.terrain(), ft.code(std::clamp(sx, 0, static_cast<int>(ft.samples) - 1), std::clamp(sz, 0, static_cast<int>(ft.samples) - 1)));
        const schema::Vec3 p{bx, ground, bz};
        const float node = static_cast<float>(kPatchQuads << level) * spacing;
        // the camera distance whose selection shows L on the fine side and L + 1 across, searched on the CPU selection, then drawn
        const SampleFrame cpu_frame = sample_frame(tiles.terrain(), g, {0, 0, 0});
        std::vector<TerrainNode> trial;
        const auto shown = [&](const std::vector<TerrainNode>& nodes, const schema::Vec3& origin) {
            const auto at = [&](std::uint32_t slot, float sign) {
                const TerrainNode* n = node_at(nodes, slot, p.x - origin.x + sign * toward_c.x * 0.25f, p.z - origin.z + sign * toward_c.z * 0.25f);
                return n != nullptr ? static_cast<int>(n->level) : -1;
            };
            return std::pair<int, int>{at(tr->slot_of(fx, fz), -1.0f), at(tr->slot_of(cx, cz), 1.0f)};
        };
        bool placed = false;
        std::pair<int, int> got{-1, -1};
        schema::Vec3 eye{};
        for (float d = std::max(ranges.range[level] - 2.0f * node, 4.0f); d <= ranges.range[level] + 2.0f * node && !placed; d += std::max(node / 32.0f, 0.5f)) {
            const float up = 0.3f * d, across = std::sqrt(std::max(d * d - up * up, 1.0f));
            eye = {p.x - toward_c.x * across, p.y + up, p.z - toward_c.z * across};
            select_nodes(tr->slots(), cpu_frame, ranges, eye, trial);
            got = shown(trial, {0, 0, 0});
            placed = got.first == static_cast<int>(level) && got.second == static_cast<int>(level) + 1;
        }
        if (placed) {
            detail::aim(stage, eye, p);
            tr->set_uniform_level(-1);
            if (!rnd.render_to_image(stage.world, s, frame, error)) return false;
            got = shown(tr->last_nodes(), rnd.render_origin());
            placed = got.first == static_cast<int>(level) && got.second == static_cast<int>(level) + 1;
        }
        ++out.views;
        if (bi >= borders.size()) ++out.pair_views[level];
        if (!placed) {
            if (out.failures.size() < 8) out.failures.push_back(g.key_of(fx, fz) + " | " + g.key_of(cx, cz) + ": no camera shows the pair " + std::to_string(level) + " / " + std::to_string(level + 1) + " (last " + std::to_string(got.first) + " / " + std::to_string(got.second) + ")");
            continue;
        }
        ++out.pairs_matched;
        if (bi < borders.size()) ++out.borders;
        tr->set_uniform_level(static_cast<int>(level));
        if (!rnd.render_to_image(stage.world, s, fine, error)) return false;
        tr->set_uniform_level(static_cast<int>(level) + 1);
        if (!rnd.render_to_image(stage.world, s, coarse, error)) return false;
        tr->set_uniform_level(-1);
        // only pixels within 3 of the projected border line count: a silhouette elsewhere differs between the levels without a crack
        const std::vector<std::uint8_t> band = border_band(stage, eye, p, ft, b.along_x, b.along_x ? (fx == b.ax ? ft.samples - 1 : 0u) : (fz == b.az ? ft.samples - 1 : 0u), tiles, s.width, s.height);
        std::uint64_t cracks = 0;
        for (std::size_t i = 0; i < frame.size() / 4; ++i) {
            if (band[i] == 0 || !covered(fine, i) || !covered(coarse, i)) continue;
            ++out.covered;
            if (covered(frame, i)) continue;
            // a hole has the frame's surface above it; under open sky it is the silhouette, where the morph differs from both levels
            if (i >= s.width && covered(frame, i - s.width)) ++cracks;
            else ++out.silhouette;
        }
        out.cracks += cracks;
        if (cracks != 0 && out.failures.size() < 8) out.failures.push_back(g.key_of(fx, fz) + " | " + g.key_of(cx, cz) + " at levels " + std::to_string(level) + " / " + std::to_string(level + 1) + ": " + std::to_string(cracks) + " crack pixels");
    }
    out.seconds = static_cast<double>(platform::monotonic_ns() - t0) / 1e9;
    if (const std::string gpu = rhi::gpu_error_text(dev); !gpu.empty()) { error = gpu; return false; }
    return true;
}

void check_border_model(std::span<const RenderTile* const> slots, const SampleFrame& f, const LodRanges& ranges, const schema::Vec3& camera, std::span<const TerrainNode> nodes, BorderModelReport& out) {
    out = BorderModelReport{};
    // per chunk border line: the vertex positions (bits) the tiles on each side put on it
    std::map<std::tuple<int, std::int64_t>, std::array<std::set<std::array<std::uint32_t, 3>>, 2>> lines;
    const auto drawn = [](const TerrainNode& n, std::uint32_t i, std::uint32_t j) {
        for (std::uint32_t qx = 0; qx < 2; ++qx)
            for (std::uint32_t qz = 0; qz < 2; ++qz) {
                const bool in_x = qx == 0 ? i <= 4 : i >= 4, in_z = qz == 0 ? j <= 4 : j >= 4;
                if (in_x && in_z && ((n.mask >> (qx + 2 * qz)) & 1u) != 0) return true;
            }
        return false;
    };
    for (const TerrainNode& n : nodes) {
        const RenderTile& t = *slots[n.slot];
        const std::uint32_t last = t.samples - 1, span = kPatchQuads << n.level;
        for (int axis = 0; axis < 2; ++axis) {
            const std::uint32_t local = axis == 0 ? n.local_x : n.local_z;
            for (const std::uint32_t edge : {local, local + span}) {
                if (edge != 0 && edge != last) continue;
                const std::int64_t global = static_cast<std::int64_t>(axis == 0 ? n.chunk_x : n.chunk_z) + edge;
                const std::uint32_t at = edge == local ? 0u : kPatchQuads;
                for (std::uint32_t k = 0; k <= kPatchQuads; ++k) {
                    const std::uint32_t i = axis == 0 ? at : k, j = axis == 0 ? k : at;
                    if (!drawn(n, i, j)) continue;
                    const schema::Vec3 p = vertex_position(t, n, f, ranges, camera, i, j);
                    lines[{axis, global}][edge == 0 ? 1u : 0u].insert({std::bit_cast<std::uint32_t>(p.x), std::bit_cast<std::uint32_t>(p.y), std::bit_cast<std::uint32_t>(p.z)});
                    ++out.vertices;
                }
            }
        }
    }
    for (const auto& [line, sides] : lines) {
        if (sides[0].empty() || sides[1].empty()) continue;
        ++out.edges;
        for (const auto& v : sides[0]) if (!sides[1].contains(v)) ++out.unmatched;
        for (const auto& v : sides[1]) if (!sides[0].contains(v)) ++out.unmatched;
    }
}

namespace {
bool render_twin(rhi::Device& dev, WorldTiles& tiles, std::uint32_t width, std::uint32_t height, std::vector<std::uint8_t>& out, std::string& error, std::uint32_t layers, float colour_distance,
                 const std::vector<TerrainLayer>* textures, assets::AnisotropicFiltering filtering) {
    rn::Renderer rnd(dev);
    if (!rnd.init(error)) return false;
    TerrainMaterial m;
    if (layers != 0) {
        m.layers = textures != nullptr ? *textures : synthetic_layers(layers, 64);
        // 16 m a texel in both worlds: 32 texels a chunk of 512 quads, 64 a chunk of 1024
        if (!bake_colour_map(tiles, m, (tiles.terrain().samples - 1) / 16, m.colour_map, error)) return false;
    }
    std::unique_ptr<TerrainRenderer> tr = TerrainRenderer::create(rnd, tiles.terrain(), tiles.grid(), 4, m, error);
    if (tr == nullptr) return false;
    for (std::uint32_t z = 0; z < tiles.grid().count_z; ++z)
        for (std::uint32_t x = 0; x < tiles.grid().count_x; ++x) {
            RenderTile t;
            if (!tiles.bake(x, z, t, error) || !tr->add(std::move(t), error)) return false;
        }
    detail::Stage stage;
    detail::stage_view(stage, schema::Color{0.35f, 0.45f, 0.6f, 1}, 40.0f, 3000.0f);
    detail::aim(stage, {250, 170, 260}, {560, 20, 540});
    rn::RenderSettings s = detail::check_settings(width, height);
    s.msaa = 4;
    s.shadow_distance = 900;
    s.terrain_colour_distance = colour_distance;
    s.anisotropic_filtering = filtering;
    for (int f = 0; f < 2; ++f) if (!rnd.render_to_image(stage.world, s, out, error)) return false;
    if (const std::string gpu = rhi::gpu_error_text(dev); !gpu.empty()) { error = gpu; return false; }
    return true;
}
}  // namespace

bool compare_twin_tiles(rhi::Device& dev, std::uint32_t width, std::uint32_t height, TwinReport& out, std::string& error, std::uint32_t layers, float colour_distance, const std::vector<TerrainLayer>* textures,
                        assets::AnisotropicFiltering filtering) {
    if (textures != nullptr) layers = static_cast<std::uint32_t>(textures->size());
    out = TwinReport{};
    WorldTiles four, one;
    if (!four.open_synthetic(2, 2, 512, 513, 1, error, layers) || !one.open_synthetic(1, 1, 1024, 1025, 1, error, layers)) return false;
    return compare_twin_tiles(dev, four, one, width, height, out, error, layers, colour_distance, textures, filtering);
}

bool compare_twin_tiles(rhi::Device& dev, WorldTiles& four, WorldTiles& one, std::uint32_t width, std::uint32_t height, TwinReport& out, std::string& error, std::uint32_t layers, float colour_distance,
                        const std::vector<TerrainLayer>* textures, assets::AnisotropicFiltering filtering) {
    out = TwinReport{};
    out.width = width; out.height = height;
    std::vector<std::uint8_t> big;
    if (!render_twin(dev, four, width, height, out.frame, error, layers, colour_distance, textures, filtering) || !render_twin(dev, one, width, height, big, error, layers, colour_distance, textures, filtering)) return false;
    for (std::size_t i = 0; i < out.frame.size() && i < big.size(); ++i) {
        const std::uint32_t d = static_cast<std::uint32_t>(std::abs(static_cast<int>(out.frame[i]) - static_cast<int>(big[i])));
        out.max_difference = std::max(out.max_difference, d);
        if (d != 0) ++out.differing;
    }
    return out.frame.size() == big.size();
}

bool check_normals(rhi::Device& dev, WorldTiles& tiles, std::uint32_t cx, std::uint32_t cz, std::uint32_t n, NormalsReport& out, std::string& error) {
    out = NormalsReport{};
    rn::Renderer rnd(dev);
    if (!rnd.init(error)) return false;
    TerrainMaterial m;
    std::unique_ptr<TerrainRenderer> tr = TerrainRenderer::create(rnd, tiles.terrain(), tiles.grid(), n * n, m, error);
    if (tr == nullptr) return false;
    for (std::uint32_t z = cz; z < cz + n; ++z)
        for (std::uint32_t x = cx; x < cx + n; ++x) {
            RenderTile t;
            if (!tiles.bake(x, z, t, error) || !tr->add(std::move(t), error)) return false;
        }
    const std::uint32_t last = tiles.terrain().samples - 1;
    const float spacing = static_cast<float>(tiles.grid().cell) / static_cast<float>(last), quantum = static_cast<float>(tiles.terrain().quantum);
    // pairs of (x, z, slot) triples: each shared sample from both of its tiles
    std::vector<std::uint32_t> triples;
    for (std::uint32_t z = cz; z < cz + n; ++z)
        for (std::uint32_t x = cx; x < cx + n; ++x)
            for (std::uint32_t k = 0; k <= last; ++k) {
                if (x + 1 < cx + n) for (const std::uint32_t v : {last, k, tr->slot_of(x, z), 0u, k, tr->slot_of(x + 1, z)}) triples.push_back(v);
                if (z + 1 < cz + n) for (const std::uint32_t v : {k, last, tr->slot_of(x, z), k, 0u, tr->slot_of(x, z + 1)}) triples.push_back(v);
            }
    std::vector<float> gpu;
    if (!tr->read_sample_normals(triples, gpu, error)) return false;
    const auto slot_tile = [&](std::uint32_t slot) -> const RenderTile* {
        for (std::uint32_t z = cz; z < cz + n; ++z) for (std::uint32_t x = cx; x < cx + n; ++x) if (tr->slot_of(x, z) == slot) return tr->tile(x, z);
        return nullptr;
    };
    const auto same = [](const schema::Vec3& a, const float* b) { return std::bit_cast<std::uint32_t>(a.x) == std::bit_cast<std::uint32_t>(b[0]) && std::bit_cast<std::uint32_t>(a.y) == std::bit_cast<std::uint32_t>(b[1]) && std::bit_cast<std::uint32_t>(a.z) == std::bit_cast<std::uint32_t>(b[2]); };
    for (std::size_t e = 0; e + 1 < triples.size() / 3; e += 2) {
        const std::uint32_t* a = &triples[e * 3];
        const std::uint32_t* b = &triples[(e + 1) * 3];
        const schema::Vec3 ca = sample_normal(*slot_tile(a[2]), quantum, spacing, static_cast<int>(a[0]), static_cast<int>(a[1]));
        const schema::Vec3 cb = sample_normal(*slot_tile(b[2]), quantum, spacing, static_cast<int>(b[0]), static_cast<int>(b[1]));
        out.samples += 2;
        if (!same(ca, &gpu[e * 3])) ++out.gpu_cpu_unequal;
        if (!same(cb, &gpu[(e + 1) * 3])) ++out.gpu_cpu_unequal;
        if (!same(ca, &gpu[(e + 1) * 3])) ++out.sides_unequal;
    }
    return true;
}

namespace {
constexpr float kRidgeX = 150, kRidgeWidth = 6, kRidgeHeight = 16;
float ridge(std::int64_t sx, std::int64_t sz, const void* user) {
    (void)sz; (void)user;
    return static_cast<float>(sx) >= kRidgeX && static_cast<float>(sx) <= kRidgeX + kRidgeWidth ? kRidgeHeight : 0.0f;
}
}  // namespace

bool check_grazing_leaks(rhi::Device& dev, std::uint32_t size, LeakReport& out, std::string& error) {
    out = LeakReport{};
    scene::WorldTerrain t;
    t.set = true; t.samples = 513; t.quantum = 1.0 / 1024.0;
    scene::WorldGrid g;
    g.cell = 512; g.count_x = 1; g.count_z = 2;
    WorldTiles tiles;
    if (!tiles.open_function(t, g, &ridge, nullptr, error)) return false;
    rn::Renderer rnd(dev);
    if (!rnd.init(error)) return false;
    TerrainMaterial m;
    std::unique_ptr<TerrainRenderer> tr = TerrainRenderer::create(rnd, t, g, 4, m, error);
    if (tr == nullptr) return false;
    for (std::uint32_t z = 0; z < 2; ++z) { RenderTile tile; if (!tiles.bake(0, z, tile, error) || !tr->add(std::move(tile), error)) return false; }
    // the sun 5 degrees high from -x; the ridge along z crosses the border z = 512 where the levels change (1 south, 2 north)
    const float elevation = 5.0f * 3.14159265f / 180.0f;
    detail::Stage stage;
    detail::stage_view(stage, detail::kClearColor, 60.0f, 600.0f, {std::cos(elevation), -std::sin(elevation), 0});
    rn::RenderSettings s = detail::check_settings(size, size);
    s.debug_view = 1;
    s.shadow_distance = 400;
    s.terrain_lod_distance = 48;
    rn::Camera* cam = stage.world.get<rn::Camera>(stage.camera);
    cam->orthographic = true;
    const float half = 300;
    cam->ortho_size = half;
    // the camera's place south of the border where the ridge's two tiles draw a level and the next at the border
    const float centre_x = 250;
    float centre_z = 512 - 60;
    std::vector<std::uint8_t> pixels;
    for (float back = 60; back <= 240; back += 4) {
        centre_z = 512 - back;
        detail::aim(stage, {centre_x, 60, centre_z}, {centre_x, 0, centre_z}, {0, 0, -1});
        for (int frame = 0; frame < 2; ++frame) if (!rnd.render_to_image(stage.world, s, pixels, error)) return false;
        const auto lv = levels_at(*tr, tr->slot_of(0, 0), tr->slot_of(0, 1), {kRidgeX + kRidgeWidth * 0.5f, kRidgeHeight, 512}, {0, 0, 1}, rnd.render_origin());
        out.border_level_fine = static_cast<std::uint32_t>(std::max(lv.first, 0));
        out.border_level_coarse = static_cast<std::uint32_t>(std::max(lv.second, 0));
        if (lv.first >= 0 && lv.second == lv.first + 1) break;
    }
    // pixel (px, py) of the top-down view: +x to the right, row 0 the -z edge
    const float shadow_end = kRidgeX + kRidgeWidth + kRidgeHeight / std::tan(elevation);
    const auto count = [&](float cx, float cz, float h, std::uint64_t& shadowed, std::uint64_t& leaks) {
        for (std::uint32_t py = 0; py < size; ++py)
            for (std::uint32_t px = 0; px < size; ++px) {
                const float wx = cx + ((static_cast<float>(px) + 0.5f) / static_cast<float>(size) * 2.0f - 1.0f) * h;
                const float wz = cz - (1.0f - (static_cast<float>(py) + 0.5f) / static_cast<float>(size) * 2.0f) * h;
                if (wx < kRidgeX + kRidgeWidth + 3.0f || wx > shadow_end - 20.0f || wz < 512 - 80 || wz > 512 + 30) continue;
                ++shadowed;
                if (pixels[(static_cast<std::size_t>(py) * size + px) * 4] >= 128) ++leaks;
            }
    };
    count(centre_x, centre_z, half, out.shadowed, out.leaks);
    // the control: flat ground west of the ridge, which nothing shadows
    for (std::uint32_t py = 0; py < size; ++py)
        for (std::uint32_t px = 0; px < size; ++px) {
            const float wx = centre_x + ((static_cast<float>(px) + 0.5f) / static_cast<float>(size) * 2.0f - 1.0f) * half;
            const float wz = centre_z - (1.0f - (static_cast<float>(py) + 0.5f) / static_cast<float>(size) * 2.0f) * half;
            if (wx < 20.0f || wx > kRidgeX - 10.0f || wz < 512 - 80 || wz > 512 + 30) continue;
            ++out.control;
            if (pixels[(static_cast<std::size_t>(py) * size + px) * 4] >= 128) ++out.control_lit;
        }
    // the ridge outside the view: a narrow view east of it, the casters still the camera's selection of every resident tile
    const float narrow = 70, narrow_x = kRidgeX + kRidgeWidth + 3.0f + narrow + 2.0f;
    cam->ortho_size = narrow;
    detail::aim(stage, {narrow_x, 60, 512 - 25}, {narrow_x, 0, 512 - 25}, {0, 0, -1});
    for (int frame = 0; frame < 2; ++frame) if (!rnd.render_to_image(stage.world, s, pixels, error)) return false;
    count(narrow_x, 512 - 25, narrow, out.offview_shadowed, out.offview_leaks);
    // a perspective view along the shadow from 80 to 190 m away, across a shadow level border: the band's ground points projected
    cam->orthographic = false;
    const schema::Vec3 eye{240, 40, 360}, at{240, 0, 560};
    detail::aim(stage, eye, at);
    for (int frame = 0; frame < 2; ++frame) if (!rnd.render_to_image(stage.world, s, pixels, error)) return false;
    const schema::Vec3 fwd = detail::unit({at.x - eye.x, at.y - eye.y, at.z - eye.z});
    const schema::Vec3 right = detail::unit(detail::cross(fwd, {0, 1, 0})), up = detail::cross(right, fwd);
    const float ty = std::tan(cam->fov * 0.5f * 3.14159265f / 180.0f);
    std::vector<std::uint8_t> seen(static_cast<std::size_t>(size) * size, 0);
    for (float z = 512 - 80; z <= 512 + 30; z += 0.25f)
        for (float x = kRidgeX + kRidgeWidth + 3.0f; x <= shadow_end - 20.0f; x += 0.25f) {
            const schema::Vec3 d{x - eye.x, -eye.y, z - eye.z};
            const float depth = d.x * fwd.x + d.y * fwd.y + d.z * fwd.z;
            const float px = ((d.x * right.x + d.y * right.y + d.z * right.z) / (depth * ty) + 1.0f) * 0.5f * static_cast<float>(size);
            const float py = (1.0f - (d.x * up.x + d.y * up.y + d.z * up.z) / (depth * ty)) * 0.5f * static_cast<float>(size);
            if (px < 1 || py < 1 || px >= static_cast<float>(size - 1) || py >= static_cast<float>(size - 1)) continue;
            seen[static_cast<std::size_t>(py) * size + static_cast<std::size_t>(px)] = 1;
        }
    for (std::size_t i = 0; i < seen.size(); ++i) {
        if (seen[i] == 0) continue;
        ++out.cascade_shadowed;
        if (pixels[i * 4] >= 128) ++out.cascade_leaks;
    }
    // the cascades the band spans: debug view 3 colours each cascade
    s.debug_view = 3;
    for (int frame = 0; frame < 2; ++frame) if (!rnd.render_to_image(stage.world, s, pixels, error)) return false;
    std::set<std::uint32_t> colours;
    for (std::size_t i = 0; i < seen.size(); ++i)
        if (seen[i] != 0) colours.insert(static_cast<std::uint32_t>(pixels[i * 4] >> 6) | static_cast<std::uint32_t>(pixels[i * 4 + 1] >> 6) << 2 | static_cast<std::uint32_t>(pixels[i * 4 + 2] >> 6) << 4);
    out.cascades = static_cast<std::uint32_t>(colours.size());
    if (const std::string gpu = rhi::gpu_error_text(dev); !gpu.empty()) { error = gpu; return false; }
    return true;
}

bool check_surface_borders(rhi::Device& dev, WorldTiles& tiles, const TerrainMaterial& m, std::uint32_t cx, std::uint32_t cz, std::uint32_t n, std::uint32_t mips, SurfaceBorderReport& out, std::string& error) {
    out = SurfaceBorderReport{};
    rn::Renderer rnd(dev);
    if (!rnd.init(error)) return false;
    std::unique_ptr<TerrainRenderer> tr = TerrainRenderer::create(rnd, tiles.terrain(), tiles.grid(), n * n, m, error);
    if (tr == nullptr) return false;
    out.mask_layers = tr->stats().mask_layers;
    for (std::uint32_t z = cz; z < cz + n; ++z)
        for (std::uint32_t x = cx; x < cx + n; ++x) {
            RenderTile t;
            if (!tiles.bake(x, z, t, error) || !tr->add(std::move(t), error)) return false;
        }
    const std::uint32_t q = tiles.terrain().samples - 1;
    if (static_cast<std::uint64_t>(cx + n) * q > 0xFFFFu || static_cast<std::uint64_t>(cz + n) * q > 0xFFFFu) { error = "the border check packs a chunk's first sample in 16 bits: chunks past 65 535 samples"; return false; }
    const auto first = [&](std::uint32_t x, std::uint32_t z) { return (x * q) | ((z * q) << 16); };
    // pairs of entries: a point on a border from the tile on each side, at three places in every quad along it
    std::vector<std::uint32_t> entries;
    for (std::uint32_t z = cz; z < cz + n; ++z)
        for (std::uint32_t x = cx; x < cx + n; ++x)
            for (std::uint32_t k = 0; k < q; ++k)
                for (const std::uint32_t f : {0u, 24u, 40u}) {
                    const std::uint32_t along = k * 64 + f;
                    if (x + 1 < cx + n) for (const std::uint32_t v : {q * 64, along, tr->slot_of(x, z), first(x, z), 0u, along, tr->slot_of(x + 1, z), first(x + 1, z)}) entries.push_back(v);
                    if (z + 1 < cz + n) for (const std::uint32_t v : {along, q * 64, tr->slot_of(x, z), first(x, z), along, 0u, tr->slot_of(x, z + 1), first(x, z + 1)}) entries.push_back(v);
                }
    out.points = static_cast<std::uint32_t>(entries.size() / 8);
    out.mips = mips;
    for (std::uint32_t mip = 0; mip < mips; ++mip) {
        std::vector<float> gpu;
        if (!tr->read_surface(entries, mip, gpu, error)) return false;
        for (std::size_t e = 0; e + 11 < gpu.size(); e += 12)
            for (std::size_t c = 0; c < 6; ++c) {
                if (std::bit_cast<std::uint32_t>(gpu[e + c]) == std::bit_cast<std::uint32_t>(gpu[e + 6 + c])) continue;
                ++out.unequal;
                out.largest = std::max(out.largest, std::fabs(gpu[e + c] - gpu[e + 6 + c]));
            }
    }
    return true;
}

namespace {
// The synthetic hole: 6 x 4 quads at the centre of chunk (1, 1) of 2 x 2 chunks of 512 quads
constexpr std::int64_t kHoleX0 = 512 + 253, kHoleX1 = 512 + 259, kHoleZ0 = 512 + 254, kHoleZ1 = 512 + 258;
std::uint8_t hole_quads(std::int64_t qx, std::int64_t qz, const void* user) {
    (void)user;
    return qx >= kHoleX0 && qx < kHoleX1 && qz >= kHoleZ0 && qz < kHoleZ1 ? kCutQuad : std::uint8_t{0};
}
float flat_ground(std::int64_t sx, std::int64_t sz, const void* user) { (void)sx; (void)sz; return *static_cast<const float*>(user); }

// Shows where the depth-normals prepass saw nothing nearer than `far` metres: red 1 there, 0 elsewhere
struct PrepassShow final : rn::RendererFeature {
    std::string error;
    float far = 0;
    [[nodiscard]] std::string_view name() const noexcept override { return "terrain-prepass-show"; }
    [[nodiscard]] rn::RenderPassEvent event() const noexcept override { return rn::RenderPassEvent::AfterRenderingPostProcessing; }
    [[nodiscard]] bool requires_depth_normals() const noexcept override { return active; }
    void record(rn::FeatureFrame& f) override {
        if (!f.prepass_depth.valid()) { error = "no depth-normals prepass ran"; return; }
        rn::Renderer::PostProgram* show = f.renderer.fullscreen_program("terrain_checks.slang", "fsTerrainPrepassBeyond", rhi::Format::RGBA16Float, 1, rn::Renderer::Blend::None, error);
        if (show == nullptr) return;
        const std::uint32_t point = f.renderer.sampler_index(false, false);
        const float beyond = far;
        auto push = [point, beyond](const std::uint32_t* idx, std::uint32_t, std::uint8_t* out) {
            const std::uint32_t q[8] = {idx[0], point, std::bit_cast<std::uint32_t>(beyond), 0, 0, 0, 0, 0};
            std::memcpy(out, q, sizeof q);
            return sizeof q;
        };
        f.renderer.add_fullscreen_pass(f.graph, "terrain-prepass-show", show, {f.prepass_depth}, f.color, f.width, f.height, push);
    }
};
}  // namespace

bool check_holes(rhi::Device& dev, WorldTiles& tiles, std::uint32_t cx, std::uint32_t cz, std::uint32_t size, HolesReport& out, std::string& error) {
    out = HolesReport{};
    const scene::WorldTerrain& t = tiles.terrain();
    const scene::WorldGrid& g = tiles.grid();
    const std::uint32_t q = t.samples - 1;
    const std::vector<std::uint8_t>* quads = tiles.quads(cx, cz);
    if (quads == nullptr) { error = "chunk " + g.key_of(cx, cz) + " has no tile"; return false; }
    const std::vector<std::uint8_t> cut = *quads;
    const float spacing = static_cast<float>(g.cell) / static_cast<float>(q);
    const double x0 = g.origin_x + static_cast<double>(cx) * g.cell, z0 = g.origin_z + static_cast<double>(cz) * g.cell;
    std::uint32_t lo_x = q, lo_z = q, hi_x = 0, hi_z = 0;
    for (std::uint32_t z = 0; z < q; ++z)
        for (std::uint32_t x = 0; x < q; ++x)
            if (cut[static_cast<std::size_t>(z) * q + x] == kCutQuad) { lo_x = std::min(lo_x, x); lo_z = std::min(lo_z, z); hi_x = std::max(hi_x, x + 1); hi_z = std::max(hi_z, z + 1); }
    if (hi_x == 0) { error = "chunk " + g.key_of(cx, cz) + " has no cut quad"; return false; }
    rn::Renderer rnd(dev);
    if (!rnd.init(error)) return false;
    auto shown = std::make_unique<PrepassShow>();
    PrepassShow* show = shown.get();
    show->active = false;
    rnd.add_feature(std::move(shown));
    // the chunk and its neighbours (their aprons), the highest and lowest ground around the hole
    // four generated layers: the cut's weight 0 and the renormalisation beside it run
    TerrainMaterial lm;
    lm.layers = synthetic_layers(4, 64);
    std::unique_ptr<TerrainRenderer> tr = TerrainRenderer::create(rnd, t, g, 9, lm, error);
    if (tr == nullptr) return false;
    for (std::uint32_t z = cz == 0 ? 0 : cz - 1; z <= cz + 1 && z < g.count_z; ++z)
        for (std::uint32_t x = cx == 0 ? 0 : cx - 1; x <= cx + 1 && x < g.count_x; ++x) {
            RenderTile tile;
            if (tiles.quads(x, z) == nullptr) continue;
            if (!tiles.bake(x, z, tile, error) || !tr->add(std::move(tile), error)) return false;
        }
    const RenderTile* own = tr->tile(cx, cz);
    out.cut_quads = own->cut_quads;
    const float margin = 6;
    float top = -3e38f, bottom = 3e38f;
    for (int z = static_cast<int>(lo_z) - 6; z <= static_cast<int>(hi_z) + 6; ++z)
        for (int x = static_cast<int>(lo_x) - 6; x <= static_cast<int>(hi_x) + 6; ++x) {
            const float h = code_height(t, own->code(std::clamp(x, -1, static_cast<int>(q) + 1), std::clamp(z, -1, static_cast<int>(q) + 1)));
            top = std::max(top, h); bottom = std::min(bottom, h);
        }
    // straight down at the hole's box from 2 m above its highest ground; a pixel is inside when its centre lies 0.05 m inside a cut quad
    const float wcx = static_cast<float>(x0) + static_cast<float>(lo_x + hi_x) * 0.5f * spacing, wcz = static_cast<float>(z0) + static_cast<float>(lo_z + hi_z) * 0.5f * spacing;
    const float half = static_cast<float>(std::max(hi_x - lo_x, hi_z - lo_z)) * 0.5f * spacing + margin;
    const float eye_y = top + 2.0f, below = bottom - 20.0f;
    detail::Stage stage;
    detail::stage_view(stage, detail::kClearColor, 60.0f, eye_y - below + 50.0f, {0, -1, 0});
    rn::Camera* cam = stage.world.get<rn::Camera>(stage.camera);
    cam->orthographic = true;
    cam->ortho_size = half;
    detail::aim(stage, {wcx, eye_y, wcz}, {wcx, below, wcz}, {0, 0, -1});
    rn::RenderSettings s = detail::check_settings(size, size);
    s.shadow_distance = eye_y - below + 50.0f;
    std::vector<std::uint8_t> px;
    const auto beyond_cut = [&](int qx, int qz) {
        const std::int64_t gx = static_cast<std::int64_t>(cx) * q + qx, gz = static_cast<std::int64_t>(cz) * q + qz;
        if (gx < 0 || gz < 0 || gx >= static_cast<std::int64_t>(g.count_x) * q || gz >= static_cast<std::int64_t>(g.count_z) * q) return false;
        const std::vector<std::uint8_t>* there = tiles.quads(static_cast<std::uint32_t>(gx / q), static_cast<std::uint32_t>(gz / q));
        return there != nullptr && (*there)[static_cast<std::size_t>(gz % q) * q + static_cast<std::size_t>(gx % q)] == kCutQuad;
    };
    const auto inside = [&](std::uint32_t x, std::uint32_t y) {
        const float wx = wcx + ((static_cast<float>(x) + 0.5f) / static_cast<float>(size) * 2.0f - 1.0f) * half;
        const float wz = wcz - (1.0f - (static_cast<float>(y) + 0.5f) / static_cast<float>(size) * 2.0f) * half;
        const float lx = (wx - static_cast<float>(x0)) / spacing, lz = (wz - static_cast<float>(z0)) / spacing;
        const float fx = lx - std::floor(lx), fz = lz - std::floor(lz);
        if (fx < 0.05f || fx > 0.95f || fz < 0.05f || fz > 0.95f) return 2;
        const int qx = jage::core::saturate_cast<int>(std::floor(lx)), qz = jage::core::saturate_cast<int>(std::floor(lz));
        // a hole that goes on in a neighbour belongs to that tile's check
        if (qx < 0 || qz < 0 || qx >= static_cast<int>(q) || qz >= static_cast<int>(q)) return beyond_cut(qx, qz) ? 2 : 0;
        return cut[static_cast<std::size_t>(qz) * q + static_cast<std::size_t>(qx)] == kCutQuad ? 1 : 0;
    };
    const auto clear = [&](std::size_t i) { return px[i * 4] == 255 && px[i * 4 + 1] == 0 && px[i * 4 + 2] == 255; };
    // forward: the clear colour through the hole and nowhere else
    for (int f = 0; f < 2; ++f) if (!rnd.render_to_image(stage.world, s, px, error)) return false;
    std::set<std::uint32_t> slots;
    for (const TerrainNode& n : tr->last_nodes()) if (n.cut) slots.insert(n.slot);
    out.hole_chunks = static_cast<std::uint32_t>(slots.size());
    out.hole_nodes = tr->stats().hole_nodes;
    for (std::uint32_t y = 0; y < size; ++y)
        for (std::uint32_t x = 0; x < size; ++x) {
            const std::size_t i = static_cast<std::size_t>(y) * size + x;
            const int where = inside(x, y);
            if (where == 1) { ++out.footprint; if (clear(i)) ++out.open; }
            else if (where == 0 && clear(i)) ++out.open_outside;
        }
    // the same box from 300 m higher: the cut nodes draw at a coarser level, the hole stays open
    detail::aim(stage, {wcx, eye_y + 300.0f, wcz}, {wcx, below, wcz}, {0, 0, -1});
    stage.world.get<rn::Camera>(stage.camera)->far_plane = eye_y + 300.0f - below + 50.0f;
    for (int f = 0; f < 2; ++f) if (!rnd.render_to_image(stage.world, s, px, error)) return false;
    for (const TerrainNode& n : tr->last_nodes()) if (n.cut) out.far_level = std::max(out.far_level, n.level);
    for (std::uint32_t y = 0; y < size; ++y)
        for (std::uint32_t x = 0; x < size; ++x)
            if (inside(x, y) == 1) { ++out.far_footprint; if (clear(static_cast<std::size_t>(y) * size + x)) ++out.far_open; }
    detail::aim(stage, {wcx, eye_y, wcz}, {wcx, below, wcz}, {0, 0, -1});
    stage.world.get<rn::Camera>(stage.camera)->far_plane = eye_y - below + 50.0f;
    // a flat receiver 20 m under the lowest ground: the prepass sees it through the hole, beyond every ground point of the view
    scene::WorldTerrain tb = t;
    tb.base = std::floor(static_cast<double>(below)) - 1.0;
    WorldTiles under;
    if (!under.open_function(tb, g, &flat_ground, &below, error)) return false;
    std::unique_ptr<TerrainRenderer> receiver = TerrainRenderer::create(rnd, tb, g, 1, TerrainMaterial{}, error);
    if (receiver == nullptr) return false;
    { RenderTile tile; if (!under.bake(cx, cz, tile, error) || !receiver->add(std::move(tile), error)) return false; }
    show->active = true;
    show->far = eye_y - bottom + 10.0f;
    for (int f = 0; f < 2; ++f) if (!rnd.render_to_image(stage.world, s, px, error)) return false;
    show->active = false;
    if (!show->error.empty()) { error = show->error; return false; }
    for (std::uint32_t y = 0; y < size; ++y)
        for (std::uint32_t x = 0; x < size; ++x) {
            const int where = inside(x, y);
            const bool beyond = px[(static_cast<std::size_t>(y) * size + x) * 4] >= 128;
            if (where == 1) { ++out.prepass_footprint; if (beyond) ++out.prepass_open; }
            else if (where == 0 && beyond) ++out.prepass_outside;
        }
    // the casters: the sun straight down lights the receiver through the hole; with the cut nodes cast uncut it stays dark
    s.debug_view = 1;
    for (int pass = 0; pass < 2; ++pass) {
        tr->set_hole_casters(pass == 0);
        for (int f = 0; f < 2; ++f) if (!rnd.render_to_image(stage.world, s, px, error)) return false;
        if (pass == 0) out.hole_draws = tr->stats().hole_draws;
        for (std::uint32_t y = 0; y < size; ++y)
            for (std::uint32_t x = 0; x < size; ++x) {
                if (inside(x, y) != 1) continue;
                const bool lit = px[(static_cast<std::size_t>(y) * size + x) * 4] >= 128;
                if (pass == 0) { ++out.receiver; if (lit) ++out.receiver_lit; }
                else if (lit) ++out.control_lit;
            }
    }
    tr->set_hole_casters(true);
    if (const std::string gpu = rhi::gpu_error_text(dev); !gpu.empty()) { error = gpu; return false; }
    return true;
}

bool check_holes(rhi::Device& dev, std::uint32_t size, HolesReport& out, std::string& error) {
    scene::WorldTerrain t;
    t.set = true; t.samples = 513; t.quantum = 1.0 / 1024.0;
    t.layers = {"ground"};
    scene::WorldGrid g;
    g.cell = 512; g.count_x = 2; g.count_z = 2;
    static const float ground = 0;
    WorldTiles tiles;
    if (!tiles.open_function(t, g, &flat_ground, &ground, error)) return false;
    tiles.set_quads(&hole_quads, nullptr);
    return check_holes(dev, tiles, 1, 1, size, out, error);
}

}  // namespace jage::terrain
