#include "jage/renderer/scene_clipmap_scene.hpp"
#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <initializer_list>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "jage/assets/model.hpp"
#include "jage/core/json.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/ambient_occlusion.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/math.hpp"
#include "jage/renderer/project_assets.hpp"
#include "jage/renderer/quality.hpp"
#include "jage/renderer/reflections_scene.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/renderer/scene_clipmap.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/scene/components.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "../src/local_shadows.hpp"

namespace rn = jage::renderer;
namespace r = jage::rhi;

namespace {
struct Gpu {
    std::unique_ptr<r::Device> device;
    std::unique_ptr<rn::Renderer> renderer;
    bool jobs_here = false, ok = false;
    Gpu() {
        device = r::create_device({});
        if (!device || device->capabilities().backend == r::Backend::Null) return;
        if (!jage::jobs::started()) { jage::jobs::start(); jobs_here = true; }
        renderer = std::make_unique<rn::Renderer>(*device);
        std::string error;
        ok = renderer->init(error);
    }
    ~Gpu() {
        renderer.reset();
        device.reset();
        if (jobs_here && jage::jobs::started()) jage::jobs::stop();
    }
};
using Picture = std::vector<float>;
using Colour = std::array<double, 3>;
double luma(const Colour& c) { return 0.2126 * c[0] + 0.7152 * c[1] + 0.0722 * c[2]; }
Colour mean(const Picture& px, std::uint32_t width, std::uint32_t x0, std::uint32_t y0, std::uint32_t x1, std::uint32_t y1) {
    Colour c{};
    for (std::uint32_t y = y0; y < y1; ++y) for (std::uint32_t x = x0; x < x1; ++x) for (std::size_t k = 0; k < 3; ++k) c[k] += static_cast<double>(px[(static_cast<std::size_t>(y) * width + x) * 4 + k]);
    for (double& v : c) v /= static_cast<double>(x1 - x0) * (y1 - y0);
    return c;
}
// a scene with its clipmap settled, and frames of it
struct Stage {
    Gpu gpu;
    jage::ecs::World world;
    rn::ReflectionScene scene;
    rn::RenderSettings settings = rn::reflection_scene_settings();
    std::string error;
    bool ok = false;
    std::uint32_t settled = 0;  // the frames the clipmap took
    explicit Stage(rn::ReflectionSceneKind kind) {
        if (!jage::test::require_graphics_device(gpu.ok, "renderer reflections")) return;
        settings.width = 320; settings.height = 180;
        ok = rn::build_reflection_scene(*gpu.renderer, world, kind, scene, error) && rn::settle_clipmap(*gpu.renderer, world, settings, 1200, settled, error);
        if (!ok) std::printf("    %s\n", error.c_str());
        JAGE_CHECK(ok);
        if (ok && gpu.renderer->stats().reflections.tier == rn::ReflectionsTier::Off) { std::printf("    no reflections here: %s\n", std::string(gpu.renderer->stats().reflections.reason).c_str()); JAGE_CHECK(gpu.renderer->stats().reflections.reason != "the pipelines build"); ok = false; }
    }
    [[nodiscard]] Picture frames(const rn::RenderSettings& s, std::uint32_t n) {
        Picture px;
        for (std::uint32_t i = 0; i < n; ++i) { world.advance_tick(); JAGE_CHECK(gpu.renderer->render_to_float(world, s, px, error)); }
        return px;
    }
    [[nodiscard]] Picture still(const rn::RenderSettings& s) { gpu.renderer->reset_history(); return frames(s, 48); }
    void look(const jage::schema::Vec3& eye, float pitch, float yaw) {
        auto* t = world.get<jage::scene::Transform>(scene.camera);
        t->position = eye; t->rotation = rn::quat_from_euler_degrees(pitch, yaw, 0);
        world.advance_tick();
    }
};
}  // namespace

// Off runs no pass and leaves the picture to the byte: the setting at off, a strength of zero and a renderer that traced before agree.
JAGE_TEST(reflections, off_is_the_picture_without_the_method) {
    Stage st(rn::ReflectionSceneKind::Hall);
    if (!st.ok) return;
    rn::RenderSettings off = st.settings, none = st.settings;
    off.reflections = rn::ReflectionsTier::Off;
    none.reflections_strength = 0;
    const Picture before = st.still(off);
    JAGE_CHECK(!st.gpu.renderer->stats().depth_normals && !st.gpu.renderer->stats().depth_pyramid && st.gpu.renderer->stats().reflections.gpu_bytes == 0);
    const Picture traced = st.still(st.settings);
    JAGE_CHECK(traced != before && st.gpu.renderer->stats().reflections.gpu_bytes != 0);
    JAGE_CHECK(st.still(off) == before);
    JAGE_CHECK(st.still(none) == before);
}

// The glowing block stands behind the camera, where no pixel shows it, and no probe covers the hall: the metal wall ahead shows it red.
JAGE_TEST(reflections, an_object_behind_the_camera_shows_in_metal) {
    Stage st(rn::ReflectionSceneKind::Hall);
    if (!st.ok) return;
    const std::uint32_t w = st.settings.width;
    st.look({0, 1.6f, 1}, 0, 0);
    const Colour with = mean(st.still(st.settings), w, 157, 87, 163, 92);
    rn::RenderSettings screen = st.settings;
    screen.reflections_world = false;
    const Colour without = mean(st.still(screen), w, 157, 87, 163, 92);
    std::printf("    the wall's middle: %.3f %.3f %.3f with the clipmap, %.3f %.3f %.3f with the screen alone\n", with[0], with[1], with[2], without[0], without[1], without[2]);
    JAGE_CHECK(with[0] > 2.5 * with[1] && without[0] < 2 * without[1]);
}

JAGE_TEST(reflections, a_wall_seen_edge_on_mirrors_the_red_block_in_every_column) {
    Stage st(rn::ReflectionSceneKind::Hall);
    if (!st.ok) return;
    auto* block = st.world.get<jage::scene::Transform>(st.scene.glow);
    block->position = {4, 1.5f, -6.5f};
    block->scale = {0.4f, 3, 2.4f};
    st.look({-5, 1.5f, -7.55f}, 0, -90);
    st.settings.reflections = rn::ReflectionsTier::Half;
    st.settings.reflections_world = false;
    const Picture wall = st.frames(st.settings, 12);
    for (std::uint32_t x = 128; x < 136; ++x) {
        const Colour c = mean(wall, st.settings.width, x, 80, x + 1, 100);
        std::printf("    column %u: %.4f %.4f %.4f\n", x, c[0], c[1], c[2]);
        JAGE_CHECK(c[0] > 2 * c[1]);
    }
}

// What the screen loses at its edge the clipmap goes on with, without a probe over the floor: an evenly lit wall reflected on both sides of the edge.
JAGE_TEST(reflections, the_screen_and_the_clipmap_agree_on_a_walls_light) {
    Stage st(rn::ReflectionSceneKind::Room);
    if (!st.ok) return;
    rn::RenderSettings world_only = st.settings;
    world_only.reflections_distance = 1;  // the screen ends a metre from the surface: the ball's far reflections come from the cells
    const Picture screen = st.still(st.settings), cells = st.still(world_only);
    const Colour a = mean(screen, st.settings.width, 90, 60, 230, 170), b = mean(cells, st.settings.width, 90, 60, 230, 170);
    std::printf("    mean light over the room's floor and metal: %.4f with the screen first, %.4f with the cells beyond a metre\n", luma(a), luma(b));
    JAGE_CHECK(std::abs(luma(a) - luma(b)) <= 0.10 * luma(a));
}

// A closed room: its metal mirrors the lit walls, and the sky outside changes nothing.
JAGE_TEST(reflections, a_closed_room_mirrors_no_sky) {
    Stage st(rn::ReflectionSceneKind::Room);
    if (!st.ok) return;
    const Picture on = st.still(st.settings);
    // where the mirror ball stands on the glossy floor its rim shows no spot of the sky for the two to hand on
    rn::RenderSettings large = st.settings;
    large.width = 960; large.height = 540;
    const Picture foot = st.still(large);
    double brightest = 0;
    for (std::uint32_t y = 320; y < 430; ++y) for (std::uint32_t x = 320; x < 380; ++x) brightest = std::max(brightest, luma(mean(foot, large.width, x, y, x + 1, y + 1)));
    std::printf("    under the ball at most %.3f\n", brightest);
    JAGE_CHECK(brightest < 0.3);
    auto* env = st.world.get<rn::Environment>(st.scene.environment);
    env->ambient_intensity = env->reflection_intensity = 0;
    st.world.advance_tick();
    std::uint32_t frames = 0;
    JAGE_CHECK(rn::settle_clipmap(*st.gpu.renderer, st.world, st.settings, 1200, frames, st.error));
    const Picture without = st.still(st.settings);
    // the brushed ball's upper half and the mirror ball's
    for (const std::array<std::uint32_t, 4>& box : {std::array<std::uint32_t, 4>{100, 80, 124, 96}, std::array<std::uint32_t, 4>{196, 80, 220, 96}}) {
        const Colour a = mean(on, st.settings.width, box[0], box[1], box[2], box[3]), b = mean(without, st.settings.width, box[0], box[1], box[2], box[3]);
        std::printf("    metal: %.3f %.3f %.3f under the sky, %.3f %.3f %.3f without it\n", a[0], a[1], a[2], b[0], b[1], b[2]);
        JAGE_CHECK(std::abs(luma(a) - luma(b)) < 0.03 * luma(b) && luma(b) > 0.02 && a[2] < a[0]);
    }
}

// A moving ball's surface lies inside the box that stands for it: rays that start in there mirror the sky above, not the ball's own mean colour.
JAGE_TEST(reflections, a_moving_object_does_not_mirror_itself) {
    Stage st(rn::ReflectionSceneKind::Hall);
    if (!st.ok) return;
    rn::GpuMaterial m;
    m.sampler = st.gpu.renderer->textures().sampler();
    m.base_color[0] = 0.8f; m.base_color[1] = 0.1f; m.base_color[2] = 0.8f;
    m.smoothness = 1; m.metallic = 1;
    auto* mr = st.world.get<rn::MeshRenderer>(st.scene.mover);
    mr->material.id = 990003u; mr->mesh.id = 990004u;
    st.gpu.renderer->bind_material(mr->material.id, st.gpu.renderer->materials().add("test/moving-mirror", m, "Lit", false, false));
    st.gpu.renderer->bind_mesh(mr->mesh.id, st.gpu.renderer->meshes().add_primitive("test/moving-ball", rn::make_sphere(0.5f, 48, 32)));
    st.world.get<jage::scene::Transform>(st.scene.mover)->scale = {2, 2, 2};
    st.look({0, 4, 2}, -60, 0);
    // the screen ends before a ray leaves the box, so the rest of the way starts inside it
    rn::RenderSettings on = st.settings, off = st.settings;
    on.reflections_distance = 0.02f;
    off.reflections = rn::ReflectionsTier::Off;
    auto moving = [&](const rn::RenderSettings& s) {
        Picture px;
        for (int k = 0; k < 48; ++k) {
            st.world.get<jage::scene::Transform>(st.scene.mover)->position = {0.05f * static_cast<float>(k % 2), 1, 0.27f};
            px = st.frames(s, 1);
        }
        return mean(px, s.width, 145, 75, 175, 105);
    };
    const Colour a = moving(on), b = moving(off);
    std::printf("    its top: %.3f %.3f %.3f traced, %.3f %.3f %.3f without\n", a[0], a[1], a[2], b[0], b[1], b[2]);
    JAGE_CHECK(b[2] > 0.02 && std::abs(luma(a) - luma(b)) < 0.15 * luma(b));
}

// A pane between the camera and the metal wall mirrors the block behind the camera, and what lies behind the pane stays as it was.
JAGE_TEST(reflections, a_pane_mirrors_what_stands_behind_the_camera) {
    Stage st(rn::ReflectionSceneKind::Hall);
    if (!st.ok) return;
    const std::uint32_t w = st.settings.width;
    st.world.get<jage::scene::Transform>(st.scene.pane)->position = {0, 1.4f, 0};
    st.look({0, 1.6f, 5}, 0, 0);
    const Picture on = st.still(st.settings);
    const std::uint64_t bytes = st.gpu.renderer->stats().reflections.gpu_bytes;
    rn::RenderSettings opaque = st.settings;
    opaque.reflections_transparent = false;
    const Picture off = st.still(opaque);
    // beside the wall's own image of the block (six pixels wide) the pane shows it twelve pixels wide
    const Colour a = mean(on, w, 151, 88, 154, 92), b = mean(off, w, 151, 88, 154, 92);
    std::printf("    the pane beside the wall's image: %.3f %.3f %.3f traced, %.3f %.3f %.3f without\n", a[0], a[1], a[2], b[0], b[1], b[2]);
    JAGE_CHECK(a[0] - b[0] > 0.02 && a[0] - b[0] > 2 * (a[2] - b[2]));
    JAGE_CHECK(bytes > st.gpu.renderer->stats().reflections.gpu_bytes);
    const Colour floor_on = mean(on, w, 20, 140, 60, 170), floor_off = mean(off, w, 20, 140, 60, 170);
    JAGE_CHECK(std::abs(luma(floor_on) - luma(floor_off)) < 0.02 * luma(floor_off));
}

// Under MSAA the edge of a wall before the sky mirrors as wall and sky: the camera's clear colour, which no pixel shows, is in no reflection.
JAGE_TEST(reflections, a_silhouette_mirrors_no_clear_colour) {
    Stage st(rn::ReflectionSceneKind::Hall);
    if (!st.ok) return;
    st.settings.msaa = 4;
    auto* cam = st.world.get<rn::Camera>(st.scene.camera);
    cam->msaa = 4;
    // a transparent in the frame, which lets the sky wait for its pass
    st.world.get<jage::scene::Transform>(st.scene.pane)->position = {2, 1.4f, 0};
    st.world.advance_tick();
    // Both histories start with the pane's shadow at rest.
    (void)st.frames(st.settings, rn::local_shadows::kRestFrames + 1);
    cam = st.world.get<rn::Camera>(st.scene.camera);
    cam->clear_color = {0, 0, 0, 1};
    const Picture dark = st.still(st.settings);
    cam = st.world.get<rn::Camera>(st.scene.camera);
    cam->clear_color = {0, 60, 0, 1};
    st.world.advance_tick();
    const Picture green = st.still(st.settings);
    std::size_t other = 0;
    for (std::size_t i = 0; i < dark.size(); ++i) other += dark[i] != green[i] ? 1u : 0u;
    std::printf("    %zu values differ between a black and a green clear colour\n", other);
    JAGE_CHECK(!dark.empty() && other == 0);
}

// The wet street mirrors the sky at its end as the placed mirror over it does, not a dimmer stand-in: by the clipmap, and by the screen alone.
JAGE_TEST(reflections, the_sky_down_a_street_mirrors_at_its_strength) {
    Stage st(rn::ReflectionSceneKind::Street);
    if (!st.ok) return;
    // the scene's reflections take a twentieth of the sky, a mirror shows all of it
    auto* env = st.world.get<rn::Environment>(st.scene.environment);
    env->ambient_intensity = env->reflection_intensity = 1;
    st.world.advance_tick();
    std::uint32_t settled = 0;
    JAGE_CHECK(rn::settle_clipmap(*st.gpu.renderer, st.world, st.settings, 1200, settled, st.error));
    rn::RenderSettings screen = st.settings, mirror = st.settings;
    screen.reflections_world = false;
    mirror.reflections = rn::ReflectionsTier::Off;
    const auto strip = [&](const rn::RenderSettings& s) { return luma(mean(st.still(s), s.width, 146, 100, 154, 116)); };
    const double cells = strip(st.settings), alone = strip(screen);
    rn::place_floor_mirror(st.world, st.scene, mirror);
    const double placed = strip(mirror);
    std::printf("    the sky in the street: %.4f with the clipmap, %.4f with the screen alone, %.4f in the placed mirror\n", cells, alone, placed);
    JAGE_CHECK(placed > 0.004 && std::abs(cells - placed) < 0.15 * placed && std::abs(alone - placed) < 0.15 * placed);
}

// The metal wall mirrors the floor up to the wall behind it: a ray that ends beside a surface takes that surface's light, never the black of a crevice.
JAGE_TEST(reflections, a_floor_seen_in_a_far_mirror_has_no_black_band) {
    Stage st(rn::ReflectionSceneKind::Hall);
    if (!st.ok) return;
    rn::RenderSettings light = st.settings;
    light.width = 1280; light.height = 720;
    light.debug_view = rn::kReflectionLightDebugView;
    const Picture px = st.still(light);
    std::uint32_t black = 0;
    for (std::uint32_t y = 317; y < 323; ++y)
        for (std::uint32_t x = 610; x < 670; ++x) {
            const std::size_t i = (static_cast<std::size_t>(y) * 1280 + x) * 4;
            black += std::max({px[i], px[i + 1], px[i + 2]}) < 0.01f ? 1u : 0u;
        }
    std::printf("    %u of 360 texels of the mirrored floor are black\n", black);
    JAGE_CHECK(black == 0);
}

// A mirror gathers its whole pixel: a small picture shows what one of four times its size averages to.
JAGE_TEST(reflections, a_mirror_shows_its_whole_pixel) {
    Stage st(rn::ReflectionSceneKind::Hall);
    if (!st.ok) return;
    rn::RenderSettings small = st.settings, large = st.settings;
    small.debug_view = large.debug_view = rn::kReflectionLightDebugView;
    large.width = 1280; large.height = 720;
    const Picture fine = st.still(large), coarse = st.still(small);
    double sum = 0, whole = 0;
    for (std::uint32_t y = 46; y < 84; ++y) for (std::uint32_t x = 98; x < 222; ++x) {
        const double want = luma(mean(fine, 1280, x * 4, y * 4, x * 4 + 4, y * 4 + 4));
        sum += std::abs(luma(mean(coarse, 320, x, y, x + 1, y + 1)) - want);
        whole += want;
    }
    std::printf("    the far mirror against its fourfold picture: %.4f of its light off\n", sum / whole);
    JAGE_CHECK(sum / whole < 0.045);  // 0.036, with one ray through the pixel's centre 0.055
}

// A block that moves is in the reflection after two frames and leaves no ghost after eight.
JAGE_TEST(reflections, a_moved_object_takes_its_reflection_along) {
    Stage st(rn::ReflectionSceneKind::Hall);
    if (!st.ok) return;
    auto* t = st.world.get<jage::scene::Transform>(st.scene.mover);
    const auto put = [&](float x) { t = st.world.get<jage::scene::Transform>(st.scene.mover); t->position = {x, 0.75f, -2}; st.world.advance_tick(); };
    put(-4.5f);
    (void)st.still(st.settings);
    put(-2.0f);
    const Picture two = st.frames(st.settings, 2), eight = st.frames(st.settings, 6), rest = st.frames(st.settings, 60);
    double early = 0, late = 0;
    std::size_t n = 0;
    for (std::uint32_t y = 110; y < 180; ++y) for (std::uint32_t x = 20; x < 150; ++x) {
        const std::size_t i = (static_cast<std::size_t>(y) * st.settings.width + x) * 4 + 1;
        early += std::abs(static_cast<double>(two[i] - rest[i])); late += std::abs(static_cast<double>(eight[i] - rest[i])); ++n;
    }
    std::printf("    the floor's mean difference to rest: %.4f after two frames, %.4f after eight\n", early / static_cast<double>(n), late / static_cast<double>(n));
    JAGE_CHECK(early / static_cast<double>(n) < 0.02 && late / static_cast<double>(n) < 0.008);
}

// A shiny block crossing the picture drags no trail over the floor it left: moving receivers have no velocity, the plane test refuses their history.
JAGE_TEST(reflections, a_moving_receiver_leaves_no_trail) {
    Stage st(rn::ReflectionSceneKind::Hall);
    if (!st.ok) return;
    for (int k = 0; k <= 20; ++k) {
        auto* t = st.world.get<jage::scene::Transform>(st.scene.mover);
        t->position = {-4.0f + 0.2f * static_cast<float>(k), 0.75f, 1};
        (void)st.frames(st.settings, 1);
    }
    const Picture moved = st.frames(st.settings, 1), rest = st.frames(st.settings, 60);
    double worst = 0;
    for (std::uint32_t y = 100; y < 176; y += 4) for (std::uint32_t x = 4; x < 130; x += 4) {
        const double a = luma(mean(moved, st.settings.width, x, y, x + 4, y + 4)), b = luma(mean(rest, st.settings.width, x, y, x + 4, y + 4));
        worst = std::max(worst, std::abs(a - b));
    }
    std::printf("    the largest 4 x 4 difference on the floor behind it: %.4f\n", worst);
    JAGE_CHECK(worst < 0.08);
}

// Two renderers draw the same still to the byte.
JAGE_TEST(reflections, a_still_is_the_same_in_two_renderers) {
    Picture first, second;
    for (Picture* px : {&first, &second}) {
        Stage st(rn::ReflectionSceneKind::Hall);
        if (!st.ok) return;
        *px = st.still(st.settings);
        std::printf("    the cells settled in %u frames\n", st.settled);
    }
    std::size_t differ = 0;
    float most = 0;
    for (std::size_t i = 0; i < first.size() && i < second.size(); ++i) if (first[i] != second[i]) { ++differ; most = std::max(most, std::abs(first[i] - second[i])); }
    std::printf("    %zu of %zu values differ, by at most %.6f\n", differ, first.size(), static_cast<double>(most));
    JAGE_CHECK(!first.empty() && first == second);
}

// At rest the picture holds: the 95th percentile of a pixel's change from frame to frame stays under one step of an 8-bit display.
JAGE_TEST(reflections, a_resting_camera_shows_a_resting_picture) {
    Stage st(rn::ReflectionSceneKind::Hall);
    if (!st.ok) return;
    const Picture a = st.still(st.settings), b = st.frames(st.settings, 1);
    std::vector<float> change;
    for (std::size_t i = 1; i < a.size(); i += 4) change.push_back(std::abs(a[i] - b[i]));
    std::sort(change.begin(), change.end());
    const float p95 = change[change.size() * 95 / 100];
    std::printf("    p95 %.5f, p99 %.5f\n", static_cast<double>(p95), static_cast<double>(change[change.size() * 99 / 100]));
    JAGE_CHECK(p95 < 1.0f / 255.0f);
}

// Without a lit clipmap the trace runs on the screen alone and leaves no declared parameter unset: a scene without dynamic GI, then the key off.
JAGE_TEST(reflections, a_scene_without_a_clipmap_binds_every_parameter) {
    std::unique_ptr<r::Device> device = jage::test::try_create_native_device("reflections-unset-parameters", true);
    if (!jage::test::require_graphics_device(device, "reflections without a clipmap")) return;
    if (!jage::jobs::started()) jage::jobs::start();
    rn::Renderer renderer(*device);
    std::string error;
    JAGE_CHECK(renderer.init(error));
    for (const bool world_off : {false, true}) {
        jage::ecs::World world;
        rn::ReflectionScene scene;
        JAGE_CHECK(rn::build_reflection_scene(renderer, world, rn::ReflectionSceneKind::Room, scene, error));
        rn::RenderSettings s = rn::reflection_scene_settings();
        s.width = 160; s.height = 90;
        if (world_off) s.reflections_world = false;
        else world.get<rn::Environment>(scene.environment)->dynamic_gi = false;
        const jage::test::RhiErrors errors;
        const r::ValidationCount before = r::validation_count_in_process();
        Picture px;
        const jage::test::HangDeadline deadline(120.0);  // the trace starts once its programs are made
        for (int i = 0; (i < 8 || renderer.stats().reflections.tier == rn::ReflectionsTier::Off) && deadline.open(); ++i) { world.advance_tick(); JAGE_CHECK(renderer.render_to_float(world, s, px, error)); }
        device->wait_idle();
        const r::ValidationCount after = r::validation_count_in_process();
        const rn::ReflectionStats& st = renderer.stats().reflections;
        std::printf("    %s: %s, %llu validation messages\n%s", world_off ? "the key off" : "no dynamic GI", std::string(st.reason).c_str(), static_cast<unsigned long long>(after.messages - before.messages), errors.text().c_str());
        JAGE_CHECK(st.tier != rn::ReflectionsTier::Off && st.reason == "screen");
        JAGE_CHECK(errors.text().empty() && after.messages == before.messages && device->gpu_errors() == 0);
    }
}

// A step of the render scale keeps the screen's hits in its own frame: with the screen alone the floor stays as bright as at rest.
JAGE_TEST(reflections, a_step_of_the_render_scale_keeps_the_screen_hits) {
    Stage st(rn::ReflectionSceneKind::Hall);
    if (!st.ok) return;
    rn::RenderSettings s = st.settings, smaller = st.settings;
    s.reflections_world = smaller.reflections_world = false;
    s.debug_view = smaller.debug_view = 46;
    smaller.width = 288; smaller.height = 162;
    const auto light = [](const Picture& px, const rn::RenderSettings& at) { return luma(mean(px, at.width, 0, at.height / 2, at.width, at.height)); };
    const double rest = light(st.still(smaller), smaller);
    (void)st.still(s);
    const double step = light(st.frames(smaller, 1), smaller);
    const bool history = st.gpu.renderer->stats().reflections.history;
    const double back = light(st.frames(s, 1), s);
    std::printf("    the floor's reflection %.4f at rest, %.4f in the frame of the step, %.4f in the step back\n", rest, step, back);
    JAGE_CHECK(history && rest > 0.01 && std::abs(step - rest) < 0.1 * rest && std::abs(back - rest) < 0.1 * rest);
}

// A cut takes no light of the view before it, and an orthographic camera traces the screen as a perspective one does.
JAGE_TEST(reflections, a_cut_starts_again_and_an_orthographic_camera_traces) {
    Stage st(rn::ReflectionSceneKind::Hall);
    if (!st.ok) return;
    rn::RenderSettings s = st.settings;
    s.reflections_world = false;
    s.debug_view = 46;
    const auto light = [&](const Picture& px) { return luma(mean(px, s.width, 0, s.height / 2, s.width, s.height)); };
    const double rest = light(st.still(s));
    ++st.world.get<rn::Camera>(st.scene.camera)->history_epoch;
    const double cut = light(st.frames(s, 1));
    const bool kept = st.gpu.renderer->stats().reflections.history;
    const double after = light(st.frames(s, 47));
    st.world.get<rn::Camera>(st.scene.camera)->orthographic = true;
    const Picture flat = st.still(s);
    const bool finite = std::all_of(flat.begin(), flat.end(), [](float v) { return std::isfinite(v); });
    std::printf("    the floor's reflection %.4f at rest, %.4f in the frame of the cut, %.4f after it, %.4f orthographic\n", rest, cut, after, light(flat));
    JAGE_CHECK(!kept && cut < 0.1 * rest && std::abs(after - rest) < 0.05 * rest);
    JAGE_CHECK(finite && light(flat) > 0.0);
}

// A clear coat over a rough base mirrors with the coat's smoothness: the lit pillars show in it, in the bare base they do not.
JAGE_TEST(reflections, a_coat_over_a_rough_base_takes_the_ray) {
    Stage st(rn::ReflectionSceneKind::Hall);
    if (!st.ok) return;
    rn::GpuMaterial m;
    m.sampler = st.gpu.renderer->textures().sampler();
    m.base_color[0] = m.base_color[1] = m.base_color[2] = 0.1f;
    m.smoothness = 0.1f;
    m.clear_coat_smoothness = 1;
    Colour contrast{};
    for (int k = 0; k < 2; ++k) {
        m.clear_coat_mask = k == 0 ? 0.0f : 1.0f;
        m.flags = k == 0 ? m.flags : m.flags | rn::kClearCoat;
        const std::uint32_t slot = st.gpu.renderer->materials().add(k == 0 ? "test/bare" : "test/coated", m, "Lit", false, false);
        auto* mr = st.world.get<rn::MeshRenderer>(st.scene.mover);
        mr->material.id = 990001u + static_cast<std::uint64_t>(k);
        st.gpu.renderer->bind_material(mr->material.id, slot);
        auto* t = st.world.get<jage::scene::Transform>(st.scene.mover);
        t->position = {0, 0.02f, -2}; t->scale = {12, 0.05f, 4};
        st.world.advance_tick();
        rn::RenderSettings off = st.settings;
        off.reflections = rn::ReflectionsTier::Off;
        const Picture on = st.still(st.settings), probe = st.still(off);
        for (std::size_t i = 0; i < on.size(); i += 4) contrast[static_cast<std::size_t>(k)] += std::abs(static_cast<double>(on[i] - probe[i]));
    }
    std::printf("    the trace changes the picture by %.1f under the bare base, %.1f under the coat\n", contrast[0], contrast[1]);
    JAGE_CHECK(contrast[1] > 1.3 * contrast[0]);
}

// The screen's occlusion darkens what a probe answers, never what a ray found.
JAGE_TEST(reflections, occlusion_leaves_a_traced_mirror_alone) {
    Stage st(rn::ReflectionSceneKind::Hall);
    if (!st.ok) return;
    rn::RenderSettings ao = st.settings;
    ao.ambient_occlusion = rn::AmbientOcclusionForm::Full;
    // the metal wall's foot, where the floor occludes it
    const Colour a = mean(st.still(st.settings), st.settings.width, 130, 80, 190, 84), b = mean(st.still(ao), st.settings.width, 130, 80, 190, 84);
    std::printf("    the metal's foot: %.4f without the occlusion, %.4f with it\n", luma(a), luma(b));
    JAGE_CHECK(std::abs(luma(a) - luma(b)) < 0.03 * luma(a));
}

namespace {
constexpr float kBarRadius = 0.0125f, kBarLength = 0.7f, kBarHeight = 1.1f, kBarFov = 30;
constexpr jage::schema::Vec3 kBarEye{-0.9f, 1.42f, 0.14f};
// a round bar along x with flat ends
jage::assets::MeshPrimitive make_bar() {
    constexpr std::uint32_t kSides = 64;
    jage::assets::MeshPrimitive p;
    p.name = "bar";
    for (const float end : {-1.0f, 1.0f}) for (const bool cap : {false, true}) for (std::uint32_t k = 0; k <= kSides; ++k) {
        const float a = static_cast<float>(k) / kSides * 6.2831853f, y = std::cos(a), z = std::sin(a);
        p.positions.push_back({end * kBarLength / 2, y * kBarRadius, z * kBarRadius});
        p.normals.push_back(cap ? jage::assets::Vec3{end, 0, 0} : jage::assets::Vec3{0, y, z});
        p.tangents.push_back(cap ? jage::assets::Vec4{0, 1, 0, 1} : jage::assets::Vec4{1, 0, 0, 1});
        p.uv0.push_back({end * 0.5f + 0.5f, static_cast<float>(k) / kSides});
        p.colors.push_back({1, 1, 1, 1});
    }
    constexpr std::uint32_t kRing = kSides + 1;
    for (std::uint32_t k = 0; k < kSides; ++k) for (const std::uint32_t i : {k, k + 1, 2 * kRing + k, k + 1, 2 * kRing + k + 1, 2 * kRing + k}) p.indices.push_back(i);
    for (std::uint32_t k = 1; k + 1 < kSides; ++k) for (const std::uint32_t i : {kRing, kRing + k + 1, kRing + k, 3 * kRing, 3 * kRing + k, 3 * kRing + k + 1}) p.indices.push_back(i);
    p.bounds_min = {-kBarLength / 2, -kBarRadius, -kBarRadius};
    p.bounds_max = {kBarLength / 2, kBarRadius, kBarRadius};
    return p;
}

// A polished steel bar `gap` metres before the wall at z = 0, seen along the wall. `room`: closed, with a lamp and, `probed`, a probe; else the wall stands alone under an even sky
struct BarStage {
    Gpu gpu;
    jage::ecs::World world;
    rn::RenderSettings settings = rn::test_scene_settings();
    std::string error;
    float gap = 0;
    bool ok = false;
    BarStage(float gap_, float wall, bool room, bool dynamic_gi, bool probed = true, float shift = 0) : gap(gap_) {
        if (!jage::test::require_graphics_device(gpu.ok, "renderer reflections")) return;
        settings.width = 640; settings.height = 360;
        rn::link_renderer_components();
        jage::scene::link_builtin_components();
        rn::Renderer& renderer = *gpu.renderer;
        const auto place = [&](const jage::schema::Vec3& pos, const jage::schema::Vec3& scale, jage::ecs::TypeId with) {
            const jage::ecs::Entity e = world.create(std::vector<jage::ecs::TypeId>{jage::ecs::type_id<jage::scene::Transform>(), with});
            auto* t = world.get<jage::scene::Transform>(e);
            t->position = {pos.x, pos.y, pos.z + shift}; t->scale = scale;
            return e;
        };
        const auto grey = [&](const char* key, float value, float smoothness, float metallic) {
            rn::GpuMaterial m;
            m.sampler = renderer.textures().sampler();
            m.base_color[0] = m.base_color[1] = m.base_color[2] = value;
            m.smoothness = smoothness; m.metallic = metallic;
            return renderer.materials().add(key, m, "Lit", false, false);
        };
        std::uint64_t id = 532700;
        const auto shape = [&](std::uint32_t mesh, const jage::schema::Vec3& pos, const jage::schema::Vec3& scale, std::uint32_t material) {
            auto* mr = world.get<rn::MeshRenderer>(place(pos, scale, jage::ecs::type_id<rn::MeshRenderer>()));
            mr->mesh.id = id++; mr->material.id = id++;
            renderer.bind_mesh(mr->mesh.id, mesh);
            renderer.bind_material(mr->material.id, material);
        };
        const std::uint32_t cube = renderer.meshes().add_primitive("bar/cube", rn::make_cube(1)), bar = renderer.meshes().add_primitive("bar/bar", make_bar());
        const std::uint32_t plaster = grey("bar/plaster", 0.62f, 0.1f, 0);
        shape(cube, {0, 1.3f, -0.125f}, {4.5f, 2.6f, 0.25f}, grey("bar/wall", wall, 0.1f, 0));
        shape(bar, {0, kBarHeight, gap + kBarRadius}, {1, 1, 1}, grey("bar/steel", 0.75f, 0.88f, 1));
        auto* env = world.get<rn::Environment>(place({}, {1, 1, 1}, jage::ecs::type_id<rn::Environment>()));
        env->ambient_mode = rn::AmbientMode::Flat;
        env->dynamic_gi = dynamic_gi;
        if (room) {
            shape(cube, {0, -0.125f, 2}, {4.5f, 0.25f, 4.5f}, plaster); shape(cube, {0, 2.725f, 2}, {4.5f, 0.25f, 4.5f}, plaster);
            shape(cube, {0, 1.3f, 4.125f}, {4.5f, 2.6f, 0.25f}, plaster);
            shape(cube, {-2.125f, 1.3f, 2}, {0.25f, 2.6f, 4}, plaster); shape(cube, {2.125f, 1.3f, 2}, {0.25f, 2.6f, 4}, plaster);
            auto* lamp = world.get<rn::Light>(place({0, 2.2f, 2}, {1, 1, 1}, jage::ecs::type_id<rn::Light>()));
            lamp->kind = rn::LightKind::Point; lamp->intensity = 15000; lamp->range = 8;
            for (float* c : {&env->ambient_sky_color.r, &env->ambient_sky_color.g, &env->ambient_sky_color.b}) *c *= 0.15f;
        }
        if (room && probed) {
            auto* probe = world.get<rn::ReflectionProbe>(place({0, 1.3f, 2}, {1, 1, 1}, jage::ecs::type_id<rn::ReflectionProbe>()));
            probe->type = rn::ReflectionProbeType::Realtime;
            probe->refresh_mode = rn::ReflectionProbeRefreshMode::OnAwake;
            probe->time_slicing = rn::ReflectionProbeTimeSlicing::NoTimeSlicing;
            probe->box_size = {4.2f, 2.8f, 4.2f}; probe->box_projection = true; probe->blend_distance = 0.05f;
        }
        const jage::ecs::Entity eye = place(kBarEye, {1, 1, 1}, jage::ecs::type_id<rn::Camera>());
        const Ray axis = at(settings.width / 2.0, settings.height / 2.0);
        world.get<jage::scene::Transform>(eye)->rotation = rn::quat_from_euler_degrees(static_cast<float>(std::asin(axis[1]) * 57.29577951), static_cast<float>(std::atan2(-axis[0], -axis[2]) * 57.29577951), 0);
        auto* cam = world.get<rn::Camera>(eye);
        cam->fov = kBarFov; cam->near_plane = 0.05f; cam->far_plane = 50; cam->msaa = 1; cam->main = true;
        cam->post_processing = false; cam->exposure_mode = rn::ExposureMode::Fixed; cam->ev100 = 5;
        renderer.add_feature(std::make_unique<rn::AmbientOcclusionFeature>(rn::AmbientOcclusionSettings{}));
        ok = true;
    }
    using Ray = std::array<double, 3>;
    // the ray through a point of the picture: the camera looks at the bar's middle
    [[nodiscard]] Ray at(double x, double y) const {
        const auto unit = [](Ray v) { const double l = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]); for (double& c : v) c /= l; return v; };
        const auto cross = [](const Ray& a, const Ray& b) { return Ray{a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]}; };
        const Ray f = unit({-static_cast<double>(kBarEye.x), static_cast<double>(kBarHeight - kBarEye.y), static_cast<double>(gap + kBarRadius - kBarEye.z)}), r = unit(cross(f, {0, 1, 0})), u = cross(r, f);
        const double half = std::tan(static_cast<double>(kBarFov) * 3.14159265358979 / 360), dx = (2 * x / settings.width - 1) * half * settings.width / settings.height, dy = (1 - 2 * y / settings.height) * half;
        return unit({f[0] + r[0] * dx + u[0] * dy, f[1] + r[1] * dx + u[1] * dy, f[2] + r[2] * dx + u[2] * dy});
    }
    // the bar's pixels whose mirrored ray meets the wall: their light, and that of the wall where the picture shows the place; `end`: the bar's flat end, which mirrors the wall farther back; `least`: the darkest tenth of the bar
    struct Seen { double bar = 0, wall = 0, black = 0, end = 0, least = 0; std::size_t pixels = 0, ends = 0; };
    [[nodiscard]] Seen measure(const Picture& px) const {
        Seen out;
        const double by = static_cast<double>(kBarHeight), bz = static_cast<double>(gap + kBarRadius), radius = static_cast<double>(kBarRadius);
        const auto value = [&](std::size_t i) { return luma({static_cast<double>(px[i * 4]), static_cast<double>(px[i * 4 + 1]), static_cast<double>(px[i * 4 + 2])}); };
        double walls = 0;
        std::size_t wall_pixels = 0;
        std::vector<double> lit;
        for (std::uint32_t y = 0; y < settings.height; ++y) for (std::uint32_t x = 0; x < settings.width; ++x) {
            const Ray d = at(x + 0.5, y + 0.5);
            const double oy = static_cast<double>(kBarEye.y) - by, oz = static_cast<double>(kBarEye.z) - bz, a = d[1] * d[1] + d[2] * d[2], b = oy * d[1] + oz * d[2], disc = b * b - a * (oy * oy + oz * oz - radius * radius);
            const std::size_t i = static_cast<std::size_t>(y) * settings.width + x;
            const double te = (-0.5 * static_cast<double>(kBarLength) - static_cast<double>(kBarEye.x)) / d[0], ey = oy + d[1] * te, ez = oz + d[2] * te;
            if (ey * ey + ez * ez < 0.8 * radius * radius) { out.end += value(i); ++out.ends; continue; }
            if (disc <= 0) {
                const double t = -static_cast<double>(kBarEye.z) / d[2];
                if (d[2] < 0 && std::abs(static_cast<double>(kBarEye.x) + d[0] * t) < 0.4 && std::abs(static_cast<double>(kBarEye.y) + d[1] * t - by) < 0.15) { walls += value(i); ++wall_pixels; }
                continue;
            }
            const double t = (-b - std::sqrt(disc)) / a, hx = static_cast<double>(kBarEye.x) + d[0] * t, ny = (oy + d[1] * t) / radius, nz = (oz + d[2] * t) / radius, dn = d[1] * ny + d[2] * nz;
            const double rz = d[2] - 2 * dn * nz;
            if (std::abs(hx) > 0.45 * static_cast<double>(kBarLength) || dn > -0.1 || rz > -0.2) continue;
            lit.push_back(value(i));
        }
        out.pixels = lit.size();
        out.end /= static_cast<double>(std::max<std::size_t>(out.ends, 1));
        out.wall = walls / static_cast<double>(std::max<std::size_t>(wall_pixels, 1));
        for (const double v : lit) { out.bar += v / static_cast<double>(lit.size()); out.black += v < 0.1 * out.wall ? 1.0 / static_cast<double>(lit.size()) : 0.0; }
        std::sort(lit.begin(), lit.end());
        const std::size_t tenth = lit.size() / 10;
        for (std::size_t i = 0; i < tenth; ++i) out.least += lit[i] / static_cast<double>(tenth);
        return out;
    }
    // the picture of a project with these settings
    [[nodiscard]] Picture draw(const char* project) {
        jage::core::json::Value json;
        jage::core::json::ParseError parse_error;
        JAGE_CHECK(jage::core::json::parse(project, json, parse_error));
        rn::RenderSettings s;
        std::vector<std::string> issues;
        rn::render_settings_from_json(rn::project_renderer_json(json, nullptr, "desktop"), s, issues);
        JAGE_CHECK(issues.empty());
        s.width = settings.width; s.height = settings.height; s.msaa = 1; s.render_scale = 1;
        std::uint32_t settled = 0;
        Picture px;
        gpu.renderer->reset_history();
        if (!rn::settle_clipmap(*gpu.renderer, world, s, 1200, settled, error)) { std::printf("    %s\n", error.c_str()); JAGE_CHECK(false); return px; }
        for (int k = 0; k < 48; ++k) { world.advance_tick(); JAGE_CHECK(gpu.renderer->render_to_float(world, s, px, error)); }
        return px;
    }
};
constexpr const char* kBarProjects[] = {R"({ "quality": { "default": "low" } })", R"({ "quality": { "default": "medium" } })", R"({ "quality": { "default": "high" } })", "{}"};
constexpr const char* kBarNames[] = {"low", "medium", "high", "no tier"};
}  // namespace

// A smooth bar a few centimetres before a wall shows the wall: light before a light one, dark before a dark one.
JAGE_TEST(reflections, a_polished_bar_close_to_a_wall_shows_the_wall) {
    for (const float gap : {0.02f, 0.05f}) {
        double light[4] = {};
        for (const float wall : {0.7f, 0.03f}) {
            BarStage st(gap, wall, true, false);
            if (!st.ok) return;
            for (std::size_t k = 0; k < 4; ++k) {
                const BarStage::Seen seen = st.measure(st.draw(kBarProjects[k]));
                std::printf("    %s, %.0f cm before a wall of %.2f: the bar %.4f, the wall %.4f, %.1f %% of %zu pixels black\n", kBarNames[k], static_cast<double>(gap) * 100, static_cast<double>(wall), seen.bar, seen.wall, 100 * seen.black, seen.pixels);
                JAGE_CHECK(seen.pixels > 500);
                if (wall > 0.5f) { light[k] = seen.bar; JAGE_CHECK(seen.bar > 0.5 * seen.wall && seen.black < 0.02); }
                else if (k < 3) JAGE_CHECK(seen.bar < 0.35 * light[k]);
            }
        }
    }
}

// Bug: a wall whose face lies inside a voxel left the bar's end no free one, and the traced reflection filled it with black.
JAGE_TEST(reflections, the_end_of_a_bar_in_the_walls_own_voxels_shows_the_wall) {
    for (const float wall : {0.7f, 0.03f}) {
        BarStage st(0.03f, wall, true, true, false, 0.0625f);
        if (!st.ok) return;
        for (const std::size_t k : {1u, 2u}) {
            const BarStage::Seen seen = st.measure(st.draw(kBarProjects[k]));
            std::printf("    %s, before a wall of %.2f: the bar's end %.4f (%zu pixels), its side %.4f, the wall %.4f\n", kBarNames[k], static_cast<double>(wall), seen.end, seen.ends, seen.bar, seen.wall);
            JAGE_CHECK(seen.ends > 50 && seen.pixels > 500);
            for (const double light : {seen.end, seen.bar}) JAGE_CHECK(light > 0.3 * seen.wall && light < 2 * seen.wall);
        }
    }
}

// Under an open sky without a probe or a trace the bar takes the light of a middle grey: neither black nor the sky it would mirror through the wall.
JAGE_TEST(reflections, a_polished_bar_before_a_wall_under_the_sky_is_neither_black_nor_the_sky) {
    BarStage beside(0.03f, 0.7f, false, false), away(1.0f, 0.7f, false, false);
    if (!beside.ok || !away.ok) return;
    const BarStage::Seen close = beside.measure(beside.draw("{}")), open = away.measure(away.draw("{}"));
    std::printf("    the bar 3 cm before the wall %.4f, its darkest tenth %.4f (%zu pixels in all), a metre before it %.4f\n", close.bar, close.least, close.pixels, open.bar);
    JAGE_CHECK(close.pixels > 500 && open.pixels > 500);
    JAGE_CHECK(close.least > 0.2 * open.bar && close.least < 0.6 * open.bar);
}

// The hall floor strips have roughness 0, 0.15, 0.3 and 0.5 from left to right.
JAGE_TEST(reflections, a_rough_floor_shares_a_ray_among_its_texels) {
    Stage st(rn::ReflectionSceneKind::Hall);
    if (!st.ok) return;
    st.look({0, 6, 0}, -90, 0);
    constexpr std::uint32_t kLeft[4] = {36, 104, 176, 248}, kShare[4] = {1, 1, 1, 4}, kWide = 40, kTop = 40, kHigh = 100, kTexels = kWide * kHigh;
    rn::RenderSettings rays = st.settings, light = st.settings, half = st.settings;
    rays.debug_view = rn::kReflectionSourceDebugView;
    light.debug_view = half.debug_view = rn::kReflectionLightDebugView;
    half.reflections = rn::ReflectionsTier::Half;
    (void)st.still(rays);
    std::array<std::uint32_t, 4> least, most{};
    least.fill(kTexels);
    std::array<std::vector<bool>, 4> served;
    for (auto& s : served) s.assign(kTexels, false);
    for (std::size_t frame = 0; frame < 4; ++frame) {
        const Picture px = st.frames(rays, 1);
        for (std::size_t strip = 0; strip < 4; ++strip) {
            std::uint32_t traced = 0;
            for (std::uint32_t i = 0; i < kTexels; ++i) {
                const std::size_t at = (static_cast<std::size_t>(kTop + i / kWide) * rays.width + kLeft[strip] + i % kWide) * 4;
                if (std::max({px[at], px[at + 1], px[at + 2]}) < 0.01f) continue;
                ++traced;
                served[strip][i] = true;
            }
            least[strip] = std::min(least[strip], traced); most[strip] = std::max(most[strip], traced);
        }
    }
    const Picture full = st.still(light), coarse = st.still(half);
    for (std::size_t strip = 0; strip < 4; ++strip) {
        const std::uint32_t x = kLeft[strip], want = kTexels / kShare[strip];
        const double a = luma(mean(full, light.width, x, kTop, x + kWide, kTop + kHigh)), b = luma(mean(coarse, light.width, x, kTop, x + kWide, kTop + kHigh));
        const auto turns = std::count(served[strip].begin(), served[strip].end(), true);
        std::printf("    strip %zu: %u to %u of %u texels trace in a frame, %td of them in a round; light %.4f, %.4f at half size\n", strip, least[strip], most[strip], kTexels, turns, a, b);
        JAGE_CHECK(least[strip] == want && most[strip] == want && turns == static_cast<std::ptrdiff_t>(kTexels));
        JAGE_CHECK(b > 0.01 && std::abs(a - b) < 0.05 * b);
    }
}

JAGE_TEST(reflections, a_frame_and_a_census_build_only_their_own_ray_programs) {
    namespace sh = jage::shaders;
    const jage::test::TempDir tmp("reflection-kernels");
    const std::string log = tmp.child("requests.txt");
    Gpu gpu;
    if (!jage::test::require_graphics_device(gpu.ok, "renderer reflections")) return;
    if (gpu.device->capabilities().binding == r::BindingModel::TextureSlots || sh::profile_rules(sh::default_profile()).low_variant) return;
    jage::ecs::World world;
    rn::ReflectionScene scene;
    std::string error;
    JAGE_CHECK(rn::build_reflection_scene(*gpu.renderer, world, rn::ReflectionSceneKind::Street, scene, error));
    rn::RenderSettings s = rn::reflection_scene_settings();
    s.width = 160; s.height = 90;
    const auto draw = [&] {
        Picture px;
        const jage::test::HangDeadline deadline(120.0);
        do {
            world.advance_tick();
            JAGE_CHECK(gpu.renderer->render_to_float(world, s, px, error));
        } while (gpu.renderer->stats().reflections.reason == "the pipelines build" && deadline.open());
        JAGE_CHECK(gpu.renderer->stats().reflections.tier == s.reflections);
    };
    using Tier = rn::ReflectionsTier;
    for (const auto tier : {Tier::Half, Tier::Full, Tier::Off}) {
        const bool half = tier == Tier::Half;
        s.reflections = tier;
        s.reflections_transparent = !half;
        for (const bool census : {false, true}) {
            if (!census && tier == Tier::Off) continue;
            std::set<std::uint64_t> pipelines;
            sh::set_request_log(log);
            if (census) {
                rn::ShaderCensus listed;
                listed.list_only = true;
                r::record_pipelines(true);
                const auto stages = gpu.renderer->census(s, listed);
                r::record_pipelines(false);
                JAGE_CHECK(stages > 0);
                for (const auto& p : r::describe_pipeline_list(r::recorded_pipelines()))
                    if (p.compute) pipelines.insert(p.first_key);
            } else draw();
            sh::set_request_log("");
            std::string text;
            JAGE_CHECK(jage::platform::read_text(log, text));
            std::set<std::string> expected{half ? "csTraceHalf" : "csTrace", half ? "csReuseHalf" : "csReuse", half ? "csHistoryHalf" : "csHistory"};
            if (census || s.reflections_transparent) expected.insert("csTraceGlass");
            std::set<std::uint64_t> programs;
            for (std::size_t at = 0; at < text.size();) {
                const std::size_t end = std::min(text.find('\n', at), text.size());
                const std::string_view line = std::string_view(text).substr(at, end - at);
                at = end + 1;
                if (line.find("/reflections") == line.npos || line.find(".slang\tcs") == line.npos) continue;
                sh::CompileRequest request;
                const auto ok = line.find("\tok\t");
                JAGE_CHECK(ok != line.npos && sh::parse_request_line(line.substr(ok + 4), request));
                std::uint64_t key = 0;
                sh::CompileResult result;
                JAGE_CHECK(std::from_chars(line.data(), line.data() + line.size(), key, 16).ec == std::errc{} && sh::read_entry(key, result));
                const std::uint32_t layers = result.threadgroup.size() == 3 ? result.threadgroup[2] : 0;
                std::printf("    %s %s: %s %u layers, key %016llx%s\n", rn::reflections_tier_name(tier).data(), census ? "census" : "frame", request.entry.c_str(), layers,
                            static_cast<unsigned long long>(key), census ? (pipelines.contains(key) ? " listed" : " packed only") : "");
                JAGE_CHECK(result.threadgroup == std::vector<std::uint32_t>({8, 8, !half && request.entry == "csTrace" ? 2u : 1u}));
                // The census batch and the pipeline build can log the same compiled program.
                if (!programs.insert(key).second) continue;
                JAGE_CHECK(expected.erase(request.entry) == 1);
                if (census) JAGE_CHECK(pipelines.contains(key) == (tier != Tier::Off && (request.entry != "csTraceGlass" || s.reflections_transparent)));
            }
            JAGE_CHECK(expected.empty());
        }
    }
    s.reflections = rn::ReflectionsTier::Half;
    sh::set_request_log(log);
    draw();
    sh::set_request_log("");
    std::string again;
    JAGE_CHECK(jage::platform::read_text(log, again) && again.find("/reflections") == again.npos);
}

JAGE_TEST(reflections, a_start_replays_only_the_selected_rays_from_both_lists) {
    r::DeviceDesc dd;
    dd.backend = r::Backend::Null;
    dd.prefer_native = false;
    auto device = r::create_device(dd);
    JAGE_CHECK(device != nullptr);
    if (!device) return;
    const auto recorded = [&](std::uint64_t key, std::initializer_list<std::string_view> entries, std::string_view binding) {
        r::record_pipelines(true);
        const std::uint8_t code[] = {1, 2, 3, 4};
        const r::ShaderBinding bindings[] = {{"gScreen", r::BindingKind::ConstantBuffer}, {binding, r::BindingKind::ConstantBuffer, 0, 1}};
        for (const auto entry : entries) {
            r::ShaderDesc desc;
            desc.stage = r::ShaderStage::Compute;
            desc.code = code;
            desc.code_hash = key++;
            desc.entry = entry;
            desc.bindings = bindings;
            const auto shader = device->create_shader(desc);
            JAGE_CHECK(shader != nullptr);
            if (!shader) continue;
            r::ComputePipelineDesc cd;
            cd.compute = shader.get();
            const auto handle = device->create_compute_pipeline(cd);
            JAGE_CHECK(handle.valid());
            if (handle.valid()) device->destroy(handle);
        }
        r::record_pipelines(false);
        return r::recorded_pipelines();
    };
    const auto half = recorded(10, {"csTraceHalf", "csReuseHalf", "csHistoryHalf"}, "gReflect");
    const auto full = recorded(20, {"csTrace", "csReuse", "csHistory"}, "gReflect");
    const auto glass = recorded(30, {"csTraceGlass"}, "gReflect");
    const auto clipmap = recorded(40, {"csTrace"}, "gFrame");
    const auto built = r::merge_pipeline_lists(r::merge_pipeline_lists(half, full), clipmap);
    const auto last = r::merge_pipeline_lists(glass, full);
    using Tier = rn::ReflectionsTier;
    for (const auto tier : {Tier::Half, Tier::Full, Tier::Off}) {
        const rn::ReplaySettings replay{tier, tier != Tier::Half};
        const auto actual = replay.pipelines(built, last);
        auto expected = clipmap;
        if (tier == Tier::Half) expected = r::merge_pipeline_lists(expected, half);
        if (tier == Tier::Full) expected = r::merge_pipeline_lists(expected, last);
        std::printf("    %s replay: %zu pipelines, expected %zu including the clipmap\n", rn::reflections_tier_name(tier).data(), r::pipeline_list_size(actual), r::pipeline_list_size(expected));
        JAGE_CHECK(actual == expected);
    }
}

// Multisampled frames and half resolution trace too, the low forms do not.
JAGE_TEST(reflections, tiers_and_samples) {
    Stage st(rn::ReflectionSceneKind::Hall);
    if (!st.ok) return;
    rn::RenderSettings s = st.settings;
    s.reflections = rn::ReflectionsTier::Half;
    (void)st.frames(s, 2);
    const rn::ReflectionStats half = st.gpu.renderer->stats().reflections;
    JAGE_CHECK(half.tier == rn::ReflectionsTier::Half && half.width == (s.width + 1) / 2 && half.history);
    const Colour one = mean(st.still(st.settings), s.width, 20, 100, 300, 176);
    s = st.settings;
    s.msaa = 4;
    const Colour four = mean(st.still(s), s.width, 20, 100, 300, 176);
    std::printf("    the floor's mean light: %.4f at one sample, %.4f at four\n", luma(one), luma(four));
    JAGE_CHECK(std::abs(luma(one) - luma(four)) < 0.05 * luma(one));
    s = st.settings;
    s.reflections = rn::ReflectionsTier::Full; s.low_forms = true;
    (void)st.frames(s, 1);
    JAGE_CHECK(st.gpu.renderer->stats().reflections.tier == rn::ReflectionsTier::Off && !st.gpu.renderer->stats().reflections.reason.empty());
}

// A project file without a tier draws the picture it drew before the tiers carried reflections, to the byte and without a texture of theirs.
JAGE_TEST(reflections, a_project_without_a_tier_keeps_its_picture) {
    Stage st(rn::ReflectionSceneKind::Room);
    if (!st.ok) return;
    const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::ReflectionProbe>()};
    for (const float x : {-1.5f, 1.5f}) {
        const jage::ecs::Entity e = st.world.create(types);
        st.world.get<jage::scene::Transform>(e)->position = {x, 1.5f, 0};
        rn::ReflectionProbe* p = st.world.get<rn::ReflectionProbe>(e);
        p->type = rn::ReflectionProbeType::Realtime;
        p->refresh_mode = rn::ReflectionProbeRefreshMode::OnAwake;
        p->time_slicing = rn::ReflectionProbeTimeSlicing::NoTimeSlicing;
        p->box_size = {4, 3.4f, 5.6f};
        p->box_projection = true;
        p->resolution = 64;
    }
    const auto drawn = [&](const char* project) {
        jage::core::json::Value settings;
        jage::core::json::ParseError parse_error;
        JAGE_CHECK(jage::core::json::parse(project, settings, parse_error));
        rn::RenderSettings s = st.settings;
        s.reflections = rn::RenderSettings{}.reflections;
        std::vector<std::string> issues;
        rn::render_settings_from_json(rn::project_renderer_json(settings, nullptr, "desktop"), s, issues);
        JAGE_CHECK(issues.empty());
        return st.still(s);
    };
    const Picture bare = drawn("{}");
    JAGE_CHECK(st.gpu.renderer->stats().reflections.gpu_bytes == 0);
    const Picture before = drawn(R"({ "renderer": { "reflections": "off", "reflection_probe_blending": false, "reflection_probe_box_projection": false } })");
    JAGE_CHECK(bare == before);
    JAGE_CHECK(drawn(R"({ "quality": { "default": "high" } })") != before && st.gpu.renderer->stats().reflections.gpu_bytes != 0);
    JAGE_CHECK(drawn("{}") == before);
}

JAGE_TEST(reflections, presets_and_keys) {
    const auto of = [](std::string_view tier) { rn::RenderSettings s; std::vector<std::string> issues; rn::render_settings_from_json(rn::quality_preset(tier), s, issues); JAGE_CHECK(issues.empty()); return s; };
    JAGE_CHECK(rn::RenderSettings{}.reflections == rn::ReflectionsTier::Off);
    JAGE_CHECK(of("high").reflections == rn::ReflectionsTier::Full && of("medium").reflections == rn::ReflectionsTier::Half && of("medium").reflections_roughness == 0.4f && !of("medium").reflections_transparent && of("high").reflections_transparent);
    JAGE_CHECK(of("low").reflections == rn::ReflectionsTier::Off && of("deck").reflections == rn::ReflectionsTier::Off);
    rn::RenderSettings s = of("high"), back;
    s.reflections_distance = 42; s.reflections_world = false;
    std::vector<std::string> issues;
    rn::render_settings_from_json(rn::render_settings_to_json(s), back, issues);
    JAGE_CHECK(back.reflections == s.reflections && back.reflections_distance == 42 && !back.reflections_world);
}
