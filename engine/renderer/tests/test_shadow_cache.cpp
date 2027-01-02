#include "jage/renderer/impostor_scene.hpp"
#include "jage/renderer/hlod_scene.hpp"
// The sun's cached shadow levels (manual 15, "Sun shadow cache").
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <span>
#include <string>
#include <thread>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/assets/impostor.hpp"
#include "jage/assets/mesh.hpp"
#include "jage/core/json.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/cloth.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/graph_materials.hpp"
#include "jage/renderer/hlod.hpp"
#include "jage/renderer/impostor.hpp"
#include "jage/renderer/quality.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/rendergraph/graph.hpp"
#include "jage/rhi/device_table.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/components.hpp"
#include "jage/shadergraph/material.hpp"
#include "jage/shadergraph/tools.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/test/jage_store_range.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "../src/cull_stage.hpp"
#include "../src/local_shadows.hpp"
#include "../src/sun_cells.hpp"

namespace rn = jage::renderer;

namespace {
struct Device {
    std::unique_ptr<jage::rhi::Device> device;
    std::unique_ptr<rn::Renderer> renderer;
    Device() {
        device = jage::test::try_create_native_device("sun-shadow-cache-tests", true);
        if (!device) return;
        if (!jage::jobs::started()) jage::jobs::start();
        renderer = std::make_unique<rn::Renderer>(*device);
        std::string error;
        if (!renderer->init(error)) { std::printf("    %s\n", error.c_str()); renderer.reset(); }
    }
};
Device& device() { static Device d; return d; }

// A yard of crates on a floor under a sun 40 degrees up, the camera above one edge looking in.
struct Yard {
    jage::ecs::World world;
    std::vector<jage::ecs::Entity> crates;
    jage::ecs::Entity camera, sun, floor;
    std::uint64_t next_id = 579001;
    std::uint32_t cube = 0, material = 0;
    explicit Yard(rn::Renderer& renderer) {
        cube = renderer.meshes().add_primitive("test/sun-cache-cube", rn::make_cube(1));
        rn::GpuMaterial m;
        m.sampler = renderer.textures().sampler();
        m.base_color[0] = m.base_color[1] = m.base_color[2] = 0.6f;
        material = renderer.materials().add("test/sun-cache-grey", m, "Lit", false, false);
        floor = box(renderer, {0, -0.1f, -12}, {60, 0.2f, 60});
        for (int r = 0; r < 5; ++r)
            for (int c = 0; c < 5; ++c) crates.push_back(box(renderer, {static_cast<float>(c) * 4 - 8, 0.5f + 0.1f * static_cast<float>(c), -static_cast<float>(r) * 5 - 2}, {1, 1 + 0.2f * static_cast<float>(r), 1}));
        const jage::ecs::TypeId light_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
        sun = world.create(light_types);
        world.get<jage::scene::Transform>(sun)->rotation = rn::quat_from_euler_degrees(-40, 30, 0);
        rn::Light* l = world.get<rn::Light>(sun);
        l->kind = rn::LightKind::Directional; rn::set_reference_intensity(*l, 1.5f); l->shadows = true;
        const jage::ecs::TypeId cam_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
        camera = world.create(cam_types);
        jage::scene::Transform* eye = world.get<jage::scene::Transform>(camera);
        eye->position = {0, 6, 6};
        eye->rotation = rn::quat_from_euler_degrees(-30, 0, 0);
        world.advance_tick();
    }
    jage::ecs::Entity box(rn::Renderer& renderer, const jage::schema::Vec3& position, const jage::schema::Vec3& scale) {
        const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
        const jage::ecs::Entity e = world.create(types);
        jage::scene::Transform* t = world.get<jage::scene::Transform>(e);
        t->position = position; t->scale = scale;
        rn::MeshRenderer* mr = world.get<rn::MeshRenderer>(e);
        mr->mesh.id = next_id++; mr->material.id = next_id++;
        renderer.bind_mesh(mr->mesh.id, cube);
        renderer.bind_material(mr->material.id, material);
        return e;
    }
    void look(float yaw, float pitch) { world.get<jage::scene::Transform>(camera)->rotation = rn::quat_from_euler_degrees(pitch, yaw, 0); world.advance_tick(); }
    // a static ramp 15 degrees steep before the first row, and a crate standing on it that slides `along` metres up its slope
    jage::ecs::Entity ramp, ramp_crate;
    jage::schema::Quat slope{};
    jage::schema::Vec3 ramp_at{2, 0.75f, 0.5f};
    void add_ramp(rn::Renderer& renderer) {
        slope = rn::quat_from_euler_degrees(0, 0, 15);
        ramp = box(renderer, ramp_at, {5, 0.2f, 2.5f});
        world.get<jage::scene::Transform>(ramp)->rotation = slope;
        ramp_crate = box(renderer, ramp_at, {0.8f, 0.8f, 0.8f});
        world.get<jage::scene::Transform>(ramp_crate)->rotation = slope;
        slide(-1.2f);
    }
    void slide(float along) {
        const jage::schema::Vec3 t = rn::rotate(slope, {1, 0, 0}), n = rn::rotate(slope, {0, 1, 0});
        // the crate's base on the ramp's top face: half the ramp's thickness and half the crate's height along the normal
        world.get<jage::scene::Transform>(ramp_crate)->position = {ramp_at.x + t.x * along + n.x * 0.5f, ramp_at.y + t.y * along + n.y * 0.5f, ramp_at.z + t.z * along + n.z * 0.5f};
        world.advance_tick();
    }
};

rn::RenderSettings yard_settings(bool cache = true) {
    rn::RenderSettings s = rn::test_scene_settings();
    s.width = 320; s.height = 180;
    s.sun_shadow_cache = cache;
    return s;
}
// the sun's levels (their static tiles), those of them that drew this frame, and the moving tiles drawn
std::uint32_t levels(const rn::Renderer& r) { std::uint32_t n = 0; for (const rn::ShadowView& v : r.shadow_views()) n += v.kind == 0 && v.layer != 2 && !v.strip ? 1u : 0u; return n; }
std::uint32_t levels_drawn(const rn::Renderer& r) { std::uint32_t n = 0; for (const rn::ShadowView& v : r.shadow_views()) n += v.kind == 0 && v.layer != 2 && !v.strip && v.render ? 1u : 0u; return n; }
rn::Light* add_moon(Yard& yard);
// the levels a drawn dirty rect redrew in part, and the texels of the drawn rects, moving tiles and whole levels
std::uint32_t rect_levels(const rn::Renderer& r) {
    std::uint32_t n = 0;
    for (const rn::ShadowView& v : r.shadow_views()) {
        if (v.kind != 0 || v.layer == 2 || v.strip) continue;
        bool any = false;
        for (const rn::ShadowView& q : r.shadow_views()) any = any || (q.kind == 0 && q.rect && q.render && q.x == v.x && q.y == v.y);
        n += any ? 1u : 0u;
    }
    return n;
}
// the largest difference of two images' bytes (256 when their sizes differ)
int largest_apart(const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b) {
    if (a.size() != b.size()) return 256;
    int most = 0;
    for (std::size_t i = 0; i < a.size(); ++i) most = std::max(most, std::abs(static_cast<int>(a[i]) - static_cast<int>(b[i])));
    return most;
}
std::uint64_t rect_texels(const rn::Renderer& r) { std::uint64_t n = 0; for (const rn::ShadowView& v : r.shadow_views()) n += v.kind == 0 && v.rect && v.render ? static_cast<std::uint64_t>(v.clip_w) * v.clip_h : 0u; return n; }
std::uint64_t moving_texels(const rn::Renderer& r) { std::uint64_t n = 0; for (const rn::ShadowView& v : r.shadow_views()) n += v.kind == 0 && v.layer == 2 && v.render ? static_cast<std::uint64_t>(v.size) * v.size : 0u; return n; }
std::uint32_t moving_drawn(const rn::Renderer& r) { std::uint32_t n = 0; for (const rn::ShadowView& v : r.shadow_views()) n += v.kind == 0 && v.layer == 2 && v.render ? 1u : 0u; return n; }
// Count levels, including each one that points at a tile drawn for an outer level.
std::uint32_t check_drawn_levels(const rn::Renderer& r) {
    const auto& views = r.shadow_views();
    const auto half = r.stats().shadow_atlas / 2;
    std::uint32_t count = 0, owned = 0;
    for (const rn::ShadowView& v : views) {
        if (v.kind != 0 || v.layer == 2 || v.strip || !v.layered) continue;
        ++count;
        JAGE_CHECK(v.moving_view < views.size());
        if (v.moving_view >= views.size()) continue;
        const auto& tile = views[v.moving_view];
        JAGE_CHECK(tile.kind == 0 && tile.layer == 2 && tile.render && !tile.shared && tile.light == v.light);
        JAGE_CHECK(tile.x == v.moving_x && tile.y == v.moving_y && tile.size == v.size && tile.level >= v.level);
        if (tile.level == v.level) ++owned;
        const auto own = std::find_if(views.begin(), views.end(), [&](const rn::ShadowView& m) {
            return m.kind == 0 && m.layer == 2 && m.light == v.light && m.level == v.level;
        });
        JAGE_CHECK(own != views.end());
        if (own == views.end()) continue;
        JAGE_CHECK(own->x == v.x && own->y == v.y + half);
        JAGE_CHECK(own->shared == (&*own != &tile) && own->render == !own->shared);
        JAGE_CHECK(own->grid_x == tile.grid_x && own->grid_y == tile.grid_y && own->moving_half == tile.moving_half);
    }
    JAGE_CHECK(owned == moving_drawn(r) && owned == r.stats().sun_shadow_views_moving);
    return count;
}
bool uncached_image(rn::Renderer& r, Yard& yard, std::vector<std::uint8_t>& out) {
    std::string error;
    return r.render_to_image(yard.world, yard_settings(false), out, error);
}
// The same frame drawn from emptied tiles, for a scene with a moving caster: its tile is a view of its own, so its edge is not the uncached frame's. The tiles are empty after it too.
bool fresh_image(rn::Renderer& r, Yard& yard, const rn::RenderSettings& s, std::vector<std::uint8_t>& out) {
    std::string error;
    r.empty_sun_shadow_cache();
    const bool drawn = r.render_to_image(yard.world, s, out, error);
    r.empty_sun_shadow_cache();
    return drawn;
}
}  // namespace

// A still scene under a still camera: every level draws in the first frame and none after it; the image is the uncached frame's bit for bit.
JAGE_TEST(shadows, a_still_yard_under_the_sun_draws_no_shadow_level_after_the_first_frame) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    Yard yard(renderer);
    std::string error;
    std::vector<std::uint8_t> uncached, first, later;
    JAGE_CHECK(uncached_image(renderer, yard, uncached));
    JAGE_CHECK(renderer.render_to_image(yard.world, yard_settings(), first, error));
    const rn::RenderStats one = renderer.stats();
    std::printf("    frame 1: %u of %u levels drawn, %u shadow draws\n", levels_drawn(renderer), levels(renderer), one.shadow_draws);
    JAGE_CHECK(levels(renderer) >= 2 && levels_drawn(renderer) == levels(renderer) && one.shadow_draws > 0 && one.sun_shadow_views_rendered == levels(renderer));
    std::uint32_t drawn = 0, draws = 0;
    bool same = true;
    for (int f = 0; f < 4; ++f) {
        JAGE_CHECK(renderer.render_to_image(yard.world, yard_settings(), later, error));
        drawn += levels_drawn(renderer);
        draws += renderer.stats().shadow_draws;
        same = same && later == first;
    }
    std::printf("    frames 2 to 5: %u levels drawn, %u shadow draws, %u kept, image %s, %s the uncached frame\n", drawn, draws, renderer.stats().sun_shadow_views_cached,
                same ? "the same" : "changed", first == uncached ? "equal to" : "apart from");
    JAGE_CHECK(drawn == 0 && draws == 0 && renderer.stats().sun_shadow_views_cached == levels(renderer) && same && first == uncached);
    // the yard's shadows are in the image: without them a share of the pixels is brighter
    rn::RenderSettings off = yard_settings();
    off.shadows = false;
    std::vector<std::uint8_t> unshadowed;
    JAGE_CHECK(renderer.render_to_image(yard.world, off, unshadowed, error));
    std::size_t darker = 0;
    for (std::size_t i = 0; i + 3 < first.size(); i += 4) darker += first[i] + first[i + 1] + first[i + 2] + 6 < unshadowed[i] + unshadowed[i + 1] + unshadowed[i + 2] ? 1u : 0u;
    std::printf("    %zu of %zu pixels darker than the frame without shadows\n", darker, first.size() / 4);
    JAGE_CHECK(darker > first.size() / 4 / 20);
}

// A camera turning on the spot over 24 headings and four pitches keeps every level's tile: no level draws and no caster draws after the first frame.
JAGE_TEST(shadows, a_turning_camera_draws_no_shadow_level_and_matches_the_uncached_frame) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    Yard yard(renderer);
    std::string error;
    std::vector<std::uint8_t> img, ref;
    JAGE_CHECK(renderer.render_to_image(yard.world, yard_settings(), img, error));
    std::uint32_t drawn = 0, draws = 0, apart = 0, compared = 0;
    for (int h = 0; h < 24; ++h) {
        yard.look(static_cast<float>(h) * 15, -20.0f - static_cast<float>(h % 4) * 10);
        JAGE_CHECK(renderer.render_to_image(yard.world, yard_settings(), img, error));
        drawn += levels_drawn(renderer);
        draws += renderer.stats().shadow_draws;
        if (h % 6 == 5) {
            JAGE_CHECK(uncached_image(renderer, yard, ref));
            ++compared;
            apart += img == ref ? 0u : 1u;
            // the uncached frame emptied the cache: the next pose draws every level once
            JAGE_CHECK(renderer.render_to_image(yard.world, yard_settings(), img, error));
        }
    }
    std::printf("    24 poses: %u levels drawn, %u shadow draws; %u of %u poses apart from the uncached frame\n", drawn, draws, apart, compared);
    JAGE_CHECK(drawn == 0 && draws == 0 && apart == 0 && compared == 4);
}

// A crate moving 2 cm a frame: in the frame it starts, the static tiles it reaches redraw its rect once without it, and from then on it draws alone into those
// levels' moving tiles; at rest after kRestFrames the static tiles redraw its rect once with it and the moving tiles go. Both switch frames equal the uncached frame.
JAGE_TEST(shadows, a_moving_crate_draws_alone_in_its_levels_moving_tiles_and_the_static_tiles_once_at_each_layer_switch) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    Yard yard(renderer);
    std::string error;
    std::vector<std::uint8_t> img, ref;
    const auto step = [&]() { yard.world.get<jage::scene::Transform>(yard.crates[12])->position.x += 0.02f; yard.world.advance_tick(); return renderer.render_to_image(yard.world, yard_settings(), img, error); };
    JAGE_CHECK(renderer.render_to_image(yard.world, yard_settings(), img, error) && renderer.render_to_image(yard.world, yard_settings(), img, error));
    JAGE_CHECK(levels_drawn(renderer) == 0 && moving_drawn(renderer) == 0);
    const std::uint32_t n = levels(renderer);
    // the switch to moving, compared at once (the uncached frame empties the cache, so the next frame draws every static tile)
    JAGE_CHECK(step());
    const std::uint32_t start_static = rect_levels(renderer), start_whole = levels_drawn(renderer), reach = check_drawn_levels(renderer), tiles = moving_drawn(renderer);
    JAGE_CHECK(fresh_image(renderer, yard, yard_settings(), ref));
    const bool start_equal = img == ref;
    JAGE_CHECK(step());
    const std::uint32_t refill = levels_drawn(renderer), refill_moving = check_drawn_levels(renderer);
    std::uint32_t later_static = 0, later_wrong = 0, draws = 0, casters = 0;
    for (int f = 0; f < 7; ++f) {
        JAGE_CHECK(step());
        const rn::RenderStats& st = renderer.stats();
        later_static += levels_drawn(renderer) + rect_levels(renderer);
        later_wrong += check_drawn_levels(renderer) != reach || moving_drawn(renderer) != tiles || st.sun_shadow_draws != tiles || (!st.gpu_shadow_cull && st.shadow_casters != tiles) ? 1u : 0u;
        draws = st.sun_shadow_draws; casters = st.shadow_casters;
    }
    JAGE_CHECK(fresh_image(renderer, yard, yard_settings(), ref));
    const bool moving_equal = img == ref;
    std::printf("    the switch frame: %u of %u static tiles drew whole, %u by rects, and %u moving tiles drew, %s the uncached frame; refill %u with %u layered; 7 frames after: %u static tiles, each frame %u moving tiles with %u draws and %u casters (%u frames otherwise); frame %s the uncached one\n",
                start_whole, n, start_static, tiles, start_equal ? "equal to" : "apart from", refill, refill_moving, later_static, tiles, draws, casters, later_wrong, moving_equal ? "equal to" : "apart from");
    JAGE_CHECK(tiles == 1 && reach > tiles && reach < n && start_whole == 0 && start_static == reach && start_equal && refill == n && refill_moving == reach && later_static == 0 && later_wrong == 0 && moving_equal);
    // at rest: after kRestFrames the switch frame redraws the crate's rects in the static tiles it reaches, with it, and no moving tile; compared at once
    JAGE_CHECK(renderer.render_to_image(yard.world, yard_settings(), img, error));
    std::uint32_t frames = 0, at_switch = 0, at_whole = 0, moving_at_switch = 0;
    for (; frames < 40; ++frames) {
        JAGE_CHECK(renderer.render_to_image(yard.world, yard_settings(), img, error));
        if (levels_drawn(renderer) + rect_levels(renderer) > 0) { at_switch = rect_levels(renderer); at_whole = levels_drawn(renderer); moving_at_switch = moving_drawn(renderer); break; }
        if (check_drawn_levels(renderer) != reach) break;
    }
    JAGE_CHECK(fresh_image(renderer, yard, yard_settings(), ref));
    const bool rest_equal = img == ref;
    JAGE_CHECK(renderer.render_to_image(yard.world, yard_settings(), img, error) && renderer.render_to_image(yard.world, yard_settings(), img, error));
    const std::uint32_t after = levels_drawn(renderer) + rect_levels(renderer) + moving_drawn(renderer);
    std::printf("    at rest: the switch frame %u frames later drew %u static tiles whole, %u by rects and %u moving tiles, %s the uncached frame; two frames after the refill: %u tiles\n", frames + 1, at_whole, at_switch,
                moving_at_switch, rest_equal ? "equal to" : "apart from", after);
    JAGE_CHECK(frames < 40 && at_whole == 0 && at_switch == reach && moving_at_switch == 0 && rest_equal && after == 0);
}

// Camera and crate placed so the crate's shadow lies in the blend from level 0 into level 1, both levels with a moving tile: the blend reads level 1's moving tile too.
JAGE_TEST(shadows, a_moving_crate_in_the_blend_between_two_levels_matches_the_uncached_frame) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    Yard yard(renderer);
    std::string error;
    std::vector<std::uint8_t> img, ref, still;
    JAGE_CHECK(renderer.render_to_image(yard.world, yard_settings(), img, error));
    const float radius = renderer.shadow_views()[0].sphere_radius, blend_end = renderer.shadow_views()[0].blend_end;
    const float start = 0.87f * radius, band = (start + blend_end) / 2;
    // the camera backs away along +z, 6 m up, until crate 12 lies in the middle of the band
    const jage::schema::Vec3 crate = yard.world.get_read<jage::scene::Transform>(yard.crates[12])->position;
    const float dy = 6 - crate.y;
    JAGE_CHECK(band > dy);
    yard.world.get<jage::scene::Transform>(yard.camera)->position = {crate.x, 6, crate.z + std::sqrt(band * band - dy * dy)};
    yard.world.advance_tick();
    JAGE_CHECK(renderer.render_to_image(yard.world, yard_settings(), still, error) && renderer.render_to_image(yard.world, yard_settings(), still, error));
    std::uint32_t layered01 = 0;
    for (int f = 0; f < 4; ++f) {
        yard.world.get<jage::scene::Transform>(yard.crates[12])->position.x += 0.02f;
        yard.world.advance_tick();
        JAGE_CHECK(renderer.render_to_image(yard.world, yard_settings(), img, error));
        const std::vector<rn::ShadowView>& v = renderer.shadow_views();
        layered01 += v.size() > 1 && v[0].layered && v[1].layered ? 1u : 0u;
    }
    JAGE_CHECK(fresh_image(renderer, yard, yard_settings(), ref));
    std::size_t apart = 0, moved = 0;
    for (std::size_t i = 0; i < img.size() && i < ref.size(); ++i) { apart += img[i] != ref[i] ? 1u : 0u; moved += img[i] != still[i] ? 1u : 0u; }
    std::printf("    level 0 radius %.2f m, band %.2f to %.2f m, crate at %.2f m: levels 0 and 1 both with a moving tile in %u of 4 frames; %zu bytes changed by the crate's move, %zu apart from the uncached frame\n",
                static_cast<double>(radius), static_cast<double>(start), static_cast<double>(blend_end), static_cast<double>(band), layered01, moved, apart);
    JAGE_CHECK(layered01 == 4 && moved > 0 && apart == 0);
}

namespace {
void check_equal_sun_tiles(bool capped, bool straight) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    Yard yard(renderer);
    rn::RenderSettings s = yard_settings();
    s.shadow_atlas = capped ? 512 : 4096;
    s.shadow_level_resolution = capped ? 128 : 1024;
    s.shadow_straight_edges = straight;
    if (capped) {
        (void)add_moon(yard);
        (void)add_moon(yard);
    }
    rn::RenderSettings u = s;
    u.sun_shadow_cache = false;
    std::string error;
    std::vector<std::uint8_t> first, with, gone, ref;
    // Drop any larger atlas retained by the previous test before measuring growth.
    rn::RenderSettings small = u;
    small.shadow_atlas = 512;
    JAGE_CHECK(renderer.render_to_image(yard.world, small, first, error));
    renderer.bind_mesh(579903, yard.cube);
    renderer.bind_material(579904, yard.material);
    rn::DrawParams p;
    p.mesh = 579903; p.material = 579904;
    const rn::Mat4 at = rn::Mat4::trs({1.5f, 0.6f, -6}, {}, {0.6f, 1.2f, 0.6f});
    JAGE_CHECK(renderer.render_to_image(yard.world, s, first, error) && renderer.render_to_image(yard.world, s, first, error));
    const std::uint32_t n = levels(renderer), side = renderer.stats().shadow_atlas, settled = levels_drawn(renderer);
    renderer.draw_mesh(p, at);
    JAGE_CHECK(renderer.render_to_image(yard.world, s, with, error));
    const std::uint32_t layered = check_drawn_levels(renderer);
    const std::uint32_t during = levels_drawn(renderer), during_moving = moving_drawn(renderer);
    JAGE_CHECK(renderer.render_to_image(yard.world, s, gone, error));
    const std::uint32_t after = levels_drawn(renderer);
    const bool gone_first = gone == first;
    JAGE_CHECK(renderer.render_to_image(yard.world, s, gone, error));
    const std::uint32_t settled_again = levels_drawn(renderer);
    renderer.draw_mesh(p, at);
    if (!capped) renderer.empty_sun_shadow_cache();  // the caster's moving tile is a view of its own: the reference draws it afresh
    JAGE_CHECK(renderer.render_to_image(yard.world, capped ? u : s, ref, error));
    std::printf("    %u levels in %u, %u drawn settled; the drawn caster: %u levels drew, %u moving tiles, %u layered, image %s the uncached one; the frame after: %u, image %s the first; then %u\n", n, side, settled,
                during, during_moving, layered, with == ref ? "equal to" : "apart from", after, gone_first ? "equals" : "differs from", settled_again);
    JAGE_CHECK(settled == 0 && with != first && with == ref && gone_first && settled_again == 0);
    if (capped) {
        // the straight edge's search spans most of a level of 128 texels, so there every level redraws
        JAGE_CHECK(n == 12 && side == 512 && during >= 1 && (straight ? during == n : during < n) && during_moving == 0 && layered == 0 && after == during);
    } else {
        JAGE_CHECK(n == 4 && side == 4096 && during == 0 && during_moving == 1 && layered == 3 && after == 0);
    }
}
}  // namespace

JAGE_TEST(shadows, four_equal_levels_reserve_the_moving_layer_before_a_caster_arrives) {
    check_equal_sun_tiles(false, true);
}

JAGE_TEST(shadows, without_room_for_moving_tiles_a_drawn_caster_draws_its_levels_whole_and_once_more_after_it_stops) {
    for (const bool straight : {false, true}) check_equal_sun_tiles(true, straight);
}

// The crate moving, then destroyed: its levels lose their moving tiles in that frame and no shadow of it stays.
JAGE_TEST(shadows, a_moving_crate_destroyed_leaves_no_sun_shadow_behind) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    Yard yard(renderer);
    std::string error;
    std::vector<std::uint8_t> moved, gone, ref;
    JAGE_CHECK(renderer.render_to_image(yard.world, yard_settings(), moved, error) && renderer.render_to_image(yard.world, yard_settings(), moved, error));
    for (int f = 0; f < 3; ++f) {
        yard.world.get<jage::scene::Transform>(yard.crates[12])->position.x += 0.02f;
        yard.world.advance_tick();
        JAGE_CHECK(renderer.render_to_image(yard.world, yard_settings(), moved, error));
    }
    const std::uint32_t before = moving_drawn(renderer);
    yard.world.destroy(yard.crates[12]);
    yard.world.advance_tick();
    JAGE_CHECK(renderer.render_to_image(yard.world, yard_settings(), gone, error));
    const std::uint32_t statics = levels_drawn(renderer), moving = moving_drawn(renderer);
    JAGE_CHECK(uncached_image(renderer, yard, ref));
    std::printf("    moving: %u moving tiles; destroyed: %u static and %u moving tiles drew, frame %s, %s the uncached one\n", before, statics, moving, gone == moved ? "unchanged" : "changed",
                gone == ref ? "equal to" : "apart from");
    JAGE_CHECK(before >= 1 && statics == 0 && moving == 0 && gone != moved && gone == ref);
}

// A moving crate under a walking camera and then a repack: each moving tile lies half the atlas below its static tile in every frame, static tiles draw only when their record moves.
JAGE_TEST(shadows, a_moving_tile_follows_its_levels_record_and_rect_and_matches_the_uncached_frame) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    Yard yard(renderer);
    std::string error;
    std::vector<std::uint8_t> img, ref;
    const auto step = [&]() { yard.world.get<jage::scene::Transform>(yard.crates[12])->position.x += 0.02f; yard.world.advance_tick(); return renderer.render_to_image(yard.world, yard_settings(), img, error); };
    JAGE_CHECK(renderer.render_to_image(yard.world, yard_settings(), img, error) && renderer.render_to_image(yard.world, yard_settings(), img, error) && step());
    float texel = 0;
    std::vector<std::pair<std::int64_t, std::int64_t>> before;
    for (const rn::ShadowView& v : renderer.shadow_views()) if (v.kind == 0 && v.layer != 2 && !v.strip) { before.emplace_back(v.grid_x, v.grid_y); if (texel == 0) texel = v.texel_world; }
    std::uint32_t moved = 0, drawn = 0, wrong = 0, unplaced = 0;
    for (int f = 0; f < 24; ++f) {
        yard.world.get<jage::scene::Transform>(yard.camera)->position.x += texel / 4;
        JAGE_CHECK(step());
        std::size_t k = 0;
        for (const rn::ShadowView& v : renderer.shadow_views()) {
            if (v.kind != 0 || v.layer == 2 || v.strip || k >= before.size()) continue;
            const bool record = v.grid_x != before[k].first || v.grid_y != before[k].second;
            moved += record ? 1u : 0u;
            drawn += v.scroll ? 1u : 0u;
            wrong += record != (v.scroll || v.render) ? 1u : 0u;
            before[k++] = {v.grid_x, v.grid_y};
        }
        unplaced += check_drawn_levels(renderer) > 0 ? 0u : 1u;
    }
    JAGE_CHECK(fresh_image(renderer, yard, yard_settings(), ref));
    const bool walk_equal = img == ref;
    std::printf("    24 walking frames with the crate moving: %u levels stepped on their grid, %u scrolled, %u apart; %u frames with a moving tile out of place; frame %s the uncached one\n", moved, drawn, wrong, unplaced,
                walk_equal ? "equal to" : "apart from");
    JAGE_CHECK(moved >= 1 && wrong == 0 && unplaced == 0 && walk_equal);
    // a second sun repacks the first sun's levels: their moving tiles move with them
    JAGE_CHECK(step() && step());
    std::vector<std::pair<std::uint32_t, std::uint32_t>> rects;
    for (const rn::ShadowView& v : renderer.shadow_views()) if (v.kind == 0 && v.layer != 2) rects.emplace_back(v.x, v.y);
    (void)add_moon(yard);
    JAGE_CHECK(step());
    std::uint32_t repacked = 0;
    for (std::size_t i = 0; i < renderer.shadow_views().size() && i < rects.size(); ++i) {
        const rn::ShadowView& v = renderer.shadow_views()[i];
        repacked += v.kind == 0 && v.layer != 2 && v.layered && (v.x != rects[i].first || v.y != rects[i].second) ? 1u : 0u;
    }
    const bool repack_placed = check_drawn_levels(renderer) >= repacked;
    JAGE_CHECK(fresh_image(renderer, yard, yard_settings(), ref));
    std::printf("    a second sun: %u layered levels moved in the atlas, moving tiles %s; frame %s the uncached one\n", repacked, repack_placed ? "with them" : "left behind", img == ref ? "equal to" : "apart from");
    JAGE_CHECK(repacked >= 1 && repack_placed && img == ref);
}

// Split screen: a second camera left of the frame camera draws every one of its levels into the atlas's lower half before the frame camera each frame,
// over the frame camera's moving tiles, which draw again in the frame camera's render; the frame camera's static tiles stay.
JAGE_TEST(shadows, split_screen_keeps_the_frame_cameras_static_tiles_and_redraws_its_moving_tiles_after_the_other_camera) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    Yard yard(renderer);
    yard.world.get<rn::Camera>(yard.camera)->viewport = {0.5f, 0, 0.5f, 1};
    yard.world.get<rn::Camera>(yard.camera)->priority = 1;
    const jage::ecs::TypeId cam_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
    const jage::ecs::Entity left = yard.world.create(cam_types);
    jage::scene::Transform* eye = yard.world.get<jage::scene::Transform>(left);
    eye->position = {-3, 5, 5};
    eye->rotation = rn::quat_from_euler_degrees(-30, 20, 0);
    yard.world.get<rn::Camera>(left)->viewport = {0, 0, 0.5f, 1};
    yard.world.advance_tick();
    std::string error;
    std::vector<std::uint8_t> img, ref;
    JAGE_CHECK(renderer.render_to_image(yard.world, yard_settings(), img, error) && renderer.render_to_image(yard.world, yard_settings(), img, error));
    const std::uint32_t cameras = renderer.stats().cameras, settled = levels_drawn(renderer);
    const std::uint64_t total = renderer.sun_shadow_views_drawn();
    std::uint32_t statics = 0, moving_frames = 0, first_static = 0, first_whole = 0;
    for (int f = 0; f < 6; ++f) {
        yard.world.get<jage::scene::Transform>(yard.crates[12])->position.x += 0.02f;
        yard.world.advance_tick();
        JAGE_CHECK(renderer.render_to_image(yard.world, yard_settings(), img, error));
        if (f == 0) { first_static = rect_levels(renderer); first_whole = levels_drawn(renderer); } else statics += levels_drawn(renderer) + rect_levels(renderer);
        moving_frames += moving_drawn(renderer) >= 1 ? 1u : 0u;
    }
    const std::uint64_t frame_camera_static = renderer.sun_shadow_views_drawn() - total;
    JAGE_CHECK(fresh_image(renderer, yard, yard_settings(), ref));
    std::printf("    %u cameras; settled %u static tiles; 6 frames with the crate moving: %u static tiles drawn whole and %u by rects in the first, %u after, moving tiles in %u of 6 frames, %llu frame camera static tiles drawn whole in all; frame %s the uncached one\n",
                cameras, settled, first_whole, first_static, statics, moving_frames, static_cast<unsigned long long>(frame_camera_static), img == ref ? "equal to" : "apart from");
    JAGE_CHECK(cameras == 2 && settled == 0 && first_whole == 0 && first_static >= 1 && statics == 0 && moving_frames == 6 && frame_camera_static == 0 && img == ref);
}

// A crate sliding on a static ramp: the ramp is in the static tiles, the crate in the moving tiles, and where they meet the nearer depth of the two equals the uncached frame.
JAGE_TEST(shadows, a_crate_sliding_on_a_static_ramp_matches_the_uncached_frame) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    Yard yard(renderer);
    yard.add_ramp(renderer);
    std::string error;
    std::vector<std::uint8_t> img, ref;
    JAGE_CHECK(renderer.render_to_image(yard.world, yard_settings(), img, error) && renderer.render_to_image(yard.world, yard_settings(), img, error));
    std::uint32_t moving_frames = 0, statics = 0;
    for (int f = 0; f < 6; ++f) {
        yard.slide(-1.2f + 0.05f * static_cast<float>(f + 1));
        JAGE_CHECK(renderer.render_to_image(yard.world, yard_settings(), img, error));
        moving_frames += moving_drawn(renderer) >= 1 ? 1u : 0u;
        if (f > 0) statics += levels_drawn(renderer);
    }
    JAGE_CHECK(fresh_image(renderer, yard, yard_settings(), ref));
    std::size_t apart = 0;
    int largest = 0;
    for (std::size_t i = 0; i < img.size() && i < ref.size(); ++i) { apart += img[i] != ref[i] ? 1u : 0u; largest = std::max(largest, std::abs(static_cast<int>(img[i]) - static_cast<int>(ref[i]))); }
    std::printf("    6 sliding frames: moving tiles in %u, static tiles after the first %u; %zu of %zu bytes apart from the uncached frame, by at most %d\n", moving_frames, statics, apart, img.size(), largest);
    JAGE_CHECK(moving_frames == 6 && statics == 0 && img.size() == ref.size() && apart == 0);
}

namespace {
// The yard's casters (floor and crates, axis-aligned boxes) whose box meets a strip's receivers: the cull's test of a box against a rectangle across the light with the filter's reach.
std::uint32_t casters_in_strip(const Yard& yard, const rn::ShadowView& sv) {
    const jage::schema::Vec3 dir = sv.forward;
    const jage::schema::Vec3 up_hint = std::fabs(dir.y) < 0.99f ? jage::schema::Vec3{0, 1, 0} : jage::schema::Vec3{1, 0, 0};
    jage::schema::Vec3 right{dir.y * up_hint.z - dir.z * up_hint.y, dir.z * up_hint.x - dir.x * up_hint.z, dir.x * up_hint.y - dir.y * up_hint.x};
    const float rl = std::sqrt(right.x * right.x + right.y * right.y + right.z * right.z);
    right = {right.x / rl, right.y / rl, right.z / rl};
    const jage::schema::Vec3 up{right.y * dir.z - right.z * dir.y, right.z * dir.x - right.x * dir.z, right.x * dir.y - right.y * dir.x};
    const float t = sv.texel_world, half = static_cast<float>(sv.size) / 2, margin = t * sv.reach;
    const float a0 = (static_cast<float>(sv.clip_x) - half) * t, a1 = (static_cast<float>(sv.clip_x + sv.clip_w) - half) * t;
    const float b0 = (half - static_cast<float>(sv.clip_y + sv.clip_h)) * t, b1 = (half - static_cast<float>(sv.clip_y)) * t;
    std::vector<jage::ecs::Entity> all = yard.crates;
    all.push_back(yard.floor);
    std::uint32_t n = 0;
    for (const jage::ecs::Entity e : all) {
        const jage::scene::Transform* tr = yard.world.get_read<jage::scene::Transform>(e);
        if (tr == nullptr) continue;
        float x0 = 1e30f, x1 = -1e30f, y0 = 1e30f, y1 = -1e30f;
        for (int k = 0; k < 8; ++k) {
            const jage::schema::Vec3 c{tr->position.x + ((k & 1) ? 0.5f : -0.5f) * tr->scale.x - sv.sphere_centre.x, tr->position.y + ((k & 2) ? 0.5f : -0.5f) * tr->scale.y - sv.sphere_centre.y,
                                       tr->position.z + ((k & 4) ? 0.5f : -0.5f) * tr->scale.z - sv.sphere_centre.z};
            const float px = c.x * right.x + c.y * right.y + c.z * right.z, py = c.x * up.x + c.y * up.y + c.z * up.z;
            x0 = std::min(x0, px); x1 = std::max(x1, px); y0 = std::min(y0, py); y1 = std::max(y1, py);
        }
        n += x0 - margin > a1 || x1 + margin < a0 || y0 - margin > b1 || y1 + margin < b0 ? 0u : 1u;
    }
    return n;
}
}  // namespace

// A camera walking by 1/16 of level 0's texel a frame: a level moves its kept depths in exactly the frames its place on the texel grid moves and draws only the
// strips that enter, so the texels drawn are the strips' area and the casters drawn those whose box meets a strip.
JAGE_TEST(shadows, a_walking_camera_scrolls_a_level_when_it_crosses_its_texel_grid_and_draws_only_the_entering_strips) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    Yard yard(renderer);
    std::string error;
    std::vector<std::uint8_t> img;
    // on the CPU cull stage, whose lists the casters of the strips are counted against
    rn::RenderSettings cpu = yard_settings();
    cpu.cull_stage = rn::CullStage::Cpu;
    cpu.shadow_straight_edges = false;  // casters_in_strip models the plain filter's reach across the light, not the straight edge's search
    JAGE_CHECK(renderer.render_to_image(yard.world, cpu, img, error));
    std::vector<std::pair<std::int64_t, std::int64_t>> before;
    float texel = 0;
    for (const rn::ShadowView& v : renderer.shadow_views()) if (v.kind == 0 && !v.strip) { before.emplace_back(v.grid_x, v.grid_y); if (texel == 0) texel = v.texel_world; }
    std::uint32_t moved = 0, scrolled = 0, whole = 0, wrong = 0, level0 = 0, texels_wrong = 0, casters_wrong = 0, cpu_frames = 0;
    std::uint64_t texels = 0, casters = 0;
    for (int f = 0; f < 96; ++f) {
        yard.world.get<jage::scene::Transform>(yard.camera)->position.x += texel / 16;
        yard.world.advance_tick();
        JAGE_CHECK(renderer.render_to_image(yard.world, cpu, img, error));
        std::size_t k = 0;
        std::uint64_t area = 0, strip_area = 0;
        std::uint32_t expected = 0;
        for (const rn::ShadowView& v : renderer.shadow_views()) {
            if (v.kind != 0) continue;
            if (v.strip) { strip_area += static_cast<std::uint64_t>(v.clip_w) * v.clip_h; expected += casters_in_strip(yard, v); continue; }
            if (k >= before.size()) continue;
            const bool step = v.grid_x != before[k].first || v.grid_y != before[k].second;
            moved += step ? 1u : 0u;
            scrolled += v.scroll ? 1u : 0u;
            whole += v.render ? 1u : 0u;
            wrong += step != (v.scroll || v.render) ? 1u : 0u;
            level0 += k == 0 && step ? 1u : 0u;
            // what entered: |x| columns over the tile, |y| rows over the rest
            const std::uint64_t sx = static_cast<std::uint64_t>(std::abs(v.scroll_x)), sy = static_cast<std::uint64_t>(std::abs(v.scroll_y));
            if (v.scroll) area += sx * v.size + sy * (v.size - sx);
            before[k++] = {v.grid_x, v.grid_y};
        }
        const rn::RenderStats& st = renderer.stats();
        texels += st.sun_shadow_texels_rendered;
        texels_wrong += st.sun_shadow_texels_rendered != area || strip_area != area ? 1u : 0u;
        if (!st.gpu_shadow_cull) { ++cpu_frames; casters += st.shadow_casters; casters_wrong += st.shadow_casters != expected ? 1u : 0u; }
    }
    std::printf("    96 steps of 1/16 texel: %u levels stepped on their grid (%u of them level 0), %u scrolled, %u drawn whole, %u apart; %llu texels drawn, %u frames whose texels were not the entering strips'; %llu casters, %u of %u frames apart from the casters meeting the strips\n",
                moved, level0, scrolled, whole, wrong, static_cast<unsigned long long>(texels), texels_wrong, static_cast<unsigned long long>(casters), casters_wrong, cpu_frames);
    JAGE_CHECK(wrong == 0 && level0 >= 3 && level0 <= 18 && scrolled == moved && whole == 0 && texels_wrong == 0 && cpu_frames == 96 && casters_wrong == 0);
    // after the walk's scrolls the frame is still the uncached one
    std::vector<std::uint8_t> walked_ref;
    rn::RenderSettings uncached = cpu;
    uncached.sun_shadow_cache = false;
    JAGE_CHECK(renderer.render_to_image(yard.world, uncached, walked_ref, error) && walked_ref == img);
    // the work of that walk against the same walk uncached: casters drawn into the sun's levels
    std::uint64_t walk[2] = {0, 0};
    for (int pass = 0; pass < 2; ++pass) {
        yard.world.get<jage::scene::Transform>(yard.camera)->position.x -= 96 * texel / 16;
        yard.world.advance_tick();
        JAGE_CHECK(renderer.render_to_image(yard.world, yard_settings(pass == 0), img, error));
        for (int f = 0; f < 96; ++f) {
            yard.world.get<jage::scene::Transform>(yard.camera)->position.x += texel / 16;
            yard.world.advance_tick();
            JAGE_CHECK(renderer.render_to_image(yard.world, yard_settings(pass == 0), img, error));
            walk[pass] += renderer.stats().shadow_casters;
        }
    }
    std::printf("    the same walk: %llu casters drawn into the levels cached, %llu uncached\n", static_cast<unsigned long long>(walk[0]), static_cast<unsigned long long>(walk[1]));
    JAGE_CHECK(walk[0] > 0 && walk[0] < walk[1]);
}

namespace {
// one frame into `target` through a graph the test keeps from frame to frame, as the player keeps its graph: its heap and frame data carry over
bool kept_graph_frame(rn::Renderer& renderer, jage::rhi::Device& dev, jage::ecs::World& world, const rn::RenderSettings& s, jage::rendergraph::Graph& graph, jage::rhi::TextureHandle target, jage::rhi::ResourceState& state) {
    dev.begin_frame();
    graph.begin();
    const jage::rendergraph::TextureId id = graph.import_texture(target, state, "render-target");
    renderer.render(world, graph, id, s);
    graph.export_resource(id, jage::rhi::ResourceState::CopySource);
    state = jage::rhi::ResourceState::CopySource;
    const bool ok = graph.compile();
    if (ok) graph.execute();
    dev.end_frame();
    dev.wait_idle();
    return ok;
}
}  // namespace

// A diagonal walk whose steps change from frame to frame scrolls every level through one scratch texture of the tile's size, which the
// graph's heap keeps as one physical texture, and both copies run on the graphics queue with a barrier before each (manual 15, "Scrolling").
JAGE_TEST(shadows, a_walk_of_changing_steps_scrolls_through_one_scratch_texture_on_the_graphics_queue_with_a_barrier_before_each_copy) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    Yard yard(renderer);
    const rn::RenderSettings s = yard_settings();
    std::string error;
    std::vector<std::uint8_t> img;
    JAGE_CHECK(renderer.render_to_image(yard.world, s, img, error));
    float texel = 0;
    for (const rn::ShadowView& v : renderer.shadow_views()) if (v.kind == 0 && !v.strip) { texel = v.texel_world; break; }
    jage::rhi::TextureDesc td;
    td.width = s.width; td.height = s.height;
    td.format = jage::rhi::Format::RGBA16Float;
    td.usage = jage::rhi::TextureUsage::CopyDest | jage::rhi::TextureUsage::CopySource;
    const jage::rhi::TextureHandle target = d.device->create_texture(td);
    jage::rhi::ResourceState state = jage::rhi::ResourceState::Common;
    jage::rendergraph::Graph graph(*d.device);
    std::set<std::pair<std::uint32_t, std::uint32_t>> shapes;
    std::set<std::uint32_t> physicals;
    std::uint32_t frames_scrolled = 0, scratches = 0, copies = 0, copies_wrong = 0, scrolled = 0, sizes = 0, draws = 0, resets = 0;
    for (int f = 0; f < 48; ++f) {
        // 1 to 3 texels of level 0 along x and 1 or 2 along z a frame, so both of a level's steps change from frame to frame
        jage::scene::Transform* eye = yard.world.get<jage::scene::Transform>(yard.camera);
        eye->position.x += texel * static_cast<float>(1 + f % 3);
        eye->position.z -= texel * static_cast<float>(1 + f % 2);
        yard.world.advance_tick();
        JAGE_CHECK(kept_graph_frame(renderer, *d.device, yard.world, s, graph, target, state));
        std::uint32_t frame_scrolls = 0, side = 0;
        for (const rn::ShadowView& v : renderer.shadow_views()) {
            if (v.kind == 0 && !v.strip) side = std::max(side, v.size);
            if (v.kind != 0 || v.strip || v.layer == 2 || !v.scroll) continue;
            ++frame_scrolls;
            shapes.emplace(static_cast<std::uint32_t>(std::abs(v.scroll_x)), static_cast<std::uint32_t>(std::abs(v.scroll_y)));
        }
        scrolled += frame_scrolls;
        frames_scrolled += frame_scrolls != 0 ? 1u : 0u;
        const jage::rendergraph::FrameData& fd = graph.frame_data();
        for (const jage::rendergraph::ResourceStats& rs : fd.resources) {
            if (rs.name != "shadow-scroll" || rs.culled) continue;
            ++scratches;
            physicals.insert(rs.physical);
            const jage::rhi::TextureDesc sd = graph.texture_desc(jage::rendergraph::TextureId{static_cast<std::uint32_t>(&rs - fd.resources.data())});
            sizes += sd.width != side || sd.height != side ? 1u : 0u;
        }
        for (const auto& ps : fd.passes) {
            if (ps.culled) continue;
            if (ps.name == "shadows" && ps.queue == jage::rhi::QueueType::Graphics) ++draws;
            if (ps.name == "shadow-reset" || ps.name == "local-shadow-far-fill") ++resets;
            if (ps.name != "shadow-scroll-out" && ps.name != "shadow-scroll-back") continue;
            ++copies;
            copies_wrong += ps.queue != jage::rhi::QueueType::Graphics || ps.barriers != 2u ? 1u : 0u;
        }
    }
    std::printf("    48 frames, %u levels scrolled in %u frames, %zu shapes, %u scratch textures over %zu physical textures, %u copies (%u wrong), %u shadows passes, %u reset passes\n",
                scrolled, frames_scrolled, shapes.size(), scratches, physicals.size(), copies, copies_wrong, draws, resets);
    JAGE_CHECK(frames_scrolled >= 24 && shapes.size() >= 4 && scratches == frames_scrolled && physicals.size() == 1 && sizes == 0 && copies == 2 * scrolled && copies_wrong == 0 && draws == frames_scrolled && resets == 0);
    d.device->wait_idle();
    graph.release();
    d.device->destroy(target);
}

// A realtime probe capturing every frame draws its own levels into the atlas's lower half: the frame camera's levels stay and draw no caster.
JAGE_TEST(shadows, an_every_frame_probe_leaves_the_frame_cameras_shadow_levels_cached) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    Yard yard(renderer);
    const jage::ecs::TypeId pt[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::ReflectionProbe>()};
    const jage::ecs::Entity probe = yard.world.create(pt);
    yard.world.get<jage::scene::Transform>(probe)->position = {0, 1, -6};
    rn::ReflectionProbe* rp = yard.world.get<rn::ReflectionProbe>(probe);
    rp->type = rn::ReflectionProbeType::Realtime; rp->refresh_mode = rn::ReflectionProbeRefreshMode::EveryFrame; rp->time_slicing = rn::ReflectionProbeTimeSlicing::NoTimeSlicing; rp->resolution = 16;
    yard.world.advance_tick();
    std::string error;
    std::vector<std::uint8_t> first, img;
    JAGE_CHECK(renderer.render_to_image(yard.world, yard_settings(), first, error));
    const std::uint64_t drawn = renderer.sun_shadow_views_drawn();
    bool same = true;
    for (int f = 0; f < 4; ++f) { JAGE_CHECK(renderer.render_to_image(yard.world, yard_settings(), img, error)); same = same && img == first; }
    std::printf("    first frame: %llu levels drawn; frames 2 to 5 with their captures: %llu more, image %s\n", static_cast<unsigned long long>(drawn),
                static_cast<unsigned long long>(renderer.sun_shadow_views_drawn() - drawn), same ? "the same" : "changed");
    JAGE_CHECK(drawn >= 2 && renderer.sun_shadow_views_drawn() == drawn && same);
}

// A new atlas texture is cleared to far depth by its first pass: in the suns' atlas and in the local atlas every texel no tile covers
// reads 1, whatever memory the texture was made in, so two renderers' atlases are equal texel for texel.
JAGE_TEST(shadows, a_new_atlas_reads_far_depth_where_no_tile_lies) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer renderer(*d.device);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    Yard yard(renderer);
    const jage::ecs::TypeId light_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
    const jage::ecs::Entity spot = yard.world.create(light_types);
    yard.world.get<jage::scene::Transform>(spot)->position = {0, 4, -4};
    yard.world.get<jage::scene::Transform>(spot)->rotation = rn::quat_from_euler_degrees(-80, 0, 0);
    rn::Light* l = yard.world.get<rn::Light>(spot);
    l->kind = rn::LightKind::Spot; l->range = 10; l->spot_angle = 90; l->shadows = true;
    rn::set_reference_intensity(*l, 1);
    // a shadowed point light's six faces beside the spot's: the local atlas holds room no face takes
    const jage::ecs::Entity point = yard.world.create(light_types);
    yard.world.get<jage::scene::Transform>(point)->position = {3, 2, -6};
    rn::Light* pl = yard.world.get<rn::Light>(point);
    pl->kind = rn::LightKind::Point; pl->range = 6; pl->shadows = true;
    rn::set_reference_intensity(*pl, 1);
    yard.world.advance_tick();
    std::vector<std::uint8_t> img;
    JAGE_CHECK(renderer.render_to_image(yard.world, yard_settings(), img, error));
    std::vector<float> sun, local;
    std::uint32_t side = 0, local_side = 0;
    JAGE_CHECK(renderer.read_shadow_atlas(sun, side) && renderer.read_local_shadow_atlas(local, local_side));
    // per atlas the texels outside every tile of its views, and how many of them read far depth
    const auto outside = [&](const std::vector<float>& atlas, std::uint32_t n, bool suns, std::size_t& count, std::size_t& far) {
        std::vector<std::uint8_t> covered(static_cast<std::size_t>(n) * n, 0);
        const auto cover = [&](std::uint32_t x0, std::uint32_t y0, std::uint32_t size) {
            for (std::uint32_t y = y0; y < y0 + size && y < n; ++y)
                for (std::uint32_t x = x0; x < x0 + size && x < n; ++x) covered[static_cast<std::size_t>(y) * n + x] = 1;
        };
        for (const rn::ShadowView& v : renderer.shadow_views()) {
            if ((v.kind == 0) != suns) continue;
            cover(v.x, v.y, v.size);
            if (v.layered) cover(v.moving_x, v.moving_y, v.size);
        }
        count = far = 0;
        for (std::size_t i = 0; i < covered.size() && i < atlas.size(); ++i) {
            if (covered[i] != 0) continue;
            ++count;
            if (atlas[i] == 1.0f) ++far;
        }
    };
    std::size_t sun_out = 0, sun_far = 0, local_out = 0, local_far = 0;
    outside(sun, side, true, sun_out, sun_far);
    outside(local, local_side, false, local_out, local_far);
    std::printf("    after the first frame: the suns' atlas (%u a side) %zu of %zu texels outside its tiles at far depth, the local atlas (%u a side) %zu of %zu\n", side, sun_far, sun_out, local_side,
                local_far, local_out);
    JAGE_CHECK(side != 0 && local_side != 0 && sun_out > 0 && local_out > 0);
    JAGE_CHECK(sun_far == sun_out && local_far == local_out);
}

// What identifies a level: its light, its index and its full record, rect and texture generation among it; each change draws it again.
JAGE_TEST(shadows, a_repack_a_new_atlas_and_another_tier_each_redraw_the_levels) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    Yard yard(renderer);
    std::string error;
    std::vector<std::uint8_t> img, ref;
    const auto settle = [&](const rn::RenderSettings& s) { return renderer.render_to_image(yard.world, s, img, error) && renderer.render_to_image(yard.world, s, img, error) && levels_drawn(renderer) == 0; };
    JAGE_CHECK(settle(yard_settings()));
    const std::uint32_t n = levels(renderer);
    // a second sun: the first sun's levels move in the atlas (a repack) and draw where their rect changed
    std::vector<std::pair<std::uint32_t, std::uint32_t>> rects;
    for (const rn::ShadowView& v : renderer.shadow_views()) if (v.kind == 0) rects.emplace_back(v.x, v.y);
    const jage::ecs::TypeId light_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
    const jage::ecs::Entity moon = yard.world.create(light_types);
    yard.world.get<jage::scene::Transform>(moon)->rotation = rn::quat_from_euler_degrees(-60, -50, 0);
    rn::Light* ml = yard.world.get<rn::Light>(moon);
    ml->kind = rn::LightKind::Directional; rn::set_reference_intensity(*ml, 0.5f); ml->shadows = true;
    yard.world.advance_tick();
    JAGE_CHECK(renderer.render_to_image(yard.world, yard_settings(), img, error));
    std::uint32_t moved = 0, moved_drawn = 0;
    for (std::size_t i = 0; i < renderer.shadow_views().size() && i < rects.size(); ++i) {
        const rn::ShadowView& v = renderer.shadow_views()[i];
        if (v.kind != 0 || (v.x == rects[i].first && v.y == rects[i].second)) continue;
        ++moved;
        moved_drawn += v.render ? 1u : 0u;
    }
    JAGE_CHECK(uncached_image(renderer, yard, ref));
    std::printf("    a second sun: %u of the first sun's %u levels moved in the atlas, %u of them drew; frame %s the uncached one\n", moved, n, moved_drawn, img == ref ? "equals" : "differs from");
    JAGE_CHECK(moved >= 1 && moved_drawn == moved && img == ref);
    yard.world.destroy(moon);
    yard.world.advance_tick();
    JAGE_CHECK(uncached_image(renderer, yard, ref));
    // a capture at a smaller atlas makes the texture anew: the frame camera's levels, whose records are otherwise the same, draw again
    JAGE_CHECK(settle(yard_settings()));
    JAGE_CHECK(uncached_image(renderer, yard, ref));
    JAGE_CHECK(settle(yard_settings()));
    const jage::ecs::TypeId pt[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::ReflectionProbe>()};
    const jage::ecs::Entity probe = yard.world.create(pt);
    yard.world.get<jage::scene::Transform>(probe)->position = {0, 1, -6};
    rn::ReflectionProbe* rp = yard.world.get<rn::ReflectionProbe>(probe);
    rp->type = rn::ReflectionProbeType::Realtime; rp->refresh_mode = rn::ReflectionProbeRefreshMode::ViaScripting; rp->resolution = 16;
    yard.world.advance_tick();
    rn::RenderSettings small = yard_settings();
    small.shadow_atlas = 1024;
    jage::assets::Image faces;
    JAGE_CHECK(renderer.capture_reflection_probe(yard.world, small, probe.id(), faces, error));
    const std::uint32_t capture_atlas = renderer.stats().shadow_atlas;
    JAGE_CHECK(renderer.render_to_image(yard.world, yard_settings(), img, error));
    const std::uint32_t anew = levels_drawn(renderer), frame_atlas = renderer.stats().shadow_atlas;
    const bool anew_same = img == ref;
    // another tier: the filter is part of the record
    JAGE_CHECK(settle(yard_settings()));
    rn::RenderSettings narrow = yard_settings();
    narrow.shadow_filter = 1;
    JAGE_CHECK(renderer.render_to_image(yard.world, narrow, img, error));
    const std::uint32_t tier = levels_drawn(renderer);
    std::printf("    after a capture made the atlas anew (%u, then %u texels): %u of %u (frame %s); another filter: %u\n", capture_atlas, frame_atlas, anew, n,
                anew_same ? "as before" : "changed", tier);
    JAGE_CHECK(capture_atlas < frame_atlas && anew == n && anew_same && tier == n);
}

// A caster drawn without an entity for one frame casts from the moving tiles of the levels it reaches, and the static tiles keep theirs;
// the frame after, no moving tile is drawn or read and the image is the first frame's.
JAGE_TEST(shadows, a_drawn_caster_casts_from_the_moving_tiles_and_leaves_no_sun_shadow_when_it_stops) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    Yard yard(renderer);
    std::string error;
    std::vector<std::uint8_t> first, with, gone, ref;
    renderer.bind_mesh(579901, yard.cube);
    renderer.bind_material(579902, yard.material);
    rn::DrawParams p;
    p.mesh = 579901; p.material = 579902;
    const rn::Mat4 at = rn::Mat4::trs({1.5f, 0.6f, -6}, {}, {0.6f, 1.2f, 0.6f});
    JAGE_CHECK(renderer.render_to_image(yard.world, yard_settings(), first, error) && renderer.render_to_image(yard.world, yard_settings(), first, error));
    renderer.draw_mesh(p, at);
    JAGE_CHECK(renderer.render_to_image(yard.world, yard_settings(), with, error));
    const std::uint32_t during = levels_drawn(renderer), during_moving = moving_drawn(renderer), drawn_instances = renderer.stats().drawn_instances;
    JAGE_CHECK(renderer.render_to_image(yard.world, yard_settings(), gone, error));
    const std::uint32_t after = levels_drawn(renderer), after_moving = moving_drawn(renderer);
    renderer.draw_mesh(p, at);
    JAGE_CHECK(fresh_image(renderer, yard, yard_settings(), ref));
    std::printf("    drawn caster (%u instance): %u static and %u moving tiles drew, image %s and %s the uncached one; the frame after: %u and %u, image %s the first\n", drawn_instances, during, during_moving,
                with == first ? "as the first" : "changed", with == ref ? "equal to" : "apart from", after, after_moving, gone == first ? "equals" : "differs from");
    JAGE_CHECK(drawn_instances == 1 && during == 0 && during_moving >= 1 && after == 0 && after_moving == 0 && with != first && with == ref && gone == first);
}

namespace {
rn::Light* add_moon(Yard& yard) {
    const jage::ecs::TypeId light_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
    const jage::ecs::Entity moon = yard.world.create(light_types);
    yard.world.get<jage::scene::Transform>(moon)->rotation = rn::quat_from_euler_degrees(-60, -50, 0);
    rn::Light* l = yard.world.get<rn::Light>(moon);
    l->kind = rn::LightKind::Directional; rn::set_reference_intensity(*l, 0.5f); l->shadows = true;
    yard.world.advance_tick();
    return l;
}
// the levels of light `light` and how many of them drew this frame
std::uint32_t light_levels_drawn(const rn::Renderer& r, std::uint32_t light) { std::uint32_t n = 0; for (const rn::ShadowView& v : r.shadow_views()) n += v.kind == 0 && v.layer != 2 && !v.strip && v.light == light && v.render ? 1u : 0u; return n; }
}  // namespace

// The sun unlisted for one frame while the moon stays: a crate destroyed in that frame is in the sun's tiles, which draw again when it returns.
JAGE_TEST(shadows, a_sun_unlisted_for_a_frame_beside_a_listed_moon_redraws_its_levels_when_it_returns) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    Yard yard(renderer);
    (void)add_moon(yard);
    std::string error;
    std::vector<std::uint8_t> img, ref;
    JAGE_CHECK(renderer.render_to_image(yard.world, yard_settings(), img, error) && renderer.render_to_image(yard.world, yard_settings(), img, error) && levels_drawn(renderer) == 0);
    yard.world.get<rn::Light>(yard.sun)->shadows = false;
    yard.world.destroy(yard.crates[12]);
    yard.world.advance_tick();
    JAGE_CHECK(renderer.render_to_image(yard.world, yard_settings(), img, error));
    const std::uint32_t while_away = levels(renderer);
    yard.world.get<rn::Light>(yard.sun)->shadows = true;
    yard.world.advance_tick();
    JAGE_CHECK(renderer.render_to_image(yard.world, yard_settings(), img, error));
    std::uint32_t sun_light = 0;
    for (const rn::ShadowView& v : renderer.shadow_views()) if (v.kind == 0) { sun_light = v.light; break; }
    std::uint32_t sun_levels = 0;
    for (const rn::ShadowView& v : renderer.shadow_views()) sun_levels += v.kind == 0 && v.light == sun_light ? 1u : 0u;
    const std::uint32_t back = light_levels_drawn(renderer, sun_light);
    JAGE_CHECK(uncached_image(renderer, yard, ref));
    std::printf("    the moon alone: %u levels; the sun back: %u of its %u levels drew, frame %s the uncached one\n", while_away, back, sun_levels, img == ref ? "equals" : "differs from");
    JAGE_CHECK(while_away >= 2 && sun_levels >= 2 && back == sun_levels && img == ref);
}

// Casters at rest: one destroyed, one added, one whose shadow casting is switched off and one given another material each redraw only their rects in the levels their box reaches, with the plain filter and with straight shadow edges.
JAGE_TEST(shadows, a_crate_at_rest_destroyed_added_switched_off_or_given_another_material_redraws_only_its_rects_and_matches_the_uncached_frame) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    rn::GpuMaterial dark;
    dark.sampler = renderer.textures().sampler();
    dark.base_color[0] = dark.base_color[1] = dark.base_color[2] = 0.2f;
    const std::uint32_t dark_material = renderer.materials().add("test/sun-cache-dark", dark, "Lit", false, false);
    for (const bool straight : {false, true}) {
        const auto settings = [&](bool cache) { rn::RenderSettings q = yard_settings(cache); q.shadow_straight_edges = straight; return q; };
        Yard yard(renderer);
        std::string error;
        std::vector<std::uint8_t> img, ref;
        const auto settle = [&]() { return renderer.render_to_image(yard.world, settings(true), img, error) && renderer.render_to_image(yard.world, settings(true), img, error) && levels_drawn(renderer) == 0; };
        const char* names[4] = {"destroyed", "added", "casting off", "another material"};
        std::uint32_t whole[4] = {}, rects[4] = {};
        std::uint64_t texels[4] = {}, rect_area[4] = {}, moving_area[4] = {}, tile_area = 0;
        bool equal[4] = {};
        // the far row: 20 m and more from the camera, outside level 0
        JAGE_CHECK(settle());
        const std::uint32_t n = levels(renderer);
        for (const rn::ShadowView& v : renderer.shadow_views()) if (v.kind == 0 && v.layer != 2 && !v.strip) tile_area = std::max<std::uint64_t>(tile_area, static_cast<std::uint64_t>(v.size) * v.size);
        for (int k = 0; k < 4; ++k) {
            JAGE_CHECK(settle());
            if (k == 0) yard.world.destroy(yard.crates[22]);
            if (k == 1) (void)yard.box(renderer, {2, 0.5f, -21}, {1, 1.5f, 1});
            if (k == 2) yard.world.get<rn::MeshRenderer>(yard.crates[23])->shadow_casting_mode = rn::ShadowCastingMode::Off;
            if (k == 3) {
                rn::MeshRenderer* mr = yard.world.get<rn::MeshRenderer>(yard.crates[21]);
                mr->material.id = yard.next_id++;
                renderer.bind_material(mr->material.id, dark_material);
            }
            yard.world.advance_tick();
            JAGE_CHECK(renderer.render_to_image(yard.world, settings(true), img, error));
            whole[k] = levels_drawn(renderer);
            rects[k] = rect_levels(renderer);
            texels[k] = renderer.stats().sun_shadow_texels_rendered;
            rect_area[k] = rect_texels(renderer);
            moving_area[k] = moving_texels(renderer);
            JAGE_CHECK(fresh_image(renderer, yard, settings(true), ref));
            equal[k] = img == ref;
            std::printf("    %s%s: %u of %u levels drawn whole, %u by rects of %llu texels (%llu drawn, %llu of them moving tiles), %s the uncached frame\n", names[k], straight ? ", straight edges" : "", whole[k], n, rects[k],
                        static_cast<unsigned long long>(rect_area[k]), static_cast<unsigned long long>(texels[k]), static_cast<unsigned long long>(moving_area[k]), equal[k] ? "equal to" : "apart from");
        }
        // two levels; with straight edges the added crate's box also reaches a third, within their search past its shadow
        for (int k = 0; k < 4; ++k) JAGE_CHECK(n == 4 && whole[k] == 0 && rects[k] == (straight && k == 1 ? 3u : 2u) && texels[k] == rect_area[k] + moving_area[k] && 4 * rect_area[k] < tile_area && equal[k]);
    }
}

// A probe with a short far clip has two levels where the frame camera has four filling the atlas: it draws over them and the cache empties.
JAGE_TEST(shadows, a_two_level_probe_over_a_full_atlas_leaves_no_probe_depths_in_the_frame_cameras_levels) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    Yard yard(renderer);
    const jage::ecs::TypeId pt[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::ReflectionProbe>()};
    const jage::ecs::Entity probe = yard.world.create(pt);
    yard.world.get<jage::scene::Transform>(probe)->position = {0, 1, -6};
    rn::ReflectionProbe* rp = yard.world.get<rn::ReflectionProbe>(probe);
    rp->type = rn::ReflectionProbeType::Realtime; rp->refresh_mode = rn::ReflectionProbeRefreshMode::ViaScripting; rp->resolution = 16; rp->far_clip = 9;
    yard.world.advance_tick();
    // Three suns at the level floor leave less than half the atlas free.
    (void)add_moon(yard);
    (void)add_moon(yard);
    rn::RenderSettings s = yard_settings();
    s.shadow_atlas = 512;
    s.shadow_level_resolution = 128;
    std::string error;
    std::vector<std::uint8_t> img, ref;
    JAGE_CHECK(renderer.render_to_image(yard.world, s, img, error) && renderer.render_to_image(yard.world, s, img, error) && levels_drawn(renderer) == 0);
    const std::uint32_t n = levels(renderer), side = renderer.stats().shadow_atlas;
    jage::assets::Image faces;
    JAGE_CHECK(renderer.capture_reflection_probe(yard.world, s, probe.id(), faces, error));
    const std::uint32_t probe_levels = levels(renderer), probe_atlas = renderer.stats().shadow_atlas;
    JAGE_CHECK(renderer.render_to_image(yard.world, s, img, error));
    const std::uint32_t redrawn = levels_drawn(renderer);
    rn::RenderSettings u = s;
    u.sun_shadow_cache = false;
    JAGE_CHECK(renderer.render_to_image(yard.world, u, ref, error));
    std::printf("    frame camera %u levels in %u; the probe %u levels in %u; the frame after: %u levels drew, %s the uncached one\n", n, side, probe_levels, probe_atlas, redrawn, img == ref ? "equal to" : "apart from");
    JAGE_CHECK(n == 12 && side == 512 && probe_levels == 6 && probe_atlas == side && redrawn == n && img == ref);
}

// Both cull stages: a still yard draws no level after the first frame and a moving crate draws its levels, each frame equal to the uncached one.
JAGE_TEST(shadows, the_sun_cache_holds_on_the_cpu_and_the_gpu_cull_stage) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    for (const rn::CullStage stage : {rn::CullStage::Cpu, rn::CullStage::Gpu}) {
        if (stage == rn::CullStage::Gpu && !rn::gpu_cull_capable(d.device->capabilities())) { std::printf("    the device has no GPU cull stage: its half skipped\n"); continue; }
        Yard yard(renderer);
        rn::RenderSettings s = yard_settings();
        s.cull_stage = stage;
        rn::RenderSettings u = s;
        u.sun_shadow_cache = false;
        std::string error;
        std::vector<std::uint8_t> img, ref;
        JAGE_CHECK(renderer.render_to_image(yard.world, s, img, error) && renderer.render_to_image(yard.world, s, img, error));
        const std::uint32_t still = levels_drawn(renderer);
        const bool gpu = renderer.stats().gpu_shadow_cull;
        JAGE_CHECK(renderer.render_to_image(yard.world, u, ref, error));
        const bool still_equal = img == ref;
        JAGE_CHECK(renderer.render_to_image(yard.world, s, img, error) && renderer.render_to_image(yard.world, s, img, error));
        yard.world.get<jage::scene::Transform>(yard.crates[12])->position.x += 0.05f;
        yard.world.advance_tick();
        JAGE_CHECK(renderer.render_to_image(yard.world, s, img, error));
        const std::uint32_t moving = levels_drawn(renderer) + rect_levels(renderer);
        JAGE_CHECK(fresh_image(renderer, yard, s, ref));
        std::printf("    %s stage (shadow cull on the GPU: %s): still %u levels drew (%s), a crate moved: %u (%s)\n", stage == rn::CullStage::Cpu ? "CPU" : "GPU", gpu ? "yes" : "no", still,
                    still_equal ? "equal" : "apart", moving, img == ref ? "equal" : "apart");
        JAGE_CHECK(gpu == (stage == rn::CullStage::Gpu) && still == 0 && still_equal && moving >= 1 && img == ref);
    }
}

// A LOD group at rest switches from a box to a slab and back under a camera step: no caster record changes, so only its pick sees it, which redraws its rects, on both cull stages.
JAGE_TEST(shadows, a_lod_switch_at_rest_redraws_only_its_rects_in_the_levels_it_reaches_on_both_cull_stages) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    for (const rn::CullStage stage : {rn::CullStage::Cpu, rn::CullStage::Gpu}) {
        if (stage == rn::CullStage::Gpu && !rn::gpu_cull_capable(d.device->capabilities())) { std::printf("    the device has no GPU cull stage: its half skipped\n"); continue; }
        Yard yard(renderer);
        const std::uint32_t slab = renderer.meshes().add_primitive("test/sun-cache-slab", rn::make_plane(1, 1));
        const jage::ecs::TypeId group_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::LodGroup>()};
        const jage::ecs::Entity group = yard.world.create(group_types);
        const jage::schema::Vec3 at{2, 0.6f, -4};
        yard.world.get<jage::scene::Transform>(group)->position = at;
        rn::LodGroup* g = yard.world.get<rn::LodGroup>(group);
        g->size = 1;
        g->levels.push_back({0.001f, 0});
        g->levels.push_back({0.0001f, 0});
        for (std::uint32_t l = 0; l < 2; ++l) {
            const jage::ecs::Entity m = yard.box(renderer, at, {0.8f, 1.2f, 0.8f});
            if (l == 1) renderer.bind_mesh(yard.world.get<rn::MeshRenderer>(m)->mesh.id, slab);
            JAGE_CHECK(yard.world.add(m, jage::ecs::type_id<rn::LodMember>()));
            *yard.world.get<rn::LodMember>(m) = rn::LodMember{jage::schema::EntityRef{group.id()}, l};
        }
        // a slab at rest beside it keeps both levels' keys in the views, so the GPU stage's key regions do not change with the switch
        renderer.bind_mesh(yard.world.get<rn::MeshRenderer>(yard.box(renderer, {-2, 0.3f, -4}, {0.8f, 0.8f, 0.8f}))->mesh.id, slab);
        yard.world.advance_tick();
        rn::RenderSettings s = yard_settings();
        s.cull_stage = stage;
        rn::RenderSettings u = s;
        u.sun_shadow_cache = false;
        std::string error;
        std::vector<std::uint8_t> before, img, ref;
        JAGE_CHECK(renderer.render_to_image(yard.world, s, before, error) && renderer.render_to_image(yard.world, s, before, error));
        const std::uint32_t standing = levels_drawn(renderer);
        const bool gpu = renderer.stats().gpu_shadow_cull;
        yard.world.get<rn::LodGroup>(group)->levels[0].screen_height = 0.99f;
        yard.world.advance_tick();
        JAGE_CHECK(renderer.render_to_image(yard.world, s, img, error));
        const std::uint32_t switched = levels_drawn(renderer), switched_rects = rect_levels(renderer);
        const std::uint64_t texels = renderer.stats().sun_shadow_texels_rendered, area = rect_texels(renderer);
        const std::vector<std::uint8_t> at_switch = img;
        JAGE_CHECK(renderer.render_to_image(yard.world, s, img, error));
        const std::uint32_t next = levels_drawn(renderer) + rect_levels(renderer);
        JAGE_CHECK(renderer.render_to_image(yard.world, u, ref, error));
        std::printf("    %s stage (shadow cull on the GPU: %s): %u levels standing; in the frame the level switched %u drawn whole and %u by rects, %llu of %llu texels in rects; %u after; frame %s, %s the uncached one\n",
                    stage == rn::CullStage::Gpu ? "GPU" : "CPU", gpu ? "yes" : "no", standing, switched, switched_rects, static_cast<unsigned long long>(area), static_cast<unsigned long long>(texels), next,
                    at_switch == before ? "unchanged" : "changed", at_switch == ref ? "equal to" : "apart from");
        JAGE_CHECK(gpu == (stage == rn::CullStage::Gpu) && standing == 0 && switched == 0 && switched_rects == 4 && texels == area && area > 0 && next == 0 && at_switch != before && at_switch == ref && img == ref);
        // the switch back under a step of two level 1 texels: the levels scroll, the rects lie in their new place, kept depths round within 3 of 255 (manual 15)
        // a cached frame first: the uncached render between leaves every level to draw again
        JAGE_CHECK(renderer.render_to_image(yard.world, s, img, error) && levels_drawn(renderer) == 4 && renderer.render_to_image(yard.world, s, img, error) && levels_drawn(renderer) == 0);
        std::vector<std::pair<std::int64_t, std::int64_t>> grid;
        float texel = 0;
        for (const rn::ShadowView& v : renderer.shadow_views()) if (v.kind == 0 && v.layer != 2 && !v.strip) { if (grid.size() == 1) texel = v.texel_world; grid.emplace_back(v.grid_x, v.grid_y); }
        yard.world.get<rn::LodGroup>(group)->levels[0].screen_height = 0.001f;
        yard.world.get<jage::scene::Transform>(yard.camera)->position.x += 2 * texel;
        yard.world.advance_tick();
        JAGE_CHECK(renderer.render_to_image(yard.world, s, img, error));
        std::uint32_t stepped = 0, stepped_scrolled = 0;
        std::size_t k = 0;
        for (const rn::ShadowView& v : renderer.shadow_views()) {
            if (v.kind != 0 || v.layer == 2 || v.strip || k >= grid.size()) continue;
            const bool step = v.grid_x != grid[k].first || v.grid_y != grid[k].second;
            stepped += step ? 1u : 0u;
            stepped_scrolled += step && v.scroll ? 1u : 0u;
            ++k;
        }
        const std::uint32_t back = levels_drawn(renderer), back_rects = rect_levels(renderer);
        JAGE_CHECK(renderer.render_to_image(yard.world, u, ref, error));
        const int apart = largest_apart(img, ref);
        std::printf("    switched back with a step: %u levels stepped across the light, %u of them scrolled, %u drawn whole, %u by rects; frame at most %d of 255 apart from the uncached one\n", stepped, stepped_scrolled, back,
                    back_rects, apart);
        JAGE_CHECK(stepped >= 2 && stepped_scrolled == stepped && back == 0 && back_rects == 4 && apart <= 3);
    }
}

// The test scene at the high tier, the camera walking 1.4 m/s as `jage shadow cache still --walk` walks it: casters at rest that switch their LOD with the camera redraw
// their rects, never every level whole; each frame against a second renderer drawing every level every frame, a frame with rects no farther from it than the scrolled ones.
JAGE_TEST(shadows, test_scene_walking_redraws_no_level_whole_where_a_caster_at_rest_switches_its_lod) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer cached(*d.device), uncached(*d.device);
    std::string error;
    JAGE_CHECK(cached.init(error) && uncached.init(error));
    jage::ecs::World wa, wb;
    rn::TestScene ta, tb;
    JAGE_CHECK(rn::build_test_scene(cached, wa, ta, error) && rn::build_test_scene(uncached, wb, tb, error));
    const rn::QualityScene qs{"test-scene", "renderer", "", nullptr};
    rn::RenderSettings sa, sb;
    JAGE_CHECK(rn::sun_cache_settings(cached, qs, "high", rn::test_scene_settings(), sa, error) && rn::sun_cache_settings(uncached, qs, "high", rn::test_scene_settings(), sb, error));
    sa.width = sb.width = 960; sa.height = sb.height = 540;
    sa.mesh_lod_threshold = sb.mesh_lod_threshold = 540.0f / 1080.0f;  // the levels of a 1080-line view, as test_scene_settings has them at 180
    sa.shadow_lod_threshold = sb.shadow_lod_threshold = 0;  // every level draws the camera's mesh level, so the walk switches casters in them
    sa.environment_amortised = sb.environment_amortised = true;
    sb.sun_shadow_cache = false;
    rn::SunCacheMover ma, mb;
    JAGE_CHECK(rn::sun_cache_mover(wa, ma) && rn::sun_cache_mover(wb, mb));
    constexpr std::uint32_t kFrames = 24;
    std::uint32_t whole_after = 0, most_whole = 0, rect_frames = 0, picked = 0;
    int apart_rects = 0, apart_others = 0;
    std::vector<std::uint8_t> a, b;
    for (std::uint32_t k = 0; k < kFrames; ++k) {
        rn::sun_cache_move(wa, ma, rn::SunCacheMotion::Walk, k);
        rn::sun_cache_move(wb, mb, rn::SunCacheMotion::Walk, k);
        JAGE_CHECK(cached.render_to_image(wa, sa, a, error) && uncached.render_to_image(wb, sb, b, error));
        const std::uint32_t whole = levels_drawn(cached), rects = rect_levels(cached);
        if (k > 0) { whole_after += whole; most_whole = std::max(most_whole, whole); }
        rect_frames += rects > 0 ? 1u : 0u;
        picked += rects == levels(cached) ? 1u : 0u;
        const int apart = largest_apart(a, b);
        (rects > 0 ? apart_rects : apart_others) = std::max(rects > 0 ? apart_rects : apart_others, apart);
        if (whole > 0 || rects > 0)
            std::printf("    frame %u: %u levels drawn whole, %u by rects (%llu of %llu texels drawn), %u scrolled; at most %d of 255 apart from the uncached frame\n", k + 1, whole, rects, static_cast<unsigned long long>(rect_texels(cached)),
                        static_cast<unsigned long long>(cached.stats().sun_shadow_texels_rendered), cached.stats().sun_shadow_views_scrolled, apart);
    }
    std::printf("    %u frames: %u levels drawn whole after the first (at most %u in a frame), %u frames with rects (%u in every level); at most %d of 255 apart from the uncached frame with rects, %d without\n", kFrames, whole_after,
                most_whole, rect_frames, picked, apart_rects, apart_others);
    JAGE_CHECK(most_whole <= 1 && rect_frames >= 2 && picked >= 2 && apart_rects <= std::max(3, apart_others));
}

namespace {
constexpr std::uint64_t kMesh = 0x579E1, kMaterial = 0x579E2;
// Another renderer of the pair below at `at` with a LOD bias (-6: its impostor)
jage::ecs::Entity spawn_pair(jage::ecs::World& world, const jage::schema::Vec3& at, float bias) {
    const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>(), jage::ecs::type_id<rn::Impostor>()};
    const jage::ecs::Entity e = world.create(types);
    world.get<jage::scene::Transform>(e)->position = at;
    rn::MeshRenderer* mr = world.get<rn::MeshRenderer>(e);
    mr->mesh.id = kMesh; mr->material.id = kMaterial; mr->lod_bias = bias;
    *world.get<rn::Impostor>(e) = rn::Impostor{};
    return e;
}
// Two 1 m cubes 6 m apart one above the other with an impostor baked from them, standing at `at`: frames far apart put its shadow outside its mesh's.
jage::ecs::Entity add_impostor_pair(rn::Renderer& renderer, jage::ecs::World& world, const rn::RenderSettings& s, const jage::schema::Vec3& at, std::string& error) {
    jage::assets::ImpostorPart part;
    const jage::assets::MeshPrimitive cube = rn::make_cube(1);
    for (const float y : {0.5f, 6.5f}) {
        const std::uint32_t base = static_cast<std::uint32_t>(part.mesh.positions.size());
        for (const auto& v : cube.positions) part.mesh.positions.push_back({v.x, v.y + y, v.z});
        part.mesh.normals.insert(part.mesh.normals.end(), cube.normals.begin(), cube.normals.end());
        part.mesh.uv0.insert(part.mesh.uv0.end(), cube.uv0.begin(), cube.uv0.end());
        part.mesh.tangents.insert(part.mesh.tangents.end(), cube.tangents.begin(), cube.tangents.end());
        for (const std::uint32_t k : cube.indices) part.mesh.indices.push_back(base + k);
    }
    part.mesh.name = "sun-cache-pair";
    part.surface.base_color[0] = part.surface.base_color[1] = part.surface.base_color[2] = 0.5f;
    const std::uint32_t mesh = renderer.meshes().add_primitive("test/sun-cache-pair", part.mesh);
    rn::GpuMaterial m;
    m.sampler = renderer.textures().sampler();
    m.base_color[0] = m.base_color[1] = m.base_color[2] = 0.5f;
    const std::uint32_t material = renderer.materials().add("test/sun-cache-pair", m, "Lit", false, false);
    rn::Impostor component;
    jage::assets::ImpostorBlob blob;
    jage::assets::ImpostorTextures textures;
    if (mesh == 0 || !jage::assets::bake_impostor(std::span<const jage::assets::ImpostorPart>(&part, 1), rn::impostor_settings(component, s), blob, error) ||
        !jage::assets::encode_impostor_textures(blob, jage::shaders::default_profile(), textures, error))
        return {};
    const std::uint32_t impostor = renderer.add_impostor("test/sun-cache-pair-impostor", blob, textures, renderer.materials().record(material));
    if (impostor == 0xFFFFFFFFu) { error = "the pair's impostor did not upload"; return {}; }
    renderer.bind_mesh(kMesh, mesh);
    renderer.bind_material(kMaterial, material);
    renderer.bind_impostor(rn::impostor_key(kMesh, kMaterial, component), impostor);
    const jage::ecs::Entity e = spawn_pair(world, at, 0);
    world.advance_tick();
    return e;
}
}  // namespace

namespace {
void shadow_lamp(jage::ecs::World& world) {
    const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
    const auto lamp = world.create(types);
    world.get<jage::scene::Transform>(lamp)->position = {0, 5, -4};
    rn::Light& light = *world.get<rn::Light>(lamp);
    light.kind = rn::LightKind::Point;
    light.range = 32;
    light.shadows = true;
    rn::set_reference_intensity(light, 5);
    world.advance_tick();
}

std::uint32_t shadow_graph(rn::Renderer& renderer, std::string_view name, bool animated_alpha, bool clip) {
    namespace sg = jage::shadergraph;
    namespace json = jage::core::json;
    sg::Graph g = sg::new_graph(name, sg::TargetMaterial::Lit);
    g.target.alpha_clip = clip;
    std::string time, uv, alpha, threshold, cutoff, property, error;
    JAGE_CHECK(sg::add_property(g, "float", "Cutoff", "_Cutoff", cutoff, error));
    g.find_property(cutoff)->value[0] = 0.5f;
    JAGE_CHECK(sg::add_node(g, "Property", 0, 0, json::Value(json::Object{{"property", json::Value(cutoff)}}), property, error));
    JAGE_CHECK(sg::add_node(g, "Time", 0, 0, json::Value(json::Object{}), time, error));
    JAGE_CHECK(sg::add_node(g, "UV", 0, 0, json::Value(json::Object{}), uv, error));
    JAGE_CHECK(sg::add_block(g, "SurfaceDescription.Alpha", alpha, error));
    JAGE_CHECK(sg::add_block(g, "SurfaceDescription.AlphaClipThreshold", threshold, error));
    JAGE_CHECK(sg::connect(g, property, 0, threshold, 0, error));
    JAGE_CHECK(sg::connect(g, time, 0, g.fragment_blocks.front(), 0, error));
    JAGE_CHECK(sg::connect(g, animated_alpha ? time : uv, 0, alpha, 0, error));
    json::Value material = sg::default_material(g, name, name);
    material.set("textures", json::Value(json::Object{}));
    std::vector<std::string> issues;
    const auto index = rn::add_graph_material(renderer.materials(), renderer.textures(), name, g, name, material, {}, {}, issues);
    JAGE_CHECK(issues.empty() && index != 0xFFFFFFFFu);
    return index;
}
}  // namespace

JAGE_TEST(shadows, graph_casters_redraw_only_when_the_clock_changes_coverage) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    struct Case { const char* name; bool animated_alpha, clip; };
    for (const auto& [name, animated_alpha, clip] : {Case{"jage/colour", false, true}, Case{"jage/opaque", true, false}, Case{"jage/cutout", true, true}}) {
        const bool moving = animated_alpha && clip;
        const auto material = shadow_graph(renderer, name, animated_alpha, clip);
        Yard yard(renderer);
        shadow_lamp(yard.world);
        for (const auto crate : yard.crates) renderer.bind_material(yard.world.get_read<rn::MeshRenderer>(crate)->material.id, material);
        auto s = yard_settings();
        std::string error;
        std::vector<std::uint8_t> first, cached, reference;
        s.time_seconds = 0.25;
        JAGE_CHECK(renderer.render_to_image(yard.world, s, first, error));
        JAGE_CHECK(renderer.stats().sun_shadow_draws > 0 && renderer.stats().shadow_draws > renderer.stats().sun_shadow_draws);
        s.time_seconds = 0.75;
        JAGE_CHECK(renderer.render_to_image(yard.world, s, cached, error));
        const auto& st = renderer.stats();
        std::printf("    %s: %u sun and %u local moving views, %u shadow draws\n", name, st.sun_shadow_views_moving, st.local_shadow_views_moving, st.shadow_draws);
        JAGE_CHECK(moving ? st.sun_shadow_views_moving > 0 && st.local_shadow_views_moving > 0 : st.shadow_draws == 0 && st.sun_shadow_views_cached > 0 && st.local_shadow_views_cached == 6);
        s.sun_shadow_cache = moving;  // a caster whose clip moves has the sun's moving tiles: drawn afresh
        s.local_shadow_cache = false;
        renderer.empty_sun_shadow_cache();
        JAGE_CHECK(renderer.render_to_image(yard.world, s, reference, error));
        JAGE_CHECK(first != cached && cached == reference);
    }
}

namespace {
// Crates cut out by a mask that is whole while the camera stands left of x = 0.001 and gone when it stands right of it: at Alpha itself, in the
// picture alone through a ShadowPassSwitch, or nowhere.
enum class Fade { Everywhere, PictureAlone, Nowhere };
std::uint32_t fading_graph(rn::Renderer& renderer, std::string_view name, Fade fade) {
    namespace sg = jage::shadergraph;
    namespace json = jage::core::json;
    const auto port = [](int id, const char* n, const char* type) { return json::Value(json::Object{{"id", json::Value(id)}, {"name", json::Value(n)}, {"type", json::Value(type)}}); };
    sg::Graph g = sg::new_graph(name, sg::TargetMaterial::Lit);
    g.target.alpha_clip = true;
    const json::Value none(json::Object{});
    std::string uv, whole, fading, pass, alpha, error;
    JAGE_CHECK(sg::add_node(g, "UV", 0, 0, none, uv, error) && sg::add_block(g, "SurfaceDescription.Alpha", alpha, error));
    const auto code = [&](const char* function, const char* body, std::string& id) {
        const json::Value data(json::Object{{"function", json::Value(function)}, {"source_type", json::Value("string")}, {"body", json::Value(body)}, {"inputs", json::Value(json::Array{port(0, "In", "vector2")})},
                                            {"outputs", json::Value(json::Array{port(1, "Out", "float")})}});
        return sg::add_node(g, "CustomFunction", 0, 0, data, id, error) && sg::connect(g, uv, 0, id, 0, error);
    };
    JAGE_CHECK(code("Whole", "Out = In.x * 0.0 + 1.0;", whole) && code("Fading", "Out = sg_camera_position.x > 0.001 ? 0.0 : In.x * 0.0 + 1.0;", fading));
    if (fade == Fade::PictureAlone) {
        JAGE_CHECK(sg::add_node(g, "ShadowPassSwitch", 0, 0, none, pass, error));
        JAGE_CHECK(sg::connect(g, fading, 1, pass, 0, error) && sg::connect(g, whole, 1, pass, 1, error) && sg::connect(g, pass, 2, alpha, 0, error));
    } else {
        JAGE_CHECK(sg::connect(g, fade == Fade::Everywhere ? fading : whole, 1, alpha, 0, error));
    }
    json::Value material = sg::default_material(g, name, name);
    material.set("textures", json::Value(json::Object{}));
    std::vector<std::string> issues;
    const auto index = rn::add_graph_material(renderer.materials(), renderer.textures(), name, g, name, material, {}, {}, issues);
    JAGE_CHECK(issues.empty() && index != 0xFFFFFFFFu);
    return index;
}
}  // namespace

// The camera steps 2 mm to the side in every frame: crates that fade by it in the picture alone keep the sun's and the lamp's shadow maps.
JAGE_TEST(shadows, casters_that_fade_in_the_picture_alone_keep_their_shadow_maps_while_the_camera_moves) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    std::vector<std::uint8_t> last[3];
    for (const auto& [name, fade] : {std::pair{"jage/fades-everywhere", Fade::Everywhere}, std::pair{"jage/fades-in-the-picture", Fade::PictureAlone}, std::pair{"jage/fades-nowhere", Fade::Nowhere}}) {
        const auto material = fading_graph(renderer, name, fade);
        Yard yard(renderer);
        shadow_lamp(yard.world);
        for (const auto crate : yard.crates) renderer.bind_material(yard.world.get_read<rn::MeshRenderer>(crate)->material.id, material);
        std::vector<std::uint8_t> image, reference;
        std::string error;
        std::uint32_t draws = 0, moving = 0, kept = 0;
        for (int f = 0; f < 4; ++f) {
            yard.world.get<jage::scene::Transform>(yard.camera)->position.x = static_cast<float>(f - 2) * 0.002f;
            yard.world.advance_tick();
            JAGE_CHECK(renderer.render_to_image(yard.world, yard_settings(), image, error));
            const auto& st = renderer.stats();
            if (f == 0) { JAGE_CHECK(st.sun_shadow_draws > 0 && st.shadow_draws > st.sun_shadow_draws); continue; }
            draws += st.shadow_draws;
            moving += st.sun_shadow_views_moving + st.local_shadow_views_moving;
            kept += st.sun_shadow_views_cached + st.local_shadow_views_cached;
        }
        auto s = yard_settings(false);
        s.local_shadow_cache = false;
        JAGE_CHECK(renderer.render_to_image(yard.world, s, reference, error));
        std::printf("    %s: frames 2 to 4 with %u shadow draws, %u moving views and %u kept, %d apart from the uncached frame\n", name, draws, moving, kept, largest_apart(image, reference));
        JAGE_CHECK(image == reference && (fade == Fade::Everywhere ? draws > 0 && moving > 0 : draws == 0 && moving == 0 && kept > 0));
        last[static_cast<int>(fade)] = image;
    }
    const auto apart = [&](Fade a, Fade b) { return largest_apart(last[static_cast<int>(a)], last[static_cast<int>(b)]); };
    std::printf("    the last frame of the picture's fade: %d apart from no fade, %d apart from one everywhere\n", apart(Fade::PictureAlone, Fade::Nowhere), apart(Fade::PictureAlone, Fade::Everywhere));
    JAGE_CHECK(apart(Fade::PictureAlone, Fade::Nowhere) > 20 && apart(Fade::PictureAlone, Fade::Everywhere) > 20);
}

namespace {
std::uint32_t mask_clipped_graph(rn::Renderer& renderer, std::string_view name, const std::string& mask_texture) {
    namespace sg = jage::shadergraph;
    namespace json = jage::core::json;
    sg::Graph g = sg::new_graph(name, sg::TargetMaterial::Lit);
    g.target.alpha_clip = true;
    std::string mask, cutoff, mask_node, cutoff_node, sample, alpha, threshold, error;
    JAGE_CHECK(sg::add_property(g, "texture2d", "Mask", "_Mask", mask, error));
    JAGE_CHECK(sg::add_property(g, "float", "Cutoff", "_Cutoff", cutoff, error));
    g.find_property(cutoff)->value[0] = 0.5f;
    JAGE_CHECK(sg::add_node(g, "Property", 0, 0, json::Value(json::Object{{"property", json::Value(mask)}}), mask_node, error));
    JAGE_CHECK(sg::add_node(g, "Property", 0, 0, json::Value(json::Object{{"property", json::Value(cutoff)}}), cutoff_node, error));
    JAGE_CHECK(sg::add_node(g, "SampleTexture2D", 0, 0, json::Value(json::Object{}), sample, error));
    JAGE_CHECK(sg::add_block(g, "SurfaceDescription.Alpha", alpha, error));
    JAGE_CHECK(sg::add_block(g, "SurfaceDescription.AlphaClipThreshold", threshold, error));
    JAGE_CHECK(sg::connect(g, mask_node, 0, sample, 1, error) && sg::connect(g, sample, 7, alpha, 0, error));
    JAGE_CHECK(sg::connect(g, cutoff_node, 0, threshold, 0, error));
    json::Value material = sg::default_material(g, name, name);
    material.set("textures", json::Value(json::Object{{"_Mask", json::Value(mask_texture)}}));
    std::vector<std::string> issues;
    const auto index = rn::add_graph_material(renderer.materials(), renderer.textures(), name, g, name, material, {}, {}, issues);
    JAGE_CHECK(issues.empty() && index != 0xFFFFFFFFu);
    return index;
}
}  // namespace

JAGE_TEST(shadows, casters_clipped_by_a_runtime_texture_redraw_while_an_asset_mask_stays_cached) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    const std::vector<jage::schema::Color> solid(16, jage::schema::Color{1, 1, 1, 1}), clear(16, jage::schema::Color{1, 1, 1, 0});
    const std::vector<std::uint8_t> asset_texels(64, 255);
    JAGE_CHECK(renderer.textures().add_rgba8("jage/shadow-mask-asset", 4, 4, asset_texels, false) != 0);
    enum class Kind { Graph, Lit, Asset };
    for (const Kind kind : {Kind::Graph, Kind::Lit, Kind::Asset}) {
        const char* name = kind == Kind::Graph ? "jage/mask-graph" : kind == Kind::Lit ? "jage/mask-lit" : "jage/mask-asset";
        const std::uint64_t mask = kind == Kind::Asset ? 0 : renderer.create_texture(name, 4, 4, rn::TextureFormat::RGBA8, false, false);
        JAGE_CHECK(kind == Kind::Asset || (mask != 0 && renderer.runtime_texture(mask)->set_pixels(solid) && renderer.apply_texture(mask)));
        const std::string written = kind == Kind::Asset ? std::string("jage/shadow-mask-asset") : rn::Renderer::texture_reference(mask);
        std::uint32_t material = 0;
        if (kind == Kind::Lit) {
            rn::GpuMaterial m;
            m.sampler = renderer.textures().sampler();
            m.flags = rn::kAlphaClip;
            m.base_map = renderer.textures().find(written);
            material = renderer.materials().add(name, m, "Lit", false, false);
        } else {
            material = mask_clipped_graph(renderer, name, written);
        }
        Yard yard(renderer);
        shadow_lamp(yard.world);
        for (const auto crate : yard.crates) renderer.bind_material(yard.world.get_read<rn::MeshRenderer>(crate)->material.id, material);
        auto s = yard_settings();
        std::string error;
        std::vector<std::uint8_t> first, cached, reference;
        JAGE_CHECK(renderer.render_to_image(yard.world, s, first, error));
        JAGE_CHECK(renderer.stats().sun_shadow_draws > 0 && renderer.stats().shadow_draws > renderer.stats().sun_shadow_draws);
        JAGE_CHECK(renderer.render_to_image(yard.world, s, cached, error));
        const auto& st = renderer.stats();
        std::printf("    %s: %u sun and %u local moving views, %u shadow draws\n", name, st.sun_shadow_views_moving, st.local_shadow_views_moving, st.shadow_draws);
        if (kind == Kind::Asset) {
            JAGE_CHECK(st.shadow_draws == 0 && st.sun_shadow_views_cached > 0 && st.local_shadow_views_cached == 6);
            continue;
        }
        JAGE_CHECK(st.sun_shadow_views_moving > 0 && st.local_shadow_views_moving > 0);
        JAGE_CHECK(renderer.runtime_texture(mask)->set_pixels(clear) && renderer.apply_texture(mask));
        JAGE_CHECK(renderer.render_to_image(yard.world, s, cached, error));
        s.sun_shadow_cache = s.local_shadow_cache = false;
        JAGE_CHECK(renderer.render_to_image(yard.world, s, reference, error));
        JAGE_CHECK(first != cached && cached == reference);
    }
}

JAGE_TEST(shadows, a_still_grove_keeps_distinct_casters_in_the_static_layers) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    Yard yard(renderer);
    shadow_lamp(yard.world);
    yard.material = shadow_graph(renderer, "jage/grove", false, true);
    for (int i = 0; i < 144; ++i)
        yard.box(renderer, {static_cast<float>(i % 12) - 6, 1, -static_cast<float>(i / 12)}, {0.5f, 2, 0.5f});
    yard.world.advance_tick();
    auto s = yard_settings();
    std::string error;
    std::vector<std::uint8_t> image;
    JAGE_CHECK(renderer.render_to_image(yard.world, s, image, error));
    JAGE_CHECK(renderer.stats().sun_shadow_draws > 0 && renderer.stats().shadow_draws > renderer.stats().sun_shadow_draws);
    s.time_seconds += 1;
    JAGE_CHECK(renderer.render_to_image(yard.world, s, image, error));
    const auto& st = renderer.stats();
    std::printf("    Grove: %u moving sun views, %u moving local views, %u casters\n", st.sun_shadow_views_moving, st.local_shadow_views_moving, st.shadow_casters);
    JAGE_CHECK(st.shadow_draws == 0 && st.sun_shadow_views_moving == 0 && st.local_shadow_views_moving == 0);
}

JAGE_TEST(shadows, changing_a_graph_cutoff_in_place_invalidates_both_static_layers) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    Yard yard(renderer);
    shadow_lamp(yard.world);
    const auto crate = yard.crates[2];
    const auto block = renderer.create_property_block();
    renderer.bind_material(yard.world.get_read<rn::MeshRenderer>(crate)->material.id, shadow_graph(renderer, "jage/override", false, true));
    JAGE_CHECK(yard.world.add(crate, jage::ecs::type_id<rn::MaterialOverride>()));
    yard.world.get<rn::MaterialOverride>(crate)->block = block;
    renderer.property_block(block)->set_float("_Cutoff", 0.0f);
    yard.world.advance_tick();
    auto s = yard_settings();
    std::string error;
    std::vector<std::uint8_t> first, cached, reference;
    JAGE_CHECK(renderer.render_to_image(yard.world, s, first, error));
    JAGE_CHECK(renderer.render_to_image(yard.world, s, cached, error) && renderer.stats().shadow_draws == 0);
    // above every UV: at 1.0 the rounding of a face's edge, which the tile's place in the atlas shifts, decides a texel
    renderer.property_block(block)->set_float("_Cutoff", 1.5f);
    JAGE_CHECK(renderer.render_to_image(yard.world, s, cached, error));
    JAGE_CHECK(renderer.stats().local_shadow_views_rendered > 0 && renderer.stats().sun_shadow_rects > 0);
    s.sun_shadow_cache = s.local_shadow_cache = false;
    JAGE_CHECK(renderer.render_to_image(yard.world, s, reference, error));
    JAGE_CHECK(first != cached && cached == reference);
    JAGE_CHECK(renderer.destroy_property_block(block));
}

JAGE_TEST(shadows, a_baked_impostor_of_a_time_clipped_graph_stays_cached_until_the_mesh_returns) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer renderer(*d.device);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    Yard yard(renderer);
    shadow_lamp(yard.world);
    auto s = yard_settings();
    s.impostors = true;
    s.impostor_frames = 4;
    s.impostor_cross_fade = false;
    const auto pair = add_impostor_pair(renderer, yard.world, s, {3, 0, -2}, error);
    JAGE_CHECK(pair.id() != 0);
    if (pair.id() == 0) return;
    renderer.bind_material(kMaterial, shadow_graph(renderer, "jage/impostor-source", true, true));
    yard.world.get<rn::MeshRenderer>(pair)->lod_bias = -6;
    yard.world.advance_tick();
    std::vector<std::uint8_t> image, ref;
    JAGE_CHECK(renderer.render_to_image(yard.world, s, image, error));
    JAGE_CHECK(renderer.stats().impostor_shadow_draws > 0);
    s.time_seconds = 0.75;
    JAGE_CHECK(renderer.render_to_image(yard.world, s, image, error));
    JAGE_CHECK(renderer.stats().impostors > 0 && renderer.stats().shadow_draws == 0);
    yard.world.get<rn::MeshRenderer>(pair)->lod_bias = 0;
    yard.world.advance_tick();
    JAGE_CHECK(renderer.render_to_image(yard.world, s, image, error));
    JAGE_CHECK(renderer.stats().impostors == 0 && moving_drawn(renderer) > 0 && renderer.stats().local_shadow_views_moving > 0);
    s.local_shadow_cache = false;
    renderer.empty_sun_shadow_cache();
    JAGE_CHECK(renderer.render_to_image(yard.world, s, ref, error));
    JAGE_CHECK(image == ref);
}

// The yard with one impostor whose quad reaches metres past its box, under a camera that walks: an entering strip draws the crates it meets and at most
// the impostor besides, on either stage, and the frame is the uncached one's. Bug: every caster took the impostor's margin.
JAGE_TEST(shadows, an_impostor_in_the_scene_adds_no_mesh_to_an_entering_strip_on_either_cull_stage) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    for (const rn::CullStage stage : {rn::CullStage::Cpu, rn::CullStage::Gpu}) {
        if (stage == rn::CullStage::Gpu && !rn::gpu_cull_capable(d.device->capabilities())) continue;
        rn::Renderer renderer(*d.device);
        std::string error;
        JAGE_CHECK(renderer.init(error));
        Yard yard(renderer);
        auto s = yard_settings();
        s.cull_stage = stage;
        s.shadow_straight_edges = false;  // casters_in_strip models the plain filter's reach
        s.impostors = true;
        s.impostor_frames = 4;
        s.impostor_cross_fade = false;
        const auto pair = add_impostor_pair(renderer, yard.world, s, {3, 0, -2}, error);
        JAGE_CHECK(pair.id() != 0);
        if (pair.id() == 0) return;
        yard.world.get<rn::MeshRenderer>(pair)->lod_bias = -6;
        yard.world.advance_tick();
        std::vector<std::uint8_t> img, ref;
        for (int f = 0; f < 8; ++f) JAGE_CHECK(renderer.render_to_image(yard.world, s, img, error));
        // the GPU stage counts the kept levels' casters too, frames later: what it counts standing is taken off
        const std::uint64_t standing = renderer.stats().shadow_casters;
        float texel = 0;
        for (const rn::ShadowView& v : renderer.shadow_views()) if (v.kind == 0 && !v.strip && texel == 0) texel = v.texel_world;
        std::uint32_t strips = 0, apart = 0, impostors = 0;
        std::uint64_t casters = 0, meshes = 0, kept = 0;
        for (int f = 0; f < 100; ++f) {
            // the last frames stand, so the late counts are in
            if (f < 96) yard.world.get<jage::scene::Transform>(yard.camera)->position.x += texel / 4;
            yard.world.advance_tick();
            JAGE_CHECK(renderer.render_to_image(yard.world, s, img, error));
            std::uint32_t views = 0, expected = 0;
            for (const rn::ShadowView& v : renderer.shadow_views()) if (v.kind == 0 && v.strip) { ++views; expected += casters_in_strip(yard, v); }
            const rn::RenderStats& st = renderer.stats();
            strips += views; meshes += expected; casters += st.shadow_casters; impostors += st.impostors; kept += standing;
            if (!st.gpu_shadow_cull) apart += st.shadow_casters < expected || st.shadow_casters > expected + views ? 1u : 0u;
        }
        rn::RenderSettings u = s;
        u.sun_shadow_cache = false;
        JAGE_CHECK(renderer.render_to_image(yard.world, u, ref, error));
        const int off = largest_apart(img, ref);
        casters -= std::min(casters, kept);
        std::printf("    %s stage: %u strips over 100 frames meet %llu meshes and drew %llu casters; %u frames past their meshes and the impostor; at most %d of 255 apart from the uncached frame\n", stage == rn::CullStage::Gpu ? "GPU" : "CPU", strips,
                    static_cast<unsigned long long>(meshes), static_cast<unsigned long long>(casters), apart, off);
        JAGE_CHECK(impostors >= 96 && strips >= 40 && meshes > 0 && casters > meshes && casters <= meshes + strips && apart == 0 && off <= 3);
    }
}

// The impostor scene with frames 30 degrees apart, the nearest alone, no parallax step: two cubes 6 m apart switch mesh to impostor and back, move within
// their cross-fade and are destroyed as an impostor at rest. Each redraws rects (an impostor's over its quad) and each frame equals the uncached one.
JAGE_TEST(shadows, an_impostor_or_cross_fade_switch_at_rest_redraws_rects_and_matches_the_uncached_frame) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer renderer(*d.device);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    jage::ecs::World world;
    rn::ImpostorScene is;
    rn::RenderSettings s = rn::impostor_scene_settings();
    s.sun_shadow_cache = true;
    s.impostor_frames = 4;
    s.impostor_blend = false;
    s.impostor_parallax = false;
    JAGE_CHECK(rn::build_impostor_scene(renderer, world, is, error, s));
    const jage::ecs::Entity pair = add_impostor_pair(renderer, world, s, {3, 0, -2}, error);
    JAGE_CHECK(pair.id() != 0);
    if (pair.id() == 0) return;
    rn::RenderSettings u = s;
    u.sun_shadow_cache = false;
    std::vector<std::uint8_t> img, ref;
    const char* names[4] = {"the pair's mesh to its impostor", "the pair's impostor to its mesh", "the pair within its cross-fade", "the pair destroyed as an impostor"};
    std::uint32_t rects[4] = {};
    int apart[4] = {};
    bool switched[4] = {};
    for (int k = 0; k < 4; ++k) {
        if (k == 2) { world.get<rn::MeshRenderer>(pair)->lod_fade_width = 0.35f; world.get<rn::MeshRenderer>(pair)->lod_bias = -2; world.advance_tick(); }
        if (k == 3) { world.get<rn::MeshRenderer>(pair)->lod_bias = -6; world.advance_tick(); }
        JAGE_CHECK(renderer.render_to_image(world, s, img, error) && renderer.render_to_image(world, s, img, error) && levels_drawn(renderer) == 0);
        const std::uint32_t impostors = renderer.stats().impostors, fading = renderer.stats().lod_fading;
        if (k == 0) world.get<rn::MeshRenderer>(pair)->lod_bias = -6;
        if (k == 1) world.get<rn::MeshRenderer>(pair)->lod_bias = 0;
        if (k == 2) world.get<rn::MeshRenderer>(pair)->lod_bias = -2.2f;
        if (k == 3) world.destroy(pair);
        world.advance_tick();
        JAGE_CHECK(renderer.render_to_image(world, s, img, error));
        const std::uint32_t whole = levels_drawn(renderer), impostors_after = renderer.stats().impostors, fading_after = renderer.stats().lod_fading;
        rects[k] = rect_levels(renderer);
        const std::uint64_t area = rect_texels(renderer);
        switched[k] = whole == 0 && (k == 2 ? fading > 0 && fading_after == fading : impostors_after != impostors);
        JAGE_CHECK(renderer.render_to_image(world, u, ref, error));
        apart[k] = largest_apart(img, ref);
        std::printf("    %s: impostors %u then %u, fading %u then %u; %u levels drawn whole, %u by rects of %llu texels; at most %d of 255 apart from the uncached frame\n", names[k], impostors, impostors_after, fading,
                    fading_after, whole, rects[k], static_cast<unsigned long long>(area), apart[k]);
    }
    for (int k = 0; k < 4; ++k) JAGE_CHECK(switched[k] && rects[k] == 4 && apart[k] == 0);
}

// The same scene and pair in its impostor: destroyed while another takes its freed slot with the same pick in that tick, and unchanged beside a crate that is
// destroyed, whose rect the pair's quad reaches past its box. Both frames equal the uncached one.
JAGE_TEST(shadows, an_impostor_replaced_in_its_slot_or_beside_a_changed_caster_matches_the_uncached_frame) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer renderer(*d.device);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    jage::ecs::World world;
    rn::ImpostorScene is;
    rn::RenderSettings s = rn::impostor_scene_settings();
    s.impostor_frames = 4;
    s.impostor_blend = false;
    s.impostor_parallax = false;
    JAGE_CHECK(rn::build_impostor_scene(renderer, world, is, error, s));
    jage::ecs::Entity pair = add_impostor_pair(renderer, world, s, {3, 0, -2}, error);
    JAGE_CHECK(pair.id() != 0);
    if (pair.id() == 0) return;
    world.get<rn::MeshRenderer>(pair)->lod_bias = -6;
    const std::uint32_t cube = renderer.meshes().add_primitive("test/sun-cache-beside", rn::make_cube(1));
    rn::GpuMaterial grey;
    grey.sampler = renderer.textures().sampler();
    grey.base_color[0] = grey.base_color[1] = grey.base_color[2] = 0.6f;
    renderer.bind_mesh(0x579E3, cube);
    renderer.bind_material(0x579E4, renderer.materials().add("test/sun-cache-beside", grey, "Lit", false, false));
    // a sun 78 degrees up: the pair's cubes lie one behind the other along the light, its box's footprint is small, its impostor's reaches past it
    world.get<jage::scene::Transform>(is.sun)->rotation = rn::quat_from_euler_degrees(-78, 55, 0);
    // a crate whose rect the replacing pair's impostor reaches past its box across the light, and its box with the filter's margin does not
    const jage::ecs::TypeId crate_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
    const jage::ecs::Entity crate = world.create(crate_types);
    world.get<jage::scene::Transform>(crate)->position = {-1.62f, 0.5f, -5.97f};
    world.get<rn::MeshRenderer>(crate)->mesh.id = 0x579E3;
    world.get<rn::MeshRenderer>(crate)->material.id = 0x579E4;
    world.advance_tick();
    rn::RenderSettings u = s;
    u.sun_shadow_cache = false;
    std::vector<std::uint8_t> img, ref;
    int apart[2] = {};
    std::uint32_t rects[2] = {};
    for (int k = 0; k < 2; ++k) {
        JAGE_CHECK(renderer.render_to_image(world, s, img, error) && renderer.render_to_image(world, s, img, error) && levels_drawn(renderer) == 0);
        if (k == 0) { world.destroy(pair); pair = spawn_pair(world, {-3, 0, -4}, -6); }
        else world.destroy(crate);
        world.advance_tick();
        JAGE_CHECK(renderer.render_to_image(world, s, img, error));
        const std::uint32_t whole = levels_drawn(renderer);
        rects[k] = rect_levels(renderer);
        JAGE_CHECK(renderer.render_to_image(world, u, ref, error));
        apart[k] = largest_apart(img, ref);
        std::printf("    %s: %u levels drawn whole, %u by rects; at most %d of 255 apart from the uncached frame\n", k == 0 ? "the pair replaced in its slot" : "the crate beside it destroyed", whole, rects[k], apart[k]);
        JAGE_CHECK(whole == 0);
    }
    JAGE_CHECK(rects[0] == 4 && rects[1] == 3 && apart[0] == 0 && apart[1] == 0);
}

// The far-field scene under a still camera with the switch distance moved in and back: the cells it passes swap their sources and proxies at rest, some
// cross-fading, and the levels holding them redraw; each frame equals the uncached one.
JAGE_TEST(shadows, a_far_field_switch_at_rest_matches_the_uncached_frame) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer renderer(*d.device);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    jage::ecs::World world;
    rn::HlodScene hs;
    rn::RenderSettings s = rn::hlod_scene_settings();
    JAGE_CHECK(rn::build_hlod_scene(renderer, world, rn::HlodSceneSpec{}, s, hs, error));
    std::vector<std::uint8_t> img, ref;
    for (const float distance : {384.0f, 512.0f}) {
        JAGE_CHECK(renderer.render_to_image(world, s, img, error) && renderer.render_to_image(world, s, img, error) && levels_drawn(renderer) == 0);
        const std::uint32_t proxies = renderer.stats().hlod_proxy_draws;
        s.hlod_switch_distance = distance;
        JAGE_CHECK(renderer.render_to_image(world, s, img, error));
        const std::uint32_t whole = levels_drawn(renderer), rects = rect_levels(renderer), proxies_after = renderer.stats().hlod_proxy_draws, fading = renderer.stats().hlod_fading_cells;
        const std::uint64_t area = rect_texels(renderer);
        rn::RenderSettings u = s;
        u.sun_shadow_cache = false;
        JAGE_CHECK(renderer.render_to_image(world, u, ref, error));
        const int apart = largest_apart(img, ref);
        std::printf("    switch distance to %.0f m: proxies drawn %u then %u, %u cells fading; %u levels drawn whole, %u by rects of %llu texels; at most %d of 255 apart from the uncached frame\n", static_cast<double>(distance), proxies,
                    proxies_after, fading, whole, rects, static_cast<unsigned long long>(area), apart);
        JAGE_CHECK(proxies_after != proxies && whole == 0 && rects == 2 && apart == 0);
    }
}

namespace {
// the tier preset's sun moving tile interval (shadows.sun_update)
std::uint32_t tier_update(const char* tier) {
    const jage::core::json::Value preset = rn::quality_preset(tier);
    const jage::core::json::Value* v = preset.find("sun_shadow_update");
    return v != nullptr ? static_cast<std::uint32_t>(v->as_double()) : rn::RenderSettings{}.sun_shadow_update;
}
// per level of the first sun: whether it has a moving tile and whether that tile drew this frame
struct MovingLevel { bool layered = false, drawn = false; };
std::vector<MovingLevel> moving_levels(const rn::Renderer& r) {
    std::vector<MovingLevel> out;
    const std::vector<rn::ShadowView>& vs = r.shadow_views();
    for (const rn::ShadowView& v : vs) {
        if (v.kind != 0 || v.layer == 2 || v.strip || v.light != vs.front().light) continue;
        MovingLevel m;
        m.layered = v.layered;
        if (v.layered) for (const rn::ShadowView& w : vs) if (w.kind == 0 && w.layer == 2 && w.x == v.moving_x && w.y == v.moving_y) m.drawn = w.render;
        out.push_back(m);
    }
    return out;
}
std::vector<float> level_radii(const rn::Renderer& r) {
    std::vector<float> out;
    for (const rn::ShadowView& v : r.shadow_views()) if (v.kind == 0 && v.layer != 2 && !v.strip) out.push_back(v.sphere_radius);
    return out;
}
// the yard's crate whose distance from the camera lies inside level k's sphere, well before its blend, and beyond level k - 1's
std::size_t crate_in_level(Yard& yard, const std::vector<float>& radii, std::size_t k) {
    const jage::schema::Vec3 eye = yard.world.get_read<jage::scene::Transform>(yard.camera)->position;
    for (std::size_t i = 0; i < yard.crates.size(); ++i) {
        const jage::schema::Vec3 p = yard.world.get_read<jage::scene::Transform>(yard.crates[i])->position;
        const float dist = std::sqrt((p.x - eye.x) * (p.x - eye.x) + (p.y - eye.y) * (p.y - eye.y) + (p.z - eye.z) * (p.z - eye.z));
        if (k < radii.size() && dist < 0.87f * radii[k] - 1 && (k == 0 || dist > radii[k - 1] + 1)) return i;
    }
    return yard.crates.size();
}
void nudge(Yard& yard, jage::ecs::Entity e, int frame) {
    yard.world.get<jage::scene::Transform>(e)->position.x += frame % 2 == 0 ? 0.01f : -0.01f;
}
}  // namespace

JAGE_TEST(shadows, unchanged_sun_receivers_keep_the_depths_under_a_moving_box) {
    namespace sc = rn::sun_cells;
    using Box = rn::local_shadows::Box;
    using jage::schema::Vec3;
    Vec3 eye{}, right{1, 0, 0}, up{0, 0, -1}, dir{0, -1, 0};
    Box mover{{-1, 1, -1}, {1, 2, 1}}, receiver{{-4, -9, -4}, {4, -8, 4}};
    sc::BlendGrid grid;
    sc::ReachBoxes boxes;
    std::uint64_t frame = 0;
    constexpr std::uint64_t kSpan = 8;
    const auto update = [&] {
        boxes.gather(++frame, kSpan);
        const auto column = sc::column_of(eye, right, up, dir, 12, 1024, 2, 100);
        const bool built = grid.update(column, right, up, dir, boxes);
        sc::LevelCells full(column, right, up, dir);
        for (const Box& b : boxes.slots) if (!sc::ReachBoxes::absent(b)) full.add(b);
        JAGE_CHECK(grid.cells->lo == full.lo && grid.cells->hi == full.hi && grid.cells->unbounded == full.unbounded);
        return built;
    };
    const auto check = [&](bool build, bool floor) {
        boxes.resize(2);
        boxes.put(0, mover);
        boxes.put(1, floor ? receiver : sc::ReachBoxes::kAbsent);
        JAGE_CHECK(update() == build);
    };
    check(true, true);
    check(false, true);
    JAGE_CHECK(grid.cells->below(mover) == 11);
    // the first step takes the box from those at rest, the next ones leave them alone
    mover.lo.x += 0.25f;
    check(true, true);
    mover.lo.x += 0.25f;
    check(false, true);
    receiver.lo.y = -10;
    check(true, true);
    JAGE_CHECK(grid.cells->below(mover) == 12);
    check(false, false);
    JAGE_CHECK(grid.cells->below(mover) == 1);
    receiver.lo.y = -std::numeric_limits<float>::max();
    check(false, true);
    JAGE_CHECK(grid.cells->unbounded);
    receiver.lo.y = -9;
    check(false, true);
    right = {0, 0, 1};
    dir = {1, 0, 0};
    up = {0, 1, 0};
    check(true, true);
    eye.z = 0.001f;
    check(true, true);
    check(false, true);
    // standing still, both join the boxes at rest in one step
    int joined = 0;
    for (std::uint64_t f = 0; f < 3 * kSpan; ++f) joined += update() ? 1 : 0;
    JAGE_CHECK(joined == 1 && boxes.loose.empty());
    // whatever comes, moves and leaves: the depths of all the boxes
    std::uint32_t seed = 5298, builds = 0;
    const auto roll = [&](std::uint32_t n) { seed = seed * 1664525u + 1013904223u; return (seed >> 16) % n; };
    boxes.resize(64);
    for (int f = 0; f < 400; ++f) {
        for (std::uint32_t k = roll(3); k > 0; --k) {
            const float x = static_cast<float>(roll(20)) - 10, y = static_cast<float>(roll(20)) - 10, z = static_cast<float>(roll(20)) - 10;
            const std::uint32_t slot = roll(static_cast<std::uint32_t>(boxes.slots.size()));
            const bool leaves = roll(4) == 0;
            boxes.put(slot, leaves ? sc::ReachBoxes::kAbsent : Box{{x, y, z}, {x + 1, y + 2, z + 1}});
        }
        if (f % 100 == 99) boxes.resize(f == 199 ? 24 : 64);
        builds += update() ? 1u : 0u;
    }
    std::printf("    400 frames of changes, the depths at rest made %u times\n", builds);
    JAGE_CHECK(builds > 0 && builds < 400);
}

JAGE_TEST(shadows, a_box_that_comes_with_its_first_step_stays_out_of_the_depths_at_rest) {
    namespace sc = rn::sun_cells;
    using Box = rn::local_shadows::Box;
    const jage::schema::Vec3 right{1, 0, 0}, up{0, 0, -1}, dir{0, -1, 0};
    const auto column = sc::column_of({}, right, up, dir, 12, 1024, 2, 100);
    Box mover{{-1, 1, -1}, {1, 2, 1}};
    sc::BlendGrid grid;
    sc::ReachBoxes boxes;
    boxes.resize(2);
    boxes.put(1, {{-4, -9, -4}, {4, -8, 4}});
    for (std::uint64_t frame = 1; frame <= 3; ++frame) {
        mover.lo.x += 0.25f;
        boxes.put(0, mover, true);
        boxes.gather(frame, 30);
        const bool built = grid.update(column, right, up, dir, boxes);
        JAGE_CHECK(built == (frame == 1) && boxes.loose.size() == 1);
        JAGE_CHECK(grid.cells->below(mover) == 11);
    }
}

JAGE_TEST(shadows, a_still_moving_tile_does_not_rebuild_the_sun_blend_grids) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    for (const char* tier : {"medium", "high"}) {
        Yard yard(renderer);
        rn::RenderSettings s = yard_settings(), preset;
        std::vector<std::string> issues;
        rn::render_settings_from_json(rn::quality_preset(tier), preset, issues);
        s.sun_shadow_update = preset.sun_shadow_update;
        s.shadow_atlas = preset.shadow_atlas;
        s.shadow_level_resolution = preset.shadow_level_resolution;
        yard.world.get<jage::scene::Transform>(yard.camera)->position = {0, 2, 3};
        yard.look(0, -30);
        const auto crate = yard.box(renderer, {0, 0.3f, 1}, {0.4f, 0.6f, 0.4f});
        std::vector<std::uint8_t> image, ref;
        std::string error;
        const auto frame = [&] {
            yard.world.advance_tick();
            JAGE_CHECK(renderer.render_to_image(yard.world, s, image, error));
        };
        frame();
        frame();
        nudge(yard, crate, 0);
        frame();
        const std::uint32_t grids = s.sun_shadow_update > 1 ? 3u : 0u;
        JAGE_CHECK(renderer.stats().sun_blend_grids_built == grids);
        std::uint32_t built = 0, kept = 0, drawn[4]{};
        for (int i = 0; i < 8; ++i) {
            frame();
            const auto& stats = renderer.stats();
            built += stats.sun_blend_grids_built;
            kept += stats.sun_blend_grids_kept;
            const auto tiles = moving_levels(renderer);
            JAGE_CHECK(tiles.size() == 4);
            for (std::size_t k = 0; k < tiles.size() && k < 4; ++k) drawn[k] += tiles[k].drawn ? 1u : 0u;
        }
        std::printf("    %s: still 8 frames, grids built %u kept %u, moving tiles drawn %u %u %u %u\n", tier, built, kept, drawn[0], drawn[1], drawn[2], drawn[3]);
        JAGE_CHECK(built == 0 && kept == 8 * grids);
        for (std::uint32_t k = 0; k < 4; ++k) JAGE_CHECK(drawn[k] == 8 / std::max(1u, s.sun_shadow_update >> (3 - k)));
        nudge(yard, crate, 1);
        frame();
        JAGE_CHECK(renderer.stats().sun_blend_grids_built == 0 && renderer.stats().sun_blend_grids_kept == grids);
        yard.world.get<jage::scene::Transform>(yard.camera)->position.x += 0.001f;
        frame();
        JAGE_CHECK(renderer.stats().sun_blend_grids_built == grids);
        yard.world.get<jage::scene::Transform>(yard.sun)->rotation = rn::quat_from_euler_degrees(-50, 20, 0);
        frame();
        JAGE_CHECK(renderer.stats().sun_blend_grids_built == grids);
        const auto& first = renderer.shadow_views().front();
        const float band = (0.87f * first.sphere_radius + first.blend_end) * 0.5f;
        yard.world.get<jage::scene::Transform>(crate)->position.z = 3 - std::sqrt(band * band - 1.7f * 1.7f);
        for (int i = 0; i < 4; ++i) frame();
        JAGE_CHECK(renderer.stats().sun_blend_direct == (grids ? 1u : 0u));
        JAGE_CHECK(renderer.stats().sun_blend_grids_kept + renderer.stats().sun_blend_direct == grids);
        s.sun_shadow_cache = false;
        JAGE_CHECK(renderer.render_to_image(yard.world, s, ref, error));
        JAGE_CHECK(image == ref);
    }
}

// One plant that sways among crates at rest, then a crate that slides beside it: the shadow lists and the boxes under the sun's casters are read for those two alone.
JAGE_TEST(shadows, what_sways_or_moves_asks_no_caster_at_rest_on_both_cull_stages) {
    std::vector<jage::rhi::DeviceTable> tables;
    std::string error;
    JAGE_CHECK(jage::rhi::engine_device_tables(jage::rhi::ShaderCode::Metal, tables, error) && !tables.empty());
    if (tables.empty()) return;
    jage::rhi::DeviceDesc desc;
    desc.prefer_native = false;
    desc.table = &tables.front();
    auto device = jage::rhi::create_device(desc);
    JAGE_CHECK(device != nullptr);
    if (!device) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*device);
    JAGE_CHECK(renderer.init(error));
    JAGE_CHECK(rn::gpu_cull_capable(device->capabilities()));
    for (const rn::CullStage stage : {rn::CullStage::Cpu, rn::CullStage::Gpu}) {
        const std::uint32_t keys = stage == rn::CullStage::Gpu ? 2 : 1;  // the GPU stage draws a caster's clip variant too
        Yard yard(renderer);
        rn::RenderSettings s = yard_settings();
        s.cull_stage = stage;
        s.sun_shadow_update = 4;
        yard.world.get<jage::scene::Transform>(yard.camera)->position = {0, 2, 3};
        yard.look(0, -30);
        rn::GpuMaterial leaf;
        leaf.sampler = renderer.textures().sampler();
        leaf.wind[0] = 0.02f;
        leaf.wind[2] = 6;
        const jage::ecs::Entity plant = yard.box(renderer, {0, 0.3f, 1}, {0.4f, 0.6f, 0.4f}), slider = yard.box(renderer, {0.8f, 0.3f, 1}, {0.4f, 0.6f, 0.4f});
        renderer.bind_material(yard.world.get<rn::MeshRenderer>(plant)->material.id, renderer.materials().add("test/sun-cache-leaf", leaf, "Lit", false, false));
        std::vector<std::uint8_t> image;
        double clock = 0;
        const auto frame = [&]() -> const rn::RenderStats& {
            yard.world.advance_tick();
            s.time_seconds = clock += 1.0 / 60;
            JAGE_CHECK(renderer.render_to_image(yard.world, s, image, error));
            return renderer.stats();
        };
        const auto look = [&](const char* what, std::uint32_t moving, std::uint32_t boxes) {
            const rn::RenderStats st = frame();
            std::printf("    %s, %s: %u of %u instances decided for the lists, %u visited, %u boxes made, %u shadow draws in %u moving tiles, %u depth grids made and %u kept\n", stage == rn::CullStage::Gpu ? "gpu" : "cpu", what,
                        st.shadow_casters_decided, st.instances, st.casters_visited, st.sun_boxes_made, st.shadow_draws, st.sun_shadow_views_moving, st.sun_blend_grids_built, st.sun_blend_grids_kept);
            JAGE_CHECK(st.casters_visited == moving && st.shadow_casters_decided == (stage == rn::CullStage::Cpu ? moving : 0u));
            JAGE_CHECK(st.sun_boxes_made == boxes && st.sun_blend_grids_built == 0 && st.sun_blend_grids_kept > 0);
            JAGE_CHECK(st.sun_shadow_views_moving > 0 && st.shadow_draws > 0 && st.shadow_draws <= moving * keys * st.sun_shadow_views_moving);
        };
        for (std::uint32_t f = 0; f < rn::local_shadows::kRestFrames + 4; ++f) (void)frame();
        for (int f = 0; f < 4; ++f) look("a plant sways", 1, 0);
        nudge(yard, slider, 0);
        (void)frame();
        for (int f = 1; f < 5; ++f) {
            nudge(yard, slider, f);
            look("and a crate slides", 2, 1);
        }
        // one that leaves while it moves is asked no more
        yard.world.destroy(slider);
        (void)frame();
        for (int f = 0; f < 2; ++f) look("the crate left as it slid", 1, 0);
    }
}

// The moving tiles of the tiers: high every level every frame, medium every 1, 1, 2 and 4 frames, low every 1, 2, 4 and 8. A crate inside the first
// level casts there from a tile drawn every frame, so the frame equals the uncached one at every tier.
JAGE_TEST(shadows, the_moving_tiles_draw_at_their_levels_intervals_on_each_tier) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    for (const char* tier : {"high", "medium", "low"}) {
        Yard yard(renderer);
        rn::RenderSettings s = yard_settings();
        s.sun_shadow_update = tier_update(tier);
        // the camera low over a small crate 2.6 m from it
        yard.world.get<jage::scene::Transform>(yard.camera)->position = {0, 2, 3};
        yard.look(0, -30);
        const jage::ecs::Entity crate = yard.box(renderer, {0, 0.3f, 1}, {0.4f, 0.6f, 0.4f});
        yard.world.advance_tick();
        std::string error;
        std::vector<std::uint8_t> img, ref;
        JAGE_CHECK(renderer.render_to_image(yard.world, s, img, error) && renderer.render_to_image(yard.world, s, img, error));
        // the crate starts to move (its layer switch draws every tile it reaches), then 8 frames are counted
        std::uint32_t drawn[4] = {0, 0, 0, 0}, layered[4] = {0, 0, 0, 0};
        std::size_t n = 0;
        for (int f = 0; f < 11; ++f) {
            nudge(yard, crate, f);
            yard.world.advance_tick();
            JAGE_CHECK(renderer.render_to_image(yard.world, s, img, error));
            if (f < 3) continue;
            const std::vector<MovingLevel> ml = moving_levels(renderer);
            n = ml.size();
            for (std::size_t k = 0; k < ml.size() && k < 4; ++k) { layered[k] += ml[k].layered ? 1u : 0u; drawn[k] += ml[k].drawn ? 1u : 0u; }
        }
        JAGE_CHECK(fresh_image(renderer, yard, s, ref));
        bool counts = n == 4;
        for (std::uint32_t k = 0; k < 4; ++k) counts = counts && layered[k] == 8 && drawn[k] == 8 / std::max(1u, s.sun_shadow_update >> (3 - k));
        std::printf("    %s (shadows.sun_update %u): moving tiles drawn in 8 frames %u, %u, %u, %u (layered %u, %u, %u, %u); last frame %s the uncached one\n", tier, s.sun_shadow_update,
                    drawn[0], drawn[1], drawn[2], drawn[3], layered[0], layered[1], layered[2], layered[3], img == ref ? "equal to" : "apart from");
        JAGE_CHECK(counts && img == ref);
    }
}

// High: a crate walking out from beside the camera through the blends draws every level's moving tile in every frame.
JAGE_TEST(shadows, the_high_tier_draws_every_levels_moving_tile_every_frame) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    Yard yard(renderer);
    rn::RenderSettings s = yard_settings();
    s.sun_shadow_update = tier_update("high");
    yard.world.get<jage::scene::Transform>(yard.camera)->position = {6, 3, 6};
    yard.look(0, -15);
    const jage::ecs::Entity crate = yard.box(renderer, {6, 0.4f, 4}, {0.6f, 0.8f, 0.6f});
    yard.world.advance_tick();
    std::string error;
    std::vector<std::uint8_t> img, ref;
    JAGE_CHECK(renderer.render_to_image(yard.world, s, img, error) && renderer.render_to_image(yard.world, s, img, error));
    std::uint32_t frames = 0, layered = 0, kept = 0, counted = 0;
    for (int f = 0; f < 60; ++f) {
        yard.world.get<jage::scene::Transform>(crate)->position.z -= 0.4f;
        yard.world.advance_tick();
        JAGE_CHECK(renderer.render_to_image(yard.world, s, img, error));
        ++frames;
        for (const MovingLevel& m : moving_levels(renderer)) { layered += m.layered ? 1u : 0u; kept += m.layered && !m.drawn ? 1u : 0u; }
        counted += renderer.stats().sun_shadow_views_moving_kept;
    }
    JAGE_CHECK(fresh_image(renderer, yard, s, ref));
    std::printf("    high (shadows.sun_update %u): %u frames walking 24 m, %u layered levels, %u moving tiles kept (RenderStats %u); last frame %s the uncached one\n", s.sun_shadow_update, frames, layered, kept,
                counted, img == ref ? "equal to" : "apart from");
    JAGE_CHECK(s.sun_shadow_update == 1 && layered >= 2 * frames && kept == 0 && counted == 0 && img == ref);
}

namespace {
// The low tier's yard with a small crate beside the camera that keeps every level's moving tile, and a crate of the yard inside level `level`.
struct IntervalYard {
    Yard yard;
    rn::RenderSettings s;
    jage::ecs::Entity keeper;
    std::size_t target = 0;
    std::uint32_t every = 1;
    std::string error;
    std::vector<std::uint8_t> img;
    int frame = 0;
    IntervalYard(rn::Renderer& renderer, std::size_t level) : yard(renderer), s(yard_settings()) {
        s.sun_shadow_update = tier_update("low");
        every = std::max(1u, s.sun_shadow_update >> (3 - static_cast<std::uint32_t>(level)));
        yard.world.get<jage::scene::Transform>(yard.camera)->position = {0, 3, 6};
        yard.look(0, -15);
        keeper = yard.box(renderer, {0, 0.3f, 4.5f}, {0.4f, 0.6f, 0.4f});
        yard.world.advance_tick();
        if (renderer.render_to_image(yard.world, s, img, error)) target = crate_in_level(yard, level_radii(renderer), level);
    }
    // one frame with the keeper nudged and the target moved by `move` along x
    bool step(rn::Renderer& renderer, float move) {
        nudge(yard, keeper, frame++);
        if (target < yard.crates.size() && move != 0) yard.world.get<jage::scene::Transform>(yard.crates[target])->position.x += move;
        yard.world.advance_tick();
        return renderer.render_to_image(yard.world, s, img, error);
    }
};
}  // namespace

// A crate that starts or stops moving inside the low tier's levels 1 and 2 (intervals 2 and 4), with a crate beside the camera keeping their moving tiles:
// at each layer switch the moving tiles draw with the static tiles, so it casts one shadow, never two or none, at every phase of the interval.
JAGE_TEST(shadows, a_crate_that_starts_or_stops_moving_at_intervals_2_and_4_casts_one_shadow) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    bool all = true;
    for (const std::size_t level : {std::size_t{1}, std::size_t{2}}) {
        std::uint32_t starts_equal = 0, rests_equal = 0, off_interval = 0, forced = 0, runs = 0;
        for (int offset = 0; offset < 4; ++offset) {
            IntervalYard y(renderer, level);
            JAGE_CHECK(y.target < y.yard.crates.size());
            if (y.target >= y.yard.crates.size()) return;
            // the keeper moves alone; the frames the level's moving tile draws by its interval
            int last_interval = -1;
            for (int f = 0; f < 6 + offset; ++f) {
                JAGE_CHECK(y.step(renderer, 0));
                const std::vector<MovingLevel> ml = moving_levels(renderer);
                if (f >= 3 && ml.size() > level && ml[level].drawn) last_interval = y.frame;
            }
            // the target starts to move: compared at once
            JAGE_CHECK(y.step(renderer, 0.02f));
            std::vector<MovingLevel> ml = moving_levels(renderer);
            const bool start_drawn = ml.size() > level && ml[level].drawn;
            off_interval += last_interval >= 0 && (y.frame - last_interval) % static_cast<int>(y.every) != 0 ? 1u : 0u;
            std::vector<std::uint8_t> ref;
            JAGE_CHECK(fresh_image(renderer, y.yard, y.s, ref));
            starts_equal += y.img == ref ? 1u : 0u;
            for (int f = 0; f < 6; ++f) JAGE_CHECK(y.step(renderer, 0.02f));
            // it stops; at rest kRestFrames later its static tiles redraw its rects with it
            bool rest = false;
            for (int f = 0; f < 40 && !rest; ++f) { JAGE_CHECK(y.step(renderer, 0)); rest = levels_drawn(renderer) + rect_levels(renderer) > 0; }
            ml = moving_levels(renderer);
            const bool rest_drawn = ml.size() > level && ml[level].drawn;
            JAGE_CHECK(fresh_image(renderer, y.yard, y.s, ref));
            rests_equal += rest && y.img == ref ? 1u : 0u;
            forced += start_drawn && rest_drawn ? 1u : 0u;
            ++runs;
        }
        std::printf("    level %zu (interval %u): %u runs, the start frame off the interval in %u; the level's moving tile drew at both switches in %u; start frames equal to the uncached one %u, rest frames %u\n",
                    level, std::max(1u, tier_update("low") >> (3 - static_cast<std::uint32_t>(level))), runs, off_interval, forced, starts_equal, rests_equal);
        all = all && runs == 4 && off_interval >= 1 && forced == 4 && starts_equal == 4 && rests_equal == 4;
    }
    JAGE_CHECK(all);
}

// A moving crate inside the low tier's levels 1 and 2 destroyed at every phase of their intervals: its levels' moving tiles draw in that frame, so its shadow
// is gone at once, within the interval; no static tile draws.
JAGE_TEST(shadows, a_moving_crate_destroyed_between_intervals_is_gone_in_that_frame) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    bool all = true;
    for (const std::size_t level : {std::size_t{1}, std::size_t{2}}) {
        std::uint32_t equal = 0, off_interval = 0, drawn = 0, statics = 0, runs = 0;
        for (int offset = 0; offset < 4; ++offset) {
            IntervalYard y(renderer, level);
            JAGE_CHECK(y.target < y.yard.crates.size());
            if (y.target >= y.yard.crates.size()) return;
            int last_interval = -1;
            for (int f = 0; f < 3; ++f) JAGE_CHECK(y.step(renderer, 0));
            for (int f = 0; f < 6 + offset; ++f) {
                JAGE_CHECK(y.step(renderer, 0.02f));
                const std::vector<MovingLevel> ml = moving_levels(renderer);
                if (f >= 2 && ml.size() > level && ml[level].drawn) last_interval = y.frame;
            }
            y.yard.world.destroy(y.yard.crates[y.target]);
            JAGE_CHECK(y.step(renderer, 0));
            const std::vector<MovingLevel> ml = moving_levels(renderer);
            drawn += ml.size() > level && ml[level].drawn ? 1u : 0u;
            statics += levels_drawn(renderer);
            off_interval += last_interval >= 0 && (y.frame - last_interval) % static_cast<int>(y.every) != 0 ? 1u : 0u;
            std::vector<std::uint8_t> ref;
            JAGE_CHECK(uncached_image(renderer, y.yard, ref));
            equal += y.img == ref ? 1u : 0u;
            ++runs;
        }
        std::printf("    level %zu (interval %u): %u runs, destroyed off the interval in %u; the level's moving tile drew in the destroy frame in %u, static tiles drawn %u; equal to the uncached frame in %u\n",
                    level, std::max(1u, tier_update("low") >> (3 - static_cast<std::uint32_t>(level))), runs, off_interval, drawn, statics, equal);
        all = all && runs == 4 && off_interval >= 1 && drawn == 4 && statics == 0 && equal == 4;
    }
    JAGE_CHECK(all);
}

// The low tier with a moving crate in the blend from level 0 (every frame) into level 1 (every 2nd frame): level 1's moving tile draws with level 0's, so the
// blend never mixes two ages; runs of 5 and 6 frames end on both phases of level 1's interval, each equal to the uncached frame.
JAGE_TEST(shadows, a_moving_crate_in_the_blend_draws_the_outer_levels_moving_tile_with_the_inner_one_at_the_low_tier) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    Yard yard(renderer);
    rn::RenderSettings s = yard_settings();
    s.sun_shadow_update = tier_update("low");
    std::string error;
    std::vector<std::uint8_t> img, ref;
    JAGE_CHECK(renderer.render_to_image(yard.world, s, img, error));
    const float radius = renderer.shadow_views()[0].sphere_radius, blend_end = renderer.shadow_views()[0].blend_end;
    const float band = (0.87f * radius + blend_end) / 2;
    const jage::schema::Vec3 crate = yard.world.get_read<jage::scene::Transform>(yard.crates[12])->position;
    const float dy = 6 - crate.y;
    JAGE_CHECK(band > dy);
    yard.world.get<jage::scene::Transform>(yard.camera)->position = {crate.x, 6, crate.z + std::sqrt(band * band - dy * dy)};
    yard.world.advance_tick();
    std::uint32_t equal = 0, apart_ages = 0, inner = 0;
    for (const int frames : {5, 6}) {
        JAGE_CHECK(renderer.render_to_image(yard.world, s, img, error));
        for (int f = 0; f < frames; ++f) {
            yard.world.get<jage::scene::Transform>(yard.crates[12])->position.x += 0.02f;
            yard.world.advance_tick();
            JAGE_CHECK(renderer.render_to_image(yard.world, s, img, error));
            const std::vector<MovingLevel> ml = moving_levels(renderer);
            if (ml.size() < 2) continue;
            inner += ml[0].drawn ? 1u : 0u;
            apart_ages += ml[0].layered && ml[1].layered && ml[0].drawn != ml[1].drawn ? 1u : 0u;
        }
        JAGE_CHECK(fresh_image(renderer, yard, s, ref));
        equal += img == ref ? 1u : 0u;
    }
    std::printf("    low (shadows.sun_update %u), crate in the blend at %.2f m: level 0's moving tile drew in %u of 11 frames, levels 0 and 1 apart in %u; %u of 2 runs equal to the uncached frame\n", s.sun_shadow_update,
                static_cast<double>(band), inner, apart_ages, equal);
    JAGE_CHECK(s.sun_shadow_update > 2 && inner == 11 && apart_ages == 0 && equal == 2);
}

namespace {
void turn_sun(Yard& yard, float yaw) {
    yard.world.get<jage::scene::Transform>(yard.sun)->rotation = rn::quat_from_euler_degrees(-40, yaw, 0);
    yard.world.advance_tick();
}
jage::schema::Vec3 unit(const jage::schema::Vec3& v) {
    const float l = std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z);
    return {v.x / l, v.y / l, v.z / l};
}
float sine_between(const jage::schema::Vec3& a, const jage::schema::Vec3& b) {
    const jage::schema::Vec3 c{a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
    return std::sqrt(c.x * c.x + c.y * c.y + c.z * c.z);
}
}  // namespace

// A sun turning 0.01 degrees of heading a frame over a still camera: every level draws with one direction, and all redraw together once the light turns past
// the threshold, so each frame equals within 1/255 the uncached frame drawn with the sun where the levels last took its direction, in the blends and everywhere.
JAGE_TEST(shadows, a_turning_sun_keeps_one_direction_for_all_its_levels_and_matches_the_uncached_frame_at_that_direction) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    Yard yard(renderer);
    std::string error;
    std::vector<std::uint8_t> img, ref;
    // first the cached frames alone: one direction per frame, the turns counted
    std::uint32_t turns = 0, split = 0, together = 0, frames = 0;
    float taken = 30;
    for (int f = 0; f < 48; ++f) {
        const float yaw = 30 + 0.01f * static_cast<float>(f);
        turn_sun(yard, yaw);
        JAGE_CHECK(renderer.render_to_image(yard.world, yard_settings(), img, error));
        if (f == 0) continue;
        if (renderer.stats().sun_shadow_turns > 0) taken = yaw;
        ++frames;
        const std::vector<rn::ShadowView>& vs = renderer.shadow_views();
        const jage::schema::Vec3 k = vs.front().forward;
        for (const rn::ShadowView& v : vs) split += v.kind == 0 && (v.forward.x != k.x || v.forward.y != k.y || v.forward.z != k.z) ? 1u : 0u;
        const std::uint32_t t = renderer.stats().sun_shadow_turns;
        turns += t;
        together += t > 0 && levels_drawn(renderer) == levels(renderer) ? 1u : 0u;
    }
    // then each frame against the uncached frame at the heading the levels took
    int largest = 0;
    for (int f = 0; f < 24; ++f) {
        const float yaw = 30.48f + 0.01f * static_cast<float>(f);
        turn_sun(yard, yaw);
        JAGE_CHECK(renderer.render_to_image(yard.world, yard_settings(), img, error));
        if (renderer.stats().sun_shadow_turns > 0) taken = yaw;
        turn_sun(yard, taken);
        JAGE_CHECK(uncached_image(renderer, yard, ref));
        for (std::size_t i = 0; i < img.size() && i < ref.size(); ++i) largest = std::max(largest, std::abs(static_cast<int>(img[i]) - static_cast<int>(ref[i])));
    }
    std::printf("    %u frames turning 0.01 degrees of heading: %u turns past the threshold, all levels drawn in %u of them, %u levels off the light's one direction; against the uncached frame at the heading taken, the largest difference %d/255\n",
                frames, turns, together, split, largest);
    JAGE_CHECK(turns >= 2 && turns < frames && together == turns && split == 0 && largest <= 1);
}

namespace {
// A 10 m pole standing on the yard's floor behind the camera while the sun turns 0.01 degrees a frame: per level frame the largest displacement in texels of
// the pole's shadow on the floor inside the level's sphere (the turn since the levels' direction times the distance along the light)
struct PoleTurn { std::uint32_t turns = 0, frames = 0, checked = 0, over = 0; double worst = 0, reach = 0; };
PoleTurn pole_turn(rn::Renderer& renderer, Yard& yard, const jage::schema::Vec3& offset = {}) {
    const jage::schema::Vec3 base{4 + offset.x, offset.y, 12 + offset.z};
    (void)yard.box(renderer, {base.x, 5, base.z}, {0.3f, 10, 0.3f});
    yard.world.advance_tick();
    std::string error;
    std::vector<std::uint8_t> img;
    PoleTurn r;
    for (int f = 0; f < 96; ++f) {
        turn_sun(yard, 30 + 0.01f * static_cast<float>(f));
        JAGE_CHECK(renderer.render_to_image(yard.world, yard_settings(), img, error));
        if (f == 0) continue;
        ++r.frames;
        r.turns += renderer.stats().sun_shadow_turns;
        const jage::schema::Vec3 light = unit(renderer.lights().front().direction);
        const jage::schema::Vec3 o = renderer.render_origin();
        for (const rn::ShadowView& v : renderer.shadow_views()) {
            if (v.kind != 0 || v.layer == 2 || v.strip) continue;
            // the highest point of the pole whose shadow falls on the floor inside the level's sphere, and its distance along the light
            float along = 0;
            for (int i = 0; i <= 500; ++i) {
                const float h = 0.02f * static_cast<float>(i), t = h / std::fabs(light.y);
                const float dx = base.x + light.x * t - o.x - v.sphere_centre.x, dz = base.z + light.z * t - o.z - v.sphere_centre.z, dy = base.y - o.y - v.sphere_centre.y;
                if (dx * dx + dy * dy + dz * dz < v.sphere_radius * v.sphere_radius) along = t;
            }
            if (along <= 0) continue;
            r.reach = std::max(r.reach, static_cast<double>(along));
            ++r.checked;
            const double moved = static_cast<double>(sine_between(light, v.forward)) * static_cast<double>(along) / static_cast<double>(v.texel_world);
            r.worst = std::max(r.worst, moved);
            r.over += moved > 0.5 * 1.0001 ? 1u : 0u;
        }
    }
    std::printf("    %u frames turning: %u turns past the threshold; %u level frames with the pole's shadow, from up to %.2f m along the light; the largest displacement %.3f texels, %u over half a texel\n",
                r.frames, r.turns, r.checked, r.reach, r.worst, r.over);
    return r;
}
// One draw of a flat floor at its own vertices for every camera: a receiver that is no instance and casts nothing.
struct ProceduralFloor final : rn::ProceduralSource {
    rn::ProceduralDraw draw;
    void collect(rn::Renderer&, const rn::ProceduralView&, std::vector<rn::ProceduralDraw>& out) override { out.push_back(draw); }
    void record(rn::Renderer&, const rn::ProceduralView&, std::vector<jage::rendergraph::ResourceUse>&) override {}
};
}  // namespace

// The pole's shadow falls on a floor that casts nothing (shadows off on its renderer) from farther along the light than level 0's radius; while the sun
// turns, the turn since the levels' direction times each level's largest such distance stays within half a texel: receivers count toward d.
JAGE_TEST(shadows, the_sun_turn_threshold_keeps_every_shadow_within_half_a_texel_of_where_the_light_casts_it) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    Yard yard(renderer);
    yard.world.get<rn::MeshRenderer>(yard.floor)->shadow_casting_mode = rn::ShadowCastingMode::Off;
    const PoleTurn r = pole_turn(renderer, yard);
    JAGE_CHECK(r.turns >= 2 && r.turns < r.frames && r.checked >= r.frames && r.reach > 8 && r.over == 0 && r.worst > 0.1);
}

// The same pole over a floor drawn by a procedural source, as the sea is: no instance, no box of its own in the scene, no caster; its draw's
// bounds count toward d, so the pole's shadow on it stays within half a texel too.
JAGE_TEST(shadows, the_sun_turn_threshold_holds_over_a_receiver_drawn_by_a_procedural_source) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    Yard yard(renderer);
    yard.world.destroy(yard.floor);
    ProceduralFloor floor;
    floor.draw.mesh = renderer.meshes().add_primitive("test/sun-cache-procedural-floor", rn::make_plane(120, 1));
    floor.draw.material = yard.material;
    floor.draw.bounds_min = {-60, 0, -60};
    floor.draw.bounds_max = {60, 0, 60};
    renderer.add_procedural_source(&floor);
    const PoleTurn r = pole_turn(renderer, yard);
    const std::uint32_t drawn = renderer.procedural_draws();
    renderer.remove_procedural_source(&floor);
    std::printf("    the floor drawn by the procedural source in the last frame: %u draw\n", drawn);
    JAGE_CHECK(drawn == 1 && r.turns >= 2 && r.turns < r.frames && r.checked >= r.frames && r.reach > 8 && r.over == 0 && r.worst > 0.1);
}

// Two worlds whose suns have the same entity id, the second's turned less than the threshold from the first's: the second world's first frame draws
// its levels with its own sun's direction, not the one the first world's levels kept.
JAGE_TEST(shadows, a_sun_of_another_world_with_the_same_entity_id_draws_with_its_own_direction) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    std::string error;
    std::vector<std::uint8_t> img;
    Yard first(renderer);
    turn_sun(first, 30);
    for (int f = 0; f < 3; ++f) JAGE_CHECK(renderer.render_to_image(first.world, yard_settings(), img, error));
    const jage::schema::Vec3 kept = renderer.shadow_views().front().forward;
    Yard second(renderer);
    turn_sun(second, 30.002f);
    JAGE_CHECK(renderer.render_to_image(second.world, yard_settings(), img, error));
    const jage::schema::Vec3 light = unit(renderer.lights().front().direction);
    float off = 0;
    std::uint32_t n = 0;
    for (const rn::ShadowView& v : renderer.shadow_views()) {
        if (v.kind != 0) continue;
        ++n;
        off = std::max(off, sine_between(light, v.forward));
    }
    const float apart = sine_between(light, kept);
    std::printf("    the same sun entity id in both worlds: %s; the suns %.2e apart (sine); the second world's %u level views off its sun by at most %.2e\n", first.sun.id() == second.sun.id() ? "yes" : "no",
                static_cast<double>(apart), n, static_cast<double>(off));
    JAGE_CHECK(first.sun.id() == second.sun.id() && apart > 1e-5f && n >= 2 && off < 1e-6f);
}

namespace {
// The low tier's yard seen from (2, 3, 18) along -z with a small crate beside the camera keeping every level's moving tile, and a crate whose distance from
// the camera is `dist`, on the line x = 2 between the yard's columns.
struct BlendLeaveYard {
    Yard yard;
    rn::RenderSettings s;
    jage::ecs::Entity keeper, crate;
    std::string error;
    std::vector<std::uint8_t> img;
    int frame = 0;
    bool keeping = true;
    static constexpr float kEyeZ = 18, kEyeY = 3, kX = 2;
    static float z_at(float dist) { return kEyeZ - std::sqrt(std::max(dist * dist - (kEyeY - 0.5f) * (kEyeY - 0.5f), 0.0f)); }
    BlendLeaveYard(rn::Renderer& renderer, float dist, float aim) : yard(renderer), s(yard_settings()) {
        s.sun_shadow_update = tier_update("low");
        yard.world.get<jage::scene::Transform>(yard.camera)->position = {kX, kEyeY, kEyeZ};
        yard.look(0, -std::atan2(kEyeY - 0.5f, kEyeZ - z_at(aim)) * 57.29578f);
        keeper = yard.box(renderer, {kX, 0.3f, kEyeZ - 1.5f}, {0.4f, 0.6f, 0.4f});
        crate = yard.box(renderer, {kX, 0.5f, z_at(dist)}, {1, 1, 1});
        yard.world.advance_tick();
    }
    // one frame with the keeper nudged; the crate nudged when `wobble`, else set to `dist` when that is positive
    bool step(rn::Renderer& renderer, bool wobble, float dist) {
        if (keeping) nudge(yard, keeper, frame);
        jage::schema::Vec3& p = yard.world.get<jage::scene::Transform>(crate)->position;
        if (wobble) p.x += frame % 2 == 0 ? 0.01f : -0.01f;
        else if (dist > 0) p.z = z_at(dist);
        ++frame;
        yard.world.advance_tick();
        return renderer.render_to_image(yard.world, s, img, error);
    }
    // one frame with the crate set to `at`
    bool step_to(rn::Renderer& renderer, const jage::schema::Vec3& at) {
        if (keeping) nudge(yard, keeper, frame);
        yard.world.get<jage::scene::Transform>(crate)->position = at;
        ++frame;
        yard.world.advance_tick();
        return renderer.render_to_image(yard.world, s, img, error);
    }
};
}  // namespace

// The low tier, a moving crate in the blend from level 1 into level 2 (every 2nd and 4th frame), then from level 2 into level 3 (4th and 8th), jumps out of it
// inward or outward at every phase of the outer level's interval and stops: the outer moving tile draws with the inner one once more, so no old shadow stays.
JAGE_TEST(shadows, a_moving_crate_that_leaves_the_blend_leaves_no_old_shadow_in_it_at_the_low_tier) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    // the levels' radii and blend ends seen from there
    std::vector<float> radius, blend;
    {
        BlendLeaveYard probe(renderer, 10, 10);
        JAGE_CHECK(probe.step(renderer, false, 0));
        for (const rn::ShadowView& v : renderer.shadow_views()) if (v.kind == 0 && v.layer != 2 && !v.strip) { radius.push_back(v.sphere_radius); blend.push_back(v.blend_end); }
    }
    JAGE_CHECK(radius.size() == 4);
    if (radius.size() != 4) return;
    bool all = true;
    for (const std::size_t k : {std::size_t{1}, std::size_t{2}}) {
        const std::uint32_t inner = std::max(1u, tier_update("low") >> (3 - static_cast<std::uint32_t>(k))), outer = inner * 2;
        const float r0 = 0.87f * radius[k], r1 = blend[k], mid = (r0 + r1) / 2;
        for (const float to : {r0 - 8, r1 + 4}) {
            std::uint32_t equal = 0, runs = 0, phases = 0;
            for (std::uint32_t phase = 0; phase < outer; ++phase) {
                BlendLeaveYard y(renderer, mid, mid);
                // the keeper alone: the frames the outer level's moving tile draws by its interval
                int last = -1;
                for (int f = 0; f < 12; ++f) {
                    JAGE_CHECK(y.step(renderer, false, 0));
                    const std::vector<MovingLevel> ml = moving_levels(renderer);
                    if (f >= 3 && ml.size() > k + 1 && ml[k + 1].drawn) last = y.frame;
                }
                JAGE_CHECK(last >= 0);
                // the crate moves in the blend long enough for both tiles to hold it there, then jumps out at the phase
                int wobble = static_cast<int>(outer) + 2;
                while ((y.frame + wobble + 1 - last) % static_cast<int>(outer) != static_cast<int>(phase)) ++wobble;
                for (int f = 0; f < wobble; ++f) JAGE_CHECK(y.step(renderer, true, 0));
                JAGE_CHECK(y.step(renderer, false, to));
                phases += static_cast<std::uint32_t>((y.frame - last) % static_cast<int>(outer)) == phase ? 1u : 0u;
                // standing: compared once the inner level's moving tile has drawn since the jump
                for (std::uint32_t f = 1; f < inner; ++f) JAGE_CHECK(y.step(renderer, false, 0));
                std::vector<std::uint8_t> ref;
                JAGE_CHECK(fresh_image(renderer, y.yard, y.s, ref));
                equal += y.img == ref ? 1u : 0u;
                ++runs;
            }
            std::printf("    levels %zu and %zu (every %u and %u frames), blend %.2f to %.2f m: the crate jumps from %.2f to %.2f m at %u of %u phases; equal to the uncached frame in %u of %u runs\n", k, k + 1,
                        inner, outer, static_cast<double>(r0), static_cast<double>(r1), static_cast<double>(mid), static_cast<double>(to), phases, outer, equal, runs);
            all = all && phases == outer && equal == runs;
        }
    }
    JAGE_CHECK(all);
}

// The low tier: an indirect caster inside level 1, then level 2, replaced in one frame by another at its index in the frame's list, at four phases of the
// level's interval: the level's moving tile draws in that frame, so the first one's shadow is gone and the second's is there.
JAGE_TEST(shadows, an_indirect_caster_replaced_by_another_at_its_index_is_gone_in_that_frame) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    namespace sg = jage::shadergraph;
    const sg::Graph g = sg::new_graph("sun-cache-test/lit", sg::TargetMaterial::Lit);
    jage::core::json::Value material = sg::default_material(g, "sun-cache-test/lit", "lit");
    material.set("textures", jage::core::json::Value(jage::core::json::Object{}));
    std::vector<std::string> issues;
    const rn::MaterialTextureLoader none;
    const std::uint32_t graph = rn::add_graph_material(renderer.materials(), renderer.textures(), "sun-cache-test/lit", g, "sun-cache-test/lit", material, none, sg::GenerateOptions{}, issues);
    JAGE_CHECK(issues.empty() && graph != 0xFFFFFFFFu);
    const std::uint64_t buffer = renderer.create_draw_buffer("sun-cache-indirect", 1, 16);
    JAGE_CHECK(buffer != 0);
    bool all = true;
    for (const std::size_t level : {std::size_t{1}, std::size_t{2}}) {
        std::uint32_t equal = 0, drawn = 0, runs = 0;
        for (int offset = 0; offset < 4; ++offset) {
            IntervalYard y(renderer, level);
            JAGE_CHECK(y.target < y.yard.crates.size());
            if (y.target >= y.yard.crates.size()) return;
            renderer.bind_mesh(579301, y.yard.cube);
            renderer.bind_material(579302, graph);
            const jage::schema::Vec3 at = y.yard.world.get_read<jage::scene::Transform>(y.yard.crates[y.target])->position;
            // two places between the yard's columns, the second between its rows too
            const auto queue = [&](float dz) {
                const jage::schema::Vec3 c{at.x + 2, 0.5f, at.z + dz};
                rn::DrawParams p;
                p.mesh = 579301; p.material = 579302;
                p.has_bounds = true;
                p.bounds_min = {c.x - 0.25f, 0, c.z - 0.25f}; p.bounds_max = {c.x + 0.25f, 1, c.z + 0.25f};
                const rn::IndirectCommand command{0, 1, 0, 0, 0};
                return renderer.draw_mesh_indirect(p, buffer, std::span<const rn::IndirectCommand>(&command, 1), rn::Mat4::trs(c, {}, {0.5f, 1.0f, 0.5f}));
            };
            for (int f = 0; f < 9 + offset; ++f) { JAGE_CHECK(queue(0)); JAGE_CHECK(y.step(renderer, 0)); }
            JAGE_CHECK(queue(2.5f));
            JAGE_CHECK(y.step(renderer, 0));
            const std::vector<MovingLevel> ml = moving_levels(renderer);
            drawn += ml.size() > level && ml[level].drawn ? 1u : 0u;
            std::vector<std::uint8_t> ref;
            JAGE_CHECK(queue(2.5f));
            JAGE_CHECK(fresh_image(renderer, y.yard, y.s, ref));
            equal += y.img == ref ? 1u : 0u;
            ++runs;
        }
        std::printf("    level %zu (interval %u): %u runs; the level's moving tile drew in the replacing frame in %u, equal to the uncached frame in %u\n", level,
                    std::max(1u, tier_update("low") >> (3 - static_cast<std::uint32_t>(level))), runs, drawn, equal);
        all = all && runs == 4 && drawn == 4 && equal == 4;
    }
    JAGE_CHECK(renderer.destroy_draw_buffer(buffer));
    JAGE_CHECK(all);
}


// The procedural floor under the pole 100 km out (the render origin there): its bounds count toward d relative to the render origin, as the instances do.
JAGE_TEST(shadows, the_sun_turn_threshold_holds_over_a_procedural_receiver_far_from_the_world_origin) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    Yard yard(renderer);
    yard.world.destroy(yard.floor);
    const jage::schema::Vec3 out{102400, 0, 102400};
    for (const jage::ecs::Entity e : yard.crates) { jage::schema::Vec3& p = yard.world.get<jage::scene::Transform>(e)->position; p.x += out.x; p.z += out.z; }
    jage::schema::Vec3& eye = yard.world.get<jage::scene::Transform>(yard.camera)->position;
    eye.x += out.x; eye.z += out.z;
    ProceduralFloor floor;
    floor.draw.mesh = renderer.meshes().add_primitive("test/sun-cache-procedural-floor", rn::make_plane(120, 1));
    floor.draw.material = yard.material;
    floor.draw.relative = true;  // its vertices around the render origin, which the camera's place puts at `out`
    floor.draw.bounds_min = {out.x - 60, 0, out.z - 60};
    floor.draw.bounds_max = {out.x + 60, 0, out.z + 60};
    renderer.add_procedural_source(&floor);
    const PoleTurn r = pole_turn(renderer, yard, out);
    const jage::schema::Vec3 origin = renderer.render_origin();
    renderer.remove_procedural_source(&floor);
    std::printf("    the render origin %.0f, %.0f, %.0f\n", static_cast<double>(origin.x), static_cast<double>(origin.y), static_cast<double>(origin.z));
    JAGE_CHECK(origin.x == out.x && origin.z == out.z && r.turns >= 2 && r.turns < r.frames && r.checked >= r.frames && r.reach > 8 && r.over == 0 && r.worst > 0.1);
}

// The low tier: a crate moving in the blend from level 1 into level 2 while shadows.sun_update is 1, switched to 8 in the frame before it jumps out inward or
// outward, at the 4 phases of level 2's interval: the pair keeps drawing together until it drew with the band looked at, so no old shadow stays in the blend.
JAGE_TEST(shadows, a_switch_from_update_1_to_intervals_leaves_no_old_shadow_in_the_blend) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    std::vector<float> radius, blend;
    {
        BlendLeaveYard probe(renderer, 10, 10);
        JAGE_CHECK(probe.step(renderer, false, 0));
        for (const rn::ShadowView& v : renderer.shadow_views()) if (v.kind == 0 && v.layer != 2 && !v.strip) { radius.push_back(v.sphere_radius); blend.push_back(v.blend_end); }
    }
    JAGE_CHECK(radius.size() == 4);
    if (radius.size() != 4) return;
    const float r0 = 0.87f * radius[1], r1 = blend[1], mid = (r0 + r1) / 2;
    bool all = true;
    for (const float to : {r0 - 8, r1 + 4}) {
        std::uint32_t equal = 0, runs = 0;
        for (int phase = 0; phase < 4; ++phase) {
            BlendLeaveYard y(renderer, mid, mid);
            int last = -1;
            for (int f = 0; f < 12; ++f) {
                JAGE_CHECK(y.step(renderer, false, 0));
                const std::vector<MovingLevel> ml = moving_levels(renderer);
                if (f >= 3 && ml.size() > 2 && ml[2].drawn) last = y.frame;
            }
            JAGE_CHECK(last >= 0);
            // every moving tile every frame while the crate moves in the blend, then the switch in the frame before the jump
            y.s.sun_shadow_update = 1;
            int wobble = 3;
            while ((y.frame + wobble + 1 - last) % 4 != phase) ++wobble;
            for (int f = 0; f < wobble; ++f) JAGE_CHECK(y.step(renderer, true, 0));
            y.s.sun_shadow_update = tier_update("low");
            JAGE_CHECK(y.step(renderer, true, 0));
            JAGE_CHECK(y.step(renderer, false, to));
            JAGE_CHECK(y.step(renderer, false, 0));
            std::vector<std::uint8_t> ref;
            JAGE_CHECK(fresh_image(renderer, y.yard, y.s, ref));
            equal += y.img == ref ? 1u : 0u;
            ++runs;
        }
        std::printf("    the crate jumps from %.2f to %.2f m the frame after the switch from 1 to %u: equal to the uncached frame in %u of %u runs\n", static_cast<double>(mid), static_cast<double>(to), tier_update("low"), equal, runs);
        all = all && equal == runs;
    }
    JAGE_CHECK(all);
}

// The low tier, no other moving caster: a crate moving in the blend from level 1 into level 2 jumps aside, out of level 1's reach into level 2, at the 4 phases
// of level 2's interval; level 1 loses its moving tile and level 2's draws in that frame, so its old shadow in the blend is gone at once.
JAGE_TEST(shadows, a_crate_that_leaves_the_inner_level_from_the_blend_draws_the_outer_moving_tile_in_that_frame) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    std::vector<float> radius, blend;
    {
        BlendLeaveYard probe(renderer, 10, 10);
        JAGE_CHECK(probe.step(renderer, false, 0));
        for (const rn::ShadowView& v : renderer.shadow_views()) if (v.kind == 0 && v.layer != 2 && !v.strip) { radius.push_back(v.sphere_radius); blend.push_back(v.blend_end); }
    }
    JAGE_CHECK(radius.size() == 4);
    if (radius.size() != 4) return;
    const float mid = (0.87f * radius[1] + blend[1]) / 2;
    // 25 m aside and 10 m ahead of the camera: across the light from level 1's square, inside level 2 before its blend
    const jage::schema::Vec3 aside{BlendLeaveYard::kX + 25, 0.5f, BlendLeaveYard::kEyeZ - 10};
    const float to = std::sqrt(25.0f * 25.0f + 10.0f * 10.0f + (BlendLeaveYard::kEyeY - 0.5f) * (BlendLeaveYard::kEyeY - 0.5f));
    std::uint32_t equal = 0, runs = 0, lost = 0, drawn = 0;
    for (int phase = 0; phase < 4; ++phase) {
        BlendLeaveYard y(renderer, mid, mid);
        int last = -1;
        for (int f = 0; f < 12; ++f) {
            JAGE_CHECK(y.step(renderer, false, 0));
            const std::vector<MovingLevel> ml = moving_levels(renderer);
            if (f >= 3 && ml.size() > 2 && ml[2].drawn) last = y.frame;
        }
        JAGE_CHECK(last >= 0);
        y.yard.world.destroy(y.keeper);
        y.keeping = false;
        int wobble = 6;
        while ((y.frame + wobble + 1 - last) % 4 != phase) ++wobble;
        for (int f = 0; f < wobble; ++f) JAGE_CHECK(y.step(renderer, true, 0));
        JAGE_CHECK(y.step_to(renderer, aside));
        const std::vector<MovingLevel> ml = moving_levels(renderer);
        lost += ml.size() > 2 && !ml[1].layered && ml[2].layered ? 1u : 0u;
        drawn += ml.size() > 2 && ml[2].drawn ? 1u : 0u;
        std::vector<std::uint8_t> ref;
        JAGE_CHECK(fresh_image(renderer, y.yard, y.s, ref));
        equal += y.img == ref ? 1u : 0u;
        ++runs;
    }
    std::printf("    the crate jumps from %.2f to %.2f m: level 1 without and level 2 with a moving tile in %u of %u runs, level 2's drawn in %u; equal to the uncached frame in %u\n", static_cast<double>(mid), static_cast<double>(to), lost, runs, drawn, equal);
    JAGE_CHECK(runs == 4 && lost == 4 && drawn == 4 && equal == 4 && to < 0.87f * radius[2] - 2);
}

// The low tier: a drawn caster (draw_mesh, always moving) appears inside level 1, then level 2, whose moving tile a crate beside the camera keeps, at four
// phases of the interval: the level's moving tile draws in that frame, so the new caster casts at once.
JAGE_TEST(shadows, a_caster_that_appears_already_moving_casts_in_that_frame_at_intervals_2_and_4) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    bool all = true;
    for (const std::size_t level : {std::size_t{1}, std::size_t{2}}) {
        std::uint32_t equal = 0, drawn = 0, runs = 0;
        for (int offset = 0; offset < 4; ++offset) {
            IntervalYard y(renderer, level);
            JAGE_CHECK(y.target < y.yard.crates.size());
            if (y.target >= y.yard.crates.size()) return;
            renderer.bind_mesh(579311, y.yard.cube);
            renderer.bind_material(579312, y.yard.material);
            const jage::schema::Vec3 at = y.yard.world.get_read<jage::scene::Transform>(y.yard.crates[y.target])->position;
            rn::DrawParams p;
            p.mesh = 579311; p.material = 579312;
            const rn::Mat4 world = rn::Mat4::trs({at.x + 2, 0.5f, at.z}, {}, {0.5f, 1.0f, 0.5f});
            for (int f = 0; f < 9 + offset; ++f) JAGE_CHECK(y.step(renderer, 0));
            renderer.draw_mesh(p, world);
            JAGE_CHECK(y.step(renderer, 0));
            const std::vector<MovingLevel> ml = moving_levels(renderer);
            drawn += ml.size() > level && ml[level].drawn ? 1u : 0u;
            std::vector<std::uint8_t> ref;
            renderer.draw_mesh(p, world);
            JAGE_CHECK(fresh_image(renderer, y.yard, y.s, ref));
            equal += y.img == ref ? 1u : 0u;
            ++runs;
        }
        std::printf("    level %zu (interval %u): %u runs; the level's moving tile drew in the frame the caster appeared in %u, equal to the uncached frame in %u\n", level,
                    std::max(1u, tier_update("low") >> (3 - static_cast<std::uint32_t>(level))), runs, drawn, equal);
        all = all && runs == 4 && drawn == 4 && equal == 4;
    }
    JAGE_CHECK(all);
}

namespace {
std::uint32_t srgb_code(const float rgb[3]) {
    std::uint32_t c = 0;
    for (int i = 0; i < 3; ++i) {
        const float v = std::clamp(rgb[i], 0.0f, 1.0f);
        const float e = v <= 0.0031308f ? 12.92f * v : 1.055f * std::pow(v, 1.0f / 2.4f) - 0.055f;
        c = c << 8 | static_cast<std::uint32_t>(e * 255.0f + 0.5f);
    }
    return c;
}
// pixels within 2 levels of an sRGB colour
std::size_t pixels_of(const std::vector<std::uint8_t>& img, std::uint32_t colour) {
    std::size_t n = 0;
    for (std::size_t i = 0; i + 3 < img.size(); i += 4) {
        bool near = true;
        for (int k = 0; k < 3; ++k) near = near && std::abs(static_cast<int>(img[i + static_cast<std::size_t>(k)]) - static_cast<int>((colour >> (16 - 8 * k)) & 255u)) <= 2;
        n += near ? 1u : 0u;
    }
    return n;
}
}  // namespace

// Debug view 22 colours each sun level by what its static tile did this frame (drawn, scrolled, kept), each level darker than the one inside it, and stripes a level's moving tile.
JAGE_TEST(shadows, the_sun_cache_debug_view_colours_each_level_by_what_its_tiles_did_this_frame) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    Yard yard(renderer);
    rn::RenderSettings s = yard_settings();
    s.debug_view = rn::kSunCacheDebugView;
    s.post = false;
    std::string error;
    std::vector<std::uint8_t> img;
    const rn::SunLevelDraw draws[3] = {rn::SunLevelDraw::Kept, rn::SunLevelDraw::Drawn, rn::SunLevelDraw::Scrolled};
    const char* names[3] = {"kept", "drawn", "scrolled"};
    std::set<std::uint32_t> colours;
    // per level the pixels in its state's colour, and the pixels of that level in another state's colour (0 wanted)
    const auto check = [&](const char* frame, std::size_t& shown, std::size_t& wrong) {
        const rn::SunShadowState st = renderer.sun_shadow_state();
        JAGE_CHECK(st.suns.size() == 1);
        if (st.suns.size() != 1) return;
        std::string line;
        for (std::uint32_t k = 0; k < st.suns[0].levels.size(); ++k) {
            const rn::SunShadowLevelState& l = st.suns[0].levels[k];
            for (int i = 0; i < 3; ++i) {
                float rgb[3];
                rn::sun_cache_level_colour(draws[i], k, rgb);
                colours.insert(srgb_code(rgb));
                const std::size_t n = pixels_of(img, srgb_code(rgb));
                if (draws[i] == l.draw) { shown += n; line += " level " + std::to_string(k) + " " + names[i] + " " + std::to_string(n); }
                else wrong += n;
            }
        }
        std::printf("    %s:%s, %zu pixels in another state's colour\n", frame, line.c_str(), wrong);
    };
    // the first frame draws every level
    JAGE_CHECK(renderer.render_to_image(yard.world, s, img, error));
    std::size_t shown = 0, wrong = 0;
    check("frame 1", shown, wrong);
    const rn::SunShadowState first = renderer.sun_shadow_state();
    JAGE_CHECK(!first.suns.empty() && first.suns[0].levels.size() == 4 && first.drawn == 4 && shown > 20000 && wrong == 0);
    for (const rn::SunShadowLevelState& l : first.suns.empty() ? std::vector<rn::SunShadowLevelState>{} : first.suns[0].levels) JAGE_CHECK(l.draw == rn::SunLevelDraw::Drawn && !l.moving);
    // still: every level kept
    JAGE_CHECK(renderer.render_to_image(yard.world, s, img, error));
    shown = wrong = 0;
    check("frame 2, still", shown, wrong);
    JAGE_CHECK(renderer.sun_shadow_state().kept == 4 && shown > 20000 && wrong == 0);
    // a step across the light of two of level 0's texels: the levels it crosses scroll, the others keep
    jage::scene::Transform* eye = yard.world.get<jage::scene::Transform>(yard.camera);
    eye->position.x += 2.2f * first.suns[0].levels[0].texel;
    yard.world.advance_tick();
    JAGE_CHECK(renderer.render_to_image(yard.world, s, img, error));
    shown = wrong = 0;
    check("frame 3, a step", shown, wrong);
    const rn::SunShadowState step = renderer.sun_shadow_state();
    JAGE_CHECK(step.scrolled > 0 && step.kept > 0 && step.scrolled + step.kept == 4 && step.drawn == 0 && shown > 20000 && wrong == 0);
    // a crate moving: its levels' moving tiles draw, magenta stripes over them
    std::size_t stripes = 0;
    float magenta[3];
    rn::sun_cache_moving_colour(true, magenta);
    for (int f = 0; f < 3; ++f) {
        yard.world.get<jage::scene::Transform>(yard.crates[2])->position.x += 0.05f;
        yard.world.advance_tick();
        JAGE_CHECK(renderer.render_to_image(yard.world, s, img, error));
    }
    stripes = pixels_of(img, srgb_code(magenta));
    const rn::SunShadowState moving = renderer.sun_shadow_state();
    std::uint32_t layered = 0;
    for (const rn::SunShadowLevelState& l : moving.suns.empty() ? std::vector<rn::SunShadowLevelState>{} : moving.suns[0].levels) layered += l.moving && l.moving_drawn ? 1u : 0u;
    std::printf("    a crate moving: %u levels with a moving tile drawn, %zu magenta pixels; %zu colours over the four levels\n", layered, stripes, colours.size());
    JAGE_CHECK(layered == 4 && layered == check_drawn_levels(renderer) && moving.moving == moving_drawn(renderer) && stripes > 2000);
    JAGE_CHECK(colours.size() == 12);
    // low's interval of 8: a level whose moving tile kept its depths shows the stripes at 40 percent, a level whose tile drew them in full
    float dim[3];
    rn::sun_cache_moving_colour(false, dim);
    s.sun_shadow_update = 8;
    std::size_t kept_frames = 0;
    for (int f = 0; f < 4; ++f) {
        yard.world.get<jage::scene::Transform>(yard.crates[2])->position.x += 0.05f;
        yard.world.advance_tick();
        JAGE_CHECK(renderer.render_to_image(yard.world, s, img, error));
        const rn::SunShadowState low = renderer.sun_shadow_state();
        std::string line;
        for (const rn::SunShadowLevelState& l : low.suns.empty() ? std::vector<rn::SunShadowLevelState>{} : low.suns[0].levels) line += std::string(" ") + (l.moving ? (l.moving_drawn ? "drawn" : "kept") : "none");
        const std::size_t full = pixels_of(img, srgb_code(magenta)), faint = pixels_of(img, srgb_code(dim));
        std::printf("    update 8, frame %d: moving tiles%s; %zu pixels in full magenta, %zu at 40 percent\n", f, line.c_str(), full, faint);
        // the stripes cover what they covered at update 1, give or take the crate's step
        JAGE_CHECK(low.moving + low.moving_kept == 4 && full + faint + stripes / 100 > stripes && full + faint < stripes + stripes / 100);
        if (low.moving_kept == 0) JAGE_CHECK(faint == 0);
        else { ++kept_frames; JAGE_CHECK(faint > 1000 && full + 1000 < stripes); }
    }
    JAGE_CHECK(kept_frames > 0);
}

namespace {
// The counts of a frame as the renderer's stats give them, and each level's state read off the shadow views.
std::string stats_counts(const rn::Renderer& r) {
    const rn::RenderStats& st = r.stats();
    std::string levels;
    for (const rn::ShadowView& v : r.shadow_views())
        if (v.kind == 0 && v.layer != 2 && !v.strip) levels += std::string(levels.empty() ? "" : " ") + (v.render ? "drawn" : v.scroll ? "scrolled" : "kept");
    return std::to_string(st.sun_shadow_views_rendered) + " " + std::to_string(st.sun_shadow_views_cached - st.sun_shadow_views_scrolled) + " " + std::to_string(st.sun_shadow_views_scrolled) + " " +
           std::to_string(st.sun_shadow_views_moving) + " " + std::to_string(st.sun_shadow_views_moving_kept) + " " + std::to_string(st.sun_shadow_strips) + " " + std::to_string(st.sun_shadow_rects) + " " + std::to_string(st.sun_shadow_picks) + " " + std::to_string(st.sun_shadow_draws) + " " +
           std::to_string(st.sun_shadow_texels_rendered) + " " + std::to_string(st.sun_shadow_turns) + " | " + levels;
}
std::string report_counts(const jage::core::json::Value& f) {
    const auto n = [&](const char* k) { const jage::core::json::Value* v = f.find(k); return v != nullptr && v->is_number() ? std::to_string(v->as_int()) : std::string("?"); };
    std::string levels;
    if (const jage::core::json::Value* l = f.find("levels"); l != nullptr && l->type() == jage::core::json::Type::Array)
        for (const jage::core::json::Value& e : l->as_array()) levels += (levels.empty() ? "" : " ") + e.as_string();
    return n("levels_drawn") + " " + n("levels_kept") + " " + n("levels_scrolled") + " " + n("moving_drawn") + " " + n("moving_kept") + " " + n("strips") + " " + n("rects") + " " + n("picks") + " " + n("casters") + " " + n("texels") + " " + n("turns") + " | " + levels;
}
}  // namespace

// `jage shadow cache still` reports per frame what the renderer's stats count, for the test scene walking and with a crate moving; measure and cost print their rows.
JAGE_TEST(cli, shadow_cache_still_counts_what_the_stats_count_and_measure_prints_every_row) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    // a renderer of its own, as the command starts with one
    rn::Renderer renderer(*d.device);
    std::string init_error;
    JAGE_CHECK(renderer.init(init_error));
    const jage::test::TempDir dir("shadow-cache-cli");
    jage::platform::ProcessResult res;
    for (const char* mode : {"--walk", "--move"}) {
        const std::string report = jage::platform::join(dir.path(), std::string(mode + 2) + ".json"), png = jage::platform::join(dir.path(), std::string(mode + 2) + ".png");
        const std::string_view still[] = {"shadow", "cache", "still", "--scene", "test-scene", "--tier", "high", "--size", "160x90", "--frames", "6", mode, "--debug-view", "22", "--out", png, "--report", report};
        JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, still, res) && res.stdout_text.find("frame 6: levels drawn ") != std::string::npos && jage::platform::exists(png));
        std::string text;
        jage::core::json::Value r;
        jage::core::json::ParseError perr;
        JAGE_CHECK(jage::platform::read_text(report, text) && jage::core::json::parse(text, r, perr));
        const jage::core::json::Value* frames = r.find("frames");
        JAGE_CHECK(frames != nullptr && frames->type() == jage::core::json::Type::Array && frames->as_array().size() == 6 && r.find("scene")->as_string() == "test-scene" && r.find("debug_view")->as_int() == 22);
        if (frames == nullptr || frames->type() != jage::core::json::Type::Array || frames->as_array().size() != 6) return;
        // the same frames in this process: the test scene as its quality scene builds it, its tier settings and the motion the command uses
        const rn::QualityScene qs{"test-scene", "renderer", "", nullptr};
        std::vector<std::string> mine;
        std::uint32_t moving = 0, scrolled = 0;
        const auto visit = [&](jage::ecs::World& world, const rn::RenderSettings& base) -> bool {
            rn::RenderSettings s;
            std::string error;
            if (!rn::sun_cache_settings(renderer, qs, "high", base, s, error)) return false;
            s.width = 160; s.height = 90; s.environment_amortised = true; s.debug_view = 22;
            rn::SunCacheMover mover;
            if (!rn::sun_cache_mover(world, mover) || !mover.crate.valid()) return false;
            std::vector<std::uint8_t> px;
            for (std::uint32_t k = 0; k < 6; ++k) {
                rn::sun_cache_move(world, mover, std::string_view(mode) == "--walk" ? rn::SunCacheMotion::Walk : rn::SunCacheMotion::Crate, k);
                if (!renderer.render_to_image(world, s, px, error)) return false;
                mine.push_back(stats_counts(renderer));
                moving += renderer.stats().sun_shadow_views_moving;
                scrolled += renderer.stats().sun_shadow_views_scrolled;
            }
            return true;
        };
        std::string error;
        jage::ecs::World world;
        rn::TestScene ts;
        JAGE_CHECK(rn::build_test_scene(renderer, world, ts, error) && visit(world, rn::test_scene_settings()) && mine.size() == 6);
        if (!error.empty()) std::printf("    %s\n", error.c_str());
        std::uint32_t equal = 0;
        for (std::size_t k = 0; k < mine.size() && k < 6; ++k) {
            const std::string theirs = report_counts(frames->as_array()[k]);
            equal += theirs == mine[k] ? 1u : 0u;
            if (theirs != mine[k]) std::printf("    %s frame %zu: report %s, stats %s\n", mode, k + 1, theirs.c_str(), mine[k].c_str());
        }
        std::printf("    %s: %u of 6 frames as the stats count; frame 6: %s; %u moving tiles, %u levels scrolled\n", mode, equal, mine.empty() ? "" : mine.back().c_str(), moving, scrolled);
        JAGE_CHECK(equal == 6);
        JAGE_CHECK(std::string_view(mode) == "--walk" ? scrolled > 0 : moving > 0);
    }
    const std::string_view refused[] = {"shadow", "cache", "measure", "--tier", "low"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, refused, res, 2));
    if (!d.device->capabilities().timestamps) { std::printf("    the device has no GPU timestamps: measure and cost refuse, skipped\n"); return; }
    const std::string mreport = jage::platform::join(dir.path(), "measure.json");
    const std::string_view measure[] = {"shadow", "cache", "measure", "--scenes", "test-scene", "--tiers", "low", "--size", "160x90", "--frames", "2", "--report", mreport};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, measure, res) && res.stdout_text.find("level 3 redraws a second") != std::string::npos);
    std::printf("%s", res.stdout_text.c_str());
    std::string text;
    jage::core::json::Value m;
    jage::core::json::ParseError perr;
    JAGE_CHECK(jage::platform::read_text(mreport, text) && jage::core::json::parse(text, m, perr) && m.find("rows") != nullptr);
    std::set<std::string> cases;
    if (const jage::core::json::Value* rows = m.find("rows"); rows != nullptr && rows->type() == jage::core::json::Type::Array)
        for (const jage::core::json::Value& row : rows->as_array()) {
            bool finite = true;
            const jage::core::json::Value* level3 = row.find("level3_redraws_per_second");
            JAGE_CHECK(level3 != nullptr && (row.find("levels")->as_double() > 3 ? level3->is_number() : level3->is_null()));
            for (const char* k : {"levels_drawn", "levels_kept", "levels_scrolled", "moving_drawn", "casters", "texels", "sun_gpu_ms", "sun_gpu_ms_largest", "frame_gpu_ms", "cache_cpu_ms", "cache_cpu_ms_largest", "frame_cpu_ms"}) {
                const jage::core::json::Value* v = row.find(k);
                finite = finite && v != nullptr && v->is_number() && std::isfinite(v->as_double()) && v->as_double() >= 0;
            }
            JAGE_CHECK(finite && row.find("frame_gpu_ms")->as_double() > 0 && row.find("sun_gpu_ms_largest")->as_double() >= row.find("sun_gpu_ms")->as_double());
            const double levels_n = row.find("levels")->as_double();
            JAGE_CHECK(std::fabs(row.find("levels_drawn")->as_double() + row.find("levels_kept")->as_double() + row.find("levels_scrolled")->as_double() - levels_n) < 1e-9);
            cases.insert(row.find("case")->as_string());
        }
    JAGE_CHECK(cases.size() == 3 && cases.contains("still") && cases.contains("crate moving") && cases.contains("camera walking"));
    const std::string_view cost[] = {"shadow", "cache", "cost", "--tier", "low", "--size", "160x90", "--frames", "2", "--walk"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, cost, res) && res.stdout_text.find("test-scene | low | camera walking | ") != std::string::npos);
}

// `jage shadow cache still` on hlod with the camera walking one second at the high tier: casters at rest switching their LOD and cross-fading with the camera
// redraw their rects, so level 3 draws whole only in the first frame, not in every frame.
JAGE_TEST(cli, shadow_cache_still_on_hlod_walking_draws_level_3_whole_in_far_fewer_than_every_frame) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    const jage::test::TempDir dir("shadow-cache-hlod");
    const std::string report = jage::platform::join(dir.path(), "hlod.json");
    const std::string_view still[] = {"shadow", "cache", "still", "--scene", "hlod", "--tier", "high", "--size", "960x540", "--frames", "60", "--walk", "--report", report};
    jage::platform::ProcessResult res;
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, still, res));
    std::string text;
    jage::core::json::Value r;
    jage::core::json::ParseError perr;
    JAGE_CHECK(jage::platform::read_text(report, text) && jage::core::json::parse(text, r, perr));
    const jage::core::json::Value* frames = r.find("frames");
    JAGE_CHECK(frames != nullptr && frames->type() == jage::core::json::Type::Array && frames->as_array().size() == 60);
    if (frames == nullptr || frames->type() != jage::core::json::Type::Array) return;
    std::uint32_t level3 = 0, rect_frames = 0, levels_n = 0;
    std::int64_t rects = 0;
    for (const jage::core::json::Value& f : frames->as_array()) {
        const jage::core::json::Value* l = f.find("levels");
        if (l == nullptr || l->type() != jage::core::json::Type::Array) continue;
        levels_n = std::max(levels_n, static_cast<std::uint32_t>(l->as_array().size()));
        if (l->as_array().size() > 3 && l->as_array()[3].as_string() == "drawn") ++level3;
        const std::int64_t n = f.find("rects") != nullptr ? f.find("rects")->as_int() : 0;
        rects += n;
        rect_frames += n > 0 ? 1u : 0u;
    }
    std::printf("    hlod walking 60 frames at the high tier: level 3 drawn whole in %u, %u frames with rects (%lld rects)\n", level3, rect_frames, static_cast<long long>(rects));
    JAGE_CHECK(levels_n == 4 && level3 <= 2 && rect_frames > 0);
}

// A renderer object with a shadow distance and level count of its own leaves each tier's atlas, level size, update rate and cache: a moving crate draws moving tiles below the tier's levels.
JAGE_TEST(urp, a_renderer_object_with_its_own_shadow_distance_keeps_the_tiers_cached_levels) {
    jage::core::json::Value own;
    jage::core::json::ParseError perr;
    JAGE_CHECK(jage::core::json::parse(R"({ "shadow_distance": 0, "shadow_levels": 4 })", own, perr));
    for (const char* tier : {"low", "medium", "high"}) {
        rn::RenderSettings s;
        std::vector<std::string> issues;
        rn::render_settings_from_json(rn::quality_preset(tier), s, issues);
        const rn::RenderSettings t = s;
        rn::render_settings_from_json(own, s, issues);
        std::printf("    tier %s: atlas %u (tier %u), level %u (tier %u), update %u (tier %u)\n", tier, s.shadow_atlas, t.shadow_atlas, s.shadow_level_resolution, t.shadow_level_resolution, s.sun_shadow_update, t.sun_shadow_update);
        JAGE_CHECK(s.shadow_atlas == t.shadow_atlas && s.shadow_level_resolution == t.shadow_level_resolution && s.sun_shadow_update == t.sun_shadow_update && s.sun_shadow_cache && s.shadow_levels == 4);
    }
    // the yard at the high tier under that object: the tier's levels, and a moving crate draws moving tiles below them
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    rn::RenderSettings tier, distanced;
    std::vector<std::string> issues;
    rn::render_settings_from_json(rn::quality_preset("high"), tier, issues);
    rn::render_settings_from_json(rn::quality_preset("high"), distanced, issues);
    rn::render_settings_from_json(own, distanced, issues);
    distanced.width = tier.width = 320; distanced.height = tier.height = 180;
    // the object's distance may take fewer levels: the first level's size, the atlas and the moving tiles are compared
    const auto sizes = [&](const rn::RenderSettings& s, std::uint32_t& layered, std::uint32_t& first, std::uint32_t& atlas) {
        Yard yard(renderer);
        std::vector<std::uint8_t> img;
        std::string e;
        std::string sz;
        for (int f = 0; f < 3; ++f) {
            yard.world.get<jage::scene::Transform>(yard.crates[2])->position.x += 0.05f;
            yard.world.advance_tick();
            JAGE_CHECK(renderer.render_to_image(yard.world, s, img, e));
        }
        const rn::SunShadowState st = renderer.sun_shadow_state();
        layered = st.moving;
        atlas = st.atlas;
        first = st.suns.empty() || st.suns[0].levels.empty() ? 0u : st.suns[0].levels[0].size;
        for (const rn::SunShadowLevelState& l : st.suns.empty() ? std::vector<rn::SunShadowLevelState>{} : st.suns[0].levels) sz += std::to_string(l.size) + " ";
        return sz + "in " + std::to_string(st.atlas);
    };
    std::uint32_t tier_moving = 0, distanced_moving = 0, tier_first = 0, distanced_first = 0, tier_atlas = 0, distanced_atlas = 0;
    const std::string a = sizes(tier, tier_moving, tier_first, tier_atlas), b = sizes(distanced, distanced_moving, distanced_first, distanced_atlas);
    std::printf("    high tier: levels %s, %u moving tiles; with the object: levels %s, %u moving tiles\n", a.c_str(), tier_moving, b.c_str(), distanced_moving);
    JAGE_CHECK(tier_first == 2048 && distanced_first == tier_first && distanced_atlas == tier_atlas && tier_moving > 0 && distanced_moving > 0);
}

namespace {
void fail_compile(jage::rendergraph::Graph& graph, const jage::rhi::TextureDesc& td) {
    namespace rg = jage::rendergraph;
    rg::PassDesc bad;
    bad.name = "unwritten-read-compile-failure";
    bad.reads = {rg::ResourceUse{graph.create_texture(td), rg::Access::ShaderRead}};
    bad.side_effects = true;
    bad.execute = [](rg::PassContext&) {};
    (void)graph.add_pass(std::move(bad));
    bool compiled = true;
    std::thread([&] { compiled = graph.compile(); }).join();
    JAGE_CHECK(!compiled);
}
}  // namespace

namespace {
// The yard under its sun and a spot lamp with both shadow caches on: what a frame looks at and decides, and the frame both caches off give.
struct Standing {
    rn::Renderer& r;
    Yard yard;
    rn::RenderSettings cached = yard_settings();
    std::vector<std::uint8_t> img;
    std::string error;
    jage::ecs::Entity lamp;
    Standing(rn::Renderer& renderer, rn::CullStage stage) : r(renderer), yard(renderer) {
        cached.local_shadow_cache = true;
        cached.cull_stage = stage;
        const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
        lamp = yard.world.create(types);
        jage::scene::Transform* t = yard.world.get<jage::scene::Transform>(lamp);
        t->position = {0, 5, -6};
        t->rotation = rn::quat_from_euler_degrees(-90, 0, 0);
        rn::Light* l = yard.world.get<rn::Light>(lamp);
        l->kind = rn::LightKind::Spot; l->range = 9; l->spot_angle = 100; l->intensity = 40; l->shadows = true;
        yard.world.advance_tick();
    }
    rn::RenderStats frame() { JAGE_CHECK(r.render_to_image(yard.world, cached, img, error)); return r.stats(); }
    // frames until what moved rests again, then one that visits nothing and draws no caster
    void rest(const char* what) {
        for (std::uint32_t f = 0; f < rn::local_shadows::kRestFrames + 4; ++f) (void)frame();
        const rn::RenderStats s = frame();
        if (s.casters_visited != 0 || s.shadow_picks_decided != 0 || s.shadow_draws != 0) std::printf("    %s: at rest %u casters visited, %u picks decided, %u shadow draws\n", what, s.casters_visited, s.shadow_picks_decided, s.shadow_draws);
        JAGE_CHECK(s.casters_visited == 0 && s.shadow_picks_decided == 0 && s.cull_compared == 0 && s.shadow_draws == 0 && s.sun_shadow_picks > 0);
    }
    bool as_uncached(const char* what) {
        rn::RenderSettings u = cached;
        // a moving caster's tile is a view of its own: with one the reference is the frame drawn from emptied tiles
        u.sun_shadow_cache = r.stats().sun_shadow_views_moving + r.stats().sun_shadow_views_moving_kept > 0;
        u.local_shadow_cache = false;
        std::vector<std::uint8_t> ref;
        r.empty_sun_shadow_cache();
        JAGE_CHECK(r.render_to_image(yard.world, u, ref, error));
        r.empty_sun_shadow_cache();
        if (img != ref) std::printf("    %s: apart from the uncached frame by up to %d\n", what, largest_apart(img, ref));
        return img == ref;
    }
    // Compare each projection with a fresh draw and refill both caches for the next change.
    rn::RenderStats settle(const char* what) {
        yard.world.advance_tick();
        const rn::RenderStats s = frame();
        std::printf("    %s: %u casters visited, %u picks decided of %u instances\n", what, s.casters_visited, s.shadow_picks_decided, s.instances);
        const std::vector<std::uint8_t> changed = img;
        if (s.sun_shadow_views_moving > 0) JAGE_CHECK(as_uncached(what));
        rest(what);
        if (s.sun_shadow_views_moving == 0) JAGE_CHECK(img == changed);
        JAGE_CHECK(as_uncached(what));
        for (int f = 0; f < 2; ++f) (void)frame();
        return s;
    }
    void change(const char* what, std::uint32_t rows) {
        const rn::RenderStats s = settle(what);
        JAGE_CHECK(s.casters_visited == rows && s.shadow_picks_decided == rows);
    }
};

void plan_shadow_frame(Standing& scene, jage::rendergraph::Graph& graph, bool reject) {
    graph.begin();
    jage::rhi::TextureDesc td;
    td.width = scene.cached.width;
    td.height = scene.cached.height;
    td.format = jage::rhi::Format::RGBA16Float;
    td.usage = jage::rhi::TextureUsage::CopyDest | jage::rhi::TextureUsage::CopySource;
    const auto target = graph.create_texture(td);
    scene.r.render(scene.yard.world, graph, target, scene.cached);
    graph.export_resource(target, jage::rhi::ResourceState::CopySource);
    if (reject) fail_compile(graph, td);
    else JAGE_CHECK(graph.compile());
}
}  // namespace

namespace jage::renderer {
// A second atlas for the same caster lists, with a copy of far depths before each changed tile.
struct ShadowAtlasTest {
    rhi::TextureHandle atlas;
    std::uint32_t side = 0;
    bool local = false;

    void record(Renderer& renderer, rendergraph::Graph& graph, const RenderSettings& settings, bool lamps) {
        namespace rg = rendergraph;
        namespace r = rhi;
        local = lamps;
        const auto& views = renderer.shadow_views();
        const auto belongs = [lamps](const ShadowView& v) { return lamps ? v.local() : v.kind == 0; };
        if (std::ranges::none_of(views, [&](const ShadowView& v) { return belongs(v) && v.render; })) return;
        const auto n = lamps ? renderer.local_shadow_atlas_size_ : renderer.shadow_atlas_size_;
        r::TextureDesc td;
        td.width = td.height = n;
        td.format = renderer.shadow_atlas_format();
        td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::CopySource | r::TextureUsage::CopyDest;
        const bool fresh = side != n;
        if (fresh) {
            if (atlas.valid()) renderer.device().destroy(atlas);
            atlas = renderer.device().create_texture(td);
            side = n;
        }
        const auto id = graph.import_texture(atlas, fresh ? r::ResourceState::Common : r::ResourceState::ShaderRead, "copy-atlas");
        rg::PassAttachment color;
        color.clear[0] = color.clear[1] = color.clear[2] = color.clear[3] = 1;
        if (!fresh) {
            const auto far = graph.create_texture(td);
            color.texture = far;
            rg::PassDesc fill;
            fill.name = "fill-far";
            fill.colors = {color};
            fill.execute = [](rg::PassContext&) {};
            (void)graph.add_pass(std::move(fill));
            const auto copy = [&](rg::TextureId src, rg::TextureId dst, r::TextureRegion from, r::TextureRegion to) {
                rg::PassDesc pass;
                pass.name = "copy-depths";
                pass.reads = {{src, rg::Access::CopySource}};
                pass.writes = {{dst, rg::Access::CopyDest}};
                pass.execute = [=](rg::PassContext& ctx) { ctx.list.copy_texture(ctx.texture(src), from, ctx.texture(dst), to); };
                (void)graph.add_pass(std::move(pass));
            };
            for (const auto& v : views) if (belongs(v) && v.scroll && !v.render) {
                const auto scratch = graph.create_texture(td);
                r::TextureRegion src, dst;
                src.x = dst.x = v.x;
                src.y = dst.y = v.y;
                src.width = dst.width = v.size - static_cast<std::uint32_t>(std::abs(v.scroll_x));
                src.height = dst.height = v.size - static_cast<std::uint32_t>(std::abs(v.scroll_y));
                (v.scroll_x > 0 ? src.x : dst.x) += v.size - src.width;
                (v.scroll_y > 0 ? src.y : dst.y) += v.size - src.height;
                copy(id, scratch, src, dst);
                copy(scratch, id, dst, dst);
            }
            for (const auto& v : views) if (belongs(v) && v.render) {
                r::TextureRegion tile;
                tile.x = v.x + v.clip_x;
                tile.y = v.y + v.clip_y;
                tile.width = v.clip_w ? v.clip_w : v.size;
                tile.height = v.clip_h ? v.clip_h : v.size;
                copy(far, id, tile, tile);
            }
        }
        rg::PassDesc draw;
        draw.name = "copy-casters";
        color.texture = id;
        color.load = fresh ? r::LoadOp::Clear : r::LoadOp::Load;
        draw.colors = {color};
        td.format = r::Format::D32Float;
        td.usage = r::TextureUsage::DepthStencil;
        draw.depth.texture = graph.create_texture(td);
        draw.depth.store = r::StoreOp::DontCare;
        draw.execute = [&, belongs, materials = renderer.materials().buffer()](rg::PassContext& ctx) {
            for (std::size_t i = 0; i < views.size(); ++i) {
                const ShadowView& v = views[i];
                if (belongs(v) && v.render) renderer.draw_shadow_view(ctx, i, v.x, v.y, settings, materials);
            }
        };
        (void)graph.add_pass(std::move(draw));
        graph.export_resource(id, r::ResourceState::ShaderRead);
    }

    bool matches(Renderer& renderer) const {
        std::vector<float> actual, expected;
        std::uint32_t n = 0;
        if (!(local ? renderer.read_local_shadow_atlas(actual, n) : renderer.read_shadow_atlas(actual, n)) || n != side || !atlas.valid()) return false;
        return renderer.read_texture_r32f(atlas, rhi::ResourceState::ShaderRead, side, expected, n) && actual.size() == expected.size() &&
               std::memcmp(actual.data(), expected.data(), actual.size() * sizeof(float)) == 0;
    }
};
}  // namespace jage::renderer

namespace {
// Only the shadow is visible. The same light must change the picture and match a fresh draw.
void check_shadow_edit(Standing& s, bool lamp, const char* what, std::uint64_t id, const auto& edit) {
    auto& yard = s.yard;
    for (const auto crate : yard.crates) yard.world.destroy(crate);
    yard.world.destroy(lamp ? yard.sun : s.lamp);
    if (lamp) rn::set_reference_intensity(*yard.world.get<rn::Light>(s.lamp), 40);
    const auto box = yard.box(s.r, {0, 1.5f, -5}, {1, 1, 1});
    auto& caster = *yard.world.get<rn::MeshRenderer>(box);
    caster.mesh.id = id;
    caster.shadow_casting_mode = rn::ShadowCastingMode::ShadowsOnly;
    yard.world.advance_tick();
    (void)s.frame();
    const auto still = s.frame();
    const auto handle = s.r.bound_mesh(id);
    const auto before = s.img;
    JAGE_CHECK(handle != 0 && (lamp ? still.local_shadow_views_cached : still.sun_shadow_views_cached) > 0);
    JAGE_CHECK(still.casters_visited == 0 && still.shadow_picks_decided == 0 && still.shadow_draws == 0);
    edit();
    const auto changed = s.frame();
    JAGE_CHECK(s.r.bound_mesh(id) == handle);
    s.cached.sun_shadow_cache = s.cached.local_shadow_cache = false;
    const auto cached = s.img;
    (void)s.frame();
    const int difference = largest_apart(cached, s.img);
    std::printf("    mesh shadow %s %s: still %u visits, %u picks, %u draws, edit %u draws, shadow change %d, uncached difference %d\n",
                what, lamp ? "lamp" : "sun", still.casters_visited, still.shadow_picks_decided, still.shadow_draws, changed.shadow_draws, largest_apart(before, s.img), difference);
    JAGE_CHECK(changed.sun_shadow_views_moving == 0 && changed.local_shadow_views_moving == 0);
    JAGE_CHECK(before != s.img && cached == s.img);
}
}  // namespace

JAGE_TEST(shadows, a_packed_vertex_rewrite_at_rest_updates_the_sun_and_lamp) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    auto& r = *d.renderer;
    for (const bool lamp : {false, true}) {
        Standing s(r, rn::CullStage::Cpu);
        const auto id = r.create_mesh("shadow-packed");
        auto& mesh = *r.dynamic_mesh(id);
        const auto cube = rn::make_cube(2);
        const auto write = [&](float scale) {
            const rn::VertexElement layout[] = {{rn::VertexAttribute::Position, rn::VertexFormat::Float32, 3}, {rn::VertexAttribute::Color, rn::VertexFormat::UNorm8, 4}};
            struct Vertex { float x, y, z; std::uint32_t color; };
            std::vector<Vertex> vertices;
            for (const auto& p : cube.positions) vertices.push_back({scale * p.x, p.y, scale * p.z, 0xFFFFFFFFu});
            JAGE_CHECK(mesh.set_vertex_stream(layout, static_cast<std::uint32_t>(vertices.size()), {reinterpret_cast<const std::uint8_t*>(vertices.data()), vertices.size() * sizeof(Vertex)}));
            mesh.set_bounds({-1, -1, -1}, {1, 1, 1});
        };
        write(1);
        JAGE_CHECK(mesh.set_indices(cube.indices, 0, false));
        check_shadow_edit(s, lamp, "packed", id, [&] { write(0.25f); });
        JAGE_CHECK(r.destroy_mesh(id));
    }
}

JAGE_TEST(shadows, a_level_inserted_between_two_resident_levels_updates_the_sun_and_lamp) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    auto& r = *d.renderer;
    for (const bool own : {false, true}) for (const bool lamp : {false, true}) {
        Standing s(r, own && rn::gpu_cull_capable(d.device->capabilities()) ? rn::CullStage::Gpu : rn::CullStage::Cpu);
        s.cached.lod_cross_fade = false;
        s.cached.shadow_lod_threshold = own ? 32.0f : 0.0f;
        jage::assets::MeshBlob blob;
        blob.lods = {{rn::make_cube(2), 0, 1}, {rn::make_cube(0.5f), 0, own ? 0.05f : 0.9f}, {rn::make_cube(2), 0, 0.00001f}};
        auto levels = rn::MeshStore::prepare(blob);
        const auto middle = std::move(levels[1]);
        levels.erase(levels.begin() + 1);
        const auto mesh = r.meshes().add_prepared("test/shadow-middle", levels);
        JAGE_CHECK(mesh != 0);
        if (mesh == 0) return;
        JAGE_CHECK(r.meshes().mesh(mesh)->level_number(1) == 2);
        const auto id = s.yard.next_id++;
        r.bind_mesh(id, mesh);
        check_shadow_edit(s, lamp, own ? "light level" : "camera level", id, [&] { JAGE_CHECK(r.meshes().add_levels(mesh, {&middle, 1})); });
        r.meshes().release(mesh);
    }
}

JAGE_TEST(shadows, in_pass_resets_match_copied_depths_in_both_atlases) {
    namespace rg = jage::rendergraph;
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer renderer(*d.device);
    std::string error;
    if (!renderer.init(error)) { std::printf("    %s\n", error.c_str()); JAGE_CHECK(false); return; }
    Standing scene(renderer, rn::CullStage::Cpu);
    shadow_lamp(scene.yard.world);
    auto& s = scene.cached;
    s.indirect = false;
    s.shadow_atlas = 1024;
    s.shadow_level_resolution = 256;
    s.local_shadow_atlas = 512;
    s.local_shadow_resolution = 128;
    rg::Graph graph(*d.device), copies(*d.device);
    rn::ShadowAtlasTest sun, lamps;
    const auto errors = d.device->gpu_errors();
    std::uint32_t scrolls = 0, strips = 0, rects = 0, partial = 0, local = 0, resets = 0;
    for (int f = 0; f < 6; ++f) {
        auto& world = scene.yard.world;
        if (f == 2 || f == 3) world.get<jage::scene::Transform>(scene.yard.camera)->position.x += f == 2 ? 0.125f : -0.5f;
        if (f == 3) world.get<jage::scene::Transform>(scene.lamp)->position.x += 1;
        if (f == 4 || f == 5) world.get<jage::scene::Transform>(scene.yard.crates[7])->position.x += 0.5f;
        world.advance_tick();
        d.device->begin_frame();
        plan_shadow_frame(scene, graph, false);
        graph.execute();
        copies.begin();
        sun.record(renderer, copies, s, false);
        lamps.record(renderer, copies, s, true);
        const bool draw = std::ranges::any_of(renderer.shadow_views(), [](const auto& v) { return v.render; });
        const bool compiled = !draw || copies.compile();
        if (draw && compiled) copies.execute();
        d.device->end_frame();
        d.device->wait_idle();
        const auto& stats = renderer.stats();
        scrolls += stats.sun_shadow_views_scrolled;
        strips += stats.sun_shadow_strips;
        rects += stats.sun_shadow_rects;
        partial += stats.sun_shadow_views_cached && stats.sun_shadow_texels_rendered ? 1u : 0u;
        local += stats.local_shadow_views_cached && stats.local_shadow_views_rendered ? 1u : 0u;
        for (const auto& p : graph.frame_data().passes)
            if (p.name == "shadow-reset" || p.name == "local-shadow-reset" || p.name == "local-shadow-far-fill") ++resets;
        const bool sun_equal = compiled && sun.matches(renderer), local_equal = compiled && lamps.matches(renderer);
        std::printf("    frame %d byte match sun %d lamps %d, scrolls %u strips %u rects %u, separate resets %u\n",
                    f, int(sun_equal), int(local_equal), stats.sun_shadow_views_scrolled, stats.sun_shadow_strips, stats.sun_shadow_rects, resets);
        JAGE_CHECK(sun_equal && local_equal);
        if (f == 1) JAGE_CHECK(stats.shadow_draws == 0);
    }
    JAGE_CHECK(scrolls && strips && rects && partial && local && resets == 0);
    JAGE_CHECK(d.device->gpu_errors() == errors);
    copies.release();
    graph.release();
    if (sun.atlas.valid()) d.device->destroy(sun.atlas);
    if (lamps.atlas.valid()) d.device->destroy(lamps.atlas);
}

JAGE_TEST(shadows, a_caster_removed_in_a_failed_graph_leaves_no_shadow_in_either_atlas) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    Standing scene(renderer, rn::CullStage::Cpu);
    shadow_lamp(scene.yard.world);
    scene.cached.local_shadow_update_texels = 1;  // a normal update could draw only one of the two lamps
    (void)scene.frame();
    const auto kept = scene.frame();
    const auto sun = levels(renderer);
    JAGE_CHECK(sun > 0 && kept.sun_shadow_views_cached == sun && kept.local_shadow_views_cached == 7);

    scene.yard.world.destroy(scene.yard.crates[7]);
    scene.yard.world.advance_tick();
    jage::rendergraph::Graph graph(*d.device);
    d.device->begin_frame();
    plan_shadow_frame(scene, graph, true);
    d.device->end_frame();
    JAGE_CHECK(rect_levels(renderer) > 0 && renderer.stats().local_shadow_views_rendered > 0);

    const auto next = scene.frame();
    const auto whole = levels_drawn(renderer);
    JAGE_CHECK(whole == sun && next.sun_shadow_rects == 0 && next.sun_shadow_views_scrolled == 0);
    JAGE_CHECK(next.local_shadow_views_rendered == 7 && next.local_shadow_views_deferred == 0);
    std::vector<std::uint8_t> reused;
    JAGE_CHECK(renderer.render_to_image(scene.yard.world, scene.cached, reused, scene.error));
    const auto still = renderer.stats();
    JAGE_CHECK(still.shadow_draws == 0 && reused == scene.img);
    const bool equal = scene.as_uncached("removed caster");
    std::printf("    after rejected graph: %u/%u whole sun levels, %u/7 lamp faces, %u draws next frame, %s the uncached image\n",
                whole, sun, next.local_shadow_views_rendered, still.shadow_draws, equal ? "equal to" : "apart from");
    JAGE_CHECK(equal);
}

JAGE_TEST(shadows, a_failed_first_graph_leaves_both_atlases_to_clear) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer renderer(*d.device);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    Standing scene(renderer, rn::CullStage::Cpu);
    jage::rendergraph::Graph graph(*d.device);
    d.device->begin_frame();
    plan_shadow_frame(scene, graph, true);
    d.device->end_frame();
    d.device->begin_frame();
    plan_shadow_frame(scene, graph, false);
    const auto ran = [&](std::string_view name) {
        return std::ranges::any_of(graph.frame_data().passes, [&](const auto& p) { return p.name == name && !p.culled; });
    };
    const bool sun = ran("shadows") && !ran("shadow-reset");
    const bool local = ran("local-shadows") && !ran("local-shadow-reset");
    std::printf("    clear after rejected first graph: sun %d, local %d\n", static_cast<int>(sun), static_cast<int>(local));
    JAGE_CHECK(sun && local);
    if (sun && local) graph.execute();
    d.device->end_frame();
    d.device->wait_idle();
}

// The state a frame left each atlas in is the old state the next frame names, also when lamps alone cast and no pass draws the sun's.
JAGE_TEST(shadows, the_next_frame_names_the_state_each_atlas_was_left_in) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer renderer(*d.device);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    if (!error.empty()) { std::printf("    %s\n", error.c_str()); return; }
    Standing scene(renderer, rn::CullStage::Cpu);
    jage::rendergraph::Graph graph(*d.device);
    const auto frame = [&](const char* what, bool sun, bool reject, jage::rhi::ResourceState expected) {
        scene.yard.world.get<rn::Light>(scene.yard.sun)->shadows = sun;
        scene.yard.world.advance_tick();
        d.device->begin_frame();
        plan_shadow_frame(scene, graph, reject);
        if (!reject) {
            const auto& passes = graph.frame_data().passes;
            JAGE_CHECK(std::ranges::any_of(passes, [](const auto& p) { return p.name == "shadows" && !p.culled; }) == sun);
            graph.execute();
        }
        d.device->end_frame();
        const auto [sun_state, lamp_state] = rn::StoreRangeTest::atlas_states(renderer);
        std::printf("    %s: the sun's atlas in state %d, the lamps' in %d\n", what, static_cast<int>(sun_state), static_cast<int>(lamp_state));
        JAGE_CHECK(sun_state == expected && lamp_state == expected);
    };
    using enum jage::rhi::ResourceState;
    frame("lamps alone, the graph fails", false, true, Common);
    frame("lamps alone", false, false, ShaderRead);
    frame("the sun and lamps", true, false, ShaderRead);
    frame("the sun and lamps, the graph fails", true, true, ShaderRead);
    frame("lamps alone after the sun", false, false, ShaderRead);
    graph.release();
    d.device->wait_idle();
}

namespace {
// Compare keys by value, owners by slot, LOD groups by entity and range cells by who stands in them. A rebuild can renumber keys, groups and cells and pack away holes.
struct StreamKey {
    std::vector<std::uint32_t> owners;
    std::uint32_t members = 0, ungrouped = 0;
    std::array<float, 6> box{};
    float factor = 0;
    bool operator==(const StreamKey&) const = default;
};
auto stream_state(rn::Renderer& renderer, bool listed = false) {  // listed: the owners in the order their key lists them
    const auto& c = rn::StoreRangeTest::cull(renderer);
    const auto keys = [&](const auto& ids, const rn::CullSegment& segment, const auto& ranges) {
        using Map = std::remove_cvref_t<decltype(ids)>;
        std::unordered_map<typename Map::key_type, StreamKey, typename Map::hasher> result;
        for (const auto& [key, index] : ids) {
            const rn::CullRegion& region = segment.regions[index];
            if (region.members == 0) continue;
            auto named = key;
            if constexpr (requires { named.sort_group; }) if (key.sort_group != 0) named.sort_group = static_cast<std::uint32_t>(rn::CullSortGroupHash{}(c.sort_groups[key.sort_group])) | 1u;
            StreamKey& k = result[named];
            k.members = region.members;
            k.ungrouped = region.ungrouped;
            for (std::uint32_t i = 0; i < region.high; ++i) {
                const auto owner = segment.owners[region.start * 32 + i];
                if ((owner & rn::kVisibleIndex) != rn::kVisibleIndex) k.owners.push_back(owner);
            }
            if (!listed) std::sort(k.owners.begin(), k.owners.end());
            // the box of a key without a range is read by nobody and holds the points in front of its first such member, in the owners' order
            if (index < ranges.size() && ranges[index].factor != 0) {
                k.factor = ranges[index].factor;
                if (k.factor > 0) k.box = ranges[index].box;
            }
        }
        return result;
    };
    std::vector<std::tuple<std::uint64_t, std::array<std::uint32_t, 3>, bool, bool>> picks;
    for (const auto& p : c.picks) picks.emplace_back(p.hash, p.levels, p.valid, p.out);
    const auto named = [&](std::vector<std::uint32_t> numbers) {
        std::vector<std::uint64_t> entities;
        for (const auto g : numbers) entities.push_back(c.groups[g]);
        std::sort(entities.begin(), entities.end());
        return entities;
    };
    std::vector<std::tuple<std::vector<std::uint64_t>, std::vector<std::uint32_t>, std::array<float, 6>, float, bool>> cells;
    for (const auto& cell : c.range_cells) if (!cell.groups.empty()) cells.emplace_back(named(cell.groups), cell.slots, cell.box, cell.factor, cell.out);
    std::sort(cells.begin(), cells.end());
    std::map<std::uint64_t, std::tuple<std::vector<std::uint32_t>, std::vector<std::uint32_t>, std::vector<std::uint32_t>, std::uint32_t>> groups;  // the frame words, its own, its casters, its row
    const auto words = [](const std::vector<std::uint32_t>& all, std::uint32_t g, std::size_t n) {
        return (g + 1) * n <= all.size() ? std::vector<std::uint32_t>(all.begin() + static_cast<std::ptrdiff_t>(g * n), all.begin() + static_cast<std::ptrdiff_t>((g + 1) * n)) : std::vector<std::uint32_t>{};
    };
    for (const auto& [entity, g] : c.group_index) groups[entity] = {words(c.group_words, g, rn::cull::kGroupWords), words(c.group_info, g, rn::cull::kGroupInfoWords), c.casters_dirty ? std::vector<std::uint32_t>{} : words(c.group_casters, g, rn::cull::kGroupLevels), c.range_groups[g].source};
    auto sources = c.sources;
    std::vector<std::tuple<std::uint64_t, std::uint32_t>> of;  // per slot its record's group and level
    for (std::size_t s = 0; s < sources.size(); ++s) {
        const auto g = c.records[s].group;
        of.emplace_back(g < c.groups.size() ? c.groups[g] : 0u, g < c.groups.size() ? c.records[s].group_level : 0u);
        sources[s].group = sources[s].group < c.groups.size() && c.groups[sources[s].group] == sources[s].lod_group ? 0u : sources[s].group == rn::cull::kNone ? 1u : 2u;
    }
    auto decided = c.decide;
    std::sort(decided.begin(), decided.end());
    const auto users = [](const auto& index) {
        auto result = index.lists;
        for (auto& entry : result) std::sort(entry.second.begin(), entry.second.end());
        return result;
    };
    return std::tuple{users(c.mesh_users), users(c.material_users), users(c.record_users), users(c.impostor_users), users(c.group_users),
                      keys(c.camera_ids, c.camera, c.camera_ranges), keys(c.shadow_ids, c.shadow, c.shadow_ranges),
                      std::move(cells), named(c.range_free_groups), c.range_free_slots, c.slot_out, std::move(decided), std::move(groups), std::move(sources), std::move(of), std::move(picks)};
}
}  // namespace

JAGE_TEST(shadows, a_streamed_renderer_keeps_the_tables_and_distant_group_picks_on_both_cull_stages) {
    for (const rn::CullStage stage : {rn::CullStage::Cpu, rn::CullStage::Gpu}) {
        Device d;
        if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
        rn::Renderer& renderer = *d.renderer;
        const bool gpu = stage == rn::CullStage::Gpu;
        if (gpu && !rn::gpu_cull_capable(d.device->capabilities())) { std::printf("    the device has no GPU cull stage: its half skipped\n"); continue; }
        Standing scene(renderer, stage);
        auto& world = scene.yard.world;
        world.destroy(scene.lamp);
        scene.cached.local_shadow_cache = false;
        scene.cached.shadow_lod_groups = true;
        scene.cached.shadow_lod_threshold = 1;
        const std::uint64_t mesh = scene.yard.next_id++, material = scene.yard.next_id++, fresh = scene.yard.next_id++;
        renderer.bind_mesh(mesh, renderer.meshes().add_primitive("test/stream-cube", rn::make_cube(1)));
        renderer.bind_material(material, scene.yard.material);
        const auto add = [&](jage::schema::Vec3 at, std::uint64_t id, std::uint64_t group) {
            const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>(), jage::ecs::type_id<rn::LodMember>()};
            const auto e = world.create(std::span{types}.first(group == 0 ? 2u : 3u));
            world.get<jage::scene::Transform>(e)->position = at;
            auto* mr = world.get<rn::MeshRenderer>(e);
            mr->mesh.id = mesh;
            mr->material.id = id;
            if (group != 0) *world.get<rn::LodMember>(e) = rn::LodMember{jage::schema::EntityRef{group}, 0};
            return e;
        };
        constexpr std::uint32_t members = 14500;
        const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::LodGroup>()};
        for (std::uint32_t i = 0; i < members / 100; ++i) {
            const auto e = world.create(types);
            const jage::schema::Vec3 at{static_cast<float>(i % 15) - 7, 0.5f, -23.0f - static_cast<float>(i / 15)};
            world.get<jage::scene::Transform>(e)->position = at;
            auto* group = world.get<rn::LodGroup>(e);
            group->size = 1;
            group->levels.push_back({0.2f, 0});
            for (int j = 0; j < 100; ++j) add(at, material, e.id());
        }
        world.advance_tick();
        for (int i = 0; i < 3; ++i) (void)scene.frame();
        const auto& c = rn::StoreRangeTest::cull(renderer);
        enum class Step { Slots, Parts, Group };
        std::uint32_t reads = 0, compared = 0;
        const auto check = [&](const char* step, Step kind, std::uint32_t changed) {
            const auto tables = c.rebuilds;
            const auto cells = c.range_builds;
            world.advance_tick();
            const auto kept = scene.frame();
            const auto builds = c.range_builds - cells;
            reads = c.material_reads;
            compared = c.group_compares;
            const auto state = stream_state(renderer);
            const auto image = scene.img;
            rn::StoreRangeTest::reset_cull(renderer);
            const auto full = scene.frame();
            const auto rebuilt = c.range_builds - cells - builds;
            std::printf("    %s %s: cell builds %llu / %llu, picks %u / %u, casters %u / %u, tables %u / %u, sources %u / %u, materials %u / %u, group checks %u / %u (change / full)\n",
                        gpu ? "GPU" : "CPU", step, static_cast<unsigned long long>(builds), static_cast<unsigned long long>(rebuilt),
                        kept.shadow_picks_decided, full.shadow_picks_decided, kept.casters_visited, full.casters_visited,
                        kept.cull_rebuilds - tables, full.cull_rebuilds - kept.cull_rebuilds, kept.cull_compared, full.cull_compared,
                        reads, c.material_reads, compared, c.group_compares);
            JAGE_CHECK(c.gpu == gpu && kept.range_culled == members && full.range_culled == members);
            JAGE_CHECK(builds == 0 && rebuilt == 1 && full.cull_rebuilds == kept.cull_rebuilds + 1 && full.shadow_picks_decided >= members);
            JAGE_CHECK(state == stream_state(renderer) && image == scene.img);
            JAGE_CHECK(c.material_reads == renderer.materials().count() && c.group_compares >= members);
            if (kind != Step::Group) JAGE_CHECK(kept.cull_rebuilds == tables);
            if (kind == Step::Slots) JAGE_CHECK(kept.shadow_picks_decided == changed && kept.casters_visited == changed);
            return kept.cull_compared;
        };
        JAGE_CHECK(check("still", Step::Slots, 0) == 0 && reads == 0);
        const auto empty = scene.img;
        const auto near = add({2, 0.8f, -4}, material, 0);
        JAGE_CHECK(check("shared key added", Step::Slots, 1) < members);
        JAGE_CHECK(scene.img != empty);
        world.destroy(near);
        JAGE_CHECK(check("shared key removed", Step::Slots, 1) < members);
        JAGE_CHECK(scene.img == empty);
        rn::GpuMaterial record;
        record.sampler = renderer.textures().sampler();
        const char* name = gpu ? "test/stream-gpu" : "test/stream-cpu";
        const auto count = renderer.materials().count();
        const auto handle = renderer.materials().add(name, record, "Lit", false, false);
        JAGE_CHECK(renderer.materials().count() == count + 1);
        renderer.bind_material(fresh, handle);
        const auto added = add({2, 0.8f, -4}, fresh, 0);
        JAGE_CHECK(check("appended material", Step::Slots, 1) < members && reads == 1);
        JAGE_CHECK(scene.img != empty);
        record.flags |= rn::kAlphaClip;
        JAGE_CHECK(renderer.materials().add(name, record, "Lit", false, false) == handle);
        JAGE_CHECK(check("existing flags edited", Step::Slots, 1) == 1 && reads == 1);
        world.destroy(added);
        JAGE_CHECK(check("last owner removed", Step::Slots, 1) < members);
        JAGE_CHECK(scene.img == empty);

        constexpr std::uint64_t mesh_base = 890000, material_base = 891000, late_id = 892000;
        for (std::uint64_t i = 0; i < 20; ++i)
            renderer.bind_mesh(mesh_base + i, renderer.meshes().add_primitive("test/stream-mesh-" + std::to_string(i), rn::make_cube(0.35f)));
        record.flags = 0;
        for (std::uint64_t i = 0; i < 5; ++i) {
            record.base_color[0] = 0.1f * static_cast<float>(i + 1);
            renderer.bind_material(material_base + i, renderer.materials().add("test/stream-material-" + std::to_string(i), record, "Lit", false, false));
        }
        std::vector<jage::ecs::Entity> batch;
        const jage::ecs::TypeId batch_types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>(), jage::ecs::type_id<rn::RendererUserValue>()};
        for (std::uint32_t i = 0; i < 100; ++i) {
            const auto e = world.create(batch_types);
            world.get<jage::scene::Transform>(e)->position = {static_cast<float>(i % 10) - 5, 0.5f, -7.0f - static_cast<float>(i / 10)};
            auto* mr = world.get<rn::MeshRenderer>(e);
            mr->mesh.id = mesh_base + i % 20;
            mr->material.id = material_base + i % 5;
            batch.push_back(e);
        }
        JAGE_CHECK(check("100 new rows", Step::Slots, 100) == 100 && reads == 5);
        const auto batch_image = scene.img;
        JAGE_CHECK(batch_image != empty);
        const auto delayed = add({2, 0.8f, -4}, material, 0);
        world.get<rn::MeshRenderer>(delayed)->mesh.id = late_id;
        JAGE_CHECK(check("missing mesh", Step::Slots, 1) < members && reads == 0);
        JAGE_CHECK(scene.img == batch_image);
        renderer.bind_mesh(late_id, renderer.meshes().add_primitive("test/stream-late", rn::make_cube(1)));
        JAGE_CHECK(check("late mesh", Step::Slots, 1) == 1 && reads == 0);
        JAGE_CHECK(scene.img != batch_image);
        renderer.bind_material(material_base, renderer.bound_material(material_base + 1));
        JAGE_CHECK(check("material rebound", Step::Slots, 20) == 20 && reads == 0);
        record.flags = rn::kAlphaClip;
        JAGE_CHECK(renderer.materials().add("test/stream-material-2", record, "Lit", false, false) == renderer.bound_material(material_base + 2));
        JAGE_CHECK(check("batch flags edited", Step::Slots, 20) == 20 && reads == 1);

        auto* mr = world.get<rn::MeshRenderer>(delayed);
        mr->materials.push_back(mr->material);
        mr->materials.push_back(mr->material);
        JAGE_CHECK(check("second material slot", Step::Parts, 0) < members);
        const std::uint32_t parts[] = {renderer.bound_mesh(late_id), renderer.bound_mesh(mesh_base)};
        renderer.bind_mesh_parts(late_id, parts);
        JAGE_CHECK(check("second primitive arrives", Step::Parts, 0) < members);
        JAGE_CHECK(c.mesh_users.get(rn::mesh_part_key(late_id, 1)).size() == 1);
        std::vector<std::uint64_t> ids{delayed.id()};
        for (const auto e : batch) ids.push_back(e.id());
        std::sort(ids.begin(), ids.end());
        std::vector<std::uint32_t> old_slots;
        renderer.store_slots_of(ids, old_slots, true);
        JAGE_CHECK(old_slots.size() == 102);
        for (const auto e : batch) world.destroy(e);
        world.destroy(delayed);
        JAGE_CHECK(check("batch removed", Step::Slots, 102) < members);
        JAGE_CHECK(scene.img == empty);
        const auto reused = add({2, 0.8f, -4}, material, 0);
        JAGE_CHECK(check("slot reused", Step::Slots, 1) < members);
        std::vector<std::uint32_t> new_slots;
        const std::uint64_t reused_id[] = {reused.id()};
        renderer.store_slots_of(reused_id, new_slots, true);
        JAGE_CHECK(new_slots.size() == 1 && std::binary_search(old_slots.begin(), old_slots.end(), new_slots.front()));
        renderer.bind_mesh(late_id, scene.yard.cube);
        JAGE_CHECK(check("former binding changed", Step::Slots, 0) == 0 && reads == 0);

        // below the plane y = 0, so in a range cell without members: a cell with a near group is never out of range
        const auto pair = add_impostor_pair(renderer, world, scene.cached, {-2, -0.25f, -4}, scene.error);
        JAGE_CHECK(pair.valid());
        if (!pair.valid()) return;
        JAGE_CHECK(world.add(pair, jage::ecs::type_id<rn::LodGroup>()) && world.add(pair, jage::ecs::type_id<rn::LodMember>()));
        auto* group = world.get<rn::LodGroup>(pair);
        group->size = 8;
        group->levels.push_back({0.01f, 0});
        *world.get<rn::LodMember>(pair) = rn::LodMember{jage::schema::EntityRef{pair.id()}, 0};
        const auto key = rn::group_impostor_key(rn::impostor_part_hash(*world.get_read<rn::MeshRenderer>(pair), 0), *world.get_read<rn::Impostor>(pair));
        check("group without impostor", Step::Group, 0);
        renderer.bind_impostor(key, renderer.materials().find("test/sun-cache-pair-impostor"));
        check("group gains impostor", Step::Group, 0);
        JAGE_CHECK(compared == 2);
        world.get<rn::Impostor>(pair)->frames = 3;
        check("group loses impostor", Step::Group, 0);
        JAGE_CHECK(compared == 1);
    }
}

// Groups come and leave among 600 others with 1,800 renderers: records, range cells, picks, level choice and picture are a fresh build's, the work is that of the groups that did.
JAGE_TEST(shadows, a_lod_group_that_comes_or_leaves_costs_its_own_records_and_seats_on_both_cull_stages) {
    for (const rn::CullStage stage : {rn::CullStage::Cpu, rn::CullStage::Gpu}) {
        Device d;
        if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
        rn::Renderer& renderer = *d.renderer;
        const bool gpu = stage == rn::CullStage::Gpu;
        if (gpu && !rn::gpu_cull_capable(d.device->capabilities())) { std::printf("    the device has no GPU cull stage: its half skipped\n"); continue; }
        Standing scene(renderer, stage);
        auto& world = scene.yard.world;
        world.destroy(scene.lamp);
        scene.cached.local_shadow_cache = false;
        scene.cached.shadow_lod_groups = true;
        scene.cached.shadow_lod_threshold = 1;
        // three meshes on many groups, so a group's keys stay when it goes, and three for the groups without a range, so the others' keys keep theirs
        std::array<std::uint64_t, 6> mesh{};
        for (std::size_t l = 0; l < mesh.size(); ++l) renderer.bind_mesh(mesh[l] = scene.yard.next_id++, renderer.meshes().add_primitive("test/group-cube-" + std::to_string(l), rn::make_cube(1.0f - 0.2f * static_cast<float>(l % 3))));
        const std::uint64_t material = scene.yard.next_id++;
        renderer.bind_material(material, scene.yard.material);
        struct Group { jage::ecs::Entity entity; std::array<jage::ecs::Entity, 3> parts; };
        const auto member = [&](jage::ecs::Entity of, jage::schema::Vec3 at, std::uint32_t level, bool free) {
            const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>(), jage::ecs::type_id<rn::LodMember>()};
            const auto e = world.create(types);
            world.get<jage::scene::Transform>(e)->position = at;
            auto* mr = world.get<rn::MeshRenderer>(e);
            mr->mesh.id = mesh[level + (free ? 3 : 0)];
            mr->material.id = material;
            *world.get<rn::LodMember>(e) = rn::LodMember{jage::schema::EntityRef{of.id()}, level};
            return e;
        };
        // kind 0: levels with a range, 1: no range since it fades in time, 2: a member behind its levels
        const auto arrive = [&](jage::schema::Vec3 at, int kind = 0) {
            const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::LodGroup>()};
            Group g{world.create(types), {}};
            world.get<jage::scene::Transform>(g.entity)->position = at;
            auto* lod = world.get<rn::LodGroup>(g.entity);
            lod->size = 1;
            lod->cross_fade = lod->animate_cross_fade = kind == 1;
            for (const float height : {0.12f, 0.05f, 0.03f}) if (kind != 2 || height != 0.03f) lod->levels.push_back({height, 0});
            for (std::uint32_t l = 0; l < 3; ++l) g.parts[l] = member(g.entity, at, l, kind != 0);
            return g;
        };
        const auto leave = [&](const Group& g) { for (const auto e : g.parts) world.destroy(e); world.destroy(g.entity); };
        std::vector<Group> all;
        // rows of twenty from the camera to far past every range, over many cells of 64 m; no two cubes share a plane, where the draw order would decide
        for (std::uint32_t i = 0; i < 600; ++i) {
            const float row = static_cast<float>(i / 20);
            all.push_back(arrive({static_cast<float>(i % 20) * 1.5f - 13.89f, 0.53f + 0.01f * static_cast<float>(i % 7), -3.13f - 1.2f * row - 0.56f * row * row}, i % 50 == 7 ? 1 : i % 50 == 19 ? 2 : 0));
        }
        world.advance_tick();
        for (int i = 0; i < 3; ++i) (void)scene.frame();
        const auto& c = rn::StoreRangeTest::cull(renderer);
        const auto choices = [&] {
            std::vector<std::pair<std::uint32_t, std::uint32_t>> result;
            for (const Group& g : all) { const auto choice = renderer.lod_choice(g.entity.id(), world.id()); result.emplace_back(choice.wanted, choice.drawn); }
            return result;
        };
        std::vector<std::uint8_t> was;
        enum class Shows { Yes, No, Maybe };  // whether the picture is another
        // rows: the renderers whose record or range is another; free: the numbers nobody has afterwards
        const auto step = [&](const char* what, std::uint32_t rows, std::uint32_t free, const auto& change, Shows shows = Shows::Yes) {
            was = scene.img;
            change();
            world.advance_tick();
            const auto records = c.records_made, seats = c.slots_seated, builds = c.range_builds;
            const auto tables = c.rebuilds;
            const auto kept = scene.frame();
            const auto made = c.records_made - records, seated = c.slots_seated - seats, whole = c.range_builds - builds;
            const auto state = stream_state(renderer);
            const auto image = scene.img;
            const auto chosen = choices();
            std::printf("    %s %s: %llu records, %llu slots seated, %llu cell builds, %u rows compared, %u picks, %zu numbers with %zu free\n", gpu ? "GPU" : "CPU", what, static_cast<unsigned long long>(made), static_cast<unsigned long long>(seated),
                        static_cast<unsigned long long>(whole), kept.cull_compared, kept.shadow_picks_decided, c.groups.size(), c.free_groups.size());
            JAGE_CHECK(c.gpu == gpu && whole == 0 && kept.cull_rebuilds == tables && made <= rows && seated <= rows && kept.shadow_picks_decided <= rows);
            if (rows <= 6) JAGE_CHECK(kept.cull_compared < 800);  // the chunks of the rows that came or left, not all 1,800
            JAGE_CHECK(c.free_groups.size() == free && c.group_index.size() + free == c.groups.size());
            if (shows != Shows::Maybe && (image != was) != (shows == Shows::Yes)) std::printf("    %s %s: the picture is apart from the one before by up to %d\n", gpu ? "GPU" : "CPU", what, largest_apart(image, was));
            JAGE_CHECK(shows == Shows::Maybe || (image != was) == (shows == Shows::Yes));
            rn::StoreRangeTest::reset_cull(renderer);
            (void)scene.frame();
            JAGE_CHECK(c.free_groups.empty() && c.range_builds == builds + 1);
            const auto fresh = stream_state(renderer);
            const bool same = [&]<std::size_t... I>(std::index_sequence<I...>) {
                bool every = true;
                ((void)(std::get<I>(state) == std::get<I>(fresh) || (every = false, std::printf("    %s %s: part %zu of the tables is another\n", gpu ? "GPU" : "CPU", what, I), true)), ...);
                return every;
            }(std::make_index_sequence<std::tuple_size_v<std::remove_cvref_t<decltype(state)>>>{});
            JAGE_CHECK(same);
            JAGE_CHECK(chosen == choices());
            JAGE_CHECK(image == scene.img);
        };
        step("nothing", 0, 0, [] {}, Shows::No);
        // the front row, in the picture
        step("one in front leaves", 3, 1, [&] { leave(all[9]); all.erase(all.begin() + 9); });
        step("one that fades in time leaves", 3, 1, [&] { leave(all[7]); all.erase(all.begin() + 7); });
        step("one far behind its range leaves", 3, 1, [&] { leave(all.back()); all.pop_back(); }, Shows::Maybe);
        step("one beyond all others comes", 3, 0, [&] { all.push_back(arrive({40, 0.5f, -2})); }, Shows::Maybe);
        step("it leaves again", 3, 1, [&] { leave(all.back()); all.pop_back(); }, Shows::Maybe);  // its keys' boxes are smaller again
        step("one comes", 3, 0, [&] { all.push_back(arrive({1.07f, 0.55f, -2.04f})); });
        step("the group alone leaves its renderers", 3, 1, [&] { world.destroy(all[7].entity); });
        step("those renderers join another group", 6, 0, [&] {
            const auto to = arrive({-2, 0.6f, -3});
            for (const auto e : to.parts) world.destroy(e);
            for (const auto e : all[7].parts) world.get<rn::LodMember>(e)->group.id = to.entity.id();
            all[7].entity = to.entity;
        });
        step("a hundred leave and a hundred others come in one frame", 600, 0, [&] {
            for (std::size_t i = 0; i < 100; ++i) { const auto old = all[i * 4]; const auto at = world.get<jage::scene::Transform>(old.entity)->position; leave(old); all[i * 4] = arrive({at.x, at.y + 0.1f, at.z}, i % 9 == 0 ? 1 : 0); }
        });
        // the next frame's group takes the number that was given back
        const auto gone_and_filled = [&](const char* gone, const char* filled, std::size_t i, int kind) {
            const std::uint32_t number = c.group_index.at(all[i].entity.id());
            const auto at = world.get<jage::scene::Transform>(all[i].entity)->position;
            was = scene.img;
            leave(all[i]);
            world.advance_tick();
            const auto records = c.records_made;
            (void)scene.frame();
            JAGE_CHECK(c.records_made - records == 3 && c.groups[number] == 0 && scene.img != was);
            all[i] = arrive({at.x, at.y + 0.2f, at.z}, kind);
            world.advance_tick();
            const auto builds = c.range_builds;
            const auto now = scene.frame();
            std::printf("    %s %s, %s: %llu records, %u picks\n", gpu ? "GPU" : "CPU", gone, filled, static_cast<unsigned long long>(c.records_made - records), now.shadow_picks_decided);
            JAGE_CHECK(c.records_made - records == 6 && c.range_builds == builds && c.group_index.at(all[i].entity.id()) == number && c.free_groups.empty());
            const auto state = stream_state(renderer);
            const auto image = scene.img;
            const auto chosen = choices();
            rn::StoreRangeTest::reset_cull(renderer);
            (void)scene.frame();
            JAGE_CHECK(state == stream_state(renderer) && chosen == choices() && image == scene.img);
        };
        gone_and_filled("one leaves", "another takes its number in the next frame", 9, 0);
        gone_and_filled("one leaves", "one that fades in time takes its number", 11, 1);
        gone_and_filled("one that fades in time leaves", "one with a range takes its number", 11, 0);
        // the camera draws its middle level with and without the last one; the shadow views pick in texels of their own, so its shadow is another
        const auto lit_alone = [&] {
            rn::RenderSettings s = scene.cached;
            s.shadow_lod_groups = s.sun_shadow_cache = false;
            std::vector<std::uint8_t> pixels;
            JAGE_CHECK(renderer.render_to_image(world, s, pixels, scene.error));
            return pixels;
        };
        const auto middle = lit_alone();
        for (int i = 0; i < 2; ++i) (void)scene.frame();
        const std::vector<std::uint8_t> full = scene.img;
        step("a level less", 3, 0, [&] { world.get<rn::LodGroup>(all[5].entity)->levels.pop_back(); });
        JAGE_CHECK(scene.as_uncached("a level less"));
        JAGE_CHECK(lit_alone() == middle);
        for (int i = 0; i < 2; ++i) (void)scene.frame();
        step("the level again", 3, 0, [&] { world.get<rn::LodGroup>(all[5].entity)->levels.push_back({0.03f, 0}); });
        JAGE_CHECK(scene.img == full);
        JAGE_CHECK(scene.as_uncached("the level again"));
        JAGE_CHECK(lit_alone() == middle);
        for (int i = 0; i < 2; ++i) (void)scene.frame();
        // more renderers than the store has slots for: the new slots stand outside the cells
        const auto slots = c.records.size();
        std::uint32_t boxes = 0;
        step("the store grows", 4096, 0, [&] { while (boxes < 1500) { (void)scene.yard.box(renderer, {static_cast<float>(boxes % 50) - 25, -4, -static_cast<float>(boxes / 50)}, {1, 1, 1}); ++boxes; } }, Shows::Maybe);
        JAGE_CHECK(c.records.size() > slots);
    }
}

namespace {
// One script drawn twice: with both shadow caches and the tables as they were kept, and with neither cache and the tables made anew for every frame.
struct GroupWalk {
    struct Group { jage::ecs::Entity entity; std::array<jage::ecs::Entity, 3> parts; char side; };
    struct Seen {
        std::string what;
        std::vector<std::uint8_t> image;
        std::vector<std::array<std::uint32_t, 6>> groups;  // wanted, drawn and the four words of the pick
    };
    rn::Renderer& r;
    bool fresh;
    Standing scene;
    std::array<std::uint64_t, 3> mesh{};
    std::uint64_t material;
    std::vector<Group> groups;
    std::vector<Seen> seen;
    GroupWalk(rn::Renderer& renderer, rn::CullStage stage, bool anew) : r(renderer), fresh(anew), scene(renderer, stage), material(scene.yard.next_id++) {
        scene.cached.sun_shadow_cache = scene.cached.local_shadow_cache = !fresh;
        scene.cached.shadow_lod_groups = true;
        scene.cached.shadow_lod_threshold = 1;
        // each level a smaller cube, so a picture tells which one casts
        for (std::size_t l = 0; l < mesh.size(); ++l) r.bind_mesh(mesh[l] = scene.yard.next_id++, r.meshes().add_primitive("test/walk-cube-" + std::to_string(l), rn::make_cube(1.0f - 0.25f * static_cast<float>(l))));
        r.bind_material(material, scene.yard.material);
        rn::StoreRangeTest::reset_cull(r);
    }
    rn::Renderer::HlodCellView far_cell() const { const auto cells = r.hlod_cells(); JAGE_CHECK(cells.size() == 1); return cells.empty() ? rn::Renderer::HlodCellView{} : cells[0]; }
    // far: its level 1 is static, which a far-field cell takes for its own
    void arrive(char side, jage::schema::Vec3 at, bool far_member = false) {
        auto& world = scene.yard.world;
        const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::LodGroup>()};
        Group g{world.create(types), {}, side};
        world.get<jage::scene::Transform>(g.entity)->position = at;
        auto* lod = world.get<rn::LodGroup>(g.entity);
        lod->size = 1;
        for (const float height : {0.12f, 0.05f, 0.03f}) lod->levels.push_back({height, 0});
        for (std::uint32_t l = 0; l < 3; ++l) {
            const jage::ecs::TypeId part[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>(), jage::ecs::type_id<rn::LodMember>()};
            const auto e = g.parts[l] = world.create(part);
            world.get<jage::scene::Transform>(e)->position = at;
            auto* mr = world.get<rn::MeshRenderer>(e);
            mr->mesh.id = mesh[l];
            mr->material.id = material;
            mr->is_static = far_member && l == 1;
            *world.get<rn::LodMember>(e) = rn::LodMember{jage::schema::EntityRef{g.entity.id()}, l};
        }
        groups.push_back(g);
    }
    void arrive_all(char side, std::initializer_list<jage::schema::Vec3> places) { for (const auto& at : places) arrive(side, at); }
    void leave(char side) {
        for (const Group& g : groups) if (g.side == side) { for (const auto e : g.parts) scene.yard.world.destroy(e); scene.yard.world.destroy(g.entity); }
        std::erase_if(groups, [&](const Group& g) { return g.side == side; });
    }
    // The groups along a river or a lake, which the renderer holds without entities of the world; without places the bank goes.
    void bank(char side, std::initializer_list<jage::schema::Vec3> places) {
        const std::uint64_t serial = (1ull << 62) | static_cast<std::uint64_t>(side);
        std::erase_if(groups, [&](const Group& g) { return g.side == side; });
        if (places.size() == 0) { rn::detail::InstanceChunk::erase(r.extractor(), serial); return; }
        rn::detail::InstanceChunk set;
        set.world = scene.yard.world.id();
        std::uint64_t next = serial << 8;
        for (const auto& at : places) {
            auto& group = set.groups.emplace_back();
            group.entity = (1ull << 62) | next++;
            group.world = jage::scene::Mat4::trs(at, {}, {1, 1, 1});
            group.group.size = 1;
            for (const float height : {0.12f, 0.05f, 0.03f}) group.group.levels.push_back({height, 0});
            for (std::uint32_t l = 0; l < 3; ++l) {
                auto& row = set.instances.emplace_back();
                row.entity = jage::ecs::Entity::from_id((1ull << 62) | next++);
                row.world = group.world;
                row.mesh_key = row.renderer_mesh = mesh[l];
                row.material_key = material;
                row.lod_group = group.entity;
                row.lod_level = l;
            }
            groups.push_back({jage::ecs::Entity::from_id(group.entity), {}, side});
        }
        rn::detail::InstanceChunk::put(r.extractor(), serial, std::move(set));
    }
    void look(float z) {
        auto* eye = scene.yard.world.get<jage::scene::Transform>(scene.yard.camera);
        eye->position = {0, 6, z};
        eye->rotation = rn::quat_from_euler_degrees(-12, 0, 0);
    }
    void rest(const char* what) { scene.yard.world.advance_tick(); if (!fresh) scene.rest(what); }
    rn::RenderStats frame(std::string what, bool moved = false) {
        scene.yard.world.advance_tick();
        if (fresh) {
            rn::StoreRangeTest::reset_cull(r);
            scene.cached.sun_shadow_cache = moved;
            if (moved) r.empty_sun_shadow_cache();
        }
        const rn::RenderStats stats = scene.frame();
        const auto& c = rn::StoreRangeTest::cull(r);
        Seen s{std::move(what), scene.img, {}};
        for (const Group& g : groups) {
            const auto choice = r.lod_choice(g.entity.id(), scene.yard.world.id());
            const std::uint32_t* w = c.group_words.data() + static_cast<std::size_t>(c.group_index.at(g.entity.id())) * rn::cull::kGroupWords;
            s.groups.push_back({choice.wanted, choice.drawn, w[0], w[1], w[2], w[3]});
        }
        seen.push_back(std::move(s));
        return stats;
    }
};
// Both tellings of the script on both stages, frame by frame: one picture, one choice and one set of words per group.
template <typename Script>
void walk_twice(const Script& script) {
    Device d;
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    for (const rn::CullStage stage : {rn::CullStage::Cpu, rn::CullStage::Gpu}) {
        const char* name = stage == rn::CullStage::Gpu ? "GPU" : "CPU";
        if (stage == rn::CullStage::Gpu && !rn::gpu_cull_capable(d.device->capabilities())) { std::printf("    the device has no GPU cull stage: its half skipped\n"); continue; }
        std::vector<GroupWalk::Seen> told[2];
        for (const bool fresh : {false, true}) {
            GroupWalk walk(*d.renderer, stage, fresh);
            script(walk);
            told[fresh ? 1 : 0] = std::move(walk.seen);
        }
        JAGE_CHECK(!told[0].empty() && told[0].size() == told[1].size());
        std::size_t apart = 0, another = 0, pictures = 0;
        for (std::size_t i = 0; i < std::min(told[0].size(), told[1].size()); ++i) {
            const GroupWalk::Seen &kept = told[0][i], &anew = told[1][i];
            const bool image = kept.image == anew.image || (d.device->capabilities().software && largest_apart(kept.image, anew.image) <= 3), words = kept.groups == anew.groups;
            if (!image || !words) std::printf("    %s %s: the picture is apart from the uncached one by up to %d, the groups' words are %s\n", name, kept.what.c_str(), largest_apart(kept.image, anew.image), words ? "the same" : "others");
            apart += image ? 0u : 1u;
            another += words ? 0u : 1u;
            pictures += i > 0 && anew.image != told[1][i - 1].image ? 1u : 0u;
        }
        std::printf("    %s: %zu frames of %zu pictures, %zu apart from the uncached ones, %zu with other words\n", name, told[0].size(), pictures + 1, apart, another);
        JAGE_CHECK(apart == 0 && another == 0 && pictures > 0);
    }
}
}  // namespace

// Past its range a cell of 64 m loses its groups, its place goes to another cell, it fills again and a cell beside it gets one more; then the camera
// walks in and out over the range.
JAGE_TEST(shadows, groups_that_come_to_a_cell_past_its_range_are_drawn_when_the_camera_walks_up_as_in_an_uncached_frame) {
    walk_twice([](GroupWalk& w) {
        const auto& c = rn::StoreRangeTest::cull(w.r);
        const auto cells = [&](std::size_t all, std::size_t free, std::uint32_t out) {
            JAGE_CHECK(c.range_cells.size() - c.free_cells.size() == all && c.range_out_cells == out);
            if (!w.fresh) JAGE_CHECK(c.free_cells.size() == free);
        };
        const auto walk = [&](std::initializer_list<float> way) { for (const float z : way) { w.look(z); (void)w.frame("the camera at " + std::to_string(static_cast<int>(z)) + " m"); } };
        w.look(45);
        w.arrive_all('r', {{1.5f, 1.5f, -4}, {3, 1.6f, -5}, {2, 1.7f, -7.5f}});
        w.arrive_all('l', {{-1.5f, 1.5f, -4}, {-3, 1.6f, -5.5f}});
        (void)w.frame("all past their range");
        cells(2, 0, 2);
        w.rest("all past their range");
        const auto builds = c.range_builds;
        w.leave('r');
        (void)w.frame("the right cell empties");
        cells(1, 1, 1);
        w.arrive('b', {3, 1.5f, 1});
        (void)w.frame("a cell behind it takes its place");
        cells(2, 0, 2);
        w.arrive_all('r', {{1.4f, 1.8f, -3.5f}, {3.2f, 1.5f, -5.9f}});
        w.arrive('l', {-2, 1.9f, -7.5f});
        (void)w.frame("the right cell fills again, the left one gets one more");
        cells(3, 0, 3);
        w.rest("the cells filled past their range");
        walk({36, 31, 29, 27, 25, 24, 22, 19, 16, 13, 10, 8, 6});
        cells(3, 0, 0);
        w.rest("the camera in front of them");
        // in range: one cell empties, the other loses all and gets others in the same frame
        w.leave('r');
        w.leave('l');
        w.arrive('l', {-1.4f, 1.6f, -3.6f});
        (void)w.frame("in range the right cell empties and the left one changes its groups");
        cells(2, 1, 0);
        walk({8, 11, 15, 20, 24, 25, 27, 29, 31, 45});
        cells(2, 1, 2);
        w.rest("past the range again");
        w.leave('l');
        w.arrive('l', {-2.5f, 1.7f, -4.5f});
        w.arrive('r', {2.2f, 1.6f, -4.2f});
        (void)w.frame("past the range the left cell changes its group and the right one fills");
        cells(3, 0, 3);
        walk({28, 24, 14, 6});
        cells(3, 0, 0);
        if (!w.fresh) JAGE_CHECK(c.range_builds == builds);
    });
}

// Two cameras on one screen under a lamp keep picks and marks of their own: a group leaves before both, and the next that comes takes its number.
JAGE_TEST(shadows, a_group_that_leaves_before_two_cameras_is_gone_from_both_pictures_as_after_a_full_reset) {
    walk_twice([](GroupWalk& w) {
        auto& world = w.scene.yard.world;
        const auto second = world.create<jage::scene::Transform, rn::Camera>();
        world.get<jage::scene::Transform>(second)->position = {-1.5f, 4, 6};
        world.get<jage::scene::Transform>(second)->rotation = rn::quat_from_euler_degrees(-20, 0, 0);
        world.get<rn::Camera>(second)->viewport = {0, 0, 0.5f, 1};
        world.get<rn::Camera>(second)->priority = 0;
        world.get<rn::Camera>(w.scene.yard.camera)->viewport = {0.5f, 0, 0.5f, 1};
        world.get<rn::Camera>(w.scene.yard.camera)->priority = 1;
        const auto lamp = world.create<jage::scene::Transform, rn::Light>();
        world.get<jage::scene::Transform>(lamp)->position = {0, 4, -4};
        auto& light = *world.get<rn::Light>(lamp);
        light.kind = rn::LightKind::Point;
        light.unit = rn::LightUnit::Lumen;
        light.intensity = 4000;
        light.range = 8;
        light.shadows = true;
        const auto frames = [&](const char* what, int n) { for (int i = 0; i < n; ++i) JAGE_CHECK(w.frame(what).cameras == 2); };
        w.look(8);
        w.arrive('a', {-1.5f, 1.5f, -4});
        w.arrive('b', {1.5f, 1.6f, -5});
        w.arrive('c', {0, 1.7f, -6.5f});
        frames("three groups before two cameras", 3);
        w.leave('b');
        frames("the middle one leaves", 2);
        w.arrive('d', {2, 1.9f, -4.5f});
        frames("another comes", 2);
        w.leave('a');
        w.arrive('e', {-2, 1.4f, -5});
        frames("one leaves and one comes in one frame", 2);
    });
}

// A cell of the far field draws its proxy in place of one static member. The group of that member goes and another comes in its frame, so the proxy stands on.
JAGE_TEST(shadows, a_group_whose_member_a_standing_proxy_replaces_comes_and_leaves_as_in_an_uncached_frame) {
    walk_twice([](GroupWalk& w) {
        using State = rn::Renderer::HlodState;
        jage::assets::HlodProxy proxy;
        proxy.members = 1;
        proxy.cell_x = 0; proxy.cell_z = -1;
        proxy.bounds_min[0] = 0; proxy.bounds_min[1] = 0; proxy.bounds_min[2] = -10;
        proxy.bounds_max[0] = 6; proxy.bounds_max[1] = 4; proxy.bounds_max[2] = -2;
        std::string error;
        JAGE_CHECK(w.r.add_hlod_proxies("walk", std::span<const jage::assets::HlodProxy>(&proxy, 1), error));
        w.scene.cached.hlod = true;
        w.scene.cached.hlod_switch_distance = 2;
        const auto shot = [&](const char* what, State state) {
            (void)w.frame(what);
            const auto cell = w.far_cell();
            JAGE_CHECK(cell.state == state && cell.parts == (state == State::Stale ? 0u : 1u));
        };
        w.look(4);
        w.arrive('a', {-1.5f, 1.6f, -3.5f});
        w.arrive('b', {3.2f, 1.6f, -3.8f});
        shot("two groups without a member of the far field", State::Stale);
        w.rest("two groups without a member of the far field");
        const auto builds = rn::StoreRangeTest::cull(w.r).range_builds;
        w.arrive('f', {1.5f, 1.6f, -3.5f}, true);
        shot("one with a member of the far field comes", State::Proxy);
        w.rest("one with a member of the far field");
        w.leave('f');
        w.arrive('g', {2, 1.7f, -5}, true);
        shot("it leaves and another comes in the same frame", State::Proxy);
        w.leave('b');
        shot("one beside it leaves", State::Proxy);
        w.leave('g');
        w.arrive('b', {1.6f, 1.5f, -4});
        shot("one without such a member takes its place", State::Stale);
        w.arrive('f', {3, 1.6f, -4}, true);
        shot("one with such a member comes again", State::Proxy);
        w.scene.cached.hlod_switch_distance = 100;
        shot("the sources draw", State::Sources);
        w.leave('f');
        w.arrive('g', {2.8f, 1.8f, -4.4f}, true);
        shot("the sources draw and the group is another", State::Sources);
        w.scene.cached.hlod_switch_distance = 2;
        shot("the proxy stands again", State::Proxy);
        if (!w.fresh) JAGE_CHECK(rn::StoreRangeTest::cull(w.r).range_builds == builds);
        w.r.remove_hlod_proxies("walk");
    });
}

// The groups of two banks stand in one list with those of the world. What comes and leaves beside them costs its own records and leaves the banks'
// numbers, levels and words; a bank laid again elsewhere, one that goes and one that comes cost theirs.
JAGE_TEST(shadows, a_bank_beside_groups_that_come_and_leave_keeps_its_level_and_its_place_as_in_an_uncached_frame) {
    walk_twice([](GroupWalk& w) {
        const auto& c = rn::StoreRangeTest::cull(w.r);
        // a table made anew for every frame numbers the groups by their place
        const auto numbers = [&](char side) {
            std::vector<std::uint32_t> all;
            if (w.fresh) return all;
            for (const auto& g : w.groups) if (g.side == side) all.push_back(c.group_index.at(g.entity.id()));
            return all;
        };
        // rows: the renderers whose record the step may write
        const auto step = [&](const char* what, std::uint64_t rows, bool moved = false) {
            const std::uint64_t records = c.records_made, seats = c.slots_seated, builds = c.range_builds;
            const auto stats = w.frame(what, moved);
            if (moved) JAGE_CHECK(stats.sun_shadow_views_moving > 0);
            if (w.fresh) return;
            const std::uint64_t made = c.records_made - records, seated = c.slots_seated - seats;
            std::printf("    %s: %llu records, %llu slots seated, %llu cell builds\n", what, static_cast<unsigned long long>(made), static_cast<unsigned long long>(seated), static_cast<unsigned long long>(c.range_builds - builds));
            JAGE_CHECK(made <= rows && seated <= rows && c.range_builds == builds);
        };
        const auto walk = [&](std::initializer_list<float> way) { for (const float z : way) { w.look(z); (void)w.frame("the camera at " + std::to_string(static_cast<int>(z)) + " m"); } };
        w.look(9);
        w.arrive_all('r', {{0.2f, 2.3f, -4.1f}, {-0.3f, 2.4f, -9.3f}});
        w.bank('1', {{-2.2f, 1.9f, -4.4f}, {-5.9f, 2.1f, -5.3f}, {-2.4f, 2.2f, -9.6f}});
        w.bank('2', {{2.1f, 2.05f, -4.6f}, {5.8f, 2.25f, -9.8f}});
        // so many that two of a bank laid elsewhere are less than an eighth of all, which would make the cells again
        w.arrive_all('s', {{-7, 2.7f, -12}, {-5.6f, 2.7f, -12}, {-4.2f, 2.7f, -12}, {-2.8f, 2.7f, -12}, {-1.4f, 2.7f, -12}, {0, 2.7f, -12},
                           {1.4f, 2.7f, -12}, {2.8f, 2.7f, -12}, {4.2f, 2.7f, -12}, {5.6f, 2.7f, -12}, {7, 2.7f, -12}, {8.4f, 2.7f, -12},
                           {-2.1f, 2.7f, -14}, {-0.7f, 2.7f, -14}, {0.7f, 2.7f, -14}, {2.1f, 2.7f, -14}});
        (void)w.frame("two banks beside two groups");
        w.rest("two banks beside two groups");
        const auto first = numbers('1'), second = numbers('2');
        if (!w.fresh) JAGE_CHECK(first.size() == 3 && second.size() == 2);
        w.leave('r');
        step("the groups beside the banks leave", 6);
        w.arrive_all('r', {{0.1f, 2.35f, -4.2f}, {-0.4f, 2.6f, -7.4f}, {0.3f, 2.5f, -10.7f}});
        step("three others come", 9);
        JAGE_CHECK(numbers('1') == first && numbers('2') == second);
        walk({14, 21, 28, 36, 28, 21, 14, 9});
        w.leave('r');
        w.arrive_all('m', {{0.4f, 2.45f, -4.3f}, {-0.2f, 2.55f, -7.6f}});
        step("three leave and two come in one frame", 15);
        JAGE_CHECK(numbers('1') == first && numbers('2') == second);
        w.bank('2', {{2.3f, 2.15f, -7.2f}, {6.1f, 1.95f, -4.7f}});
        step("the second bank is laid again elsewhere", 6, true);
        JAGE_CHECK(numbers('1') == first && numbers('2') == second);
        w.rest("the second bank laid again");
        (void)w.frame("the second bank at rest");
        w.bank('1', {});
        w.arrive_all('r', {{-2.1f, 2.0f, -4.5f}});
        step("the first bank goes and a group comes", 12);
        JAGE_CHECK(numbers('2') == second);
        w.bank('1', {{-2.3f, 2.3f, -7.7f}, {-6.1f, 2.0f, -9.9f}});
        w.leave('m');
        step("it comes with other groups and two leave", 12);
        JAGE_CHECK(numbers('2') == second);
        walk({15, 24, 33, 24, 9});
        w.rest("the camera back at both");
        w.bank('1', {});
        w.bank('2', {});
        step("both banks go", 12);
    });
}

JAGE_TEST(shadows, a_changed_mesh_places_its_own_renderers_again_as_a_whole_rebuild_would_on_both_cull_stages) {
    for (const rn::CullStage stage : {rn::CullStage::Cpu, rn::CullStage::Gpu}) {
        Device d;
        if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
        rn::Renderer& renderer = *d.renderer;
        const bool gpu = stage == rn::CullStage::Gpu;
        if (gpu && !rn::gpu_cull_capable(d.device->capabilities())) { std::printf("    the device has no GPU cull stage: its half skipped\n"); continue; }
        Standing scene(renderer, stage);
        auto& world = scene.yard.world;
        world.destroy(scene.lamp);
        scene.cached.local_shadow_cache = false;
        rn::MeshStore& meshes = renderer.meshes();
        const auto& c = rn::StoreRangeTest::cull(renderer);
        constexpr std::uint32_t standing = 3000, users = 24;
        const std::uint64_t block = scene.yard.next_id++, ground = scene.yard.next_id++, pair = scene.yard.next_id++, spare = scene.yard.next_id++, stone = scene.yard.next_id++;
        const auto cube = [&](const std::string& name, float side) { return meshes.add_primitive("test/changed-" + name, rn::make_cube(side)); };
        const auto add = [&](jage::schema::Vec3 at, std::uint64_t mesh) {
            const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
            const auto e = world.create(types);
            world.get<jage::scene::Transform>(e)->position = at;
            auto* mr = world.get<rn::MeshRenderer>(e);
            mr->mesh.id = mesh;
            mr->material.id = stone;
            return e;
        };
        renderer.bind_material(stone, scene.yard.material);
        renderer.bind_mesh(block, cube("standing", 0.1f));
        renderer.bind_mesh(ground, cube("ground", 0.5f));
        for (std::uint32_t i = 0; i < standing; ++i) add({static_cast<float>(i % 60) * 0.2f - 6, 0.05f, -9 - static_cast<float>(i / 60) * 0.2f}, block);
        for (std::uint32_t i = 0; i < users; ++i) add({static_cast<float>(i % 8) - 3.5f, 0.5f, -5 - static_cast<float>(i / 8)}, ground);
        // a renderer of two parts, both drawn at the level of the first, whose levels are written again in place; the second level is a third as high
        rn::GpuVertex vertices[4]{};
        vertices[0].px = -0.5f; vertices[1].px = 0.5f; vertices[2].py = 1.0f; vertices[3].py = 0.3f;
        for (auto& v : vertices) { v.nz = v.tx = v.tw = 1; v.color = 0xFFFFFFFFu; }
        const auto vb = meshes.upload_stream(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(vertices), sizeof vertices));
        const std::uint32_t high[] = {0, 1, 2, 2, 1, 0}, low[] = {0, 1, 3};
        std::uint32_t first = 0;
        const auto write_levels = [&](std::size_t count, float fraction) {
            const rn::MeshStore::RuntimeLod levels[] = {{high, 1}, {low, fraction}};
            first = meshes.set_runtime(first, "test/changed-first", vb, 4, std::span{levels}.first(count), {-0.5f, 0, 0}, {0.5f, 1, 0});
        };
        write_levels(1, 1);
        const std::uint32_t parts[] = {first, cube("second", 0.4f)};
        renderer.bind_mesh_parts(pair, parts);
        auto* mr = world.get<rn::MeshRenderer>(add({2, 0.5f, -3}, pair));
        mr->materials.push_back(mr->material);
        mr->materials.push_back(mr->material);
        world.advance_tick();
        for (int i = 0; i < 3; ++i) (void)scene.frame();
        const auto shadow_order = [&] {
            std::vector<rn::CullShadowKey> keys;
            for (const std::uint32_t k : c.shadow_order) if (c.shadow_keys[k].mesh != 0) keys.push_back(c.shadow_keys[k]);
            return keys;
        };
        // the frame after a change, then the same frame with every table made again
        const auto step = [&](const char* what, std::uint32_t placed, std::uint32_t compared, const auto& change) {
            const auto was = renderer.stats();
            change();
            world.advance_tick();
            const auto kept = scene.frame();
            const auto state = stream_state(renderer);
            const auto order = shadow_order();
            const auto image = scene.img;
            rn::StoreRangeTest::reset_cull(renderer);
            const auto full = scene.frame();
            std::printf("    %s %s: %u renderers placed again, %u compared, %u whole rebuilds; a full reset places %u\n", gpu ? "GPU" : "CPU", what, kept.cull_placed - was.cull_placed, kept.cull_compared,
                        kept.cull_rebuilds - was.cull_rebuilds, full.cull_placed - kept.cull_placed);
            JAGE_CHECK(c.gpu == gpu && kept.cull_rebuilds == was.cull_rebuilds && kept.cull_placed - was.cull_placed == placed && kept.cull_compared == compared);
            JAGE_CHECK(full.cull_rebuilds == kept.cull_rebuilds + 1 && full.cull_placed - kept.cull_placed >= standing + users);
            JAGE_CHECK(state == stream_state(renderer) && order == shadow_order() && image == scene.img);
            return image;
        };
        const auto replace = [&](const std::string& name, float side) {
            const std::uint32_t old = renderer.bound_mesh(ground);
            renderer.bind_mesh(ground, cube(name, side));
            meshes.release(old);
        };
        const auto start = step("still", 0, 0, [] {});
        const auto bigger = step("mesh replaced", users, users, [&] { replace("bigger", 0.8f); });
        JAGE_CHECK(bigger != start);
        const auto gone = step("mesh removed", users, users, [&] { meshes.release(renderer.bound_mesh(ground)); });
        JAGE_CHECK(gone != start);
        JAGE_CHECK(step("mesh added", users, users, [&] { renderer.bind_mesh(ground, cube("back", 0.5f)); }) == start);
        const auto fine = step("a second level, never reached", 2, 1, [&] { write_levels(2, 0); });
        JAGE_CHECK(fine == start);
        JAGE_CHECK(step("the second level's switch moved", 2, 1, [&] { write_levels(2, 1); }) != start);
        JAGE_CHECK(step("one level again", 2, 1, [&] { write_levels(1, 1); }) == start);

        // a mesh a frame, no reset between: the tables neither grow nor are made again
        const auto was = renderer.stats();
        const auto kinds = c.kinds.size(), camera_keys = c.camera_keys.size(), shadow_keys = c.shadow_keys.size();
        const auto words = c.camera.words + c.shadow.words;
        constexpr std::uint32_t rounds = 40;
        for (std::uint32_t i = 0; i < rounds; ++i) {
            replace("ground-" + std::to_string(i), 0.4f + 0.01f * static_cast<float>(i % 7));
            (void)scene.frame();
        }
        const auto ridden = renderer.stats();
        std::printf("    %s %u meshes in turn: %u renderers placed again, %u whole rebuilds, kinds %zu to %zu, keys %zu to %zu, words %u to %u\n", gpu ? "GPU" : "CPU", rounds, ridden.cull_placed - was.cull_placed,
                    ridden.cull_rebuilds - was.cull_rebuilds, kinds, c.kinds.size(), camera_keys + shadow_keys, c.camera_keys.size() + c.shadow_keys.size(), words, c.camera.words + c.shadow.words);
        JAGE_CHECK(ridden.cull_placed - was.cull_placed == rounds * users && ridden.cull_rebuilds == was.cull_rebuilds);
        JAGE_CHECK(c.kinds.size() == kinds && c.camera_keys.size() == camera_keys && c.shadow_keys.size() == shadow_keys && c.camera.words + c.shadow.words == words);
        // a mesh nobody draws any more leaves the tables with its keys
        const auto known = c.kind_ids.size(), drawn = c.camera_ids.size(), cast = c.shadow_ids.size();
        renderer.bind_mesh(spare, cube("spare", 0.3f));
        const auto last = add({-2, 0.5f, -3}, spare);
        world.advance_tick();
        (void)scene.frame();
        JAGE_CHECK(c.kind_ids.size() == known + 1 && c.camera_ids.size() > drawn && c.shadow_ids.size() > cast);
        world.destroy(last);
        world.advance_tick();
        const auto left = scene.frame();
        meshes.release(renderer.bound_mesh(spare));
        const auto freed = scene.frame();
        JAGE_CHECK(freed.cull_placed == left.cull_placed && freed.cull_rebuilds == was.cull_rebuilds && freed.cull_compared == 0);
        JAGE_CHECK(c.kind_ids.size() == known && c.camera_ids.size() == drawn && c.shadow_ids.size() == cast);
        (void)step("after the ride", 0, 0, [] {});

        // levels that come after their mesh: one with many renderers, the first part of another, and a hundred meshes in one frame
        constexpr std::uint32_t late = 200;
        jage::assets::MeshBlob blob;
        blob.lods.push_back({rn::make_cube(0.3f), 0, 1});
        blob.lods.push_back({rn::make_cube(0.2f), 0, 0.001f});
        const auto data = rn::MeshStore::prepare(blob);
        const std::span<const rn::MeshStore::PreparedLod> chain(data);
        const auto coarse = [&](const std::string& name) { return meshes.add_prepared("test/changed-" + name, chain.last(1)); };
        const auto finer = [&](std::uint64_t id) { JAGE_CHECK(meshes.add_levels(renderer.bound_mesh(id), chain.first(1))); };
        const std::uint64_t joined = scene.yard.next_id++, many = scene.yard.next_id;
        scene.yard.next_id += late;
        meshes.release(renderer.bound_mesh(ground));
        renderer.bind_mesh(ground, coarse("late-ground"));
        const std::uint32_t both[] = {coarse("late-first"), meshes.add_prepared("test/changed-late-second", chain)};
        renderer.bind_mesh_parts(joined, both);
        mr = world.get<rn::MeshRenderer>(add({2, 1.5f, -3}, joined));
        mr->materials.push_back(mr->material);
        mr->materials.push_back(mr->material);
        for (std::uint32_t i = 0; i < late; ++i) {
            renderer.bind_mesh(many + i, coarse("late-" + std::to_string(i)));
            add({static_cast<float>(i % 25) * 0.3f - 3.6f, 1.2f + static_cast<float>(i / 25) * 0.3f, -8}, many + i);
        }
        world.advance_tick();
        for (int i = 0; i < 3; ++i) (void)scene.frame();
        const auto alone = step("coarse levels alone", 0, 0, [] {});
        const auto one = step("a finer level for many renderers", users, users, [&] { finer(ground); });
        JAGE_CHECK(one != alone);
        const auto two = step("a finer level for a first part", 2, 1, [&] { finer(joined); });
        JAGE_CHECK(two != one);
        JAGE_CHECK(step("a hundred finer levels in one frame", late / 2, late / 2, [&] { for (std::uint32_t i = 0; i < late; i += 2) finer(many + i); }) != two);
        d.renderer.reset();
        d.device->destroy(vb);
    }
}

// A material released, another in its slot, one changed in place: who draws it is placed again and nobody else.
JAGE_TEST(shadows, a_changed_material_places_its_own_renderers_again_as_a_whole_rebuild_would_on_both_cull_stages) {
    for (const rn::CullStage stage : {rn::CullStage::Cpu, rn::CullStage::Gpu}) {
        Device d;
        if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
        rn::Renderer& renderer = *d.renderer;
        renderer.configure_stencil(true);
        const bool gpu = stage == rn::CullStage::Gpu;
        if (gpu && !rn::gpu_cull_capable(d.device->capabilities())) { std::printf("    the device has no GPU cull stage: its half skipped\n"); continue; }
        Standing scene(renderer, stage);
        auto& world = scene.yard.world;
        world.destroy(scene.lamp);
        scene.cached.local_shadow_cache = false;
        scene.cached.depth_normals_prepass = true;
        rn::MaterialStore& materials = renderer.materials();
        const auto& c = rn::StoreRangeTest::cull(renderer);
        // 23 renderers and the second part of another, whose first part has the mesh and the material of all that stand
        constexpr std::uint32_t standing = 3000, singles = 23, users = singles + 1;
        const std::uint64_t block = scene.yard.next_id++, bush = scene.yard.next_id++, both = scene.yard.next_id++, stone = scene.yard.next_id++, leaf = scene.yard.next_id++;
        const std::uint32_t cubes[] = {renderer.meshes().add_primitive("test/material-standing", rn::make_cube(0.1f)), renderer.meshes().add_primitive("test/material-user", rn::make_cube(0.5f))};
        renderer.bind_mesh(block, cubes[0]);
        renderer.bind_mesh(bush, cubes[1]);
        renderer.bind_mesh_parts(both, cubes);
        renderer.bind_material(stone, scene.yard.material);
        const auto add = [&](jage::schema::Vec3 at, std::uint64_t mesh, std::uint64_t material) {
            const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::MeshRenderer>()};
            const auto e = world.create(types);
            world.get<jage::scene::Transform>(e)->position = at;
            auto* mr = world.get<rn::MeshRenderer>(e);
            mr->mesh.id = mesh;
            mr->material.id = material;
            return e;
        };
        for (std::uint32_t i = 0; i < standing; ++i) add({static_cast<float>(i % 60) * 0.2f - 6, 0.05f, -9 - static_cast<float>(i / 60) * 0.2f}, block, stone);
        const auto pair = add_impostor_pair(renderer, world, scene.cached, {-2, 0, -4}, scene.error);
        JAGE_CHECK(pair.valid());
        if (!pair.valid()) return;
        std::vector<jage::ecs::Entity> wearers;
        const auto arrive = [&] {
            for (std::uint32_t i = 0; i < singles; ++i) wearers.push_back(add({static_cast<float>(i % 8) - 3.5f, 0.5f, -5 - static_cast<float>(i / 8)}, bush, leaf));
            wearers.push_back(add({3.6f, 0.5f, -3}, both, stone));  // in a crate's shadow
            auto* mr = world.get<rn::MeshRenderer>(wearers.back());
            mr->materials.push_back(mr->material);
            mr->materials.push_back(mr->material);
            mr->materials[1].id = leaf;
        };
        rn::GpuMaterial record;
        record.sampler = renderer.textures().sampler();
        record.base_color[0] = 0.1f; record.base_color[1] = 0.7f; record.base_color[2] = 0.1f; record.base_color[3] = 0.5f;
        constexpr const char* leaves = "test/material-leaves";
        const std::uint32_t handle = materials.add(leaves, record, "Lit", false, false);
        renderer.bind_material(leaf, handle);
        arrive();
        world.advance_tick();
        for (int i = 0; i < 3; ++i) (void)scene.frame();
        const auto shadow_order = [&] {
            std::vector<rn::CullShadowKey> keys;
            for (const std::uint32_t k : c.shadow_order) if (c.shadow.regions[k].members != 0) keys.push_back(c.shadow_keys[k]);
            return keys;
        };
        // the opaque draws in their order
        const auto opaques = [&] {
            std::vector<std::tuple<std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t, std::uint8_t, bool, bool, bool>> drawn;
            for (const rn::Bucket& b : renderer.buckets())
                if (!b.transparent) drawn.emplace_back(b.material, b.mesh, b.lod, b.variant, b.queue, b.render_state, b.stencil_state, b.stencil_ref, b.outline, b.fading, b.flipped);
            return drawn;
        };
        // who the transparent draws show, back to front
        const auto transparents = [&] {
            std::vector<std::uint64_t> drawn;
            for (const rn::Bucket& b : renderer.buckets()) if (b.transparent) for (std::uint32_t k = 0; k < b.instance_count; ++k) drawn.push_back(renderer.drawn_entity(b, k));
            return drawn;
        };
        const auto records = [&] {
            std::vector<std::tuple<std::uint32_t, std::uint32_t, std::uint16_t, float, float, float>> all;
            for (const rn::cull::Record& r : c.records) all.emplace_back(r.flags & ~static_cast<std::uint32_t>(rn::cull::kMoving), r.layers, r.levels, r.radius, r.lo[0], r.hi[1]);
            return std::pair{all, c.uncertain_rooms};
        };
        // the renderers whose draws the CPU places beside the GPU stage: a transparent one, and what shares a key or a renderer with it
        const auto cpu_share = [&] {
            std::vector<std::uint32_t> slots;
            for (std::uint32_t s = 0; s < c.records.size(); ++s) if ((c.records[s].flags & rn::cull::kCpuList) != 0) slots.push_back(s);
            return slots;
        };
        // beside a changed material: the kinds whose last renderer left in this frame, and whether whole chunks are compared
        struct Beside { std::uint32_t empty = 0; bool chunks = false; };
        // the frame after a change, then the same frame with every table made again
        const auto step = [&](const char* what, std::uint32_t placed, const auto& change, Beside beside = {}) {
            const auto was = renderer.stats();
            change();
            world.advance_tick();
            const auto kept = scene.frame();
            const auto state = stream_state(renderer, true);
            const auto order = shadow_order();
            const auto share = cpu_share();
            const auto made = records();
            const auto solid = opaques();
            const auto blended = transparents();
            const auto kinds = c.kind_ids.size();
            const auto image = scene.img;
            rn::StoreRangeTest::reset_cull(renderer);
            const auto full = scene.frame();
            std::printf("    %s %s: %u renderers placed again, %u compared, %u whole rebuilds, %zu kinds, %zu renderers on the CPU; a full reset places %u, %zu kinds, %zu on the CPU\n", gpu ? "GPU" : "CPU", what,
                        kept.cull_placed - was.cull_placed, kept.cull_compared, kept.cull_rebuilds - was.cull_rebuilds, kinds, share.size(), full.cull_placed - kept.cull_placed, c.kind_ids.size(), cpu_share().size());
            JAGE_CHECK(c.gpu == gpu && kept.cull_rebuilds == was.cull_rebuilds && kept.cull_placed - was.cull_placed == placed && (kept.cull_compared == placed || beside.chunks));
            JAGE_CHECK(full.cull_rebuilds == kept.cull_rebuilds + 1 && full.cull_placed - kept.cull_placed >= standing);
            JAGE_CHECK(state == stream_state(renderer, true));
            JAGE_CHECK(order == shadow_order() && made == records());
            JAGE_CHECK(kinds == c.kind_ids.size() + beside.empty);
            JAGE_CHECK(!solid.empty() && solid == opaques());
            JAGE_CHECK(share == cpu_share() && blended == transparents());
            JAGE_CHECK(kept.depth_normals && kept.depth_normals_draws == full.depth_normals_draws && image == scene.img);
            return image;
        };
        const auto write = [&](std::uint32_t flags, const char* shader, bool transparent) {
            record.flags = flags;
            JAGE_CHECK(materials.add(leaves, record, shader, transparent, false) == handle);
        };
        const auto start = step("still", 0, [] {});
        JAGE_CHECK(cpu_share().empty());
        (void)step("alpha clip on", users, [&] { write(rn::kAlphaClip, "Lit", false); });
        JAGE_CHECK(step("transparent", users, [&] { write(0, "Lit", true); }) != start);
        JAGE_CHECK(cpu_share().size() > standing);
        JAGE_CHECK(step("opaque again", users, [&] { write(0, "Lit", false); }) == start);
        JAGE_CHECK(cpu_share().empty());
        const auto lit = step("receives no shadow", users, [&] { write(rn::kReceiveShadowsOff, "Lit", false); });
        JAGE_CHECK(lit != start);
        const auto outlined = step("an outline", users, [&] { record.stylised[1] = 0.05f; write(rn::kOutline, "Lit", false); record.stylised[1] = 0; });
        JAGE_CHECK(outlined != start);
        JAGE_CHECK(step("double-sided, no outline", users, [&] { write(rn::kDoubleSided, "Lit", false); }) != outlined);
        (void)step("another queue alone", 0, [&] { record.queue = 2450; write(rn::kDoubleSided, "Lit", false); record.queue = 0; });
        // what the draws alone read of it: a form its colour chooses, the stencil, the place among the opaque draws
        JAGE_CHECK(step("one-sided, its own queue", users, [&] { write(0, "Lit", false); }) == start);
        JAGE_CHECK(step("an emission colour", 0, [&] { record.emission_color[0] = 1; write(0, "Lit", false); }) != start);
        JAGE_CHECK(step("no emission again", 0, [&] { record.emission_color[0] = 0; write(0, "Lit", false); }) == start);
        if (renderer.stencil_active()) {
            const std::uint32_t equal = rn::pack_stencil_state(rn::MaterialStencil{rn::StencilCompare::Equal, 0, 255, 255, rn::StencilOp::Keep, rn::StencilOp::Keep, rn::StencilOp::Keep});
            const auto passed = step("a stencil they pass", 0, [&] { materials.set_stencil(handle, equal, 0); });
            JAGE_CHECK(step("another reference, which they fail", 0, [&] { materials.set_stencil(handle, equal, 1); }) != passed);
            JAGE_CHECK(step("no stencil again", 0, [&] { materials.set_stencil(handle, 0, 0); }) == start);
        } else std::printf("    %s the device has no stencil: its steps skipped\n", gpu ? "GPU" : "CPU");
        const std::uint64_t named = materials.order_of(handle);
        const auto placed_by_name = opaques();
        bool other = false;
        for (const std::uint64_t place : {std::uint64_t{0}, ~std::uint64_t{0}}) {
            (void)step("another place among the opaque draws", 0, [&] { materials.set_order(handle, place); });
            other = other || opaques() != placed_by_name;
        }
        JAGE_CHECK(other && step("its own place again", 0, [&] { materials.set_order(handle, named); }) == start && opaques() == placed_by_name);
        JAGE_CHECK(step("another shader", users, [&] { write(0, "Unlit", false); }) != start);
        (void)step("an impostor's material", 1, [&] {
            constexpr const char* name = "test/sun-cache-pair-impostor";
            rn::GpuMaterial quad = *materials.record(materials.find(name));
            quad.flags |= rn::kReceiveShadowsOff;
            (void)materials.add(name, quad, "Impostor", false, false);
        });
        (void)step("released under its renderers", users, [&] { JAGE_CHECK(materials.remove(leaves)); });
        // of one name, by which opaque draws are ordered: only so are the pictures the same to the bit on every device
        std::uint32_t held = handle;
        const auto take = [&](std::uint32_t flags, const char* shader) {
            const std::uint32_t was = held;
            record.flags = flags;
            held = materials.add(leaves, record, shader, false, false);
            JAGE_CHECK(held != was && rn::MaterialStore::gpu_index(held) == rn::MaterialStore::gpu_index(handle));
        };
        JAGE_CHECK(step("a new one in its slot, bound to them", users, [&] { take(0, "Lit"); renderer.bind_material(leaf, held); }, {1, false}) == start);
        // a slot given up and taken in one frame, by a material that looks the same to the tables but for its handle
        const auto swapped = [&] { JAGE_CHECK(materials.remove(leaves)); take(0, "Lit"); };
        (void)step("released and its slot taken in one frame, still bound to the old one", users, [&] { swapped(); });
        JAGE_CHECK(step("bound to the new one", users, [&] { renderer.bind_material(leaf, held); }, {1, false}) == start);
        JAGE_CHECK(step("released, taken and bound in one frame", users, [&] { swapped(); renderer.bind_material(leaf, held); }) == start);
        JAGE_CHECK(step("three owners of the slot over ticks that draw no frame", users, [&] {
            for (int owner = 0; owner < 3; ++owner) {
                swapped();
                world.advance_tick();
            }
            renderer.bind_material(leaf, held);
        }) == start);

        // as a streamed part goes and the next one comes: the renderers, then their material, another in its slot, new renderers
        for (const auto e : wearers) world.destroy(e);
        wearers.clear();
        world.advance_tick();
        (void)scene.frame();
        const auto bare = step("released, nobody draws it", 0, [&] { JAGE_CHECK(materials.remove(leaves)); });
        JAGE_CHECK(bare != start && step("another in its slot, nobody draws it", 0, [&] { take(rn::kAlphaClip, "Unlit"); }) == bare);
        renderer.bind_material(leaf, held);
        arrive();
        world.advance_tick();
        const auto before = renderer.stats();
        const auto came = scene.frame();
        JAGE_CHECK(came.cull_placed - before.cull_placed == users + 1 && came.cull_rebuilds == before.cull_rebuilds && scene.img != bare);

        // a material a frame, no reset between: the tables neither grow nor are made again
        const auto kinds = c.kinds.size(), camera_keys = c.camera_keys.size(), shadow_keys = c.shadow_keys.size();
        const auto words = c.camera.words + c.shadow.words;
        constexpr std::uint32_t rounds = 40;
        std::string last = leaves;
        record.flags = rn::kAlphaClip;
        for (std::uint32_t i = 0; i < rounds; ++i) {
            const std::string name = "test/material-turn-" + std::to_string(i);
            record.base_color[0] = 0.02f * static_cast<float>(i);
            renderer.bind_material(leaf, materials.add(name, record, "Unlit", false, false));
            JAGE_CHECK(materials.remove(last));
            last = name;
            (void)scene.frame();
        }
        const auto ridden = renderer.stats();
        std::printf("    %s %u materials in turn: %u renderers placed again, %u whole rebuilds, kinds %zu to %zu, keys %zu to %zu, words %u to %u\n", gpu ? "GPU" : "CPU", rounds, ridden.cull_placed - came.cull_placed,
                    ridden.cull_rebuilds - came.cull_rebuilds, kinds, c.kinds.size(), camera_keys + shadow_keys, c.camera_keys.size() + c.shadow_keys.size(), words, c.camera.words + c.shadow.words);
        JAGE_CHECK(ridden.cull_placed - came.cull_placed == rounds * users && ridden.cull_rebuilds == came.cull_rebuilds);
        JAGE_CHECK(c.kinds.size() == kinds && c.camera_keys.size() == camera_keys && c.shadow_keys.size() == shadow_keys && c.camera.words + c.shadow.words == words);
        const auto turned = step("after the ride", 0, [] {});
        const auto mixed = [&](std::uint32_t flags) {
            for (const float side : {0.8f, 0.5f}) {
                renderer.meshes().release(renderer.bound_mesh(bush));
                const std::uint32_t parts[] = {cubes[0], renderer.meshes().add_primitive(side < 0.6f ? "test/material-user" : "test/material-user-large", rn::make_cube(side))};
                renderer.bind_mesh(bush, parts[1]);
                renderer.bind_mesh_parts(both, parts);
                record.flags = side < 0.6f ? flags : rn::kDoubleSided;
                (void)materials.add(last, record, "Unlit", false, false);
            }
        };
        (void)step("their mesh replaced and their material changed twice in one frame", users, [&] { mixed(0); }, {0, true});
        JAGE_CHECK(step("the same back again", users, [&] { mixed(rn::kAlphaClip); }, {0, true}) == turned);

        // panes at one place: two of one material in two sorting orders, one of another material
        const std::uint64_t glass = scene.yard.next_id++, smoke = scene.yard.next_id++;
        const auto pane = [&](const char* name, float red, float blue, std::uint32_t flags, bool transparent) {
            rn::GpuMaterial m;
            m.sampler = renderer.textures().sampler();
            m.flags = flags;
            m.base_color[0] = red; m.base_color[1] = 0.2f; m.base_color[2] = blue; m.base_color[3] = 0.5f;
            return materials.add(name, m, "Lit", transparent, false);
        };
        const auto glazed = [&](std::uint32_t flags, bool transparent) { return pane("test/material-glass", 0.9f, 0.1f, flags, transparent); };
        renderer.bind_material(glass, glazed(0, true));
        renderer.bind_material(smoke, pane("test/material-smoke", 0.1f, 0.9f, 0, true));
        jage::ecs::Entity panes[3];
        const auto clear = scene.img;
        const auto glassy = step("three panes at one place", 3, [&] {
            for (int i = 0; i < 3; ++i) panes[i] = add({0, 1, -2}, bush, i == 2 ? smoke : glass);
            world.get<rn::MeshRenderer>(panes[1])->order_in_layer = 5;
        }, {0, true});
        JAGE_CHECK(glassy != clear && cpu_share().size() == 3 && transparents() == std::vector<std::uint64_t>({panes[0].id(), panes[2].id(), panes[1].id()}));
        JAGE_CHECK(step("the panes' material receives no shadow", 2, [&] { (void)glazed(rn::kReceiveShadowsOff, true); }) != clear);
        JAGE_CHECK(step("two panes opaque in place", 2, [&] { (void)glazed(0, false); }) != glassy && cpu_share().size() == 1);
        JAGE_CHECK(step("transparent again", 2, [&] { (void)glazed(0, true); }) == glassy && cpu_share().size() == 3);
        // a pane of a third material takes the numbers of the released one's keys before that comes back
        JAGE_CHECK(materials.remove("test/material-glass"));
        world.advance_tick();
        (void)scene.frame();
        const std::uint64_t tint = scene.yard.next_id++;
        renderer.bind_material(tint, pane("test/material-tint", 0.1f, 0.1f, 0, true));
        const auto tinted = add({0, 1, -2}, bush, tint);
        world.advance_tick();
        (void)scene.frame();
        (void)step("the first panes' material comes back to other numbers", 2, [&] { renderer.bind_material(glass, glazed(0, true)); }, {1, false});
        JAGE_CHECK(transparents() == std::vector<std::uint64_t>({panes[0].id(), panes[2].id(), tinted.id(), panes[1].id()}));
        world.destroy(tinted);
        (void)step("the third material's pane goes", 0, [] {}, {1, true});
        JAGE_CHECK(materials.remove("test/material-tint"));
        JAGE_CHECK(step("its material too", 0, [] {}) == glassy);
        (void)step("the last pane of its order goes", 0, [&] { world.destroy(panes[1]); }, {1, true});
        JAGE_CHECK(cpu_share().size() == 2);
        (void)step("the last pane of its material goes", 0, [&] { world.destroy(panes[0]); }, {1, true});
        (void)step("the last transparent one opaque in place", 1, [&] { (void)pane("test/material-smoke", 0.1f, 0.9f, 0, false); });
        JAGE_CHECK(cpu_share().empty());

        // two cameras draw from one set of tables
        const auto second = world.create<jage::scene::Transform, rn::Camera>();
        world.get<jage::scene::Transform>(second)->position = {0, 9, 2};
        world.get<jage::scene::Transform>(second)->rotation = rn::quat_from_euler_degrees(-45, 0, 0);
        world.get<rn::Camera>(second)->viewport = {0.5f, 0, 0.5f, 1};
        world.get<rn::Camera>(second)->priority = 1;
        const auto two = step("a second camera", 0, [] {});
        JAGE_CHECK(renderer.stats().cameras == 2);
        const auto rewrite = [&](bool transparent) { record.flags = rn::kAlphaClip; (void)materials.add(last, record, "Unlit", transparent, false); };
        JAGE_CHECK(step("two cameras, transparent", users, [&] { rewrite(true); }) != two && cpu_share().size() > standing);
        JAGE_CHECK(step("two cameras, opaque again", users, [&] { rewrite(false); }) == two && cpu_share().empty());
    }
}

// Materials that stay in memory take turns on one mesh, as streamed parts bring their own: what nobody draws any more leaves the tables, the longest empty first.
JAGE_TEST(shadows, materials_that_take_turns_on_one_mesh_leave_the_tables_bounded_on_both_cull_stages) {
    // the empty kinds the tables keep: 64 beside few in use, as many as are in use beside more
    struct Turn { std::uint32_t wearers = 0, rounds = 0; };
    for (const Turn turn : {Turn{10, 40}, Turn{100, 12}}) for (const rn::CullStage stage : {rn::CullStage::Cpu, rn::CullStage::Gpu}) {
        Device d;
        if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
        rn::Renderer& renderer = *d.renderer;
        const bool gpu = stage == rn::CullStage::Gpu;
        if (gpu && !rn::gpu_cull_capable(d.device->capabilities())) { std::printf("    the device has no GPU cull stage: its half skipped\n"); continue; }
        Standing scene(renderer, stage);
        auto& world = scene.yard.world;
        const auto& c = rn::StoreRangeTest::cull(renderer);
        const std::uint32_t wearers = turn.wearers, rounds = turn.rounds;
        const std::uint64_t cube = scene.yard.next_id++, first = scene.yard.next_id;
        scene.yard.next_id += wearers;
        renderer.bind_mesh(cube, renderer.meshes().add_primitive("test/turn-cube", rn::make_cube(0.5f)));
        const auto dress = [&](std::uint32_t round) {
            for (std::uint32_t i = 0; i < wearers; ++i) {
                rn::GpuMaterial m;
                m.sampler = renderer.textures().sampler();
                m.base_color[0] = 0.02f * static_cast<float>(round); m.base_color[1] = 0.9f * static_cast<float>(i) / static_cast<float>(wearers); m.base_color[2] = 0.3f;
                renderer.bind_material(first + i, renderer.materials().add("test/turn-" + std::to_string(round * wearers + i), m, "Lit", false, false));
            }
        };
        dress(0);
        for (std::uint32_t i = 0; i < wearers; ++i) {
            const auto e = world.create<jage::scene::Transform, rn::MeshRenderer>();
            world.get<jage::scene::Transform>(e)->position = {static_cast<float>(i % 10) - 4.5f, 0.5f, -4 - 0.7f * static_cast<float>(i / 10)};
            world.get<rn::MeshRenderer>(e)->mesh.id = cube;
            world.get<rn::MeshRenderer>(e)->material.id = first + i;
        }
        world.advance_tick();
        for (int f = 0; f < 3; ++f) (void)scene.frame();
        const auto was = renderer.stats();
        const auto image = scene.img;
        const auto known = c.kind_ids.size(), spare = std::max<std::size_t>(64, known);
        const auto sizes = [&] { return std::array<std::size_t, 6>{c.kind_ids.size(), c.kinds.size(), c.camera_ids.size(), c.camera_keys.size(), c.shadow_ids.size(), c.shadow_keys.size()}; };
        std::array<std::size_t, 6> half{};
        for (std::uint32_t round = 1; round < rounds; ++round) {
            dress(round);
            (void)scene.frame();
            if (round == rounds / 2) half = sizes();
        }
        const auto ridden = renderer.stats();
        const auto empty = static_cast<std::size_t>(std::count_if(c.kinds.begin(), c.kinds.end(), [](const rn::CullKind& k) { return k.key.mesh != 0 && k.members.empty(); }));
        std::printf("    %s %u materials in turns of %u on one mesh: %zu kinds at the start, %zu with %zu camera keys after half of them, %zu with %zu at the end, %zu of them empty; %u renderers placed again, %u whole rebuilds\n", gpu ? "GPU" : "CPU",
                    rounds * wearers, wearers, known, half[0], half[2], c.kind_ids.size(), c.camera_ids.size(), empty, ridden.cull_placed - was.cull_placed, ridden.cull_rebuilds - was.cull_rebuilds);
        JAGE_CHECK((known > 64) == (wearers > 64) && ridden.cull_rebuilds == was.cull_rebuilds && ridden.cull_placed - was.cull_placed == (rounds - 1) * wearers);
        JAGE_CHECK(empty == spare && c.kind_ids.size() == known + spare && sizes() == half);
        // the last turn but one is still there, the first one is made again
        const auto numbers = c.kind_ids;
        dress(rounds - 2);
        (void)scene.frame();
        JAGE_CHECK(c.kind_ids == numbers);
        dress(0);
        (void)scene.frame();
        JAGE_CHECK(c.kind_ids != numbers && scene.img == image);
        const auto state = stream_state(renderer);
        rn::StoreRangeTest::reset_cull(renderer);
        (void)scene.frame();
        JAGE_CHECK(state == stream_state(renderer) && scene.img == image && c.kind_ids.size() == known);
    }
}

// With its materials a part takes its keys. Without them its kinds go by twos as others come.
JAGE_TEST(shadows, a_large_part_that_leaves_takes_its_keys_with_its_materials_on_both_cull_stages) {
    for (const rn::CullStage stage : {rn::CullStage::Cpu, rn::CullStage::Gpu}) {
        Device d;
        if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
        rn::Renderer& renderer = *d.renderer;
        const bool gpu = stage == rn::CullStage::Gpu;
        if (gpu && !rn::gpu_cull_capable(d.device->capabilities())) { std::printf("    the device has no GPU cull stage: its half skipped\n"); continue; }
        Standing scene(renderer, stage);
        auto& world = scene.yard.world;
        const auto& c = rn::StoreRangeTest::cull(renderer);
        const std::uint64_t cube = scene.yard.next_id++;
        renderer.bind_mesh(cube, renderer.meshes().add_primitive("test/part-cube", rn::make_cube(0.2f)));
        struct Part { std::vector<jage::ecs::Entity> all; std::vector<std::string> materials; };
        std::uint32_t made = 0;
        const auto arrive = [&](std::uint32_t count, float z) {
            Part part;
            for (std::uint32_t i = 0; i < count; ++i) {
                rn::GpuMaterial m;
                m.sampler = renderer.textures().sampler();
                m.base_color[0] = static_cast<float>(i % 7) / 7; m.base_color[1] = static_cast<float>(i % 11) / 11; m.base_color[2] = 0.3f;
                part.materials.push_back("test/part-" + std::to_string(made++));
                const std::uint64_t id = scene.yard.next_id++;
                renderer.bind_material(id, renderer.materials().add(part.materials.back(), m, "Lit", false, false));
                part.all.push_back(world.create<jage::scene::Transform, rn::MeshRenderer>());
                world.get<jage::scene::Transform>(part.all.back())->position = {static_cast<float>(i % 40) * 0.25f - 5, 0.1f + 0.25f * static_cast<float>(i / 40), z};
                world.get<rn::MeshRenderer>(part.all.back())->mesh.id = cube;
                world.get<rn::MeshRenderer>(part.all.back())->material.id = id;
            }
            world.advance_tick();
            (void)scene.frame();
            return part;
        };
        const auto leave = [&](const char* what, const Part& part, bool with_materials) {
            const auto was = renderer.stats();
            const auto words = c.camera.words + c.shadow.words;
            const auto kinds = c.kind_ids.size(), idle = c.idle_kinds.size();
            for (const auto e : part.all) world.destroy(e);
            if (with_materials) for (const std::string& name : part.materials) JAGE_CHECK(renderer.materials().remove(name));
            world.advance_tick();
            const auto now = scene.frame();
            const auto left = c.kind_ids.size();
            const auto state = stream_state(renderer);
            const auto image = scene.img;
            std::printf("    %s %s, %zu renderers: kinds %zu to %zu, words %u to %u with %u holes, %u renderers placed again, %u whole rebuilds\n", gpu ? "GPU" : "CPU", what, part.all.size(), kinds, left, words,
                        c.camera.words + c.shadow.words, c.camera.holes + c.shadow.holes, now.cull_placed - was.cull_placed, now.cull_rebuilds - was.cull_rebuilds);
            JAGE_CHECK(now.cull_rebuilds == was.cull_rebuilds && now.cull_placed == was.cull_placed);
            if (with_materials) JAGE_CHECK(left == kinds - part.all.size());
            else JAGE_CHECK(left == kinds && c.idle_kinds.size() == idle + part.all.size());
            rn::StoreRangeTest::reset_cull(renderer);
            (void)scene.frame();
            JAGE_CHECK(state == stream_state(renderer) && image == scene.img);
        };
        (void)scene.frame();
        const auto small = arrive(150, -7), large = arrive(600, -8);
        (void)arrive(60, -9);  // it stays: the words before its own are holes when the others go
        leave("a part with its materials", small, true);
        const auto again = arrive(150, -7);
        leave("a large part with its materials", large, true);
        // the next part's materials stay in memory: its kinds stay empty until others come
        for (const auto e : again.all) world.destroy(e);
        world.advance_tick();
        (void)scene.frame();
        const auto used = [&] { return c.kind_ids.size() - c.idle_kinds.size(); };
        JAGE_CHECK(c.idle_kinds.size() == again.all.size() && used() < c.idle_kinds.size());
        std::size_t rounds = 0;
        for (bool more = true; more && rounds < 20; ++rounds) {
            const std::size_t idle = c.idle_kinds.size();
            (void)arrive(10, -6);
            const std::size_t most = std::max<std::size_t>(64, used());
            JAGE_CHECK(c.idle_kinds.size() == (idle > most + 20 ? idle - 20 : std::min(idle, most)));
            more = c.idle_kinds.size() > most;
        }
        std::printf("    %s a part whose materials stay: %zu empty kinds of %zu after %zu parts of 10\n", gpu ? "GPU" : "CPU", c.idle_kinds.size(), c.kind_ids.size(), rounds);
        JAGE_CHECK(rounds > 1 && rounds < 20 && c.idle_kinds.size() == std::max<std::size_t>(64, used()));
        const auto state = stream_state(renderer);
        const auto image = scene.img;
        rn::StoreRangeTest::reset_cull(renderer);
        (void)scene.frame();
        JAGE_CHECK(state == stream_state(renderer) && image == scene.img);
    }
}

// A material changed under a crate at rest: the tiles the crate lies in draw again, as for a crate bound to another material, and nothing else.
JAGE_TEST(shadows, a_changed_material_under_a_resting_crate_redraws_only_the_tiles_it_lies_in_on_both_cull_stages) {
    for (const rn::CullStage stage : {rn::CullStage::Cpu, rn::CullStage::Gpu}) {
        Device d;
        if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
        rn::Renderer& renderer = *d.renderer;
        const bool gpu = stage == rn::CullStage::Gpu;
        if (gpu && !rn::gpu_cull_capable(d.device->capabilities())) { std::printf("    the device has no GPU cull stage: its half skipped\n"); continue; }
        Standing s(renderer, stage);
        rn::MaterialStore& materials = renderer.materials();
        rn::GpuMaterial own;
        own.sampler = renderer.textures().sampler();
        own.base_color[0] = own.base_color[1] = own.base_color[2] = 0.4f;
        own.alpha_cutoff = 0.5f;
        const auto write = [&](const char* name, std::uint32_t flags, const char* shader = "Lit") { own.flags = flags; return materials.add(name, own, shader, false, false); };
        const std::uint64_t bound = s.yard.world.get<rn::MeshRenderer>(s.yard.crates[7])->material.id;
        const std::uint32_t twin = write("test/resting-twin", 0);
        std::uint32_t handle = write("test/resting-own", 0);
        renderer.bind_material(bound, twin);
        s.yard.world.advance_tick();
        s.rest("the first frames");
        for (int f = 0; f < 2; ++f) (void)s.frame();
        // the sun's levels drawn in part and their texels, the lamp's views and their texels
        using Drawn = std::tuple<std::uint32_t, std::uint64_t, std::uint32_t, std::uint64_t>;
        const auto change = [&](const char* what, const auto& changed) {
            const auto was = renderer.stats();
            changed();
            s.yard.world.advance_tick();
            const auto f = s.frame();
            const Drawn drawn{rect_levels(renderer), rect_texels(renderer), f.local_shadow_views_rendered, f.local_shadow_texels_rendered};
            std::printf("    %s %s: %u levels drawn whole, %u in part with %llu texels, %u views of the lamp with %llu texels, %u casters visited, %u picks decided, %u whole rebuilds\n", gpu ? "GPU" : "CPU", what, levels_drawn(renderer),
                        std::get<0>(drawn), static_cast<unsigned long long>(std::get<1>(drawn)), std::get<2>(drawn), static_cast<unsigned long long>(std::get<3>(drawn)), f.casters_visited, f.shadow_picks_decided, f.cull_rebuilds - was.cull_rebuilds);
            JAGE_CHECK(f.cull_rebuilds == was.cull_rebuilds && f.cull_placed - was.cull_placed == 1 && f.casters_visited == 1 && f.shadow_picks_decided == 1);
            JAGE_CHECK(levels_drawn(renderer) == 0 && f.sun_shadow_views_moving == 0 && f.sun_shadow_texels_rendered == rect_texels(renderer));
            const auto image = s.img;
            s.rest(what);
            JAGE_CHECK(s.img == image && s.as_uncached(what));
            for (int k = 0; k < 2; ++k) (void)s.frame();
            return drawn;
        };
        const Drawn reference = change("another material bound", [&] { renderer.bind_material(bound, handle); });
        const auto first = s.img;
        JAGE_CHECK(std::get<0>(reference) > 0 && std::get<1>(reference) > 0 && std::get<2>(reference) > 0);
        JAGE_CHECK(change("alpha clip on", [&] { JAGE_CHECK(write("test/resting-own", rn::kAlphaClip) == handle); }) == reference);
        JAGE_CHECK(change("clipped away", [&] { own.base_color[3] = 0.2f; JAGE_CHECK(write("test/resting-own", rn::kAlphaClip | rn::kDoubleSided) == handle); own.base_color[3] = 1; }) == reference);
        JAGE_CHECK(s.img != first);
        JAGE_CHECK(change("double-sided alone", [&] { JAGE_CHECK(write("test/resting-own", rn::kDoubleSided) == handle); }) == reference);
        JAGE_CHECK(change("another shader", [&] { JAGE_CHECK(write("test/resting-own", 0, "Unlit") == handle); }) == reference);
        JAGE_CHECK(change("released", [&] { JAGE_CHECK(materials.remove("test/resting-own")); }) == reference);
        JAGE_CHECK(change("another in its slot, bound", [&] {
            handle = write("test/resting-own", 0);
            JAGE_CHECK(rn::MaterialStore::gpu_index(handle) != rn::MaterialStore::gpu_index(twin));
            renderer.bind_material(bound, handle);
        }) == reference);
        JAGE_CHECK(s.img == first);
        JAGE_CHECK(change("released, its slot taken and bound in one frame", [&] {
            JAGE_CHECK(materials.remove("test/resting-own"));
            const auto next = write("test/resting-own", rn::kAlphaClip);
            JAGE_CHECK(next != handle && rn::MaterialStore::gpu_index(next) == rn::MaterialStore::gpu_index(handle));
            renderer.bind_material(bound, next);
        }) == reference);
    }
}

// What a standing scene costs (manual 15): no caster is visited and no pick decided in a still frame, one of each for one changed entity, and every picture is the uncached frame's.
JAGE_TEST(shadows, a_standing_scene_visits_no_caster_and_a_changed_entity_only_itself_on_both_cull_stages) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    for (const rn::CullStage stage : {rn::CullStage::Cpu, rn::CullStage::Gpu}) {
        if (stage == rn::CullStage::Gpu && !rn::gpu_cull_capable(d.device->capabilities())) { std::printf("    the device has no GPU cull stage: its half skipped\n"); continue; }
        Standing s(renderer, stage);
        Yard& yard = s.yard;
        // a crate of its own mesh and material, and one with a block of its own
        rn::GpuMaterial own;
        own.sampler = renderer.textures().sampler();
        own.base_color[0] = own.base_color[1] = own.base_color[2] = 0.4f;
        const std::uint32_t material = renderer.materials().add("test/standing-own", own, "Lit", false, false), mesh = renderer.meshes().add_primitive("test/standing-own", rn::make_cube(1));
        const jage::ecs::Entity subject = yard.crates[12];
        renderer.bind_mesh(yard.world.get<rn::MeshRenderer>(subject)->mesh.id, mesh);
        renderer.bind_material(yard.world.get<rn::MeshRenderer>(subject)->material.id, material);
        yard.world.advance_tick();
        s.rest("the first frames");
        const std::vector<std::uint8_t> first = s.img;
        JAGE_CHECK(s.as_uncached("the first frames"));
        for (int f = 0; f < 2; ++f) (void)s.frame();

        const jage::schema::Vec3 at = yard.world.get_read<jage::scene::Transform>(subject)->position;
        yard.world.get<jage::scene::Transform>(subject)->position = {at.x + 1.3f, at.y, at.z + 0.7f};
        s.change("a crate moved", 1);
        JAGE_CHECK(s.img != first);
        yard.world.get<jage::scene::Transform>(subject)->position = at;
        s.change("a crate moved back", 1);
        JAGE_CHECK(s.img == first);

        // the same crate step by step: the caster in motion alone is visited, and it draws alone
        for (int step = 1; step <= 6; ++step) {
            yard.world.get<jage::scene::Transform>(subject)->position.x = at.x + 0.05f * static_cast<float>(step);
            yard.world.advance_tick();
            const rn::RenderStats m = s.frame();
            JAGE_CHECK(m.casters_visited == 1 && m.shadow_picks_decided == 1);
        }
        JAGE_CHECK(s.as_uncached("a crate in motion"));
        yard.world.get<jage::scene::Transform>(subject)->position = at;
        yard.world.advance_tick();
        s.rest("a crate in motion");
        JAGE_CHECK(s.img == first);

        const jage::ecs::Entity added = yard.box(renderer, {2, 0.8f, -4}, {0.7f, 1.6f, 0.7f});
        s.change("a crate added", 1);
        JAGE_CHECK(s.img != first);
        yard.world.destroy(added);
        s.change("a crate removed", 1);
        JAGE_CHECK(s.img == first);
        yard.world.set_enabled(subject, false);
        s.change("a crate hidden", 1);
        yard.world.set_enabled(subject, true);
        s.change("a crate shown", 1);
        JAGE_CHECK(s.img == first);

        own.base_color[0] = 0.9f;
        JAGE_CHECK(renderer.materials().add("test/standing-own", own, "Lit", false, false) == material);
        s.change("a material edited in place", 1);
        own.base_color[0] = 0.4f;
        JAGE_CHECK(renderer.materials().add("test/standing-own", own, "Lit", false, false) == material);
        s.change("a material edited back", 1);
        JAGE_CHECK(s.img == first);
        const jage::schema::Vec3 lo = renderer.meshes().mesh(mesh)->bounds_min, hi = renderer.meshes().mesh(mesh)->bounds_max;
        renderer.meshes().set_runtime_bounds(mesh, {lo.x - 0.1f, lo.y, lo.z}, {hi.x, hi.y + 0.2f, hi.z});
        s.change("a mesh's bounds changed in place", 1);
        renderer.meshes().set_runtime_bounds(mesh, lo, hi);
        s.change("a mesh's bounds changed back", 1);
        JAGE_CHECK(s.img == first);
        yard.world.get<rn::MeshRenderer>(subject)->shadow_casting_mode = rn::ShadowCastingMode::Off;
        s.change("a caster switched off", 1);
        JAGE_CHECK(s.img != first);
        yard.world.get<rn::MeshRenderer>(subject)->shadow_casting_mode = rn::ShadowCastingMode::On;
        s.change("a caster switched on", 1);
        JAGE_CHECK(s.img == first);

        // the camera and the sun move no caster
        const jage::schema::Vec3 eye = yard.world.get_read<jage::scene::Transform>(yard.camera)->position;
        yard.world.get<jage::scene::Transform>(yard.camera)->position = {eye.x + 1, eye.y, eye.z - 2};
        s.change("the camera walked", 0);
        yard.world.get<jage::scene::Transform>(yard.camera)->position = eye;
        yard.look(20, -25);
        s.change("the camera turned", 0);
        yard.look(0, -30);
        yard.world.get<jage::scene::Transform>(yard.sun)->rotation = rn::quat_from_euler_degrees(-55, 60, 0);
        s.change("the sun turned", 0);
        yard.world.get<jage::scene::Transform>(yard.sun)->rotation = rn::quat_from_euler_degrees(-40, 30, 0);
        yard.world.get<jage::scene::Transform>(s.lamp)->position.x = 1.5f;
        s.change("the lamp moved", 0);
        yard.world.get<jage::scene::Transform>(s.lamp)->position.x = 0;
        s.change("the lamp moved back", 0);
        JAGE_CHECK(s.img == first);
    }
}

// What renames or moves every caster at once: another camera mask, a moved render origin, another world and back. Each is seen in its own frame and the caches hold after it.
JAGE_TEST(shadows, a_standing_scene_follows_a_mask_a_moved_origin_and_another_world) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    Standing s(renderer, rn::CullStage::Cpu);
    Yard& yard = s.yard;
    s.rest("the first frames");
    const std::vector<std::uint8_t> first = s.img;
    const std::uint32_t all = renderer.stats().instances;
    const auto seen = [&](const char* what) { JAGE_CHECK(s.settle(what).casters_visited >= all); };
    for (std::size_t i = 0; i < yard.crates.size(); i += 2) yard.world.get<rn::MeshRenderer>(yard.crates[i])->layers = 2;
    s.change("every second crate on another layer", static_cast<std::uint32_t>((yard.crates.size() + 1) / 2));
    yard.world.get<rn::Camera>(yard.camera)->layers = 1;
    seen("a mask that leaves them out");
    JAGE_CHECK(s.img != first);
    yard.world.get<rn::Camera>(yard.camera)->layers = 0xFFFFFFFFu;
    seen("the mask back");
    JAGE_CHECK(s.img == first);

    const jage::schema::Vec3 before = renderer.render_origin();
    std::vector<jage::ecs::Entity> moved = yard.crates;
    moved.insert(moved.end(), {yard.floor, yard.camera, s.lamp});
    const auto shift = [&](float x) { for (const jage::ecs::Entity e : moved) yard.world.get<jage::scene::Transform>(e)->position.x += x; };
    yard.world.get<jage::scene::Transform>(yard.camera)->position.x += 4096;
    seen("the origin moved away from the crates");
    JAGE_CHECK(renderer.render_origin().x != before.x);
    yard.world.get<jage::scene::Transform>(yard.camera)->position.x -= 4096;
    seen("the origin moved back");
    JAGE_CHECK(s.img == first);
    shift(4096);
    seen("the origin moved with the crates");
    shift(-4096);
    seen("both moved back");
    JAGE_CHECK(s.img == first);

    // a scene loaded beside it and left again: entity ids repeat between the two worlds
    {
        Standing other(renderer, rn::CullStage::Cpu);
        other.yard.world.get<jage::scene::Transform>(other.yard.crates[7])->position.y += 1;
        const rn::RenderStats f = other.settle("another world");
        JAGE_CHECK(f.instances == all && f.casters_visited >= all && other.img != first);
    }
    seen("the first world again");
    JAGE_CHECK(s.img == first);
}

// What no written chunk of a caster tells, or what lies between two looks: a lamp and the sun switched off over a change, a mesh bound late, a store slot used again, a second view.
JAGE_TEST(shadows, a_standing_scene_follows_switched_lights_a_late_mesh_a_reused_slot_and_a_second_view) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    Standing s(renderer, rn::CullStage::Cpu);
    Yard& yard = s.yard;
    s.rest("the first frames");
    const std::vector<std::uint8_t> first = s.img;
    const jage::ecs::Entity subject = yard.crates[7];  // under the lamp
    const jage::schema::Vec3 at = yard.world.get_read<jage::scene::Transform>(subject)->position;
    const auto move = [&](float by) { yard.world.get<jage::scene::Transform>(subject)->position = {at.x + by, at.y, at.z + by / 2}; };
    // a change's frame and the frames after it without the counters of one view under a sun: the last frame's picture and the change's own counters
    const auto frames = [&](const char* what) {
        yard.world.advance_tick();
        const rn::RenderStats changed = s.frame();
        for (std::uint32_t f = 0; f < rn::local_shadows::kRestFrames + 6; ++f) (void)s.frame();
        const rn::RenderStats still = s.frame();
        std::printf("    %s: %u casters visited, %u picks decided; at rest %u and %u\n", what, changed.casters_visited, changed.shadow_picks_decided, still.casters_visited, still.shadow_picks_decided);
        JAGE_CHECK(still.casters_visited == 0 && still.shadow_picks_decided == 0 && still.cull_compared == 0);
        return changed;
    };

    // the lamp is dark while a crate under it moves: its tile holds the crate's new place when it shines again
    yard.world.set_enabled(s.lamp, false);
    s.change("the lamp switched off", 0);
    move(1.3f);
    s.change("a crate moved under the dark lamp", 1);
    yard.world.set_enabled(s.lamp, true);
    s.change("the lamp switched on", 0);
    JAGE_CHECK(s.img != first);
    // the same with the sun, and the crate back where it stood
    yard.world.set_enabled(yard.sun, false);
    (void)frames("the sun switched off");
    JAGE_CHECK(s.as_uncached("the sun switched off"));
    move(0.0f);
    JAGE_CHECK(frames("a crate moved back without the sun").casters_visited == 1);
    JAGE_CHECK(s.as_uncached("a crate moved back without the sun"));
    yard.world.set_enabled(yard.sun, true);
    s.change("the sun switched on", 0);
    JAGE_CHECK(s.img == first);

    // a renderer whose mesh arrives after it, then another mesh under the same binding: no chunk is written for either
    const jage::ecs::Entity late = yard.box(renderer, {2, 0.8f, -4}, {0.7f, 1.6f, 0.7f});
    constexpr std::uint64_t late_mesh = 0x1a7e0000000000a1ull;  // no yard of this suite binds it
    yard.world.get<rn::MeshRenderer>(late)->mesh.id = late_mesh;
    s.change("a renderer whose mesh has not arrived", 1);
    JAGE_CHECK(s.img == first);
    renderer.bind_mesh(late_mesh, yard.cube);
    s.change("its mesh arrived", 1);
    JAGE_CHECK(s.img != first);
    const std::vector<std::uint8_t> with_cube = s.img;
    renderer.bind_mesh(late_mesh, renderer.meshes().add_primitive("test/standing-late", rn::make_cube(1.5f)));
    s.change("another mesh under its binding", 1);
    JAGE_CHECK(s.img != with_cube);

    // destroyed, and in the same tick another renderer elsewhere takes the slot the store freed
    yard.world.destroy(late);
    const jage::ecs::Entity taker = yard.box(renderer, {-3, 0.8f, -5}, {0.9f, 1.2f, 0.9f});
    const rn::RenderStats taken = s.settle("a crate destroyed and another made in its tick");
    JAGE_CHECK(taken.casters_visited >= 1 && taken.casters_visited <= 2 && s.img != first && s.img != with_cube);
    yard.world.destroy(taker);
    s.change("the other crate destroyed", 1);
    JAGE_CHECK(s.img == first);

    // a second camera beside the first: its render takes the store's writes first or last, the frame camera's caches follow either way
    const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
    const jage::ecs::Entity second = yard.world.create(types);
    yard.world.get<jage::scene::Transform>(second)->position = {0, 9, 2};
    yard.world.get<jage::scene::Transform>(second)->rotation = rn::quat_from_euler_degrees(-45, 0, 0);
    rn::Camera* view = yard.world.get<rn::Camera>(second);
    view->viewport = {0.5f, 0, 0.5f, 1}; view->priority = 1;
    (void)frames("a second view");
    JAGE_CHECK(renderer.stats().cameras == 2 && s.as_uncached("a second view"));
    const std::vector<std::uint8_t> two = s.img;
    JAGE_CHECK(two != first);
    move(1.3f);
    JAGE_CHECK(frames("a crate moved in two views").casters_visited == 1);
    JAGE_CHECK(s.img != two && s.as_uncached("a crate moved in two views"));
    move(0.0f);
    JAGE_CHECK(frames("a crate moved back in two views").casters_visited == 1);
    JAGE_CHECK(s.img == two && s.as_uncached("a crate moved back in two views"));
    yard.world.destroy(second);
    s.change("one view again", 0);
    JAGE_CHECK(s.img == first);
}

// Bug: a cloth whose instance was last compared in a frame without a step counted as standing, and its shadow stood while it waved.
JAGE_TEST(shadows, a_waving_cloths_shadow_follows_it_after_a_compare_in_a_frame_without_a_step) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer& renderer = *d.renderer;
    Standing s(renderer, rn::CullStage::Cpu);
    Yard& yard = s.yard;
    constexpr std::uint64_t cloth_id = 0x1a7e0000000000b1ull, mesh_id = 0x1a7e0000000000b2ull, material_id = 0x1a7e0000000000b3ull, unused_id = 0x1a7e0000000000b4ull;
    // a sheet of 16 by 10 vertices held at its left edge
    rn::PreparedCloth asset;
    asset.id = cloth_id;
    asset.mesh = mesh_id;
    for (unsigned y = 0; y < 10; ++y)
        for (unsigned x = 0; x < 16; ++x) {
            const float u = static_cast<float>(x) / 15.0f, v = static_cast<float>(y) / 9.0f;
            asset.region.positions.push_back({u - 0.5f, 0.5f - v, 0.0f});
            asset.region.uv0.push_back({u, v});
            asset.region.colors.push_back({x == 0 ? 1.0f : 0.0f, 0, 0, 1});
            const unsigned i = y * 16 + x;
            if (x + 1 < 16 && y + 1 < 10) asset.region.indices.insert(asset.region.indices.end(), {i, i + 16, i + 1, i + 1, i + 16, i + 17});
        }
    asset.region.bounds_min = {-0.5f, -0.5f, 0};
    asset.region.bounds_max = {0.5f, 0.5f, 0};
    renderer.bind_mesh(mesh_id, renderer.meshes().add_primitive("test/standing-flag", asset.region));
    renderer.bind_cloth(asset);
    renderer.bind_material(material_id, yard.material);
    const jage::ecs::Entity flag = yard.world.create<jage::scene::Transform, rn::MeshRenderer, rn::Cloth>();
    yard.world.get<jage::scene::Transform>(flag)->position = {0, 3, -6};
    yard.world.get<jage::scene::Transform>(flag)->scale = {3, 3, 3};
    yard.world.get<rn::MeshRenderer>(flag)->mesh.id = mesh_id;
    yard.world.get<rn::MeshRenderer>(flag)->material.id = material_id;
    yard.world.get<rn::Cloth>(flag)->asset.id = cloth_id;
    yard.world.advance_tick();
    const rn::FrameOverride calm = renderer.frame_override();
    renderer.frame_override().wind = true;
    renderer.frame_override().wind_velocity[2] = 9;
    int frames = 0;
    const auto step = [&] { s.cached.time_seconds = ++frames / 30.0; (void)s.frame(); };
    for (int f = 0; f < 10; ++f) step();
    // another binding compares every instance in a frame of the same time, in which the cloth takes no step
    renderer.bind_impostor(unused_id, 0);
    const rn::RenderStats held = s.frame();
    const std::vector<std::uint8_t> before = s.img;
    for (int f = 0; f < 40; ++f) step();
    const bool waved = s.img != before, follows = s.as_uncached("the flag 40 frames after the compare");
    std::printf("    %u instances compared in the frame without a step, the flag %s since, its shadow %s\n", held.cull_compared, waved ? "waved" : "stood", follows ? "follows it" : "stands");
    JAGE_CHECK(held.cull_compared == held.instances && waved && follows);
    renderer.frame_override() = calm;
}

namespace {
// A post on a square slab, its arm on a second joint: a quarter turn of the arm moves its shadow and keeps the posed box.
jage::assets::MeshPrimitive post_with_arm(float arm_width) {
    jage::assets::MeshPrimitive out;
    const auto add = [&out](const jage::assets::Vec3& scale, const jage::assets::Vec3& at, bool arm) {
        const jage::assets::MeshPrimitive part = jage::assets::scaled_primitive(rn::make_cube(1), scale, at);
        const std::uint32_t base = static_cast<std::uint32_t>(out.positions.size());
        const auto append = [](auto& to, const auto& from) { to.insert(to.end(), from.begin(), from.end()); };
        append(out.positions, part.positions);
        append(out.normals, part.normals);
        append(out.tangents, part.tangents);
        append(out.uv0, part.uv0);
        append(out.uv1, part.uv1);
        append(out.colors, part.colors);
        for (const std::uint32_t i : part.indices) out.indices.push_back(base + i);
        for (std::size_t v = 0; v < part.positions.size(); ++v) {
            const std::uint16_t joint = arm ? 1 : 0;
            out.joints.insert(out.joints.end(), {joint, 0, 0, 0});
            out.weights.insert(out.weights.end(), {arm ? 0.75f : 1.0f, arm ? 0.25f : 0.0f, 0.0f, 0.0f});
        }
    };
    add({2, 0.1f, 2}, {0, 0.05f, 0}, false);
    add({0.2f, 2, 0.2f}, {0, 1, 0}, false);
    add({0.7f, 0.3f, arm_width}, {0.65f, 1.5f, 0}, true);
    out.bounds_min = {-1, 0, -1};
    out.bounds_max = {1, 2, 1};
    jage::assets::ShapeFrame& longer = out.shapes.emplace_back();
    longer.name = "Longer";
    for (std::size_t v = 0; v < out.positions.size(); ++v)
        if (out.joints[v * 4] == 1 && out.positions[v].x > 0.65f) longer.deltas.push_back({static_cast<std::uint32_t>(v), {0.8f, 0, 0}, {}, {}});
    return out;
}
// That figure between the crates of the yard, under its sun and its lamp.
struct ArmFigure {
    static constexpr std::uint64_t kMesh = 582301, kMaterial = 582302;
    Standing& s;
    jage::ecs::Entity body;
    rn::GpuMaterial look;
    float turn = 0, longer = 0;  // the arm's degrees and its shape's weight
    explicit ArmFigure(Standing& scene) : s(scene) {
        jage::assets::MeshBlob blob;
        blob.lods.resize(2);
        blob.lods[0].mesh = post_with_arm(0.3f);
        blob.lods[1].mesh = post_with_arm(0.8f);
        blob.lods[1].screen_fraction = 0.05f;
        const jage::assets::Mat4 inverse_bind[2] = {};
        s.r.bind_mesh(kMesh, s.r.meshes().add_primitive("test/post-with-arm", blob.lods[0].mesh));
        JAGE_CHECK(s.r.bind_skin(kMesh, blob, inverse_bind));
        look.sampler = s.r.textures().sampler();
        look.base_color[0] = look.base_color[1] = look.base_color[2] = 0.6f;
        wear();
        s.r.set_pose_source([this](const jage::ecs::World&, jage::ecs::Entity, std::uint64_t, std::span<rn::Mat4> bones) {
            if (bones.size() != 2) return false;
            const float a = turn * 3.14159265f / 180.0f, c = turn == 90 ? 0.0f : std::cos(a), w = turn == 90 ? 1.0f : std::sin(a);
            bones[0] = bones[1] = rn::Mat4{};
            bones[1].m[0] = bones[1].m[10] = c;
            bones[1].m[2] = -w;
            bones[1].m[8] = w;
            return true;
        });
        s.r.set_shape_source([this](const jage::ecs::World&, jage::ecs::Entity, std::span<const jage::schema::StringId>, std::span<float> weights) { std::ranges::fill(weights, longer); });
        body = s.yard.world.create<jage::scene::Transform, rn::MeshRenderer, rn::SkinnedMesh>();
        s.yard.world.get<jage::scene::Transform>(body)->position = {2, 0, -4.5f};
        s.yard.world.get<rn::MeshRenderer>(body)->mesh.id = kMesh;
        s.yard.world.get<rn::MeshRenderer>(body)->material.id = kMaterial;
        rn::set_reference_intensity(*s.yard.world.get<rn::Light>(s.lamp), 20.0f);  // bright enough beside the sun that its shadows show
        s.yard.world.advance_tick();
    }
    ~ArmFigure() { s.r.set_pose_source({}); s.r.set_shape_source({}); }
    ArmFigure(const ArmFigure&) = delete;
    ArmFigure& operator=(const ArmFigure&) = delete;
    void wear() { s.r.bind_material(kMaterial, s.r.materials().add("test/post-with-arm", look, "Lit", false, false)); }
};
}  // namespace

// A skinned figure whose pose stands rests from its second frame on: that one draws it into the static tiles, and no later frame draws a shadow.
JAGE_TEST(shadows, a_skinned_figure_at_rest_keeps_its_drawn_shadow) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    for (const rn::CullStage stage : {rn::CullStage::Cpu, rn::CullStage::Gpu}) {
        Standing s(*d.renderer, stage);
        const ArmFigure figure(s);
        const std::uint32_t first = s.frame().sun_shadow_views_moving, second = s.frame().sun_shadow_views_moving;
        std::uint32_t draws = 0, moving = 0;
        for (int f = 0; f < 4; ++f) {
            const rn::RenderStats st = s.frame();
            draws += st.shadow_draws;
            moving += st.sun_shadow_views_moving + st.local_shadow_views_moving;
        }
        std::printf("    %u and %u of the sun's moving tiles drawn in the first two frames, %u shadow draws and %u moving tiles in the four after them, %u figure skinned\n", first, second, draws, moving, s.r.skin_stats().instances);
        JAGE_CHECK(first > 0 && second == 0 && draws == 0 && moving == 0 && s.r.skin_stats().instances == 1 && s.as_uncached("a standing figure"));
    }
}

// A figure casts each pose in the frame that draws it, the first after a rest too; one that moves from its first frame on draws no static tile of the sun.
JAGE_TEST(shadows, a_skinned_figure_that_begins_to_move_casts_each_pose_in_its_own_frame) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    for (const rn::CullStage stage : {rn::CullStage::Cpu, rn::CullStage::Gpu}) {
        Standing s(*d.renderer, stage);
        s.rest("the yard");
        ArmFigure figure(s);
        std::uint32_t still = 0, sun = 0, lamp = 0, right = 0, other = 0;
        for (int k = 1; k <= 3; ++k) {
            figure.turn = -10.0f * static_cast<float>(k);
            (void)s.frame();
            still += levels_drawn(s.r) + rect_levels(s.r);
        }
        figure.turn = 0;
        s.rest("a standing figure");
        const std::vector<std::uint8_t> before = s.img;
        std::vector<std::vector<std::uint8_t>> seen;
        for (int k = 1; k <= 4; ++k) {
            figure.turn = 20.0f * static_cast<float>(k);
            const rn::RenderStats st = s.frame();
            sun += st.sun_shadow_views_moving > 0 ? 1u : 0u;
            lamp += st.local_shadow_views_moving > 0 ? 1u : 0u;
            seen.push_back(s.img);
        }
        s.rest("the figure stopped");
        const bool stays = s.as_uncached("the final pose at rest");
        for (std::size_t k = 0; k < seen.size(); ++k) {
            figure.turn = 20.0f * static_cast<float>(k + 1);
            s.r.empty_sun_shadow_cache();
            s.cached.local_shadow_cache = false;
            const auto fresh = s.frame();
            JAGE_CHECK(fresh.sun_shadow_views_moving > 0 && levels_drawn(s.r) == levels(s.r));
            right += s.img == seen[k] ? 1u : 0u;
            other += seen[k] != (k == 0 ? before : seen[k - 1]) ? 1u : 0u;
        }
        std::printf("    3 poses from its first frame on draw %u static tiles; 4 after a rest: %u drew a moving tile of the sun, %u of the lamp, %u match a fresh draw, %u another picture than the one before\n", still, sun, lamp, right, other);
        JAGE_CHECK(still == 0 && sun == 4 && lamp == 4 && right == 4 && other == 4 && stays);
    }
}

// A figure at rest that changes once, as under a scrubbed clip: the frame of the change casts the new shadow, of a pose in the same box too.
JAGE_TEST(shadows, a_skinned_figure_at_rest_casts_anew_in_the_frame_of_a_scrubbed_pose_and_of_every_other_change) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    for (const rn::CullStage stage : {rn::CullStage::Cpu, rn::CullStage::Gpu}) {
        Standing s(*d.renderer, stage);
        ArmFigure figure(s);
        jage::ecs::World& world = s.yard.world;
        const auto changed = [&s](const char* what) {
            const std::vector<std::uint8_t> before = s.img;
            (void)s.settle(what);
            JAGE_CHECK(s.img != before);
        };
        s.rest("a standing figure");
        figure.turn = 90;
        changed("a scrubbed pose in the same box");
        figure.turn = 35;
        changed("a scrubbed pose in another box");
        world.get<jage::scene::Transform>(s.yard.crates[2])->position = {0.9f, 0.7f, -3.2f};
        changed("a crate set down beside it");
        figure.longer = 1;
        changed("a shape");
        world.get<rn::SkinnedMesh>(figure.body)->quality = rn::SkinQuality::One;
        changed("one influence");
        world.get<rn::MeshRenderer>(figure.body)->lod_bias = -4;
        changed("another level");
        world.get<jage::scene::Transform>(figure.body)->position.x -= 0.5f;
        changed("a step aside");
        world.get<jage::scene::Transform>(s.yard.sun)->rotation = rn::quat_from_euler_degrees(-40, 50, 0);
        changed("a turned sun");
        world.get<jage::scene::Transform>(s.lamp)->position.x = 1;
        changed("a moved lamp");
        figure.look.flags |= rn::kAlphaClip;
        figure.look.alpha_cutoff = 0.5f;
        figure.look.base_color[3] = 0.1f;
        figure.wear();
        changed("a clipped material");
    }
}

namespace {
// Vegetation cells as the levels see them: what each takes of them is the test's, no plant draws.
struct Cells final : rn::VegetationSource {
    std::function<void(const rn::ShadowView&, rn::VegetationLevel&)> level;
    void collect(rn::Renderer&, const rn::ProceduralView&, std::vector<rn::VegetationDraw>&) override {}
    void collect_casters(rn::Renderer&, const rn::ProceduralView&, std::vector<rn::local_shadows::Box>&) override {}
    void sun_level(const rn::ShadowView& v, rn::VegetationLevel& out) override { if (level) level(v, out); }
    void collect_shadows(rn::Renderer&, std::span<const rn::ProceduralShadowView>, std::vector<std::vector<rn::VegetationDraw>>&) override {}
    [[nodiscard]] bool sways(const rn::Renderer&) const noexcept override { return false; }
};
// The cells of a renderer the suite shares, for one test
struct WithCells {
    rn::Renderer& r;
    Cells cells;
    explicit WithCells(rn::Renderer& renderer) : r(renderer) { r.set_vegetation_source(&cells); }
    ~WithCells() { r.set_vegetation_source(nullptr); }
    WithCells(const WithCells&) = delete;
    WithCells& operator=(const WithCells&) = delete;
};
}  // namespace

// Plants that rest in a level and sway a texel in eight frames: it draws one of its eight bands anew in every frame, all of them in eight, and its neighbour never the same one.
JAGE_TEST(shadows, a_level_whose_plants_turn_draws_another_eighth_of_itself_in_every_frame) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    Yard yard(renderer);
    WithCells with(renderer);
    with.cells.level = [](const rn::ShadowView& v, rn::VegetationLevel& out) { out.turn = v.level != 0 ? 1.0f : 0.0f; };
    std::string error;
    std::vector<std::uint8_t> img, ref;
    JAGE_CHECK(renderer.render_to_image(yard.world, yard_settings(), img, error) && renderer.render_to_image(yard.world, yard_settings(), img, error));
    std::uint32_t whole = 0, wrong = 0, together = 0;
    std::map<std::uint32_t, std::set<std::uint32_t>> bands;  // per level the rows its bands began at
    for (int f = 0; f < 8; ++f) {
        JAGE_CHECK(renderer.render_to_image(yard.world, yard_settings(), img, error));
        whole += levels_drawn(renderer);
        std::map<std::uint32_t, std::uint32_t> now;
        std::uint64_t texels = 0;
        for (const rn::ShadowView& v : renderer.shadow_views()) {
            if (v.kind != 0 || !v.rect || !v.render) continue;
            wrong += v.level == 0 || v.clip_x != 0 || v.clip_w != v.size || v.clip_h != v.size / rn::kSunTurnBands || now.contains(v.level) ? 1u : 0u;
            now[v.level] = v.clip_y / std::max(v.clip_h, 1u);
            bands[v.level].insert(v.clip_y);
            texels += static_cast<std::uint64_t>(v.clip_w) * v.clip_h;
        }
        wrong += now.size() + 1 != levels(renderer) || texels != renderer.stats().sun_shadow_texels_rendered ? 1u : 0u;
        for (const auto& [level, band] : now) together += now.contains(level + 1) && now[level + 1] == band ? 1u : 0u;
    }
    std::size_t all = 0;
    for (const auto& [level, rows] : bands) all += rows.size() == rn::kSunTurnBands ? 1u : 0u;
    JAGE_CHECK(uncached_image(renderer, yard, ref));
    std::printf("    eight frames of %u levels: %u drawn whole, %zu took every band, %u bands of another form, %u beside the same band of a neighbour; the last frame %s the uncached one\n", levels(renderer), whole, all, wrong, together,
                img == ref ? "equals" : "differs from");
    JAGE_CHECK(levels(renderer) >= 3 && whole == 0 && wrong == 0 && together == 0 && all + 1 == levels(renderer) && img == ref);
}

// The bands keep to the pace of the plants' way, share them evenly, travel with what the tile holds so that no row waits longer than a round, and a way of a texel in one frame draws the level whole.
JAGE_TEST(shadows, the_bands_of_a_level_keep_the_pace_of_its_plants_and_share_them_evenly) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    Yard yard(renderer);
    WithCells with(renderer);
    // sixteen blocks in a line along the yard's sun: a small part of the far level's rows, and every one in the same columns
    std::vector<rn::local_shadows::Box> grove;
    for (int k = 4; k < 20; ++k) grove.push_back({{-0.433f * static_cast<float>(k) - 0.25f, 0.0f, -0.75f * static_cast<float>(k) - 0.25f}, {-0.433f * static_cast<float>(k) + 0.25f, 0.5f, -0.75f * static_cast<float>(k) + 0.25f}});
    float pace = 0.25f;
    with.cells.level = [&](const rn::ShadowView&, rn::VegetationLevel& out) { out.turn = pace; out.resting = grove; out.work.assign(grove.size(), 10); };
    const auto held = [](const rn::ShadowView& v) { return v.kind == 0 && v.layer != 2 && !v.strip; };
    const auto meeting = [&](const rn::ShadowView& v, std::uint32_t r0, std::uint32_t r1) {
        std::uint32_t n = 0;
        for (const rn::local_shadows::Box& b : grove) {
            float least = 1e9f, most = -1e9f;
            for (int k = 0; k < 8; ++k) {
                const float p[3] = {((k & 1) != 0 ? b.hi.x : b.lo.x) - v.sphere_centre.x, ((k & 2) != 0 ? b.hi.y : b.lo.y) - v.sphere_centre.y, ((k & 4) != 0 ? b.hi.z : b.lo.z) - v.sphere_centre.z};
                const float y = v.view_projection.at(1, 0) * p[0] + v.view_projection.at(1, 1) * p[1] + v.view_projection.at(1, 2) * p[2] + v.view_projection.at(1, 3), row = (1 - y) * 0.5f * static_cast<float>(v.size);
                least = std::min(least, row);
                most = std::max(most, row);
            }
            n += most > static_cast<float>(r0) && least < static_cast<float>(r1) ? 1u : 0u;
        }
        return n;
    };
    std::string error;
    std::vector<std::uint8_t> img, ref;
    renderer.empty_sun_shadow_cache();
    JAGE_CHECK(renderer.render_to_image(yard.world, yard_settings(), img, error));
    const std::uint32_t n = levels(renderer);
    std::uint32_t bands = 0, whole = 0, twice = 0, missed = 0, heaviest = 0, even = 0;
    std::map<std::uint32_t, std::vector<std::uint32_t>> times;  // per level how often each row drew
    for (int f = 0; f < 32; ++f) {
        JAGE_CHECK(renderer.render_to_image(yard.world, yard_settings(), img, error));
        whole += levels_drawn(renderer);
        for (const rn::ShadowView& v : renderer.shadow_views()) {
            if (v.kind != 0 || !v.rect || !v.render) continue;
            ++bands;
            std::vector<std::uint32_t>& rows = times[v.level];
            rows.resize(v.size, 0);
            for (std::uint32_t r = v.clip_y; r < v.clip_y + v.clip_h; ++r) ++rows[r];
            if (v.level + 1 == n) heaviest = std::max(heaviest, meeting(v, v.clip_y, v.clip_y + v.clip_h));
        }
    }
    for (const auto& [level, rows] : times) for (const std::uint32_t k : rows) { twice += k > 1 ? 1u : 0u; missed += k == 0 ? 1u : 0u; }
    for (const rn::ShadowView& v : renderer.shadow_views()) if (held(v) && v.level + 1 == n) for (std::uint32_t b = 0; b < rn::kSunTurnBands; ++b) even = std::max(even, meeting(v, v.size * b / rn::kSunTurnBands, v.size * (b + 1) / rn::kSunTurnBands));
    std::printf("    32 frames of %u levels at a quarter band a frame: %u bands, %u levels whole, %u rows drawn twice, %u never; the heaviest band of the last level meets %u of the 16 blocks, bands of one height %u\n", n, bands, whole, twice, missed,
                heaviest, even);
    JAGE_CHECK(n >= 3 && times.size() == n && bands <= 8 * n && whole == 0 && twice == 0 && missed == 0 && heaviest > 0 && heaviest * 2 <= even);
    // a band a frame while the camera walks: the age of every row of what the levels hold
    pace = 1.0f;
    std::map<std::uint32_t, std::map<std::int64_t, int>> drawn;
    int oldest = 0;
    std::uint32_t steps = 0;
    for (int f = 0; f < 48; ++f) {
        jage::schema::Vec3& eye = yard.world.get<jage::scene::Transform>(yard.camera)->position;
        eye.x += 0.04f;
        eye.z -= 0.07f;
        yard.world.advance_tick();
        JAGE_CHECK(renderer.render_to_image(yard.world, yard_settings(), img, error));
        for (const rn::ShadowView& v : renderer.shadow_views()) {
            if (!held(v)) continue;
            std::map<std::int64_t, int>& rows = drawn[v.level];
            steps += v.scroll && v.scroll_y != 0 ? 1u : 0u;
            for (std::uint32_t r = 0; r < v.size; ++r) { const auto [at, fresh] = rows.try_emplace(static_cast<std::int64_t>(r) - v.grid_y, f); if (v.render && !fresh) at->second = f; }
        }
        for (const rn::ShadowView& v : renderer.shadow_views()) {
            if (v.kind != 0 || !v.rect || !v.render || v.clip_w != v.size) continue;
            for (std::uint32_t r = v.clip_y; r < v.clip_y + v.clip_h; ++r) drawn[v.level][static_cast<std::int64_t>(r) - v.grid_y] = f;
        }
        for (const rn::ShadowView& v : renderer.shadow_views()) if (held(v)) for (std::uint32_t r = 0; r < v.size; ++r) oldest = std::max(oldest, f - drawn[v.level][static_cast<std::int64_t>(r) - v.grid_y]);
    }
    JAGE_CHECK(uncached_image(renderer, yard, ref));
    std::printf("    48 frames walking at a band a frame: %u steps of a level along its rows, the oldest row waited %d frames; the last frame %s the uncached one\n", steps, oldest, img == ref ? "equals" : "differs from");
    JAGE_CHECK(steps > 0 && oldest >= 7 && oldest <= 10 && img == ref);
    pace = 8.0f;
    JAGE_CHECK(renderer.render_to_image(yard.world, yard_settings(), img, error) && renderer.render_to_image(yard.world, yard_settings(), img, error));
    JAGE_CHECK(levels_drawn(renderer) == levels(renderer));
}

// A trunk spans many rows and few columns: a level of tall plants that stand across the light turns by columns, which miss none and travel with a walk.
JAGE_TEST(shadows, tall_plants_across_the_light_turn_by_columns) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    Yard yard(renderer);
    WithCells with(renderer);
    std::vector<rn::local_shadows::Box> grove;
    float pace = 0.25f;
    with.cells.level = [&](const rn::ShadowView&, rn::VegetationLevel& out) { out.turn = grove.empty() ? 0.0f : pace; out.resting = grove; out.work.assign(grove.size(), 10); };
    std::string error;
    std::vector<std::uint8_t> img, ref;
    renderer.empty_sun_shadow_cache();
    JAGE_CHECK(renderer.render_to_image(yard.world, yard_settings(), img, error));
    const std::uint32_t last = levels(renderer) - 1;
    const auto held = [&](const rn::ShadowView& v) { return v.kind == 0 && v.layer != 2 && !v.strip && v.level == last; };
    for (const rn::ShadowView& v : renderer.shadow_views()) {
        if (!held(v)) continue;
        const float l = std::hypot(v.forward.x, v.forward.z), x = -v.forward.z / l, z = v.forward.x / l;
        for (int k = 0; k < 16; ++k) {
            const float a = static_cast<float>(k) - 7.5f;
            grove.push_back({{x * a - 0.1f, 0.0f, z * a - 0.1f}, {x * a + 0.1f, 4.0f, z * a + 0.1f}});
        }
    }
    JAGE_CHECK(grove.size() == 16);
    const auto meeting = [&](const rn::ShadowView& v) {
        std::uint32_t n = 0;
        for (const rn::local_shadows::Box& b : grove) {
            float least = 1e9f, most = -1e9f;
            for (int k = 0; k < 8; ++k) {
                const float p[3] = {((k & 1) != 0 ? b.hi.x : b.lo.x) - v.sphere_centre.x, ((k & 2) != 0 ? b.hi.y : b.lo.y) - v.sphere_centre.y, ((k & 4) != 0 ? b.hi.z : b.lo.z) - v.sphere_centre.z};
                const float at = v.view_projection.at(0, 0) * p[0] + v.view_projection.at(0, 1) * p[1] + v.view_projection.at(0, 2) * p[2] + v.view_projection.at(0, 3), column = (1 + at) * 0.5f * static_cast<float>(v.size);
                least = std::min(least, column);
                most = std::max(most, column);
            }
            n += most > static_cast<float>(v.clip_x) && least < static_cast<float>(v.clip_x + v.clip_w) ? 1u : 0u;
        }
        return n;
    };
    std::uint32_t bands = 0, rows = 0, twice = 0, missed = 0, heaviest = 0;
    std::vector<std::uint32_t> times;  // how often each column drew
    for (int f = 0; f < 32; ++f) {
        JAGE_CHECK(renderer.render_to_image(yard.world, yard_settings(), img, error));
        for (const rn::ShadowView& v : renderer.shadow_views()) {
            if (v.kind != 0 || !v.rect || !v.render || v.level != last) continue;
            ++bands;
            rows += v.clip_h != v.size ? 1u : 0u;
            times.resize(v.size, 0);
            for (std::uint32_t c = v.clip_x; c < v.clip_x + v.clip_w; ++c) ++times[c];
            heaviest = std::max(heaviest, meeting(v));
        }
    }
    for (const std::uint32_t k : times) { twice += k > 1 ? 1u : 0u; missed += k == 0 ? 1u : 0u; }
    std::printf("    32 frames at a quarter band a frame: %u bands of the last level, %u of them no columns, %u columns drawn twice, %u never; the heaviest meets %u of the 16 blocks, a row of them all 16\n", bands, rows, twice, missed, heaviest);
    JAGE_CHECK(bands > 0 && bands <= 8 && rows == 0 && twice == 0 && missed == 0 && heaviest > 0 && heaviest <= 8);
    // a band a frame while the camera walks: the age of every column of what the level holds
    pace = 1.0f;
    std::map<std::int64_t, int> drawn;
    int oldest = 0;
    std::uint32_t steps = 0;
    for (int f = 0; f < 48; ++f) {
        jage::schema::Vec3& eye = yard.world.get<jage::scene::Transform>(yard.camera)->position;
        eye.x += 0.04f;
        eye.z -= 0.07f;
        yard.world.advance_tick();
        JAGE_CHECK(renderer.render_to_image(yard.world, yard_settings(), img, error));
        for (const rn::ShadowView& v : renderer.shadow_views()) {
            if (!held(v)) continue;
            steps += v.scroll && v.scroll_x != 0 ? 1u : 0u;
            for (std::uint32_t c = 0; c < v.size; ++c) { const auto [at, fresh] = drawn.try_emplace(static_cast<std::int64_t>(c) + v.grid_x, f); if (v.render && !fresh) at->second = f; }
        }
        for (const rn::ShadowView& v : renderer.shadow_views())
            if (v.kind == 0 && v.rect && v.render && v.level == last && v.clip_h == v.size)
                for (std::uint32_t c = v.clip_x; c < v.clip_x + v.clip_w; ++c) drawn[static_cast<std::int64_t>(c) + v.grid_x] = f;
        for (const rn::ShadowView& v : renderer.shadow_views()) if (held(v)) for (std::uint32_t c = 0; c < v.size; ++c) oldest = std::max(oldest, f - drawn[static_cast<std::int64_t>(c) + v.grid_x]);
    }
    JAGE_CHECK(uncached_image(renderer, yard, ref));
    std::printf("    48 frames walking at a band a frame: %u steps of the level along its columns, the oldest column waited %d frames; the last frame %s the uncached one\n", steps, oldest, img == ref ? "equals" : "differs from");
    JAGE_CHECK(steps > 0 && oldest >= 7 && oldest <= 10 && img == ref);
}

JAGE_TEST(shadows, a_scroll_between_updates_names_the_camera_and_no_interval) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    Yard yard(renderer);
    WithCells with(renderer);
    with.cells.level = [](const rn::ShadowView& v, rn::VegetationLevel& out) {
        if (v.level != 2) return;
        out.moving.push_back({{-0.05f, 0, 5.95f}, {0.05f, 0.1f, 6.05f}});
        out.moving_keys.push_back(1);
    };
    auto s = yard_settings();
    s.sun_shadow_update = 8;
    s.view_work = true;
    std::string error;
    std::vector<std::uint8_t> image;
    // Once the moving tile has been kept, its next ordinary redraw starts a four-frame interval.
    bool kept = false;
    jage::schema::Vec3 step{};
    for (int i = 0; i < 8 && step.x == 0; ++i) {
        JAGE_CHECK(renderer.render_to_image(yard.world, s, image, error));
        float texel = 0;  // the level's own, which its kept depths scroll by
        for (const auto& v : renderer.shadow_views()) if (v.kind == 0 && v.level == 2 && v.layer != 2 && !v.strip) texel = v.texel_world;
        for (const auto& v : renderer.shadow_views()) {
            if (v.kind != 0 || v.level != 2 || v.layer != 2) continue;
            if (!v.render) kept = true;
            else if (kept) {
                const auto dir = v.forward;
                const float scale = texel / std::sqrt(dir.x * dir.x + dir.z * dir.z);
                step = {-dir.z * scale, 0, dir.x * scale};
            }
        }
    }
    JAGE_CHECK(step.x != 0);
    if (step.x == 0) return;
    auto& eye = *yard.world.get<jage::scene::Transform>(yard.camera);
    eye.position.x += step.x;
    eye.position.z += step.z;
    yard.world.advance_tick();
    JAGE_CHECK(renderer.render_to_image(yard.world, s, image, error));
    bool scrolled = false;
    for (const auto& v : renderer.shadow_views()) if (v.kind == 0 && v.level == 2 && v.scroll) scrolled = true;
    const auto row = renderer.take_view_work(2);
    JAGE_CHECK(scrolled && row.find("sun") && !row.find("error"));
    bool found = false;
    if (row.find("sun")) for (const auto& ring : row.find("sun")->as_array()) {
        if (ring.find("level")->as_uint() != 2 || (ring.find("layer_mask")->as_uint() & 4u) == 0) continue;
        const auto flags = ring.find("reason_mask")->as_uint();
        found = (flags & rn::ViewWork::Camera) != 0 && (flags & rn::ViewWork::Interval) == 0;
    }
    JAGE_CHECK(found);
}

// Plants that move in the blend between two levels: where the levels' moving tiles are kept over frames, both draw in the same ones.
JAGE_TEST(shadows, plants_that_move_in_the_blend_between_two_levels_draw_both_moving_tiles_in_one_frame) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    Yard yard(renderer);
    WithCells with(renderer);
    std::string error;
    std::vector<std::uint8_t> img;
    rn::RenderSettings s = yard_settings();
    s.sun_shadow_update = 8;
    s.view_work = true;
    std::uint32_t forced = 0;
    JAGE_CHECK(renderer.render_to_image(yard.world, s, img, error));
    // a block before the camera, in the middle of the blend from level 1 into level 2
    const rn::ShadowView one = renderer.shadow_views()[1];
    const float away = (0.87f * one.sphere_radius + one.blend_end) / 2;
    const jage::schema::Vec3 at{one.sphere_centre.x, 0, one.sphere_centre.z - std::sqrt(std::max(away * away - one.sphere_centre.y * one.sphere_centre.y, 0.0f))};
    std::uint32_t apart[2] = {0, 0}, drawn[2] = {0, 0}, kept[2] = {0, 0};
    for (int k = 0; k < 2; ++k) {
        // first as far as the blend, then a block under the eye, which the blend does not reach
        const float z = k == 0 ? at.z : one.sphere_centre.z;
        with.cells.level = [&at, z](const rn::ShadowView&, rn::VegetationLevel& out) {
            out.moving.push_back({{at.x - 0.05f, 0.0f, z - 0.05f}, {at.x + 0.05f, 0.1f, z + 0.05f}});
            out.moving_keys.push_back(1);
        };
        for (int f = 0; f < 2; ++f) JAGE_CHECK(renderer.render_to_image(yard.world, s, img, error));
        for (int f = 0; f < 16; ++f) {
            JAGE_CHECK(renderer.render_to_image(yard.world, s, img, error));
            const rn::SunShadowState st = renderer.sun_shadow_state();
            if (st.suns.empty() || st.suns.front().levels.size() < 3) continue;
            const rn::SunShadowLevelState &a = st.suns.front().levels[1], &b = st.suns.front().levels[2];
            if (k == 0 && b.moving_drawn) {
                const auto report = renderer.take_view_work(1);
                JAGE_CHECK(report.find("sun") && !report.find("error"));
                if (report.find("sun")) for (const auto& ring : report.find("sun")->as_array()) {
                    if (ring.find("level")->as_uint() != 2) continue;
                    const auto flags = ring.find("reason_mask")->as_uint();
                    if ((flags & rn::ViewWork::Interval) == 0) for (const auto& reason : ring.find("reasons")->as_array())
                        if (reason.as_string() == "moving_refresh") ++forced;
                }
            }
            apart[k] += a.moving_drawn != b.moving_drawn ? 1u : 0u;
            drawn[k] += b.moving_drawn ? 1u : 0u;
            kept[k] += b.moving && !b.moving_drawn ? 1u : 0u;
        }
    }
    std::printf("    16 frames at an interval of 2 and 4: a block %.1f m off in the blend: %u frames with one of the two tiles alone, level 2 drawn in %u and kept in %u; under the eye: %u, %u and %u\n", static_cast<double>(away),
                apart[0], drawn[0], kept[0], apart[1], drawn[1], kept[1]);
    JAGE_CHECK(apart[0] == 0 && drawn[0] == 8 && kept[0] == 8 && apart[1] == 4 && drawn[1] == 4 && kept[1] == 12);
    JAGE_CHECK(forced == 4);
}

// Shading-only edits on an opaque caster leave cached sun shadow tiles intact; alpha-clip changes redraw its rects.
JAGE_TEST(shadows, editing_an_opaque_materials_smoothness_draws_no_shadow_tiles_while_alpha_clip_does) {
    Device& d = device();
    if (!jage::test::require_graphics_device(d.renderer, "renderer")) return;
    rn::Renderer& renderer = *d.renderer;
    Yard yard(renderer);
    std::string error;
    std::vector<std::uint8_t> img;
    JAGE_CHECK(renderer.render_to_image(yard.world, yard_settings(), img, error));
    JAGE_CHECK(renderer.render_to_image(yard.world, yard_settings(), img, error));
    JAGE_CHECK(levels_drawn(renderer) == 0 && rect_levels(renderer) == 0 && moving_drawn(renderer) == 0);

    rn::GpuMaterial m = *renderer.materials().record(yard.material);
    m.smoothness = 0.85f;
    const std::uint32_t idx = renderer.materials().add("test/sun-cache-grey", m, "Lit", false, false);
    JAGE_CHECK(idx == yard.material);
    JAGE_CHECK(renderer.render_to_image(yard.world, yard_settings(), img, error));
    const std::uint32_t smooth_whole = levels_drawn(renderer), smooth_rects = rect_levels(renderer), smooth_moving = moving_drawn(renderer);

    m.flags |= rn::kAlphaClip;
    m.alpha_cutoff = 0.25f;
    JAGE_CHECK(renderer.materials().add("test/sun-cache-grey", m, "Lit", false, false) == yard.material);
    JAGE_CHECK(renderer.render_to_image(yard.world, yard_settings(), img, error));
    const std::uint32_t clip_drawn = levels_drawn(renderer) + rect_levels(renderer), clip_moving = moving_drawn(renderer);
    std::printf("    smoothness edit: whole=%u rects=%u moving=%u; alpha-clip edit: static=%u moving=%u\n",
                smooth_whole, smooth_rects, smooth_moving, clip_drawn, clip_moving);
    JAGE_CHECK(smooth_whole == 0 && smooth_rects == 0 && smooth_moving == 0 && clip_drawn > 0 && clip_moving == 0);
}
