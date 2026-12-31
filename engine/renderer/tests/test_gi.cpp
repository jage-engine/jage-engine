#include "jage/renderer/scene_clipmap_scene.hpp"
// The GI scenes and their CPU reference (manual 15, "GI scenes and the reference").
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "mesh_census.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/mesh.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/scene/components.hpp"
#include "jage/renderer/camera.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/gi_scene.hpp"
#include "jage/renderer/graph_materials.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/renderer/scene_clipmap.hpp"
#include "jage/renderer/scene_clipmap_walk.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/shadergraph/material.hpp"
#include "jage/shadergraph/tools.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "jage_gi_setup.hpp"
#include "jage/test/timing.hpp"
#include "jage/test/tolerance.hpp"

namespace rn = jage::renderer;

// A closed room whose every wall has albedo 0.5 and emission 1: each wall's irradiance over pi is 1 / (1 - 0.5) = 2.
JAGE_TEST(gi, the_reference_meets_the_furnaces_closed_form_within_one_percent) {
    const rn::GiSceneDesc d = rn::gi_scene_desc(rn::GiSceneKind::Furnace);
    for (const rn::GiPoint& p : d.points) {
        const std::array<double, 3> e = rn::gi_reference(d, p);
        std::printf("    furnace %s: %.6f %.6f %.6f (closed form 2)\n", p.name.c_str(), e[0], e[1], e[2]);
        for (const double v : e) JAGE_CHECK(std::fabs(v - 2.0) <= 0.02);
    }
}

// The same scene, point and options give the same doubles.
JAGE_TEST(gi, the_reference_is_the_same_doubles_on_two_runs) {
    const rn::GiSceneDesc d = rn::gi_scene_desc(rn::GiSceneKind::Bleed);
    rn::GiReferenceOptions o;
    o.paths = 512;
    const std::array<double, 3> a = rn::gi_reference(d, d.points.front(), o), b = rn::gi_reference(d, d.points.front(), o);
    std::printf("    bleed floor: %.17g %.17g %.17g\n", a[0], a[1], a[2]);
    JAGE_CHECK(a == b && a[0] > a[1]);
    // the 512-path values within relative 1e-9 of their reference on every machine
    JAGE_CHECK(jage::test::check_within_reference(std::string(JAGE_RENDERER_REFS) + "/gi_bleed.f64", a, jage::test::Tolerance{0, 1e-9, 0}));
}

// A point facing a 4 x 3 m sunlit wall 2 m away, one bounce: the wall's radiance (albedo x the sun's record colour x n . s) times its
// view factor, so a stray factor of pi or a uniform direction density fails (manual 15, "GI scenes and the reference").
JAGE_TEST(gi, the_reference_meets_a_walls_view_factor_under_the_sun) {
    rn::GiSceneDesc d;
    rn::GiBox wall;
    wall.lo = {-2, 0, -0.25}; wall.hi = {2, 3, 0}; wall.albedo = {0.5, 0.5, 0.5};
    rn::GiBox plate;
    plate.lo = {-0.005, 1.495, 2}; plate.hi = {0.005, 1.505, 2.01}; plate.albedo = {0, 0, 0};
    d.boxes = {wall, plate};
    d.sun = true; d.sun_pitch = -40; d.sun_yaw = 30; d.sun_color = {1, 1, 1};
    const rn::GiPoint p{"facing the wall", {0, 1.5, 2}, {0, 0, -1}};
    rn::GiReferenceOptions o;
    o.paths = 65536;
    o.bounces = 1;
    const std::array<double, 3> e = rn::gi_reference(d, p, o);
    // the view factor of a rectangle parallel to a small surface whose normal meets one of its corners, summed over four rectangles
    const auto corner = [](double a, double b, double c) {
        const double x = a / c, y = b / c, pi = 3.14159265358979323846;
        return (x / std::sqrt(1 + x * x) * std::atan(y / std::sqrt(1 + x * x)) + y / std::sqrt(1 + y * y) * std::atan(x / std::sqrt(1 + y * y))) / (2 * pi);
    };
    const double view = 2 * corner(2, 1.5, 2) + 2 * corner(2, 1.5, 2);
    rn::Light sun;
    sun.kind = rn::LightKind::Directional; sun.intensity = d.sun_lux; sun.color = {1, 1, 1, 1};
    const std::array<double, 3> s = rn::gi_sun_direction(d);
    const double expected = 0.5 * static_cast<double>(rn::light_shader_intensity(sun)) * s[2] * view;
    std::printf("    view factor %.6f, n.s %.4f: reference %.6f against %.6f (%.3f %%)\n", view, s[2], e[0], expected, (e[0] / expected - 1) * 100);
    JAGE_CHECK(s[2] > 0.3 && std::fabs(e[0] / expected - 1) < 0.02 && e[0] == e[1] && e[1] == e[2]);
}

// two-walls (r37): the floor strip 0.5 m from the red wall takes more red than blue from the two lit walls.
JAGE_TEST(gi, the_two_walls_strip_takes_red_over_blue) {
    const rn::GiSceneDesc d = rn::gi_scene_desc(rn::GiSceneKind::TwoWalls);
    rn::GiReferenceOptions o;
    o.paths = 16384;
    std::array<double, 3> mean{};
    for (const rn::GiPoint& p : d.points) {
        const std::array<double, 3> e = rn::gi_reference(d, p, o);
        for (std::size_t k = 0; k < 3; ++k) mean[k] += e[k] / static_cast<double>(d.points.size());
    }
    std::printf("    two-walls strip mean %.6g %.6g %.6g: red over blue %.4f\n", mean[0], mean[1], mean[2], mean[0] / mean[2]);
    JAGE_CHECK(d.points.size() == 5 && mean[0] > 1.5 * mean[2]);
}

// No two static boxes of a scene share a face plane over a shared area facing the same way (a renderer's z-fight and the reference's
// tie), and the floors under the points are the albedo their rows assume.
JAGE_TEST(gi, every_scene_has_one_surface_a_plane_and_its_floors_at_their_albedo) {
    for (const rn::GiSceneKind k : rn::gi_scene_kinds()) {
        const rn::GiSceneDesc d = rn::gi_scene_desc(k);
        std::uint32_t shared = 0;
        for (std::size_t i = 0; i < d.boxes.size(); ++i) for (std::size_t j = i + 1; j < d.boxes.size(); ++j) {
            const rn::GiBox& a = d.boxes[i];
            const rn::GiBox& b = d.boxes[j];
            if (a.dynamic || b.dynamic) continue;
            for (std::size_t axis = 0; axis < 3; ++axis) {
                const std::size_t u = (axis + 1) % 3, v = (axis + 2) % 3;
                const double du = std::min(a.hi[u], b.hi[u]) - std::max(a.lo[u], b.lo[u]), dv = std::min(a.hi[v], b.hi[v]) - std::max(a.lo[v], b.lo[v]);
                if (du <= 1e-9 || dv <= 1e-9) continue;
                if (a.hi[axis] == b.hi[axis] || a.lo[axis] == b.lo[axis]) ++shared;
            }
        }
        if (shared != 0) std::printf("    %s: %u face planes shared by two boxes\n", std::string(rn::gi_scene_kind_name(k)).c_str(), shared);
        JAGE_CHECK(shared == 0);
    }
    const auto floor_albedo = [](rn::GiSceneKind k, const char* point) {
        const rn::GiSceneDesc d = rn::gi_scene_desc(k);
        for (const rn::GiPoint& p : d.points) {
            if (p.name != point) continue;
            const std::array<double, 3> below{p.position[0] - p.normal[0] * 1e-4, p.position[1] - p.normal[1] * 1e-4, p.position[2] - p.normal[2] * 1e-4};
            for (const rn::GiBox& b : d.boxes) {
                bool inside = !b.dynamic;
                for (std::size_t q = 0; q < 3; ++q) inside = inside && below[q] >= b.lo[q] && below[q] <= b.hi[q];
                if (inside) return b.albedo[0];
            }
        }
        return -1.0;
    };
    JAGE_CHECK(floor_albedo(rn::GiSceneKind::Box, "floor centre") == 0.5 && floor_albedo(rn::GiSceneKind::BoxWhite, "floor centre") == 1.0);
    JAGE_CHECK(floor_albedo(rn::GiSceneKind::Lamp, "floor centre") == 0.5 && floor_albedo(rn::GiSceneKind::Door, "floor centre") == 0.5);
    JAGE_CHECK(floor_albedo(rn::GiSceneKind::Doorway, "lit floor") == 0.5 && floor_albedo(rn::GiSceneKind::Doorway, "dark floor far") == 0.5);
}

// Every scene has boxes and points, each point on a surface with free space along its normal; the suns fall where the scenes need them.
JAGE_TEST(gi, every_scene_puts_its_points_in_free_space_and_its_sun_where_it_needs_it) {
    for (const rn::GiSceneKind k : rn::gi_scene_kinds()) {
        const rn::GiSceneDesc d = rn::gi_scene_desc(k);
        JAGE_CHECK(!d.boxes.empty() && !d.points.empty());
        for (const rn::GiPoint& p : d.points) {
            const std::array<double, 3> above{p.position[0] + p.normal[0] * 0.01, p.position[1] + p.normal[1] * 0.01, p.position[2] + p.normal[2] * 0.01};
            const double free = rn::gi_box_distance(d, above), at = rn::gi_box_distance(d, p.position);
            if (!(free > 0 && std::fabs(at) < 1e-6)) std::printf("    %s / %s: %.4f free, %.6f from a surface\n", std::string(rn::gi_scene_kind_name(k)).c_str(), p.name.c_str(), free, at);
            JAGE_CHECK(free > 0 && std::fabs(at) < 1e-6);
        }
    }
    const std::array<double, 3> bleed = rn::gi_sun_direction(rn::gi_scene_desc(rn::GiSceneKind::Bleed));
    const std::array<double, 3> box = rn::gi_sun_direction(rn::gi_scene_desc(rn::GiSceneKind::Box));
    const std::array<double, 3> doorway = rn::gi_sun_direction(rn::gi_scene_desc(rn::GiSceneKind::Doorway));
    std::printf("    to the sun: bleed %.3f %.3f %.3f, box %.3f %.3f %.3f, doorway %.3f %.3f %.3f\n", bleed[0], bleed[1], bleed[2], box[0], box[1], box[2], doorway[0], doorway[1], doorway[2]);
    JAGE_CHECK(bleed[1] > 0.5 && bleed[2] > 0.5);  // onto the red wall's +z face
    JAGE_CHECK(box[1] > 0.95 && doorway[1] > 0.95);  // through the roof openings onto the floors
    const std::array<double, 3> door = rn::gi_sun_direction(rn::gi_scene_desc(rn::GiSceneKind::Door));
    const std::array<double, 3> thin = rn::gi_sun_direction(rn::gi_scene_desc(rn::GiSceneKind::ThinWallsPanel));
    const rn::GiSceneDesc two = rn::gi_scene_desc(rn::GiSceneKind::TwoWalls);
    JAGE_CHECK(!two.sun && two.lights.size() == 1 && two.sky[0] == 0);  // one light on the walls' mid-plane lights both, under a black sky
    JAGE_CHECK(door[2] > 0.5 && thin[2] > 0.5);  // through the door; onto the panels' +z faces
}

// Every scene builds into a renderer's world and draws a frame; the movers and the door step.
JAGE_TEST(gigpu, every_gi_scene_builds_and_draws) {
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("renderer-gi-tests", true);
    if (!jage::test::require_graphics_device(dev, "the GI scenes")) return;
    // without the clipmap the sky lights the closed rooms (its off state): the burnt-out bound needs it
    const std::string refused = rn::feature_refusal(dev->capabilities(), "gi.scene_clipmap");
    if (!refused.empty()) std::printf("    %s: the burnt-out bound skipped\n", refused.c_str());
    const bool clipmap = refused.empty();
    for (const rn::GiSceneKind k : rn::gi_scene_kinds()) {
        rn::Renderer renderer(*dev);
        std::string error;
        JAGE_CHECK(renderer.init(error));
        jage::ecs::World world;
        rn::GiScene scene;
        JAGE_CHECK(rn::build_gi_scene(renderer, world, k, scene, error));
        if (!error.empty()) std::printf("    %s: %s\n", std::string(rn::gi_scene_kind_name(k)).c_str(), error.c_str());
        rn::RenderSettings s = rn::test_scene_settings();
        s.width = 80; s.height = 45; s.msaa = 1;
        s.scene_clipmap = rn::SceneClipmapTier::Low;  // the rooms' sky light shadowed, as the GI rows read them
        std::vector<std::uint8_t> img;
        rn::gi_scene_step(world, scene, 30);
        std::uint32_t frames = 0;
        JAGE_CHECK(rn::jage_gi_test::settle(renderer, world, s, 900, frames, error));
        JAGE_CHECK(renderer.render_to_image(world, s, img, error) && img.size() == 80u * 45u * 4u);
        // the camera sees the lit scene: no frame is black
        double mean = 0;
        for (std::size_t i = 0; i < img.size(); ++i) if (i % 4 != 3) mean += img[i];
        mean /= static_cast<double>(img.size()) * 0.75;
        std::printf("    %s: frame mean %.1f of 255\n", std::string(rn::gi_scene_kind_name(k)).c_str(), mean);
        JAGE_CHECK(mean > 2 && (mean < 250 || !clipmap));  // neither black nor burnt out (the emissive room shows its emitters alone until its bounce)
        JAGE_CHECK(scene.movers.size() == scene.desc.movers);
        // the fog scene draws through the Weather's medium (the renderer's frame override), its off form without fog
        const rn::FrameOverride& fo = renderer.frame_override();
        if (k == rn::GiSceneKind::Fog) JAGE_CHECK(fo.active && fo.fog && fo.fog_medium && fo.fog_density == 0.01f && fo.fog_air[3] > 0.01f);
        const rn::Camera* cam = world.get<rn::Camera>(scene.camera);
        JAGE_CHECK(cam != nullptr && cam->clear_flags == rn::CameraClearFlags::SolidColor && cam->clear_color.r == static_cast<float>(scene.desc.sky[0]) &&
                   cam->clear_color.g == static_cast<float>(scene.desc.sky[1]) && cam->clear_color.b == static_cast<float>(scene.desc.sky[2]));
        if (k == rn::GiSceneKind::FogOff) JAGE_CHECK(!fo.fog && !scene.desc.fog);
    }
}

namespace {
// `count` bricks of level 0 in a row from `first`, each as far from the camera as its place in the row
std::vector<rn::ClipmapWalkBrick> row(std::int32_t first, std::int32_t count, std::uint32_t level = 0) {
    std::vector<rn::ClipmapWalkBrick> out;
    for (std::int32_t i = 0; i < count; ++i) out.push_back({level, {first + i, 0, 0}, first + i});
    return out;
}
const rn::ClipmapLightWalk::State kTakeAll = [](const rn::ClipmapWalkBrick&) { return rn::ClipmapWalkState::Take; };
rn::ClipmapLightWalk::Order background_of(std::int32_t count) {
    return [count](std::vector<rn::ClipmapWalkBrick>& out) { out = row(0, count); };
}
}  // namespace

// 1 + ceil(ln 0.03 / ln albedo), albedo capped at 0.9, between 4 and 16; the events' share of 32, 16 and 6 bricks is 23, 11 and 4.
JAGE_TEST(gi, an_event_set_owes_rounds_by_its_albedo_and_the_events_share_is_the_frame_less_a_quarter_and_one) {
    std::printf("    rounds at albedo 0.1 %u, 0.5 %u, 0.8 %u, 0.95 %u, 0 %u; share of 32 %u, 16 %u, 6 %u\n", rn::clipmap_event_rounds(0.1), rn::clipmap_event_rounds(0.5), rn::clipmap_event_rounds(0.8),
                rn::clipmap_event_rounds(0.95), rn::clipmap_event_rounds(0), rn::clipmap_event_share(32), rn::clipmap_event_share(16), rn::clipmap_event_share(6));
    JAGE_CHECK(rn::clipmap_event_rounds(0.1) == 4 && rn::clipmap_event_rounds(0.5) == 7 && rn::clipmap_event_rounds(0.8) == 16 && rn::clipmap_event_rounds(0.95) == 16 && rn::clipmap_event_rounds(0) == 4);
    JAGE_CHECK(rn::clipmap_event_share(32) == 23 && rn::clipmap_event_share(16) == 11 && rn::clipmap_event_share(6) == 4 && rn::clipmap_event_share(1) == 1);
}

// Moving boxes take a quarter while an event waits, the events the rest less one brick, the background that brick. Of the events' share what came goes first,
// and leaves a quarter each to the other two, which halve what is left.
JAGE_TEST(gi, the_walks_queues_share_a_frames_bricks) {
    rn::ClipmapLightWalk walk;
    std::vector<rn::ClipmapWalkBrick> out;
    walk.mark(rn::ClipmapWalkQueue::Moving, 0, row(1000, 200), 0.5, {});
    // the moving boxes alone: all but the background's brick
    rn::ClipmapWalkShares s = walk.take(32, kTakeAll, background_of(50), out);
    std::printf("    moving alone: %u moving, %u events, %u background\n", s.moving, s.events, s.background);
    JAGE_CHECK((s == rn::ClipmapWalkShares{31, 0, 1}));
    walk.mark(rn::ClipmapWalkQueue::Events, 7, row(2000, 200), 0.5, {});
    out.clear();
    s = walk.take(32, kTakeAll, background_of(50), out);
    std::printf("    with an event: %u moving, %u events, %u background\n", s.moving, s.events, s.background);
    JAGE_CHECK((s == rn::ClipmapWalkShares{8, 23, 1}) && out.size() == 32);
    // an event set of five bricks: its rest goes to the background, and what the background leaves back to the moving boxes
    rn::ClipmapLightWalk small;
    small.mark(rn::ClipmapWalkQueue::Moving, 0, row(1000, 200), 0.5, {});
    small.mark(rn::ClipmapWalkQueue::Events, 7, row(2000, 5), 0.5, {});
    out.clear();
    s = small.take(32, kTakeAll, background_of(3), out);
    std::printf("    a small event and a small background: %u moving, %u events, %u background\n", s.moving, s.events, s.background);
    JAGE_CHECK((s == rn::ClipmapWalkShares{24, 5, 3}) && out.size() == 32);
    // a lamp that flickers leaves a scrolled set half of the events' share, and what came goes before both
    rn::ClipmapLightWalk order;
    const auto from = [&](std::int32_t first) { return std::count_if(out.begin(), out.end(), [&](const rn::ClipmapWalkBrick& b) { return b.brick.x >= first && b.brick.x < first + 500; }); };
    order.mark(rn::ClipmapWalkQueue::Scrolled, 1, row(3000, 400), 0.5, {});
    order.mark(rn::ClipmapWalkQueue::Events, 7, row(2000, 400), 0.5, {});
    out.clear();
    s = order.take(24, kTakeAll, background_of(50), out);
    std::printf("    a lamp %td, what scrolled in %td of %u\n", from(2000), from(3000), s.events);
    JAGE_CHECK(s.events == 23 && out.size() == 24 && from(3000) == 11 && from(2000) == 12);
    order.mark(rn::ClipmapWalkQueue::Arrived, 9, row(4000, 400), 0.5, {});
    out.clear();
    s = order.take(24, kTakeAll, background_of(50), out);
    std::printf("    what came %td, a lamp %td, what scrolled in %td of %u\n", from(4000), from(2000), from(3000), s.events);
    JAGE_CHECK(s.events == 23 && out.size() == 24 && from(4000) == 13 && from(3000) == 5 && from(2000) == 5);
    // of two slabs the one with fewer rounds behind it goes first
    rn::ClipmapLightWalk slabs;
    slabs.mark(rn::ClipmapWalkQueue::Scrolled, 1, row(3000, 10), 0.5, {});
    for (int i = 0; i < 2; ++i) { out.clear(); (void)slabs.take(11, kTakeAll, background_of(50), out); }
    slabs.mark(rn::ClipmapWalkQueue::Scrolled, 2, row(4000, 10), 0.5, {});
    for (int i = 0; i < 2; ++i) { out.clear(); (void)slabs.take(11, kTakeAll, background_of(50), out); JAGE_CHECK(from(4000) == 10 && from(3000) == 0); }
    // what one of them does not use goes to the others
    rn::ClipmapLightWalk few;
    few.mark(rn::ClipmapWalkQueue::Arrived, 9, row(4000, 3), 0.5, {});
    few.mark(rn::ClipmapWalkQueue::Scrolled, 1, row(3000, 400), 0.5, {});
    out.clear();
    s = few.take(24, kTakeAll, background_of(50), out);
    JAGE_CHECK(s.events == 23 && from(4000) == 3 && from(3000) == 20);
    // the event queue holds sixteen sets: a further one joins the newest, which owes the most rounds of the two again
    rn::ClipmapLightWalk many;
    for (std::uint32_t i = 0; i < 16; ++i) many.mark(rn::ClipmapWalkQueue::Events, i, row(static_cast<std::int32_t>(i) * 10, 3), i == 15 ? 0.8 : 0.5, {});
    out.clear();
    (void)many.take(100, kTakeAll, background_of(0), out);
    JAGE_CHECK(out.size() == 48 && many.rounds_owing(rn::ClipmapWalkQueue::Events, 15) == 15 && many.rounds_owing(rn::ClipmapWalkQueue::Events, 14) == 6);
    // two of its bricks are the newest set's, seen from a camera that has moved on
    std::vector<rn::ClipmapWalkBrick> late = row(151, 3);
    for (rn::ClipmapWalkBrick& b : late) b.distance += 5;
    many.mark(rn::ClipmapWalkQueue::Events, 16, late, 0.1, {});
    std::printf("    a seventeenth set: %u sets of %u bricks, the newest owes %u rounds\n", many.sets_owing(rn::ClipmapWalkQueue::Events), many.bricks_owing(rn::ClipmapWalkQueue::Events),
                many.rounds_owing(rn::ClipmapWalkQueue::Events, 15));
    JAGE_CHECK(many.sets_owing(rn::ClipmapWalkQueue::Events) == rn::kClipmapEventSets && many.bricks_owing(rn::ClipmapWalkQueue::Events) == 15 * 3 + 4);
    JAGE_CHECK(many.rounds_owing(rn::ClipmapWalkQueue::Events, 15) == 16 && many.rounds_owing(rn::ClipmapWalkQueue::Events, 14) == 6 && many.rounds_owing(rn::ClipmapWalkQueue::Events, 16) == 0);
}

// A set marked while its round runs owes its rounds again; the round goes on behind its brick and keeps the bricks it had there.
JAGE_TEST(gi, a_set_marked_again_owes_its_rounds_again_and_its_round_goes_on_from_its_brick) {
    rn::ClipmapLightWalk walk;
    std::vector<rn::ClipmapWalkBrick> out;
    walk.mark(rn::ClipmapWalkQueue::Events, 7, row(0, 10), 0.5, {});
    (void)walk.take(5, kTakeAll, background_of(0), out);
    JAGE_CHECK(out.size() == 4 && out.back().brick.x == 3 && walk.rounds_owing(rn::ClipmapWalkQueue::Events, 7) == 7);
    out.clear();
    (void)walk.take(8, kTakeAll, background_of(0), out);
    std::printf("    the round ended at brick %d with %u rounds owed\n", out.back().brick.x, walk.rounds_owing(rn::ClipmapWalkQueue::Events, 7));
    // one round ends a frame: the bricks 4 to 9 and no brick of the next round
    JAGE_CHECK(out.size() == 6 && out.back().brick.x == 9 && walk.rounds_owing(rn::ClipmapWalkQueue::Events, 7) == 6);
    out.clear();
    (void)walk.take(5, kTakeAll, background_of(0), out);
    walk.mark(rn::ClipmapWalkQueue::Events, 7, row(0, 12), 0.5, {});
    out.clear();
    (void)walk.take(5, kTakeAll, background_of(0), out);
    std::printf("    marked again at brick 4: goes on at brick %d with %u rounds owed\n", out.empty() ? -1 : out.front().brick.x, walk.rounds_owing(rn::ClipmapWalkQueue::Events, 7));
    JAGE_CHECK(out.size() == 4 && out.front().brick.x == 5 && walk.rounds_owing(rn::ClipmapWalkQueue::Events, 7) == 7);
    // a set marked with other bricks while its round runs: the round still lights the bricks it had not reached, once
    rn::ClipmapLightWalk left;
    left.mark(rn::ClipmapWalkQueue::Moving, 0, row(0, 10), 0.5, {});
    out.clear();
    (void)left.take(5, kTakeAll, background_of(0), out);
    left.mark(rn::ClipmapWalkQueue::Moving, 0, row(20, 10), 0.5, {});
    std::vector<std::int32_t> lit;
    for (std::uint32_t f = 0; f < 5; ++f) {
        out.clear();
        (void)left.take(5, kTakeAll, background_of(0), out);
        for (const rn::ClipmapWalkBrick& b : out) lit.push_back(b.brick.x);
    }
    std::printf("    marked with other bricks at brick 4: the round goes on with");
    for (const std::int32_t x : lit) std::printf(" %d", x);
    std::printf("\n");
    const std::vector<std::int32_t> expected{5, 6, 7, 8, 9, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29};
    JAGE_CHECK(lit == expected);
    // two sets that hold the same bricks: each brick once in the frame
    rn::ClipmapLightWalk twice;
    twice.mark(rn::ClipmapWalkQueue::Events, 1, row(0, 6), 0.5, {});
    twice.mark(rn::ClipmapWalkQueue::Events, 2, row(3, 6), 0.5, {});
    out.clear();
    (void)twice.take(33, kTakeAll, background_of(9), out);
    std::vector<std::int32_t> seen;
    for (const rn::ClipmapWalkBrick& b : out) seen.push_back(b.brick.x);
    std::sort(seen.begin(), seen.end());
    JAGE_CHECK(out.size() == 9 && std::adjacent_find(seen.begin(), seen.end()) == seen.end());
    // a brick whose level is not ready holds its set; one that left the window is passed
    rn::ClipmapLightWalk held;
    held.mark(rn::ClipmapWalkQueue::Events, 1, row(0, 6), 0.5, {});
    out.clear();
    (void)held.take(9, [](const rn::ClipmapWalkBrick& b) { return b.brick.x == 1 ? rn::ClipmapWalkState::Skip : b.brick.x == 3 ? rn::ClipmapWalkState::Wait : rn::ClipmapWalkState::Take; }, background_of(0), out);
    JAGE_CHECK(out.size() == 2 && out.back().brick.x == 2 && held.rounds_owing(rn::ClipmapWalkQueue::Events, 1) == 7);
}

// A set owes its rounds, the background two walks behind the one that runs, sixteen after a change of all light, then nothing.
JAGE_TEST(gi, the_walk_owes_its_rounds_then_two_background_walks_then_nothing) {
    rn::ClipmapLightWalk walk;
    std::vector<rn::ClipmapWalkBrick> out;
    JAGE_CHECK(walk.idle() && walk.take(32, kTakeAll, background_of(40), out) == rn::ClipmapWalkShares{} && out.empty());
    walk.mark(rn::ClipmapWalkQueue::Events, 7, row(0, 20), 0.5, {});
    std::uint32_t frames = 0, event_frames = 0, lit = 0;
    while (!walk.idle() && frames < 1000) {
        out.clear();
        const rn::ClipmapWalkShares s = walk.take(11, kTakeAll, background_of(40), out);
        ++frames;
        lit += s.events;
        if (walk.sets_owing(rn::ClipmapWalkQueue::Events) > 0) event_frames = frames;
        if (frames == event_frames + 1) JAGE_CHECK(walk.walks_owed() >= rn::kClipmapEventWalks);
    }
    std::printf("    a set of 20 at 11 bricks a frame: %u event bricks in %u frames, idle after %u frames\n", lit, event_frames + 1, frames);
    // seven rounds of two frames, then two walks of 40 bricks at 11 a frame behind the walk that ran
    JAGE_CHECK(lit == 7 * 20 && event_frames + 1 == 14 && walk.idle() && frames > 14 + 2 * 4 - 1 && frames <= 14 + 3 * 4);
    out.clear();
    JAGE_CHECK(walk.take(32, kTakeAll, background_of(40), out) == rn::ClipmapWalkShares{} && out.empty());
    walk.owe_walks(rn::kClipmapLightWalks);
    for (frames = 0; !walk.idle() && frames < 1000; ++frames) { out.clear(); (void)walk.take(8, kTakeAll, background_of(40), out); }
    std::printf("    sixteen walks of 40 bricks at 8 a frame: %u frames\n", frames);
    JAGE_CHECK(frames == 16 * 5);
    // owed in the middle of a walk: that walk ends and two full ones follow
    walk.owe_walks(rn::kClipmapEventWalks);
    for (frames = 0; frames < 2; ++frames) { out.clear(); (void)walk.take(8, kTakeAll, background_of(40), out); }
    walk.owe_walks(rn::kClipmapEventWalks);
    JAGE_CHECK(walk.walks_owed() == rn::kClipmapEventWalks + 1);
    for (; !walk.idle() && frames < 1000; ++frames) { out.clear(); (void)walk.take(8, kTakeAll, background_of(40), out); }
    std::printf("    two walks owed at brick 16 of a walk: idle after %u frames\n", frames);
    JAGE_CHECK(frames == 3 * 5);
    // the moving boxes keep to their quarter until the last of the sixteen walks has ended: 7 frames a walk of 40 at 6 bricks
    walk.owe_walks(rn::kClipmapLightWalks);
    std::uint32_t least = 8;
    for (frames = 0; frames < 16 * 7; ++frames) {
        walk.mark(rn::ClipmapWalkQueue::Moving, 0, row(5000, 400), 0.5, {});
        out.clear();
        least = std::min(least, walk.take(8, kTakeAll, background_of(40), out).background);
    }
    std::printf("    with boxes moving the background's least share in the sixteen walks is %u of 8 bricks; %u walks owed after them\n", least, walk.walks_owed());
    JAGE_CHECK(least == 4 && walk.walks_owed() == rn::kClipmapEventWalks);
}

// A brick's ray sets: the first and the renewed ones replace the mean at the cells' own turn, the others join it one turn on, up to its size.
JAGE_TEST(gi, a_bricks_ray_sets_replace_while_light_travels_then_join_its_mean) {
    rn::ClipmapRaySets rays;
    const auto next = [&](std::uint32_t most) { rays.take(most); return std::pair<int, int>{rays.sets, rays.turn}; };
    using P = std::pair<int, int>;
    JAGE_CHECK(next(16) == P(1, 0) && next(16) == P(2, 1) && next(16) == P(3, 2));
    rays.renew = 2;
    JAGE_CHECK(next(16) == P(1, 0) && next(16) == P(1, 0) && next(16) == P(2, 1));
    for (int i = 0; i < 100; ++i) (void)next(rn::kClipmapMeanSets);
    JAGE_CHECK(rays.sets == rn::kClipmapMeanSets && rays.turn == 101 % rn::kClipmapTurns);
    // light that jumped elsewhere: the mean goes on from two sets, its turns from the first
    rays.cut(2);
    JAGE_CHECK(rays.sets == 2 && next(31) == P(3, 1));
    // a mean may span only as much as the sun moves: fewer sets, down to one
    JAGE_CHECK(next(4).first == 4 && next(1) == P(1, 0) && next(0) == P(1, 0) && next(31) == P(2, 1));
    // The full walk starts on turn zero, progressively replacing the partial window's light.
    rays.restart();
    JAGE_CHECK(next(31) == P(2, 0));
    for (std::uint32_t i = 1; i < rn::kClipmapLightWalks; ++i) JAGE_CHECK(next(31) == P(1, 0));
    JAGE_CHECK(next(31) == P(2, 1));
}

// The response model on counted bricks: five rounds of ceil(set / share) frames at albedo 0.5 with every box moving.
JAGE_TEST(gi, the_response_model_counts_five_rounds_of_the_event_set_at_the_events_share) {
    const std::uint32_t bricks[3] = {32, 16, 6}, sets[3] = {60, 60, 60};
    for (std::size_t t = 0; t < 3; ++t) {
        rn::ClipmapLightWalk walk;
        std::vector<rn::ClipmapWalkBrick> out;
        walk.mark(rn::ClipmapWalkQueue::Events, 7, row(0, static_cast<std::int32_t>(sets[t])), 0.5, {});
        std::uint32_t frames = 0;
        // the boxes move every frame: their set is marked again and takes its quarter
        while (walk.rounds_owing(rn::ClipmapWalkQueue::Events, 7) > 7 - 5 && frames < 1000) {
            walk.mark(rn::ClipmapWalkQueue::Moving, 0, row(5000, 400), 0.5, {});
            out.clear();
            const rn::ClipmapWalkShares s = walk.take(bricks[t], kTakeAll, background_of(300), out);
            JAGE_CHECK(s.moving == bricks[t] / 4 && s.background >= 1);
            ++frames;
        }
        const std::uint32_t model = rn::clipmap_response_frames(sets[t], bricks[t], 0.5);
        std::printf("    %u bricks a frame, a set of %u: five rounds in %u frames, the model gives %u\n", bricks[t], sets[t], frames, model);
        JAGE_CHECK(frames == model);
    }
    JAGE_CHECK(rn::clipmap_response_frames(60, 32, 0.5) == 15 && rn::clipmap_response_frames(60, 16, 0.5) == 30 && rn::clipmap_response_frames(60, 6, 0.5) == 75);
}

// The gather is told of up to four sets that owe rounds, nearest the camera first; more than four give one sphere around all.
JAGE_TEST(gi, the_event_bounds_are_the_four_nearest_sets_or_one_sphere_around_all) {
    rn::ClipmapLightWalk walk;
    for (std::uint32_t i = 0; i < 4; ++i) walk.mark(rn::ClipmapWalkQueue::Events, i, row(static_cast<std::int32_t>(i) * 100, 3), 0.5, {{10.0 * (4 - i), 0, 0}, 2});
    std::vector<rn::ClipmapEventBound> b = walk.bounds({0, 0, 0});
    JAGE_CHECK(b.size() == 4 && b[0].centre[0] == 10 && b[3].centre[0] == 40);
    walk.mark(rn::ClipmapWalkQueue::Events, 9, row(900, 3), 0.5, {{-10, 0, 0}, 3});
    b = walk.bounds({0, 0, 0});
    std::printf("    five sets: %zu bound, centre %.2f radius %.2f\n", b.size(), b.empty() ? 0.0 : b[0].centre[0], b.empty() ? 0.0 : b[0].radius);
    JAGE_CHECK(b.size() == 1 && b[0].centre[0] == 14.5 && b[0].radius == 27.5);
    // a set that owes nothing has no bound
    rn::ClipmapLightWalk none;
    JAGE_CHECK(none.bounds({0, 0, 0}).empty());
}

namespace {
struct FloorView {
    jage::jobs::ScopedStart jobs;
    std::unique_ptr<jage::rhi::Device> dev = jage::test::try_create_native_device("jage-bounce", true);
    std::unique_ptr<rn::Renderer> renderer;
    jage::ecs::World world;
    rn::GiScene scene;
    rn::RenderSettings settings = rn::test_scene_settings();
    std::string error;

    bool start(rn::GiSceneKind kind) {
        if (!jage::test::require_graphics_device(dev, "cell bounce") || !rn::feature_refusal(dev->capabilities(), "gi.bounce").empty()) return false;
        renderer = std::make_unique<rn::Renderer>(*dev);
        const bool ok = renderer->init(error) && rn::build_gi_scene(*renderer, world, kind, scene, error);
        JAGE_CHECK(ok);
        if (!ok) return false;
        settings.width = 160;
        settings.height = 90;
        settings.msaa = 1;
        settings.scene_clipmap = rn::SceneClipmapTier::Low;
        settings.gi_bounce = rn::GiBounce::Pixel;
        auto* cam = world.get<rn::Camera>(scene.camera);
        cam->post_processing = false;
        cam->ev100 = 15;
        return true;
    }

    void aim(const rn::GiPoint& p) {
        auto* t = world.get<jage::scene::Transform>(scene.camera);
        t->position = {static_cast<float>(p.position[0]), 1.5f, static_cast<float>(p.position[2])};
        t->rotation = rn::quat_from_euler_degrees(-90, 0, 0);
        world.advance_tick();
    }

    std::array<double, 3> centre(unsigned mode) {
        settings.debug_view = mode;
        std::uint32_t frames = 0;
        JAGE_CHECK(rn::jage_gi_test::settle(*renderer, world, settings, 1800, frames, error));
        world.advance_tick();
        std::vector<float> pixels;
        JAGE_CHECK(renderer->render_to_float(world, settings, pixels, error));
        std::array<double, 3> rgb{};
        if (pixels.size() != settings.width * settings.height * 4) return rgb;
        for (unsigned y = settings.height / 2 - 2; y < settings.height / 2 + 2; ++y)
            for (unsigned x = settings.width / 2 - 2; x < settings.width / 2 + 2; ++x)
                for (std::size_t k = 0; k < 3; ++k) rgb[k] += static_cast<double>(pixels[(y * settings.width + x) * 4 + k]) / 16;
        return rgb;
    }
};
}

JAGE_TEST(gigpu, the_floor_beside_a_sunlit_red_wall_takes_its_colour) {
    FloorView f;
    if (!f.start(rn::GiSceneKind::Bleed)) return;
    for (std::size_t i = 0; i < 2; ++i) {
        const auto& p = f.scene.desc.points[i];
        const auto ref = rn::gi_reference(f.scene.desc, p);
        f.aim(p);
        const auto on = f.centre(0);
        const auto bounce = f.centre(45);
        const double sky = 0.5 * f.centre(15)[0];
        const double ratio = (bounce[0] + sky) / std::max(1e-8, bounce[1] + sky);
        std::printf("    %s bounce %.5f %.5f, sky %.5f, ratio %.5f ref %.5f\n", p.name.c_str(), bounce[0], bounce[1], sky, ratio, ref[0] / ref[1]);
        JAGE_CHECK(bounce[0] > bounce[1] && std::fabs(ratio * ref[1] / ref[0] - 1) <= (i ? 0.56 : 0.364));
        f.settings.gi_bounce = rn::GiBounce::Off;
        const auto off = f.centre(0);
        std::printf("    forward %.6f %.6f, off %.6f %.6f\n", on[0], on[1], off[0], off[1]);
        JAGE_CHECK(on[0] > off[0] && on[0] - off[0] > on[1] - off[1]);
        f.settings.gi_bounce = rn::GiBounce::Pixel;
    }
}

JAGE_TEST(gigpu, a_room_lit_only_by_an_emissive_panel_is_not_black) {
    FloorView f;
    if (!f.start(rn::GiSceneKind::Emissive)) return;
    f.aim(f.scene.desc.points.front());
    f.settings.gi_bounce = rn::GiBounce::Off;
    const auto off = f.centre(0);
    f.settings.gi_bounce = rn::GiBounce::Pixel;
    const auto on = f.centre(0);
    const auto bounce = f.centre(45);
    std::printf("    panel bounce %.6f, forward %.6f off %.6f\n", bounce[0], on[0], off[0]);
    JAGE_CHECK(off[0] < 0.001 && on[0] > 0.01 && bounce[0] > on[0]);
    f.settings.gi_bounce = rn::GiBounce::Off;
    JAGE_CHECK(f.centre(0) == off);
}

namespace {
using DoorViews = std::array<std::vector<float>, 3>;
constexpr std::array<double, 3> eye_x{-0.22, 0.45, 0.0625};

bool gather_floor(FloorView& f, rn::SceneClipmapTier tier) {
    if (tier == rn::SceneClipmapTier::Low) return true;
    f.settings.scene_clipmap = tier;
    f.settings.depth_normals_prepass = true;
    f.settings.msaa = 1;
    std::vector<std::string> issues;
    rn::render_settings_from_json(jage::core::json::Object{{"final_gather", std::string(rn::scene_clipmap_tier_name(tier))}}, f.settings, issues);
    JAGE_CHECK(issues.empty());
    return true;
}

bool doorway_views(rn::GiSceneKind kind, DoorViews& out, rn::SceneClipmapTier tier, DoorViews* lit = nullptr) {
    if (tier != rn::SceneClipmapTier::Low && jage::rhi::native_backend() != jage::rhi::Backend::Metal) return false;
    FloorView f;
    if (!f.start(kind)) return false;
    if (!gather_floor(f, tier)) return false;
    f.world.get<rn::Camera>(f.scene.camera)->fov = 120;
    f.settings.width = 640;
    f.settings.height = 360;
    for (std::size_t index = 0; index < out.size(); ++index) {
        f.aim({"eye", {eye_x[index], 0, 0}, {0, 1, 0}});
        const bool screen = tier != rn::SceneClipmapTier::Low;
        f.settings.debug_view = screen ? 42u : 45u;
        std::uint32_t frames = 0;
        JAGE_CHECK(rn::jage_gi_test::settle(*f.renderer, f.world, f.settings, 1800, frames, f.error));
        if (screen) {
            f.renderer->reset_history();
            const auto still = f.renderer->still_frames();
            JAGE_CHECK(still == (tier == rn::SceneClipmapTier::High ? 128u : 192u));
            if (still <= 1) return false;
            JAGE_CHECK(rn::gi_scene_run(*f.renderer, f.world, f.scene, f.settings, still, false, f.error));
        }
        f.world.advance_tick();
        if (!f.renderer->render_to_float(f.world, f.settings, out[index], f.error)) {
            JAGE_CHECK(false);
            return false;
        }
        if (screen) JAGE_CHECK(f.renderer->stats().final_gather == f.settings.final_gather);
        if (!screen) {
            f.settings.debug_view = 15;
            f.world.advance_tick();
            std::vector<float> sky;
            if (!f.renderer->render_to_float(f.world, f.settings, sky, f.error) || sky.size() != out[index].size()) {
                JAGE_CHECK(false);
                return false;
            }
            for (std::size_t k = 0; k < sky.size(); k += 4) out[index][k] += 0.5f * sky[k];
        }
        if (lit) {
            f.settings.debug_view = 0;
            f.world.advance_tick();
            if (!f.renderer->render_to_float(f.world, f.settings, (*lit)[index], f.error)) {
                JAGE_CHECK(false);
                return false;
            }
        }
    }
    return true;
}

double block_mean(const std::vector<float>& pixels, unsigned x, unsigned y) {
    double sum = 0;
    for (unsigned j = y; j < y + 4; ++j)
        for (unsigned i = x; i < x + 4; ++i) sum += static_cast<double>(pixels[(j * 640 + i) * 4]);
    return sum / 16;
}
}

static void check_doorway(rn::SceneClipmapTier tier) {
    DoorViews grey, black, room;
    if (!doorway_views(rn::GiSceneKind::Doorway, grey, tier, &room) || !doorway_views(rn::GiSceneKind::DoorwayDark, black, tier)) return;
    const auto a = rn::gi_scene_desc(rn::GiSceneKind::Doorway);
    const auto b = rn::gi_scene_desc(rn::GiSceneKind::DoorwayDark);
    for (std::size_t i = 0; i < grey.size(); ++i) {
        double largest = 0, excess = 0, lit = 0;
        unsigned peakX = 0, peakY = 0, spillX = 0, spillY = 0;
        unsigned count = 0, strip = 0;
        for (unsigned y = 0; y < 360; y += 4) {
            for (unsigned x = 0; x < 640; x += 4) {
                const double px = eye_x[i] + (x - 318.0) * std::sqrt(3.0) / 120;
                const double z = std::abs(y - 178.0) * std::sqrt(3.0) / 120;
                if (z > 1.97 || px < -3.97) continue;
                const double irradiance = block_mean(grey[i], x, y);
                if (px < -0.02 && (eye_x[i] < 0 || (z + 0.029) * eye_x[i] < 0.5 * (eye_x[i] - px - 0.029))) {
                    lit += block_mean(room[i], x, y) / 0.48;
                    ++count;
                }
                if (px < 0.154 || px > 0.596 || z < 0.529) continue;
                if (eye_x[i] < 0.125 && (z + 0.029) * (0.125 - eye_x[i]) >= 0.5 * (px - eye_x[i] - 0.029)) continue;
                ++strip;
                double ref = 0, dark = 0;
                for (unsigned sample = 0; sample < 16; ++sample) {
                    const double dx = (static_cast<double>(sample % 4) - 1.5) * std::sqrt(3.0) / 120;
                    const double dz = (static_cast<double>(sample / 4) - 1.5) * std::sqrt(3.0) / 120;
                    const rn::GiPoint p{"strip", {px + dx, 0, z + dz}, {0, 1, 0}};
                    const rn::GiReferenceOptions rays{.paths = 256, .seed = 0x5d305u + sample};
                    ref += rn::gi_reference(a, p, rays)[0] / 16;
                    dark += rn::gi_reference(b, p, rays)[0] / 16;
                }
                if (irradiance - block_mean(black[i], x, y) - (ref - dark) > largest) { peakX = x; peakY = y; }
                if (irradiance - ref > excess) { spillX = x; spillY = y; }
                largest = std::max(largest, irradiance - block_mean(black[i], x, y) - (ref - dark));
                excess = std::max(excess, irradiance - ref);
            }
        }
        JAGE_CHECK(lit > 0 && count > 0 && strip > 0);
        const double mean = lit / std::max(1u, count);
        std::printf("    doorway %zu blocks %u lit %.6f difference %.6f excess %.6f\n", i, strip, mean, largest, excess);
        std::printf("    largest difference at %u,%u, excess at %u,%u\n", peakX, peakY, spillX, spillY);
        JAGE_CHECK(largest <= 0.005 * mean);
        const double limit = tier == rn::SceneClipmapTier::Low ? 0.0501 : tier == rn::SceneClipmapTier::Medium ? 0.042 : 0.037;
        JAGE_CHECK(excess <= limit * mean);
    }
}

JAGE_TEST(gigpu, doorway_divider_does_not_transport_light_through_the_wall) { check_doorway(rn::SceneClipmapTier::Low); }
JAGE_TEST(gigpu, screen_doorway_medium_rejects_the_dividing_wall) { check_doorway(rn::SceneClipmapTier::Medium); }
JAGE_TEST(gigpu, screen_doorway_high_rejects_the_dividing_wall) { check_doorway(rn::SceneClipmapTier::High); }

JAGE_TEST(gigpu, target_camera_and_captured_probe_see_the_cell_light) {
    FloorView f;
    if (!f.start(rn::GiSceneKind::Emissive)) return;
    f.aim(f.scene.desc.points.front());
    using namespace jage;
    const ecs::TypeId pt[]{ecs::type_id<scene::Transform>(), ecs::type_id<rn::ReflectionProbe>()};
    const auto probe = f.world.create(pt);
    f.world.get<scene::Transform>(probe)->position = {0, 1, 0};
    f.world.get<rn::ReflectionProbe>(probe)->resolution = 16;
    const ecs::TypeId ct[]{ecs::type_id<scene::Transform>(), ecs::type_id<rn::Camera>()};
    const auto camera = f.world.create(ct);
    const auto target = f.renderer->create_render_texture("jage/bounce", 64, 64);
    *f.world.get<scene::Transform>(camera) = *f.world.get<scene::Transform>(f.scene.camera);
    auto& c = *f.world.get<rn::Camera>(camera);
    c = *f.world.get<rn::Camera>(f.scene.camera);
    c.main = false;
    c.target_texture.id = target;
    assets::Image targets[2], faces[2];
    for (unsigned k = 0; k < 2; ++k) {
        f.settings.gi_bounce = k == 0 ? rn::GiBounce::Off : rn::GiBounce::Pixel;
        f.world.advance_tick();
        f.centre(0);
        JAGE_CHECK(f.renderer->read_render_texture(target, targets[k]));
        JAGE_CHECK(f.renderer->capture_reflection_probe(f.world, f.settings, probe.id(), faces[k], f.error));
    }
    JAGE_CHECK(!targets[0].pixels.empty() && targets[0].pixels != targets[1].pixels);
    JAGE_CHECK(!faces[0].pixels.empty() && faces[0].pixels != faces[1].pixels);
}

JAGE_TEST(gigpu, transparent_lit_quad_and_particle_receive_bounce) {
    FloorView f;
    if (!f.start(rn::GiSceneKind::Emissive)) return;
    f.aim(f.scene.desc.points.front());
    using namespace jage;
    const ecs::TypeId types[]{ecs::type_id<scene::Transform>(), ecs::type_id<rn::MeshRenderer>()};
    const auto quad = f.world.create(types);
    f.world.get<scene::Transform>(quad)->position = {0, 0.5f, -1};
    const auto mesh = f.renderer->meshes().add_primitive("jage/receiver", rn::make_plane(1, 1));
    auto& mr = *f.world.get<rn::MeshRenderer>(quad);
    mr.mesh.id = 586901;
    f.renderer->bind_mesh(mr.mesh.id, mesh);
    rn::GpuMaterial mat;
    mat.sampler = f.renderer->textures().sampler();
    mat.base_color[0] = 0;
    mat.base_color[1] = mat.base_color[2] = 0.8f;
    mat.base_color[3] = 0.8f;
    std::uint64_t id = 586910;
    for (const char* shader : {"Lit", "ParticlesLit"}) {
        mr.material.id = id++;
        f.renderer->bind_material(mr.material.id, f.renderer->materials().add(std::string("jage/") + shader, mat, shader, true, true));
        f.world.advance_tick();
        f.settings.gi_bounce = rn::GiBounce::Off;
        const auto off = f.centre(0);
        f.settings.gi_bounce = rn::GiBounce::Pixel;
        const auto on = f.centre(0);
        std::printf("    %s receiver %.6f %.6f off %.6f %.6f\n", shader, on[0], on[1], off[0], off[1]);
        JAGE_CHECK(on[1] - off[1] > on[0] - off[0] + 0.001);
    }
}

// A Lit graph's surface takes the cells' light as the Lit shader's does, and its bytes with bounce off stay
JAGE_TEST(gigpu, a_lit_graph_receives_bounce) {
    FloorView f;
    if (!f.start(rn::GiSceneKind::Emissive)) return;
    f.aim(f.scene.desc.points.front());
    namespace sg = jage::shadergraph;
    const sg::Graph g = sg::new_graph("receiver", sg::TargetMaterial::Lit);
    std::vector<std::string> issues;
    const auto mat = rn::add_graph_material(f.renderer->materials(), f.renderer->textures(), "receiver", g, "receiver", sg::default_material(g, "receiver", "receiver"),
                                            [](const std::string&, jage::assets::Image&) { return false; }, sg::GenerateOptions{}, issues);
    JAGE_CHECK(issues.empty());
    const auto plane = f.world.create<jage::scene::Transform, rn::MeshRenderer>();
    f.world.get<jage::scene::Transform>(plane)->position = {0, 0.02f, -1};
    auto& mr = *f.world.get<rn::MeshRenderer>(plane);
    mr.mesh.id = 586950;
    mr.material.id = 586951;
    f.renderer->bind_mesh(mr.mesh.id, f.renderer->meshes().add_primitive("jage/graph", rn::make_plane(1, 1)));
    f.renderer->bind_material(mr.material.id, mat);
    f.world.advance_tick();
    f.settings.gi_bounce = rn::GiBounce::Off;
    const auto off = f.centre(0);
    f.settings.gi_bounce = rn::GiBounce::Pixel;
    const auto on = f.centre(0);
    f.settings.gi_bounce = rn::GiBounce::Off;
    std::printf("    graph receiver %.6f off %.6f\n", on[0], off[0]);
    JAGE_CHECK(on[0] > off[0] + 0.01 && f.centre(0) == off);
}

JAGE_TEST(gigpu, reduced_lit_interpolates_bounce_only_in_the_vertex_state) {
    FloorView f;
    if (!f.start(rn::GiSceneKind::Emissive)) return;
    f.aim(f.scene.desc.points.front());
    const auto plane = f.world.create<jage::scene::Transform, rn::MeshRenderer>();
    f.world.get<jage::scene::Transform>(plane)->position = {0, 0.02f, -1};
    auto& mr = *f.world.get<rn::MeshRenderer>(plane);
    mr.mesh.id = 586940;
    mr.material.id = 586941;
    f.renderer->bind_mesh(mr.mesh.id, f.renderer->meshes().add_primitive("jage/vertex", rn::make_plane(1, 1)));
    rn::GpuMaterial mat;
    mat.sampler = f.renderer->textures().sampler();
    f.renderer->bind_material(mr.material.id, f.renderer->materials().add("jage/vertex", mat, "Lit", true, true));
    f.world.advance_tick();
    f.settings.sh_evaluation = rn::ShEvaluation::PerVertex;
    f.settings.low_forms = true;
    const auto pixel = f.centre(0);
    JAGE_CHECK(rn::parse_gi_bounce("vertex", f.settings.gi_bounce));
    const auto vertex = f.centre(0);
    f.settings.sh_evaluation = rn::ShEvaluation::PerPixel;
    const auto fallback = f.centre(0);
    std::printf("    floor pixel %.6f vertex %.6f fallback %.6f\n", pixel[0], vertex[0], fallback[0]);
    JAGE_CHECK(pixel[0] > 0.01 && vertex[0] > 0.01 && std::abs(vertex[0] - pixel[0]) > 0.001);
    JAGE_CHECK(std::abs(fallback[0] - pixel[0]) < 0.001);
}

// gi.bounce turned while the worker makes the other form: the floor keeps the form it drew with, no frame waits, then it follows
JAGE_TEST(gigpu, a_bounce_switch_keeps_the_former_form_until_the_other_is_made) {
    FloorView f;
    if (!f.start(rn::GiSceneKind::Bleed)) return;
    f.aim(f.scene.desc.points.front());
    f.settings.debug_view = 45;  // the light passes and the cells' light are there before the switch, and no frame has drawn the plain form
    std::uint32_t settled = 0;
    JAGE_CHECK(rn::settle_clipmap(*f.renderer, f.world, f.settings, 1800, settled, f.error));
    f.settings.gi_bounce = rn::GiBounce::Off;
    const auto off = f.centre(0);
    JAGE_CHECK(off[0] > 0);
    f.renderer->set_threaded_pipelines(true, 0, 400'000'000);
    bool seen = false;
    for (const auto bounce : {rn::GiBounce::Pixel, rn::GiBounce::Off, rn::GiBounce::Pixel}) {
        f.settings.gi_bounce = bounce;
        const bool on = bounce != rn::GiBounce::Off;
        const auto turned = [&] { return std::all_of(f.renderer->buckets().begin(), f.renderer->buckets().end(), [&](const rn::Bucket& b) { return ((b.variant & rn::kLitBounce) != 0) == on; }); };
        int frames = 0, former = 0, bare = 0;
        std::int64_t slowest = 0;
        for (const jage::test::HangDeadline deadline(120.0); deadline.open() && (frames == 0 || !turned() || f.renderer->threaded_jobs_unfinished() != 0); ++frames) {
            f.world.advance_tick();
            std::vector<float> px;
            const std::int64_t from = jage::platform::monotonic_ns();
            if (!f.renderer->render_to_float(f.world, f.settings, px, f.error)) { JAGE_CHECK(false); break; }
            slowest = std::max(slowest, jage::platform::monotonic_ns() - from);
            former += turned() ? 0 : 1;
            const std::size_t mid = (f.settings.height / 2 * f.settings.width + f.settings.width / 2) * std::size_t{4};
            bare += px.size() > mid && static_cast<double>(px[mid]) > 0.5 * off[0] ? 0 : 1;
        }
        std::printf("    to %s: %d frames, %d in the former form, %d without the floor, slowest %.1f ms\n", on ? "pixel" : "off", frames, former, bare, static_cast<double>(slowest) / 1e6);
        JAGE_CHECK(turned() && bare == 0);
        // frames went on while the worker, held back before each pipeline, made the form no frame had drawn
        if (!seen && on) JAGE_CHECK(former >= 2);
        seen = seen || on;
    }
    f.renderer->set_threaded_pipelines(false);
}

// A build whose tiers have no gi.bounce asks no form with it; one that has it asks both, each once. Straight shadow edges alike: without the plain form
// a pack of tiers that have them draws no terrain once a player turns them off.
JAGE_TEST(gigpu, the_census_asks_the_bounce_and_straight_edge_forms_only_for_a_tier_that_has_them_and_the_plain_ones_always) {
    std::size_t requests[3] = {}, forms[3] = {}, forward[3] = {}, straight[3] = {}, plain[3] = {};
    for (const std::size_t on : {std::size_t{0}, std::size_t{1}, std::size_t{2}}) {
        FloorView f;
        if (!f.start(rn::GiSceneKind::Bleed)) return;
        const jage::test::TempDir dir("bounce-census");
        const std::string log = dir.child("requests.txt");
        f.settings.gi_bounce = on != 0 ? rn::GiBounce::Pixel : rn::GiBounce::Off;
        f.settings.shadow_straight_edges = on == 2;
        f.settings.sun_visibility = false;  // whose forms renderer.sunvisibility counts
        jage::shaders::set_request_log(log);
        JAGE_CHECK(f.renderer->census(f.settings, mesh_census()) > 0);
        jage::shaders::set_request_log("");
        std::string text;
        JAGE_CHECK(jage::platform::read_text(log, text));
        for (std::size_t at = 0, end = 0; at < text.size(); at = end + 1) {
            end = std::min(text.find('\n', at), text.size());
            const std::string_view line = std::string_view(text).substr(at, end - at);
            ++requests[on];
            forward[on] += line.find("\tfsLit<") != std::string_view::npos ? 1 : 0;
            const bool bounces = line.find("JAGE_GI_BOUNCE=1") != std::string_view::npos, edges = line.find("JAGE_STRAIGHT_EDGES=1") != std::string_view::npos;
            forms[on] += bounces ? 1 : 0;
            straight[on] += edges ? 1 : 0;
            plain[on] += line.find("\tfsLit<") != std::string_view::npos && !bounces && !edges ? 1 : 0;
        }
    }
    std::printf("    requests %zu without gi.bounce, %zu with it (%zu of them its forms), %zu with straight edges too (%zu of them theirs); Lit forward fragments %zu, %zu and %zu, plain %zu, %zu and %zu\n", requests[0], requests[1], forms[1],
                requests[2], straight[2], forward[0], forward[1], forward[2], plain[0], plain[1], plain[2]);
    JAGE_CHECK(forms[0] == 0 && forms[1] > 0 && forward[1] == 2 * forward[0]);
    JAGE_CHECK(straight[0] == 0 && straight[1] == 0 && straight[2] > 0 && forward[2] == 4 * forward[0] && plain[2] == plain[0] && plain[1] == plain[0]);
}

static void check_moving_floor(bool screen) {
    if (screen && jage::rhi::native_backend() != jage::rhi::Backend::Metal) return;
    for (const auto tier : {screen ? rn::SceneClipmapTier::High : rn::SceneClipmapTier::Low, rn::SceneClipmapTier::Medium}) {
        FloorView f;
        if (!f.start(rn::GiSceneKind::Emissive)) return;
        if (tier != rn::SceneClipmapTier::Low && f.dev->capabilities().backend != jage::rhi::Backend::Metal) continue;
        f.settings.scene_clipmap = tier;
        JAGE_CHECK(rn::gi_enable_emitter(*f.renderer, f.world, f.scene, f.error));
        f.aim({"pin", {-0.72, 0, 1.28}, {0, 1, 0}});
        if (screen && !gather_floor(f, tier)) return;
        const auto light = [&] {
            std::vector<float> pixels;
            f.world.advance_tick();
            if (!f.renderer->render_to_float(f.world, f.settings, pixels, f.error)) return -1.0;
            double value = 0;
            for (unsigned y = 43; y < 47; ++y) for (unsigned x = 78; x < 82; ++x) {
                const auto* c = pixels.data() + (y * 160 + x) * 4;
                value += (0.2126 * static_cast<double>(c[0]) + 0.7152 * static_cast<double>(c[1]) + 0.0722 * static_cast<double>(c[2])) / 16;
            }
            return value;
        };
        // the gather's rays differ from frame to frame, so one motion tells of one stretch of them: the bound holds for the worst of eight, each from a fixed frame on
        double worst = 0, peak = 0;
        for (unsigned start = 0; start < (screen ? 8u : 1u); ++start) {
            f.world.get<jage::scene::Transform>(f.scene.emitter)->position.x = -1;
            const auto initial = f.centre(screen ? 42u : 45u);
            double previous = 0.2126 * initial[0] + 0.7152 * initial[1] + 0.0722 * initial[2];
            if (screen) {
                JAGE_CHECK(f.renderer->stats().final_gather == f.settings.final_gather && f.renderer->still_frames() > 1);
                f.renderer->reset_history();
                for (unsigned k = 0; k < 64 + 5 * start; ++k) previous = light();
            }
            JAGE_CHECK(previous > 0);
            double sum = 0;
            std::array<double, 32> changes{};
            for (unsigned i = 0; i < changes.size(); ++i) {
                f.world.get<jage::scene::Transform>(f.scene.emitter)->position.x = -1.0f + 0.05f * static_cast<float>(i + 1);
                const double value = light();
                if (value < 0) { JAGE_CHECK(false); return; }
                changes[i] = std::abs(value - previous);
                previous = value;
                sum += value;
            }
            JAGE_CHECK(sum > 0);
            if (sum <= 0) return;
            std::sort(changes.begin(), changes.end());
            const double p95 = changes[30] * 32 / sum;
            std::printf("    %s moving floor, motion %u: mean %.6f p95 %.6f peak %.6f\n", std::string(rn::scene_clipmap_tier_name(tier)).c_str(), start, sum / 32, p95, changes.back());
            worst = std::max(worst, p95);
            peak = std::max(peak, changes.back());
        }
        const double limit = screen ? (tier == rn::SceneClipmapTier::Medium ? 0.27 : 0.26) : (tier == rn::SceneClipmapTier::Low ? 0.04 : 0.14);
        JAGE_CHECK(peak > 0.0001 && worst <= limit);
    }
}

JAGE_TEST(gigpu, moving_emitter_changes_the_visible_receiver_within_its_bound) { check_moving_floor(false); }
JAGE_TEST(gigpu, moving_emitter_stays_within_the_screen_event_bound) { check_moving_floor(true); }

JAGE_TEST(gigpu, cliff_shadows_its_cave_and_colours_the_plain_out_of_view) {
    rn::GiSceneKind kind{};
    if (!rn::parse_gi_scene_kind("cliff", kind)) { JAGE_CHECK(false); return; }
    FloorView f;
    if (!f.start(kind)) return;
    const auto& plain = f.scene.desc.points.front();
    const auto ref = rn::gi_reference(f.scene.desc, plain);
    JAGE_CHECK(ref[0] > ref[1] && ref[1] > 0);
    for (auto tier : {rn::SceneClipmapTier::Low, rn::SceneClipmapTier::Medium, rn::SceneClipmapTier::High}) {
        if (tier != rn::SceneClipmapTier::Low && f.dev->capabilities().backend != jage::rhi::Backend::Metal) continue;
        f.settings.scene_clipmap = tier;
        f.aim(plain);
        const auto bounce = f.centre(45);
        const auto cell = f.centre(17);
        const double sky = 0.5 * f.centre(15)[0];
        const double ratio = (sky + bounce[0]) / std::max(1e-8, sky + bounce[1]);
        std::printf("    cliff %s ratio %.6f reference %.6f cell %.6f\n", std::string(rn::scene_clipmap_tier_name(tier)).c_str(), ratio, ref[0] / ref[1], cell[0]);
        constexpr double bound = 0.053;
        JAGE_CHECK(cell[0] > 0 && bounce[0] > bounce[1] && std::abs(ratio * ref[1] / ref[0] - 1) <= 0.365);
        std::vector<rn::ClipmapRay> rays;
        for (const auto& dir : rn::clipmap_cosine_directions({0, 1, 0}, 1024)) rays.push_back({{0, 0.2, 1}, dir});
        std::vector<rn::ClipmapRayResult> hits;
        JAGE_CHECK(rn::trace_clipmap_rays(*f.renderer, f.world, f.settings, rays, hits, f.error));
        double red = 0, green = 0;
        for (const auto& h : hits) {
            red += static_cast<double>(h.radiance[0]);
            green += static_cast<double>(h.radiance[1]);
        }
        const double traced = red / std::max(1e-8, green);
        std::printf("    plain cosine rays %.6f error %.6f\n", traced, std::abs(traced * ref[1] / ref[0] - 1));
        JAGE_CHECK(hits.size() == 1024 && traced > 1 && std::abs(traced * ref[1] / ref[0] - 1) <= bound);
        rays.clear();
        for (const auto& dir : rn::clipmap_cosine_directions({0, -1, 0}, 4096)) rays.push_back({{0, 0.2, 1}, dir});
        hits.clear();
        JAGE_CHECK(rn::trace_clipmap_rays(*f.renderer, f.world, f.settings, rays, hits, f.error));
        const auto missed = std::count_if(hits.begin(), hits.end(), [](const auto& h) { return h.outcome != rn::ClipmapRayOutcome::Hit; });
        auto& t = *f.world.get<jage::scene::Transform>(f.scene.camera);
        t.position = {0, -2, 2};
        f.world.advance_tick();
        const auto cave = f.centre(15);
        std::printf("    cliff missed %zu of %zu, cave %.6f\n", static_cast<std::size_t>(missed), hits.size(), cave[0]);
        JAGE_CHECK(hits.size() == 4096 && missed == 0);
        JAGE_CHECK(cave[0] <= 0.005);
    }
}

namespace {
bool settled_screen(FloorView& f, unsigned warm = 192) {
    std::uint32_t frames = 0;
    const bool ready = rn::jage_gi_test::settle(*f.renderer, f.world, f.settings, 1800, frames, f.error);
    JAGE_CHECK(ready);
    if (!ready) return false;
    f.renderer->reset_history();
    const bool ok = rn::gi_scene_run(*f.renderer, f.world, f.scene, f.settings, warm, false, f.error);
    JAGE_CHECK(ok);
    JAGE_CHECK(f.settings.msaa == 1 && f.renderer->still_frames() >= 48);
    JAGE_CHECK(f.renderer->stats().final_gather == f.settings.final_gather);
    return ok && f.renderer->still_frames() >= 48;
}

bool screen_frame(FloorView& f, std::vector<float>& pixels) {
    f.world.advance_tick();
    const bool ok = f.renderer->render_to_float(f.world, f.settings, pixels, f.error) && pixels.size() == f.settings.width * f.settings.height * 4;
    if (!ok) std::printf("    %s\n", f.error.c_str());
    JAGE_CHECK(ok);
    return ok;
}

double screen_mean(const std::vector<float>& image) {
    double sum = 0;
    for (std::size_t k = 0; k < image.size(); k += 4) sum += 0.2126 * static_cast<double>(image[k]) + 0.7152 * static_cast<double>(image[k + 1]) + 0.0722 * static_cast<double>(image[k + 2]);
    return 4 * sum / static_cast<double>(image.size());
}
}

JAGE_TEST(gigpu, a_split_frame_gathers_alike_in_its_halves) {
    if (jage::rhi::native_backend() != jage::rhi::Backend::Metal) return;
    FloorView f;
    if (!f.start(rn::GiSceneKind::Doorway) || !gather_floor(f, rn::SceneClipmapTier::Medium)) return;
    f.settings.debug_view = 42;
    f.aim({"lit", {-1.25, 0, 0}, {0, 1, 0}});
    const auto pose = *f.world.get_read<jage::scene::Transform>(f.scene.camera);
    auto camera = *f.world.get_read<rn::Camera>(f.scene.camera);
    camera.viewport = {0, 0, 0.5f, 1};
    *f.world.get<rn::Camera>(f.scene.camera) = camera;
    const std::vector<jage::ecs::TypeId> types = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Camera>()};
    const auto other = f.world.create(types);
    camera.viewport.x = 0.5f;
    camera.main = false;
    *f.world.get<rn::Camera>(other) = camera;
    *f.world.get<jage::scene::Transform>(other) = pose;
    if (!settled_screen(f)) return;
    std::vector<float> image;
    const auto halves = [&] {
        std::array<double, 2> sums{};
        for (std::size_t i = 0; i < image.size(); i += 4) sums[(i / 4) % 160 / 80] += static_cast<double>(image[i + 1]);
        std::printf("    left %.6f right %.6f\n", sums[0], sums[1]);
        return sums;
    };
    if (!screen_frame(f, image)) return;
    JAGE_CHECK(f.renderer->stats().gi_history_used);
    const auto same = halves();
    JAGE_CHECK(same[0] > 0 && std::abs(same[0] - same[1]) <= 0.006 * same[0]);
    f.world.get<jage::scene::Transform>(other)->position.x = 1.25f;
    ++f.world.get<rn::Camera>(other)->history_epoch;
    JAGE_CHECK(rn::gi_scene_run(*f.renderer, f.world, f.scene, f.settings, 128, false, f.error));
    if (!screen_frame(f, image)) return;
    const auto changed = halves();
    JAGE_CHECK(changed[0] > 0 && changed[1] > 0 && std::max(changed[0], changed[1]) > 1.5 * std::min(changed[0], changed[1]));
    std::vector<std::string> issues;
    f.settings.debug_view = 0;
    rn::render_settings_from_json(jage::core::json::Object{{"final_gather_split", false}}, f.settings, issues);
    if (!screen_frame(f, image)) return;
    JAGE_CHECK(f.renderer->stats().final_gather == rn::FinalGather::Off && f.renderer->stats().final_gather_reason == "split disabled");
    rn::render_settings_from_json(jage::core::json::Object{{"final_gather", "off"}}, f.settings, issues);
    std::vector<float> off;
    JAGE_CHECK(issues.empty() && screen_frame(f, off) && image == off);
}

JAGE_TEST(gigpu, the_gather_holds_its_bounds_under_the_temporal_method) {
    if (jage::rhi::native_backend() != jage::rhi::Backend::Metal) return;
    std::vector<float> still;
    std::uint64_t digest = 0;
    for (int repeat = 0; repeat < 2; ++repeat) {
        FloorView f;
        if (!f.start(rn::GiSceneKind::Box) || !gather_floor(f, rn::SceneClipmapTier::Medium)) return;
        f.settings.aa_method = rn::AaMethod::Temporal;
        // at 160 x 90 the trace has 40 x 23 texels, and the few beside an edge move the whole picture's mean
        f.settings.width = 640;
        f.settings.height = 360;
        f.world.get<rn::Camera>(f.scene.camera)->post_processing = true;
        if (!settled_screen(f)) return;
        std::vector<float> pixels;
        if (!screen_frame(f, pixels)) return;
        JAGE_CHECK(f.renderer->frame_jitter().phases != 0);
        std::uint64_t current_digest = 0;
        JAGE_CHECK(f.renderer->scene_clipmap()->light_digest(current_digest, f.error));
        if (repeat) { JAGE_CHECK(still == pixels && digest == current_digest); return; }
        digest = current_digest;
        still = pixels;
        const double mean = screen_mean(still);
        double previous = mean;
        std::array<double, 32> changes{};
        for (auto& delta : changes) {
            if (!screen_frame(f, pixels)) return;
            const double current = screen_mean(pixels);
            delta = std::abs(current - previous) / std::max(mean, 1e-8);
            previous = current;
        }
        std::sort(changes.begin(), changes.end());
        std::printf("    temporal box mean %.6f p95 %.6f\n", mean, changes[30]);
        JAGE_CHECK(mean > 0 && changes[30] <= 0.0013);
    }
}

static void check_closed_walls(rn::SceneClipmapTier tier) {
    if (jage::rhi::native_backend() != jage::rhi::Backend::Metal) return;
    for (const auto kind : {rn::GiSceneKind::ThinWalls, rn::GiSceneKind::ThinWallsPanel}) {
        FloorView f;
        if (!f.start(kind) || !gather_floor(f, tier)) return;
        f.settings.debug_view = 42;
        const auto& points = f.scene.desc.points;
        for (std::size_t i : {2u, 3u}) {
            const bool panel = kind == rn::GiSceneKind::ThinWallsPanel;
            const auto& wall = points[panel && i == 3 ? 4 : i];
            f.aim(panel ? points[i == 2 ? 3 : 5] : points.back());
            if (!settled_screen(f)) return;
            const double near = f.centre(42)[1];
            f.aim(wall);
            if (!settled_screen(f)) return;
            std::vector<float> pixels;
            if (!screen_frame(f, pixels)) return;
            double far = 0;
            for (std::size_t j = 1; j < pixels.size(); j += 4) far = std::max(far, static_cast<double>(pixels[j]));
            std::printf("    %s panel %d near %.8f far %.8f\n", wall.name.c_str(), static_cast<int>(panel), near, far);
            JAGE_CHECK(near > 0 && far <= 0.005 * near);
        }
    }
}

JAGE_TEST(gigpu, closed_walls_block_the_sky_and_the_outside_panel) { check_closed_walls(rn::SceneClipmapTier::Medium); }
JAGE_TEST(gigpu, thin_walls_hold_with_the_long_world_march) { check_closed_walls(rn::SceneClipmapTier::High); }

JAGE_TEST(gigpu, raw_cosine_rays_recover_the_furnace_before_filtering) {
    FloorView f;
    if (!f.start(rn::GiSceneKind::Furnace) || !gather_floor(f, rn::SceneClipmapTier::Medium)) return;
    f.settings.width = 80;
    f.settings.height = 45;
    f.settings.debug_view = 42;
    if (!settled_screen(f)) return;
    const auto& camera = *f.world.get_read<rn::Camera>(f.scene.camera);
    const auto xy = rn::world_to_screen_point(camera, rn::Extractor::world_matrix(f.world, f.scene.camera), 80, 45, {0, 0, 0});
    const auto pixel = static_cast<std::size_t>(xy.y) * 80 + static_cast<std::size_t>(xy.x);
    JAGE_CHECK(pixel < 80 * 45);
    if (pixel >= 80 * 45) return;
    f.renderer->measure_gather_ray(true);
    double sum = 0;
    std::vector<float> pixels;
    for (unsigned i = 0; i < 256; ++i) {
        if (!screen_frame(f, pixels)) return;
        sum += static_cast<double>(pixels[pixel * 4]) / static_cast<double>(f.renderer->frame_pre_exposure());
    }
    const auto& st = f.renderer->stats();
    JAGE_CHECK(st.gi_rays == 20 * 12 && st.final_gather == rn::FinalGather::Medium);
    const auto ref = rn::gi_reference(f.scene.desc, f.scene.desc.points[0])[0];
    std::printf("    raw furnace %.6f reference %.6f\n", sum / 256, ref);
    JAGE_CHECK(std::abs(sum / 256 - ref) <= 0.05 * ref);
}

JAGE_TEST(gigpu, the_white_room_feedback_converges_over_six_hundred_frames) {
    FloorView f;
    if (!f.start(rn::GiSceneKind::BoxWhite) || !gather_floor(f, rn::SceneClipmapTier::Medium)) return;
    f.settings.width = 80;
    f.settings.height = 45;
    f.settings.debug_view = 42;
    if (!settled_screen(f)) return;
    std::vector<float> pixels;
    double means[2]{};
    for (unsigned i = 0; i < 600; ++i) {
        if (!screen_frame(f, pixels)) return;
        if (i >= 472) means[(i - 472) / 64] += screen_mean(pixels) / 64;
    }
    JAGE_CHECK(f.renderer->stats().final_gather == rn::FinalGather::Medium && f.renderer->stats().gi_history_used);
    std::printf("    white room %.6f to %.6f\n", means[0], means[1]);
    JAGE_CHECK(means[0] > 0 && std::abs(means[0] - means[1]) < 0.05 * means[0]);
}

JAGE_TEST(gigpu, the_gather_preserves_the_open_skys_energy) {
    if (jage::rhi::native_backend() != jage::rhi::Backend::Metal) return;
    for (const auto tier : {rn::SceneClipmapTier::High, rn::SceneClipmapTier::Medium}) {
        FloorView f;
        if (!f.start(rn::GiSceneKind::FogOff) || !gather_floor(f, tier)) return;
        f.settings.debug_view = 42;
        f.aim(f.scene.desc.points.back());
        if (!settled_screen(f)) return;
        const double a = f.centre(42)[0] / static_cast<double>(f.renderer->frame_pre_exposure());
        const double sky = f.centre(15)[0] * f.scene.desc.sky[0];
        const double b = sky + f.centre(45)[0] / static_cast<double>(f.renderer->frame_pre_exposure());
        std::printf("    open ground screen %.6f cell %.6f\n", a, b);
        JAGE_CHECK(b > 0 && std::abs(a - b) <= 0.03 * b);
    }
}

JAGE_TEST(gigpu, transparent_blue_does_not_colour_the_gathered_floor) {
    if (jage::rhi::native_backend() != jage::rhi::Backend::Metal) return;
    for (const auto tier : {rn::SceneClipmapTier::High, rn::SceneClipmapTier::Medium}) {
        FloorView f;
        if (!f.start(rn::GiSceneKind::Bleed) || !gather_floor(f, tier)) return;
        f.settings.debug_view = 42;
        f.aim(f.scene.desc.points[0]);
        if (!settled_screen(f)) return;
        const auto plain = f.centre(42);
        using namespace jage;
        const ecs::TypeId types[]{ecs::type_id<scene::Transform>(), ecs::type_id<rn::MeshRenderer>()};
        const auto quad = f.world.create(types);
        f.world.get<scene::Transform>(quad)->position = {0, 0.7f, 0.5f};
        auto& mr = *f.world.get<rn::MeshRenderer>(quad);
        mr.mesh.id = 586801;
        mr.shadow_casting_mode = rn::ShadowCastingMode::Off;  // a transparent surface casts, and its shadow would change the light itself
        mr.material.id = 586802;
        f.renderer->bind_mesh(mr.mesh.id, f.renderer->meshes().add_primitive("jage/blue-pane", rn::make_plane(2, 2)));
        rn::GpuMaterial mat;
        mat.sampler = f.renderer->textures().sampler();
        mat.base_color[0] = mat.base_color[1] = 0;
        mat.base_color[2] = 1;
        mat.base_color[3] = 0.8f;
        f.renderer->bind_material(mr.material.id, f.renderer->materials().add("jage/pane", mat, "Lit", true, true));
        f.world.advance_tick();
        if (!settled_screen(f)) return;
        const auto pane = f.centre(42);
        JAGE_CHECK(f.renderer->stats().transparent_draws > 0 && f.renderer->stats().forward_split);
        JAGE_CHECK(plain[1] > 0 && pane[1] > 0);
        const double ratio = plain[0] / std::max(plain[1], 1e-8), through = pane[0] / std::max(pane[1], 1e-8);
        std::printf("    red over green %.6f with transparent blue %.6f\n", ratio, through);
        JAGE_CHECK(ratio > 1 && std::abs(ratio - through) <= 0.02 * ratio);
    }
}

JAGE_TEST(gigpu, camera_targets_and_probe_captures_leave_the_gather_history_alone) {
    if (jage::rhi::native_backend() != jage::rhi::Backend::Metal) return;
    FloorView f;
    if (!f.start(rn::GiSceneKind::Box) || !gather_floor(f, rn::SceneClipmapTier::Medium)) return;
    using namespace jage;
    const ecs::TypeId pt[]{ecs::type_id<scene::Transform>(), ecs::type_id<rn::ReflectionProbe>()};
    const auto probe = f.world.create(pt);
    f.world.get<scene::Transform>(probe)->position = {0, 1, 0};
    f.world.get<rn::ReflectionProbe>(probe)->resolution = 16;
    f.settings.debug_view = 44;
    if (!settled_screen(f)) return;
    std::vector<float> pixels;
    if (!screen_frame(f, pixels)) return;
    const double mean = screen_mean(pixels);
    const ecs::TypeId ct[]{ecs::type_id<scene::Transform>(), ecs::type_id<rn::Camera>()};
    const auto camera = f.world.create(ct);
    const auto target = f.renderer->create_render_texture("jage/other", 64, 64);
    *f.world.get<scene::Transform>(camera) = *f.world.get<scene::Transform>(f.scene.camera);
    auto& c = *f.world.get<rn::Camera>(camera);
    c = *f.world.get<rn::Camera>(f.scene.camera);
    c.main = false;
    c.target_texture.id = target;
    assets::Image faces, rendered;
    JAGE_CHECK(f.renderer->capture_reflection_probe(f.world, f.settings, probe.id(), faces, f.error));
    if (!screen_frame(f, pixels)) return;
    JAGE_CHECK(f.renderer->read_render_texture(target, rendered) && !rendered.pixels.empty());
    JAGE_CHECK(f.renderer->stats().final_gather == rn::FinalGather::Medium && f.renderer->stats().gi_history_used);
    std::printf("    screen history %.6f after capture %.6f\n", mean, screen_mean(pixels));
    JAGE_CHECK(mean > 0.1 && std::abs(mean - screen_mean(pixels)) <= 0.05);
    ++f.world.get<rn::Camera>(f.scene.camera)->history_epoch;
    if (!screen_frame(f, pixels)) return;
    JAGE_CHECK(!f.renderer->stats().gi_history_used && screen_mean(pixels) <= 1.0 / 32);
}

// Path traced over every pixel of this view, a hit's indirect light under the cells' albedo cap of 0.9 (manual 15, "Reading the GI checks").
constexpr double kWhiteBoxTraced = 0.12976;

JAGE_TEST(gigpu, white_box_matches_the_traced_mean) {
    if (jage::rhi::native_backend() != jage::rhi::Backend::Metal) return;
    for (const auto tier : {rn::SceneClipmapTier::High, rn::SceneClipmapTier::Medium}) {
        FloorView f;
        if (!f.start(rn::GiSceneKind::BoxWhite) || !gather_floor(f, tier)) return;
        f.settings.debug_view = 42;
        if (!settled_screen(f)) return;
        std::vector<float> pixels;
        if (!screen_frame(f, pixels)) return;
        const double screen = screen_mean(pixels) / static_cast<double>(f.renderer->frame_pre_exposure());
        const double error = std::abs(screen - kWhiteBoxTraced) / kWhiteBoxTraced;
        std::printf("    white box screen %.6f traced %.6f difference %.6f\n", screen, kWhiteBoxTraced, error);
        JAGE_CHECK(error <= (tier == rn::SceneClipmapTier::High ? 0.067 : 0.102));
    }
}

namespace {
double centre_luminance(const std::vector<float>& pixels) {
    double sum = 0;
    for (std::size_t y = 43; y < 47; ++y) for (std::size_t x = 78; x < 82; ++x) {
        const auto* c = pixels.data() + (y * 160 + x) * 4;
        sum += 0.2126 * static_cast<double>(c[0]) + 0.7152 * static_cast<double>(c[1]) + 0.0722 * static_cast<double>(c[2]);
    }
    return sum / 16;
}
}

JAGE_TEST(gigpu, the_red_wall_keeps_bounce_when_the_sun_patch_leaves_the_screen) {
    if (jage::rhi::native_backend() != jage::rhi::Backend::Metal) return;
    for (const auto tier : {rn::SceneClipmapTier::High, rn::SceneClipmapTier::Medium}) {
        FloorView f;
        if (!f.start(rn::GiSceneKind::Box) || !gather_floor(f, tier)) return;
        f.settings.debug_view = 42;
        auto& cam = *f.world.get<rn::Camera>(f.scene.camera);
        cam.fov = 90;
        auto& pose = *f.world.get<jage::scene::Transform>(f.scene.camera);
        pose.position = {1.8f, 1.5f, 0.5f};
        pose.rotation = rn::quat_from_euler_degrees(0, 90, 0);
        f.world.advance_tick();
        double means[2]{};
        for (int view = 0; view < 2; ++view) {
            if (view) f.world.get<jage::scene::Transform>(f.scene.camera)->position.x = -1;
            f.world.advance_tick();
            if (!settled_screen(f)) return;
            std::vector<float> pixels;
            for (int i = 0; i < 32; ++i) {
                if (!screen_frame(f, pixels)) return;
                means[view] += centre_luminance(pixels) / 32;
            }
        }
        const double error = std::abs(means[1] - means[0]) / std::max(means[0], 1e-8);
        std::printf("    wall on %.6f off %.6f difference %.6f\n", means[0], means[1], error);
        JAGE_CHECK(means[0] > 0 && means[1] > 0 && error <= (tier == rn::SceneClipmapTier::High ? 0.2 : 0.191));
    }
}

// Bug: the depth prepass found its pipeline by the bits its stages read and its bindings by the whole variant, so with the cell bounce on
// a second material of the same form bound nothing and its draw was left out.
JAGE_TEST(gigpu, every_material_of_one_depth_normals_form_is_bound_with_the_cell_bounce) {
    FloorView f;
    if (!f.start(rn::GiSceneKind::Emissive)) return;
    f.settings.depth_normals_prepass = true;
    int unbound = 0;
    jage::core::set_diagnostic_listener([](const jage::core::Diagnostic& d, void* user, void*) {
        if (d.message.find("never set") != std::string::npos) ++*static_cast<int*>(user);
    }, &unbound, nullptr);
    std::vector<float> pixels;
    bool drawn = true;
    for (int k = 0; k < 4 && drawn; ++k) {
        f.world.advance_tick();
        drawn = f.renderer->render_to_float(f.world, f.settings, pixels, f.error);
    }
    jage::core::set_diagnostic_listener(nullptr, nullptr, nullptr);
    std::printf("    %d draws left out for unbound buffers\n", unbound);
    JAGE_CHECK(drawn && unbound == 0);
}

// Path traced for the sixteen pixels at the centre with the box where it stops (manual 15, "Reading the GI checks").
constexpr double kUncoveredWallTraced = 1.2317;

JAGE_TEST(gigpu, moving_box_uncovers_the_back_wall) {
    if (jage::rhi::native_backend() != jage::rhi::Backend::Metal) return;
    for (const auto tier : {rn::SceneClipmapTier::High, rn::SceneClipmapTier::Medium}) {
        FloorView f;
        if (!f.start(rn::GiSceneKind::Emissive) || !gather_floor(f, tier)) return;
        JAGE_CHECK(rn::gi_enable_emitter(*f.renderer, f.world, f.scene, f.error));
        f.settings.debug_view = 42;
        auto& pose = *f.world.get<jage::scene::Transform>(f.scene.camera);
        pose.position = {0, 0.15f, 1.5f};
        pose.rotation = rn::quat_from_euler_degrees(0, 0, 0);
        f.world.get<jage::scene::Transform>(f.scene.emitter)->position = {-0.5f, 0.15f, -1.5f};
        f.world.advance_tick();
        if (!settled_screen(f)) return;
        std::vector<float> pixels;
        for (int frame = 1; frame <= 18; ++frame) {
            f.world.get<jage::scene::Transform>(f.scene.emitter)->position.x = -0.5f + 0.05f * static_cast<float>(frame);
            if (!screen_frame(f, pixels)) return;
        }
        const double uncovered = centre_luminance(pixels);
        if (!settled_screen(f) || !screen_frame(f, pixels)) return;
        const double settled = centre_luminance(pixels);
        const double error = std::abs(uncovered - settled) / std::max(settled, 1e-8);
        const double off = std::abs(settled - kUncoveredWallTraced) / kUncoveredWallTraced;
        std::printf("    uncovered %.6f settled %.6f difference %.6f, traced %.6f off by %.6f\n", uncovered, settled, error, kUncoveredWallTraced, off);
        JAGE_CHECK(settled > 0 && error <= (tier == rn::SceneClipmapTier::High ? 0.146 : 0.562));
        JAGE_CHECK(off <= (tier == rn::SceneClipmapTier::High ? 0.233 : 0.14));
    }
}
