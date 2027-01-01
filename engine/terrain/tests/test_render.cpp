#include "jage/renderer/scene_clipmap_scene.hpp"
// The terrain renderer (manual 15, "Terrain"): one test per acceptance item and per early risk proof.
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <map>
#include <set>
#include <span>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "jage/assets/texture_file.hpp"
#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/core/version.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/renderer/ambient_occlusion.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/decals.hpp"
#include "jage/renderer/graph_materials.hpp"
#include "jage/renderer/math.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/origin.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/synthetic.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/rendergraph/graph.hpp"
#include "jage/shadergraph/codegen.hpp"
#include "jage/shadergraph/graph.hpp"
#include "jage/shadergraph/library.hpp"
#include "jage/shadergraph/tools.hpp"
#include "../../renderer/tests/probe_reader.hpp"
#include "../../renderer/tests/velocity_reader.hpp"
#include "../../rhi/tests/pausable_device.hpp"
#include "slow_producer.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/renderer/quality.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/rhi/device_class.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/rhi/shader_code.hpp"
#include "jage/streaming/builder.hpp"
#include "jage/streaming/client_package.hpp"
#include "jage/streaming/far_terrain.hpp"
#include "jage/streaming/index.hpp"
#include "jage/terrain/render.hpp"
#include "jage/terrain/streamed.hpp"
#include "jage/test/reference.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "jage/test/tolerance.hpp"
#include "../src/render_internal.hpp"

namespace tr = jage::terrain;
namespace rn = jage::renderer;
namespace r = jage::rhi;

namespace {
// a far file of one far tile of flat codes over near tiles of `tile_samples`
std::vector<std::uint8_t> flat_far_file(std::uint32_t tile_samples, double near_cell) {
    jage::streaming::FarTerrainHead h;
    h.count_x = h.count_z = 1; h.tile_samples = tile_samples; h.layers = 1;
    h.cell = 512.0 * 16.0 * near_cell / static_cast<double>(tile_samples - 1); h.quantum = 1.0 / 1024.0;
    const std::size_t codes = (515u * 515u * 2u + 7u) & ~std::size_t{7}, quads = (514u * 514u + 7u) & ~std::size_t{7};
    std::vector<std::uint8_t> out(sizeof h + codes + quads, 0);
    std::memcpy(out.data(), &h, sizeof h);
    const std::uint16_t code = 1000;
    for (std::size_t i = 0; i < 515u * 515u; ++i) std::memcpy(out.data() + sizeof h + i * 2, &code, 2);
    return out;
}
// one row of tiles, heights by global sample from `h`: tile x's neighbours across x only
std::vector<std::unique_ptr<tr::RenderTile>> row_of_tiles(const jage::scene::WorldTerrain& t, std::uint32_t count, float (*h)(int, int)) {
    const std::uint32_t n = t.samples, q = n - 1;
    std::vector<std::vector<float>> heights(count, std::vector<float>(static_cast<std::size_t>(n) * n));
    for (std::uint32_t c = 0; c < count; ++c)
        for (std::uint32_t z = 0; z < n; ++z)
            for (std::uint32_t x = 0; x < n; ++x) heights[c][z * n + x] = h(static_cast<int>(c * q + x), static_cast<int>(z));
    std::vector<std::unique_ptr<tr::RenderTile>> out;
    std::string error;
    for (std::uint32_t c = 0; c < count; ++c) {
        tr::Neighbours nb{};
        if (c > 0) nb[0] = heights[c - 1];
        if (c + 1 < count) nb[1] = heights[c + 1];
        out.push_back(std::make_unique<tr::RenderTile>());
        JAGE_CHECK(tr::bake_tile(t, c, 0, heights[c], nb, *out.back(), error));
    }
    return out;
}
// every line a node edge or a drawn quadrant's edge lies on, inside tiles too: the vertices each side puts on it, those the other lacks
std::uint32_t unmatched_node_edges(std::span<const tr::RenderTile* const> slots, const tr::SampleFrame& f, const tr::LodRanges& r, const jage::schema::Vec3& cam, std::span<const tr::TerrainNode> nodes) {
    std::map<std::pair<int, std::int64_t>, std::array<std::set<std::array<std::uint32_t, 3>>, 2>> lines;
    for (const tr::TerrainNode& n : nodes)
        for (int axis = 0; axis < 2; ++axis)
            for (const std::uint32_t e : {0u, 4u, 8u})
                for (std::uint32_t k = 0; k <= 8; ++k) {
                    bool side[2] = {false, false};  // a drawn quadrant ends at the line (it lies before it), one starts there
                    for (std::uint32_t q = 0; q < 4; ++q) {
                        if (((n.mask >> q) & 1u) == 0) continue;
                        const std::uint32_t along = axis == 0 ? (q & 1u) : (q >> 1), across = axis == 0 ? (q >> 1) : (q & 1u);
                        if (!(across == 0 ? k <= 4 : k >= 4)) continue;
                        side[0] = side[0] || e == along * 4 + 4;
                        side[1] = side[1] || e == along * 4;
                    }
                    if (!side[0] && !side[1]) continue;
                    const jage::schema::Vec3 p = tr::vertex_position(*slots[n.slot], n, f, r, cam, axis == 0 ? e : k, axis == 0 ? k : e);
                    const std::int64_t global = static_cast<std::int64_t>(axis == 0 ? n.chunk_x + static_cast<std::int32_t>(n.local_x) : n.chunk_z + static_cast<std::int32_t>(n.local_z)) + static_cast<std::int64_t>(e << n.level);
                    const std::array<std::uint32_t, 3> bits{std::bit_cast<std::uint32_t>(p.x), std::bit_cast<std::uint32_t>(p.y), std::bit_cast<std::uint32_t>(p.z)};
                    for (std::uint32_t sd = 0; sd < 2; ++sd) if (side[sd]) lines[{axis, global}][sd].insert(bits);
                }
    std::uint32_t unmatched = 0;
    for (const auto& [line, sides] : lines) {
        if (sides[0].empty() || sides[1].empty()) continue;
        for (const auto& v : sides[0]) unmatched += sides[1].contains(v) ? 0u : 1u;
        for (const auto& v : sides[1]) unmatched += sides[0].contains(v) ? 0u : 1u;
    }
    return unmatched;
}
float spike_row(int x, int z) { (void)x; return z == 2 ? 200.0f : 0.0f; }
float spike_row_150(int x, int z) { (void)x; return z == 2 ? 150.0f : 0.0f; }
// *user metres on every sample x = 1 (mod 4), else 0: a level-2 node's triangles flat, its per-pixel normals tilted either way
float ridges(std::int64_t sx, std::int64_t sz, const void* user) { (void)sz; return (sx % 4 + 4) % 4 == 1 ? *static_cast<const float*>(user) : 0.0f; }
float global_z(int x, int z) { (void)x; return static_cast<float>(z); }
}  // namespace

// A 200 m and a 150 m ridge on row z = 2: where a level-1 node meets a level-0 one beside it, at a tile border and inside a tile, every
// vertex the fine side puts on the shared edge is bit for bit one the coarse side puts there (at 150 m a step with k = 1 keeps its floats)
JAGE_TEST(model, a_coarse_node_meets_a_fine_one_vertex_on_vertex_beside_a_200_m_and_a_150_m_spike_at_a_tile_border_and_inside_a_tile) {
    jage::scene::WorldTerrain t;
    t.set = true; t.samples = 513; t.quantum = 1.0 / 256.0; t.layers = {"a"};
    jage::scene::WorldGrid g;
    g.cell = 512.0; g.count_x = 2; g.count_z = 1;
    const tr::SampleFrame f = tr::sample_frame(t, g, {0, 0, 0});
    const tr::LodRanges r = tr::lod_ranges(96, 7, true);
    std::uint32_t border = 0, inside = 0, pairs = 0;
    for (float (*height)(int, int) : {&spike_row, &spike_row_150}) {
        const auto owned = row_of_tiles(t, 2, height);
        const tr::RenderTile* slots[2] = {owned[0].get(), owned[1].get()};
        for (const float eye_x : {415.0f, 159.0f}) {
            std::vector<tr::TerrainNode> nodes;
            const jage::schema::Vec3 cam{eye_x, 1, 0};
            tr::select_nodes(slots, f, r, cam, nodes);
            const float edge = eye_x + 97.0f;
            const tr::TerrainNode* west = tr::node_at(nodes, 0u, edge - 0.5f, 1.0f);
            const tr::TerrainNode* east = tr::node_at(nodes, edge >= 512 ? 1u : 0u, edge + 0.5f, 1.0f);
            if (west != nullptr && east != nullptr && west->level + 1 == east->level) ++pairs;
            if (eye_x > 300) { tr::BorderModelReport rep; tr::check_border_model(slots, f, r, cam, nodes, rep); border += rep.unmatched; }
            else inside += unmatched_node_edges(slots, f, r, cam, nodes);
        }
    }
    std::printf("    level 0 beside level 1 at the ridge in %u of 4 views; unmatched edge vertices: %u at the tile border, %u inside the tile\n", pairs, border, inside);
    JAGE_CHECK(pairs == 4u && border == 0u && inside == 0u);
}

// Tiles (0, 0), (1, 0) and (0, 1) without (1, 1), heights the global z: the three put the same normal on their shared corner sample
JAGE_TEST(model, a_missing_diagonal_tile_leaves_the_three_tiles_normals_at_their_shared_corner_equal) {
    constexpr std::uint32_t kS = 17, kQ = kS - 1;
    jage::scene::WorldTerrain t;
    t.set = true; t.samples = kS; t.quantum = 1.0 / 1024.0; t.layers = {"a"};
    std::vector<std::vector<float>> h(3, std::vector<float>(kS * kS));
    const std::uint32_t at[3][2] = {{0, 0}, {1, 0}, {0, 1}};
    for (std::uint32_t c = 0; c < 3; ++c)
        for (std::uint32_t z = 0; z < kS; ++z)
            for (std::uint32_t x = 0; x < kS; ++x) h[c][z * kS + x] = global_z(static_cast<int>(at[c][0] * kQ + x), static_cast<int>(at[c][1] * kQ + z));
    tr::RenderTile a, b, c;
    std::string error;
    tr::Neighbours na{}, nb{}, nc{};
    na[1] = h[1]; na[3] = h[2];  // (0, 0): +x (1, 0), +z (0, 1)
    nb[0] = h[0]; nb[6] = h[2];  // (1, 0): -x (0, 0), -x +z (0, 1)
    nc[2] = h[0]; nc[5] = h[1];  // (0, 1): -z (0, 0), +x -z (1, 0)
    JAGE_CHECK(tr::bake_tile(t, 0, 0, h[0], na, a, error) && tr::bake_tile(t, 1, 0, h[1], nb, b, error) && tr::bake_tile(t, 0, 1, h[2], nc, c, error));
    const jage::schema::Vec3 sa = tr::sample_normal(a, 1.0f / 1024.0f, 1.0f, kQ, kQ), sb = tr::sample_normal(b, 1.0f / 1024.0f, 1.0f, 0, kQ), sc = tr::sample_normal(c, 1.0f / 1024.0f, 1.0f, kQ, 0);
    std::printf("    corner normal (%g, %g, %g) / (%g, %g, %g) / (%g, %g, %g)\n", static_cast<double>(sa.x), static_cast<double>(sa.y), static_cast<double>(sa.z), static_cast<double>(sb.x), static_cast<double>(sb.y),
                static_cast<double>(sb.z), static_cast<double>(sc.x), static_cast<double>(sc.y), static_cast<double>(sc.z));
    JAGE_CHECK(sa.x == sb.x && sa.y == sb.y && sa.z == sb.z && sa.x == sc.x && sa.y == sc.y && sa.z == sc.z);
}

// The far terrain's level k morphs over the same band as the near terrain's level k + 4, so shared vertices move alike
JAGE_TEST(model, far_level_k_morphs_over_the_band_of_near_level_k_plus_4) {
    const tr::LodRanges n = tr::lod_ranges(96.0f, 7, true, true), f = tr::lod_ranges(96.0f * 16.0f, 7, true, false, true);
    for (std::uint32_t k = 0; k + 4 < 7; ++k) JAGE_CHECK(f.morph_start[k] == n.morph_start[k + 4] && f.morph_end[k] == n.morph_end[k + 4]);
}

// Without the LOD the far terrain draws each cell the near terrain leaves at near's top level, vertex on vertex with it
JAGE_TEST(model, lod_off_the_far_terrain_draws_the_open_cells_at_the_near_top_level) {
    jage::scene::WorldTerrain ft;
    ft.set = true; ft.samples = 513; ft.quantum = 1.0 / 1024.0; ft.layers = {"a"};
    jage::scene::WorldGrid fg;
    fg.cell = 8192.0; fg.count_x = fg.count_z = 1;
    std::vector<std::uint16_t> codes(515u * 515u, 1000);
    std::vector<std::uint8_t> quads(514u * 514u, 0);
    tr::RenderTile tile;
    std::string error;
    JAGE_CHECK(tr::tile_from_codes(ft, 0, 0, codes, 1, quads, tile, error));
    std::vector<std::uint8_t> drawn(16u * 16u, 0);
    drawn[5u * 16u + 7u] = 1;
    const tr::FarCover cover{&drawn, 16, 16, 32, 0};
    const tr::RenderTile* view[1] = {&tile};
    std::vector<tr::TerrainNode> nodes;
    tr::select_nodes(view, tr::sample_frame(ft, fg, {0, 0, 0}), tr::lod_ranges(96.0f * 16.0f, 7, false), {4096, 300, 4096}, nodes, &cover, nullptr);
    JAGE_CHECK(nodes.size() == 255u);
    for (const tr::TerrainNode& n : nodes) JAGE_CHECK(n.level == 2u && !(n.local_x == 7u * 32u && n.local_z == 5u * 32u));
}

// The surface map's apron: a neighbour's first quad across, the tile's own edge past the world, one value for an absent chunk's quad
JAGE_TEST(model, the_surface_apron_takes_the_neighbours_quads_and_every_tile_sees_an_absent_chunks_quad_alike) {
    constexpr std::uint32_t kSamples = 17, kQ = kSamples - 1;
    jage::scene::WorldTerrain t;
    t.set = true; t.samples = kSamples; t.quantum = 1.0 / 1024.0; t.layers = {"a", "b"};
    std::vector<float> flat(static_cast<std::size_t>(kSamples) * kSamples, 0.0f);
    // chunks of a 2 x 2 world, each quad painted (chunk index * 37 + x + z * 3) mod 200, chunk (0, 0) absent
    std::vector<std::vector<std::uint8_t>> paint(4, std::vector<std::uint8_t>(static_cast<std::size_t>(kQ) * kQ));
    for (std::uint32_t c = 0; c < 4; ++c)
        for (std::uint32_t z = 0; z < kQ; ++z)
            for (std::uint32_t x = 0; x < kQ; ++x) paint[c][z * kQ + x] = static_cast<std::uint8_t>((c * 37 + x + z * 3) % 200);
    const auto surface_of = [&](std::uint32_t cx, std::uint32_t cz, tr::RenderTile& tile) {
        std::string error;
        tr::Neighbours nb{};
        JAGE_CHECK(tr::bake_tile(t, cx, cz, flat, nb, tile, error));
        tr::SurfaceNeighbours snb{};
        static constexpr int kIndex[3][3] = {{4, 2, 5}, {0, -1, 1}, {6, 3, 7}};
        for (int dz = -1; dz <= 1; ++dz)
            for (int dx = -1; dx <= 1; ++dx) {
                const int x = static_cast<int>(cx) + dx, z = static_cast<int>(cz) + dz;
                if ((dx == 0 && dz == 0) || x < 0 || z < 0 || x > 1 || z > 1 || (x == 0 && z == 0)) continue;
                snb[static_cast<std::size_t>(kIndex[dz + 1][dx + 1])] = tr::TileSurface{true, paint[static_cast<std::size_t>(z * 2 + x)], {}};
            }
        JAGE_CHECK(tr::bake_surface(tr::TileSurface{true, paint[cz * 2 + cx], {}}, snb, tile, error));
    };
    tr::RenderTile a, b, c;
    surface_of(1, 0, a);
    surface_of(0, 1, b);
    surface_of(1, 1, c);
    const int last = static_cast<int>(kQ) - 1;
    JAGE_CHECK(a.quad(3, 5) == paint[1][5 * kQ + 3]);                      // the tile's own quad through quad()
    JAGE_CHECK(c.quad(-1, 4) == paint[2][4 * kQ + kQ - 1]);                // the -x neighbour's last column
    JAGE_CHECK(a.quad(last + 1, 4) == a.quad(last, 4));                    // past the world's +x edge: its own edge quad
    // the absent chunk (0, 0)'s corner quad, seen by all three tiles around it
    const std::uint8_t corner = paint[1][static_cast<std::size_t>(last) * kQ];
    JAGE_CHECK(a.quad(-1, last) == corner && b.quad(last, -1) == corner && c.quad(-1, -1) == corner);
}

// The cut flag of every level: the node holding a cut quad and each of its ancestors, no other node
JAGE_TEST(model, the_cut_flag_marks_the_node_of_a_cut_quad_at_every_level_and_no_other) {
    jage::scene::WorldTerrain t;
    t.set = true; t.samples = 513; t.quantum = 1.0 / 1024.0; t.layers = {"a"};
    std::vector<float> flat(513u * 513u, 0.0f);
    std::vector<std::uint8_t> cut(512u * 512u, 0);
    cut[300u * 512u + 77u] = 1;
    tr::RenderTile tile;
    std::string error;
    tr::Neighbours nb{};
    JAGE_CHECK(tr::bake_tile(t, 0, 0, flat, nb, tile, error) && tr::bake_surface(tr::TileSurface{true, {}, cut}, tr::SurfaceNeighbours{}, tile, error));
    JAGE_CHECK(tile.cut_quads == 1u && tile.levels == 7u);
    for (std::uint32_t l = 0; l < tile.levels; ++l) {
        const std::uint32_t n = tile.nodes(l), span = tr::kPatchQuads << l, hx = 77u / span, hz = 300u / span;
        std::uint32_t marked = 0;
        for (std::uint32_t z = 0; z < n; ++z)
            for (std::uint32_t x = 0; x < n; ++x) marked += tile.node_cut[tile.level_first[l] + z * n + x];
        JAGE_CHECK(marked == 1u && tile.node_cut[tile.level_first[l] + hz * n + hx] == 1u);
    }
}

// Near tiles around the camera, the far terrain (every 16th sample) around them: no crack pixel where they meet, in four directions;
// the control lifts the far terrain 8 m, which opens the seam
JAGE_TEST(stream, the_far_terrain_meets_the_near_tiles_without_a_crack_and_skips_the_cells_they_draw) {
    auto dev = jage::test::create_native_device("terrain-stream");
    if (!dev) return;
    std::string error;
    tr::WorldTiles tiles;
    JAGE_CHECK(tiles.open_synthetic(32, 32, 512, 513, 1, error));
    const jage::scene::WorldTerrain& t = tiles.terrain();
    jage::scene::WorldTerrain ft = t;
    jage::scene::WorldGrid fg = tiles.grid();
    fg.cell = 512.0 * 16.0; fg.count_x = fg.count_z = 2;
    std::vector<std::uint16_t> grid_codes(1025u * 1025u);
    for (std::uint32_t cz = 0; cz < 32; ++cz)
        for (std::uint32_t cx = 0; cx < 32; ++cx) {
            tr::RenderTile tile;
            JAGE_CHECK(tiles.bake(cx, cz, tile, error));
            for (std::uint32_t z = 0; z <= 32; ++z)
                for (std::uint32_t x = 0; x <= 32; ++x) grid_codes[static_cast<std::size_t>(cz * 32 + z) * 1025u + cx * 32 + x] = tile.code(static_cast<int>(x * 16), static_cast<int>(z * 16));
        }
    const auto run = [&](std::uint32_t lift, std::uint64_t& cracks, std::uint32_t& far_nodes, std::uint32_t& near_nodes) {
        rn::Renderer rnd(*dev);
        JAGE_CHECK(rnd.init(error));
        auto near_r = tr::TerrainRenderer::create(rnd, t, tiles.grid(), 25, tr::TerrainMaterial{}, error);
        auto far_r = tr::TerrainRenderer::create(rnd, ft, fg, 4, tr::TerrainMaterial{}, error);
        JAGE_CHECK(near_r != nullptr && far_r != nullptr && far_r->set_far(*near_r, error));
        near_r->set_morph_top(true);
        for (std::uint32_t z = 14; z <= 18; ++z)
            for (std::uint32_t x = 14; x <= 18; ++x) {
                tr::RenderTile tile;
                JAGE_CHECK(tiles.bake(x, z, tile, error) && near_r->add(std::move(tile), error));
            }
        // the far tiles: the world's codes at stride 16, a one-sample apron clamped at the grid's edge, layer 0
        for (std::uint32_t fz = 0; fz < 2; ++fz)
            for (std::uint32_t fx = 0; fx < 2; ++fx) {
                std::vector<std::uint16_t> codes(515u * 515u);
                for (int j = -1; j <= 513; ++j)
                    for (int i = -1; i <= 513; ++i) {
                        const std::size_t gx = static_cast<std::size_t>(std::clamp(static_cast<int>(fx) * 512 + i, 0, 1024)), gz = static_cast<std::size_t>(std::clamp(static_cast<int>(fz) * 512 + j, 0, 1024));
                        codes[static_cast<std::size_t>(j + 1) * 515u + static_cast<std::size_t>(i + 1)] = static_cast<std::uint16_t>(std::min<std::uint32_t>(grid_codes[gz * 1025u + gx] + lift, 0xFFFFu));
                    }
                std::vector<std::uint8_t> quads(514u * 514u, 0);
                tr::RenderTile tile;
                JAGE_CHECK(tr::tile_from_codes(ft, fx, fz, codes, 1, quads, tile, error) && far_r->add(std::move(tile), error));
            }
        tr::detail::Stage stage;
        tr::detail::stage_view(stage, tr::detail::kClearColor, 40.0f, 60000.0f);
        rn::RenderSettings s = tr::detail::check_settings(640, 360);
        s.shadows = false;
        std::vector<std::uint8_t> px;
        cracks = 0; far_nodes = near_nodes = 0;
        const jage::schema::Vec3 eye{8192 + 256, 180, 8192 + 256};
        for (int d = 0; d < 4; ++d) {
            const float a = static_cast<float>(d) * 1.5707963f;
            tr::detail::aim(stage, eye, {eye.x + std::cos(a) * 1000.0f, eye.y - 470.0f, eye.z + std::sin(a) * 1000.0f});
            for (int f = 0; f < 2; ++f) JAGE_CHECK(rnd.render_to_image(stage.world, s, px, error));
            far_nodes += far_r->stats().camera_nodes;
            near_nodes += near_r->stats().camera_nodes;
            for (std::size_t i = 0; i < px.size(); i += 4) if (px[i] == 255 && px[i + 1] == 0 && px[i + 2] == 255) ++cracks;
        }
        // the far terrain draws none of the near tiles' cells
        for (const tr::TerrainNode& n : far_r->last_nodes()) {
            const float cx = (n.lo.x + n.hi.x) * 0.5f + rnd.render_origin().x, cz = (n.lo.z + n.hi.z) * 0.5f + rnd.render_origin().z;
            JAGE_CHECK(!(cx > 14 * 512 && cx < 19 * 512 && cz > 14 * 512 && cz < 19 * 512));
        }
    };
    std::uint64_t cracks = 0, control = 0;
    std::uint32_t far_nodes = 0, near_nodes = 0, cf = 0, cn = 0;
    run(0, cracks, far_nodes, near_nodes);
    run(8u * 1024u, control, cf, cn);
    std::printf("    4 views: %u near and %u far nodes drawn, %llu crack pixels; the far terrain 8 m higher %llu\n", near_nodes, far_nodes, static_cast<unsigned long long>(cracks), static_cast<unsigned long long>(control));
    JAGE_CHECK(near_nodes > 0u && far_nodes > 0u);
    JAGE_CHECK(cracks == 0u);
    JAGE_CHECK(control > 0u);
}

// Bug: ground wholly out of view asked for its programs with the turn that showed it.
JAGE_TEST(streamed, ground_out_of_view_has_its_programs_before_the_turn_that_shows_it) {
    const jage::jobs::ScopedStart own_jobs;
    auto dev = jage::test::create_native_device("terrain-out-of-view");
    if (!dev) return;
    std::string error;
    tr::WorldTiles tiles;
    JAGE_CHECK(tiles.open_synthetic(1, 1, 512, 513, 1, error));
    for (const bool ahead : {false, true}) {
        rn::Renderer rnd(*dev);
        JAGE_CHECK(rnd.init(error));
        auto t = tr::TerrainRenderer::create(rnd, tiles.terrain(), tiles.grid(), 1, tr::TerrainMaterial{}, error);
        JAGE_CHECK(t != nullptr);
        if (t == nullptr) return;
        tr::RenderTile tile;
        JAGE_CHECK(tiles.bake(0, 0, tile, error) && t->add(std::move(tile), error));
        tr::detail::Stage stage;
        tr::detail::stage_view(stage, tr::detail::kClearColor, 40.0f, 6000.0f);
        tr::detail::aim(stage, {256, 400, 256}, {256, 2000, 300});
        rn::RenderSettings s = tr::detail::check_settings(96, 64);
        s.shadows = false;
        std::vector<std::uint8_t> px;
        const auto draw = [&] {
            stage.world.advance_tick();
            JAGE_CHECK(rnd.render_to_image(stage.world, s, px, error));
        };
        rnd.set_world_programs_ahead(ahead);
        rnd.set_threaded_pipelines(true, 0, 0);
        rnd.start_is_over();
        int still = 0;
        for (const jage::test::HangDeadline limit(120.0); limit.open() && still < 3;) {
            draw();
            still = rnd.off_frame_work().unfinished == 0 && rnd.world_programs().unfinished == 0 ? still + 1 : 0;
        }
        JAGE_CHECK(still == 3 && t->stats().camera_nodes == 0);
        const std::uint64_t named = rnd.world_programs().asked, counted = rnd.threaded_jobs_asked();
        tr::detail::aim(stage, {256, 400, 256}, {256, 0, 300});
        draw();
        const std::uint64_t asked = rnd.threaded_jobs_asked() - counted;
        std::printf("    %s: %llu draws named, %u nodes in view after the turn, which asked for %llu jobs\n", ahead ? "with what the world holds" : "with what is in view alone", static_cast<unsigned long long>(named),
                    t->stats().camera_nodes, static_cast<unsigned long long>(asked));
        JAGE_CHECK(t->stats().camera_nodes != 0 && (named != 0) == ahead && (asked == 0) == ahead);
        rnd.set_threaded_pipelines(false);
    }
}

JAGE_TEST(streamed, a_direct_terrain_copy_keeps_its_slot_until_the_pause_ends) {
    auto native = jage::test::create_native_device("terrain-slot");
    if (!native) return;
    const auto caps = native->capabilities();
    r::testing::PausableDevice dev(std::move(native), caps);
    std::string error;
    rn::Renderer rnd(dev);
    JAGE_CHECK(rnd.init(error));
    tr::WorldTiles tiles;
    JAGE_CHECK(tiles.open_synthetic(2, 2, 128, 129, 1, error));
    auto ground = tr::TerrainRenderer::create(rnd, tiles.terrain(), tiles.grid(), 1, tr::TerrainMaterial{}, error);
    JAGE_CHECK(ground != nullptr);
    if (!ground) return;
    tr::RenderTile tile;
    JAGE_CHECK(tiles.bake(0, 0, tile, error));
    for (const bool hang : {false, true}) {
        if (hang && caps.backend != r::Backend::Metal) break;
        dev.wait_idle();
        const auto before = dev.submitted_value(r::QueueType::Graphics);
        if (hang) dev.pause(true);
        else dev.pause_for_checks(2);
        const bool ok = hang ? ground->update(0, 0, {0, 0, 1, 1}, tile.codes, 1, error) : ground->add(tile, error);
        dev.resume();
        r::wait_for_pause(dev);
        std::printf("    %s pause: terrain slot fence %llu, refused %llu\n", hang ? "injected" : "simulated",
                    static_cast<unsigned long long>(ground->stats().upload_value), static_cast<unsigned long long>(dev.refused_submits()));
        JAGE_CHECK(ok && ground->stats().upload_value > before && dev.refused_submits() == 0);
    }
}

// One tile per upload step without time, a tile without a free slot waits for one, a released cell leaves at the next step;
// tiles under 129 samples get no far terrain
JAGE_TEST(streamed, tiles_upload_one_a_late_frame_wait_for_a_free_slot_and_leave_when_released) {
    auto dev = jage::test::create_native_device("terrain-streamed");
    if (!dev) return;
    std::string error;
    rn::Renderer rnd(*dev);
    JAGE_CHECK(rnd.init(error));
    jage::scene::WorldGrid grid;
    grid.cell = 128.0; grid.count_x = grid.count_z = 4;
    auto st = tr::StreamedTerrain::create(rnd, flat_far_file(129, 128.0), grid, tr::TerrainMaterial{}, 2, 64, error);
    JAGE_CHECK(st != nullptr && st->far_terrain() != nullptr);
    if (st == nullptr) return;
    constexpr std::uint32_t kS = 129;
    jage::streaming::ClientTerrainHead head;
    head.samples = kS; head.apron = 2; head.quantum = 1.0 / 1024.0;
    const std::vector<std::uint16_t> codes((kS + 4u) * (kS + 4u), 1000);
    const std::vector<std::uint8_t> quads((kS + 1u) * (kS + 1u), 0);
    const jage::streaming::ClientTerrain view{&head, codes, quads, {}, {}, {}};
    const std::uint64_t each = tr::tile_upload_bytes(kS);
    for (std::uint32_t c = 0; c < 3; ++c) st->want(c, c, 0, view);
    st->upload(0);
    JAGE_CHECK(st->counters().added == 1u && st->counters().frame_bytes == each && !st->ready(1));
    st->upload(0);
    st->upload(0);
    tr::StreamedTerrainCounters k = st->counters();
    JAGE_CHECK(k.added == 2u && k.slot_misses == 1u && st->ready(2));
    st->release(0);
    st->upload(0);
    k = st->counters();
    JAGE_CHECK(k.removed == 1u && k.added == 2u);
    tr::detail::Stage stage;
    tr::detail::stage_view(stage, tr::detail::kClearColor, 40.0f, 6000.0f);
    tr::detail::aim(stage, {256, 120, -200}, {256, 0, 256});
    rn::RenderSettings s = tr::detail::check_settings(160, 90);
    s.shadows = false;
    std::vector<std::uint8_t> px;
    for (int f = 0; f < 4; ++f) JAGE_CHECK(rnd.render_to_image(stage.world, s, px, error));
    st->upload(0);
    k = st->counters();
    std::printf("    added %llu, removed %llu, without a slot at first %llu, resident %u, far tiles %u\n", static_cast<unsigned long long>(k.added), static_cast<unsigned long long>(k.removed),
                static_cast<unsigned long long>(k.slot_misses), k.resident, k.far_tiles);
    JAGE_CHECK(k.added == 3u && k.resident == 2u && k.far_tiles == 1u);
    auto small = tr::StreamedTerrain::create(rnd, flat_far_file(65, 128.0), grid, tr::TerrainMaterial{}, 2, 64, error);
    JAGE_CHECK(small != nullptr && small->far_terrain() == nullptr && small->counters().far_tiles == 0u);
}

// A tile handed in again while every slot is taken: the add fails and the resident tile stays drawn
JAGE_TEST(pool, a_replacement_without_a_free_slot_keeps_the_resident_tile) {
    auto dev = jage::test::create_native_device("terrain-replace");
    if (!dev) return;
    std::string error;
    rn::Renderer rnd(*dev);
    JAGE_CHECK(rnd.init(error));
    tr::WorldTiles tiles;
    JAGE_CHECK(tiles.open_synthetic(2, 2, 512, 513, 1, error));
    auto t = tr::TerrainRenderer::create(rnd, tiles.terrain(), tiles.grid(), 1, tr::TerrainMaterial{}, error);
    JAGE_CHECK(t != nullptr);
    if (t == nullptr) return;
    tr::RenderTile a, again;
    JAGE_CHECK(tiles.bake(0, 0, a, error) && tiles.bake(0, 0, again, error) && t->add(std::move(a), error));
    const std::uint32_t slot = t->slot_of(0, 0);
    const bool added = t->add(std::move(again), error);
    std::printf("    replacement %s (%s); tile 000_000 %s in slot %u\n", added ? "added" : "refused", error.c_str(), t->resident(0, 0) ? "resident" : "gone", t->slot_of(0, 0));
    JAGE_CHECK(!added && t->resident(0, 0) && t->slot_of(0, 0) == slot && t->stats().resident == 1u);
}

namespace {
std::vector<tr::TerrainLayer> stones_and_sand(bool masks);
}  // namespace

// A terrain's store keys name it among its renderer's terrains alone, so the opaque order does not follow what ran before in the process
JAGE_TEST(pool, a_terrains_keys_count_only_the_terrains_of_its_own_renderer) {
    auto dev = jage::test::create_native_device("terrain-keys");
    if (!dev) return;
    std::string error;
    tr::WorldTiles tiles;
    JAGE_CHECK(tiles.open_synthetic(2, 2, 512, 513, 1, error));
    rn::Renderer first(*dev);
    JAGE_CHECK(first.init(error));
    auto before = tr::TerrainRenderer::create(first, tiles.terrain(), tiles.grid(), 1, tr::TerrainMaterial{}, error);
    JAGE_CHECK(before != nullptr && first.meshes().find("terrain-1-patch") != 0);
    rn::Renderer rnd(*dev);
    JAGE_CHECK(rnd.init(error));
    auto a = tr::TerrainRenderer::create(rnd, tiles.terrain(), tiles.grid(), 1, tr::TerrainMaterial{}, error);
    auto b = tr::TerrainRenderer::create(rnd, tiles.terrain(), tiles.grid(), 1, tr::TerrainMaterial{}, error);
    JAGE_CHECK(a != nullptr && b != nullptr);
    JAGE_CHECK(rnd.meshes().find("terrain-1-patch") != 0 && rnd.meshes().find("terrain-2-patch") != 0 && rnd.materials().find("terrain-2-material") != rn::MaterialStore::kNoMaterial);
    // a name its terrain gave back is the next one's
    a.reset();
    JAGE_CHECK(rnd.meshes().find("terrain-1-patch") == 0);
    auto c = tr::TerrainRenderer::create(rnd, tiles.terrain(), tiles.grid(), 1, tr::TerrainMaterial{}, error);
    JAGE_CHECK(c != nullptr && rnd.meshes().find("terrain-1-patch") != 0 && rnd.meshes().find("terrain-3-patch") == 0);
    // every texture a terrain makes goes with it, so the next terrain of that name makes its own
    jage::scene::WorldTerrain t;
    t.set = true; t.samples = 129; t.quantum = 1.0 / 1024.0; t.layers = {"stones", "sand"};
    jage::scene::WorldGrid g;
    g.cell = 128; g.count_x = 1; g.count_z = 1;
    tr::TerrainMaterial masked;
    masked.layers = stones_and_sand(true);
    masked.compression = tr::LayerCompression::None;
    auto d = tr::TerrainRenderer::create(rnd, t, g, 1, masked, error);
    JAGE_CHECK(d != nullptr);
    const char* made[] = {"terrain-3-albedo", "terrain-3-mask"};
    for (const char* k : made) JAGE_CHECK(rnd.textures().find(k) != 0);
    d.reset();
    for (const char* k : made) JAGE_CHECK(rnd.textures().find(k) == 0);
}

// With the terrain off the cascades fit the scene as they do without a terrain: the off-state changes no other image
JAGE_TEST(off, terrain_off_leaves_the_shadow_levels_fitted_to_the_scene) {
    auto dev = jage::test::create_native_device("terrain-fit");
    if (!dev) return;
    std::string error;
    rn::Renderer rnd(*dev);
    JAGE_CHECK(rnd.init(error));
    tr::detail::Stage stage;
    tr::detail::stage_view(stage, tr::detail::kClearColor, 60.0f, 5000.0f);
    tr::detail::aim(stage, {0, 3, 0}, {6, 1, 6});
    const std::uint32_t cube = rnd.meshes().add_primitive("terrain-test/cube", rn::make_cube(1));
    const std::uint64_t lit = rnd.create_material("terrain-test/lit", rn::RuntimeMaterial("Lit"));
    const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
    const jage::ecs::Entity e = stage.world.create(types);
    stage.world.get<jage::scene::Transform>(e)->position = {6, 1, 6};
    rn::MeshRenderer* mr = stage.world.get<rn::MeshRenderer>(e);
    mr->mesh.id = 776001; mr->material.id = lit;
    rnd.bind_mesh(mr->mesh.id, cube);
    rn::RenderSettings s = tr::detail::check_settings(160, 90);
    s.shadows = true;
    s.shadow_distance = 2000;
    std::vector<std::uint8_t> px;
    JAGE_CHECK(rnd.render_to_image(stage.world, s, px, error));
    const float alone = rnd.shadow_level_ends()[3];
    tr::WorldTiles tiles;
    JAGE_CHECK(tiles.open_synthetic(2, 2, 512, 513, 1, error));
    auto t = tr::TerrainRenderer::create(rnd, tiles.terrain(), tiles.grid(), 4, tr::TerrainMaterial{}, error);
    JAGE_CHECK(t != nullptr);
    if (t == nullptr) return;
    for (std::uint32_t k = 0; k < 4; ++k) { tr::RenderTile tile; JAGE_CHECK(tiles.bake(k % 2, k / 2, tile, error) && t->add(std::move(tile), error)); }
    s.terrain = false;
    JAGE_CHECK(rnd.render_to_image(stage.world, s, px, error));
    const float off = rnd.shadow_level_ends()[3];
    s.terrain = true;
    JAGE_CHECK(rnd.render_to_image(stage.world, s, px, error));
    const float on = rnd.shadow_level_ends()[3];
    std::printf("    cascades end at %.1f m without a terrain, %.1f m with it off, %.1f m with it on\n", static_cast<double>(alone), static_cast<double>(off), static_cast<double>(on));
    JAGE_CHECK(off == alone && on > alone);
}

// The lying snow (manual 38, "Lying snow") has one law: the world terrain and a Lit plane at its height carry the same patches, so no seam shows
JAGE_TEST(snow, the_terrain_and_a_lit_plane_at_its_height_carry_the_same_patches) {
    auto dev = jage::test::create_native_device("terrain-snow");
    if (!dev) return;
    std::string error;
    rn::Renderer rnd(*dev);
    JAGE_CHECK(rnd.init(error));
    jage::scene::WorldTerrain wt;
    wt.set = true; wt.samples = 513; wt.quantum = 1.0 / 1024.0; wt.layers = {"ground"};
    jage::scene::WorldGrid wg;
    wg.cell = 512.0; wg.count_x = wg.count_z = 1;
    tr::WorldTiles tiles;
    JAGE_CHECK(tiles.open_function(wt, wg, [](std::int64_t, std::int64_t, const void*) { return 0.0f; }, nullptr, error));
    const tr::TerrainMaterial ground;
    auto t = tr::TerrainRenderer::create(rnd, wt, wg, 1, ground, error);
    tr::RenderTile tile;
    JAGE_CHECK(t != nullptr && tiles.bake(0, 0, tile, error) && t->add(std::move(tile), error));
    if (t == nullptr) return;
    tr::detail::Stage stage;
    tr::detail::stage_view(stage, tr::detail::kClearColor, 50.0f, 2000.0f);
    tr::detail::aim(stage, {256, 40, 256}, {256, 0, 256}, {0, 0, -1});
    const jage::ecs::Entity plane = stage.world.create<jage::scene::Transform, rn::MeshRenderer>();
    rn::RuntimeMaterial lit("Lit");
    JAGE_CHECK(lit.set_color("_BaseColor", ground.color) && lit.set_float("_Smoothness", ground.smoothness));
    rn::MeshRenderer* mr = stage.world.get<rn::MeshRenderer>(plane);
    mr->mesh.id = 386011; mr->material.id = rnd.create_material("terrain-snow/lit", lit);
    rnd.bind_mesh(mr->mesh.id, rnd.meshes().add_primitive("terrain-snow/plane", rn::make_plane(64, 1)));
    constexpr std::uint32_t kSide = 256;
    rn::RenderSettings s = tr::detail::check_settings(kSide, kSide);
    s.shadows = s.terrain_shadows = false;
    rn::FrameOverride::LyingSnow& snow = rnd.frame_override().snow;
    snow.height = -10; snow.steepest = 0.6428f; snow.whole = 0.7660f; snow.towards[0] = 0.6f; snow.towards[1] = 0.8f;
    std::vector<float> shots[2][3];  // the terrain, then the plane: bare, half the snow, closed
    for (int k = 0; k < 2; ++k) {
        s.terrain = k == 0;
        stage.world.get<jage::scene::Transform>(plane)->position = {256, k == 0 ? -30.0f : 0.0f, 256};
        stage.world.advance_tick();
        for (int a = 0; a < 3; ++a) {
            snow.amount = 0.5f * static_cast<float>(a);
            JAGE_CHECK(rnd.render_to_float(stage.world, s, shots[k][a], error) && shots[k][a].size() == std::size_t{kSide} * kSide * 4);
            if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
        }
    }
    std::size_t unlike = 0, covered = 0;
    double apart = 0;
    for (std::size_t i = 1; i < std::size_t{kSide} * kSide * 4; i += 4) {
        bool under[2];
        for (int k = 0; k < 2; ++k) under[k] = 2 * (shots[k][1][i] - shots[k][0][i]) > shots[k][2][i] - shots[k][0][i];
        unlike += under[0] != under[1] ? 1u : 0u;
        covered += under[0] ? 1u : 0u;
        apart += std::fabs(static_cast<double>(shots[0][2][i]) / std::max(static_cast<double>(shots[1][2][i]), 1e-9) - 1);
    }
    const double pixels = static_cast<double>(kSide) * kSide;
    std::printf("    %.3f of the terrain under half the snow, %.4f of the pixels unlike the plane's, closed snow %.4f apart\n", static_cast<double>(covered) / pixels, static_cast<double>(unlike) / pixels, apart / pixels);
    JAGE_CHECK(static_cast<double>(covered) > 0.15 * pixels && static_cast<double>(covered) < 0.85 * pixels);
    JAGE_CHECK(static_cast<double>(unlike) < 0.05 * pixels && apart < 0.05 * pixels);
}

// A point light on rendering layer 2 beside the terrain (layer 1): the terrain's image is the one without the light; on layer 1 it lights
JAGE_TEST(layers, a_light_on_another_rendering_layer_leaves_the_terrain_unlit) {
    auto dev = jage::test::create_native_device("terrain-layers");
    if (!dev) return;
    std::string error;
    rn::Renderer rnd(*dev);
    JAGE_CHECK(rnd.init(error));
    tr::WorldTiles tiles;
    JAGE_CHECK(tiles.open_synthetic(2, 2, 512, 513, 1, error));
    auto t = tr::TerrainRenderer::create(rnd, tiles.terrain(), tiles.grid(), 4, tr::TerrainMaterial{}, error);
    JAGE_CHECK(t != nullptr);
    if (t == nullptr) return;
    for (std::uint32_t k = 0; k < 4; ++k) { tr::RenderTile tile; JAGE_CHECK(tiles.bake(k % 2, k / 2, tile, error) && t->add(std::move(tile), error)); }
    tr::RenderTile probe;
    JAGE_CHECK(tiles.bake(1, 1, probe, error));
    const float ground = static_cast<float>(tiles.terrain().base + static_cast<double>(probe.code(0, 0)) * tiles.terrain().quantum);
    tr::detail::Stage stage;
    tr::detail::stage_view(stage, tr::detail::kClearColor, 50.0f, 5000.0f);
    tr::detail::aim(stage, {512, ground + 40, 470}, {512, ground, 512});
    rn::RenderSettings s = tr::detail::check_settings(160, 90);
    s.shadows = false;
    std::vector<std::uint8_t> dark, other, same;
    JAGE_CHECK(rnd.render_to_image(stage.world, s, dark, error));
    const jage::ecs::Entity lamp = stage.world.create<jage::scene::Transform, rn::Light>();
    stage.world.get<jage::scene::Transform>(lamp)->position = {512, ground + 6, 512};
    rn::Light* l = stage.world.get<rn::Light>(lamp);
    l->kind = rn::LightKind::Point; l->range = 40; rn::set_reference_intensity(*l, 40); l->shadows = false; l->layers = 2;
    JAGE_CHECK(rnd.render_to_image(stage.world, s, other, error));
    l->layers = 1;
    JAGE_CHECK(rnd.render_to_image(stage.world, s, same, error));
    std::uint32_t lit_other = 0, lit_same = 0;
    for (std::size_t i = 0; i < dark.size(); ++i) {
        lit_other += other[i] > dark[i] + 2 ? 1u : 0u;
        lit_same += same[i] > dark[i] + 2 ? 1u : 0u;
    }
    std::printf("    channels the lamp brightens: %u on layer 2, %u on layer 1\n", lit_other, lit_same);
    JAGE_CHECK(lit_other == 0u && lit_same > 0u);
}

// A screen-space decal with decal layers on, over the terrain (layer 1): on layer 2 the terrain's image stays as without it, on layer 1
// the decal marks it
JAGE_TEST(layers, a_decal_on_another_rendering_layer_leaves_the_terrain_unmarked) {
    auto dev = jage::test::create_native_device("terrain-decal-layers");
    if (!dev) return;
    std::string error;
    rn::Renderer rnd(*dev);
    JAGE_CHECK(rnd.init(error));
    tr::WorldTiles tiles;
    JAGE_CHECK(tiles.open_synthetic(1, 1, 512, 513, 1, error));
    auto t = tr::TerrainRenderer::create(rnd, tiles.terrain(), tiles.grid(), 1, tr::TerrainMaterial{}, error);
    JAGE_CHECK(t != nullptr);
    if (t == nullptr) return;
    tr::RenderTile tile;
    JAGE_CHECK(tiles.bake(0, 0, tile, error));
    const float ground = static_cast<float>(tiles.terrain().base + static_cast<double>(tile.code(256, 256)) * tiles.terrain().quantum);
    JAGE_CHECK(t->add(std::move(tile), error));
    rn::DecalSettings ds;
    ds.technique = rn::DecalSettings::Technique::ScreenSpace;
    ds.decal_layers = true;
    rnd.add_feature(std::make_unique<rn::DecalFeature>(ds));
    jage::assets::Image red;
    red.width = red.height = 4;
    red.format = jage::assets::PixelFormat::RGBA8;
    for (int k = 0; k < 16; ++k) red.pixels.insert(red.pixels.end(), {255, 0, 0, 255});
    rn::MaterialAsset a;
    a.shader = "Decal"; a.decal.affects_normal = false; a.textures["Base_Map"] = "red";
    std::vector<std::string> issues;
    const std::uint32_t material = rn::add_decal_material_asset(rnd.decal_materials(), rnd.textures(), "terrain-red", a, [&](const std::string& ref, jage::assets::Image& img) { if (ref != "red") return false; img = red; return true; }, issues);
    JAGE_CHECK(issues.empty());
    tr::detail::Stage stage;
    tr::detail::stage_view(stage, tr::detail::kClearColor, 50.0f, 5000.0f);
    tr::detail::aim(stage, {256, ground + 40, 214}, {256, ground, 256});
    rn::RenderSettings s = tr::detail::check_settings(160, 90);
    s.shadows = false;
    std::vector<std::uint8_t> plain, other, same;
    JAGE_CHECK(rnd.render_to_image(stage.world, s, plain, error));
    const jage::ecs::Entity e = stage.world.create<jage::scene::Transform, rn::DecalProjector>();
    stage.world.get<jage::scene::Transform>(e)->position = {256, ground + 50, 256};
    stage.world.get<jage::scene::Transform>(e)->rotation = rn::quat_from_euler_degrees(-90, 0, 0);
    rn::DecalProjector* d = stage.world.get<rn::DecalProjector>(e);
    d->size = {30, 30, 200}; d->pivot = {0, 0, -100}; d->rendering_layers = 2; d->material.id = 9001;
    rnd.bind_decal_material(9001, material);
    JAGE_CHECK(rnd.render_to_image(stage.world, s, other, error));
    d->rendering_layers = 1;
    JAGE_CHECK(rnd.render_to_image(stage.world, s, same, error));
    std::uint32_t marked_other = 0, marked_same = 0;
    for (std::size_t i = 0; i < plain.size(); ++i) {
        marked_other += other[i] + 2 < plain[i] || other[i] > plain[i] + 2 ? 1u : 0u;
        marked_same += same[i] + 2 < plain[i] || same[i] > plain[i] + 2 ? 1u : 0u;
    }
    std::printf("    channels the decal changes: %u on layer 2, %u on layer 1%s%s\n", marked_other, marked_same, error.empty() ? "" : ": ", error.c_str());
    JAGE_CHECK(marked_other == 0u && marked_same > 1000u);
}

// A far terrain draws with its near terrain's rendering layers, set before or after the pairing
JAGE_TEST(layers, a_far_terrain_takes_its_near_terrains_rendering_layers) {
    auto dev = jage::test::create_native_device("terrain-far-layers");
    if (!dev) return;
    std::string error;
    rn::Renderer rnd(*dev);
    JAGE_CHECK(rnd.init(error));
    tr::WorldTiles tiles;
    JAGE_CHECK(tiles.open_synthetic(32, 32, 512, 513, 1, error));
    jage::scene::WorldGrid fg = tiles.grid();
    fg.cell = 512.0 * 16.0; fg.count_x = fg.count_z = 2;
    auto near_r = tr::TerrainRenderer::create(rnd, tiles.terrain(), tiles.grid(), 1, tr::TerrainMaterial{}, error);
    auto far_r = tr::TerrainRenderer::create(rnd, tiles.terrain(), fg, 1, tr::TerrainMaterial{}, error);
    JAGE_CHECK(near_r != nullptr && far_r != nullptr);
    if (near_r == nullptr || far_r == nullptr) return;
    near_r->set_rendering_layers(6);
    JAGE_CHECK(far_r->set_far(*near_r, error));
    const std::uint32_t paired = far_r->rendering_layers();
    near_r->set_rendering_layers(9);
    std::printf("    far terrain's layers: %u after pairing with a near on 6, %u after the near moved to 9\n", paired, far_r->rendering_layers());
    JAGE_CHECK(paired == 6u && far_r->rendering_layers() == 9u);
}

// The census asks the terrain's prepass with the rendering layers target of both variants, with no terrain made
JAGE_TEST(census, the_census_asks_the_terrain_prepass_with_the_rendering_layers_target) {
    auto dev = jage::test::create_native_device("terrain-census");
    if (!dev) return;
    namespace sh = jage::shaders;
    namespace p = jage::platform;
    std::string error;
    rn::Renderer rnd(*dev);
    JAGE_CHECK(rnd.init(error));
    const jage::test::TempDir log_tmp_1("terrain-census");
    const std::string log = log_tmp_1.child("file.txt");
    sh::set_request_log(log);
    rn::RenderSettings s;
    s.width = s.height = 32;
    (void)rnd.census(s, rn::ShaderCensus{});
    sh::set_request_log("");
    std::string text;
    JAGE_CHECK(p::read_text(log, text));
    (void)p::remove_file(log);
    std::uint32_t plain = 0, layered = 0;
    for (const char* entry : {"\tfsTerrainDepthNormals\t", "\tfsTerrainHolesDepthNormals\t"})
        for (std::size_t at = text.find(entry); at != std::string::npos; at = text.find(entry, at + 1)) {
            const std::size_t end = text.find('\n', at);
            (text.substr(at, end - at).find("JAGE_PREPASS_LAYERS=1") != std::string::npos ? layered : plain) += 1;
        }
    std::printf("    terrain prepass asks: %u plain, %u with the layers target\n", plain, layered);
    JAGE_CHECK(plain >= 2u && layered >= 2u);
}

// A one-tile world has no shared border: the crack check finishes with none and draws no level-pair view
JAGE_TEST(cracks, a_one_tile_world_has_no_border_and_no_pair_view) {
    auto dev = jage::test::create_native_device("terrain-cracks-one");
    if (!dev) return;
    std::string error;
    tr::WorldTiles tiles;
    JAGE_CHECK(tiles.open_synthetic(1, 1, 512, 513, 1, error));
    tr::CrackOptions o;
    o.width = 64; o.height = 36; o.ridge = false;
    tr::CrackReport rep;
    const bool ok = tr::check_cracks(*dev, tiles, o, rep, error);
    std::printf("    %s: %u borders, %u views%s%s\n", ok ? "done" : "failed", rep.borders, rep.views, error.empty() ? "" : ": ", error.c_str());
    JAGE_CHECK(ok && rep.borders == 0u && rep.views == 0u);
}

// Flat level-2 triangles under ridges of 1 m and 4 m (per-pixel normals 27 and 63 degrees off the triangle), a sun 5 degrees high: the
// shadow filter takes the triangle's plane, so nothing shades the flat ground; the image equals the one without terrain casters
namespace {
void flat_triangles_take_no_shadow_on(std::unique_ptr<r::Device> dev, const char* name) {
    if (!dev) return;
    for (const float rise : {1.0f, 4.0f}) {
        std::string error;
        rn::Renderer rnd(*dev);
        JAGE_CHECK(rnd.init(error));
        jage::scene::WorldTerrain t;
        t.set = true; t.samples = 513; t.quantum = 1.0 / 1024.0; t.layers = {"a"};
        jage::scene::WorldGrid g;
        g.cell = 512.0; g.count_x = g.count_z = 1;
        tr::WorldTiles tiles;
        JAGE_CHECK(tiles.open_function(t, g, &ridges, &rise, error));
        auto tr_ = tr::TerrainRenderer::create(rnd, t, g, 1, tr::TerrainMaterial{}, error);
        JAGE_CHECK(tr_ != nullptr);
        if (tr_ == nullptr) return;
        tr::RenderTile tile;
        JAGE_CHECK(tiles.bake(0, 0, tile, error) && tr_->add(std::move(tile), error));
        tr_->set_uniform_level(2);
        tr::detail::Stage stage;
        tr::detail::stage_view(stage, tr::detail::kClearColor, 50.0f, 3000.0f, {-0.9962f, -0.0872f, 0.0f});
        tr::detail::aim(stage, {256, 40, 180}, {256, 0, 256});
        rn::RenderSettings s = tr::detail::check_settings(320, 180);
        s.shadows = true;
        s.shadow_distance = 400;
        std::vector<std::uint8_t> with, without;
        JAGE_CHECK(rnd.render_to_image(stage.world, s, with, error));
        s.terrain_shadows = false;
        JAGE_CHECK(rnd.render_to_image(stage.world, s, without, error));
        std::uint32_t darker = 0, ground = 0;
        for (std::size_t i = 0; i + 3 < with.size() && i + 3 < without.size(); i += 4) {
            if (without[i] == 255 && without[i + 1] == 0 && without[i + 2] == 255) continue;
            ++ground;
            darker += with[i] + 2 < without[i] || with[i + 1] + 2 < without[i + 1] || with[i + 2] + 2 < without[i + 2] ? 1u : 0u;
        }
        std::printf("    %s, %.0f m ridges: %u ground pixels, %u darker with the terrain's casters\n", name, static_cast<double>(rise), ground, darker);
        JAGE_CHECK(ground > 10000u && darker == 0u);
    }
}
}  // namespace

JAGE_TEST(leaks, flat_triangles_under_1_m_and_4_m_ridged_normals_take_no_shadow_from_a_grazing_sun) {
    flat_triangles_take_no_shadow_on(jage::test::create_native_device("terrain-plane"), "native");
}

// OpenGL ES takes a flat value from a triangle's last vertex: the face patch hands each GL triangle its plane from there, so the
// receiver plane, and with it the image, is the other backends' (manual 08, "Flat values"; manual 15, "Terrain")
JAGE_TEST(leaks, on_the_gl_classes_flat_triangles_under_ridged_normals_take_no_shadow_from_a_grazing_sun) {
    for (const auto& [cls, name] : {std::pair{r::DeviceClass::Gl31, "gl31"}, std::pair{r::DeviceClass::Gl30, "gl30"}})
        flat_triangles_take_no_shadow_on(jage::test::create_gles_device(cls, "the face patch's receiver plane"), name);
}

// R3: with the camera 8 km out, every vertex both tiles put on a shared border is the same float triple, under any render origin
JAGE_TEST(model, border_vertices_are_bit_equal_with_the_camera_at_8_km) {
    std::string error;
    tr::WorldTiles tiles;
    JAGE_CHECK(tiles.open_synthetic(32, 32, 512, 513, 1, error));
    std::vector<std::unique_ptr<tr::RenderTile>> owned;
    std::vector<const tr::RenderTile*> slots;
    for (std::uint32_t z = 14; z < 19; ++z)
        for (std::uint32_t x = 14; x < 19; ++x) {
            owned.push_back(std::make_unique<tr::RenderTile>());
            JAGE_CHECK(tiles.bake(x, z, *owned.back(), error));
            slots.push_back(owned.back().get());
        }
    const tr::LodRanges ranges = tr::lod_ranges(96, 7, true);
    std::uint32_t vertices = 0, edges = 0;
    double worst_ms = 0;
    for (const jage::schema::Vec3 origin : {jage::schema::Vec3{0, 0, 0}, jage::schema::Vec3{8192, 0, 8192}}) {
        const tr::SampleFrame f = tr::sample_frame(tiles.terrain(), tiles.grid(), origin);
        for (const jage::schema::Vec3 eye : {jage::schema::Vec3{8000, 90, 8000}, jage::schema::Vec3{8211.5f, 40, 7700.25f}, jage::schema::Vec3{8600, 300, 8960}}) {
            const jage::schema::Vec3 cam{eye.x - origin.x, eye.y - origin.y, eye.z - origin.z};
            std::vector<tr::TerrainNode> nodes;
            const auto t0 = std::chrono::steady_clock::now();
            tr::select_nodes(slots, f, ranges, cam, nodes);
            worst_ms = std::max(worst_ms, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
            tr::BorderModelReport rep;
            tr::check_border_model(slots, f, ranges, cam, nodes, rep);
            JAGE_CHECK(rep.edges > 0);
            JAGE_CHECK(rep.unmatched == 0u);
            vertices += rep.vertices;
            edges += rep.edges;
        }
    }
    std::printf("    %u border vertices on %u edges, 0 unmatched; selection of 25 chunks at most %.3f ms\n", vertices, edges, worst_ms);
}

// R4: the slot pool's GPU bytes are the array's (samples + 2)^2 texels of two bytes per slot and the patch mesh, nothing per frame beyond the node buffer
JAGE_TEST(pool, the_slot_pool_allocates_its_bytes_and_reuses_freed_slots_after_the_frames_in_flight) {
    auto dev = jage::test::create_native_device("terrain-pool");
    if (!dev) return;
    std::string error;
    rn::Renderer rnd(*dev);
    JAGE_CHECK(rnd.init(error));
    tr::WorldTiles tiles;
    JAGE_CHECK(tiles.open_synthetic(4, 4, 512, 513, 1, error));
    std::unique_ptr<tr::TerrainRenderer> t = tr::TerrainRenderer::create(rnd, tiles.terrain(), tiles.grid(), 64, tr::TerrainMaterial{}, error);
    JAGE_CHECK(t != nullptr);
    if (t == nullptr) return;
    tr::RenderTile a, b;
    JAGE_CHECK(tiles.bake(0, 0, a, error) && tiles.bake(1, 0, b, error));
    JAGE_CHECK(t->add(std::move(a), error));
    const std::uint32_t slot = t->slot_of(0, 0);
    t->remove(0, 0);
    JAGE_CHECK(t->add(std::move(b), error));
    JAGE_CHECK(t->slot_of(1, 0) != slot);
    const std::uint64_t array = 515ull * 515ull * 2ull * 64ull;
    std::vector<std::uint8_t> px;
    jage::ecs::World world;
    rn::RenderSettings s;
    s.width = 64; s.height = 36;
    JAGE_CHECK(rnd.render_to_image(world, s, px, error));
    std::printf("    pool of 64 slots: %llu bytes in the array (%.1f MiB), %llu bytes all told after a frame\n", static_cast<unsigned long long>(array), static_cast<double>(array) / 1048576.0,
                static_cast<unsigned long long>(t->stats().gpu_bytes));
    JAGE_CHECK(t->stats().gpu_bytes >= array);
}

// A slot copy is submitted outside every graph: the frame after it encodes a GPU wait for its queue value, a frame after the queue passed it none
JAGE_TEST(pool, the_frame_after_a_slot_copy_is_ordered_after_it_until_the_queue_passed_it) {
    auto dev = jage::test::create_native_device("terrain-order");
    if (!dev) return;
    std::string error;
    rn::Renderer rnd(*dev);
    JAGE_CHECK(rnd.init(error));
    tr::WorldTiles tiles;
    JAGE_CHECK(tiles.open_synthetic(4, 4, 512, 513, 1, error));
    std::unique_ptr<tr::TerrainRenderer> t = tr::TerrainRenderer::create(rnd, tiles.terrain(), tiles.grid(), 4, tr::TerrainMaterial{}, error);
    JAGE_CHECK(t != nullptr);
    if (t == nullptr) return;
    tr::RenderTile a;
    JAGE_CHECK(tiles.bake(0, 0, a, error) && t->add(std::move(a), error));
    jage::ecs::World world;
    rn::RenderSettings s;
    s.width = 64; s.height = 36;
    r::TextureDesc td;
    td.width = s.width; td.height = s.height;
    td.format = r::Format::RGBA16Float;
    td.usage = r::TextureUsage::CopyDest | r::TextureUsage::CopySource;
    td.name = "terrain-order-target";
    const r::TextureHandle target = dev->create_texture(td);
    jage::rendergraph::Graph graph(*dev);
    const auto frame = [&] {
        dev->begin_frame();
        graph.begin();
        const jage::rendergraph::TextureId id = graph.import_texture(target, r::ResourceState::Common, "terrain-order-target");
        rnd.render(world, graph, id, s);
        graph.export_resource(id, r::ResourceState::Common);
        JAGE_CHECK(graph.compile());
        graph.execute();
        dev->end_frame();
        dev->wait_idle();
    };
    frame();
    const std::uint64_t copy = t->stats().upload_value, first = rnd.ordered_after(r::QueueType::Graphics), first_encoded = graph.waited(r::QueueType::Graphics, r::QueueType::Graphics);
    frame();
    const std::uint64_t second = rnd.ordered_after(r::QueueType::Graphics), second_encoded = graph.waited(r::QueueType::Graphics, r::QueueType::Graphics);
    std::printf("    slot copy at graphics value %llu; the frame after it was given %llu and encoded a wait for %llu, the frame after the queue passed it %llu and %llu\n", static_cast<unsigned long long>(copy),
                static_cast<unsigned long long>(first), static_cast<unsigned long long>(first_encoded), static_cast<unsigned long long>(second), static_cast<unsigned long long>(second_encoded));
    JAGE_CHECK(copy != 0u && first == copy && first_encoded >= copy);
    JAGE_CHECK(second == 0u && second_encoded == 0u);
    dev->destroy(target);
}

// Destroying near before far unlinks and orphans the far terrain (no dangling reads, no draw); destroying far first unlinks near.
JAGE_TEST(pool, destroying_near_or_far_first_unlinks_both_ends_and_orphans_the_far_terrain) {
    auto dev = jage::test::create_native_device("terrain-unlink");
    if (!dev) return;
    std::string error;
    rn::Renderer rnd(*dev);
    JAGE_CHECK(rnd.init(error));
    tr::WorldTiles tiles;
    JAGE_CHECK(tiles.open_synthetic(2, 2, 128, 129, 1, error));
    const jage::scene::WorldTerrain& nt = tiles.terrain();
    const jage::scene::WorldGrid& ng = tiles.grid();
    jage::scene::WorldTerrain ft = nt;
    jage::scene::WorldGrid fg = ng;
    fg.cell = 256.0;
    fg.count_x = fg.count_z = 1;
    const auto make_far_tile = [&](tr::RenderTile& out) {
        std::vector<std::uint16_t> codes(131u * 131u, 1000u);
        std::vector<std::uint8_t> quads(130u * 130u, 0u);
        return tr::tile_from_codes(ft, 0, 0, codes, 1, quads, out, error);
    };

    tr::detail::Stage stage;
    tr::detail::stage_view(stage, tr::detail::kClearColor, 50.0f, 4000.0f);
    tr::detail::aim(stage, {64.0f, 80.0f, 64.0f}, {192.0f, 0.0f, 192.0f});
    // Place a finite-bounds cube behind the camera so fit_shadow_distance shrinks below shadow_distance when no live terrain reaches it.
    const std::uint32_t cube = rnd.meshes().add_primitive("terrain-test/unlink-cube", rn::make_cube(1));
    const std::uint64_t lit = rnd.create_material("terrain-test/unlink-lit", rn::RuntimeMaterial("Lit"));
    const jage::ecs::Entity box = stage.world.create<jage::scene::Transform, rn::MeshRenderer>();
    stage.world.get<jage::scene::Transform>(box)->position = {54.0f, 80.0f, 54.0f};
    stage.world.get<jage::scene::Transform>(box)->scale = {2.0f, 2.0f, 2.0f};
    rn::MeshRenderer* mr = stage.world.get<rn::MeshRenderer>(box);
    mr->mesh.id = 776901;
    mr->material.id = lit;
    rnd.bind_mesh(mr->mesh.id, cube);
    stage.world.advance_tick();
    rn::RenderSettings s = tr::detail::check_settings(64, 36);
    s.shadows = true;
    std::vector<std::uint8_t> px;
    const auto all_clear = [](const std::vector<std::uint8_t>& img) {
        for (std::size_t i = 0; i + 3 < img.size(); i += 4)
            if (img[i] != 255 || img[i + 1] != 0 || img[i + 2] != 255) return false;
        return !img.empty();
    };

    // Order 1: near destroyed first while far is still alive; drawing the next frame must not touch freed near state and far draws nothing.
    {
        tr::TerrainMaterial far_mat;
        far_mat.layers = tr::synthetic_layers(1, 16);
        far_mat.normal_maps = false;
        far_mat.compression = tr::LayerCompression::None;
        auto near_r = tr::TerrainRenderer::create(rnd, nt, ng, 4, tr::TerrainMaterial{}, error);
        auto far_r = tr::TerrainRenderer::create(rnd, ft, fg, 1, far_mat, error);
        JAGE_CHECK(near_r != nullptr && far_r != nullptr && far_r->set_far(*near_r, error));
        if (near_r == nullptr || far_r == nullptr) return;
        near_r->set_rendering_layers(0x2u);
        JAGE_CHECK(far_r->rendering_layers() == 0x2u);
        tr::RenderTile near_tile, far_tile;
        JAGE_CHECK(tiles.bake(0, 0, near_tile, error) && near_r->add(std::move(near_tile), error));
        JAGE_CHECK(make_far_tile(far_tile) && far_r->add(std::move(far_tile), error));
        JAGE_CHECK(rnd.render_to_image(stage.world, s, px, error));
        JAGE_CHECK(near_r->stats().camera_nodes > 0u && far_r->stats().camera_nodes > 0u);
        JAGE_CHECK(rnd.shadow_level_ends()[3] >= s.shadow_distance - 1.0f);
        JAGE_CHECK(!all_clear(px));

        near_r.reset();
        JAGE_CHECK(rnd.render_to_image(stage.world, s, px, error));
        JAGE_CHECK(far_r->rendering_layers() == 1u);
        JAGE_CHECK(far_r->stats().camera_nodes == 0u && far_r->stats().selected == 0u && far_r->stats().shadow_nodes == 0u);
        JAGE_CHECK(rnd.shadow_level_ends()[3] < s.shadow_distance);
        JAGE_CHECK(all_clear(px));

        // An orphaned far terrain refuses read_surface even if created with layers before set_far.
        const std::uint32_t sample_pts[4] = {1u, 1u, far_r->slot_of(0, 0), 0u};
        std::vector<float> surf_out;
        std::string surf_err;
        JAGE_CHECK(!far_r->read_surface(sample_pts, 0, surf_out, surf_err) && !surf_err.empty());

        // An orphaned far terrain cannot be re-paired as either operand.
        auto near_2 = tr::TerrainRenderer::create(rnd, nt, ng, 4, tr::TerrainMaterial{}, error);
        JAGE_CHECK(near_2 != nullptr && !far_r->set_far(*near_2, error) && !near_2->set_far(*far_r, error));
    }

    // Order 2: far destroyed first clears near's far_of so near draws cleanly and can pair again; re-pair, self and cross-renderer calls are refused.
    {
        auto near_a = tr::TerrainRenderer::create(rnd, nt, ng, 4, tr::TerrainMaterial{}, error);
        auto far_a = tr::TerrainRenderer::create(rnd, ft, fg, 1, tr::TerrainMaterial{}, error);
        auto far_b = tr::TerrainRenderer::create(rnd, ft, fg, 1, tr::TerrainMaterial{}, error);
        JAGE_CHECK(near_a != nullptr && far_a != nullptr && far_b != nullptr);
        if (near_a == nullptr || far_a == nullptr || far_b == nullptr) return;
        JAGE_CHECK(!near_a->set_far(*near_a, error));
        JAGE_CHECK(far_a->set_far(*near_a, error));
        JAGE_CHECK(!far_a->set_far(*near_a, error));
        JAGE_CHECK(!far_b->set_far(*near_a, error));
        JAGE_CHECK(!near_a->set_far(*far_b, error));

        rn::Renderer rnd2(*dev);
        JAGE_CHECK(rnd2.init(error));
        auto near_other = tr::TerrainRenderer::create(rnd2, nt, ng, 4, tr::TerrainMaterial{}, error);
        JAGE_CHECK(near_other != nullptr && !far_b->set_far(*near_other, error));

        tr::RenderTile near_tile;
        JAGE_CHECK(tiles.bake(0, 0, near_tile, error) && near_a->add(std::move(near_tile), error));
        far_a.reset();
        JAGE_CHECK(rnd.render_to_image(stage.world, s, px, error));
        JAGE_CHECK(near_a->stats().camera_nodes > 0u);
        JAGE_CHECK(far_b->set_far(*near_a, error));
    }
}

JAGE_TEST(pool, sample_block_words_collisions_global_aliases_and_size) {
    auto dev = jage::test::create_native_device("terrain-sample-words");
    if (!dev) return;
    std::string error;
    rn::Renderer rnd(*dev);
    JAGE_CHECK(rnd.init(error));

    tr::WorldTiles tiles;
    JAGE_CHECK(tiles.open_synthetic(10, 2, 128, 129, 7, error, 2));
    tr::TerrainMaterial mat;
    mat.layers = tr::synthetic_layers(2, 32);
    mat.compression = tr::LayerCompression::None;
    mat.layers[0].specular_off = true;
    mat.layers[1].specular_off = false;
    JAGE_CHECK(tr::bake_colour_map(tiles, mat, 32, mat.colour_map, error));

    jage::scene::WorldTerrain ft = tiles.terrain();
    jage::scene::WorldGrid fg = tiles.grid();
    fg.cell = 256.0;
    fg.count_x = 2;
    fg.count_z = 2;

    tr::detail::Stage stage;
    tr::detail::stage_view(stage, tr::detail::kClearColor, 50.0f, 4000.0f);
    tr::detail::aim(stage, {64.0f, 80.0f, 64.0f}, {192.0f, 0.0f, 192.0f});
    rn::RenderSettings s = tr::detail::check_settings(64, 36);
    s.shadows = false;
    std::vector<std::uint8_t> px;

    // 81 slots (W = 16) + 4 far tiles (2x2): 112 + 2*256 + 4 = 628 words = 2 512 bytes.
    {
        auto near_r = tr::TerrainRenderer::create(rnd, tiles.terrain(), tiles.grid(), 81, mat, error);
        auto far_r = tr::TerrainRenderer::create(rnd, ft, fg, 4, tr::TerrainMaterial{}, error);
        JAGE_CHECK(near_r != nullptr && far_r != nullptr && far_r->set_far(*near_r, error));
        if (near_r == nullptr || far_r == nullptr) return;
        tr::RenderTile t0;
        JAGE_CHECK(tiles.bake(0, 0, t0, error) && near_r->add(std::move(t0), error));

        // Before any sampling shader is registered: no block, 0 bytes, camera word 0.
        JAGE_CHECK(rnd.render_to_image(stage.world, s, px, error));
        JAGE_CHECK(near_r->stats().sample_bytes == 0u && rnd.terrain_sample_buffer() == 0u);

        // Register a graph shader with kNeedsTerrainSample.
        rn::MaterialStore::GraphShader gs;
        gs.requirements = jage::shadergraph::kNeedsTerrainSample;
        rnd.materials().set_graph_shader("ShaderGraph:test-terrain-sample", gs);
        JAGE_CHECK(rnd.materials().terrain_sample_shaders() == 1u);

        JAGE_CHECK(rnd.render_to_image(stage.world, s, px, error));
        JAGE_CHECK(near_r->stats().sample_bytes == 2512u && rnd.terrain_sample_buffer() != 0u);
        const auto w = near_r->last_sample_words();
        JAGE_CHECK(w.size() == 628u && w[0] == 1u && w[1] == 2u && (w[2] & 7u) == 7u && w[3] == 16u);
        // Global bindless texture aliases for layered terrain (words 9, 10, 12); a texture slots device has no table and leaves them 0.
        const std::uint32_t global_limit = r::DeviceDesc{}.bindless_global;
        const bool tables = dev->capabilities().binding != r::BindingModel::TextureSlots;
        for (const std::size_t word : {std::size_t{9}, std::size_t{10}, std::size_t{12}}) JAGE_CHECK(tables ? w[word] != 0u && w[word] < global_limit : w[word] == 0u);
        JAGE_CHECK(w[23] == 0u);
        JAGE_CHECK((near_r->stats().sample_record_bytes != 0u) == !tables);
        // Near directory entry for (0, 0) holds key 0 and slot_of(0, 0).
        const std::uint32_t s0 = near_r->slot_of(0, 0);
        JAGE_CHECK(w[112] == 0u && w[113] == s0);

        // A changed sampler rule reaches the block in its first frame: word 11 names the sampler the terrain's own record draws with.
        const std::uint32_t sampler_before = w[11];
        rn::RenderSettings s_plain = s;
        s_plain.anisotropic_filtering = jage::assets::AnisotropicFiltering::Disable;
        JAGE_CHECK(rnd.render_to_image(stage.world, s_plain, px, error));
        const std::uint32_t sampler_first = near_r->last_sample_words()[11];
        JAGE_CHECK(rnd.render_to_image(stage.world, s_plain, px, error));
        const std::uint32_t sampler_second = near_r->last_sample_words()[11];
        std::printf("    sample block sampler: %u, after the rule changed %u in the first frame and %u in the second\n", sampler_before, sampler_first, sampler_second);
        JAGE_CHECK(sampler_first == sampler_second && sampler_first != sampler_before);
        JAGE_CHECK(rnd.render_to_image(stage.world, s, px, error));

        // Replace (0, 0): directory updates to the new slot.
        tr::RenderTile t0_rep;
        JAGE_CHECK(tiles.bake(0, 0, t0_rep, error) && near_r->add(std::move(t0_rep), error));
        const std::uint32_t s0_new = near_r->slot_of(0, 0);
        JAGE_CHECK(s0_new != s0);
        JAGE_CHECK(rnd.render_to_image(stage.world, s, px, error));
        const auto w_rep = near_r->last_sample_words();
        JAGE_CHECK(w_rep.size() == 628u && w_rep[112] == 0u && w_rep[113] == s0_new);

        if (tables) {
            const auto before = rnd.terrain_sample_key();
            const std::vector<std::uint16_t> raised(131u * 131u, 1200u);
            JAGE_CHECK(near_r->update(0, 0, {0, 0, 128, 128}, raised, 1, error));
            JAGE_CHECK(rnd.render_to_image(stage.world, s, px, error));
            JAGE_CHECK(near_r->slot_of(0, 0) == s0_new && rnd.terrain_sample_key() != before);
            const auto edited = rnd.terrain_sample_key();
            JAGE_CHECK(rnd.render_to_image(stage.world, s, px, error));
            JAGE_CHECK(rnd.terrain_sample_key() == edited);
        }

        // Mode colour sets mode 1, sets kFlagNoLayers and clears kFlagMixedSpecularOff on both headers.
        rn::RenderSettings sc = s;
        sc.terrain_sample = rn::TerrainSample::Colour;
        JAGE_CHECK(rnd.render_to_image(stage.world, sc, px, error));
        const auto wc = near_r->last_sample_words();
        JAGE_CHECK(wc.size() == 628u && wc[1] == 1u);
        JAGE_CHECK((wc[32 + 3] & 4u) != 0u && (wc[32 + 3] & 16u) == 0u);
        JAGE_CHECK((wc[72 + 3] & 4u) != 0u && (wc[72 + 3] & 16u) == 0u);

        // Mode off writes no block and sets camera word 0.
        rn::RenderSettings soff = s;
        soff.terrain_sample = rn::TerrainSample::Off;
        JAGE_CHECK(rnd.render_to_image(stage.world, soff, px, error));
        JAGE_CHECK(near_r->stats().sample_bytes == 0u && rnd.terrain_sample_buffer() == 0u);

        // Remove (0, 0) with a far tile resident: far-only residency still writes the block, near entry empty.
        std::vector<std::uint16_t> fcodes(131u * 131u, 1000u);
        std::vector<std::uint8_t> fquads(130u * 130u, 0u);
        tr::RenderTile ftile;
        JAGE_CHECK(tr::tile_from_codes(ft, 0, 0, fcodes, 1, fquads, ftile, error) && far_r->add(std::move(ftile), error));
        near_r->remove(0, 0);
        JAGE_CHECK(rnd.render_to_image(stage.world, s, px, error));
        const auto w_rem = near_r->last_sample_words();
        JAGE_CHECK(w_rem.size() == 628u && w_rem[112] == 0xFFFFFFFFu && w_rem[113] == 0xFFFFFFFFu);
        JAGE_CHECK(w_rem[112 + 512] == far_r->slot_of(0, 0));
        if (tables) {
            const auto before = rnd.terrain_sample_key();
            fquads[65u * 130u + 65u] = tr::kCutQuad;
            JAGE_CHECK(far_r->update_surface(0, 0, {64, 64, 64, 64}, fquads, error));
            JAGE_CHECK(rnd.render_to_image(stage.world, s, px, error));
            JAGE_CHECK(rnd.terrain_sample_key() != before);
        }
    }

    // Unlayered terrain with 2D image_rgba aliases word 23 into kBindlessGlobalTextures; collision rule picks nearer chunk.
    {
        tr::TerrainMaterial img_mat;
        img_mat.image_width = 4;
        img_mat.image_height = 4;
        img_mat.image_rgba.assign(4u * 4u * 4u, 200u);
        auto col_r = tr::TerrainRenderer::create(rnd, tiles.terrain(), tiles.grid(), 8, img_mat, error);
        JAGE_CHECK(col_r != nullptr);
        if (col_r == nullptr) return;
        tr::RenderTile ta, tb;
        JAGE_CHECK(tiles.bake(0, 0, ta, error) && col_r->add(std::move(ta), error));
        JAGE_CHECK(tiles.bake(8, 0, tb, error) && col_r->add(std::move(tb), error));

        // Camera in chunk (0, 0): (0, 0) wins entry 0 over (8, 0).
        tr::detail::aim(stage, {64.0f, 80.0f, 64.0f}, {192.0f, 0.0f, 192.0f});
        JAGE_CHECK(rnd.render_to_image(stage.world, s, px, error));
        const auto w1 = col_r->last_sample_words();
        const std::uint32_t global_limit = r::DeviceDesc{}.bindless_global;
        JAGE_CHECK(col_r->stats().sample_collisions == 1u && w1.size() == 112u + 128u && w1[3] == 8u);
        JAGE_CHECK(dev->capabilities().binding == r::BindingModel::TextureSlots ? w1[23] == 0u : w1[23] != 0u && w1[23] < global_limit);
        JAGE_CHECK(w1[112] == 0u && w1[113] == col_r->slot_of(0, 0));

        // Camera in chunk (8, 0): (8, 0) wins entry 0 over (0, 0).
        tr::detail::aim(stage, {8.0f * 128.0f + 64.0f, 80.0f, 64.0f}, {8.0f * 128.0f + 192.0f, 0.0f, 192.0f});
        JAGE_CHECK(rnd.render_to_image(stage.world, s, px, error));
        const auto w2 = col_r->last_sample_words();
        JAGE_CHECK(col_r->stats().sample_collisions == 1u && w2[112] == 8u && w2[113] == col_r->slot_of(8, 0));
    }
}

JAGE_TEST(pool, sample_source_pairing_lifetime_and_two_near_warning) {
    auto dev = jage::test::create_native_device("terrain-sample-pair");
    if (!dev) return;
    std::string error;

    tr::WorldTiles tiles;
    JAGE_CHECK(tiles.open_synthetic(2, 2, 128, 129, 3, error));
    const jage::scene::WorldTerrain& nt = tiles.terrain();
    const jage::scene::WorldGrid& ng = tiles.grid();
    jage::scene::WorldTerrain ft = nt;
    jage::scene::WorldGrid fg = ng;
    fg.cell = 256.0;
    fg.count_x = fg.count_z = 1;
    const auto make_far_tile = [&](tr::RenderTile& out) {
        std::vector<std::uint16_t> codes(131u * 131u, 1000u);
        std::vector<std::uint8_t> quads(130u * 130u, 0u);
        return tr::tile_from_codes(ft, 0, 0, codes, 1, quads, out, error);
    };

    struct WarnCapture {
        std::vector<std::string> warnings;
        static void sink(const jage::core::Diagnostic& d, void* user) {
            if (d.severity == jage::core::Severity::Warning && d.subsystem == "terrain")
                static_cast<WarnCapture*>(user)->warnings.emplace_back(d.message);
        }
    };
    WarnCapture cap;
    void* prev_user = nullptr;
    const jage::core::DiagnosticSink prev_sink = jage::core::diagnostic_sink(&prev_user);
    jage::core::set_diagnostic_sink(&WarnCapture::sink, &cap);
    struct SinkRestore {
        jage::core::DiagnosticSink s;
        void* u;
        ~SinkRestore() { jage::core::set_diagnostic_sink(s, u); }
    } restore{prev_sink, prev_user};

    tr::detail::Stage stage;
    tr::detail::stage_view(stage, tr::detail::kClearColor, 50.0f, 4000.0f);
    tr::detail::aim(stage, {64.0f, 80.0f, 64.0f}, {192.0f, 0.0f, 192.0f});
    rn::RenderSettings s = tr::detail::check_settings(64, 36);
    s.shadows = false;
    std::vector<std::uint8_t> px;

    // Case 3a: two terrains with no sampling graph registered emit no Warning.
    {
        rn::Renderer rnd(*dev);
        JAGE_CHECK(rnd.init(error));
        auto t1 = tr::TerrainRenderer::create(rnd, nt, ng, 2, tr::TerrainMaterial{}, error);
        auto t2 = tr::TerrainRenderer::create(rnd, nt, ng, 2, tr::TerrainMaterial{}, error);
        JAGE_CHECK(t1 != nullptr && t2 != nullptr);
        tr::RenderTile a, b;
        JAGE_CHECK(tiles.bake(0, 0, a, error) && t1->add(std::move(a), error));
        JAGE_CHECK(tiles.bake(0, 0, b, error) && t2->add(std::move(b), error));
        cap.warnings.clear();
        JAGE_CHECK(rnd.render_to_image(stage.world, s, px, error));
        JAGE_CHECK(cap.warnings.empty());
    }

    rn::Renderer rnd(*dev);
    JAGE_CHECK(rnd.init(error));
    rn::MaterialStore::GraphShader gs;
    gs.requirements = jage::shadergraph::kNeedsTerrainSample;
    rnd.materials().set_graph_shader("ShaderGraph:test-pair", gs);

    // Case 1: far created first, then near, then set_far -> no Warning, flag 1 set, near header is near's, sample_bytes on near.
    {
        auto far_r = tr::TerrainRenderer::create(rnd, ft, fg, 1, tr::TerrainMaterial{}, error);
        auto near_r = tr::TerrainRenderer::create(rnd, nt, ng, 4, tr::TerrainMaterial{}, error);
        JAGE_CHECK(far_r != nullptr && near_r != nullptr && far_r->set_far(*near_r, error));
        if (far_r == nullptr || near_r == nullptr) return;
        tr::RenderTile nt0, ft0;
        JAGE_CHECK(tiles.bake(0, 0, nt0, error) && near_r->add(std::move(nt0), error));
        JAGE_CHECK(make_far_tile(ft0) && far_r->add(std::move(ft0), error));
        cap.warnings.clear();
        JAGE_CHECK(rnd.render_to_image(stage.world, s, px, error));
        JAGE_CHECK(rnd.render_to_image(stage.world, s, px, error));
        JAGE_CHECK(cap.warnings.empty());
        const auto w = near_r->last_sample_words();
        JAGE_CHECK(near_r->stats().sample_bytes > 0u && far_r->stats().sample_bytes == 0u);
        JAGE_CHECK(w.size() >= 112u && (w[2] & 1u) == 1u);
        // Near header spacing (word 32 + 4) is 1.0 m (128 / 128); far header spacing (word 72 + 4) is 2.0 m (256 / 128).
        JAGE_CHECK(std::fabs(std::bit_cast<float>(w[32 + 4]) - 1.0f) < 1e-4f);
        JAGE_CHECK(std::fabs(std::bit_cast<float>(w[72 + 4]) - 2.0f) < 1e-4f);
    }

    // Case 2a: far destroyed first -> flag 1 clear and zero far header; then near destroyed -> no block, camera word 0.
    {
        auto near_r = tr::TerrainRenderer::create(rnd, nt, ng, 4, tr::TerrainMaterial{}, error);
        auto far_r = tr::TerrainRenderer::create(rnd, ft, fg, 1, tr::TerrainMaterial{}, error);
        JAGE_CHECK(near_r != nullptr && far_r != nullptr && far_r->set_far(*near_r, error));
        if (near_r == nullptr || far_r == nullptr) return;
        tr::RenderTile nt0, ft0;
        JAGE_CHECK(tiles.bake(0, 0, nt0, error) && near_r->add(std::move(nt0), error));
        JAGE_CHECK(make_far_tile(ft0) && far_r->add(std::move(ft0), error));
        far_r.reset();
        JAGE_CHECK(rnd.render_to_image(stage.world, s, px, error));
        const auto w = near_r->last_sample_words();
        JAGE_CHECK(w.size() >= 112u && (w[2] & 1u) == 0u);
        bool far_zero = true;
        for (std::size_t i = 72; i < 112; ++i) if (w[i] != 0u) far_zero = false;
        JAGE_CHECK(far_zero);
        near_r.reset();
        JAGE_CHECK(rnd.render_to_image(stage.world, s, px, error));
        JAGE_CHECK(rnd.terrain_sample_buffer() == 0u);
    }

    // Case 2b: near destroyed first -> no block, camera word 0, far draws 0 camera nodes.
    {
        auto near_r = tr::TerrainRenderer::create(rnd, nt, ng, 4, tr::TerrainMaterial{}, error);
        auto far_r = tr::TerrainRenderer::create(rnd, ft, fg, 1, tr::TerrainMaterial{}, error);
        JAGE_CHECK(near_r != nullptr && far_r != nullptr && far_r->set_far(*near_r, error));
        if (near_r == nullptr || far_r == nullptr) return;
        tr::RenderTile nt0, ft0;
        JAGE_CHECK(tiles.bake(0, 0, nt0, error) && near_r->add(std::move(nt0), error));
        JAGE_CHECK(make_far_tile(ft0) && far_r->add(std::move(ft0), error));
        near_r.reset();
        JAGE_CHECK(rnd.render_to_image(stage.world, s, px, error));
        JAGE_CHECK(rnd.terrain_sample_buffer() == 0u && far_r->stats().camera_nodes == 0u);
        far_r.reset();
    }

    // Case 3b: two near terrains with sampling graph -> one Warning naming both keys on frame 1, none on frame 2, switches to second when first resets.
    {
        auto t1 = tr::TerrainRenderer::create(rnd, nt, ng, 2, tr::TerrainMaterial{}, error);
        auto t2 = tr::TerrainRenderer::create(rnd, nt, ng, 2, tr::TerrainMaterial{}, error);
        JAGE_CHECK(t1 != nullptr && t2 != nullptr);
        if (t1 == nullptr || t2 == nullptr) return;
        tr::RenderTile a, b;
        JAGE_CHECK(tiles.bake(0, 0, a, error) && t1->add(std::move(a), error));
        JAGE_CHECK(tiles.bake(0, 0, b, error) && t2->add(std::move(b), error));
        cap.warnings.clear();
        JAGE_CHECK(rnd.render_to_image(stage.world, s, px, error));
        JAGE_CHECK(cap.warnings.size() == 1u);
        if (cap.warnings.size() == 1u) {
            const std::size_t p1 = cap.warnings[0].find("terrain-");
            const std::size_t p2 = p1 != std::string::npos ? cap.warnings[0].find("terrain-", p1 + 8u) : std::string::npos;
            JAGE_CHECK(p1 != std::string::npos && p2 != std::string::npos);
        }
        JAGE_CHECK(t1->stats().sample_bytes > 0u && t2->stats().sample_bytes == 0u);
        JAGE_CHECK(rnd.render_to_image(stage.world, s, px, error));
        JAGE_CHECK(cap.warnings.size() == 1u);
        t1.reset();
        JAGE_CHECK(rnd.render_to_image(stage.world, s, px, error));
        JAGE_CHECK(cap.warnings.size() == 1u && t2->stats().sample_bytes > 0u);
    }
}

// A slot copy behind a slow producer in its own command list (rhi.lists' producer): the first frame after it draws what the second draws
JAGE_TEST(pool, the_first_frame_after_a_slot_copy_behind_a_slow_producer_equals_the_second) {
    auto dev = jage::test::create_native_device("terrain-slow-copy");
    if (!dev) return;
    std::string error;
    rn::Renderer rnd(*dev);
    JAGE_CHECK(rnd.init(error));
    tr::test::SlowProducer sp;
    JAGE_CHECK(tr::test::make_slow_producer(*dev, sp));
    if (!sp.pipeline.valid()) return;
    tr::WorldTiles tiles;
    JAGE_CHECK(tiles.open_synthetic(4, 4, 512, 513, 1, error));
    std::unique_ptr<tr::TerrainRenderer> t = tr::TerrainRenderer::create(rnd, tiles.terrain(), tiles.grid(), 16, tr::TerrainMaterial{}, error);
    JAGE_CHECK(t != nullptr);
    if (t == nullptr) return;
    const std::uint32_t lx = 2, lz = 2;
    for (std::uint32_t z = 0; z < 4; ++z)
        for (std::uint32_t x = 0; x < 4; ++x) {
            if (x == lx && z == lz) continue;
            tr::RenderTile tile;
            JAGE_CHECK(tiles.bake(x, z, tile, error) && t->add(std::move(tile), error));
        }
    tr::detail::Stage stage;
    tr::detail::stage_view(stage, tr::detail::kClearColor, 50.0f, 8000.0f);
    const rn::RenderSettings s = tr::detail::check_settings(384, 216);
    std::vector<std::uint8_t> first, second;
    JAGE_CHECK(rnd.render_to_image(stage.world, s, first, error));
    tr::RenderTile last;
    JAGE_CHECK(tiles.bake(lx, lz, last, error));
    const float ground = static_cast<float>(tiles.terrain().base + static_cast<double>(last.code(256, 256)) * tiles.terrain().quantum);
    const jage::schema::Vec3 centre{static_cast<float>(lx) * 512.0f + 256.0f, ground, static_cast<float>(lz) * 512.0f + 256.0f};
    tr::detail::aim(stage, {centre.x - 519.6f, centre.y + 300.0f, centre.z}, centre);
    t->set_upload_prologue([&sp](r::CommandList& cl) { tr::test::record_slow_producer(sp, cl, 400000u); });
    const std::int64_t began = jage::platform::monotonic_ns();
    JAGE_CHECK(t->add(std::move(last), error));
    t->set_upload_prologue({});
    rnd.reset_history();
    JAGE_CHECK(rnd.render_to_image(stage.world, s, first, error));
    const double ms = static_cast<double>(jage::platform::monotonic_ns() - began) / 1e6;
    // both frames start their temporal histories afresh, so only the slot copy can tell them apart
    rnd.reset_history();
    JAGE_CHECK(rnd.render_to_image(stage.world, s, second, error));
    std::uint64_t covered = 0, differing = 0;
    for (std::size_t i = 0; i + 3 < first.size() && first.size() == second.size(); i += 4) {
        covered += first[i] == 255 && first[i + 1] == 0 && first[i + 2] == 255 ? 0u : 1u;
        differing += std::memcmp(first.data() + i, second.data() + i, 4) == 0 ? 0u : 1u;
    }
    std::printf("    the slot copy behind the slow producer at graphics value %llu, its frame %.1f ms; %llu covered pixels, %llu differ between the first and the second frame\n", static_cast<unsigned long long>(t->stats().upload_value), ms,
                static_cast<unsigned long long>(covered), static_cast<unsigned long long>(differing));
    JAGE_CHECK(t->stats().resident == 16u);
    JAGE_CHECK(covered > 1000u);
    JAGE_CHECK(first.size() == second.size() && differing == 0u);
    JAGE_CHECK(dev->gpu_errors() == 0);
    dev->destroy(sp.target);
    dev->destroy(sp.triangle);
    dev->destroy(sp.pipeline);
}

JAGE_TEST(normals, shader_sample_normals_equal_the_cpu_model_bit_for_bit_on_both_sides_of_every_border) {
    auto dev = jage::test::create_native_device("terrain-normals", true, "terrain normals compute probe");
    if (!dev) return;
    std::string error;
    tr::WorldTiles tiles;
    JAGE_CHECK(tiles.open_synthetic(32, 32, 512, 513, 1, error));
    tr::NormalsReport n;
    JAGE_CHECK(tr::check_normals(*dev, tiles, 14, 14, 4, n, error));
    std::printf("    %u shared samples, %u off the CPU's bits, %u differing across the border%s%s\n", n.samples, n.gpu_cpu_unequal, n.sides_unequal, error.empty() ? "" : ": ", error.c_str());
    JAGE_CHECK(n.samples == 2u * 2u * 3u * 4u * 513u);
    JAGE_CHECK(n.gpu_cpu_unequal == 0u);
    JAGE_CHECK(n.sides_unequal == 0u);
    dev->wait_idle();
    JAGE_CHECK(dev->gpu_errors() == 0u);
}

JAGE_TEST(cracks, no_crack_pixel_at_any_of_the_1984_borders_of_the_synthetic_world_nor_at_each_pair_of_levels) {
    auto dev = jage::test::create_native_device("terrain-cracks");
    if (!dev) return;
    std::string error;
    tr::WorldTiles tiles;
    JAGE_CHECK(tiles.open_synthetic(32, 32, 512, 513, 1, error));
    tr::CrackOptions o;
    tr::CrackReport c;
    JAGE_CHECK(tr::check_cracks(*dev, tiles, o, c, error));
    std::printf("    %u borders, %u views, %u showed their pair; %llu covered pixels, %llu crack pixels, %llu silhouette pixels, %.1f s%s%s\n", c.borders, c.views, c.pairs_matched, static_cast<unsigned long long>(c.covered),
                static_cast<unsigned long long>(c.cracks), static_cast<unsigned long long>(c.silhouette), c.seconds, error.empty() ? "" : ": ", error.c_str());
    for (const std::string& f : c.failures) std::printf("      %s\n", f.c_str());
    JAGE_CHECK(c.borders == 1984u);
    JAGE_CHECK(c.pairs_matched == c.views);
    for (std::uint32_t l = 0; l < 6; ++l) JAGE_CHECK(c.pair_views[l] >= 1u);
    JAGE_CHECK(c.cracks == 0u);
    std::printf("    ridge view: %u tiles, border vertices through two levels or more: %u on x, %u on z; %u node edges two levels apart; %llu covered, %llu crack, %llu silhouette pixels\n", c.ridge_tiles, c.ridge_long_chains[0],
                c.ridge_long_chains[1], c.ridge_two_apart, static_cast<unsigned long long>(c.ridge_covered), static_cast<unsigned long long>(c.ridge_cracks), static_cast<unsigned long long>(c.ridge_silhouette));
    JAGE_CHECK(c.ridge_tiles == 4u && c.ridge_long_chains[0] > 0u && c.ridge_long_chains[1] > 0u && c.ridge_two_apart > 0u);
    JAGE_CHECK(c.ridge_covered > 1000u && c.ridge_cracks == 0u);
    // the control: without the morph the same check finds the T-junctions
    tr::CrackOptions control;
    control.borders = 64;
    control.pairs = false;
    control.morph = false;
    tr::CrackReport u;
    JAGE_CHECK(tr::check_cracks(*dev, tiles, control, u, error));
    std::printf("    control without the morph: %u borders, %llu crack pixels, %llu silhouette; ridge view %llu crack pixels\n", u.borders, static_cast<unsigned long long>(u.cracks), static_cast<unsigned long long>(u.silhouette),
                static_cast<unsigned long long>(u.ridge_cracks));
    JAGE_CHECK(u.cracks > 0u && u.ridge_cracks > 0u);
}

JAGE_TEST(twin, two_by_two_tiles_draw_as_one_tile_of_1025_with_the_same_heights_lit_with_shadows) {
    auto dev = jage::test::create_native_device("terrain-twin");
    if (!dev) return;
    std::string error;
    tr::TwinReport t;
    JAGE_CHECK(tr::compare_twin_tiles(*dev, 640, 360, t, error));
    std::printf("    largest difference %u of 255, %llu bytes differ%s%s\n", t.max_difference, static_cast<unsigned long long>(t.differing), error.empty() ? "" : ": ", error.c_str());
    JAGE_CHECK(t.max_difference <= 1u);
}

// The same twin painted with 219 generated layers (the world-wide count of the large-world game's table) and the colour map from 450 m;
// isotropic samplers, as an anisotropic footprint steps with the last bits of the derivatives (manual 42, "Probes and tests")
JAGE_TEST(twin_layers, two_by_two_tiles_painted_with_219_layers_draw_as_one_tile_of_1025) {
    auto dev = jage::test::create_native_device("terrain-twin-layers");
    if (!dev) return;
    std::string error;
    tr::TwinReport t;
    JAGE_CHECK(tr::compare_twin_tiles(*dev, 640, 360, t, error, 219, 600, nullptr, jage::assets::AnisotropicFiltering::Disable));
    std::printf("    219 layers: largest difference %u of 255, %llu bytes differ%s%s\n", t.max_difference, static_cast<unsigned long long>(t.differing), error.empty() ? "" : ": ", error.c_str());
    JAGE_CHECK(t.max_difference <= 1u);
}

JAGE_TEST(surface, a_project_without_a_layer_table_starts_with_meadow_and_rock) {
    const auto layers = tr::starting_layers(2);
    JAGE_CHECK(layers.size() == 2 && tr::starting_layers(0).empty());
    for (std::size_t i = 0; i < layers.size(); ++i) {
        const auto& image = layers[i].albedo;
        JAGE_CHECK(image.srgb && image.pixels.size() == 64 * 64 * 4);
        for (std::size_t p = 0; p < image.pixels.size(); p += 4) {
            const int red = image.pixels[p], green = image.pixels[p + 1], blue = image.pixels[p + 2];
            JAGE_CHECK(green > 125 && (i == 0 ? green > red && red > blue : std::abs(red - blue) < 25));
        }
    }
}

// The layer blend at every border of 3 x 3 chunks, from both tiles, at mips 0 to 6 of the layer arrays: bit-equal
JAGE_TEST(surface, the_layer_blend_at_every_border_column_is_bit_equal_from_both_tiles_at_mips_0_to_6) {
    auto dev = jage::test::create_native_device("terrain-surface", true, "terrain surface compute probe");
    if (!dev) return;
    // a device whose compute writes no buffer (the GL classes) has no form of the probe csTerrainSurface
    if (!(dev->capabilities().compute && dev->capabilities().compute_buffers)) { std::printf("    skipped: csTerrainSurface is a probe of devices whose compute writes buffers\n"); return; }
    std::string error;
    tr::WorldTiles tiles;
    JAGE_CHECK(tiles.open_synthetic(3, 3, 512, 513, 1, error, 219));
    tr::TerrainMaterial m;
    m.layers = tr::synthetic_layers(219, 64);
    tr::SurfaceBorderReport b;
    JAGE_CHECK(tr::check_surface_borders(*dev, tiles, m, 0, 0, 3, 7, b, error));
    std::printf("    %u border points from both tiles at %u mips: %u values unequal (largest %g)%s%s\n", b.points, b.mips, b.unequal, static_cast<double>(b.largest), error.empty() ? "" : ": ", error.c_str());
    JAGE_CHECK(b.points == 12u * 512u * 3u);
    JAGE_CHECK(b.unequal == 0u);
    dev->wait_idle();
    JAGE_CHECK(dev->gpu_errors() == 0u);
}

// Masks and the height blend over 3 x 3 chunks of 219 generated layers; every border point from both tiles bit-equal at mips 0 to 6
JAGE_TEST(surface, with_mask_maps_and_the_height_blend_the_border_blend_is_bit_equal_from_both_tiles) {
    auto dev = jage::test::create_native_device("terrain-surface-masks", true, "terrain surface compute probe");
    if (!dev) return;
    // a device whose compute writes no buffer (the GL classes) has no form of the probe csTerrainSurface
    if (!(dev->capabilities().compute && dev->capabilities().compute_buffers)) { std::printf("    skipped: csTerrainSurface is a probe of devices whose compute writes buffers\n"); return; }
    std::string error;
    tr::WorldTiles tiles;
    JAGE_CHECK(tiles.open_synthetic(3, 3, 512, 513, 1, error, 219));
    // the borders whose two sides hold different layers: the reweighted corners meet there
    std::uint32_t differing = 0;
    for (std::uint32_t z = 0; z < 3; ++z)
        for (std::uint32_t x = 0; x + 1 < 3; ++x) {
            const std::vector<std::uint8_t> a = *tiles.quads(x, z), b = *tiles.quads(x + 1, z);
            for (std::uint32_t k = 0; k < 512; ++k) differing += a[k * 512 + 511] != b[k * 512] ? 1u : 0u;
        }
    tr::TerrainMaterial m;
    m.layers = tr::synthetic_layers(219, 64);
    tr::synthetic_masks(m.layers, 64);
    m.height_blend = 0.2f;
    tr::SurfaceBorderReport b;
    JAGE_CHECK(tr::check_surface_borders(*dev, tiles, m, 0, 0, 3, 7, b, error));
    std::printf("    %u border quads with other layers across, %u border points from both tiles at %u mips: %u values unequal (largest %g)%s%s\n", differing, b.points, b.mips, b.unequal,
                static_cast<double>(b.largest), error.empty() ? "" : ": ", error.c_str());
    JAGE_CHECK(differing > 100u);
    JAGE_CHECK(b.mask_layers == 219u);
    JAGE_CHECK(b.points == 12u * 512u * 3u);
    JAGE_CHECK(b.unequal == 0u);
    dev->wait_idle();
    JAGE_CHECK(dev->gpu_errors() == 0u);
}

// Soft borders on every quad of 3 x 3 chunks, the second layer one of 219: every border point from both tiles bit-equal
JAGE_TEST(surface, with_a_second_layer_on_every_quad_the_border_blend_is_bit_equal_from_both_tiles) {
    auto dev = jage::test::create_native_device("terrain-surface-soft", true, "terrain surface compute probe");
    if (!dev) return;
    if (!(dev->capabilities().compute && dev->capabilities().compute_buffers)) { std::printf("    skipped: csTerrainSurface is a probe of devices whose compute writes buffers\n"); return; }
    std::string error;
    tr::WorldTiles tiles;
    JAGE_CHECK(tiles.open_synthetic(3, 3, 512, 513, 1, error, 219));
    tiles.set_blends([](std::int64_t qx, std::int64_t qz, const void*) { return static_cast<std::uint16_t>(static_cast<std::uint32_t>((qx * 7 + qz * 13) % 219) | ((1u + static_cast<std::uint32_t>((qx * 31 + qz * 17) % 255)) << 8)); }, nullptr);
    tr::TerrainMaterial m;
    m.layers = tr::synthetic_layers(219, 64);
    tr::synthetic_masks(m.layers, 64);
    tr::SurfaceBorderReport b;
    JAGE_CHECK(tr::check_surface_borders(*dev, tiles, m, 0, 0, 3, 7, b, error));
    std::printf("    %u border points from both tiles at %u mips: %u values unequal (largest %g)%s%s\n", b.points, b.mips, b.unequal, static_cast<double>(b.largest), error.empty() ? "" : ": ", error.c_str());
    JAGE_CHECK(b.points == 12u * 512u * 3u && b.unequal == 0u);
    dev->wait_idle();
    JAGE_CHECK(dev->gpu_errors() == 0u);
}

namespace {
// The height blend's two layers: stones (domes four a side of a 4 m repeat, gaps low) over sand (flat at 0.3), uniform colours
constexpr std::uint32_t kStoneTexels = 64;
float stone_height(std::uint32_t x, std::uint32_t y) {
    // Stagger the four rows so the straight paint edge crosses peaks, slopes and gaps.
    const float v = (static_cast<float>(y) + 0.5f) / kStoneTexels * 4.0f;
    const float u = (static_cast<float>(x) + 0.5f) / kStoneTexels * 4.0f + std::floor(v) / 4.0f;
    const float dx = u - std::floor(u) - 0.5f, dy = v - std::floor(v) - 0.5f, d2 = (dx * dx + dy * dy) / (0.42f * 0.42f);
    return d2 < 1.0f ? 0.2f + 0.8f * std::sqrt(1.0f - d2) : 0.1f;
}
std::vector<tr::TerrainLayer> stones_and_sand(bool masks) {
    std::vector<tr::TerrainLayer> out(2);
    const std::uint8_t colour[2][3] = {{150, 150, 160}, {220, 190, 120}};
    for (std::size_t i = 0; i < 2; ++i) {
        tr::TerrainLayer& l = out[i];
        l.tile_x = l.tile_z = 4;
        l.smoothness = 0; l.metallic = 0;
        l.albedo.width = l.albedo.height = kStoneTexels; l.albedo.srgb = true;
        l.albedo.pixels.resize(static_cast<std::size_t>(kStoneTexels) * kStoneTexels * 4);
        for (std::size_t p = 0; p < l.albedo.pixels.size(); p += 4) { l.albedo.pixels[p] = colour[i][0]; l.albedo.pixels[p + 1] = colour[i][1]; l.albedo.pixels[p + 2] = colour[i][2]; l.albedo.pixels[p + 3] = 255; }
        if (!masks) continue;
        // metallic 0, occlusion 1 and smoothness 0, the layer's own constants: only the height differs from a layer without a mask
        l.mask.width = l.mask.height = kStoneTexels; l.mask.srgb = false;
        l.mask.pixels.assign(l.albedo.pixels.size(), 0);
        for (std::uint32_t y = 0; y < kStoneTexels; ++y)
            for (std::uint32_t x = 0; x < kStoneTexels; ++x) {
                const std::size_t p = (static_cast<std::size_t>(y) * kStoneTexels + x) * 4;
                l.mask.pixels[p + 1] = 255;
                l.mask.pixels[p + 2] = static_cast<std::uint8_t>(std::clamp((i == 0 ? stone_height(x, y) : 0.3f) * 255.0f + 0.5f, 0.0f, 255.0f));
            }
        l.mask_mean = tr::mask_mean(l.mask);
        l.has_mask_mean = true;
    }
    return out;
}
float level_ground(std::int64_t, std::int64_t, const void*) { return 0.0f; }
std::uint8_t stones_west(std::int64_t qx, std::int64_t, const void*) { return qx < 64 ? 0u : 1u; }
// straight down at the stones' border x = 64 m of a flat chunk of 128 m, `metres` across in `size` pixels, the second frame
bool render_stones(r::Device& dev, const tr::TerrainMaterial& m, bool mask_setting, std::uint32_t size, std::vector<std::uint8_t>& px, std::string& error, std::uint32_t* mask_layers = nullptr,
                   float ambient = -1.0f, tr::WorldTiles::QuadFn quads = &stones_west, tr::WorldTiles::BlendFn blends = nullptr, float metres = 8, float x = 64, float z = 64,
                   const jage::schema::Vec3& sun = {0, -1, 0}, float mip_bias = 0.0f) {
    jage::scene::WorldTerrain t;
    t.set = true; t.samples = 129; t.quantum = 1.0 / 1024.0; t.layers = {"stones", "sand"};
    while (t.layers.size() < m.layers.size()) t.layers.push_back("layer-" + std::to_string(t.layers.size()));
    jage::scene::WorldGrid g;
    g.cell = 128; g.count_x = 1; g.count_z = 1;
    tr::WorldTiles tiles;
    if (!tiles.open_function(t, g, &level_ground, nullptr, error)) return false;
    tiles.set_quads(quads, nullptr);
    tiles.set_blends(blends, nullptr);
    rn::Renderer rnd(dev);
    if (!rnd.init(error)) return false;
    std::unique_ptr<tr::TerrainRenderer> terrain = tr::TerrainRenderer::create(rnd, t, g, 1, m, error);
    if (terrain == nullptr) return false;
    tr::RenderTile tile;
    if (!tiles.bake(0, 0, tile, error) || !terrain->add(std::move(tile), error)) return false;
    if (mask_layers != nullptr) *mask_layers = terrain->stats().mask_layers;
    tr::detail::Stage stage;
    tr::detail::stage_view(stage, tr::detail::kClearColor, 60.0f, 200.0f, sun);
    rn::Camera* cam = stage.world.get<rn::Camera>(stage.camera);
    cam->orthographic = true;
    cam->ortho_size = metres / 2;
    tr::detail::aim(stage, {x, 50, z}, {x, 0, z}, {0, 0, -1});
    // a flat ambient light of `ambient`; at 0 no indirect light at all, the sun alone
    if (ambient >= 0.0f) {
        rn::Environment* env = stage.world.get<rn::Environment>(stage.world.create<rn::Environment>());
        env->ambient_mode = rn::AmbientMode::Flat;
        env->ambient_sky_color = {ambient, ambient, ambient, 1};
        if (ambient == 0.0f) env->reflection_intensity = 0;
    }
    rn::RenderSettings s = tr::detail::check_settings(size, size);
    s.terrain_mask_maps = mask_setting;
    s.mip_bias = mip_bias;
    for (int f = 0; f < 2; ++f) if (!rnd.render_to_image(stage.world, s, px, error)) return false;
    return true;
}
}  // namespace

// Bug: a terrain left its layers' mask array in the renderer, one more with each Play of a world
JAGE_TEST(height_blend, a_terrain_that_ends_leaves_nothing_in_the_renderer) {
    auto dev = jage::test::create_native_device("terrain-ends");
    if (!dev) return;
    std::string error;
    jage::scene::WorldTerrain t;
    t.set = true; t.samples = 129; t.quantum = 1.0 / 1024.0; t.layers = {"stones", "sand"};
    jage::scene::WorldGrid g;
    g.cell = 128; g.count_x = 1; g.count_z = 1;
    tr::TerrainMaterial m;
    m.layers = stones_and_sand(true);
    rn::Renderer rnd(*dev);
    JAGE_CHECK(rnd.init(error));
    std::size_t left[3]{};
    for (std::size_t& n : left) {
        const std::unique_ptr<tr::TerrainRenderer> terrain = tr::TerrainRenderer::create(rnd, t, g, 1, m, error);
        JAGE_CHECK(terrain != nullptr && terrain->stats().mask_layers == 2);
        n = rnd.textures().count();
    }
    std::printf("    textures with the first, second and third terrain: %zu, %zu, %zu\n", left[0], left[1], left[2]);
    JAGE_CHECK(left[1] == left[0] && left[2] == left[0]);
}

// The camera's mip bias reaches the layer arrays: blocks of four texels stand out more a level finer; without it the two pictures are one
JAGE_TEST(height_blend, the_cameras_mip_bias_reads_the_layers_a_level_finer) {
    auto dev = jage::test::create_native_device("terrain-mip-bias", true, "terrain layer sampling");
    if (!dev) return;
    std::string error;
    tr::TerrainMaterial m;
    m.layers = stones_and_sand(false);
    m.compression = tr::LayerCompression::None;
    for (tr::TerrainLayer& l : m.layers) {
        l.albedo.width = l.albedo.height = 512;
        l.albedo.pixels.assign(512u * 512u * 4u, 255);
        for (std::uint32_t y = 0; y < 512; ++y) for (std::uint32_t x = 0; x < 512; ++x) for (std::uint32_t c = 0; c < 3; ++c)
            l.albedo.pixels[(static_cast<std::size_t>(y) * 512 + x) * 4 + c] = (((x / 4) * 73856093u ^ (y / 4) * 19349663u) * 2654435761u >> 31) == 0 ? 60 : 200;
    }
    const auto contrast = [&](float bias) {
        std::vector<std::uint8_t> px;
        JAGE_CHECK(render_stones(*dev, m, true, 128, px, error, nullptr, -1.0f, &stones_west, nullptr, 8, 64, 64, {0, -1, 0}, bias));
        double sum = 0;
        for (std::size_t y = 0; y < 128 && px.size() == 128u * 128u * 4u; ++y) for (std::size_t x = 0; x + 1 < 128; ++x) sum += std::abs(static_cast<int>(px[(y * 128 + x + 1) * 4 + 1]) - static_cast<int>(px[(y * 128 + x) * 4 + 1]));
        return sum / (127.0 * 128.0);
    };
    const double none = contrast(0), finer = contrast(-1);
    std::printf("    mean step between two pixels: %.2f levels, a level finer %.2f\n", none, finer);
    JAGE_CHECK(none > 0 && finer > 1.05 * none);
}

// With a blend depth the stones' tops stand inside the transition where the bilinear blend mixes; depth 0, and the profile
// setting off, draw the frame of layers without masks bit for bit
JAGE_TEST(height_blend, the_stones_tops_show_inside_the_transition_and_blend_depth_0_draws_the_bilinear_frame) {
    auto dev = jage::test::create_native_device("terrain-height-blend");
    if (!dev) return;
    std::string error;
    constexpr std::uint32_t kSize = 256;
    tr::TerrainMaterial plain, flat, blended;
    plain.layers = stones_and_sand(false);
    flat.layers = blended.layers = stones_and_sand(true);
    plain.compression = flat.compression = blended.compression = tr::LayerCompression::None;
    blended.height_blend = 0.1f;
    std::vector<std::uint8_t> today, depth0, depth, setting_off, flag_off;
    std::uint32_t masks_on = 0, masks_off = 0;
    JAGE_CHECK(render_stones(*dev, plain, true, kSize, today, error));
    JAGE_CHECK(render_stones(*dev, flat, true, kSize, depth0, error, &masks_on));
    JAGE_CHECK(render_stones(*dev, blended, true, kSize, depth, error));
    tr::TerrainMaterial off = blended;
    off.mask_maps = false;
    JAGE_CHECK(render_stones(*dev, off, false, kSize, setting_off, error, &masks_off));
    JAGE_CHECK(render_stones(*dev, blended, false, kSize, flag_off, error));
    JAGE_CHECK(error.empty());
    if (today.size() != kSize * kSize * 4 || depth0.size() != today.size() || depth.size() != today.size() || setting_off.size() != today.size() || flag_off.size() != today.size()) return;
    std::uint64_t depth0_bytes = 0, off_bytes = 0;
    for (std::size_t i = 0; i < today.size(); ++i) {
        depth0_bytes += today[i] != depth0[i] ? 1u : 0u;
        off_bytes += (today[i] != setting_off[i] ? 1u : 0u) + (today[i] != flag_off[i] ? 1u : 0u);
    }
    // the pure colours deep inside each side, and each pixel of the band where the stones' bilinear weight lies from 0.25 to 0.75
    const auto at = [&](const std::vector<std::uint8_t>& f, std::uint32_t x, std::uint32_t y) { return &f[(static_cast<std::size_t>(y) * kSize + x) * 4]; };
    const std::uint8_t* stone = at(today, 8, kSize / 2);
    const std::uint8_t* sand = at(today, kSize - 9, kSize / 2);
    const auto near_to = [](const std::uint8_t* a, const std::uint8_t* b) { return std::abs(a[0] - b[0]) <= 3 && std::abs(a[1] - b[1]) <= 3 && std::abs(a[2] - b[2]) <= 3; };
    std::uint64_t band = 0, mixed_bilinear = 0, stone_tops = 0, sand_pure = 0;
    double band_height = 0, top_height = 0;
    for (std::uint32_t y = 0; y < kSize; ++y)
        for (std::uint32_t x = 0; x < kSize; ++x) {
            const float wx = 64.0f + ((static_cast<float>(x) + 0.5f) / kSize * 2.0f - 1.0f) * 4.0f;
            const float wz = 64.0f - (1.0f - (static_cast<float>(y) + 0.5f) / kSize * 2.0f) * 4.0f;
            const float weight = std::clamp(64.5f - wx, 0.0f, 1.0f);
            if (weight < 0.25f || weight > 0.75f) continue;
            ++band;
            const float u = wx / 4.0f - std::floor(wx / 4.0f), v = wz / 4.0f - std::floor(wz / 4.0f);
            const float h = stone_height(std::min(static_cast<std::uint32_t>(u * kStoneTexels), kStoneTexels - 1), std::min(static_cast<std::uint32_t>(v * kStoneTexels), kStoneTexels - 1));
            band_height += static_cast<double>(h);
            if (!near_to(at(today, x, y), stone) && !near_to(at(today, x, y), sand)) ++mixed_bilinear;
            if (near_to(at(depth, x, y), stone)) { ++stone_tops; top_height += static_cast<double>(h); }
            else if (near_to(at(depth, x, y), sand)) ++sand_pure;
        }
    band_height /= static_cast<double>(std::max<std::uint64_t>(band, 1));
    top_height /= static_cast<double>(std::max<std::uint64_t>(stone_tops, 1));
    std::printf("    %u mask layers (%u with the setting off); depth 0 against the layers without masks: %llu bytes differ, setting off: %llu; band of %llu pixels: bilinear %llu mixed, "
                "height blend %llu pure stone (mean height %.3f against the band's %.3f), %llu pure sand\n",
                masks_on, masks_off, static_cast<unsigned long long>(depth0_bytes), static_cast<unsigned long long>(off_bytes), static_cast<unsigned long long>(band), static_cast<unsigned long long>(mixed_bilinear),
                static_cast<unsigned long long>(stone_tops), top_height, band_height, static_cast<unsigned long long>(sand_pure));
    JAGE_CHECK(depth0_bytes == 0u && off_bytes == 0u);
    // the texture slots classes compile the masks out and build none: every frame is the bilinear one
    if (dev->capabilities().binding == r::BindingModel::TextureSlots) {
        std::uint64_t slots_bytes = 0;
        for (std::size_t i = 0; i < today.size(); ++i) slots_bytes += today[i] != depth[i] ? 1u : 0u;
        JAGE_CHECK(masks_on == 0u && slots_bytes == 0u);
        return;
    }
    JAGE_CHECK(masks_on == 2u && masks_off == 0u);
    JAGE_CHECK(band > 1000u && mixed_bilinear * 100 >= band * 95);
    JAGE_CHECK(stone_tops * 10 >= band && sand_pure * 10 >= band);
    JAGE_CHECK(top_height >= band_height + 0.15);
    dev->wait_idle();
    JAGE_CHECK(dev->gpu_errors() == 0u);
}

namespace {
constexpr std::uint32_t kSoftLayers = 6;
std::vector<tr::TerrainLayer> plain_colours() {
    const std::uint8_t colour[kSoftLayers][3] = {{200, 60, 50}, {60, 190, 70}, {60, 80, 210}, {220, 210, 70}, {190, 70, 200}, {70, 200, 210}};
    std::vector<tr::TerrainLayer> out(kSoftLayers);
    for (std::size_t i = 0; i < out.size(); ++i) {
        tr::TerrainLayer& l = out[i];
        l.tile_x = l.tile_z = 4;
        l.smoothness = 0; l.metallic = 0;
        l.albedo.width = l.albedo.height = 8; l.albedo.srgb = true;
        l.albedo.pixels.resize(8 * 8 * 4);
        for (std::size_t p = 0; p < l.albedo.pixels.size(); p += 4) { l.albedo.pixels[p] = colour[i][0]; l.albedo.pixels[p + 1] = colour[i][1]; l.albedo.pixels[p + 2] = colour[i][2]; l.albedo.pixels[p + 3] = 255; }
    }
    return out;
}
constexpr std::uint16_t second_layer(std::uint32_t layer, std::uint32_t share) { return static_cast<std::uint16_t>(share == 0 ? 0u : layer | (share << 8)); }
// three layers around the corner (64, 64): each quad its sector's, the second one of the nearest other sector within two quads
std::uint32_t sector(double x, double z) { return z < 64 ? 0u : x < 64 ? 1u : 2u; }
std::uint8_t sectors(std::int64_t qx, std::int64_t qz, const void*) { return static_cast<std::uint8_t>(sector(static_cast<double>(qx) + 0.5, static_cast<double>(qz) + 0.5)); }
std::uint16_t sector_blend(std::int64_t qx, std::int64_t qz, const void*) {
    const double x = static_cast<double>(qx) + 0.5, z = static_cast<double>(qz) + 0.5;
    const std::uint32_t own = sector(x, z);
    double nearest = 3;
    std::uint32_t other = own;
    for (int dz = -2; dz <= 2; ++dz)
        for (int dx = -2; dx <= 2; ++dx) {
            const std::uint32_t s = sector(x + dx, z + dz);
            const double d = std::sqrt(static_cast<double>(dx * dx + dz * dz));
            if (s != own && d < nearest) { nearest = d; other = s; }
        }
    return other == own ? std::uint16_t{0} : second_layer(other, nearest < 1.2 ? 200u : 80u);
}
// a path of one quad's width along x = 64 to 65, soft into the quads beside it
std::uint8_t path_quad(std::int64_t qx, std::int64_t, const void*) { return qx == 64 ? 1u : 0u; }
std::uint16_t path_blend(std::int64_t qx, std::int64_t, const void*) { return qx == 63 || qx == 65 ? second_layer(1, 110) : std::uint16_t{0}; }
// every quad another pair and share of six layers: up to eight layers meet in one place
std::uint32_t mixed(std::int64_t qx, std::int64_t qz, std::uint32_t salt) {
    std::uint32_t h = static_cast<std::uint32_t>(qx) * 73856093u ^ static_cast<std::uint32_t>(qz) * 19349663u ^ salt * 83492791u;
    h ^= h >> 13; h *= 0x5BD1E995u; h ^= h >> 15;
    return h;
}
std::uint8_t mixed_quad(std::int64_t qx, std::int64_t qz, const void*) { return static_cast<std::uint8_t>(mixed(qx, qz, 1) % kSoftLayers); }
std::uint16_t mixed_blend(std::int64_t qx, std::int64_t qz, const void*) {
    const std::uint32_t own = mixed_quad(qx, qz, nullptr);
    return second_layer((own + 1 + mixed(qx, qz, 2) % (kSoftLayers - 1)) % kSoftLayers, mixed(qx, qz, 3) % 256u);
}
std::uint16_t stones_soft(std::int64_t qx, std::int64_t, const void*) {
    constexpr std::uint32_t shares[3] = {225, 135, 45};
    const std::int64_t away = qx < 64 ? 63 - qx : qx - 64;
    return away < 3 ? second_layer(qx < 64 ? 1u : 0u, shares[away]) : std::uint16_t{0};
}
std::uint16_t no_blend(std::int64_t, std::int64_t, const void*) { return 0; }
// the largest step of a channel between two pixels side by side, and the first of the two
int largest_step(const std::vector<std::uint8_t>& px, std::uint32_t size, std::uint32_t* where = nullptr) {
    int most = 0;
    for (std::uint32_t y = 0; y + 1 < size; ++y)
        for (std::uint32_t x = 0; x + 1 < size; ++x) {
            const std::size_t at = (static_cast<std::size_t>(y) * size + x) * 4;
            for (std::size_t c = 0; c < 3; ++c) {
                const int step = std::max(std::abs(px[at + c] - px[at + 4 + c]), std::abs(px[at + c] - px[at + std::size_t{size} * 4 + c]));
                if (step <= most) continue;
                most = step;
                if (where != nullptr) { where[0] = x; where[1] = y; }
            }
        }
    return most;
}
}  // namespace

// Soft borders: where three layers meet, along a path of one quad and where every quad changes the pair, the colour has no step:
// the place of the largest one, seen sixteen times as near, holds a slope, where a seam would keep its step
JAGE_TEST(soft_border, no_seam_where_the_pair_of_layers_changes) {
    auto dev = jage::test::create_native_device("terrain-soft-border");
    if (!dev) return;
    std::string error;
    tr::TerrainMaterial m;
    m.layers = plain_colours();
    m.compression = tr::LayerCompression::None;
    struct Case { const char* name; tr::WorldTiles::QuadFn quads; tr::WorldTiles::BlendFn blends; };
    for (const Case c : {Case{"three layers at one point", sectors, sector_blend}, Case{"path of one quad", path_quad, path_blend}, Case{"a new pair every quad", mixed_quad, mixed_blend}}) {
        std::vector<std::uint8_t> coarse, fine, zoomed, hard, none;
        JAGE_CHECK(render_stones(*dev, m, true, 256, coarse, error, nullptr, -1.0f, c.quads, c.blends) && render_stones(*dev, m, true, 4096, fine, error, nullptr, -1.0f, c.quads, c.blends));
        JAGE_CHECK(render_stones(*dev, m, true, 256, hard, error, nullptr, -1.0f, c.quads, nullptr) && render_stones(*dev, m, true, 256, none, error, nullptr, -1.0f, c.quads, no_blend));
        JAGE_CHECK(error.empty());
        if (coarse.size() != 256 * 256 * 4 || fine.size() != 4096u * 4096 * 4 || hard.size() != coarse.size()) return;
        JAGE_CHECK(hard == none);
        if (dev->capabilities().binding == r::BindingModel::TextureSlots) { JAGE_CHECK(coarse == hard); continue; }
        JAGE_CHECK(coarse != hard);
        std::uint32_t at[2] = {0, 0};
        const int step = largest_step(fine, 4096, at);
        const float wx = 60 + static_cast<float>(at[0] + 1) / 512, wz = 60 + static_cast<float>(at[1] + 1) / 512;
        JAGE_CHECK(render_stones(*dev, m, true, 256, zoomed, error, nullptr, -1.0f, c.quads, c.blends, 0.03125f, wx, wz) && zoomed.size() == 256u * 256 * 4);
        if (zoomed.size() != 256u * 256 * 4) return;
        const int slope = largest_step(zoomed, 256);
        std::printf("    %s: largest step %d of 255 at 2 mm a pixel, at (%.3f, %.3f); there %d at 0.12 mm\n", c.name, step, static_cast<double>(wx), static_cast<double>(wz), slope);
        JAGE_CHECK(step > 6 && slope > 0 && slope * 4 <= step);
        if (c.quads != path_quad) continue;
        // the path: its own colour in the middle, the ground's two quads away, and an edge that wanders
        const auto red = [&](std::uint32_t x, std::uint32_t y) { return static_cast<int>(coarse[(static_cast<std::size_t>(y) * 256 + x) * 4]); };
        std::uint32_t lo = 256, hi = 0;
        for (std::uint32_t y = 0; y < 256; ++y) {
            const int ground = red(80, y), path = red(144, y);
            JAGE_CHECK(ground - path > 60);
            std::uint32_t x = 144;
            while (x > 80 && red(x, y) * 2 < ground + path) --x;
            lo = std::min(lo, x); hi = std::max(hi, x);
        }
        std::printf("    the path's left edge wanders over %.2f m\n", static_cast<double>(hi - lo) / 32.0);
        JAGE_CHECK(hi - lo >= 6);
    }
    dev->wait_idle();
    JAGE_CHECK(dev->gpu_errors() == 0u);
}

// The map of the second layers is made with the first soft border: by a stroke in place or by a tile that comes with one, to the
// same picture; a stroke that takes the border back draws the hard one
JAGE_TEST(soft_border, the_second_map_is_made_with_the_first_soft_border_alone) {
    auto dev = jage::test::create_native_device("terrain-soft-map");
    if (!dev) return;
    const bool slots_device = dev->capabilities().binding == r::BindingModel::TextureSlots;
    std::string error;
    jage::scene::WorldTerrain t;
    t.set = true; t.samples = 129; t.quantum = 1.0 / 1024.0;
    jage::scene::WorldGrid g;
    g.cell = 128; g.count_x = 2; g.count_z = 1;
    tr::TerrainMaterial m;
    m.layers = plain_colours();
    m.compression = tr::LayerCompression::None;
    while (t.layers.size() < m.layers.size()) t.layers.push_back("layer-" + std::to_string(t.layers.size()));
    tr::RenderTile hard[2], soft[2];
    for (const bool blended : {false, true}) {
        tr::WorldTiles tiles;
        JAGE_CHECK(tiles.open_function(t, g, &level_ground, nullptr, error));
        tiles.set_quads(path_quad, nullptr);
        tiles.set_blends(blended ? path_blend : nullptr, nullptr);
        for (std::uint32_t cx = 0; cx < 2; ++cx) JAGE_CHECK(tiles.bake(cx, 0, (blended ? soft : hard)[cx], error));
    }
    const std::uint64_t one_byte = 130u * 130u * 2u;
    const auto frames = [&](const tr::RenderTile (&first)[2], bool strokes) {
        std::vector<std::vector<std::uint8_t>> out;
        rn::Renderer rnd(*dev);
        JAGE_CHECK(rnd.init(error));
        std::unique_ptr<tr::TerrainRenderer> terrain = tr::TerrainRenderer::create(rnd, t, g, 2, m, error);
        JAGE_CHECK(terrain != nullptr);
        if (terrain == nullptr) return out;
        JAGE_CHECK(terrain->stats().surface_bytes == one_byte);
        for (const std::uint32_t k : {1u, 0u}) { tr::RenderTile copy = first[k]; JAGE_CHECK(terrain->add(std::move(copy), error)); }
        JAGE_CHECK(terrain->stats().surface_bytes == (strokes || slots_device ? one_byte : one_byte * 3));
        tr::detail::Stage stage;
        tr::detail::stage_view(stage, tr::detail::kClearColor, 60.0f, 400.0f, {0, -1, 0});
        rn::Camera* cam = stage.world.get<rn::Camera>(stage.camera);
        cam->orthographic = true;
        cam->ortho_size = 70;
        tr::detail::aim(stage, {128, 50, 64}, {128, 0, 64}, {0, 0, -1});
        const rn::RenderSettings s = tr::detail::check_settings(512, 512);
        const auto draw = [&] {
            std::vector<std::uint8_t> px;
            for (int f = 0; f < 2; ++f) JAGE_CHECK(rnd.render_to_image(stage.world, s, px, error));
            out.push_back(std::move(px));
        };
        draw();
        if (!strokes) return out;
        const tr::TileRect rect{63, -1, 65, 128};
        JAGE_CHECK(terrain->update_surface(0, 0, rect, soft[0].surface, error, soft[0].blend));
        JAGE_CHECK(terrain->stats().surface_bytes == (slots_device ? one_byte : one_byte * 3));
        draw();
        JAGE_CHECK(terrain->update_surface(0, 0, rect, hard[0].surface, error));
        draw();
        return out;
    };
    const auto stroked = frames(hard, true), fresh = frames(soft, false);
    JAGE_CHECK(error.empty() && stroked.size() == 3 && fresh.size() == 1);
    if (stroked.size() != 3 || fresh.size() != 1) return;
    JAGE_CHECK((stroked[1] != stroked[0]) == !slots_device);
    JAGE_CHECK(stroked[1] == fresh[0] && stroked[2] == stroked[0]);
    dev->wait_idle();
    JAGE_CHECK(dev->gpu_errors() == 0u);
}

namespace {
// A device that has no memory left for the map of the second layers.
class NoSecondMapDevice final : public r::testing::ForwardingDevice {
public:
    NoSecondMapDevice(std::unique_ptr<r::Device> inner, r::Capabilities caps) : ForwardingDevice(std::move(inner), "no-second-map"), caps_(std::move(caps)) {}
    const r::Capabilities& capabilities() const noexcept override { return caps_; }
    r::TextureHandle create_texture(const r::TextureDesc& d, std::span<const std::uint8_t> i) override {
        if (std::string_view(d.name) != "terrain-blends") return ForwardingDevice::create_texture(d, i);
        ++refused;
        return {};
    }
    int refused = 0;

private:
    r::Capabilities caps_;
};
}  // namespace

// Bug: a tile with a soft border was not drawn at all when the map of the second layers could not be made.
JAGE_TEST(soft_border, without_memory_for_the_second_map_the_dominant_layers_are_drawn_with_one_warning) {
    auto inner = jage::test::create_native_device("terrain-soft-no-map");
    if (!inner) return;
    if (inner->capabilities().binding == r::BindingModel::TextureSlots) { std::printf("    skipped: a texture slots device makes no second map\n"); return; }
    const r::Capabilities caps = inner->capabilities();
    NoSecondMapDevice dev(std::move(inner), caps);
    int warnings = 0;
    void* before_user = nullptr;
    const jage::core::DiagnosticSink before = jage::core::diagnostic_sink(&before_user);
    jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* user) {
        if (d.severity == jage::core::Severity::Warning && d.subsystem == "terrain" && d.message.find("dominant layers") != std::string_view::npos) ++*static_cast<int*>(user);
    }, &warnings);
    tr::TerrainMaterial m;
    m.layers = plain_colours();
    m.compression = tr::LayerCompression::None;
    std::string error;
    std::vector<std::uint8_t> hard, soft;
    const bool drawn = render_stones(dev, m, true, 256, hard, error, nullptr, -1.0f, path_quad, nullptr) && render_stones(dev, m, true, 256, soft, error, nullptr, -1.0f, path_quad, path_blend);
    jage::core::set_diagnostic_sink(before, before_user);
    if (!drawn) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(drawn && dev.refused == 1 && warnings == 1 && !soft.empty() && soft == hard);
    dev.wait_idle();
}

// Bug: the depth of the height blend in a soft border was so deep that a stone faded half transparent instead of standing in the sand.
JAGE_TEST(soft_border, a_pixel_of_the_border_is_stone_or_sand_and_seldom_half_of_each) {
    auto dev = jage::test::create_native_device("terrain-soft-crisp");
    if (!dev) return;
    if (dev->capabilities().binding == r::BindingModel::TextureSlots) { std::printf("    skipped: a texture slots device draws the dominant layers\n"); return; }
    constexpr std::uint32_t kSize = 1024;
    for (const float depth : {0.0f, 0.35f}) {
        tr::TerrainMaterial m;
        m.layers = stones_and_sand(true);
        m.compression = tr::LayerCompression::None;
        m.height_blend = depth;
        std::vector<std::uint8_t> px;
        std::string error;
        JAGE_CHECK(render_stones(*dev, m, true, kSize, px, error, nullptr, -1.0f, stones_west, stones_soft) && error.empty());
        if (px.size() != std::size_t{kSize} * kSize * 4) return;
        // the middle 3 m of the border, where the weights lie between a quarter and three quarters
        std::uint64_t band = 0, mixed = 0, stones = 0;
        for (std::uint32_t y = 0; y < kSize; ++y) {
            const std::size_t row = std::size_t{y} * kSize * 4;
            const std::uint8_t *stone = &px[row + 8 * 4], *sand = &px[row + (kSize - 9) * 4];
            for (std::uint32_t x = kSize / 2 - 192; x < kSize / 2 + 192; ++x) {
                const std::uint8_t* at = &px[row + std::size_t{x} * 4];
                const auto is = [&](const std::uint8_t* c) { return std::abs(at[0] - c[0]) <= 3 && std::abs(at[1] - c[1]) <= 3 && std::abs(at[2] - c[2]) <= 3; };
                ++band;
                if (is(stone)) ++stones;
                else if (!is(sand)) ++mixed;
            }
        }
        std::printf("    material depth %.2f: %.1f %% of the border mixed, %.1f %% stone\n", static_cast<double>(depth), 100.0 * static_cast<double>(mixed) / static_cast<double>(band),
                    100.0 * static_cast<double>(stones) / static_cast<double>(band));
        JAGE_CHECK(mixed * 100 < band * 40 && stones * 100 > band * 25);
    }
    dev->wait_idle();
    JAGE_CHECK(dev->gpu_errors() == 0u);
}

// The mask heights lead a soft border also in a material without a height blend: stones stand out of the sand by their tops
JAGE_TEST(soft_border, the_mask_heights_break_the_border_so_the_stones_tops_stand_out_of_the_sand) {
    auto dev = jage::test::create_native_device("terrain-soft-stones");
    if (!dev) return;
    if (dev->capabilities().binding == r::BindingModel::TextureSlots) { std::printf("    skipped: a texture slots device draws the dominant layers\n"); return; }
    std::string error;
    constexpr std::uint32_t kSize = 256;
    tr::TerrainMaterial m;
    m.layers = stones_and_sand(true);
    m.compression = tr::LayerCompression::None;
    std::vector<std::uint8_t> px;
    JAGE_CHECK(render_stones(*dev, m, true, kSize, px, error, nullptr, -1.0f, stones_west, stones_soft) && error.empty());
    if (px.size() != kSize * kSize * 4) return;
    // how much stone a pixel shows, by blue against red, over the two quads on each side of the border
    double tops = 0, gaps = 0;
    std::uint32_t top_count = 0, gap_count = 0;
    for (std::uint32_t y = 0; y < kSize; ++y)
        for (std::uint32_t x = 96; x < 160; ++x) {
            const float wx = 60.0f + (static_cast<float>(x) + 0.5f) / kSize * 8.0f, wz = 60.0f + (static_cast<float>(y) + 0.5f) / kSize * 8.0f;
            const float u = wx / 4.0f - std::floor(wx / 4.0f), v = wz / 4.0f - std::floor(wz / 4.0f);
            const float h = stone_height(std::min(static_cast<std::uint32_t>(u * kStoneTexels), kStoneTexels - 1), std::min(static_cast<std::uint32_t>(v * kStoneTexels), kStoneTexels - 1));
            const std::size_t at = (static_cast<std::size_t>(y) * kSize + x) * 4;
            const double stone = static_cast<double>(px[at + 2]) / std::max<int>(px[at], 1);
            if (h > 0.8f) { tops += stone; ++top_count; }
            else if (h < 0.15f) { gaps += stone; ++gap_count; }
        }
    tops /= std::max(top_count, 1u);
    gaps /= std::max(gap_count, 1u);
    std::printf("    blue against red: %.3f on the stones' tops, %.3f in the gaps\n", tops, gaps);
    JAGE_CHECK(top_count > 500 && gap_count > 500 && tops > gaps + 0.15);
    dev->wait_idle();
    JAGE_CHECK(dev->gpu_errors() == 0u);
}

// A mask's red is the metallic, its alpha the smoothness, its green the occlusion: masked layers draw the frame of their constants; a darker green darkens the ambient light alone
JAGE_TEST(height_blend, the_mask_reads_metallic_from_red_smoothness_from_alpha_and_occlusion_from_green) {
    auto dev = jage::test::create_native_device("terrain-mask-channels");
    if (!dev) return;
    std::string error;
    constexpr std::uint32_t kSize = 128;
    constexpr std::uint8_t kMetallic = 102, kSmooth = 51;
    const auto masked = [&](std::uint8_t occlusion) {
        tr::TerrainMaterial m;
        m.layers = stones_and_sand(true);
        m.compression = tr::LayerCompression::None;
        for (tr::TerrainLayer& l : m.layers) {
            for (std::size_t p = 0; p < l.mask.pixels.size(); p += 4) { l.mask.pixels[p] = kMetallic; l.mask.pixels[p + 1] = occlusion; l.mask.pixels[p + 3] = kSmooth; }
            l.mask_mean = tr::mask_mean(l.mask);
        }
        return m;
    };
    tr::TerrainMaterial constants, zero;
    constants.layers = zero.layers = stones_and_sand(false);
    constants.compression = zero.compression = tr::LayerCompression::None;
    for (tr::TerrainLayer& l : constants.layers) { l.metallic = kMetallic / 255.0f; l.smoothness = kSmooth / 255.0f; }
    constexpr float kAmbient = 0.4f;
    std::vector<std::uint8_t> by_constants, by_zero, open, occluded, sun_open, sun_occluded;
    std::uint32_t masks_on = 0;
    JAGE_CHECK(render_stones(*dev, constants, true, kSize, by_constants, error, nullptr, kAmbient));
    JAGE_CHECK(render_stones(*dev, zero, true, kSize, by_zero, error, nullptr, kAmbient));
    JAGE_CHECK(render_stones(*dev, masked(255), true, kSize, open, error, &masks_on, kAmbient));
    JAGE_CHECK(render_stones(*dev, masked(96), true, kSize, occluded, error, nullptr, kAmbient));
    JAGE_CHECK(render_stones(*dev, masked(255), true, kSize, sun_open, error, nullptr, 0.0f));
    JAGE_CHECK(render_stones(*dev, masked(96), true, kSize, sun_occluded, error, nullptr, 0.0f));
    JAGE_CHECK(error.empty());
    if (by_constants.size() != kSize * kSize * 4 || by_zero.size() != by_constants.size() || open.size() != by_constants.size() || occluded.size() != by_constants.size() ||
        sun_open.size() != by_constants.size() || sun_occluded.size() != by_constants.size())
        return;
    int open_largest = 0, constants_from_zero = 0, brighter = 0;
    std::uint64_t darker = 0;
    for (std::size_t i = 0; i < by_constants.size(); ++i) {
        if (i % 4 == 3) continue;
        open_largest = std::max(open_largest, std::abs(static_cast<int>(open[i]) - static_cast<int>(by_constants[i])));
        constants_from_zero = std::max(constants_from_zero, std::abs(static_cast<int>(by_zero[i]) - static_cast<int>(by_constants[i])));
        brighter = std::max(brighter, static_cast<int>(occluded[i]) - static_cast<int>(open[i]));
        darker += occluded[i] < open[i] ? 1u : 0u;
    }
    std::printf("    %u mask layers; masked against the constants: largest %d levels (the constants against 0: %d); occlusion %d/255 under ambient %.1f: %llu of %u channels darker, brightest gain %d; "
                "sun alone: frames %s\n", masks_on, open_largest, constants_from_zero, 96, static_cast<double>(kAmbient), static_cast<unsigned long long>(darker), kSize * kSize * 3, brighter,
                sun_open == sun_occluded ? "equal" : "differ");
    if (dev->capabilities().binding == r::BindingModel::TextureSlots) {
        JAGE_CHECK(masks_on == 0u && open == by_zero && occluded == by_zero);
        return;
    }
    JAGE_CHECK(masks_on == 2u);
    JAGE_CHECK(constants_from_zero > 8);
    JAGE_CHECK(open_largest <= 1);
    JAGE_CHECK(brighter <= 0 && darker * 2 >= static_cast<std::uint64_t>(kSize) * kSize * 3);
    JAGE_CHECK(sun_open == sun_occluded);
    dev->wait_idle();
    JAGE_CHECK(dev->gpu_errors() == 0u);
}

JAGE_TEST(height_blend, the_surface_keeps_only_the_painted_height_band) {
    auto dev = jage::test::create_native_device("terrain-height-band", true, "terrain surface compute probe");
    if (!dev) return;
    const auto& caps = dev->capabilities();
    if (caps.binding == r::BindingModel::TextureSlots || !caps.compute || !caps.compute_buffers) {
        std::printf("    skipped: the height band needs mask maps and a buffer probe\n");
        return;
    }
    std::string error;
    jage::scene::WorldTerrain t;
    t.set = true; t.samples = 129; t.quantum = 1.0 / 1024.0; t.layers = {"high", "low"};
    jage::scene::WorldGrid g;
    g.cell = 128; g.count_x = 1; g.count_z = 1;
    tr::WorldTiles tiles;
    JAGE_CHECK(tiles.open_function(t, g, &level_ground, nullptr, error));
    tiles.set_quads(&stones_west, nullptr);
    // Heights 1 over 0, then two maps without heights whose border is the paint itself
    for (const bool heights : {true, false}) {
    tr::TerrainMaterial m;
    m.compression = tr::LayerCompression::None;
    m.height_blend = 0.75f;
    m.layers = stones_and_sand(true);
    // Red and green read back the shares directly. A patch off the sampled line gives each map its heights.
    for (std::size_t i = 0; i < m.layers.size(); ++i) {
        tr::TerrainLayer& layer = m.layers[i];
        for (std::size_t p = 0; p < layer.albedo.pixels.size(); p += 4) {
            const std::size_t x = p / 4 % kStoneTexels, y = p / 4 / kStoneTexels;
            const bool patch = x >= 24 && x < 40 && y >= 24 && y < 40;
            layer.albedo.pixels[p] = i == 0 ? 255 : 0;
            layer.mask.pixels[p + 2] = heights && (i == 0) != patch ? 255 : 0;
            layer.albedo.pixels[p + 1] = i == 0 ? 0 : 255;
            layer.albedo.pixels[p + 2] = 0;
        }
        layer.mask_mean = tr::mask_mean(layer.mask);
    }
    rn::Renderer rnd(*dev);
    JAGE_CHECK(rnd.init(error));
    auto terrain = tr::TerrainRenderer::create(rnd, t, g, 1, m, error);
    JAGE_CHECK(terrain != nullptr);
    if (!terrain) return;
    tr::RenderTile tile;
    JAGE_CHECK(tiles.bake(0, 0, tile, error) && terrain->add(std::move(tile), error));
    constexpr std::array<unsigned, 9> paint{0, 1, 4, 8, 16, 20, 24, 32, 64};
    std::vector<std::uint32_t> points;
    for (unsigned w : paint) points.insert(points.end(), {64u * 64u + 32u - w, 64u * 64u, terrain->slot_of(0, 0), 0u});
    std::vector<float> surface;
    JAGE_CHECK(terrain->read_surface(points, 0, surface, error) && surface.size() == paint.size() * 6);
    if (surface.size() != paint.size() * 6) return;
    float worst = 0;
    unsigned losses = 0;
    for (std::size_t i = 0; i < paint.size(); ++i) {
        const float red = static_cast<float>(paint[i]) / 64, green = 1 - red;
        const float top = red + std::min(1.0f, 4 * red);
        const float floor = std::max(top, green) - m.height_blend;
        const float a = heights ? std::clamp(top - floor, 0.0f, 4 * red) : red, b = heights ? std::clamp(green - floor, 0.0f, 4 * green) : green;
        const float* rgb = surface.data() + i * 6;
        const float delta = std::max(std::abs(rgb[0] - a / (a + b)), std::abs(rgb[1] - b / (a + b)));
        worst = std::max(worst, delta);
        JAGE_CHECK(delta <= 1.0f / 1024);
        if (a == 0 || b == 0) {
            JAGE_CHECK(rgb[a == 0 ? 0 : 1] == 0);
            ++losses;
        }
    }
    std::printf("    %s: %zu points, largest share error %.7f, %u losing shares checked for exact zero\n", heights ? "height band" : "level maps", paint.size(), static_cast<double>(worst), losses);
    }
    JAGE_CHECK(dev->gpu_errors() == 0u);
}

// TerrainSurfaceAtPosition reads the height-blended surface the terrain pass draws, inside the stones' transition
JAGE_TEST(height_blend, the_terrain_sample_returns_the_height_blended_surface) {
    auto dev = jage::test::create_native_device("terrain-height-blend-sample", true, "terrain surface compute probe");
    if (!dev) return;
    if (dev->capabilities().binding == r::BindingModel::TextureSlots) {
        std::printf("    the texture slots classes build no mask array: the bilinear case above holds their frame\n");
        return;
    }
    const bool surface_probe = dev->capabilities().compute && dev->capabilities().compute_buffers;
    std::string error;
    jage::scene::WorldTerrain t;
    t.set = true; t.samples = 129; t.quantum = 1.0 / 1024.0; t.layers = {"stones", "sand"};
    jage::scene::WorldGrid g;
    g.cell = 128; g.count_x = 1; g.count_z = 1;
    tr::WorldTiles tiles;
    JAGE_CHECK(tiles.open_function(t, g, &level_ground, nullptr, error));
    tiles.set_quads(&stones_west, nullptr);
    float differs = 0, cells_delta = 0, largest = 0;
    std::vector<float> bilinear, blended;
    for (int mode = 0; mode < 3; ++mode) {
        rn::Renderer rnd(*dev);
        JAGE_CHECK(rnd.init(error));
        tr::TerrainMaterial m;
        m.layers = stones_and_sand(true);
        m.compression = tr::LayerCompression::None;
        m.height_blend = mode == 0 ? 0.0f : 0.1f;
        m.stochastic.enabled = mode == 2;
        std::unique_ptr<tr::TerrainRenderer> terrain = tr::TerrainRenderer::create(rnd, t, g, 1, m, error);
        JAGE_CHECK(terrain != nullptr);
        if (terrain == nullptr) return;
        tr::RenderTile tile;
        JAGE_CHECK(tiles.bake(0, 0, tile, error) && terrain->add(std::move(tile), error));
        // the block is written by a frame: one with a graph asking for the sample is not needed, read_sample_at writes its own
        std::vector<float> xyz;
        std::vector<std::uint32_t> in;
        for (std::uint32_t k = 0; k < 64; ++k) {
            const std::uint32_t lx64 = 64u * 64u - 16u + (k % 8u) * 4u, lz64 = (60u + k / 8u) * 64u + 8u * (k % 5u);
            xyz.insert(xyz.end(), {static_cast<float>(lx64) / 64.0f, 0.0f, static_cast<float>(lz64) / 64.0f});
            in.insert(in.end(), {lx64, lz64, terrain->slot_of(0, 0), 0u});
        }
        const float grad = 4.0f / static_cast<float>(std::max(terrain->stats().layer_size, 1u));
        std::vector<float> surf, samp;
        if (surface_probe) JAGE_CHECK(terrain->read_surface(in, 0, surf, error) && surf.size() == 64u * 6u);
        JAGE_CHECK(terrain->read_sample_at(xyz, grad, samp, error) && samp.size() == 64u * 10u);
        if ((surface_probe && surf.size() != 64u * 6u) || samp.size() != 64u * 10u) return;
        for (std::size_t i = 0; i < 64; ++i)
            for (std::size_t c = 0; c < 3; ++c) {
                if (surface_probe) largest = std::max(largest, std::fabs(samp[i * 10 + 2 + c] - surf[i * 6 + c]));
                const float value = samp[i * 10 + 2 + c];
                if (mode == 0) bilinear.push_back(value);
                else if (mode == 1) {
                    blended.push_back(value);
                    differs = std::max(differs, std::fabs(value - bilinear[i * 3 + c]));
                } else cells_delta = std::max(cells_delta, std::fabs(value - blended[i * 3 + c]));
            }
    }
    std::printf("    sample against the terrain pass's blend: largest albedo difference %.6f (limit %.6f); height blend against bilinear: up to %.4f\n", static_cast<double>(largest), 1.0 / 1024.0, static_cast<double>(differs));
    JAGE_CHECK(largest <= 1.0f / 1024.0f);
    JAGE_CHECK(differs > 0.05f);
    std::printf("    stochastic against plain height blend: up to %.4f\n", static_cast<double>(cells_delta));
    JAGE_CHECK(cells_delta > 0.05f);
    dev->wait_idle();
    JAGE_CHECK(dev->gpu_errors() == 0u);
}

JAGE_TEST(holes, the_ground_hides_a_house_beyond_a_ridge_but_keeps_the_crest_and_a_cut) {
    auto dev = jage::test::create_native_device("terrain-occluder");
    if (!dev || !rn::occlusion_capable(dev->capabilities())) return;
    std::string error;
    rn::Renderer rnd(*dev);
    JAGE_CHECK(rnd.init(error));
    jage::scene::WorldTerrain wt;
    wt.set = true; wt.samples = 513; wt.quantum = 1.0 / 1024.0; wt.layers = {"ground"};
    jage::scene::WorldGrid grid;
    grid.cell = 512.0; grid.count_x = grid.count_z = 1;
    tr::WorldTiles tiles;
    JAGE_CHECK(tiles.open_function(wt, grid, [](std::int64_t, std::int64_t z, const void*) {
        return std::clamp(48.0f - std::abs(static_cast<float>(z) - 256.0f), 0.0f, 28.0f);
    }, nullptr, error));
    auto ground = tr::TerrainRenderer::create(rnd, wt, grid, 2, tr::TerrainMaterial{}, error);
    tr::RenderTile solid;
    JAGE_CHECK(ground && tiles.bake(0, 0, solid, error) && ground->add(std::move(solid), error));
    if (!ground) return;
    tr::detail::Stage stage;
    tr::detail::stage_view(stage, tr::detail::kClearColor, 50, 900);
    const auto house = stage.world.create<jage::scene::Transform, rn::MeshRenderer>();
    auto* mr = stage.world.get<rn::MeshRenderer>(house);
    mr->mesh.id = 776903;
    mr->material.id = rnd.create_material("terrain-test/house", rn::RuntimeMaterial("Unlit"));
    rnd.bind_mesh(mr->mesh.id, rnd.meshes().add_primitive("terrain-test/house", rn::make_cube(6)));
    auto s = tr::detail::check_settings(256, 144);
    s.shadows = false;
    const auto compare = [&](jage::schema::Vec3 centre, bool hidden) {
        stage.world.get<jage::scene::Transform>(house)->position = centre;
        std::vector<std::uint8_t> a, b;
        s.occlusion = rn::Occlusion::Off;
        JAGE_CHECK(rnd.render_to_image(stage.world, s, a, error));
        s.occlusion = rn::Occlusion::On;
        JAGE_CHECK(rnd.render_to_image(stage.world, s, b, error));
        JAGE_CHECK(!a.empty() && a == b);
        JAGE_CHECK(rnd.stats().occlusion && rnd.stats().occlusion_tested == 1);
        JAGE_CHECK(rnd.stats().occlusion_culled == (hidden ? 1u : 0u));
        JAGE_CHECK(rnd.stats().occlusion_prepass_draws > 0);
    };
    tr::detail::aim(stage, {256, 8, 350}, {256, 12, 256});
    compare({256, 4, 192}, true);
    compare({256, 31, 256}, false);
    // The test house uses Unlit so the occluder pass measures the ground alone.
    if (!dev->capabilities().software) for (const char* tier : {"high", "medium"}) {
        rn::QualityRequest q;
        q.tier = tier;
        q.capabilities = &dev->capabilities();
        auto at = rn::resolve_quality(q).settings;
        at.width = 1920; at.height = 1080; at.shadows = false;
        at.scene_clipmap = rn::SceneClipmapTier::Off;
        at.occlusion = rn::Occlusion::On;
        stage.world.get<rn::Camera>(stage.camera)->msaa = at.msaa;
        r::TextureDesc td;
        td.width = at.width; td.height = at.height;
        td.format = r::Format::RGBA16Float;
        td.usage = r::TextureUsage::CopyDest | r::TextureUsage::CopySource;
        td.name = "terrain-occlusion-target";
        const auto target = dev->create_texture(td);
        JAGE_CHECK(target.valid());
        if (!target.valid()) return;
        jage::rendergraph::Graph graph(*dev);
        graph.set_gpu_timing(jage::rendergraph::GpuTiming::On);
        std::uint64_t ns = 0;
        unsigned measured = 0;
        std::vector<std::uint8_t> image;
        JAGE_CHECK(rnd.render_to_image(stage.world, at, image, error));
        for (int i = 0; i < 32; ++i) {
            dev->begin_frame();
            graph.begin();
            const auto id = graph.import_texture(target, r::ResourceState::Common, td.name);
            rnd.render(stage.world, graph, id, at);
            graph.export_resource(id, r::ResourceState::Common);
            const bool ok = graph.compile();
            JAGE_CHECK(ok);
            if (ok) graph.execute();
            dev->end_frame();
            if (!ok) break;
            JAGE_CHECK(rnd.stats().occlusion_prepass_draws != 0);
            if (graph.frame_data().timed_frame < 6) continue;
            for (const auto& p : graph.frame_data().passes) if (p.name == "occlusion-prepass" && p.gpu_ns != 0) {
                ns += p.gpu_ns;
                ++measured;
            }
        }
        dev->wait_idle();
        graph.release();
        dev->destroy(target);
        if (measured) std::printf("    terrain only, %s 1920x1080, %u frames, occlusion-prepass %.5f GPU ms/view\n", tier, measured, static_cast<double>(ns) / measured / 1e6);
        else std::printf("    terrain only, %s, GPU timestamps unavailable\n", tier);
    }
    stage.world.get<rn::Camera>(stage.camera)->msaa = 1;
    tiles.set_quads([](std::int64_t x, std::int64_t z, const void*) -> std::uint8_t {
        return x >= 244 && x < 268 && z >= 244 && z < 268 ? tr::kCutQuad : 0u;
    }, nullptr);
    tr::RenderTile cut;
    JAGE_CHECK(tiles.bake(0, 0, cut, error) && ground->add(std::move(cut), error));
    tr::detail::aim(stage, {256, 64, 256}, {256, 0, 256}, {0, 0, -1});
    compare({256, 15, 256}, false);
    JAGE_CHECK(ground->stats().hole_draws != 0);
}

// A hole of 24 quads clips in the forward pass, the depth-normals prepass and the casters, drawn by the holes variant for one chunk
JAGE_TEST(holes, a_hole_of_24_quads_clips_in_the_forward_pass_the_prepass_and_the_casters) {
    auto dev = jage::test::create_native_device("terrain-holes");
    if (!dev) return;
    std::string error;
    tr::HolesReport h;
    JAGE_CHECK(tr::check_holes(*dev, 256, h, error));
    std::printf("    %u cut quads, variant on %u chunk, %u nodes, %u draws; forward %llu of %llu open, %llu elsewhere; prepass %llu of %llu; receiver %llu of %llu lit, %llu uncut%s%s\n", h.cut_quads, h.hole_chunks, h.hole_nodes, h.hole_draws,
                static_cast<unsigned long long>(h.open), static_cast<unsigned long long>(h.footprint), static_cast<unsigned long long>(h.open_outside), static_cast<unsigned long long>(h.prepass_open), static_cast<unsigned long long>(h.prepass_footprint),
                static_cast<unsigned long long>(h.receiver_lit), static_cast<unsigned long long>(h.receiver), static_cast<unsigned long long>(h.control_lit), error.empty() ? "" : ": ", error.c_str());
    JAGE_CHECK(h.cut_quads == 24u);
    JAGE_CHECK(h.hole_chunks == 1u);
    JAGE_CHECK(h.footprint > 0u && h.open == h.footprint && h.open_outside == 0u);
    JAGE_CHECK(h.far_level > 0u && h.far_footprint > 0u && h.far_open == h.far_footprint);
    JAGE_CHECK(h.prepass_footprint > 0u && h.prepass_open == h.prepass_footprint && h.prepass_outside == 0u);
    JAGE_CHECK(h.receiver_lit * 10u >= h.receiver * 9u);
    JAGE_CHECK(h.control_lit * 100u <= h.receiver);
}

// The layer switches: the layers off show the colour map, the normal maps off light the heights' normals; each off-state covers the frame
JAGE_TEST(material_off, layers_off_show_the_colour_map_and_normal_maps_off_light_the_heights_normals) {
    auto dev = jage::test::create_native_device("terrain-material-off");
    if (!dev) return;
    std::string error;
    rn::Renderer rnd(*dev);
    JAGE_CHECK(rnd.init(error));
    tr::WorldTiles tiles;
    JAGE_CHECK(tiles.open_synthetic(2, 2, 512, 513, 1, error, 8));
    tr::TerrainMaterial m;
    m.layers = tr::synthetic_layers(8, 32);
    JAGE_CHECK(tr::bake_colour_map(tiles, m, 32, m.colour_map, error));
    std::unique_ptr<tr::TerrainRenderer> t = tr::TerrainRenderer::create(rnd, tiles.terrain(), tiles.grid(), 4, m, error);
    JAGE_CHECK(t != nullptr);
    if (t == nullptr) return;
    for (std::uint32_t z = 0; z < 2; ++z)
        for (std::uint32_t x = 0; x < 2; ++x) {
            tr::RenderTile tile;
            JAGE_CHECK(tiles.bake(x, z, tile, error) && t->add(std::move(tile), error));
        }
    JAGE_CHECK(t->stats().layers == 8u && t->stats().layer_bytes > 0u && t->stats().colour_bytes > 0u);
    tr::detail::Stage stage;
    tr::detail::stage_view(stage, tr::detail::kClearColor, 50.0f, 4000.0f);
    tr::detail::aim(stage, {420, 200, 420}, {520, 0, 520});
    rn::RenderSettings s = tr::detail::check_settings(160, 90);
    const auto frame = [&](std::vector<std::uint8_t>& px) { for (int f = 0; f < 2; ++f) JAGE_CHECK(rnd.render_to_image(stage.world, s, px, error)); };
    const auto covered = [](const std::vector<std::uint8_t>& px) { std::size_t n = 0; for (std::size_t i = 0; i + 3 < px.size(); i += 4) if (px[i] != 255 || px[i + 1] != 0 || px[i + 2] != 255) ++n; return n; };
    const auto differ = [](const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b) { std::size_t n = 0; for (std::size_t i = 0; i < a.size() && i < b.size(); ++i) if (a[i] != b[i]) ++n; return n; };
    std::vector<std::uint8_t> full, no_maps, no_layers, colour_only;
    frame(full);
    s.terrain_normal_maps = false;
    frame(no_maps);
    s.terrain_normal_maps = true;
    s.terrain_layers = false;
    frame(no_layers);
    s.terrain_layers = true;
    s.terrain_colour_distance = 16;
    frame(colour_only);
    std::printf("    covered %zu / %zu / %zu of %zu; normal maps off differ in %zu bytes, layers off in %zu, layers off against the colour map everywhere %zu\n", covered(full), covered(no_maps), covered(no_layers), full.size() / 4,
                differ(full, no_maps), differ(full, no_layers), differ(no_layers, colour_only));
    JAGE_CHECK(covered(full) == full.size() / 4 && covered(no_maps) == full.size() / 4 && covered(no_layers) == full.size() / 4);
    // the low profile (the GL classes) reads no layer normal map, so the switch changes nothing there
    JAGE_CHECK(rnd.low_profile() || differ(full, no_maps) > 0u);
    JAGE_CHECK(differ(full, no_layers) > 0u);
    JAGE_CHECK(differ(no_layers, colour_only) == 0u);
}

// A layer whose normal map leans as a whole: under a sun 10 degrees up every cell has the brightness of a level map's, and plain
// tiling keeps the lean
JAGE_TEST(material_off, a_leaning_normal_map_lights_every_stochastic_cell_alike_in_low_sun) {
    auto dev = jage::test::create_native_device("terrain-leaning-cells");
    if (!dev) return;
    struct Light { double mean = 0, spread = 0; };
    const auto lit = [&](float degrees, bool cells) {
        tr::TerrainMaterial m;
        m.layers = stones_and_sand(false);
        jage::assets::Image& n = m.layers[0].normal;
        n.width = n.height = kStoneTexels; n.srgb = false;
        n.pixels.resize(m.layers[0].albedo.pixels.size());
        const float lean = std::sin(degrees * 0.0174532925f), up = std::sqrt(1.0f - lean * lean);
        for (std::size_t p = 0; p < n.pixels.size(); p += 4) {
            n.pixels[p] = static_cast<std::uint8_t>((lean * 0.5f + 0.5f) * 255.0f + 0.5f); n.pixels[p + 1] = 128;
            n.pixels[p + 2] = static_cast<std::uint8_t>((up * 0.5f + 0.5f) * 255.0f + 0.5f); n.pixels[p + 3] = 255;
        }
        m.layers[1] = m.layers[0];
        m.stochastic.enabled = cells;
        std::vector<std::uint8_t> px;
        std::string error;
        Light out;
        JAGE_CHECK(render_stones(*dev, m, true, 256, px, error, nullptr, 0.0f, &stones_west, nullptr, 32, 64, 64, {0.9848f, -0.1736f, 0}));
        std::vector<double> green;
        for (std::size_t i = 0; i + 3 < px.size(); i += 4) { green.push_back(px[i + 1]); out.mean += px[i + 1]; }
        if (green.empty()) return out;
        out.mean /= static_cast<double>(green.size());
        std::sort(green.begin(), green.end());
        out.spread = green[green.size() * 99 / 100] - green[green.size() / 100];
        return out;
    };
    const Light level = lit(0, true), leaning = lit(6, true), tiled = lit(6, false);
    std::printf("    green 0 to 255: level map %.1f, spread %.0f; leaning 6 degrees %.1f, spread %.0f; plain tiling %.1f, spread %.0f\n", level.mean, level.spread, leaning.mean, leaning.spread, tiled.mean, tiled.spread);
    JAGE_CHECK(level.mean > 20 && leaning.spread <= level.spread + 2 && std::fabs(leaning.mean - level.mean) <= 2);
    // the GL classes read no layer normal map
    JAGE_CHECK(dev->capabilities().binding == r::BindingModel::TextureSlots || std::fabs(tiled.mean - level.mean) > 10);
}

// A Flat world's ground 700 km out: the frame, the sample block's frames and its directories as at the world's zero, and the layers and their
// stochastic cells stay on the ground when the world's origin moves by an uneven way
JAGE_TEST(material_off, a_flat_world_at_700_km_draws_and_samples_as_at_zero_wherever_its_origin_stands) {
    auto dev = jage::test::create_native_device("terrain-flat-far");
    if (!dev) return;
    std::string error;
    tr::WorldTiles tiles;
    JAGE_CHECK(tiles.open_synthetic(2, 2, 512, 513, 1, error, 8));
    constexpr double kFarX = 684.0 * 1024, kFarZ = 391.0 * 1024;
    struct Run { double x, z, off_x, off_z; bool cells; std::vector<std::uint8_t> px; std::vector<std::uint32_t> words; };
    Run runs[5] = {{0, 0, 0, 0, false, {}, {}}, {kFarX, kFarZ, 0, 0, false, {}, {}}, {kFarX, kFarZ, 300.5, -200.25, false, {}, {}},
                   {kFarX, kFarZ, 0, 0, true, {}, {}}, {kFarX, kFarZ, 300.5, -200.25, true, {}, {}}};
    for (Run& run : runs) {
        rn::Renderer rnd(*dev);
        JAGE_CHECK(rnd.init(error));
        rn::MaterialStore::GraphShader sampled;
        sampled.requirements = jage::shadergraph::kNeedsTerrainSample;
        rnd.materials().set_graph_shader("ShaderGraph:test-terrain-sample", sampled);
        tr::TerrainMaterial m;
        m.layers = tr::synthetic_layers(8, 32);
        m.stochastic.enabled = run.cells;
        jage::scene::WorldGrid near_grid = tiles.grid();
        near_grid.origin_x = run.x;
        near_grid.origin_z = run.z;
        jage::scene::WorldGrid far_grid = near_grid;
        far_grid.cell = 1024;
        far_grid.count_x = far_grid.count_z = 1;
        std::unique_ptr<tr::TerrainRenderer> t = tr::TerrainRenderer::create(rnd, tiles.terrain(), near_grid, 4, m, error);
        std::unique_ptr<tr::TerrainRenderer> far_r = tr::TerrainRenderer::create(rnd, tiles.terrain(), far_grid, 1, tr::TerrainMaterial{}, error);
        JAGE_CHECK(t != nullptr && far_r != nullptr && far_r->set_far(*t, error));
        if (t == nullptr || far_r == nullptr) return;
        for (std::uint32_t z = 0; z < 2; ++z)
            for (std::uint32_t x = 0; x < 2; ++x) {
                tr::RenderTile tile;
                JAGE_CHECK(tiles.bake(x, z, tile, error) && t->add(std::move(tile), error));
            }
        tr::detail::Stage stage;
        tr::detail::stage_view(stage, tr::detail::kClearColor, 50.0f, 4000.0f);
        if (run.x != 0) {
            jage::scene::SceneOrigin& at = *stage.world.get<jage::scene::SceneOrigin>(stage.world.create<jage::scene::SceneOrigin>());
            at.space = jage::scene::WorldSpace::Flat;
            at.ecef = {run.x + run.off_x, 0, run.z + run.off_z};
        }
        rn::RenderSettings s = tr::detail::check_settings(320, 180);
        s.shadows = false;
        const float dx = static_cast<float>(run.off_x), dz = static_cast<float>(run.off_z);
        tr::detail::aim(stage, {500 - dx, jage::scene::synthetic_terrain_height(500, 500, 1) + 20.0f, 500 - dz}, {520 - dx, jage::scene::synthetic_terrain_height(520, 540, 1), 540 - dz});
        for (int f = 0; f < 2; ++f) JAGE_CHECK(rnd.render_to_image(stage.world, s, run.px, error));
        const auto w = t->last_sample_words();
        run.words.assign(w.begin(), w.end());
    }
    const auto differ = [](const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b) {
        std::size_t n = a.size() == b.size() ? 0 : a.size() + b.size();
        for (std::size_t i = 0; i < a.size() && i < b.size(); ++i) if (a[i] != b[i]) ++n;
        return n;
    };
    // both terrains' own frames (words 8 to 14 of their headers: the grid's place and the camera) and the two directories after the block's header
    const auto words_differ = [](const std::vector<std::uint32_t>& a, const std::vector<std::uint32_t>& b) {
        std::size_t n = a.size() == b.size() && a.size() > 112 ? 0 : 1;
        for (std::size_t i = 0; i < a.size() && i < b.size(); ++i)
            if (((i >= 40 && i <= 46) || (i >= 80 && i <= 86) || i >= 112) && a[i] != b[i]) ++n;
        return n;
    };
    const std::size_t far_px = differ(runs[0].px, runs[1].px), beside_px = differ(runs[0].px, runs[2].px), cells_px = differ(runs[3].px, runs[4].px), cells_on = differ(runs[1].px, runs[3].px);
    const std::size_t far_words = words_differ(runs[0].words, runs[1].words), beside_words = words_differ(runs[0].words, runs[2].words);
    std::printf("    at 700 km against zero: %zu bytes and %zu sample words apart; with the origin beside the grid %zu and %zu; stochastic cells over the two origins %zu, on against off %zu\n",
                far_px, far_words, beside_px, beside_words, cells_px, cells_on);
    JAGE_CHECK(far_px == 0 && beside_px == 0 && far_words == 0 && beside_words == 0);
    JAGE_CHECK(cells_px == 0 && cells_on > runs[1].px.size() / 8);
}

// Stochastic sampling on the world terrain (manual 15, "Stochastic sampling"): the same view of the same ground under render origins one
// grid apart draws the same cells, with the switch on as with it off, and with mask maps and the height blend through the cells
JAGE_TEST(material_off, stochastic_cells_stay_on_the_ground_when_the_render_origin_moves_one_grid) {
    auto dev = jage::test::create_native_device("terrain-stochastic-origin");
    if (!dev) return;
    std::string error;
    tr::WorldTiles tiles;
    JAGE_CHECK(tiles.open_synthetic(2, 2, 512, 513, 1, error, 8));
    std::vector<std::uint8_t> frames[3][2];
    std::array<float, 2> origins[3]{};
    std::uint32_t mask_layers = 0;
    for (const int on : {0, 1, 2}) {
        rn::Renderer rnd(*dev);
        JAGE_CHECK(rnd.init(error));
        tr::TerrainMaterial m;
        m.layers = tr::synthetic_layers(8, 32);
        m.stochastic.enabled = on > 0;
        if (on == 2) {
            tr::synthetic_masks(m.layers, 32);
            m.height_blend = 0.25f;
        }
        std::unique_ptr<tr::TerrainRenderer> t = tr::TerrainRenderer::create(rnd, tiles.terrain(), tiles.grid(), 4, m, error);
        JAGE_CHECK(t != nullptr);
        if (t == nullptr) return;
        if (on == 2) mask_layers = t->stats().mask_layers;
        for (std::uint32_t z = 0; z < 2; ++z)
            for (std::uint32_t x = 0; x < 2; ++x) {
                tr::RenderTile tile;
                JAGE_CHECK(tiles.bake(x, z, tile, error) && t->add(std::move(tile), error));
            }
        tr::detail::Stage stage;
        tr::detail::stage_view(stage, tr::detail::kClearColor, 50.0f, 4000.0f);
        rn::RenderSettings s = tr::detail::check_settings(320, 180);
        s.shadows = false;
        const auto frame = [&](std::vector<std::uint8_t>& px) { for (int f = 0; f < 2; ++f) JAGE_CHECK(rnd.render_to_image(stage.world, s, px, error)); };
        // 20 m over the ground at (520, 520), toward the ground at (540, 560): under the origin (0, 0, 0), then after a visit 1.5 km away under (1024, 0, 1024)
        const jage::schema::Vec3 eye{520, jage::scene::synthetic_terrain_height(520, 520, 1) + 20.0f, 520}, target{540, jage::scene::synthetic_terrain_height(540, 560, 1), 560};
        tr::detail::aim(stage, eye, target);
        frame(frames[on][0]);
        origins[on][0] = rnd.render_origin().x;
        tr::detail::aim(stage, {1600, 20, 1600}, {1620, 0, 1640});
        JAGE_CHECK(rnd.render_to_image(stage.world, s, frames[on][1], error));
        tr::detail::aim(stage, eye, target);
        frame(frames[on][1]);
        origins[on][1] = rnd.render_origin().x;
    }
    // the pixels that differ by more than `above` levels; the largest difference; the pixels the ground covers
    const auto differ = [](const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b, int above) {
        std::size_t n = 0;
        for (std::size_t i = 0; i + 2 < a.size() && i + 2 < b.size(); i += 4) {
            int d = 0;
            for (std::size_t c = 0; c < 3; ++c) d = std::max(d, std::abs(static_cast<int>(a[i + c]) - static_cast<int>(b[i + c])));
            if (d > above) ++n;
        }
        return n;
    };
    const auto largest = [](const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b) {
        int d = 0;
        for (std::size_t i = 0; i < a.size() && i < b.size(); ++i) if (i % 4 != 3) d = std::max(d, std::abs(static_cast<int>(a[i]) - static_cast<int>(b[i])));
        return d;
    };
    const auto covered = [](const std::vector<std::uint8_t>& px) { std::size_t n = 0; for (std::size_t i = 0; i + 3 < px.size(); i += 4) if (px[i] != 255 || px[i + 1] != 0 || px[i + 2] != 255) ++n; return n; };
    const std::size_t pixels = frames[1][0].size() / 4, ground = covered(frames[0][0]);
    std::printf("    ground %zu and %zu of %zu pixels; origins %.0f and %.0f m: switch off %zu pixels differ, %zu by more than a level, largest %d; switch on %zu, %zu, largest %d; on against off %zu\n",
                ground, covered(frames[1][0]), pixels, static_cast<double>(origins[1][0]), static_cast<double>(origins[1][1]), differ(frames[0][0], frames[0][1], 0), differ(frames[0][0], frames[0][1], 1),
                largest(frames[0][0], frames[0][1]), differ(frames[1][0], frames[1][1], 0), differ(frames[1][0], frames[1][1], 1), largest(frames[1][0], frames[1][1]), differ(frames[0][0], frames[1][0], 0));
    JAGE_CHECK(origins[0][0] == 0.0f && origins[0][1] == 1024.0f && origins[1][0] == 0.0f && origins[1][1] == 1024.0f);
    JAGE_CHECK(ground > pixels / 2 && covered(frames[1][0]) == ground);
    // the cells read another part of the texture: a two-tone checker keeps its tone in about half the reads, the normal map's bumps move the rest
    JAGE_CHECK(differ(frames[0][0], frames[1][0], 0) > ground / 2);
    // the relative positions round apart by a level, a few far pixels by more; cells hashed on the relative position move most of the ground by more
    JAGE_CHECK(differ(frames[0][0], frames[0][1], 1) < ground / 100 && differ(frames[1][0], frames[1][1], 1) < ground / 100);
    std::printf("    with %u mask maps and the height blend: %zu pixels differ by more than a level, largest %d; %zu differ from the cells without masks\n", mask_layers, differ(frames[2][0], frames[2][1], 1),
                largest(frames[2][0], frames[2][1]), differ(frames[1][0], frames[2][0], 0));
    JAGE_CHECK(origins[2][0] == 0.0f && origins[2][1] == 1024.0f && covered(frames[2][0]) == ground);
    const bool slots = dev->capabilities().binding == r::BindingModel::TextureSlots;
    JAGE_CHECK(mask_layers == (slots ? 0u : 8u));
    JAGE_CHECK(slots ? differ(frames[1][0], frames[2][0], 0) == 0 : differ(frames[1][0], frames[2][0], 0) > 0);
    JAGE_CHECK(differ(frames[2][0], frames[2][1], 1) < ground / 100);
}

// Environment.fog_display_mix on the terrain at half linear fog everywhere: each pixel reads decode(0.5 encode(c) + 0.5 encode(F))
// within one level of its colour without fog and the fog colour its linear-light frame implies
JAGE_TEST(material_off, display_encoded_linear_fog_mixes_the_terrain_in_srgb_within_one_level) {
    auto dev = jage::test::create_native_device("terrain-display-fog");
    if (!dev) return;
    std::string error;
    rn::Renderer rnd(*dev);
    JAGE_CHECK(rnd.init(error));
    tr::WorldTiles tiles;
    JAGE_CHECK(tiles.open_synthetic(2, 2, 512, 513, 1, error));
    auto t = tr::TerrainRenderer::create(rnd, tiles.terrain(), tiles.grid(), 4, tr::TerrainMaterial{}, error);
    JAGE_CHECK(t != nullptr);
    if (t == nullptr) return;
    for (std::uint32_t k = 0; k < 4; ++k) { tr::RenderTile tile; JAGE_CHECK(tiles.bake(k % 2, k / 2, tile, error) && t->add(std::move(tile), error)); }
    tr::detail::Stage stage;
    tr::detail::stage_view(stage, tr::detail::kClearColor, 50.0f, 4000.0f);
    tr::detail::aim(stage, {420, 200, 420}, {520, 0, 520});
    const jage::ecs::Entity e = stage.world.create<rn::Environment>();
    rn::Environment* env = stage.world.get<rn::Environment>(e);
    env->ambient_mode = rn::AmbientMode::Flat;
    env->ambient_sky_color = {0.05f, 0.05f, 0.05f, 1};
    env->fog_mode = rn::FogMode::Linear;
    env->fog_color = {0.02f, 0.05f, 0.09f, 1};
    env->fog_start = -1.0e6f;  // visible = (1e6 - z) / 2e6: 0.5 within 0.0003 at every depth of the view
    env->fog_end = 1.0e6f;
    rn::RenderSettings s = tr::detail::check_settings(160, 90);
    s.shadows = false;
    const auto frame = [&](bool fog, bool display, std::vector<float>& px) {
        env = stage.world.get<rn::Environment>(e);
        env->fog = fog;
        env->fog_display_mix = display;
        for (int f = 0; f < 2; ++f) JAGE_CHECK(rnd.render_to_float(stage.world, s, px, error));
    };
    std::vector<float> clear, linear, display;
    frame(false, false, clear);
    frame(true, false, linear);
    frame(true, true, display);
    JAGE_CHECK(clear.size() == linear.size() && clear.size() == display.size() && !clear.empty());
    const auto encode = [](float v) { v = std::max(v, 0.0f); return v > 0.0031308f ? 1.055f * std::pow(v, 1.0f / 2.4f) - 0.055f : 12.92f * v; };
    const auto decode = [](float v) { v = std::max(v, 0.0f); return v > 0.04045f ? std::pow((v + 0.055f) / 1.055f, 2.4f) : v / 12.92f; };
    std::size_t fogged = 0, checked = 0, changed = 0;
    float worst = 0;
    for (std::size_t i = 0; i + 3 < clear.size(); i += 4) {
        bool usable = true, terrain = false;
        for (std::size_t c = 0; c < 3; ++c) usable = usable && std::max({clear[i + c], linear[i + c], display[i + c]}) < 0.98f;
        if (!usable) continue;
        for (std::size_t c = 0; c < 3; ++c) {
            const float fog = 2.0f * linear[i + c] - clear[i + c];  // the exposed fog colour the linear-light frame mixed in at half
            const float want = decode(0.5f * encode(clear[i + c]) + 0.5f * encode(fog));
            worst = std::max(worst, 255.0f * std::fabs(encode(display[i + c]) - encode(want)));
            terrain = terrain || std::fabs(linear[i + c] - clear[i + c]) > 0.005f;
            changed += 255.0f * std::fabs(encode(display[i + c]) - encode(linear[i + c])) > 2.0f ? 1u : 0u;
        }
        ++checked;
        fogged += terrain ? 1u : 0u;
    }
    std::printf("    %zu of %zu pixels checked, %zu of them fogged, %zu channels more than 2 levels from linear-light fog, worst %g levels\n", checked, clear.size() / 4, fogged, changed, static_cast<double>(worst));
    JAGE_CHECK(fogged > clear.size() / 8 && changed > 0u && worst <= 1.0f);
}

JAGE_TEST(leaks, a_sun_5_degrees_high_leaks_no_light_under_a_ridge_across_a_level_change) {
    auto dev = jage::test::create_native_device("terrain-leaks");
    if (!dev) return;
    std::string error;
    tr::LeakReport l;
    JAGE_CHECK(tr::check_grazing_leaks(*dev, 512, l, error));
    std::printf("    %llu pixels in the ridge's shadow, %llu lit; border levels %u / %u%s%s\n", static_cast<unsigned long long>(l.shadowed), static_cast<unsigned long long>(l.leaks), l.border_level_fine, l.border_level_coarse,
                error.empty() ? "" : ": ", error.c_str());
    JAGE_CHECK(l.shadowed > 1000u);
    JAGE_CHECK(l.border_level_coarse == l.border_level_fine + 1u);
    JAGE_CHECK(l.leaks == 0u);
    std::printf("    control west of the ridge: %llu of %llu pixels lit\n", static_cast<unsigned long long>(l.control_lit), static_cast<unsigned long long>(l.control));
    JAGE_CHECK(l.control > 1000u && l.control_lit * 10 >= l.control * 9);
    std::printf("    the ridge out of view: %llu pixels in its shadow, %llu lit\n", static_cast<unsigned long long>(l.offview_shadowed), static_cast<unsigned long long>(l.offview_leaks));
    JAGE_CHECK(l.offview_shadowed > 1000u);
    JAGE_CHECK(l.offview_leaks == 0u);
    std::printf("    in perspective across %u cascades: %llu pixels in its shadow, %llu lit\n", l.cascades, static_cast<unsigned long long>(l.cascade_shadowed), static_cast<unsigned long long>(l.cascade_leaks));
    JAGE_CHECK(l.cascades >= 2u);
    JAGE_CHECK(l.cascade_shadowed > 1000u);
    JAGE_CHECK(l.cascade_leaks == 0u);
}

JAGE_TEST(off, off_draws_nothing_lod_off_draws_the_coarsest_nodes_and_shadows_off_casts_none) {
    auto dev = jage::test::create_native_device("terrain-off");
    if (!dev) return;
    std::string error;
    rn::Renderer rnd(*dev);
    JAGE_CHECK(rnd.init(error));
    tr::WorldTiles tiles;
    JAGE_CHECK(tiles.open_synthetic(2, 2, 512, 513, 1, error));
    std::unique_ptr<tr::TerrainRenderer> t = tr::TerrainRenderer::create(rnd, tiles.terrain(), tiles.grid(), 4, tr::TerrainMaterial{}, error);
    JAGE_CHECK(t != nullptr);
    if (t == nullptr) return;
    for (std::uint32_t z = 0; z < 2; ++z)
        for (std::uint32_t x = 0; x < 2; ++x) {
            tr::RenderTile tile;
            JAGE_CHECK(tiles.bake(x, z, tile, error) && t->add(std::move(tile), error));
        }
    jage::core::json::Value keys;
    jage::core::json::ParseError perr;
    JAGE_CHECK(jage::core::json::parse(R"({"terrain": false, "terrain_lod": false, "terrain_shadows": false, "terrain_lod_distance": 200, "terrain_layers": false, "terrain_normal_maps": false, "terrain_mask_maps": false, "terrain_stochastic": false, "terrain_colour_distance": 700, "terrain_layer_size": 256, "terrain_relief": false, "terrain_relief_detail": 5, "terrain_relief_distance": 24, "terrain_relief_step": 0.03125})", keys, perr));
    rn::RenderSettings parsed;
    std::vector<std::string> issues;
    rn::render_settings_from_json(keys, parsed, issues);
    JAGE_CHECK(issues.empty() && !parsed.terrain && !parsed.terrain_lod && !parsed.terrain_shadows && parsed.terrain_lod_distance == 200.0f);
    JAGE_CHECK(!parsed.terrain_layers && !parsed.terrain_normal_maps && !parsed.terrain_mask_maps && !parsed.terrain_stochastic && parsed.terrain_colour_distance == 700.0f && parsed.terrain_layer_size == 256u);
    JAGE_CHECK(!parsed.terrain_relief && parsed.terrain_relief_detail == 5u && parsed.terrain_relief_distance == 24.0f && parsed.terrain_relief_step == 0.03125f);
    const jage::core::json::Value written = rn::render_settings_to_json(parsed);
    rn::RenderSettings again;
    rn::render_settings_from_json(written, again, issues);
    JAGE_CHECK(!again.terrain_relief && again.terrain_relief_detail == 5u && again.terrain_relief_distance == 24.0f && again.terrain_relief_step == 0.03125f);
    JAGE_CHECK(!again.terrain && !again.terrain_lod && !again.terrain_shadows && again.terrain_lod_distance == 200.0f);
    JAGE_CHECK(!again.terrain_layers && !again.terrain_normal_maps && !again.terrain_mask_maps && !again.terrain_stochastic && again.terrain_colour_distance == 700.0f && again.terrain_layer_size == 256u);
    rn::RenderSettings low;
    rn::render_settings_from_json(rn::renderer_profile_defaults("low"), low, issues);
    JAGE_CHECK(low.terrain_layers && !low.terrain_normal_maps && !low.terrain_mask_maps && !low.terrain_stochastic && !low.terrain_relief && low.terrain_relief_detail == 1u && low.terrain_colour_distance == 600.0f && low.terrain_layer_size == 128u);
    jage::ecs::World world;
    const auto cam = world.create<jage::scene::Transform, rn::Camera>();
    world.get<jage::scene::Transform>(cam)->position = {150, 90, 150};
    world.get<jage::scene::Transform>(cam)->rotation = jage::terrain::detail::look(jage::terrain::detail::unit({1, -0.35f, 1}), {0, 1, 0});
    world.get<rn::Camera>(cam)->far_plane = 4000;
    const auto sun = world.create<jage::scene::Transform, rn::Light>();
    world.get<rn::Light>(sun)->kind = rn::LightKind::Directional;
    world.get<jage::scene::Transform>(sun)->rotation = jage::terrain::detail::look(jage::terrain::detail::unit({-0.4f, -0.8f, -0.45f}), {0, 1, 0});
    rn::RenderSettings s;
    s.width = 96; s.height = 54;
    s.shadow_distance = 600;
    std::vector<std::uint8_t> px;
    JAGE_CHECK(rnd.render_to_image(world, s, px, error));
    const tr::TerrainStats on = t->stats();
    s.terrain_lod = false;
    JAGE_CHECK(rnd.render_to_image(world, s, px, error));
    const tr::TerrainStats coarse = t->stats();
    s.terrain_lod = true;
    s.terrain_shadows = false;
    JAGE_CHECK(rnd.render_to_image(world, s, px, error));
    const tr::TerrainStats unshadowed = t->stats();
    s.terrain = false;
    JAGE_CHECK(rnd.render_to_image(world, s, px, error));
    const tr::TerrainStats off = t->stats();
    std::printf("    nodes: %u with the LOD (%u shadow), %u without, %u shadow nodes with shadows off, %u off\n", on.camera_nodes, on.shadow_nodes, coarse.camera_nodes, unshadowed.shadow_nodes, off.camera_nodes);
    JAGE_CHECK(on.camera_nodes > coarse.camera_nodes);
    JAGE_CHECK(on.shadow_nodes > 0u);
    JAGE_CHECK(coarse.camera_nodes > 0u && coarse.camera_nodes == coarse.per_level[6]);
    JAGE_CHECK(unshadowed.shadow_nodes == 0u && unshadowed.camera_nodes > 0u);
    JAGE_CHECK(off.camera_nodes == 0u && off.shadow_nodes == 0u);
}

namespace {
// Metal GPUs differ on shadow taps at grazing terrain: two levels at most, more than one on at most 0.05 % of the pixels.
bool twin_matches_on_metal(std::span<const std::uint8_t> frame, std::span<const std::uint8_t> ref, std::size_t& over_one, std::size_t& over_two) {
    over_one = 0;
    over_two = 0;
    if (frame.size() != ref.size()) return false;
    for (std::size_t p = 0; p + 4 <= frame.size(); p += 4) {
        over_one += r::compare_reference(frame.subspan(p, 4), ref.subspan(p, 4), 1) != 0 ? 1u : 0u;
        over_two += r::compare_reference(frame.subspan(p, 4), ref.subspan(p, 4), 2) != 0 ? 1u : 0u;
    }
    return over_two == 0 && over_one * 2000 <= frame.size() / 4;
}
// The painted view: as above, plus at most 0.01 % of the pixels at any distance, where a quad split between triangles gives other ddx/ddy.
bool painted_twin_matches_on_metal(std::span<const std::uint8_t> frame, std::span<const std::uint8_t> ref, std::size_t& over_one, std::size_t& over_two) {
    twin_matches_on_metal(frame, ref, over_one, over_two);
    return frame.size() == ref.size() && over_two * 10000 <= frame.size() / 4 && over_one * 2000 <= frame.size() / 4;
}
// A texture slots class against Metal's low profile: pixels more than kSlotsTwinLevels off in any channel, the mean and the largest difference
struct TwinDistance { std::size_t over = 0; double mean = 0; int largest = 0; };
constexpr int kSlotsTwinLevels = 8;
constexpr std::size_t kSlotsTwinShare = 100;
constexpr double kSlotsTwinMean = 0.5;
TwinDistance twin_distance(std::span<const std::uint8_t> frame, std::span<const std::uint8_t> ref) {
    TwinDistance d;
    std::uint64_t sum = 0;
    const std::size_t bytes = std::min(frame.size(), ref.size());
    for (std::size_t p = 0; p + 4 <= bytes; p += 4) {
        int worst = 0;
        for (std::size_t c = 0; c < 3; ++c) {
            const int v = std::abs(static_cast<int>(frame[p + c]) - static_cast<int>(ref[p + c]));
            sum += static_cast<std::uint64_t>(v);
            worst = std::max(worst, v);
        }
        d.over += worst > kSlotsTwinLevels ? 1u : 0u;
        d.largest = std::max(d.largest, worst);
    }
    d.mean = bytes >= 4 ? static_cast<double>(sum) / static_cast<double>(bytes / 4 * 3) : 0.0;
    return d;
}
}  // namespace

JAGE_TEST(reference, another_metal_gpu_may_differ_by_two_levels_on_a_few_twin_pixels_and_no_more) {
    const std::size_t pixels = 320 * 180;
    const std::vector<std::uint8_t> ref(pixels * 4, 100);
    std::size_t over_one = 0, over_two = 0;
    std::vector<std::uint8_t> m1 = ref;
    for (const std::size_t px : {std::size_t{55 * 320 + 31}, std::size_t{118 * 320 + 27}, std::size_t{123 * 320 + 273}}) m1[px * 4] = 98;
    JAGE_CHECK(twin_matches_on_metal(m1, ref, over_one, over_two) && over_one == 3u && over_two == 0u);
    std::vector<std::uint8_t> one_pixel = ref;
    for (std::size_t c = 0; c < 3; ++c) one_pixel[(60 * 320 + 40) * 4 + c] = 98;
    JAGE_CHECK(twin_matches_on_metal(one_pixel, ref, over_one, over_two) && over_one == 1u && over_two == 0u);
    const std::vector<std::uint8_t> short_frame(ref.begin(), ref.end() - 4);
    JAGE_CHECK(!twin_matches_on_metal(short_frame, ref, over_one, over_two));
    std::vector<std::uint8_t> three = ref;
    three[4] = 103;
    JAGE_CHECK(!twin_matches_on_metal(three, ref, over_one, over_two) && over_two == 1u);
    std::vector<std::uint8_t> many = ref;
    for (std::size_t px = 0; px < 29; ++px) many[px * 4 * 100 + 1] = 102;
    JAGE_CHECK(!twin_matches_on_metal(many, ref, over_one, over_two) && over_one == 29u && over_two == 0u);
    std::vector<std::uint8_t> limit = ref;
    for (std::size_t px = 0; px < 28; ++px) limit[px * 4 * 100 + 1] = 102;
    JAGE_CHECK(twin_matches_on_metal(limit, ref, over_one, over_two) && over_one == 28u);
}

JAGE_TEST(reference, another_metal_gpu_may_take_other_split_quad_derivatives_on_five_painted_pixels_and_no_more) {
    const std::size_t pixels = 320 * 180;
    const std::vector<std::uint8_t> ref(pixels * 4, 100);
    std::size_t over_one = 0, over_two = 0;
    std::vector<std::uint8_t> m1 = ref;
    m1[(54 * 320 + 251) * 4 + 1] = 115;
    m1[(54 * 320 + 251) * 4 + 2] = 64;
    m1[(143 * 320 + 185) * 4 + 2] = 98;
    m1[(155 * 320 + 185) * 4] = 98;
    JAGE_CHECK(!twin_matches_on_metal(m1, ref, over_one, over_two));
    JAGE_CHECK(painted_twin_matches_on_metal(m1, ref, over_one, over_two) && over_one == 3u && over_two == 1u);
    std::vector<std::uint8_t> five = ref;
    for (std::size_t px = 0; px < 5; ++px) five[px * 4 * 1000] = 200;
    JAGE_CHECK(painted_twin_matches_on_metal(five, ref, over_one, over_two) && over_two == 5u);
    std::vector<std::uint8_t> six = five;
    six[5 * 4 * 1000] = 200;
    JAGE_CHECK(!painted_twin_matches_on_metal(six, ref, over_one, over_two) && over_two == 6u);
    std::vector<std::uint8_t> many = ref;
    for (std::size_t px = 0; px < 29; ++px) many[px * 4 * 100 + 1] = 102;
    JAGE_CHECK(!painted_twin_matches_on_metal(many, ref, over_one, over_two) && over_one == 29u && over_two == 0u);
    const std::vector<std::uint8_t> short_frame(ref.begin(), ref.end() - 4);
    JAGE_CHECK(!painted_twin_matches_on_metal(short_frame, ref, over_one, over_two));
}

// The reference: one Metal GPU's file; other Metal GPUs within twin_matches_on_metal; D3D12 and Vulkan at most 0.5 % of pixels over two levels off
JAGE_TEST(reference, the_twin_view_matches_its_reference) {
    auto dev = jage::test::create_native_device("terrain-reference");
    if (!dev) return;
    std::string error;
    tr::TwinReport t;
    JAGE_CHECK(tr::compare_twin_tiles(*dev, 320, 180, t, error));
    const r::Backend backend = dev->capabilities().backend;
    const std::string file = std::string(JAGE_TERRAIN_REFS) + "/terrain-twin.rgba";
    std::vector<std::uint8_t> ref;
    if (backend == r::Backend::Metal) {
        if (jage::test::load_reference(file, t.frame, ref, true)) {
            std::size_t over_one = 0, over_two = 0;
            const bool matches = twin_matches_on_metal(t.frame, ref, over_one, over_two);
            std::printf("    %zu pixels more than one level off the reference, %zu more than two\n", over_one, over_two);
            if (!matches) jage::test::keep_actual(file, t.frame);
            JAGE_CHECK(matches);
        }
        return;
    }
    if (dev->capabilities().binding == r::BindingModel::TextureSlots) {
        std::printf("    the texture slots classes run the low profile: their frame is held against Metal's low profile in the painted twin view\n");
        JAGE_CHECK(t.max_difference <= 1u);
        return;
    }
    if (!jage::test::read_reference(file, ref)) return;
    JAGE_CHECK(ref.size() == t.frame.size());
    const std::span<const std::uint8_t> frame(t.frame), metal(ref);
    std::size_t off = 0;
    for (std::size_t p = 0; p + 4 <= std::min(frame.size(), metal.size()); p += 4) off += r::compare_reference(frame.subspan(p, 4), metal.subspan(p, 4), 2) != 0 ? 1u : 0u;
    std::printf("    %zu pixels more than two levels off Metal's reference\n", off);
    if (off * 200 > t.frame.size() / 4) jage::test::keep_actual(file, t.frame);
    JAGE_CHECK(off * 200 <= t.frame.size() / 4);
}

// The low profile's terrain pass, relief, eight layers and colour map: Metal's file, which the texture slots classes (gl31, gl30) are held against
JAGE_TEST(reference, the_painted_twin_view_in_the_low_profile_matches_metals_on_the_texture_slots_classes) {
    auto dev = jage::test::create_native_device("terrain-reference-low");
    if (!dev) return;
    const bool slots = dev->capabilities().binding == r::BindingModel::TextureSlots;
    if (!slots && dev->capabilities().backend != r::Backend::Metal) {
        std::printf("    skipped: Metal writes this file and the texture slots classes read it\n");
        return;
    }
    const std::string previous = jage::shaders::default_profile();
    struct RestoreProfile { std::string p; ~RestoreProfile() { jage::shaders::set_default_profile(p); } } restore{previous};
    if (!slots) jage::shaders::set_default_profile("low");
    std::string error;
    tr::TwinReport t;
    JAGE_CHECK(tr::compare_twin_tiles(*dev, 320, 180, t, error, 8, 600));
    if (!error.empty()) std::printf("    %s\n", error.c_str());
    const std::string file = std::string(JAGE_TERRAIN_REFS) + "/terrain-twin-painted-low.rgba";
    std::vector<std::uint8_t> ref;
    if (!slots) {
        if (jage::test::load_reference(file, t.frame, ref, true)) {
            std::size_t over_one = 0, over_two = 0;
            const bool matches = painted_twin_matches_on_metal(t.frame, ref, over_one, over_two);
            std::printf("    %zu pixels more than one level off the reference, %zu more than two\n", over_one, over_two);
            if (!matches) jage::test::keep_actual(file, t.frame);
            JAGE_CHECK(matches);
        }
        return;
    }
    if (!jage::test::read_reference(file, ref)) return;
    JAGE_CHECK(ref.size() == t.frame.size());
    const TwinDistance d = twin_distance(t.frame, ref);
    std::printf("    against Metal's low profile: %zu of %zu pixels more than %d levels off (limit %zu), mean difference %.3f (limit %.3f), largest %d; four tiles against one tile: largest %u\n", d.over,
                t.frame.size() / 4, kSlotsTwinLevels, t.frame.size() / 4 / kSlotsTwinShare, d.mean, kSlotsTwinMean, d.largest, t.max_difference);
    const bool matches = d.over * kSlotsTwinShare <= t.frame.size() / 4 && d.mean <= kSlotsTwinMean;
    if (!matches) jage::test::keep_actual(file, t.frame);
    JAGE_CHECK(matches);
    JAGE_CHECK(t.max_difference <= 1u);
    JAGE_CHECK(dev->gpu_errors() == 0);
}

// The low profile's rule (non-uniform resource indexing is an error there): the slot is an array layer, the array's index uniform
JAGE_TEST(low_profile, the_terrain_stages_compile_in_the_low_profile_without_non_uniform_resource_indexing) {
    namespace sh = jage::shaders;
    const std::string lib = sh::engine_library_path();
    for (const auto& [entry, stage] : {std::pair{"vsTerrain", sh::Stage::Vertex}, std::pair{"vsTerrainShadow", sh::Stage::Vertex}, std::pair{"fsTerrain", sh::Stage::Fragment},
                                       std::pair{"fsTerrainDepthNormals", sh::Stage::Fragment}, std::pair{"fsTerrainShadow", sh::Stage::Fragment}, std::pair{"fsTerrainHoles", sh::Stage::Fragment},
                                       std::pair{"fsTerrainHolesDepthNormals", sh::Stage::Fragment}, std::pair{"fsTerrainHolesShadow", sh::Stage::Fragment}}) {
        sh::CompileRequest req;
        req.source_path = jage::platform::join(jage::platform::join(lib, "renderer"), "terrain_cdlod.slang");
        req.search_paths = {jage::platform::join(lib, "rhi"), jage::platform::join(lib, "renderer")};
        req.entry = entry;
        req.stage = stage;
        req.target = sh::Target::Spirv;
        req.profile = "low";
        const sh::CompileResult r = sh::compile(req);
        if (!r.ok) std::printf("    %s: %s\n", entry, r.diagnostics.c_str());
        for (const sh::NonUniformAccess& n : r.non_uniform) std::printf("    %s: non-uniform %s at %s\n", entry, n.resource.c_str(), n.location.c_str());
        JAGE_CHECK(r.ok);
        JAGE_CHECK(r.non_uniform.empty());
    }
}

// A device whose shaders compile the low profile reads no layer normal and no mask: the terrain builds the albedo array alone
JAGE_TEST(low_profile, a_low_profile_device_builds_no_layer_normal_or_mask_array) {
    auto dev = jage::test::create_native_device("terrain-low-profile-arrays");
    if (!dev) return;
    std::string error;
    tr::WorldTiles tiles;
    JAGE_CHECK(tiles.open_synthetic(1, 1, 512, 513, 1, error, 4));
    if (dev->capabilities().binding == r::BindingModel::TextureSlots) {
        tr::TerrainStats stats[2];
        for (const int run : {0, 1}) {
            rn::Renderer rnd(*dev);
            JAGE_CHECK(rnd.init(error));
            tr::TerrainMaterial m;
            m.layers = tr::synthetic_layers(4, 32);
            if (run == 0) tr::synthetic_masks(m.layers, 32);
            m.normal_maps = run == 0;
            std::unique_ptr<tr::TerrainRenderer> t = tr::TerrainRenderer::create(rnd, tiles.terrain(), tiles.grid(), 1, m, error);
            JAGE_CHECK(t != nullptr);
            if (t == nullptr) return;
            stats[run] = t->stats();
        }
        std::printf("    slots layer bytes: %llu requested normals+masks (%u mask layers), %llu albedo alone\n",
                    static_cast<unsigned long long>(stats[0].layer_bytes), stats[0].mask_layers, static_cast<unsigned long long>(stats[1].layer_bytes));
        JAGE_CHECK(stats[0].mask_layers == 0u && stats[0].mask_bytes == 0u && stats[0].layer_bytes == stats[1].layer_bytes);
        return;
    }
    const std::string previous = jage::shaders::default_profile();
    struct RestoreProfile { std::string p; ~RestoreProfile() { jage::shaders::set_default_profile(p); } } restore{previous};
    tr::TerrainStats stats[3];
    for (const int run : {0, 1, 2}) {
        jage::shaders::set_default_profile(run == 1 ? "low" : previous);
        rn::Renderer rnd(*dev);
        JAGE_CHECK(rnd.init(error));
        tr::TerrainMaterial m;
        m.layers = tr::synthetic_layers(4, 32);
        if (run < 2) tr::synthetic_masks(m.layers, 32);
        m.normal_maps = run < 2;
        std::unique_ptr<tr::TerrainRenderer> t = tr::TerrainRenderer::create(rnd, tiles.terrain(), tiles.grid(), 1, m, error);
        JAGE_CHECK(t != nullptr);
        if (t == nullptr) return;
        stats[run] = t->stats();
    }
    std::printf("    layer bytes: %llu with normals and masks, %llu in the low profile (%u mask layers), %llu albedo alone\n", static_cast<unsigned long long>(stats[0].layer_bytes),
                static_cast<unsigned long long>(stats[1].layer_bytes), stats[1].mask_layers, static_cast<unsigned long long>(stats[2].layer_bytes));
    JAGE_CHECK(stats[0].mask_layers == 4u && stats[0].layer_bytes > stats[2].layer_bytes);
    JAGE_CHECK(stats[1].mask_layers == 0u && stats[1].mask_bytes == 0u && stats[1].layer_bytes == stats[2].layer_bytes);
}

// Bug: TerrainPush was 40 bytes on Metal and 48 on Vulkan. The block the renderer writes (GpuDrawPush) is the terrain's on every target.
JAGE_TEST(low_profile, the_terrain_push_block_is_the_cpu_struct_on_every_target) {
    namespace sh = jage::shaders;
    const std::string lib = sh::engine_library_path();
    for (const sh::Target target : {sh::Target::Metal, sh::Target::Spirv, sh::Target::Hlsl, sh::Target::Glsl}) {
        for (const auto& [entry, stage] : {std::pair{"vsTerrain", sh::Stage::Vertex}, std::pair{"fsTerrain", sh::Stage::Fragment}, std::pair{"vsTerrainShadow", sh::Stage::Vertex}}) {
            sh::CompileRequest req;
            req.source_path = jage::platform::join(jage::platform::join(lib, "renderer"), "terrain_cdlod.slang");
            req.search_paths = {jage::platform::join(lib, "rhi"), jage::platform::join(lib, "renderer")};
            req.entry = entry;
            req.stage = stage;
            req.target = target;
            const sh::CompileResult r = sh::compile(req);
            if (!r.ok) std::printf("    %s %s: %s\n", entry, std::string(sh::target_name(target)).c_str(), r.diagnostics.c_str());
            JAGE_CHECK(r.ok);
            std::uint32_t size = 0;
            for (const sh::Binding& b : r.bindings) if (b.name == "gPush") size = b.size;
            if (size != sizeof(rn::GpuDrawPush)) std::printf("    %s %s: push block %u bytes, GpuDrawPush %zu\n", entry, std::string(sh::target_name(target)).c_str(), size, sizeof(rn::GpuDrawPush));
            JAGE_CHECK(size == sizeof(rn::GpuDrawPush));
        }
    }
}

// The baked tiles and the colour map of a generated world lie within their reference on every platform (manual 15, "Reference images").
JAGE_TEST(model, the_baked_tiles_and_colour_map_of_a_generated_world_lie_within_their_reference) {
    namespace st = jage::test;
    std::string error;
    tr::WorldTiles tiles;
    JAGE_CHECK(tiles.open_synthetic(2, 2, 512, 513, 1, error, 8));
    // heights in .f32, world codes in .u16, layers, cuts and the colour map in .u8, each part with its bound
    struct Part { std::string name; std::size_t count = 0; };
    std::vector<float> heights;
    std::vector<std::uint16_t> codes;
    std::vector<std::uint8_t> bytes;
    std::vector<Part> height_parts, code_parts, byte_parts;
    for (std::uint32_t z = 0; z < 2; ++z)
        for (std::uint32_t x = 0; x < 2; ++x) {
            tr::RenderTile t;
            JAGE_CHECK(tiles.bake(x, z, t, error));
            const std::string tile = "tile " + std::to_string(x) + "," + std::to_string(z);
            codes.insert(codes.end(), t.codes.begin(), t.codes.end());
            code_parts.push_back({tile + " codes", t.codes.size()});
            heights.insert(heights.end(), t.lo.begin(), t.lo.end());
            heights.insert(heights.end(), t.hi.begin(), t.hi.end());
            height_parts.push_back({tile + " lo and hi", t.lo.size() + t.hi.size()});
            bytes.insert(bytes.end(), t.surface.begin(), t.surface.end());
            bytes.insert(bytes.end(), t.node_cut.begin(), t.node_cut.end());
            byte_parts.push_back({tile + " surface and node_cut", t.surface.size() + t.node_cut.size()});
        }
    tr::TerrainMaterial m;
    m.layers = tr::synthetic_layers(8, 32);
    JAGE_CHECK(tr::bake_colour_map(tiles, m, 32, m.colour_map, error));
    bytes.insert(bytes.end(), m.colour_map.pixels.begin(), m.colour_map.pixels.end());
    byte_parts.push_back({"colour map", m.colour_map.pixels.size()});
    const std::string stem = std::string(JAGE_TERRAIN_REFS) + "/terrain/generated_world";
    const auto parts = [](const std::vector<Part>& list, auto got, auto ref, auto check) {
        JAGE_CHECK(got.size() == ref.size());
        if (got.size() != ref.size()) return;
        std::size_t at = 0;
        for (const Part& part : list) {
            JAGE_CHECK(check(part.name, got.subspan(at, part.count), ref.subspan(at, part.count)));
            at += part.count;
        }
    };
    std::vector<float> ref_heights;
    if (st::read_f32_reference(stem + ".f32", heights, ref_heights))
        parts(height_parts, std::span<const float>(heights), std::span<const float>(ref_heights),
              [](const std::string& n, std::span<const float> g, std::span<const float> r) { return st::check_within(n, g, r, st::Tolerance{1e-5, 1e-5, 0}); });
    std::vector<std::uint16_t> ref_codes;
    if (st::read_u16_reference(stem + ".u16", codes, ref_codes))
        parts(code_parts, std::span<const std::uint16_t>(codes), std::span<const std::uint16_t>(ref_codes),
              [](const std::string& n, std::span<const std::uint16_t> g, std::span<const std::uint16_t> r) { return st::check_within(n, g, r, 1); });
    std::vector<std::uint8_t> ref_bytes;
    if (st::read_u8_reference(stem + ".u8", bytes, ref_bytes))
        parts(byte_parts, std::span<const std::uint8_t>(bytes), std::span<const std::uint8_t>(ref_bytes),
              [](const std::string& n, std::span<const std::uint8_t> g, std::span<const std::uint8_t> r) { return st::check_within(n, g, r, 1); });
    std::printf("    generated world: %zu heights, %zu codes, %zu bytes against the reference\n", heights.size(), codes.size(), bytes.size());
}

// Derived terrain.layers.json blobs match build_layer_arrays byte for byte, start StreamedTerrain with 0 mips built, and refuse mismatches.
JAGE_TEST(prebaked, prebaked_terrain_layers_and_colour_map_match_encode_layer_byte_for_byte_and_refuse_mismatch) {
    auto dev = jage::test::create_native_device("terrain-prebaked");
    if (!dev) return;
    namespace p = jage::platform;
    namespace as = jage::assets;
    const jage::test::TempDir dir_tmp_2("terrain-prebaked-test", false);
    const std::string& dir = dir_tmp_2.path();
    (void)p::remove_directory(dir);
    JAGE_CHECK(p::create_directories(p::join(dir, "layers")) && p::create_directories(p::join(dir, "cache")));
    std::string error;
    // Build a 2x2 streamed world far file (129 samples, 4 layers).
    tr::WorldTiles tiles;
    JAGE_CHECK(tiles.open_synthetic(2, 2, 512, 129, 1, error, 4));
    std::vector<std::uint8_t> far_bytes = flat_far_file(129, 512.0);
    {
        jage::streaming::FarTerrainHead h;
        std::memcpy(&h, far_bytes.data(), sizeof h);
        h.layers = 4;
        std::memcpy(far_bytes.data(), &h, sizeof h);
        const std::size_t codes_off = (515u * 515u * 2u + 7u) & ~std::size_t{7};
        for (std::size_t q = 0; q < 514u * 514u; ++q) far_bytes[sizeof h + codes_off + q] = static_cast<std::uint8_t>(q & 3u);
    }
    // Write 4 PNG layers (albedo + normal) and layers.json.
    auto make_png = [](std::uint32_t side, std::uint8_t seed, bool normal) {
        as::Image img;
        img.width = img.height = side;
        img.format = as::PixelFormat::RGBA8;
        img.pixels.resize(static_cast<std::size_t>(side) * side * 4);
        for (std::uint32_t y = 0; y < side; ++y)
            for (std::uint32_t x = 0; x < side; ++x) {
                const std::size_t i = (static_cast<std::size_t>(y) * side + x) * 4;
                img.pixels[i + 0] = normal ? static_cast<std::uint8_t>(120 + ((x + seed) & 15)) : static_cast<std::uint8_t>((x * 7 + seed) & 255);
                img.pixels[i + 1] = normal ? static_cast<std::uint8_t>(120 + ((y + seed) & 15)) : static_cast<std::uint8_t>((y * 11 + seed) & 255);
                img.pixels[i + 2] = normal ? 255 : static_cast<std::uint8_t>(90 + seed * 10);
                img.pixels[i + 3] = 255;
            }
        return as::encode_png(img);
    };
    jage::core::json::Array jlayers;
    for (int i = 0; i < 4; ++i) {
        const std::string af = "a" + std::to_string(i) + ".png", nf = "n" + std::to_string(i) + ".png";
        JAGE_CHECK(p::write_file(p::join(dir, "layers/" + af), make_png(64, static_cast<std::uint8_t>(i * 13 + 3), false)));
        JAGE_CHECK(p::write_file(p::join(dir, "layers/" + nf), make_png(64, static_cast<std::uint8_t>(i * 17 + 5), true)));
        jage::core::json::Object o;
        o.emplace_back("index", jage::core::json::Value(i));
        o.emplace_back("albedo", jage::core::json::Value(af));
        o.emplace_back("normal", jage::core::json::Value(nf));
        o.emplace_back("tile_size", jage::core::json::Value(10.0));
        jlayers.emplace_back(std::move(o));
    }
    const std::string layers_json = p::join(dir, "layers/layers.json");
    {
        jage::core::json::Object root;
        root.emplace_back("layers", jage::core::json::Value(std::move(jlayers)));
        JAGE_CHECK(p::write_text(layers_json, jage::core::json::write(jage::core::json::Value(std::move(root)))));
    }
    jage::core::Sha256 lhash, shash;
    JAGE_CHECK(tr::terrain_layers_descriptor_hash(layers_json, 4, lhash, error));
    JAGE_CHECK(tr::terrain_layers_sources_hash(layers_json, 4, shash, error));
    as::DerivationCache cache(p::join(dir, "cache"));
    // Test both desktop (BC7, layer_size 0, normals true) and mobile/low (BC7, layer_size 32, normals false).
    for (const auto& [prof, lsize, norms] : {std::tuple{"desktop", 0u, true}, std::tuple{"mobile", 32u, false}}) {
        tr::TerrainMaterial mat;
        JAGE_CHECK(tr::load_layer_table(layers_json, mat.layers, error, true));
        mat.layer_size = lsize;
        mat.normal_maps = norms;
        mat.compression = tr::LayerCompression::BC7;
        tr::DerivedTerrainLayersResult dres;
        JAGE_CHECK(tr::derive_streamed_terrain_layers(cache, far_bytes, mat, 64, prof, lhash, shash, dres, error));
        JAGE_CHECK(dres.derived > 0 && !dres.json.empty());
        // Compare derived blobs, colour map, GpuTerrainLayer records and remap byte for byte against the runtime path.
        tr::detail::LayerArrays ref_arr;
        JAGE_CHECK(tr::detail::build_layer_arrays(mat, lsize, norms, ref_arr, error));
        tr::PrebakedTerrainLayers pre;
        JAGE_CHECK(tr::load_streamed_terrain_layers(dres.json, cache, lsize, norms, tr::LayerCompression::BC7, lhash, &shash, far_bytes, 64, pre, error));
        tr::PrebakedTerrainLayers pre_ro;
        JAGE_CHECK(tr::load_streamed_terrain_layers(dres.json, cache, lsize, norms, tr::LayerCompression::BC7, lhash, nullptr, far_bytes, 64, pre_ro, error) && pre_ro.valid);
        JAGE_CHECK(pre.valid && pre.has_colour_map && pre.albedo.size() == ref_arr.albedo.size() && pre.normal.size() == ref_arr.normal.size());
        tr::detail::LayerArrays pre_la;
        tr::detail::build_prebaked_layer_arrays(pre, pre_la);
        JAGE_CHECK(pre_la.size == ref_arr.size && pre_la.remap == ref_arr.remap);
        JAGE_CHECK(pre_la.records.size() == ref_arr.records.size() && !pre_la.records.empty());
        if (pre_la.records.size() == ref_arr.records.size() && !pre_la.records.empty()) {
            JAGE_CHECK(std::memcmp(pre_la.records.data(), ref_arr.records.data(), pre_la.records.size() * sizeof(rn::GpuTerrainLayer)) == 0);
        }
        for (std::size_t i = 0; i < std::min(pre.albedo.size(), ref_arr.albedo.size()); ++i) {
            JAGE_CHECK(pre.albedo[i].format == ref_arr.albedo[i].format && pre.albedo[i].mips.size() == ref_arr.albedo[i].mips.size());
            for (std::size_t m = 0; m < std::min(pre.albedo[i].mips.size(), ref_arr.albedo[i].mips.size()); ++m) {
                JAGE_CHECK(pre.albedo[i].mips[m].bytes == ref_arr.albedo[i].mips[m].bytes);
            }
        }
        for (std::size_t i = 0; i < std::min(pre.normal.size(), ref_arr.normal.size()); ++i) {
            JAGE_CHECK(pre.normal[i].format == ref_arr.normal[i].format && pre.normal[i].mips.size() == ref_arr.normal[i].mips.size());
            for (std::size_t m = 0; m < std::min(pre.normal[i].mips.size(), ref_arr.normal[i].mips.size()); ++m) {
                JAGE_CHECK(pre.normal[i].mips[m].bytes == ref_arr.normal[i].mips[m].bytes);
            }
        }
        {
            jage::streaming::FarTerrain ref_far;
            JAGE_CHECK(jage::streaming::read_far_terrain(far_bytes, ref_far, error));
            jage::scene::WorldTerrain ref_near_t, ref_far_t;
            jage::scene::WorldGrid ref_far_grid;
            tr::detail::init_far_geometry(ref_far.head, ref_near_t, ref_far_t, ref_far_grid);
            as::Image ref_cmap;
            JAGE_CHECK(tr::detail::bake_far_colour_map_image(ref_far, ref_far_t, ref_far_grid, mat, 64, ref_cmap, error));
            as::TextureBlob ref_cblob;
            JAGE_CHECK(tr::detail::encode_colour_map_blob(ref_cmap, as::MipBuildCause::Terrain, ref_cblob, error));
            JAGE_CHECK(pre.colour_map.format == ref_cblob.format && pre.colour_map.width == ref_cblob.width &&
                       pre.colour_map.height == ref_cblob.height && pre.colour_map.mips.size() == ref_cblob.mips.size());
            for (std::size_t m = 0; m < std::min(pre.colour_map.mips.size(), ref_cblob.mips.size()); ++m) {
                JAGE_CHECK(pre.colour_map.mips[m].width == ref_cblob.mips[m].width &&
                           pre.colour_map.mips[m].height == ref_cblob.mips[m].height &&
                           pre.colour_map.mips[m].bytes.size() == ref_cblob.mips[m].bytes.size() &&
                           std::memcmp(pre.colour_map.mips[m].bytes.data(), ref_cblob.mips[m].bytes.data(), ref_cblob.mips[m].bytes.size()) == 0);
            }
        }
        // Compare StreamedTerrain::create CPU encode (before) vs prebaked (after) start time and mips built.
        rn::Renderer rnd_cpu(*dev);
        JAGE_CHECK(rnd_cpu.init(error));
        tr::TerrainMaterial cpu_mat = mat;
        const as::MipBuildStats mc0 = as::mip_build_stats();
        const std::int64_t tc0 = p::monotonic_ns();
        auto st_cpu = tr::StreamedTerrain::create(rnd_cpu, std::vector<std::uint8_t>(far_bytes), tiles.grid(), std::move(cpu_mat), 4, 64, error);
        const double cpu_ms = static_cast<double>(p::monotonic_ns() - tc0) / 1e6;
        const as::MipBuildStats mcd = as::mip_build_stats() - mc0;
        JAGE_CHECK(st_cpu != nullptr && mcd.engine_total() > 0);
        st_cpu.reset();
        rn::Renderer rnd(*dev);
        JAGE_CHECK(rnd.init(error));
        tr::TerrainMaterial run_mat;
        run_mat.layer_size = lsize;
        run_mat.normal_maps = norms;
        run_mat.compression = tr::LayerCompression::BC7;
        run_mat.prebaked = std::move(pre);
        const as::MipBuildStats m0 = as::mip_build_stats();
        const std::int64_t tp0 = p::monotonic_ns();
        auto st = tr::StreamedTerrain::create(rnd, std::vector<std::uint8_t>(far_bytes), tiles.grid(), std::move(run_mat), 4, 64, error);
        const double pre_ms = static_cast<double>(p::monotonic_ns() - tp0) / 1e6;
        const as::MipBuildStats md = as::mip_build_stats() - m0;
        std::printf("    prebaked [%s]: cpu_ms=%.2f (mips=%llu) vs prebaked_ms=%.2f (mips=%llu)\n",
                    prof, cpu_ms, static_cast<unsigned long long>(mcd.engine_total()), pre_ms, static_cast<unsigned long long>(md.engine_total()));
        JAGE_CHECK(st != nullptr && md.engine_total() == 0);
        // the layers laid out beside the frame: the creation makes no staging buffer of its own, and both terrains draw the same picture
        rn::Renderer rnd_job(*dev);
        JAGE_CHECK(rnd_job.init(error));
        tr::TerrainMaterial job_mat;
        job_mat.layer_size = lsize;
        job_mat.normal_maps = norms;
        job_mat.compression = tr::LayerCompression::BC7;
        job_mat.prebaked = pre_ro;
        auto prepared = tr::StreamedTerrain::prepare(std::vector<std::uint8_t>(far_bytes), tiles.grid(), std::move(job_mat), 64, error);
        JAGE_CHECK(prepared != nullptr);
        const auto buffers = [&] {
            std::uint32_t n = 0;
            for (const r::MemoryUse& u : dev->memory_by_name()) if (u.name == "texture-staging-array") n += u.count;
            return n;
        };
        const std::uint32_t none = buffers();
        tr::StreamedTerrain::stage(rnd_job, *prepared);
        const jage::test::HangDeadline deadline(120.0);
        while (!tr::StreamedTerrain::staged(*prepared) && deadline.open()) std::this_thread::yield();
        const std::uint32_t laid = buffers();
        auto st_job = tr::StreamedTerrain::create(rnd_job, std::move(prepared), 4, error);
        JAGE_CHECK(st_job != nullptr && buffers() <= laid && (dev->memory_by_name().empty() || laid >= none + (norms ? 3u : 2u)));
        if (st_job != nullptr) {
            const std::size_t far_tiles = st_job->far_pending();
            JAGE_CHECK(far_tiles != 0 && st_job->counters().far_tiles == 0u && st_job->add_far(1, error) && st_job->far_pending() == far_tiles - 1);
            JAGE_CHECK(st_job->add_far(far_tiles, error) && st_job->far_pending() == 0 && st_job->counters().far_tiles == far_tiles);
        }
        if (st != nullptr && st_job != nullptr) {
            const auto draw = [&](rn::Renderer& on, tr::StreamedTerrain& ground, std::vector<std::uint8_t>& px) {
                tr::RenderTile tile;
                JAGE_CHECK(tiles.bake(0, 0, tile, error) && ground.near_terrain().add(std::move(tile), error));
                tr::detail::Stage stage;
                tr::detail::stage_view(stage, tr::detail::kClearColor, 60.0f, 5000.0f);
                tr::detail::aim(stage, {256, 700, 256}, {280, 0, 300});
                rn::RenderSettings rs = tr::detail::check_settings(160, 90);
                for (int f = 0; f < 2; ++f) JAGE_CHECK(on.render_to_image(stage.world, rs, px, error));
            };
            std::vector<std::uint8_t> here, beside;
            draw(rnd, *st, here);
            draw(rnd_job, *st_job, beside);
            const bool drawn = std::any_of(here.begin(), here.end(), [&](std::uint8_t v) { return v != here[0]; });
            JAGE_CHECK(drawn && here == beside);
        }
        // Verify load_streamed_terrain_layers refuses mismatches on every checked field and names it.
        tr::PrebakedTerrainLayers bad;
        std::string berr;
        JAGE_CHECK(!tr::load_streamed_terrain_layers(dres.json, cache, lsize == 0u ? 128u : 0u, norms, tr::LayerCompression::BC7, lhash, &shash, far_bytes, 64, bad, berr) && berr.find("layer_size") != std::string::npos);
        berr.clear();
        JAGE_CHECK(!tr::load_streamed_terrain_layers(dres.json, cache, lsize, !norms, tr::LayerCompression::BC7, lhash, &shash, far_bytes, 64, bad, berr) && berr.find("has_normals") != std::string::npos);
        berr.clear();
        JAGE_CHECK(!tr::load_streamed_terrain_layers(dres.json, cache, lsize, norms, tr::LayerCompression::BC1, lhash, &shash, far_bytes, 64, bad, berr) && berr.find("compression") != std::string::npos);
        berr.clear();
        jage::core::Sha256 wrong_hash = lhash; wrong_hash.bytes[0] ^= 0xFF;
        JAGE_CHECK(!tr::load_streamed_terrain_layers(dres.json, cache, lsize, norms, tr::LayerCompression::BC7, wrong_hash, &shash, far_bytes, 64, bad, berr) && berr.find("layers_hash") != std::string::npos);
        berr.clear();
        jage::core::Sha256 wrong_src = shash; wrong_src.bytes[0] ^= 0xFF;
        JAGE_CHECK(!tr::load_streamed_terrain_layers(dres.json, cache, lsize, norms, tr::LayerCompression::BC7, lhash, &wrong_src, far_bytes, 64, bad, berr) && berr.find("sources_hash") != std::string::npos);
        berr.clear();
        std::vector<std::uint8_t> bad_far = far_bytes; bad_far.back() ^= 1;
        JAGE_CHECK(!tr::load_streamed_terrain_layers(dres.json, cache, lsize, norms, tr::LayerCompression::BC7, lhash, &shash, bad_far, 64, bad, berr) && berr.find("far_hash") != std::string::npos);
        berr.clear();
        JAGE_CHECK(!tr::load_streamed_terrain_layers(dres.json, cache, lsize, norms, tr::LayerCompression::BC7, lhash, &shash, far_bytes, 128, bad, berr) && berr.find("colour_texels") != std::string::npos);
    }
    // Bug: a cancelled start of a world read and derived every layer to the end. Both end before the next file once they are told to.
    {
        const std::atomic<bool> stop{true};
        const jage::test::TempDir empty("terrain-stopped", false);
        as::DerivationCache none(empty.path());
        jage::core::Sha256 ignored;
        tr::TerrainMaterial table;
        tr::DerivedTerrainLayersResult made;
        std::string why;
        JAGE_CHECK(tr::load_layer_table(layers_json, table, why) && !tr::terrain_layers_sources_hash(layers_json, 4, ignored, why, &stop) && why == "stopped");
        why.clear();
        JAGE_CHECK(!tr::derive_streamed_terrain_layers(none, far_bytes, table, 64, "", ignored, ignored, made, why, &stop) && why == "stopped" && made.derived == 0 && none.misses() == 0);
    }
    // Changing a layer PNG behind an unchanged layers.json keeps layers_hash equal, changes sources_hash, and descriptor hashing reads zero PNGs.
    JAGE_CHECK(p::write_file(p::join(dir, "layers/a0.png"), make_png(64, 99, false)));
    jage::core::Sha256 modified_lhash, modified_shash;
    JAGE_CHECK(tr::terrain_layers_descriptor_hash(layers_json, 4, modified_lhash, error));
    JAGE_CHECK(tr::terrain_layers_sources_hash(layers_json, 4, modified_shash, error));
    JAGE_CHECK(modified_lhash == lhash && !(modified_shash == shash));
    JAGE_CHECK(p::remove_file(p::join(dir, "layers/a0.png")));
    jage::core::Sha256 no_png_lhash;
    JAGE_CHECK(tr::terrain_layers_descriptor_hash(layers_json, 4, no_png_lhash, error) && no_png_lhash == lhash);
    (void)p::remove_directory(dir);
}

JAGE_TEST(prebaked, layers_that_share_the_flat_normal_derive_it_once_with_one_worker_and_with_eight) {
    namespace p = jage::platform;
    std::vector<std::uint8_t> far_bytes = flat_far_file(129, 512.0);
    {
        jage::streaming::FarTerrainHead h;
        std::memcpy(&h, far_bytes.data(), sizeof h);
        h.layers = 4;
        std::memcpy(far_bytes.data(), &h, sizeof h);
    }
    const jage::core::Sha256 lhash = jage::core::sha256("layers"), shash = jage::core::sha256("sources");
    std::uint64_t derived_one = 0;
    for (const unsigned workers : {1u, 8u}) {
        const jage::test::TempDir dir("terrain-flat-normal-" + std::to_string(workers));
        jage::assets::DerivationCache cache(p::join(dir.path(), "cache"));
        tr::TerrainMaterial mat;
        mat.layers = tr::synthetic_layers(4, 64);
        for (tr::TerrainLayer& l : mat.layers) l.normal = jage::assets::Image{};
        mat.normal_maps = true;
        mat.compression = tr::LayerCompression::None;
        mat.workers = workers;
        tr::DerivedTerrainLayersResult cold, warm;
        std::string error;
        JAGE_CHECK(tr::derive_streamed_terrain_layers(cache, far_bytes, mat, 64, "desktop", lhash, shash, cold, error));
        // 4 albedo slices, one shared flat normal, the colour map
        JAGE_CHECK(cold.keys.size() == 6);
        JAGE_CHECK(cold.derived == cold.keys.size() && cold.cached == 0);
        JAGE_CHECK(tr::derive_streamed_terrain_layers(cache, far_bytes, mat, 64, "desktop", lhash, shash, warm, error));
        JAGE_CHECK(warm.derived == 0 && warm.cached == warm.keys.size() && warm.json == cold.json);
        if (workers == 1) derived_one = cold.derived;
        else JAGE_CHECK(cold.derived == derived_one);
    }
}

JAGE_TEST(prebaked, derive_streamed_terrain_layers_marks_cached_hits_used) {
    namespace p = jage::platform;
    std::vector<std::uint8_t> far_bytes = flat_far_file(129, 512.0);
    {
        jage::streaming::FarTerrainHead h;
        std::memcpy(&h, far_bytes.data(), sizeof h);
        h.layers = 2;
        std::memcpy(far_bytes.data(), &h, sizeof h);
    }
    const jage::core::Sha256 lhash = jage::core::sha256("touch-layers"), shash = jage::core::sha256("touch-sources");
    const jage::test::TempDir dir("terrain-layer-touch");
    const std::string cdir = p::join(dir.path(), "cache");
    jage::assets::DerivationCache cache(cdir, std::string_view{}, 0u);
    tr::TerrainMaterial mat;
    mat.layers = tr::synthetic_layers(2, 32);
    mat.normal_maps = false;
    mat.compression = tr::LayerCompression::None;
    mat.workers = 1;
    tr::DerivedTerrainLayersResult cold, warm;
    std::string error;
    JAGE_CHECK(tr::derive_streamed_terrain_layers(cache, far_bytes, mat, 32, "desktop", lhash, shash, cold, error));
    JAGE_CHECK(!cold.keys.empty());
    const std::uint64_t cold_bytes = cache.bytes();
    p::sleep_ns(25000000);
    const jage::core::Sha256 unused = jage::core::sha256("terrain-layer-unused");
    JAGE_CHECK(cache.write(unused, std::vector<std::uint8_t>(static_cast<std::size_t>(cold_bytes + 1024u), 0x77u)));
    p::FileInfo unused_info;
    JAGE_CHECK(p::stat(cache.path_of(unused), unused_info));
    p::sleep_ns(25000000);
    JAGE_CHECK(tr::derive_streamed_terrain_layers(cache, far_bytes, mat, 32, "desktop", lhash, shash, warm, error));
    JAGE_CHECK(warm.derived == 0 && warm.cached == warm.keys.size());
    for (const jage::core::Sha256& k : warm.keys) {
        p::FileInfo ki;
        JAGE_CHECK(p::stat(cache.path_of(k), ki) && ki.modified_ns > unused_info.modified_ns);
    }
    jage::assets::DerivationCache evictor(cdir, std::string_view{}, cold_bytes + 512u);
    JAGE_CHECK(evictor.evict() >= 1u && !evictor.has(unused));
    for (const jage::core::Sha256& k : warm.keys) JAGE_CHECK(evictor.has(k));
}

// A streamed world's mask maps derive as one slice per masked layer, the same with one worker and with eight, load back
// equal to the runtime encoding, and a profile that asks no masks refuses the descriptor
JAGE_TEST(prebaked, mask_maps_derive_deterministically_load_back_and_a_profile_without_masks_refuses_them) {
    namespace p = jage::platform;
    std::vector<std::uint8_t> far_bytes = flat_far_file(129, 512.0);
    {
        jage::streaming::FarTerrainHead h;
        std::memcpy(&h, far_bytes.data(), sizeof h);
        h.layers = 4;
        std::memcpy(far_bytes.data(), &h, sizeof h);
    }
    const jage::core::Sha256 lhash = jage::core::sha256("layers"), shash = jage::core::sha256("sources");
    std::string first_json;
    std::vector<std::vector<std::uint8_t>> first_blobs;
    for (const unsigned workers : {1u, 8u}) {
        const jage::test::TempDir dir("terrain-masks-" + std::to_string(workers));
        jage::assets::DerivationCache cache(p::join(dir.path(), "cache"));
        tr::TerrainMaterial mat;
        mat.layers = tr::synthetic_layers(4, 64);
        tr::synthetic_masks(mat.layers, 64);
        mat.layers[3].mask = jage::assets::Image{};
        mat.layers[3].has_mask_mean = false;
        mat.height_blend = 0.3f;
        mat.workers = workers;
        tr::DerivedTerrainLayersResult res;
        std::string error;
        JAGE_CHECK(tr::derive_streamed_terrain_layers(cache, far_bytes, mat, 64, "desktop", lhash, shash, res, error));
        std::size_t mask_entries = 0;
        for (std::size_t at = res.json.find("\"mask_key\""); at != std::string::npos; at = res.json.find("\"mask_key\"", at + 1)) ++mask_entries;
        JAGE_CHECK(mask_entries == 3u);
        if (workers == 1) first_json = res.json;
        else JAGE_CHECK(res.json == first_json);
        tr::PrebakedTerrainLayers pre;
        JAGE_CHECK(tr::load_streamed_terrain_layers(res.json, cache, 0, true, tr::LayerCompression::BC7, lhash, &shash, far_bytes, 64, pre, error, true, true, false, true));
        JAGE_CHECK(pre.valid && pre.mask.size() == 3u && pre.height_blend == 0.3f && pre.layers.size() == 4u && pre.layers[0].has_mask && !pre.layers[3].has_mask);
        // the two caches' mask blobs, level by level
        std::vector<std::vector<std::uint8_t>> blobs;
        for (const jage::assets::TextureBlob& b : pre.mask) for (const jage::assets::TextureMip& mip : b.mips) blobs.push_back(mip.bytes);
        if (workers == 1) first_blobs = blobs;
        else JAGE_CHECK(!blobs.empty() && blobs == first_blobs);
        tr::detail::LayerArrays runtime;
        JAGE_CHECK(tr::detail::build_layer_arrays(mat, 0, true, runtime, error));
        JAGE_CHECK(runtime.mask.size() == 3u);
        for (std::size_t k = 0; k < runtime.mask.size() && k < pre.mask.size(); ++k) {
            JAGE_CHECK(runtime.mask[k].format == r::Format::BC7Unorm && runtime.mask[k].mips.size() == pre.mask[k].mips.size());
            for (std::size_t m = 0; m < runtime.mask[k].mips.size() && m < pre.mask[k].mips.size(); ++m) JAGE_CHECK(runtime.mask[k].mips[m].bytes == pre.mask[k].mips[m].bytes);
        }
        tr::PrebakedTerrainLayers refused;
        std::string why;
        JAGE_CHECK(!tr::load_streamed_terrain_layers(res.json, cache, 0, true, tr::LayerCompression::BC7, lhash, &shash, far_bytes, 64, refused, why, true, true, false, false));
        JAGE_CHECK(why.find("masks mismatch") != std::string::npos);
    }
}

// A shadowed lamp over standing terrain: its tiles draw in the first frame and in none of the four after it, although the terrain's shadow
// nodes come from a new frame buffer every frame (the local shadow cache compares procedural draws by what they draw).
JAGE_TEST(leaks, a_shadowed_lamp_over_standing_terrain_draws_its_tiles_once) {
    auto dev = jage::test::create_native_device("terrain-local-shadows");
    if (!dev) return;
    std::string error;
    rn::Renderer rnd(*dev);
    JAGE_CHECK(rnd.init(error));
    tr::WorldTiles tiles;
    JAGE_CHECK(tiles.open_synthetic(2, 2, 512, 513, 1, error));
    auto t = tr::TerrainRenderer::create(rnd, tiles.terrain(), tiles.grid(), 4, tr::TerrainMaterial{}, error);
    JAGE_CHECK(t != nullptr);
    if (t == nullptr) return;
    for (std::uint32_t k = 0; k < 4; ++k) { tr::RenderTile tile; JAGE_CHECK(tiles.bake(k % 2, k / 2, tile, error) && t->add(std::move(tile), error)); }
    tr::RenderTile probe;
    JAGE_CHECK(tiles.bake(1, 1, probe, error));
    const float ground = static_cast<float>(tiles.terrain().base + static_cast<double>(probe.code(0, 0)) * tiles.terrain().quantum);
    tr::detail::Stage stage;
    tr::detail::stage_view(stage, tr::detail::kClearColor, 50.0f, 5000.0f);
    tr::detail::aim(stage, {512, ground + 40, 470}, {512, ground, 512});
    rn::RenderSettings s = tr::detail::check_settings(160, 90);
    s.shadows = true;
    const jage::ecs::Entity lamp = stage.world.create<jage::scene::Transform, rn::Light>();
    stage.world.get<jage::scene::Transform>(lamp)->position = {512, ground + 6, 512};
    rn::Light* l = stage.world.get<rn::Light>(lamp);
    l->kind = rn::LightKind::Point; l->range = 40; rn::set_reference_intensity(*l, 40); l->shadows = true;
    stage.world.advance_tick();
    std::vector<std::uint8_t> px;
    JAGE_CHECK(rnd.render_to_image(stage.world, s, px, error));
    const std::uint32_t first = rnd.stats().local_shadow_views_rendered;
    std::uint32_t later = 0;
    for (int f = 0; f < 4; ++f) { JAGE_CHECK(rnd.render_to_image(stage.world, s, px, error)); later += rnd.stats().local_shadow_views_rendered; }
    std::printf("    the lamp over terrain: %u views drawn in the first frame, %u in frames 2 to 5\n", first, later);
    JAGE_CHECK(first == 6 && later == 0);
}

// The kept depths of a level that scrolls, each texel against its last frame and against the level drawn whole where it is now.
struct ScrolledTexels { std::uint32_t steps = 0; std::size_t all = 0, moved = 0, entered = 0, jumped = 0; };
void compare_scrolled(const rn::ShadowView& v, const std::vector<float>& before, const std::vector<float>& now, const std::vector<float>& whole, std::uint32_t side, ScrolledTexels& o) {
    const float row = std::sqrt(v.view_projection.at(2, 0) * v.view_projection.at(2, 0) + v.view_projection.at(2, 1) * v.view_projection.at(2, 1) + v.view_projection.at(2, 2) * v.view_projection.at(2, 2));
    const auto n = static_cast<std::int64_t>(v.size);
    const auto of = [&](std::int64_t x, std::int64_t y) { return static_cast<std::size_t>((v.y + y) * side + v.x + x); };
    ++o.steps;
    for (std::int64_t y = 0; y < n; ++y)
        for (std::int64_t x = 0; x < n; ++x) {
            const std::int64_t ox = x + v.scroll_x, oy = y + v.scroll_y;
            const bool kept = ox >= 0 && ox < n && oy >= 0 && oy < n;
            ++o.all;
            if (kept) o.moved += now[of(x, y)] != before[of(ox, oy)] ? 1u : 0u;
            else o.entered += now[of(x, y)] != whole[of(x, y)] ? 1u : 0u;
            // inside a triangle a vertex on the raster's next 1/256 texel moves the depth by far less than an eighth of a texel
            o.jumped += std::fabs(now[of(x, y)] - whole[of(x, y)]) / row > v.texel_world / 8 ? 1u : 0u;
        }
}

// A sun over terrain: each level selects its terrain from an eye that steps by a quarter of the level's radius, so what a level keeps stays right while
// it scrolls under a walking camera (manual 15, "Sun shadow cache"): bit for bit what it was drawn with, and what enters is what a whole draw holds there.
JAGE_TEST(leaks, a_sun_over_terrain_draws_a_level_only_when_it_snaps_under_a_walking_or_turning_camera) {
    auto dev = jage::test::create_native_device("terrain-sun-cache");
    if (!dev) return;
    std::string error;
    rn::Renderer rnd(*dev);
    JAGE_CHECK(rnd.init(error));
    tr::WorldTiles tiles;
    JAGE_CHECK(tiles.open_synthetic(2, 2, 512, 513, 1, error));
    auto t = tr::TerrainRenderer::create(rnd, tiles.terrain(), tiles.grid(), 4, tr::TerrainMaterial{}, error);
    JAGE_CHECK(t != nullptr);
    if (t == nullptr) return;
    for (std::uint32_t k = 0; k < 4; ++k) { tr::RenderTile tile; JAGE_CHECK(tiles.bake(k % 2, k / 2, tile, error) && t->add(std::move(tile), error)); }
    tr::RenderTile probe;
    JAGE_CHECK(tiles.bake(1, 1, probe, error));
    const float ground = static_cast<float>(tiles.terrain().base + static_cast<double>(probe.code(0, 0)) * tiles.terrain().quantum);
    tr::detail::Stage stage;
    tr::detail::stage_view(stage, tr::detail::kClearColor, 50.0f, 5000.0f);
    tr::detail::aim(stage, {512, ground + 30, 470}, {512, ground, 512});
    rn::RenderSettings s = tr::detail::check_settings(160, 90);
    s.shadows = true;
    s.contact_shadows = rn::ContactShadowsTier::Off;  // they keep a history over frames
    stage.world.advance_tick();
    std::vector<std::uint8_t> px, ref;
    JAGE_CHECK(rnd.render_to_image(stage.world, s, px, error) && rnd.render_to_image(stage.world, s, px, error));
    const auto sun_levels = [&]() { std::vector<const rn::ShadowView*> v; for (const rn::ShadowView& sv : rnd.shadow_views()) if (sv.kind == 0 && sv.layer != 2 && !sv.strip) v.push_back(&sv); return v; };
    std::vector<jage::schema::Vec3> centres;
    for (const rn::ShadowView* v : sun_levels()) centres.push_back(v->sphere_centre);
    JAGE_CHECK(!centres.empty() && rnd.stats().sun_shadow_views_rendered == 0 && rnd.stats().shadow_draws == 0);
    // the levels hold terrain: its shadow draws are collected for them every frame
    const std::uint32_t terrain_draws = t->stats().shadow_draws;
    jage::schema::Vec3 at{512, ground + 30, 470};
    std::vector<std::pair<std::int64_t, std::int64_t>> grid;
    for (const rn::ShadowView* v : sun_levels()) grid.emplace_back(v->grid_x, v->grid_y);
    std::uint32_t wrong = 0, drawn = 0, scrolled = 0, between = 0, frames = 0, terrain_across = 0, terrain_scrolled = 0;
    for (int f = 0; f < 32; ++f) {
        // walking 2 cm a frame for 16 frames, then turning 3 degrees a frame on the spot
        if (f < 16) at.x += 0.02f;
        const float yaw = f < 16 ? 0.0f : static_cast<float>(f - 15) * 0.0523599f;
        tr::detail::aim(stage, at, {at.x + 42 * std::sin(yaw), ground, at.z + 42 * std::cos(yaw)});
        stage.world.advance_tick();
        JAGE_CHECK(rnd.render_to_image(stage.world, s, px, error));
        ++frames;
        const std::vector<const rn::ShadowView*> v = sun_levels();
        // a level draws or scrolls only when it snaps and does one of them at every step across the light
        for (std::size_t k = 0; k < v.size() && k < centres.size(); ++k) {
            const bool snapped = v[k]->sphere_centre.x != centres[k].x || v[k]->sphere_centre.y != centres[k].y || v[k]->sphere_centre.z != centres[k].z;
            const bool across = v[k]->grid_x != grid[k].first || v[k]->grid_y != grid[k].second;
            wrong += across && !v[k]->render && !v[k]->scroll ? 1u : 0u;
            drawn += v[k]->render ? 1u : 0u;
            scrolled += v[k]->scroll ? 1u : 0u;
            terrain_across += across && v[k]->procedural ? 1u : 0u;
            terrain_scrolled += v[k]->procedural && v[k]->scroll ? 1u : 0u;
            between += !snapped && (v[k]->render || v[k]->scroll) ? 1u : 0u;
            centres[k] = v[k]->sphere_centre;
            grid[k] = {v[k]->grid_x, v[k]->grid_y};
        }
    }
    rn::RenderSettings uncached = s;
    uncached.sun_shadow_cache = false;
    JAGE_CHECK(rnd.render_to_image(stage.world, uncached, ref, error));
    std::size_t apart = 0;
    int furthest = 0;
    for (std::size_t k = 0; k < px.size() && k < ref.size(); ++k) { apart += px[k] != ref[k] ? 1u : 0u; furthest = std::max(furthest, std::abs(int{px[k]} - int{ref[k]})); }
    std::printf("    %u frames over terrain (%u terrain shadow draws a frame): %u levels drawn whole and %u scrolled, %u of them between snaps, %u steps across the light with neither; %u steps across the light of levels with terrain, %u of them scrolled; last frame %s the uncached one, %zu bytes apart by at most %d\n", frames,
                terrain_draws, drawn, scrolled, between, wrong, terrain_across, terrain_scrolled, px == ref ? "equals" : "differs from", apart, furthest);
    JAGE_CHECK(terrain_draws > 0 && scrolled > drawn && between == 0 && wrong == 0 && terrain_across > 0 && terrain_scrolled * 2 > terrain_across);
    // a texel whose edge fell on the raster's other side weighs at most 0.265 x 0.265 in the 7x7 filter
    JAGE_CHECK(s.shadow_filter == 3 && furthest <= 18);
    std::vector<float> before, now, whole;
    std::uint32_t side = 0;
    ScrolledTexels o;
    rnd.empty_sun_shadow_cache();
    JAGE_CHECK(rnd.render_to_image(stage.world, s, px, error) && px == ref && rnd.read_shadow_atlas(before, side));
    for (int f = 0; f < 12; ++f) {
        at.x += 0.3f;
        tr::detail::aim(stage, at, {at.x, ground, at.z + 42});
        stage.world.advance_tick();
        JAGE_CHECK(rnd.render_to_image(stage.world, s, px, error) && rnd.read_shadow_atlas(now, side));
        std::vector<rn::ShadowView> steps;
        for (const rn::ShadowView* v : sun_levels()) if (v->procedural && v->scroll) steps.push_back(*v);
        rnd.empty_sun_shadow_cache();
        JAGE_CHECK(rnd.render_to_image(stage.world, s, ref, error) && rnd.read_shadow_atlas(whole, side));
        for (const rn::ShadowView& v : steps) compare_scrolled(v, before, now, whole, side, o);
        std::swap(before, whole);
    }
    std::printf("    %u scrolls of levels with terrain, each against the frame before and the level drawn whole: of %zu texels %zu kept ones changed, %zu entered other than a whole draw holds them, %zu lie more than an eighth of a texel from a whole draw\n", o.steps, o.all, o.moved, o.entered, o.jumped);
    // only a texel whose centre lies within 1/256 texel of an edge can change sides
    JAGE_CHECK(o.steps > 6 && o.moved == 0 && o.entered == 0 && o.jumped * 256 < o.all);
}

// A crate at rest on terrain under a low sun and a still camera, destroyed: each level it reached redraws only its rect, the terrain's shadow draws
// drawn in it too, so the frame equals the uncached one; without them the rect lost the terrain's depths (manual 15, "Sun shadow cache").
JAGE_TEST(leaks, a_caster_at_rest_changed_over_terrain_redraws_its_rects_with_the_terrains_depths_in_them) {
    auto dev = jage::test::create_native_device("terrain-sun-rects");
    if (!dev) return;
    std::string error;
    rn::Renderer rnd(*dev);
    JAGE_CHECK(rnd.init(error));
    tr::WorldTiles tiles;
    JAGE_CHECK(tiles.open_synthetic(2, 2, 512, 513, 1, error));
    auto t = tr::TerrainRenderer::create(rnd, tiles.terrain(), tiles.grid(), 4, tr::TerrainMaterial{}, error);
    JAGE_CHECK(t != nullptr);
    if (t == nullptr) return;
    for (std::uint32_t k = 0; k < 4; ++k) { tr::RenderTile tile; JAGE_CHECK(tiles.bake(k % 2, k / 2, tile, error) && t->add(std::move(tile), error)); }
    tr::RenderTile probe;
    JAGE_CHECK(tiles.bake(1, 1, probe, error));
    const float ground = static_cast<float>(tiles.terrain().base + static_cast<double>(probe.code(0, 0)) * tiles.terrain().quantum);
    tr::detail::Stage stage;
    tr::detail::stage_view(stage, tr::detail::kClearColor, 50.0f, 5000.0f, {-0.8f, -0.3f, -0.5f});
    tr::detail::aim(stage, {512, ground + 30, 470}, {512, ground, 512});
    rn::RenderSettings s = tr::detail::check_settings(160, 90);
    s.shadows = true;
    rn::RenderSettings u = s;
    u.sun_shadow_cache = false;
    const std::uint32_t cube = rnd.meshes().add_primitive("terrain-test/sun-rect-crate", rn::make_cube(1));
    const std::uint64_t lit = rnd.create_material("terrain-test/sun-rect-lit", rn::RuntimeMaterial("Lit"));
    const jage::ecs::Entity crate = stage.world.create<jage::scene::Transform, rn::MeshRenderer>();
    stage.world.get<jage::scene::Transform>(crate)->position = {506, ground + 1, 500};
    stage.world.get<jage::scene::Transform>(crate)->scale = {2, 2, 2};
    rn::MeshRenderer* mr = stage.world.get<rn::MeshRenderer>(crate);
    mr->mesh.id = 776201; mr->material.id = lit;
    rnd.bind_mesh(mr->mesh.id, cube);
    stage.world.advance_tick();
    std::vector<std::uint8_t> px, ref;
    JAGE_CHECK(rnd.render_to_image(stage.world, s, px, error) && rnd.render_to_image(stage.world, s, px, error) && rnd.stats().sun_shadow_views_rendered == 0);
    stage.world.destroy(crate);
    stage.world.advance_tick();
    JAGE_CHECK(rnd.render_to_image(stage.world, s, px, error));
    std::uint32_t whole = 0, rects = 0, terrain_levels = 0;
    for (const rn::ShadowView& v : rnd.shadow_views()) {
        if (v.kind != 0 || v.layer == 2) continue;
        whole += !v.strip && v.render ? 1u : 0u;
        rects += v.rect && v.render ? 1u : 0u;
        terrain_levels += !v.strip && v.procedural ? 1u : 0u;
    }
    JAGE_CHECK(rnd.render_to_image(stage.world, u, ref, error));
    int apart = 0;
    for (std::size_t i = 0; i < px.size() && i < ref.size(); ++i) apart = std::max(apart, std::abs(static_cast<int>(px[i]) - static_cast<int>(ref[i])));
    std::printf("    the crate destroyed: %u levels with terrain, %u drawn whole, %u rects drawn; at most %d of 255 apart from the uncached frame\n", terrain_levels, whole, rects, apart);
    JAGE_CHECK(terrain_levels == 3 && whole == 0 && rects == 3 && px.size() == ref.size() && px == ref);
}

namespace {
// A lamp 6 m over a 2 x 2 tile terrain with a spare slot, the camera above it; `probe` adds a realtime reflection probe capturing every frame.
struct LampOverTerrain {
    std::unique_ptr<jage::rhi::Device> dev;
    std::unique_ptr<rn::Renderer> rnd;
    tr::WorldTiles tiles;
    std::unique_ptr<tr::TerrainRenderer> terrain;
    tr::detail::Stage stage;
    jage::ecs::Entity lamp;
    rn::RenderSettings s;
    std::string error;
    bool ok = false;
    explicit LampOverTerrain(bool probe) {
        dev = jage::test::create_native_device("terrain-local-shadows");
        if (!dev) return;
        rnd = std::make_unique<rn::Renderer>(*dev);
        if (!rnd->init(error) || !tiles.open_synthetic(2, 2, 512, 513, 1, error)) return;
        terrain = tr::TerrainRenderer::create(*rnd, tiles.terrain(), tiles.grid(), 5, tr::TerrainMaterial{}, error);
        if (terrain == nullptr) return;
        for (std::uint32_t k = 0; k < 4; ++k) { tr::RenderTile tile; if (!tiles.bake(k % 2, k / 2, tile, error) || !terrain->add(std::move(tile), error)) return; }
        tr::RenderTile sample;
        if (!tiles.bake(1, 1, sample, error)) return;
        const float ground = static_cast<float>(tiles.terrain().base + static_cast<double>(sample.code(0, 0)) * tiles.terrain().quantum);
        tr::detail::stage_view(stage, tr::detail::kClearColor, 50.0f, 5000.0f);
        tr::detail::aim(stage, {512, ground + 40, 470}, {512, ground, 512});
        s = tr::detail::check_settings(160, 90);
        s.shadows = true;
        lamp = stage.world.create<jage::scene::Transform, rn::Light>();
        stage.world.get<jage::scene::Transform>(lamp)->position = {512, ground + 6, 512};
        rn::Light* l = stage.world.get<rn::Light>(lamp);
        l->kind = rn::LightKind::Point; l->range = 40; rn::set_reference_intensity(*l, 40); l->shadows = true;
        if (probe) {
            const jage::ecs::Entity p = stage.world.create<jage::scene::Transform, rn::ReflectionProbe>();
            stage.world.get<jage::scene::Transform>(p)->position = {500, ground + 3, 500};
            rn::ReflectionProbe* rp = stage.world.get<rn::ReflectionProbe>(p);
            rp->type = rn::ReflectionProbeType::Realtime; rp->refresh_mode = rn::ReflectionProbeRefreshMode::EveryFrame;
            rp->time_slicing = rn::ReflectionProbeTimeSlicing::NoTimeSlicing; rp->resolution = 16;
        }
        stage.world.advance_tick();
        ok = true;
    }
};
}  // namespace

// A lamp over terrain whose shadows go off for a frame, with a probe capturing every frame: the capture draws the returning lamp's tiles
// first, at its own levels; the frame camera draws them again, so its frame equals the one drawn without the cache.
JAGE_TEST(leaks, a_returning_lamp_over_terrain_redraws_the_tiles_a_probe_capture_drew) {
    LampOverTerrain t(true);
    if (!t.dev) return;
    JAGE_CHECK(t.ok);
    if (!t.ok) return;
    std::vector<std::uint8_t> px, uncached;
    for (int f = 0; f < 3; ++f) JAGE_CHECK(t.rnd->render_to_image(t.stage.world, t.s, px, t.error));
    const std::uint32_t standing = t.rnd->stats().local_shadow_lights;
    t.stage.world.get<rn::Light>(t.lamp)->shadows = false;
    t.stage.world.advance_tick();
    JAGE_CHECK(t.rnd->render_to_image(t.stage.world, t.s, px, t.error));
    std::printf("    lamps with a tile: %u standing, %u with its shadows off\n", standing, t.rnd->stats().local_shadow_lights);
    t.stage.world.get<rn::Light>(t.lamp)->shadows = true;
    t.stage.world.advance_tick();
    JAGE_CHECK(t.rnd->render_to_image(t.stage.world, t.s, px, t.error));
    const std::uint32_t back = t.rnd->stats().local_shadow_views_rendered;
    rn::RenderSettings off = t.s;
    off.local_shadow_cache = false;
    JAGE_CHECK(t.rnd->render_to_image(t.stage.world, off, uncached, t.error));
    std::printf("    the frame the lamp returns: %u views drawn by the frame camera; image %s the uncached frame\n", back, px == uncached ? "equals" : "differs from");
    JAGE_CHECK(back == 6 && px == uncached);
}

// A probe 60 m over the ground holds it as far as it sees and where its mask lets it, and the walking camera's pictures, levels and
// shadow draws stay bit for bit those of a world whose probe is never captured.
JAGE_TEST(leaks, a_probe_capture_holds_the_ground_and_leaves_the_camera_its_own) {
    struct Walk { std::vector<std::vector<std::uint8_t>> pictures; std::vector<std::array<std::uint32_t, 5>> figures; };
    Walk walks[2];
    for (const bool captured : {false, true}) {
        LampOverTerrain t(false);
        if (!t.dev) return;
        JAGE_CHECK(t.ok);
        if (!t.ok) return;
        const jage::ecs::Entity p = t.stage.world.create<jage::scene::Transform, rn::ReflectionProbe>();
        const jage::schema::Vec3 lamp = t.stage.world.get<jage::scene::Transform>(t.lamp)->position;
        t.stage.world.get<jage::scene::Transform>(p)->position = {512, lamp.y + 54, 512};
        rn::ReflectionProbe& pr = *t.stage.world.get<rn::ReflectionProbe>(p);
        pr.type = rn::ReflectionProbeType::Realtime; pr.refresh_mode = rn::ReflectionProbeRefreshMode::ViaScripting;
        pr.time_slicing = rn::ReflectionProbeTimeSlicing::NoTimeSlicing; pr.resolution = 64;
        pr.clear_flags = rn::ReflectionProbeClearFlags::SolidColor; pr.background = {0, 0, 1, 1};
        pr.box_size = {1, 1, 1}; pr.blend_distance = 0;  // no ground stands in its box
        t.stage.world.advance_tick();
        const auto frame = [&](std::vector<std::uint8_t>& px) { JAGE_CHECK(t.rnd->render_to_image(t.stage.world, t.s, px, t.error)); };
        for (int f = 0; f < 8; ++f) {
            t.stage.world.get<jage::scene::Transform>(t.stage.camera)->position.x += 3;
            t.stage.world.advance_tick();
            if (captured && (f == 3 || f == 5)) (void)t.rnd->render_reflection_probe(p.id());
            frame(walks[captured].pictures.emplace_back());
            const tr::TerrainStats& st = t.terrain->stats();
            walks[captured].figures.push_back({st.camera_nodes, st.selected, st.shadow_nodes, st.shadow_draws, t.rnd->stats().local_shadow_views_rendered});
            JAGE_CHECK(t.rnd->stats().probe_faces == (captured && (f == 3 || f == 5) ? 6u : 0u));
        }
        if (!captured) continue;
        std::printf("    six faces draw %u nodes and %u for their shadows in %.3f ms of selection, the camera %u and %u\n", t.terrain->stats().probe_nodes, t.terrain->stats().probe_shadow_nodes,
                    static_cast<double>(t.terrain->stats().probe_ns) * 1e-6, t.terrain->stats().camera_nodes, t.terrain->stats().shadow_nodes);
        const auto below = [&] {
            std::vector<std::uint8_t> px;
            (void)t.rnd->render_reflection_probe(p.id());
            frame(px);
            rn::ReflectionProbeReadback r;
            JAGE_CHECK(t.rnd->read_reflection_probe(p.id(), r) && r.has_content);
            const std::array<float, 3> down = rn::test::chain_texel(r, 0.05f, -1, 0.05f), up = rn::test::chain_texel(r, 0.05f, 1, 0.05f);
            std::printf("    mask %x, %.0f m far: %.3f %.3f %.3f below the probe, %.3f %.3f %.3f above it\n", pr.culling_mask, static_cast<double>(pr.far_clip), static_cast<double>(down[0]), static_cast<double>(down[1]),
                        static_cast<double>(down[2]), static_cast<double>(up[0]), static_cast<double>(up[1]), static_cast<double>(up[2]));
            JAGE_CHECK(up[2] > 0.9f && up[1] < 0.01f);
            return down;
        };
        const std::array<float, 3> ground = below();
        JAGE_CHECK(ground[1] > 0.02f && ground[2] < 0.8f);
        pr.culling_mask = ~t.terrain->rendering_layers();
        JAGE_CHECK(below()[2] > 0.9f);
        pr.culling_mask = 0xFFFFFFFFu;
        pr.far_clip = 30;
        JAGE_CHECK(below()[2] > 0.9f);
    }
    std::size_t apart = 0;
    for (std::size_t f = 0; f < walks[0].pictures.size(); ++f) apart += walks[0].pictures[f] != walks[1].pictures[f] || walks[0].figures[f] != walks[1].figures[f] ? 1u : 0u;
    std::printf("    %zu of %zu frames differ from the walk without a capture\n", apart, walks[0].pictures.size());
    JAGE_CHECK(apart == 0);
}

JAGE_TEST(leaks, a_geodetic_probe_sees_its_ground_arrive_in_the_authored_grid) {
    auto dev = jage::test::create_native_device("terrain-probe-grid");
    if (!dev) return;
    namespace geo = jage::core::geo;
    const auto authored = geo::enu_frame({54, 10, 0});
    constexpr float far = 16384;
    for (const bool moved : {false, true}) {
        rn::Renderer rnd(*dev);
        std::string error;
        JAGE_CHECK(rnd.init(error));
        tr::WorldTiles tiles;
        JAGE_CHECK(tiles.open_synthetic(1, 1, 512, 513, 1, error));
        tr::RenderTile tile;
        JAGE_CHECK(tiles.bake(0, 0, tile, error));
        const float ground = static_cast<float>(tiles.terrain().base + static_cast<double>(tile.code(256, 256)) * tiles.terrain().quantum);
        tr::detail::Stage stage;
        tr::detail::stage_view(stage, tr::detail::kClearColor, 50.0f, 4000.0f);
        auto& world = stage.world;
        const auto origin = world.create<jage::scene::SceneOrigin>();
        auto& at = *world.get<jage::scene::SceneOrigin>(origin);
        at.space = jage::scene::WorldSpace::Geodetic;
        at.frame_ecef = at.ecef = authored.origin;
        const auto probe = world.create<jage::scene::Transform, rn::ReflectionProbe>();
        const jage::schema::Vec3 place{far + 256, ground + 60, 256};
        world.get<jage::scene::Transform>(probe)->position = place;
        auto& pr = *world.get<rn::ReflectionProbe>(probe);
        pr.type = rn::ReflectionProbeType::Realtime;
        pr.refresh_mode = rn::ReflectionProbeRefreshMode::OnAwake;
        pr.time_slicing = rn::ReflectionProbeTimeSlicing::NoTimeSlicing;
        pr.resolution = 16; pr.far_clip = 128;
        pr.clear_flags = rn::ReflectionProbeClearFlags::SolidColor; pr.background = {0, 0, 1, 1};
        tr::detail::aim(stage, place, {place.x, ground, 270});
        auto settings = tr::detail::check_settings(64, 36);
        settings.reflection_probes_follow = true;
        std::vector<std::uint8_t> image;
        const auto frames = [&](int count) {
            std::uint32_t faces = 0;
            for (int i = 0; i < count; ++i) {
                world.advance_tick();
                JAGE_CHECK(rnd.render_to_image(world, settings, image, error));
                faces += rnd.stats().probe_faces;
            }
            return faces;
        };
        const auto below = [&] {
            rn::ReflectionProbeReadback r;
            const bool ready = rnd.read_reflection_probe(probe.id(), r) && r.has_content;
            JAGE_CHECK(ready);
            if (!ready) return std::array<float, 3>{};
            return rn::test::chain_texel(r, 0.05f, -1, 0.05f);
        };
        JAGE_CHECK(frames(1) == 6 && rnd.render_origin().x == far && below()[2] > 0.9f);
        if (moved) {
            auto& now = *world.get<jage::scene::SceneOrigin>(origin);
            const auto fixed = jage::scene::to_world(now, place);
            now.ecef = geo::from_local(authored, {static_cast<double>(far), 0, 0});
            ++now.moves;
            const auto local = jage::scene::to_local(now, fixed);
            world.get<jage::scene::Transform>(probe)->position = local;
            tr::detail::aim(stage, local, {local.x, ground, 270});
        }
        const auto on_move = frames(1);
        const rn::local_shadows::Box here{{far, -1000, 0}, {far + 512, 1000, 512}}, away{{0, -1000, 0}, {512, 1000, 512}};
        rnd.set_scene_arrivals({&away, 1}, {});
        const auto outside = frames(2);
        auto grid = tiles.grid();
        grid.origin_x = moved ? 0.0 : static_cast<double>(far);
        auto terrain = tr::TerrainRenderer::create(rnd, tiles.terrain(), grid, 1, tr::TerrainMaterial{}, error);
        JAGE_CHECK(terrain && terrain->add(std::move(tile), error));
        rnd.set_scene_arrivals({&here, 1}, {here});
        const auto arriving = frames(1);
        rnd.set_scene_arrivals({}, {});
        const auto quiet = frames(1);
        const auto refreshed = frames(1);
        const auto down = below();
        const auto settled = frames(2);
        std::printf("    geodetic moved %d, faces on move %u, outside %u, arriving %u, quiet %u, refreshed %u, settled %u, below %.3f %.3f %.3f\n",
                    static_cast<int>(moved), on_move, outside, arriving, quiet, refreshed, settled, double(down[0]), double(down[1]), double(down[2]));
        JAGE_CHECK(on_move == 0 && outside == 0 && arriving == 0 && quiet == 0 && refreshed == 6 && settled == 0);
        JAGE_CHECK(down[1] > 0.02f && down[2] < 0.8f);
    }
}

// A standing lamp over terrain, then the tile under it replaced by a re-baked one: the lamp draws in that frame.
JAGE_TEST(leaks, a_terrain_tile_replaced_under_a_standing_lamp_redraws_it) {
    LampOverTerrain t(false);
    if (!t.dev) return;
    JAGE_CHECK(t.ok);
    if (!t.ok) return;
    std::vector<std::uint8_t> px;
    for (int f = 0; f < 3; ++f) JAGE_CHECK(t.rnd->render_to_image(t.stage.world, t.s, px, t.error));
    const std::uint32_t standing = t.rnd->stats().local_shadow_views_rendered;
    tr::RenderTile tile;
    JAGE_CHECK(t.tiles.bake(1, 1, tile, t.error));
    for (std::uint16_t& c : tile.codes) c = static_cast<std::uint16_t>(c + 40);  // the interior lifted by 40 height codes
    JAGE_CHECK(t.terrain->add(std::move(tile), t.error));
    JAGE_CHECK(t.rnd->render_to_image(t.stage.world, t.s, px, t.error));
    const std::uint32_t replaced = t.rnd->stats().local_shadow_views_rendered;
    std::printf("    standing: %u views; the frame the tile under the lamp was replaced: %u views\n", standing, replaced);
    JAGE_CHECK(standing == 0 && replaced == 6);
}

// A box walking under a lamp over terrain: the walk draws only the lamp's moving layer, its static tiles hold the terrain and draw again
// in the frame a tile under the lamp is replaced, and in no other.
JAGE_TEST(leaks, a_terrain_edit_under_a_lamp_with_a_walking_box_redraws_its_static_tiles_once) {
    LampOverTerrain t(false);
    if (!t.dev) return;
    JAGE_CHECK(t.ok);
    if (!t.ok) return;
    const std::uint32_t cube = t.rnd->meshes().add_primitive("terrain-test/walker", rn::make_cube(1));
    const std::uint64_t lit = t.rnd->create_material("terrain-test/walker-lit", rn::RuntimeMaterial("Lit"));
    const jage::ecs::Entity box = t.stage.world.create<jage::scene::Transform, rn::MeshRenderer>();
    const jage::schema::Vec3 at = t.stage.world.get<jage::scene::Transform>(t.lamp)->position;
    t.stage.world.get<jage::scene::Transform>(box)->position = {at.x + 3, at.y - 5, at.z};
    rn::MeshRenderer* mr = t.stage.world.get<rn::MeshRenderer>(box);
    mr->mesh.id = 776101; mr->material.id = lit;
    t.rnd->bind_mesh(mr->mesh.id, cube);
    t.stage.world.advance_tick();
    std::vector<std::uint8_t> px;
    for (int f = 0; f < 3; ++f) JAGE_CHECK(t.rnd->render_to_image(t.stage.world, t.s, px, t.error));
    std::uint32_t walking = 0, edited = 0, after = 0;
    for (int f = 0; f < 8; ++f) {
        t.stage.world.get<jage::scene::Transform>(box)->position.x += 0.1f;
        t.stage.world.advance_tick();
        if (f == 5) {
            tr::RenderTile tile;
            JAGE_CHECK(t.tiles.bake(1, 1, tile, t.error));
            for (std::uint16_t& c : tile.codes) c = static_cast<std::uint16_t>(c + 40);
            JAGE_CHECK(t.terrain->add(std::move(tile), t.error));
        }
        JAGE_CHECK(t.rnd->render_to_image(t.stage.world, t.s, px, t.error));
        const std::uint32_t n = t.rnd->stats().local_shadow_views_rendered;
        if (f == 5) edited = n;
        else if (f > 5) after += n;
        else if (f > 0) walking += n;
    }
    std::printf("    static views drawn: %u in 4 walking frames, %u the frame the tile was replaced, %u in the 2 after\n", walking, edited, after);
    JAGE_CHECK(walking == 0 && edited == 6 && after == 0);
}

namespace {

// Encodes an 8-bit 3-channel RGB PNG (colour type 2, no alpha channel) deterministically using jage::assets zlib + crc32.
std::vector<std::uint8_t> encode_rgb24_png(std::uint32_t w, std::uint32_t h, const std::vector<std::uint8_t>& rgb) {
    std::vector<std::uint8_t> out = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    const auto put_u32 = [](std::vector<std::uint8_t>& dst, std::uint32_t v) {
        dst.push_back(static_cast<std::uint8_t>((v >> 24u) & 0xFFu));
        dst.push_back(static_cast<std::uint8_t>((v >> 16u) & 0xFFu));
        dst.push_back(static_cast<std::uint8_t>((v >> 8u) & 0xFFu));
        dst.push_back(static_cast<std::uint8_t>(v & 0xFFu));
    };
    const auto chunk = [&](const char tag[4], std::span<const std::uint8_t> data) {
        put_u32(out, static_cast<std::uint32_t>(data.size()));
        const std::size_t start = out.size();
        out.insert(out.end(), tag, tag + 4);
        out.insert(out.end(), data.begin(), data.end());
        const std::uint32_t crc = jage::assets::crc32(std::span<const std::uint8_t>(out.data() + start, out.size() - start));
        put_u32(out, crc);
    };
    std::vector<std::uint8_t> ihdr;
    put_u32(ihdr, w);
    put_u32(ihdr, h);
    ihdr.insert(ihdr.end(), {8, 2, 0, 0, 0});
    chunk("IHDR", ihdr);
    std::vector<std::uint8_t> raw;
    raw.reserve(static_cast<std::size_t>(h) * (1u + static_cast<std::size_t>(w) * 3u));
    for (std::uint32_t y = 0; y < h; ++y) {
        raw.push_back(0);
        const std::size_t row = static_cast<std::size_t>(y) * w * 3u;
        raw.insert(raw.end(), rgb.begin() + static_cast<std::ptrdiff_t>(row), rgb.begin() + static_cast<std::ptrdiff_t>(row + static_cast<std::size_t>(w) * 3u));
    }
    const std::vector<std::uint8_t> idat = jage::assets::zlib_deflate(raw);
    chunk("IDAT", idat);
    chunk("IEND", {});
    return out;
}

float flat_zero_height(std::int64_t, std::int64_t, const void*) { return 0.0f; }
std::uint8_t constant_layer0_quad(std::int64_t, std::int64_t, const void*) { return 0; }

// Renders a flat 1x1 terrain from straight above and returns the mean linear RGB of the central pixel box.
bool sample_flat_terrain_radiance(jage::rhi::Device& dev, const tr::TerrainMaterial& mat, bool use_layers, float colour_distance,
                                  std::array<float, 3>& center_rgb, std::array<float, 3>* south_rgb, std::array<float, 3>* north_rgb, std::string& error) {
    rn::Renderer rnd(dev);
    if (!rnd.init(error)) return false;
    jage::scene::WorldTerrain wt;
    wt.set = true; wt.samples = 129; wt.base = -10.0; wt.quantum = 1.0 / 1024.0;
    wt.layers = {"layer0"};
    jage::scene::WorldGrid wg;
    wg.cell = 512.0; wg.count_x = 1; wg.count_z = 1;
    tr::WorldTiles tiles;
    if (!tiles.open_function(wt, wg, &flat_zero_height, nullptr, error)) return false;
    tiles.set_quads(&constant_layer0_quad, nullptr);
    auto t = tr::TerrainRenderer::create(rnd, tiles.terrain(), tiles.grid(), 1, mat, error);
    if (t == nullptr) return false;
    tr::RenderTile tile;
    if (!tiles.bake(0, 0, tile, error) || !t->add(std::move(tile), error)) return false;
    tr::detail::Stage stage;
    tr::detail::stage_view(stage, tr::detail::kClearColor, 50.0f, 5000.0f, {0.0f, -1.0f, 0.0f});
    rn::set_reference_intensity(*stage.world.get<rn::Light>(stage.sun), 0.5f);
    // Camera straight above looking down with +z as screen up so screen top is +z (north) and screen bottom is -z (south, row 0).
    tr::detail::aim(stage, {256.0f, 200.0f, 256.0f}, {256.0f, 0.0f, 256.0f}, {0.0f, 0.0f, 1.0f});
    rn::RenderSettings s = tr::detail::check_settings(64, 64);
    s.shadows = false;
    s.terrain_layers = use_layers;
    s.terrain_normal_maps = false;
    s.terrain_colour_distance = colour_distance;
    stage.world.advance_tick();
    std::vector<std::uint8_t> px;
    for (int f = 0; f < 2; ++f) if (!rnd.render_to_image(stage.world, s, px, error)) return false;
    const auto avg_box = [&](std::uint32_t x0, std::uint32_t y0, std::uint32_t x1, std::uint32_t y1) {
        double acc[3] = {0.0, 0.0, 0.0};
        std::uint32_t count = 0;
        for (std::uint32_t y = y0; y < y1; ++y)
            for (std::uint32_t x = x0; x < x1; ++x) {
                const std::size_t idx = (static_cast<std::size_t>(y) * 64u + x) * 4u;
                for (std::size_t c = 0; c < 3; ++c) acc[c] += static_cast<double>(jage::assets::srgb_to_linear(static_cast<float>(px[idx + c]) / 255.0f));
                ++count;
            }
        return std::array<float, 3>{static_cast<float>(acc[0] / count), static_cast<float>(acc[1] / count), static_cast<float>(acc[2] / count)};
    };
    center_rgb = avg_box(24, 24, 40, 40);
    if (north_rgb != nullptr) *north_rgb = avg_box(24, 6, 40, 18);
    if (south_rgb != nullptr) *south_rgb = avg_box(24, 46, 40, 58);
    return true;
}

float flat_zero(std::int64_t, std::int64_t, const void*) { return 0.0f; }

jage::assets::Image solid_rgba(std::uint32_t side, std::uint8_t r, std::uint8_t g, std::uint8_t b, std::uint8_t a) {
    jage::assets::Image img;
    img.width = img.height = side;
    img.format = jage::assets::PixelFormat::RGBA8;
    img.pixels.resize(static_cast<std::size_t>(side) * side * 4u);
    for (std::size_t i = 0; i < img.pixels.size(); i += 4u) {
        img.pixels[i + 0] = r; img.pixels[i + 1] = g; img.pixels[i + 2] = b; img.pixels[i + 3] = a;
    }
    return img;
}

std::string write_terrain_hook_pair(const std::string& dir, const std::string& stem, const jage::shadergraph::Graph& g) {
    namespace p = jage::platform;
    namespace j = jage::core::json;
    const std::string gfile = stem + ".shadergraph.json", mfile = stem + ".material.json";
    JAGE_CHECK(p::write_text(p::join(dir, gfile), g.write()));
    j::Object m;
    m.emplace_back("shader", j::Value("ShaderGraph"));
    m.emplace_back("graph", j::Value(gfile));
    m.emplace_back("properties", j::Value(j::Object{}));
    JAGE_CHECK(p::write_text(p::join(dir, mfile), j::write(j::Value(std::move(m)))));
    return mfile;
}

jage::shadergraph::Graph make_terrain_cf_graph(const std::string& name, const std::string& body, std::initializer_list<std::tuple<int, const char*, const char*, int>> ts_inputs, bool with_pos_ws = false) {
    namespace sg = jage::shadergraph;
    namespace j = jage::core::json;
    sg::Graph g = sg::new_graph(name, sg::TargetMaterial::Unlit);
    std::string ts_id, pos_id, cf_id, base_id, err;
    JAGE_CHECK(sg::add_node(g, "TerrainSurface", 0, 0, j::Value(j::Object{}), ts_id, err));
    if (with_pos_ws) {
        j::Object ps; ps.emplace_back("space", j::Value("world"));
        JAGE_CHECK(sg::add_node(g, "Position", 0, 0, j::Value(std::move(ps)), pos_id, err));
    }
    auto slot = [](int id, const char* sname, const char* type) {
        j::Value v = j::Value(j::Object{});
        v.set("id", j::Value(id)); v.set("name", j::Value(sname)); v.set("type", j::Value(type));
        return v;
    };
    j::Array ins, outs;
    int next_id = 0;
    for (const auto& [in_id, sname, type, ts_port] : ts_inputs) {
        (void)ts_port;
        ins.push_back(slot(in_id, sname, type));
        next_id = std::max(next_id, in_id + 1);
    }
    const int pos_slot = next_id;
    if (with_pos_ws) { ins.push_back(slot(pos_slot, "PosWS", "vector3")); ++next_id; }
    const int out_slot = next_id;
    outs.push_back(slot(out_slot, "Out", "vector3"));
    j::Value s = j::Value(j::Object{});
    s.set("function", j::Value("EvalTerrain"));
    s.set("source_type", j::Value("string"));
    s.set("body", j::Value(body));
    s.set("inputs", j::Value(std::move(ins)));
    s.set("outputs", j::Value(std::move(outs)));
    JAGE_CHECK(sg::add_node(g, "CustomFunction", 0, 0, s, cf_id, err));
    for (const auto& [in_id, sname, type, ts_port] : ts_inputs) {
        (void)sname; (void)type;
        JAGE_CHECK(sg::connect(g, ts_id, ts_port, cf_id, in_id, err));
    }
    if (with_pos_ws) JAGE_CHECK(sg::connect(g, pos_id, 0, cf_id, pos_slot, err));
    for (const std::string& b : g.fragment_blocks) if (g.find_node(b)->setting("descriptor") == "SurfaceDescription.BaseColor") base_id = b;
    JAGE_CHECK(sg::connect(g, cf_id, out_slot, base_id, 0, err));
    return g;
}

std::array<std::uint8_t, 4> pixel_at(const std::vector<std::uint8_t>& px, std::uint32_t w, std::uint32_t x, std::uint32_t y) {
    const std::size_t o = (static_cast<std::size_t>(y) * w + x) * 4u;
    return {px[o], px[o + 1], px[o + 2], px[o + 3]};
}

}  // namespace

// A layer table's "stochastic" object and each layer's "stochastic" switch (manual 42, "Material"): read, clamped, wrong values refused.
JAGE_TEST(prebaked, the_layer_tables_stochastic_object_and_layer_switch_are_read_and_wrong_values_refused) {
    namespace p = jage::platform;
    const jage::test::TempDir dir_tmp("terrain-stochastic-table", false);
    const std::string& dir = dir_tmp.path();
    JAGE_CHECK(p::create_directories(dir));
    std::string error;
    jage::assets::Image texel;
    texel.width = texel.height = 4; texel.format = jage::assets::PixelFormat::RGBA8;
    texel.pixels.assign(64, 128);
    JAGE_CHECK(p::write_file(p::join(dir, "a.png"), jage::assets::encode_png(texel)) && p::write_file(p::join(dir, "b.png"), jage::assets::encode_png(texel)));
    const std::string good = p::join(dir, "layers.json");
    JAGE_CHECK(p::write_text(good, "{\"stochastic\":{\"enabled\":true,\"rotation\":\"quarter\",\"band\":0.3,\"jitter\":0.95,\"scale\":2},\"layers\":["
                                   "{\"index\":0,\"albedo\":\"a.png\"},{\"index\":1,\"albedo\":\"b.png\",\"stochastic\":false}]}"));
    tr::TerrainLayerTableOptions opts;
    JAGE_CHECK(tr::read_layer_table_options(good, opts, error));
    const rn::StochasticSettings& st = opts.stochastic;
    std::printf("    enabled %d, rotation %d, band %.3f, jitter %.3f, scale %.3f\n", st.enabled ? 1 : 0, static_cast<int>(st.rotation), static_cast<double>(st.band), static_cast<double>(st.jitter), static_cast<double>(st.scale));
    JAGE_CHECK(st.enabled && st.rotation == rn::StochasticRotation::Quarter && st.band == 0.3f && st.scale == 2.0f);
    // jitter above 0.85 lets the fourth nearest feature point leave the 3 x 3 cells the shader searches
    JAGE_CHECK(st.jitter == 0.85f);
    std::vector<tr::TerrainLayer> layers;
    JAGE_CHECK(tr::load_layer_table(good, layers, error, true));
    JAGE_CHECK(layers.size() == 2 && layers[0].stochastic && !layers[1].stochastic);
    const std::pair<const char*, const char*> bad[] = {
        {"{\"stochastic\":true,\"layers\":[]}", "must be an object"},
        {"{\"stochastic\":{\"band\":\"wide\"},\"layers\":[]}", "band"},
        {"{\"stochastic\":{\"rotation\":\"half\"},\"layers\":[]}", "rotation"},
        {"{\"stochastic\":{\"cells\":4},\"layers\":[]}", "cells"},
    };
    for (const auto& [text, word] : bad) {
        const std::string file = p::join(dir, "bad.json");
        JAGE_CHECK(p::write_text(file, text));
        tr::TerrainLayerTableOptions o;
        std::string e;
        const bool read = tr::read_layer_table_options(file, o, e);
        if (read || e.find(word) == std::string::npos) std::printf("    %s: %s\n", text, e.c_str());
        JAGE_CHECK(!read && e.find(word) != std::string::npos);
    }
    const std::string bad_layer = p::join(dir, "bad-layer.json");
    JAGE_CHECK(p::write_text(bad_layer, "{\"layers\":[{\"index\":0,\"albedo\":\"a.png\",\"stochastic\":1}]}"));
    std::string e;
    JAGE_CHECK(!tr::load_layer_table(bad_layer, layers, e, true) && e.find("'stochastic' must be a boolean") != std::string::npos);
}

// UNORM terrain layers, stored-byte mip chain and mean, BC1 refusal, golden keys, format-1 compatibility, and near/far continuity.
JAGE_TEST(unorm_layers, unorm_layer_arrays_stored_byte_mips_golden_keys_and_continuity) {
    namespace p = jage::platform;
    namespace as = jage::assets;
    const jage::test::TempDir dir_tmp("terrain-unorm-layers", false);
    const std::string& dir = dir_tmp.path();
    (void)p::remove_directory(dir);
    JAGE_CHECK(p::create_directories(p::join(dir, "layers")) && p::create_directories(p::join(dir, "cache")));
    std::string error;

    // 0/255 1px checker and uniform 128/255 layer PNGs.
    as::Image checker, mid128;
    checker.width = checker.height = 64; checker.format = as::PixelFormat::RGBA8;
    checker.pixels.resize(64u * 64u * 4u);
    for (std::uint32_t y = 0; y < 64; ++y)
        for (std::uint32_t x = 0; x < 64; ++x) {
            const std::uint8_t v = ((x + y) & 1u) ? 255 : 0;
            const std::size_t idx = (static_cast<std::size_t>(y) * 64u + x) * 4u;
            checker.pixels[idx + 0] = v; checker.pixels[idx + 1] = v; checker.pixels[idx + 2] = v; checker.pixels[idx + 3] = 255;
        }
    mid128.width = mid128.height = 64; mid128.format = as::PixelFormat::RGBA8;
    mid128.pixels.assign(64u * 64u * 4u, 128);
    for (std::size_t idx = 3; idx < mid128.pixels.size(); idx += 4) mid128.pixels[idx] = 255;
    JAGE_CHECK(p::write_file(p::join(dir, "layers/checker.png"), as::encode_png(checker)));
    JAGE_CHECK(p::write_file(p::join(dir, "layers/mid128.png"), as::encode_png(mid128)));

    // read_layer_table_options & load_layer_table(TerrainMaterial) with srgb: false, compression: none.
    const std::string unorm_json = p::join(dir, "layers/layers_unorm.json");
    JAGE_CHECK(p::write_text(unorm_json,
                             "{\"srgb\":false,\"compression\":\"none\",\"layers\":["
                             "{\"index\":0,\"albedo\":\"checker.png\",\"smoothness\":0.15},"
                             "{\"index\":1,\"albedo\":\"mid128.png\",\"smoothness\":0.15}]}"));
    tr::TerrainLayerTableOptions opts;
    JAGE_CHECK(tr::read_layer_table_options(unorm_json, opts, error));
    JAGE_CHECK(!opts.albedo_srgb && opts.compression_set && opts.compression == tr::LayerCompression::None && !opts.colour_map_srgb && opts.colour_map_file.empty());

    // srgb: false + compression: none -> RGBA8Unorm, blob.srgb == false, 7 mips (64..1), mip1 == 128 +- 1, mean == 128/255.
    tr::TerrainMaterial mat_unorm;
    mat_unorm.normal_maps = false;
    JAGE_CHECK(tr::load_layer_table(unorm_json, mat_unorm, error, false));
    JAGE_CHECK(!mat_unorm.albedo_srgb && mat_unorm.compression == tr::LayerCompression::None && !mat_unorm.colour_map_srgb);
    tr::detail::LayerArrays la_unorm;
    JAGE_CHECK(tr::detail::build_layer_arrays(mat_unorm, 0, false, la_unorm, error));
    JAGE_CHECK(la_unorm.albedo.size() == 2u);
    JAGE_CHECK(la_unorm.albedo[0].format == jage::rhi::Format::RGBA8Unorm && !la_unorm.albedo[0].srgb && la_unorm.albedo[0].mips.size() == 7u);
    JAGE_CHECK(la_unorm.albedo[0].mips.back().width == 1u && la_unorm.albedo[0].mips.back().height == 1u);
    const int mip1_r = static_cast<int>(la_unorm.albedo[0].mips[1].bytes[0]);
    JAGE_CHECK(std::abs(mip1_r - 128) <= 1);
    const std::array<float, 4> mean_unorm = tr::detail::layer_mean(mat_unorm.layers[1], false);
    const float expected_mid = 128.0f / 255.0f;
    JAGE_CHECK(std::fabs(mean_unorm[0] - expected_mid) <= 1e-4f && std::fabs(mean_unorm[1] - expected_mid) <= 1e-4f && std::fabs(mean_unorm[2] - expected_mid) <= 1e-4f);
    // Lazy load_layer_table also computes stored-byte mean when layers.json has srgb: false.
    tr::TerrainMaterial mat_lazy;
    JAGE_CHECK(tr::load_layer_table(unorm_json, mat_lazy, error, true));
    JAGE_CHECK(mat_lazy.layers[1].has_mean && std::fabs(mat_lazy.layers[1].mean[0] - expected_mid) <= 1e-4f);

    // srgb: false + compression: bc7 -> BC7Unorm, blob.srgb == false.
    tr::TerrainMaterial mat_bc7 = mat_unorm;
    mat_bc7.compression = tr::LayerCompression::BC7;
    tr::detail::LayerArrays la_bc7;
    JAGE_CHECK(tr::detail::build_layer_arrays(mat_bc7, 0, false, la_bc7, error));
    JAGE_CHECK(la_bc7.albedo.size() == 2u && la_bc7.albedo[0].format == jage::rhi::Format::BC7Unorm && !la_bc7.albedo[0].srgb);

    // Non-sRGB layers with BC1 compression are refused everywhere with an explicit diagnostic.
    const std::string bc1_json = p::join(dir, "layers/layers_bad_bc1.json");
    JAGE_CHECK(p::write_text(bc1_json, "{\"srgb\":false,\"compression\":\"bc1\",\"layers\":[{\"index\":0,\"albedo\":\"checker.png\"}]}"));
    tr::TerrainLayerTableOptions bad_opts;
    std::string bc1_err;
    JAGE_CHECK(!tr::read_layer_table_options(bc1_json, bad_opts, bc1_err) && bc1_err.find("BC1") != std::string::npos && bc1_err.find("bc7") != std::string::npos);
    tr::TerrainMaterial mat_bc1 = mat_unorm;
    mat_bc1.compression = tr::LayerCompression::BC1;
    tr::detail::LayerArrays la_bc1;
    bc1_err.clear();
    JAGE_CHECK(!tr::detail::build_layer_arrays(mat_bc1, 0, false, la_bc1, bc1_err) && bc1_err.find("BC1") != std::string::npos);

    // Golden-key SHA-256 test pinning default sRGB derivation keys under one fixed floating-point configuration.
    std::vector<std::uint8_t> far_bytes = flat_far_file(129, 512.0);
    {
        jage::streaming::FarTerrainHead h;
        std::memcpy(&h, far_bytes.data(), sizeof h);
        h.layers = 2;
        std::memcpy(far_bytes.data(), &h, sizeof h);
        const std::size_t codes_off = (515u * 515u * 2u + 7u) & ~std::size_t{7};
        for (std::size_t q = 0; q < 514u * 514u; ++q) far_bytes[sizeof h + codes_off + q] = static_cast<std::uint8_t>(q & 1u);
    }
    const jage::core::Sha256 glhash = jage::core::sha256("golden-layers"), gshash = jage::core::sha256("golden-sources");
    as::DerivationCache cache(p::join(dir, "cache"));
    cache.set_manifest_fp_config("golden");  // relaxed keys under one fixed configuration: one value on every machine
    tr::TerrainMaterial mat_golden;
    mat_golden.layers = tr::synthetic_layers(2, 64);
    mat_golden.normal_maps = true;
    mat_golden.compression = tr::LayerCompression::BC7;
    tr::DerivedTerrainLayersResult gres;
    JAGE_CHECK(tr::derive_streamed_terrain_layers(cache, far_bytes, mat_golden, 64, "desktop", glhash, gshash, gres, error));
    jage::core::json::Value gdoc;
    jage::core::json::ParseError gpe;
    JAGE_CHECK(jage::core::json::parse(gres.json, gdoc, gpe) && gdoc.type() == jage::core::json::Type::Object);
    JAGE_CHECK(gdoc.find("albedo_srgb") == nullptr && gdoc.find("colour_map_srgb") == nullptr && gdoc.find("colour_map_source") == nullptr);
    const auto& glayers = gdoc.find("layers")->as_array();
    JAGE_CHECK(glayers.size() == 2u);
    std::printf("    golden keys: colour %s, albedo %s %s, normal %s\n", gdoc.find("colour_map_key")->as_string().c_str(), glayers[0].find("albedo_key")->as_string().c_str(),
                glayers[1].find("albedo_key")->as_string().c_str(), glayers[0].find("normal_key")->as_string().c_str());
    JAGE_CHECK(gdoc.find("colour_map_key")->as_string() == "c3cc4a1b41e7b388fdc4ba5e16e6852cf75d3353aec1ad0f7f4b493a11c7efcd");
    JAGE_CHECK(glayers[0].find("albedo_key")->as_string() == "95d27c232ec10ef0a1fe8bb61e1b6d94a14de655a8fa1f929249620808f807ce");
    JAGE_CHECK(glayers[1].find("albedo_key")->as_string() == "3a65794f2ef494116af21a6789e2f6bb33c39987fab6566b999a6668b1c521c1");
    JAGE_CHECK(glayers[0].find("normal_key")->as_string() == "8e59ca6e63df549a5d59ae213526010d6c3087808c296363930b47cf267dc568");

    // Format-1 backward compatibility: descriptor without optional flags loads when defaults expected, refuses when UNORM expected.
    tr::PrebakedTerrainLayers pre_default, pre_reject;
    JAGE_CHECK(tr::load_streamed_terrain_layers(gres.json, cache, 0, true, tr::LayerCompression::BC7, glhash, &gshash, far_bytes, 64, pre_default, error));
    JAGE_CHECK(pre_default.valid && pre_default.albedo_srgb && pre_default.colour_map_srgb && !pre_default.colour_map_source);
    std::string mismatch_err;
    JAGE_CHECK(!tr::load_streamed_terrain_layers(gres.json, cache, 0, true, tr::LayerCompression::BC7, glhash, &gshash, far_bytes, 64, pre_reject, mismatch_err, false, false, false) &&
               mismatch_err.find("albedo_srgb") != std::string::npos);

    // Distinct derivation cache keys for srgb: true vs srgb: false on identical PNG bytes.
    tr::TerrainMaterial mat_srgb_cmp = mat_unorm;
    mat_srgb_cmp.albedo_srgb = true;
    mat_srgb_cmp.colour_map_srgb = true;
    tr::DerivedTerrainLayersResult dres_srgb, dres_unorm;
    JAGE_CHECK(tr::derive_streamed_terrain_layers(cache, far_bytes, mat_srgb_cmp, 64, "desktop", glhash, gshash, dres_srgb, error));
    JAGE_CHECK(tr::derive_streamed_terrain_layers(cache, far_bytes, mat_unorm, 64, "desktop", glhash, gshash, dres_unorm, error));
    jage::core::json::Value doc_s, doc_u;
    JAGE_CHECK(jage::core::json::parse(dres_srgb.json, doc_s, gpe) && jage::core::json::parse(dres_unorm.json, doc_u, gpe));
    JAGE_CHECK(doc_s.find("layers")->as_array()[0].find("albedo_key")->as_string() != doc_u.find("layers")->as_array()[0].find("albedo_key")->as_string());
    JAGE_CHECK(doc_s.find("colour_map_key")->as_string() != doc_u.find("colour_map_key")->as_string());
    tr::PrebakedTerrainLayers pre_unorm;
    JAGE_CHECK(tr::load_streamed_terrain_layers(dres_unorm.json, cache, 0, false, tr::LayerCompression::None, glhash, &gshash, far_bytes, 64, pre_unorm, error, false, false, false));
    JAGE_CHECK(pre_unorm.valid && !pre_unorm.albedo_srgb && !pre_unorm.colour_map_srgb && pre_unorm.albedo[0].format == jage::rhi::Format::RGBA8Unorm && pre_unorm.colour_map.format == jage::rhi::Format::RGBA8Unorm);

    // GPU near-vs-far continuity across terrain_colour_distance for both colour_map_srgb == false (RGBA8Unorm) and true (BC3Srgb).
    auto dev = jage::test::create_native_device("terrain-unorm-continuity");
    if (dev) {
        jage::scene::WorldTerrain wt;
        wt.set = true; wt.samples = 129; wt.base = -10.0; wt.quantum = 1.0 / 1024.0; wt.layers = {"l0"};
        jage::scene::WorldGrid wg; wg.cell = 512.0; wg.count_x = 1; wg.count_z = 1;
        tr::WorldTiles flat_tiles;
        JAGE_CHECK(flat_tiles.open_function(wt, wg, &flat_zero_height, nullptr, error));
        flat_tiles.set_quads(&constant_layer0_quad, nullptr);
        // Calibrate linear radiance at albedo = 0 and albedo = 1 for exact shader albedo recovery.
        auto make_uniform_mat = [&](std::uint8_t v, bool cmap_srgb) {
            tr::TerrainMaterial m;
            m.albedo_srgb = false;
            m.colour_map_srgb = cmap_srgb;
            m.compression = tr::LayerCompression::None;
            m.normal_maps = false;
            m.layers.resize(1);
            m.layers[0].albedo.width = m.layers[0].albedo.height = 32;
            m.layers[0].albedo.pixels.assign(32u * 32u * 4u, v);
            for (std::size_t idx = 3; idx < m.layers[0].albedo.pixels.size(); idx += 4) m.layers[0].albedo.pixels[idx] = 255;
            m.layers[0].smoothness = 0.15f;
            JAGE_CHECK(tr::bake_colour_map(flat_tiles, m, 32, m.colour_map, error));
            return m;
        };
        std::array<float, 3> l0{}, l1{};
        JAGE_CHECK(sample_flat_terrain_radiance(*dev, make_uniform_mat(0, false), true, 10000.0f, l0, nullptr, nullptr, error));
        JAGE_CHECK(sample_flat_terrain_radiance(*dev, make_uniform_mat(255, false), true, 10000.0f, l1, nullptr, nullptr, error));
        JAGE_CHECK(l1[0] > l0[0] + 0.05f);
        // Verify CPU bake_colour_map round-trip across all four (albedo_srgb, colour_map_srgb) combinations at 128/255.
        for (const bool a_srgb : {false, true}) {
            for (const bool c_srgb : {false, true}) {
                tr::TerrainMaterial m = make_uniform_mat(128, c_srgb);
                m.albedo_srgb = a_srgb;
                JAGE_CHECK(tr::bake_colour_map(flat_tiles, m, 32, m.colour_map, error));
                const float near_expected = a_srgb ? as::srgb_to_linear(128.0f / 255.0f) : (128.0f / 255.0f);
                const float c_raw = static_cast<float>(m.colour_map.pixels[0]) / 255.0f;
                const float far_decoded = c_srgb ? as::srgb_to_linear(c_raw) : c_raw;
                JAGE_CHECK(std::fabs(near_expected - far_decoded) <= 1.0f / 255.0f);
            }
        }
        // Verify GPU near-vs-far continuity across terrain_colour_distance (v=130 aligns with BC3 RGB565 23/31 endpoint for the sRGB check).
        for (const auto& [cmap_srgb, level] : {std::pair{false, std::uint8_t{128}}, std::pair{true, std::uint8_t{130}}}) {
            const tr::TerrainMaterial m = make_uniform_mat(level, cmap_srgb);
            std::array<float, 3> near_l{}, far_l{};
            JAGE_CHECK(sample_flat_terrain_radiance(*dev, m, true, 10000.0f, near_l, nullptr, nullptr, error));
            JAGE_CHECK(sample_flat_terrain_radiance(*dev, m, false, 10.0f, far_l, nullptr, nullptr, error));
            const float near_a = (near_l[0] - l0[0]) / (l1[0] - l0[0]);
            const float far_a = (far_l[0] - l0[0]) / (l1[0] - l0[0]);
            std::printf("    unorm continuity (colour_map_srgb=%d, v=%u): near=%.5f far=%.5f diff=%.5f\n",
                        cmap_srgb ? 1 : 0, static_cast<unsigned>(level), static_cast<double>(near_a), static_cast<double>(far_a), static_cast<double>(std::fabs(near_a - far_a)));
            JAGE_CHECK(std::fabs(near_a - static_cast<float>(level) / 255.0f) <= 0.005f);
            JAGE_CHECK(std::fabs(near_a - far_a) <= 1.0f / 255.0f + 1e-4f);
        }
    }
    (void)p::remove_directory(dir);
}

namespace {
// Two layers that carry their means, as a lazily loaded layer table gives them, over a far file whose quads alternate them.
void colour_key_inputs(tr::TerrainMaterial& m, std::vector<std::uint8_t>& far_bytes) {
    m.layers = tr::synthetic_layers(2, 64);
    for (tr::TerrainLayer& l : m.layers) {
        l.mean = tr::detail::layer_mean(l, m.albedo_srgb, &l.mean_alpha);
        l.has_mean = true;
    }
    m.normal_maps = false;
    m.compression = tr::LayerCompression::None;
    far_bytes = flat_far_file(129, 512.0);
    jage::streaming::FarTerrainHead h;
    std::memcpy(&h, far_bytes.data(), sizeof h);
    h.layers = 2;
    std::memcpy(far_bytes.data(), &h, sizeof h);
    const std::size_t codes_off = (515u * 515u * 2u + 7u) & ~std::size_t{7};
    for (std::size_t q = 0; q < 514u * 514u; ++q) far_bytes[sizeof h + codes_off + q] = static_cast<std::uint8_t>(q & 1u);
}

std::string colour_map_key_of(const tr::DerivedTerrainLayersResult& res, std::string_view field = "colour_map_key") {
    jage::core::json::Value doc;
    jage::core::json::ParseError pe;
    if (!jage::core::json::parse(res.json, doc, pe) || doc.type() != jage::core::json::Type::Object) return {};
    const jage::core::json::Value* v = field == "colour_map_key" ? doc.find(field) : doc.find("layers")->as_array()[0].find(field);
    return v != nullptr ? v->as_string() : std::string();
}
}  // namespace

// The colour map's key holds a layer's smoothness as an input, also for a layer that carries its mean.
JAGE_TEST(colour_map, a_smoothness_change_changes_colour_map_key) {
    namespace p = jage::platform;
    const jage::test::TempDir dir_tmp("terrain-colour-key-smoothness", false);
    const std::string& dir = dir_tmp.path();
    tr::TerrainMaterial m;
    std::vector<std::uint8_t> far_bytes;
    colour_key_inputs(m, far_bytes);
    const jage::core::Sha256 lhash = jage::core::sha256("layers"), shash = jage::core::sha256("sources");
    jage::assets::DerivationCache cache(p::join(dir, "cache"));
    std::string error;
    tr::DerivedTerrainLayersResult before, after;
    JAGE_CHECK(tr::derive_streamed_terrain_layers(cache, far_bytes, m, 64, "desktop", lhash, shash, before, error));
    m.layers[1].smoothness = 0.7f;
    JAGE_CHECK(tr::derive_streamed_terrain_layers(cache, far_bytes, m, 64, "desktop", lhash, shash, after, error));
    std::printf("    colour_map_key %s, after the smoothness change %s\n", colour_map_key_of(before).c_str(), colour_map_key_of(after).c_str());
    JAGE_CHECK(!colour_map_key_of(before).empty() && colour_map_key_of(before) != colour_map_key_of(after));
}

// A relaxed derivation keyed under two floating-point configurations gives two keys: no cache hands one's bytes to the other.
JAGE_TEST(colour_map, a_relaxed_derivation_under_two_configuration_ids_gives_two_keys) {
    namespace p = jage::platform;
    const jage::test::TempDir dir_tmp("terrain-colour-key-config", false);
    const std::string& dir = dir_tmp.path();
    tr::TerrainMaterial m;
    std::vector<std::uint8_t> far_bytes;
    colour_key_inputs(m, far_bytes);
    const jage::core::Sha256 lhash = jage::core::sha256("layers"), shash = jage::core::sha256("sources");
    jage::assets::DerivationCache own(p::join(dir, "own")), other(p::join(dir, "other"));
    other.set_manifest_fp_config("another configuration");
    JAGE_CHECK(own.fp_config() == jage::core::fp_config_id() && other.fp_config() == "another configuration" && !own.manifest_fp_config() && other.manifest_fp_config());
    std::string error;
    tr::DerivedTerrainLayersResult a, b;
    JAGE_CHECK(tr::derive_streamed_terrain_layers(own, far_bytes, m, 64, "desktop", lhash, shash, a, error));
    JAGE_CHECK(tr::derive_streamed_terrain_layers(other, far_bytes, m, 64, "desktop", lhash, shash, b, error));
    std::printf("    %s: colour_map_key %s, albedo_key %s; another configuration: %s, %s\n", own.fp_config().c_str(), colour_map_key_of(a).c_str(), colour_map_key_of(a, "albedo_key").c_str(),
                colour_map_key_of(b).c_str(), colour_map_key_of(b, "albedo_key").c_str());
    JAGE_CHECK(colour_map_key_of(a) != colour_map_key_of(b) && colour_map_key_of(a, "albedo_key") != colour_map_key_of(b, "albedo_key"));
}

// External RGBA8Unorm colour map, 3-channel RGB smoothness fill, sources_hash invalidation, GPU readback and row-0 = -z orientation.
JAGE_TEST(colour_map_unorm, external_colour_map_rgba8unorm_mips_invalidation_and_gpu_readback) {
    namespace p = jage::platform;
    namespace as = jage::assets;
    const jage::test::TempDir dir_tmp("terrain-colourmap-unorm", false);
    const std::string& dir = dir_tmp.path();
    (void)p::remove_directory(dir);
    JAGE_CHECK(p::create_directories(p::join(dir, "layers")) && p::create_directories(p::join(dir, "cache")));
    std::string error;

    // 64x64 RGBA8 checker PNG with authored alpha 80 (must be preserved).
    as::Image cmap_rgba;
    cmap_rgba.width = cmap_rgba.height = 64; cmap_rgba.format = as::PixelFormat::RGBA8;
    cmap_rgba.pixels.resize(64u * 64u * 4u);
    for (std::uint32_t y = 0; y < 64; ++y)
        for (std::uint32_t x = 0; x < 64; ++x) {
            const std::uint8_t v = ((x + y) & 1u) ? 255 : 0;
            const std::size_t idx = (static_cast<std::size_t>(y) * 64u + x) * 4u;
            cmap_rgba.pixels[idx + 0] = v; cmap_rgba.pixels[idx + 1] = v; cmap_rgba.pixels[idx + 2] = v; cmap_rgba.pixels[idx + 3] = 80;
        }
    const std::string cmap_rgba_path = p::join(dir, "layers/far_rgba.png");
    JAGE_CHECK(p::write_file(cmap_rgba_path, as::encode_png(cmap_rgba)));
    as::Image loaded_rgba;
    JAGE_CHECK(tr::detail::load_colour_map_image(cmap_rgba_path, 0.15f, loaded_rgba, error));
    JAGE_CHECK(loaded_rgba.width == 64u && loaded_rgba.height == 64u && loaded_rgba.pixels[3] == 80u);
    as::TextureBlob blob;
    JAGE_CHECK(tr::detail::encode_colour_map_blob(loaded_rgba, as::MipBuildCause::Terrain, blob, error, false));
    JAGE_CHECK(blob.format == jage::rhi::Format::RGBA8Unorm && !blob.srgb && blob.mips.size() == 7u);
    JAGE_CHECK(blob.mips.back().width == 1u && blob.mips.back().height == 1u);
    // Interior mip-1 texel (16, 16) avoids clamp-to-edge border padding on the 1px checker.
    JAGE_CHECK(std::abs(static_cast<int>(blob.mips[1].bytes[(16u * 32u + 16u) * 4u]) - 128) <= 1);

    // 64x64 3-channel opaque RGB PNG fills alpha with colour_map_smoothness (0.15 -> 38, 0.25 -> 64).
    std::vector<std::uint8_t> rgb128(64u * 64u * 3u, 128);
    const std::string cmap_rgb_path = p::join(dir, "layers/far_rgb128.png");
    JAGE_CHECK(p::write_file(cmap_rgb_path, encode_rgb24_png(64, 64, rgb128)));
    as::Image loaded_rgb15, loaded_rgb25;
    JAGE_CHECK(tr::detail::load_colour_map_image(cmap_rgb_path, 0.15f, loaded_rgb15, error));
    JAGE_CHECK(loaded_rgb15.channels == 3u && loaded_rgb15.pixels[3] == 38u);
    JAGE_CHECK(tr::detail::load_colour_map_image(cmap_rgb_path, 0.25f, loaded_rgb25, error));
    JAGE_CHECK(loaded_rgb25.channels == 3u && loaded_rgb25.pixels[3] == 64u);

    // Derive and load with external colour map; editing one pixel invalidates sources_hash and colour_map_key.
    as::Image l0_img;
    l0_img.width = l0_img.height = 32; l0_img.format = as::PixelFormat::RGBA8; l0_img.pixels.assign(32u * 32u * 4u, 200);
    JAGE_CHECK(p::write_file(p::join(dir, "layers/l0.png"), as::encode_png(l0_img)));
    const std::string layers_json = p::join(dir, "layers/layers.json");
    JAGE_CHECK(p::write_text(layers_json,
                             "{\"srgb\":false,\"compression\":\"none\",\"colour_map\":\"far_rgb128.png\",\"colour_map_srgb\":false,\"colour_map_smoothness\":0.15,"
                             "\"layers\":[{\"index\":0,\"albedo\":\"l0.png\",\"smoothness\":0.15}]}"));
    // When colour_map is set and colour_map_srgb is omitted, colour_map_srgb defaults to true.
    const std::string layers_default_cms = p::join(dir, "layers/layers_default_cms.json");
    JAGE_CHECK(p::write_text(layers_default_cms, "{\"srgb\":false,\"compression\":\"none\",\"colour_map\":\"far_rgb128.png\",\"layers\":[{\"index\":0,\"albedo\":\"l0.png\"}]}"));
    tr::TerrainLayerTableOptions opts_def;
    JAGE_CHECK(tr::read_layer_table_options(layers_default_cms, opts_def, error));
    JAGE_CHECK(!opts_def.albedo_srgb && opts_def.colour_map_srgb && !opts_def.colour_map_file.empty());

    std::vector<std::uint8_t> far_bytes = flat_far_file(129, 512.0);
    jage::core::Sha256 lhash1, shash1;
    JAGE_CHECK(tr::terrain_layers_descriptor_hash(layers_json, 1, lhash1, error));
    JAGE_CHECK(tr::terrain_layers_sources_hash(layers_json, 1, shash1, error));
    as::DerivationCache cache(p::join(dir, "cache"));
    tr::TerrainMaterial mat;
    mat.normal_maps = false;
    JAGE_CHECK(tr::load_layer_table(layers_json, mat, error, true));
    tr::DerivedTerrainLayersResult dres1;
    JAGE_CHECK(tr::derive_streamed_terrain_layers(cache, far_bytes, mat, 512, "desktop", lhash1, shash1, dres1, error));
    // External colour map PNG is recorded in source_files and its derived colour_map_key is present in dres1.keys.
    JAGE_CHECK(std::find(dres1.source_files.begin(), dres1.source_files.end(), mat.colour_map_file) != dres1.source_files.end());
    jage::core::json::Value doc1;
    jage::core::json::ParseError pe;
    JAGE_CHECK(jage::core::json::parse(dres1.json, doc1, pe));
    const std::string ckey1 = doc1.find("colour_map_key")->as_string();
    JAGE_CHECK(std::any_of(dres1.keys.begin(), dres1.keys.end(), [&](const jage::core::Sha256& k) { return k.hex() == ckey1; }));
    JAGE_CHECK(doc1.find("colour_map_source") != nullptr && doc1.find("colour_map_source")->as_bool());
    JAGE_CHECK(doc1.find("colour_map_srgb") != nullptr && !doc1.find("colour_map_srgb")->as_bool());
    // Loading skips colour_texels mismatch when colour_map_source is true, and rejects srgb/source mismatches.
    tr::PrebakedTerrainLayers pre;
    JAGE_CHECK(tr::load_streamed_terrain_layers(dres1.json, cache, 0, false, tr::LayerCompression::None, lhash1, &shash1, far_bytes, 64, pre, error, false, false, true));
    JAGE_CHECK(pre.valid && pre.has_colour_map && pre.colour_map_source && !pre.colour_map_srgb && pre.colour_map.format == jage::rhi::Format::RGBA8Unorm && pre.colour_map.mips.size() == 7u);
    std::string berr;
    tr::PrebakedTerrainLayers bad;
    JAGE_CHECK(!tr::load_streamed_terrain_layers(dres1.json, cache, 0, false, tr::LayerCompression::None, lhash1, &shash1, far_bytes, 64, bad, berr, false, true, true) &&
               berr.find("colour_map_srgb") != std::string::npos);
    berr.clear();
    JAGE_CHECK(!tr::load_streamed_terrain_layers(dres1.json, cache, 0, false, tr::LayerCompression::None, lhash1, &shash1, far_bytes, 64, bad, berr, false, false, false) &&
               berr.find("colour_map_source") != std::string::npos);

    // Edit one pixel of external colour map PNG -> sources_hash and colour_map_key change while layers_hash stays equal.
    rgb128[0] = 129;
    JAGE_CHECK(p::write_file(cmap_rgb_path, encode_rgb24_png(64, 64, rgb128)));
    jage::core::Sha256 lhash2, shash2;
    JAGE_CHECK(tr::terrain_layers_descriptor_hash(layers_json, 1, lhash2, error));
    JAGE_CHECK(tr::terrain_layers_sources_hash(layers_json, 1, shash2, error));
    JAGE_CHECK(lhash2 == lhash1 && !(shash2 == shash1));
    tr::DerivedTerrainLayersResult dres2;
    JAGE_CHECK(tr::derive_streamed_terrain_layers(cache, far_bytes, mat, 512, "desktop", lhash2, shash2, dres2, error));
    jage::core::json::Value doc2;
    JAGE_CHECK(jage::core::json::parse(dres2.json, doc2, pe));
    JAGE_CHECK(doc2.find("colour_map_key")->as_string() != ckey1);

    // GPU readback: uniform 128/255 external RGBA8Unorm colour map samples 0.502 +- 0.005, and row 0 maps to -z (south).
    auto dev = jage::test::create_native_device("terrain-colourmap-gpu");
    if (dev) {
        rgb128.assign(64u * 64u * 3u, 128);
        JAGE_CHECK(p::write_file(cmap_rgb_path, encode_rgb24_png(64, 64, rgb128)));
        const std::string cmap_zero_path = p::join(dir, "layers/far_zero.png");
        const std::string cmap_white_path = p::join(dir, "layers/far_white.png");
        const std::string cmap_orient_path = p::join(dir, "layers/far_orient.png");
        JAGE_CHECK(p::write_file(cmap_zero_path, encode_rgb24_png(64, 64, std::vector<std::uint8_t>(64u * 64u * 3u, 0))));
        JAGE_CHECK(p::write_file(cmap_white_path, encode_rgb24_png(64, 64, std::vector<std::uint8_t>(64u * 64u * 3u, 255))));
        std::vector<std::uint8_t> orient_rgb(64u * 64u * 3u, 0);
        for (std::uint32_t y = 0; y < 64; ++y)
            for (std::uint32_t x = 0; x < 64; ++x) {
                const std::size_t idx = (static_cast<std::size_t>(y) * 64u + x) * 3u;
                // Row 0..31 (-z edge): red; row 32..63 (+z edge): blue.
                if (y < 32) orient_rgb[idx + 0] = 255;
                else orient_rgb[idx + 2] = 255;
            }
        JAGE_CHECK(p::write_file(cmap_orient_path, encode_rgb24_png(64, 64, orient_rgb)));

        auto make_far_mat = [&](const std::string& cmap_path, bool cmap_srgb) {
            tr::TerrainMaterial m;
            m.albedo_srgb = false;
            m.compression = tr::LayerCompression::None;
            m.normal_maps = false;
            m.colour_map_file = cmap_path;
            m.colour_map_srgb = cmap_srgb;
            m.colour_map_smoothness = 0.15f;
            m.layers.resize(1);
            m.layers[0].albedo.width = m.layers[0].albedo.height = 16;
            m.layers[0].albedo.pixels.assign(16u * 16u * 4u, 255);
            m.layers[0].smoothness = 0.15f;
            return m;
        };
        std::array<float, 3> l0{}, l1{}, l128_unorm{}, l128_srgb{}, orient_center{}, orient_south{}, orient_north{};
        JAGE_CHECK(sample_flat_terrain_radiance(*dev, make_far_mat(cmap_zero_path, false), false, 10.0f, l0, nullptr, nullptr, error));
        JAGE_CHECK(sample_flat_terrain_radiance(*dev, make_far_mat(cmap_white_path, false), false, 10.0f, l1, nullptr, nullptr, error));
        JAGE_CHECK(sample_flat_terrain_radiance(*dev, make_far_mat(cmap_rgb_path, false), false, 10.0f, l128_unorm, nullptr, nullptr, error));
        JAGE_CHECK(sample_flat_terrain_radiance(*dev, make_far_mat(cmap_rgb_path, true), false, 10.0f, l128_srgb, nullptr, nullptr, error));
        const float a_unorm = (l128_unorm[0] - l0[0]) / (l1[0] - l0[0]);
        const float a_srgb = (l128_srgb[0] - l0[0]) / (l1[0] - l0[0]);
        std::printf("    colour_map_unorm GPU readback: unorm=%.5f (expect 0.502+-0.005) srgb=%.5f\n", static_cast<double>(a_unorm), static_cast<double>(a_srgb));
        JAGE_CHECK(std::fabs(a_unorm - (128.0f / 255.0f)) <= 0.005f);
        // BC3Srgb control quantizes 128 in RGB565 (132/255) and sRGB-decodes to ~0.23, well below UNORM 0.502.
        JAGE_CHECK(a_srgb > 0.19f && a_srgb < 0.25f);

        // Orientation check: row 0 = -z (south, red) and last row = +z (north, blue).
        JAGE_CHECK(sample_flat_terrain_radiance(*dev, make_far_mat(cmap_orient_path, false), false, 10.0f, orient_center, &orient_south, &orient_north, error));
        std::printf("    colour_map_unorm orientation: south(-z) rgb=(%.4f,%.4f,%.4f) north(+z) rgb=(%.4f,%.4f,%.4f)\n",
                    static_cast<double>(orient_south[0]), static_cast<double>(orient_south[1]), static_cast<double>(orient_south[2]),
                    static_cast<double>(orient_north[0]), static_cast<double>(orient_north[1]), static_cast<double>(orient_north[2]));
        JAGE_CHECK(orient_south[0] > orient_south[2] * 2.0f && orient_north[2] > orient_north[0] * 2.0f);

        // StreamedTerrain::create maps external colour_map over the world grid (south red, north blue) rather than the padded far grid.
        {
            rn::Renderer rnd_st(*dev);
            JAGE_CHECK(rnd_st.init(error));
            jage::scene::WorldGrid grid;
            grid.cell = 512.0; grid.count_x = 1; grid.count_z = 1;
            tr::TerrainMaterial st_mat = make_far_mat(cmap_orient_path, false);
            auto st = tr::StreamedTerrain::create(rnd_st, std::vector<std::uint8_t>(far_bytes), grid, std::move(st_mat), 2, 64, error);
            JAGE_CHECK(st != nullptr);
            if (st != nullptr) {
                tr::detail::Stage stage;
                tr::detail::stage_view(stage, tr::detail::kClearColor, 50.0f, 5000.0f, {0.0f, -1.0f, 0.0f});
                rn::set_reference_intensity(*stage.world.get<rn::Light>(stage.sun), 0.5f);
                tr::detail::aim(stage, {256.0f, 200.0f, 256.0f}, {256.0f, 1.0f, 256.0f}, {0.0f, 0.0f, 1.0f});
                rn::RenderSettings s = tr::detail::check_settings(64, 64);
                s.shadows = false;
                s.terrain_layers = false;
                s.terrain_normal_maps = false;
                stage.world.advance_tick();
                std::vector<std::uint8_t> px;
                for (int f = 0; f < 2; ++f) JAGE_CHECK(rnd_st.render_to_image(stage.world, s, px, error));
                auto avg_box = [&](std::uint32_t x0, std::uint32_t y0, std::uint32_t x1, std::uint32_t y1) {
                    double acc[3] = {0.0, 0.0, 0.0};
                    std::uint32_t count = 0;
                    for (std::uint32_t y = y0; y < y1; ++y)
                        for (std::uint32_t x = x0; x < x1; ++x) {
                            const std::size_t idx = (static_cast<std::size_t>(y) * 64u + x) * 4u;
                            for (std::size_t c = 0; c < 3; ++c) acc[c] += static_cast<double>(as::srgb_to_linear(static_cast<float>(px[idx + c]) / 255.0f));
                            ++count;
                        }
                    return std::array<float, 3>{static_cast<float>(acc[0] / count), static_cast<float>(acc[1] / count), static_cast<float>(acc[2] / count)};
                };
                const auto st_north = avg_box(24, 6, 40, 18);
                const auto st_south = avg_box(24, 46, 40, 58);
                std::printf("    streamed external colour_map orientation: south(-z) rgb=(%.4f,%.4f,%.4f) north(+z) rgb=(%.4f,%.4f,%.4f)\n",
                            static_cast<double>(st_south[0]), static_cast<double>(st_south[1]), static_cast<double>(st_south[2]),
                            static_cast<double>(st_north[0]), static_cast<double>(st_north[1]), static_cast<double>(st_north[2]));
                JAGE_CHECK(st_south[0] > st_south[2] * 2.0f && st_north[2] > st_north[0] * 2.0f);
            }
        }

        // Non-divisible-by-4 external colour map with BC3Srgb (srgb=true) must fail naming file and size, never silently skip.
        const std::string odd_path = p::join(dir, "layers/odd50.png");
        JAGE_CHECK(p::write_file(odd_path, encode_rgb24_png(50, 50, std::vector<std::uint8_t>(50u * 50u * 3u, 128))));
        as::Image odd_img;
        JAGE_CHECK(tr::detail::load_colour_map_image(odd_path, 0.15f, odd_img, error));
        as::TextureBlob odd_blob;
        std::string odd_err;
        JAGE_CHECK(!tr::detail::encode_colour_map_blob(odd_img, as::MipBuildCause::Terrain, odd_blob, odd_err, true) && odd_err.find("50x50") != std::string::npos);
        JAGE_CHECK(tr::detail::encode_colour_map_blob(odd_img, as::MipBuildCause::Terrain, odd_blob, error, false) && odd_blob.format == jage::rhi::Format::RGBA8Unorm && !odd_blob.mips.empty());
        tr::TerrainMaterial odd_mat = make_far_mat(odd_path, true);
        tr::DerivedTerrainLayersResult odd_dres;
        odd_err.clear();
        JAGE_CHECK(!tr::derive_streamed_terrain_layers(cache, far_bytes, odd_mat, 64, "desktop", lhash2, shash2, odd_dres, odd_err) &&
                   odd_err.find("odd50.png") != std::string::npos && odd_err.find("50x50") != std::string::npos);
        rn::Renderer rnd_odd(*dev);
        JAGE_CHECK(rnd_odd.init(error));
        jage::scene::WorldGrid grid;
        grid.cell = 512.0; grid.count_x = 1; grid.count_z = 1;
        jage::scene::WorldTerrain odd_wt;
        odd_wt.set = true; odd_wt.samples = 129; odd_wt.base = -10.0; odd_wt.quantum = 1.0 / 1024.0; odd_wt.layers = {"l0"};
        odd_err.clear();
        auto odd_tr = tr::TerrainRenderer::create(rnd_odd, odd_wt, grid, 1, odd_mat, odd_err);
        JAGE_CHECK(odd_tr == nullptr && odd_err.find("odd50.png") != std::string::npos && odd_err.find("50x50") != std::string::npos);
        // Pre-decoded external colour map via StreamedTerrain::create must also name the file and dimensions on BC3 failure.
        odd_err.clear();
        auto odd_st = tr::StreamedTerrain::create(rnd_odd, std::vector<std::uint8_t>(far_bytes), grid, odd_mat, 2, 64, odd_err);
        JAGE_CHECK(odd_st == nullptr && odd_err.find("odd50.png") != std::string::npos && odd_err.find("50x50") != std::string::npos);
    }
    (void)p::remove_directory(dir);
}

namespace {
// The device as it is; it counts the arrays of a terrain that the watched thread makes.
class WatchedDevice final : public r::testing::PausableDevice {
public:
    using PausableDevice::PausableDevice;
    r::TextureHandle create_texture(const r::TextureDesc& d, std::span<const std::uint8_t> initial) override {
        const bool of_terrain = d.name == "terrain-slots" || d.name == "terrain-surface" || d.name == "renderer-encoded-array";
        if (of_terrain) ++(jage::platform::current_thread_id() == watched.load() ? here : elsewhere);
        return ForwardingDevice::create_texture(d, initial);
    }
    std::atomic<std::uint64_t> watched{0};
    std::atomic<int> here{0}, elsewhere{0};
};
}  // namespace

// Bug: a streamed world's terrain made its arrays, recorded a copy per layer and level, and read and generated its ground's graph in one frame
JAGE_TEST(surface_hook, a_staged_start_makes_no_array_and_reads_no_file_on_the_frame) {
    std::unique_ptr<r::Device> native = jage::test::create_native_device("terrain-staged-start");
    if (!native) return;
    const bool slot_device = native->capabilities().binding == r::BindingModel::TextureSlots;  // its frames make them, a part a frame
    namespace p = jage::platform;
    const auto caps = native->capabilities();
    WatchedDevice dev(std::move(native), caps);
    if (!jage::jobs::started()) jage::jobs::start();
    {
        const jage::test::TempDir dir("terrain-staged-start");
        const char* const files[] = {"terrain_hook_unlit.material.json", "terrain_hook_unlit.shadergraph.json"};
        for (const char* f : files) {
            std::string text;
            JAGE_CHECK(p::read_text(p::join(JAGE_TERRAIN_FIXTURES, f), text) && p::write_text(p::join(dir.path(), f), text));
        }
        std::string error;
        tr::WorldTiles tiles;
        JAGE_CHECK(tiles.open_synthetic(2, 2, 512, 129, 1, error, 4));
        const auto prepared = [&] {
            std::vector<std::uint8_t> far_bytes = flat_far_file(129, 512.0);
            jage::streaming::FarTerrainHead h;
            std::memcpy(&h, far_bytes.data(), sizeof h);
            h.layers = 4;
            std::memcpy(far_bytes.data(), &h, sizeof h);
            tr::TerrainMaterial m;
            m.layers = tr::synthetic_layers(4, 32);
            m.stochastic.enabled = true;  // four materials over the two graphs
            m.surface_material = files[0];
            m.assets_dir = dir.path();
            return tr::StreamedTerrain::prepare(std::move(far_bytes), tiles.grid(), std::move(m), 64, error);
        };
        rn::Renderer at_once(dev), beside(dev);
        JAGE_CHECK(at_once.init(error) && beside.init(error));
        auto here = tr::StreamedTerrain::create(at_once, prepared(), 4, error);
        JAGE_CHECK(here != nullptr);
        // a world left before its start: what the job made goes with it
        const auto held = [&] {
            std::uint32_t n = 0;
            for (const r::MemoryUse& u : dev.memory_by_name()) if (!u.deferred && (u.name == "terrain-slots" || u.name == "terrain-surface" || u.name == "renderer-encoded-array" || u.name == "texture-staging-array")) n += u.count;
            return n;
        };
        const std::uint32_t before = held();
        auto left = prepared();
        JAGE_CHECK(left != nullptr);
        if (left != nullptr) tr::StreamedTerrain::stage(beside, *left, 4);
        left.reset();
        JAGE_CHECK(held() == before);
        auto start = prepared();
        JAGE_CHECK(start != nullptr);
        dev.watched = p::current_thread_id();
        dev.elsewhere = 0;
        tr::StreamedTerrain::stage(beside, *start, 4);
        const jage::test::HangDeadline deadline(120.0);
        while (!tr::StreamedTerrain::staged(*start) && deadline.open()) std::this_thread::yield();
        JAGE_CHECK(tr::StreamedTerrain::staged(*start));
        dev.pause(false);
        JAGE_CHECK(!tr::StreamedTerrain::step(beside, *start) && dev.here == 0 && dev.refused_submits() == 0);
        dev.resume();
        int most = 0;
        for (bool done = false; !done && deadline.open(); std::this_thread::yield()) {
            const int made = dev.here;
            done = tr::StreamedTerrain::step(beside, *start);
            most = std::max(most, dev.here - made);
        }
        const int stepped = dev.here;
        for (const char* f : files) JAGE_CHECK(p::remove_file(p::join(dir.path(), f)));
        auto there = tr::StreamedTerrain::create(beside, std::move(start), 4, error);
        if (!error.empty()) std::printf("    %s\n", error.c_str());
        std::printf("    %d arrays made on the job, %d by the frames before the start, at most %d in one, %d by the start\n", dev.elsewhere.load(), stepped, most, dev.here.load() - stepped);
        JAGE_CHECK(there != nullptr && dev.here == stepped && dev.elsewhere + stepped >= 5);  // both pools and the albedo
        JAGE_CHECK(slot_device ? most <= 2 && dev.elsewhere == 0 : stepped == 0);             // a pool is a pair
        const auto draw = [&](rn::Renderer& on, tr::StreamedTerrain& ground, std::vector<std::uint8_t>& px) {
            tr::RenderTile tile;
            JAGE_CHECK(ground.add_far(~std::size_t{0}, error) && tiles.bake(0, 0, tile, error) && ground.near_terrain().add(std::move(tile), error));
            tr::detail::Stage stage;
            tr::detail::stage_view(stage, tr::detail::kClearColor, 60.0f, 5000.0f);
            tr::detail::aim(stage, {256, 700, 256}, {280, 0, 300});
            const rn::RenderSettings rs = tr::detail::check_settings(160, 90);
            for (int f = 0; f < 2; ++f) JAGE_CHECK(on.render_to_image(stage.world, rs, px, error));
        };
        if (here != nullptr && there != nullptr) {
            std::vector<std::uint8_t> a, b;
            draw(at_once, *here, a);
            draw(beside, *there, b);
            JAGE_CHECK(std::any_of(a.begin(), a.end(), [&](std::uint8_t v) { return v != a[0]; }) && a == b);
        }
        here.reset();
        there.reset();
        dev.wait_idle();
    }
    jage::jobs::stop();
}

JAGE_TEST(surface_hook, pass_through_orientation_channels_main_light_holes_far_and_low_profile) {
    auto dev = jage::test::create_native_device("terrain-surface-hook");
    if (!dev) return;
    namespace p = jage::platform;
    namespace sg = jage::shadergraph;
    const jage::test::TempDir dir_tmp("terrain-surface-hook-assets", true);
    const std::string& assets_dir = dir_tmp.path();
    std::string error;

    jage::scene::WorldTerrain wt;
    wt.set = true; wt.samples = 513; wt.quantum = 1.0 / 1024.0; wt.layers = {"l0"};
    jage::scene::WorldGrid wg;
    wg.cell = 512.0; wg.count_x = wg.count_z = 1;
    tr::WorldTiles flat_tiles;
    JAGE_CHECK(flat_tiles.open_function(wt, wg, &flat_zero, nullptr, error));

    // 1. Pass-through round-trip: uniform sRGB 128 layer through Unlit TerrainSurface.Albedo outputs 128 +- 1.
    {
        sg::Graph g = sg::new_graph("passthrough", sg::TargetMaterial::Unlit);
        std::string ts_id, base_id;
        JAGE_CHECK(sg::add_node(g, "TerrainSurface", 0, 0, jage::core::json::Value(jage::core::json::Object{}), ts_id, error));
        for (const std::string& b : g.fragment_blocks) if (g.find_node(b)->setting("descriptor") == "SurfaceDescription.BaseColor") base_id = b;
        JAGE_CHECK(sg::connect(g, ts_id, 0, base_id, 0, error));
        const std::string mat_file = write_terrain_hook_pair(assets_dir, "passthrough", g);
        rn::Renderer rnd(*dev);
        JAGE_CHECK(rnd.init(error));
        tr::TerrainMaterial tm;
        tm.compression = tr::LayerCompression::None;
        tr::TerrainLayer l;
        l.albedo = solid_rgba(32, 128, 128, 128, 255);
        l.tile_x = l.tile_z = 16.0f;
        tm.layers.push_back(std::move(l));
        tm.surface_material = mat_file;
        tm.assets_dir = assets_dir;
        auto terr = tr::TerrainRenderer::create(rnd, wt, wg, 1, tm, error);
        JAGE_CHECK(terr != nullptr);
        if (terr != nullptr) {
            tr::RenderTile tile;
            JAGE_CHECK(flat_tiles.bake(0, 0, tile, error) && terr->add(std::move(tile), error));
            tr::detail::Stage stage;
            tr::detail::stage_view(stage, tr::detail::kClearColor, 50.0f, 2000.0f);
            tr::detail::aim(stage, {256, 40, 256}, {256, 0, 256}, {0, 0, -1});
            rn::RenderSettings s = tr::detail::check_settings(64, 64);
            std::vector<std::uint8_t> px;
            JAGE_CHECK(rnd.render_to_image(stage.world, s, px, error));
            const auto c = pixel_at(px, 64, 32, 32);
            std::printf("    pass-through centre RGBA: (%u, %u, %u, %u)\n", c[0], c[1], c[2], c[3]);
            JAGE_CHECK(std::abs(static_cast<int>(c[0]) - 128) <= 1 && std::abs(static_cast<int>(c[1]) - 128) <= 1 && std::abs(static_cast<int>(c[2]) - 128) <= 1);
        }
    }

    // 2. Negative tile_z (x', -z') ramp orientation and TerrainSurface.PlanarUV (x', -z').
    {
        const std::string passthrough_mat = "passthrough.material.json";
        jage::assets::Image ramp;
        ramp.width = ramp.height = 64;
        ramp.format = jage::assets::PixelFormat::RGBA8;
        ramp.pixels.resize(64u * 64u * 4u);
        for (std::uint32_t y = 0; y < 64; ++y)
            for (std::uint32_t x = 0; x < 64; ++x) {
                const std::size_t o = (static_cast<std::size_t>(y) * 64u + x) * 4u;
                const bool top = y < 32u;
                ramp.pixels[o + 0] = top ? 240 : 20;
                ramp.pixels[o + 1] = 20;
                ramp.pixels[o + 2] = top ? 20 : 240;
                ramp.pixels[o + 3] = 255;
            }
        rn::Renderer rnd(*dev);
        JAGE_CHECK(rnd.init(error));
        tr::TerrainMaterial tm;
        tm.compression = tr::LayerCompression::None;
        tr::TerrainLayer l;
        l.albedo = ramp;
        l.tile_x = 512.0f;
        l.tile_z = -512.0f;
        tm.layers.push_back(std::move(l));
        tm.surface_material = passthrough_mat;
        tm.assets_dir = assets_dir;
        auto terr = tr::TerrainRenderer::create(rnd, wt, wg, 1, tm, error);
        JAGE_CHECK(terr != nullptr);
        if (terr != nullptr) {
            tr::RenderTile tile;
            JAGE_CHECK(flat_tiles.bake(0, 0, tile, error) && terr->add(std::move(tile), error));
            tr::detail::Stage stage;
            tr::detail::stage_view(stage, tr::detail::kClearColor, 50.0f, 2000.0f);
            rn::RenderSettings s = tr::detail::check_settings(64, 64);
            std::vector<std::uint8_t> px_low_z, px_high_z;
            // At z = 128 with tile_z = -512: v = -0.25 -> wraps to 0.75 (bottom half = blue).
            tr::detail::aim(stage, {256, 40, 128}, {256, 0, 128}, {0, 0, -1});
            JAGE_CHECK(rnd.render_to_image(stage.world, s, px_low_z, error));
            // At z = 384 with tile_z = -512: v = -0.75 -> wraps to 0.25 (top half = red).
            tr::detail::aim(stage, {256, 40, 384}, {256, 0, 384}, {0, 0, -1});
            JAGE_CHECK(rnd.render_to_image(stage.world, s, px_high_z, error));
            const auto c1 = pixel_at(px_low_z, 64, 32, 32), c2 = pixel_at(px_high_z, 64, 32, 32);
            JAGE_CHECK(c1[2] > 200 && c1[0] < 50 && c2[0] > 200 && c2[2] < 50);
        }
        // Verify PlanarUV == (abs_pos.x, -abs_pos.z) at (256, 0, 256).
        const sg::Graph puv_g = make_terrain_cf_graph(
            "planar-uv",
            "Out = (PlanarUV.x > 200.0 && PlanarUV.x < 312.0 && PlanarUV.y < -200.0 && PlanarUV.y > -312.0) ? float3(0.0, 1.0, 0.0) : float3(1.0, 0.0, 0.0);",
            {{0, "PlanarUV", "vector2", 7}});
        const std::string puv_mat = write_terrain_hook_pair(assets_dir, "planar_uv", puv_g);
        rn::Renderer rnd2(*dev);
        JAGE_CHECK(rnd2.init(error));
        tr::TerrainMaterial tm2;
        tm2.compression = tr::LayerCompression::None;
        tr::TerrainLayer l2; l2.albedo = solid_rgba(32, 128, 128, 128, 255); l2.tile_x = l2.tile_z = 16.0f;
        tm2.layers.push_back(std::move(l2));
        tm2.surface_material = puv_mat;
        tm2.assets_dir = assets_dir;
        auto terr2 = tr::TerrainRenderer::create(rnd2, wt, wg, 1, tm2, error);
        JAGE_CHECK(terr2 != nullptr);
        if (terr2 != nullptr) {
            tr::RenderTile tile;
            JAGE_CHECK(flat_tiles.bake(0, 0, tile, error) && terr2->add(std::move(tile), error));
            tr::detail::Stage stage;
            tr::detail::stage_view(stage, tr::detail::kClearColor, 50.0f, 2000.0f);
            tr::detail::aim(stage, {256, 40, 256}, {256, 0, 256}, {0, 0, -1});
            rn::RenderSettings s = tr::detail::check_settings(64, 64);
            std::vector<std::uint8_t> px;
            JAGE_CHECK(rnd2.render_to_image(stage.world, s, px, error));
            const auto c = pixel_at(px, 64, 32, 32);
            JAGE_CHECK(c[1] > 240 && c[0] < 10 && c[2] < 10);
        }
    }

    // 3. NormalTS, HeightNormal, and Specular (from albedo.a/mean_alpha, fading to 0 at FarBlend == 1, never cm.a).
    {
        const sg::Graph ch_g = make_terrain_cf_graph(
            "channels",
            "Out = float3(saturate(NormalTS.x * 0.5 + 0.5), saturate(HeightNormal.y), saturate(Specular));",
            {{0, "NormalTS", "vector3", 2}, {1, "HeightNormal", "vector3", 3}, {2, "Specular", "float", 4}});
        const std::string ch_mat = write_terrain_hook_pair(assets_dir, "channels", ch_g);
        rn::Renderer rnd(*dev);
        JAGE_CHECK(rnd.init(error));
        tr::TerrainMaterial tm;
        tm.compression = tr::LayerCompression::None;
        tr::TerrainLayer l;
        l.albedo = solid_rgba(32, 128, 128, 128, 64);
        l.normal = solid_rgba(32, 230, 128, 255, 255);
        l.tile_x = l.tile_z = 16.0f;
        tm.layers.push_back(std::move(l));
        tm.colour_map = solid_rgba(32, 200, 50, 50, 255);  // opaque alpha 255 must NOT leak into Specular at far blend
        tm.surface_material = ch_mat;
        tm.assets_dir = assets_dir;
        auto terr = tr::TerrainRenderer::create(rnd, wt, wg, 1, tm, error);
        JAGE_CHECK(terr != nullptr);
        if (terr != nullptr) {
            tr::RenderTile tile;
            JAGE_CHECK(flat_tiles.bake(0, 0, tile, error) && terr->add(std::move(tile), error));
            tr::detail::Stage stage;
            tr::detail::stage_view(stage, tr::detail::kClearColor, 50.0f, 2000.0f);
            tr::detail::aim(stage, {256, 40, 256}, {256, 0, 256}, {0, 0, -1});
            rn::RenderSettings s = tr::detail::check_settings(64, 64);
            std::vector<std::uint8_t> near_px, far_px;
            JAGE_CHECK(rnd.render_to_image(stage.world, s, near_px, error));
            s.terrain_layers = false;  // forces FarBlend == 1.0
            JAGE_CHECK(rnd.render_to_image(stage.world, s, far_px, error));
            const auto nc = pixel_at(near_px, 64, 32, 32), fc = pixel_at(far_px, 64, 32, 32);
            std::printf("    channels near=(%u,%u,%u) far=(%u,%u,%u)\n", nc[0], nc[1], nc[2], fc[0], fc[1], fc[2]);
            // Near: tilted NormalTS.x (~0.8 -> R ~ 242), HeightNormal.y == 1 (G >= 250), Specular ~ 64/255 linear -> sRGB ~ 137.
            // a texture slots class runs the low profile, which reads no layer normal map: its near NormalTS is the far one
            const bool layer_normals = dev->capabilities().binding != r::BindingModel::TextureSlots;
            JAGE_CHECK((layer_normals ? nc[0] > 220 : std::abs(static_cast<int>(nc[0]) - 187) <= 3) && nc[1] >= 250 && nc[2] > 110 && nc[2] < 165);
            // Far: NormalTS == (0,0,1) -> R ~ 187 (sRGB of 0.5), HeightNormal.y == 1 (G >= 250), Specular == 0 (B <= 2, never cm.a).
            JAGE_CHECK((layer_normals ? fc[0] < nc[0] - 20 : std::abs(static_cast<int>(fc[0]) - 187) <= 3) && fc[1] >= 250 && fc[2] <= 2);
        }
    }

    // 4. CustomFunction calling sg_main_light: rendering layer 0x2 filtering + receive_shadows: false toggle.
    {
        sg::Graph ml_g = make_terrain_cf_graph(
            "main-light",
            "float3 lc; float sa;\nfloat3 ld = sg_main_light(PosWS, HeightNormal, lc, sa);\nOut = lc * saturate(dot(HeightNormal, ld)) * sa;",
            {{0, "HeightNormal", "vector3", 3}}, true);
        const std::string mat_recv = write_terrain_hook_pair(assets_dir, "main_light_recv", ml_g);
        ml_g.target.receive_shadows = false;
        const std::string mat_norecv = write_terrain_hook_pair(assets_dir, "main_light_norecv", ml_g);
        auto run_light_case = [&](const std::string& mat_file, std::uint32_t terr_layers, std::uint8_t& center_r, std::uint8_t& edge_r) {
            rn::Renderer rnd(*dev);
            JAGE_CHECK(rnd.init(error));
            tr::TerrainMaterial tm;
            tm.compression = tr::LayerCompression::None;
            tr::TerrainLayer l; l.albedo = solid_rgba(32, 128, 128, 128, 255); l.tile_x = l.tile_z = 16.0f;
            tm.layers.push_back(std::move(l));
            tm.surface_material = mat_file;
            tm.assets_dir = assets_dir;
            auto terr = tr::TerrainRenderer::create(rnd, wt, wg, 1, tm, error);
            JAGE_CHECK(terr != nullptr);
            if (terr == nullptr) return;
            terr->set_rendering_layers(terr_layers);
            tr::RenderTile tile;
            JAGE_CHECK(flat_tiles.bake(0, 0, tile, error) && terr->add(std::move(tile), error));
            tr::detail::Stage stage;
            tr::detail::stage_view(stage, tr::detail::kClearColor, 50.0f, 2000.0f, {0.0f, -1.0f, 0.0f});
            stage.world.get<rn::Light>(stage.sun)->layers = 0x2u;
            stage.world.get<rn::Light>(stage.sun)->shadows = true;
            // Overhead occluder box casting shadow onto (256, 0, 256).
            const std::uint32_t cube = rnd.meshes().add_primitive("hook-shadow-box", rn::make_cube(12.0f));
            const std::uint64_t lit = rnd.create_material("hook-shadow-mat", rn::RuntimeMaterial("Lit"));
            const auto box = stage.world.create<jage::scene::Transform, rn::MeshRenderer>();
            stage.world.get<jage::scene::Transform>(box)->position = {256.0f, 25.0f, 256.0f};
            rn::MeshRenderer* mr = stage.world.get<rn::MeshRenderer>(box);
            mr->mesh.id = 991966u; mr->material.id = lit;
            rnd.bind_mesh(mr->mesh.id, cube);
            tr::detail::aim(stage, {256, 12, 220}, {256, 0, 256});
            rn::RenderSettings s = tr::detail::check_settings(128, 128);
            s.shadows = true;
            std::vector<std::uint8_t> px;
            JAGE_CHECK(rnd.render_to_image(stage.world, s, px, error));
            center_r = pixel_at(px, 128, 64, 64)[0];
            edge_r = pixel_at(px, 128, 8, 64)[0];
        };
        std::uint8_t mask_c = 0, mask_e = 0, lit_c = 0, lit_e = 0, norecv_c = 0, norecv_e = 0;
        run_light_case(mat_recv, 0x1u, mask_c, mask_e);
        run_light_case(mat_recv, 0x2u, lit_c, lit_e);
        run_light_case(mat_norecv, 0x2u, norecv_c, norecv_e);
        std::printf("    sg_main_light: mask0x1=(%u,%u) recv0x2=(%u,%u) norecv0x2=(%u,%u)\n", mask_c, mask_e, lit_c, lit_e, norecv_c, norecv_e);
        JAGE_CHECK(mask_c < 5 && mask_e < 5);
        JAGE_CHECK(lit_e > 150 && lit_c < 50);
        JAGE_CHECK(norecv_e > 150 && norecv_c > 150);
    }

    // 4b. CustomFunction calling sg_light_translucency: clustered lighting, layer 0x2 filtering, receive_shadows: false toggle.
    {
        sg::Graph tl_g = make_terrain_cf_graph(
            "translucency",
            "Out = sg_light_translucency(PosWS, HeightNormal, 0.0, 1.0, 1.0, 0.0, 1.0);",
            {{0, "HeightNormal", "vector3", 3}}, true);
        const std::string mat_recv = write_terrain_hook_pair(assets_dir, "translucency_recv", tl_g);
        tl_g.target.receive_shadows = false;
        const std::string mat_norecv = write_terrain_hook_pair(assets_dir, "translucency_norecv", tl_g);
        auto run_tl_case = [&](const std::string& mat_file, std::uint32_t terr_layers, std::uint8_t& center_r, std::uint8_t& edge_r) {
            rn::Renderer rnd(*dev);
            JAGE_CHECK(rnd.init(error));
            tr::TerrainMaterial tm;
            tm.compression = tr::LayerCompression::None;
            tr::TerrainLayer l; l.albedo = solid_rgba(32, 128, 128, 128, 255); l.tile_x = l.tile_z = 16.0f;
            tm.layers.push_back(std::move(l));
            tm.surface_material = mat_file;
            tm.assets_dir = assets_dir;
            auto terr = tr::TerrainRenderer::create(rnd, wt, wg, 1, tm, error);
            JAGE_CHECK(terr != nullptr);
            if (terr == nullptr) return;
            terr->set_rendering_layers(terr_layers);
            tr::RenderTile tile;
            JAGE_CHECK(flat_tiles.bake(0, 0, tile, error) && terr->add(std::move(tile), error));
            tr::detail::Stage stage;
            // Sun travels toward camera along (0, -0.4, -0.9165) so translucency pass dot(view, -l) is positive; box behind target casts shadow on center.
            tr::detail::stage_view(stage, tr::detail::kClearColor, 50.0f, 2000.0f, {0.0f, -0.4f, -0.916515f});
            stage.world.get<rn::Light>(stage.sun)->layers = 0x2u;
            stage.world.get<rn::Light>(stage.sun)->shadows = true;
            const std::uint32_t cube = rnd.meshes().add_primitive("hook-tl-shadow-box", rn::make_cube(12.0f));
            const std::uint64_t lit = rnd.create_material("hook-tl-shadow-mat", rn::RuntimeMaterial("Lit"));
            const auto box = stage.world.create<jage::scene::Transform, rn::MeshRenderer>();
            stage.world.get<jage::scene::Transform>(box)->position = {256.0f, 8.0f, 274.33f};
            rn::MeshRenderer* mr = stage.world.get<rn::MeshRenderer>(box);
            mr->mesh.id = 991967u; mr->material.id = lit;
            rnd.bind_mesh(mr->mesh.id, cube);
            tr::detail::aim(stage, {256, 12, 220}, {256, 0, 256});
            rn::RenderSettings s = tr::detail::check_settings(128, 128);
            s.shadows = true;
            std::vector<std::uint8_t> px;
            JAGE_CHECK(rnd.render_to_image(stage.world, s, px, error));
            center_r = pixel_at(px, 128, 64, 64)[0];
            edge_r = pixel_at(px, 128, 8, 64)[0];
        };
        std::uint8_t mask_c = 0, mask_e = 0, lit_c = 0, lit_e = 0, norecv_c = 0, norecv_e = 0;
        run_tl_case(mat_recv, 0x1u, mask_c, mask_e);
        run_tl_case(mat_recv, 0x2u, lit_c, lit_e);
        run_tl_case(mat_norecv, 0x2u, norecv_c, norecv_e);
        std::printf("    sg_light_translucency: mask0x1=(%u,%u) recv0x2=(%u,%u) norecv0x2=(%u,%u)\n", mask_c, mask_e, lit_c, lit_e, norecv_c, norecv_e);
        JAGE_CHECK(mask_c < 5 && mask_e < 5);
        JAGE_CHECK(lit_e > 120 && lit_c < 50);
        JAGE_CHECK(norecv_e > 120 && norecv_c > 120);
    }

    // 5. Holes via TerrainGraphHoles and far_r inheritance with FarBlend == 1.0.
    {
        const sg::Graph fb_g = make_terrain_cf_graph(
            "far-blend",
            "Out = float3(FarBlend, 0.0, 1.0 - FarBlend);",
            {{0, "FarBlend", "float", 8}});
        const std::string fb_mat = write_terrain_hook_pair(assets_dir, "far_blend", fb_g);
        rn::Renderer rnd(*dev);
        JAGE_CHECK(rnd.init(error));
        jage::scene::WorldGrid wg2;
        wg2.cell = 512.0; wg2.count_x = 16; wg2.count_z = 16;
        tr::TerrainMaterial tm;
        tm.compression = tr::LayerCompression::None;
        tr::TerrainLayer l; l.albedo = solid_rgba(32, 128, 128, 128, 255); l.tile_x = l.tile_z = 16.0f;
        tm.layers.push_back(std::move(l));
        tm.colour_map = solid_rgba(32, 128, 128, 128, 255);
        tm.surface_material = fb_mat;
        tm.assets_dir = assets_dir;
        auto near_r = tr::TerrainRenderer::create(rnd, wt, wg2, 2, tm, error);
        JAGE_CHECK(near_r != nullptr);
        jage::scene::WorldTerrain ft = wt;
        jage::scene::WorldGrid fg;
        fg.cell = 8192.0; fg.count_x = fg.count_z = 1;
        auto far_r = tr::TerrainRenderer::create(rnd, ft, fg, 1, tr::TerrainMaterial{}, error);
        JAGE_CHECK(far_r != nullptr && near_r != nullptr && far_r->set_far(*near_r, error));
        if (near_r != nullptr && far_r != nullptr) {
            // Near tile (0, 0) with a 24x24 hole around (256, 256).
            tr::WorldTiles cut_tiles;
            JAGE_CHECK(cut_tiles.open_function(wt, wg2, &flat_zero, nullptr, error));
            cut_tiles.set_quads([](std::int64_t qx, std::int64_t qz, const void*) -> std::uint8_t {
                return (qx >= 244 && qx < 268 && qz >= 244 && qz < 268) ? tr::kCutQuad : 0u;
            }, nullptr);
            tr::RenderTile nt;
            JAGE_CHECK(cut_tiles.bake(0, 0, nt, error) && near_r->add(std::move(nt), error));
            // Far tile covering the whole 16x16 grid (near tile (1, 0) is absent -> drawn by far_r).
            std::vector<std::uint16_t> fcodes(515u * 515u, 0);
            std::vector<std::uint8_t> fquads(514u * 514u, 0);
            tr::RenderTile ftile;
            JAGE_CHECK(tr::tile_from_codes(ft, 0, 0, fcodes, 1, fquads, ftile, error) && far_r->add(std::move(ftile), error));
            tr::detail::Stage stage;
            tr::detail::stage_view(stage, tr::detail::kClearColor, 50.0f, 8000.0f);
            rn::RenderSettings s = tr::detail::check_settings(64, 64);
            std::vector<std::uint8_t> px_hole, px_near, px_far;
            // Looking straight down into the cut hole -> magenta clear colour, hole_draws > 0.
            tr::detail::aim(stage, {256, 20, 256}, {256, 0, 256}, {0, 0, -1});
            JAGE_CHECK(rnd.render_to_image(stage.world, s, px_hole, error));
            const auto hc = pixel_at(px_hole, 64, 32, 32);
            JAGE_CHECK(hc[0] == 255 && hc[1] == 0 && hc[2] == 255 && near_r->stats().hole_draws > 0u);
            // Looking at uncut near ground -> blue (FarBlend == 0).
            tr::detail::aim(stage, {128, 30, 128}, {128, 0, 128}, {0, 0, -1});
            JAGE_CHECK(rnd.render_to_image(stage.world, s, px_near, error));
            const auto nc = pixel_at(px_near, 64, 32, 32);
            JAGE_CHECK(nc[2] > 200 && nc[0] < 30);
            // Looking at chunk (1, 0) drawn by far_r -> red (FarBlend == 1.0 inherited through set_far).
            tr::detail::aim(stage, {768, 60, 256}, {768, 0, 256}, {0, 0, -1});
            JAGE_CHECK(rnd.render_to_image(stage.world, s, px_far, error));
            const auto fc = pixel_at(px_far, 64, 32, 32);
            JAGE_CHECK(fc[0] > 200 && fc[2] < 30);
        }
    }

    // 6. Low-profile draw with fixture graph (Texture2D + Global + sg_main_light) succeeds with 0 GPU errors.
    if (!rn::runs_low_profile(dev->capabilities().backend)) {
        std::printf("%s", rn::kLowProfileSkipped);
    } else {
        const std::string previous_profile = jage::shaders::default_profile();
        struct RestoreProfile { std::string p; ~RestoreProfile() { jage::shaders::set_default_profile(p); } } restore_profile{previous_profile};
        jage::shaders::set_default_profile("low");
        rn::Renderer rnd(*dev);
        JAGE_CHECK(rnd.init(error));
        tr::TerrainMaterial tm;
        tm.layers = tr::synthetic_layers(4, 32);
        tm.normal_maps = false;
        tm.surface_material = "terrain_hook_unlit.material.json";
        tm.assets_dir = JAGE_TERRAIN_FIXTURES;
        auto terr = tr::TerrainRenderer::create(rnd, wt, wg, 1, tm, error);
        JAGE_CHECK(terr != nullptr);
        if (terr != nullptr) {
            tr::RenderTile tile;
            JAGE_CHECK(flat_tiles.bake(0, 0, tile, error) && terr->add(std::move(tile), error));
            tr::detail::Stage stage;
            tr::detail::stage_view(stage, tr::detail::kClearColor, 50.0f, 2000.0f);
            tr::detail::aim(stage, {256, 40, 256}, {256, 0, 256}, {0, 0, -1});
            rn::RenderSettings s = tr::detail::check_settings(64, 64);
            std::vector<std::string> issues;
            rn::render_settings_from_json(rn::renderer_profile_defaults("low"), s, issues);
            s.width = 64; s.height = 64; s.post = false;
            std::vector<std::uint8_t> px;
            JAGE_CHECK(rnd.render_to_image(stage.world, s, px, error));
            const auto c = pixel_at(px, 64, 32, 32);
            JAGE_CHECK(!(c[0] == 255 && c[1] == 0 && c[2] == 255) && dev->gpu_errors() == 0);
        }
    }
}

JAGE_TEST(surface_hook, unorm_layers_colour_map_and_surface_hook_combined_match_reference) {
    auto dev = jage::test::create_native_device("terrain-combined-unorm-hook");
    if (!dev) return;
    namespace p = jage::platform;
    namespace sg = jage::shadergraph;
    namespace as = jage::assets;
    const jage::test::TempDir dir_tmp("terrain-combined-unorm-hook-assets", true);
    const std::string& root = dir_tmp.path();
    std::string error;

    // 1x2 flat world (x in [0,512], z in [0,1024]) with UNORM 128 grey layer, external RGBA8Unorm colour map, and Unlit TerrainSurface graph.
    jage::scene::WorldTerrain wt;
    wt.set = true; wt.samples = 129; wt.base = -10.0; wt.quantum = 1.0 / 1024.0; wt.layers = {"l0"};
    jage::scene::WorldGrid wg;
    wg.cell = 512.0; wg.count_x = 1; wg.count_z = 2;
    tr::WorldTiles tiles;
    JAGE_CHECK(tiles.open_function(wt, wg, &flat_zero_height, nullptr, error));
    tiles.set_quads(&constant_layer0_quad, nullptr);

    // Layer 0 PNG: uniform 128 grey (UNORM 128/255 = 0.502; double-linearized sRGB fallback drops 128 -> 55).
    const as::Image grey128 = solid_rgba(32, 128, 128, 128, 255);
    JAGE_CHECK(p::write_file(p::join(root, "layer0.png"), as::encode_png(grey128)));

    // External RGBA8Unorm colour map PNG: near band (z < 512, rows 0..31) warm red (220,60,40), far band (z >= 512, rows 32..63) cyan-blue (40,180,220).
    as::Image cmap;
    cmap.width = 64; cmap.height = 64; cmap.format = as::PixelFormat::RGBA8;
    cmap.pixels.resize(64u * 64u * 4u);
    for (std::uint32_t y = 0; y < 64; ++y)
        for (std::uint32_t x = 0; x < 64; ++x) {
            const std::size_t o = (static_cast<std::size_t>(y) * 64u + x) * 4u;
            const bool far_band = y >= 32u;
            cmap.pixels[o + 0] = far_band ? 40 : 220;
            cmap.pixels[o + 1] = far_band ? 180 : 60;
            cmap.pixels[o + 2] = far_band ? 220 : 40;
            cmap.pixels[o + 3] = 255;
        }
    JAGE_CHECK(p::write_file(p::join(root, "far_cmap.png"), as::encode_png(cmap)));

    // Project Unlit TerrainSurface graph: linearizes UNORM Albedo from gamma space, and marks PlanarUV.x > 340 with a graph-only green strip.
    const std::string body =
        "float3 lin = select(Albedo <= 0.04045, Albedo / 12.92, pow(max((Albedo + 0.055) / 1.055, 0.0), 2.4));\n"
        "Out = (PlanarUV.x > 340.0) ? float3(0.05, 0.85, 0.15) : lin;";
    const sg::Graph g = make_terrain_cf_graph(
        "combined-unorm-hook", body,
        {{0, "Albedo", "vector3", 0}, {1, "PlanarUV", "vector2", 7}});
    const std::string mat_file = write_terrain_hook_pair(root, "combined_unorm_hook", g);

    const std::string layers_json = p::join(root, "layers.json");
    JAGE_CHECK(p::write_text(layers_json,
                             "{\"srgb\":false,\"compression\":\"none\",\"colour_map\":\"far_cmap.png\",\"colour_map_srgb\":false,"
                             "\"surface_material\":\"" + mat_file + "\","
                             "\"layers\":[{\"index\":0,\"albedo\":\"layer0.png\",\"tile_x\":16,\"tile_z\":16}]}"));

    const auto render_combined = [&](bool low_profile, std::vector<std::uint8_t>& px) -> bool {
        const std::string previous_profile = jage::shaders::default_profile();
        struct RestoreProfile { std::string p; ~RestoreProfile() { jage::shaders::set_default_profile(p); } } restore_profile{previous_profile};
        if (low_profile) jage::shaders::set_default_profile("low");

        rn::Renderer rnd(*dev);
        if (!rnd.init(error)) return false;
        tr::TerrainMaterial tm;
        if (!tr::load_layer_table(layers_json, tm, error)) return false;
        if (!tr::read_layer_table_surface_material(layers_json, tm.surface_material, error)) return false;
        tm.assets_dir = root;
        if (low_profile) tm.normal_maps = false;
        auto terr = tr::TerrainRenderer::create(rnd, wt, wg, 2, tm, error);
        if (terr == nullptr) return false;
        for (std::uint32_t cz = 0; cz < 2; ++cz) {
            tr::RenderTile tile;
            if (!tiles.bake(0, cz, tile, error) || !terr->add(std::move(tile), error)) return false;
        }
        tr::detail::Stage stage;
        tr::detail::stage_view(stage, tr::detail::kClearColor, 50.0f, 3000.0f);
        tr::detail::aim(stage, {256.0f, 45.0f, 140.0f}, {256.0f, 0.0f, 560.0f}, {0.0f, 1.0f, 0.0f});
        rn::RenderSettings s = tr::detail::check_settings(320, 180);
        if (low_profile) {
            std::vector<std::string> issues;
            rn::render_settings_from_json(rn::renderer_profile_defaults("low"), s, issues);
            s.width = 320; s.height = 180; s.post = false;
        }
        s.shadows = false;
        s.terrain_layers = true;
        s.terrain_normal_maps = false;
        s.terrain_colour_distance = 260.0f;
        stage.world.advance_tick();
        for (int f = 0; f < 2; ++f) if (!rnd.render_to_image(stage.world, s, px, error)) return false;
        return dev->gpu_errors() == 0;
    };

    const auto check_pixels = [](const char* tag, const std::vector<std::uint8_t>& px) {
        // Looking toward +z: screen right is -x (PlanarUV.x < 340) and screen left is +x (PlanarUV.x > 340).
        // Near ground (dist < 160 m, x < 340): UNORM 128 grey reads ~128 (not 55 from sRGB double-decode).
        const auto near_px = pixel_at(px, 320, 200, 168);
        // Far ground (dist > 400 m, z > 512, x < 340): external RGBA8Unorm far band reads ~(40, 180, 220).
        const auto far_px = pixel_at(px, 320, 200, 88);
        // Left strip (PlanarUV.x > 340): graph-only green marker ~(63, 237, 108).
        const auto graph_px = pixel_at(px, 320, 32, 130);
        std::printf("    combined [%s]: near=(%u,%u,%u) far=(%u,%u,%u) graph=(%u,%u,%u)\n", tag,
                    near_px[0], near_px[1], near_px[2], far_px[0], far_px[1], far_px[2], graph_px[0], graph_px[1], graph_px[2]);
        JAGE_CHECK(std::abs(static_cast<int>(near_px[0]) - 128) <= 2 &&
                   std::abs(static_cast<int>(near_px[1]) - 128) <= 2 &&
                   std::abs(static_cast<int>(near_px[2]) - 128) <= 2);
        JAGE_CHECK(std::abs(static_cast<int>(far_px[0]) - 40) <= 3 &&
                   std::abs(static_cast<int>(far_px[1]) - 180) <= 3 &&
                   std::abs(static_cast<int>(far_px[2]) - 220) <= 3);
        JAGE_CHECK(graph_px[0] < 90 && graph_px[1] > 220 && graph_px[2] > 80 && graph_px[2] < 140);
    };

    // Desktop profile: check pixel assertions and per-backend reference image.
    std::vector<std::uint8_t> desktop_px;
    JAGE_CHECK(render_combined(false, desktop_px));
    if (!desktop_px.empty()) {
        check_pixels("desktop", desktop_px);
        const r::Backend backend = dev->capabilities().backend;
        const std::string file = std::string(JAGE_TERRAIN_REFS) + "/terrain-combined-unorm-hook.rgba";
        std::vector<std::uint8_t> ref;
        if (backend == r::Backend::Metal) {
            if (jage::test::load_reference(file, desktop_px, ref, true)) {
                const std::size_t off = r::compare_reference(desktop_px, ref, 1);
                if (off != 0) jage::test::keep_actual(file, desktop_px);
                JAGE_CHECK(off == 0u);
            }
        } else if (jage::test::read_reference(file, ref)) {
            JAGE_CHECK(ref.size() == desktop_px.size());
            const std::span<const std::uint8_t> frame(desktop_px), metal(ref);
            std::size_t off = 0;
            for (std::size_t idx = 0; idx + 4 <= std::min(frame.size(), metal.size()); idx += 4)
                off += r::compare_reference(frame.subspan(idx, 4), metal.subspan(idx, 4), 2) != 0 ? 1u : 0u;
            if (off * 200 > desktop_px.size() / 4) jage::test::keep_actual(file, desktop_px);
            JAGE_CHECK(off * 200 <= desktop_px.size() / 4);
        }
    }

    // Low profile: same combined world under JAGE_PROFILE_LOW with zero GPU errors.
    if (!rn::runs_low_profile(dev->capabilities().backend)) {
        std::printf("%s", rn::kLowProfileSkipped);
    } else {
        std::vector<std::uint8_t> low_px;
        JAGE_CHECK(render_combined(true, low_px));
        if (!low_px.empty()) check_pixels("low", low_px);
    }
}

// Lit terrain-domain graph with a 3D texture (.texture asset) and a 2D detail map: renders on GL (gl31, gl30) matching Metal's low profile,
// fits the full 14-unit forward pass (8 2D / 4 array / 1 cube / 1 3D), and also runs with an extra graph Texture2DArray (7 / 5 / 1 / 1).
JAGE_TEST(surface_hook, terrain_domain_graph_with_3d_texture_compiles_and_matches_metal_on_the_gl_classes) {
    namespace p = jage::platform;
    namespace sg = jage::shadergraph;
    namespace as = jage::assets;
    namespace j = jage::core::json;

    const jage::test::TempDir dir_tmp("terrain-surface-3d-assets", true);
    const std::string& root = dir_tmp.path();
    std::string error;

    // 8x8x8 linear 3D colour tint volume across (x, y, z) saved as a .texture asset
    as::TextureFile vol_tf;
    vol_tf.kind = as::TextureFile::Kind::Texture3D;
    vol_tf.width = vol_tf.height = vol_tf.depth = 8;
    vol_tf.srgb = false;
    vol_tf.rgba8.resize(8u * 8u * 8u * 4u);
    for (std::uint32_t z = 0; z < 8; ++z)
        for (std::uint32_t y = 0; y < 8; ++y)
            for (std::uint32_t x = 0; x < 8; ++x) {
                const std::size_t o = (static_cast<std::size_t>(z) * 64u + static_cast<std::size_t>(y) * 8u + x) * 4u;
                vol_tf.rgba8[o + 0] = static_cast<std::uint8_t>(96u + x * 22u);
                vol_tf.rgba8[o + 1] = static_cast<std::uint8_t>(96u + y * 22u);
                vol_tf.rgba8[o + 2] = static_cast<std::uint8_t>(96u + z * 22u);
                vol_tf.rgba8[o + 3] = 255u;
            }
    std::vector<std::uint8_t> vol_bytes;
    JAGE_CHECK(as::serialize_texture_file(vol_tf, vol_bytes, error));
    JAGE_CHECK(p::write_file(p::join(root, "tint_volume.texture"), vol_bytes));

    // 32x32 2D detail modulation map saved as a PNG
    as::Image detail;
    detail.width = detail.height = 32;
    detail.format = as::PixelFormat::RGBA8;
    detail.pixels.resize(32u * 32u * 4u);
    for (std::uint32_t y = 0; y < 32; ++y)
        for (std::uint32_t x = 0; x < 32; ++x) {
            const std::size_t o = (static_cast<std::size_t>(y) * 32u + x) * 4u;
            const bool hi = ((x / 8u) + (y / 8u)) % 2u == 0u;
            detail.pixels[o + 0] = hi ? 245 : 210;
            detail.pixels[o + 1] = hi ? 235 : 200;
            detail.pixels[o + 2] = hi ? 225 : 190;
            detail.pixels[o + 3] = 255;
        }
    JAGE_CHECK(p::write_file(p::join(root, "detail.png"), as::encode_png(detail)));

    auto make_terrain_vol_graph = [&](bool with_extra_array, std::string& out_mat_file) {
        sg::Graph g = sg::new_graph(with_extra_array ? "terrain-lit-3d-arr" : "terrain-lit-3d", sg::TargetMaterial::Lit);
        std::string ts, pos, scale_v, mul_pos, p3, pn3, s3, p2, pn2, s2, uv_mul, m1, m2, final_col;
        JAGE_CHECK(sg::add_node(g, "TerrainSurface", 0, 0, j::Value(j::Object{}), ts, error));
        { j::Object s; s.emplace_back("space", j::Value("world")); JAGE_CHECK(sg::add_node(g, "Position", 0, 0, j::Value(std::move(s)), pos, error)); }
        JAGE_CHECK(sg::add_node(g, "Multiply", 0, 0, j::Value(j::Object{}), mul_pos, error));
        JAGE_CHECK(sg::connect(g, pos, 0, mul_pos, 0, error));
        {
            j::Array sc;
            sc.push_back(sg::float_value(1.0f / 1024.0f));
            sc.push_back(sg::float_value(1.0f / 64.0f));
            sc.push_back(sg::float_value(1.0f / 1024.0f));
            JAGE_CHECK(sg::set_input(g, mul_pos, 1, j::Value(std::move(sc)), error));
        }
        JAGE_CHECK(sg::add_property(g, "texture3d", "TintVolume", "_TintVolume", p3, error));
        { j::Object s; s.emplace_back("property", j::Value(p3)); JAGE_CHECK(sg::add_node(g, "Property", 0, 0, j::Value(std::move(s)), pn3, error)); }
        JAGE_CHECK(sg::add_node(g, "SampleTexture3D", 0, 0, j::Value(j::Object{}), s3, error));
        JAGE_CHECK(sg::connect(g, pn3, 0, s3, 1, error) && sg::connect(g, mul_pos, 2, s3, 2, error));

        JAGE_CHECK(sg::add_property(g, "texture2d", "DetailMap", "_DetailMap", p2, error));
        { j::Object s; s.emplace_back("property", j::Value(p2)); JAGE_CHECK(sg::add_node(g, "Property", 0, 0, j::Value(std::move(s)), pn2, error)); }
        JAGE_CHECK(sg::add_node(g, "Multiply", 0, 0, j::Value(j::Object{}), uv_mul, error));
        JAGE_CHECK(sg::connect(g, ts, 7, uv_mul, 0, error));
        {
            j::Array sc;
            sc.push_back(sg::float_value(1.0f / 64.0f));
            sc.push_back(sg::float_value(1.0f / 64.0f));
            JAGE_CHECK(sg::set_input(g, uv_mul, 1, j::Value(std::move(sc)), error));
        }
        JAGE_CHECK(sg::add_node(g, "SampleTexture2D", 0, 0, j::Value(j::Object{}), s2, error));
        JAGE_CHECK(sg::connect(g, pn2, 0, s2, 1, error) && sg::connect(g, uv_mul, 2, s2, 2, error));

        JAGE_CHECK(sg::add_node(g, "Multiply", 0, 0, j::Value(j::Object{}), m1, error));
        JAGE_CHECK(sg::connect(g, ts, 0, m1, 0, error) && sg::connect(g, s3, 0, m1, 1, error));
        JAGE_CHECK(sg::add_node(g, "Multiply", 0, 0, j::Value(j::Object{}), m2, error));
        JAGE_CHECK(sg::connect(g, m1, 2, m2, 0, error) && sg::connect(g, s2, 0, m2, 1, error));
        final_col = m2;

        if (with_extra_array) {
            std::string pa, pna, sa, m3;
            JAGE_CHECK(sg::add_property(g, "texture2d_array", "ExtraArray", "_ExtraArray", pa, error));
            { j::Object s; s.emplace_back("property", j::Value(pa)); JAGE_CHECK(sg::add_node(g, "Property", 0, 0, j::Value(std::move(s)), pna, error)); }
            JAGE_CHECK(sg::add_node(g, "SampleTexture2DArray", 0, 0, j::Value(j::Object{}), sa, error));
            JAGE_CHECK(sg::connect(g, pna, 0, sa, 1, error) && sg::connect(g, uv_mul, 2, sa, 2, error));
            JAGE_CHECK(sg::add_node(g, "Multiply", 0, 0, j::Value(j::Object{}), m3, error));
            JAGE_CHECK(sg::connect(g, m2, 2, m3, 0, error) && sg::connect(g, sa, 0, m3, 1, error));
            final_col = m3;
        }

        for (const std::string& b : g.fragment_blocks) {
            const std::string desc = g.find_node(b)->setting("descriptor");
            if (desc == "SurfaceDescription.BaseColor") JAGE_CHECK(sg::connect(g, final_col, 2, b, 0, error));
            else if (desc == "SurfaceDescription.Smoothness") JAGE_CHECK(sg::connect(g, ts, 5, b, 0, error));
            else if (desc == "SurfaceDescription.Metallic") JAGE_CHECK(sg::connect(g, ts, 6, b, 0, error));
        }

        const std::string stem = with_extra_array ? "terrain_lit_3d_arr" : "terrain_lit_3d";
        const std::string gfile = stem + ".shadergraph.json", mfile = stem + ".material.json";
        JAGE_CHECK(p::write_text(p::join(root, gfile), g.write()));
        j::Object texs;
        texs.emplace_back("_TintVolume", j::Value("tint_volume.texture"));
        texs.emplace_back("_DetailMap", j::Value("detail.png"));
        if (with_extra_array) texs.emplace_back("_ExtraArray", j::Value("extra-array"));
        j::Object mat;
        mat.emplace_back("shader", j::Value("ShaderGraph"));
        mat.emplace_back("graph", j::Value(gfile));
        mat.emplace_back("properties", j::Value(j::Object{}));
        mat.emplace_back("textures", j::Value(std::move(texs)));
        JAGE_CHECK(p::write_text(p::join(root, mfile), j::write(j::Value(std::move(mat)))));
        out_mat_file = mfile;
    };

    std::string mat_3d, mat_3d_arr;
    make_terrain_vol_graph(false, mat_3d);
    make_terrain_vol_graph(true, mat_3d_arr);

    tr::WorldTiles tiles;
    JAGE_CHECK(tiles.open_synthetic(2, 2, 512, 513, 1, error, 8));

    struct DiagCapture {
        std::mutex lock;
        std::vector<std::string> errors;
        std::vector<std::string> warnings;
        DiagCapture() { jage::core::set_diagnostic_listener(&on_diag, this, nullptr); }
        ~DiagCapture() { jage::core::set_diagnostic_listener(nullptr, nullptr, nullptr); }
        static void on_diag(const jage::core::Diagnostic& d, void* user, void*) {
            auto* self = static_cast<DiagCapture*>(user);
            const std::lock_guard g(self->lock);
            if (d.severity >= jage::core::Severity::Error && (d.subsystem == "rhi" || d.subsystem == "renderer" || d.subsystem == "terrain"))
                self->errors.push_back(std::string(d.subsystem) + ": " + std::string(d.message));
            else if (d.severity == jage::core::Severity::Warning && d.subsystem == "renderer" && d.message.find("terrain surface material") != std::string_view::npos)
                self->warnings.push_back(std::string(d.message));
        }
    };

    const auto render_case = [&](r::Device& dev, const char* tag, bool force_low_profile, std::vector<std::uint8_t>& out_twin) {
        const std::string previous = jage::shaders::default_profile();
        struct RestoreProfile { std::string p; ~RestoreProfile() { jage::shaders::set_default_profile(p); } } restore{previous};
        if (force_low_profile) jage::shaders::set_default_profile("low");

        DiagCapture diag;
        rn::Renderer rnd(dev);
        error.clear();
        const bool init_ok = rnd.init(error);
        JAGE_CHECK(init_ok);
        if (!init_ok) { std::printf("    [%s] init: %s\n", tag, error.c_str()); return; }

        tr::TerrainMaterial m;
        m.layers = tr::synthetic_layers(8, 64);
        JAGE_CHECK(tr::bake_colour_map(tiles, m, (tiles.terrain().samples - 1) / 16, m.colour_map, error));
        m.surface_material = mat_3d;
        m.assets_dir = root;
        auto terr = tr::TerrainRenderer::create(rnd, tiles.terrain(), tiles.grid(), 4, m, error);
        JAGE_CHECK(terr != nullptr);
        if (terr == nullptr) { std::printf("    [%s] create: %s\n", tag, error.c_str()); return; }
        for (std::uint32_t cz = 0; cz < 2; ++cz)
            for (std::uint32_t cx = 0; cx < 2; ++cx) {
                tr::RenderTile t;
                JAGE_CHECK(tiles.bake(cx, cz, t, error) && terr->add(std::move(t), error));
            }

        // 1) Twin-view reference frame (320x180, 8 layers + colour map + 3D volume + 2D detail)
        tr::detail::Stage stage;
        tr::detail::stage_view(stage, jage::schema::Color{0.35f, 0.45f, 0.6f, 1}, 40.0f, 3000.0f);
        tr::detail::aim(stage, {250, 170, 260}, {560, 20, 540});
        rn::RenderSettings s = tr::detail::check_settings(320, 180);
        s.msaa = 4;
        s.shadow_distance = 900;
        s.terrain_colour_distance = 600;
        for (int f = 0; f < 2; ++f) JAGE_CHECK(rnd.render_to_image(stage.world, s, out_twin, error));

        // 2) Full 14-unit stress: add a skybox and a shadow-casting local light so forward-opaque declares 7 2D textures + 1 material 2D = 8 2D + 4 array + 1 cube + 1 3D
        const jage::ecs::Entity env_ent = stage.world.create<rn::Environment>();
        if (auto* env = stage.world.get<rn::Environment>(env_ent)) {
            rnd.bind_skybox(0x51F024930001ull, rn::default_sky());
            env->skybox = jage::schema::AssetRef<rn::MaterialAssetTag>{0x51F024930001ull};
            stage.world.get<rn::Camera>(stage.camera)->clear_flags = rn::CameraClearFlags::Skybox;
        }
        const jage::ecs::Entity spot_ent = stage.world.create<jage::scene::Transform, rn::Light>();
        if (auto* st = stage.world.get<jage::scene::Transform>(spot_ent)) {
            st->position = {450.0f, 90.0f, 450.0f};
            st->rotation = tr::detail::look(tr::detail::unit({0.0f, -1.0f, 0.0f}), {0.0f, 0.0f, 1.0f});
        }
        if (auto* sl = stage.world.get<rn::Light>(spot_ent)) {
            sl->kind = rn::LightKind::Spot;
            sl->color = {1.0f, 0.9f, 0.7f, 1.0f};
            rn::set_reference_intensity(*sl, 4000.0f);
            sl->range = 250.0f;
            sl->spot_angle = 60.0f;
            sl->spot_blend = 0.2f;
            sl->shadows = true;
        }
        rn::RenderSettings stress_s = tr::detail::check_settings(64, 64);
        stress_s.shadow_distance = 900;
        stress_s.terrain_colour_distance = 600;
        stress_s.contact_shadows = rn::ContactShadowsTier::Off;
        std::vector<std::uint8_t> stress_px;
        stage.world.advance_tick();
        for (int f = 0; f < 2; ++f) JAGE_CHECK(rnd.render_to_image(stage.world, stress_s, stress_px, error));
        const auto stress_ground = pixel_at(stress_px, 64, 32, 52);
        std::printf("    [%s] 14-unit stress ground=(%u,%u,%u)\n", tag, stress_ground[0], stress_ground[1], stress_ground[2]);
        JAGE_CHECK(stress_ground[0] != 0 || stress_ground[1] != 0 || stress_ground[2] != 0);

        // 3) Extra graph Texture2DArray beside the 4 terrain arrays + 1 Texture3D (7 2D / 5 array / 1 cube / 1 3D)
        {
            rn::Renderer rnd_arr(dev);
            JAGE_CHECK(rnd_arr.init(error));
            const as::Image arr_slice = solid_rgba(16, 220, 240, 200, 255);
            const as::Image arr_imgs[] = {arr_slice};
            JAGE_CHECK(rnd_arr.textures().add_array("extra-array", arr_imgs, true) != 0);
            tr::TerrainMaterial ma;
            ma.layers = tr::synthetic_layers(8, 32);
            JAGE_CHECK(tr::bake_colour_map(tiles, ma, (tiles.terrain().samples - 1) / 16, ma.colour_map, error));
            ma.surface_material = mat_3d_arr;
            ma.assets_dir = root;
            auto terr_arr = tr::TerrainRenderer::create(rnd_arr, tiles.terrain(), tiles.grid(), 4, ma, error);
            JAGE_CHECK(terr_arr != nullptr);
            if (terr_arr != nullptr) {
                for (std::uint32_t cz = 0; cz < 2; ++cz)
                    for (std::uint32_t cx = 0; cx < 2; ++cx) {
                        tr::RenderTile t;
                        JAGE_CHECK(tiles.bake(cx, cz, t, error) && terr_arr->add(std::move(t), error));
                    }
                tr::detail::Stage st_arr;
                tr::detail::stage_view(st_arr, tr::detail::kClearColor, 40.0f, 3000.0f);
                tr::detail::aim(st_arr, {250, 170, 260}, {560, 20, 540});
                rn::RenderSettings sa = tr::detail::check_settings(64, 64);
                sa.shadow_distance = 900;
                sa.terrain_colour_distance = 600;
                std::vector<std::uint8_t> arr_px;
                for (int f = 0; f < 2; ++f) JAGE_CHECK(rnd_arr.render_to_image(st_arr.world, sa, arr_px, error));
                const auto ag = pixel_at(arr_px, 64, 32, 52);
                std::printf("    [%s] 5-array+3D ground=(%u,%u,%u)\n", tag, ag[0], ag[1], ag[2]);
                JAGE_CHECK(!(ag[0] == 255 && ag[1] == 0 && ag[2] == 255));
            }
        }

        for (const std::string& e : diag.errors) std::printf("    [%s] error: %s\n", tag, e.c_str());
        for (const std::string& w : diag.warnings) std::printf("    [%s] warning: %s\n", tag, w.c_str());
        JAGE_CHECK(diag.errors.empty());
        JAGE_CHECK(diag.warnings.empty());
        JAGE_CHECK(dev.gpu_errors() == 0);
    };

    const std::string ref_file = std::string(JAGE_TERRAIN_REFS) + "/terrain-surface-3d-low.rgba";
    auto native = jage::test::create_native_device("terrain-surface-3d");
    if (!native) return;
    const bool native_slots = native->capabilities().binding == r::BindingModel::TextureSlots;
    const r::Backend native_backend = native->capabilities().backend;

    if (native_backend == r::Backend::Metal) {
        std::vector<std::uint8_t> metal_low;
        render_case(*native, "metal-low", true, metal_low);
        // Verify the 3D volume actually tinted the frame (not the white fallback) by sampling near/mid/far pixels
        JAGE_CHECK(metal_low.size() == 320u * 180u * 4u);
        std::vector<std::uint8_t> ref;
        if (jage::test::load_reference(ref_file, metal_low, ref, true)) {
            std::size_t over_one = 0, over_two = 0;
            const bool matches = painted_twin_matches_on_metal(metal_low, ref, over_one, over_two);
            std::printf("    [metal-low] %zu pixels more than one level off the reference, %zu more than two\n", over_one, over_two);
            if (!matches) jage::test::keep_actual(ref_file, metal_low);
            JAGE_CHECK(matches);
        }
    } else if (native_slots) {
        std::vector<std::uint8_t> gl_frame;
        render_case(*native, "slots-native", false, gl_frame);
        std::vector<std::uint8_t> ref;
        if (jage::test::read_reference(ref_file, ref)) {
            JAGE_CHECK(ref.size() == gl_frame.size());
            const TwinDistance d = twin_distance(gl_frame, ref);
            std::printf("    [slots-native] against Metal low: %zu of %zu pixels > %d levels off (limit %zu), mean %.3f (limit %.3f), largest %d\n",
                        d.over, gl_frame.size() / 4, kSlotsTwinLevels, gl_frame.size() / 4 / kSlotsTwinShare, d.mean, kSlotsTwinMean, d.largest);
            const bool matches = d.over * kSlotsTwinShare <= gl_frame.size() / 4 && d.mean <= kSlotsTwinMean;
            if (!matches) jage::test::keep_actual(ref_file, gl_frame);
            JAGE_CHECK(matches);
        }
    }

    // On any host with an OpenGL ES 3 driver (llvmpipe), test both gl31 and gl30 directly against Metal's low-profile reference
    if (!native_slots) {
        for (const auto& [cls, name] : {std::pair{r::DeviceClass::Gl31, "gl31"}, std::pair{r::DeviceClass::Gl30, "gl30"}}) {
            auto gdev = jage::test::create_gles_device(cls, "terrain-domain graph with 3D texture");
            if (!gdev) continue;
            std::vector<std::uint8_t> gl_frame;
            render_case(*gdev, name, false, gl_frame);
            std::vector<std::uint8_t> ref;
            if (jage::test::read_reference(ref_file, ref)) {
                JAGE_CHECK(ref.size() == gl_frame.size());
                const TwinDistance d = twin_distance(gl_frame, ref);
                std::printf("    [%s] against Metal low: %zu of %zu pixels > %d levels off (limit %zu), mean %.3f (limit %.3f), largest %d\n",
                            name, d.over, gl_frame.size() / 4, kSlotsTwinLevels, gl_frame.size() / 4 / kSlotsTwinShare, d.mean, kSlotsTwinMean, d.largest);
                const bool matches = d.over * kSlotsTwinShare <= gl_frame.size() / 4 && d.mean <= kSlotsTwinMean;
                if (!matches) jage::test::keep_actual(ref_file, gl_frame);
                JAGE_CHECK(matches);
            }
        }
    }
}

// The pack of a world with a stochastic terrain holds a sampling graph's stages with the ground's cells and without, any other world's the plain ones alone.
JAGE_TEST(surface_hook_census, a_sampling_graph_is_asked_in_both_forms_beside_a_stochastic_terrain_and_plain_beside_another) {
    auto dev = jage::test::create_native_device("terrain-sample-census");
    if (!dev || dev->capabilities().binding == r::BindingModel::TextureSlots) return;
    namespace p = jage::platform;
    namespace sh = jage::shaders;
    namespace j = jage::core::json;
    constexpr std::string_view kCells = ";JAGE_TERRAIN_SAMPLE_CELLS=1;";
    const jage::test::TempDir tmp("terrain-sample-census", true);
    const std::string log = p::join(tmp.path(), "requests.txt");
    std::string error, text;
    j::Value look;
    j::ParseError bad;
    JAGE_CHECK(p::read_text(p::join(JAGE_TERRAIN_FIXTURES, "terrain_at_position_unlit.material.json"), text) && j::parse(text, look, bad));
    jage::scene::WorldTerrain wt;
    wt.set = true; wt.samples = 129; wt.quantum = 1.0 / 1024.0; wt.layers = {"l0", "l1"};
    jage::scene::WorldGrid wg;
    wg.cell = 128.0; wg.count_x = wg.count_z = 1;
    for (const bool stochastic : {false, true}) {
        rn::Renderer rnd(*dev);
        JAGE_CHECK(rnd.init(error));
        std::vector<std::string> issues;
        const std::uint32_t mesh = rn::load_graph_material(rnd.materials(), rnd.textures(), "terrain-test/census-look", look, JAGE_TERRAIN_FIXTURES, {}, issues);
        const rn::MaterialStore::GraphShader* graph = rnd.materials().graph_shader(rnd.materials().shader_of(mesh));
        tr::TerrainMaterial tm;
        tm.layers = tr::synthetic_layers(2, 32);
        tm.compression = tr::LayerCompression::None;
        tm.stochastic.enabled = stochastic;
        const auto ground = tr::TerrainRenderer::create(rnd, wt, wg, 1, tm, error);
        JAGE_CHECK(issues.empty() && graph != nullptr && ground != nullptr);
        if (graph == nullptr || ground == nullptr) return;
        const std::string file(p::file_name(graph->source_path));
        sh::set_request_log(log);
        JAGE_CHECK(rnd.census(tr::detail::check_settings(32, 32), rn::ShaderCensus{}) > 0u);
        sh::set_request_log("");
        std::set<std::string> plain, cells;
        JAGE_CHECK(p::read_text(log, text));
        for (std::size_t at = 0, end = 0; at < text.size(); at = end + 1) {
            end = std::min(text.find('\n', at), text.size());
            const std::string_view line(text.data() + at, end - at);
            std::vector<std::string_view> f;  // key, status, then the request: its form, path, entry, stage, target, profile, two switches, defines
            for (std::size_t from = 0, tab = 0; tab != std::string_view::npos; from = tab + 1) f.push_back(line.substr(from, (tab = line.find('\t', from)) == std::string_view::npos ? tab : tab - from));
            if (f.size() < 11 || p::file_name(f[3]) != file) continue;
            std::string defines = f[10].empty() ? ";" : ";" + std::string(f[10]) + ";";
            const std::size_t with = defines.find(kCells);
            if (with != std::string::npos) defines.erase(with, kCells.size() - 1);
            (with != std::string::npos ? cells : plain).insert(std::string(f[4]) + defines);
        }
        std::printf("    %s terrain: %zu stages of the graph plain, %zu with the cells\n", stochastic ? "a stochastic" : "a plain", plain.size(), cells.size());
        JAGE_CHECK(!plain.empty() && (stochastic ? cells == plain : cells.empty()));
    }
}

JAGE_TEST(surface_hook_census, census_binds_terrain_graph_domains_and_precompiled_pack_draws_without_compiles) {
    auto dev = jage::test::create_native_device("terrain-surface-hook-census");
    if (!dev) return;
    namespace p = jage::platform;
    namespace sh = jage::shaders;
    namespace sc = jage::scene;
    namespace sg = jage::shadergraph;
    namespace j = jage::core::json;
    const jage::test::TempDir dir_tmp("terrain-hook-census", true);
    const std::string& root = dir_tmp.path();
    const std::string proj_dir = p::join(root, "project");
    std::string error;

    // Build a tiny synthetic CDLOD world project with streaming.client.terrain_surface_material set.
    jage::physics::link_physics_components();
    sc::WorldSpec spec;
    spec.count_x = spec.count_z = 2;
    spec.cell = 64;
    spec.entities = sc::Distribution{20, 20, 20, 20, 61};
    spec.colliders = sc::Distribution{10, 10, 10, 10, 31};
    spec.terrain = 9;
    sc::WorldReport report;
    JAGE_CHECK(sc::generate_synthetic_world(proj_dir, spec, report, error));

    // Copy fixture material and shadergraph into project/assets/.
    std::string mat_text, graph_text;
    JAGE_CHECK(p::read_text(p::join(JAGE_TERRAIN_FIXTURES, "terrain_hook_unlit.material.json"), mat_text));
    JAGE_CHECK(p::read_text(p::join(JAGE_TERRAIN_FIXTURES, "terrain_hook_unlit.shadergraph.json"), graph_text));
    JAGE_CHECK(p::create_directories(p::join(proj_dir, "assets")));
    JAGE_CHECK(p::write_text(p::join(proj_dir, "assets/terrain_hook_unlit.material.json"), mat_text));
    JAGE_CHECK(p::write_text(p::join(proj_dir, "assets/terrain_hook_unlit.shadergraph.json"), graph_text));

    sc::Project project;
    JAGE_CHECK(project.open(proj_dir, error));
    j::Object cl;
    cl.emplace_back("terrain_surface_material", j::Value("terrain_hook_unlit.material.json"));
    j::Object st;
    st.emplace_back("client", j::Value(std::move(cl)));
    project.settings().set("streaming", j::Value(std::move(st)));
    JAGE_CHECK(project.save(error));

    // Build v5 world.jageworld index so bind_material_assets sees index.has_terrain_cdlod().
    jage::streaming::BuildResult idx_built;
    JAGE_CHECK(jage::streaming::build_world_index(project, "world", {}, idx_built, error));
    std::string index_path;
    JAGE_CHECK(jage::streaming::default_index_path(project, "world", index_path, error));
    JAGE_CHECK(p::create_directories(std::string(p::parent_path(index_path))) && p::write_file(index_path, idx_built.bytes));
    // the prebaked table's stochastic object: the census asks the cells form of the graph too
    JAGE_CHECK(p::write_text(p::join(std::string(p::parent_path(index_path)), "terrain.layers.json"), "{\"stochastic\": {\"enabled\": true}}"));

    const std::string prev_cache = sh::cache_directory();
    const std::string prev_pack = sh::precompiled_directory();
    const std::string census_cache = p::join(root, "census-cache");
    const std::string pack_dir = p::join(root, "pack");
    const std::string ro_cache = p::join(root, "ro-cache");
    const std::string req_log = p::join(root, "requests.txt");
    JAGE_CHECK(p::create_directories(census_cache) && p::create_directories(pack_dir) && p::create_directories(ro_cache));

    sh::set_precompiled_directory("");
    sh::set_cache_directory(census_cache);
    sh::set_request_log(req_log);
    std::vector<std::string> features;
    r::record_pipelines(true);
    {
        rn::Renderer rnd(*dev);
        JAGE_CHECK(rnd.init(error));
        JAGE_CHECK(rn::bind_material_assets(rnd, project, error));
        // TerrainSurface graph must NOT be registered as a Mesh ShaderGraph: material.
        bool mesh_registered = false;
        for (std::size_t i = 0; i < rnd.materials().count(); ++i) {
            const std::uint32_t id = rnd.materials().handle_at(static_cast<std::uint32_t>(i));
            const std::string_view key = rnd.materials().key_of(id);
            if (key != "jage/census-terrain-graph" && key != "jage/census-terrain-graph-holes" && rnd.materials().shader_of(id).starts_with("ShaderGraph:"))
                mesh_registered = true;
        }
        JAGE_CHECK(!mesh_registered);
        const std::uint32_t tg_id = rnd.materials().find("jage/census-terrain-graph");
        const std::uint32_t tgh_id = rnd.materials().find("jage/census-terrain-graph-holes");
        JAGE_CHECK(tg_id != 0xFFFFFFFFu && tgh_id != 0xFFFFFFFFu);
        JAGE_CHECK(rnd.materials().shader_of(tg_id).starts_with("TerrainGraph:"));
        JAGE_CHECK(rnd.materials().shader_of(tgh_id).starts_with("TerrainGraphHoles:"));
        rn::RenderSettings s = tr::detail::check_settings(32, 32);
        JAGE_CHECK(rnd.census(s, rn::ShaderCensus{}) > 0u);
        features = rnd.census_listed_features();
    }
    const std::vector<std::uint8_t> recorded = r::recorded_pipelines();
    r::record_pipelines(false);
    sh::set_request_log("");

    std::string req_text;
    JAGE_CHECK(p::read_text(req_log, req_text));
    JAGE_CHECK(req_text.find("\tfsTerrain\t") != std::string::npos && req_text.find("\tfsTerrainHoles\t") != std::string::npos);
    JAGE_CHECK(req_text.find("JAGE_TERRAIN_DOMAIN=1") != std::string::npos);
    bool graph_cells = false;
    for (std::size_t at = 0, end = 0; at < req_text.size(); at = end + 1) {
        end = std::min(req_text.find('\n', at), req_text.size());
        const std::string_view line(req_text.data() + at, end - at);
        graph_cells = graph_cells || (line.find("JAGE_TERRAIN_DOMAIN=1") != std::string_view::npos && line.find("JAGE_TERRAIN_CELLS=1") != std::string_view::npos);
    }
    JAGE_CHECK(graph_cells);
    JAGE_CHECK(!recorded.empty());

    // Copy every census-compiled .bin into the precompiled pack directory and verify runtime draw hits the pack with 0 compiles.
    std::vector<p::FileInfo> bins;
    JAGE_CHECK(p::list_directory(census_cache, bins));
    std::size_t copied = 0;
    for (const p::FileInfo& e : bins) {
        if (e.directory || !e.name.ends_with(".bin")) continue;
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(p::read_file(p::join(census_cache, e.name), bytes) && p::write_file(p::join(pack_dir, e.name), bytes));
        ++copied;
    }
    JAGE_CHECK(copied > 0u);

    sh::set_precompiled_directory(pack_dir);
    sh::set_cache_directory(ro_cache);
    {
        rn::Renderer rnd(*dev);
        JAGE_CHECK(rnd.init(error));
        rnd.set_listed_forms(features);
        jage::scene::WorldTerrain wt;
        wt.set = true; wt.samples = 513; wt.quantum = 1.0 / 1024.0; wt.layers = {"l0"};
        jage::scene::WorldGrid wg;
        wg.cell = 512.0; wg.count_x = wg.count_z = 1;
        tr::WorldTiles tiles;
        JAGE_CHECK(tiles.open_function(wt, wg, &flat_zero, nullptr, error));
        tr::TerrainMaterial tm;
        tm.layers = tr::synthetic_layers(2, 32);
        tm.stochastic.enabled = true;
        tm.surface_material = "terrain_hook_unlit.material.json";
        tm.assets_dir = p::join(proj_dir, "assets");
        auto terr = tr::TerrainRenderer::create(rnd, wt, wg, 1, tm, error);
        JAGE_CHECK(terr != nullptr);
        if (terr != nullptr) {
            tr::RenderTile tile;
            JAGE_CHECK(tiles.bake(0, 0, tile, error) && terr->add(std::move(tile), error));
            tr::detail::Stage stage;
            tr::detail::stage_view(stage, tr::detail::kClearColor, 50.0f, 2000.0f);
            tr::detail::aim(stage, {256, 40, 256}, {256, 0, 256}, {0, 0, -1});
            rn::RenderSettings s = tr::detail::check_settings(32, 32);
            std::vector<std::uint8_t> px;
            JAGE_CHECK(rnd.render_to_image(stage.world, s, px, error));
            const auto c = pixel_at(px, 32, 16, 16);
            JAGE_CHECK(!(c[0] == 255 && c[1] == 0 && c[2] == 255));
        }
    }
    std::vector<p::FileInfo> after_bins;
    JAGE_CHECK(p::list_directory(ro_cache, after_bins));
    std::size_t new_compiles = 0;
    for (const p::FileInfo& e : after_bins) if (!e.directory && e.name.ends_with(".bin")) ++new_compiles;
    std::printf("    precompiled pack: %zu census bins, %zu runtime compiles\n", copied, new_compiles);
    JAGE_CHECK(new_compiles == 0u);

    // Broken terrain graph shader: fails cleanly and skips draws (all pixels stay clear magenta, no lit.slang fallback, 0 GPU errors).
    {
        const sg::Graph bad_g = make_terrain_cf_graph("broken-terrain", "Out = nonexistent_terrain_symbol;", {{0, "Albedo", "vector3", 0}});
        const std::string bad_mat = write_terrain_hook_pair(p::join(proj_dir, "assets"), "broken_terrain", bad_g);
        rn::Renderer rnd(*dev);
        JAGE_CHECK(rnd.init(error));
        jage::scene::WorldTerrain wt;
        wt.set = true; wt.samples = 513; wt.quantum = 1.0 / 1024.0; wt.layers = {"l0"};
        jage::scene::WorldGrid wg;
        wg.cell = 512.0; wg.count_x = wg.count_z = 1;
        tr::WorldTiles tiles;
        JAGE_CHECK(tiles.open_function(wt, wg, &flat_zero, nullptr, error));
        tr::TerrainMaterial tm;
        tm.layers = tr::synthetic_layers(1, 32);
        tm.surface_material = bad_mat;
        tm.assets_dir = p::join(proj_dir, "assets");
        auto terr = tr::TerrainRenderer::create(rnd, wt, wg, 1, tm, error);
        JAGE_CHECK(terr != nullptr);
        if (terr != nullptr) {
            tr::RenderTile tile;
            JAGE_CHECK(tiles.bake(0, 0, tile, error) && terr->add(std::move(tile), error));
            tr::detail::Stage stage;
            tr::detail::stage_view(stage, tr::detail::kClearColor, 50.0f, 2000.0f);
            tr::detail::aim(stage, {256, 40, 256}, {256, 0, 256}, {0, 0, -1});
            rn::RenderSettings s = tr::detail::check_settings(32, 32);
            std::vector<std::uint8_t> px;
            JAGE_CHECK(rnd.render_to_image(stage.world, s, px, error));
            const auto c = pixel_at(px, 32, 16, 16);
            JAGE_CHECK(c[0] == 255 && c[1] == 0 && c[2] == 255 && dev->gpu_errors() == 0);
        }
    }

    sh::set_precompiled_directory(prev_pack);
    sh::set_cache_directory(prev_cache);
}

// Per-layer specular_off suppresses F0 and env specular across near/far CDLOD, blends, CLI, prebaked JSON, graph, and inspector.
JAGE_TEST(surface_hook, layer_specular_off_suppresses_grazing_sun_and_env_specular_across_near_far_and_graph) {
    namespace p = jage::platform;
    namespace sg = jage::shadergraph;
    namespace j = jage::core::json;
    auto dev = jage::test::create_native_device("terrain-spec-off");
    if (!dev) return;
    std::string error;

    // 1. Inspector schema exposes specular_off on UrpTerrainLayer
    {
        rn::link_material_types();
        const jage::schema::Type* lt = jage::schema::find_type("UrpTerrainLayer");
        JAGE_CHECK(lt != nullptr);
        bool has_spec_off = false;
        if (lt != nullptr) {
            for (const jage::schema::Field& f : lt->fields) if (f.name == "specular_off") has_spec_off = true;
        }
        JAGE_CHECK(has_spec_off);
    }

    // 2. terrain.layers.json load and prebaked derivation round-trip specular_off (including material-wide specular_off)
    const jage::test::TempDir dir("terrain-spec-off", true);
    {
        const jage::assets::Image img = solid_rgba(16, 80, 80, 80, 255);
        const std::vector<std::uint8_t> png = jage::assets::encode_png(img);
        JAGE_CHECK(!png.empty() && p::write_file(dir.child("l0.png"), png) && p::write_file(dir.child("l1.png"), png));
        const std::string ljson = dir.child("layers.json");
        JAGE_CHECK(p::write_text(ljson,
            R"({"layers":[{"index":0,"albedo":"l0.png","smoothness":0.9,"specular_off":true},{"index":1,"albedo":"l1.png","smoothness":0.9,"specular_off":false}]})"));
        tr::TerrainMaterial loaded;
        JAGE_CHECK(tr::load_layer_table(ljson, loaded, error));
        JAGE_CHECK(loaded.layers.size() == 2u && loaded.layers[0].specular_off && !loaded.layers[1].specular_off);

        jage::assets::DerivationCache cache(dir.child("cache"));
        const std::vector<std::uint8_t> far_bytes = flat_far_file(129, 512.0);
        loaded.normal_maps = false;
        loaded.compression = tr::LayerCompression::None;
        jage::core::Sha256 lhash, shash;
        JAGE_CHECK(tr::terrain_layers_descriptor_hash(ljson, 0, lhash, error));
        JAGE_CHECK(tr::terrain_layers_sources_hash(ljson, 0, shash, error));
        tr::DerivedTerrainLayersResult dres;
        JAGE_CHECK(tr::derive_streamed_terrain_layers(cache, far_bytes, loaded, 16, "desktop", lhash, shash, dres, error));
        tr::PrebakedTerrainLayers pre;
        JAGE_CHECK(tr::load_streamed_terrain_layers(dres.json, cache, 0, false, tr::LayerCompression::None, lhash, &shash, far_bytes, 16, pre, error));
        JAGE_CHECK(pre.layers.size() == 2u && pre.layers[0].specular_off && !pre.layers[1].specular_off);

        // Material-wide specular_off propagates into every prebaked layer record
        tr::TerrainMaterial mat_all_off = loaded;
        mat_all_off.layers[0].specular_off = false;
        mat_all_off.layers[1].specular_off = false;
        mat_all_off.specular_off = true;
        tr::DerivedTerrainLayersResult dres_all;
        JAGE_CHECK(tr::derive_streamed_terrain_layers(cache, far_bytes, mat_all_off, 16, "desktop", lhash, shash, dres_all, error));
        tr::PrebakedTerrainLayers pre_all;
        JAGE_CHECK(tr::load_streamed_terrain_layers(dres_all.json, cache, 0, false, tr::LayerCompression::None, lhash, &shash, far_bytes, 16, pre_all, error));
        JAGE_CHECK(pre_all.layers.size() == 2u && pre_all.layers[0].specular_off && pre_all.layers[1].specular_off);
    }

    // 3. Grazing sun + sky environment: near CDLOD, black-albedo zero check, 50/50 blend, byte-identity, and colour-map path
    using QuadFn = std::uint8_t (*)(std::int64_t, std::int64_t, const void*);
    auto render_grazing = [&](const tr::TerrainMaterial& mat, bool use_layers, QuadFn qfn, float& out_luma, std::vector<float>* out_hdr = nullptr) -> bool {
        rn::Renderer rnd(*dev);
        if (!rnd.init(error)) return false;
        jage::scene::WorldTerrain wt;
        wt.set = true; wt.samples = 129; wt.base = -10.0; wt.quantum = 1.0 / 1024.0;
        wt.layers = {"l0", "l1"};
        jage::scene::WorldGrid wg;
        wg.cell = 512.0; wg.count_x = 1; wg.count_z = 1;
        tr::WorldTiles tiles;
        if (!tiles.open_function(wt, wg, &flat_zero_height, nullptr, error)) return false;
        tiles.set_quads(qfn, nullptr);
        tr::TerrainMaterial m = mat;
        if (!use_layers && m.colour_map.pixels.empty()) {
            if (!tr::bake_colour_map(tiles, m, 16, m.colour_map, error)) return false;
        }
        auto terr = tr::TerrainRenderer::create(rnd, tiles.terrain(), tiles.grid(), 1, m, error);
        if (!terr) return false;
        tr::RenderTile tile;
        if (!tiles.bake(0, 0, tile, error) || !terr->add(std::move(tile), error)) return false;
        tr::detail::Stage stage;
        tr::detail::stage_view(stage, tr::detail::kClearColor, 40.0f, 5000.0f, {0.0f, -3.0f, -20.0f});
        rn::set_reference_intensity(*stage.world.get<rn::Light>(stage.sun), 1.5f);
        tr::detail::aim(stage, {256.0f, 3.0f, 236.0f}, {256.0f, 0.0f, 256.0f}, {0.0f, 1.0f, 0.0f});
        rn::RenderSettings s = tr::detail::check_settings(64, 64);
        s.shadows = false;
        s.terrain_layers = use_layers;
        s.terrain_normal_maps = false;
        s.terrain_colour_distance = use_layers ? 10000.0f : 1.0f;
        stage.world.advance_tick();
        std::vector<float> hdr;
        for (int f = 0; f < 2; ++f) if (!rnd.render_to_float(stage.world, s, hdr, error)) return false;
        const std::size_t idx = (32u * 64u + 32u) * 4u;
        out_luma = 0.2126f * hdr[idx] + 0.7152f * hdr[idx + 1] + 0.0722f * hdr[idx + 2];
        if (out_hdr != nullptr) *out_hdr = std::move(hdr);
        return true;
    };

    auto make_mat = [](float smooth, bool spec_off0, bool spec_off1, std::uint8_t grey = 80) {
        tr::TerrainMaterial m;
        m.normal_maps = false;
        m.compression = tr::LayerCompression::None;
        m.colour_map_srgb = false;
        tr::TerrainLayer l0;
        l0.albedo = solid_rgba(16, grey, grey, grey, 255);
        l0.smoothness = smooth;
        l0.metallic = 0.0f;
        l0.specular_off = spec_off0;
        tr::TerrainLayer l1 = l0;
        l1.specular_off = spec_off1;
        m.layers = {l0, l1};
        return m;
    };
    auto split_quad = +[](std::int64_t qx, std::int64_t, const void*) -> std::uint8_t { return qx < 64 ? 0u : 1u; };

    float near_on = 0, near_on_repeat = 0, near_off_smooth = 0, near_off_rough = 0, near_blend = 0, near_black_off = 0;
    std::vector<float> hdr_on_a, hdr_on_b;
    JAGE_CHECK(render_grazing(make_mat(0.9f, false, false), true, &constant_layer0_quad, near_on, &hdr_on_a));
    JAGE_CHECK(render_grazing(make_mat(0.9f, false, true), true, &constant_layer0_quad, near_on_repeat, &hdr_on_b));
    JAGE_CHECK(hdr_on_a.size() == hdr_on_b.size() && std::memcmp(hdr_on_a.data(), hdr_on_b.data(), hdr_on_a.size() * sizeof(float)) == 0);
    JAGE_CHECK(render_grazing(make_mat(0.9f, true, true), true, &constant_layer0_quad, near_off_smooth));
    JAGE_CHECK(render_grazing(make_mat(0.0f, true, true), true, &constant_layer0_quad, near_off_rough));
    JAGE_CHECK(render_grazing(make_mat(0.9f, true, false), true, split_quad, near_blend));
    JAGE_CHECK(render_grazing(make_mat(0.9f, true, true, 0), true, &constant_layer0_quad, near_black_off));
    std::printf("terrain specular_off near grazing: on=%.4f off(s=0.9)=%.4f off(s=0.0)=%.4f blend=%.4f black_off=%.5f\n",
                static_cast<double>(near_on), static_cast<double>(near_off_smooth), static_cast<double>(near_off_rough),
                static_cast<double>(near_blend), static_cast<double>(near_black_off));
    JAGE_CHECK(near_on > near_off_smooth + 0.25f);
    JAGE_CHECK(std::fabs(near_off_smooth - near_off_rough) < 2e-3f);
    JAGE_CHECK(near_black_off < 1e-4f);
    const float near_mid = 0.5f * (near_on + near_off_smooth);
    JAGE_CHECK(std::fabs(near_blend - near_mid) <= 0.15f * (near_on - near_off_smooth));

    float far_on = 0, far_off_smooth = 0, far_off_rough = 0, far_black_off = 0;
    JAGE_CHECK(render_grazing(make_mat(0.9f, false, false), false, &constant_layer0_quad, far_on));
    JAGE_CHECK(render_grazing(make_mat(0.9f, true, true), false, &constant_layer0_quad, far_off_smooth));
    JAGE_CHECK(render_grazing(make_mat(0.0f, true, true), false, &constant_layer0_quad, far_off_rough));
    JAGE_CHECK(render_grazing(make_mat(0.9f, true, true, 0), false, &constant_layer0_quad, far_black_off));
    std::printf("terrain specular_off colour-map grazing: on=%.4f off(s=0.9)=%.4f off(s=0.0)=%.4f black_off=%.5f\n",
                static_cast<double>(far_on), static_cast<double>(far_off_smooth), static_cast<double>(far_off_rough),
                static_cast<double>(far_black_off));
    JAGE_CHECK(far_on > far_off_smooth + 0.25f);
    JAGE_CHECK(std::fabs(far_off_smooth - far_off_rough) < 2e-3f);
    JAGE_CHECK(far_black_off < 1e-4f);

    // 4. Real paired far_r->set_far(*near_r) with sparse world layer indices {0 (on), 2 (off), 5 (on)} plus resident guard
    {
        rn::Renderer rnd(*dev);
        JAGE_CHECK(rnd.init(error));
        jage::scene::WorldTerrain wt;
        wt.set = true; wt.samples = 129; wt.base = -10.0; wt.quantum = 1.0 / 1024.0;
        wt.layers = {"l0", "u1", "l2", "u3", "u4", "l5"};
        jage::scene::WorldGrid ng, fg;
        ng.cell = 512.0; ng.count_x = 2; ng.count_z = 2;
        fg.cell = 1024.0; fg.count_x = 1; fg.count_z = 1;
        tr::TerrainMaterial m;
        m.normal_maps = false;
        m.compression = tr::LayerCompression::None;
        m.colour_map_srgb = false;
        m.layers.resize(6);
        // Only world layers 0 (on), 2 (off), 5 (on) are present -> remap[0]=0, remap[2]=1, remap[5]=2
        for (const std::size_t wi : {std::size_t{0}, std::size_t{2}, std::size_t{5}}) {
            m.layers[wi].albedo = solid_rgba(16, 0, 0, 0, 255);
            m.layers[wi].smoothness = 0.9f;
            m.layers[wi].metallic = 0.0f;
            m.layers[wi].specular_off = (wi == 2u);
        }
        // Colour map encodes black albedo and 0.9 smoothness (alpha = 230) so grazing specular comes purely from colour map + specular_off
        m.colour_map = solid_rgba(16, 0, 0, 0, 230);
        m.colour_quads_x = 256;
        m.colour_quads_z = 256;
        auto near_r = tr::TerrainRenderer::create(rnd, wt, ng, 4, m, error);
        auto far_r = tr::TerrainRenderer::create(rnd, wt, fg, 1, tr::TerrainMaterial{}, error);
        JAGE_CHECK(near_r != nullptr && far_r != nullptr);
        if (near_r != nullptr && far_r != nullptr) {
            const std::uint16_t zero_code = static_cast<std::uint16_t>(std::round((0.0 - wt.base) / wt.quantum));
            const std::vector<std::uint16_t> codes(131u * 131u, zero_code);
            std::vector<std::uint8_t> quads(130u * 130u, 0u);
            for (std::uint32_t z = 0; z < 130u; ++z)
                for (std::uint32_t x = 0; x < 130u; ++x)
                    quads[z * 130u + x] = (x < 65u) ? 0u : 2u;  // left: world layer 0 (on); right: world layer 2 (off)
            // set_far must refuse an unpaired terrain that already holds a resident tile so remap cannot be bypassed
            {
                auto far_busy = tr::TerrainRenderer::create(rnd, wt, fg, 1, tr::TerrainMaterial{}, error);
                JAGE_CHECK(far_busy != nullptr);
                if (far_busy != nullptr) {
                    tr::RenderTile busy_tile;
                    JAGE_CHECK(tr::tile_from_codes(wt, 0, 0, codes, 1, quads, busy_tile, error) && far_busy->add(std::move(busy_tile), error));
                    std::string late_err;
                    JAGE_CHECK(!far_busy->set_far(*near_r, late_err) && late_err.find("before adding") != std::string::npos);
                }
            }
            JAGE_CHECK(far_r->set_far(*near_r, error));
            tr::RenderTile ftile;
            JAGE_CHECK(tr::tile_from_codes(wt, 0, 0, codes, 1, quads, ftile, error) && far_r->add(std::move(ftile), error));
            std::string paired_err;
            JAGE_CHECK(!far_r->set_far(*near_r, paired_err) && !paired_err.empty());

            auto sample_far_at = [&](float tx, float& out_luma) -> bool {
                tr::detail::Stage stage;
                tr::detail::stage_view(stage, tr::detail::kClearColor, 40.0f, 5000.0f, {0.0f, -3.0f, -20.0f});
                rn::set_reference_intensity(*stage.world.get<rn::Light>(stage.sun), 1.5f);
                tr::detail::aim(stage, {tx, 3.0f, 492.0f}, {tx, 0.0f, 512.0f}, {0.0f, 1.0f, 0.0f});
                rn::RenderSettings s = tr::detail::check_settings(64, 64);
                s.shadows = false;
                s.terrain_normal_maps = false;
                stage.world.advance_tick();
                std::vector<float> hdr;
                for (int f = 0; f < 2; ++f) if (!rnd.render_to_float(stage.world, s, hdr, error)) return false;
                const std::size_t idx = (32u * 64u + 32u) * 4u;
                out_luma = 0.2126f * hdr[idx] + 0.7152f * hdr[idx + 1] + 0.0722f * hdr[idx + 2];
                return true;
            };
            float paired_on = 0, paired_off = 0;
            JAGE_CHECK(sample_far_at(256.0f, paired_on));
            JAGE_CHECK(sample_far_at(768.0f, paired_off));
            std::printf("terrain specular_off paired set_far sparse {0,2,5}: layer0_on=%.4f layer2_off=%.5f\n",
                        static_cast<double>(paired_on), static_cast<double>(paired_off));
            JAGE_CHECK(paired_on > 0.25f);
            JAGE_CHECK(paired_off < 1e-4f);
        }
    }

    // 5. CLI `terrain render --specular-off <project> <world>` parses --specular-off as a boolean flag
    {
        const jage::core::Command* cmd = jage::core::find_command("terrain");
        JAGE_CHECK(cmd != nullptr);
        if (cmd != nullptr) {
            const std::string proj_dir = dir.child("cli_proj");
            jage::scene::WorldSpec spec;
            spec.count_x = spec.count_z = 1;
            spec.cell = 64;
            spec.entities = jage::scene::Distribution{1, 1, 1, 1, 1};
            spec.colliders = spec.entities;
            spec.terrain = 17;
            spec.paint = 1;
            jage::scene::WorldReport wrep;
            JAGE_CHECK(jage::scene::generate_synthetic_world(proj_dir, spec, wrep, error));
            const std::string out_png = dir.child("cli_spec_off.png");
            const std::string_view argv[] = {
                "render", "--specular-off", proj_dir, "world",
                "--no-shadows", "--no-normal-maps", "--size", "32x32", "--out", out_png};
            JAGE_CHECK(jage::core::run_command(*cmd, argv) == 0);
            std::vector<std::uint8_t> png_bytes;
            JAGE_CHECK(p::read_file(out_png, png_bytes) && !png_bytes.empty());
        }
    }

    // 6. Graph terrain domain: TerrainSurface port 9 (SpecularOff) outputs 1 on specular_off=true layer, 0 on false layer
    {
        const sg::Graph g = make_terrain_cf_graph("terrain-spec-off-graph", "Out = float3(SOff, SOff, SOff);", {{0, "SOff", "float", 9}});
        const std::string mat_file = write_terrain_hook_pair(dir.path(), "spec_off_graph", g);
        auto render_graph_val = [&](bool spec_off, float& out_val) -> bool {
            tr::TerrainMaterial m = make_mat(0.9f, spec_off, spec_off);
            m.surface_material = mat_file;
            m.assets_dir = dir.path();
            return render_grazing(m, true, &constant_layer0_quad, out_val);
        };
        float gv_on = 0, gv_off = 0;
        JAGE_CHECK(render_graph_val(true, gv_on));
        JAGE_CHECK(render_graph_val(false, gv_off));
        std::printf("terrain specular_off graph TerrainSurface.SpecularOff: true=%.4f false=%.4f\n",
                    static_cast<double>(gv_on), static_cast<double>(gv_off));
        JAGE_CHECK(gv_on > 0.95f && gv_off < 0.05f);
    }
}

JAGE_TEST(surface_hook, lit_terrain_domain) {
    auto dev = jage::test::create_native_device("terrain-lit-domain");
    if (!dev) return;
    namespace p = jage::platform;
    namespace sg = jage::shadergraph;
    namespace j = jage::core::json;
    namespace as = jage::assets;
    const jage::test::TempDir dir("terrain-lit-domain-assets", true);
    const std::string& assets_dir = dir.path();
    std::string error;

    // Build identity Lit terrain graphs (NormalWS and NormalTS) and an albedo-only colour-map modulation graph.
    auto make_lit_identity = [&](const std::string& name, bool use_ws_normal) -> sg::Graph {
        sg::Graph g = sg::new_graph(name, sg::TargetMaterial::Lit);
        std::string ts_id, err;
        JAGE_CHECK(sg::add_node(g, "TerrainSurface", 0, 0, j::Value(j::Object{}), ts_id, err));
        if (use_ws_normal) {
            std::string nts_id, nws_id;
            for (const std::string& b : g.fragment_blocks)
                if (g.find_node(b)->setting("descriptor") == "SurfaceDescription.NormalTS") nts_id = b;
            if (!nts_id.empty()) JAGE_CHECK(sg::remove_node(g, nts_id, err));
            JAGE_CHECK(sg::add_block(g, "SurfaceDescription.NormalWS", nws_id, err));
        }
        for (const std::string& b : g.fragment_blocks) {
            const std::string desc = g.find_node(b)->setting("descriptor");
            if (desc == "SurfaceDescription.BaseColor") JAGE_CHECK(sg::connect(g, ts_id, 0, b, 0, err));
            else if (desc == "SurfaceDescription.NormalWS") JAGE_CHECK(sg::connect(g, ts_id, 1, b, 0, err));
            else if (desc == "SurfaceDescription.NormalTS") JAGE_CHECK(sg::connect(g, ts_id, 2, b, 0, err));
            else if (desc == "SurfaceDescription.Smoothness") JAGE_CHECK(sg::connect(g, ts_id, 5, b, 0, err));
            else if (desc == "SurfaceDescription.Metallic") JAGE_CHECK(sg::connect(g, ts_id, 6, b, 0, err));
        }
        return g;
    };

    const std::string id_ws_mat = write_terrain_hook_pair(assets_dir, "lit_id_ws", make_lit_identity("lit-id-ws", true));
    const std::string id_ts_mat = write_terrain_hook_pair(assets_dir, "lit_id_ts", make_lit_identity("lit-id-ts", false));

    // Colour-map modulation Lit graph: multiplies TerrainSurface.Albedo by a red-tinted map sampled at PlanarUV, leaves normal/smoothness/metallic intact.
    JAGE_CHECK(p::write_file(p::join(assets_dir, "albedo_tint.png"), as::encode_png(solid_rgba(16, 255, 64, 64, 255))));
    std::string tint_mat;
    {
        sg::Graph g = make_lit_identity("lit-tint", true);
        std::string tex_prop, glob_prop, ptex_id, pglob_id, sample_id, mul_id, ts_id, base_id, emit_id, err;
        JAGE_CHECK(sg::add_property(g, "texture2d", "TintMap", "_TintMap", tex_prop, err));
        JAGE_CHECK(sg::add_property(g, "color", "ExtraEmit", "_ExtraEmit", glob_prop, err));
        if (sg::Property* gp = g.find_property(glob_prop)) { gp->declaration = sg::Declaration::Global; gp->value = {0.0f, 0.0f, 0.0f, 1.0f}; }
        for (const sg::Node& n : g.nodes) if (n.kind == "TerrainSurface") ts_id = n.id;
        for (const std::string& b : g.fragment_blocks) {
            const std::string desc = g.find_node(b)->setting("descriptor");
            if (desc == "SurfaceDescription.BaseColor") base_id = b;
            else if (desc == "SurfaceDescription.Emission") emit_id = b;
        }
        { j::Object s; s.emplace_back("property", j::Value(tex_prop)); JAGE_CHECK(sg::add_node(g, "Property", 0, 0, j::Value(std::move(s)), ptex_id, err)); }
        { j::Object s; s.emplace_back("property", j::Value(glob_prop)); JAGE_CHECK(sg::add_node(g, "Property", 0, 0, j::Value(std::move(s)), pglob_id, err)); }
        JAGE_CHECK(sg::add_node(g, "SampleTexture2D", 0, 0, j::Value(j::Object{}), sample_id, err));
        JAGE_CHECK(sg::add_node(g, "Multiply", 0, 0, j::Value(j::Object{}), mul_id, err));
        JAGE_CHECK(sg::disconnect(g, base_id, 0, err));
        JAGE_CHECK(sg::connect(g, ptex_id, 0, sample_id, 1, err) && sg::connect(g, ts_id, 7, sample_id, 2, err));
        JAGE_CHECK(sg::connect(g, ts_id, 0, mul_id, 0, err) && sg::connect(g, sample_id, 0, mul_id, 1, err));
        JAGE_CHECK(sg::connect(g, mul_id, 2, base_id, 0, err));
        JAGE_CHECK(sg::connect(g, pglob_id, 0, emit_id, 0, err));
        JAGE_CHECK(p::write_text(p::join(assets_dir, "lit_tint.shadergraph.json"), g.write()));
        j::Object tex_obj;
        tex_obj.emplace_back("_TintMap", j::Value("albedo_tint.png"));
        j::Object m;
        m.emplace_back("shader", j::Value("ShaderGraph"));
        m.emplace_back("graph", j::Value("lit_tint.shadergraph.json"));
        m.emplace_back("properties", j::Value(j::Object{}));
        m.emplace_back("textures", j::Value(std::move(tex_obj)));
        tint_mat = "lit_tint.material.json";
        JAGE_CHECK(p::write_text(p::join(assets_dir, tint_mat), j::write(j::Value(std::move(m)))));
    }

    auto max_channel_diff = [](const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b) -> int {
        if (a.size() != b.size()) return 255;
        int m = 0;
        for (std::size_t i = 0; i < a.size(); ++i) m = std::max(m, std::abs(static_cast<int>(a[i]) - static_cast<int>(b[i])));
        return m;
    };

    // 1. Identity Lit terrain (NormalWS & NormalTS) vs built-in JAGE/Terrain with shadows, contact shadows, GTAO, clipmap GI, probe, fog mode 4, and specular_off.
    jage::scene::WorldTerrain wt;
    wt.set = true; wt.samples = 129; wt.base = -10.0; wt.quantum = 1.0 / 1024.0; wt.layers = {"l0", "l1"};
    jage::scene::WorldGrid wg;
    wg.cell = 512.0; wg.count_x = 16; wg.count_z = 16;
    auto split_layers = +[](std::int64_t qx, std::int64_t, const void*) -> std::uint8_t { return qx < 64 ? 0u : 1u; };
    tr::WorldTiles tiles;
    JAGE_CHECK(tiles.open_function(wt, wg, &flat_zero, nullptr, error));
    tiles.set_quads(split_layers, nullptr);

    auto make_terrain_mat = [&](const std::string& surface_mat) {
        tr::TerrainMaterial tm;
        tm.compression = tr::LayerCompression::None;
        tm.colour_map_srgb = false;
        tr::TerrainLayer l0;
        l0.albedo = solid_rgba(16, 170, 170, 170, 255);
        l0.normal = solid_rgba(16, 160, 60, 255, 255);
        l0.tile_x = 16.0f;
        l0.tile_z = -16.0f;
        l0.smoothness = 0.65f;
        l0.metallic = 0.0f;
        l0.specular_off = false;
        tr::TerrainLayer l1 = l0;
        l1.smoothness = 0.85f;
        l1.specular_off = true;
        tm.layers = {l0, l1};
        tm.colour_map = solid_rgba(32, 140, 150, 130, 255);
        tm.surface_material = surface_mat;
        tm.assets_dir = assets_dir;
        return tm;
    };

    struct LitCapture {
        std::vector<std::uint8_t> lit, normal, ao, glossy, clipmap, contact;
        std::uint32_t probes = 0;
    };
    auto capture_full_stack = [&](const std::string& surface_mat, LitCapture& out, bool probes_on = true) -> bool {
        rn::Renderer rnd(*dev);
        if (!rnd.init(error)) return false;
        rn::AmbientOcclusionSettings ao_set;
        ao_set.intensity = 1.0f; ao_set.radius = 2.0f; ao_set.temporal = false; ao_set.max_form = rn::AmbientOcclusionForm::Full;
        rnd.add_feature(std::make_unique<rn::AmbientOcclusionFeature>(ao_set));
        auto terr = tr::TerrainRenderer::create(rnd, wt, wg, 1, make_terrain_mat(surface_mat), error);
        if (!terr) return false;
        tr::RenderTile tile;
        if (!tiles.bake(0, 0, tile, error) || !terr->add(std::move(tile), error)) return false;
        tr::detail::Stage stage;
        tr::detail::stage_view(stage, tr::detail::kClearColor, 50.0f, 2000.0f, {0.25f, -0.35f, 0.90f});
        rn::set_reference_intensity(*stage.world.get<rn::Light>(stage.sun), 3.0f);
        stage.world.get<rn::Light>(stage.sun)->shadows = true;
        const std::uint32_t cube = rnd.meshes().add_primitive("lit-domain-box", rn::make_cube(14.0f));
        const std::uint64_t mat = rnd.create_material("lit-domain-box-mat", rn::RuntimeMaterial("Lit"));
        const auto box = stage.world.create<jage::scene::Transform, rn::MeshRenderer>();
        stage.world.get<jage::scene::Transform>(box)->position = {246.0f, 7.0f, 232.0f};
        rn::MeshRenderer* mr = stage.world.get<rn::MeshRenderer>(box);
        mr->mesh.id = 992008u; mr->material.id = mat;
        rnd.bind_mesh(mr->mesh.id, cube);
        // Custom distinct cyan/blue cubemap probe covering the tile so glossy reflection proves probe sampling
        std::array<as::Image, 6> faces;
        for (int f = 0; f < 6; ++f) {
            as::Image& im = faces[static_cast<std::size_t>(f)];
            im.width = im.height = 4;
            im.format = as::PixelFormat::RGBA32F;
            im.srgb = false;
            im.pixels.resize(16u * 16u);
            for (int t = 0; t < 16; ++t) {
                const float c[4] = {0.0f, 1.5f, 3.0f, 1.0f};
                std::memcpy(im.pixels.data() + static_cast<std::size_t>(t) * 16u, c, 16u);
            }
        }
        (void)rnd.textures().add_cube("lit-domain-probe-cube", faces);
        rnd.bind_reflection_cubemap(992009u, "lit-domain-probe-cube");
        const auto probe_ent = stage.world.create<jage::scene::Transform, rn::ReflectionProbe>();
        stage.world.get<jage::scene::Transform>(probe_ent)->position = {256.0f, 12.0f, 256.0f};
        rn::ReflectionProbe* pr = stage.world.get<rn::ReflectionProbe>(probe_ent);
        pr->type = rn::ReflectionProbeType::Custom;
        pr->custom_cubemap.id = 992009u;
        pr->intensity = 2.0f;
        pr->box_size = {512.0f, 128.0f, 512.0f};
        tr::detail::aim(stage, {256.0f, 16.0f, 292.0f}, {256.0f, 0.0f, 240.0f});
        rn::FrameOverride ov;
        ov.active = true;
        ov.fog = true;
        ov.fog_medium = true;
        ov.fog_color[0] = 0.10f; ov.fog_color[1] = 0.14f; ov.fog_color[2] = 0.20f;
        ov.fog_air[0] = 0.0004f; ov.fog_air[1] = 0.0005f; ov.fog_air[2] = 0.0007f; ov.fog_air[3] = 0.0025f;
        ov.fog_layer[0] = 0.0015f; ov.fog_layer[1] = 60.0f; ov.fog_layer[2] = 0.0f; ov.fog_layer[3] = 0.967f;
        rnd.set_frame_override(ov);
        rn::RenderSettings s = tr::detail::check_settings(128, 128);
        s.shadows = true;
        s.depth_normals_prepass = true;
        s.ambient_occlusion = rn::AmbientOcclusionForm::Full;
        s.contact_shadows = rn::ContactShadowsTier::High;
        s.contact_shadows_temporal = false;
        s.dynamic_gi = true;
        s.scene_clipmap = rn::SceneClipmapTier::High;
        s.reflection_probe_blending = probes_on;
        if (!rnd.render_to_image(stage.world, s, out.lit, error)) return false;
        out.probes = rnd.stats().reflection_probes;
        s.debug_view = 2;
        if (!rnd.render_to_image(stage.world, s, out.normal, error)) return false;
        s.debug_view = 9;
        if (!rnd.render_to_image(stage.world, s, out.ao, error)) return false;
        s.debug_view = 10;
        if (!rnd.render_to_image(stage.world, s, out.glossy, error)) return false;
        s.debug_view = 15;
        if (!rnd.render_to_image(stage.world, s, out.clipmap, error)) return false;
        s.debug_view = 21;
        if (!rnd.render_to_image(stage.world, s, out.contact, error)) return false;
        return dev->gpu_errors() == 0;
    };

    LitCapture builtin_cap, no_probe_cap, id_ws_cap, id_ts_cap, tint_cap;
    JAGE_CHECK(capture_full_stack("", builtin_cap, true));
    JAGE_CHECK(capture_full_stack("", no_probe_cap, false));
    JAGE_CHECK(capture_full_stack(id_ws_mat, id_ws_cap, true));
    JAGE_CHECK(capture_full_stack(id_ts_mat, id_ts_cap, true));
    JAGE_CHECK(capture_full_stack(tint_mat, tint_cap, true));
    const int diff_ws = max_channel_diff(builtin_cap.lit, id_ws_cap.lit);
    const int diff_ts = max_channel_diff(builtin_cap.lit, id_ts_cap.lit);
    const int diff_ts_n = max_channel_diff(builtin_cap.normal, id_ts_cap.normal);
    const int diff_probe_delta = max_channel_diff(builtin_cap.glossy, no_probe_cap.glossy);
    const int diff_ws_glossy = max_channel_diff(builtin_cap.glossy, id_ws_cap.glossy);
    const int diff_ts_glossy = max_channel_diff(builtin_cap.glossy, id_ts_cap.glossy);
    const int diff_tint_n = max_channel_diff(builtin_cap.normal, tint_cap.normal);
    const int diff_tint_ao = max_channel_diff(builtin_cap.ao, tint_cap.ao);
    const int diff_tint_glossy = max_channel_diff(builtin_cap.glossy, tint_cap.glossy);
    const int diff_tint_gi = max_channel_diff(builtin_cap.clipmap, tint_cap.clipmap);
    const int diff_tint_cs = max_channel_diff(builtin_cap.contact, tint_cap.contact);
    std::printf("    lit_terrain_domain: probes=%u/%u/%u probe_delta=%d id_ws_diff=%d id_ts_diff=%d id_ts_n=%d glossy(ws=%d ts=%d tint=%d) tint(n=%d ao=%d gi=%d cs=%d)\n",
                builtin_cap.probes, id_ws_cap.probes, id_ts_cap.probes, diff_probe_delta,
                diff_ws, diff_ts, diff_ts_n, diff_ws_glossy, diff_ts_glossy, diff_tint_glossy,
                diff_tint_n, diff_tint_ao, diff_tint_gi, diff_tint_cs);
    JAGE_CHECK(builtin_cap.probes > 0u && id_ws_cap.probes > 0u && id_ts_cap.probes > 0u);
    JAGE_CHECK(diff_probe_delta >= 30);
    JAGE_CHECK(diff_ws <= 1 && diff_ts <= 1 && diff_ts_n <= 1);
    JAGE_CHECK(diff_ws_glossy <= 1 && diff_ts_glossy <= 1);
    JAGE_CHECK(max_channel_diff(builtin_cap.normal, id_ws_cap.normal) <= 1);
    JAGE_CHECK(max_channel_diff(builtin_cap.ao, id_ws_cap.ao) <= 1);
    JAGE_CHECK(max_channel_diff(builtin_cap.clipmap, id_ws_cap.clipmap) <= 1);
    JAGE_CHECK(max_channel_diff(builtin_cap.contact, id_ws_cap.contact) <= 1);
    // Colour-map modulation changes albedo only: normals, GTAO, glossy reflection, clipmap GI, and contact shadows match built-in while sunlit terrain turns red-tinted on both l1 (specular_off) and l0 (specular-on).
    JAGE_CHECK(diff_tint_n <= 1 && diff_tint_ao <= 1 && diff_tint_glossy <= 1 && diff_tint_gi <= 1 && diff_tint_cs <= 1);
    const auto b_lit = pixel_at(builtin_cap.lit, 128, 96, 96);
    const auto t_lit = pixel_at(tint_cap.lit, 128, 96, 96);
    const auto b_l0 = pixel_at(builtin_cap.lit, 128, 32, 96);
    const auto t_l0 = pixel_at(tint_cap.lit, 128, 32, 96);
    std::printf("    lit_terrain_domain: l1 b=(%u,%u,%u) t=(%u,%u,%u); l0 b=(%u,%u,%u) t=(%u,%u,%u)\n",
                b_lit[0], b_lit[1], b_lit[2], t_lit[0], t_lit[1], t_lit[2],
                b_l0[0], b_l0[1], b_l0[2], t_l0[0], t_l0[1], t_l0[2]);
    JAGE_CHECK(b_lit[0] > 40 && std::abs(static_cast<int>(t_lit[0]) - static_cast<int>(b_lit[0])) <= 2);
    JAGE_CHECK(static_cast<int>(b_lit[1]) - static_cast<int>(t_lit[1]) >= 25 && static_cast<int>(b_lit[2]) - static_cast<int>(t_lit[2]) >= 25);
    JAGE_CHECK(b_l0[0] > 40 && std::abs(static_cast<int>(t_l0[0]) - static_cast<int>(b_l0[0])) <= 2);
    // green and blue fall by 13 and 18 levels on the low profile and by 14 and 19 where the occlusion fades the probe's reflection
    constexpr int l0_tint = 8;
    JAGE_CHECK(static_cast<int>(b_l0[1]) - static_cast<int>(t_l0[1]) >= l0_tint && static_cast<int>(b_l0[2]) - static_cast<int>(t_l0[2]) >= l0_tint);
    JAGE_CHECK(b_l0[2] < 220);  // the normal map mirrors the probe from under the ground

    // 1b. Tangent-space Transform node uses the same bitangent handedness as sg_terrain_normal_ws (0, 0, -1 on flat ground).
    {
        sg::Graph g = make_lit_identity("lit-tframe-check", true);
        std::string one_id, vec_id, xform_id, neg_id, emit_id, err;
        for (const std::string& b : g.fragment_blocks)
            if (g.find_node(b)->setting("descriptor") == "SurfaceDescription.Emission") emit_id = b;
        { j::Object s; s.emplace_back("value", j::Value(1.0)); JAGE_CHECK(sg::add_node(g, "Slider", 0, 0, j::Value(std::move(s)), one_id, err)); }
        JAGE_CHECK(sg::add_node(g, "Vector3", 0, 0, j::Value(j::Object{}), vec_id, err));
        JAGE_CHECK(sg::connect(g, one_id, 0, vec_id, 2, err));
        { j::Object s; s.emplace_back("from", j::Value("tangent")); s.emplace_back("to", j::Value("world")); s.emplace_back("conversion", j::Value("direction"));
          JAGE_CHECK(sg::add_node(g, "Transform", 0, 0, j::Value(std::move(s)), xform_id, err)); }
        // Emit (-bitangent.z) on blue channel: bitangentWS == (0, 0, -1) gives +1 on B, whereas (0, 0, +1) gives 0.
        JAGE_CHECK(sg::add_node(g, "Negate", 0, 0, j::Value(j::Object{}), neg_id, err));
        JAGE_CHECK(sg::connect(g, vec_id, 0, xform_id, 0, err));
        JAGE_CHECK(sg::connect(g, xform_id, 1, neg_id, 0, err) && sg::connect(g, neg_id, 1, emit_id, 0, err));
        const std::string bmat = write_terrain_hook_pair(assets_dir, "lit_bitangent", g);
        rn::Renderer rnd(*dev);
        JAGE_CHECK(rnd.init(error));
        tr::TerrainMaterial bm = make_terrain_mat(bmat);
        bm.layers[0].albedo = bm.layers[1].albedo = solid_rgba(16, 0, 0, 0, 255);
        bm.layers[0].specular_off = bm.layers[1].specular_off = true;
        auto terr = tr::TerrainRenderer::create(rnd, wt, wg, 1, bm, error);
        tr::RenderTile tile;
        JAGE_CHECK(terr != nullptr && tiles.bake(0, 0, tile, error) && terr->add(std::move(tile), error));
        tr::detail::Stage stage;
        tr::detail::stage_view(stage, tr::detail::kClearColor, 50.0f, 2000.0f);
        tr::detail::aim(stage, {256.0f, 40.0f, 256.0f}, {256.0f, 0.0f, 256.0f}, {0.0f, 0.0f, -1.0f});
        rn::RenderSettings s = tr::detail::check_settings(32, 32);
        s.shadows = false;
        std::vector<std::uint8_t> px;
        JAGE_CHECK(rnd.render_to_image(stage.world, s, px, error));
        const auto c = pixel_at(px, 32, 16, 16);
        std::printf("    lit_terrain_domain: -bitangentWS=(%u,%u,%u)\n", c[0], c[1], c[2]);
        JAGE_CHECK(c[2] > 200 && c[0] < 20 && c[1] < 20);
    }

    // 1c. Clear coat and depth_normals=false on a Lit terrain graph
    {
        auto make_coat_mat = [&](const std::string& stem, bool coat_on) -> std::string {
            sg::Graph g = sg::new_graph(stem, sg::TargetMaterial::Lit);
            g.target.clear_coat = coat_on;
            g.target.depth_normals = false;
            std::string zero_id, one_id, hi_id, coat_m_id, coat_s_id, err;
            JAGE_CHECK(sg::add_node(g, "Vector3", 0, 0, j::Value(j::Object{}), zero_id, err));
            if (coat_on) {
                JAGE_CHECK(sg::add_block(g, "SurfaceDescription.CoatMask", coat_m_id, err));
                JAGE_CHECK(sg::add_block(g, "SurfaceDescription.CoatSmoothness", coat_s_id, err));
                { j::Object s; s.emplace_back("value", j::Value(1.0)); JAGE_CHECK(sg::add_node(g, "Slider", 0, 0, j::Value(std::move(s)), one_id, err)); }
                { j::Object s; s.emplace_back("value", j::Value(0.95)); JAGE_CHECK(sg::add_node(g, "Slider", 0, 0, j::Value(std::move(s)), hi_id, err)); }
                JAGE_CHECK(sg::connect(g, one_id, 0, coat_m_id, 0, err) && sg::connect(g, hi_id, 0, coat_s_id, 0, err));
            }
            for (const std::string& b : g.fragment_blocks) {
                const std::string desc = g.find_node(b)->setting("descriptor");
                if (desc == "SurfaceDescription.BaseColor") JAGE_CHECK(sg::connect(g, zero_id, 0, b, 0, err));
                else if (desc == "SurfaceDescription.Smoothness") JAGE_CHECK(sg::connect(g, zero_id, 0, b, 0, err));
            }
            return write_terrain_hook_pair(assets_dir, stem, g);
        };
        LitCapture coat_cap, nocoat_cap;
        JAGE_CHECK(capture_full_stack(make_coat_mat("lit_coat_nodn", true), coat_cap, true));
        JAGE_CHECK(capture_full_stack(make_coat_mat("lit_nocoat_nodn", false), nocoat_cap, true));
        // depth_normals=false disables contact shadows; clear_coat adds glossy reflection over black rough base
        const int cs_diff = max_channel_diff(builtin_cap.contact, coat_cap.contact);
        const auto coat_px = pixel_at(coat_cap.lit, 128, 32, 96);
        const auto nocoat_px = pixel_at(nocoat_cap.lit, 128, 32, 96);
        std::printf("    lit_terrain_domain: coat_nodn cs_diff=%d coat=(%u,%u,%u) nocoat=(%u,%u,%u)\n",
                    cs_diff, coat_px[0], coat_px[1], coat_px[2], nocoat_px[0], nocoat_px[1], nocoat_px[2]);
        JAGE_CHECK(cs_diff >= 30);
        JAGE_CHECK(static_cast<int>(coat_px[2]) > static_cast<int>(nocoat_px[2]) + 20);
    }

    // 1d. Workflow::Specular on Lit terrain domain (with non-zero Metallic=0.8 block): dielectric 0.04 matches built-in metallic=0 across l0 and l1; high specular 0.90 dims shadowed l0 via energy conservation while l1 (specular_off=true) zeroes the lobe and keeps full diffuse (proving specular_setup passes 0, not sd.metallic, to apply_specular_off)
    {
        auto make_spec_mat = [&](const std::string& stem, double f0) -> std::string {
            sg::Graph g = make_lit_identity(stem, true);
            g.target.workflow = sg::Workflow::Specular;
            std::string met_id, spec_id, f_id, m_id, v3_id, err;
            for (const std::string& b : g.fragment_blocks)
                if (g.find_node(b)->setting("descriptor") == "SurfaceDescription.Metallic") met_id = b;
            JAGE_CHECK(!met_id.empty());
            if (!met_id.empty()) {
                JAGE_CHECK(sg::disconnect(g, met_id, 0, err));
                { j::Object s; s.emplace_back("value", j::Value(0.8)); JAGE_CHECK(sg::add_node(g, "Slider", 0, 0, j::Value(std::move(s)), m_id, err)); }
                JAGE_CHECK(sg::connect(g, m_id, 0, met_id, 0, err));
            }
            JAGE_CHECK(sg::add_block(g, "SurfaceDescription.Specular", spec_id, err));
            { j::Object s; s.emplace_back("value", j::Value(f0)); JAGE_CHECK(sg::add_node(g, "Slider", 0, 0, j::Value(std::move(s)), f_id, err)); }
            JAGE_CHECK(sg::add_node(g, "Vector3", 0, 0, j::Value(j::Object{}), v3_id, err));
            JAGE_CHECK(sg::connect(g, f_id, 0, v3_id, 1, err) && sg::connect(g, f_id, 0, v3_id, 2, err) && sg::connect(g, f_id, 0, v3_id, 3, err));
            JAGE_CHECK(sg::connect(g, v3_id, 0, spec_id, 0, err));
            return write_terrain_hook_pair(assets_dir, stem, g);
        };
        LitCapture spec_die_cap, spec_hi_cap;
        JAGE_CHECK(capture_full_stack(make_spec_mat("lit_spec_dielectric", 0.04), spec_die_cap, true));
        JAGE_CHECK(capture_full_stack(make_spec_mat("lit_spec_high", 0.90), spec_hi_cap, true));
        const int die_diff = max_channel_diff(builtin_cap.lit, spec_die_cap.lit);
        const auto die_l0 = pixel_at(spec_die_cap.lit, 128, 32, 96);
        const auto hi_l0 = pixel_at(spec_hi_cap.lit, 128, 32, 96);
        const auto hi_l1 = pixel_at(spec_hi_cap.lit, 128, 96, 96);
        std::printf("    lit_terrain_domain: spec_workflow die_diff=%d l0 die=(%u,%u,%u) hi=(%u,%u,%u); l1 b=(%u,%u,%u) hi=(%u,%u,%u)\n",
                    die_diff, die_l0[0], die_l0[1], die_l0[2], hi_l0[0], hi_l0[1], hi_l0[2],
                    b_lit[0], b_lit[1], b_lit[2], hi_l1[0], hi_l1[1], hi_l1[2]);
        JAGE_CHECK(die_diff <= 1);
        JAGE_CHECK(std::abs(static_cast<int>(hi_l0[2]) - static_cast<int>(die_l0[2])) >= 15);
        JAGE_CHECK(std::abs(static_cast<int>(hi_l1[0]) - static_cast<int>(b_lit[0])) <= 2 &&
                   std::abs(static_cast<int>(hi_l1[1]) - static_cast<int>(b_lit[1])) <= 2 &&
                   std::abs(static_cast<int>(hi_l1[2]) - static_cast<int>(b_lit[2])) <= 2);
    }

    // 2. Holes (TerrainGraphHoles) and far terrain (set_far) match built-in JAGE/Terrain within <= 1 channel level.
    auto capture_holes_and_far = [&](const std::string& surface_mat, std::vector<std::uint8_t>& px_hole, std::vector<std::uint8_t>& px_far, std::uint32_t& hole_draws) -> bool {
        rn::Renderer rnd(*dev);
        if (!rnd.init(error)) return false;
        auto near_r = tr::TerrainRenderer::create(rnd, wt, wg, 2, make_terrain_mat(surface_mat), error);
        jage::scene::WorldTerrain ft = wt;
        jage::scene::WorldGrid fg;
        fg.cell = 8192.0; fg.count_x = fg.count_z = 1;
        auto far_r = tr::TerrainRenderer::create(rnd, ft, fg, 1, tr::TerrainMaterial{}, error);
        if (!near_r || !far_r || !far_r->set_far(*near_r, error)) return false;
        tr::WorldTiles cut_tiles;
        if (!cut_tiles.open_function(wt, wg, &flat_zero, nullptr, error)) return false;
        cut_tiles.set_quads([](std::int64_t qx, std::int64_t qz, const void*) -> std::uint8_t {
            return (qx >= 56 && qx < 72 && qz >= 56 && qz < 72) ? tr::kCutQuad : 0u;
        }, nullptr);
        tr::RenderTile nt;
        if (!cut_tiles.bake(0, 0, nt, error) || !near_r->add(std::move(nt), error)) return false;
        std::vector<std::uint16_t> fcodes(131u * 131u, 0);
        std::vector<std::uint8_t> fquads(130u * 130u, 0);
        tr::RenderTile ftile;
        if (!tr::tile_from_codes(ft, 0, 0, fcodes, 1, fquads, ftile, error) || !far_r->add(std::move(ftile), error)) return false;
        tr::detail::Stage stage;
        tr::detail::stage_view(stage, tr::detail::kClearColor, 50.0f, 8000.0f);
        rn::RenderSettings s = tr::detail::check_settings(64, 64);
        tr::detail::aim(stage, {256, 30, 256}, {256, 0, 256}, {0, 0, -1});
        if (!rnd.render_to_image(stage.world, s, px_hole, error)) return false;
        hole_draws = near_r->stats().hole_draws;
        tr::detail::aim(stage, {768, 60, 256}, {768, 0, 256}, {0, 0, -1});
        return rnd.render_to_image(stage.world, s, px_far, error) && dev->gpu_errors() == 0;
    };
    std::vector<std::uint8_t> bh_px, bf_px, lh_px, lf_px;
    std::uint32_t bh_draws = 0, lh_draws = 0;
    JAGE_CHECK(capture_holes_and_far("", bh_px, bf_px, bh_draws));
    JAGE_CHECK(capture_holes_and_far(id_ws_mat, lh_px, lf_px, lh_draws));
    const auto lh_c = pixel_at(lh_px, 64, 32, 32);
    JAGE_CHECK(lh_c[0] == 255 && lh_c[1] == 0 && lh_c[2] == 255 && lh_draws > 0u);
    JAGE_CHECK(max_channel_diff(bh_px, lh_px) <= 1 && max_channel_diff(bf_px, lf_px) <= 1);

    // 2b. StreamedTerrain with non-identity tint_mat: red-tinted Lit shading on both far_r (before want/upload) and streamed near tile (after upload).
    {
        auto render_streamed = [&](const std::string& surface_mat, std::vector<std::uint8_t>& far_px, std::vector<std::uint8_t>& near_px) -> bool {
            rn::Renderer rnd(*dev);
            if (!rnd.init(error)) return false;
            jage::scene::WorldGrid sgrid;
            sgrid.cell = 512.0; sgrid.count_x = sgrid.count_z = 2;
            tr::TerrainMaterial tm = make_terrain_mat(surface_mat);
            auto st = tr::StreamedTerrain::create(rnd, flat_far_file(129, 512.0), sgrid, tm, 4, 16, error);
            if (st == nullptr || st->far_terrain() == nullptr) return false;
            tr::detail::Stage stage;
            tr::detail::stage_view(stage, tr::detail::kClearColor, 50.0f, 8000.0f, {0.25f, -0.80f, 0.55f});
            rn::set_reference_intensity(*stage.world.get<rn::Light>(stage.sun), 2.5f);
            tr::detail::aim(stage, {256.0f, 60.0f, 256.0f}, {256.0f, 0.0f, 256.0f}, {0.0f, 0.0f, -1.0f});
            rn::RenderSettings s = tr::detail::check_settings(64, 64);
            s.shadows = false;
            if (!rnd.render_to_image(stage.world, s, far_px, error)) return false;
            if (st->near_terrain().stats().resident != 0u || st->far_terrain()->stats().camera_nodes == 0u) return false;
            jage::streaming::ClientTerrainHead head;
            head.samples = 129; head.apron = 2; head.quantum = 1.0 / 1024.0;
            const std::vector<std::uint16_t> codes(133u * 133u, 0);
            const std::vector<std::uint8_t> quads(130u * 130u, 1);  // layer 1 (specular_off=true)
            const jage::streaming::ClientTerrain view{&head, codes, quads, {}, {}, {}};
            st->want(0, 0, 0, view);
            st->upload();
            if (!st->ready(0) || st->near_terrain().stats().resident != 1u) return false;
            if (!rnd.render_to_image(stage.world, s, near_px, error)) return false;
            return st->near_terrain().stats().camera_nodes > 0u && dev->gpu_errors() == 0;
        };
        std::vector<std::uint8_t> sb_far, sb_near, st_far, st_near;
        JAGE_CHECK(render_streamed("", sb_far, sb_near));
        JAGE_CHECK(render_streamed(tint_mat, st_far, st_near));
        const auto bf = pixel_at(sb_far, 64, 32, 32);
        const auto tf = pixel_at(st_far, 64, 32, 32);
        const auto bn = pixel_at(sb_near, 64, 32, 32);
        const auto tn = pixel_at(st_near, 64, 32, 32);
        std::printf("    lit_terrain_domain streamed: far b=(%u,%u,%u) t=(%u,%u,%u); near b=(%u,%u,%u) t=(%u,%u,%u)\n",
                    bf[0], bf[1], bf[2], tf[0], tf[1], tf[2], bn[0], bn[1], bn[2], tn[0], tn[1], tn[2]);
        JAGE_CHECK(bf[0] > 40 && std::abs(static_cast<int>(tf[0]) - static_cast<int>(bf[0])) <= 2);
        JAGE_CHECK(static_cast<int>(bf[1]) - static_cast<int>(tf[1]) >= 25 && static_cast<int>(bf[2]) - static_cast<int>(tf[2]) >= 25);
        JAGE_CHECK(bn[0] > 40 && std::abs(static_cast<int>(tn[0]) - static_cast<int>(bn[0])) <= 2);
        JAGE_CHECK(static_cast<int>(bn[1]) - static_cast<int>(tn[1]) >= 25 && static_cast<int>(bn[2]) - static_cast<int>(tn[2]) >= 25);
    }

    // 3. Low-profile draw with Lit terrain graph (Texture2D + Global) succeeds with 0 GPU errors.
    if (!rn::runs_low_profile(dev->capabilities().backend)) {
        std::printf("%s", rn::kLowProfileSkipped);
    } else {
        const std::string previous_profile = jage::shaders::default_profile();
        struct RestoreProfile { std::string p; ~RestoreProfile() { jage::shaders::set_default_profile(p); } } restore_profile{previous_profile};
        jage::shaders::set_default_profile("low");
        rn::Renderer rnd(*dev);
        JAGE_CHECK(rnd.init(error));
        tr::TerrainMaterial tm = make_terrain_mat(tint_mat);
        tm.normal_maps = false;
        auto terr = tr::TerrainRenderer::create(rnd, wt, wg, 1, tm, error);
        JAGE_CHECK(terr != nullptr);
        if (terr != nullptr) {
            tr::RenderTile tile;
            JAGE_CHECK(tiles.bake(0, 0, tile, error) && terr->add(std::move(tile), error));
            tr::detail::Stage stage;
            tr::detail::stage_view(stage, tr::detail::kClearColor, 50.0f, 2000.0f);
            tr::detail::aim(stage, {256, 40, 256}, {256, 0, 256}, {0, 0, -1});
            rn::RenderSettings s = tr::detail::check_settings(64, 64);
            std::vector<std::string> issues;
            rn::render_settings_from_json(rn::renderer_profile_defaults("low"), s, issues);
            s.width = 64; s.height = 64; s.post = false;
            std::vector<std::uint8_t> px;
            JAGE_CHECK(rnd.render_to_image(stage.world, s, px, error));
            const auto c = pixel_at(px, 64, 32, 32);
            JAGE_CHECK(!(c[0] == 255 && c[1] == 0 && c[2] == 255) && dev->gpu_errors() == 0);
        }
    }
}

namespace {

// The repetition of a top-down still: the luma high-passed by a 31-pixel box, Hann-windowed, its autocorrelation over the
// zero lag, the largest on the ring `lag` pixels out (3 pixels wide)
double ring_autocorrelation(const std::vector<std::uint8_t>& px, std::uint32_t side, double lag) {
    const int n = static_cast<int>(side);
    constexpr int kBox = 15;
    std::vector<double> luma(static_cast<std::size_t>(side) * side), rows(luma.size()), c(luma.size());
    for (std::size_t i = 0; i < luma.size(); ++i) luma[i] = 0.2126 * px[i * 4] + 0.7152 * px[i * 4 + 1] + 0.0722 * px[i * 4 + 2];
    const auto at = [n](int y, int x) { return static_cast<std::size_t>(((y % n) + n) % n) * static_cast<std::size_t>(n) + static_cast<std::size_t>(((x % n) + n) % n); };
    for (int y = 0; y < n; ++y)
        for (int x = 0; x < n; ++x) { double sum = 0; for (int u = -kBox; u <= kBox; ++u) sum += luma[at(y, x + u)]; rows[at(y, x)] = sum; }
    double mean = 0;
    for (int y = 0; y < n; ++y)
        for (int x = 0; x < n; ++x) {
            double sum = 0;
            for (int v = -kBox; v <= kBox; ++v) sum += rows[at(y + v, x)];
            c[at(y, x)] = luma[at(y, x)] - sum / ((2 * kBox + 1) * (2 * kBox + 1));
            mean += c[at(y, x)];
        }
    mean /= static_cast<double>(c.size());
    const auto hann = [n](int i) { return 0.5 - 0.5 * std::cos(2.0 * 3.141592653589793 * i / (n - 1)); };
    for (int y = 0; y < n; ++y)
        for (int x = 0; x < n; ++x) c[at(y, x)] = (c[at(y, x)] - mean) * hann(y) * hann(x);
    double zero = 0;
    for (const double v : c) zero += v * v;
    double best = 0;
    const int reach = static_cast<int>(std::ceil(lag + 3));
    for (int dy = 0; dy <= reach; ++dy)
        for (int dx = -reach; dx <= reach; ++dx) {
            if (std::fabs(std::hypot(dy, dx) - lag) >= 3.0 || (dy == 0 && dx < 0)) continue;
            double sum = 0;
            for (int y = 0; y + dy < n; ++y)
                for (int x = std::max(0, -dx); x < n && x + dx < n; ++x) sum += c[at(y, x)] * c[at(y + dy, x + dx)];
            best = std::max(best, sum / zero);
        }
    return best;
}

}  // namespace

// A bound surface graph reads the layers through stochastic sampling's cells as the built-in terrain does, its mask form too:
// top-down from 60 m over a 4 m layer, the repeat's autocorrelation at the 4 m lag falls as the built-in terrain's does
JAGE_TEST(surface_hook, stochastic_cells_break_the_4_m_layer_repeat_through_a_bound_surface_graph) {
    auto dev = jage::test::create_native_device("terrain-surface-hook-cells");
    if (!dev) return;
    namespace sg = jage::shadergraph;
    const jage::test::TempDir dir_tmp("terrain-surface-hook-cells", true);
    std::string error;
    jage::scene::WorldTerrain wt;
    wt.set = true; wt.samples = 513; wt.quantum = 1.0 / 1024.0; wt.layers = {"l0"};
    jage::scene::WorldGrid wg;
    wg.cell = 512.0; wg.count_x = wg.count_z = 1;
    tr::WorldTiles tiles;
    JAGE_CHECK(tiles.open_function(wt, wg, &flat_zero, nullptr, error));
    sg::Graph g = sg::new_graph("cells", sg::TargetMaterial::Unlit);
    std::string ts_id, base_id;
    JAGE_CHECK(sg::add_node(g, "TerrainSurface", 0, 0, jage::core::json::Value(jage::core::json::Object{}), ts_id, error));
    for (const std::string& b : g.fragment_blocks) if (g.find_node(b)->setting("descriptor") == "SurfaceDescription.BaseColor") base_id = b;
    JAGE_CHECK(sg::connect(g, ts_id, 0, base_id, 0, error));
    const std::string mat_file = write_terrain_hook_pair(dir_tmp.path(), "cells", g);
    // a hashed grey of 32 x 32 texels every 4 m, seen from 60 m at the still's 15.59 pixels a metre
    jage::assets::Image noise = solid_rgba(32, 0, 0, 0, 255);
    std::uint32_t seed = 12345u;
    for (std::size_t i = 0; i < noise.pixels.size(); i += 4) {
        seed = seed * 1664525u + 1013904223u;
        noise.pixels[i] = noise.pixels[i + 1] = noise.pixels[i + 2] = static_cast<std::uint8_t>(40u + ((seed >> 24) * 176u) / 255u);
    }
    constexpr std::uint32_t kSide = 384;
    constexpr double kHeight = 60.0;
    const double per_metre = 1080.0 / (2.0 * 60.0 * std::tan(3.141592653589793 / 6.0));
    const float fov = static_cast<float>(2.0 * std::atan(kSide / (2.0 * kHeight * per_metre)) * 180.0 / 3.141592653589793);
    struct Run { const char* name; bool graph, cells, masks; };
    constexpr Run kRuns[] = {{"built-in, cells", false, true, false}, {"graph, plain", true, false, false}, {"graph, cells", true, true, false}, {"graph, cells and masks", true, true, true}};
    std::vector<std::uint8_t> frames[std::size(kRuns)];
    double corr[std::size(kRuns)]{};
    std::uint32_t mask_layers = 0;
    for (std::size_t k = 0; k < std::size(kRuns); ++k) {
        rn::Renderer rnd(*dev);
        JAGE_CHECK(rnd.init(error));
        tr::TerrainMaterial tm;
        tm.compression = tr::LayerCompression::None;
        tm.normal_maps = false;
        tr::TerrainLayer l;
        l.albedo = noise;
        l.tile_x = l.tile_z = 4.0f;
        tm.layers.push_back(std::move(l));
        if (kRuns[k].masks) { tr::synthetic_masks(tm.layers, 32); tm.height_blend = 0.25f; }
        tm.stochastic.enabled = kRuns[k].cells;
        if (kRuns[k].graph) { tm.surface_material = mat_file; tm.assets_dir = dir_tmp.path(); }
        auto terr = tr::TerrainRenderer::create(rnd, wt, wg, 1, tm, error);
        JAGE_CHECK(terr != nullptr);
        if (terr == nullptr) return;
        if (kRuns[k].masks) mask_layers = terr->stats().mask_layers;
        tr::RenderTile tile;
        JAGE_CHECK(tiles.bake(0, 0, tile, error) && terr->add(std::move(tile), error));
        tr::detail::Stage stage;
        tr::detail::stage_view(stage, tr::detail::kClearColor, fov, 2000.0f, {0.0f, -1.0f, 0.0f});
        tr::detail::aim(stage, {256, static_cast<float>(kHeight), 256}, {256, 0, 256}, {0, 0, -1});
        rn::RenderSettings s = tr::detail::check_settings(kSide, kSide);
        s.shadows = false;
        for (int f = 0; f < 2; ++f) JAGE_CHECK(rnd.render_to_image(stage.world, s, frames[k], error));
        corr[k] = ring_autocorrelation(frames[k], kSide, 4.0 * per_metre);
        std::printf("    %s: autocorrelation at the 4 m lag %.4f\n", kRuns[k].name, corr[k]);
    }
    std::size_t moved = 0;
    for (std::size_t i = 0; i + 2 < frames[1].size() && i + 2 < frames[2].size(); i += 4)
        if (frames[1][i] != frames[2][i] || frames[1][i + 1] != frames[2][i + 1] || frames[1][i + 2] != frames[2][i + 2]) ++moved;
    std::printf("    the cells move %zu of %u pixels of the graph's plain tiling; %u mask layers\n", moved, kSide * kSide, mask_layers);
    JAGE_CHECK(corr[1] > 0.5);
    JAGE_CHECK(moved > kSide * kSide / 2);
    JAGE_CHECK(corr[0] < 0.1 && corr[2] < 0.1 && corr[3] < 0.1);
    JAGE_CHECK(std::fabs(corr[2] - corr[0]) < 0.05);
    JAGE_CHECK(mask_layers == (dev->capabilities().binding == r::BindingModel::TextureSlots ? 0u : 1u));
}

// Low and deck tiers disable stochastic sampling: both built-in terrain and a bound surface graph equal plain tiling bit for bit.
JAGE_TEST(material_off, low_and_deck_tiers_draw_plain_tiling_bit_for_bit) {
    auto dev = jage::test::create_native_device("terrain-stochastic-tier-rule");
    if (!dev) return;
    namespace sg = jage::shadergraph;
    std::vector<std::string> issues;
    rn::RenderSettings low_s, deck_s, med_s, high_s;
    rn::render_settings_from_json(rn::quality_preset("low"), low_s, issues);
    rn::render_settings_from_json(rn::renderer_profile_defaults("deck"), deck_s, issues);
    rn::render_settings_from_json(rn::quality_preset("medium"), med_s, issues);
    rn::render_settings_from_json(rn::quality_preset("high"), high_s, issues);
    JAGE_CHECK(issues.empty() && !low_s.terrain_stochastic && !deck_s.terrain_stochastic && med_s.terrain_stochastic && high_s.terrain_stochastic);

    const jage::test::TempDir dir_tmp("terrain-stochastic-tier-rule", true);
    std::string error;
    jage::scene::WorldTerrain wt;
    wt.set = true; wt.samples = 513; wt.quantum = 1.0 / 1024.0; wt.layers = {"l0"};
    jage::scene::WorldGrid wg;
    wg.cell = 512.0; wg.count_x = wg.count_z = 1;
    tr::WorldTiles tiles;
    JAGE_CHECK(tiles.open_function(wt, wg, &flat_zero, nullptr, error));

    sg::Graph g = sg::new_graph("tier_cells", sg::TargetMaterial::Unlit);
    std::string ts_id, base_id;
    JAGE_CHECK(sg::add_node(g, "TerrainSurface", 0, 0, jage::core::json::Value(jage::core::json::Object{}), ts_id, error));
    for (const std::string& b : g.fragment_blocks) if (g.find_node(b)->setting("descriptor") == "SurfaceDescription.BaseColor") base_id = b;
    JAGE_CHECK(sg::connect(g, ts_id, 0, base_id, 0, error));
    const std::string mat_file = write_terrain_hook_pair(dir_tmp.path(), "tier_cells", g);

    jage::assets::Image pattern = solid_rgba(32, 0, 0, 0, 255);
    std::uint32_t seed = 54321u;
    for (std::size_t i = 0; i < pattern.pixels.size(); i += 4) {
        seed = seed * 1664525u + 1013904223u;
        pattern.pixels[i] = pattern.pixels[i + 1] = pattern.pixels[i + 2] = static_cast<std::uint8_t>(40u + ((seed >> 24) * 176u) / 255u);
    }

    constexpr std::uint32_t kW = 192, kH = 192;
    for (const bool use_graph : {false, true}) {
        const auto render_one = [&](bool table_cells, bool material_stochastic, bool frame_stochastic, std::vector<std::uint8_t>& out) {
            rn::Renderer rnd(*dev);
            JAGE_CHECK(rnd.init(error));
            tr::TerrainMaterial tm;
            tm.compression = tr::LayerCompression::None;
            tm.normal_maps = false;
            tm.mask_maps = false;
            tm.stochastic_sampling = material_stochastic;
            tm.stochastic.enabled = table_cells;
            tr::TerrainLayer l;
            l.albedo = pattern;
            l.tile_x = l.tile_z = 4.0f;
            tm.layers.push_back(std::move(l));
            if (use_graph) { tm.surface_material = mat_file; tm.assets_dir = dir_tmp.path(); }
            auto terr = tr::TerrainRenderer::create(rnd, wt, wg, 1, tm, error);
            JAGE_CHECK(terr != nullptr);
            if (terr == nullptr) return;
            tr::RenderTile tile;
            JAGE_CHECK(tiles.bake(0, 0, tile, error) && terr->add(std::move(tile), error));
            tr::detail::Stage stage;
            tr::detail::stage_view(stage, tr::detail::kClearColor, 50.0f, 2000.0f, {0.0f, -1.0f, 0.0f});
            tr::detail::aim(stage, {256, 30, 256}, {256, 0, 256}, {0, 0, -1});
            rn::RenderSettings s = tr::detail::check_settings(kW, kH);
            s.shadows = false;
            s.terrain_stochastic = frame_stochastic;
            for (int f = 0; f < 2; ++f) JAGE_CHECK(rnd.render_to_image(stage.world, s, out, error));
        };
        std::vector<std::uint8_t> plain, high_cells, deck_create, runtime_off;
        render_one(false, true, true, plain);
        render_one(true, true, true, high_cells);
        render_one(true, deck_s.terrain_stochastic, deck_s.terrain_stochastic, deck_create);
        render_one(true, true, false, runtime_off);
        std::size_t moved = 0, diff_deck = 0, diff_rt = 0;
        for (std::size_t i = 0; i < plain.size(); ++i) {
            if (plain[i] != high_cells[i]) ++moved;
            if (plain[i] != deck_create[i]) ++diff_deck;
            if (plain[i] != runtime_off[i]) ++diff_rt;
        }
        std::printf("    %s: high cells moved %zu bytes; deck tier diff %zu; runtime off diff %zu\n",
                    use_graph ? "graph" : "built-in", moved, diff_deck, diff_rt);
        JAGE_CHECK(moved > plain.size() / 4);
        JAGE_CHECK(diff_deck == 0);
        JAGE_CHECK(diff_rt == 0);
    }
}

namespace {
// rolling ground up to 24 m with a 30 m wall along x = 300, so the sun's shadow falls across the view
float rolling_ground(std::int64_t sx, std::int64_t sz, const void*) {
    const float x = static_cast<float>(sx), z = static_cast<float>(sz);
    const float roll = 12.0f + 8.0f * std::sin(x * 0.045f) * std::cos(z * 0.06f) + 4.0f * std::sin((x + z) * 0.11f);
    return sx >= 298 && sx <= 302 ? roll + 30.0f : roll;
}
}  // namespace

// The world terrain takes Lit's reduced lighting where the frame's settings take it (the low and deck tiers' forms, manual 15, "Terrain"):
// its forward fragments carry JAGE_TERRAIN_REDUCED and the shadow kernel, a frame of the full lighting carries neither, same picture.
JAGE_TEST(material_off, the_low_forms_light_the_terrain_through_the_reduced_lighting_and_keep_the_picture) {
    auto dev = jage::test::create_native_device("terrain-reduced-lighting");
    if (!dev) return;
    namespace sh = jage::shaders;
    namespace p = jage::platform;
    std::vector<std::string> issues;
    rn::RenderSettings low_s, deck_s, high_s;
    rn::render_settings_from_json(rn::quality_preset("low"), low_s, issues);
    rn::render_settings_from_json(rn::renderer_profile_defaults("deck"), deck_s, issues);
    rn::render_settings_from_json(rn::quality_preset("high"), high_s, issues);
    JAGE_CHECK(issues.empty() && low_s.low_forms && deck_s.low_forms && !high_s.low_forms && low_s.shadow_filter == 1 && deck_s.shadow_filter == 1);

    std::string error;
    jage::scene::WorldTerrain wt;
    wt.set = true; wt.samples = 513; wt.quantum = 1.0 / 1024.0; wt.layers = {"l0", "l1"};
    jage::scene::WorldGrid wg;
    wg.cell = 512.0; wg.count_x = wg.count_z = 1;
    tr::WorldTiles tiles;
    JAGE_CHECK(tiles.open_function(wt, wg, &rolling_ground, nullptr, error));
    const jage::test::TempDir log_tmp("terrain-reduced-lighting");
    // the defines of every forward fragment of the world terrain a frame asked
    const auto forward_defines = [&](const std::string& log) {
        std::vector<std::vector<std::string>> out;
        std::string text;
        if (!p::read_text(log, text)) return out;
        for (std::size_t at = 0; at < text.size();) {
            const std::size_t end = std::min(text.find('\n', at), text.size());
            const std::string line = text.substr(at, end - at);
            at = end + 1;
            const std::size_t tab = line.find('\t', line.find('\t') + 1);
            sh::CompileRequest req;
            if (tab == std::string::npos || !sh::parse_request_line(std::string_view(line).substr(tab + 1), req) || req.stage != sh::Stage::Fragment) continue;
            if (req.source_path.find("terrain_cdlod.slang") != std::string::npos && (req.entry == "fsTerrain" || req.entry == "fsTerrainHoles")) out.push_back(req.defines);
        }
        return out;
    };
    const auto has = [](const std::vector<std::string>& defs, std::string_view d) { return std::find(defs.begin(), defs.end(), d) != defs.end(); };
    constexpr std::uint32_t kW = 256, kH = 144;
    // `variants`: the variant of every terrain bucket the frame drew
    bool profile_low = false;  // the low profile alone (the GL classes): the full frame takes the low forms too
    const auto render_one = [&](bool low_forms, std::uint32_t filter, const std::string& log, std::vector<std::uint8_t>& out, std::vector<std::uint32_t>& variants) {
        rn::Renderer rnd(*dev);
        JAGE_CHECK(rnd.init(error));
        profile_low = rnd.low_profile();
        tr::TerrainMaterial tm;
        tm.compression = tr::LayerCompression::None;
        tm.normal_maps = false;
        tm.mask_maps = false;
        tm.stochastic_sampling = false;
        for (const std::uint8_t tone : {std::uint8_t{150}, std::uint8_t{96}}) {
            tr::TerrainLayer l;
            l.albedo = solid_rgba(32, tone, static_cast<std::uint8_t>(tone + 20), 90, 255);
            l.tile_x = l.tile_z = 4.0f;
            tm.layers.push_back(std::move(l));
        }
        auto terr = tr::TerrainRenderer::create(rnd, wt, wg, 1, tm, error);
        JAGE_CHECK(terr != nullptr);
        if (terr == nullptr) return;
        tr::RenderTile tile;
        JAGE_CHECK(tiles.bake(0, 0, tile, error) && terr->add(std::move(tile), error));
        tr::detail::Stage stage;
        tr::detail::stage_view(stage, tr::detail::kClearColor, 50.0f, 2000.0f, {-0.8f, -0.45f, -0.2f});
        tr::detail::aim(stage, {360, 70, 200}, {280, 20, 280});
        rn::RenderSettings s = tr::detail::check_settings(kW, kH);
        s.low_forms = low_forms;
        s.shadow_filter = filter;
        s.shadow_penumbra = rn::ShadowPenumbraTier::Off;  // the low and deck tiers' value
        sh::set_request_log(log);
        const std::uint64_t errors = jage::core::diagnostic_counts().error;
        for (int f = 0; f < 2; ++f) JAGE_CHECK(rnd.render_to_image(stage.world, s, out, error));
        // the frame's pipelines are the ones the census of these settings lists: no key reported as unlisted
        JAGE_CHECK(jage::core::diagnostic_counts().error == errors);
        sh::set_request_log("");
        for (const rn::Bucket& b : rnd.buckets()) if (b.shader == rn::kTerrainShader || b.shader == rn::kTerrainHolesShader) variants.push_back(b.variant);
    };
    for (const std::uint32_t filter : {1u, 0u, 2u}) {
        std::vector<std::uint8_t> full, reduced;
        std::vector<std::uint32_t> full_variants, low_variants;
        const std::string tag = std::to_string(filter);
        const std::string full_log = log_tmp.child("full-" + tag + ".txt"), low_log = log_tmp.child("low-" + tag + ".txt");
        render_one(false, filter, full_log, full, full_variants);
        render_one(true, filter, low_log, reduced, low_variants);
        // the buckets drawn: the reduced form and the kernel bit in the low frame, neither in the full one
        const std::uint32_t kernel_bit = filter == 0u ? rn::kLitPcf0 : filter == 1u ? rn::kLitPcf1 : 0u;
        JAGE_CHECK(!full_variants.empty() && !low_variants.empty());
        for (const std::uint32_t v : full_variants) JAGE_CHECK((v & rn::kTerrainFrameBits) == (profile_low ? (rn::kLitReduced | kernel_bit) : 0u));
        for (const std::uint32_t v : low_variants) JAGE_CHECK((v & rn::kTerrainFrameBits) == (rn::kLitReduced | kernel_bit));
        const auto full_defs = forward_defines(full_log), low_defs = forward_defines(low_log);
        const std::string kernel = "JAGE_TERRAIN_PCF=" + tag;
        for (const auto& d : full_defs) JAGE_CHECK(profile_low || (!has(d, "JAGE_TERRAIN_REDUCED=1") && !has(d, "JAGE_TERRAIN_PCF=0") && !has(d, "JAGE_TERRAIN_PCF=1")));
        // the kernel is fixed at compile time where the filter is 0 or 1, read from the record above that; the shadow pass's variant asks the full form's stages too
        std::size_t reduced_asked = 0;
        for (const auto& d : low_defs) {
            if (!has(d, "JAGE_TERRAIN_REDUCED=1")) continue;
            ++reduced_asked;
            JAGE_CHECK(has(d, kernel) == (filter < 2u));
        }
        JAGE_CHECK(reduced_asked >= 1);
        JAGE_CHECK(full.size() == static_cast<std::size_t>(kW) * kH * 4 && reduced.size() == full.size());
        if (full.size() != reduced.size() || full.empty()) return;
        std::size_t differing = 0, lit = 0, shadowed = 0, tipped = 0;
        int worst = 0;
        for (std::size_t i = 0; i < full.size(); i += 4) {
            const int luma = full[i] + full[i + 1] + full[i + 2];
            lit += luma > 300 ? 1u : 0u;
            shadowed += luma > 30 && luma < 150 ? 1u : 0u;
            int apart = 0;
            for (std::size_t c = 0; c < 3; ++c) {
                const int d = std::abs(static_cast<int>(full[i + c]) - static_cast<int>(reduced[i + c]));
                differing += d != 0 ? 1u : 0u;
                apart = std::max(apart, d);
            }
            tipped += apart > 1 ? 1u : 0u;
            worst = std::max(worst, apart);
        }
        std::printf("    filter %u: %zu forward fragments asked in the full frame, %zu in the low one, %zu of them reduced; %zu bytes differ, at most %d of 255; %zu sunlit and %zu shadowed pixels\n", filter, full_defs.size(), low_defs.size(), reduced_asked, differing,
                    worst, lit, shadowed);
        // both the sunlit ground and the wall's shadow are in the view, so the kernel and the main light are compared
        JAGE_CHECK(lit > static_cast<std::size_t>(kW) * kH / 8 && shadowed > static_cast<std::size_t>(kW) * kH / 50);
        // the narrow filter works the receiver's depth out another way, so a texel exactly at that depth may compare differently
        JAGE_CHECK(tipped <= (filter < 2u ? 4u : 0u));
    }
}

// The camera draws its nodes front to back whatever order the tiles took their slots in, so ground behind a hill fails the depth
// test before its fragment is shaded; the selection itself keeps its order, which the shadow views' draws hash.
JAGE_TEST(material_off, the_camera_draws_its_nodes_front_to_back_whatever_the_slots_order) {
    auto dev = jage::test::create_native_device("terrain-front-to-back");
    if (!dev) return;
    std::string error;
    rn::Renderer rnd(*dev);
    JAGE_CHECK(rnd.init(error));
    tr::WorldTiles tiles;
    JAGE_CHECK(tiles.open_synthetic(2, 2, 512, 513, 1, error));
    std::unique_ptr<tr::TerrainRenderer> t = tr::TerrainRenderer::create(rnd, tiles.terrain(), tiles.grid(), 4, tr::TerrainMaterial{}, error);
    JAGE_CHECK(t != nullptr);
    if (t == nullptr) return;
    // the farthest tile takes the first slot, the camera's own the last
    for (const auto& [x, z] : {std::pair{1u, 1u}, std::pair{0u, 1u}, std::pair{1u, 0u}, std::pair{0u, 0u}}) {
        tr::RenderTile tile;
        JAGE_CHECK(tiles.bake(x, z, tile, error) && t->add(std::move(tile), error));
    }
    tr::detail::Stage stage;
    tr::detail::stage_view(stage, tr::detail::kClearColor, 60.0f, 4000.0f);
    const jage::schema::Vec3 eye{60, 140, 60};
    tr::detail::aim(stage, eye, {700, 40, 700});
    const rn::RenderSettings s = tr::detail::check_settings(160, 90);
    std::vector<std::uint8_t> image;
    for (int f = 0; f < 2; ++f) JAGE_CHECK(rnd.render_to_image(stage.world, s, image, error));
    const std::vector<tr::TerrainNode>& nodes = t->last_nodes();
    const std::span<const std::uint32_t> order = t->last_draw_order();
    JAGE_CHECK(order.size() == t->stats().camera_nodes && order.size() > 16 && order.size() <= nodes.size());
    const jage::schema::Vec3 origin = rnd.render_origin();
    const jage::schema::Vec3 cam{eye.x - origin.x, eye.y - origin.y, eye.z - origin.z};
    const auto nearest = [&](const tr::TerrainNode& n) {
        const float dx = std::max({n.lo.x - cam.x, 0.0f, cam.x - n.hi.x}), dy = std::max({n.lo.y - cam.y, 0.0f, cam.y - n.hi.y}), dz = std::max({n.lo.z - cam.z, 0.0f, cam.z - n.hi.z});
        return std::sqrt(dx * dx + dy * dy + dz * dz);
    };
    std::size_t backward = 0, selection_backward = 0, distinct = 0;
    std::set<std::uint32_t> seen;
    float first = 0, last = 0;
    for (std::size_t k = 0; k < order.size(); ++k) {
        JAGE_CHECK(order[k] < nodes.size());
        if (order[k] >= nodes.size()) return;
        const tr::TerrainNode& n = nodes[order[k]];
        if (k == 0) first = nearest(n);
        last = nearest(n);
        // a step back by more than a float's rounding of the distance, within the plain or the cut nodes
        if (k > 0 && nodes[order[k - 1]].cut == n.cut && nearest(n) < nearest(nodes[order[k - 1]]) - 1e-3f) ++backward;
        if (seen.insert(order[k]).second) ++distinct;
    }
    for (std::size_t k = 1; k < nodes.size(); ++k) if (nearest(nodes[k]) < nearest(nodes[k - 1]) - 1e-3f) ++selection_backward;
    std::printf("    %zu of %zu selected nodes drawn from %.1f m to %.1f m, %zu steps back; the selection itself steps back %zu times\n", order.size(), nodes.size(), static_cast<double>(first),
                static_cast<double>(last), backward, selection_backward);
    JAGE_CHECK(distinct == order.size() && backward == 0 && last > first + 200.0f);
    // the control: in slot order the far tile's nodes come first, so the selection is not front to back by itself
    JAGE_CHECK(selection_backward > 0 && nodes.front().slot == 0);
}

// The terrain selects its nodes by the cull projection: the same nodes over the temporal method's eight phases, and a reference frame
// shifted by half the image selects those nodes too (both padded by a pixel, neither shifted).
JAGE_TEST(jitter, the_terrain_selects_its_nodes_by_the_cull_projection) {
    auto dev = jage::test::create_native_device("terrain-jitter");
    if (!dev) return;
    std::string error;
    rn::Renderer rnd(*dev);
    JAGE_CHECK(rnd.init(error));
    tr::WorldTiles tiles;
    JAGE_CHECK(tiles.open_synthetic(2, 2, 512, 513, 1, error));
    std::unique_ptr<tr::TerrainRenderer> t = tr::TerrainRenderer::create(rnd, tiles.terrain(), tiles.grid(), 4, tr::TerrainMaterial{}, error);
    JAGE_CHECK(t != nullptr);
    if (t == nullptr) return;
    for (std::uint32_t z = 0; z < 2; ++z)
        for (std::uint32_t x = 0; x < 2; ++x) {
            tr::RenderTile tile;
            JAGE_CHECK(tiles.bake(x, z, tile, error) && t->add(std::move(tile), error));
        }
    jage::ecs::World world;
    const auto cam = world.create<jage::scene::Transform, rn::Camera>();
    world.get<jage::scene::Transform>(cam)->position = {150, 90, 150};
    world.get<jage::scene::Transform>(cam)->rotation = jage::terrain::detail::look(jage::terrain::detail::unit({1, -0.35f, 1}), {0, 1, 0});
    world.get<rn::Camera>(cam)->far_plane = 4000;
    rn::RenderSettings s;
    s.width = 96; s.height = 54;
    s.shadows = false;
    std::vector<std::uint8_t> px;
    JAGE_CHECK(rnd.render_to_image(world, s, px, error));
    const std::uint32_t plain = t->stats().camera_nodes;
    rn::RenderSettings shifted = s;
    shifted.reference_offset = true;
    shifted.reference_offset_pixels[0] = static_cast<float>(s.width) / 2;
    JAGE_CHECK(rnd.render_to_image(world, shifted, px, error));
    const std::uint32_t in_shift = t->stats().camera_nodes;
    rn::RenderSettings temporal = s;
    temporal.aa_method = rn::AaMethod::Temporal;
    std::uint32_t lowest = 0xFFFFFFFFu, highest = 0;
    for (int f = 0; f < 8; ++f) {
        JAGE_CHECK(rnd.render_to_image(world, temporal, px, error));
        lowest = std::min(lowest, t->stats().camera_nodes);
        highest = std::max(highest, t->stats().camera_nodes);
    }
    std::printf("    camera nodes: %u without the pixel's pad, %u under a shift of half the image, %u to %u over eight phases\n", plain, in_shift, lowest, highest);
    JAGE_CHECK(plain > 0 && lowest == highest && in_shift == lowest);
}

// A still camera under the temporal method's jitter: the terrain's own forward entry, an Unlit surface graph's
// (sg_terrain_forward_unlit) and a Lit surface graph's (sg_terrain_forward_lit) write zero motion in every phase.
JAGE_TEST(jitter, the_terrain_and_its_surface_graphs_write_zero_motion_under_jitter) {
    auto dev = jage::test::create_native_device("terrain-jitter-motion");
    if (!dev) return;
    namespace sg = jage::shadergraph;
    const jage::test::TempDir dir_tmp("terrain-jitter-assets", true);
    const std::string& assets_dir = dir_tmp.path();
    std::string error;
    jage::scene::WorldTerrain wt;
    wt.set = true; wt.samples = 513; wt.quantum = 1.0 / 1024.0; wt.layers = {"l0"};
    jage::scene::WorldGrid wg;
    wg.cell = 512.0; wg.count_x = wg.count_z = 1;
    tr::WorldTiles flat_tiles;
    JAGE_CHECK(flat_tiles.open_function(wt, wg, &flat_zero, nullptr, error));
    sg::Graph g = sg::new_graph("jitter", sg::TargetMaterial::Unlit);
    std::string ts_id, base_id;
    JAGE_CHECK(sg::add_node(g, "TerrainSurface", 0, 0, jage::core::json::Value(jage::core::json::Object{}), ts_id, error));
    for (const std::string& b : g.fragment_blocks) if (g.find_node(b)->setting("descriptor") == "SurfaceDescription.BaseColor") base_id = b;
    JAGE_CHECK(sg::connect(g, ts_id, 0, base_id, 0, error));
    const std::string mat_file = write_terrain_hook_pair(assets_dir, "jitter", g);
    sg::Graph lg = sg::new_graph("jitter-lit", sg::TargetMaterial::Lit);
    std::string lts_id;
    JAGE_CHECK(sg::add_node(lg, "TerrainSurface", 0, 0, jage::core::json::Value(jage::core::json::Object{}), lts_id, error));
    for (const std::string& b : lg.fragment_blocks)
        if (lg.find_node(b)->setting("descriptor") == "SurfaceDescription.BaseColor") JAGE_CHECK(sg::connect(lg, lts_id, 0, b, 0, error));
    const std::string lit_file = write_terrain_hook_pair(assets_dir, "jitter_lit", lg);
    const char* const names[] = {"terrain material", "Unlit surface graph", "Lit surface graph"};
    for (const int variant : {0, 1, 2}) {
        rn::Renderer rnd(*dev);
        JAGE_CHECK(rnd.init(error));
        tr::TerrainMaterial tm;
        tm.compression = tr::LayerCompression::None;
        tr::TerrainLayer l;
        l.albedo = solid_rgba(32, 128, 128, 128, 255);
        l.tile_x = l.tile_z = 16.0f;
        tm.layers.push_back(std::move(l));
        if (variant != 0) { tm.surface_material = variant == 1 ? mat_file : lit_file; tm.assets_dir = assets_dir; }
        auto terr = tr::TerrainRenderer::create(rnd, wt, wg, 1, tm, error);
        JAGE_CHECK(terr != nullptr);
        if (terr == nullptr) continue;
        tr::RenderTile tile;
        JAGE_CHECK(flat_tiles.bake(0, 0, tile, error) && terr->add(std::move(tile), error));
        auto reader = std::make_unique<rn::test::VelocityReader>(*dev);
        rn::test::VelocityReader* velocity = reader.get();
        rnd.add_feature(std::move(reader));
        tr::detail::Stage stage;
        tr::detail::stage_view(stage, tr::detail::kClearColor, 50.0f, 2000.0f);
        tr::detail::aim(stage, {256, 40, 300}, {256, 0, 200}, {0, 1, 0});
        rn::RenderSettings s = tr::detail::check_settings(64, 64);
        s.aa_method = rn::AaMethod::Temporal;
        std::vector<std::uint8_t> px;
        float largest = 0;
        std::uint32_t nodes = 0;
        for (int f = 0; f < 8; ++f) {
            JAGE_CHECK(rnd.render_to_image(stage.world, s, px, error));
            JAGE_CHECK(velocity->saw_velocity);
            for (const float v : velocity->pixels()) largest = std::max(largest, std::fabs(v));
            nodes = terr->stats().camera_nodes;
        }
        std::printf("    %s: %u camera nodes, the largest motion over eight phases %.5f pixels\n", names[variant], nodes, static_cast<double>(largest));
        JAGE_CHECK(nodes > 0 && largest < 0.01f);
    }
}

namespace {
void sample_function_on(std::unique_ptr<r::Device> dev) {
    if (!dev) return;
    std::string error;
    rn::Renderer rnd(*dev);
    JAGE_CHECK(rnd.init(error));

    jage::scene::WorldTerrain wt;
    wt.set = true;
    wt.samples = 129;
    wt.base = -10.0;
    wt.quantum = 1.0 / 256.0;
    wt.layers = {"grass", "path"};
    jage::scene::WorldGrid wg;
    wg.cell = 128.0;
    wg.count_x = 2;
    wg.count_z = 2;

    auto plane_height = [](std::int64_t sx, std::int64_t sz, const void*) -> float {
        return static_cast<float>(sx * 3 + sz * 2) * (1.0f / 64.0f);
    };
    auto path_quads = [](std::int64_t qx, std::int64_t qz, const void*) -> std::uint8_t {
        if (qx == 10 && qz == 10) return tr::kCutQuad;
        return std::abs(qx - qz) <= 1 ? 1u : 0u;
    };

    tr::WorldTiles tiles;
    JAGE_CHECK(tiles.open_function(wt, wg, plane_height, nullptr, error));
    tiles.set_quads(path_quads, nullptr);

    tr::TerrainMaterial mat;
    mat.layers = tr::synthetic_layers(2, 64);
    mat.layers[0].tile_x = mat.layers[0].tile_z = 4.0f;
    mat.layers[1].tile_x = mat.layers[1].tile_z = 4.0f;
    mat.compression = tr::LayerCompression::None;
    JAGE_CHECK(tr::bake_colour_map(tiles, mat, 64, mat.colour_map, error));

    auto near_r = tr::TerrainRenderer::create(rnd, wt, wg, 8, mat, error);
    JAGE_CHECK(near_r != nullptr);
    if (near_r == nullptr) return;
    for (std::uint32_t cz = 0; cz < 2; ++cz)
        for (std::uint32_t cx = 0; cx < 2; ++cx) {
            tr::RenderTile tile;
            JAGE_CHECK(tiles.bake(cx, cz, tile, error) && near_r->add(std::move(tile), error));
        }

    const auto seam = rnd.terrain_contact(128.0, 126.5);
    JAGE_CHECK(seam.count == 2 && seam.layers[0] == 1 && seam.layers[1] == 0);
    JAGE_CHECK(seam.weights[0] == 0.5f && seam.weights[1] == 0.5f);
    const auto edge = rnd.terrain_contact(10.0, 9.75);
    JAGE_CHECK(edge.count == 1 && edge.layers[0] == 1 && edge.weights[0] == 1.0f);
    JAGE_CHECK(rnd.terrain_contact(10.1, 10.1).count == 0);
    JAGE_CHECK(rnd.terrain_contact(-0.1, 0).count == 0 && rnd.terrain_contact(256, 1).count == 0);

    tr::RenderTile plain;
    const std::vector<float> flat(wt.samples * wt.samples, 0.0f);
    JAGE_CHECK(tr::bake_tile(wt, 1, 0, flat, {}, plain, error) && plain.surface.empty());
    JAGE_CHECK(near_r->add(std::move(plain), error));
    const auto unpainted = rnd.terrain_contact(129.0, 1.0);
    JAGE_CHECK(unpainted.count == 1 && unpainted.layers[0] == 0 && unpainted.weights[0] == 1.0f);
    tr::RenderTile restored;
    JAGE_CHECK(tiles.bake(1, 0, restored, error) && near_r->add(std::move(restored), error));

    // 64 world points across chunk (0, 0) spanning layer 0, layer 1 and transition quads (exact 1/64 sample steps to match read_surface).
    const std::uint32_t quads = wt.samples - 1u;
    const float spacing = static_cast<float>(wg.cell) / static_cast<float>(quads);
    const std::uint32_t slot00 = near_r->slot_of(0, 0);
    const tr::RenderTile* tile00 = near_r->tile(0, 0);
    JAGE_CHECK(tile00 != nullptr);
    if (tile00 == nullptr) return;

    std::vector<float> xyz;
    std::vector<std::uint32_t> surf_in;
    std::vector<float> expected_h;
    for (int iz = 0; iz < 8; ++iz) {
        for (int ix = 0; ix < 8; ++ix) {
            const std::uint32_t lx64 = static_cast<std::uint32_t>(40 + ix * 4) * 64u + 16u + static_cast<std::uint32_t>((ix & 1) * 24);
            const std::uint32_t lz64 = static_cast<std::uint32_t>(40 + iz * 4) * 64u + 20u + static_cast<std::uint32_t>((iz & 1) * 16);
            const float lx = static_cast<float>(lx64) / 64.0f;
            const float lz = static_cast<float>(lz64) / 64.0f;
            xyz.push_back(lx * spacing);
            xyz.push_back(0.0f);
            xyz.push_back(lz * spacing);
            surf_in.push_back(lx64);
            surf_in.push_back(lz64);
            surf_in.push_back(slot00);
            surf_in.push_back(0u);
            const auto contact = rnd.terrain_contact(static_cast<double>(lx * spacing), static_cast<double>(lz * spacing));
            std::array<float, 2> actual{}, expected{};
            for (std::uint32_t j = 0; j < contact.count; ++j) {
                JAGE_CHECK(contact.layers[j] < actual.size());
                if (contact.layers[j] < actual.size()) actual[contact.layers[j]] += contact.weights[j];
            }
            const auto qx = static_cast<int>(std::floor(lx - 0.5f)), qz = static_cast<int>(std::floor(lz - 0.5f));
            for (int z = qz; z <= qz + 1; ++z)
                for (int x = qx; x <= qx + 1; ++x) {
                    const float wx = 1 - std::abs(lx - (static_cast<float>(x) + 0.5f));
                    const float wz = 1 - std::abs(lz - (static_cast<float>(z) + 0.5f));
                    expected[path_quads(x, z, nullptr)] += wx * wz;
                }
            for (std::size_t j = 0; j < actual.size(); ++j) JAGE_CHECK(std::abs(actual[j] - expected[j]) < 1e-6f);
            // CPU triangle rule over RenderTile::code
            const std::uint32_t ix0 = lx64 / 64u, iz0 = lz64 / 64u;
            const float fx = lx - static_cast<float>(ix0), fz = lz - static_cast<float>(iz0);
            const auto h_at = [&](std::uint32_t x, std::uint32_t z) -> float {
                return static_cast<float>(wt.base + static_cast<double>(tile00->code(static_cast<int>(x), static_cast<int>(z))) * wt.quantum);
            };
            const float a = h_at(ix0, iz0), b = h_at(ix0 + 1u, iz0), c = h_at(ix0 + 1u, iz0 + 1u), d = h_at(ix0, iz0 + 1u);
            expected_h.push_back(fx >= fz ? (a + (b - a) * fx + (c - b) * fz) : (a + (d - a) * fz + (c - d) * fx));
        }
    }

    const float g = 4.0f / static_cast<float>(std::max(near_r->stats().layer_size, 1u));
    // read_surface is a compute probe; a device without it compares with the values every device answers
    const bool surface_probe = dev->capabilities().compute && dev->capabilities().compute_buffers;
    std::vector<float> surf_out, samp_out;
    if (surface_probe) JAGE_CHECK(near_r->read_surface(surf_in, 0, surf_out, error));
    JAGE_CHECK(near_r->read_sample_at(xyz, g, samp_out, error));
    JAGE_CHECK((!surface_probe || surf_out.size() == 64u * 6u) && samp_out.size() == 64u * 10u);
    if (samp_out.size() != 64u * 10u) return;

    float max_diff = 0.0f, max_h_diff = 0.0f;
    std::vector<float> values;
    for (std::size_t i = 0; i < 64u; ++i) {
        JAGE_CHECK(samp_out[i * 10u + 0u] == 2.0f);
        JAGE_CHECK(samp_out[i * 10u + 9u] == 1.0f);
        max_h_diff = std::max(max_h_diff, std::fabs(samp_out[i * 10u + 1u] - expected_h[i]));
        for (std::size_t c = 0; surface_probe && c < 6u; ++c)
            max_diff = std::max(max_diff, std::fabs(samp_out[i * 10u + 2u + c] - surf_out[i * 6u + c]));
        values.insert(values.end(), samp_out.begin() + static_cast<std::ptrdiff_t>(i * 10u + 2u), samp_out.begin() + static_cast<std::ptrdiff_t>(i * 10u + 9u));
    }
    // the slots profile is a low profile, whose sample blends no normal maps: it answers the low profile's values
    const bool slots = dev->capabilities().binding == r::BindingModel::TextureSlots;
    const std::string values_file = std::string(JAGE_TERRAIN_REFS) + "/terrain-sample-values.f32", low_file = std::string(JAGE_TERRAIN_REFS) + "/terrain-sample-values-low.f32";
    // 1/64: Vulkan on Mesa's lavapipe answers normals 0.0080 from Metal's, albedo 0.0008; the GL classes lie inside 1/128
    JAGE_CHECK(jage::test::check_within_reference(slots ? low_file : values_file, values, jage::test::Tolerance{1.0 / 64.0, 0, 0}));
    if (!slots && rn::runs_low_profile(dev->capabilities().backend)) {
        struct RestoreProfile { std::string p; ~RestoreProfile() { jage::shaders::set_default_profile(p); } } restore_profile{jage::shaders::default_profile()};
        jage::shaders::set_default_profile("low");
        rn::Renderer low_rnd(*dev);
        JAGE_CHECK(low_rnd.init(error));
        auto low_r = tr::TerrainRenderer::create(low_rnd, wt, wg, 8, mat, error);
        JAGE_CHECK(low_r != nullptr);
        if (low_r == nullptr) return;
        for (std::uint32_t cz = 0; cz < 2; ++cz)
            for (std::uint32_t cx = 0; cx < 2; ++cx) {
                tr::RenderTile tile;
                JAGE_CHECK(tiles.bake(cx, cz, tile, error) && low_r->add(std::move(tile), error));
            }
        std::vector<float> low_out, low_values;
        JAGE_CHECK(low_r->read_sample_at(xyz, g, low_out, error) && low_out.size() == 64u * 10u);
        for (std::size_t i = 0; i + 10u <= low_out.size(); i += 10u) low_values.insert(low_values.end(), low_out.begin() + static_cast<std::ptrdiff_t>(i + 2u), low_out.begin() + static_cast<std::ptrdiff_t>(i + 9u));
        JAGE_CHECK(jage::test::check_within_reference(low_file, low_values, jage::test::Tolerance{1.0 / 64.0, 0, 0}));
    }
    std::printf("    sample_at vs %s (64 points): max albedo/normal diff %.6f (limit %.6f), max height diff %.6f m\n",
                surface_probe ? "read_surface" : "the values file alone", static_cast<double>(max_diff), 1.0 / 1024.0, static_cast<double>(max_h_diff));
    JAGE_CHECK(max_diff <= 1.0f / 1024.0f && max_h_diff <= 1e-4f);

    // Cut quad (10, 10), out-of-grid position and non-finite position all answer source 0, valid 0.
    const float nan_v = std::numeric_limits<float>::quiet_NaN();
    const float edge_xyz[] = {
        10.5f * spacing, 0.0f, 10.5f * spacing,
        -50.0f, 0.0f, -50.0f,
        nan_v, 0.0f, 10.0f,
    };
    std::vector<float> edge_out;
    JAGE_CHECK(near_r->read_sample_at(edge_xyz, g, edge_out, error));
    JAGE_CHECK(edge_out.size() == 3u * 10u);
    for (std::size_t i = 0; i < 3u; ++i)
        JAGE_CHECK(edge_out[i * 10u + 0u] == 0.0f && edge_out[i * 10u + 9u] == 0.0f && edge_out[i * 10u + 1u] < -1.0e8f);

    // Far-only coverage when near chunk (1, 0) is removed: source 1, valid 0, far tile height.
    jage::scene::WorldTerrain ft = wt;
    jage::scene::WorldGrid fg = wg;
    fg.cell = 256.0;
    fg.count_x = fg.count_z = 1;
    auto far_r = tr::TerrainRenderer::create(rnd, ft, fg, 1, tr::TerrainMaterial{}, error);
    JAGE_CHECK(far_r != nullptr && far_r->set_far(*near_r, error));
    if (far_r == nullptr) return;
    const std::uint16_t far_code = 3072u;  // -10 + 3072/256 = +2.0 m
    std::vector<std::uint16_t> fcodes(131u * 131u, far_code);
    std::vector<std::uint8_t> fquads(130u * 130u, 0u);
    tr::RenderTile ftile;
    JAGE_CHECK(tr::tile_from_codes(ft, 0, 0, fcodes, 1, fquads, ftile, error) && far_r->add(std::move(ftile), error));
    near_r->remove(1, 0);
    const float far_xyz[] = {128.0f + 32.0f, 0.0f, 32.0f};
    std::vector<float> far_out;
    JAGE_CHECK(near_r->read_sample_at(far_xyz, g, far_out, error));
    JAGE_CHECK(far_out.size() == 10u && far_out[0] == 1.0f && far_out[9] == 0.0f && std::fabs(far_out[1] - 2.0f) <= 1e-4f);

    // Non-zero render origin (> 1024 m) and TerrainSample::Off frame: read_sample_at must rebase world inputs/heights and leave frame stats untouched.
    {
        tr::detail::Stage ro_stage;
        tr::detail::stage_view(ro_stage, tr::detail::kClearColor, 50.0f, 2000.0f);
        tr::detail::aim(ro_stage, {2100.0f, 1100.0f, 2100.0f}, {2100.0f, 0.0f, 2000.0f}, {0.0f, 1.0f, 0.0f});
        rn::RenderSettings ro_s = tr::detail::check_settings(32, 32);
        ro_s.shadows = false;
        ro_s.terrain_sample = rn::TerrainSample::Off;
        std::vector<std::uint8_t> ro_px;
        ro_stage.world.advance_tick();
        JAGE_CHECK(rnd.render_to_image(ro_stage.world, ro_s, ro_px, error));
        const jage::schema::Vec3 ro = rnd.render_origin();
        JAGE_CHECK(ro.x != 0.0f && ro.y != 0.0f && ro.z != 0.0f);
        JAGE_CHECK(near_r->stats().sample_bytes == 0u && near_r->stats().sample_collisions == 0u && near_r->last_sample_words().empty());

        std::vector<float> ro_out;
        JAGE_CHECK(near_r->read_sample_at(xyz, g, ro_out, error));
        JAGE_CHECK(ro_out.size() == 64u * 10u);
        float ro_max_diff = 0.0f, ro_max_h = 0.0f;
        for (std::size_t i = 0; i < 64u; ++i) {
            JAGE_CHECK(ro_out[i * 10u + 0u] == 2.0f);
            JAGE_CHECK(ro_out[i * 10u + 9u] == 1.0f);
            ro_max_h = std::max(ro_max_h, std::fabs(ro_out[i * 10u + 1u] - expected_h[i]));
            for (std::size_t c = 0; c < 6u; ++c)
                ro_max_diff = std::max(ro_max_diff, std::fabs(ro_out[i * 10u + 2u + c] - (surface_probe ? surf_out[i * 6u + c] : samp_out[i * 10u + 2u + c])));
        }
        std::printf("    sample_at at render_origin=(%.0f,%.0f,%.0f): max albedo/normal diff %.6f, max height diff %.6f m, sample_bytes=%zu\n",
                    static_cast<double>(ro.x), static_cast<double>(ro.y), static_cast<double>(ro.z),
                    static_cast<double>(ro_max_diff), static_cast<double>(ro_max_h),
                    static_cast<std::size_t>(near_r->stats().sample_bytes));
        JAGE_CHECK(ro_max_diff <= 1.0f / 1024.0f && ro_max_h <= 1e-4f);
        std::vector<float> ro_far_out;
        JAGE_CHECK(near_r->read_sample_at(far_xyz, g, ro_far_out, error));
        JAGE_CHECK(ro_far_out.size() == 10u && ro_far_out[0] == 1.0f && ro_far_out[9] == 0.0f && std::fabs(ro_far_out[1] - 2.0f) <= 1e-4f);
        JAGE_CHECK(near_r->stats().sample_bytes == 0u && near_r->stats().sample_collisions == 0u && near_r->last_sample_words().empty());
    }
}

// Two threads go on once both have come. A std::barrier's synchronisation lies partly in the system's library, unseen by the thread sanitizer.
class Meeting {
public:
    void arrive_and_wait() {
        std::unique_lock lock(mutex_);
        const int round = round_;
        if (++come_ == 2) {
            come_ = 0;
            ++round_;
            moved_.notify_one();
            return;
        }
        moved_.wait(lock, [&] { return round_ != round; });
    }

private:
    std::mutex mutex_;
    std::condition_variable moved_;
    int come_ = 0, round_ = 0;
};
}  // namespace

JAGE_TEST(terrain_contact, a_contact_during_streaming_sees_only_complete_tiles) {
    auto dev = jage::test::create_native_device("terrain-contact");
    if (!dev) return;
    rn::Renderer rnd(*dev);
    std::string error;
    JAGE_CHECK(rnd.init(error));
    jage::scene::WorldTerrain wt;
    wt.set = true;
    wt.samples = 129;
    wt.quantum = 1.0 / 1024.0;
    wt.layers = {"grass", "path"};
    jage::scene::WorldGrid wg;
    wg.cell = 128;
    wg.count_x = 2;
    wg.count_z = 1;
    constexpr int rounds = 16;
    auto terrain = tr::TerrainRenderer::create(rnd, wt, wg, rounds, {}, error);
    JAGE_CHECK(terrain != nullptr);
    if (!terrain) return;
    tr::RenderTile tile;
    const std::vector<float> flat(129 * 129, 0.0f);
    JAGE_CHECK(tr::bake_tile(wt, 1, 0, flat, {}, tile, error));
    JAGE_CHECK(tr::bake_surface({true, {}, {}}, {}, tile, error));
    const std::vector<std::uint8_t> painted(130 * 130, 1);
    Meeting phase;
    bool valid = true;
    std::thread reader([&] {
        for (int i = 0; i < rounds; ++i) {
            for (int step = 0; step < 3; ++step) {
                phase.arrive_and_wait();
                for (int j = 0; j < 32; ++j) {
                    const auto c = rnd.terrain_contact(136.0, 8.0);
                    if (c.count == 0 ? step == 1 : (c.count != 1 || c.layers[0] > 1 || c.weights[0] != 1.0f)) valid = false;
                }
                phase.arrive_and_wait();
                const auto c = rnd.terrain_contact(136.0, 8.0);
                if (step == 2 ? c.count != 0 : (c.count != 1 || c.layers[0] != step)) valid = false;
            }
        }
    });
    for (int i = 0; i < rounds; ++i) {
        for (int step = 0; step < 3; ++step) {
            phase.arrive_and_wait();
            if (step == 0) { JAGE_CHECK(terrain->add(tile, error)); }
            else if (step == 1) { JAGE_CHECK(terrain->update_surface(1, 0, {7, 7, 8, 8}, painted, error)); }
            else terrain->remove(1, 0);
            phase.arrive_and_wait();
        }
    }
    reader.join();
    JAGE_CHECK(valid);
}

JAGE_TEST(sample_at, function_matches_read_surface_height_cut_quads_and_far) {
    sample_function_on(jage::test::create_native_device("terrain-sample-at-fn"));
}

namespace {
void sample_scene_on(std::unique_ptr<r::Device> dev) {
    if (!dev) return;
    namespace p = jage::platform;
    namespace sg = jage::shadergraph;
    namespace j = jage::core::json;
    std::string error;

    jage::scene::WorldTerrain wt;
    wt.set = true;
    wt.samples = 129;
    wt.base = -10.0;
    wt.quantum = 1.0 / 256.0;
    wt.layers = {"grass", "path"};
    jage::scene::WorldGrid wg;
    wg.cell = 128.0;
    wg.count_x = 2;
    wg.count_z = 2;

    auto plane_height = [](std::int64_t sx, std::int64_t sz, const void*) -> float {
        return static_cast<float>(sx * 3 + sz * 2) * (1.0f / 64.0f);
    };
    auto height_at = [](float x, float z) -> float {
        return (3.0f * x + 2.0f * z) * (1.0f / 64.0f);
    };
    auto path_quads = [](std::int64_t qx, std::int64_t qz, const void*) -> std::uint8_t {
        if (qx == 10 && qz == 10) return tr::kCutQuad;
        return std::abs(qx - qz) <= 1 ? 1u : 0u;
    };

    tr::WorldTiles tiles;
    JAGE_CHECK(tiles.open_function(wt, wg, plane_height, nullptr, error));
    tiles.set_quads(path_quads, nullptr);

    tr::TerrainMaterial base_tm;
    base_tm.layers = tr::synthetic_layers(2, 64);
    base_tm.layers[0].tile_x = base_tm.layers[0].tile_z = 4.0f;
    base_tm.layers[1].tile_x = base_tm.layers[1].tile_z = 4.0f;
    base_tm.compression = tr::LayerCompression::None;
    base_tm.surface_material = "terrain_albedo_unlit.material.json";
    base_tm.assets_dir = JAGE_TERRAIN_FIXTURES;
    JAGE_CHECK(tr::bake_colour_map(tiles, base_tm, 64, base_tm.colour_map, error));

    std::string mesh_mat_text;
    JAGE_CHECK(p::read_text(p::join(JAGE_TERRAIN_FIXTURES, "terrain_at_position_unlit.material.json"), mesh_mat_text));
    j::Value mesh_mat_json;
    j::ParseError parse_err;
    JAGE_CHECK(j::parse(mesh_mat_text, mesh_mat_json, parse_err));
    j::Value marker_mat_json = mesh_mat_json;
    if (j::Value* props = marker_mat_json.find("properties")) props->set("_Marker", j::Value(1.0));

    // Inline second mesh graph writing (Valid, Terrain, 0) for mode colour and mode off checks.
    sg::Graph valid_graph = sg::new_graph("terrain-sample-at-valid", sg::TargetMaterial::Unlit);
    {
        std::string pos_id, ts_id, cf_id;
        JAGE_CHECK(sg::add_node(valid_graph, "Position", 0, 0, j::Value(j::Object{}), pos_id, error));
        JAGE_CHECK(sg::add_node(valid_graph, "TerrainSurfaceAtPosition", 0, 0, j::Value(j::Object{}), ts_id, error));
        if (sg::Node* tn = valid_graph.find_node(ts_id)) { sg::PortValue rv; rv.value[0] = 0.75f; tn->inputs[14] = rv; }
        j::Object cfs;
        cfs.emplace_back("source_type", j::Value("string"));
        cfs.emplace_back("function", j::Value("TerrainValidReadout"));
        cfs.emplace_back("body", j::Value("OutColor = float3(Valid, HasTerrain, 0.0);"));
        j::Array ins, outs;
        { j::Object o; o.emplace_back("id", j::Value(0)); o.emplace_back("name", j::Value("Valid")); o.emplace_back("type", j::Value("float")); ins.push_back(j::Value(std::move(o))); }
        { j::Object o; o.emplace_back("id", j::Value(1)); o.emplace_back("name", j::Value("HasTerrain")); o.emplace_back("type", j::Value("float")); ins.push_back(j::Value(std::move(o))); }
        { j::Object o; o.emplace_back("id", j::Value(2)); o.emplace_back("name", j::Value("OutColor")); o.emplace_back("type", j::Value("vector3")); outs.push_back(j::Value(std::move(o))); }
        cfs.emplace_back("inputs", j::Value(std::move(ins)));
        cfs.emplace_back("outputs", j::Value(std::move(outs)));
        JAGE_CHECK(sg::add_node(valid_graph, "CustomFunction", 0, 0, j::Value(std::move(cfs)), cf_id, error));
        JAGE_CHECK(sg::connect(valid_graph, pos_id, 0, ts_id, 13, error));
        JAGE_CHECK(sg::connect(valid_graph, ts_id, 4, cf_id, 0, error));
        JAGE_CHECK(sg::connect(valid_graph, ts_id, 12, cf_id, 1, error));
        JAGE_CHECK(sg::connect(valid_graph, cf_id, 2, valid_graph.fragment_blocks.front(), 0, error));
    }

    // 10 x 10 m plate in the terrain's exact plane, 1 mm above it, centered at (56, 56).
    auto make_plate = [&]() -> jage::assets::MeshPrimitive {
        jage::assets::MeshPrimitive mp = rn::make_plane(10.0f, 1);
        const jage::schema::Vec3 n = tr::detail::unit({-3.0f / 64.0f, 1.0f, -2.0f / 64.0f});
        for (std::size_t i = 0; i < mp.positions.size(); ++i) {
            const float wx = 56.0f + mp.positions[i].x;
            const float wz = 56.0f + mp.positions[i].z;
            mp.positions[i] = {wx, height_at(wx, wz) + 0.001f, wz};
            mp.normals[i] = {n.x, n.y, n.z};
        }
        return mp;
    };

    // Camera: perspective, fov 50 deg, 12 m from (56, h(56, 56), 56), 35 deg down, 320 x 180.
    constexpr std::uint32_t kW = 320, kH = 180;
    const float h_center = height_at(56.0f, 56.0f);
    const float rad35 = 35.0f * (3.14159265358979323846f / 180.0f);
    const jage::schema::Vec3 eye{56.0f, h_center + 12.0f * std::sin(rad35), 56.0f + 12.0f * std::cos(rad35)};
    const jage::schema::Vec3 target{56.0f, h_center, 56.0f};
    const jage::schema::Vec3 up{0.0f, 1.0f, 0.0f};
    const jage::schema::Vec3 cam_z = tr::detail::unit({eye.x - target.x, eye.y - target.y, eye.z - target.z});
    const jage::schema::Vec3 cam_x = tr::detail::unit(tr::detail::cross(up, cam_z));
    const jage::schema::Vec3 cam_y = tr::detail::cross(cam_z, cam_x);
    const float focal = 1.0f / std::tan(25.0f * (3.14159265358979323846f / 180.0f));
    const float aspect = static_cast<float>(kW) / static_cast<float>(kH);

    // 64 points (8 x 8) on the plate outside the box's screen footprint, covering pure layer 0, pure layer 1 and blended transitions.
    struct SamplePt { std::uint32_t px = 0, py = 0; };
    std::vector<SamplePt> pts;
    pts.reserve(64);
    int pure0 = 0, pure1 = 0, blended = 0;
    for (int iz = 0; iz < 8; ++iz) {
        for (int ix = 0; ix < 8; ++ix) {
            const float wx = 54.0f + static_cast<float>(ix) * 0.85f;
            const float wz = 56.7f + static_cast<float>(iz) * 0.48f;
            const float wy = height_at(wx, wz) + 0.001f;
            const int cx = jage::core::saturate_cast<int>(std::floor(wx - 0.5f));
            const int cz = jage::core::saturate_cast<int>(std::floor(wz - 0.5f));
            int c0 = 0, c1 = 0;
            for (int dz = 0; dz <= 1; ++dz)
                for (int dx = 0; dx <= 1; ++dx)
                    (path_quads(cx + dx, cz + dz, nullptr) == 1u ? c1 : c0) += 1;
            if (c0 == 4) ++pure0;
            else if (c1 == 4) ++pure1;
            else ++blended;

            const jage::schema::Vec3 d{wx - eye.x, wy - eye.y, wz - eye.z};
            const float vx = d.x * cam_x.x + d.y * cam_x.y + d.z * cam_x.z;
            const float vy = d.x * cam_y.x + d.y * cam_y.y + d.z * cam_y.z;
            const float vz = -(d.x * cam_z.x + d.y * cam_z.y + d.z * cam_z.z);
            const float ndc_x = (vx * focal / aspect) / vz;
            const float ndc_y = (vy * focal) / vz;
            const int px = std::clamp(jage::core::saturate_cast<int>(std::floor((ndc_x * 0.5f + 0.5f) * static_cast<float>(kW))), 0, static_cast<int>(kW) - 1);
            const int py = std::clamp(jage::core::saturate_cast<int>(std::floor((0.5f - ndc_y * 0.5f) * static_cast<float>(kH))), 0, static_cast<int>(kH) - 1);
            pts.push_back({static_cast<std::uint32_t>(px), static_cast<std::uint32_t>(py)});
        }
    }
    std::printf("    sample_at 64 points: pure0=%d pure1=%d blended=%d\n", pure0, pure1, blended);
    JAGE_CHECK(pure0 >= 8 && pure1 >= 8 && blended >= 8);

    const auto max_diff_64 = [&](const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b) -> int {
        int worst = 0;
        for (const SamplePt& pt : pts) {
            const auto pa = pixel_at(a, kW, pt.px, pt.py);
            const auto pb = pixel_at(b, kW, pt.px, pt.py);
            for (std::size_t c = 0; c < 3; ++c) worst = std::max(worst, std::abs(static_cast<int>(pa[c]) - static_cast<int>(pb[c])));
        }
        return worst;
    };
    const auto all_marker_64 = [&](const std::vector<std::uint8_t>& img) -> bool {
        for (const SamplePt& pt : pts) {
            const auto px = pixel_at(img, kW, pt.px, pt.py);
            if (!(px[0] < 15 && px[1] > 240 && px[2] > 170)) return false;
        }
        return true;
    };
    const auto srgb8 = [](float linear) -> int {
        const float s = linear <= 0.0031308f ? 12.92f * linear : 1.055f * std::pow(linear, 1.0f / 2.4f) - 0.055f;
        return std::clamp(jage::core::saturate_cast<int>(std::round(s * 255.0f)), 0, 255);
    };

    const bool slots_device = dev->capabilities().binding == r::BindingModel::TextureSlots;
    const auto run_scene = [&](bool low_profile, std::vector<std::uint8_t>& out_b) {
        const std::string previous_profile = jage::shaders::default_profile();
        struct RestoreProfile { std::string p; ~RestoreProfile() { jage::shaders::set_default_profile(p); } } restore_profile{previous_profile};
        if (low_profile) jage::shaders::set_default_profile("low");

        rn::Renderer rnd(*dev);
        JAGE_CHECK(rnd.init(error));
        tr::TerrainMaterial tm = base_tm;
        if (low_profile) tm.normal_maps = false;
        auto terr = tr::TerrainRenderer::create(rnd, wt, wg, 8, tm, error);
        JAGE_CHECK(terr != nullptr);
        if (terr == nullptr) return;
        for (std::uint32_t cz = 0; cz < 2; ++cz)
            for (std::uint32_t cx = 0; cx < 2; ++cx) {
                tr::RenderTile tile;
                JAGE_CHECK(tiles.bake(cx, cz, tile, error) && terr->add(std::move(tile), error));
            }

        tr::detail::Stage stage;
        tr::detail::stage_view(stage, tr::detail::kClearColor, 50.0f, 500.0f);
        tr::detail::aim(stage, eye, target, up);

        rn::RenderSettings s = tr::detail::check_settings(kW, kH);
        if (low_profile) {
            std::vector<std::string> issues;
            rn::render_settings_from_json(rn::renderer_profile_defaults("low"), s, issues);
            s.width = kW; s.height = kH; s.post = false;
        }
        s.shadows = false;
        s.terrain_layers = true;
        s.terrain_sample = rn::TerrainSample::Full;

        // Frame A: terrain alone.
        std::vector<std::uint8_t> frame_a;
        stage.world.advance_tick();
        JAGE_CHECK(rnd.render_to_image(stage.world, s, frame_a, error));

        // Low profile: place the mesh materials in bindless window 1 behind a pad texture so global aliases are exercised across windows.
        std::uint32_t win_hint = rn::MaterialStore::kAnyWindow;
        if (low_profile) {
            const std::uint8_t pad_px[4] = {128, 128, 128, 255};
            const std::uint32_t pad = rnd.textures().add_rgba8("terrain-test/sample-at-pad", 1, 1, pad_px, false);
            JAGE_CHECK(jage::rhi::bindless_window(dev->bindless_alias(pad, 1), dev->capabilities()) == 1u);
            win_hint = 1u;
        }

        std::vector<std::string> issues;
        const std::uint32_t mat_blend = rn::load_graph_material(rnd.materials(), rnd.textures(), "terrain-test/sample-at-blend", mesh_mat_json, JAGE_TERRAIN_FIXTURES, {}, issues, {}, nullptr, {}, win_hint);
        const std::uint32_t mat_marker = rn::load_graph_material(rnd.materials(), rnd.textures(), "terrain-test/sample-at-marker", marker_mat_json, JAGE_TERRAIN_FIXTURES, {}, issues, {}, nullptr, {}, win_hint);
        JAGE_CHECK(issues.empty());
        if (low_profile) JAGE_CHECK(rnd.materials().window(mat_blend) == 1u && rnd.materials().window(mat_marker) == 1u);

        constexpr std::uint64_t kPlateMeshId = 882001, kBoxMeshId = 882002;
        constexpr std::uint64_t kBlendMatId = 882011, kMarkerMatId = 882012, kValidMatId = 882013;
        rnd.bind_mesh(kPlateMeshId, rnd.meshes().add_primitive("terrain-test/sample-at-plate", make_plate()));
        rnd.bind_mesh(kBoxMeshId, rnd.meshes().add_primitive("terrain-test/sample-at-box", rn::make_cube(1.0f)));
        rnd.bind_material(kBlendMatId, mat_blend);
        rnd.bind_material(kMarkerMatId, mat_marker);

        const jage::ecs::Entity plate_ent = stage.world.create<jage::scene::Transform, rn::MeshRenderer>();
        stage.world.get<rn::MeshRenderer>(plate_ent)->mesh.id = kPlateMeshId;
        stage.world.get<rn::MeshRenderer>(plate_ent)->material.id = kBlendMatId;

        const jage::ecs::Entity box_ent = stage.world.create<jage::scene::Transform, rn::MeshRenderer>();
        auto* bt = stage.world.get<jage::scene::Transform>(box_ent);
        bt->position = {52.5f, height_at(52.5f, 52.5f) + 1.5f, 52.5f};
        bt->rotation = rn::quat_from_euler_degrees(0.0f, 20.0f, 0.0f);
        bt->scale = {6.0f, 4.0f, 6.0f};
        stage.world.get<rn::MeshRenderer>(box_ent)->mesh.id = kBoxMeshId;
        stage.world.get<rn::MeshRenderer>(box_ent)->material.id = kBlendMatId;

        // Frame B: with mesh (full mode).
        std::vector<std::uint8_t> frame_b, frame_b2, frame_c;
        stage.world.advance_tick();
        JAGE_CHECK(rnd.render_to_image(stage.world, s, frame_b, error));
        JAGE_CHECK(terr->stats().sample_bytes > 0u);
        JAGE_CHECK((terr->stats().sample_record_bytes > 0u) == (dev->capabilities().binding == r::BindingModel::TextureSlots));
        if (low_profile) JAGE_CHECK(rnd.bindless_window_switches() >= 1u);

        // Determinism: second render gives identical bytes.
        stage.world.advance_tick();
        JAGE_CHECK(rnd.render_to_image(stage.world, s, frame_b2, error));
        JAGE_CHECK(frame_b == frame_b2);

        // the frame the devices are compared in: without anisotropy, which Mesa's lavapipe leaves out where a shader passes gradients
        std::vector<std::uint8_t> frame_plain;
        rn::RenderSettings s_plain = s;
        s_plain.anisotropic_filtering = jage::assets::AnisotropicFiltering::Disable;
        stage.world.advance_tick();
        JAGE_CHECK(rnd.render_to_image(stage.world, s_plain, frame_plain, error));

        // Frame C: mesh with marker colour.
        stage.world.get<rn::MeshRenderer>(plate_ent)->material.id = kMarkerMatId;
        stage.world.get<rn::MeshRenderer>(box_ent)->material.id = kMarkerMatId;
        stage.world.advance_tick();
        JAGE_CHECK(rnd.render_to_image(stage.world, s, frame_c, error));

        // a texture slots device runs its one profile: its mesh without anisotropy is held against Metal's frame too
        const int diff_ab = max_diff_64(frame_b, frame_a);
        int diff_metal = 0;
        if (std::vector<std::uint8_t> metal; slots_device && jage::test::read_reference(std::string(JAGE_TERRAIN_REFS) + "/terrain-sample-at.rgba", metal)) {
            JAGE_CHECK(metal.size() == frame_plain.size());
            if (metal.size() == frame_plain.size()) diff_metal = max_diff_64(frame_plain, metal);
            std::printf("    sample_at [slots]: max |B-Metal's B|=%d (limit 2)\n", diff_metal);
        }
        const bool covered = all_marker_64(frame_c);
        std::printf("    sample_at [%s]: covered=%d max |B-A|=%d (limit 2) sample_bytes=%zu window_switches=%u\n",
                    slots_device ? "slots" : low_profile ? "low" : "desktop", covered ? 1 : 0, diff_ab,
                    static_cast<std::size_t>(terr->stats().sample_bytes), rnd.bindless_window_switches());
        JAGE_CHECK(covered);
        JAGE_CHECK(diff_ab <= 2);
        JAGE_CHECK(diff_metal <= 2);

        if (!low_profile) {
            out_b = frame_plain;

            // Mode colour: against terrain-alone A2 (terrain_layers = false) and Valid == 0 readout.
            stage.world.get<rn::MeshRenderer>(plate_ent)->material.id = kBlendMatId;
            stage.world.get<rn::MeshRenderer>(box_ent)->material.id = kBlendMatId;
            stage.world.get<jage::scene::Transform>(plate_ent)->scale = {0.0f, 0.0f, 0.0f};
            stage.world.get<jage::scene::Transform>(box_ent)->scale = {0.0f, 0.0f, 0.0f};
            rn::RenderSettings s_a2 = s;
            s_a2.terrain_layers = false;
            std::vector<std::uint8_t> frame_a2;
            stage.world.advance_tick();
            JAGE_CHECK(rnd.render_to_image(stage.world, s_a2, frame_a2, error));

            stage.world.get<jage::scene::Transform>(plate_ent)->scale = {1.0f, 1.0f, 1.0f};
            stage.world.get<jage::scene::Transform>(box_ent)->scale = {6.0f, 4.0f, 6.0f};
            rn::RenderSettings s_col = s;
            s_col.terrain_sample = rn::TerrainSample::Colour;
            std::vector<std::uint8_t> frame_b_col;
            stage.world.advance_tick();
            JAGE_CHECK(rnd.render_to_image(stage.world, s_col, frame_b_col, error));
            const int diff_col = max_diff_64(frame_b_col, frame_a2);
            std::printf("    sample_at [colour]: max |B-A2|=%d (limit 2)\n", diff_col);
            JAGE_CHECK(diff_col <= 2);
            std::vector<float> colour_levels;
            for (const SamplePt& pt : pts) {
                const auto px = pixel_at(frame_b_col, kW, pt.px, pt.py);
                for (std::size_t c = 0; c < 3; ++c) colour_levels.push_back(static_cast<float>(px[c]));
            }
            JAGE_CHECK(jage::test::check_within_reference(std::string(JAGE_TERRAIN_REFS) + "/terrain-sample-colour.f32", colour_levels, jage::test::Tolerance{2.0, 0, 0}));

            sg::GenerateOptions vopts;
            vopts.label = "terrain-sample-at-valid";
            const std::uint32_t mat_valid = rn::add_graph_material(rnd.materials(), rnd.textures(), "terrain-test/sample-at-valid", valid_graph, "terrain-sample-at-valid", j::Value(j::Object{}), {}, vopts, issues);
            JAGE_CHECK(issues.empty());
            rnd.bind_material(kValidMatId, mat_valid);
            stage.world.get<rn::MeshRenderer>(plate_ent)->material.id = kValidMatId;
            stage.world.get<rn::MeshRenderer>(box_ent)->material.id = kValidMatId;
            std::vector<std::uint8_t> frame_valid_col;
            stage.world.advance_tick();
            JAGE_CHECK(rnd.render_to_image(stage.world, s_col, frame_valid_col, error));
            for (const SamplePt& pt : pts) {
                const auto px = pixel_at(frame_valid_col, kW, pt.px, pt.py);
                JAGE_CHECK(px[0] == 0u && px[1] >= 240u);
            }

            // Mode off: Valid == 0, Terrain == 0, and main mesh shows its own colour at all 64 points.
            rn::RenderSettings s_off = s;
            s_off.terrain_sample = rn::TerrainSample::Off;
            std::vector<std::uint8_t> frame_valid_off, frame_own_off;
            stage.world.advance_tick();
            JAGE_CHECK(rnd.render_to_image(stage.world, s_off, frame_valid_off, error));
            for (const SamplePt& pt : pts) {
                const auto px = pixel_at(frame_valid_off, kW, pt.px, pt.py);
                JAGE_CHECK(px[0] == 0u && px[1] == 0u);
            }
            stage.world.get<rn::MeshRenderer>(plate_ent)->material.id = kBlendMatId;
            stage.world.get<rn::MeshRenderer>(box_ent)->material.id = kBlendMatId;
            stage.world.advance_tick();
            JAGE_CHECK(rnd.render_to_image(stage.world, s_off, frame_own_off, error));
            const int own_srgb[3] = {srgb8(0.15f), srgb8(0.25f), srgb8(0.85f)};
            int worst_own = 0;
            for (const SamplePt& pt : pts) {
                const auto px = pixel_at(frame_own_off, kW, pt.px, pt.py);
                for (std::size_t c = 0; c < 3; ++c) worst_own = std::max(worst_own, std::abs(static_cast<int>(px[c]) - own_srgb[c]));
            }
            std::printf("    sample_at [off]: max |own-expected|=%d (limit 2)\n", worst_own);
            JAGE_CHECK(worst_own <= 2);
        }

        JAGE_CHECK(dev->gpu_errors() == 0);
    };

    // Desktop profile + reference image.
    std::vector<std::uint8_t> desktop_b;
    run_scene(false, desktop_b);
    // the file is the desktop profile's frame, which a texture slots device does not render
    if (!desktop_b.empty() && !slots_device) {
        const r::Backend backend = dev->capabilities().backend;
        const std::string file = std::string(JAGE_TERRAIN_REFS) + "/terrain-sample-at.rgba";
        std::vector<std::uint8_t> ref;
        if (backend == r::Backend::Metal) {
            if (jage::test::load_reference(file, desktop_b, ref, true)) {
                const std::size_t off = r::compare_reference(desktop_b, ref, 1);
                if (off != 0) jage::test::keep_actual(file, desktop_b);
                JAGE_CHECK(off == 0u);
            }
        } else if (jage::test::read_reference(file, ref)) {
            JAGE_CHECK(ref.size() == desktop_b.size());
            const std::span<const std::uint8_t> frame(desktop_b), metal(ref);
            std::size_t off = 0;
            for (std::size_t idx = 0; idx + 4 <= std::min(frame.size(), metal.size()); idx += 4)
                off += r::compare_reference(frame.subspan(idx, 4), metal.subspan(idx, 4), 2) != 0 ? 1u : 0u;
            std::printf("    sample_at: %zu pixels more than two levels off Metal's frame without anisotropy\n", off);
            if (off * 200 > desktop_b.size() / 4) jage::test::keep_actual(file, desktop_b);
            JAGE_CHECK(off * 200 <= desktop_b.size() / 4);
        }
    }

    // Low shader profile (Metal and D3D12 only; Vulkan skips, and a texture slots device has run its one profile above).
    if (!rn::runs_low_profile(dev->capabilities().backend)) {
        std::printf("%s", rn::kLowProfileSkipped);
    } else if (!slots_device) {
        std::vector<std::uint8_t> unused_b;
        run_scene(true, unused_b);
    }
}

}  // namespace

JAGE_TEST(sample_at, mesh_matches_terrain_across_profiles_and_modes) {
    sample_scene_on(jage::test::create_native_device("terrain-sample-at"));
}

// Bug: every graph that samples the terrain compiled the search for the ground's cells, with no stochastic layer in the world.
// A terrain that comes with one keeps the plate's form until the one with the cells is made, and no frame waits or loses the plate.
JAGE_TEST(sample_at, a_sampling_graph_holds_the_grounds_cells_only_over_a_stochastic_terrain_and_keeps_its_form_meanwhile) {
    auto dev = jage::test::create_native_device("terrain-sample-cells");
    if (!dev || dev->capabilities().binding == r::BindingModel::TextureSlots) return;
    namespace p = jage::platform;
    namespace j = jage::core::json;
    std::string error, text;
    jage::scene::WorldTerrain wt;
    wt.set = true; wt.samples = 129; wt.quantum = 1.0 / 1024.0; wt.layers = {"l0", "l1"};
    jage::scene::WorldGrid wg;
    wg.cell = 128.0; wg.count_x = wg.count_z = 1;
    tr::WorldTiles tiles;
    JAGE_CHECK(tiles.open_function(wt, wg, &flat_zero, nullptr, error));
    j::Value look;
    j::ParseError bad;
    JAGE_CHECK(p::read_text(p::join(JAGE_TERRAIN_FIXTURES, "terrain_at_position_unlit.material.json"), text) && j::parse(text, look, bad));
    if (j::Value* props = look.find("properties")) props->set("_Marker", j::Value(1.0));

    const jage::test::TempDir tmp("terrain-sample-cells", true);
    const std::string log = p::join(tmp.path(), "requests.txt");
    jage::shaders::set_request_log(log);
    struct LogOff { ~LogOff() { jage::shaders::set_request_log(""); } } log_off;
    const auto asked_with_cells = [&] {
        std::string lines;
        std::size_t n = 0;
        JAGE_CHECK(p::read_text(log, lines) && lines.find("fsMain") != std::string::npos);
        for (std::size_t at = lines.find("JAGE_TERRAIN_SAMPLE_CELLS=1"); at != std::string::npos; at = lines.find("JAGE_TERRAIN_SAMPLE_CELLS=1", at + 1)) ++n;
        return n;
    };

    rn::Renderer rnd(*dev);
    JAGE_CHECK(rnd.init(error));
    tr::detail::Stage stage;
    tr::detail::stage_view(stage, tr::detail::kClearColor, 50.0f, 500.0f);
    tr::detail::aim(stage, {64, 30, 64}, {64, 0, 64}, {0, 0, -1});
    std::vector<std::string> issues;
    constexpr std::uint64_t kPlate = 882101, kLook = 882102;
    rnd.bind_mesh(kPlate, rnd.meshes().add_primitive("terrain-test/cells-plate", rn::make_plane(20.0f, 1)));
    rnd.bind_material(kLook, rn::load_graph_material(rnd.materials(), rnd.textures(), "terrain-test/cells-look", look, JAGE_TERRAIN_FIXTURES, {}, issues));
    JAGE_CHECK(issues.empty());
    const jage::ecs::Entity plate = stage.world.create<jage::scene::Transform, rn::MeshRenderer>();
    stage.world.get<jage::scene::Transform>(plate)->position = {64, 1, 64};
    stage.world.get<rn::MeshRenderer>(plate)->mesh.id = kPlate;
    stage.world.get<rn::MeshRenderer>(plate)->material.id = kLook;
    rn::RenderSettings s = tr::detail::check_settings(64, 64);
    s.depth_normals_prepass = true;

    std::unique_ptr<tr::TerrainRenderer> ground;
    const auto stand = [&](bool cells) {
        tr::TerrainMaterial tm;
        tm.layers = tr::synthetic_layers(2, 32);
        tm.compression = tr::LayerCompression::None;
        tm.stochastic.enabled = cells;
        auto next = tr::TerrainRenderer::create(rnd, wt, wg, 1, tm, error);
        tr::RenderTile tile;
        JAGE_CHECK(next != nullptr && tiles.bake(0, 0, tile, error) && next->add(std::move(tile), error));
        ground = std::move(next);
    };
    std::vector<std::uint8_t> px;
    const auto plate_drawn = [&] { const auto c = pixel_at(px, 64, 32, 32); return c[0] < 15 && c[1] > 240 && c[2] > 170; };
    const auto form_is = [&](bool cells) {
        std::size_t draws = 0, alike = 0;
        for (const std::vector<rn::Bucket>* view : {&rnd.buckets(), &rnd.shadow_buckets()})
            for (const rn::Bucket& b : *view) if (b.shader.starts_with("ShaderGraph:")) { ++draws; alike += ((b.variant & rn::kLitGraphCells) != 0u) == cells ? 1u : 0u; }
        return draws != 0u && alike == draws;
    };

    stand(false);
    for (int frame = 0; frame < 2; ++frame) JAGE_CHECK(rnd.render_to_image(stage.world, s, px, error));
    const std::size_t over_plain = asked_with_cells();
    std::printf("    over a terrain without a stochastic layer: %zu requests with the cells\n", over_plain);
    JAGE_CHECK(plate_drawn() && form_is(false) && over_plain == 0u);

    rnd.set_threaded_pipelines(true, 0, 200'000'000);
    bool made_before = false;
    for (const bool cells : {true, false, true}) {
        stand(cells);
        int frames = 0, former = 0, bare = 0;
        for (const jage::test::HangDeadline deadline(120.0); deadline.open() && (frames == 0 || !form_is(cells) || rnd.threaded_jobs_unfinished() != 0); ++frames) {
            stage.world.advance_tick();
            if (!rnd.render_to_image(stage.world, s, px, error)) { JAGE_CHECK(false); break; }
            former += form_is(cells) ? 0 : 1;
            bare += plate_drawn() ? 0 : 1;
        }
        std::printf("    to a terrain %s: %d frames, %d in the former form, %d without the plate\n", cells ? "with cells" : "without", frames, former, bare);
        JAGE_CHECK(form_is(cells) && bare == 0);
        // frames went on while the worker, held back before each pipeline, made the form no frame had drawn
        if (!made_before && cells) JAGE_CHECK(former >= 2);
        made_before = made_before || cells;
    }
    rnd.set_threaded_pipelines(false);
    JAGE_CHECK(asked_with_cells() > 0u);
}

namespace {
void sample_stream_on(std::unique_ptr<r::Device> dev) {
    if (!dev) return;
    namespace sg = jage::shadergraph;
    namespace j = jage::core::json;
    std::string error;

    rn::Renderer rnd(*dev);
    JAGE_CHECK(rnd.init(error));

    jage::scene::WorldTerrain wt;
    wt.set = true;
    wt.samples = 129;
    wt.base = -10.0;
    wt.quantum = 1.0 / 256.0;
    wt.layers = {"grass", "path"};
    jage::scene::WorldGrid wg;
    wg.cell = 128.0;
    wg.count_x = 2;
    wg.count_z = 1;

    auto flat_zero = [](std::int64_t, std::int64_t, const void*) -> float { return 0.0f; };
    auto flat_two = [](std::int64_t, std::int64_t, const void*) -> float { return 2.0f; };
    auto all_layer0 = [](std::int64_t, std::int64_t, const void*) -> std::uint8_t { return 0u; };
    auto all_layer1 = [](std::int64_t, std::int64_t, const void*) -> std::uint8_t { return 1u; };

    tr::WorldTiles tiles_l0, tiles_l1, tiles_l0_high;
    JAGE_CHECK(tiles_l0.open_function(wt, wg, flat_zero, nullptr, error));
    tiles_l0.set_quads(all_layer0, nullptr);
    JAGE_CHECK(tiles_l1.open_function(wt, wg, flat_zero, nullptr, error));
    tiles_l1.set_quads(all_layer1, nullptr);
    JAGE_CHECK(tiles_l0_high.open_function(wt, wg, flat_two, nullptr, error));
    tiles_l0_high.set_quads(all_layer0, nullptr);

    tr::TerrainMaterial near_mat;
    near_mat.layers = tr::synthetic_layers(2, 64);
    near_mat.layers[0].tile_x = near_mat.layers[0].tile_z = 4.0f;
    near_mat.layers[1].tile_x = near_mat.layers[1].tile_z = 4.0f;
    near_mat.compression = tr::LayerCompression::None;
    near_mat.surface_material = "terrain_albedo_unlit.material.json";
    near_mat.assets_dir = JAGE_TERRAIN_FIXTURES;
    // Colour map baked with layer 0 so far fallback is distinct from layer 1.
    JAGE_CHECK(tr::bake_colour_map(tiles_l0, near_mat, 64, near_mat.colour_map, error));

    // At least 3 slots so step 3's replacement add has a free slot while (0, 0) stays resident and freed slots wait kFramesInFlight frames.
    auto near_r = tr::TerrainRenderer::create(rnd, wt, wg, 4, near_mat, error);
    JAGE_CHECK(near_r != nullptr);
    if (near_r == nullptr) return;
    {
        tr::RenderTile t00;
        JAGE_CHECK(tiles_l0.bake(0, 0, t00, error) && near_r->add(std::move(t00), error));
    }

    jage::scene::WorldGrid fg = wg;
    fg.cell = 256.0;
    fg.count_x = fg.count_z = 1;
    tr::TerrainMaterial far_mat;
    far_mat.layers = near_mat.layers;
    far_mat.compression = tr::LayerCompression::None;
    far_mat.colour_map = near_mat.colour_map;
    far_mat.surface_material = "terrain_albedo_unlit.material.json";
    far_mat.assets_dir = JAGE_TERRAIN_FIXTURES;
    auto far_r = tr::TerrainRenderer::create(rnd, wt, fg, 1, far_mat, error);
    JAGE_CHECK(far_r != nullptr && far_r->set_far(*near_r, error));
    if (far_r == nullptr) return;
    {
        const std::uint16_t code0 = 2560u;  // -10 + 2560/256 = 0.0 m
        std::vector<std::uint16_t> fcodes(131u * 131u, code0);
        std::vector<std::uint8_t> fquads(130u * 130u, 0u);
        tr::RenderTile ftile;
        JAGE_CHECK(tr::tile_from_codes(wt, 0, 0, fcodes, 1, fquads, ftile, error) && far_r->add(std::move(ftile), error));
    }

    // Probe quad graph writing (Albedo.r, Albedo.g, Valid) with Reach = 0.
    sg::Graph probe_g = sg::new_graph("terrain-sample-stream-probe", sg::TargetMaterial::Unlit);
    {
        std::string pos_id, ts_id, cf_id;
        JAGE_CHECK(sg::add_node(probe_g, "Position", 0, 0, j::Value(j::Object{}), pos_id, error));
        JAGE_CHECK(sg::add_node(probe_g, "TerrainSurfaceAtPosition", 0, 0, j::Value(j::Object{}), ts_id, error));
        j::Object cfs;
        cfs.emplace_back("source_type", j::Value("string"));
        cfs.emplace_back("function", j::Value("StreamProbeOut"));
        cfs.emplace_back("body", j::Value("OutColor = float3(Albedo.r, Albedo.g, Valid);"));
        j::Array ins, outs;
        { j::Object o; o.emplace_back("id", j::Value(0)); o.emplace_back("name", j::Value("Albedo")); o.emplace_back("type", j::Value("vector3")); ins.push_back(j::Value(std::move(o))); }
        { j::Object o; o.emplace_back("id", j::Value(1)); o.emplace_back("name", j::Value("Valid")); o.emplace_back("type", j::Value("float")); ins.push_back(j::Value(std::move(o))); }
        { j::Object o; o.emplace_back("id", j::Value(2)); o.emplace_back("name", j::Value("OutColor")); o.emplace_back("type", j::Value("vector3")); outs.push_back(j::Value(std::move(o))); }
        cfs.emplace_back("inputs", j::Value(std::move(ins)));
        cfs.emplace_back("outputs", j::Value(std::move(outs)));
        JAGE_CHECK(sg::add_node(probe_g, "CustomFunction", 0, 0, j::Value(std::move(cfs)), cf_id, error));
        JAGE_CHECK(sg::connect(probe_g, pos_id, 0, ts_id, 13, error));
        JAGE_CHECK(sg::connect(probe_g, ts_id, 1, cf_id, 0, error));
        JAGE_CHECK(sg::connect(probe_g, ts_id, 4, cf_id, 1, error));
        JAGE_CHECK(sg::connect(probe_g, cf_id, 2, probe_g.fragment_blocks.front(), 0, error));
    }
    std::vector<std::string> issues;
    sg::GenerateOptions popts;
    popts.label = "terrain-sample-stream-probe";
    const std::uint32_t probe_mat = rn::add_graph_material(rnd.materials(), rnd.textures(), "terrain-test/sample-stream-probe", probe_g, "terrain-sample-stream-probe", j::Value(j::Object{}), {}, popts, issues);
    JAGE_CHECK(issues.empty());

    constexpr std::uint32_t kW = 128, kH = 128;
    constexpr std::uint64_t kQuadMeshId = 882101, kQuadMatId = 882111;
    rnd.bind_mesh(kQuadMeshId, rnd.meshes().add_primitive("terrain-test/sample-stream-quad", rn::make_plane(20.0f, 1)));
    rnd.bind_material(kQuadMatId, probe_mat);

    tr::detail::Stage stage;
    tr::detail::stage_view(stage, tr::detail::kClearColor, 50.0f, 500.0f);
    tr::detail::aim(stage, {192.0f, 20.0f, 64.0f}, {192.0f, 0.0f, 64.0f}, {0.0f, 0.0f, -1.0f});
    const jage::ecs::Entity quad = stage.world.create<jage::scene::Transform, rn::MeshRenderer>();
    stage.world.get<jage::scene::Transform>(quad)->position = {192.0f, 2.05f, 64.0f};
    stage.world.get<rn::MeshRenderer>(quad)->mesh.id = kQuadMeshId;
    stage.world.get<rn::MeshRenderer>(quad)->material.id = kQuadMatId;

    rn::RenderSettings s = tr::detail::check_settings(kW, kH);
    s.shadows = false;
    s.terrain_layers = true;
    s.terrain_sample = rn::TerrainSample::Full;

    const auto render_pair = [&](std::array<std::uint8_t, 4>& mesh_center, std::array<std::uint8_t, 4>& terr_center) {
        std::vector<std::uint8_t> mp, tp;
        stage.world.get<jage::scene::Transform>(quad)->scale = {1.0f, 1.0f, 1.0f};
        stage.world.advance_tick();
        JAGE_CHECK(rnd.render_to_image(stage.world, s, mp, error));
        stage.world.get<jage::scene::Transform>(quad)->scale = {0.0f, 0.0f, 0.0f};
        stage.world.advance_tick();
        JAGE_CHECK(rnd.render_to_image(stage.world, s, tp, error));
        mesh_center = pixel_at(mp, kW, kW / 2, kH / 2);
        terr_center = pixel_at(tp, kW, kW / 2, kH / 2);
    };
    const auto near_terrain = [&](const std::array<std::uint8_t, 4>& m, const std::array<std::uint8_t, 4>& t) {
        return std::abs(static_cast<int>(m[0]) - static_cast<int>(t[0])) <= 2 && std::abs(static_cast<int>(m[1]) - static_cast<int>(t[1])) <= 2;
    };
    const float probe_xyz[3] = {192.0f, 0.0f, 64.0f};
    const float g_grad = 4.0f / static_cast<float>(std::max(near_r->stats().layer_size, 1u));

    // Step 1: chunk (1, 0) not resident -> far colour map, Valid == 0, height 0.0 m.
    std::array<std::uint8_t, 4> m1{}, t1{};
    render_pair(m1, t1);
    std::vector<float> s1;
    JAGE_CHECK(near_r->read_sample_at(probe_xyz, g_grad, s1, error));
    std::printf("    sample_stream step 1 (absent): mesh=(%u,%u,%u) terr=(%u,%u,%u) source=%.0f h=%.3f\n",
                m1[0], m1[1], m1[2], t1[0], t1[1], t1[2], static_cast<double>(s1[0]), static_cast<double>(s1[1]));
    JAGE_CHECK(m1[2] == 0u);
    JAGE_CHECK(near_terrain(m1, t1));
    JAGE_CHECK(s1[0] == 1.0f && s1[9] == 0.0f && std::fabs(s1[1] - 0.0f) <= 1e-4f);

    // Step 2: add tile (1, 0) painted layer 1 -> N = 1 frame, Valid == 1, matches terrain-alone layer 1.
    {
        tr::RenderTile t10;
        JAGE_CHECK(tiles_l1.bake(1, 0, t10, error) && near_r->add(std::move(t10), error));
    }
    std::array<std::uint8_t, 4> m2{}, t2{};
    render_pair(m2, t2);
    std::printf("    sample_stream step 2 (add L1): mesh=(%u,%u,%u) terr=(%u,%u,%u)\n",
                m2[0], m2[1], m2[2], t2[0], t2[1], t2[2]);
    JAGE_CHECK(m2[2] >= 240u);
    JAGE_CHECK(near_terrain(m2, t2));
    JAGE_CHECK(std::abs(static_cast<int>(t2[0]) - static_cast<int>(t1[0])) + std::abs(static_cast<int>(t2[1]) - static_cast<int>(t1[1])) > 10);

    // Step 3: replace tile (1, 0) with layer 0 and height +2 m -> N = 1 frame, Valid == 1, layer 0 albedo, height +2.0 m.
    {
        tr::RenderTile t10_new;
        JAGE_CHECK(tiles_l0_high.bake(1, 0, t10_new, error) && near_r->add(std::move(t10_new), error));
    }
    std::array<std::uint8_t, 4> m3{}, t3{};
    render_pair(m3, t3);
    std::vector<float> s3;
    JAGE_CHECK(near_r->read_sample_at(probe_xyz, g_grad, s3, error));
    std::printf("    sample_stream step 3 (replace L0 +2m): mesh=(%u,%u,%u) terr=(%u,%u,%u) source=%.0f h=%.3f\n",
                m3[0], m3[1], m3[2], t3[0], t3[1], t3[2], static_cast<double>(s3[0]), static_cast<double>(s3[1]));
    JAGE_CHECK(m3[2] >= 240u);
    JAGE_CHECK(near_terrain(m3, t3));
    JAGE_CHECK(std::abs(static_cast<int>(m3[0]) - static_cast<int>(m2[0])) + std::abs(static_cast<int>(m3[1]) - static_cast<int>(m2[1])) > 10);
    JAGE_CHECK(s3[0] == 2.0f && s3[9] == 1.0f && std::fabs(s3[1] - 2.0f) <= 1e-4f);

    // Step 4: remove tile (1, 0) -> N = 1 frame, back to step 1's far colour map and height 0.0 m.
    near_r->remove(1, 0);
    std::array<std::uint8_t, 4> m4{}, t4{};
    render_pair(m4, t4);
    std::vector<float> s4;
    JAGE_CHECK(near_r->read_sample_at(probe_xyz, g_grad, s4, error));
    std::printf("    sample_stream step 4 (remove): mesh=(%u,%u,%u) terr=(%u,%u,%u) source=%.0f h=%.3f\n",
                m4[0], m4[1], m4[2], t4[0], t4[1], t4[2], static_cast<double>(s4[0]), static_cast<double>(s4[1]));
    JAGE_CHECK(m4[2] == 0u);
    JAGE_CHECK(std::abs(static_cast<int>(m4[0]) - static_cast<int>(m1[0])) <= 2 &&
               std::abs(static_cast<int>(m4[1]) - static_cast<int>(m1[1])) <= 2);
    JAGE_CHECK(s4[0] == 1.0f && s4[9] == 0.0f && std::fabs(s4[1] - 0.0f) <= 1e-4f);
    JAGE_CHECK(dev->gpu_errors() == 0);
}

// A pool whose texels pass one record buffer: the stats name the refusal with both sizes, one Error, no record buffer.
void sample_record_limit_on(std::unique_ptr<r::Device> dev) {
    if (!dev) return;
    JAGE_CHECK(dev->capabilities().binding == r::BindingModel::TextureSlots);
    struct ErrorCapture {
        std::vector<std::string> errors;
        static void sink(const jage::core::Diagnostic& d, void* user) {
            if (d.severity == jage::core::Severity::Error && d.subsystem == "terrain") static_cast<ErrorCapture*>(user)->errors.emplace_back(d.message);
        }
    };
    ErrorCapture cap;
    void* prev_user = nullptr;
    const jage::core::DiagnosticSink prev_sink = jage::core::diagnostic_sink(&prev_user);
    jage::core::set_diagnostic_sink(&ErrorCapture::sink, &cap);
    struct SinkRestore {
        jage::core::DiagnosticSink s;
        void* u;
        ~SinkRestore() { jage::core::set_diagnostic_sink(s, u); }
    } restore{prev_sink, prev_user};

    std::string error;
    rn::Renderer rnd(*dev);
    JAGE_CHECK(rnd.init(error));
    tr::WorldTiles tiles;
    JAGE_CHECK(tiles.open_synthetic(10, 2, 512, 513, 7, error, 2));
    tr::TerrainMaterial mat;
    mat.layers = tr::synthetic_layers(2, 32);
    mat.compression = tr::LayerCompression::None;
    tr::detail::Stage stage;
    tr::detail::stage_view(stage, tr::detail::kClearColor, 50.0f, 4000.0f);
    tr::detail::aim(stage, {256.0f, 300.0f, 256.0f}, {700.0f, 0.0f, 700.0f});
    rn::RenderSettings s = tr::detail::check_settings(64, 36);
    s.shadows = false;
    std::vector<std::uint8_t> px;
    rn::MaterialStore::GraphShader gs;
    gs.requirements = jage::shadergraph::kNeedsTerrainSample;
    rnd.materials().set_graph_shader("ShaderGraph:test-terrain-sample-limit", gs);

    // 84 slots of 513 samples fit one record buffer, 85 do not
    for (const std::uint32_t slots : {84u, 85u}) {
        auto terr = tr::TerrainRenderer::create(rnd, tiles.terrain(), tiles.grid(), slots, mat, error);
        JAGE_CHECK(terr != nullptr);
        if (terr == nullptr) return;
        tr::RenderTile tile;
        JAGE_CHECK(tiles.bake(0, 0, tile, error) && terr->add(std::move(tile), error));
        for (int frame = 0; frame < 3; ++frame) JAGE_CHECK(rnd.render_to_image(stage.world, s, px, error));
        const tr::TerrainStats st = terr->stats();
        if (slots == 84u) {
            JAGE_CHECK(st.sample_error == tr::TerrainSampleError::None && st.sample_needed_bytes == 0u && st.sample_limit_bytes == 0u);
            JAGE_CHECK(st.sample_record_bytes > 66'000'000u && st.sample_record_bytes <= 67'108'864u && cap.errors.empty());
        } else {
            JAGE_CHECK(st.sample_error == tr::TerrainSampleError::RecordLimit && tr::terrain_sample_error_name(st.sample_error) == "record-limit");
            JAGE_CHECK(st.sample_limit_bytes == 67'108'864u && st.sample_needed_bytes > st.sample_limit_bytes && st.sample_record_bytes == 0u && st.sample_bytes == 0u);
            JAGE_CHECK(cap.errors.size() == 1u);
            if (!cap.errors.empty())
                JAGE_CHECK(cap.errors.front() == "terrain sample skipped: the slots' texels take " + std::to_string(st.sample_needed_bytes) + " bytes, a record buffer of this device holds 67108864");
        }
        std::printf("    sample record limit, %u slots of 513 samples: error=%.*s needed=%llu record=%llu\n", slots, static_cast<int>(tr::terrain_sample_error_name(st.sample_error).size()),
                    tr::terrain_sample_error_name(st.sample_error).data(), static_cast<unsigned long long>(st.sample_needed_bytes), static_cast<unsigned long long>(st.sample_record_bytes));
    }
}
}  // namespace

JAGE_TEST(sample_stream, add_replace_and_remove_reach_mesh_in_one_frame) {
    sample_stream_on(jage::test::create_native_device("terrain-sample-stream"));
}

// The GL classes on a machine with an OpenGL ES 3 driver, whatever the native device is.
JAGE_TEST(sample_at, the_gl_classes_answer_the_sample_and_name_a_pool_past_the_record_limit) {
    for (const r::DeviceClass cls : {r::DeviceClass::Gl32, r::DeviceClass::Gl31, r::DeviceClass::Gl30}) {
        sample_function_on(jage::test::create_gles_device(cls, "the terrain sample's values"));
        sample_scene_on(jage::test::create_gles_device(cls, "the terrain sample's mesh frame"));
        sample_stream_on(jage::test::create_gles_device(cls, "the terrain sample after a streamed tile"));
        sample_record_limit_on(jage::test::create_gles_device(cls, "the terrain sample's record limit"));
    }
}

JAGE_TEST(sample_at, cli_sample_at_and_sample_cost) {
    auto dev = jage::test::create_native_device("terrain-sample-cli");
    if (!dev) return;
    const std::string self = jage::platform::executable_path();
    jage::platform::ProcessResult res;
    const std::string_view bad_cost[] = {"terrain", "render", "--synthetic", "4", "--sample-cost"};
    JAGE_CHECK(jage::test::run_process(self, bad_cost, res, 2));
    const std::string_view bare_at[] = {"terrain", "render", "--synthetic", "4", "--sample-at"};
    JAGE_CHECK(jage::test::run_process(self, bare_at, res, 2));
    const std::string_view bad_at[] = {"terrain", "render", "--synthetic", "4", "--sample-at", "not_a_vec"};
    JAGE_CHECK(jage::test::run_process(self, bad_at, res, 2));
    const std::string_view good_at[] = {"terrain", "render", "--synthetic", "4", "--paint", "2", "--layers", "synthetic", "--slots", "16", "--sample-at", "1000,0,1000;99999,0,99999", "--json"};
    JAGE_CHECK(jage::test::run_process(self, good_at, res, 0));
    {
        jage::core::json::Value j;
        jage::core::json::ParseError perr;
        const bool parsed = jage::core::json::parse(res.stdout_text, j, perr);
        JAGE_CHECK(parsed);
        const jage::core::json::Value* arr = parsed ? j.find("sample_at") : nullptr;
        JAGE_CHECK(arr != nullptr && arr->type() == jage::core::json::Type::Array && arr->as_array().size() == 2u);
        if (arr != nullptr && arr->type() == jage::core::json::Type::Array && arr->as_array().size() == 2u) {
            JAGE_CHECK(arr->as_array()[0].find("source") != nullptr && arr->as_array()[0].find("source")->as_int() == 2);
            JAGE_CHECK(arr->as_array()[1].find("source") != nullptr && arr->as_array()[1].find("source")->as_int() == 0);
        }
    }
    const std::string_view good_cost[] = {"terrain", "render", "--synthetic", "4", "--paint", "2", "--layers", "synthetic", "--slots", "16", "--timing", "--sample-cost", "--profile", "deck", "--size", "64x64", "--frames", "2", "--json"};
    JAGE_CHECK(jage::test::run_process(self, good_cost, res, 0));
    {
        jage::core::json::Value j;
        jage::core::json::ParseError perr;
        const bool parsed = jage::core::json::parse(res.stdout_text, j, perr);
        JAGE_CHECK(parsed);
        const jage::core::json::Value* sc = parsed ? j.find("sample_cost") : nullptr;
        JAGE_CHECK(sc != nullptr && sc->find("slab_pixels") != nullptr && sc->find("slab_pixels")->as_int() > 0);
    }
}

JAGE_TEST(sample_at, cli_timing_reports_shadow_pass_gpu_time) {
    auto dev = jage::test::create_native_device("terrain-timing-cli");
    if (!dev) return;
    const std::string self = jage::platform::executable_path();
    jage::platform::ProcessResult res;
    const std::string_view cmd[] = {"terrain", "render", "--synthetic", "4", "--slots", "16", "--timing", "--size", "128x128", "--frames", "10", "--json"};
    JAGE_CHECK(jage::test::run_process(self, cmd, res, 0));
    jage::core::json::Value j;
    jage::core::json::ParseError perr;
    const bool parsed = jage::core::json::parse(res.stdout_text, j, perr);
    JAGE_CHECK(parsed);
    const jage::core::json::Value* tm = parsed ? j.find("timing") : nullptr;
    JAGE_CHECK(tm != nullptr);
    if (tm == nullptr) return;
    const jage::core::json::Value* frame = tm->find("gpu_frame_ms");
    const jage::core::json::Value* shadows = tm->find("gpu_shadows_ms");
    const jage::core::json::Value* shadows_off = tm->find("gpu_shadows_off_ms");
    JAGE_CHECK(frame != nullptr && shadows != nullptr && shadows_off != nullptr);
    if (frame == nullptr || shadows == nullptr || shadows_off == nullptr) return;
    const double frame_ms = frame->as_double();
    const double shadows_ms = shadows->as_double();
    const double shadows_off_ms = shadows_off->as_double();
    std::printf("    terrain timing: frame=%.6f ms shadows=%.6f ms shadows_off=%.6f ms\n", frame_ms, shadows_ms, shadows_off_ms);
    JAGE_CHECK(shadows_ms <= frame_ms);
    if (frame_ms > 0.0) {
        JAGE_CHECK(shadows_ms > 0.0);
        JAGE_CHECK(shadows_off_ms > 0.0);
    }
}

JAGE_TEST(streamed, directional_fill_reuses_main_light_shadow) {
    auto dev = jage::test::create_native_device("terrain-dir-fill");
    if (!dev) return;
    const jage::test::TempDir td("terrain-dir-fill-graph", true);
    const std::string& assets_dir = td.path();
    std::string error;
    jage::scene::WorldTerrain wt;
    wt.set = true; wt.samples = 129; wt.quantum = 1.0 / 1024.0; wt.layers = {"l0"};
    jage::scene::WorldGrid wg;
    wg.cell = 512.0; wg.count_x = 2; wg.count_z = 2;
    tr::WorldTiles flat_tiles;
    JAGE_CHECK(flat_tiles.open_function(wt, wg, &flat_zero, nullptr, error));

    namespace sg = jage::shadergraph;
    sg::Graph lit_g = sg::new_graph("terrain-dir-fill-lit", sg::TargetMaterial::Lit);
    std::string ti_id, err;
    JAGE_CHECK(sg::add_node(lit_g, "TerrainSurface", 0, 0, jage::core::json::Value(jage::core::json::Object{}), ti_id, err));
    for (const std::string& b : lit_g.fragment_blocks) {
        const std::string d = lit_g.find_node(b)->setting("descriptor");
        if (d == "SurfaceDescription.BaseColor") JAGE_CHECK(sg::connect(lit_g, ti_id, 0, b, 0, err));
    }
    const std::string lit_mat = write_terrain_hook_pair(assets_dir, "dir_fill_lit", lit_g);

    for (const bool use_graph : {false, true}) {
        rn::Renderer rnd(*dev);
        JAGE_CHECK(rnd.init(error));
        tr::TerrainMaterial tm;
        tm.compression = tr::LayerCompression::None;
        tr::TerrainLayer l;
        l.albedo = solid_rgba(16, 180, 180, 180, 255);
        l.specular_off = true;
        tm.layers.push_back(std::move(l));
        if (use_graph) { tm.surface_material = lit_mat; tm.assets_dir = assets_dir; }
        auto near_r = tr::TerrainRenderer::create(rnd, wt, wg, 2, tm, error);
        jage::scene::WorldTerrain ft = wt;
        jage::scene::WorldGrid fg;
        fg.cell = 8192.0; fg.count_x = fg.count_z = 1;
        auto far_r = tr::TerrainRenderer::create(rnd, ft, fg, 1, tr::TerrainMaterial{}, error);
        JAGE_CHECK(near_r != nullptr && far_r != nullptr && far_r->set_far(*near_r, error));
        tr::RenderTile nt;
        JAGE_CHECK(flat_tiles.bake(0, 0, nt, error) && near_r->add(std::move(nt), error));
        std::vector<std::uint16_t> fcodes(131u * 131u, 0);
        std::vector<std::uint8_t> fquads(130u * 130u, 0);
        tr::RenderTile ftile;
        JAGE_CHECK(tr::tile_from_codes(ft, 0, 0, fcodes, 1, fquads, ftile, error) && far_r->add(std::move(ftile), error));

        tr::detail::Stage stage;
        tr::detail::stage_view(stage, tr::detail::kClearColor, 50.0f, 8000.0f, {0.0f, -1.0f, 0.0f});
        const jage::ecs::TypeId et[] = {jage::ecs::type_id<rn::Environment>()};
        const jage::ecs::Entity env_e = stage.world.create(et);
        rn::Environment* env = stage.world.get<rn::Environment>(env_e);
        env->ambient_mode = rn::AmbientMode::Flat; env->ambient_sky_color = {0, 0, 0, 1}; env->ambient_intensity = 0.0f; env->reflection_intensity = 0.0f;
        rn::Light* sun = stage.world.get<rn::Light>(stage.sun);
        sun->color = {1.0f, 0.0f, 0.0f}; rn::set_reference_intensity(*sun, 3.0f); sun->shadows = true;
        const jage::ecs::TypeId lt[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
        const jage::ecs::Entity fill_e = stage.world.create(lt);
        stage.world.get<jage::scene::Transform>(fill_e)->rotation = rn::quat_from_euler_degrees(-35, 180, 0);
        rn::Light* fill = stage.world.get<rn::Light>(fill_e);
        fill->kind = rn::LightKind::Directional; fill->color = {0.0f, 1.0f, 0.0f}; rn::set_reference_intensity(*fill, 3.0f); fill->shadows = false;
        const std::uint32_t cube = rnd.meshes().add_primitive("tr/dir-fill-caster", rn::make_cube(1));
        rn::GpuMaterial cm; cm.sampler = rnd.textures().sampler();
        const std::uint32_t cmat = rnd.materials().add("tr/dir-fill-cmat", cm, "Lit", false, false);
        const jage::ecs::TypeId mt[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
        for (const float cx : {256.0f, 768.0f}) {
            const jage::ecs::Entity ce = stage.world.create(mt);
            stage.world.get<jage::scene::Transform>(ce)->position = {cx, 8.0f, 256.0f};
            stage.world.get<jage::scene::Transform>(ce)->scale = {10.0f, 1.0f, 10.0f};
            rn::MeshRenderer* mr = stage.world.get<rn::MeshRenderer>(ce);
            mr->mesh.id = cx < 500.0f ? 674101 : 674102; mr->material.id = 674001;
            mr->shadow_casting_mode = rn::ShadowCastingMode::ShadowsOnly;
            rnd.bind_mesh(mr->mesh.id, cube); rnd.bind_material(mr->material.id, cmat);
        }
        rn::RenderSettings s = tr::detail::check_settings(64, 64);
        s.shadows = true; s.shadow_distance = 100.0f; s.shadow_levels = 2; s.shadow_level_resolution = 512;

        for (const bool far_view : {false, true}) {
            const float cx = far_view ? 768.0f : 256.0f;
            tr::detail::aim(stage, {cx, 40.0f, 256.0f}, {cx, 0.0f, 256.0f}, {0, 0, -1});
            std::vector<float> ctrl_hdr, on_hdr, half_hdr;
            // Control: use_main_light_shadow = false.
            sun->shadow_strength = 1.0f; fill->use_main_light_shadow = false; fill->shadows = false;
            stage.world.advance_tick();
            JAGE_CHECK(rnd.render_to_float(stage.world, s, ctrl_hdr, error));
            const std::uint32_t ctrl_views = rnd.stats().shadow_views;
            const float* csh = &ctrl_hdr[(32u * 64u + 32u) * 4u];
            const float* clit = &ctrl_hdr[(32u * 64u + 58u) * 4u];
            JAGE_CHECK(clit[0] > 0.5f && clit[1] > 0.2f && csh[0] < 0.01f && std::fabs(csh[1] - clit[1]) < 1e-3f);
            // Enabled with shadows=true: attenuated to 0 and 0 extra shadow views.
            fill->use_main_light_shadow = true; fill->shadows = true;
            stage.world.advance_tick();
            JAGE_CHECK(rnd.render_to_float(stage.world, s, on_hdr, error));
            const float* osh = &on_hdr[(32u * 64u + 32u) * 4u];
            const float* olit = &on_hdr[(32u * 64u + 58u) * 4u];
            const bool on_ok = rnd.stats().shadow_views == ctrl_views && osh[1] < 0.01f * olit[1] && std::fabs(olit[1] - clit[1]) < 1e-3f;
            if (!on_ok)
                std::printf("    terrain (%s, %s): shadowed (%.4f, %.4f), lit (%.4f, %.4f), %u views against %u\n", use_graph ? "graph" : "built in", far_view ? "far" : "near",
                            static_cast<double>(osh[0]), static_cast<double>(osh[1]), static_cast<double>(olit[0]), static_cast<double>(olit[1]), rnd.stats().shadow_views, ctrl_views);
            JAGE_CHECK(on_ok);
            // Partial shadow_strength = 0.5: fill matches sun shadow factor.
            sun->shadow_strength = 0.5f;
            stage.world.advance_tick();
            JAGE_CHECK(rnd.render_to_float(stage.world, s, half_hdr, error));
            const float* hsh = &half_hdr[(32u * 64u + 32u) * 4u];
            const float* hlit = &half_hdr[(32u * 64u + 58u) * 4u];
            JAGE_CHECK(std::fabs(hsh[0] / hlit[0] - 0.5f) < 0.02f && std::fabs(hsh[1] / hlit[1] - hsh[0] / hlit[0]) < 0.01f);
        }
    }
}

namespace {
void terrain_takes_bounce(bool graph) {
    auto dev = jage::test::create_native_device("jage-terrain-bounce");
    if (!dev || !rn::feature_refusal(dev->capabilities(), "gi.bounce").empty()) return;
    namespace sg = jage::shadergraph;
    namespace j = jage::core::json;
    const jage::test::TempDir dir("jage-terrain-bounce", true);
    std::string error, node;
    sg::Graph g = sg::new_graph("jage-bounce", sg::TargetMaterial::Unlit);
    JAGE_CHECK(sg::add_node(g, "BakedGI", 0, 0, j::Value(j::Object{}), node, error));
    for (const auto& block : g.fragment_blocks)
        if (g.find_node(block)->setting("descriptor") == "SurfaceDescription.BaseColor")
            JAGE_CHECK(sg::connect(g, node, 1, block, 0, error));
    tr::TerrainMaterial mat;
    mat.assets_dir = dir.path();
    if (graph) mat.surface_material = write_terrain_hook_pair(mat.assets_dir, "jage_bounce", g);
    mat.compression = tr::LayerCompression::None;
    tr::TerrainLayer layer;
    layer.albedo = solid_rgba(16, 128, 128, 128, 255);
    mat.layers = {layer};
    jage::scene::WorldTerrain wt;
    wt.set = true; wt.samples = 129; wt.base = -10.0; wt.quantum = 1.0 / 1024.0; wt.layers = {"plain"};
    jage::scene::WorldGrid wg;
    wg.cell = 512.0; wg.count_x = 16; wg.count_z = 16;
    tr::WorldTiles tiles;
    rn::Renderer rnd(*dev);
    JAGE_CHECK(rnd.init(error));
    auto terr = tr::TerrainRenderer::create(rnd, wt, wg, 1, mat, error);
    tr::RenderTile tile;
    if (!terr || !tiles.open_function(wt, wg, &flat_zero, nullptr, error) ||
        !tiles.bake(0, 0, tile, error) || !terr->add(std::move(tile), error)) {
        std::printf("    terrain receiver: %s\n", error.c_str());
        JAGE_CHECK(false);
        return;
    }
    tr::detail::Stage stage;
    tr::detail::stage_view(stage, tr::detail::kClearColor, 50.0f, 2000.0f, {0.25f, -0.35f, 0.90f});
    tr::detail::aim(stage, {256, 2, 257}, {256, 0, 256});
    const auto wall = stage.world.create<jage::scene::Transform, rn::MeshRenderer>();
    auto& t = *stage.world.get<jage::scene::Transform>(wall);
    t.position = {257, 1, 256};
    t.scale = {0.25f, 2, 4};
    auto& mr = *stage.world.get<rn::MeshRenderer>(wall);
    mr.mesh.id = 992101; mr.material.id = 992102;
    rnd.bind_mesh(mr.mesh.id, rnd.meshes().add_primitive("jage/wall", rn::make_cube(1)));
    rn::GpuMaterial red;
    red.sampler = rnd.textures().sampler();
    red.emission_color[0] = 20;
    rnd.bind_material(mr.material.id, rnd.materials().add("jage/emitter", red, "Lit", false, false));
    auto s = tr::detail::check_settings(128, 128);
    s.dynamic_gi = true;
    s.scene_clipmap = rn::SceneClipmapTier::Low;
    float result[2]{};
    for (unsigned k = 0; k < 2; ++k) {
        s.gi_bounce = k == 0 ? rn::GiBounce::Off : rn::GiBounce::Pixel;
        std::uint32_t frames = 0;
        JAGE_CHECK(rn::settle_clipmap(rnd, stage.world, s, 1800, frames, error));
        std::vector<float> px;
        if (!rnd.render_to_float(stage.world, s, px, error)) { JAGE_CHECK(false); return; }
        result[k] = px[(64 * 128 + 64) * 4];
    }
    std::printf("    %s bounce %.6f off %.6f\n", graph ? "graph" : "terrain", static_cast<double>(result[1]), static_cast<double>(result[0]));
    JAGE_CHECK(result[1] > result[0] + 0.01f);
    s.depth_normals_prepass = true;
    s.msaa = 1;
    s.scene_clipmap = rn::SceneClipmapTier::Medium;
    s.final_gather = rn::FinalGather::Medium;
    std::uint32_t count = 0;
    JAGE_CHECK(rn::settle_clipmap(rnd, stage.world, s, 1800, count, error));
    rnd.reset_history();
    std::vector<float> px;
    float centre[3]{};  // the gather's irradiance, the lit ground with it, the lit ground with the cells alone
    float beside[3]{};  // the same beside the wall: at the centre the two lights cross
    for (unsigned k = 0; k < 3; ++k) {
        s.debug_view = k == 0 ? 42u : 0u;
        s.final_gather = k == 2 ? rn::FinalGather::Off : rn::FinalGather::Medium;
        for (unsigned frame = 0; frame < 64; ++frame) {
            if (!rnd.render_to_float(stage.world, s, px, error)) { JAGE_CHECK(false); return; }
        }
        JAGE_CHECK(rnd.stats().final_gather == s.final_gather);
        centre[k] = px[(64 * 128 + 64) * 4];
        beside[k] = px[(64 * 128 + 104) * 4];
    }
    for (const float* at : {centre, beside})
        std::printf("    %s: gather %.6f lit %.6f with cells alone %.6f\n", at == centre ? "centre" : "beside the wall", static_cast<double>(at[0]), static_cast<double>(at[1]), static_cast<double>(at[2]));
    // the graph draws the irradiance itself, the terrain its albedo (sRGB 128) times it under at most the sun and sky measured without bounce
    const float low = graph ? 0.95f * centre[0] : 0.2159f * centre[0], high = graph ? 1.05f * centre[0] : low + result[0];
    JAGE_CHECK(centre[0] > 0 && centre[1] > low && centre[1] < high);
    JAGE_CHECK(std::abs(beside[1] - beside[2]) > 0.02f * beside[1]);
}
}

JAGE_TEST(surface_hook, baked_gi_takes_cell_bounce_at_the_terrain_surface) { terrain_takes_bounce(true); }
JAGE_TEST(surface_hook, the_terrain_shader_takes_cell_bounce) { terrain_takes_bounce(false); }

JAGE_TEST(surface_hook, terrain_cells_follow_streaming_height_edits_and_cuts) {
    auto dev = jage::test::create_native_device("jage-terrain-provider");
    if (!dev || !rn::feature_refusal(dev->capabilities(), "gi.bounce").empty()) return;
    std::uint64_t initial = 0;
    for (const unsigned workers : {0u, 1u}) {
        jage::jobs::ScopedStart jobs(workers);
        std::string error;
        rn::Renderer rnd(*dev);
        JAGE_CHECK(rnd.init(error));
        jage::scene::WorldTerrain wt;
        wt.set = true; wt.samples = 129; wt.base = -10; wt.quantum = 1.0 / 1024.0; wt.layers = {"rock"};
        jage::scene::WorldGrid wg;
        wg.cell = 128; wg.count_x = 1; wg.count_z = 1;
        tr::WorldTiles tiles;
        tr::RenderTile tile;
        JAGE_CHECK(tiles.open_function(wt, wg, &flat_zero, nullptr, error));
        JAGE_CHECK(tiles.bake(0, 0, tile, error));
        tr::TerrainMaterial mat;
        tr::TerrainLayer rock;
        rock.albedo = solid_rgba(16, 200, 30, 20, 255);
        mat.compression = tr::LayerCompression::None;
        mat.albedo_srgb = false;
        mat.layers = {rock};
        auto terrain = tr::TerrainRenderer::create(rnd, wt, wg, 2, mat, error);
        if (!terrain || !terrain->add(tile, error)) { JAGE_CHECK(false); return; }
        tr::detail::Stage stage;
        tr::detail::stage_view(stage, tr::detail::kClearColor, 50.0f, 2000.0f, {0.25f, -0.35f, 0.90f});
        auto s = tr::detail::check_settings(80, 48);
        s.dynamic_gi = true;
        s.gi_bounce = rn::GiBounce::Pixel;
        s.scene_clipmap = rn::SceneClipmapTier::Low;
        auto digest = [&](float x) {
            tr::detail::aim(stage, {x, 2, 65}, {x, 0, 64});
            stage.world.advance_tick();
            std::uint32_t frames = 0;
            std::uint64_t hash = 0;
            JAGE_CHECK(rn::settle_clipmap(rnd, stage.world, s, 1800, frames, error));
            JAGE_CHECK(rnd.scene_clipmap() && rnd.scene_clipmap()->digest(hash, error));
            return hash;
        };
        auto trace = [&]() {
            const rn::ClipmapRay rays[] = {{{64.5, 2, 64.5}, {0, -1, 0}}};
            std::vector<rn::ClipmapRayResult> out;
            JAGE_CHECK(rn::trace_clipmap_rays(rnd, stage.world, s, rays, out, error) && out.size() == 1);
            return out.empty() ? rn::ClipmapRayResult{} : out.front();
        };
        const auto first = digest(64);
        const auto hit = trace();
        JAGE_CHECK(hit.outcome == rn::ClipmapRayOutcome::Hit && hit.radiance[0] > hit.radiance[1] && std::abs(hit.distance - 2) <= 0.25f);
        if (workers == 1) {
            JAGE_CHECK(first == initial);
            terrain.reset();
            mat.colour_map = solid_rgba(16, 20, 200, 30, 255);
            mat.colour_map_srgb = false;
            terrain = tr::TerrainRenderer::create(rnd, wt, wg, 2, mat, error);
            if (!terrain || !terrain->add(tile, error)) { JAGE_CHECK(false); return; }
            (void)digest(64);
            const auto mapped = trace();
            JAGE_CHECK(mapped.outcome == rn::ClipmapRayOutcome::Hit && mapped.radiance[1] > mapped.radiance[0]);
            terrain.reset();
            (void)digest(64);
            JAGE_CHECK(trace().outcome == rn::ClipmapRayOutcome::Sky);
            break;
        }
        initial = first;
        (void)digest(92);
        JAGE_CHECK(digest(64) == first);
        rnd.scene_clipmap()->reset();
        JAGE_CHECK(digest(64) == first);
        auto raised = tile.codes;
        std::fill(raised.begin(), raised.end(), std::uint16_t{11264});
        JAGE_CHECK(terrain->update(0, 0, {0, 0, 128, 128}, raised, 1, error));
        JAGE_CHECK(digest(64) != first);
        JAGE_CHECK(std::abs(trace().distance - 1) <= 0.25f);
        std::vector<std::uint8_t> cut(130 * 130, tr::kCutQuad);
        JAGE_CHECK(terrain->update_surface(0, 0, {0, 0, 127, 127}, cut, error));
        const auto empty = digest(64);
        JAGE_CHECK(empty != first && trace().outcome == rn::ClipmapRayOutcome::Sky);
        JAGE_CHECK(terrain->add(tile, error) && digest(64) == first);
        terrain->remove(0, 0);
        JAGE_CHECK(digest(64) == empty);
        JAGE_CHECK(trace().outcome == rn::ClipmapRayOutcome::Sky);
    }
}

// The clipmap's colour copy exists while a clipmap reads the terrain, and a map it cannot decode leaves the layers' means; an edit voxelises its rectangle.
JAGE_TEST(surface_hook, the_clipmaps_colour_copy_comes_and_goes_with_it_and_an_edit_reports_its_rectangle) {
    auto dev = jage::test::create_native_device("jage-terrain-colour");
    if (!dev || !rn::feature_refusal(dev->capabilities(), "gi.scene_clipmap").empty()) return;
    jage::jobs::ScopedStart jobs;
    std::string error;
    rn::Renderer rnd(*dev);
    JAGE_CHECK(rnd.init(error));
    jage::scene::WorldTerrain wt;
    wt.set = true; wt.samples = 129; wt.base = -10; wt.quantum = 1.0 / 1024.0; wt.layers = {"rock"};
    jage::scene::WorldGrid wg;
    wg.cell = 128; wg.count_x = 1; wg.count_z = 1;
    tr::WorldTiles tiles;
    tr::RenderTile tile;
    JAGE_CHECK(tiles.open_function(wt, wg, &flat_zero, nullptr, error) && tiles.bake(0, 0, tile, error));
    tr::TerrainMaterial mat;
    tr::TerrainLayer rock;
    rock.albedo = solid_rgba(16, 200, 30, 20, 255);
    mat.compression = tr::LayerCompression::None;
    mat.layers = {rock};
    mat.colour_map = solid_rgba(1024, 20, 200, 30, 255);
    auto terrain = tr::TerrainRenderer::create(rnd, wt, wg, 2, mat, error);
    if (!terrain || !terrain->add(tile, error)) { std::printf("    %s\n", error.c_str()); JAGE_CHECK(false); return; }
    tr::detail::Stage stage;
    tr::detail::stage_view(stage, tr::detail::kClearColor, 50.0f, 2000.0f, {0.25f, -0.35f, 0.90f});
    tr::detail::aim(stage, {64, 2, 65}, {64, 0, 64});
    auto s = tr::detail::check_settings(80, 48);
    std::vector<float> px;
    const auto draw = [&]() { stage.world.advance_tick(); return rnd.render_to_float(stage.world, s, px, error); };
    s.dynamic_gi = false;
    JAGE_CHECK(draw());
    const std::uint64_t off = terrain->clipmap_colour_bytes();
    s.dynamic_gi = true;
    s.scene_clipmap = rn::SceneClipmapTier::Low;
    std::uint32_t frames = 0;
    JAGE_CHECK(rn::settle_clipmap(rnd, stage.world, s, 1800, frames, error));
    const std::uint64_t on = terrain->clipmap_colour_bytes();
    // the bricks an edit has voxelised again
    const auto edit = [&](const tr::TileRect& rect, std::uint16_t code) {
        auto codes = tile.codes;
        std::fill(codes.begin(), codes.end(), code);
        JAGE_CHECK(terrain->update(0, 0, rect, codes, 1, error));
        std::uint32_t bricks = 0;
        for (std::uint32_t f = 0; f < 600; ++f) {
            JAGE_CHECK(draw());
            const rn::SceneClipmapStats& st = rnd.scene_clipmap()->stats();
            bricks += st.bricks_voxelised;
            if (f > 4 && st.settled) break;
        }
        return bricks;
    };
    const std::uint32_t small = edit({60, 60, 68, 68}, 10752), whole = edit({0, 0, 128, 128}, 10752);
    s.dynamic_gi = false;
    JAGE_CHECK(draw() && draw());
    const std::uint64_t again = terrain->clipmap_colour_bytes();
    std::printf("    colour bytes %llu without a clipmap, %llu with one, %llu after it; bricks of a 9 x 9 edit %u, of the whole tile %u\n", static_cast<unsigned long long>(off),
                static_cast<unsigned long long>(on), static_cast<unsigned long long>(again), small, whole);
    JAGE_CHECK(off <= 512u * 512u * 4u && on == off + 512u * 512u * 3u && again == off);
    JAGE_CHECK(small > 0 && small * 2 < whole);
}

JAGE_TEST(surface_hook, streamed_window_voxelises_only_resident_terrain) {
    auto dev = jage::test::create_native_device("jage-terrain-window");
    if (!dev || !rn::feature_refusal(dev->capabilities(), "gi.bounce").empty()) return;
    jage::jobs::ScopedStart jobs;
    std::string error;
    rn::Renderer rnd(*dev);
    JAGE_CHECK(rnd.init(error));
    jage::scene::WorldTerrain wt;
    wt.set = true; wt.samples = 513; wt.base = 0; wt.quantum = 1000.0 / 65535.0;
    jage::scene::WorldGrid wg;
    wg.cell = 512; wg.count_x = 32; wg.count_z = 32;
    tr::WorldTiles tiles;
    auto height = +[](std::int64_t x, std::int64_t z, const void*) {
        return 32.0f + static_cast<float>((x + z) % 256) / 64;
    };
    JAGE_CHECK(tiles.open_function(wt, wg, height, nullptr, error));
    auto terrain = tr::TerrainRenderer::create(rnd, wt, wg, 90, tr::TerrainMaterial{}, error);
    if (!terrain) { JAGE_CHECK(false); return; }
    const auto column = [&](std::uint32_t x) {
        for (std::uint32_t z = 12; z < 21; ++z) {
            tr::RenderTile tile;
            if (!tiles.bake(x, z, tile, error) || !terrain->add(std::move(tile), error)) return false;
        }
        return true;
    };
    for (unsigned x = 12; x < 21; ++x) JAGE_CHECK(column(x));
    tr::detail::Stage stage;
    tr::detail::stage_view(stage, tr::detail::kClearColor, 50.0f, 2000.0f, {0.25f, -0.35f, 0.90f});
    auto s = tr::detail::check_settings(160, 90);
    s.dynamic_gi = true; s.scene_clipmap = rn::SceneClipmapTier::Low; s.gi_bounce = rn::GiBounce::Pixel;
    std::uint64_t total = 0, cpu = 0, gpu = 0;
    unsigned resident_frames = 0;
    std::uint32_t peak = 0;
    std::vector<std::int64_t> times;
    for (unsigned frame = 0; frame < 128; ++frame) {
        if (frame == 64) {
            for (unsigned z = 12; z < 21; ++z) terrain->remove(12, z);
            JAGE_CHECK(column(21));
        }
        const float x = 8192.0f + 4.0f * static_cast<float>(frame);
        tr::detail::aim(stage, {x, 38, 8256}, {x + 8, 34, 8256});
        stage.world.advance_tick();
        std::vector<float> pixels;
        if (!rnd.render_to_float(stage.world, s, pixels, error) || !rnd.scene_clipmap()) { JAGE_CHECK(false); return; }
        const auto& st = rnd.scene_clipmap()->stats();
        if (st.sources > 0) ++resident_frames;
        total += st.bricks_voxelised;
        peak = std::max(peak, st.bricks_voxelised);
        cpu = std::max(cpu, st.cpu_bytes);
        gpu = std::max(gpu, st.gpu_bytes);
        times.push_back(st.cpu_ns);
    }
    std::sort(times.begin(), times.end());
    std::printf("    window 81 tiles, 128 frames, bricks %.3f peak %u, CPU median %.4f ms p95 %.4f ms, bytes CPU %llu GPU %llu\n",
                static_cast<double>(total) / 128, peak, static_cast<double>(times[64]) * 1e-6, static_cast<double>(times[121]) * 1e-6,
                static_cast<unsigned long long>(cpu), static_cast<unsigned long long>(gpu));
    JAGE_CHECK(resident_frames == 128 && total > 0 && cpu > 0 && gpu == rn::scene_clipmap_gpu_bytes(s.scene_clipmap, true));
}

JAGE_TEST(height_blend, disabling_mask_maps_omits_the_array_from_the_capture_and_timing) {
    auto dev = jage::test::create_native_device("terrain-masks-cli");
    if (!dev) return;
    jage::platform::ProcessResult res;
    const std::string_view args[] = {"terrain", "render", "--synthetic", "2", "--paint", "2", "--layers", "synthetic", "--masks", "synthetic",
                                     "--height-blend", "0.2", "--no-mask-maps", "--timing", "--size", "64x64", "--frames", "2", "--json"};
    JAGE_CHECK(jage::test::run_process(jage::platform::executable_path(), args, res, 0));
    jage::core::json::Value j;
    jage::core::json::ParseError pe;
    JAGE_CHECK(jage::core::json::parse(res.stdout_text, j, pe));
    const auto* timing = j.find("timing");
    JAGE_CHECK(timing && timing->find("layers") && timing->find("layers")->as_int() == 2);
    JAGE_CHECK(timing && timing->find("mask_bytes") && timing->find("mask_bytes")->as_int() == 0);
}

JAGE_TEST(height_blend, the_loaded_palette_reports_mask_means_constants_and_the_material_depth) {
    auto dev = jage::test::create_native_device("terrain-layer-mask");
    if (!dev) return;
    rn::Renderer rnd(*dev);
    std::string error;
    JAGE_CHECK(rnd.init(error) && !rnd.terrain_layer_mask(0).valid);
    jage::scene::WorldTerrain t;
    t.set = true; t.samples = 129; t.quantum = 1.0 / 1024.0; t.layers = {"stones", "unused", "sand"};
    jage::scene::WorldGrid g;
    g.cell = 128; g.count_x = 1; g.count_z = 1;
    tr::TerrainMaterial m;
    const auto base_layers = stones_and_sand(true);
    m.layers.resize(3);
    m.layers[0] = base_layers[0];
    m.layers[2] = base_layers[1];
    m.layers[2].mask = {};
    m.layers[2].smoothness = 0.25f;
    m.height_blend = 0.2f;
    auto terrain = tr::TerrainRenderer::create(rnd, t, g, 1, m, error);
    JAGE_CHECK(terrain && !rnd.terrain_layer_mask(1).valid && !rnd.terrain_layer_mask(3).valid);
    const auto stone = rnd.terrain_layer_mask(0), sand = rnd.terrain_layer_mask(2);
    const bool masks = dev->capabilities().binding != r::BindingModel::TextureSlots && !rnd.low_profile();
    JAGE_CHECK(stone.valid && stone.has_mask == masks && stone.height_blend == (masks ? 0.2f : 0.0f));
    if (masks) JAGE_CHECK(stone.mean == m.layers[0].mask_mean);
    JAGE_CHECK(sand.valid && !sand.has_mask && sand.height_blend == stone.height_blend);
    JAGE_CHECK((sand.mean == std::array<float, 4>{0, 1, 0.5f, 0.25f}));
    terrain.reset();
    JAGE_CHECK(!rnd.terrain_layer_mask(0).valid);
}

JAGE_TEST(prebaked, a_profile_without_masks_decodes_only_the_albedo_in_both_load_paths) {
    namespace p = jage::platform;
    const jage::test::TempDir tmp("terrain-mask-load", false);
    const auto path = p::join(tmp.path(), "layers.json");
    jage::assets::Image texel;
    texel.width = texel.height = 1;
    texel.pixels = {0, 192, 230, 64};
    JAGE_CHECK(p::create_directories(tmp.path()) && p::write_file(p::join(tmp.path(), "a.png"), jage::assets::encode_png(texel)));
    JAGE_CHECK(p::write_text(path, R"({"layers":[{"index":0,"albedo":"a.png","mask":"a.png"}]})"));
    for (bool lazy : {false, true}) {
        tr::TerrainMaterial mat;
        mat.mask_maps = false;
        std::string error;
        const auto start = tr::layer_images_decoded();
        JAGE_CHECK(tr::load_layer_table(path, mat, error, lazy));
        JAGE_CHECK(tr::layer_images_decoded() - start == 1);
        JAGE_CHECK(mat.layers.size() == 1 && !mat.layers[0].mask_file.empty() && mat.layers[0].mask.pixels.empty() && !mat.layers[0].has_mask_mean);
    }
}
