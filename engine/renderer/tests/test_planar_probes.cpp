#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "jage/jobs/jobs.hpp"
#include "jage/renderer/camera.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/planar_reflections.hpp"
#include "jage/renderer/reflections_scene.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/scene_clipmap.hpp"
#include "jage/scene/components.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

namespace rn = jage::renderer;
namespace r = jage::rhi;
namespace sc = jage::schema;

namespace {
float dot(const sc::Vec3& a, const sc::Vec3& b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
struct Gpu {
    std::unique_ptr<r::Device> device;
    std::unique_ptr<rn::Renderer> renderer;
    jage::ecs::World world;
    rn::ReflectionScene scene;
    rn::RenderSettings settings = rn::reflection_scene_settings();
    std::string error;
    bool jobs_here = false, ok = false;
    Gpu() {
        device = r::create_device({});
        if (device && device->capabilities().backend != r::Backend::Null) {
            if (!jage::jobs::started()) { jage::jobs::start(); jobs_here = true; }
            renderer = std::make_unique<rn::Renderer>(*device);
            ok = renderer->init(error) && rn::build_reflection_scene(*renderer, world, rn::ReflectionSceneKind::Hall, scene, error);
        }
        settings.width = 320; settings.height = 180;
        settings.reflections = rn::ReflectionsTier::Off;
        settings.scene_clipmap = rn::SceneClipmapTier::Off;
    }
    ~Gpu() {
        renderer.reset();
        device.reset();
        if (jobs_here && jage::jobs::started()) jage::jobs::stop();
    }
    [[nodiscard]] std::vector<float> frames(const rn::RenderSettings& s, int n) {
        std::vector<float> px;
        for (int i = 0; i < n; ++i) { world.advance_tick(); JAGE_CHECK(renderer->render_to_float(world, s, px, error)); }
        return px;
    }
};
// the floor's point where the camera sees `at` mirrored, in pixels
std::array<std::uint32_t, 2> mirrored_pixel(Gpu& g, const sc::Vec3& eye, const sc::Vec3& at) {
    const float t = eye.y / (eye.y + at.y);
    const sc::Vec3 p{eye.x + (at.x - eye.x) * t, 0, eye.z + (at.z - eye.z) * t};
    const auto* tr = g.world.get<jage::scene::Transform>(g.scene.camera);
    rn::Mat4 w = rn::Mat4::trs(tr->position, tr->rotation, {1, 1, 1});
    const sc::Vec3 v = rn::world_to_viewport_point(*g.world.get<rn::Camera>(g.scene.camera), w, 320.0f / 180.0f, p);
    return {static_cast<std::uint32_t>(std::clamp(v.x * 320.0f, 2.0f, 317.0f)), static_cast<std::uint32_t>(std::clamp(v.y * 180.0f, 2.0f, 177.0f))};
}
}  // namespace

// A direction leaving the mirror finds the texel in which the mirrored camera drew what stands along it; what lies behind the plane is clipped.
JAGE_TEST(planar, the_lookup_and_the_clip_plane_follow_the_mirror) {
    rn::ExtractedCamera cam;
    cam.camera.fov = 55; cam.camera.near_plane = 0.1f; cam.camera.far_plane = 200; cam.camera.lens_offset = {0.1f, -0.05f};
    cam.world = rn::Mat4::trs({2, 3, 5}, rn::quat_from_euler_degrees(-25, 20, 4), {1, 1, 1});
    rn::ExtractedPlanarProbe probe;
    probe.position = {0.5f, 0.2f, -0.3f};
    probe.rotation = rn::quat_from_euler_degrees(6, 0, -9);
    const auto plane = rn::mirror_plane(probe);
    JAGE_CHECK(plane.has_value());
    if (!plane) return;
    const rn::ExtractedCamera m = rn::mirrored_camera(cam, *plane);
    const rn::Mat4 view = m.world.inverse_rigid(), projection = rn::camera_projection(m.camera, 1.6f);
    const auto rows = rn::mirror_lookup(view, projection);
    auto height = [&](const sc::Vec3& p) { return dot({p.x - plane->point.x, p.y - plane->point.y, p.z - plane->point.z}, plane->normal); };
    const sc::Vec3 at = view.transform_point(plane->point);
    const sc::Vec3 tip = view.transform_point({plane->point.x + plane->normal.x, plane->point.y + plane->normal.y, plane->point.z + plane->normal.z});
    const sc::Vec3 n{tip.x - at.x, tip.y - at.y, tip.z - at.z};
    const rn::Mat4 cut = rn::oblique_projection(projection, {n.x, n.y, n.z, -dot(n, at)}) * view;
    const sc::Vec3 eye = m.world.transform_point({0, 0, 0});
    const sc::Vec3 real = cam.world.transform_point({0, 0, 0});
    JAGE_CHECK(std::fabs(height(eye) + height(real)) < 1e-4f && height(real) > 0);
    int seen = 0;
    for (int i = 0; i < 200; ++i) {
        const sc::Vec3 x{-6.0f + 0.06f * static_cast<float>(i), 0.1f * static_cast<float>(i % 17), -8.0f + 0.5f * static_cast<float>(i % 23)};
        const sc::Vec4 clip = (projection * view).transform({x.x, x.y, x.z, 1});
        if (clip.w < 0.1f || std::fabs(clip.x) > clip.w || std::fabs(clip.y) > clip.w) continue;
        ++seen;
        const float h = height(x);
        const sc::Vec4 oblique = cut.transform({x.x, x.y, x.z, 1});
        if (h > 0.01f) JAGE_CHECK(oblique.z >= 0 && oblique.z <= oblique.w * 1.0001f);
        if (h < -0.01f) JAGE_CHECK(oblique.z < 0);
        const sc::Vec3 d{x.x - eye.x, x.y - eye.y, x.z - eye.z};
        const float w = rows[2][0] * d.x + rows[2][1] * d.y + rows[2][2] * d.z;
        const float u = (rows[0][0] * d.x + rows[0][1] * d.y + rows[0][2] * d.z) / w, v = (rows[1][0] * d.x + rows[1][1] * d.y + rows[1][2] * d.z) / w;
        JAGE_CHECK(std::fabs(u - (0.5f + 0.5f * clip.x / clip.w)) < 1e-3f && std::fabs(v - (0.5f - 0.5f * clip.y / clip.w)) < 1e-3f);
    }
    JAGE_CHECK(seen > 40);
}

// Without any ray, the floor under a planar probe shows a glowing block where a mirror shows it; without the probe, and with none allowed, it does not.
JAGE_TEST(planar, a_floor_mirrors_the_scene) {
    Gpu g;
    if (!jage::test::require_graphics_device(g.ok, "planar probes")) return;
    const sc::Vec3 eye{-4.5f, 1.6f, 1}, block{-4.5f, 1.5f, 9};
    g.world.get<jage::scene::Transform>(g.scene.glow)->position = block;
    auto* t = g.world.get<jage::scene::Transform>(g.scene.camera);
    t->position = eye; t->rotation = rn::quat_from_euler_degrees(-15, 180, 0);
    g.world.advance_tick();
    rn::RenderSettings on = g.settings;
    const auto [x, y] = mirrored_pixel(g, eye, {block.x, block.y, block.z - 0.3f});
    auto red = [&](const std::vector<float>& px) { const std::size_t i = (static_cast<std::size_t>(y) * 320 + x) * 4; return px[i] - px[i + 1]; };
    const std::vector<float> without = g.frames(g.settings, 12);
    rn::place_floor_mirror(g.world, g.scene, on);
    const std::vector<float> with = g.frames(on, 24);
    JAGE_CHECK(g.renderer->stats().planar_probes == 1);
    std::printf("    red over green at %u %u: %.4f with the mirror, %.4f without\n", x, y, static_cast<double>(red(with)), static_cast<double>(red(without)));
    JAGE_CHECK(red(with) > 0.02f && red(with) > 4 * std::max(red(without), 0.001f));
    rn::RenderSettings none = on;
    none.planar_probes = 0;
    const std::vector<float> off = g.frames(none, 4);
    JAGE_CHECK(g.renderer->stats().planar_probes == 0 && std::fabs(red(off) - red(without)) < 0.01f);
    // the camera under the mirror's plane reads nothing of it
    t = g.world.get<jage::scene::Transform>(g.scene.camera);
    t->position = {-4.5f, -0.5f, 1};
    (void)g.frames(on, 2);
    JAGE_CHECK(g.renderer->stats().planar_probes == 0);
}

// Black fog over the scene dims the mirrored block by the whole way of the light, eye to floor to block, and counts no part of it twice.
JAGE_TEST(planar, the_fog_counts_the_way_to_the_mirror_once) {
    Gpu g;
    if (!jage::test::require_graphics_device(g.ok, "planar probes")) return;
    const sc::Vec3 eye{-4.5f, 1.6f, 1}, block{-4.5f, 1.5f, 9};
    g.world.get<jage::scene::Transform>(g.scene.glow)->position = block;
    auto* t = g.world.get<jage::scene::Transform>(g.scene.camera);
    t->position = eye; t->rotation = rn::quat_from_euler_degrees(-15, 180, 0);
    // linear light: no tone curve, and one stop darker so that nothing clips
    g.settings.display_transform = rn::TonemappingMode::None;
    g.world.get<rn::Camera>(g.scene.camera)->ev100 += 1;
    rn::RenderSettings on = g.settings;
    const auto [x, y] = mirrored_pixel(g, eye, {block.x, block.y, block.z - 0.3f});
    rn::place_floor_mirror(g.world, g.scene, on);
    // what the mirror adds to the floor's own light
    auto mirrored = [&] {
        const std::size_t i = (static_cast<std::size_t>(y) * 320 + x) * 4;
        const double with = static_cast<double>(g.frames(on, 8)[i]);
        JAGE_CHECK(with < 0.98);
        return with - static_cast<double>(g.frames(g.settings, 8)[i]);
    };
    const double clear = mirrored();
    auto* env = g.world.get<rn::Environment>(g.scene.environment);
    env->fog = true; env->fog_mode = rn::FogMode::Exponential; env->fog_color = {0, 0, 0, 1};
    // the way along the view axis: 7.7 m to the block, mirrored 3.1 m lower, seen 15 degrees down
    const double way = 7.7 * std::cos(15 * 3.14159265 / 180) + 3.1 * std::sin(15 * 3.14159265 / 180);
    for (const float density : {0.05f, 0.1f}) {
        env->fog_density = density;
        const double kept = mirrored() / clear, expected = std::exp(-static_cast<double>(density) * way);  // the mode's law (manual 15)
        std::printf("    the block keeps %.3f of its light at density %.2f, %.3f expected\n", kept, static_cast<double>(density), expected);
        JAGE_CHECK(std::abs(kept - expected) < 0.03);
    }
}

// A mirror in the dark keeps its light in the atlas: fourteen stops down, block and camera alike, the picture is the bright one's.
JAGE_TEST(planar, a_moonlit_block_is_mirrored_as_a_sunlit_one) {
    Gpu g;
    if (!jage::test::require_graphics_device(g.ok, "planar probes")) return;
    const sc::Vec3 eye{-4.5f, 1.6f, 1}, block{-4.5f, 1.5f, 9};
    g.world.get<jage::scene::Transform>(g.scene.glow)->position = block;
    auto* t = g.world.get<jage::scene::Transform>(g.scene.camera);
    t->position = eye; t->rotation = rn::quat_from_euler_degrees(-15, 180, 0);
    g.settings.display_transform = rn::TonemappingMode::None;
    g.world.get<rn::Light>(g.scene.sun)->intensity = 0;
    auto* env = g.world.get<rn::Environment>(g.scene.environment);
    env->ambient_intensity = env->reflection_intensity = 0;
    const float day = g.world.get<rn::Camera>(g.scene.camera)->ev100;
    rn::RenderSettings on = g.settings;
    const auto [x, y] = mirrored_pixel(g, eye, {block.x, block.y, block.z - 0.3f});
    rn::place_floor_mirror(g.world, g.scene, on);
    std::array<float, 3> seen[2];
    for (const int stops : {0, 14}) {
        rn::GpuMaterial m;
        m.flags = rn::kUnlit;
        const float light = std::ldexp(static_cast<float>(0.5 / rn::pre_exposure(static_cast<double>(day))), -stops);
        m.base_color[0] = light; m.base_color[1] = 0.7f * light; m.base_color[2] = 0.4f * light;
        const std::uint64_t id = 7700 + static_cast<std::uint64_t>(stops);
        g.renderer->bind_material(id, g.renderer->materials().add("planar-test/panel" + std::to_string(id), m, "Unlit", false, true));
        g.world.get<rn::MeshRenderer>(g.scene.glow)->material.id = id;
        g.world.get<rn::Camera>(g.scene.camera)->ev100 = day - static_cast<float>(stops);
        const std::vector<float> px = g.frames(on, 24);
        const std::size_t i = (static_cast<std::size_t>(y) * 320 + x) * 4;
        seen[stops != 0 ? 1 : 0] = {px[i], px[i + 1], px[i + 2]};
    }
    std::printf("    mirrored in the light %.4f %.4f %.4f, in the dark %.4f %.4f %.4f\n", static_cast<double>(seen[0][0]), static_cast<double>(seen[0][1]), static_cast<double>(seen[0][2]),
                static_cast<double>(seen[1][0]), static_cast<double>(seen[1][1]), static_cast<double>(seen[1][2]));
    // the glossy floor returns Schlick's share of a dielectric at the view's angle: the mirrored block is 3.1 m lower and 7.7 m off
    const double facing = 3.1 / std::sqrt(3.1 * 3.1 + 7.7 * 7.7), share = 0.04 + 0.96 * std::pow(1 - facing, 5);
    const double panel[3] = {0.5, 0.35, 0.2};
    for (std::size_t c = 0; c < 3; ++c) {
        JAGE_CHECK(std::fabs(static_cast<double>(seen[0][c]) - panel[c] * share) < 0.1 * panel[c] * share);
        JAGE_CHECK(std::fabs(seen[1][c] - seen[0][c]) < 0.05f * seen[0][c]);
    }
}

// Bug: while the programs that write a mirror's picture were made, the floor showed the atlas squares nobody had written.
JAGE_TEST(planar, a_mirror_shows_nothing_until_its_picture_is_written) {
    Gpu g;
    if (!jage::test::require_graphics_device(g.ok, "planar probes")) return;
    rn::RenderSettings on = g.settings;
    rn::place_floor_mirror(g.world, g.scene, on);
    rn::RenderSettings none = on;
    none.planar_probes = 0;
    const std::vector<float> without = g.frames(none, 12);
    const auto most = [&](const std::vector<float>& px) {
        float m = 0;
        for (std::size_t i = 0; i < px.size() && i < without.size(); ++i) m = std::max(m, std::fabs(px[i] - without[i]));
        return static_cast<double>(m);
    };
    g.renderer->set_threaded_pipelines(true, 0, 100'000'000);  // a slow driver
    const jage::test::HangDeadline deadline(120.0);
    int waited = 0;
    double early = 0;
    while (g.renderer->planar_pictures() == 0 && deadline.open()) {
        const std::vector<float> px = g.frames(on, 1);
        if (g.renderer->planar_pictures() != 0) break;
        ++waited;
        early = std::max(early, most(px));
    }
    g.renderer->set_threaded_pipelines(false);
    const double shown = most(g.frames(on, 12));
    std::printf("    %d frames without a picture, the largest difference %.4f; %.4f with it\n", waited, early, shown);
    JAGE_CHECK(waited > 0 && early < 0.002 && shown > 0.02);
}

// Bug: the mirror's camera overwrote the frame camera's fitted shadow distance, so the sun's splits moved while a mirror was in view.
JAGE_TEST(planar, a_mirror_leaves_the_suns_shadow_splits_alone) {
    Gpu plain, mirrored;
    if (!jage::test::require_graphics_device(plain.ok && mirrored.ok, "planar probes")) return;
    rn::RenderSettings on = mirrored.settings, none = on;
    rn::place_floor_mirror(mirrored.world, mirrored.scene, on);
    int moved = 0, frames = 0;
    for (int k = 0; k < 24; ++k) {
        for (Gpu* g : {&plain, &mirrored}) g->world.get<jage::scene::Transform>(g->scene.camera)->position.y = 0.6f + 0.25f * static_cast<float>(k);
        for (int f = 0; f < 2; ++f, ++frames) {
            (void)plain.frames(none, 1);
            (void)mirrored.frames(on, 1);
            const float* a = plain.renderer->shadow_level_ends();
            moved += std::equal(a, a + 4, mirrored.renderer->shadow_level_ends()) ? 0 : 1;
        }
    }
    std::printf("    the splits differ in %d of %d frames, %u pictures\n", moved, frames, mirrored.renderer->planar_pictures());
    JAGE_CHECK(moved == 0 && mirrored.renderer->planar_pictures() > 0);
}

// A mirror of a longer interval keeps its picture between its frames; one per frame is the cap at one.
JAGE_TEST(planar, the_interval_and_the_cap_hold) {
    Gpu g;
    if (!jage::test::require_graphics_device(g.ok, "planar probes")) return;
    rn::RenderSettings on = g.settings;
    rn::place_floor_mirror(g.world, g.scene, on);
    g.world.get<rn::PlanarReflectionProbe>(g.scene.mirror)->update_interval = 4;
    (void)g.frames(on, 12);
    int drawn = 0;
    for (int i = 0; i < 8; ++i) {
        const std::uint32_t before = g.renderer->planar_pictures();
        (void)g.frames(on, 1);
        JAGE_CHECK(g.renderer->stats().planar_probes == 1);
        drawn += static_cast<int>(g.renderer->planar_pictures() - before);
    }
    std::printf("    %d pictures in 8 frames at an interval of 4\n", drawn);
    JAGE_CHECK(drawn == 2);
    const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::PlanarReflectionProbe>()};
    const jage::ecs::Entity second = g.world.create(types);
    g.world.get<jage::scene::Transform>(second)->position = {0, 0.5f, -3};
    (void)g.frames(on, 2);
    JAGE_CHECK(g.renderer->stats().planar_probes == 2);
    on.planar_probes = 1;
    (void)g.frames(on, 2);
    JAGE_CHECK(g.renderer->stats().planar_probes == 1);
}
