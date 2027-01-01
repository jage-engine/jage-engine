#include "jage/renderer/scene_clipmap_scene.hpp"
// The scene clipmap and the shadowed sky light (manual 15, "Scene clipmap").
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cinttypes>
#include <cmath>
#include <cstdio>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/json.hpp"
#include "jage/core/profiler.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/renderer/camera.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/environment.hpp"
#include "jage/renderer/extract.hpp"
#include "jage/renderer/gi_scene.hpp"
#include "jage/renderer/gpu.hpp"
#include "jage/renderer/graph_materials.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/renderer/scene_clipmap.hpp"
#include "jage/renderer/scene_clipmap_walk.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/components.hpp"
#include "jage/shadergraph/material.hpp"
#include "jage/shadergraph/tools.hpp"
#include "jage/test/reference.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "refusal.hpp"

namespace rn = jage::renderer;

namespace {
struct Jobs { Jobs() { if (!jage::jobs::started()) jage::jobs::start(); } ~Jobs() { if (jage::jobs::started()) jage::jobs::stop(); } };

// A unit cube's positions and indices as the voxeliser reads a mesh.
std::shared_ptr<const rn::MeshGeometry> cube_geometry() {
    const jage::assets::MeshPrimitive p = rn::make_cube(1);
    auto g = std::make_shared<rn::MeshGeometry>();
    for (const auto& v : p.positions) { g->positions.push_back(v.x); g->positions.push_back(v.y); g->positions.push_back(v.z); }
    g->indices = p.indices;
    return g;
}
rn::ClipmapSource box_source(const std::shared_ptr<const rn::MeshGeometry>& g, float x, float y, float z, float sx, float sy, float sz, float yaw_degrees) {
    rn::ClipmapSource s;
    s.world = rn::Mat4::trs({x, y, z}, rn::quat_from_euler_degrees(0, yaw_degrees, 0), {sx, sy, sz});
    s.geometry = g;
    s.albedo = {200, 120, 60};
    const double r = std::sqrt(static_cast<double>(sx * sx + sy * sy + sz * sz)) * 0.5;
    const double c[3] = {static_cast<double>(x), static_cast<double>(y), static_cast<double>(z)};
    for (int k = 0; k < 3; ++k) { s.lo[k] = c[k] - r; s.hi[k] = c[k] + r; }
    return s;
}

// A renderer with one acceptance scene; `tier` is the clipmap's.
// A level that has just come in takes its share over the fade's frames; a settled clipmap may still be in them.
bool draw_until_faded_in(rn::Renderer& renderer, jage::ecs::World& world, const rn::RenderSettings& settings, std::string& error) {
    std::vector<float> unused;
    for (std::uint32_t frame = 0; frame <= rn::kClipmapFadeFrames; ++frame) {
        world.advance_tick();
        if (!renderer.render_to_float(world, settings, unused, error)) return false;
    }
    return true;
}
struct Harness {
    std::unique_ptr<jage::rhi::Device> dev;
    std::unique_ptr<rn::Renderer> renderer;
    jage::ecs::World world;
    rn::ClipmapScene scene;
    rn::RenderSettings settings;
    std::string error;
    bool ok = false;
    Harness(rn::ClipmapSceneKind kind, rn::SceneClipmapTier tier, std::uint32_t w = 160, std::uint32_t h = 90) {
        dev = jage::test::try_create_native_device("clipmap-tests", true);
        if (!dev) return;
        // D3D12 and Vulkan (lavapipe in CI) run the low tier, which keeps the same 12.5 cm voxel and keeps lavapipe's run short
        if (tier != rn::SceneClipmapTier::Off && dev->capabilities().backend != jage::rhi::Backend::Metal) tier = rn::SceneClipmapTier::Low;
        renderer = std::make_unique<rn::Renderer>(*dev);
        if (!renderer->init(error) || !rn::build_clipmap_scene(*renderer, world, kind, scene, error)) { std::printf("    %s\n", error.c_str()); return; }
        settings = rn::test_scene_settings();
        settings.width = w; settings.height = h; settings.msaa = 1;
        settings.scene_clipmap = tier;
        ok = true;
    }
    bool settle(std::uint32_t limit = 900) { std::uint32_t frames = 0; return rn::settle_clipmap(*renderer, world, settings, limit, frames, error); }
    std::uint64_t digest() { std::uint64_t d = 0; return settle() && renderer->scene_clipmap()->digest(d, error) ? d : 0; }
    // the leak measure's largest visibility over every interior and level
    float worst_leak(std::uint32_t& cells) {
        std::vector<std::array<rn::ClipmapLeak, rn::kClipmapMaxLevels>> leaks;
        if (!rn::clipmap_interior_leaks(*renderer, world, scene, settings, leaks, error)) return 2.0f;
        float worst = 0;
        cells = 0;
        for (const auto& room : leaks) for (const rn::ClipmapLeak& l : room) { worst = std::max(worst, l.max_visibility); cells += l.cells; }
        return worst;
    }
    // a probe's diffuse sky visibility: its cell's filtered sky L1 on the normal, the texture and formula of the lookup, in the finest level that holds it
    float probe(std::size_t i, bool settle_first = true, std::uint64_t* sky_rays = nullptr) {
        if (settle_first && !settle()) return -1;
        rn::SceneClipmap* c = renderer->scene_clipmap();
        if (c == nullptr) return -1;
        const std::array<float, 6>& p = scene.probes[i];
        for (std::uint32_t level = 0; level < c->stats().levels; ++level) {
            rn::SceneClipmap::Readback rb;
            if (!c->read_level(level, rb, error)) return -1;
            const double cs = rn::scene_clipmap_voxel_size(level) * rn::kClipmapCell;
            const std::int32_t cc = static_cast<std::int32_t>(rb.cells);
            const std::int32_t o[3] = {rb.origin.x / 2, rb.origin.y / 2, rb.origin.z / 2};
            // the cell a quarter cell along the normal from the point, as the lookup reads it
            std::int32_t a[3];
            bool inside = true;
            for (int k = 0; k < 3; ++k) {
                const std::size_t u = static_cast<std::size_t>(k);
                a[k] = static_cast<std::int32_t>(std::floor((static_cast<double>(p[u]) + static_cast<double>(p[u + 3]) * cs * 0.75) / cs));
                inside = inside && a[k] > o[k] && a[k] < o[k] + cc - 1;
            }
            if (!inside) continue;
            const auto wrap = [cc](std::int32_t v) { return static_cast<std::size_t>((v % cc + cc) % cc); };
            const std::size_t at = (wrap(a[2]) * static_cast<std::size_t>(cc) + wrap(a[1])) * static_cast<std::size_t>(cc) + wrap(a[0]);
            if (sky_rays) {
                const std::size_t words = rb.rays / 32;
                *sky_rays = rb.masks[at * words];
                if (words == 2) *sky_rays |= static_cast<std::uint64_t>(rb.masks[at * words + 1]) << 32;
            }
            double l1[4];
            for (std::size_t k = 0; k < 4; ++k) l1[k] = rn::clipmap_half_to_double(rb.sky[at * 4 + k]);
            if (l1[0] < 0) { error = "the probe's cell holds no trace"; return -1; }
            const double v = 0.2820948 * l1[0] + 0.3257350 * (l1[1] * static_cast<double>(p[3]) + l1[2] * static_cast<double>(p[4]) + l1[3] * static_cast<double>(p[5]));
            return static_cast<float>(std::clamp(v, 0.0, 1.0));
        }
        error = "no level holds the probe";
        return -1;
    }
    void place_mover(float x, float y, float z) {
        world.get<jage::scene::Transform>(scene.mover)->position = {x, y, z};
        world.advance_tick();
    }
};
}  // namespace

JAGE_TEST(clipmap, the_triangle_test_takes_a_touching_face_and_leaves_a_gap) {
    // a voxel is [0, 16]^3 in the voxeliser's units; a triangle in the plane z = 16 touches voxels 0 and 1 along z
    const std::int64_t on_face[3][3] = {{-4, -4, 16}, {40, -4, 16}, {-4, 40, 16}};
    const std::int64_t voxel0[3] = {0, 0, 0}, voxel1[3] = {0, 0, 1}, voxel2[3] = {0, 0, 2};
    JAGE_CHECK(rn::clipmap_triangle_meets_voxel(on_face, voxel0) && rn::clipmap_triangle_meets_voxel(on_face, voxel1) && !rn::clipmap_triangle_meets_voxel(on_face, voxel2));
    const std::int64_t above[3][3] = {{-4, -4, 17}, {40, -4, 17}, {-4, 40, 17}};
    JAGE_CHECK(!rn::clipmap_triangle_meets_voxel(above, voxel0) && rn::clipmap_triangle_meets_voxel(above, voxel1));
    // an edge-on triangle that passes a voxel's corner diagonally still meets it
    const std::int64_t corner[3][3] = {{-8, 24, 8}, {24, -8, 8}, {24, -8, 9}};
    JAGE_CHECK(rn::clipmap_triangle_meets_voxel(corner, voxel0));
}

// Boxes whose faces lie on voxel borders fill their own voxels and no neighbour's; a face alone in a border fills the one behind it.
JAGE_TEST(clipmap, a_box_on_voxel_borders_fills_its_own_voxels_alone) {
    const auto filled = [](const rn::ClipmapSource& s) {
        const std::vector<const rn::ClipmapSource*> one = {&s};
        rn::ClipmapBrick b;
        rn::clipmap_voxelise_brick(0, {0, 0, 0}, one, b);
        std::array<std::uint32_t, 7> out{0, 16, 16, 16, 0, 0, 0};  // count, then the lowest and highest voxel per axis
        for (std::uint32_t z = 0; z < 16; ++z) for (std::uint32_t y = 0; y < 16; ++y) for (std::uint32_t x = 0; x < 16; ++x) {
            if (!b.solid(x, y, z)) continue;
            const std::uint32_t at[3] = {x, y, z};
            ++out[0];
            for (std::size_t k = 0; k < 3; ++k) { out[1 + k] = std::min(out[1 + k], at[k]); out[4 + k] = std::max(out[4 + k], at[k]); }
        }
        return out;
    };
    // a wall one voxel thick, voxel 8 along x, 4 to 11 along y and z; mirrored it fills the same
    const auto g = cube_geometry();
    rn::ClipmapSource wall = box_source(g, 1.0625f, 1, 1, 0.125f, 1, 1, 0);
    const std::array<std::uint32_t, 7> want{64, 8, 4, 4, 8, 11, 11};
    JAGE_CHECK(filled(wall) == want);
    wall.world = rn::Mat4::trs({1.0625f, 1, 1}, rn::quat_from_euler_degrees(0, 0, 0), {-0.125f, 1, 1});
    JAGE_CHECK(filled(wall) == want);
    // one single-sided square in the border x = 1, its normal to +x, then to -x
    for (const bool back : {false, true}) {
        auto quad = std::make_shared<rn::MeshGeometry>();
        quad->positions = {1, 0.5f, 0.5f, 1, 1.5f, 0.5f, 1, 1.5f, 1.5f, 1, 0.5f, 1.5f};
        quad->indices = back ? std::vector<std::uint32_t>{0, 2, 1, 0, 3, 2} : std::vector<std::uint32_t>{0, 1, 2, 0, 2, 3};
        rn::ClipmapSource sheet = box_source(quad, 0, 0, 0, 1, 1, 1, 0);
        sheet.hi[0] = sheet.hi[1] = sheet.hi[2] = 2;
        const std::uint32_t at = back ? 8 : 7;
        JAGE_CHECK((filled(sheet) == std::array<std::uint32_t, 7>{64, at, 4, 4, at, 11, 11}));
    }
}

JAGE_TEST(clipmap, voxelising_gives_the_same_brick_for_any_source_order) {
    const auto g = cube_geometry();
    std::vector<rn::ClipmapSource> sources = {box_source(g, 0.5f, 0.7f, 0.9f, 1.3f, 0.4f, 0.9f, 17), box_source(g, 1.2f, 0.3f, 1.4f, 0.02f, 1.8f, 1.8f, 0),
                                              box_source(g, 0.9f, 1.1f, 0.4f, 0.6f, 0.6f, 0.6f, 45)};
    sources[1].albedo = {30, 200, 90};
    sources[2].emission = {4, 1, 0.5f};
    std::vector<const rn::ClipmapSource*> order = {&sources[0], &sources[1], &sources[2]};
    rn::ClipmapBrick a, b;
    rn::clipmap_voxelise_brick(0, {0, 0, 0}, order, a);
    std::reverse(order.begin(), order.end());
    rn::clipmap_voxelise_brick(0, {0, 0, 0}, order, b);
    JAGE_CHECK(!a.empty && a.rows == b.rows && a.cells == b.cells);
    // the 2 cm slab (x 1.19 to 1.21, y up to 1.2, z from 0.5) is solid in voxel column 9 for every row whose centre it spans, and absent above it
    std::uint32_t solid = 0;
    for (std::uint32_t z = 4; z < 16; ++z) for (std::uint32_t y = 0; y < 10; ++y) solid += a.solid(9, y, z) ? 1u : 0u;
    JAGE_CHECK(solid == 120 && !a.solid(9, 12, 8) && !a.solid(9, 5, 2));
}

// The cells of a surface that refuses the lying snow say so in the albedo's last bit; a cell of both follows the larger part
JAGE_TEST(clipmap, a_cell_says_whether_its_surface_takes_the_lying_snow) {
    const auto g = cube_geometry();
    std::vector<rn::ClipmapSource> sources = {box_source(g, 0.5f, 1.0f, 1.0f, 0.4f, 0.4f, 0.4f, 0), box_source(g, 1.5f, 1.0f, 1.0f, 0.4f, 0.4f, 0.4f, 0)};
    sources[1].bare = true;
    const std::vector<const rn::ClipmapSource*> order = {&sources[0], &sources[1]};
    rn::ClipmapBrick b;
    rn::clipmap_voxelise_brick(0, {0, 0, 0}, order, b);
    std::uint32_t taking = 0, bare = 0, wrong = 0;
    for (std::uint32_t i = 0; i < b.cells.size(); ++i) {
        const rn::ClipmapCellAttr& c = b.cells[i];
        if ((c.flags & 1u) == 0) continue;
        const bool takes = (c.albedo >> 24 & 1u) != 0, left = i % rn::kClipmapCellsPerBrick < rn::kClipmapCellsPerBrick / 2;
        (takes ? taking : bare) += 1;
        wrong += takes != left ? 1u : 0u;
    }
    std::printf("    %u cells take the snow, %u refuse it, %u wrong\n", taking, bare, wrong);
    JAGE_CHECK(!b.empty && taking > 0 && bare > 0 && wrong == 0);
}

// A wall of 12 cm with an emissive panel of 5 cm flush on its -x face: x 0.99 to 1.04 the panel (voxels 7 and 8), 1.04 to 1.16 the wall (voxels 8 and 9).
JAGE_TEST(clipmap, a_buried_face_adds_no_emission_and_a_panel_on_a_wall_emits_to_its_own_side) {
    const auto g = cube_geometry();
    std::vector<rn::ClipmapSource> sources = {box_source(g, 1.10f, 1.0f, 1.0f, 0.12f, 1.9f, 1.9f, 0), box_source(g, 1.015f, 1.0f, 1.0f, 0.05f, 1.0f, 1.0f, 0)};
    sources[1].emission = {4, 2, 1};
    std::vector<const rn::ClipmapSource*> order = {&sources[0], &sources[1]};
    rn::ClipmapBrick a, b;
    rn::clipmap_voxelise_brick(0, {0, 0, 0}, order, a);
    std::reverse(order.begin(), order.end());
    rn::clipmap_voxelise_brick(0, {0, 0, 0}, order, b);
    JAGE_CHECK(!a.empty && a.rows == b.rows && a.cells == b.cells);
    const auto cell = [](std::uint32_t x, std::uint32_t y, std::uint32_t z) { return static_cast<std::size_t>(x + y * rn::kClipmapCellsPerBrick + z * rn::kClipmapCellsPerBrick * rn::kClipmapCellsPerBrick); };
    // before the panel (voxels 6 and 7): its front face alone, all of its emission, towards -x
    const rn::ClipmapCellAttr& front = a.cells[cell(3, 4, 4)];
    std::array<float, 3> side{};
    const bool has_side = rn::clipmap_emission_side(front.flags, side);
    std::printf("    front cell: emission %08x flags %08x side %.3f %.3f %.3f\n", front.emission, front.flags, static_cast<double>(side[0]), static_cast<double>(side[1]), static_cast<double>(side[2]));
    JAGE_CHECK(front.emission == rn::clipmap_pack_rgb9e5(4, 2, 1) && has_side && side[0] < -0.99f);
    // the wall's cell (voxels 8 and 9): the panel's back and the wall's front are buried, the wall's back emits nothing
    const rn::ClipmapCellAttr& wall = a.cells[cell(4, 4, 4)];
    std::printf("    wall cell: emission %08x flags %08x\n", wall.emission, wall.flags);
    JAGE_CHECK(wall.emission == 0 && (wall.flags & 0x03FFFFFFu) == 1);
    // a free-standing panel of 4 cm inside voxel 8 emits both ways: all of its emission and no side
    std::vector<rn::ClipmapSource> lone = {box_source(g, 1.06f, 1.0f, 1.0f, 0.04f, 1.0f, 1.0f, 0)};
    lone[0].emission = {4, 2, 1};
    const std::vector<const rn::ClipmapSource*> one = {&lone[0]};
    rn::ClipmapBrick c;
    rn::clipmap_voxelise_brick(0, {0, 0, 0}, one, c);
    JAGE_CHECK(!c.empty && c.cells[cell(4, 4, 4)].emission == rn::clipmap_pack_rgb9e5(4, 2, 1) && (c.cells[cell(4, 4, 4)].flags & 0x03FFFFFFu) == 1);
    // the faces' axes: the panel's front alone looks to -x, the free panel both ways, and a double-sided front as well
    JAGE_CHECK(front.flags >> 26 == 2u && (c.cells[cell(4, 4, 4)].flags >> 26 & 3u) == 3u);
    std::vector<rn::ClipmapSource> both = sources;
    both[1].double_sided = true;
    const std::vector<const rn::ClipmapSource*> two_sided = {&both[0], &both[1]};
    rn::ClipmapBrick e;
    rn::clipmap_voxelise_brick(0, {0, 0, 0}, two_sided, e);
    JAGE_CHECK(e.cells[cell(3, 4, 4)].flags >> 26 == 3u);
    // a mirrored instance keeps its normals outward: the same cells as the panel unmirrored
    std::vector<rn::ClipmapSource> mirrored = sources;
    mirrored[1].world = rn::Mat4::trs({1.015f, 1.0f, 1.0f}, rn::quat_from_euler_degrees(0, 0, 0), {-0.05f, 1.0f, 1.0f});
    const std::vector<const rn::ClipmapSource*> turned = {&mirrored[0], &mirrored[1]};
    rn::ClipmapBrick d;
    rn::clipmap_voxelise_brick(0, {0, 0, 0}, turned, d);
    JAGE_CHECK(d.rows == a.rows && d.cells[cell(3, 4, 4)].emission == front.emission && d.cells[cell(3, 4, 4)].flags == front.flags && d.cells[cell(4, 4, 4)].emission == 0);
}

// The wall stands on a floor of the brick below: its buried underside adds no emission downwards, so both its faces glow and the cell keeps no side.
JAGE_TEST(clipmap, a_glowing_wall_on_a_floor_at_a_brick_border_emits_from_its_faces_alone) {
    const auto g = cube_geometry();
    std::vector<rn::ClipmapSource> sources = {box_source(g, 1, -0.125f, 1, 2, 0.25f, 2, 0), box_source(g, 1.125f, 0.5f, 1, 0.25f, 1, 1, 0)};
    sources[1].emission = {4, 2, 1};
    const std::vector<const rn::ClipmapSource*> both = {&sources[0], &sources[1]};
    rn::ClipmapBrick b;
    rn::clipmap_voxelise_brick(0, {0, 0, 0}, both, b);
    const rn::ClipmapCellAttr& foot = b.cells[static_cast<std::size_t>(4 + 4 * rn::kClipmapCellsPerBrick * rn::kClipmapCellsPerBrick)];
    std::printf("    foot cell: emission %08x flags %08x\n", foot.emission, foot.flags);
    JAGE_CHECK(foot.emission == rn::clipmap_pack_rgb9e5(4, 2, 1) && (foot.flags & 3u) == 1);
}

// A glowing wall two voxels thick holds both its faces in one cell; their seams run differently and must not turn the cell to one side.
JAGE_TEST(clipmap, a_glowing_wall_in_one_layer_of_cells_glows_both_ways_along_its_seams) {
    const auto g = cube_geometry();
    std::vector<rn::ClipmapSource> sources = {box_source(g, 1, 1, 0.375f, 1.75f, 1.5f, 0.25f, 0)};
    sources[0].emission = {4, 2, 1};
    const std::vector<const rn::ClipmapSource*> wall = {&sources[0]};
    rn::ClipmapBrick b;
    rn::clipmap_voxelise_brick(0, {0, 0, 0}, wall, b);
    std::uint32_t sided = 0, inner = 0;
    for (std::size_t y = 2; y < 6; ++y) for (std::size_t x = 1; x < 7; ++x) {
        const rn::ClipmapCellAttr& a = b.cells[x + (y + rn::kClipmapCellsPerBrick) * rn::kClipmapCellsPerBrick];
        ++inner;
        if ((a.flags & 0x03FFFFFFu) != 1u || (a.flags >> 30) != 3u || a.emission != rn::clipmap_pack_rgb9e5(4, 2, 1)) ++sided;
    }
    std::printf("    %u of %u inner cells turn to one side\n", sided, inner);
    JAGE_CHECK(sided == 0);
}

JAGE_TEST(clipmap, the_light_list_is_cut_by_weight_then_entity_and_a_cells_direct_code_keeps_sun_and_direction) {
    std::vector<rn::ClipmapLight> lights(5);
    const float weights[5] = {10, 40, 40, 5, 90};
    for (std::size_t i = 0; i < 5; ++i) { lights[i].entity = 100 - i; lights[i].weight = weights[i]; }
    rn::clipmap_sort_lights(lights, 4);
    JAGE_CHECK(lights.size() == 4 && lights[0].entity == 96 && lights[1].entity == 98 && lights[2].entity == 99 && lights[3].entity == 100);
    const rn::SceneClipmapTierParams low = rn::scene_clipmap_tier_params(rn::SceneClipmapTier::Low), medium = rn::scene_clipmap_tier_params(rn::SceneClipmapTier::Medium),
                                     high = rn::scene_clipmap_tier_params(rn::SceneClipmapTier::High);
    JAGE_CHECK(low.light_bricks == 6 && low.light_list == 16 && low.cell_lights == 2 && medium.light_bricks == 16 && medium.light_list == 32 && medium.cell_lights == 4);
    JAGE_CHECK(high.light_bricks == 32 && high.light_list == rn::kClipmapMaxLights && high.cell_lights == 8 && high.cell_lights < rn::kClipmapDirectLanes);
    // the code fits a half float's exact integers and gives the direction back within its 5 + 5 bits
    const std::array<float, 3> dirs[] = {{0, 1, 0}, {0, -1, 0}, {0.6f, 0.0f, -0.8f}, {-0.577f, 0.577f, 0.577f}, {0.2f, -0.3f, -0.933f}};
    for (const std::array<float, 3>& dir : dirs) for (const bool sun : {false, true}) {
        const std::uint32_t code = rn::clipmap_pack_direct_code(sun, dir);
        std::array<float, 3> back{};
        const bool sun_back = rn::clipmap_unpack_direct_code(code, back);
        const float along = dir[0] * back[0] + dir[1] * back[1] + dir[2] * back[2];
        JAGE_CHECK(code < 2048 && sun_back == sun && along > 0.99f);
    }
}

// Three steps of a brick, each before the slab of the step before is lit: the light box takes every lit slab back and ends one slab short.
JAGE_TEST(clipmap, a_light_box_takes_each_lit_slab_back_while_a_later_slab_is_unlit) {
    const std::int32_t cb = static_cast<std::int32_t>(rn::kClipmapCellsPerBrick), side = 8;
    std::vector<rn::ClipmapInt3> lit;
    const auto is_lit = [&](const rn::ClipmapInt3& b) { return std::find(lit.begin(), lit.end(), b) != lit.end(); };
    const auto light_layer = [&](std::int32_t z, std::int32_t rows) { for (std::int32_t y = 0; y < rows; ++y) for (std::int32_t x = 0; x < side; ++x) lit.push_back({x, y, z}); };
    const auto window = [&](std::int32_t step) { return std::array<std::int32_t, 6>{0, 0, step * cb, side * cb, side * cb, (step + side) * cb}; };
    const auto short_of = [&](const std::array<std::int32_t, 6>& box) { return side - (box[5] - box[2]) / cb; };
    for (std::int32_t z = 0; z < side; ++z) light_layer(z, side);
    std::array<std::int32_t, 6> box = window(0);
    // step 1: its slab enters unlit
    box = rn::clipmap_light_box(box, window(1), is_lit);
    JAGE_CHECK(short_of(box) == 1 && box[2] == cb && box[5] == side * cb);
    // step 2 with half of the first slab lit, then the rest of it
    light_layer(side, side / 2);
    box = rn::clipmap_light_box(box, window(2), is_lit);
    JAGE_CHECK(short_of(box) == 2);
    light_layer(side, side);
    box = rn::clipmap_light_box(box, window(2), is_lit);
    JAGE_CHECK(short_of(box) == 1 && box[5] == (side + 1) * cb);
    // step 3 before the second slab is lit, then that slab
    box = rn::clipmap_light_box(box, window(3), is_lit);
    JAGE_CHECK(short_of(box) == 2);
    light_layer(side + 1, side);
    box = rn::clipmap_light_box(box, window(3), is_lit);
    std::printf("    after three steps with two of the three slabs lit the box is %d slab short: z %d to %d of %d to %d\n", short_of(box), box[2], box[5], window(3)[2], window(3)[5]);
    JAGE_CHECK(short_of(box) == 1 && box[0] == 0 && box[3] == side * cb && box[2] == 3 * cb && box[5] == (side + 2) * cb);
    // a slab lit along another axis joins as well, a box wholly outside the window stays empty
    const std::array<std::int32_t, 6> inner{cb, 0, 3 * cb, side * cb, side * cb, (side + 2) * cb};
    JAGE_CHECK(rn::clipmap_light_box(inner, window(3), is_lit) == box);
    const std::array<std::int32_t, 6> gone = rn::clipmap_light_box(window(0), window(side), is_lit);
    JAGE_CHECK(gone[3] <= gone[0]);
}

JAGE_TEST(clipmap, the_ray_set_is_fixed_and_an_open_sky_projects_to_one) {
    for (const std::uint32_t count : {32u, 64u}) {
        const rn::ClipmapRays rays = rn::clipmap_rays(count);
        JAGE_CHECK(rays.count == count);
        double c0 = 0, up_c0 = 0, up_c1 = 0;
        for (std::uint32_t r = 0; r < count; ++r) {
            const auto& d = rays.dirs[r];
            JAGE_CHECK(std::max({std::abs(d[0]), std::abs(d[1]), std::abs(d[2])}) == 1024);
            c0 += static_cast<double>(rays.weights[r][0]);
            if (d[1] > 0) { up_c0 += static_cast<double>(rays.weights[r][0]); up_c1 += static_cast<double>(rays.weights[r][2]); }
        }
        // the visibility of a whole sky is 1; of the upper half seen along up, 1 within the ray set's error
        JAGE_CHECK(std::fabs(0.2820948 * c0 - 1.0) < 1e-4);
        const double up = 0.2820948 * up_c0 + 0.3257350 * up_c1;
        std::printf("    %u rays: open sky %.5f, upper half along up %.4f\n", count, 0.2820948 * c0, up);
        JAGE_CHECK(std::fabs(up - 1.0) < 0.08);
        // half the table leaves room for a second set, the first turned about the vertical: the same heights, other places
        for (std::uint32_t r = 0; r < count && count == 32; ++r) {
            const auto &a = rays.dirs[r], &b = rays.dirs[count + r];
            const auto up_of = [](const auto& d) { return d[1] / std::sqrt(static_cast<double>(d[0]) * d[0] + static_cast<double>(d[1]) * d[1] + static_cast<double>(d[2]) * d[2]); };
            JAGE_CHECK(a != b && std::fabs(up_of(a) - up_of(b)) < 2e-3);
        }
    }
}

// A sky of radiance a + b y + c (3 z^2 - 1) + 0.5 (x^2 - y^2): its irradiance over pi holds the bands at 1, 2/3 and 1/4, and the radiance block gives them back.
JAGE_TEST(clipmap, the_skys_radiance_scales_the_probes_bands_by_1_3_2_and_4) {
    const float a = 0.75f, b = 0.5f, c = 0.25f;
    std::array<float, 28> probe{};
    for (std::size_t k = 0; k < 3; ++k) {
        probe[k * 4 + 1] = b * 2.0f / 3.0f;
        probe[k * 4 + 3] = a - c / 4.0f;
        probe[(k + 3) * 4 + 2] = 3.0f * c / 4.0f;
        probe[24 + k] = 0.125f;
    }
    probe[27] = 1.0f;
    const std::array<float, 28> radiance = rn::clipmap_sky_radiance_sh(std::span<const float, 28>(probe));
    for (std::size_t k = 0; k < 3; ++k) {
        JAGE_CHECK(radiance[k * 4 + 1] == b && radiance[k * 4 + 3] == a - c && radiance[(k + 3) * 4 + 2] == 3.0f * c && radiance[24 + k] == 0.5f);
        JAGE_CHECK(radiance[k * 4] == 0 && radiance[k * 4 + 2] == 0 && radiance[(k + 3) * 4] == 0);
    }
    JAGE_CHECK(radiance[27] == 1.0f);
    // along +z the radiance is a + 2 c, along +y a + b - c - 0.5
    JAGE_CHECK(std::fabs(radiance[3] + radiance[14] - (a + 2.0f * c)) < 1e-6f && std::fabs(radiance[1] + radiance[3] - radiance[24] - (a + b - c - 0.5f)) < 1e-6f);
}

JAGE_TEST(clipmap, tiers_parse_and_the_profiles_pick_theirs) {
    rn::SceneClipmapTier t = rn::SceneClipmapTier::Off;
    JAGE_CHECK(rn::parse_scene_clipmap_tier("medium", t) && t == rn::SceneClipmapTier::Medium && !rn::parse_scene_clipmap_tier("ultra", t));
    JAGE_CHECK(rn::scene_clipmap_gpu_bytes(rn::SceneClipmapTier::Off) == 0);
    // the light textures: 36 bytes a cell, 4.5, 15.19 and 36 MiB, which gi.bounce off does not make
    const std::uint64_t cells[3] = {32, 48, 64};
    const rn::SceneClipmapTier all[3] = {rn::SceneClipmapTier::Low, rn::SceneClipmapTier::Medium, rn::SceneClipmapTier::High};
    for (std::size_t k = 0; k < 3; ++k) JAGE_CHECK(rn::scene_clipmap_gpu_bytes(all[k]) - rn::scene_clipmap_gpu_bytes(all[k], false) == cells[k] * cells[k] * cells[k] * 4 * 36);
    JAGE_CHECK(rn::scene_clipmap_gpu_bytes(rn::SceneClipmapTier::High) == 90ull << 20 && rn::scene_clipmap_gpu_bytes(rn::SceneClipmapTier::High, false) == 54ull << 20);
    rn::GiBounce bounce = rn::GiBounce::Pixel;
    JAGE_CHECK(rn::parse_gi_bounce("off", bounce) && bounce == rn::GiBounce::Off && rn::parse_gi_bounce("pixel", bounce) && bounce == rn::GiBounce::Pixel && rn::parse_gi_bounce("vertex", bounce) && rn::gi_bounce_name(bounce) == "vertex");
    JAGE_CHECK(rn::gi_bounce_name(rn::GiBounce::Pixel) == "pixel" && rn::RenderSettings{}.gi_bounce == rn::GiBounce::Off);
    JAGE_CHECK(rn::scene_clipmap_gpu_bytes(rn::SceneClipmapTier::Low) < rn::scene_clipmap_gpu_bytes(rn::SceneClipmapTier::Medium) &&
               rn::scene_clipmap_gpu_bytes(rn::SceneClipmapTier::Medium) < rn::scene_clipmap_gpu_bytes(rn::SceneClipmapTier::High));
    // every tier keeps level 0's 12.5 cm voxel: lower tiers lose reach, rays and update rate, never the thinnest wall
    for (const rn::SceneClipmapTier tier : {rn::SceneClipmapTier::Low, rn::SceneClipmapTier::Medium, rn::SceneClipmapTier::High}) {
        const rn::SceneClipmapTierParams p = rn::scene_clipmap_tier_params(tier);
        JAGE_CHECK(p.levels == 4 && p.rays % 32 == 0 && p.voxels % rn::kClipmapBrick == 0);
    }
    JAGE_CHECK(rn::scene_clipmap_voxel_size(0) == 0.125 && rn::scene_clipmap_voxel_size(3) == 1.0);
    JAGE_CHECK(rn::RenderSettings{}.scene_clipmap == rn::SceneClipmapTier::High);
    JAGE_CHECK(rn::test_scene_settings("low").scene_clipmap == rn::SceneClipmapTier::Off);
    std::vector<std::string> issues;
    rn::RenderSettings low, deck, mobile, medium;
    rn::render_settings_from_json(rn::renderer_profile_defaults("low"), low, issues);
    rn::render_settings_from_json(rn::renderer_profile_defaults("deck"), deck, issues);
    rn::render_settings_from_json(rn::renderer_family_defaults("mobile"), mobile, issues);
    rn::render_settings_from_json(rn::quality_preset("medium"), medium, issues);
    // the deck takes tier low; the medium clipmap is the medium tier's
    JAGE_CHECK(issues.empty() && low.scene_clipmap == rn::SceneClipmapTier::Low && deck.scene_clipmap == rn::SceneClipmapTier::Low && mobile.scene_clipmap == rn::SceneClipmapTier::Low);
    JAGE_CHECK(medium.scene_clipmap == rn::SceneClipmapTier::Medium);
    rn::RenderSettings back;
    rn::render_settings_from_json(rn::render_settings_to_json(medium), back, issues);
    JAGE_CHECK(issues.empty() && back.scene_clipmap == rn::SceneClipmapTier::Medium);
}

JAGE_TEST(clipmapgpu, a_covered_camera_jump_settles_sooner_with_the_same_digest) {
    Jobs jobs;
    Harness h(rn::ClipmapSceneKind::ClosedRoom, rn::SceneClipmapTier::Low, 80, 48);
    if (!jage::test::require_graphics_device(h.dev, "scene clipmap")) return;
    if (rn::refusal_test::skips(*h.dev, "gi.scene_clipmap")) return;
    JAGE_CHECK(h.ok);
    if (!h.ok) return;
    const auto eye = h.world.get<jage::scene::Transform>(h.scene.camera)->position;
    const auto jump = [&](bool covered, unsigned& frames, std::uint64_t& digest) {
        h.settings.lighting_catch_up = false;
        h.world.get<jage::scene::Transform>(h.scene.camera)->position = {eye.x + 300, eye.y, eye.z};
        if (!h.settle() || !h.renderer->scene_clipmap()) return false;
        h.world.get<jage::scene::Transform>(h.scene.camera)->position = eye;
        h.settings.lighting_catch_up = covered;
        std::vector<std::uint8_t> image;
        for (frames = 1; frames <= 900; ++frames) {
            h.world.advance_tick();
            if (!h.renderer->render_to_image(h.world, h.settings, image, h.error)) return false;
            if (h.renderer->sky_light_settled()) {
                auto* clipmap = h.renderer->scene_clipmap();
                return frames > 1 && clipmap && clipmap->stats().settled && clipmap->digest(digest, h.error);
            }
        }
        return false;
    };
    unsigned normal = 0, fast = 0;
    std::uint64_t first = 0, second = 0;
    JAGE_CHECK(jump(false, normal, first));
    if (h.renderer->scene_clipmap()) h.renderer->scene_clipmap()->reset();
    JAGE_CHECK(jump(true, fast, second));
    std::printf("    camera jump: play %u frames %016" PRIx64 ", covered %u frames %016" PRIx64 " %s\n", normal, first, fast, second, h.error.c_str());
    JAGE_CHECK(fast < normal && first != 0 && first == second);
}

JAGE_TEST(clipmapgpu, a_closed_room_sees_no_sky_on_any_level_and_the_ground_outside_all_of_it) {
    Jobs jobs;
    Harness h(rn::ClipmapSceneKind::ClosedRoom, rn::SceneClipmapTier::High);
    if (!jage::test::require_graphics_device(h.dev, "scene clipmap")) return;
    if (rn::refusal_test::skips(*h.dev, "gi.scene_clipmap")) return;
    JAGE_CHECK(h.ok);
    std::uint32_t cells = 0;
    const float leak = h.worst_leak(cells);
    std::printf("    worst interior visibility %.5f over %u cells; %s\n", static_cast<double>(leak), cells, h.error.c_str());
    // the acceptance bound: inside at most 0.5 percent of the open sky
    JAGE_CHECK(cells > 3000 && leak <= 0.005f);
    const float outside = h.probe(2);
    std::printf("    ground outside %.4f\n", static_cast<double>(outside));
    JAGE_CHECK(outside > 0.9f);
    // the static part is cached: a settled still frame records no clipmap pass and opens no compute encoder
    JAGE_CHECK(h.settle());
    std::vector<std::uint8_t> img;
    h.world.advance_tick();
    JAGE_CHECK(h.renderer->render_to_image(h.world, h.settings, img, h.error));
    std::printf("    settled frame: %u compute encoders, %u clipmap dispatches\n", h.dev->frame_stats().compute_encoders, h.renderer->scene_clipmap()->stats().dispatches);
    JAGE_CHECK(h.dev->frame_stats().compute_encoders == 0 && h.renderer->scene_clipmap()->stats().dispatches == 0);
}

// A view that arrives in a closed room, and one whose light is switched on or whose tier changes there: the cells are not lit yet, and the room stays as dark as without the bounce.
JAGE_TEST(clipmapgpu, a_closed_room_shows_no_flash_in_any_frame_after_a_teleport_a_tier_change_or_bounce_on) {
    Jobs jobs;
    Harness on(rn::ClipmapSceneKind::ClosedRoom, rn::SceneClipmapTier::Medium), off(rn::ClipmapSceneKind::ClosedRoom, rn::SceneClipmapTier::Medium);
    if (!jage::test::require_graphics_device(on.dev, "scene clipmap")) return;
    if (rn::refusal_test::skips(*on.dev, "gi.bounce")) return;
    JAGE_CHECK(on.ok && off.ok);
    const auto mean = [](Harness& h, double& out) {
        std::vector<float> px;
        h.world.get<rn::Camera>(h.scene.camera)->post_processing = false;
        h.world.advance_tick();
        if (!h.renderer->render_to_float(h.world, h.settings, px, h.error) || px.empty()) return false;
        out = 0;
        for (std::size_t i = 0; i + 3 < px.size(); i += 4) out += static_cast<double>(px[i + 1]);
        out /= static_cast<double>(px.size() / 4);
        return true;
    };
    // each frame against the brightest one without bounce near it (the levels turn valid on job threads): bounce at most doubles it
    const auto compare = [&](const char* what) {
        constexpr std::size_t kFrames = 400, kNear = 24;
        std::vector<double> a(kFrames), b(kFrames);
        for (std::size_t f = 0; f < kFrames; ++f) JAGE_CHECK(mean(on, a[f]) && mean(off, b[f]));
        double worst = 0, with = 0, without = 0;
        std::size_t at = 0;
        for (std::size_t f = 0; f < kFrames; ++f) {
            const auto from = b.begin() + static_cast<std::ptrdiff_t>(f > kNear ? f - kNear : 0), to = b.begin() + static_cast<std::ptrdiff_t>(std::min(f + kNear, kFrames - 1)) + 1;
            const double ratio = a[f] / std::max(*std::max_element(from, to), 0.001);  // below that it is dark
            if (ratio > worst) { worst = ratio; at = f; }
        }
        JAGE_CHECK(on.settle(3600) && off.settle(3600) && mean(on, with) && mean(off, without));
        std::printf("    %s: at most %.3f times the frames without bounce, in frame %zu; settled %.5f with bounce, %.5f without\n", what, worst, at, with, without);
        if (worst > 2) std::printf("    at peak %.9g with bounce, %.9g without, first frame %.9g and %.9g\n", a[at], b[at], a.front(), b.front());
        JAGE_CHECK(with <= 0.001 && without <= 0.001 && worst <= 2);  // no window, no lamp: settled, no light comes in along its edges
    };
    on.settings.gi_bounce = rn::GiBounce::Pixel;
    // away from the room until everything has settled, then into it
    const jage::schema::Vec3 eye = on.world.get<jage::scene::Transform>(on.scene.camera)->position;
    for (Harness* h : {&on, &off}) h->world.get<jage::scene::Transform>(h->scene.camera)->position = {eye.x + 300, eye.y, eye.z};
    JAGE_CHECK(on.settle(3600) && off.settle(3600));
    for (Harness* h : {&on, &off}) h->world.get<jage::scene::Transform>(h->scene.camera)->position = eye;
    compare("teleport");
    for (Harness* h : {&on, &off}) h->settings.scene_clipmap = rn::SceneClipmapTier::Low;
    compare("tier change");
    on.settings.gi_bounce = rn::GiBounce::Off;
    JAGE_CHECK(on.settle(3600));
    on.settings.gi_bounce = rn::GiBounce::Pixel;
    compare("bounce on");
}

JAGE_TEST(clipmapgpu, still_objects_of_a_world_never_count_as_moving) {
    Harness h(rn::ClipmapSceneKind::Overhang, rn::SceneClipmapTier::Low);
    if (!h.ok) return;
    h.renderer->bind_mesh(77, h.renderer->meshes().add_primitive("clipmap/still", rn::make_cube(0.25f)));
    rn::GpuMaterial grey;
    h.renderer->bind_material(77, h.renderer->materials().add("clipmap/still", grey, "Lit", false, false));
    const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
    for (int i = 0; i < 200; ++i) {
        const auto e = h.world.create(types);
        h.world.get<jage::scene::Transform>(e)->position = {-4 + 0.4f * static_cast<float>(i % 20), 0.2f, -2 + 0.4f * static_cast<float>(i / 20)};
        h.world.get<rn::MeshRenderer>(e)->mesh.id = 77;
        h.world.get<rn::MeshRenderer>(e)->material.id = 77;
    }
    JAGE_CHECK(h.settle(400));
    const auto& st = h.renderer->scene_clipmap()->stats();
    std::printf("    %u sources at rest, %u moving, %u boxes\n", st.sources, st.dynamic_sources, st.boxes);
    JAGE_CHECK(st.sources >= 200 && st.dynamic_sources == 0 && st.boxes == 0);
}

JAGE_TEST(clipmapgpu, walls_of_2_to_25_cm_keep_the_sky_out_on_every_level) {
    Jobs jobs;
    Harness h(rn::ClipmapSceneKind::ThinWalls, rn::SceneClipmapTier::Low);
    if (!jage::test::require_graphics_device(h.dev, "scene clipmap")) return;
    if (rn::refusal_test::skips(*h.dev, "gi.scene_clipmap")) return;
    JAGE_CHECK(h.ok);
    std::vector<std::array<rn::ClipmapLeak, rn::kClipmapMaxLevels>> leaks;
    JAGE_CHECK(rn::clipmap_interior_leaks(*h.renderer, h.world, h.scene, h.settings, leaks, h.error));
    JAGE_CHECK(leaks.size() == 4);
    for (std::size_t room = 0; room < leaks.size(); ++room) for (std::uint32_t l = 0; l < rn::kClipmapMaxLevels; ++l) {
        if (leaks[room][l].max_visibility > 0.005f || leaks[room][l].cells == 0) std::printf("    room %zu level %u: %.4f over %u cells\n", room, l, static_cast<double>(leaks[room][l].max_visibility), leaks[room][l].cells);
        JAGE_CHECK(leaks[room][l].cells > 0 && leaks[room][l].max_visibility <= 0.005f);
    }
}

JAGE_TEST(clipmapgpu, a_wall_just_past_the_end_of_a_level_keeps_the_sky_out_of_the_finer_level) {
    Jobs jobs;
    Harness h(rn::ClipmapSceneKind::ThinWalls, rn::SceneClipmapTier::Low);
    if (!jage::test::require_graphics_device(h.dev, "scene clipmap")) return;
    if (rn::refusal_test::skips(*h.dev, "gi.scene_clipmap")) return;
    JAGE_CHECK(h.ok);
    // the rooms move 15 cm along z, so the 2 and 6 cm walls at z 2.15 lie inside the 25 cm voxel just past level 0's edge at z 2
    jage::ecs::Query q(h.world, jage::ecs::QueryDesc{{jage::ecs::type_id<rn::MeshRenderer>(), jage::ecs::type_id<jage::scene::Transform>()}, {}, {}, {}, false});
    q.each_chunk([](jage::ecs::ChunkView& v) { for (jage::scene::Transform& t : v.get<jage::scene::Transform>()) t.position.z += 0.15f; v.mark_changed(jage::ecs::type_id<jage::scene::Transform>()); });
    for (std::array<float, 6>& box : h.scene.interiors) { box[2] += 0.15f; box[5] += 0.15f; }
    std::vector<std::array<rn::ClipmapLeak, rn::kClipmapMaxLevels>> leaks;
    // the camera 2.5 m before each room's centre puts level 0's window at z -6 to 2
    JAGE_CHECK(rn::clipmap_interior_leaks(*h.renderer, h.world, h.scene, h.settings, leaks, h.error, {0, 0, -2.5f}));
    JAGE_CHECK(leaks.size() == 4);
    for (std::size_t room = 0; room < leaks.size(); ++room) for (std::uint32_t l = 0; l < rn::kClipmapMaxLevels; ++l) {
        if (leaks[room][l].max_visibility > 0.005f) std::printf("    room %zu level %u: %.4f over %u cells\n", room, l, static_cast<double>(leaks[room][l].max_visibility), leaks[room][l].cells);
        JAGE_CHECK(leaks[room][l].max_visibility <= 0.005f);
    }
    JAGE_CHECK(leaks[0][0].cells > 0);
}

JAGE_TEST(clipmapgpu, a_window_lets_the_sky_in_and_a_slab_darkens_the_ground_under_it) {
    Jobs jobs;
    {
        Harness h(rn::ClipmapSceneKind::Window, rn::SceneClipmapTier::High);
        if (!jage::test::require_graphics_device(h.dev, "scene clipmap")) return;
        if (rn::refusal_test::skips(*h.dev, "gi.scene_clipmap")) return;
        JAGE_CHECK(h.ok);
        const float before = h.probe(0), corner = h.probe(1);
        std::printf("    window: floor before it %.4f, far corner %.4f\n", static_cast<double>(before), static_cast<double>(corner));
        JAGE_CHECK(before > 0.02f && before > corner * 1.5f);
    }
    Harness h(rn::ClipmapSceneKind::Overhang, rn::SceneClipmapTier::High);
    JAGE_CHECK(h.ok);
    const float under = h.probe(0), beside = h.probe(1);
    std::printf("    overhang: under %.4f, beside %.4f\n", static_cast<double>(under), static_cast<double>(beside));
    JAGE_CHECK(under >= 0 && under < 0.5f && beside > 0.9f);
}

JAGE_TEST(clipmapgpu, the_sky_through_a_window_lies_on_the_walls_without_bands) {
    Jobs jobs;
    Harness h(rn::ClipmapSceneKind::Window, rn::SceneClipmapTier::High, 640, 360);
    if (!jage::test::require_graphics_device(h.dev, "scene clipmap")) return;
    if (rn::refusal_test::skips(*h.dev, "gi.scene_clipmap")) return;
    JAGE_CHECK(h.ok);
    // the side and back walls see the sky through the window only: their visibility against its 30 cm blur
    for (std::size_t w = 0; w < h.scene.walls.size(); ++w) {
        rn::ClipmapBanding b;
        JAGE_CHECK(rn::clipmap_wall_banding(*h.renderer, h.world, h.scene, h.settings, w, b, h.error));
        std::printf("    %s: mean visibility %.5f, ripple rms %.4f, worst %.4f of the mean over %u pixels\n", h.scene.walls[w].name.c_str(), static_cast<double>(b.mean), static_cast<double>(b.rms), static_cast<double>(b.worst), b.pixels);
        JAGE_CHECK(b.mean > 0.002f && b.pixels > 5000 && b.rms < 0.10f);
    }
}

JAGE_TEST(clipmapgpu, a_street_walk_across_a_move_of_the_coarsest_level_shows_no_jump) {
    Jobs jobs;
    Harness h(rn::ClipmapSceneKind::Street, rn::SceneClipmapTier::Low, 320, 180);
    if (!jage::test::require_graphics_device(h.dev, "scene clipmap")) return;
    if (rn::refusal_test::skips(*h.dev, "gi.scene_clipmap")) return;
    JAGE_CHECK(h.ok);
    // the walk crosses a move of every level; the frame-to-frame change of the mean visibility near a move against elsewhere
    rn::ClipmapFlash f;
    JAGE_CHECK(rn::clipmap_flash(*h.renderer, h.world, h.scene, h.settings, 1.5f, 120, 60, false, f, h.error));
    std::printf("    %u recentres, the coarsest level's first at frame %d; jump near a move %.5f (frame %u), elsewhere %.5f; spike %.5f\n", f.recentres, f.first_coarse, static_cast<double>(f.near_jump), f.near_jump_at,
                static_cast<double>(f.far_jump), static_cast<double>(f.spike));
    JAGE_CHECK(f.first_coarse > 0 && f.first_coarse + 30 <= 118);  // the 30 frames after it, the slab turning valid among them
    JAGE_CHECK(f.near_jump < 0.005f && f.spike < 0.005f);
}

JAGE_TEST(clipmapgpu, the_clipmap_is_the_same_bytes_after_a_camera_path_a_rebuild_and_on_one_thread) {
    Jobs jobs;
    Harness h(rn::ClipmapSceneKind::Street, rn::SceneClipmapTier::Medium);
    if (!jage::test::require_graphics_device(h.dev, "scene clipmap")) return;
    if (rn::refusal_test::skips(*h.dev, "gi.scene_clipmap")) return;
    JAGE_CHECK(h.ok);
    // the camera walks 30 m down the street and back before the digest
    auto* t = h.world.get<jage::scene::Transform>(h.scene.camera);
    const jage::schema::Vec3 eye = t->position;
    for (int k = 0; k <= 60; ++k) {
        h.world.get<jage::scene::Transform>(h.scene.camera)->position = {eye.x, eye.y, eye.z + 0.5f * static_cast<float>(k)};
        h.world.advance_tick();
        std::vector<std::uint8_t> img;
        JAGE_CHECK(h.renderer->render_to_image(h.world, h.settings, img, h.error));
    }
    h.world.get<jage::scene::Transform>(h.scene.camera)->position = eye;
    const std::uint64_t walked = h.digest();
    h.renderer->scene_clipmap()->reset();
    const std::uint64_t rebuilt = h.digest();
    jage::jobs::stop();
    h.renderer->scene_clipmap()->reset();
    const std::uint64_t inline_jobs = h.digest();
    std::printf("    digests %016llx %016llx %016llx\n", static_cast<unsigned long long>(walked), static_cast<unsigned long long>(rebuilt), static_cast<unsigned long long>(inline_jobs));
    JAGE_CHECK(walked != 0 && walked == rebuilt && rebuilt == inline_jobs);
}

JAGE_TEST(clipmapgpu, a_walk_stays_within_the_budgets_a_frame_and_ends_on_the_bytes_of_a_rebuild) {
    Jobs jobs;
    Harness h(rn::ClipmapSceneKind::Street, rn::SceneClipmapTier::High);
    if (!jage::test::require_graphics_device(h.dev, "scene clipmap")) return;
    if (rn::refusal_test::skips(*h.dev, "gi.scene_clipmap")) return;
    JAGE_CHECK(h.ok && h.settle());
    const rn::SceneClipmapTierParams tp = rn::scene_clipmap_tier_params(h.settings.scene_clipmap);
    // a part may overrun its budget by one row of its box; the levels stay built, so every frame runs at the tier's rate
    const std::uint32_t voxel_row = tp.voxels, cell_row = tp.voxels / 2;
    auto* t = h.world.get<jage::scene::Transform>(h.scene.camera);
    const jage::schema::Vec3 eye = t->position;
    std::uint32_t moves = 0, capped = 0, worst_d = 0, worst_r = 0, worst_t = 0;
    for (int k = 1; k <= 160; ++k) {
        h.world.get<jage::scene::Transform>(h.scene.camera)->position = {eye.x, eye.y, eye.z + 0.05f * static_cast<float>(k)};
        h.world.advance_tick();
        std::vector<std::uint8_t> img;
        JAGE_CHECK(h.renderer->render_to_image(h.world, h.settings, img, h.error));
        const rn::SceneClipmapStats& st = h.renderer->scene_clipmap()->stats();
        moves += st.recentred;
        JAGE_CHECK(st.boost == 1);
        JAGE_CHECK(st.voxels_distanced <= tp.distance_per_frame + voxel_row && st.cells_reached <= tp.reach_per_frame + cell_row && st.cells_traced <= tp.cells_per_frame + cell_row);
        capped += st.voxels_distanced + voxel_row > tp.distance_per_frame || st.cells_traced + cell_row > tp.cells_per_frame ? 1u : 0u;
        worst_d = std::max(worst_d, st.voxels_distanced); worst_r = std::max(worst_r, st.cells_reached); worst_t = std::max(worst_t, st.cells_traced);
    }
    std::printf("    8 m in 160 frames: %u moves, %u frames at a cap; most a frame: %u voxels distanced, %u cells reached, %u traced\n", moves, capped, worst_d, worst_r, worst_t);
    JAGE_CHECK(moves >= 2 && capped > 0);
    const std::uint64_t walked = h.digest();
    h.renderer->scene_clipmap()->reset();
    const std::uint64_t rebuilt = h.digest();
    std::printf("    digests %016llx %016llx\n", static_cast<unsigned long long>(walked), static_cast<unsigned long long>(rebuilt));
    JAGE_CHECK(walked != 0 && walked == rebuilt);
}

namespace {
struct HeldBrick final : rn::ClipmapProvider {
    mutable std::mutex mutex;
    mutable std::condition_variable changed;
    mutable bool entered = false, timed_out = false;
    bool released = false;
    std::atomic<bool> observed_now{false};

    void bounds(double lo[3], double hi[3]) const noexcept override {
        lo[0] = hi[0] = -1.5;
        lo[1] = hi[1] = 1.5;
        lo[2] = hi[2] = 0.5;
    }
    void take_changes(std::vector<rn::ClipmapBox>&) override {}
    void observed(bool on) override { observed_now.store(on); }
    void voxelise(std::uint32_t level, const rn::ClipmapInt3&, rn::ClipmapBrick& brick, std::span<rn::ClipmapCellSum>) const override {
        if (level != 0) return;
        const jage::core::LoadWait work("a held clipmap brick");
        std::unique_lock lock(mutex);
        entered = true;
        changed.notify_one();
        if (!changed.wait_for(lock, std::chrono::seconds(3), [&] { return released; })) timed_out = true;
        brick.rows.fill(0xffffu);
    }
    bool started() {
        std::unique_lock lock(mutex);
        return changed.wait_for(lock, std::chrono::seconds(3), [&] { return entered; });
    }
    void hold_next() {
        const std::lock_guard lock(mutex);
        entered = released = false;
    }
    bool release() {
        const std::lock_guard lock(mutex);
        released = true;
        changed.notify_one();
        return !timed_out;
    }
};

double bounce_sum(Harness& h) {
    rn::SceneClipmap::Readback rb;
    if (!h.renderer->scene_clipmap()->read_level(0, rb, h.error)) return -1;
    double sum = 0;
    for (std::size_t i = 0; i < rb.bounce.size(); i += 4) sum += rn::clipmap_half_to_double(rb.bounce[i]);
    return sum;
}

void draw_live_frame(Harness& h) {
    std::vector<std::uint8_t> image;
    const jage::core::FrameThread frame("the test's frame");
    h.world.advance_tick();
    JAGE_CHECK(h.renderer->render_to_image(h.world, h.settings, image, h.error));
}
}  // namespace

JAGE_TEST(clipmapjobs, a_frame_leaves_a_busy_brick_pending_and_ignores_its_removed_source) {
    const jage::jobs::ScopedStart jobs(4);
    Harness h(rn::ClipmapSceneKind::Window, rn::SceneClipmapTier::Low, 64, 36);
    if (!jage::test::require_graphics_device(h.dev, "scene clipmap")) return;
    if (rn::refusal_test::skips(*h.dev, "gi.scene_clipmap")) return;
    h.settings.gi_bounce = rn::GiBounce::Pixel;
    JAGE_CHECK(h.ok && h.settle(3600));
    auto* clipmap = h.renderer->scene_clipmap();
    if (!clipmap) return;
    std::uint64_t before = 0, after = 0;
    JAGE_CHECK(clipmap->digest(before, h.error));
    const double light = bounce_sum(h);
    const auto source = std::make_shared<HeldBrick>();
    h.renderer->add_clipmap_provider(source.get());
    jage::core::reset_frame_load_waits();
    draw_live_frame(h);
    JAGE_CHECK(source->started());
    draw_live_frame(h);
    const auto pending = clipmap->stats().bricks_pending;
    JAGE_CHECK(pending > 0 && !clipmap->stats().settled);
    h.renderer->remove_clipmap_provider(source.get());
    draw_live_frame(h);
    JAGE_CHECK(source->observed_now.load() && clipmap->stats().bricks_pending > 0);
    const bool held = source->release();
    {
        const jage::core::FrameThread frame("the test's frame");
        JAGE_CHECK(h.settle(3600));
    }
    const auto waits = jage::core::frame_load_waits();
    JAGE_CHECK(clipmap->digest(after, h.error));
    const double settled = bounce_sum(h);
    std::printf("    pending %u, held %d, waits %" PRIu64 " (%s), sky %016" PRIx64 " -> %016" PRIx64 ", bounce %.6f -> %.6f\n",
                pending, held ? 1 : 0, waits.count, waits.longest.c_str(), before, after, light, settled);
    JAGE_CHECK(held && waits.count == 0 && !source->observed_now.load());
    JAGE_CHECK(before != 0 && before == after && light > 0 && std::fabs(settled - light) <= 0.03 * light);
}

JAGE_TEST(clipmapjobs, a_returning_window_ignores_a_brick_whose_source_left_while_away) {
    const jage::jobs::ScopedStart jobs(4);
    Harness h(rn::ClipmapSceneKind::Window, rn::SceneClipmapTier::Low, 64, 36);
    if (!jage::test::require_graphics_device(h.dev, "scene clipmap")) return;
    if (rn::refusal_test::skips(*h.dev, "gi.scene_clipmap")) return;
    JAGE_CHECK(h.ok);
    if (!h.ok) return;
    const auto before = h.digest();
    const auto eye = h.world.get<jage::scene::Transform>(h.scene.camera)->position;
    const auto source = std::make_shared<HeldBrick>();
    h.renderer->add_clipmap_provider(source.get());
    jage::core::reset_frame_load_waits();
    draw_live_frame(h);
    JAGE_CHECK(source->started());
    h.world.get<jage::scene::Transform>(h.scene.camera)->position.x += 300;
    draw_live_frame(h);
    h.renderer->remove_clipmap_provider(source.get());
    h.world.get<jage::scene::Transform>(h.scene.camera)->position = eye;
    draw_live_frame(h);
    const bool held = source->release();
    const auto after = h.digest();
    const auto waits = jage::core::frame_load_waits();
    std::printf("    return held %d, waits %" PRIu64 ", sky %016" PRIx64 " -> %016" PRIx64 "\n", held ? 1 : 0, waits.count, before, after);
    JAGE_CHECK(held && waits.count == 0 && !source->observed_now.load());
    JAGE_CHECK(before != 0 && before == after);
}

JAGE_TEST(clipmapjobs, a_pool_with_only_the_frame_carries_a_brick_across_switching_gi_off) {
    if (jage::jobs::started()) jage::jobs::stop();
    const jage::jobs::ScopedStart jobs(1);
    Harness h(rn::ClipmapSceneKind::Window, rn::SceneClipmapTier::Low, 64, 36);
    if (!jage::test::require_graphics_device(h.dev, "scene clipmap")) return;
    if (rn::refusal_test::skips(*h.dev, "gi.scene_clipmap")) return;
    JAGE_CHECK(h.ok && h.settle());
    h.renderer->set_threaded_pipelines(true, 0);  // as in a game: the programs without the lookup are made beside the frame
    const auto source = std::make_shared<HeldBrick>();
    h.renderer->add_clipmap_provider(source.get());
    jage::core::reset_frame_load_waits();
    draw_live_frame(h);
    JAGE_CHECK(source->started());
    h.settings.scene_clipmap = rn::SceneClipmapTier::Off;
    draw_live_frame(h);
    JAGE_CHECK(h.renderer->scene_clipmap() == nullptr && source->observed_now.load());
    const bool held = source->release();
    h.renderer->remove_clipmap_provider(source.get());
    for (int i = 0; i < 100 && source->observed_now.load(); ++i) draw_live_frame(h);
    const auto waits = jage::core::frame_load_waits();
    std::printf("    held %d, waits %" PRIu64 " (%s), still observed %d\n", held ? 1 : 0, waits.count, waits.longest.c_str(), source->observed_now.load() ? 1 : 0);
    JAGE_CHECK(held && waits.count == 0 && !source->observed_now.load());
    h.renderer->set_threaded_pipelines(false);
}

JAGE_TEST(clipmapjobs, the_brick_counts_of_a_walk_are_the_same_on_every_run_while_jobs_voxelise) {
    if (jage::jobs::started()) jage::jobs::stop();
    jage::jobs::start(8);
    Jobs jobs;
    Harness h(rn::ClipmapSceneKind::Street, rn::SceneClipmapTier::Low, 64, 36);
    if (!jage::test::require_graphics_device(h.dev, "scene clipmap")) return;
    JAGE_CHECK(h.ok);
    // the camera walks the street while the bricks it reaches voxelise on the workers and every frame observes them
    auto* t = h.world.get<jage::scene::Transform>(h.scene.camera);
    const jage::schema::Vec3 eye = t->position;
    struct Counts { std::uint32_t voxelised, uploaded, pending, cached; std::uint64_t cpu; bool operator==(const Counts&) const = default; };
    std::int64_t observe_ns = 0;
    const auto walk = [&](std::vector<Counts>& out) {
        std::vector<std::uint8_t> img;
        h.world.get<jage::scene::Transform>(h.scene.camera)->position = eye;
        h.world.advance_tick();
        JAGE_CHECK(h.renderer->render_to_image(h.world, h.settings, img, h.error));
        h.renderer->scene_clipmap()->reset();
        for (int k = 1; k <= 100; ++k) {
            h.world.get<jage::scene::Transform>(h.scene.camera)->position = {eye.x, eye.y, eye.z + 0.25f * static_cast<float>(k)};
            h.world.advance_tick();
            JAGE_CHECK(h.renderer->render_to_image(h.world, h.settings, img, h.error));
            const rn::SceneClipmapStats& st = h.renderer->scene_clipmap()->stats();
            out.push_back({st.bricks_voxelised, st.bricks_uploaded, st.bricks_pending, st.bricks_cached, st.cpu_bytes});
            observe_ns += std::max<std::int64_t>(0, jage::core::latest_value("renderer.clipmap_observe", false));
        }
    };
    std::vector<Counts> a, b;
    walk(a);
    walk(b);
    std::uint32_t busy = 0;
    std::uint64_t total_vox = 0, total_up = 0, max_cpu = 0;
    for (const Counts& c : a) { busy += c.voxelised > 0 ? 1u : 0u; total_vox += c.voxelised; total_up += c.uploaded; max_cpu = std::max(max_cpu, c.cpu); }
    std::size_t first_diff = a.size();
    for (std::size_t i = 0; i < a.size() && i < b.size(); ++i) if (!(a[i] == b[i])) { first_diff = i; break; }
    std::printf("    %u of %zu frames submitted bricks (%llu voxelised, %llu uploaded, max cpu %.3f MiB) on %u workers; first differing frame %zu; renderer.clipmap_observe %.1f us a frame\n", busy, a.size(),
                static_cast<unsigned long long>(total_vox), static_cast<unsigned long long>(total_up), static_cast<double>(max_cpu) / 1048576.0, jage::jobs::worker_count(), first_diff,
                static_cast<double>(observe_ns) / 1000.0 / static_cast<double>(a.size() + b.size()));
    JAGE_CHECK(busy >= 20 && a.size() == b.size() && first_diff == a.size());
}

JAGE_TEST(clipmapgpu, a_moving_object_shadows_the_ground_and_leaves_no_trace_when_it_goes) {
    Jobs jobs;
    Harness h(rn::ClipmapSceneKind::Overhang, rn::SceneClipmapTier::High);
    if (!jage::test::require_graphics_device(h.dev, "scene clipmap")) return;
    if (rn::refusal_test::skips(*h.dev, "gi.scene_clipmap")) return;
    JAGE_CHECK(h.ok);
    const float open = h.probe(1);
    const std::array<float, 6>& p = h.scene.probes[1];
    // the mover drives in beside the probe: from then on a dynamic box, it shades the ground but is not voxelised
    for (int k = 0; k < 4; ++k) {
        h.place_mover(p[0] + 4.0f - static_cast<float>(k), 0.8f, p[2]);
        std::vector<std::uint8_t> img;
        JAGE_CHECK(h.renderer->render_to_image(h.world, h.settings, img, h.error));
    }
    h.place_mover(p[0] + 0.9f, 0.8f, p[2]);
    std::vector<std::uint8_t> img;
    JAGE_CHECK(h.renderer->render_to_image(h.world, h.settings, img, h.error));
    const rn::SceneClipmapStats& st = h.renderer->scene_clipmap()->stats();
    JAGE_CHECK(st.boxes == 1 && st.dynamic_sources == 1);
    // the cells near the box trace within the tier's budget over the next frames, long before the refresh walk comes by
    for (int k = 0; k < 50; ++k) {
        h.world.advance_tick();
        JAGE_CHECK(h.renderer->render_to_image(h.world, h.settings, img, h.error));
    }
    std::printf("    after 50 frames: %u trace tasks left, %u dynamic sources\n", h.renderer->scene_clipmap()->stats().pending_tasks, h.renderer->scene_clipmap()->stats().dynamic_sources);
    JAGE_CHECK(h.renderer->scene_clipmap()->stats().dynamic_sources == 1);
    const float shaded = h.probe(1, false);
    h.place_mover(40, 0.8f, 40);
    const float back = h.probe(1);
    std::printf("    beside the slab %.4f, with the mover %.4f, after it left %.4f\n", static_cast<double>(open), static_cast<double>(shaded), static_cast<double>(back));
    JAGE_CHECK(shaded >= 0 && shaded < open - 0.05f && std::fabs(back - open) < 1e-6f);
    // at rest the mover is voxelised where it stopped: the same bytes as a clipmap built with it there
    const std::uint64_t rested = h.digest();
    h.renderer->scene_clipmap()->reset();
    const std::uint64_t rebuilt = h.digest();
    JAGE_CHECK(h.renderer->scene_clipmap()->stats().dynamic_sources == 0 && rested != 0 && rested == rebuilt);
}

// A level's whole-window first trace holds its valid box empty until it has run: an open point beside the slab never reads a dark cell.
JAGE_TEST(clipmapgpu, a_level_turns_valid_only_once_the_cells_it_shows_are_traced) {
    Jobs jobs;
    Harness h(rn::ClipmapSceneKind::Overhang, rn::SceneClipmapTier::High);
    if (!jage::test::require_graphics_device(h.dev, "scene clipmap")) return;
    if (rn::refusal_test::skips(*h.dev, "gi.scene_clipmap")) return;
    JAGE_CHECK(h.ok);
    const std::array<float, 6>& p = h.scene.probes[1];
    std::vector<std::uint8_t> img;
    float darkest = 2.0f;
    std::uint32_t reads = 0, first_valid = 0;
    for (std::uint32_t frame = 1; frame <= 1200; ++frame) {
        h.world.advance_tick();
        JAGE_CHECK(h.renderer->render_to_image(h.world, h.settings, img, h.error));
        if (frame % 8 != 0) continue;
        rn::SceneClipmap* c = h.renderer->scene_clipmap();
        const rn::SceneClipmapStats st = c->stats();
        for (std::uint32_t level = 0; level < st.levels; ++level) {
            const std::array<std::int32_t, 6>& v = st.valid[level];
            if (v[3] <= v[0]) continue;
            rn::SceneClipmap::Readback rb;
            JAGE_CHECK(c->read_level(level, rb, h.error));
            const double cs = rn::scene_clipmap_voxel_size(level) * rn::kClipmapCell;
            const std::int32_t cc = static_cast<std::int32_t>(rb.cells);
            const std::int32_t o[3] = {rb.origin.x / 2, rb.origin.y / 2, rb.origin.z / 2};
            std::int32_t a[3];
            bool inside = true;
            for (int k = 0; k < 3; ++k) {
                const std::size_t u = static_cast<std::size_t>(k);
                a[k] = static_cast<std::int32_t>(std::floor((static_cast<double>(p[u]) + static_cast<double>(p[u + 3]) * cs * 0.75) / cs));
                const std::int32_t rel = a[k] - o[k];
                inside = inside && rel >= v[u] && rel < v[u + 3];
            }
            if (!inside) continue;
            const auto wrap = [cc](std::int32_t x) { return static_cast<std::size_t>((x % cc + cc) % cc); };
            const std::size_t at = (wrap(a[2]) * static_cast<std::size_t>(cc) + wrap(a[1])) * static_cast<std::size_t>(cc) + wrap(a[0]);
            double l1[4];
            for (std::size_t k = 0; k < 4; ++k) l1[k] = rn::clipmap_half_to_double(rb.sky[at * 4 + k]);
            if (l1[0] < 0) continue;  // no trace: the lookup passes the cell over
            const double vis = std::clamp(0.2820948 * l1[0] + 0.3257350 * (l1[1] * static_cast<double>(p[3]) + l1[2] * static_cast<double>(p[4]) + l1[3] * static_cast<double>(p[5])), 0.0, 1.0);
            darkest = std::min(darkest, static_cast<float>(vis));
            if (first_valid == 0) first_valid = frame;
            ++reads;
            break;  // the finest valid level that holds a trace is the one the lookup reads
        }
    }
    const float open = h.probe(1);
    std::printf("    %u reads of valid cells from frame %u, the darkest %.4f, settled %.4f\n", reads, first_valid, static_cast<double>(darkest), static_cast<double>(open));
    JAGE_CHECK(reads > 0 && open > 0.5f && darkest > open - 0.1f);
}

// A level that steps on x and then on z while its first trace runs turns valid over traced cells only (an untraced texel reads 0).
JAGE_TEST(clipmapgpu, a_level_stepping_on_two_axes_during_its_first_build_turns_valid_over_traced_cells_only) {
    Jobs jobs;
    Harness h(rn::ClipmapSceneKind::Overhang, rn::SceneClipmapTier::High);
    if (!jage::test::require_graphics_device(h.dev, "scene clipmap")) return;
    if (rn::refusal_test::skips(*h.dev, "gi.scene_clipmap")) return;
    JAGE_CHECK(h.ok);
    if (!h.ok) return;
    std::vector<std::uint8_t> img;
    std::uint32_t reads = 0, untraced = 0, first_bad = 0, level0_valid = 0, x_step = 0, z_step = 0;
    for (std::uint32_t frame = 1; frame <= 1600; ++frame) {
        h.world.advance_tick();
        JAGE_CHECK(h.renderer->render_to_image(h.world, h.settings, img, h.error));
        if (frame % 4 != 0) continue;
        rn::SceneClipmap* c = h.renderer->scene_clipmap();
        const rn::SceneClipmapStats st = c->stats();
        for (std::uint32_t level = 0; level < st.levels; ++level) {
            const std::array<std::int32_t, 6>& v = st.valid[level];
            const bool valid = v[3] > v[0] && v[4] > v[1] && v[5] > v[2];
            if (!valid && !(level == 0 && x_step == 0)) continue;
            rn::SceneClipmap::Readback rb;
            JAGE_CHECK(c->read_level(level, rb, h.error));
            const std::int32_t cc = static_cast<std::int32_t>(rb.cells);
            const auto is_zero = [&rb](std::size_t at) { return (rb.sky[at * 4] | rb.sky[at * 4 + 1] | rb.sky[at * 4 + 2] | rb.sky[at * 4 + 3]) == 0; };
            if (level == 0 && x_step == 0) {
                // two of level 0's 2 m bricks on x once its first trace has run over a tenth of its cells
                std::size_t traced = 0;
                for (std::size_t at = 0; at < rb.sky.size() / 4; ++at) traced += is_zero(at) ? 0 : 1;
                if (traced * 10 > rb.sky.size() / 4) {
                    x_step = frame;
                    h.world.get<jage::scene::Transform>(h.scene.camera)->position.x += 4.0f;
                }
            }
            if (!valid) continue;
            if (level == 0 && st.built[level] && level0_valid == 0) level0_valid = frame;
            const std::int32_t o[3] = {rb.origin.x / 2, rb.origin.y / 2, rb.origin.z / 2};
            const auto wrap = [cc](std::int32_t x) { return static_cast<std::size_t>((x % cc + cc) % cc); };
            ++reads;
            for (std::int32_t z = v[2]; z < v[5]; ++z)
                for (std::int32_t y = v[1]; y < v[4]; ++y)
                    for (std::int32_t x = v[0]; x < v[3]; ++x)
                        if (is_zero((wrap(o[2] + z) * static_cast<std::size_t>(cc) + wrap(o[1] + y)) * static_cast<std::size_t>(cc) + wrap(o[0] + x)) && untraced++ == 0) first_bad = frame;
        }
        // then two on z, 40 frames later
        if (x_step != 0 && z_step == 0 && frame >= x_step + 40) {
            z_step = frame;
            h.world.get<jage::scene::Transform>(h.scene.camera)->position.z += 4.0f;
        }
    }
    std::printf("    steps at frames %u and %u, %u level reads, level 0 built in frame %u, %u untraced cells in valid boxes (the first at frame %u)\n", x_step, z_step, reads, level0_valid,
                untraced, first_bad);
    JAGE_CHECK(x_step != 0 && z_step != 0 && reads > 0 && level0_valid > z_step && untraced == 0);
}

JAGE_TEST(clipmapgpu, off_records_no_pass_and_the_three_scenes_match_their_references) {
    Jobs jobs;
    Harness off(rn::ClipmapSceneKind::Window, rn::SceneClipmapTier::Off);
    if (!jage::test::require_graphics_device(off.dev, "scene clipmap")) return;
    JAGE_CHECK(off.ok);
    std::vector<std::uint8_t> img;
    // off records no compute pass: none with the sky's table on the CPU; with it on the GPU only the sky's one table build, then none
    off.settings.sky_gpu_tables = false;
    off.world.advance_tick();
    JAGE_CHECK(off.renderer->render_to_image(off.world, off.settings, img, off.error));
    const std::uint32_t without_tables = off.dev->frame_stats().compute_encoders;
    off.settings.sky_gpu_tables = true;
    std::uint32_t tables = 0, sky_builds = 0;
    for (int frame = 0; frame < 2; ++frame) {
        off.world.advance_tick();
        JAGE_CHECK(off.renderer->render_to_image(off.world, off.settings, img, off.error));
        if (frame == 0) { tables = off.dev->frame_stats().compute_encoders; sky_builds = off.renderer->stats().physical_table_gpu_builds; }
    }
    const std::uint32_t settled = off.dev->frame_stats().compute_encoders;
    std::printf("    off: %u compute encoders with the sky table on the CPU, %u in the frame of the sky's %u GPU table builds, %u settled\n", without_tables, tables, sky_builds, settled);
    JAGE_CHECK(off.renderer->scene_clipmap() == nullptr && off.renderer->stats().scene_clipmap == rn::SceneClipmapTier::Off);
    JAGE_CHECK(off.renderer->sky_light_settled());
    JAGE_CHECK(without_tables == 0 && tables == sky_builds && settled == 0 && off.renderer->stats().physical_table_gpu_builds == 0);
    const bool metal = off.dev->capabilities().backend == jage::rhi::Backend::Metal;
    if (!metal) return;  // D3D12 and Vulkan check the scenes' measured visibilities above; the image files are Metal's
    for (const rn::ClipmapSceneKind kind : {rn::ClipmapSceneKind::ClosedRoom, rn::ClipmapSceneKind::Window, rn::ClipmapSceneKind::Overhang}) {
        Harness h(kind, rn::SceneClipmapTier::High);
        JAGE_CHECK(h.ok && h.settle());
        std::vector<std::uint8_t> first, second, ref;
        h.world.advance_tick();
        JAGE_CHECK(h.renderer->render_to_image(h.world, h.settings, first, h.error));
        h.world.advance_tick();
        JAGE_CHECK(h.renderer->render_to_image(h.world, h.settings, second, h.error) && first == second);
        const std::string path = std::string(JAGE_RENDERER_REFS) + "/clipmap-" + std::string(rn::clipmap_scene_kind_name(kind)) + ".rgba";
        if (jage::test::load_reference(path, first, ref, metal)) {
            const std::size_t diff = jage::rhi::compare_reference(first, ref, 4);
            if (diff != 0) { std::printf("    %s: %zu bytes beyond four levels\n", path.c_str(), diff); jage::test::keep_actual(path, first); }
            JAGE_CHECK(diff == 0);
        }
    }
}

namespace {
// A sphere over a floor `thickness` thick and `width` wide, free space below it, seen from the side in debug view 15.
struct SphereScene {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("clipmap-sphere", true);
    std::unique_ptr<rn::Renderer> renderer;
    jage::ecs::World world;
    jage::ecs::Entity sphere, camera, environment;
    rn::RenderSettings settings = rn::test_scene_settings();
    std::string error;
    std::vector<float> pixels;
    bool ok = false;

    SphereScene(float thickness, float width, bool both_sides = false) {
        if (!jage::test::require_graphics_device(dev, "scene clipmap sphere") || rn::refusal_test::skips(*dev, "gi.scene_clipmap")) return;
        renderer = std::make_unique<rn::Renderer>(*dev);
        ok = renderer->init(error);
        JAGE_CHECK(ok);
        rn::link_renderer_components();
        jage::scene::link_builtin_components();
        rn::GpuMaterial surface;
        surface.sampler = renderer->textures().sampler();
        surface.base_color[0] = surface.base_color[1] = surface.base_color[2] = 0.8f;
        surface.smoothness = 0;
        surface.flags = rn::kSpecularHighlightsOff | rn::kEnvironmentReflectionsOff;
        const std::uint32_t material = renderer->materials().add("clipmap-sphere/lit", surface, "Lit", false, false);
        const std::uint32_t sphere_material = renderer->materials().add("clipmap-sphere/ball", surface, "Lit", false, both_sides);
        const std::uint32_t sphere_mesh = renderer->meshes().add_primitive("clipmap-sphere/sphere", rn::make_sphere(0.75f, 64, 32));
        const std::uint32_t ground_mesh = renderer->meshes().add_primitive("clipmap-sphere/ground", rn::make_cube(1));
        const auto place = [&](std::uint64_t id, std::uint32_t mesh, std::uint32_t worn, const jage::schema::Vec3& position, const jage::schema::Vec3& scale) {
            const jage::ecs::Entity entity = world.create<jage::scene::Transform, rn::MeshRenderer>();
            jage::scene::Transform* transform = world.get<jage::scene::Transform>(entity);
            transform->position = position;
            transform->scale = scale;
            rn::MeshRenderer* drawn = world.get<rn::MeshRenderer>(entity);
            drawn->mesh.id = id;
            drawn->material.id = id + 1;
            renderer->bind_mesh(drawn->mesh.id, mesh);
            renderer->bind_material(drawn->material.id, worn);
            return entity;
        };
        sphere = place(72000, sphere_mesh, sphere_material, {0, 0.75f, 0}, {1, 1, 1});
        place(72002, ground_mesh, material, {0, -thickness / 2, 0}, {width, thickness, width});

        environment = world.create<rn::Environment>();
        rn::Environment* env = world.get<rn::Environment>(environment);
        env->dynamic_gi = true;
        env->ambient_mode = rn::AmbientMode::Skybox;
        env->skybox.id = 72004;
        renderer->bind_skybox(env->skybox.id, rn::default_sky());
        camera = world.create<jage::scene::Transform, rn::Camera>();
        world.get<jage::scene::Transform>(camera)->position = {0, 0.75f, 5};
        rn::Camera* view = world.get<rn::Camera>(camera);
        view->fov = 50;
        view->msaa = 1;
        view->main = true;
        view->post_processing = false;
        view->exposure_mode = rn::ExposureMode::Fixed;
        view->ev100 = 8;
        world.advance_tick();
        settings.width = settings.height = 256;
        settings.msaa = 1;
        settings.post = false;
        settings.shadows = false;
        settings.debug_view = 15;
    }
    // The low and the high tier on Metal, the low one elsewhere.
    std::vector<rn::SceneClipmapTier> tiers() const {
        if (dev->capabilities().backend == jage::rhi::Backend::Metal) return {rn::SceneClipmapTier::Low, rn::SceneClipmapTier::High};
        return {rn::SceneClipmapTier::Low};
    }
    bool draw() {
        world.advance_tick();
        const bool drawn = renderer->render_to_float(world, settings, pixels, error) && pixels.size() == std::size_t{256} * 256 * 4;
        JAGE_CHECK(drawn);
        return drawn;
    }
    struct Step { float value = 0; std::uint32_t x = 0, y = 0; };
    // The largest step between neighbouring pixels within `radius` pixels of the middle column at row `middle`, from row `top` on.
    Step worst_step(std::uint32_t top, float radius, float middle = 128) const {
        Step worst;
        const auto value = [&](std::uint32_t x, std::uint32_t y) {
            const float* p = &pixels[(static_cast<std::size_t>(y) * 256 + x) * 4];
            return (p[0] + p[1] + p[2]) / 3;
        };
        for (std::uint32_t y = top; y <= 254; ++y)
            for (std::uint32_t x = 1; x <= 254; ++x) {
                const float dx = static_cast<float>(x) - 128.0f, dy = static_cast<float>(y) - middle;
                if (dx * dx + dy * dy > radius * radius) continue;
                const float step = std::max(std::fabs(value(x + 1, y) - value(x, y)), std::fabs(value(x, y + 1) - value(x, y)));
                if (step > worst.value) worst = {step, x, y};
            }
        return worst;
    }
    void keep(const std::string& name) const {
        std::vector<std::uint8_t> shown(std::size_t{256} * 256 * 4, 255);
        for (std::size_t i = 0; i < shown.size(); ++i) if (i % 4 != 3) shown[i] = static_cast<std::uint8_t>(std::clamp(pixels[i], 0.0f, 1.0f) * 255.0f);
        jage::test::keep_actual(name, shown);
    }
};
// The largest step between neighbouring pixels of the underside of a sphere on the floor.
void sphere_underside_has_no_step(float thickness) {
    Jobs jobs;
    SphereScene s(thickness, 20);
    if (!s.ok) return;
    for (const rn::SceneClipmapTier tier : s.tiers()) {
        s.settings.scene_clipmap = tier;
        std::uint32_t frames = 0;
        JAGE_CHECK(rn::settle_clipmap(*s.renderer, s.world, s.settings, 1800, frames, s.error));
        if (!s.draw()) return;
        const SphereScene::Step worst = s.worst_step(129, 30);
        const std::string name(rn::scene_clipmap_tier_name(tier));
        std::printf("    %s tier, floor %.1f m: settled in %u frames; worst inner lower-half neighbour step %.5f at %u,%u\n",
                    name.c_str(), static_cast<double>(thickness), frames, static_cast<double>(worst.value), worst.x, worst.y);
        // the way test moves the reference in a few pixels of the sphere's flank: 0.0156 there, 0.0125 without it, 0.32 across the thin floor
        const float limit = 0.02f;
        if (worst.value >= limit) s.keep("sphere-" + name + ".rgba");
        JAGE_CHECK(worst.value < limit);
    }
}
}  // namespace

JAGE_TEST(clipmapgpu, a_lit_spheres_lower_half_has_no_hard_sky_visibility_step) { sphere_underside_has_no_step(4); }

JAGE_TEST(clipmapgpu, a_sphere_on_a_thin_floor_over_free_space_has_no_hard_sky_visibility_step) { sphere_underside_has_no_step(0.2f); }

// Bug: while only coarse levels were in, the parts of a ball in the air that found no cell in front of them took the whole open sky, with a hard edge.
JAGE_TEST(clipmapgpu, a_sphere_in_the_air_is_smooth_in_every_frame_while_the_levels_come_in) {
    Jobs jobs;
    for (const bool bounces : {true, false}) {
        SphereScene s(0.2f, 200);
        if (!s.ok) return;
        for (const rn::SceneClipmapTier tier : s.tiers()) {
            s.settings.scene_clipmap = tier;
            if (rn::SceneClipmap* c = s.renderer->scene_clipmap()) c->reset();
            s.world.get<jage::scene::Transform>(s.camera)->position = {2, 2, 5};
            SphereScene::Step worst;
            std::vector<float> worst_pixels;
            std::uint32_t at = 0, over = 0, levels = 0;
            const float limit = bounces ? 0.03f : 0.05f;  // at rest 0.040 where the coarsest cells leave a point to the open plane's light, 0.2 where it took the open sky
            for (std::uint32_t frame = 1; frame <= (tier == rn::SceneClipmapTier::Low ? 240u : 600u); ++frame) {
                const float y = 1.5f + std::fabs(std::sin((bounces ? static_cast<float>(frame) : 120.0f) * 0.05f));
                s.world.get<jage::scene::Transform>(s.sphere)->position = {2, y, 0};
                if (!s.draw()) return;
                const SphereScene::Step step = s.worst_step(1, 34, 128 - (y - 2) * 54.9f);  // 54.9 pixels a metre at the sphere
                over += step.value >= limit ? 1 : 0;
                if (step.value > worst.value) {
                    worst = step;
                    at = frame;
                    worst_pixels = s.pixels;
                }
                const auto& valid = s.renderer->scene_clipmap()->stats().valid;
                levels = 0;
                for (const auto& v : valid) levels += v[3] > v[0] ? 1 : 0;
            }
            std::printf("    %s tier, %s: worst neighbour step %.5f at %u,%u in frame %u, %u frames over %.2f; %u levels in at the end\n", std::string(rn::scene_clipmap_tier_name(tier)).c_str(),
                        bounces ? "bouncing" : "still", static_cast<double>(worst.value), worst.x, worst.y, at, over, static_cast<double>(limit), levels);
            if (over > 0) {
                s.pixels = worst_pixels;
                s.keep(std::string("sphere-") + (bounces ? "bouncing-" : "still-") + std::string(rn::scene_clipmap_tier_name(tier)) + ".rgba");
            }
            JAGE_CHECK(over == 0 && levels > 0);
        }
    }
}

// Bug: under a ball at rest on a wide ground one cell alone decided which others count, and the place where another cell took over was a hard black edge.
JAGE_TEST(clipmapgpu, the_ground_around_a_sphere_at_rest_has_no_hard_edge_once_every_level_is_in) {
    Jobs jobs;
    constexpr float kRadius = 0.9f, kPitch = 0.44f, kFocal = 477.7f, kAway = 4.0f;  // pixels at a distance of 1, fov 30
    for (const std::array<float, 3> centre : {std::array<float, 3>{0, 0.95f, 0}, std::array<float, 3>{4.32f, 0.95f, 0.11f}, std::array<float, 3>{1.07f, 0.9f, 2.19f}}) for (const bool both_sides : {false, true}) {
        SphereScene s(0.2f, 200, both_sides);
        if (!s.ok) return;
        jage::scene::Transform* ball = s.world.get<jage::scene::Transform>(s.sphere);
        ball->position = {centre[0], centre[1], centre[2]};
        ball->scale = {kRadius / 0.75f, kRadius / 0.75f, kRadius / 0.75f};
        const std::array<float, 3> eye = {centre[0], 0.2f + kAway * std::sin(kPitch), centre[2] + kAway * std::cos(kPitch)};
        jage::scene::Transform* view = s.world.get<jage::scene::Transform>(s.camera);
        view->position = {eye[0], eye[1], eye[2]};
        view->rotation = {-std::sin(kPitch / 2), 0, 0, std::cos(kPitch / 2)};
        s.world.get<rn::Camera>(s.camera)->fov = 30;
        // the ground's pixels in front of the ball's edge
        std::vector<char> ground(std::size_t{256} * 256, 0);
        for (std::uint32_t y = 0; y < 256; ++y)
            for (std::uint32_t x = 0; x < 256; ++x) {
                const float right = (static_cast<float>(x) - 127.5f) / kFocal, up = (127.5f - static_cast<float>(y)) / kFocal;
                const std::array<float, 3> d = {right, up * std::cos(kPitch) - std::sin(kPitch), -up * std::sin(kPitch) - std::cos(kPitch)};
                const std::array<float, 3> to = {centre[0] - eye[0], centre[1] - eye[1], centre[2] - eye[2]};
                const float along = to[0] * d[0] + to[1] * d[1] + to[2] * d[2], dd = d[0] * d[0] + d[1] * d[1] + d[2] * d[2];
                const float past = to[0] * to[0] + to[1] * to[1] + to[2] * to[2] - along * along / dd;
                ground[static_cast<std::size_t>(y) * 256 + x] = d[1] < 0 && past > (kRadius + 0.02f) * (kRadius + 0.02f);
            }
        for (const rn::SceneClipmapTier tier : s.tiers()) {
            s.settings.scene_clipmap = tier;
            std::uint32_t frames = 0;
            JAGE_CHECK(rn::settle_clipmap(*s.renderer, s.world, s.settings, 1800, frames, s.error));
            JAGE_CHECK(draw_until_faded_in(*s.renderer, s.world, s.settings, s.error));
            if (!s.draw()) return;
            const auto value = [&](std::size_t i) { return (s.pixels[i * 4] + s.pixels[i * 4 + 1] + s.pixels[i * 4 + 2]) / 3; };
            SphereScene::Step worst;
            std::uint32_t over = 0;
            float least = 1, most = 0;
            constexpr float limit = 0.06f;
            for (std::uint32_t y = 0; y < 255; ++y)
                for (std::uint32_t x = 0; x < 255; ++x) {
                    const std::size_t i = static_cast<std::size_t>(y) * 256 + x;
                    if (ground[i] == 0) continue;
                    least = std::min(least, value(i));
                    most = std::max(most, value(i));
                    const float step = std::max(ground[i + 1] != 0 ? std::fabs(value(i + 1) - value(i)) : 0.0f, ground[i + 256] != 0 ? std::fabs(value(i + 256) - value(i)) : 0.0f);
                    over += step >= limit ? 1 : 0;
                    if (step > worst.value) worst = {step, x, y};
                }
            const std::string name(rn::scene_clipmap_tier_name(tier));
            std::printf("    %s tier, %s-sided ball at %.2f %.2f %.2f: settled in %u frames; worst neighbour step %.5f at %u,%u, %u over %.2f; the ground %.4f to %.4f\n", name.c_str(), both_sides ? "two" : "one", static_cast<double>(centre[0]),
                        static_cast<double>(centre[1]), static_cast<double>(centre[2]), frames, static_cast<double>(worst.value), worst.x, worst.y, over, static_cast<double>(limit), static_cast<double>(least), static_cast<double>(most));
            if (over > 0) s.keep(std::string("resting-") + (both_sides ? "two-" : "one-") + name + "-" + std::to_string(static_cast<int>(centre[0] * 100)) + ".rgba");
            JAGE_CHECK(over == 0 && most > 0.9f && least < 0.5f);
        }
    }
}

// Bug: the ground under a ball at rest had a black block and the ball's underside a light rim, from cells inside the ball and below the ground.
JAGE_TEST(clipmapgpu, the_shade_of_a_sphere_at_rest_fades_outwards_and_its_underside_is_no_brighter_than_its_flank) {
    Jobs jobs;
    constexpr float kRadius = 0.9f, kFocal = 477.7f, kAway = 4.0f, kUp = 0.8f, kPitch = 0.12f;  // pixels at a distance of 1, fov 30
    for (const std::array<float, 3> centre : {std::array<float, 3>{4.32f, 0.95f, 0.11f}, std::array<float, 3>{1.07f, 0.9f, 2.19f}}) for (const bool both_sides : {false, true}) {
        SphereScene s(0.2f, 200, both_sides);
        if (!s.ok) return;
        jage::scene::Transform* ball = s.world.get<jage::scene::Transform>(s.sphere);
        ball->position = {centre[0], centre[1], centre[2]};
        ball->scale = {kRadius / 0.75f, kRadius / 0.75f, kRadius / 0.75f};
        const std::array<float, 3> eye = {centre[0], kUp, centre[2] + kAway};
        jage::scene::Transform* view = s.world.get<jage::scene::Transform>(s.camera);
        view->position = {eye[0], eye[1], eye[2]};
        view->rotation = {-std::sin(kPitch / 2), 0, 0, std::cos(kPitch / 2)};
        s.world.get<rn::Camera>(s.camera)->fov = 30;
        // the picture's value at a point, between its four pixels
        const auto value = [&](const std::array<float, 3>& at) {
            const float x = at[0] - eye[0], y = at[1] - eye[1], z = eye[2] - at[2], ahead = z * std::cos(kPitch) - y * std::sin(kPitch), up = y * std::cos(kPitch) + z * std::sin(kPitch);
            const float px = std::clamp(127.5f + kFocal * x / ahead, 0.0f, 254.0f), py = std::clamp(127.5f - kFocal * up / ahead, 0.0f, 254.0f), fx = px - std::floor(px), fy = py - std::floor(py);
            const auto pixel = [&](std::size_t i) { return (s.pixels[i * 4] + s.pixels[i * 4 + 1] + s.pixels[i * 4 + 2]) / 3; };
            const std::size_t i = static_cast<std::size_t>(py) * 256 + static_cast<std::size_t>(px);
            return (pixel(i) * (1 - fx) + pixel(i + 1) * fx) * (1 - fy) + (pixel(i + 256) * (1 - fx) + pixel(i + 257) * fx) * fy;
        };
        for (const rn::SceneClipmapTier tier : s.tiers()) {
            s.settings.scene_clipmap = tier;
            std::uint32_t frames = 0;
            JAGE_CHECK(rn::settle_clipmap(*s.renderer, s.world, s.settings, 1800, frames, s.error));
            JAGE_CHECK(draw_until_faded_in(*s.renderer, s.world, s.settings, s.error));
            if (!s.draw()) return;
            // the largest fall of the light on the way out from the contact: along the ground, and up the ball to 60 degrees from its lowest point
            float ground = 0, under = 0, ground_at = 0, under_at = 0, contact = 1, past = 1;
            for (int turn = -60; turn <= 60; turn += 5) {
                const float side = std::sin(static_cast<float>(turn) * 0.0174533f), front = std::cos(static_cast<float>(turn) * 0.0174533f);
                float most = 0;
                for (float d = 0.16f; d < 1.2f; d += 0.03f) {
                    const float v = value({centre[0] + d * side, 0, centre[2] + d * front});
                    if (d < 0.2f) contact = std::min(contact, v);
                    if (d >= 0.4f) past = std::min(past, v);
                    if (most - v > ground) { ground = most - v; ground_at = d; }
                    most = std::max(most, v);
                }
                most = 0;
                for (int angle = 18; angle <= 60; angle += 2) {
                    const float down = std::cos(static_cast<float>(angle) * 0.0174533f), out = std::sin(static_cast<float>(angle) * 0.0174533f);
                    const std::array<float, 3> at = {centre[0] + kRadius * out * side, centre[1] - kRadius * down, centre[2] + kRadius * out * front};
                    if ((eye[0] - at[0]) * out * side - (eye[1] - at[1]) * down + (eye[2] - at[2]) * out * front < 1.0f) continue;  // within three pixels of the ball's edge, where the ground shines in
                    const float v = value(at);
                    if (most - v > under) { under = most - v; under_at = static_cast<float>(angle); }
                    most = std::max(most, v);
                }
            }
            const std::string name(rn::scene_clipmap_tier_name(tier));
            std::printf("    %s tier, %s-sided ball at %.2f %.2f %.2f: the light falls by at most %.4f on the ground, %.2f m out, and by %.4f up the ball, at %.0f degrees; %.4f next to the contact, at least %.4f from 0.4 m on\n", name.c_str(),
                        both_sides ? "two" : "one", static_cast<double>(centre[0]), static_cast<double>(centre[1]), static_cast<double>(centre[2]), static_cast<double>(ground), static_cast<double>(ground_at), static_cast<double>(under), static_cast<double>(under_at),
                        static_cast<double>(contact), static_cast<double>(past));
            const float limit = tier == rn::SceneClipmapTier::Low ? 0.12f : 0.05f;  // four metres from the camera the low tier has cells of 0.5 m
            const bool good = ground < limit && under < 0.05f && contact < 0.5f && past > 0.15f;
            if (!good) s.keep(std::string("contact-") + (both_sides ? "two-" : "one-") + name + "-" + std::to_string(static_cast<int>(centre[0] * 100)) + ".rgba");
            JAGE_CHECK(good);
        }
    }
}

// A closet is no wider than the hollow of a ball: from inside, its cells count as a room's.
JAGE_TEST(clipmapgpu, a_closed_closet_is_dark_up_to_its_edges_from_inside) {
    Jobs jobs;
    SphereScene s(0.2f, 200);
    if (!s.ok) return;
    s.world.get<jage::scene::Transform>(s.sphere)->position = {60, 0.75f, 0};
    constexpr float kHalf = 0.95f, kHeight = 2, kWall = 0.15f, kX = 0.07f, kZ = 0.03f;
    const auto wall = [&](const jage::schema::Vec3& at, const jage::schema::Vec3& size) {
        const jage::ecs::Entity e = s.world.create<jage::scene::Transform, rn::MeshRenderer>();
        jage::scene::Transform* t = s.world.get<jage::scene::Transform>(e);
        t->position = at;
        t->scale = size;
        rn::MeshRenderer* drawn = s.world.get<rn::MeshRenderer>(e);
        drawn->mesh.id = 72002;
        drawn->material.id = 72003;
    };
    for (const float side : {-1.0f, 1.0f}) {
        wall({kX + side * (kHalf + kWall / 2), kHeight / 2, kZ}, {kWall, kHeight, 2 * kHalf + 2 * kWall});
        wall({kX, kHeight / 2, kZ + side * (kHalf + kWall / 2)}, {2 * kHalf, kHeight, kWall});
    }
    wall({kX, kHeight + kWall / 2, kZ}, {2 * kHalf + 2 * kWall, kWall, 2 * kHalf + 2 * kWall});
    jage::scene::Transform* view = s.world.get<jage::scene::Transform>(s.camera);
    view->position = {kX, 1, kZ - 0.6f};
    view->rotation = {0, 1, 0, 0};
    s.world.get<rn::Camera>(s.camera)->fov = 100;
    for (const rn::SceneClipmapTier tier : s.tiers()) {
        s.settings.scene_clipmap = tier;
        std::uint32_t frames = 0;
        JAGE_CHECK(rn::settle_clipmap(*s.renderer, s.world, s.settings, 1800, frames, s.error));
        JAGE_CHECK(draw_until_faded_in(*s.renderer, s.world, s.settings, s.error));
        if (!s.draw()) return;
        float most = 0;
        std::uint32_t over = 0;
        for (std::size_t i = 0; i < std::size_t{256} * 256; ++i) {
            const float v = (s.pixels[i * 4] + s.pixels[i * 4 + 1] + s.pixels[i * 4 + 2]) / 3;
            most = std::max(most, v);
            over += v > 0.01f ? 1 : 0;
        }
        const std::string name(rn::scene_clipmap_tier_name(tier));
        std::printf("    %s tier: visibility at most %.5f, %u pixels over 0.01\n", name.c_str(), static_cast<double>(most), over);
        if (over > 0) s.keep("closet-" + name + ".rgba");
        JAGE_CHECK(over == 0);
    }
}

// The lookup in the picture, not the cells alone: a cell past a wall lights the edges of a room that no light reaches.
JAGE_TEST(clipmapgpu, a_closed_room_is_dark_up_to_its_edges_in_the_picture) {
    Jobs jobs;
    for (const rn::SceneClipmapTier tier : {rn::SceneClipmapTier::Low, rn::SceneClipmapTier::High}) {
        Harness h(rn::ClipmapSceneKind::ClosedRoom, tier, 640, 360);
        if (!jage::test::require_graphics_device(h.dev, "scene clipmap")) return;
        if (rn::refusal_test::skips(*h.dev, "gi.scene_clipmap")) return;
        JAGE_CHECK(h.ok);
        if (!h.ok) return;
        JAGE_CHECK(h.settle());
        h.settings.debug_view = 15;
        h.world.get<rn::Camera>(h.scene.camera)->post_processing = false;
        JAGE_CHECK(draw_until_faded_in(*h.renderer, h.world, h.settings, h.error));
        std::vector<float> pixels;
        h.world.advance_tick();
        JAGE_CHECK(h.renderer->render_to_float(h.world, h.settings, pixels, h.error) && !pixels.empty());
        float most = 0;
        std::uint32_t over = 0;
        std::size_t at = 0;
        for (std::size_t i = 0; i + 3 < pixels.size(); i += 4) {
            if (pixels[i] > most) { most = pixels[i]; at = i / 4; }
            over += pixels[i] > 0.002f ? 1 : 0;
        }
        std::printf("    %s tier: visibility at most %.5f at %zu,%zu, %u pixels over 0.002\n", std::string(rn::scene_clipmap_tier_name(tier)).c_str(), static_cast<double>(most), at % 640, at / 640, over);
        JAGE_CHECK(over == 0);
    }
}

namespace {
// Boxes on the sphere scene's floor, `up` metres over it, and a camera that looks up by `pitch`.
struct BoxScene : SphereScene {
    BoxScene(float up, std::initializer_list<std::array<float, 6>> boxes, std::array<float, 3> eye, float pitch) : SphereScene(0.2f, 200) {
        if (!ok) return;
        world.get<jage::scene::Transform>(sphere)->position = {60, 0.75f, 0};
        for (const std::array<float, 6>& b : boxes) {
            const jage::ecs::Entity e = world.create<jage::scene::Transform, rn::MeshRenderer>();
            jage::scene::Transform* t = world.get<jage::scene::Transform>(e);
            t->position = {(b[0] + b[3]) / 2, up + (b[1] + b[4]) / 2, (b[2] + b[5]) / 2};
            t->scale = {b[3] - b[0], b[4] - b[1], b[5] - b[2]};
            rn::MeshRenderer* drawn = world.get<rn::MeshRenderer>(e);
            drawn->mesh.id = 72002;
            drawn->material.id = 72003;
        }
        jage::scene::Transform* view = world.get<jage::scene::Transform>(camera);
        view->position = {eye[0], up + eye[1], eye[2]};
        view->rotation = {std::sin(pitch / 2), 0, 0, std::cos(pitch / 2)};
        world.get<rn::Camera>(camera)->fov = 60;
    }
    bool settle_and_draw(rn::SceneClipmapTier tier) {
        settings.scene_clipmap = tier;
        std::uint32_t frames = 0;
        JAGE_CHECK(rn::settle_clipmap(*renderer, world, settings, 1800, frames, error));
        JAGE_CHECK(draw_until_faded_in(*renderer, world, settings, error));
        return draw();
    }
    float value(std::size_t i) const { return (pixels[i * 4] + pixels[i * 4 + 1] + pixels[i * 4 + 2]) / 3; }
};

// The ceiling beside a disc of 12 cm on it keeps the share of the sky it has farther away, whatever that is.
void check_ceiling_beside_disc(BoxScene& s, const char* where) {
    if (s.tiers().size() == 1) std::printf("    the low tier alone, the high one runs on Metal\n");
    for (const rn::SceneClipmapTier tier : s.tiers()) {
        if (!s.settle_and_draw(tier)) return;
        float beside = 1, farther = 1;
        for (std::size_t x = 0; x < 256; ++x) {
            const float away = std::fabs((static_cast<float>(x) - 127.5f) / 221.7f * 1.3f), v = s.value(std::size_t{128} * 256 + x);
            if (away > 0.08f && away < 0.35f) beside = std::min(beside, v);
            if (away > 0.5f && away < 0.7f) farther = std::min(farther, v);
        }
        const std::string name(rn::scene_clipmap_tier_name(tier));
        std::printf("    %s, %s tier: the ceiling sees %.4f of the sky beside the disc, %.4f farther away\n", where, name.c_str(), static_cast<double>(beside), static_cast<double>(farther));
        const bool good = beside > 0.8f * farther - 0.002f;
        if (!good) s.keep("ceiling-disc-" + name + ".rgba");
        JAGE_CHECK(good);
    }
}
}  // namespace

// Bug: a disc on a ceiling counted as the ground under a ball, so the ceiling round it saw none of the sky, half a metre wide with a hard edge.
JAGE_TEST(clipmapgpu, a_small_thing_on_a_ceiling_has_no_dark_ring_round_it) {
    Jobs jobs;
    BoxScene s(0, {{-0.24f, 2.5f, 0, 4.24f, 2.75f, 3.24f}, {-0.24f, 0, 0, 0, 2.5f, 3.24f}, {4, 0, 0, 4.24f, 2.5f, 3.24f}, {0, 0, 3, 4, 2.5f, 3.24f}, {1.94f, 2.47f, 1.44f, 2.06f, 2.5f, 1.56f}, {0.85f, 2.35f, 1.45f, 0.95f, 2.5f, 1.55f}}, {2, 1.2f, 1.5f}, 1.5707963f);
    if (s.ok) check_ceiling_beside_disc(s, "at the ground");
}

// Bug: on an upper floor the cells at a window see the sky under the horizon, which alone was taken for a view past the ground.
JAGE_TEST(clipmapgpu, a_small_thing_on_a_ceiling_high_over_the_ground_has_no_dark_ring_round_it) {
    Jobs jobs;
    BoxScene s(24, {{-0.24f, -24, -0.24f, 4.24f, 0, 3.24f}, {-0.24f, 2.5f, -0.24f, 4.24f, 2.75f, 3.24f}, {-0.24f, 0, 0, 0, 2.5f, 3.24f}, {4, 0, 0, 4.24f, 2.5f, 3.24f}, {0, 0, 3, 4, 2.5f, 3.24f}, {-0.24f, 0, -0.24f, 0.5f, 2.5f, 0}, {3.5f, 0, -0.24f, 4.24f, 2.5f, 0},
        {0.5f, 0, -0.24f, 3.5f, 0.1f, 0}, {0.5f, 2.2f, -0.24f, 3.5f, 2.5f, 0}, {1.94f, 2.47f, 1.44f, 2.06f, 2.5f, 1.56f}, {0.85f, 2.35f, 1.45f, 0.95f, 2.5f, 1.55f}}, {2, 1.2f, 1.5f}, 1.5707963f);
    if (s.ok) check_ceiling_beside_disc(s, "24 m up");
}

// Bug: beside a ball at a wall the only cells in front were marked as a hollow, a sky below nothing, and the root of their mean had no value: single black points.
JAGE_TEST(clipmapgpu, a_sphere_at_rest_beside_a_wall_has_no_black_points) {
    Jobs jobs;
    constexpr float kX = 1.73f, kZ = 1.17f;
    BoxScene s(0, {{kX + 0.77f, 0, kZ - 4, kX + 1.02f, 3, kZ + 4}}, {kX + 0.45f, 0.5f, kZ + 2.6f}, 0);
    if (!s.ok) return;
    s.world.get<jage::scene::Transform>(s.sphere)->position = {kX, 0.75f, kZ};
    if (!s.settle_and_draw(rn::SceneClipmapTier::Low)) return;
    std::uint32_t black = 0;
    for (std::size_t i = std::size_t{256} * 130; i < std::size_t{256} * 256; ++i) black += s.value(i) > 0.003f ? 0 : 1;
    std::printf("    %u points under the horizon without light\n", black);
    if (black > 0) s.keep("ball-at-a-wall.rgba");
    JAGE_CHECK(black == 0);
}

namespace {
// A scene of boxes, floor and sphere of metal: what share of the sky map each pixel's mirror shows is its light over that of the same frame without light cells.
struct MirrorScene : BoxScene {
    std::vector<std::array<float, 6>> walls;
    MirrorScene(std::initializer_list<std::array<float, 6>> boxes, std::array<float, 3> eye, float pitch, float fov) : BoxScene(0, boxes, eye, pitch), walls(boxes) {
        if (!ok) return;
        walls.push_back({-100, -0.2f, -100, 100, 0, 100});
        world.get<rn::Camera>(camera)->fov = fov;
        settings.debug_view = 0;
    }
    bool shares(rn::SceneClipmapTier tier, float smoothness, std::vector<float>& out) {
        rn::GpuMaterial metal;
        metal.sampler = renderer->textures().sampler();
        metal.metallic = 1;
        metal.smoothness = smoothness;
        metal.flags = rn::kSpecularHighlightsOff;
        const std::uint32_t index = renderer->materials().add("clipmap-mirror/" + std::to_string(smoothness), metal, "Lit", false, false);
        renderer->bind_material(72001, index);
        renderer->bind_material(72003, index);
        settings.scene_clipmap = rn::SceneClipmapTier::Off;
        if (!draw()) return false;
        const std::vector<float> whole = pixels;
        if (!settle_and_draw(tier)) return false;
        out.assign(std::size_t{256} * 256, 0);
        for (std::size_t i = 0; i < out.size(); ++i) {
            const float all = whole[i * 4] + whole[i * 4 + 1] + whole[i * 4 + 2];
            if (all > 0) out[i] = (pixels[i * 4] + pixels[i * 4 + 1] + pixels[i * 4 + 2]) / all;
        }
        return true;
    }
    using V = std::array<float, 3>;
    // The first box a ray meets, its distance and the axis of the face; 0 for none.
    float meets(const V& from, const V& dir, int& axis) const {
        float nearest = 0;
        for (const std::array<float, 6>& b : walls) {
            float enter = 1e-3f, leave = 1e9f;
            int face = -1;
            for (std::size_t k = 0; k < 3; ++k) {
                const float one = (b[k] - from[k]) / dir[k], two = (b[k + 3] - from[k]) / dir[k];
                if (std::min(one, two) > enter) { enter = std::min(one, two); face = static_cast<int>(k); }
                leave = std::min(leave, std::max(one, two));
            }
            if (face < 0 || enter >= leave || (nearest > 0 && enter >= nearest)) continue;
            nearest = enter;
            axis = face;
        }
        return nearest;
    }
    // A pixel's ray from the camera, never along an axis.
    V ray(std::size_t x, std::size_t y) {
        const float half = std::tan(world.get<rn::Camera>(camera)->fov * 0.0087266f), up = half * (1 - (static_cast<float>(y) + 0.5f) / 128), turn = world.get<jage::scene::Transform>(camera)->rotation.x;
        const float s = 2 * turn * std::sqrt(1 - turn * turn), c = 1 - 2 * turn * turn;
        V d = {half * ((static_cast<float>(x) + 0.5f) / 128 - 1), up * c + s, up * s - c};
        const float length = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
        for (float& v : d) v = v / length + 1e-6f;
        return d;
    }
};
}  // namespace

// Bug: where the mirrored ray was blocked the sky's share in a mirror was its diffuse share times the roughness, so a brushed metal showed its roughness map as hard streaks.
JAGE_TEST(clipmapgpu, brushed_metal_under_a_roof_has_no_streaks_where_its_mirrored_ray_is_blocked) {
    Jobs jobs;
    for (const bool closed : {false, true}) {
        MirrorScene s({{-0.24f, 2.5f, -0.24f, 4.24f, 2.74f, 3.24f}, {-0.24f, 0, -0.24f, 0, 2.5f, 3.24f}, {4, 0, -0.24f, 4.24f, 2.5f, 3.24f}, {0, 0, -0.24f, 4, 2.5f, 0}, {0, closed ? 0.0f : 40.0f, 3, 4, closed ? 2.5f : 40.1f, 3.24f}}, {2, 1.6f, 2.7f}, -0.3f, 75);
        if (!s.ok) return;
        // an even sky: no roughness blurs it, so what differs is the share
        s.world.get<rn::Environment>(s.environment)->skybox.id = 0;
        s.world.get<rn::Camera>(s.camera)->clear_color = {1, 1, 1, 1};
        const MirrorScene::V eye = {2, 1.6f, 2.7f};
        for (const rn::SceneClipmapTier tier : s.tiers()) {
            std::vector<float> rough, smooth;
            if (!s.shares(tier, 0.78f, rough) || !s.shares(tier, 0.98f, smooth)) return;
            std::uint32_t counted = 0, apart = 0;
            float most = 0, brightest = 0;
            for (std::size_t i = 0; i < rough.size(); ++i) {
                const float a = rough[i], b = smooth[i], larger = std::max(a, b);
                brightest = std::max(brightest, larger);
                int axis = 0, unused = 0;
                MirrorScene::V d = s.ray(i % 256, i / 256), at;
                const float away = s.meets(eye, d, axis);
                for (std::size_t k = 0; k < 3; ++k) at[k] = eye[k] + d[k] * away;
                d[static_cast<std::size_t>(axis)] *= -1;
                if (larger < 0.03f || d[1] < 0 || s.meets(at, d, unused) <= 0) continue;
                ++counted;
                const float by = std::fabs(a - b) / larger;
                apart += by > 0.1f ? 1 : 0;
                most = std::max(most, by);
            }
            const std::string name(rn::scene_clipmap_tier_name(tier));
            std::printf("    %s, %s tier: largest share %.4f; mirrored ray blocked at %u points over 0.03, at %u smoothness 0.78 and 0.98 lie a tenth apart, at most %.3f\n", closed ? "closed room" : "open side", name.c_str(), static_cast<double>(brightest), counted, apart, static_cast<double>(most));
            if (closed) JAGE_CHECK(brightest < 0.002f);
            else JAGE_CHECK(counted > 5000 && apart * 100 < counted);
        }
    }
}

// Bug: smooth ground under the open sky mirrored 0.5 to 0.7 of it at low angles inside the light cells and all of it behind them, with a line between.
JAGE_TEST(clipmapgpu, smooth_ground_mirrors_the_whole_open_sky_inside_the_light_cells_and_behind_them) {
    Jobs jobs;
    MirrorScene s({}, {0, 1.7f, 0}, -0.0436f, 10);
    if (!s.ok) return;
    for (const rn::SceneClipmapTier tier : s.tiers()) {
        std::vector<float> share;
        if (!s.shares(tier, 0.95f, share)) return;
        std::uint32_t rows = 0;
        float least = 2, most = 0;
        for (std::size_t y = 0; y < 256; ++y) {
            const MirrorScene::V d = s.ray(128, y);
            const float away = d[1] < 0 ? 1.7f * std::sqrt(1 - d[1] * d[1]) / -d[1] : 0;
            if (away < 25 || away > 80) continue;
            float row = 0;
            for (std::size_t x = 0; x < 256; ++x) row += share[y * 256 + x] / 256;
            ++rows;
            least = std::min(least, row);
            most = std::max(most, row);
        }
        std::printf("    %s tier: %u rows from 25 to 80 m away show %.4f to %.4f of the sky\n", std::string(rn::scene_clipmap_tier_name(tier)).c_str(), rows, static_cast<double>(least), static_cast<double>(most));
        JAGE_CHECK(rows > 50 && least > 0.97f && most < 1.03f);
    }
}

// Bug: under the horizon the sky map shows the ground, which the sky's share took away, so the lower half of a metal ball was nearly black.
JAGE_TEST(clipmapgpu, the_lower_half_of_a_metal_ball_mirrors_the_ground_in_the_air_and_at_rest) {
    Jobs jobs;
    for (const float up : {40.0f, 0.0f}) {
        MirrorScene s({}, {0, up + 0.75f, 5}, 0, 50);
        if (!s.ok) return;
        s.world.get<jage::scene::Transform>(s.sphere)->position = {0, up + 0.75f, 0};
        for (const rn::SceneClipmapTier tier : s.tiers()) {
            std::vector<float> share;
            if (!s.shares(tier, 0.95f, share)) return;
            std::uint32_t counted = 0, off = 0;
            float least = 2;
            for (std::size_t i = 0; i < share.size(); ++i) {
                // the ball is at the origin here: where the pixel's ray meets it and where the mirrored one goes
                const MirrorScene::V d = s.ray(i % 256, i / 256);
                const float along = -5 * d[2], inside = along * along - 25 + 0.5625f;
                if (inside < 0.02f) continue;
                const float away = along - std::sqrt(inside), x = d[0] * away / 0.75f, y = d[1] * away / 0.75f, z = (5 + d[2] * away) / 0.75f;
                const float down = d[1] - 2 * y * (d[0] * x + d[1] * y + d[2] * z);
                // at rest what lies close to where it touches the ground is in its own shade
                if (down > 0 || (up == 0 && (down < -0.7f || y < -0.45f))) continue;
                ++counted;
                off += std::fabs(share[i] - 1) > 0.1f ? 1 : 0;
                least = std::min(least, share[i]);
            }
            std::printf("    %.0f m up, %s tier: %u points mirror the ground, %u a tenth off the map's, least %.4f\n", static_cast<double>(up), std::string(rn::scene_clipmap_tier_name(tier)).c_str(), counted, off, static_cast<double>(least));
            JAGE_CHECK(counted > 1000 && off == 0);
        }
    }
}

// Bug: what the light cells found in the way of a mirrored ray gave it no light, so metal under a roof mirrored a light wall as black.
JAGE_TEST(clipmapgpu, metal_under_a_roof_shows_the_light_of_the_wall_it_mirrors) {
    Jobs jobs;
    constexpr MirrorScene::V kEye = {2, 1.6f, 2.7f};
    constexpr std::array<float, 6> kPlate = {0, 0.5f, 0.1f, 0.03f, 2.2f, 1.8f};
    std::array<float, 2> open_wall = {};
    for (const bool closed : {false, true}) {
        MirrorScene s({{-0.24f, 2.5f, -0.24f, 4.24f, 2.74f, 3.24f}, {-0.24f, 0, -0.24f, 0, 2.5f, 3.24f}, {4, 0, -0.24f, 4.24f, 2.5f, 3.24f}, {0, 0, -0.24f, 4, 2.5f, 0}, {0, closed ? 0.0f : 40.0f, 3, 4, closed ? 2.5f : 40.1f, 3.24f}}, kEye, 0, 110);
        if (!s.ok) return;
        rn::GpuMaterial metal;
        metal.sampler = s.renderer->textures().sampler();
        metal.metallic = 1;
        metal.smoothness = 0.9f;
        metal.flags = rn::kSpecularHighlightsOff;
        s.renderer->bind_material(72005, s.renderer->materials().add("clipmap-plate/metal", metal, "Lit", false, false));
        const jage::ecs::Entity plate = s.world.create<jage::scene::Transform, rn::MeshRenderer>();
        jage::scene::Transform* placed = s.world.get<jage::scene::Transform>(plate);
        placed->position = {(kPlate[0] + kPlate[3]) / 2, (kPlate[1] + kPlate[4]) / 2, (kPlate[2] + kPlate[5]) / 2};
        placed->scale = {kPlate[3] - kPlate[0], kPlate[4] - kPlate[1], kPlate[5] - kPlate[2]};
        rn::MeshRenderer* drawn = s.world.get<rn::MeshRenderer>(plate);
        drawn->mesh.id = 72002;
        drawn->material.id = 72005;
        s.walls.push_back(kPlate);
        const float focal = 128 / std::tan(s.world.get<rn::Camera>(s.camera)->fov * 0.0087266f);
        for (std::size_t t = 0; t < s.tiers().size(); ++t) {
            const rn::SceneClipmapTier tier = s.tiers()[t];
            if (!s.settle_and_draw(tier)) return;
            // the plate's pixels whose mirrored ray meets the back wall, and that wall's light where the picture shows the place
            float metal_light = 0, wall_light = 0, brightest = 0;
            std::vector<float> parts;
            for (std::size_t i = 0; i < std::size_t{256} * 256; ++i) {
                MirrorScene::V d = s.ray(i % 256, i / 256), at, hit;
                int axis = 0;
                const float away = s.meets(kEye, d, axis);
                for (std::size_t k = 0; k < 3; ++k) at[k] = kEye[k] + d[k] * away;
                if (axis != 0 || at[0] > 0.1f || at[1] < kPlate[1] || at[1] > kPlate[4] || at[2] < kPlate[2] || at[2] > kPlate[5]) continue;
                d[0] *= -1;
                const float on = s.meets(at, d, axis);
                if (on <= 0 || axis != 2) continue;
                for (std::size_t k = 0; k < 3; ++k) hit[k] = at[k] + d[k] * on;
                const float ahead = focal / (kEye[2] - hit[2]), x = 127.5f + (hit[0] - kEye[0]) * ahead, y = 127.5f - (hit[1] - kEye[1]) * ahead;
                if (hit[2] > 0.01f || x < 1 || y < 1 || x > 254 || y > 254) continue;
                const float wall = s.value(static_cast<std::size_t>(y + 0.5f) * 256 + static_cast<std::size_t>(x + 0.5f)), plate_light = s.value(i);
                metal_light += plate_light;
                wall_light += wall;
                brightest = std::max(brightest, plate_light);
                parts.push_back(plate_light / std::max(wall, 1e-9f));
            }
            JAGE_CHECK(parts.size() > 2000);
            if (parts.size() <= 2000) continue;
            std::sort(parts.begin(), parts.end());
            const float count = static_cast<float>(parts.size()), mean = metal_light / std::max(wall_light, 1e-9f), darkest = parts[parts.size() / 10];
            const std::string name(rn::scene_clipmap_tier_name(tier));
            std::printf("    %s, %s tier: the wall %.5f, the metal that mirrors it %.5f at %zu points, %.3f of it, a tenth of them under %.3f and a tenth over %.3f, brightest %.5f\n", closed ? "closed room" : "open side", name.c_str(), static_cast<double>(wall_light / count),
                        static_cast<double>(metal_light / count), parts.size(), static_cast<double>(mean), static_cast<double>(darkest), static_cast<double>(parts[parts.size() * 9 / 10]), static_cast<double>(brightest));
            if (closed) JAGE_CHECK(brightest < 0.01f * open_wall[t]);
            else {
                open_wall[t] = wall_light / count;
                JAGE_CHECK(mean > 1.0f / 3 && mean < 1.5f && darkest > 0.2f);
            }
        }
    }
}

// Bug: at the foot of a thin wall the ground had black ovals with hard edges, where one dark cell behind the wall decided for all.
JAGE_TEST(clipmapgpu, the_ground_at_the_foot_of_a_thin_wall_has_no_hard_edge_along_it) {
    Jobs jobs;
    Harness h(rn::ClipmapSceneKind::ThinWalls, rn::SceneClipmapTier::Low, 256, 128);
    if (!jage::test::require_graphics_device(h.dev, "scene clipmap")) return;
    if (rn::refusal_test::skips(*h.dev, "gi.scene_clipmap")) return;
    JAGE_CHECK(h.ok);
    if (!h.ok) return;
    constexpr float kPitch = 0.3f, kFocal = 64 / 0.0875f;  // fov 10
    const float eye[3] = {-2.5f, 2.9f, 12.0f};
    jage::scene::Transform* view = h.world.get<jage::scene::Transform>(h.scene.camera);
    view->position = {eye[0], eye[1], eye[2]};
    view->rotation = {-std::sin(kPitch / 2), 0, 0, std::cos(kPitch / 2)};
    rn::Camera* camera = h.world.get<rn::Camera>(h.scene.camera);
    camera->fov = 10;
    camera->post_processing = false;
    h.settings.debug_view = 15;
    JAGE_CHECK(h.settle() && draw_until_faded_in(*h.renderer, h.world, h.settings, h.error));
    std::vector<float> pixels;
    h.world.advance_tick();
    JAGE_CHECK(h.renderer->render_to_float(h.world, h.settings, pixels, h.error) && pixels.size() == std::size_t{256} * 128 * 4);
    // the ground from the face of the 6 cm wall at z 2.06 to 1.2 m in front of it
    const auto on_ground = [&](std::uint32_t x, std::uint32_t y) {
        const float right = (static_cast<float>(x) - 127.5f) / kFocal, up = (63.5f - static_cast<float>(y)) / kFocal;
        const float dy = up * std::cos(kPitch) - std::sin(kPitch), dz = -up * std::sin(kPitch) - std::cos(kPitch), t = -eye[1] / dy, z = eye[2] + t * dz;
        return z > 2.1f && z < 3.3f && std::fabs(t * right) < 1.9f;
    };
    float worst = 0;
    std::uint32_t count = 0, at_x = 0, at_y = 0;
    for (std::uint32_t y = 0; y < 128; ++y)
        for (std::uint32_t x = 0; x < 255; ++x) {
            if (!on_ground(x, y) || !on_ground(x + 1, y)) continue;
            ++count;
            const std::size_t i = (static_cast<std::size_t>(y) * 256 + x) * 4;
            const float step = std::fabs(pixels[i + 4] - pixels[i]);
            if (step > worst) { worst = step; at_x = x; at_y = y; }
        }
    std::printf("    %u pixels of ground; largest step along the wall %.5f at %u,%u\n", count, static_cast<double>(worst), at_x, at_y);
    JAGE_CHECK(count > 2000 && worst < 0.1f);
}

// Bug: a turned box that moves showed an upright strip of open sky on its flat side where only the coarsest level answers: every trace origin there lay inside it.
JAGE_TEST(clipmapgpu, a_moving_box_turned_by_45_degrees_has_no_bright_strip_on_its_side_in_the_coarsest_level) {
    Jobs jobs;
    SphereScene s(1, 400);
    if (!s.ok) return;
    s.renderer->bind_mesh(72000, s.renderer->meshes().add_primitive("clipmap-box/box", rn::make_cube(1.5f)));
    const auto value = [&](std::uint32_t x, std::uint32_t y, std::size_t channel = 0) { return s.pixels[(static_cast<std::size_t>(y) * 256 + x) * 4 + channel]; };
    for (const rn::SceneClipmapTier tier : s.tiers()) {
        const std::string name(rn::scene_clipmap_tier_name(tier));
        // the camera looks straight at the side that faces +x +z from where the level before the coarsest ends; the side is 192 pixels wide and high
        const float away = static_cast<float>(rn::scene_clipmap_tier_params(tier).voxels / 4 - 4);
        const double distance = static_cast<double>(away) * 1.4142135623730951 - 0.75;
        jage::scene::Transform* eye = s.world.get<jage::scene::Transform>(s.camera);
        eye->position = {away, 0.75f, away};
        eye->rotation = rn::quat_from_euler_degrees(0, 45, 0);
        s.world.get<rn::Camera>(s.camera)->fov = static_cast<float>(std::atan(1.0 / distance) * 360.0 / 3.14159265358979323846);
        const auto draw = [&](const jage::schema::Vec3& at, float yaw, std::uint32_t debug_view) {
            jage::scene::Transform* box = s.world.get<jage::scene::Transform>(s.sphere);
            box->position = at;
            box->rotation = rn::quat_from_euler_degrees(0, yaw, 0);
            s.settings.debug_view = debug_view;
            return s.draw();
        };
        const auto side = [&](const char* when) {
            float least = 1e9f, most = 0, step = 0;
            for (std::uint32_t y = 36; y < 220; ++y) for (std::uint32_t x = 36; x < 220; ++x) {
                const float v = value(x, y);
                least = std::min(least, v);
                most = std::max(most, v);
                step = std::max({step, std::fabs(value(x + 1, y) - v), std::fabs(value(x, y + 1) - v)});
            }
            std::printf("    %s tier, %s: the side sees %.4f to %.4f of the sky, the largest step between two pixels is %.4f\n", name.c_str(), when, static_cast<double>(least),
                        static_cast<double>(most), static_cast<double>(step));
            if (step >= 0.02f || most >= 0.65f) s.keep(std::string("box-") + when + "-" + name + ".rgba");
            return std::array<float, 3>{least, most, step};
        };
        s.settings.scene_clipmap = tier;
        s.settings.debug_view = 15;
        s.world.get<jage::scene::Transform>(s.sphere)->position = {150, 0.75f, 150};
        std::uint32_t frames = 0;
        JAGE_CHECK(rn::settle_clipmap(*s.renderer, s.world, s.settings, 3600, frames, s.error));
        // the box arrives and is in no voxel: its side sees half the sky, the open ground before it all of it
        JAGE_CHECK(draw({0, 0.75f, 0}, 45, 15));
        const std::array<float, 3> arrived = side("arrived");
        JAGE_CHECK(arrived[0] > 0.4f && arrived[1] < 0.65f && arrived[2] < 0.02f);
        float ground = 1;
        for (std::uint32_t x = 0; x < 256; ++x) ground = std::min(ground, value(x, 250));
        // it turns on, a hair to and fro, while the cells take its shade
        for (int k = 0; k < 40; ++k) JAGE_CHECK(draw({0, 0.75f, 0}, (k & 1) != 0 ? 45.0f : 45.2f, 15));
        JAGE_CHECK(s.renderer->scene_clipmap()->stats().dynamic_sources == 1);
        JAGE_CHECK(side("turning")[2] < 0.02f);
        // debug view 16 shows the coarsest level's colour there
        JAGE_CHECK(draw({0, 0.75f, 0}, 45, 16));
        JAGE_CHECK(value(128, 128, 0) > 0.95f && value(128, 128, 1) > 0.85f && value(128, 128, 2) < 0.35f);
        // past every level the side sees the open sky
        JAGE_CHECK(draw({-4 * away, 0.75f, -4 * away}, 45, 15));
        float past = 1;
        for (std::uint32_t y = 124; y < 132; ++y) for (std::uint32_t x = 124; x < 132; ++x) past = std::min(past, value(x, y));
        std::printf("    %s tier: the ground before it sees %.4f of the sky, a box past every level %.4f\n", name.c_str(), static_cast<double>(ground), static_cast<double>(past));
        JAGE_CHECK(ground > 0.95f && past > 0.999f);
    }
}

namespace {
// A hollow closed shell 5 m wide, 4 m high and 1.5 m deep on y = 0; its +z face is masonry: stones of 40 x 25 cm set up to 5 cm deep.
jage::assets::MeshPrimitive masonry_shell() {
    constexpr int kW = 100, kH = 80;
    constexpr float kStep = 0.05f;
    const auto depth = [](float x, float y) {
        const auto stone = [](int column, int row) {
            const std::uint32_t h = (static_cast<std::uint32_t>(column + 64) * 73856093u) ^ (static_cast<std::uint32_t>(row + 64) * 19349663u);
            return -0.05f * static_cast<float>((h >> 5) % 8u) / 7.0f;
        };
        const float u = x / 0.4f, v = y / 0.25f, fu = std::floor(u), fv = std::floor(v);
        const float a = std::clamp((u - fu) * 4.0f, 0.0f, 1.0f), b = std::clamp((v - fv) * 3.0f, 0.0f, 1.0f);
        const int c = static_cast<int>(fu), r = static_cast<int>(fv);
        return std::lerp(std::lerp(stone(c - 1, r - 1), stone(c, r - 1), a), std::lerp(stone(c - 1, r), stone(c, r), a), b);
    };
    jage::assets::MeshPrimitive m;
    const auto vertex = [&m](float x, float y, float z, float nx, float ny, float nz) {
        m.positions.push_back({x, y, z});
        m.normals.push_back({nx, ny, nz});
        m.tangents.push_back({1, 0, 0, 1});
        m.uv0.push_back({x, y});
        return static_cast<std::uint32_t>(m.positions.size() - 1);
    };
    const auto quad = [&m](std::uint32_t a, std::uint32_t b, std::uint32_t c, std::uint32_t d) {
        for (const std::uint32_t i : {a, b, c, a, c, d}) m.indices.push_back(i);
    };
    for (int j = 0; j <= kH; ++j)
        for (int i = 0; i <= kW; ++i) {
            const float x = (static_cast<float>(i) - kW * 0.5f) * kStep, y = static_cast<float>(j) * kStep, e = kStep * 0.5f;
            const float dx = (depth(x + e, y) - depth(x - e, y)) / kStep, dy = (depth(x, y + e) - depth(x, y - e)) / kStep, l = std::sqrt(dx * dx + dy * dy + 1.0f);
            vertex(x, y, depth(x, y), -dx / l, -dy / l, 1.0f / l);
        }
    const auto at = [](int i, int j) { return static_cast<std::uint32_t>(j * (kW + 1) + i); };
    for (int j = 0; j < kH; ++j) for (int i = 0; i < kW; ++i) quad(at(i, j), at(i + 1, j), at(i + 1, j + 1), at(i, j + 1));
    // the other five faces close the shell from the masonry's rim to the plane z = -1.5
    const auto side = [&](int i0, int j0, int i1, int j1, float nx, float ny) {
        std::uint32_t q[4];
        const jage::assets::Vec3 a = m.positions[at(i0, j0)], b = m.positions[at(i1, j1)];
        q[0] = vertex(a.x, a.y, a.z, nx, ny, 0); q[1] = vertex(a.x, a.y, -1.5f, nx, ny, 0);
        q[2] = vertex(b.x, b.y, -1.5f, nx, ny, 0); q[3] = vertex(b.x, b.y, b.z, nx, ny, 0);
        quad(q[0], q[1], q[2], q[3]);
    };
    for (int i = 0; i < kW; ++i) { side(i, 0, i + 1, 0, 0, -1); side(i + 1, kH, i, kH, 0, 1); }
    for (int j = 0; j < kH; ++j) { side(0, j + 1, 0, j, -1, 0); side(kW, j, kW, j + 1, 1, 0); }
    const std::uint32_t b0 = vertex(-2.5f, 0, -1.5f, 0, 0, -1), b1 = vertex(-2.5f, 4, -1.5f, 0, 0, -1), b2 = vertex(2.5f, 4, -1.5f, 0, 0, -1), b3 = vertex(2.5f, 0, -1.5f, 0, 0, -1);
    quad(b0, b1, b2, b3);
    m.bounds_min = {-2.5f, 0, -1.5f};
    m.bounds_max = {2.5f, 4, 0};
    return m;
}
}  // namespace

// Bug: where the face crosses a cell, the cell's trace origin lies in the closed shell behind it, and the face read that cell's zero.
JAGE_TEST(clipmapgpu, a_leaning_masonry_shell_under_an_open_sky_has_no_dark_band_at_any_depth_in_a_cell) {
    Jobs jobs;
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("clipmap-masonry", true);
    if (!jage::test::require_graphics_device(dev, "scene clipmap masonry")) return;
    if (rn::refusal_test::skips(*dev, "gi.scene_clipmap")) return;
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    rn::link_renderer_components();
    jage::scene::link_builtin_components();
    rn::GpuMaterial surface;
    surface.sampler = renderer.textures().sampler();
    const std::uint32_t material = renderer.materials().add("clipmap-masonry/lit", surface, "Lit", false, false);
    // the same masonry under a normal map whose 12.5 cm squares tilt 40 degrees to every side
    std::vector<std::uint8_t> tilts;
    for (int y = 0; y < 64; ++y) for (int x = 0; x < 64; ++x) {
        const int side = (x / 8 + 2 * (y / 8)) % 4;
        const int dx = side == 0 ? 82 : side == 1 ? -82 : 0, dy = side == 2 ? 82 : side == 3 ? -82 : 0;
        for (const int c : {128 + dx, 128 + dy, 225, 255}) tilts.push_back(static_cast<std::uint8_t>(c));
    }
    surface.bump_map = renderer.textures().add_rgba8("clipmap-masonry/tilts", 64, 64, tilts, false);
    surface.bump_sampler = surface.sampler;
    surface.normal_scale = 1;
    const std::uint32_t mapped_material = renderer.materials().add("clipmap-masonry/mapped", surface, "Lit", false, false);
    const std::uint32_t mesh = renderer.meshes().add_primitive("clipmap-masonry/shell", masonry_shell());

    jage::ecs::World world;
    const jage::ecs::Entity wall = world.create<jage::scene::Transform, rn::MeshRenderer>();
    rn::MeshRenderer* drawn = world.get<rn::MeshRenderer>(wall);
    drawn->mesh.id = 72100;
    drawn->material.id = 72101;
    renderer.bind_mesh(drawn->mesh.id, mesh);
    renderer.bind_material(drawn->material.id, material);
    const jage::ecs::Entity environment = world.create<rn::Environment>();
    rn::Environment* env = world.get<rn::Environment>(environment);
    env->dynamic_gi = true;
    env->skybox.id = 72104;
    renderer.bind_skybox(env->skybox.id, rn::default_sky());
    const jage::ecs::Entity camera = world.create<jage::scene::Transform, rn::Camera>();
    world.get<jage::scene::Transform>(camera)->position = {0, 2, 3};
    rn::Camera* view = world.get<rn::Camera>(camera);
    view->fov = 50;
    view->msaa = 1;
    view->main = true;
    view->post_processing = false;
    view->exposure_mode = rn::ExposureMode::Fixed;

    // every pixel of the frame lies on the masonry
    rn::RenderSettings settings = rn::test_scene_settings();
    settings.width = settings.height = 192;
    settings.msaa = 1;
    settings.post = false;
    settings.shadows = false;
    settings.debug_view = 15;
    const bool metal = dev->capabilities().backend == jage::rhi::Backend::Metal;
    const double cell = rn::scene_clipmap_voxel_size(0) * rn::kClipmapCell;
    for (const rn::SceneClipmapTier tier : {rn::SceneClipmapTier::Low, rn::SceneClipmapTier::High}) {
        if (!metal && tier != rn::SceneClipmapTier::Low) continue;
        settings.scene_clipmap = tier;
        struct Case { float lean; bool mapped; };
        for (const auto& [lean, mapped] : {Case{1, false}, Case{2, false}, Case{3, false}, Case{2, true}}) {
            if (!metal && lean != 2.0f) continue;
            renderer.bind_material(drawn->material.id, mapped ? mapped_material : material);
            float darkest = 1;
            std::uint32_t dark = 0;
            for (int k = 0; k < 10; ++k) {
                jage::scene::Transform* t = world.get<jage::scene::Transform>(wall);
                t->position = {0, 0, static_cast<float>(cell * k / 10.0)};
                t->rotation = rn::quat_from_euler_degrees(-lean, 0, 0);
                world.advance_tick();
                std::uint32_t frames = 0;
                JAGE_CHECK(rn::settle_clipmap(renderer, world, settings, 1800, frames, error));
                std::vector<float> pixels;
                world.advance_tick();
                JAGE_CHECK(renderer.render_to_float(world, settings, pixels, error) && pixels.size() == std::size_t{192} * 192 * 4);
                for (std::size_t i = 0; i < pixels.size(); i += 4) {
                    darkest = std::min(darkest, pixels[i]);
                    dark += pixels[i] < 0.5f ? 1u : 0u;
                }
            }
            std::printf("    %s tier, face leaning %.0f degrees%s: darkest visibility %.4f, %u pixels below 0.5 over 10 depths\n",
                        tier == rn::SceneClipmapTier::High ? "high" : "low", static_cast<double>(lean), mapped ? " under the normal map" : "", static_cast<double>(darkest), dark);
            JAGE_CHECK(darkest > 0.5f);
        }
    }
}

namespace {
// A hollow closed wall 5 m wide, 3 m high and 1.5 m deep with a window recess half a metre deep in its +z face, and three hollow crenels on its top.
jage::assets::MeshPrimitive crenel_wall() {
    jage::assets::MeshPrimitive m;
    using Point = std::array<float, 3>;
    // a rectangle spanned from `o` by two edges, wound towards `n`
    const auto face = [&m](const Point& o, const Point& u, const Point& v, const Point& n) {
        const float along = (u[1] * v[2] - u[2] * v[1]) * n[0] + (u[2] * v[0] - u[0] * v[2]) * n[1] + (u[0] * v[1] - u[1] * v[0]) * n[2];
        const std::uint32_t first = static_cast<std::uint32_t>(m.positions.size());
        for (const auto& [a, b] : {std::array{0.0f, 0.0f}, std::array{1.0f, 0.0f}, std::array{1.0f, 1.0f}, std::array{0.0f, 1.0f}}) {
            m.positions.push_back({o[0] + a * u[0] + b * v[0], o[1] + a * u[1] + b * v[1], o[2] + a * u[2] + b * v[2]});
            m.normals.push_back({n[0], n[1], n[2]});
            m.tangents.push_back({1, 0, 0, 1});
            m.uv0.push_back({a, b});
        }
        for (const std::uint32_t i : along > 0 ? std::array{0u, 1u, 2u, 0u, 2u, 3u} : std::array{0u, 2u, 1u, 0u, 3u, 2u}) m.indices.push_back(first + i);
    };
    const auto shell = [&face](const Point& lo, const Point& hi, bool front) {
        const float x = hi[0] - lo[0], y = hi[1] - lo[1], z = hi[2] - lo[2];
        face(lo, {0, y, 0}, {0, 0, z}, {-1, 0, 0}); face({hi[0], lo[1], lo[2]}, {0, y, 0}, {0, 0, z}, {1, 0, 0});
        face(lo, {x, 0, 0}, {0, 0, z}, {0, -1, 0}); face({lo[0], hi[1], lo[2]}, {x, 0, 0}, {0, 0, z}, {0, 1, 0});
        face(lo, {x, 0, 0}, {0, y, 0}, {0, 0, -1});
        if (front) face({lo[0], lo[1], hi[2]}, {x, 0, 0}, {0, y, 0}, {0, 0, 1});
    };
    shell({-2.5f, 0, -1.5f}, {2.5f, 3, 0}, false);
    face({-2.5f, 0, 0}, {2, 0, 0}, {0, 3, 0}, {0, 0, 1}); face({0.5f, 0, 0}, {2, 0, 0}, {0, 3, 0}, {0, 0, 1});
    face({-0.5f, 0, 0}, {1, 0, 0}, {0, 1, 0}, {0, 0, 1}); face({-0.5f, 2.25f, 0}, {1, 0, 0}, {0, 0.75f, 0}, {0, 0, 1});
    face({-0.5f, 1, -0.5f}, {1, 0, 0}, {0, 1.25f, 0}, {0, 0, 1});
    face({-0.5f, 1, -0.5f}, {0, 1.25f, 0}, {0, 0, 0.5f}, {1, 0, 0}); face({0.5f, 1, -0.5f}, {0, 1.25f, 0}, {0, 0, 0.5f}, {-1, 0, 0});
    face({-0.5f, 1, -0.5f}, {1, 0, 0}, {0, 0, 0.5f}, {0, 1, 0}); face({-0.5f, 2.25f, -0.5f}, {1, 0, 0}, {0, 0, 0.5f}, {0, -1, 0});
    for (const float x : {-1.75f, 0.0f, 1.75f}) shell({x - 0.45f, 2.95f, -1.0f}, {x + 0.45f, 3.9f, -0.1f}, true);
    m.bounds_min = {-2.5f, 0, -1.5f};
    m.bounds_max = {2.5f, 3.9f, 0};
    return m;
}
// the first triangle a ray meets, and its distance; -1 when it meets none
int first_triangle(const std::vector<std::array<jage::schema::Vec3, 3>>& triangles, const std::array<double, 3>& o, const std::array<double, 3>& d, double& distance) {
    using V = std::array<double, 3>;
    const auto cross = [](const V& a, const V& b) { return V{a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]}; };
    const auto dot = [](const V& a, const V& b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; };
    const auto sub = [](const jage::schema::Vec3& a, const V& b) { return V{static_cast<double>(a.x) - b[0], static_cast<double>(a.y) - b[1], static_cast<double>(a.z) - b[2]}; };
    int found = -1;
    distance = 1e30;
    for (std::size_t i = 0; i < triangles.size(); ++i) {
        const V a = sub(triangles[i][0], o), e = sub(triangles[i][1], o), f = sub(triangles[i][2], o);
        const V u = {e[0] - a[0], e[1] - a[1], e[2] - a[2]}, v = {f[0] - a[0], f[1] - a[1], f[2] - a[2]}, p = cross(d, v);
        const double det = dot(u, p);
        if (std::fabs(det) < 1e-12) continue;
        const V t = {-a[0], -a[1], -a[2]}, q = cross(t, u);
        const double b = dot(t, p) / det, c = dot(d, q) / det, at = dot(v, q) / det;
        if (b < 0 || c < 0 || b + c > 1 || at <= 0 || at >= distance) continue;
        distance = at;
        found = static_cast<int>(i);
    }
    return found;
}
}  // namespace

// Bug: a trace origin inside the hollow wall or a crenel gave the recess's reveal and the crenels' sides its zero sky, black on levels whose cells are wide against the part.
JAGE_TEST(clipmapgpu, the_reveal_of_a_window_and_the_sides_of_crenels_on_a_hollow_wall_see_their_share_of_the_sky_on_every_level) {
    Jobs jobs;
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("clipmap-crenels", true);
    if (!jage::test::require_graphics_device(dev, "scene clipmap crenels")) return;
    if (rn::refusal_test::skips(*dev, "gi.scene_clipmap")) return;
    rn::Renderer renderer(*dev);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    rn::link_renderer_components();
    jage::scene::link_builtin_components();
    rn::GpuMaterial surface;
    surface.sampler = renderer.textures().sampler();
    const std::uint32_t material = renderer.materials().add("clipmap-crenels/lit", surface, "Lit", false, false);
    const jage::assets::MeshPrimitive shape = crenel_wall();
    const std::uint32_t mesh = renderer.meshes().add_primitive("clipmap-crenels/wall", shape);
    jage::ecs::World world;
    const jage::ecs::Entity wall = world.create<jage::scene::Transform, rn::MeshRenderer>();
    rn::MeshRenderer* drawn = world.get<rn::MeshRenderer>(wall);
    drawn->mesh.id = 72200;
    drawn->material.id = 72201;
    renderer.bind_mesh(drawn->mesh.id, mesh);
    renderer.bind_material(drawn->material.id, material);
    const jage::ecs::Entity environment = world.create<rn::Environment>();
    rn::Environment* env = world.get<rn::Environment>(environment);
    env->dynamic_gi = true;
    env->skybox.id = 72204;
    renderer.bind_skybox(env->skybox.id, rn::default_sky());
    const jage::ecs::Entity camera = world.create<jage::scene::Transform, rn::Camera>();
    rn::Camera* view = world.get<rn::Camera>(camera);
    view->fov = 50;
    view->msaa = 1;
    view->main = true;
    view->post_processing = false;
    view->exposure_mode = rn::ExposureMode::Fixed;
    constexpr std::uint32_t kSize = 160;
    rn::RenderSettings settings = rn::test_scene_settings();
    settings.width = settings.height = kSize;
    settings.msaa = 1;
    settings.post = false;
    settings.shadows = false;
    settings.debug_view = 15;
    const bool metal = dev->capabilities().backend == jage::rhi::Backend::Metal;
    settings.scene_clipmap = metal ? rn::SceneClipmapTier::High : rn::SceneClipmapTier::Low;
    // level 0 of tier low ends 2.5 m from the camera, so there it stands close to the window and then to a crenel
    using Eye = std::array<float, 3>;
    const std::vector<Eye> eyes = metal ? std::vector<Eye>{{3.2f, 4.2f, 4.2f}} : std::vector<Eye>{{0.5f, 2.0f, 1.1f}, {1.45f, 4.3f, 0.75f}};
    for (std::uint32_t level = 0; level < (metal ? 4u : 1u); ++level) for (const Eye& from : eyes) {
        // the scene and the camera's distance grow with the level's cell, so that level answers
        const float scale = static_cast<float>(1u << level);
        const double cell = rn::scene_clipmap_voxel_size(level) * rn::kClipmapCell;
        jage::scene::Transform* eye = world.get<jage::scene::Transform>(camera);
        eye->position = {from[0] * scale, from[1] * scale, from[2] * scale};
        eye->rotation = rn::quat_from_euler_degrees(-18, 35, 0);
        const rn::Mat4 turn = rn::Mat4::trs({0, 0, 0}, eye->rotation, {1, 1, 1});
        double error_sum = 0, brightest_over = 0;
        std::uint32_t points = 0, dark = 0;
        for (int k = 0; k < 4; ++k) {
            jage::scene::Transform* t = world.get<jage::scene::Transform>(wall);
            const float shift = static_cast<float>(cell * k / 4.0);
            t->position = {shift, shift, shift};
            t->scale = {scale, scale, scale};
            const rn::Mat4 to_world = rn::Mat4::trs(t->position, t->rotation, t->scale);
            std::vector<std::array<jage::schema::Vec3, 3>> triangles(shape.indices.size() / 3);
            for (std::size_t i = 0; i < shape.indices.size(); ++i) {
                const auto& v = shape.positions[shape.indices[i]];
                triangles[i / 3][i % 3] = to_world.transform_point({v.x, v.y, v.z});
            }
            world.advance_tick();
            std::uint32_t frames = 0;
            JAGE_CHECK(rn::settle_clipmap(renderer, world, settings, 1800, frames, error));
            std::vector<float> pixels;
            world.advance_tick();
            JAGE_CHECK(renderer.render_to_float(world, settings, pixels, error) && pixels.size() == std::size_t{kSize} * kSize * 4);
            const auto directions = rn::clipmap_cosine_directions({1, 0, 0}, 256);
            const double half = std::tan(25.0 * 3.14159265358979 / 180.0);
            for (std::uint32_t y = 1; y < kSize; y += 2) for (std::uint32_t x = 1; x < kSize; x += 2) {
                const float u = static_cast<float>(((x + 0.5) / kSize * 2 - 1) * half), v = static_cast<float>((1 - (y + 0.5) / kSize * 2) * half);
                const jage::schema::Vec3 d = turn.transform_point({u, v, -1});
                const std::array<double, 3> o = {static_cast<double>(eye->position.x), static_cast<double>(eye->position.y), static_cast<double>(eye->position.z)}, dir = {static_cast<double>(d.x), static_cast<double>(d.y), static_cast<double>(d.z)};
                double at = 0;
                const int hit = first_triangle(triangles, o, dir, at);
                // the faces towards +x but the wall's own end: the recess's reveal and the crenels' sides
                if (hit < 0 || shape.normals[shape.indices[static_cast<std::size_t>(hit) * 3]].x < 0.5f || triangles[static_cast<std::size_t>(hit)][0].x > 2.4f * scale + shift) continue;
                const std::array<double, 3> point = {o[0] + dir[0] * at + 1e-4 * static_cast<double>(scale), o[1] + dir[1] * at, o[2] + dir[2] * at};
                std::uint32_t open = 0;
                double unused = 0;
                for (const auto& r : directions) open += first_triangle(triangles, point, {static_cast<double>(r[0]), static_cast<double>(r[1]), static_cast<double>(r[2])}, unused) < 0 ? 1u : 0u;
                const double truth = static_cast<double>(open) / static_cast<double>(directions.size());
                const double shown = static_cast<double>(pixels[(std::size_t{y} * kSize + x) * 4]);
                error_sum += std::fabs(shown - truth);
                brightest_over = std::max(brightest_over, shown - truth);
                ++points;
                if (shown < truth * 0.5) ++dark;
            }
        }
        std::printf("    level %u from %.2f, %.2f, %.2f: %u points, mean error %.4f, at most %.4f too bright, %u darker than half their share\n", level,
                    static_cast<double>(from[0]), static_cast<double>(from[1]), static_cast<double>(from[2]), points, points > 0 ? error_sum / points : 0.0, brightest_over, dark);
        JAGE_CHECK(points > 400 && error_sum <= 0.15 * points && dark * 50 <= points);
    }
}

namespace {
namespace scn = jage::scene;
// The mean of debug view 17's pixels around a surface point with a level normal: the camera `back` metres before it, post processing off.
float cell_light(Harness& h, const std::array<float, 3>& point, const std::array<float, 3>& normal, float back = 2.0f) {
    rn::RenderSettings s = h.settings;
    s.debug_view = rn::kClipmapLightDebugView;
    s.gi_bounce = rn::GiBounce::Pixel;
    std::uint32_t x = 0, y = 0;
    bool faces = false;
    for (const float yaw : {0.0f, 180.0f, 90.0f, 270.0f}) {
        scn::Transform* t = h.world.get<scn::Transform>(h.scene.camera);
        t->position = {point[0] + normal[0] * back, point[1] + normal[1] * back, point[2] + normal[2] * back};
        t->rotation = rn::quat_from_euler_degrees(0, yaw, 0);
        h.world.advance_tick();
        const rn::Mat4 vp = rn::camera_projection(*h.world.get<rn::Camera>(h.scene.camera), static_cast<float>(s.width) / static_cast<float>(s.height)) * rn::Extractor::world_matrix(h.world, h.scene.camera).inverse_rigid();
        const jage::schema::Vec4 c = vp.transform({point[0], point[1], point[2], 1});
        if (c.w <= 0 || std::fabs(c.x / c.w) > 0.2f || std::fabs(c.y / c.w) > 0.2f) continue;
        x = static_cast<std::uint32_t>((c.x / c.w * 0.5f + 0.5f) * static_cast<float>(s.width));
        y = static_cast<std::uint32_t>((0.5f - c.y / c.w * 0.5f) * static_cast<float>(s.height));
        faces = true;
        break;
    }
    if (!faces) { h.error = "the camera does not face the point"; return -1; }
    std::uint32_t frames = 0;
    if (!rn::settle_clipmap(*h.renderer, h.world, s, 1800, frames, h.error)) return -1;
    h.world.get<rn::Camera>(h.scene.camera)->post_processing = false;
    h.world.advance_tick();
    std::vector<float> px;
    const bool ok = h.renderer->render_to_float(h.world, s, px, h.error);
    h.world.get<rn::Camera>(h.scene.camera)->post_processing = true;
    h.world.advance_tick();
    if (!ok || px.size() != static_cast<std::size_t>(s.width) * s.height * 4) return -1;
    double sum = 0;
    int n = 0;
    for (int dy = -1; dy <= 1; ++dy) for (int dx = -1; dx <= 1; ++dx) {
        const int xx = static_cast<int>(x) + dx, yy = static_cast<int>(y) + dy;
        if (xx < 0 || yy < 0 || xx >= static_cast<int>(s.width) || yy >= static_cast<int>(s.height)) continue;
        const float* q = &px[(static_cast<std::size_t>(yy) * s.width + static_cast<std::size_t>(xx)) * 4];
        sum += (static_cast<double>(q[0]) + static_cast<double>(q[1]) + static_cast<double>(q[2])) / 3.0;
        ++n;
    }
    return n > 0 ? static_cast<float>(sum / n) : -1.0f;
}
// The direct light of level 0's cell that holds the free voxel half a voxel off a surface point; not found outside level 0's window.
struct CellDirect { bool found = false, sun = false; std::array<double, 3> irradiance{}; std::array<float, 3> toward{}; };
CellDirect direct_at(Harness& h, const std::array<float, 3>& point, const std::array<float, 3>& normal) {
    CellDirect out;
    rn::SceneClipmap* c = h.renderer->scene_clipmap();
    if (c == nullptr) return out;
    const std::uint32_t level = 0;
    rn::SceneClipmap::Readback rb;
    if (!c->read_level(level, rb, h.error) || rb.direct.empty()) return out;
    const double vs = rn::scene_clipmap_voxel_size(level);
    const std::int32_t cc = static_cast<std::int32_t>(rb.cells);
    const std::int32_t o[3] = {rb.origin.x / 2, rb.origin.y / 2, rb.origin.z / 2};
    std::int32_t a[3];
    bool inside = true;
    for (std::size_t k = 0; k < 3; ++k) {
        const auto voxel = static_cast<std::int32_t>(std::floor(static_cast<double>(point[k]) / vs + static_cast<double>(normal[k]) * 0.5));
        a[k] = rn::clipmap_floor_div(voxel, 2);
        inside = inside && a[k] > o[k] && a[k] < o[k] + cc - 1;
    }
    if (!inside) return out;
    const auto wrap = [cc](std::int32_t v) { return static_cast<std::size_t>((v % cc + cc) % cc); };
    const std::size_t at = (wrap(a[2]) * static_cast<std::size_t>(cc) + wrap(a[1])) * static_cast<std::size_t>(cc) + wrap(a[0]);
    for (std::size_t k = 0; k < 3; ++k) out.irradiance[k] = rn::clipmap_half_to_double(rb.direct[at * 4 + k]);
    out.sun = rn::clipmap_unpack_direct_code(static_cast<std::uint32_t>(rn::clipmap_half_to_double(rb.direct[at * 4 + 3]) + 0.5), out.toward);
    out.found = true;
    return out;
}
// The scene's mover as a wall 3 m wide, 2 m high and 10 cm thick across z, inside one voxel of level 0 at z = centre.
void stand_wall(Harness& h, float centre_z) {
    scn::Transform* t = h.world.get<scn::Transform>(h.scene.mover);
    t->position = {12.0f, 1.0f, centre_z};
    t->rotation = rn::quat_from_euler_degrees(0, 0, 0);
    t->scale = {3.0f, 2.0f, 0.1f};
    h.world.advance_tick();
}
double luma_of(const std::array<float, 3>& c) { return 0.2126 * static_cast<double>(c[0]) + 0.7152 * static_cast<double>(c[1]) + 0.0722 * static_cast<double>(c[2]); }
std::uint32_t flat_material(rn::Renderer& r, const char* key, float albedo, float emission) {
    rn::GpuMaterial m;
    m.sampler = r.textures().sampler();
    m.base_color[0] = m.base_color[1] = m.base_color[2] = albedo;
    m.emission_color[0] = m.emission_color[1] = m.emission_color[2] = emission;
    m.emission_color[3] = emission > 0 ? 1.0f : 0.0f;
    return r.materials().add(key, m, "Lit", false, false);
}
jage::ecs::Entity add_box(Harness& h, std::uint64_t id, const jage::schema::Vec3& position, const jage::schema::Vec3& scale, std::uint32_t material) {
    const std::uint32_t cube = h.renderer->meshes().add_primitive("clipmap-test/cube-" + std::to_string(id), rn::make_cube(1));
    const std::vector<jage::ecs::TypeId> types = {jage::ecs::type_id<scn::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
    const jage::ecs::Entity e = h.world.create(types);
    scn::Transform* t = h.world.get<scn::Transform>(e);
    t->position = position; t->scale = scale;
    rn::MeshRenderer* mr = h.world.get<rn::MeshRenderer>(e);
    mr->mesh.id = id; mr->material.id = id + 1;
    h.renderer->bind_mesh(mr->mesh.id, cube);
    h.renderer->bind_material(mr->material.id, material);
    h.world.advance_tick();
    return e;
}
}  // namespace

// A wall inside one voxel: each face reads the light of its own side, whichever voxel of its cell holds the wall.
JAGE_TEST(clipmapgpu, the_sunlit_face_of_a_wall_one_voxel_thick_reads_its_light_at_either_alignment) {
    Jobs jobs;
    Harness h(rn::ClipmapSceneKind::Overhang, rn::SceneClipmapTier::High);
    if (!jage::test::require_graphics_device(h.dev, "scene clipmap")) return;
    if (rn::refusal_test::skips(*h.dev, "gi.scene_clipmap")) return;
    JAGE_CHECK(h.ok);
    // z 12.0125 to 12.1125 is the lower voxel of level 0's cell 48, z 12.1375 to 12.2375 its upper one
    const float centres[2] = {12.0625f, 12.1875f};
    bool minus_lit[2] = {false, false}, plus_lit[2] = {false, false};
    for (int k = 0; k < 2; ++k) {
        stand_wall(h, centres[k]);
        const float minus = cell_light(h, {12.0f, 1.0f, centres[k] - 0.05f}, {0, 0, -1});
        const float plus = cell_light(h, {12.0f, 1.0f, centres[k] + 0.05f}, {0, 0, 1});
        std::printf("    wall at z %.4f: its -z face reads %.5f, its +z face %.5f; %s\n", static_cast<double>(centres[k]), static_cast<double>(minus), static_cast<double>(plus), h.error.c_str());
        JAGE_CHECK(minus >= 0 && plus >= 0);
        minus_lit[k] = minus > 2.0f * plus && minus > 0;
        plus_lit[k] = plus > 2.0f * minus && plus > 0;
    }
    JAGE_CHECK((minus_lit[0] && minus_lit[1]) || (plus_lit[0] && plus_lit[1]));
}

// csDirect's cells beside the same wall: the sun's bit on one side alone, a lamp before the dark face in that side's cell alone.
JAGE_TEST(clipmapgpu, the_cells_on_either_side_of_a_thin_wall_hold_their_own_sun_and_a_lamp_lights_its_side) {
    Jobs jobs;
    Harness h(rn::ClipmapSceneKind::Overhang, rn::SceneClipmapTier::High);
    if (!jage::test::require_graphics_device(h.dev, "scene clipmap")) return;
    if (rn::refusal_test::skips(*h.dev, "gi.scene_clipmap")) return;
    JAGE_CHECK(h.ok);
    rn::RenderSettings lit = h.settings;
    lit.gi_bounce = rn::GiBounce::Pixel;
    const float centres[2] = {12.0625f, 12.1875f};
    bool sun_minus[2] = {false, false};
    std::uint32_t frames = 0;
    // 2 m before the wall: level 0, whose voxel the wall stands in, holds its cells at every tier
    h.world.get<scn::Transform>(h.scene.camera)->position = {12.0f, 1.0f, 10.0f};
    h.world.advance_tick();
    for (int k = 0; k < 2; ++k) {
        stand_wall(h, centres[k]);
        JAGE_CHECK(rn::settle_clipmap(*h.renderer, h.world, lit, 1800, frames, h.error));
        const CellDirect minus = direct_at(h, {12.0f, 1.0f, centres[k] - 0.05f}, {0, 0, -1}), plus = direct_at(h, {12.0f, 1.0f, centres[k] + 0.05f}, {0, 0, 1});
        std::printf("    wall at z %.4f: sun on -z %d, on +z %d (%u frames, %u lights)\n", static_cast<double>(centres[k]), minus.sun ? 1 : 0, plus.sun ? 1 : 0, frames, h.renderer->scene_clipmap()->stats().light_lights);
        JAGE_CHECK(minus.found && plus.found && minus.sun != plus.sun);
        JAGE_CHECK(minus.irradiance[0] == 0 && plus.irradiance[0] == 0 && h.renderer->scene_clipmap()->stats().light_lights == 0);
        sun_minus[k] = minus.sun;
    }
    JAGE_CHECK(sun_minus[0] == sun_minus[1]);
    // an 800 lm lamp 1 m before the dark face
    const float dark = sun_minus[1] ? 1.0f : -1.0f;
    const std::vector<jage::ecs::TypeId> types = {jage::ecs::type_id<scn::Transform>(), jage::ecs::type_id<rn::Light>()};
    const jage::ecs::Entity lamp = h.world.create(types);
    h.world.get<scn::Transform>(lamp)->position = {12.0f, 1.0f, centres[1] + dark * 1.05f};
    rn::Light* l = h.world.get<rn::Light>(lamp);
    l->kind = rn::LightKind::Point; l->intensity = 800; l->range = 4; l->shadows = false;
    h.world.advance_tick();
    JAGE_CHECK(rn::settle_clipmap(*h.renderer, h.world, lit, 1800, frames, h.error));
    const CellDirect lamp_side = direct_at(h, {12.0f, 1.0f, centres[1] + dark * 0.05f}, {0, 0, dark}), sun_side = direct_at(h, {12.0f, 1.0f, centres[1] - dark * 0.05f}, {0, 0, -dark});
    std::printf("    lamp: its side %.4f %.4f %.4f towards %.2f %.2f %.2f, behind the wall %.4f (%u lights, %u active bricks)\n", lamp_side.irradiance[0], lamp_side.irradiance[1], lamp_side.irradiance[2],
                static_cast<double>(lamp_side.toward[0]), static_cast<double>(lamp_side.toward[1]), static_cast<double>(lamp_side.toward[2]), sun_side.irradiance[0], h.renderer->scene_clipmap()->stats().light_lights,
                h.renderer->scene_clipmap()->stats().light_active);
    JAGE_CHECK(h.renderer->scene_clipmap()->stats().light_lights == 1 && lamp_side.found && sun_side.found);
    JAGE_CHECK(lamp_side.irradiance[0] > 0 && lamp_side.toward[2] * dark > 0.7f && sun_side.irradiance[0] == 0 && sun_side.irradiance[1] == 0 && sun_side.irradiance[2] == 0);
    JAGE_CHECK(!lamp_side.sun && sun_side.sun);
}

// A black wall of 12 cm with a black panel of emission 5 on its -z face, both in level 0's cell 48.
JAGE_TEST(clipmapgpu, an_emissive_panels_back_reads_nothing_in_the_cells_light_view) {
    Jobs jobs;
    Harness h(rn::ClipmapSceneKind::Overhang, rn::SceneClipmapTier::High);
    if (!jage::test::require_graphics_device(h.dev, "scene clipmap")) return;
    if (rn::refusal_test::skips(*h.dev, "gi.scene_clipmap")) return;
    JAGE_CHECK(h.ok);
    const std::uint32_t black = flat_material(*h.renderer, "clipmap-test/black", 0.0f, 0.0f), glow = flat_material(*h.renderer, "clipmap-test/glow-panel", 0.0f, 5.0f);
    JAGE_CHECK(black != 0 && glow != 0);
    add_box(h, 2015100, {12.0f, 1.0f, 12.12f}, {3.0f, 2.0f, 0.12f}, black);
    add_box(h, 2015200, {12.0f, 1.0f, 12.04f}, {1.0f, 1.0f, 0.04f}, glow);
    const float front = cell_light(h, {12.0f, 1.0f, 12.02f}, {0, 0, -1}), back = cell_light(h, {12.0f, 1.0f, 12.18f}, {0, 0, 1});
    std::printf("    the panel's face reads %.5f, the wall's far face %.6f; %s\n", static_cast<double>(front), static_cast<double>(back), h.error.c_str());
    JAGE_CHECK(front > 0 && back >= 0 && back <= front * 1e-3f);
}

// gi.bounce off runs no light pass and holds no light texture, with view 17 too; pixel walks, settles to no pass, and leaves the digest.
JAGE_TEST(clipmapgpu, the_light_passes_run_only_with_gi_bounce_pixel_and_leave_the_digest) {
    Jobs jobs;
    Harness h(rn::ClipmapSceneKind::Window, rn::SceneClipmapTier::High);
    if (!jage::test::require_graphics_device(h.dev, "scene clipmap")) return;
    if (rn::refusal_test::skips(*h.dev, "gi.scene_clipmap")) return;
    JAGE_CHECK(h.ok);
    const auto light_textures = [&]() {
        std::uint32_t n = 0;
        for (const jage::rhi::MemoryUse& u : h.dev->memory_by_name()) if (!u.deferred && (u.name == "clipmap-direct" || u.name.starts_with("clipmap-bounce"))) ++n;
        return n;
    };
    const std::uint64_t before = h.digest();
    std::vector<std::uint8_t> img;
    for (const std::uint32_t view : {0u, rn::kClipmapLightDebugView}) {
        rn::RenderSettings off = h.settings;
        off.debug_view = view;
        h.world.advance_tick();
        JAGE_CHECK(h.renderer->render_to_image(h.world, off, img, h.error));
        const rn::SceneClipmapStats plain = h.renderer->scene_clipmap()->stats();
        JAGE_CHECK(plain.light_bricks == 0 && plain.light_walks_owed == 0 && plain.settled && h.dev->frame_stats().compute_encoders == 0);
        JAGE_CHECK(light_textures() == 0 && plain.gpu_bytes == rn::scene_clipmap_gpu_bytes(plain.tier, false));
    }
    rn::RenderSettings lit = h.settings;
    lit.gi_bounce = rn::GiBounce::Pixel;
    h.world.advance_tick();
    JAGE_CHECK(h.renderer->render_to_image(h.world, lit, img, h.error));
    const rn::SceneClipmapStats first = h.renderer->scene_clipmap()->stats();
    const rn::SceneClipmapTierParams params = rn::scene_clipmap_tier_params(first.tier);
    std::printf("    first frame of pixel: %u bricks lit (%u for the first time), %u walks owed, %u light textures\n", first.light_bricks, first.light_first, first.light_walks_owed, light_textures());
    JAGE_CHECK(first.light_bricks > 0 && first.light_bricks <= params.light_bricks * 8 && first.light_first == first.light_bricks && first.light_walks_owed >= rn::kClipmapLightWalks && !first.settled);
    JAGE_CHECK(light_textures() == 6 && first.gpu_bytes == rn::scene_clipmap_gpu_bytes(first.tier, true));
    std::uint32_t frames = 0;
    JAGE_CHECK(rn::settle_clipmap(*h.renderer, h.world, lit, 1800, frames, h.error));
    h.world.advance_tick();
    JAGE_CHECK(h.renderer->render_to_image(h.world, lit, img, h.error));
    const rn::SceneClipmapStats still = h.renderer->scene_clipmap()->stats();
    std::printf("    settled after %u frames: %u bricks lit, %u active, %u compute encoders\n", frames, still.light_bricks, still.light_active, h.dev->frame_stats().compute_encoders);
    JAGE_CHECK(still.settled && still.light_bricks == 0 && still.light_walks_owed == 0 && still.light_active > 0 && h.dev->frame_stats().compute_encoders == 0);
    std::uint64_t light = 0;
    JAGE_CHECK(h.renderer->scene_clipmap()->light_digest(light, h.error) && light != 0);
    // off again: the light textures go once the frames that held them have passed, and the clipmap is what it was
    for (int f = 0; f < 4; ++f) {
        h.world.advance_tick();
        JAGE_CHECK(h.renderer->render_to_image(h.world, h.settings, img, h.error));
        h.dev->wait_idle();
    }
    JAGE_CHECK(light_textures() == 0 && !h.renderer->scene_clipmap()->light_digest(light, h.error));
    const std::uint64_t after = h.digest();
    JAGE_CHECK(before != 0 && before == after);
}

namespace {
// The published bounce pair of the cell that holds the free voxel half a voxel off a surface point, in the finest level that holds it.
struct CellBounce { bool found = false; std::uint32_t level = 0; std::array<double, 3> mean{}, dir{}, irradiance{}; };
CellBounce bounce_at(rn::SceneClipmap* c, std::string& error, const std::array<double, 3>& point, const std::array<double, 3>& normal) {
    CellBounce out;
    if (c == nullptr) return out;
    for (std::uint32_t level = 0; level < c->stats().levels && !out.found; ++level) {
        rn::SceneClipmap::Readback rb;
        if (!c->read_level(level, rb, error) || rb.bounce.empty()) return out;
        const double vs = rn::scene_clipmap_voxel_size(level);
        const std::int32_t cc = static_cast<std::int32_t>(rb.cells);
        const std::int32_t o[3] = {rb.origin.x / 2, rb.origin.y / 2, rb.origin.z / 2};
        // the cell of the voxel half a voxel off the surface, or the next one along the normal where that one holds no origin
        for (const double off : {0.5, 2.5}) {
            std::int32_t a[3];
            bool inside = true;
            for (std::size_t k = 0; k < 3; ++k) {
                a[k] = rn::clipmap_floor_div(static_cast<std::int32_t>(std::floor(point[k] / vs + normal[k] * off)), 2);
                inside = inside && a[k] > o[k] && a[k] < o[k] + cc - 1;
            }
            if (!inside) break;
            const auto wrap = [cc](std::int32_t v) { return static_cast<std::size_t>((v % cc + cc) % cc); };
            const std::size_t at = (wrap(a[2]) * static_cast<std::size_t>(cc) + wrap(a[1])) * static_cast<std::size_t>(cc) + wrap(a[0]);
            if (rb.bounce_dir[at * 4 + 3] < 128) continue;
            double along = 0;
            for (std::size_t k = 0; k < 3; ++k) {
                out.mean[k] = rn::clipmap_half_to_double(rb.bounce[at * 4 + k]);
                out.dir[k] = static_cast<double>(rb.bounce_dir[at * 4 + k]) / 255.0 * 2.0 - 1.0;
                along += out.dir[k] * normal[k];
            }
            for (std::size_t k = 0; k < 3; ++k) out.irradiance[k] = std::max(out.mean[k] * (1.0 + 2.0 * along), 0.0);
            out.level = level;
            out.found = true;
            break;
        }
    }
    return out;
}
// A renderer with one GI scene, its clipmap at `tier` with the cells lit.
struct GiHarness {
    std::unique_ptr<jage::rhi::Device> dev;
    std::unique_ptr<rn::Renderer> renderer;
    jage::ecs::World world;
    rn::GiScene scene;
    rn::RenderSettings settings;
    std::string error;
    bool ok = false;
    GiHarness(rn::GiSceneKind kind, rn::SceneClipmapTier tier) : GiHarness(rn::gi_scene_desc(kind), tier) {}
    GiHarness(const rn::GiSceneDesc& desc, rn::SceneClipmapTier tier) {
        dev = jage::test::try_create_native_device("clipmap-gi-tests", true);
        if (!dev) return;
        renderer = std::make_unique<rn::Renderer>(*dev);
        if (!renderer->init(error) || !rn::build_gi_scene(*renderer, world, desc, scene, error)) { std::printf("    %s\n", error.c_str()); return; }
        settings = rn::test_scene_settings();
        settings.width = 160; settings.height = 90; settings.msaa = 1;
        settings.scene_clipmap = tier;
        settings.gi_bounce = rn::GiBounce::Pixel;
        ok = true;
    }
};
}  // namespace

JAGE_TEST(clipmapgpu, open_and_solid_bodies_turn_for_ten_seconds_without_darkening_their_sides_or_leaving_a_trail) {
    Jobs jobs;
    Harness h(rn::ClipmapSceneKind::Overhang, rn::SceneClipmapTier::Low, 64, 36);
    if (!jage::test::require_graphics_device(h.dev, "moving bodies") || rn::refusal_test::skips(*h.dev, "gi.bounce")) return;
    JAGE_CHECK(h.ok);
    if (!h.ok) return;
    h.settings.gi_bounce = rn::GiBounce::Pixel;
    h.settings.shadows = false;
    h.world.get<scn::Transform>(h.scene.camera)->position = {16, 1, 16};
    h.world.get<scn::Transform>(h.scene.sun)->rotation = rn::quat_from_euler_degrees(-60, 0, 0);
    const auto grey = flat_material(*h.renderer, "moving/grey", 0.4f, 0);
    // One mesh with a deck, four walls and no lid, so its bounds enclose the opening.
    auto shell = rn::make_cube(1);
    std::erase_if(shell.indices, [&](std::uint32_t i) { return shell.normals[i].y > 0.5f; });
    const auto outside = shell.indices;
    shell.indices.insert(shell.indices.end(), outside.rbegin(), outside.rend());
    const auto open = h.renderer->meshes().add_primitive("moving/open", shell);
    JAGE_CHECK(open != 0 && grey != 0);
    const auto body = [&](std::uint64_t id, float x, float z, bool hollow) {
        const auto e = add_box(h, id, {x, 0.75f, z}, {1.5f, 1.5f, 1.5f}, grey);
        if (hollow) h.renderer->bind_mesh(id, open);
        return e;
    };
    body(77100, 14.5f, 17.5f, true);
    body(77102, 17.5f, 17.5f, false);
    const auto deck = body(77104, 14.5f, 80, true);
    const auto solid = body(77106, 17.5f, 80, false);
    h.scene.probes = {{14.5f, 0.75f, 16.75f, 0, 0, -1}, {17.5f, 0.75f, 16.75f, 0, 0, -1},
                      {14.5f, 0.75f, 13.75f, 0, 0, -1}, {17.5f, 0.75f, 13.75f, 0, 0, -1}, {14.5f, 0.01f, 14.5f, 0, 1, 0}};
    const bool ready = h.settle(3600);
    JAGE_CHECK(ready);
    if (!ready) return;
    rn::SceneClipmap* c = h.renderer->scene_clipmap();
    rn::SceneClipmap::Readback clear;
    JAGE_CHECK(c->has_light_field() && c->read_level(0, clear, h.error) && !clear.sky.empty() && !clear.masks.empty());
    JAGE_CHECK(h.probe(0, false) > 0 && h.probe(1, false) > 0);
    std::vector<std::uint8_t> image;
    for (int frame = 1; frame <= 600; ++frame) {
        const float turn = static_cast<float>(frame) / 600.0f;
        for (const auto e : {deck, solid}) {
            auto* t = h.world.get<scn::Transform>(e);
            t->position.z = 13.5f + turn;
            t->rotation = rn::quat_from_euler_degrees(0, frame == 600 ? 0.0f : turn * 360, 0);
        }
        h.world.advance_tick();
        const bool drawn = h.renderer->render_to_image(h.world, h.settings, image, h.error);
        JAGE_CHECK(drawn);
        if (!drawn) return;
        if (frame % 60 != 0) continue;
        rn::SceneClipmap::Readback now;
        JAGE_CHECK(c->stats().boxes == 2 && c->read_level(0, now, h.error));
        JAGE_CHECK(now.sky == clear.sky && now.masks == clear.masks);
    }
    std::uint64_t moving[2]{};
    JAGE_CHECK(h.probe(2, false, &moving[0]) > 0.3f && h.probe(3, false, &moving[1]) > 0.3f);
    JAGE_CHECK(h.probe(4, false) > 0.8f);
    const rn::ClipmapRay rays[] = {{{14.5, 0.75, 12.75}, {0, 0, 1}}, {{17.5, 0.75, 12.75}, {0, 0, 1}}};
    std::vector<rn::ClipmapRayResult> moving_hits, still_hits;
    JAGE_CHECK(rn::trace_clipmap_rays(*h.renderer, h.world, h.settings, rays, moving_hits, h.error));
    // At the same cells and pose, every sky direction open at rest must also be open in motion.
    JAGE_CHECK(h.settle(3600) && c->stats().dynamic_sources == 0);
    JAGE_CHECK(rn::trace_clipmap_rays(*h.renderer, h.world, h.settings, rays, still_hits, h.error));
    JAGE_CHECK(moving_hits.size() == 2 && still_hits.size() == 2);
    if (moving_hits.size() != 2 || still_hits.size() != 2) return;
    for (std::size_t i = 0; i < 2; ++i) {
        JAGE_CHECK(moving_hits[i].outcome == rn::ClipmapRayOutcome::Box && still_hits[i].outcome == rn::ClipmapRayOutcome::Hit);
        const auto luma = [](const auto& rgb) { return 0.2126f * rgb[0] + 0.7152f * rgb[1] + 0.0722f * rgb[2]; };
        const float moving_light = luma(moving_hits[i].radiance), still_light = luma(still_hits[i].radiance);
        std::printf("    shaded side %zu radiance static %.6g moving %.6g\n", i, static_cast<double>(still_light), static_cast<double>(moving_light));
        JAGE_CHECK(std::isfinite(moving_light) && moving_light > 0 && std::isfinite(still_light) && still_light > 0);
        std::uint64_t still = 0;
        JAGE_CHECK(h.probe(i + 2, false, &still) > 0);
        std::printf("    shaded side %zu sky rays static %" PRIx64 " moving %" PRIx64 "\n", i, still, moving[i]);
        JAGE_CHECK(still != 0 && (moving[i] & still) == still);
    }
}

JAGE_TEST(clipmapgpu, a_figure_and_a_crate_leave_the_floors_sky_sun_lamp_and_gather_with_vertex_bounce) {
    Jobs jobs;
    Harness h(rn::ClipmapSceneKind::Overhang, rn::SceneClipmapTier::Low, 64, 36);
    if (!jage::test::require_graphics_device(h.dev, "floor light") || rn::refusal_test::skips(*h.dev, "gi.bounce")) return;
    JAGE_CHECK(h.ok);
    if (!h.ok) return;
    h.settings.gi_bounce = rn::GiBounce::Vertex;
    h.world.get<scn::Transform>(h.scene.camera)->position = {16, 1, 16};
    h.world.get<scn::Transform>(h.scene.sun)->rotation = rn::quat_from_euler_degrees(-75, 0, 0);
    const auto black = flat_material(*h.renderer, "moving/black", 0, 0);
    const auto figure = add_box(h, 77110, {15, 0.9f, 80}, {0.6f, 1.8f, 0.5f}, black);
    h.renderer->bind_mesh(77110, h.renderer->meshes().add_primitive("moving/figure", rn::make_sphere(0.5f, 16, 8)));
    const auto crate = add_box(h, 77112, {17, 0.75f, 80}, {1.5f, 1.5f, 1.5f}, black);
    add_box(h, 77114, {16, 1.5f, 14}, {6, 3, 0.25f}, flat_material(*h.renderer, "moving/panel", 0, 10));
    const jage::ecs::TypeId types[] = {jage::ecs::type_id<scn::Transform>(), jage::ecs::type_id<rn::Light>()};
    const auto lamp = h.world.create(types);
    h.world.get<scn::Transform>(lamp)->position = {16, 3, 16};
    h.world.get<rn::Light>(lamp)->shadows = false;
    h.scene.probes = {{15, 0, 16, 0, 1, 0}, {17, 0, 16, 0, 1, 0}};
    const bool ready = h.settle(3600);
    JAGE_CHECK(ready);
    if (!ready) return;
    const float sky[] = {h.probe(0, false), h.probe(1, false)};
    const auto under = [&](float x) { return direct_at(h, {x, 0, 16}, {0, 1, 0}); };
    const auto returned = [&](double x) { return bounce_at(h.renderer->scene_clipmap(), h.error, {x, 0, 16}, {0, 1, 0}); };
    const CellDirect before[] = {under(15), under(17)};
    const CellBounce lit[] = {returned(15), returned(17)};
    h.world.get<scn::Transform>(figure)->position.z = 16;
    h.world.get<scn::Transform>(crate)->position.z = 16;
    std::vector<std::uint8_t> image;
    for (int frame = 0; frame < 50; ++frame) {
        h.world.advance_tick();
        const bool drawn = h.renderer->render_to_image(h.world, h.settings, image, h.error);
        JAGE_CHECK(drawn);
        if (!drawn) return;
    }
    JAGE_CHECK(h.renderer->scene_clipmap()->stats().boxes == 2);
    for (std::size_t i = 0; i < 2; ++i) {
        const auto after = under(h.scene.probes[i][0]);
        JAGE_CHECK(sky[i] > 0 && h.probe(i, false) == sky[i]);
        JAGE_CHECK(before[i].found && before[i].sun && before[i].irradiance[0] > 0);
        JAGE_CHECK(after.found && after.sun && after.irradiance == before[i].irradiance);
        const CellBounce covered = returned(static_cast<double>(h.scene.probes[i][0]));
        std::printf("    floor %zu gather before %.4f, covered %.4f\n", i, lit[i].mean[0], covered.mean[0]);
        JAGE_CHECK(lit[i].found && covered.found && lit[i].mean[0] > 0 && covered.mean[0] >= 0.9 * lit[i].mean[0]);
    }
}

JAGE_TEST(clipmapgpu, the_ground_light_stays_still_after_a_skinned_figure_moves) {
    Jobs jobs;
    Harness h(rn::ClipmapSceneKind::Overhang, rn::SceneClipmapTier::Low, 64, 64);
    if (!jage::test::require_graphics_device(h.dev, "still ground") || rn::refusal_test::skips(*h.dev, "gi.scene_clipmap")) return;
    JAGE_CHECK(h.ok);
    if (!h.ok) return;
    // Four metres of bare ground seen from above, sixteen pixels a metre.
    auto* eye = h.world.get<scn::Transform>(h.scene.camera);
    eye->position = {16, 2, 16};
    eye->rotation = rn::quat_from_euler_degrees(-90, 0, 0);
    auto* camera = h.world.get<rn::Camera>(h.scene.camera);
    camera->orthographic = true;
    camera->ortho_size = 2;
    camera->post_processing = false;
    camera->ev100 = 15;
    h.world.get<rn::Environment>(h.scene.environment)->ambient_intensity = 4;
    h.settings.post = false;
    h.settings.shadows = false;
    h.settings.gi_bounce = rn::GiBounce::Off;
    rn::GiScene figure;
    figure.emitter = add_box(h, 77116, {15, 0.9f, 16}, {1, 1.8f, 0.8f}, flat_material(*h.renderer, "moving/figure", 0.4f, 0));
    const bool ready = rn::gi_enable_emitter(*h.renderer, h.world, figure, h.error) && h.settle();
    JAGE_CHECK(ready);
    if (!ready) return;
    h.world.get<scn::Transform>(figure.emitter)->position.x = 17;

    struct Patch {
        const char* name;
        std::size_t x, y;
        double first = 0, last = 0, low = 0, high = 0, step = 0;
    };
    // The old footprint, just beyond the new toes, and the foreground between them.
    Patch ground[] = {{"old", 16, 32}, {"new", 48, 41}, {"near", 32, 50}};
    std::vector<float> pixels;
    std::uint32_t traced = 0;
    for (int frame = 0; frame < 180; ++frame) {
        h.world.advance_tick();
        const bool drawn = h.renderer->render_to_float(h.world, h.settings, pixels, h.error);
        JAGE_CHECK(drawn);
        if (!drawn) return;
        const auto& stats = h.renderer->scene_clipmap()->stats();
        JAGE_CHECK(stats.boxes == 1 && stats.levels == 4);
        traced += stats.cells_traced;
        for (auto& p : ground) {
            double sum = 0;
            for (std::size_t y = p.y - 1; y <= p.y + 1; ++y) for (std::size_t x = p.x - 1; x <= p.x + 1; ++x) {
                const std::size_t i = (y * h.settings.width + x) * 4;
                sum += luma_of({pixels[i], pixels[i + 1], pixels[i + 2]});
            }
            const double value = sum / 9;
            JAGE_CHECK(std::isfinite(value) && value > 0);
            if (frame == 0) p.first = p.last = p.low = p.high = value;
            p.step = std::max(p.step, std::abs(value - p.last));
            p.low = std::min(p.low, value);
            p.high = std::max(p.high, value);
            p.last = value;
        }
    }
    for (const auto& p : ground) {
        std::printf("    %s ground, linear luma %.6f to %.6f, largest step %.4f%%, drift %+.4f%%, range %.4f%%\n",
                    p.name, p.first, p.last, 100 * p.step / p.first, 100 * (p.last - p.first) / p.first, 100 * (p.high - p.low) / p.first);
        JAGE_CHECK(p.step <= 0.0025 * p.first && p.high - p.low <= 0.005 * p.first);
    }
    JAGE_CHECK(traced == 0);
}

JAGE_TEST(clipmapgpu, a_skinned_emitter_lights_the_floor_without_blocking_its_sky_across_bounce_changes) {
    Jobs jobs;
    Harness h(rn::ClipmapSceneKind::Overhang, rn::SceneClipmapTier::Low, 64, 36);
    if (!jage::test::require_graphics_device(h.dev, "moving emitter") || rn::refusal_test::skips(*h.dev, "gi.bounce")) return;
    JAGE_CHECK(h.ok);
    if (!h.ok) return;
    h.settings.reflections = rn::ReflectionsTier::Half;
    h.world.get<scn::Transform>(h.scene.camera)->position = {16, 1, 18};
    h.world.get<rn::Light>(h.scene.sun)->intensity = 0;
    auto* env = h.world.get<rn::Environment>(h.scene.environment);
    env->ambient_mode = rn::AmbientMode::Flat;
    env->ambient_sky_color = {0, 0, 0, 1};
    env->skybox.id = 0;
    h.scene.probes = {{16, 0, 16, 0, 1, 0}};
    rn::GiScene scene;
    scene.emitter = add_box(h, 77120, {16, 1, 16}, {2, 1, 2}, flat_material(*h.renderer, "moving/glow", 0, 10));
    const bool skinned = rn::gi_enable_emitter(*h.renderer, h.world, scene, h.error);
    JAGE_CHECK(skinned);
    if (!skinned) return;
    const auto floor = [&](rn::GiBounce mode) {
        h.settings.gi_bounce = mode;
        if (!h.settle(3600)) return -1.0f;
        JAGE_CHECK(h.renderer->scene_clipmap()->stats().boxes == 1);
        return h.probe(0, false);
    };
    const float unlit = floor(rn::GiBounce::Off);
    const float sky = floor(rn::GiBounce::Pixel);
    const CellBounce glow = bounce_at(h.renderer->scene_clipmap(), h.error, {16, 0, 16}, {0, 1, 0});
    const float restored = floor(rn::GiBounce::Off);
    JAGE_CHECK(sky > 0.8f && unlit == sky && restored == sky);
    JAGE_CHECK(glow.found && glow.mean[0] > 0.5);
}

JAGE_TEST(clipmapgpu, moving_and_static_emission_together_stay_finite_on_the_first_gather_and_with_history) {
    Jobs jobs;
    Harness h(rn::ClipmapSceneKind::Overhang, rn::SceneClipmapTier::Low, 64, 36);
    if (!jage::test::require_graphics_device(h.dev, "bright emitters") || rn::refusal_test::skips(*h.dev, "gi.bounce")) return;
    JAGE_CHECK(h.ok);
    if (!h.ok) return;
    h.world.get<scn::Transform>(h.scene.camera)->position = {16, 2, 16};
    h.world.get<rn::Light>(h.scene.sun)->intensity = 0;
    // Only the centre of this three-cell-wide room has a zero front, so the filter returns its raw mean.
    const jage::schema::Vec3 centre{15.125f, 1.125f, 15.125f};
    auto walls = rn::make_cube(1);
    std::reverse(walls.indices.begin(), walls.indices.end());
    add_box(h, 77122, centre, {0.75f, 0.75f, 0.75f}, flat_material(*h.renderer, "moving/bright-walls", 0, 32768));
    h.renderer->bind_mesh(77122, h.renderer->meshes().add_primitive("moving/inward", walls));
    rn::GiScene scene;
    scene.emitter = add_box(h, 77124, centre, {0.5f, 0.5f, 0.5f}, flat_material(*h.renderer, "moving/bright", 0, 60000));
    h.settings.gi_bounce = rn::GiBounce::Off;
    const bool ready = rn::gi_enable_emitter(*h.renderer, h.world, scene, h.error) && h.settle(3600);
    JAGE_CHECK(ready);
    if (!ready) return;
    auto* c = h.renderer->scene_clipmap();
    const auto check_mean = [&]() {
        const CellBounce b = bounce_at(c, h.error, {static_cast<double>(centre.x), static_cast<double>(centre.y), static_cast<double>(centre.z)}, {0, 0, 0});
        JAGE_CHECK(b.found && b.level == 0 && c->stats().boxes == 1);
        std::printf("    combined emission %.1f %.1f %.1f\n", b.mean[0], b.mean[1], b.mean[2]);
        for (const double channel : b.mean) JAGE_CHECK(channel == 65504.0);
    };
    h.settings.gi_bounce = rn::GiBounce::Pixel;
    c->set_catch_up(true);
    h.world.advance_tick();
    std::vector<std::uint8_t> image;
    const bool drawn = h.renderer->render_to_image(h.world, h.settings, image, h.error);
    c->set_catch_up(false);
    JAGE_CHECK(drawn && c->stats().light_first > 0);
    if (!drawn) return;
    check_mean();
    JAGE_CHECK(h.settle(3600));
    check_mean();
}

JAGE_TEST(clipmapgpu, low_sun_bounce_follows_the_fog_layer_at_the_receiver) {
    Jobs jobs;
    Harness h(rn::ClipmapSceneKind::Overhang, rn::SceneClipmapTier::Low);
    if (!jage::test::require_graphics_device(h.dev, "scene clipmap")) return;
    if (rn::refusal_test::skips(*h.dev, "gi.scene_clipmap")) return;
    JAGE_CHECK(h.ok);
    h.settings.gi_bounce = rn::GiBounce::Pixel;
    h.world.get<scn::Transform>(h.scene.camera)->position = {12.0f, 1.0f, 11.0f};
    stand_wall(h, 12.0625f);
    auto* env = h.world.get<rn::Environment>(h.scene.environment);
    env->ambient_mode = rn::AmbientMode::Flat;
    env->ambient_sky_color = {0, 0, 0, 1};
    env->skybox.id = 0;
    add_box(h, 77015, {12, 0.1f, 11}, {5, 0.2f, 5}, flat_material(*h.renderer, "fog-floor", 0.8f, 0));
    rn::FrameOverride f;
    f.active = f.light = f.fog_medium = true;
    f.light_direction[1] = -0.08715574f;
    f.light_direction[2] = 0.9961947f;
    f.fog_layer[0] = 0.0122f;
    f.fog_layer[1] = 80;
    f.fog_layer[2] = 0.0122f * 80 / -f.light_direction[1];
    const auto sample = [&](float intensity, bool fog) {
        f.light_intensity = intensity;
        f.fog = fog;
        h.renderer->set_frame_override(f);
        h.world.advance_tick();
        JAGE_CHECK(h.settle(3600));
        rn::SceneClipmap::Readback rb;
        JAGE_CHECK(h.renderer->scene_clipmap()->read_level(0, rb, h.error));
        double sum = 0;
        for (std::size_t i = 0; i < rb.bounce.size(); i += 4) sum += rn::clipmap_half_to_double(rb.bounce[i]);
        return sum;
    };
    const double sky = sample(0, false);
    const double clear = sample(100, false) - sky;
    const double mist = sample(100, true) - sky;
    const double direct = std::exp(-static_cast<double>(f.fog_layer[2]) * std::exp(-1.0 / 80.0));
    std::printf("    bounce clear %.6f fog %.6f, direct transmission %.8f\n", clear, mist, direct);
    JAGE_CHECK(clear > 0 && std::abs(mist) <= clear * (direct * 2 + 0.001));
    f.fog_layer[2] = 0.7f;
    const double thin = sample(100, true) - sky;
    f.fog_layer[1] = 0.1f;
    const double shallow = sample(100, true) - sky;
    std::printf("    depth 0.7, bounce at scale height 80 m %.6f and 0.1 m %.6f\n", thin, shallow);
    JAGE_CHECK(thin > clear * 0.45 && thin < clear * 0.55);
    JAGE_CHECK(shallow > thin * 1.1 && shallow < clear * 1.01);
}

// Snow that falls on a lit scene: the cells hold none of the bare ground's bounce in their mean once the walks ended.
JAGE_TEST(clipmapgpu, snow_on_a_settled_scene_ends_on_a_fresh_renderers_bounce) {
    Jobs jobs;
    double bare = 0, white[2] = {0, 0};
    for (const bool late : {false, true}) {
        Harness h(rn::ClipmapSceneKind::Overhang, rn::SceneClipmapTier::Low);
        if (!jage::test::require_graphics_device(h.dev, "scene clipmap")) return;
        if (rn::refusal_test::skips(*h.dev, "gi.scene_clipmap")) return;
        JAGE_CHECK(h.ok);
        h.settings.gi_bounce = rn::GiBounce::Pixel;
        h.world.get<scn::Transform>(h.scene.camera)->position = {12.0f, 1.0f, 11.0f};
        stand_wall(h, 12.0625f);
        auto* env = h.world.get<rn::Environment>(h.scene.environment);
        env->ambient_mode = rn::AmbientMode::Flat;
        env->ambient_sky_color = {0, 0, 0, 1};
        env->skybox.id = 0;
        add_box(h, 77015, {12, 0.1f, 11}, {5, 0.2f, 5}, flat_material(*h.renderer, "snow-floor", 0.1f, 0));
        rn::FrameOverride f;
        f.active = f.light = true;
        f.light_direction[0] = 0; f.light_direction[1] = -0.8f; f.light_direction[2] = 0.6f;
        f.light_intensity = 100;
        const auto sample = [&](float amount) {
            f.snow = {};
            if (amount > 0) { f.snow.amount = amount; f.snow.height = -100; f.snow.steepest = 0.5f; f.snow.whole = 0.64f; }
            h.renderer->set_frame_override(f);
            h.world.advance_tick();
            JAGE_CHECK(h.settle(3600));
            rn::SceneClipmap::Readback rb;
            JAGE_CHECK(h.renderer->scene_clipmap()->read_level(0, rb, h.error));
            double sum = 0;
            for (std::size_t i = 0; i < rb.bounce.size(); i += 4) sum += rn::clipmap_half_to_double(rb.bounce[i]);
            return sum;
        };
        if (late) bare = sample(0);
        white[late ? 1 : 0] = sample(1);
    }
    std::printf("    bounce bare %.6f, under snow from the start %.6f, snow after the scene settled %.6f\n", bare, white[0], white[1]);
    JAGE_CHECK(bare > 0 && white[0] > bare * 2);
    JAGE_CHECK(std::fabs(white[1] - white[0]) <= 0.03 * white[0]);
}

// The furnace: every wall albedo 0.5 and emission 1, so a wall's irradiance over pi is 1 / (1 - 0.5) in every tier.
JAGE_TEST(clipmapgpu, a_closed_room_of_emissive_walls_holds_the_closed_form_in_every_tier) {
    Jobs jobs;
    for (const rn::SceneClipmapTier tier : {rn::SceneClipmapTier::Low, rn::SceneClipmapTier::Medium, rn::SceneClipmapTier::High}) {
        GiHarness h(rn::GiSceneKind::Furnace, tier);
        if (!jage::test::require_graphics_device(h.dev, "scene clipmap")) return;
        if (rn::refusal_test::skips(*h.dev, "gi.scene_clipmap")) return;
        if (tier != rn::SceneClipmapTier::Low && h.dev->capabilities().backend != jage::rhi::Backend::Metal) {
            std::printf("    tier %s is not run: off Metal the harness holds the low tier alone\n", std::string(rn::scene_clipmap_tier_name(tier)).c_str());
            continue;
        }
        JAGE_CHECK(h.ok);
        std::uint32_t frames = 0;
        JAGE_CHECK(rn::settle_clipmap(*h.renderer, h.world, h.settings, 3600, frames, h.error));
        std::printf("    tier %s settled in %u frames, %u active bricks; %s\n", std::string(rn::scene_clipmap_tier_name(tier)).c_str(), frames, h.renderer->scene_clipmap()->stats().light_active, h.error.c_str());
        for (const rn::GiPoint& p : h.scene.desc.points) {
            const CellBounce b = bounce_at(h.renderer->scene_clipmap(), h.error, p.position, p.normal);
            std::printf("      %-16s level %u: mean %.4f, direction %.3f %.3f %.3f, irradiance over pi %.4f %.4f %.4f (closed form 2)\n", p.name.c_str(), b.level, b.mean[0], b.dir[0], b.dir[1], b.dir[2],
                        b.irradiance[0], b.irradiance[1], b.irradiance[2]);
            // low's 8 m window leaves the wall point to level 1
            JAGE_CHECK(b.found && b.level <= (tier == rn::SceneClipmapTier::Low ? 1u : 0u));
            for (std::size_t k = 0; k < 3; ++k) JAGE_CHECK(std::fabs(b.irradiance[k] - 2.0) <= 0.2);
        }
    }
}

// The closed room and the rooms behind walls of 12.5 and 25 cm in the sun: the bounce inside against the court's, at most 0.5 %.
JAGE_TEST(clipmapgpu, no_bounce_comes_through_the_walls_of_a_closed_room_from_12_5_cm) {
    Jobs jobs;
    struct Case { rn::ClipmapSceneKind kind; std::size_t room; const char* name; };
    const Case cases[] = {{rn::ClipmapSceneKind::ThinWalls, 2, "12.5 cm walls"}, {rn::ClipmapSceneKind::ThinWalls, 3, "25 cm walls"}, {rn::ClipmapSceneKind::ClosedRoom, 0, "the closed room"}};
    for (const Case& c : cases) {
        Harness h(c.kind, rn::SceneClipmapTier::High);
        if (!jage::test::require_graphics_device(h.dev, "scene clipmap")) return;
        if (rn::refusal_test::skips(*h.dev, "gi.scene_clipmap")) return;
        JAGE_CHECK(h.ok);
        rn::RenderSettings lit = h.settings;
        lit.gi_bounce = rn::GiBounce::Pixel;
        rn::ClipmapBounceSides sides;
        JAGE_CHECK(rn::clipmap_bounce_sides(*h.renderer, h.world, h.scene, lit, c.room, 0.5, sides, h.error));
        std::printf("    %s: inside at most %.6f over %u cells, outside mean %.5f over %u cells, %.4f %%; %s\n", c.name, sides.inside, sides.inside_cells, sides.outside, sides.outside_cells,
                    sides.outside > 0 ? 100.0 * sides.inside / sides.outside : -1.0, h.error.c_str());
        JAGE_CHECK(sides.inside_cells > 100 && sides.outside_cells > 100 && sides.outside > 0 && sides.inside <= 0.005 * sides.outside);
    }
}

// The filter at a wall one voxel thick with an emissive panel on the ground before one face: the cell behind keeps its own side's bounce.
JAGE_TEST(clipmapgpu, the_bounce_filter_takes_no_cell_from_the_far_side_of_a_wall_one_voxel_thick) {
    Jobs jobs;
    Harness h(rn::ClipmapSceneKind::Overhang, rn::SceneClipmapTier::High);
    if (!jage::test::require_graphics_device(h.dev, "scene clipmap")) return;
    if (rn::refusal_test::skips(*h.dev, "gi.scene_clipmap")) return;
    JAGE_CHECK(h.ok);
    rn::RenderSettings lit = h.settings;
    lit.gi_bounce = rn::GiBounce::Pixel;
    const std::uint32_t glow = flat_material(*h.renderer, "clipmap-test/glow-ground", 0.0f, 50.0f);
    JAGE_CHECK(glow != 0);
    // 3 m by 1.5 m of emission 50 on the ground, from 0.25 m before the wall's cell on +z
    add_box(h, 77011, {12.0f, 0.05f, 13.125f}, {3.0f, 0.1f, 1.5f}, glow);
    // 1 m before the wall: level 0 holds the wall and the panel in every tier
    h.world.get<scn::Transform>(h.scene.camera)->position = {12.0f, 1.0f, 11.0f};
    h.world.advance_tick();
    std::uint32_t frames = 0;
    for (const double centre : {12.0625, 12.1875}) {
        stand_wall(h, static_cast<float>(centre));
        JAGE_CHECK(rn::settle_clipmap(*h.renderer, h.world, lit, 3600, frames, h.error));
        const CellBounce before = bounce_at(h.renderer->scene_clipmap(), h.error, {12.0, 1.0, centre + 0.05}, {0, 0, 1});
        const CellBounce behind = bounce_at(h.renderer->scene_clipmap(), h.error, {12.0, 1.0, centre - 0.05}, {0, 0, -1});
        std::printf("    wall at z %.4f: the cell before it holds a mean of %.5f, the cell behind it %.5f (%.2f %%); %s\n", centre, before.mean[0], behind.mean[0],
                    before.mean[0] > 0 ? 100.0 * behind.mean[0] / before.mean[0] : -1.0, h.error.c_str());
        JAGE_CHECK(before.found && behind.found && before.level == 0 && behind.level == 0);
        JAGE_CHECK(before.mean[0] > 1.0 && behind.mean[0] <= 0.1 * before.mean[0]);
    }
}

// A source that goes leaves no light behind: its brick is written again though no surface is near it any more.
JAGE_TEST(clipmapgpu, the_cells_around_a_source_that_went_hold_no_light) {
    Jobs jobs;
    Harness h(rn::ClipmapSceneKind::Overhang, rn::SceneClipmapTier::High);
    if (!jage::test::require_graphics_device(h.dev, "scene clipmap")) return;
    if (rn::refusal_test::skips(*h.dev, "gi.scene_clipmap")) return;
    JAGE_CHECK(h.ok);
    rn::RenderSettings lit = h.settings;
    lit.gi_bounce = rn::GiBounce::Pixel;
    const std::uint32_t glow = flat_material(*h.renderer, "clipmap-test/glow-box", 0.0f, 5.0f);
    JAGE_CHECK(glow != 0);
    // a box in the air, two bricks of level 0 from every other surface
    const std::uint32_t cube = h.renderer->meshes().add_primitive("clipmap-test/glow-cube", rn::make_cube(1));
    const std::vector<jage::ecs::TypeId> types = {jage::ecs::type_id<scn::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
    const jage::ecs::Entity box = h.world.create(types);
    h.world.get<scn::Transform>(box)->position = {9.0f, 7.0f, 9.0f};
    h.world.get<scn::Transform>(box)->scale = {0.5f, 0.5f, 0.5f};
    h.world.get<rn::MeshRenderer>(box)->mesh.id = 77001;
    h.world.get<rn::MeshRenderer>(box)->material.id = 77002;
    h.renderer->bind_mesh(77001, cube);
    h.renderer->bind_material(77002, glow);
    // 2 m before the box: level 0 holds the box and the cell above it in every tier
    h.world.get<scn::Transform>(h.scene.camera)->position = {9.0f, 7.0f, 7.0f};
    h.world.advance_tick();
    std::uint32_t frames = 0;
    JAGE_CHECK(rn::settle_clipmap(*h.renderer, h.world, lit, 3600, frames, h.error));
    // level 0's cell just above the box, read as it is inside level 0's window
    const auto cell_above = [&](bool& holds, double& mean) {
        rn::SceneClipmap::Readback rb;
        if (!h.renderer->scene_clipmap()->read_level(0, rb, h.error) || rb.bounce.empty()) return false;
        const double cs = rn::scene_clipmap_voxel_size(0) * rn::kClipmapCell;
        const std::int32_t cc = static_cast<std::int32_t>(rb.cells);
        const std::int32_t o[3] = {rb.origin.x / 2, rb.origin.y / 2, rb.origin.z / 2};
        const std::int32_t a[3] = {static_cast<std::int32_t>(std::floor(9.0 / cs)), static_cast<std::int32_t>(std::floor(7.4 / cs)), static_cast<std::int32_t>(std::floor(9.0 / cs))};
        for (std::size_t k = 0; k < 3; ++k) if (a[k] < o[k] || a[k] >= o[k] + cc) return false;
        const auto wrap = [cc](std::int32_t v) { return static_cast<std::size_t>((v % cc + cc) % cc); };
        const std::size_t at = (wrap(a[2]) * static_cast<std::size_t>(cc) + wrap(a[1])) * static_cast<std::size_t>(cc) + wrap(a[0]);
        holds = rb.bounce_dir[at * 4 + 3] >= 128;
        mean = rn::clipmap_half_to_double(rb.bounce[at * 4]);
        return true;
    };
    bool holds = false, held = true;
    double with_box = 0, without = 0;
    JAGE_CHECK(cell_above(holds, with_box));
    h.world.destroy(box);
    h.world.advance_tick();
    JAGE_CHECK(rn::settle_clipmap(*h.renderer, h.world, lit, 3600, frames, h.error));
    JAGE_CHECK(cell_above(held, without));
    std::printf("    the cell above the box: a mean of %.5f with it (holds light %d), %.5f once it went (holds light %d, %u frames); %s\n", with_box, holds ? 1 : 0, without, held ? 1 : 0, frames, h.error.c_str());
    JAGE_CHECK(holds && with_box > 0.1 && !held && without == 0);
}

// Rays 1 m before either face of a wall inside one voxel: the dark side's ray reads the dark side, whichever voxel of its cell holds the wall.
JAGE_TEST(clipmapgpu, a_ray_from_the_dark_side_of_a_one_voxel_wall_reads_the_dark_side) {
    Jobs jobs;
    Harness h(rn::ClipmapSceneKind::Overhang, rn::SceneClipmapTier::High);
    if (!jage::test::require_graphics_device(h.dev, "scene clipmap")) return;
    if (rn::refusal_test::skips(*h.dev, "gi.scene_clipmap")) return;
    JAGE_CHECK(h.ok);
    rn::RenderSettings lit = h.settings;
    lit.gi_bounce = rn::GiBounce::Pixel;
    const float centres[2] = {12.0625f, 12.1875f};
    bool minus_lit[2] = {false, false};
    std::uint32_t frames = 0;
    // the camera 1 m before the wall, so level 0 holds it in every tier
    h.world.get<scn::Transform>(h.scene.camera)->position = {12.0f, 1.6f, 11.0f};
    for (int k = 0; k < 2; ++k) {
        stand_wall(h, centres[k]);
        JAGE_CHECK(rn::settle_clipmap(*h.renderer, h.world, lit, 1800, frames, h.error));
        const double z = static_cast<double>(centres[k]);
        const rn::ClipmapRay rays[2] = {{{12.0, 1.0, z - 1.05}, {0, 0, 1}}, {{12.0, 1.0, z + 1.05}, {0, 0, -1}}};
        std::vector<rn::ClipmapRayResult> hits;
        JAGE_CHECK(rn::trace_clipmap_rays(*h.renderer, h.world, lit, rays, hits, h.error) && hits.size() == 2);
        if (hits.size() != 2) return;
        const double minus = luma_of(hits[0].radiance), plus = luma_of(hits[1].radiance);
        std::printf("    wall at z %.4f: the ray onto its -z face %s at %.3f m reads %.5f, onto its +z face %s at %.3f m reads %.5f (%u rays in the frame); %s\n", z,
                    std::string(rn::clipmap_ray_outcome_name(hits[0].outcome)).c_str(), static_cast<double>(hits[0].distance), minus, std::string(rn::clipmap_ray_outcome_name(hits[1].outcome)).c_str(),
                    static_cast<double>(hits[1].distance), plus, h.renderer->scene_clipmap()->stats().probe_rays, h.error.c_str());
        // each ray ends on the wall: 1 m away within the two voxels of its line's start and its hit
        for (const rn::ClipmapRayResult& hit : hits) JAGE_CHECK(hit.outcome == rn::ClipmapRayOutcome::Hit && hit.level == 0 && std::fabs(hit.distance - 1.0f) <= 0.25f);
        JAGE_CHECK(h.renderer->scene_clipmap()->stats().probe_rays == 2);
        minus_lit[k] = minus > plus;
        JAGE_CHECK(std::min(minus, plus) < 0.5 * std::max(minus, plus));
    }
    JAGE_CHECK(minus_lit[0] == minus_lit[1]);
    // the frame after holds no ray and no probe pass; a ray from under the ground or from beyond every level is not marched
    h.world.advance_tick();
    std::vector<std::uint8_t> img;
    JAGE_CHECK(h.renderer->render_to_image(h.world, lit, img, h.error) && h.renderer->scene_clipmap()->stats().probe_rays == 0);
    const rn::ClipmapRay odd[3] = {{{12.0, -0.06, 9.0}, {0, 1, 0}}, {{12.0, 5000.0, 9.0}, {0, -1, 0}}, {{12.0, 30.0, 9.0}, {0, 1, 0}}};
    std::vector<rn::ClipmapRayResult> met;
    JAGE_CHECK(rn::trace_clipmap_rays(*h.renderer, h.world, lit, odd, met, h.error) && met.size() == 3);
    if (met.size() != 3) return;
    std::printf("    a ray from under the ground: %s; from 5 km up: %s; upwards from 30 m: %s with the sky's radiance %.4f %.4f %.4f\n", std::string(rn::clipmap_ray_outcome_name(met[0].outcome)).c_str(),
                std::string(rn::clipmap_ray_outcome_name(met[1].outcome)).c_str(), std::string(rn::clipmap_ray_outcome_name(met[2].outcome)).c_str(), static_cast<double>(met[2].radiance[0]),
                static_cast<double>(met[2].radiance[1]), static_cast<double>(met[2].radiance[2]));
    JAGE_CHECK(met[0].outcome == rn::ClipmapRayOutcome::Solid && met[1].outcome == rn::ClipmapRayOutcome::Outside && met[2].outcome == rn::ClipmapRayOutcome::Sky && luma_of(met[2].radiance) > 0 && met[2].distance < 0);
    std::vector<rn::ClipmapRayResult> none;
    JAGE_CHECK(!h.renderer->scene_clipmap()->ray_results(none, h.error) && none.empty());
    const std::vector<rn::ClipmapRay> many(rn::kClipmapProbeRays + 1);
    JAGE_CHECK(!h.renderer->scene_clipmap()->trace_rays(many, h.error) && !h.renderer->scene_clipmap()->trace_rays({}, h.error));
    // results nobody read do not answer for the next call's rays, which no frame has traced yet
    rn::SceneClipmap* c = h.renderer->scene_clipmap();
    const rn::ClipmapRay up[1] = {{{12.0, 30.0, 9.0}, {0, 1, 0}}}, down[2] = {{{12.0, 30.0, 9.0}, {0, -1, 0}}, {{12.0, 20.0, 9.0}, {0, -1, 0}}};
    h.world.advance_tick();
    JAGE_CHECK(c->trace_rays(up, h.error) && h.renderer->render_to_image(h.world, lit, img, h.error) && c->stats().probe_rays == 1);
    JAGE_CHECK(c->trace_rays(down, h.error) && !c->ray_results(none, h.error) && none.empty());
    h.world.advance_tick();
    JAGE_CHECK(h.renderer->render_to_image(h.world, lit, img, h.error) && c->ray_results(none, h.error) && none.size() == 2);
    for (const rn::ClipmapRayResult& hit : none) JAGE_CHECK(hit.outcome == rn::ClipmapRayOutcome::Hit);
    // a direction whose square a float cannot hold is refused, as one of no length is
    for (const float length : {0.0f, 1e-20f, 1e20f, std::numeric_limits<float>::quiet_NaN()}) {
        const rn::ClipmapRay faint[1] = {{{12.0, 30.0, 9.0}, {length, 0, 0}}};
        JAGE_CHECK(!c->trace_rays(faint, h.error) && h.error.find("no direction") != std::string::npos);
    }
}

// A black wall of 12 cm with a panel of emission 5 on its -z face: a ray onto the panel reads it, a ray onto the wall's back none of it.
JAGE_TEST(clipmapgpu, a_ray_onto_the_back_of_a_wall_reads_none_of_the_panel_on_its_front) {
    Jobs jobs;
    Harness h(rn::ClipmapSceneKind::Overhang, rn::SceneClipmapTier::High);
    if (!jage::test::require_graphics_device(h.dev, "scene clipmap")) return;
    if (rn::refusal_test::skips(*h.dev, "gi.scene_clipmap")) return;
    JAGE_CHECK(h.ok);
    rn::RenderSettings lit = h.settings;
    lit.gi_bounce = rn::GiBounce::Pixel;
    const std::uint32_t black = flat_material(*h.renderer, "clipmap-test/black-wall", 0.0f, 0.0f), glow = flat_material(*h.renderer, "clipmap-test/glow-front", 0.0f, 5.0f);
    JAGE_CHECK(black != 0 && glow != 0);
    add_box(h, 77021, {12.0f, 1.0f, 12.12f}, {3.0f, 2.0f, 0.12f}, black);
    add_box(h, 77023, {12.0f, 1.0f, 12.04f}, {1.0f, 1.0f, 0.04f}, glow);
    h.world.get<scn::Transform>(h.scene.camera)->position = {12.0f, 1.6f, 11.0f};
    std::uint32_t frames = 0;
    JAGE_CHECK(rn::settle_clipmap(*h.renderer, h.world, lit, 3600, frames, h.error));
    const rn::ClipmapRay rays[2] = {{{12.0, 1.0, 11.0}, {0, 0, 1}}, {{12.0, 1.0, 13.2}, {0, 0, -1}}};
    std::vector<rn::ClipmapRayResult> hits;
    JAGE_CHECK(rn::trace_clipmap_rays(*h.renderer, h.world, lit, rays, hits, h.error) && hits.size() == 2);
    if (hits.size() != 2) return;
    const double front = luma_of(hits[0].radiance), back = luma_of(hits[1].radiance);
    std::printf("    the ray onto the panel %s at %.3f m reads %.5f, the ray onto the wall's back %s at %.3f m reads %.6f; %s\n", std::string(rn::clipmap_ray_outcome_name(hits[0].outcome)).c_str(),
                static_cast<double>(hits[0].distance), front, std::string(rn::clipmap_ray_outcome_name(hits[1].outcome)).c_str(), static_cast<double>(hits[1].distance), back, h.error.c_str());
    JAGE_CHECK(hits[0].outcome == rn::ClipmapRayOutcome::Hit && hits[1].outcome == rn::ClipmapRayOutcome::Hit && hits[0].level == 0 && hits[1].level == 0);
    JAGE_CHECK(front > 1.0 && back >= 0 && back <= front * 1e-3);
}

// A ray that leaves the clipmap reads the sky's radiance along it: under a uniform sky of 0.5 that is 0.5 in every direction.
JAGE_TEST(clipmapgpu, a_ray_into_a_uniform_sky_reads_the_skys_radiance) {
    Jobs jobs;
    GiHarness h(rn::GiSceneKind::Bleed, rn::SceneClipmapTier::Low);
    if (!jage::test::require_graphics_device(h.dev, "scene clipmap")) return;
    if (rn::refusal_test::skips(*h.dev, "gi.scene_clipmap")) return;
    JAGE_CHECK(h.ok);
    std::uint32_t frames = 0;
    JAGE_CHECK(rn::settle_clipmap(*h.renderer, h.world, h.settings, 3600, frames, h.error));
    const rn::ClipmapRay rays[4] = {{{0, 2, 8}, {0, 1, 0}}, {{0, 2, 8}, {1, 1, 0}}, {{0, 2, 8}, {0, 0.2f, 1}}, {{0, 2, 8}, {-1, 2, -1}}};
    std::vector<rn::ClipmapRayResult> hits;
    JAGE_CHECK(rn::trace_clipmap_rays(*h.renderer, h.world, h.settings, rays, hits, h.error) && hits.size() == 4);
    for (const rn::ClipmapRayResult& hit : hits) {
        std::printf("    %s: radiance %.5f %.5f %.5f (the sky's %.2f)\n", std::string(rn::clipmap_ray_outcome_name(hit.outcome)).c_str(), static_cast<double>(hit.radiance[0]), static_cast<double>(hit.radiance[1]),
                    static_cast<double>(hit.radiance[2]), h.scene.desc.sky[0]);
        JAGE_CHECK(hit.outcome == rn::ClipmapRayOutcome::Sky);
        for (std::size_t k = 0; k < 3; ++k) JAGE_CHECK(std::fabs(static_cast<double>(hit.radiance[k]) - h.scene.desc.sky[k]) <= 0.02 * h.scene.desc.sky[k]);
    }
}

// A panel of emission 10 on the outer +z face of the rooms with walls of 12.5 and 25 cm: the room behind it reads none of it, by rays and in view 17.
JAGE_TEST(clipmapgpu, an_emissive_panel_on_a_12_5_and_a_25_cm_wall_leaves_the_room_behind_it_dark) {
    Jobs jobs;
    Harness h(rn::ClipmapSceneKind::ThinWalls, rn::SceneClipmapTier::High);
    if (!jage::test::require_graphics_device(h.dev, "scene clipmap")) return;
    if (rn::refusal_test::skips(*h.dev, "gi.scene_clipmap")) return;
    JAGE_CHECK(h.ok && h.scene.interiors.size() == 4);
    if (h.scene.interiors.size() != 4) return;
    rn::RenderSettings lit = h.settings;
    lit.gi_bounce = rn::GiBounce::Pixel;
    const std::uint32_t glow = flat_material(*h.renderer, "clipmap-test/glow-10", 0.5f, 10.0f);
    JAGE_CHECK(glow != 0);
    const float walls[4] = {0.02f, 0.06f, 0.125f, 0.25f};
    for (const std::size_t room : {std::size_t{2}, std::size_t{3}}) {
        const std::array<float, 6>& box = h.scene.interiors[room];
        const float cx = (box[0] + box[3]) * 0.5f, cy = (box[1] + box[4]) * 0.5f, cz = (box[2] + box[5]) * 0.5f, face = box[5] + walls[room];
        add_box(h, 77030 + room * 10, {cx, cy, face + 0.025f}, {1.0f, 1.0f, 0.05f}, glow);
        // the camera in the room, so level 0 holds the wall, the panel and the room
        h.world.get<scn::Transform>(h.scene.camera)->position = {cx, cy, cz};
        std::uint32_t frames = 0;
        JAGE_CHECK(rn::settle_clipmap(*h.renderer, h.world, lit, 3600, frames, h.error));
        // 256 rays from the room's centre about +z, towards the wall the panel is on, and one from 1 m before the panel onto it
        std::vector<rn::ClipmapRay> rays(256, rn::ClipmapRay{{static_cast<double>(cx), static_cast<double>(cy), static_cast<double>(cz)}, {0, 0, 1}});
        const std::vector<std::array<float, 3>> dirs = rn::clipmap_cosine_directions({0, 0, 1}, 256);
        for (std::size_t i = 0; i < rays.size(); ++i) rays[i].direction = dirs[i];
        rays.push_back(rn::ClipmapRay{{static_cast<double>(cx), static_cast<double>(cy), static_cast<double>(face) + 1.05}, {0, 0, -1}});
        std::vector<rn::ClipmapRayResult> hits;
        JAGE_CHECK(rn::trace_clipmap_rays(*h.renderer, h.world, lit, rays, hits, h.error) && hits.size() == 257);
        if (hits.size() != 257) return;
        double inside = 0;
        std::uint32_t inside_hits = 0;
        for (std::size_t i = 0; i < 256; ++i) {
            inside = std::max(inside, luma_of(hits[i].radiance));
            if (hits[i].outcome == rn::ClipmapRayOutcome::Hit) ++inside_hits;
        }
        const double front = luma_of(hits[256].radiance);
        const float seen_back = cell_light(h, {cx, cy, box[5]}, {0, 0, -1}, 1.5f), seen_front = cell_light(h, {cx, cy, face + 0.05f}, {0, 0, 1});
        std::printf("    %.1f cm wall: the panel's ray reads %.4f (%s at %.3f m), 256 rays in the room at most %.6f (%u hits): %.4f %%; view 17 the panel %.4f, the room's wall %.6f: %.4f %%; %s\n",
                    static_cast<double>(walls[room]) * 100.0, front, std::string(rn::clipmap_ray_outcome_name(hits[256].outcome)).c_str(), static_cast<double>(hits[256].distance), inside, inside_hits,
                    front > 0 ? 100.0 * inside / front : -1.0, static_cast<double>(seen_front), static_cast<double>(seen_back), seen_front > 0 ? 100.0 * static_cast<double>(seen_back / seen_front) : -1.0,
                    h.error.c_str());
        // the panel's cells hold its emission over all of their surface, so its face reads less than 10 and far more than the sunlit court
        JAGE_CHECK(hits[256].outcome == rn::ClipmapRayOutcome::Hit && front > 1.0 && inside_hits == 256 && inside <= 0.005 * front);
        JAGE_CHECK(seen_front > 1.0f && seen_back >= 0 && seen_back <= 0.005f * seen_front);
    }
}

// A level's light is read only where its bricks were lit: nothing before the level's first whole walk, and after a scroll not the entering slab.
JAGE_TEST(clipmapgpu, a_levels_light_is_read_only_once_its_bricks_were_lit) {
    Jobs jobs;
    Harness h(rn::ClipmapSceneKind::Overhang, rn::SceneClipmapTier::High);
    if (!jage::test::require_graphics_device(h.dev, "scene clipmap")) return;
    if (rn::refusal_test::skips(*h.dev, "gi.scene_clipmap")) return;
    JAGE_CHECK(h.ok && h.settle());
    rn::RenderSettings lit = h.settings;
    lit.gi_bounce = rn::GiBounce::Pixel;
    lit.debug_view = rn::kClipmapLightDebugView;
    h.world.get<rn::Camera>(h.scene.camera)->post_processing = false;
    // the mean of view 17 over the frame: the sunlit ground fills most of it
    const auto view_mean = [&](const rn::RenderSettings& s, double& mean) {
        std::vector<float> px;
        h.world.advance_tick();
        if (!h.renderer->render_to_float(h.world, s, px, h.error)) return false;
        mean = 0;
        for (std::size_t i = 0; i + 3 < px.size(); i += 4) mean += static_cast<double>(px[i]) + static_cast<double>(px[i + 1]) + static_cast<double>(px[i + 2]);
        mean /= static_cast<double>(std::max<std::size_t>(px.size() / 4, 1)) * 3.0;
        return true;
    };
    rn::RenderSettings unlit = h.settings;
    unlit.debug_view = rn::kClipmapLightDebugView;
    double dark = 0;
    JAGE_CHECK(view_mean(unlit, dark) && dark > 0);
    const std::int32_t cells = static_cast<std::int32_t>(rn::scene_clipmap_tier_params(h.settings.scene_clipmap).voxels / 2);
    const auto whole = [cells](const std::array<std::int32_t, 6>& b) { return b[0] == 0 && b[1] == 0 && b[2] == 0 && b[3] == cells && b[4] == cells && b[5] == cells; };
    const auto empty = [](const std::array<std::int32_t, 6>& b) { return b[3] <= b[0]; };
    std::uint32_t before_light = 0, lit_before = 0, frames = 0;
    double bright = 0;
    for (; frames < 600; ++frames) {
        double mean = 0;
        JAGE_CHECK(view_mean(lit, mean));
        const rn::SceneClipmapStats st = h.renderer->scene_clipmap()->stats();
        bool none = true;
        for (std::uint32_t l = 0; l < st.levels; ++l) none = none && empty(st.lit[l]);
        if (none) {
            // bricks are lit in these frames and no reader takes them yet: the view stays what it is without light
            ++before_light;
            lit_before += st.light_bricks;
            JAGE_CHECK(mean == dark);
        }
        bright = mean;
        if (st.light_walks_owed == 0) break;
    }
    const rn::SceneClipmapStats done = h.renderer->scene_clipmap()->stats();
    std::printf("    %u frames with no light box while %u bricks were lit; view 17 without light %.5f, lit %.5f after %u frames\n", before_light, lit_before, dark, bright, frames);
    JAGE_CHECK(before_light >= 1 && lit_before > 0 && bright > dark * 1.5);
    for (std::uint32_t l = 0; l < done.levels; ++l) JAGE_CHECK(whole(done.lit[l]));
    // one brick along x: level 0 scrolls, and its light box leaves the entering slab out until its bricks are lit
    const jage::schema::Vec3 at = h.world.get<scn::Transform>(h.scene.camera)->position;
    h.world.get<scn::Transform>(h.scene.camera)->position = {at.x + 2.5f, at.y, at.z};
    std::uint32_t narrowed = 0, scrolled = 0;
    bool back = false;
    for (std::uint32_t f = 0; f < 600 && !back; ++f) {
        double mean = 0;
        JAGE_CHECK(view_mean(lit, mean));
        const rn::SceneClipmapStats st = h.renderer->scene_clipmap()->stats();
        scrolled += st.recentred;
        if (scrolled > 0 && !whole(st.lit[0])) {
            ++narrowed;
            JAGE_CHECK(!empty(st.lit[0]) && st.lit[0][3] - st.lit[0][0] == cells - static_cast<std::int32_t>(rn::kClipmapCellsPerBrick) && st.lit[0][4] - st.lit[0][1] == cells);
        }
        back = scrolled > 0 && narrowed > 0 && whole(st.lit[0]);
    }
    std::printf("    after a step of 2.5 m: %u recentres, the light box of level 0 one brick short for %u frames\n", scrolled, narrowed);
    JAGE_CHECK(scrolled > 0 && narrowed >= 1 && back);
    h.world.get<rn::Camera>(h.scene.camera)->post_processing = true;
}

// Two renderers that draw the same frames hold the same light: the walk is CPU state in integers and every sum runs in a fixed order.
JAGE_TEST(clipmapgpu, two_runs_of_the_same_frames_give_the_same_light_digest) {
    Jobs jobs;
    std::uint64_t light[2] = {0, 0}, geometry[2] = {0, 0};
    std::uint32_t frames[2] = {0, 0};
    for (int run = 0; run < 2; ++run) {
        Harness h(rn::ClipmapSceneKind::Window, rn::SceneClipmapTier::High);
        if (!jage::test::require_graphics_device(h.dev, "scene clipmap")) return;
        if (rn::refusal_test::skips(*h.dev, "gi.scene_clipmap")) return;
        JAGE_CHECK(h.ok);
        h.settings.gi_bounce = rn::GiBounce::Pixel;
        const std::vector<jage::ecs::TypeId> types = {jage::ecs::type_id<scn::Transform>(), jage::ecs::type_id<rn::Light>()};
        const jage::ecs::Entity lamp = h.world.create(types);
        h.world.get<scn::Transform>(lamp)->position = {1.0f, 2.0f, -1.0f};
        rn::Light* l = h.world.get<rn::Light>(lamp);
        l->kind = rn::LightKind::Point; l->intensity = 800; l->range = 6; l->shadows = false;
        h.world.advance_tick();
        JAGE_CHECK(rn::settle_clipmap(*h.renderer, h.world, h.settings, 3600, frames[run], h.error));
        JAGE_CHECK(h.renderer->scene_clipmap()->light_digest(light[run], h.error) && h.renderer->scene_clipmap()->digest(geometry[run], h.error));
    }
    std::printf("    light digests %016" PRIx64 " and %016" PRIx64 " after %u and %u frames\n", light[0], light[1], frames[0], frames[1]);
    JAGE_CHECK(light[0] != 0 && light[0] == light[1] && geometry[0] == geometry[1] && frames[0] == frames[1]);
}

namespace {
std::uint64_t clipmap_device_bytes(jage::rhi::Device& dev, bool include_deferred = false) {
    std::uint64_t bytes = 0;
    for (const jage::rhi::MemoryUse& u : dev.memory_by_name()) {
        if (!include_deferred && u.deferred) continue;
        if (u.name.starts_with("clipmap-")) bytes += u.bytes;
    }
    return bytes;
}
}  // namespace

JAGE_TEST(clipmapgpu, non_gi_scene_allocates_no_clipmap_and_dynamic_gi_toggle_releases_and_rebuilds) {
    Jobs jobs;
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("clipmap-dynamic-gi", true);
    if (!jage::test::require_graphics_device(dev, "scene clipmap dynamic_gi")) return;
    const bool metal = dev->capabilities().backend == jage::rhi::Backend::Metal;

    // Assertion (1): scene without Environment::dynamic_gi at medium and high allocates nothing and runs 0 compute passes.
    for (const rn::SceneClipmapTier tier : {rn::SceneClipmapTier::Medium, rn::SceneClipmapTier::High}) {
        rn::Renderer renderer(*dev);
        std::string error;
        JAGE_CHECK(renderer.init(error) && error.empty());
        jage::ecs::World world;
        rn::ClipmapScene scene;
        JAGE_CHECK(rn::build_clipmap_scene(renderer, world, rn::ClipmapSceneKind::ClosedRoom, scene, error));
        world.get<rn::Environment>(scene.environment)->dynamic_gi = false;
        rn::RenderSettings s = rn::test_scene_settings();
        s.width = 160; s.height = 90; s.msaa = 1;
        s.sky_gpu_tables = false;
        s.scene_clipmap = tier;
        s.dynamic_gi = false;
        std::vector<std::uint8_t> img;
        world.advance_tick();
        JAGE_CHECK(renderer.render_to_image(world, s, img, error));
        dev->wait_idle();
        JAGE_CHECK(renderer.scene_clipmap() == nullptr);
        JAGE_CHECK(clipmap_device_bytes(*dev, true) == 0);
        JAGE_CHECK(dev->frame_stats().compute_encoders == 0);
        JAGE_CHECK(renderer.stats().scene_clipmap == rn::SceneClipmapTier::Off);
        JAGE_CHECK(renderer.sky_light_settled());
    }

    if (rn::refusal_test::skips(*dev, "gi.scene_clipmap")) return;
    // Assertion (2): toggling Environment::dynamic_gi true -> false releases all clipmap-* textures after idle; false -> true rebuilds identically.
    {
        const rn::SceneClipmapTier tier = metal ? rn::SceneClipmapTier::Medium : rn::SceneClipmapTier::Low;
        rn::Renderer renderer(*dev);
        std::string error;
        JAGE_CHECK(renderer.init(error) && error.empty());
        jage::ecs::World world;
        rn::ClipmapScene scene;
        JAGE_CHECK(rn::build_clipmap_scene(renderer, world, rn::ClipmapSceneKind::Window, scene, error));
        rn::RenderSettings s = rn::test_scene_settings();
        s.width = 160; s.height = 90; s.msaa = 1;
        s.sky_gpu_tables = false;
        s.scene_clipmap = tier;
        s.dynamic_gi = false;

        world.get<rn::Environment>(scene.environment)->dynamic_gi = true;
        std::uint32_t settled = 0;
        JAGE_CHECK(rn::settle_clipmap(renderer, world, s, 900, settled, error));
        std::uint64_t fresh_digest = 0;
        JAGE_CHECK(renderer.scene_clipmap() != nullptr && renderer.scene_clipmap()->digest(fresh_digest, error) && fresh_digest != 0);
        dev->wait_idle();
        const std::uint64_t fresh_bytes = clipmap_device_bytes(*dev, false);
        JAGE_CHECK(fresh_bytes > 0 && renderer.stats().scene_clipmap == tier);

        world.get<rn::Environment>(scene.environment)->dynamic_gi = false;
        std::vector<std::uint8_t> img;
        // Three frames drain Renderer::frame_buffers_[frame_ % 3], plus one settled frame for RHI deferred release.
        for (int f = 0; f < 4; ++f) {
            world.advance_tick();
            JAGE_CHECK(renderer.render_to_image(world, s, img, error));
            dev->wait_idle();
            JAGE_CHECK(renderer.scene_clipmap() == nullptr);
            JAGE_CHECK(renderer.stats().scene_clipmap == rn::SceneClipmapTier::Off);
            JAGE_CHECK(dev->frame_stats().compute_encoders == 0);
        }
        JAGE_CHECK(clipmap_device_bytes(*dev, true) == 0);

        world.get<rn::Environment>(scene.environment)->dynamic_gi = true;
        JAGE_CHECK(rn::settle_clipmap(renderer, world, s, 900, settled, error));
        std::uint64_t rebuilt_digest = 0;
        JAGE_CHECK(renderer.scene_clipmap() != nullptr && renderer.scene_clipmap()->digest(rebuilt_digest, error));
        dev->wait_idle();
        const std::uint64_t rebuilt_bytes = clipmap_device_bytes(*dev, false);
        JAGE_CHECK(rebuilt_bytes == fresh_bytes && rebuilt_digest == fresh_digest);
    }

    // Assertion (2b): unbound-target camera (frame-no-camera path) updates stats_.scene_clipmap on both toggles in begin_frame.
    {
        const rn::SceneClipmapTier tier = rn::SceneClipmapTier::Low;
        rn::Renderer renderer(*dev);
        std::string error;
        JAGE_CHECK(renderer.init(error) && error.empty());
        jage::ecs::World world;
        rn::ClipmapScene scene;
        JAGE_CHECK(rn::build_clipmap_scene(renderer, world, rn::ClipmapSceneKind::ClosedRoom, scene, error));
        world.get<rn::Camera>(scene.camera)->target_texture.id = 99;
        rn::RenderSettings s = rn::test_scene_settings();
        s.width = 160; s.height = 90; s.msaa = 1;
        s.sky_gpu_tables = false;
        s.scene_clipmap = tier;
        s.dynamic_gi = false;

        std::vector<std::uint8_t> img;
        world.get<rn::Environment>(scene.environment)->dynamic_gi = true;
        world.advance_tick();
        JAGE_CHECK(renderer.render_to_image(world, s, img, error));
        dev->wait_idle();
        JAGE_CHECK(renderer.scene_clipmap() != nullptr && renderer.stats().scene_clipmap == tier);

        world.get<rn::Environment>(scene.environment)->dynamic_gi = false;
        world.advance_tick();
        JAGE_CHECK(renderer.render_to_image(world, s, img, error));
        dev->wait_idle();
        JAGE_CHECK(renderer.scene_clipmap() == nullptr && renderer.stats().scene_clipmap == rn::SceneClipmapTier::Off);
    }

    // Assertion (3): explicit RenderSettings::dynamic_gi = true allocates clipmap and matches digest without an Environment component.
    {
        const rn::SceneClipmapTier tier = rn::SceneClipmapTier::Low;
        std::uint64_t env_digest = 0, setting_digest = 0;
        for (const bool use_env : {true, false}) {
            rn::Renderer renderer(*dev);
            std::string error;
            JAGE_CHECK(renderer.init(error) && error.empty());
            jage::ecs::World world;
            rn::ClipmapScene scene;
            JAGE_CHECK(rn::build_clipmap_scene(renderer, world, rn::ClipmapSceneKind::ClosedRoom, scene, error));
            rn::RenderSettings s = rn::test_scene_settings();
            s.width = 160; s.height = 90; s.msaa = 1;
            s.scene_clipmap = tier;
            if (use_env) {
                world.get<rn::Environment>(scene.environment)->dynamic_gi = true;
                s.dynamic_gi = false;
            } else {
                world.destroy(scene.environment);
                s.dynamic_gi = true;
            }
            std::uint32_t settled = 0;
            JAGE_CHECK(rn::settle_clipmap(renderer, world, s, 900, settled, error));
            JAGE_CHECK(renderer.scene_clipmap() != nullptr && renderer.stats().scene_clipmap == tier);
            std::uint64_t d = 0;
            JAGE_CHECK(renderer.scene_clipmap()->digest(d, error) && d != 0);
            if (use_env) env_digest = d; else setting_digest = d;
        }
        JAGE_CHECK(env_digest != 0 && env_digest == setting_digest);
    }

    // Assertion (5a): fixed per-tier clipmap budget adder >= formula and >= live clipmap-* GPU allocation.
    JAGE_CHECK(rn::scene_clipmap_budget_bytes(rn::SceneClipmapTier::Off) == 0);
    for (const rn::SceneClipmapTier tier : {rn::SceneClipmapTier::Low, rn::SceneClipmapTier::Medium, rn::SceneClipmapTier::High}) {
        JAGE_CHECK(rn::scene_clipmap_budget_bytes(tier) >= rn::scene_clipmap_gpu_bytes(tier));
        if (dev->capabilities().software && tier != rn::SceneClipmapTier::Low) continue;
        rn::Renderer renderer(*dev);
        std::string error;
        JAGE_CHECK(renderer.init(error) && error.empty());
        jage::ecs::World world;
        rn::ClipmapScene scene;
        JAGE_CHECK(rn::build_clipmap_scene(renderer, world, rn::ClipmapSceneKind::ClosedRoom, scene, error));
        rn::RenderSettings s = rn::test_scene_settings();
        s.width = 160; s.height = 90; s.msaa = 1;
        s.scene_clipmap = tier;
        s.dynamic_gi = true;
        s.gi_bounce = rn::GiBounce::Pixel;
        std::vector<std::uint8_t> img;
        world.advance_tick();
        JAGE_CHECK(renderer.render_to_image(world, s, img, error));
        dev->wait_idle();
        const std::uint64_t live = clipmap_device_bytes(*dev, false);
        JAGE_CHECK(renderer.scene_clipmap() != nullptr && renderer.scene_clipmap()->stats().gpu_bytes == rn::scene_clipmap_gpu_bytes(tier) && live >= renderer.scene_clipmap()->stats().gpu_bytes);
        const std::uint64_t adder = rn::scene_clipmap_budget_bytes(tier);
        std::printf("    clipmap adder tier %s: live %.2f MiB (%" PRIu64 " B) <= adder %.2f MiB (%" PRIu64 " B)\n",
                    std::string(rn::scene_clipmap_tier_name(tier)).c_str(), static_cast<double>(live) / 1048576.0, live,
                    static_cast<double>(adder) / 1048576.0, adder);
        JAGE_CHECK(live > 0 && adder >= live);
    }
}

// Settled clipmap releases empty and uploaded CPU brick buffers and fits the budget adder on every tier.
JAGE_TEST(clipmapgpu, settled_clipmap_releases_brick_buffers_and_fits_budget_adder) {
    Jobs jobs;
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("clipmap-budget", true);
    if (!jage::test::require_graphics_device(dev, "scene clipmap")) return;
    if (rn::refusal_test::skips(*dev, "gi.scene_clipmap")) return;
    for (const rn::SceneClipmapTier tier : {rn::SceneClipmapTier::Low, rn::SceneClipmapTier::Medium, rn::SceneClipmapTier::High}) {
        if (dev->capabilities().software && tier != rn::SceneClipmapTier::Low) continue;
        rn::Renderer renderer(*dev);
        std::string error;
        JAGE_CHECK(renderer.init(error) && error.empty());
        jage::ecs::World world;
        rn::ClipmapScene scene;
        JAGE_CHECK(rn::build_clipmap_scene(renderer, world, rn::ClipmapSceneKind::Street, scene, error));
        rn::RenderSettings s = rn::test_scene_settings();
        s.width = 160; s.height = 90; s.msaa = 1;
        s.scene_clipmap = tier;
        s.dynamic_gi = true;
        s.gi_bounce = rn::GiBounce::Pixel;
        std::uint32_t settled = 0;
        JAGE_CHECK(rn::settle_clipmap(renderer, world, s, 1800, settled, error));
        dev->wait_idle();
        JAGE_CHECK(renderer.scene_clipmap() != nullptr);
        const rn::SceneClipmapStats st = renderer.scene_clipmap()->stats();
        const std::uint64_t live = clipmap_device_bytes(*dev, false);
        const std::uint64_t adder = rn::scene_clipmap_budget_bytes(tier);
        const std::uint64_t cpu_bound = 1536ull << 10;
        std::printf("    street tier %s: settled=%u bricks=%u cpu=%.3f MiB (bound %.3f MiB) live=%.2f MiB adder=%.2f MiB\n",
                    std::string(rn::scene_clipmap_tier_name(tier)).c_str(), settled, st.bricks_cached,
                    static_cast<double>(st.cpu_bytes) / 1048576.0, static_cast<double>(cpu_bound) / 1048576.0,
                    static_cast<double>(live) / 1048576.0, static_cast<double>(adder) / 1048576.0);
        JAGE_CHECK(st.bricks_cached > 0 && st.bricks_pending == 0);
        JAGE_CHECK(st.cpu_bytes <= cpu_bound);
        JAGE_CHECK(live > 0 && adder >= live + st.cpu_bytes);
    }
}

namespace {
struct ChangingSigns {
    rn::Renderer renderer;
    jage::ecs::World world;
    jage::ecs::Entity camera;
    rn::RenderSettings settings = rn::test_scene_settings();
    std::string error;
    std::vector<std::string> materials;
    std::vector<std::uint8_t> image;

    explicit ChangingSigns(jage::rhi::Device& dev) : renderer(dev) {}
    bool init(std::uint32_t count, const jage::assets::MeshPrimitive& panel, jage::schema::Vec3 single = {1, 1, -1}) {
        if (!renderer.init(error)) return false;
        rn::link_renderer_components();
        jage::scene::link_builtin_components();
        settings.width = settings.height = 64;
        settings.msaa = 1;
        settings.shadows = settings.post = false;
        settings.dynamic_gi = true;
        settings.scene_clipmap = rn::SceneClipmapTier::Low;
        camera = world.create<jage::scene::Transform, rn::Camera>();
        world.get<rn::Camera>(camera)->main = true;
        world.get<rn::Camera>(camera)->post_processing = false;
        const auto mesh = renderer.meshes().add_primitive("sign/panel", panel);
        if (!mesh) return false;
        for (std::uint32_t i = 0; i < count; ++i) {
            const auto entity = world.create<jage::scene::Transform, rn::MeshRenderer>();
            const auto centre = [](std::uint32_t k) { return 2.0f * static_cast<float>(k % 4) - 3.0f; };
            world.get<jage::scene::Transform>(entity)->position = count == 1 ? single : jage::schema::Vec3{centre(i), centre(i / 4), centre(i / 16)};
            rn::MeshRenderer& mr = *world.get<rn::MeshRenderer>(entity);
            mr.mesh.id = 81000 + 2 * i;
            mr.material.id = mr.mesh.id + 1;
            materials.push_back("sign/colour-" + std::to_string(i));
            renderer.bind_mesh(mr.mesh.id, mesh);
            renderer.bind_material(mr.material.id, flat_material(renderer, materials.back().c_str(), 0, 1));
        }
        return true;
    }
    void paint(std::uint32_t frame) {
        const float value = static_cast<float>(frame) / 255.0f;
        for (const auto& name : materials) (void)flat_material(renderer, name.c_str(), value, 1 + value);
    }
    bool draw() {
        world.advance_tick();
        return renderer.render_to_image(world, settings, image, error) && renderer.scene_clipmap();
    }
    // The albedo byte identifies the frame whose sources the job read.
    bool colours_from(std::uint32_t first, std::uint32_t last, std::uint32_t levels = 4) {
        bool ok = true;
        for (std::uint32_t l = 0; l < levels; ++l) {
            rn::SceneClipmap::Readback rb;
            if (!renderer.scene_clipmap()->read_level(l, rb, error, true)) return false;
            std::uint32_t lo = 255, hi = 0, cells = 0;
            for (std::size_t i = 0; i + 3 < rb.surface.size(); i += 4) {
                if ((rb.surface[i + 3] & 1u) == 0) continue;
                const std::uint32_t value = rb.surface[i] & 255u;
                lo = std::min(lo, value);
                hi = std::max(hi, value);
                ++cells;
            }
            std::printf("    level %u: %u surface cells from frames %u to %u (wanted %u to %u)\n", l, cells, lo, hi, first, last);
            ok = ok && cells > 0 && lo >= first && hi <= last;
        }
        return ok;
    }
};
}  // namespace

JAGE_TEST(clipmapjobs, a_live_frame_keeps_a_busy_repaint_across_a_step_and_another_edit) {
    const jage::jobs::ScopedStart jobs(4);
    auto dev = jage::test::try_create_native_device("clipmap-repaint", true);
    if (!jage::test::require_graphics_device(dev, "scene clipmap") || rn::refusal_test::skips(*dev, "gi.scene_clipmap")) return;
    ChangingSigns signs(*dev);
    const bool ready = signs.init(1, rn::make_cube(0.75f), {-1, 1, 1});
    JAGE_CHECK(ready);
    if (!ready) return;
    const auto source = std::make_shared<HeldBrick>();
    source->release();
    signs.renderer.add_clipmap_provider(source.get());
    std::uint32_t settled = 0;
    JAGE_CHECK(rn::settle_clipmap(signs.renderer, signs.world, signs.settings, 600, settled, signs.error));
    auto* clipmap = signs.renderer.scene_clipmap();
    JAGE_CHECK(clipmap != nullptr);
    if (!clipmap) return;
    const auto origin = clipmap->window_origin(0);
    const auto paint_live = [&](std::uint32_t colour) {
        signs.paint(colour);
        const jage::core::FrameThread frame("the test's frame");
        JAGE_CHECK(signs.draw());
    };
    source->hold_next();
    jage::core::reset_frame_load_waits();
    paint_live(1);
    JAGE_CHECK(source->started());
    signs.world.get<jage::scene::Transform>(signs.camera)->position.x = -2;
    paint_live(2);
    const bool held = source->release();
    const auto waits = jage::core::frame_load_waits();
    const auto step = origin.x - clipmap->window_origin(0).x;
    std::printf("    repaint held %d, waits %" PRIu64 ", step %d, pending %u\n", held ? 1 : 0, waits.count, step, clipmap->stats().bricks_pending);
    JAGE_CHECK(held && waits.count == 0 && clipmap->stats().bricks_pending > 0);
    JAGE_CHECK(step == static_cast<std::int32_t>(rn::kClipmapBrick));
    JAGE_CHECK(signs.draw() && signs.colours_from(1, 1, 1));
    JAGE_CHECK(rn::settle_clipmap(signs.renderer, signs.world, signs.settings, 600, settled, signs.error));
    JAGE_CHECK(signs.colours_from(2, 2));
    signs.renderer.remove_clipmap_provider(source.get());
}

JAGE_TEST(clipmapgpu, every_level_builds_and_takes_turns_repainting_one_dense_sign) {
    Jobs jobs;
    auto dev = jage::test::try_create_native_device("clipmap-sign", true);
    if (!jage::test::require_graphics_device(dev, "scene clipmap") || rn::refusal_test::skips(*dev, "gi.scene_clipmap")) return;
    ChangingSigns signs(*dev);
    auto panel = rn::make_terrain_mesh(1.5f, 1.5f, 317, 0);
    panel.indices.resize(3 * 199999);  // the source and its triangles fill one frame on every level
    const bool ready = signs.init(1, panel);
    JAGE_CHECK(ready);
    if (!ready) return;
    constexpr std::uint32_t bound = 192;
    std::uint32_t built = 0, frame = 0, mask = 0;
    std::uint64_t cold = 0, peak = 0;
    while (frame < bound + 4 && (!built || frame < built + 4)) {
        signs.paint(++frame);
        const bool drawn = signs.draw();
        JAGE_CHECK(drawn);
        if (!drawn) return;
        const auto& st = signs.renderer.scene_clipmap()->stats();
        if (frame == 1) cold = st.triangles;
        else peak = std::max(peak, st.triangles);
        mask = 0;
        for (std::uint32_t l = 0; l < st.levels; ++l) {
            const auto& v = st.valid[l];
            if (v[3] - v[0] == 32 && v[4] - v[1] == 32 && v[5] - v[2] == 32) mask |= 1u << l;
        }
        if (!built && mask == 15) built = frame;
    }
    std::printf("    dense sign: built %u (bound %u), full mask %x, first frame %" PRIu64 " triangles including index, peak after %" PRIu64 "\n", built, bound, mask, cold, peak);
    JAGE_CHECK(built > 0 && built <= bound && mask == 15);
    JAGE_CHECK(cold <= rn::kClipmapTrianglesPerFrame + 199999 && peak == rn::kClipmapTrianglesPerFrame);
    if (built) JAGE_CHECK(signs.colours_from(frame - 4, frame - 1));
}

JAGE_TEST(clipmapgpu, more_changing_materials_than_upload_slots_all_reach_the_cells) {
    Jobs jobs;
    auto dev = jage::test::try_create_native_device("clipmap-signs", true);
    if (!jage::test::require_graphics_device(dev, "scene clipmap") || rn::refusal_test::skips(*dev, "gi.scene_clipmap")) return;
    ChangingSigns signs(*dev);
    const bool ready = signs.init(64, rn::make_cube(0.75f));
    JAGE_CHECK(ready);
    if (!ready) return;
    std::uint32_t settled = 0;
    JAGE_CHECK(rn::settle_clipmap(signs.renderer, signs.world, signs.settings, 600, settled, signs.error));
    std::uint32_t uploaded = 0, peak = 0;
    for (std::uint32_t frame = 1; frame <= 14; ++frame) {
        signs.paint(frame);
        const bool drawn = signs.draw();
        JAGE_CHECK(drawn);
        if (!drawn) return;
        const auto& st = signs.renderer.scene_clipmap()->stats();
        uploaded += st.bricks_uploaded;
        peak = std::max(peak, st.bricks_uploaded);
    }
    std::printf("    64 signs: %u uploads, peak %u\n", uploaded, peak);
    JAGE_CHECK(uploaded >= 88 && peak <= 16);
    JAGE_CHECK(signs.colours_from(8, 13));  // 64 + 8 + 8 + 8 bricks at 16 uploads a frame
    JAGE_CHECK(rn::settle_clipmap(signs.renderer, signs.world, signs.settings, 32, settled, signs.error));
    JAGE_CHECK(signs.colours_from(14, 14));
}

// Walking across a brick boundary while a static material revision bumps every frame still moves level 0.
JAGE_TEST(clipmapgpu, window_moves_while_a_static_material_revision_bumps_every_frame) {
    Jobs jobs;
    Harness h(rn::ClipmapSceneKind::Street, rn::SceneClipmapTier::Low, 64, 36);
    if (!jage::test::require_graphics_device(h.dev, "scene clipmap")) return;
    if (rn::refusal_test::skips(*h.dev, "gi.scene_clipmap")) return;
    JAGE_CHECK(h.ok);
    JAGE_CHECK(h.settle());
    const rn::ClipmapInt3 start_origin = h.renderer->scene_clipmap()->window_origin(0);
    const jage::schema::Vec3 eye = h.world.get<jage::scene::Transform>(h.scene.camera)->position;
    std::vector<std::uint8_t> img;
    rn::GpuMaterial m;
    m.sampler = h.renderer->textures().sampler();
    bool moved = false;
    for (int k = 1; k <= 60; ++k) {
        m.base_color[0] = 0.4f + 0.002f * static_cast<float>(k);
        m.base_color[1] = 0.4f;
        m.base_color[2] = 0.4f;
        (void)h.renderer->materials().add("clipmap/plaster", m, "Lit", false, false);
        // walk 3.0 m (1.5 level-0 bricks): across a brick boundary, below the 2-brick jump threshold
        h.world.get<jage::scene::Transform>(h.scene.camera)->position = {eye.x, eye.y, eye.z + 0.05f * static_cast<float>(k)};
        h.world.advance_tick();
        JAGE_CHECK(h.renderer->render_to_image(h.world, h.settings, img, h.error));
        if (!(h.renderer->scene_clipmap()->window_origin(0) == start_origin)) { moved = true; break; }
    }
    const rn::ClipmapInt3 end_origin = h.renderer->scene_clipmap()->window_origin(0);
    const bool stepped = std::abs(end_origin.z - start_origin.z) == static_cast<std::int32_t>(rn::kClipmapBrick);
    std::printf("    window_origin(0): (%d,%d,%d) -> (%d,%d,%d) moved=%d stepped=%d\n",
                start_origin.x, start_origin.y, start_origin.z, end_origin.x, end_origin.y, end_origin.z, moved ? 1 : 0, stepped ? 1 : 0);
    JAGE_CHECK(moved && stepped);
}

// Map colour means (manual 15, "Scene clipmap", material colours): a white material whose base map is red enters the cells red, its
// emission takes its emission map's mean, and the clipmap lists the maps its sources read with the materials and meshes that share them.
JAGE_TEST(clipmapgpu, a_textured_material_enters_the_cells_with_its_maps_mean_colour) {
    Harness h(rn::ClipmapSceneKind::ClosedRoom, rn::SceneClipmapTier::Low);
    if (!h.dev || rn::refusal_test::skips(*h.dev, "gi.scene_clipmap")) return;
    JAGE_CHECK(h.ok);
    if (!h.ok) return;
    std::vector<std::uint8_t> red(8 * 8 * 4), glow(8 * 8 * 4);
    for (std::size_t i = 0; i < 64; ++i) {
        red[i * 4] = 200; red[i * 4 + 1] = 30; red[i * 4 + 2] = 20; red[i * 4 + 3] = 255;
        glow[i * 4] = 0; glow[i * 4 + 1] = 255; glow[i * 4 + 2] = 0; glow[i * 4 + 3] = 255;
    }
    rn::TextureStore& textures = h.renderer->textures();
    const std::uint32_t base = textures.add_rgba8("clipmap-test/red", 8, 8, red, true);
    const std::uint32_t emission = textures.add_rgba8("clipmap-test/glow", 8, 8, glow, true);
    JAGE_CHECK(base != 0 && emission != 0 && textures.mean(base).known);
    rn::GpuMaterial m;
    m.sampler = textures.sampler();
    m.base_map = base;
    m.emission_map = emission;
    m.emission_color[0] = m.emission_color[1] = m.emission_color[2] = 2.0f;
    m.emission_color[3] = 1.5f;
    const rn::ClipmapColour c = rn::clipmap_material_colour(m, textures);
    const float r = jage::assets::srgb_to_linear(200.0f / 255.0f), g = jage::assets::srgb_to_linear(30.0f / 255.0f);
    std::printf("    red map: albedo %u %u %u (expected %.1f %.1f), emission %.3f %.3f %.3f\n", c.albedo[0], c.albedo[1], c.albedo[2], static_cast<double>(r) * 255.0,
                static_cast<double>(g) * 255.0, static_cast<double>(c.emission[0]), static_cast<double>(c.emission[1]), static_cast<double>(c.emission[2]));
    JAGE_CHECK(c.albedo[0] == static_cast<std::uint8_t>(std::lround(r * 255.0f)) && c.albedo[1] == static_cast<std::uint8_t>(std::lround(g * 255.0f)) && c.albedo[0] > 4 * c.albedo[1]);
    JAGE_CHECK(c.emission[0] == 0.0f && std::fabs(c.emission[1] - 3.0f) < 1e-5f && c.emission[2] == 0.0f);
    // the room's plaster takes the maps: the clipmap's sources read them
    m.base_map = base;
    m.emission_map = 0;
    m.emission_color[3] = 0.0f;
    (void)h.renderer->materials().add("clipmap/plaster", m, "Lit", false, false);
    JAGE_CHECK(h.settle());
    // the cells of the room's walls hold the map's red: albedo r over g as the cells store it
    rn::SceneClipmap::Readback rb;
    JAGE_CHECK(h.renderer->scene_clipmap()->read_level(0, rb, h.error, true));
    std::size_t surfaces = 0, red_cells = 0;
    for (std::size_t i = 0; i + 3 < rb.surface.size(); i += 4) {
        if ((rb.surface[i + 3] & 1u) == 0) continue;
        ++surfaces;
        const std::uint32_t a = rb.surface[i], cr = a & 255u, cg = (a >> 8) & 255u;
        if (cr > 4 * cg && cr > 0) ++red_cells;
    }
    std::printf("    level 0: %zu surface cells, %zu of them red\n", surfaces, red_cells);
    JAGE_CHECK(surfaces > 0 && red_cells >= 500);
    const std::vector<rn::ClipmapMap> maps = h.renderer->scene_clipmap()->maps(*h.renderer);
    for (const rn::ClipmapMap& e : maps) std::printf("    map %s: mean %.4f %.4f %.4f, %u materials, %u meshes\n", e.key.c_str(), static_cast<double>(e.mean[0]), static_cast<double>(e.mean[1]), static_cast<double>(e.mean[2]), e.materials, e.meshes);
    JAGE_CHECK(maps.size() == 1 && maps[0].texture == base && maps[0].key == "clipmap-test/red" && maps[0].has_mean && maps[0].materials == 1 && maps[0].meshes >= 1);
}

namespace {
namespace sg = jage::shadergraph;
namespace json = jage::core::json;
using MaterialMaker = std::function<std::uint32_t(rn::Renderer&)>;

// Floor, back wall and ceiling before a camera at the origin looking down -z: normals up, level and down at the sampled pixels.
struct Corridor {
    static constexpr std::uint32_t kSize = 64;
    std::unique_ptr<rn::Renderer> renderer;
    jage::ecs::World world;
    std::uint32_t slab = 0;
    std::uint64_t sky_id = 0;
    jage::ecs::Entity environment, probe;
    std::string error;
    bool ok = false;
    Corridor(jage::rhi::Device& dev, const MaterialMaker& make, bool env_dynamic_gi = false, bool light = false) {
        renderer = std::make_unique<rn::Renderer>(dev);
        if (!renderer->init(error)) { std::printf("    %s\n", error.c_str()); return; }
        const std::uint32_t material = make(*renderer);
        rn::link_renderer_components();
        jage::scene::link_builtin_components();
        slab = renderer->meshes().add_primitive("corridor/slab", rn::make_cube(1));
        const jage::ecs::TypeId mesh_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
        std::uint64_t id = 71000;
        const auto place = [&](const jage::schema::Vec3& p, const jage::schema::Vec3& s) {
            const jage::ecs::Entity e = world.create(mesh_types);
            jage::scene::Transform* t = world.get<jage::scene::Transform>(e);
            t->position = p; t->scale = s;
            rn::MeshRenderer* mr = world.get<rn::MeshRenderer>(e);
            mr->mesh.id = id++; mr->material.id = id++;
            renderer->bind_mesh(mr->mesh.id, slab);
            renderer->bind_material(mr->material.id, material);
        };
        place({0, -1.25f, -3}, {16, 0.5f, 8});
        place({0, 1.25f, -3}, {16, 0.5f, 8});
        place({0, 0, -6.25f}, {16, 2, 0.5f});
        const jage::ecs::TypeId env_types[] = {jage::ecs::type_id<rn::Environment>()};
        environment = world.create(env_types);
        sky_id = id++;
        renderer->bind_skybox(sky_id, rn::default_sky());
        rn::Environment* env = world.get<rn::Environment>(environment);
        env->skybox.id = sky_id;
        env->ambient_mode = rn::AmbientMode::Skybox;
        env->reflection_mode = rn::ReflectionMode::Skybox;
        env->dynamic_gi = env_dynamic_gi;
        if (light) {
            const jage::ecs::TypeId light_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
            const jage::ecs::Entity l = world.create(light_types);
            world.get<jage::scene::Transform>(l)->rotation = rn::quat_from_euler_degrees(-50, 30, 0);
            rn::Light* li = world.get<rn::Light>(l);
            li->kind = rn::LightKind::Directional; rn::set_reference_intensity(*li, 1.0f); li->shadows = false;
        }
        const jage::ecs::TypeId cam_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
        rn::Camera* cam = world.get<rn::Camera>(world.create(cam_types));
        cam->fov = 60; cam->msaa = 1; cam->main = true; cam->post_processing = false; cam->exposure_mode = rn::ExposureMode::Fixed; cam->ev100 = 8;
        const jage::ecs::TypeId probe_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::ReflectionProbe>()};
        probe = world.create(probe_types);
        rn::ReflectionProbe* pr = world.get<rn::ReflectionProbe>(probe);
        pr->type = rn::ReflectionProbeType::Baked; pr->resolution = 16; pr->box_size = {2, 2, 2};
        world.advance_tick();
        ok = true;
    }
    // the frame's linear colour after `frames` frames
    bool render(const rn::RenderSettings& s, std::vector<float>& px, int frames = 3) {
        for (int f = 0; f < frames; ++f) {
            world.advance_tick();
            if (!renderer->render_to_float(world, s, px, error)) { std::printf("    %s\n", error.c_str()); return false; }
        }
        return px.size() == std::size_t{kSize} * kSize * 4;
    }
};
// the summed colour of a 5 x 5 window around a pixel
double window_sum(const std::vector<float>& px, std::uint32_t cx, std::uint32_t cy) {
    double sum = 0;
    for (std::uint32_t y = cy - 2; y <= cy + 2; ++y)
        for (std::uint32_t x = cx - 2; x <= cx + 2; ++x)
            for (std::size_t c = 0; c < 3; ++c) sum += static_cast<double>(px[(std::size_t{y} * Corridor::kSize + x) * 4 + c]);
    return sum;
}
// the floor (up), the back wall (level) and the ceiling (down)
std::array<double, 3> faces(const std::vector<float>& px) { return {window_sum(px, 32, 58), window_sum(px, 32, 32), window_sum(px, 32, 5)}; }
std::array<double, 3> ratio(const std::array<double, 3>& a, const std::array<double, 3>& b) { return {a[0] / b[0], a[1] / b[1], a[2] / b[2]}; }
rn::RenderSettings corridor_settings(rn::SceneClipmapTier tier, std::string_view profile = {}) {
    rn::RenderSettings s = profile.empty() ? rn::test_scene_settings() : rn::test_scene_settings(profile);
    s.width = s.height = Corridor::kSize; s.msaa = 1; s.post = false; s.shadows = false;
    s.sky_gpu_tables = false;
    s.scene_clipmap = tier;
    s.dynamic_gi = false;
    return s;
}
std::uint32_t lit_material(rn::Renderer& r, const char* key, bool reflections, float metallic, float smoothness) {
    rn::GpuMaterial m;
    m.sampler = r.textures().sampler();
    m.base_color[0] = m.base_color[1] = m.base_color[2] = 0.8f;
    m.metallic = metallic; m.smoothness = smoothness;
    if (!reflections) m.flags |= rn::kEnvironmentReflectionsOff;
    return r.materials().add(key, m, "Lit", false, false);
}
// an unlit graph whose colour is one custom function of the world position and normal
std::uint32_t graph_material(rn::Renderer& r, const char* key, const char* body) {
    sg::Graph g = sg::new_graph(key, sg::TargetMaterial::Unlit);
    std::string error, pos, nrm, cf, out;
    json::Object ps, ns;
    ps.emplace_back("space", json::Value("world"));
    ns.emplace_back("space", json::Value("world"));
    JAGE_CHECK(sg::add_node(g, "Position", 0, 0, json::Value(std::move(ps)), pos, error) && sg::add_node(g, "NormalVector", 0, 0, json::Value(std::move(ns)), nrm, error));
    json::Object s;
    s.emplace_back("function", json::Value("SkyTerm"));
    s.emplace_back("source_type", json::Value("string"));
    s.emplace_back("body", json::Value(body));
    const auto port = [](std::int64_t id, const char* name) { json::Object o; o.emplace_back("id", json::Value(id)); o.emplace_back("name", json::Value(name)); o.emplace_back("type", json::Value("vector3")); return json::Value(std::move(o)); };
    json::Array ins, outs;
    ins.push_back(port(0, "PositionWS")); ins.push_back(port(1, "NormalWS"));
    outs.push_back(port(2, "Out"));
    s.emplace_back("inputs", json::Value(std::move(ins)));
    s.emplace_back("outputs", json::Value(std::move(outs)));
    JAGE_CHECK(sg::add_node(g, "CustomFunction", 0, 0, json::Value(std::move(s)), cf, error));
    for (const std::string& b : g.fragment_blocks) if (g.find_node(b)->setting("descriptor") == "SurfaceDescription.BaseColor") out = b;
    if (out.empty()) JAGE_CHECK(sg::add_block(g, "SurfaceDescription.BaseColor", out, error));
    JAGE_CHECK(sg::connect(g, pos, 0, cf, 0, error) && sg::connect(g, nrm, 0, cf, 1, error) && sg::connect(g, cf, 2, out, 0, error));
    if (!error.empty()) std::printf("    %s\n", error.c_str());
    const json::Value m = sg::default_material(g, key, key);
    std::vector<std::string> issues;
    const std::uint32_t index = rn::add_graph_material(r.materials(), r.textures(), key, g, key, m, rn::MaterialTextureLoader{}, sg::GenerateOptions{}, issues);
    for (const std::string& i : issues) std::printf("    %s\n", i.c_str());
    JAGE_CHECK(issues.empty());
    return index;
}
// the floor's, wall's and ceiling's colour without dynamic GI at `tier` over the same frame at explicit scene_clipmap Off
bool no_gi_over_off(jage::rhi::Device& dev, const MaterialMaker& make, rn::SceneClipmapTier tier, std::string_view profile, bool light, std::array<double, 3>& out) {
    std::array<double, 3> v[2];
    for (int k = 0; k < 2; ++k) {
        Corridor c(dev, make, false, light);
        if (!c.ok) return false;
        std::vector<float> px;
        if (!c.render(corridor_settings(k == 0 ? tier : rn::SceneClipmapTier::Off, profile), px)) return false;
        v[k] = faces(px);
    }
    out = ratio(v[0], v[1]);
    return true;
}
}  // namespace

// Without dynamic GI the sky reaches a face by its orientation: all of it up, about half sideways, a 0.12 floor down; Off keeps 1.
JAGE_TEST(clipmapgpu, no_gi_hemisphere_sky_visibility) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("clipmap-no-gi", true);
    if (!jage::test::require_graphics_device(dev, "no-GI sky visibility")) return;
    std::array<double, 3> diffuse{}, glossy{};
    JAGE_CHECK(no_gi_over_off(*dev, [](rn::Renderer& r) { return lit_material(r, "nogi/diffuse", false, 0, 0.5f); }, rn::SceneClipmapTier::High, {}, false, diffuse));
    JAGE_CHECK(no_gi_over_off(*dev, [](rn::Renderer& r) { return lit_material(r, "nogi/mirror", true, 1, 1); }, rn::SceneClipmapTier::High, {}, false, glossy));
    std::printf("    diffuse up %.4f level %.4f down %.4f; mirror up %.4f level %.4f down %.4f\n", diffuse[0], diffuse[1], diffuse[2], glossy[0], glossy[1], glossy[2]);
    JAGE_CHECK(diffuse[0] > diffuse[1] && diffuse[1] > diffuse[2] && std::fabs(diffuse[2] - 0.12) < 0.01);
    // the floor reflects upward (r.y 0.44: 0.83), the ceiling downward (r.y -0.44: 0.17)
    JAGE_CHECK(glossy[0] > glossy[1] && glossy[1] > glossy[2] && std::fabs(glossy[0] - 0.83) < 0.03 && std::fabs(glossy[2] - 0.17) < 0.03);
    // no clipmap behind it: nothing allocated, no compute pass
    Corridor c(*dev, [](rn::Renderer& r) { return lit_material(r, "nogi/bytes", false, 0, 0.5f); });
    JAGE_CHECK(c.ok);
    std::vector<float> px;
    JAGE_CHECK(c.render(corridor_settings(rn::SceneClipmapTier::High), px));
    dev->wait_idle();
    JAGE_CHECK(c.renderer->scene_clipmap() == nullptr && clipmap_device_bytes(*dev, true) == 0 && dev->frame_stats().compute_encoders == 0);
}

// The uber and reduced Lit paths and the graphs' baked GI and translucency read the one rule: 1.0, 0.56 and 0.12.
JAGE_TEST(clipmapgpu, no_gi_visibility_agrees_across_paths) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("clipmap-no-gi-paths", true);
    if (!jage::test::require_graphics_device(dev, "no-GI paths")) return;
    struct Path { const char* name; MaterialMaker make; rn::SceneClipmapTier tier; std::string_view profile; bool light; };
    const Path paths[] = {
        {"uber Lit", [](rn::Renderer& r) { return lit_material(r, "paths/lit", false, 0, 0.5f); }, rn::SceneClipmapTier::High, {}, false},
        {"reduced Lit", [](rn::Renderer& r) { return lit_material(r, "paths/reduced", false, 0, 0.5f); }, rn::SceneClipmapTier::Low, "low", false},
        {"graph baked GI", [](rn::Renderer& r) { return graph_material(r, "paths/baked", "Out = sg_baked_gi(PositionWS, NormalWS, uint2(0u, 0u), float2(0.0, 0.0), float2(0.0, 0.0), false);"); }, rn::SceneClipmapTier::High, {}, false},
        {"graph translucency", [](rn::Renderer& r) { return graph_material(r, "paths/translucency", "Out = sg_light_translucency(PositionWS, NormalWS, 0.0, 1.0, 0.0, 1.0, 0.0);"); }, rn::SceneClipmapTier::High, {}, true},
    };
    for (const Path& p : paths) {
        std::array<double, 3> v{};
        JAGE_CHECK(no_gi_over_off(*dev, p.make, p.tier, p.profile, p.light, v));
        std::printf("    %s: up %.4f level %.4f down %.4f\n", p.name, v[0], v[1], v[2]);
        JAGE_CHECK(std::fabs(v[0] - 1.0) < 0.01 && std::fabs(v[1] - 0.56) < 0.01 && std::fabs(v[2] - 0.12) < 0.01);
    }
}

// Dynamic GI draws its first frame in the coarsest level's light, from either switch and under the final gather; with the clipmap Off it keeps the
// open sky, and a probe bake on a fresh renderer is the Off one. Settled, the three faces hold what the levels say.
JAGE_TEST(clipmapgpu, dynamic_gi_draws_its_first_frame_in_the_coarsest_levels_light_and_settles_on_what_the_levels_say) {
    Jobs jobs;
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("clipmap-gi-unsettled", true);
    if (!jage::test::require_graphics_device(dev, "dynamic GI unsettled")) return;
    if (rn::refusal_test::skips(*dev, "gi.scene_clipmap")) return;
    const auto look = [&](bool env_gi, bool setting_gi, rn::SceneClipmapTier tier, int frames, bool gather, std::array<double, 3>& out, std::array<double, 3>* settled = nullptr) {
        Corridor c(*dev, [](rn::Renderer& r) { return lit_material(r, "gi/diffuse", false, 0, 0.5f); }, env_gi);
        if (!c.ok) return false;
        rn::RenderSettings s = corridor_settings(tier);
        s.dynamic_gi = setting_gi;
        s.gi_bounce = gather ? rn::GiBounce::Pixel : rn::GiBounce::Off;
        s.final_gather = gather ? rn::FinalGather::High : rn::FinalGather::Off;
        s.depth_normals_prepass = s.depth_normals_prepass || gather;
        std::vector<float> px;
        if (!c.render(s, px, frames)) return false;
        out = faces(px);
        if (settled == nullptr) return true;
        std::uint32_t taken = 0;
        if (!rn::settle_clipmap(*c.renderer, c.world, s, 3600, taken, c.error) || !c.render(s, px, 1)) { std::printf("    %s\n", c.error.c_str()); return false; }
        *settled = faces(px);
        return !gather || c.renderer->stats().final_gather == rn::FinalGather::High;
    };
    std::array<double, 3> off{}, gi_off{}, no_gi{}, env_gi{}, setting_gi{}, gather{}, settled{}, gathered{};
    JAGE_CHECK(look(false, false, rn::SceneClipmapTier::Off, 1, false, off) && look(true, false, rn::SceneClipmapTier::Off, 1, false, gi_off));
    JAGE_CHECK(look(false, false, rn::SceneClipmapTier::High, 1, false, no_gi));
    JAGE_CHECK(look(true, false, rn::SceneClipmapTier::High, 1, false, env_gi, &settled) && look(false, true, rn::SceneClipmapTier::High, 1, false, setting_gi));
    JAGE_CHECK(look(true, false, rn::SceneClipmapTier::High, 4, true, gather, &gathered));
    const std::array<double, 3> o = ratio(gi_off, off), n = ratio(no_gi, off), e = ratio(env_gi, off), st = ratio(setting_gi, off), g = ratio(gather, gathered), done = ratio(settled, off);
    std::printf("    over Off: with dynamic GI %.4f %.4f %.4f, without %.4f %.4f %.4f; frame 0: Environment %.4f %.4f %.4f, RenderSettings %.4f %.4f %.4f; gather, frame 3 over settled: %.4f %.4f %.4f; settled %.4f %.4f %.4f\n", o[0], o[1], o[2],
                n[0], n[1], n[2], e[0], e[1], e[2], st[0], st[1], st[2], g[0], g[1], g[2], done[0], done[1], done[2]);
    for (std::size_t k = 0; k < 3; ++k) JAGE_CHECK(std::fabs(o[k] - 1.0) < 0.002 && std::fabs(st[k] - e[k]) < 0.002 && g[k] > 0.65 && g[k] < 1.05 && std::fabs(e[k] - done[k]) < 0.2);
    for (std::size_t k = 0; k < 2; ++k) JAGE_CHECK(e[k] < 0.5 * n[k]);  // the floor and the wall start darker than the normal alone makes them
    constexpr std::array<double, 3> kSettled{0.1540, 0.1478, 0.1539};
    const double near = dev->capabilities().backend == jage::rhi::Backend::Metal ? 0.002 : 0.01;  // the values are Metal's
    for (std::size_t k = 0; k < 3; ++k) JAGE_CHECK(std::fabs(done[k] - kSettled[k]) < near);
    // the probe bake records without begin_frame, so no clipmap exists: its faces are the Off capture's
    std::vector<std::uint8_t> captured[2];
    for (int k = 0; k < 2; ++k) {
        Corridor c(*dev, [](rn::Renderer& r) { return lit_material(r, "gi/probe", false, 0, 0.5f); }, true);
        JAGE_CHECK(c.ok);
        jage::assets::Image img;
        JAGE_CHECK(c.renderer->capture_reflection_probe(c.world, corridor_settings(k == 0 ? rn::SceneClipmapTier::High : rn::SceneClipmapTier::Off), c.probe.id(), img, c.error));
        captured[k] = img.pixels;
    }
    JAGE_CHECK(!captured[0].empty() && captured[0] == captured[1]);
}

// The first frame has the coarsest level's light and each level after it comes in steps: no frame jumps, the fade adds no light of its own, two runs
// draw the same frames, and the first frame after a jump past the coarsest window is the start's.
JAGE_TEST(clipmapgpu, the_levels_come_into_the_picture_in_even_steps_and_two_runs_draw_the_same_frames) {
    Jobs jobs;
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("clipmap-start", true);
    if (!jage::test::require_graphics_device(dev, "the clipmap's first frames")) return;
    if (rn::refusal_test::skips(*dev, "gi.scene_clipmap")) return;
    constexpr std::size_t kLimit = 1200;
    std::vector<std::uint64_t> drawn[2];
    for (int run = 0; run < 2; ++run) {
        Corridor c(*dev, [](rn::Renderer& r) { return lit_material(r, "gi/start", false, 0, 0.5f); }, true);
        JAGE_CHECK(c.ok);
        rn::RenderSettings s = corridor_settings(rn::SceneClipmapTier::High);
        s.gi_bounce = rn::GiBounce::Off;
        std::vector<std::array<double, 3>> look;
        std::vector<float> px;
        rn::RenderSettings none = s;
        none.scene_clipmap = rn::SceneClipmapTier::Off;
        JAGE_CHECK(c.render(none, px, 1));
        const std::array<double, 3> open = faces(px);
        std::size_t shown = kLimit, built = 0;  // the first frames that read a part of the coarsest level and the whole of it
        bool settled = false;
        while (look.size() < kLimit && !settled) {
            JAGE_CHECK(c.render(s, px, 1));
            const rn::SceneClipmapStats st = c.renderer->scene_clipmap()->stats();
            const std::array<std::int32_t, 6>& v = st.valid[st.levels - 1];
            if (shown == kLimit && v[3] > v[0]) shown = look.size();
            if (built == 0 && v[3] - v[0] == static_cast<std::int32_t>(rn::scene_clipmap_tier_params(st.tier).voxels / 2)) built = look.size();
            settled = st.settled;
            look.push_back(faces(px));
            drawn[run].push_back(jage::core::xxh64(px.data(), px.size() * sizeof(float), 0));
        }
        JAGE_CHECK(settled && shown == 0 && built > 0);
        if (!settled || built == 0) return;
        JAGE_CHECK(c.render(s, px, 1) && faces(px) == look.back());  // settled is the end of it
        for (std::size_t k = 0; k < 3; ++k) {
            double low = look[0][k], high = look[0][k], step = 0, wait = 0;
            std::size_t at = 0;
            for (std::size_t f = 1; f < look.size(); ++f) {
                low = std::min(low, look[f][k]);
                high = std::max(high, look[f][k]);
                const double d = std::fabs(look[f][k] - look[f - 1][k]);
                if (f < built) wait = std::max(wait, std::fabs(look[f][k] - look[0][k]));
                if (d > step) { step = d; at = f; }
            }
            if (run == 0) std::printf("    face %zu: %.4f at the start, %.4f settled after %zu frames, open sky %.4f, the coarsest level whole in frame %zu; the largest step %.4f in frame %zu, %.4f before that level\n", k, look[0][k], look.back()[k],
                                      look.size(), open[k], built, step, at, wait);
            JAGE_CHECK(wait <= 0.004 * open[k]);  // its own traces take the part's cells over one by one, with one ray set for two
            // the coarsest level alone says less than the finer ones: its fade ends on its own look and adds nothing on the way there
            const std::size_t full = std::min(built + rn::kClipmapFadeFrames, look.size() - 1);
            const double from = look[built - 1][k], to = look[full][k];
            if (run == 0) std::printf("    face %zu: %.4f with the coarsest level in full, %.4f at most\n", k, to, high);
            for (std::size_t f = built; f < full; ++f) JAGE_CHECK(look[f][k] >= std::min(from, to) - 0.002 * open[k] && look[f][k] <= std::max(from, to) + 0.002 * open[k]);
            JAGE_CHECK(high <= std::max({look[0][k], to, look.back()[k]}) + 0.002 * open[k]);
            JAGE_CHECK(step <= 1.7 / rn::kClipmapFadeFrames * (high - low) + 0.002 * open[k]);
        }
        if (run != 0) continue;
        // away until everything has settled, then back: the coarsest window lies elsewhere
        jage::ecs::Query q(c.world, jage::ecs::QueryDesc{{jage::ecs::type_id<rn::Camera>(), jage::ecs::type_id<jage::scene::Transform>()}, {}, {}, {}, false});
        const auto move = [&](float x) { q.each_chunk([x](jage::ecs::ChunkView& v) { for (jage::scene::Transform& t : v.get<jage::scene::Transform>()) t.position.x += x; v.mark_changed(jage::ecs::type_id<jage::scene::Transform>()); }); };
        std::uint32_t taken = 0;
        move(400);
        JAGE_CHECK(rn::settle_clipmap(*c.renderer, c.world, s, 3600, taken, c.error));
        move(-400);
        JAGE_CHECK(c.render(s, px, 1));
        const std::array<double, 3> back = faces(px);
        std::printf("    back after a jump: %.4f %.4f %.4f\n", back[0], back[1], back[2]);
        for (std::size_t k = 0; k < 3; ++k) JAGE_CHECK(std::fabs(back[k] - look[0][k]) < 0.002 * open[k]);
    }
    JAGE_CHECK(drawn[0] == drawn[1]);
}

namespace {
// What a screen shows of the light `v` where `white` is 0.6 of its white, in 0 to 255.
double grey_level(double v, double white) {
    const double x = std::clamp(0.6 * v / white, 0.0, 1.0);
    return 255 * (x <= 0.0031308 ? 12.92 * x : 1.055 * std::pow(x, 1 / 2.4) - 0.055);
}
}  // namespace

JAGE_TEST(clipmap, a_fade_of_light_out_of_the_dark_or_into_it_has_no_large_step) {
    double out = 0, in = 0;
    for (std::uint32_t f = 0; f < rn::kClipmapFadeFrames; ++f) {
        const auto share = [](std::uint32_t k) { return static_cast<double>(rn::light_fade_share(static_cast<float>(k) / static_cast<float>(rn::kClipmapFadeFrames))); };
        JAGE_CHECK(share(f + 1) > share(f));
        in = std::max(in, grey_level(share(f + 1), 1) - grey_level(share(f), 1));
        out = std::max(out, grey_level(1 - share(f), 1) - grey_level(1 - share(f + 1), 1));
    }
    std::printf("    the largest step of a frame: %.1f grey levels into the dark, %.1f out of it\n", out, in);
    JAGE_CHECK(rn::light_fade_share(0) == 0 && rn::light_fade_share(1) == 1 && out <= 19 && in <= 19);
}

// Bug: a closed room fell from the start's light to none with a jump in the last frame. Its pictures come before the clipmap's programs here, so it starts
// from the normal's hemisphere; a room lit by a glowing panel alone has the light it settles on from its first frame.
JAGE_TEST(clipmapgpu, a_room_gets_dark_and_another_gets_light_without_a_large_step_in_any_frame) {
    Jobs jobs;
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("clipmap-dark", true);
    if (!jage::test::require_graphics_device(dev, "the clipmap's first frames in two rooms")) return;
    if (rn::refusal_test::skips(*dev, "gi.bounce")) return;
    for (const bool dark : {true, false}) {
        rn::Renderer r(*dev);
        jage::ecs::World world;
        rn::ClipmapScene closed;
        rn::GiScene panel;
        std::string error;
        JAGE_CHECK(r.init(error) && (dark ? rn::build_clipmap_scene(r, world, rn::ClipmapSceneKind::ClosedRoom, closed, error) : rn::build_gi_scene(r, world, rn::GiSceneKind::Emissive, panel, error)));
        world.get<rn::Camera>(dark ? closed.camera : panel.camera)->post_processing = false;
        rn::RenderSettings s = rn::test_scene_settings();
        s.width = 160; s.height = 90; s.msaa = 1;
        s.scene_clipmap = rn::SceneClipmapTier::High;
        s.gi_bounce = dark ? rn::GiBounce::Off : rn::GiBounce::Pixel;
        std::vector<double> light;
        std::vector<float> px;
        std::size_t covered = 0;
        if (dark) {
            rn::RenderSettings none = s;
            none.scene_clipmap = rn::SceneClipmapTier::Off;
            JAGE_CHECK(r.render_to_float(world, none, px, error));
            r.set_threaded_pipelines(true, 0, 0);
            const jage::test::HangDeadline deadline(120.0);
            for (bool on = false; !on && deadline.open(); on = r.scene_clipmap() != nullptr && r.scene_clipmap()->stats().levels > 0) {
                world.advance_tick();
                JAGE_CHECK(r.render_to_float(world, s, px, error));
            }
            r.set_threaded_pipelines(false);
        }
        while (light.size() < 900 && (covered == 0 || light.size() < covered + 60)) {
            world.advance_tick();
            JAGE_CHECK(r.render_to_float(world, s, px, error) && !px.empty());
            double sum = 0;
            for (std::size_t i = 0; i + 3 < px.size(); i += 4) sum += static_cast<double>(px[i + 1]);
            light.push_back(sum);
            if (covered == 0 && !r.scene_clipmap()->loading()) covered = light.size();
        }
        JAGE_CHECK(covered > 0);
        // the panel itself stands in the picture without dynamic GI too: what the levels bring is the rest
        double own = 0, settled = 0;
        if (!dark) {
            std::uint32_t taken = 0;
            JAGE_CHECK(rn::settle_clipmap(r, world, s, 3600, taken, error) && r.render_to_float(world, s, px, error));
            for (std::size_t i = 0; i + 3 < px.size(); i += 4) settled += static_cast<double>(px[i + 1]);
            s.scene_clipmap = rn::SceneClipmapTier::Off; s.gi_bounce = rn::GiBounce::Off;
            JAGE_CHECK(r.render_to_float(world, s, px, error));
            for (std::size_t i = 0; i + 3 < px.size(); i += 4) own += static_cast<double>(px[i + 1]);
        }
        const auto [least, most] = std::minmax_element(light.begin(), light.end());
        const double white = *most - own;
        settled -= own;
        double step = 0;
        std::size_t at = 0;
        for (std::size_t f = 1; f < light.size(); ++f) {
            const double d = std::fabs(grey_level(light[f] - own, white) - grey_level(light[f - 1] - own, white));
            if (d > step) { step = d; at = f; }
        }
        std::printf("    %s: %.4f at the start, %.4f at most, %.4f in frame %zu, the first level in full in frame %zu; the largest step %.1f grey levels in frame %zu\n", dark ? "gets dark" : "gets light", light.front(), white + own, light.back(),
                    light.size() - 1, covered, step, at);
        if (!dark) std::printf("    thrown back over the settled light: %.1f%% in the first frame, %.1f%% in the last, %.1f%% at least, %.1f%% at most\n", 100 * (light.front() - own) / settled, 100 * (light.back() - own) / settled, 100 * (*least - own) / settled, 100 * white / settled);
        JAGE_CHECK(white > 0 && (dark ? light.back() < 0.02 * light.front() : settled > 0 && *least - own > 0.65 * settled && white < 1.05 * settled));
        JAGE_CHECK(step <= 20);
    }
}

namespace {
// A camera down at the ground, by itself under a slab that has a wall behind it, and the picture's mean green.
struct CoveredPlace : Harness {
    std::uint32_t material = 0;
    std::uint64_t next = 73000;
    explicit CoveredPlace(rn::SceneClipmapTier tier) : Harness(rn::ClipmapSceneKind::Overhang, tier) {
        if (!ok) return;
        world.get<rn::Camera>(scene.camera)->post_processing = false;
        material = lit_material(*renderer, "covered/lit", false, 0, 0.1f);
        // a narrow view and a high sun: covered ground and wall alone, no sunlight
        world.get<rn::Camera>(scene.camera)->fov = 30;
        world.get<jage::scene::Transform>(scene.sun)->rotation = rn::quat_from_euler_degrees(-75, 35, 0);
        place(0);
    }
    void place(float x) {
        jage::scene::Transform* t = world.get<jage::scene::Transform>(scene.camera);
        t->position = {x, 1.6f, 0.9f};
        t->rotation = rn::quat_from_euler_degrees(-38, 0, 0);
    }
    void add(std::uint32_t mesh, const jage::schema::Vec3& at, const jage::schema::Vec3& size) {
        const jage::ecs::Entity e = world.create<jage::scene::Transform, rn::MeshRenderer>();
        jage::scene::Transform* t = world.get<jage::scene::Transform>(e);
        t->position = at;
        t->scale = size;
        rn::MeshRenderer* m = world.get<rn::MeshRenderer>(e);
        m->mesh.id = next++;
        m->material.id = next++;
        renderer->bind_mesh(m->mesh.id, mesh);
        renderer->bind_material(m->material.id, material);
    }
    double mean() {
        std::vector<float> px;
        world.advance_tick();
        if (!renderer->render_to_float(world, settings, px, error) || px.empty()) return -1.0;
        double sum = 0;
        for (std::size_t i = 0; i + 3 < px.size(); i += 4) sum += static_cast<double>(px[i + 1]);
        return sum / static_cast<double>(px.size() / 4);
    }
    // the picture without the clipmap: the open sky everywhere
    double open() {
        const rn::SceneClipmapTier tier = std::exchange(settings.scene_clipmap, rn::SceneClipmapTier::Off);
        const double v = mean();
        settings.scene_clipmap = tier;
        return v;
    }
    double rests() { return settle(3600) ? mean() : -1.0; }
    // cells a side of the coarsest level that the picture may read, 0 before its first part
    std::int32_t coarsest() {
        const rn::SceneClipmapStats& st = renderer->scene_clipmap()->stats();
        return st.levels == 0 ? 0 : st.valid[st.levels - 1][3] - st.valid[st.levels - 1][0];
    }
};
double largest_step(std::span<const double> seen, std::size_t& at) {
    double step = 0;
    for (std::size_t f = 1; f < seen.size(); ++f)
        if (const double d = std::fabs(seen[f] - seen[f - 1]); d > step) { step = d; at = f; }
    return step;
}
// what the coarsest level's cells of 2 m leave of the open sky in the covered place, at most: measured 0.32 to 0.34, the normal's hemisphere 0.72
constexpr double kCoarseShade = 0.42;
}  // namespace

// At the start and after a cut from 300 m away the first frame has the shade, no later one jumps and none lights the place brighter than it will be.
JAGE_TEST(clipmapgpu, a_covered_place_has_its_shade_in_the_first_frame_after_a_start_and_a_cut) {
    Jobs jobs;
    for (const rn::SceneClipmapTier tier : {rn::SceneClipmapTier::Low, rn::SceneClipmapTier::Medium, rn::SceneClipmapTier::High})
        for (const std::string_view how : {"start", "cut", "start under a scale of 8"}) {
            const bool cut = how == "cut", scaled = how.ends_with("8");
            if (scaled && tier != rn::SceneClipmapTier::High) continue;
            CoveredPlace h(tier);
            if (!jage::test::require_graphics_device(h.dev, "scene clipmap")) return;
            if (rn::refusal_test::skips(*h.dev, "gi.scene_clipmap")) return;
            JAGE_CHECK(h.ok);
            if (scaled) h.world.get<jage::scene::Transform>(h.scene.camera)->scale = {8, 8, 8};
            const double open = h.open();
            if (cut) {
                h.place(300);
                JAGE_CHECK(h.settle(3600));
                h.place(0);
            }
            std::vector<double> seen(400);
            std::size_t first = seen.size(), whole = seen.size(), at = 0;
            for (std::size_t f = 0; f < seen.size(); ++f) {
                seen[f] = h.mean();
                if (first == seen.size() && h.coarsest() > 0) first = f;
                if (whole == seen.size() && h.coarsest() == static_cast<std::int32_t>(rn::scene_clipmap_tier_params(h.settings.scene_clipmap).voxels / 2)) whole = f;
            }
            const double rests = h.rests(), most = *std::max_element(seen.begin(), seen.end()), step = largest_step(seen, at), range = open - rests;
            const double level = seen[std::min(whole + rn::kClipmapFadeFrames, seen.size() - 1)];
            std::printf("    %s after a %s: open sky %.4f, the first frame %.4f, the brightest %.4f, settled %.4f, the largest step %.4f in frame %zu; the coarsest level's first part in frame %zu, the whole in frame %zu, its look %.4f\n",
                        std::string(rn::scene_clipmap_tier_name(tier)).c_str(), std::string(how).c_str(), open, seen[0], most, rests, step, at, first, whole, level);
            JAGE_CHECK(rests > 0 && open > 2 * rests && first == 0 && whole < seen.size());
            JAGE_CHECK(std::fabs(seen[0] - level) < 0.05 * range && most < rests + kCoarseShade * range && step < 0.05 * range);
        }
}

// Programs made beside the frames come after the first pictures, which have the normal's hemisphere: the shade fades in then.
JAGE_TEST(clipmapgpu, a_clipmap_whose_programs_come_late_takes_over_from_the_hemisphere_without_a_step) {
    Jobs jobs;
    CoveredPlace h(rn::SceneClipmapTier::High);
    if (!jage::test::require_graphics_device(h.dev, "scene clipmap")) return;
    if (rn::refusal_test::skips(*h.dev, "gi.scene_clipmap")) return;
    JAGE_CHECK(h.ok);
    const double open = h.open();
    h.renderer->set_threaded_pipelines(true, 0, 0);
    const auto on = [&] { return h.renderer->scene_clipmap() != nullptr && h.renderer->scene_clipmap()->stats().levels > 0; };
    std::vector<double> seen{h.mean()};
    const bool late = !on();
    const jage::test::HangDeadline deadline(120.0);
    while (!on() && deadline.open()) seen.assign({seen.back(), h.mean()});
    JAGE_CHECK(late && on());
    for (std::uint32_t f = 0; f < 2 * rn::kClipmapFadeFrames; ++f) seen.push_back(h.mean());
    const std::int32_t cells = h.coarsest();
    h.renderer->set_threaded_pipelines(false);
    std::size_t at = 0;
    const double step = largest_step(seen, at), faded = seen.back(), rests = h.rests();
    std::printf("    open sky %.4f, %.4f before the programs, %.4f %u frames after them with %d cells a side, %.4f settled, the largest step %.4f in frame %zu\n", open, seen[0], faded, 2 * rn::kClipmapFadeFrames, cells, rests, step, at);
    JAGE_CHECK(rests > 0 && seen[0] > 2 * rests && faded > rests && faded - rests < kCoarseShade * (open - rests));
    JAGE_CHECK(step < 1.7 / rn::kClipmapFadeFrames * (seen[0] - std::min(faded, rests)) + 0.002 * seen[0]);
}

// A place with more triangles than a frame may voxelise: its first part comes over several frames, none takes more than the bound, and the shade fades in.
JAGE_TEST(clipmapgpu, a_place_with_too_many_triangles_for_one_frame_gets_its_shade_over_the_next_ones) {
    Jobs jobs;
    CoveredPlace h(rn::SceneClipmapTier::High);
    if (!jage::test::require_graphics_device(h.dev, "scene clipmap")) return;
    if (rn::refusal_test::skips(*h.dev, "gi.scene_clipmap")) return;
    JAGE_CHECK(h.ok);
    // 64 meshes of 5000 triangles below the ground
    for (int i = 0; i < 64; ++i)
        h.add(h.renderer->meshes().add_primitive("covered/tile-" + std::to_string(i), rn::make_terrain_mesh(8, 8, 50, 0.1f)), {static_cast<float>(i % 8) * 8 - 28, -0.6f, static_cast<float>(i / 8) * 8 - 28}, {1, 1, 1});
    const double open = h.open();
    h.place(300);
    JAGE_CHECK(h.settle(3600));
    h.place(0);
    std::vector<double> seen(120);
    std::size_t first = seen.size(), at = 0;
    std::uint64_t most = 0;
    for (std::size_t f = 0; f < seen.size(); ++f) {
        seen[f] = h.mean();
        if (first == seen.size() && h.coarsest() > 0) first = f;
        most = std::max(most, h.renderer->scene_clipmap()->stats().triangles);
    }
    const double step = largest_step(seen, at), rests = h.rests();
    std::printf("    open sky %.4f, %.4f in the frame of the cut, the first part in frame %zu, %.4f at the end, %.4f settled; the largest step %.4f in frame %zu; at most %llu triangles a frame\n", open, seen[0], first, seen.back(), rests, step, at,
                static_cast<unsigned long long>(most));
    JAGE_CHECK(rests > 0 && first > 0 && first <= 12 && most > rn::kClipmapTrianglesPerFrame / 2 && most < rn::kClipmapTrianglesPerFrame * 2);
    JAGE_CHECK(std::fabs(seen.back() - rests) < kCoarseShade * (open - rests) && step < 1.7 / rn::kClipmapFadeFrames * (seen[0] - rests) + 0.002 * open);
}

JAGE_TEST(clipmapgpu, a_slab_that_comes_after_a_cut_shades_the_ground_before_the_coarsest_level_is_built) {
    Jobs jobs;
    for (const bool frames : {false, true}) {
        CoveredPlace h(rn::SceneClipmapTier::High);
        if (!jage::test::require_graphics_device(h.dev, "scene clipmap")) return;
        if (rn::refusal_test::skips(*h.dev, "gi.scene_clipmap")) return;
        JAGE_CHECK(h.ok);
        if (!h.ok) return;
        constexpr float kPlace = 24;
        const auto whole = static_cast<std::int32_t>(rn::scene_clipmap_tier_params(h.settings.scene_clipmap).voxels / 2);
        h.place(300);
        JAGE_CHECK(h.settle(3600));
        h.place(kPlace);
        // Draw the cut as a command to keep its fade out of the shade measurement.
        JAGE_CHECK(h.mean() >= 0 && h.renderer->scene_clipmap()->first_part_comes());
        const std::uint32_t cube = h.renderer->meshes().add_primitive("covered/cube", rn::make_cube(1));
        h.add(cube, {kPlace, 2.6f, 0}, {5, 0.3f, 4});
        h.add(cube, {kPlace, 1.225f, -1.85f}, {5, 2.45f, 0.3f});
        double shade = 0;
        std::int32_t cells = 0;
        bool remade = false;
        {
            std::optional<jage::core::FrameThread> here;
            if (frames) here.emplace("the test's frame");
            const jage::test::HangDeadline deadline;
            do {
                shade = h.mean();
                cells = h.coarsest();
                remade = h.renderer->scene_clipmap()->first_part_comes();
            } while (frames && !remade && shade >= 0 && cells > 0 && cells < whole && deadline.open());
        }
        const double rests = h.rests(), open = h.open();
        std::printf("    %s: %.4f under the open sky, %.4f under the slab, first part remade %d, %d of %d cells a side, %.4f settled\n",
                    frames ? "a thread that runs frames" : "a command", open, shade, remade ? 1 : 0, cells, whole, rests);
        JAGE_CHECK(remade && cells > 0 && cells < whole);
        JAGE_CHECK(rests > 0 && open > 1.3 * rests);
        JAGE_CHECK(std::fabs(shade - rests) < kCoarseShade * (open - rests));
    }
}

// On a thread that runs frames a cut waits for no loading work, and its first part is there within a few frames.
JAGE_TEST(clipmapgpu, a_cut_on_a_frame_thread_waits_for_no_load_and_has_its_first_part_within_frames) {
    Jobs jobs;
    CoveredPlace h(rn::SceneClipmapTier::High);
    if (!jage::test::require_graphics_device(h.dev, "scene clipmap")) return;
    if (rn::refusal_test::skips(*h.dev, "gi.scene_clipmap")) return;
    JAGE_CHECK(h.ok);
    const double open = h.open(), rests = h.rests();
    h.place(300);
    JAGE_CHECK(h.settle(3600));
    h.place(0);
    std::vector<double> seen;
    std::size_t first = 0;
    std::int64_t longest = 0;
    jage::core::reset_frame_load_waits();
    {
        const jage::core::FrameThread here("the test's frame");
        while (seen.size() < 40) {
            seen.push_back(h.mean());
            if (h.coarsest() == 0) ++first;
            longest = std::max<std::int64_t>(longest, jage::core::latest_value("renderer.clipmap_observe", false));
        }
    }
    const jage::core::FrameLoadWaits waits = jage::core::frame_load_waits();
    std::printf("    the first part in frame %zu; %.4f after 40 frames, %.4f settled; %llu waits for loading work (%s), the clipmap's longest frame on the CPU %.3f ms\n", first, seen.back(), rests, static_cast<unsigned long long>(waits.count),
                waits.longest.c_str(), static_cast<double>(longest) / 1e6);
    JAGE_CHECK(rests > 0 && waits.count == 0 && first <= 2 && seen.back() < rests + kCoarseShade * (open - rests));
}

// A probe captured in the frame of a cut into a closed room holds the room's dark, not the sky that a surface's normal looks at.
JAGE_TEST(clipmapgpu, a_probe_captured_in_the_frame_of_a_cut_reads_as_one_captured_after_the_light_settled) {
    Jobs jobs;
    Harness h(rn::ClipmapSceneKind::ClosedRoom, rn::SceneClipmapTier::High, 64, 36);
    if (!jage::test::require_graphics_device(h.dev, "a probe in the frame of a cut")) return;
    if (rn::refusal_test::skips(*h.dev, "gi.scene_clipmap")) return;
    JAGE_CHECK(h.ok);
    h.settings.reflection_probe_blending = true;
    const auto capture = [&] {
        const jage::ecs::Entity e = h.world.create<jage::scene::Transform, rn::ReflectionProbe>();
        h.world.get<jage::scene::Transform>(e)->position = {0, 1.5f, 0};
        rn::ReflectionProbe* p = h.world.get<rn::ReflectionProbe>(e);
        p->type = rn::ReflectionProbeType::Realtime;
        p->refresh_mode = rn::ReflectionProbeRefreshMode::OnAwake;
        p->resolution = 16;
        p->box_size = {6, 3, 5};
        p->far_clip = 10;
        const jage::test::HangDeadline deadline(120.0);
        std::vector<std::uint8_t> px;
        rn::ReflectionProbeReadback rb;
        do {
            h.world.advance_tick();
            if (!h.renderer->render_to_image(h.world, h.settings, px, h.error)) return -1.0;
        } while ((!h.renderer->read_reflection_probe(e.id(), rb) || !rb.has_content || rb.update_count == 0) && deadline.open());
        double sum = 0;
        for (std::size_t i = 0; i < rb.chain.size(); ++i) if (i % 4 != 3) sum += rn::clipmap_half_to_double(rb.chain[i]) * static_cast<double>(rb.inverse_scale);
        h.world.destroy(e);
        return rb.chain.empty() ? -1.0 : sum / static_cast<double>(rb.chain.size() / 4 * 3);
    };
    // the hemisphere's light in the room: a scene without dynamic GI
    h.world.get<rn::Environment>(h.scene.environment)->dynamic_gi = false;
    const double hemisphere = capture();
    h.world.get<rn::Environment>(h.scene.environment)->dynamic_gi = true;
    h.world.get<jage::scene::Transform>(h.scene.camera)->position.x += 300;
    JAGE_CHECK(h.settle(3600));
    h.world.get<jage::scene::Transform>(h.scene.camera)->position.x -= 300;
    const double cut = capture();
    JAGE_CHECK(h.settle(3600));
    const double settled = capture();
    std::printf("    the probe's mean: %.5f by the normal's hemisphere, %.5f in the frame of the cut, %.5f settled\n", hemisphere, cut, settled);
    JAGE_CHECK(settled >= 0 && hemisphere > 0 && hemisphere > 1.5 * settled && std::fabs(cut - settled) < 0.1 * (hemisphere - settled));
}

namespace {
const std::pair<rn::SceneClipmapTier, std::uint32_t> kLampBounds[] = {{rn::SceneClipmapTier::High, 60}, {rn::SceneClipmapTier::Medium, 100}, {rn::SceneClipmapTier::Low, 180}};
const std::pair<rn::SceneClipmapTier, std::uint32_t> kDoorBounds[] = {{rn::SceneClipmapTier::High, 180}, {rn::SceneClipmapTier::Medium, 180}, {rn::SceneClipmapTier::Low, 320}};
constexpr std::uint32_t kLitCap = 60;  // bricks a frame lights at most
constexpr double kOneSetOff = 0.25;    // what one ray set may be off its cell's mean, which takes that out after the light has arrived
// off Metal the harness holds the low tier alone
bool tier_runs(const GiHarness& h, rn::SceneClipmapTier tier) {
    if (tier == rn::SceneClipmapTier::Low || h.dev->capabilities().backend == jage::rhi::Backend::Metal) return true;
    std::printf("    tier %s is not run: off Metal the harness holds the low tier alone\n", std::string(rn::scene_clipmap_tier_name(tier)).c_str());
    return false;
}
void print_response(rn::SceneClipmapTier tier, const rn::GiResponse& r) {
    std::printf("    tier %s: event set %u bricks of %u active, %u rounds, owed for %u frames (its rounds %u, model %u), marked in %u frames; moving set %u bricks; at most %u bricks lit a frame\n",
                std::string(rn::scene_clipmap_tier_name(tier)).c_str(), r.set_bricks, r.active, r.rounds, r.event_frames, r.round_frames, r.model_frames, r.marks, r.moving_bricks, r.most_lit);
}
}  // namespace

namespace {
rn::GiSceneDesc stairwell() {
    rn::GiSceneDesc room;
    constexpr std::array<double, 3> walls{0.7, 0.7, 0.7}, wood{0.5, 0.5, 0.5};
    constexpr double west = -0.04, east = 4.03, south = -0.52, north = 6.05, roof = 4.02;
    room.boxes = {{{west - 0.3, -0.3, south - 0.3}, {east + 0.3, 0, north + 0.3}, walls},
                  {{west - 0.3, roof, south - 0.3}, {east + 0.3, roof + 0.3, north + 0.3}, walls},
                  {{west - 0.3, 0, south - 0.3}, {west, roof, north + 0.3}, walls},
                  {{east, 0, south - 0.3}, {east + 0.3, roof, north + 0.3}, walls},
                  {{west, 0, south - 0.3}, {east, roof, south}, walls},
                  {{west, 0, north}, {east, roof, north + 0.3}, walls}};
    for (int i = 0; i < 12; ++i) room.boxes.push_back({{west, 1.23 + 0.18 * i, 0.27 * i}, {west + 1.1, 1.23 + 0.18 * (i + 1), 0.27 * (i + 1) + 0.04}, wood});
    room.lights.push_back({{2.3, 3.7, -0.2}, 9, 900, {1, 0.85f, 0.65f}});
    room.eye = {1.9f, 0.9f, 5.2f};
    room.pitch = 19;
    room.yaw = 22;
    room.ev100 = 6;
    return room;
}

enum StairSurface : std::size_t { TreadsBelow, Backs, WallBeside, FloorBelow, Other };

// Keep only the shaded pixels of each face, by the boxes themselves.
StairSurface shaded_face(const rn::GiSceneDesc& room, const rn::Ray& ray) {
    using Point = std::array<double, 3>;
    struct Hit { double t; std::size_t box, axis; };
    const auto hit = [&](const Point& from, const Point& dir, double limit) {
        Hit nearest{limit, room.boxes.size(), 0};
        for (std::size_t b = 0; b < room.boxes.size(); ++b) {
            double enter = 0, leave = nearest.t;
            std::size_t side = 0;
            for (std::size_t k = 0; k < 3; ++k) {
                const auto& box = room.boxes[b];
                if (std::abs(dir[k]) < 1e-12) {
                    if (from[k] < box.lo[k] || from[k] > box.hi[k]) leave = -1;
                    continue;
                }
                const double a = (box.lo[k] - from[k]) / dir[k], z = (box.hi[k] - from[k]) / dir[k];
                if (std::min(a, z) > enter) { enter = std::min(a, z); side = k; }
                leave = std::min(leave, std::max(a, z));
            }
            if (enter > 1e-6 && enter < leave) nearest = {enter, b, side};
        }
        return nearest;
    };
    const Point o{static_cast<double>(ray.origin.x), static_cast<double>(ray.origin.y), static_cast<double>(ray.origin.z)};
    const Point d{static_cast<double>(ray.direction.x), static_cast<double>(ray.direction.y), static_cast<double>(ray.direction.z)};
    const auto [t, box, axis] = hit(o, d, 40);
    if (box == room.boxes.size()) return Other;
    Point p{}, to{};
    for (std::size_t k = 0; k < 3; ++k) {
        p[k] = o[k] + (t - 1e-3) * d[k];
        to[k] = room.lights.front().position[k] - p[k];
    }
    if (d[axis] * to[axis] < 0 && hit(p, to, 1).box == room.boxes.size()) return Other;
    if (box >= 6 && axis == 1 && d[1] > 0) return TreadsBelow;
    if (box >= 6 && axis == 2 && d[2] < 0) return Backs;
    if (box == 2 && p[1] < 3.6 && p[2] < 4) return WallBeside;
    return box == 0 ? FloorBelow : Other;
}
}  // namespace

JAGE_TEST(clipmapgpu, a_lamp_near_the_ceiling_lights_the_shaded_stairs_in_every_tier) {
    Jobs jobs;
    const auto room = stairwell();
    constexpr std::uint32_t width = 640, height = 360;
    constexpr std::array<double, Other> traced{0.01185, 0.00968, 0.02033, 0.01835};
    constexpr std::array<double, Other> high_limit{0.19, 0.19, 0.25, 0.25};
    constexpr std::array<const char*, Other> names{"under treads", "step backs", "wall", "floor"};
    std::vector<StairSurface> faces;
    for (const auto tier : {rn::SceneClipmapTier::Low, rn::SceneClipmapTier::Medium, rn::SceneClipmapTier::High}) {
        GiHarness h(room, tier);
        if (!jage::test::require_graphics_device(h.dev, "shaded stairs") || rn::refusal_test::skips(*h.dev, "gi.bounce")) return;
        if (!tier_runs(h, tier)) continue;
        JAGE_CHECK(h.ok);
        if (!h.ok) return;
        h.settings.width = width;
        h.settings.height = height;
        h.settings.depth_normals_prepass = false;
        auto& camera = *h.world.get<rn::Camera>(h.scene.camera);
        camera.post_processing = false;
        if (faces.empty()) {
            const auto pose = rn::Extractor::world_matrix(h.world, h.scene.camera);
            faces.reserve(width * height);
            for (std::uint32_t y = 0; y < height; ++y) for (std::uint32_t x = 0; x < width; ++x)
                faces.push_back(shaded_face(room, rn::screen_point_to_ray(camera, pose, width, height, {static_cast<float>(x) + 0.5f, static_cast<float>(y) + 0.5f})));
        }
        std::uint32_t frames = 0;
        JAGE_CHECK(rn::settle_clipmap(*h.renderer, h.world, h.settings, 6000, frames, h.error));
        h.world.advance_tick();
        std::vector<float> pixels;
        JAGE_CHECK(h.renderer->render_to_float(h.world, h.settings, pixels, h.error) && pixels.size() == 4 * faces.size());
        if (pixels.size() != 4 * faces.size()) return;
        std::array<double, Other> sum{};
        std::array<std::size_t, Other> count{};
        for (std::size_t i = 0; i < faces.size(); ++i) if (faces[i] != Other) {
            sum[faces[i]] += static_cast<double>(pixels[4 * i + 1]);
            ++count[faces[i]];
        }
        for (std::size_t k = 0; k < traced.size(); ++k) {
            const double mean = sum[k] / static_cast<double>(std::max<std::size_t>(1, count[k]));
            const double error = mean / traced[k] - 1;
            std::printf("    %s %s: %zu pixels, mean %.6f traced %.5f (%+.2f%%)\n", std::string(rn::scene_clipmap_tier_name(tier)).c_str(), names[k], count[k], mean, traced[k], 100 * error);
            JAGE_CHECK(count[k] > 0 && std::abs(error) <= (tier == rn::SceneClipmapTier::High ? high_limit[k] : 0.25));
        }
    }
}

// The lamp goes on while 64 boxes move: the cells hold 90 percent of the light its rounds bring within 60, 100 and 180 frames at high, medium and low.
JAGE_TEST(clipmapgpu, a_lamp_switched_on_reaches_ninety_percent_within_the_tiers_frames_while_64_boxes_move) {
    Jobs jobs;
    for (const auto& [tier, bound] : kLampBounds) {
        GiHarness h(rn::GiSceneKind::Lamp, tier);
        if (!jage::test::require_graphics_device(h.dev, "scene clipmap")) return;
        if (rn::refusal_test::skips(*h.dev, "gi.scene_clipmap")) return;
        if (!tier_runs(h, tier)) continue;
        JAGE_CHECK(h.ok);
        rn::GiResponse r;
        const bool ran = rn::gi_response(*h.renderer, h.world, h.scene, h.settings, 600, r, h.error);
        JAGE_CHECK(ran);
        if (!ran) { std::printf("    %s\n", h.error.c_str()); continue; }
        print_response(tier, r);
        JAGE_CHECK(r.set_bricks > 0 && r.set_bricks < r.active && r.rounds >= 4 && r.event_frames <= r.round_frames + 2 && r.moving_bricks > 0 && r.marks == 1);
        JAGE_CHECK(r.most_lit > 0 && r.most_lit <= kLitCap);
        for (std::size_t i = 0; i < r.frames.size(); ++i) {
            std::printf("      %s: %.4g to %.4g, 90 %% after %u frames (bound %u), settled at %.4g\n", h.scene.desc.points[i].name.c_str(), r.before[i], r.arrived[i], r.frames[i], bound, r.settled[i]);
            JAGE_CHECK(std::fabs(r.arrived[i] - r.settled[i]) <= kOneSetOff * r.settled[i]);
            JAGE_CHECK(r.before[i] >= 0 && r.arrived[i] > r.before[i] * 1.5 && r.frames[i] > 0 && r.frames[i] <= bound);
        }
    }
}

// In a still scene a lamp's set is lit for its rounds, then the background, then nothing; off and on again equals a fresh renderer.
JAGE_TEST(clipmapgpu, an_event_lights_its_set_for_its_rounds_then_nothing_and_off_and_on_again_equals_a_fresh_renderer) {
    Jobs jobs;
    for (const rn::SceneClipmapTier tier : {rn::SceneClipmapTier::High, rn::SceneClipmapTier::Medium, rn::SceneClipmapTier::Low}) {
        GiHarness fresh(rn::GiSceneKind::Lamp, tier);
        if (!jage::test::require_graphics_device(fresh.dev, "scene clipmap")) return;
        if (rn::refusal_test::skips(*fresh.dev, "gi.scene_clipmap")) return;
        if (!tier_runs(fresh, tier)) continue;
        JAGE_CHECK(fresh.ok);
        std::uint32_t frames = 0;
        std::vector<double> never_off, first, off, again;
        JAGE_CHECK(rn::settle_clipmap(*fresh.renderer, fresh.world, fresh.settings, 3600, frames, fresh.error));
        JAGE_CHECK(rn::clipmap_cells_at(*fresh.renderer->scene_clipmap(), fresh.scene.desc.points, never_off, fresh.error));
        GiHarness h(rn::GiSceneKind::Lamp, tier);
        JAGE_CHECK(h.ok);
        JAGE_CHECK(rn::gi_scene_light(h.world, h.scene, false) && rn::settle_clipmap(*h.renderer, h.world, h.settings, 3600, frames, h.error));
        JAGE_CHECK(rn::gi_scene_light(h.world, h.scene, true));
        std::vector<std::uint8_t> img;
        std::uint32_t set = 0, rounds = 0, events = 0, background = 0, active = 0;
        const std::uint32_t share = rn::scene_clipmap_tier_params(tier).light_bricks;
        for (frames = 0; frames < 3000; ++frames) {
            h.world.advance_tick();
            JAGE_CHECK(h.renderer->render_to_image(h.world, h.settings, img, h.error));
            const rn::SceneClipmapStats st = h.renderer->scene_clipmap()->stats();
            if (frames == 0) {
                set = st.light_marked; rounds = st.light_rounds;
                // what the lamp's own rays meet, then all in its range; the gather's bound of both: the lamp's place and range
                JAGE_CHECK(st.light_events == 2 && st.event_bound_count == 1 && st.event_bounds[0][1] == 2.5 && st.event_bounds[0][3] == 6.0 && st.light_walks_owed >= rn::kClipmapEventWalks);
            }
            JAGE_CHECK(st.light_bricks <= share && st.light_shares[0] == 0);
            events += st.light_shares[1];
            background += st.light_shares[2];
            active = std::max(active, st.light_active);
            if (st.settled) break;
        }
        std::printf("    tier %s: a set of %u bricks, %u rounds: %u event bricks and %u of the background's %u in %u frames\n", std::string(rn::scene_clipmap_tier_name(tier)).c_str(), set, rounds, events,
                    background, active, frames + 1);
        JAGE_CHECK(set > 0 && rounds >= 4 && events <= set * rounds && background > active && background <= (rn::scene_clipmap_tier_params(tier).refine_walks + 1) * active && frames < 3000);
        h.world.advance_tick();
        JAGE_CHECK(h.renderer->render_to_image(h.world, h.settings, img, h.error));
        const rn::SceneClipmapStats still = h.renderer->scene_clipmap()->stats();
        JAGE_CHECK(still.settled && still.light_bricks == 0 && still.light_events == 0 && still.light_walks_owed == 0 && still.event_bound_count == 0 && still.dispatches == 0);
        // only the lamp's own set takes the light away and brings it back
        JAGE_CHECK(rn::clipmap_cells_at(*h.renderer->scene_clipmap(), h.scene.desc.points, first, h.error));
        JAGE_CHECK(rn::gi_scene_light(h.world, h.scene, false) && rn::settle_clipmap(*h.renderer, h.world, h.settings, 3600, frames, h.error));
        JAGE_CHECK(rn::clipmap_cells_at(*h.renderer->scene_clipmap(), h.scene.desc.points, off, h.error));
        JAGE_CHECK(rn::gi_scene_light(h.world, h.scene, true) && rn::settle_clipmap(*h.renderer, h.world, h.settings, 3600, frames, h.error));
        JAGE_CHECK(rn::clipmap_cells_at(*h.renderer->scene_clipmap(), h.scene.desc.points, again, h.error));
        const std::size_t count = h.scene.desc.points.size();
        JAGE_CHECK(never_off.size() == count && first.size() == count && off.size() == count && again.size() == count);
        for (std::size_t i = 0; i < count && i < never_off.size() && i < first.size() && i < off.size() && i < again.size(); ++i) {
            const double apart = never_off[i] > 0 ? std::fabs(again[i] - never_off[i]) / never_off[i] : 1.0, apart_first = never_off[i] > 0 ? std::fabs(first[i] - never_off[i]) / never_off[i] : 1.0;
            std::printf("      %s: fresh %.6g, first on %.6g (%.2f %% apart), off %.6g, on again %.6g (%.2f %% apart)\n", h.scene.desc.points[i].name.c_str(), never_off[i], first[i], 100.0 * apart_first, off[i],
                        again[i], 100.0 * apart);
            // one set of the low tier's 32 rays more or less in a mean moves it by 4 percent
            const double bound = tier == rn::SceneClipmapTier::Low ? 0.06 : 0.03;
            JAGE_CHECK(apart <= bound && apart_first <= bound && off[i] >= 0 && off[i] < 0.5 * again[i]);
        }
        // a small step up marks the range alone; a brick due in both sets in one frame is lit once, so the count lies between that set's rounds and those of both
        h.world.get<rn::Light>(h.scene.lights[0])->intensity *= 1.05f;
        h.world.advance_tick();
        JAGE_CHECK(h.renderer->render_to_image(h.world, h.settings, img, h.error));
        const std::uint32_t range = h.renderer->scene_clipmap()->stats().light_marked;
        std::printf("      %u bricks in the lamp's range\n", range);
        JAGE_CHECK(range > 0 && range < set && events >= range * rounds);
    }
}

// A cell's rays are few: one set leaves blotches along a plain wall, the mean of the sets the walks add does not.
JAGE_TEST(clipmapgpu, the_bounce_along_a_plain_wall_of_a_closed_room_settles_without_blotches) {
    Jobs jobs;
    for (const rn::SceneClipmapTier tier : {rn::SceneClipmapTier::High, rn::SceneClipmapTier::Medium, rn::SceneClipmapTier::Low}) {
        GiHarness h(rn::GiSceneKind::Box, tier);
        if (!jage::test::require_graphics_device(h.dev, "scene clipmap")) return;
        if (rn::refusal_test::skips(*h.dev, "gi.scene_clipmap")) return;
        if (!tier_runs(h, tier)) continue;
        JAGE_CHECK(h.ok);
        // a point a cell over the red wall, away from its edges
        constexpr std::size_t kSide = 8;
        std::vector<rn::GiPoint> points(kSide * kSide);
        for (std::size_t v = 0; v < kSide; ++v) for (std::size_t u = 0; u < kSide; ++u) {
            const double a = 0.25 * static_cast<double>(u), b = 0.25 * static_cast<double>(v);
            points[v * kSide + u].position = {-2, 0.625 + b, -0.875 + a};
            points[v * kSide + u].normal = {1, 0, 0};
        }
        // rms of a point off the mean of the two beside it along each axis, over its value
        const auto blotches = [&](double& out) {
            std::vector<double> luma;
            if (!rn::clipmap_cells_at(*h.renderer->scene_clipmap(), points, luma, h.error) || luma.size() != points.size()) return false;
            double sum = 0;
            std::size_t n = 0;
            for (std::size_t v = 1; v + 1 < kSide; ++v) for (std::size_t u = 1; u + 1 < kSide; ++u) {
                const std::size_t at = v * kSide + u;
                if (!(luma[at] > 0)) return false;
                const double d = luma[at] - 0.25 * (luma[at - 1] + luma[at + 1] + luma[at - kSide] + luma[at + kSide]);
                sum += d * d / (luma[at] * luma[at]);
                ++n;
            }
            out = std::sqrt(sum / static_cast<double>(n));
            return true;
        };
        const std::uint32_t refine = rn::scene_clipmap_tier_params(tier).refine_walks;
        std::vector<std::uint8_t> img;
        double one = 0, settled = 0;
        std::uint32_t frames = 0, owed = 0;
        for (; frames < 3000; ++frames) {
            h.world.advance_tick();
            if (rn::SceneClipmap* c = h.renderer->scene_clipmap()) c->set_catch_up(true);
            JAGE_CHECK(h.renderer->render_to_image(h.world, h.settings, img, h.error));
            const rn::SceneClipmapStats& st = h.renderer->scene_clipmap()->stats();
            // the light is in and the last walks that replace still run: every cell holds one ray set
            if (owed > refine + 2 && st.light_walks_owed == refine + 2) JAGE_CHECK(blotches(one));
            owed = st.light_walks_owed;
            if (st.settled) break;
        }
        JAGE_CHECK(blotches(settled));
        std::printf("    tier %s: %.4f with one ray set, %.4f after %u more, settled in %u frames\n", std::string(rn::scene_clipmap_tier_name(tier)).c_str(), one, settled, refine, frames);
        // the wall's own shading is part of both, and more of the second with the low tier's 32 rays a set
        JAGE_CHECK(frames < 3000 && one > 0 && settled < (tier == rn::SceneClipmapTier::Low ? 0.7 : 0.6) * one);
    }
}

// A door swings open while 64 boxes move: counted from its stop the room holds 90 percent of the light its rounds bring within 180, 180 and 320 frames; one set is marked.
JAGE_TEST(clipmapgpu, a_door_that_stops_marks_its_set_once_and_the_room_reaches_ninety_percent_within_the_tiers_frames) {
    Jobs jobs;
    for (const auto& [tier, bound] : kDoorBounds) {
        GiHarness h(rn::GiSceneKind::Door, tier);
        if (!jage::test::require_graphics_device(h.dev, "scene clipmap")) return;
        if (rn::refusal_test::skips(*h.dev, "gi.scene_clipmap")) return;
        if (!tier_runs(h, tier)) continue;
        JAGE_CHECK(h.ok);
        rn::GiResponse r;
        const bool ran = rn::gi_response(*h.renderer, h.world, h.scene, h.settings, 600, r, h.error);
        JAGE_CHECK(ran);
        if (!ran) { std::printf("    %s\n", h.error.c_str()); continue; }
        print_response(tier, r);
        JAGE_CHECK(r.set_bricks > 0 && r.set_bricks <= r.active && r.rounds >= 4 && r.moving_bricks > 0);
        JAGE_CHECK(r.marks == 1);
        JAGE_CHECK(r.event_frames <= r.round_frames + 2);
        JAGE_CHECK(r.most_lit > 0 && r.most_lit <= kLitCap);
        JAGE_CHECK(r.frames.size() == 3 && r.before.size() == 3 && r.settled.size() == 3);
        for (std::size_t i = 0; i < r.frames.size() && i < r.before.size() && i < r.settled.size(); ++i) {
            std::printf("      %s: %.4g to %.4g, 90 %% after %u frames (bound %u), settled at %.4g\n", h.scene.desc.points[i].name.c_str(), r.before[i], r.arrived[i], r.frames[i], bound, r.settled[i]);
            JAGE_CHECK(std::fabs(r.arrived[i] - r.settled[i]) <= kOneSetOff * r.settled[i]);
            JAGE_CHECK(r.before[i] >= 0 && r.before[i] < 0.05 * r.settled[i] && r.settled[i] > 0.0005 && r.frames[i] > 0);
            JAGE_CHECK(r.frames[i] <= bound);
        }
    }
}

namespace {
struct BuildRun { bool ran = false; std::uint32_t frames = 0, levels = 0, built_mask = 0, pending_tasks = 0; };
// Frames at the tier's rate until every level is built, at most `limit`, and the queue at that frame.
BuildRun frames_to_built(GiHarness& h, std::uint32_t limit) {
    BuildRun r;
    for (r.frames = 1; r.frames <= limit; ++r.frames) {
        if (!rn::gi_scene_run(*h.renderer, h.world, h.scene, h.settings, 1, false, h.error)) return r;
        const rn::SceneClipmapStats& st = h.renderer->scene_clipmap()->stats();
        r.levels = st.levels;
        r.built_mask = 0;
        for (std::uint32_t l = 0; l < st.levels; ++l) {
            const std::array<std::int32_t, 6>& v = st.valid[l];
            if (st.built[l] && v[3] > v[0] && v[4] > v[1] && v[5] > v[2]) r.built_mask |= 1u << l;
        }
        r.pending_tasks = st.pending_tasks;
        if (st.levels > 0 && r.built_mask == (1u << st.levels) - 1u) break;
    }
    r.ran = true;
    return r;
}
}  // namespace

// 64 boxes moving from the first frame: every level is built within twice the frames of a still build plus 60.
JAGE_TEST(clipmapgpu, every_level_is_built_while_64_boxes_move_from_the_first_frame) {
    Jobs jobs;
    for (const rn::SceneClipmapTier tier : {rn::SceneClipmapTier::High, rn::SceneClipmapTier::Medium, rn::SceneClipmapTier::Low}) {
        GiHarness still(rn::GiSceneKind::Lamp, tier);
        if (!jage::test::require_graphics_device(still.dev, "scene clipmap")) return;
        if (rn::refusal_test::skips(*still.dev, "gi.scene_clipmap")) return;
        if (!tier_runs(still, tier)) continue;
        JAGE_CHECK(still.ok);
        still.scene.desc.movers = 0;
        const BuildRun s = frames_to_built(still, 3600);
        if (!s.ran) std::printf("    tier %s: the still run failed: %s\n", std::string(rn::scene_clipmap_tier_name(tier)).c_str(), still.error.c_str());
        JAGE_CHECK(s.ran && s.levels > 0 && s.frames <= 3600);
        if (!s.ran || s.levels == 0 || s.frames > 3600) continue;
        const std::uint32_t bound = 2 * s.frames + 60;
        GiHarness h(rn::GiSceneKind::Lamp, tier);
        JAGE_CHECK(h.ok);
        const BuildRun m = frames_to_built(h, bound);
        if (!m.ran) std::printf("    tier %s: the moving run failed: %s\n", std::string(rn::scene_clipmap_tier_name(tier)).c_str(), h.error.c_str());
        JAGE_CHECK(m.ran);
        if (!m.ran) continue;
        std::printf("    tier %s: still built after %u frames, moving %s %u frames (bound %u, levels built %x of %u, %u tasks queued then)\n", std::string(rn::scene_clipmap_tier_name(tier)).c_str(),
                    s.frames, m.frames > bound ? "not built after" : "built after", std::min(m.frames, bound), bound, m.built_mask, m.levels, m.pending_tasks);
        JAGE_CHECK(m.levels > 0 && m.frames <= bound);
    }
}

// A door alone in a still scene: being voxelised where it rests 60 frames after its stop marks neither queue, and the walk ends.
JAGE_TEST(clipmapgpu, a_door_voxelised_where_it_rests_marks_no_set_of_moving_boxes) {
    Jobs jobs;
    GiHarness probe(rn::GiSceneKind::Door, rn::SceneClipmapTier::High);
    if (!jage::test::require_graphics_device(probe.dev, "scene clipmap")) return;
    if (rn::refusal_test::skips(*probe.dev, "gi.scene_clipmap")) return;
    const rn::SceneClipmapTier tier = probe.dev->capabilities().backend == jage::rhi::Backend::Metal ? rn::SceneClipmapTier::High : rn::SceneClipmapTier::Low;
    GiHarness h(rn::GiSceneKind::Door, tier);
    JAGE_CHECK(h.ok);
    // the 64 boxes stay where they are
    h.scene.desc.movers = 0;
    h.scene.door_start = ~std::uint32_t{0};
    std::uint32_t frames = 0;
    JAGE_CHECK(rn::settle_clipmap(*h.renderer, h.world, h.settings, 3600, frames, h.error));
    h.scene.door_start = h.scene.frame;
    std::uint32_t swing_marks = 0;
    for (std::uint32_t f = 0; f < 60; ++f) {
        JAGE_CHECK(rn::gi_scene_run(*h.renderer, h.world, h.scene, h.settings, 1, false, h.error));
        if (h.renderer->scene_clipmap()->stats().light_marked_moving > 0) ++swing_marks;
    }
    std::uint32_t moving_marks = 0, event_marks = 0, uploaded_late = 0;
    bool settled = false;
    for (frames = 0; frames < 3000 && !settled; ++frames) {
        JAGE_CHECK(rn::gi_scene_run(*h.renderer, h.world, h.scene, h.settings, 1, false, h.error));
        const rn::SceneClipmapStats st = h.renderer->scene_clipmap()->stats();
        if (st.light_marked_moving > 0) ++moving_marks;
        if (st.light_marked > 0) ++event_marks;
        if (frames >= 30) uploaded_late += st.bricks_uploaded;
        settled = st.settled;
    }
    std::printf("    tier %s: the moving set marked in %u frames of the swing and %u after the stop, an event set in %u; %u bricks uploaded at rest; settled after %u frames\n",
                std::string(rn::scene_clipmap_tier_name(tier)).c_str(), swing_marks, moving_marks, event_marks, uploaded_late, frames);
    JAGE_CHECK(swing_marks == 60 && moving_marks == 0 && event_marks == 1 && uploaded_late > 0 && settled && frames > 60);
}

// A window that scrolls marks the bricks that enter in the frame each is uploaded, also those a later frame uploads.
JAGE_TEST(clipmapgpu, a_scroll_marks_every_brick_that_enters_in_the_frame_it_is_uploaded) {
    Jobs jobs;
    GiHarness probe(rn::GiSceneKind::Lamp, rn::SceneClipmapTier::Medium);
    if (!jage::test::require_graphics_device(probe.dev, "scene clipmap")) return;
    if (rn::refusal_test::skips(*probe.dev, "gi.scene_clipmap")) return;
    const rn::SceneClipmapTier tier = probe.dev->capabilities().backend == jage::rhi::Backend::Metal ? rn::SceneClipmapTier::Medium : rn::SceneClipmapTier::Low;
    GiHarness h(rn::GiSceneKind::Lamp, tier);
    JAGE_CHECK(h.ok);
    std::uint32_t frames = 0;
    JAGE_CHECK(rn::settle_clipmap(*h.renderer, h.world, h.settings, 3600, frames, h.error));
    const rn::SceneClipmapTierParams params = rn::scene_clipmap_tier_params(tier);
    const std::uint32_t side = params.voxels / rn::kClipmapBrick, slab = side * side;
    // one brick of level 0 along x
    const jage::schema::Vec3 at = h.world.get<scn::Transform>(h.scene.camera)->position;
    h.world.get<scn::Transform>(h.scene.camera)->position = {at.x + 2.5f, at.y, at.z};
    std::vector<std::uint8_t> img;
    std::uint32_t recentred = 0, entered = 0, marked = 0, mark_frames = 0, entry_frames = 0;
    bool settled = false;
    for (frames = 0; frames < 3000 && !settled; ++frames) {
        h.world.advance_tick();
        JAGE_CHECK(h.renderer->render_to_image(h.world, h.settings, img, h.error));
        const rn::SceneClipmapStats st = h.renderer->scene_clipmap()->stats();
        recentred += st.recentred;
        entered += st.light_entered;
        marked += st.light_marked_scrolled;
        if (st.light_entered > 0) ++entry_frames;
        if (st.light_marked_scrolled > 0) ++mark_frames;
        // a frame that takes bricks in marks them
        JAGE_CHECK((st.light_entered > 0) == (st.light_marked_scrolled > 0) || st.light_marked_scrolled == 0);
        settled = frames > 4 && st.settled;
    }
    std::printf("    tier %s: %u recentres, %u bricks entered in %u frames (a slab is %u, %u uploads a frame), %u bricks marked in %u frames; settled after %u frames\n",
                std::string(rn::scene_clipmap_tier_name(tier)).c_str(), recentred, entered, entry_frames, slab, params.bricks_per_frame, marked, mark_frames, frames);
    JAGE_CHECK(recentred >= 1 && entered == slab * recentred && mark_frames == entry_frames && marked >= mark_frames && settled);
}

// A moving box that leaves its place while a built level steps and settles queues its trace so its old shadow clears once the level completes.
JAGE_TEST(clipmapgpu, a_box_moving_while_a_built_level_steps_clears_its_old_shadow_once_the_level_completes) {
    Jobs jobs;
    Harness h(rn::ClipmapSceneKind::Overhang, rn::SceneClipmapTier::High);
    if (!jage::test::require_graphics_device(h.dev, "scene clipmap")) return;
    if (rn::refusal_test::skips(*h.dev, "gi.scene_clipmap")) return;
    JAGE_CHECK(h.ok);
    const float open = h.probe(1);
    const std::array<float, 6>& p = h.scene.probes[1];
    std::vector<std::uint8_t> img;
    // move the mover beside probe 1 as a compact dynamic box and let its arrival trace drain completely before stepping
    h.world.get<scn::Transform>(h.scene.mover)->scale = {0.6f, 0.8f, 0.6f};
    h.place_mover(p[0] + 0.7f, 0.65f, p[2]);
    JAGE_CHECK(h.renderer->render_to_image(h.world, h.settings, img, h.error));
    std::uint32_t arrive_frames = 0;
    for (std::uint32_t k = 1; k < 55; ++k) {
        h.world.advance_tick();
        JAGE_CHECK(h.renderer->render_to_image(h.world, h.settings, img, h.error));
        const rn::SceneClipmapStats st = h.renderer->scene_clipmap()->stats();
        if (st.bricks_pending == 0 && st.pending_tasks == 0) { arrive_frames = k; break; }
    }
    const rn::SceneClipmapStats before_st = h.renderer->scene_clipmap()->stats();
    const float shaded = h.probe(1, false);
    std::printf("    arrive in %u frames (dyn %u, tasks %u): open %.4f, shaded %.4f\n",
                arrive_frames, before_st.dynamic_sources, before_st.pending_tasks, static_cast<double>(open), static_cast<double>(shaded));
    JAGE_CHECK(arrive_frames > 0 && before_st.dynamic_sources == 1 && before_st.pending_tasks == 0 && shaded >= 0 && shaded < open - 0.05f);
    // step only level 0 by one brick along +x while the mover leaves probe 1 in the same frame
    h.world.get<scn::Transform>(h.scene.camera)->position = {7.6f, h.scene.eye.y, h.scene.eye.z};
    h.place_mover(40.0f, 0.65f, 40.0f);
    JAGE_CHECK(h.renderer->render_to_image(h.world, h.settings, img, h.error));
    const rn::SceneClipmapStats step_st = h.renderer->scene_clipmap()->stats();
    // advance at the tier's rate until the step's bricks, distances, reach and trace queue drain (before the slow refresh walk sweeps probe 1)
    std::uint32_t drain_frames = 0;
    for (std::uint32_t k = 1; k < 400; ++k) {
        h.world.advance_tick();
        JAGE_CHECK(h.renderer->render_to_image(h.world, h.settings, img, h.error));
        const rn::SceneClipmapStats st = h.renderer->scene_clipmap()->stats();
        if (st.bricks_pending == 0 && st.pending_tasks == 0) { drain_frames = k; break; }
    }
    const rn::SceneClipmapStats drained = h.renderer->scene_clipmap()->stats();
    const float back = h.probe(1, false);
    const float settled_open = h.probe(1);
    std::printf("    after step+leave (recentred %u, drained in %u frames, refresh_rows %u): %.4f, settled %.4f\n",
                step_st.recentred, drain_frames, drained.refresh_rows, static_cast<double>(back), static_cast<double>(settled_open));
    JAGE_CHECK(step_st.recentred == 1 && drain_frames > 0 && drained.bricks_pending == 0 && drained.pending_tasks == 0);
    JAGE_CHECK(std::fabs(back - settled_open) < 1e-4f && std::fabs(settled_open - open) < 0.02f);
}

// A moving box that leaves an already-traced part of an unbuilt level while that level is incomplete queues its trace so the old shadow clears once built.
JAGE_TEST(clipmapgpu, a_box_moving_while_an_unbuilt_level_is_incomplete_clears_its_old_shadow_once_built) {
    Jobs jobs;
    Harness h(rn::ClipmapSceneKind::Overhang, rn::SceneClipmapTier::High);
    if (!jage::test::require_graphics_device(h.dev, "scene clipmap")) return;
    if (rn::refusal_test::skips(*h.dev, "gi.scene_clipmap")) return;
    JAGE_CHECK(h.ok);
    const float open = h.probe(1);
    const std::array<float, 6>& p = h.scene.probes[1];
    std::vector<std::uint8_t> img;
    // settle 6 m away on -x so jumping back to eye jumps level 0 (making it unbuilt) while coarser levels stay built
    h.world.get<scn::Transform>(h.scene.camera)->position = {0.5f, h.scene.eye.y, h.scene.eye.z};
    h.world.advance_tick();
    JAGE_CHECK(h.settle());
    // jump level 0 back to eye and put the compact mover beside probe 1 as a dynamic box
    h.world.get<scn::Transform>(h.scene.camera)->position = h.scene.eye;
    h.world.get<scn::Transform>(h.scene.mover)->scale = {0.6f, 0.8f, 0.6f};
    h.place_mover(p[0] + 0.7f, 0.65f, p[2]);
    JAGE_CHECK(h.renderer->render_to_image(h.world, h.settings, img, h.error));
    // advance until level 0's whole-window trace has run past probe 1 and its 3x3x3 filter while level 0 is still unbuilt
    const float pre_trace = h.probe(1, false);
    std::uint32_t traced_frame = 0, settled_probe = 0;
    bool saw_change = false;
    float last_v = pre_trace, shaded = open;
    for (std::uint32_t k = 1; k < 400; ++k) {
        if (k % 40 == 0) h.place_mover(p[0] + 0.7f + (k % 80 == 0 ? 0.0f : 0.0001f), 0.65f, p[2]);
        else h.world.advance_tick();
        JAGE_CHECK(h.renderer->render_to_image(h.world, h.settings, img, h.error));
        const rn::SceneClipmapStats st = h.renderer->scene_clipmap()->stats();
        const bool unbuilt = st.valid[0][3] <= st.valid[0][0];
        const float v = h.probe(1, false);
        if (st.bricks_pending == 0 && st.voxels_distanced == 0 && st.cells_reached == 0 && st.cells_traced > 0) {
            if (std::fabs(v - pre_trace) > 1e-4f) saw_change = true;
            if (saw_change && std::fabs(v - last_v) < 1e-5f) ++settled_probe; else settled_probe = 0;
        }
        last_v = v;
        if (unbuilt && st.dynamic_sources == 1 && settled_probe >= 3 && v >= 0 && v < open - 0.05f) { traced_frame = k; shaded = v; break; }
    }
    const rn::SceneClipmapStats mid = h.renderer->scene_clipmap()->stats();
    std::printf("    unbuilt shaded at frame %u (valid0 [%d,%d), dyn %u): open %.4f, shaded %.4f\n",
                traced_frame, mid.valid[0][0], mid.valid[0][3], mid.dynamic_sources, static_cast<double>(open), static_cast<double>(shaded));
    JAGE_CHECK(traced_frame > 0 && mid.valid[0][3] <= mid.valid[0][0] && mid.dynamic_sources == 1 && shaded < open - 0.05f);
    // step unbuilt level 0 by one brick along +x (making complete[0] false while !levels[0].built) and move the box away in the same frame
    h.world.get<scn::Transform>(h.scene.camera)->position = {7.6f, h.scene.eye.y, h.scene.eye.z};
    h.place_mover(40.0f, 0.65f, 40.0f);
    JAGE_CHECK(h.renderer->render_to_image(h.world, h.settings, img, h.error));
    const rn::SceneClipmapStats step_st = h.renderer->scene_clipmap()->stats();
    // advance at the tier's rate until level 0 finishes its build and drains its trace queue (before the slow refresh walk sweeps probe 1)
    std::uint32_t drain_frames = 0;
    for (std::uint32_t k = 1; k < 500; ++k) {
        h.world.advance_tick();
        JAGE_CHECK(h.renderer->render_to_image(h.world, h.settings, img, h.error));
        const rn::SceneClipmapStats st = h.renderer->scene_clipmap()->stats();
        if (st.valid[0][3] > st.valid[0][0] && st.bricks_pending == 0 && st.pending_tasks == 0) { drain_frames = k; break; }
    }
    const rn::SceneClipmapStats drained = h.renderer->scene_clipmap()->stats();
    const float back = h.probe(1, false);
    const float settled_open = h.probe(1);
    std::printf("    after unbuilt step+leave (recentred %u, drained in %u frames, refresh_rows %u): %.4f, settled %.4f\n",
                step_st.recentred, drain_frames, drained.refresh_rows, static_cast<double>(back), static_cast<double>(settled_open));
    JAGE_CHECK(step_st.recentred >= 1 && drain_frames > 0 && drained.valid[0][3] > drained.valid[0][0] && drained.bricks_pending == 0 && drained.pending_tasks == 0);
    JAGE_CHECK(std::fabs(back - settled_open) < 1e-4f && std::fabs(settled_open - open) < 0.02f);
}

// Lamp scene at the tier's rate with 64 moving boxes: every injected box's cells are traced within bounded frames across waves,
// and every level's refresh walk finishes a full turn within its bound while the boxes keep moving.
JAGE_TEST(clipmapgpu, every_moving_box_and_the_refresh_walk_finish_within_bounds_while_64_boxes_move) {
    Jobs jobs;
    struct Bound { rn::SceneClipmapTier tier; std::uint32_t box_frames, refresh_frames; };
    const Bound bounds[] = {
        {rn::SceneClipmapTier::Low, 60, 1080},
        {rn::SceneClipmapTier::Medium, 200, 1220},
        {rn::SceneClipmapTier::High, 400, 1720},
    };
    for (const Bound& b : bounds) {
        GiHarness h(rn::GiSceneKind::Lamp, b.tier);
        if (!jage::test::require_graphics_device(h.dev, "scene clipmap")) return;
        if (rn::refusal_test::skips(*h.dev, "gi.scene_clipmap")) return;
        if (!tier_runs(h, b.tier)) continue;
        JAGE_CHECK(h.ok);
        h.settings.gi_bounce = rn::GiBounce::Off;
        const rn::SceneClipmapTierParams tp = rn::scene_clipmap_tier_params(b.tier);
        // build the lamp scene with all 64 boxes moving under catch-up until every level is built and its bricks are settled
        std::vector<std::uint8_t> warm_img;
        bool built = false;
        for (std::uint32_t w = 0; w < 600 && !built; ++w) {
            rn::gi_scene_step(h.world, h.scene, ++h.scene.frame);
            if (rn::SceneClipmap* c = h.renderer->scene_clipmap()) c->set_catch_up(true);
            const bool ok = h.renderer->render_to_image(h.world, h.settings, warm_img, h.error);
            if (rn::SceneClipmap* c = h.renderer->scene_clipmap()) c->set_catch_up(false);
            JAGE_CHECK(ok);
            if (!ok) break;
            const rn::SceneClipmap* c = h.renderer->scene_clipmap();
            if (c == nullptr) continue;
            const rn::SceneClipmapStats& st = c->stats();
            bool ready = st.levels == tp.levels && st.bricks_pending == 0 && st.voxels_distanced == 0 && st.cells_reached == 0 && st.boxes == tp.boxes;
            for (std::uint32_t l = 0; l < st.levels && ready; ++l)
                ready = st.built[l] && st.valid[l][3] > st.valid[l][0] && st.valid[l][4] > st.valid[l][1] && st.valid[l][5] > st.valid[l][2];
            built = ready;
        }
        JAGE_CHECK(built);
        rn::SceneClipmap* cm = h.renderer->scene_clipmap();
        JAGE_CHECK(cm != nullptr);
        if (!built || cm == nullptr) continue;
        const std::int32_t cc = static_cast<std::int32_t>(tp.voxels / 2);
        const std::size_t level_cells = static_cast<std::size_t>(cc) * static_cast<std::size_t>(cc) * static_cast<std::size_t>(cc);
        std::array<rn::ClipmapInt3, rn::kClipmapMaxLevels> win_lo{};
        for (std::uint32_t l = 0; l < tp.levels; ++l) {
            const rn::ClipmapInt3 o = cm->window_origin(l);
            win_lo[l] = {o.x / 2, o.y / 2, o.z / 2};
        }
        struct CellBox { std::int32_t lo[3], hi[3]; bool empty = true; };
        const auto snapshot_boxes = [&] {
            struct Cand { double dist; std::array<double, 3> pos; std::array<double, 3> half; };
            std::vector<Cand> cands;
            const std::array<double, 3> cam{static_cast<double>(h.scene.desc.eye[0]), static_cast<double>(h.scene.desc.eye[1]), static_cast<double>(h.scene.desc.eye[2])};
            for (const jage::ecs::Entity e : h.scene.movers) {
                const auto* t = h.world.get_read<scn::Transform>(e);
                if (t == nullptr) continue;
                const std::array<double, 3> pos{static_cast<double>(t->position.x), static_cast<double>(t->position.y), static_cast<double>(t->position.z)};
                const std::array<double, 3> half{0.5 * std::fabs(static_cast<double>(t->scale.x)), 0.5 * std::fabs(static_cast<double>(t->scale.y)), 0.5 * std::fabs(static_cast<double>(t->scale.z))};
                const double dx = pos[0] - cam[0], dy = pos[1] - cam[1], dz = pos[2] - cam[2];
                cands.push_back({std::sqrt(dx * dx + dy * dy + dz * dz), pos, half});
            }
            std::sort(cands.begin(), cands.end(), [](const Cand& x, const Cand& y) { return x.dist < y.dist; });
            if (cands.size() > tp.boxes) cands.resize(tp.boxes);
            std::vector<std::array<CellBox, rn::kClipmapMaxLevels>> out(cands.size());
            for (std::size_t i = 0; i < cands.size(); ++i) {
                const double rad = std::sqrt(cands[i].half[0] * cands[i].half[0] + cands[i].half[1] * cands[i].half[1] + cands[i].half[2] * cands[i].half[2]);
                for (std::uint32_t l = 0; l < tp.levels; ++l) {
                    const double cell = rn::scene_clipmap_voxel_size(l) * 2.0;
                    const double reach = rad * 3.0 + cell;
                    CellBox cb{};
                    cb.empty = false;
                    for (int k = 0; k < 3; ++k) {
                        const std::int32_t wlo = k == 0 ? win_lo[l].x : k == 1 ? win_lo[l].y : win_lo[l].z;
                        const double h_ext = cands[i].half[static_cast<std::size_t>(k)];
                        const std::int32_t lo = std::max(wlo, static_cast<std::int32_t>(std::floor((cands[i].pos[static_cast<std::size_t>(k)] - h_ext - reach) / cell)));
                        const std::int32_t hi = std::min(wlo + cc, static_cast<std::int32_t>(std::floor((cands[i].pos[static_cast<std::size_t>(k)] + h_ext + reach) / cell)) + 1);
                        cb.lo[k] = lo - wlo;
                        cb.hi[k] = hi - wlo;
                        if (cb.hi[k] <= cb.lo[k]) cb.empty = true;
                    }
                    out[i][l] = cb;
                }
            }
            return out;
        };
        std::array<std::vector<std::uint8_t>, rn::kClipmapMaxLevels> box_cov{}, ref_cov{};
        std::array<std::size_t, rn::kClipmapMaxLevels> ref_marked{};
        for (std::uint32_t l = 0; l < tp.levels; ++l) {
            box_cov[l].assign(level_cells, 0);
            ref_cov[l].assign(level_cells, 0);
        }
        auto req = snapshot_boxes();
        const auto mark = [&](std::vector<std::uint8_t>& grid, std::size_t& count, std::uint32_t l, const rn::ClipmapTraceBox& t) {
            const std::int32_t x0 = std::max(0, t.lo.x - win_lo[l].x), x1 = std::min(cc, t.hi.x - win_lo[l].x);
            const std::int32_t y0 = std::max(0, t.lo.y - win_lo[l].y), y1 = std::min(cc, t.hi.y - win_lo[l].y);
            const std::int32_t z0 = std::max(0, t.lo.z - win_lo[l].z), z1 = std::min(cc, t.hi.z - win_lo[l].z);
            for (std::int32_t z = z0; z < z1; ++z)
                for (std::int32_t y = y0; y < y1; ++y) {
                    const std::size_t base = (static_cast<std::size_t>(z) * static_cast<std::size_t>(cc) + static_cast<std::size_t>(y)) * static_cast<std::size_t>(cc);
                    for (std::int32_t x = x0; x < x1; ++x)
                        if (grid[base + static_cast<std::size_t>(x)] == 0) { grid[base + static_cast<std::size_t>(x)] = 1; ++count; }
                }
        };
        const auto boxes_covered = [&](const auto& target) {
            std::size_t done = 0;
            for (std::size_t i = 0; i < target.size(); ++i) {
                bool ok = true;
                for (std::uint32_t l = 0; l < tp.levels && ok; ++l) {
                    const CellBox& cb = target[i][l];
                    if (cb.empty) continue;
                    for (std::int32_t z = cb.lo[2]; z < cb.hi[2] && ok; ++z)
                        for (std::int32_t y = cb.lo[1]; y < cb.hi[1] && ok; ++y) {
                            const std::size_t base = (static_cast<std::size_t>(z) * static_cast<std::size_t>(cc) + static_cast<std::size_t>(y)) * static_cast<std::size_t>(cc);
                            for (std::int32_t x = cb.lo[0]; x < cb.hi[0]; ++x)
                                if (box_cov[l][base + static_cast<std::size_t>(x)] == 0) { ok = false; break; }
                        }
                }
                if (ok) ++done;
            }
            return done;
        };
        const auto start_turns = cm->stats().refresh_turns;
        const std::uint32_t start_waves = cm->stats().box_waves;
        std::uint32_t wave1_frames = 0, wave2_start = 0, wave2_frames = 0, max_cells = 0;
        std::array<std::uint32_t, rn::kClipmapMaxLevels> refresh_done{};
        std::size_t ignored = 0;
        for (std::uint32_t f = 1; f <= b.refresh_frames; ++f) {
            JAGE_CHECK(rn::gi_scene_run(*h.renderer, h.world, h.scene, h.settings, 1, false, h.error));
            const rn::SceneClipmapStats st = cm->stats();
            max_cells = std::max(max_cells, st.cells_traced);
            for (const rn::ClipmapTraceBox& t : cm->last_traces()) {
                if (t.level >= tp.levels) continue;
                if (t.refresh) mark(ref_cov[t.level], ref_marked[t.level], t.level, t);
                else mark(box_cov[t.level], ignored, t.level, t);
            }
            if (wave1_frames == 0 && boxes_covered(req) == req.size()) {
                wave1_frames = f;
                wave2_start = f;
                req = snapshot_boxes();
                for (std::uint32_t l = 0; l < tp.levels; ++l) std::fill(box_cov[l].begin(), box_cov[l].end(), std::uint8_t{0});
            } else if (wave1_frames > 0 && wave2_frames == 0 && boxes_covered(req) == req.size()) {
                wave2_frames = f - wave2_start;
            }
            bool all_ref = true;
            for (std::uint32_t l = 0; l < tp.levels; ++l) {
                if (refresh_done[l] == 0 && ref_marked[l] == level_cells && st.refresh_turns[l] > start_turns[l]) refresh_done[l] = f;
                if (refresh_done[l] == 0) all_ref = false;
            }
            if (wave1_frames > 0 && wave2_frames > 0 && all_ref) break;
        }
        const std::size_t final_cov = boxes_covered(req);
        const std::uint32_t waves_done = cm->stats().box_waves - start_waves;
        std::printf("    tier %-6s: wave1 %u frames, wave2 %u frames (bound %u, covered %zu/%zu, %u waves), refresh [%u, %u, %u, %u] (bound %u), max cells/frame %u (budget %u + %d)\n",
                    std::string(rn::scene_clipmap_tier_name(b.tier)).c_str(), wave1_frames, wave2_frames, b.box_frames, final_cov, req.size(), waves_done,
                    refresh_done[0], refresh_done[1], refresh_done[2], refresh_done[3], b.refresh_frames, max_cells, tp.cells_per_frame, cc);
        JAGE_CHECK(wave1_frames > 0 && wave1_frames <= b.box_frames);
        JAGE_CHECK(wave2_frames > 0 && wave2_frames <= b.box_frames);
        JAGE_CHECK(waves_done >= 2);
        for (std::uint32_t l = 0; l < tp.levels; ++l) JAGE_CHECK(refresh_done[l] > 0 && refresh_done[l] <= b.refresh_frames);
        JAGE_CHECK(max_cells <= tp.cells_per_frame + static_cast<std::uint32_t>(cc));
    }
}

JAGE_TEST(clipmapgpu, terrain_albedo_uses_each_control_channel_and_splat_slice) {
    Harness h(rn::ClipmapSceneKind::ClosedRoom, rn::SceneClipmapTier::Low);
    if (!h.dev || rn::refusal_test::skips(*h.dev, "gi.scene_clipmap")) return;
    JAGE_CHECK(h.ok);
    if (!h.ok) return;
    auto& t = h.renderer->textures();
    const auto solid = [](std::uint8_t r, std::uint8_t g, std::uint8_t b) {
        jage::assets::Image img;
        img.width = img.height = 1;
        img.srgb = false;
        img.pixels = {r, g, b, 0};
        return img;
    };
    const jage::assets::Image maps[] = {solid(255, 0, 0), solid(0, 255, 0), solid(0, 0, 0), solid(0, 0, 0), solid(0, 0, 255)};
    const jage::assets::Image weights[] = {solid(32, 96, 0), solid(127, 0, 0)};
    rn::GpuMaterial mat;
    mat.terrain_layer_count = 5;
    mat.splat_array = t.add_array("terrain/splat", maps, false);
    mat.control_array = t.add_array("terrain/weights", weights, false);
    JAGE_CHECK(mat.splat_array && mat.control_array);
    const auto c = rn::clipmap_material_colour(mat, t);
    JAGE_CHECK(c.albedo[0] == 32 && c.albedo[1] == 96 && c.albedo[2] == 127);
}

JAGE_TEST(clipmapgpu, repainting_a_bound_runtime_texture_changes_the_wall_radiance) {
    Jobs jobs;
    auto dev = jage::test::try_create_native_device("jage-clipmap-repaint", true);
    if (!jage::test::require_graphics_device(dev, "clipmap repaint") || rn::refusal_test::skips(*dev, "gi.bounce")) return;
    std::uint64_t id = 0;
    Corridor c(*dev, [&](rn::Renderer& r) {
        id = r.create_texture("paint", 8, 8, rn::TextureFormat::RGBA8, true, false);
        JAGE_CHECK(r.runtime_texture(id)->set_pixels32(std::vector<rn::Color32>(64, {0, 255, 0, 255})) && r.apply_texture(id));
        rn::GpuMaterial m;
        m.base_map = r.texture_index(id);
        m.sampler = r.textures().sampler();
        return r.materials().add("paint-wall", m, "Lit", false, false);
    }, true, true);
    JAGE_CHECK(c.ok);
    if (!c.ok) return;
    auto settings = corridor_settings(rn::SceneClipmapTier::Low);
    settings.gi_bounce = rn::GiBounce::Pixel;
    const auto index = c.renderer->texture_index(id);
    const rn::ClipmapRay rays[] = {{{0, 0, -1}, {0, -1, 0}}};
    for (int step = 0; step < 2; ++step) {
        if (step) {
            JAGE_CHECK(c.renderer->runtime_texture(id)->set_pixels32(std::vector<rn::Color32>(64, {255, 0, 0, 255})) && c.renderer->apply_texture(id));
            JAGE_CHECK(c.renderer->texture_index(id) == index);
        }
        std::uint32_t frames = 0;
        JAGE_CHECK(rn::settle_clipmap(*c.renderer, c.world, settings, 900, frames, c.error));
        std::vector<rn::ClipmapRayResult> hits;
        JAGE_CHECK(rn::trace_clipmap_rays(*c.renderer, c.world, settings, rays, hits, c.error) && hits.size() == 1);
        if (hits.empty()) return;
        const auto& rgb = hits[0].radiance;
        std::printf("    paint %d after %u frames: %.6f %.6f\n", step, frames, static_cast<double>(rgb[0]), static_cast<double>(rgb[1]));
        JAGE_CHECK(hits[0].outcome == rn::ClipmapRayOutcome::Hit && (step ? rgb[0] > 4 * rgb[1] : rgb[1] > 4 * rgb[0]));
    }
}

JAGE_TEST(clipmapgpu, graph_bounce_takes_the_blackboard_or_the_target_without_changing_the_draw) {
    Jobs jobs;
    auto dev = jage::test::try_create_native_device("jage-clipmap-graph", true);
    if (!jage::test::require_graphics_device(dev, "clipmap graph") || rn::refusal_test::skips(*dev, "gi.bounce")) return;
    std::vector<float> unchanged;
    double grey = 0;
    for (int mode = 0; mode < 4; ++mode) {
        Corridor c(*dev, [mode](rn::Renderer& r) {
            sg::Graph g = sg::new_graph("indirect", sg::TargetMaterial::Lit);
            std::string id, error;
            if (mode == 1) JAGE_CHECK(sg::set_target(g, "gi_albedo", json::Value(0.25), error));
            if (mode >= 2) JAGE_CHECK(sg::add_property(g, "color", "Red", "_BaseColor", id, error));
            if (mode == 3) {
                JAGE_CHECK(sg::add_property(g, "color", "Glow", "_EmissionColor", id, error));
                JAGE_CHECK(sg::add_property(g, "texture2d", "Base", "_BaseMap", id, error));
                JAGE_CHECK(sg::add_property(g, "texture2d", "Emission", "_EmissionMap", id, error));
            }
            auto m = sg::default_material(g, "indirect", "indirect");
            if (mode == 2) m.find("properties")->set("_BaseColor", json::Array{1, 0, 0, 1});
            if (mode == 3) {
                m.find("properties")->set("_BaseColor", json::Array{1, 1, 1, 1});
                m.find("properties")->set("_EmissionColor", json::Array{1, 1, 0, 1});
                m.set("textures", json::Object{{"_BaseMap", json::Value("red.png")}, {"_EmissionMap", json::Value("cyan.png")}});
            }
            const auto load = [](const std::string& path, jage::assets::Image& img) {
                img.width = img.height = 1;
                if (path == "red.png") img.pixels = {255, 0, 0, 255};
                else img.pixels = {0, 255, 255, 255};
                return true;
            };
            std::vector<std::string> issues;
            const auto mat = rn::add_graph_material(r.materials(), r.textures(), "indirect", g, "indirect", m, load, sg::GenerateOptions{}, issues);
            JAGE_CHECK(issues.empty());
            return mat;
        }, true, true);
        JAGE_CHECK(c.ok);
        if (!c.ok) return;
        auto settings = corridor_settings(rn::SceneClipmapTier::Low);
        std::vector<float> pixels;
        JAGE_CHECK(c.render(settings, pixels));
        if (mode == 0) unchanged = pixels;
        else JAGE_CHECK(pixels == unchanged);
        settings.gi_bounce = rn::GiBounce::Pixel;
        std::uint32_t frames = 0;
        JAGE_CHECK(rn::settle_clipmap(*c.renderer, c.world, settings, 900, frames, c.error));
        const rn::ClipmapRay rays[] = {{{0, 0, -1}, {0, -1, 0}}};
        std::vector<rn::ClipmapRayResult> hits;
        JAGE_CHECK(rn::trace_clipmap_rays(*c.renderer, c.world, settings, rays, hits, c.error) && hits.size() == 1);
        if (hits.empty()) return;
        const auto& rgb = hits.front().radiance;
        const auto backend = jage::rhi::backend_name(dev->capabilities().backend);
        std::printf("    graph %d: rgb=%.9g %.9g %.9g backend=%.*s preset=%s settle_frame=%" PRIu32 "\n",
                    mode, static_cast<double>(rgb[0]), static_cast<double>(rgb[1]), static_cast<double>(rgb[2]),
                    static_cast<int>(backend.size()), backend.data(), JAGE_CLIPMAP_TEST_PRESET, frames);
        JAGE_CHECK(hits[0].outcome == rn::ClipmapRayOutcome::Hit && rgb[0] > 0);
        if (mode == 0) grey = static_cast<double>(rgb[0]);
        if (mode == 1) JAGE_CHECK(static_cast<double>(rgb[0]) < grey * 0.6);
        if (mode == 2) JAGE_CHECK(rgb[0] > 4 * rgb[1]);
        if (mode == 3) JAGE_CHECK(rgb[0] < 1 && rgb[1] == 1 && rgb[2] == 0);
    }
}

JAGE_TEST(clipmapgpu, a_moving_thin_mesh_preserves_flux_and_reacts_to_a_material_edit) {
    Jobs jobs;
    GiHarness h(rn::GiSceneKind::Emissive, rn::SceneClipmapTier::Low);
    if (!jage::test::require_graphics_device(h.dev, "thin emitter") || rn::refusal_test::skips(*h.dev, "gi.bounce")) return;
    JAGE_CHECK(h.ok);
    if (!h.ok) return;
    const auto e = h.scene.emitter;
    JAGE_CHECK(h.world.alive(e));
    if (!h.world.alive(e)) return;
    const auto* mr = h.world.get_read<rn::MeshRenderer>(e);
    const auto binding = mr->material.id;
    h.renderer->bind_mesh(mr->mesh.id, h.renderer->meshes().add_primitive("flux/plane", rn::make_plane(1, 1)));
    auto* t = h.world.get<scn::Transform>(e);
    t->scale = {1, 1, 0.5f};
    t->position.y = 1;
    JAGE_CHECK(rn::gi_scene_run(*h.renderer, h.world, h.scene, h.settings, 900, true, h.error));
    h.world.get<scn::Transform>(e)->position.x = -1;
    const rn::ClipmapRay rays[] = {{{-1, 1.75, 1}, {0, -1, 0}}, {{-1, 0.5, 1}, {0, 1, 0}}};
    for (int step = 0; step < 2; ++step) {
        rn::GpuMaterial m;
        m.sampler = h.renderer->textures().sampler();
        m.base_color[0] = m.base_color[1] = m.base_color[2] = 0;
        m.emission_color[step] = 10;
        m.emission_color[3] = 1;
        h.renderer->bind_material(binding, h.renderer->materials().add("flux/source", m, "Lit", false, false));
        std::vector<rn::ClipmapRayResult> hits;
        JAGE_CHECK(rn::trace_clipmap_rays(*h.renderer, h.world, h.settings, rays, hits, h.error) && hits.size() == 2);
        for (const auto& v : hits) {
            std::printf("    thin emitter %d, outcome %u, red %.4f green %.4f\n", step, static_cast<unsigned>(v.outcome), static_cast<double>(v.radiance[0]), static_cast<double>(v.radiance[1]));
            JAGE_CHECK(v.outcome == rn::ClipmapRayOutcome::Box);
            JAGE_CHECK(std::fabs((step ? v.radiance[1] : v.radiance[0]) * 2 - 10) <= 1);
            JAGE_CHECK((step ? v.radiance[0] : v.radiance[1]) == 0);
        }
        JAGE_CHECK(h.renderer->scene_clipmap()->stats().light_marked_moving > 0);
    }
}

JAGE_TEST(clipmapgpu, the_moving_emitter_lights_the_new_floor_and_leaves_the_old_one) {
    Jobs jobs;
    for (const auto tier : {rn::SceneClipmapTier::Low, rn::SceneClipmapTier::Medium, rn::SceneClipmapTier::High}) {
        GiHarness h(rn::GiSceneKind::Emissive, tier);
        if (!jage::test::require_graphics_device(h.dev, "emissive") || rn::refusal_test::skips(*h.dev, "gi.bounce")) return;
        if (!tier_runs(h, tier)) continue;
        JAGE_CHECK(h.ok);
        if (!h.ok) return;
        const auto e = h.scene.emitter;
        JAGE_CHECK(h.world.alive(e));
        if (!h.world.alive(e)) return;
        JAGE_CHECK(rn::gi_enable_emitter(*h.renderer, h.world, h.scene, h.error));
        const bool low = tier == rn::SceneClipmapTier::Low, high = tier == rn::SceneClipmapTier::High;
        const int limit = low ? 120 : high ? 30 : 60;
        JAGE_CHECK(rn::gi_scene_run(*h.renderer, h.world, h.scene, h.settings, 900, true, h.error));
        const double ref = rn::gi_reference(h.scene.desc, h.scene.desc.points[0])[0];
        const auto directions = rn::clipmap_cosine_directions({0, 1, 0}, rn::kClipmapProbeRays);
        std::vector<rn::ClipmapRay> rays;
        for (const auto& d : directions) rays.push_back({{0, 0.2, -1}, d});
        std::vector<rn::ClipmapRayResult> hits;
        JAGE_CHECK(rn::trace_clipmap_rays(*h.renderer, h.world, h.settings, rays, hits, h.error) && hits.size() == rays.size());
        if (hits.empty()) return;
        double mean = 0;
        for (const auto& hit : hits) mean += luma_of(hit.radiance);
        mean /= static_cast<double>(hits.size());
        std::printf("    tier %s, floor 1 m from panel %.5f, reference %.5f\n", std::string(rn::scene_clipmap_tier_name(tier)).c_str(), mean, ref);
        JAGE_CHECK(ref > 0 && std::fabs(mean - ref) <= ref * (low ? 0.25 : 0.2));
        rn::GiEmitterResponse r;
        JAGE_CHECK(rn::gi_emitter_response(*h.renderer, h.world, h.scene, h.settings, r, h.error));
        for (std::size_t p = 0; p < 2; ++p) {
            std::printf("    %s cell %.5f -> %.5f at bound, settled %.5f\n", p ? "new" : "old", r.first_cell[p], r.at_bound[p], r.last_cell[p]);
            JAGE_CHECK(r.last_cell[p] > 0 && std::fabs(r.at_bound[p] - r.last_cell[p]) <= 0.1 * r.last_cell[p]);
            JAGE_CHECK(p == 0 ? r.last_cell[p] < r.first_cell[p] : r.last_cell[p] > r.first_cell[p]);
            std::printf("    %s floor %.5f -> %.5f in %u frames\n", p ? "new" : "old", r.before[p], r.settled[p], r.frames[p]);
            JAGE_CHECK(r.before[p] > 0 && r.settled[p] > 0 && r.frames[p] <= static_cast<unsigned>(limit));
            JAGE_CHECK(p == 0 ? r.settled[p] < r.before[p] : r.settled[p] > r.before[p]);
        }
        const double bound = low ? 0.04 : high ? 0.40 : 0.14;
        std::printf("    moving emitter p95 %.6f raw, %.6f at cap %u, %.6f at one less, %.6f cell\n", r.raw_p95, r.p95, r.cap, r.shorter_p95, r.cell_p95);
        JAGE_CHECK(r.p95 > 0 && r.p95 <= bound);
        JAGE_CHECK(r.cap == (low ? 23u : high ? 1u : 5u));
        JAGE_CHECK(high ? r.p95 == r.raw_p95 : r.p95 < r.raw_p95);
        JAGE_CHECK(r.cell_p95 >= 0 && r.cell_p95 <= bound);
    }
}
