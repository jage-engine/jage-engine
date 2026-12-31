// source: scratchapixel-moller, own, manual 15 "Cells and portals"

// The cells-and-portals scene: its builder, the probe renderer/portals and the bench scene renderer/portals (manual 15, "Cells and portals").
#include <algorithm>
#include <array>
#include <cstdlib>
#include <cmath>
#include <cstring>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "jage/core/bench.hpp"
#include "jage/core/saturate.hpp"
#include "jage/core/probes.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/renderer/bench.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/camera.hpp"
#include "jage/renderer/gpu.hpp"
#include "jage/renderer/math.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/renderer/portal_scene.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/transform.hpp"
#include "probe_failure.hpp"

namespace jage::renderer {

namespace {
constexpr float kRoom = 12.0f, kHeight = 4.0f, kWall = 0.4f, kDoorWidth = 2.0f, kDoorHeight = 2.5f;
constexpr std::uint64_t kCube = 0x9047A1u, kFloor = 0x9047A2u, kWallMaterial = 0x9047B1u, kPropMaterial = 0x9047B2u, kDoorMaterial = 0x9047B3u, kFloorMaterial = 0x9047B4u;

float room_z(std::uint32_t k) { return -kRoom * static_cast<float>(k); }

ecs::Entity add_box(ecs::World& world, std::uint64_t mesh, std::uint64_t material, schema::Vec3 at, schema::Vec3 scale) {
    const ecs::TypeId types[] = {ecs::type_id<scene::Transform>(), ecs::type_id<MeshRenderer>()};
    const ecs::Entity e = world.create(types);
    scene::Transform* tr = world.get<scene::Transform>(e);
    tr->position = at;
    tr->scale = scale;
    MeshRenderer* mr = world.get<MeshRenderer>(e);
    mr->mesh.id = mesh;
    mr->material.id = material;
    return e;
}
}  // namespace

bool build_portal_scene(Renderer& renderer, ecs::World& world, const PortalSceneOptions& options, PortalScene& scene, std::string& error) {
    if (options.rooms == 0 || options.rooms > 64) { error = "portal scene: 1 to 64 rooms"; return false; }
    link_renderer_components();
    scene::link_builtin_components();
    renderer.bind_mesh(kCube, renderer.meshes().add_primitive("portals/cube", make_cube(1)));
    renderer.bind_mesh(kFloor, renderer.meshes().add_primitive("portals/floor", make_plane(kRoom - kWall, 2)));
    GpuMaterial wall, prop, door, floor;
    wall.base_color[0] = 0.7f; wall.base_color[1] = 0.68f; wall.base_color[2] = 0.62f;
    prop.base_color[0] = 0.75f; prop.base_color[1] = 0.25f; prop.base_color[2] = 0.15f;
    door.base_color[0] = 0.35f; door.base_color[1] = 0.22f; door.base_color[2] = 0.12f;
    floor.base_color[0] = 0.4f; floor.base_color[1] = 0.42f; floor.base_color[2] = 0.45f;
    renderer.bind_material(kWallMaterial, renderer.materials().add("portals/wall", wall, "Lit", false, false));
    renderer.bind_material(kPropMaterial, renderer.materials().add("portals/prop", prop, "Lit", false, false));
    renderer.bind_material(kDoorMaterial, renderer.materials().add("portals/door", door, "Lit", false, false));
    renderer.bind_material(kFloorMaterial, renderer.materials().add("portals/floor", floor, "Lit", false, false));
    scene = PortalScene{};
    scene.rooms = options.rooms;
    const std::uint32_t side = std::max(options.props_per_side, 1u);
    scene.props_per_room = side * side;
    const float half = kRoom * 0.5f, h = kHeight * 0.5f;
    for (std::uint32_t k = 0; k < options.rooms; ++k) {
        const float z = room_z(k);
        (void)add_box(world, kFloor, kFloorMaterial, {0, 0, z}, {1, 1, 1});
        (void)add_box(world, kCube, kWallMaterial, {0, kHeight, z}, {kRoom + kWall, kWall, kRoom + kWall});
        (void)add_box(world, kCube, kWallMaterial, {-half, h, z}, {kWall, kHeight, kRoom + kWall});
        (void)add_box(world, kCube, kWallMaterial, {half, h, z}, {kWall, kHeight, kRoom + kWall});
        if (k == 0) (void)add_box(world, kCube, kWallMaterial, {0, h, z + half}, {kRoom + kWall, kHeight, kWall});
        const float front = z - half;
        if (k + 1 == options.rooms) {
            (void)add_box(world, kCube, kWallMaterial, {0, h, front}, {kRoom + kWall, kHeight, kWall});
        } else {
            const float jamb = (kRoom - kDoorWidth) * 0.5f;
            (void)add_box(world, kCube, kWallMaterial, {-(kDoorWidth * 0.5f + jamb * 0.5f), h, front}, {jamb, kHeight, kWall});
            (void)add_box(world, kCube, kWallMaterial, {kDoorWidth * 0.5f + jamb * 0.5f, h, front}, {jamb, kHeight, kWall});
            (void)add_box(world, kCube, kWallMaterial, {0, (kDoorHeight + kHeight) * 0.5f, front}, {kDoorWidth, kHeight - kDoorHeight, kWall});
        }
        const float spread = kRoom - 3.0f;
        for (std::uint32_t i = 0; i < side * side; ++i) {
            const float fx = side == 1 ? 0.5f : static_cast<float>(i % side) / static_cast<float>(side - 1);
            const float fz = side == 1 ? 0.5f : static_cast<float>(i / side) / static_cast<float>(side - 1);
            const float size = 0.5f + 0.1f * static_cast<float>((i + k) % 3);
            scene.props.push_back(add_box(world, kCube, kPropMaterial, {(fx - 0.5f) * spread, size * 0.5f, z + (fz - 0.5f) * spread}, {size, size, size}));
        }
        if (!options.cells) continue;
        const ecs::TypeId cell_types[] = {ecs::type_id<scene::Transform>(), ecs::type_id<OcclusionCell>()};
        const ecs::Entity cell = world.create(cell_types);
        world.get<scene::Transform>(cell)->position = {0, h, z};
        world.get<OcclusionCell>(cell)->half_extents = {half + kWall, h + kWall, half};
        scene.cells.push_back(cell);
        if (k + 1 == options.rooms) continue;
        const ecs::TypeId portal_types[] = {ecs::type_id<scene::Transform>(), ecs::type_id<OcclusionPortal>()};
        const ecs::Entity portal = world.create(portal_types);
        world.get<scene::Transform>(portal)->position = {0, kDoorHeight * 0.5f, front};
        OcclusionPortal* p = world.get<OcclusionPortal>(portal);
        p->points.push_back({-kDoorWidth * 0.5f, -kDoorHeight * 0.5f});
        p->points.push_back({kDoorWidth * 0.5f, kDoorHeight * 0.5f});
        p->open = true;
        scene.portals.push_back(portal);
    }
    scene.panels.assign(options.rooms > 0 ? options.rooms - 1 : 0, ecs::Entity{});
    const ecs::TypeId light_types[] = {ecs::type_id<scene::Transform>(), ecs::type_id<Light>()};
    scene.sun = world.create(light_types);
    world.get<scene::Transform>(scene.sun)->rotation = quat_from_euler_degrees(-50, 30, 0);
    Light* l = world.get<Light>(scene.sun);
    l->kind = LightKind::Directional;
    set_reference_intensity(*l, 2.0f);
    l->shadows = false;
    const ecs::TypeId camera_types[] = {ecs::type_id<scene::Transform>(), ecs::type_id<Camera>()};
    scene.camera = world.create(camera_types);
    Camera* c = world.get<Camera>(scene.camera);
    c->fov = 60; c->msaa = 1; c->near_plane = 0.1f; c->far_plane = 400; c->clear_flags = CameraClearFlags::SolidColor;
    place_portal_scene_camera(world, scene, 0, 4.0f, 0);
    return true;
}

void build_sun_hall(Renderer& renderer, ecs::World& world, PortalScene& scene) {
    link_renderer_components();
    scene::link_builtin_components();
    renderer.bind_mesh(kCube, renderer.meshes().add_primitive("hall/cube", make_cube(1)));
    GpuMaterial wall;
    wall.base_color[0] = 0.6f; wall.base_color[1] = 0.45f; wall.base_color[2] = 0.32f;
    renderer.bind_material(kWallMaterial, renderer.materials().add("hall/wall", wall, "Lit", false, false));
    const auto box = [&](schema::Vec3 p, schema::Vec3 size) { return add_box(world, kCube, kWallMaterial, p, size); };
    const auto room = [&](schema::Vec3 p, schema::Vec3 half) {
        const auto e = world.create<scene::Transform, OcclusionCell>();
        world.get<scene::Transform>(e)->position = p;
        world.get<OcclusionCell>(e)->half_extents = half;
        scene.cells.push_back(e);
    };
    const auto portal = [&](schema::Vec3 p, float yaw) {
        const auto e = world.create<scene::Transform, OcclusionPortal>();
        world.get<scene::Transform>(e)->position = p;
        world.get<scene::Transform>(e)->rotation = quat_from_euler_degrees(0, yaw, 0);
        auto* door = world.get<OcclusionPortal>(e);
        door->points.push_back({-1, -1.25f});
        door->points.push_back({1, 1.25f});
        scene.portals.push_back(e);
    };
    scene = PortalScene{};
    room({0, 2, 0}, {4, 2, 4});
    room({0, 2, 6}, {5, 3, 2});
    portal({0, 1.5f, 4}, 0);
    portal({5, 1.5f, 5.5f}, 90);
    world.get<OcclusionPortal>(scene.portals.front())->sunlight_passes = false;
    for (const float side : {-1.0f, 1.0f}) {
        box({3.7f * side, 2, 0}, {0.4f, 3.9f, 7.9f});
        box({0, 2 + side * 1.75f, 0}, {7.9f, 0.4f, 7.9f});
        box({2.45f * side, 2, 3.7f}, {2.9f, 3.9f, 0.4f});
    }
    box({0, 2, -3.7f}, {7.9f, 3.9f, 0.4f});
    box({0, 3.35f, 3.7f}, {2.1f, 1.2f, 0.4f});
    scene.props.push_back(box({0.3f, 1, -1}, {0.6f, 1.2f, 0.6f}));
    scene.props.push_back(box({3, 1.5f, 5.5f}, {0.5f, 1.0f, 0.5f}));
    scene.panels.push_back(box({3, 1.5f, 7}, {2.2f, 2.6f, 0.25f}));
    scene.panels.push_back(box({0, 2, 7.6f}, {9.9f, 5.9f, 0.6f}));
    scene.sun = world.create<scene::Transform, Light>();
    auto* sun = world.get<Light>(scene.sun);
    sun->kind = LightKind::Directional;
    sun->shadows = true;
    set_reference_intensity(*sun, 2);
    scene.camera = world.create<scene::Transform, Camera>();
    auto* camera = world.get<Camera>(scene.camera);
    camera->clear_flags = CameraClearFlags::SolidColor;
    camera->near_plane = 0.05f;
    camera->far_plane = 40;
    camera->msaa = 1;
    place_portal_scene_camera(world, scene, 0, 2, 0);
}

void sun_hall_settings(RenderSettings& settings, std::string_view tier) {
    std::vector<std::string> issues;
    render_settings_from_json(quality_preset(tier), settings, issues);
    settings.shadows = true;
    settings.sun_shadow_cache = true;
    settings.depth_normals_prepass = settings.sun_visibility = tier != "low";
    settings.contact_shadows = tier == "low" ? ContactShadowsTier::Off : tier == "medium" ? ContactShadowsTier::Medium : ContactShadowsTier::High;
    settings.scene_clipmap = SceneClipmapTier::Off;
    settings.ambient_occlusion = AmbientOcclusionForm::Off;
    settings.post = false;
    settings.msaa = 1;
    settings.reflections = ReflectionsTier::Off;
    settings.sh_evaluation = ShEvaluation::PerPixel;
}

void set_portal_scene_door(ecs::World& world, PortalScene& scene, std::uint32_t door, bool open) {
    if (door >= scene.panels.size()) return;
    if (door < scene.portals.size()) world.get<OcclusionPortal>(scene.portals[door])->open = open;
    if (open && scene.panels[door].valid()) { world.destroy(scene.panels[door]); scene.panels[door] = ecs::Entity{}; }
    if (!open && !scene.panels[door].valid())
        scene.panels[door] = add_box(world, kCube, kDoorMaterial, {0, kDoorHeight * 0.5f, room_z(door) - kRoom * 0.5f}, {kDoorWidth + 0.1f, kDoorHeight + 0.05f, kWall * 0.5f});
    world.advance_tick();
}

void place_portal_scene_camera(ecs::World& world, const PortalScene& scene, std::uint32_t room, float back, float yaw) {
    scene::Transform* tr = world.get<scene::Transform>(scene.camera);
    tr->position = {0, 1.6f, room_z(room) + back};
    tr->rotation = quat_from_euler_degrees(-2, yaw, 0);
    world.advance_tick();
}

namespace {

// A shut first door hides the rooms past it and an open one shows them, the frames alike with the walk on and off.
bool probe_portals() {
    constexpr std::string_view kProbe = "portals";
    rhi::DeviceDesc dd;
    dd.validation = true;
    std::unique_ptr<rhi::Device> dev = rhi::create_device(dd);
    if (!dev) return probe_failed(kProbe, "no device");
    if (dev->capabilities().backend == rhi::Backend::Null) return true;
    const jobs::ScopedStart pool;
    Renderer renderer(*dev);
    std::string error;
    if (!renderer.init(error)) return probe_failed(kProbe, "renderer init: " + error);
    ecs::World world;
    PortalScene scene;
    PortalSceneOptions options;
    options.rooms = 4;
    options.props_per_side = 3;
    if (!build_portal_scene(renderer, world, options, scene, error)) return probe_failed(kProbe, error);
    RenderSettings s = test_scene_settings();
    s.width = 160; s.height = 90;
    std::vector<std::uint8_t> on, off;
    s.portals = Portals::On;
    if (!renderer.render_to_image(world, s, on, error)) return probe_failed(kProbe, "open frame: " + error);
    const std::uint32_t open_culled = renderer.stats().portal_instances_culled, open_visible = renderer.stats().portal_cells_visible;
    s.portals = Portals::Off;
    if (!renderer.render_to_image(world, s, off, error)) return probe_failed(kProbe, "frame without the walk: " + error);
    if (!probe_frames_equal(kProbe, "open doors, the walk on and off", on, off, s.width)) return false;
    set_portal_scene_door(world, scene, 0, false);
    s.portals = Portals::On;
    if (!renderer.render_to_image(world, s, on, error)) return probe_failed(kProbe, "shut frame: " + error);
    const std::uint32_t shut_culled = renderer.stats().portal_instances_culled, shut_visible = renderer.stats().portal_cells_visible;
    s.portals = Portals::Off;
    if (!renderer.render_to_image(world, s, off, error)) return probe_failed(kProbe, "shut frame without the walk: " + error);
    if (!probe_frames_equal(kProbe, "a shut door, the walk on and off", on, off, s.width)) return false;
    if (open_visible != 4 || shut_visible != 1) return probe_failed(kProbe, "cells seen " + std::to_string(open_visible) + " open and " + std::to_string(shut_visible) + " shut, not 4 and 1");
    if (shut_culled < 3 * scene.props_per_room || shut_culled <= open_culled) return probe_failed(kProbe, std::to_string(shut_culled) + " instances culled behind the shut door, " + std::to_string(open_culled) + " with it open");
    return true;
}

// The camera walks down the row of rooms and back, the first door shut while `shut` says so.
struct BenchState {
    ecs::World* world;
    PortalScene* scene;
    Renderer* renderer;
    core::BenchSession* session;
    bool hall;
};

core::BenchOutcome run_portals_bench(core::BenchSession& session, const void*, std::string& error) {
    const std::string_view portals = session.text("portals"), door = session.text("door"), sun = session.text("sun");
    if (sun != "off" && sun != "low" && sun != "medium" && sun != "high") { error = "sun: off, low, medium or high"; return core::BenchOutcome::BadInput; }
    if (portals != "on" && portals != "off") { error = "portals: on or off"; return core::BenchOutcome::BadInput; }
    if (door != "open" && door != "shut") { error = "door: open or shut"; return core::BenchOutcome::BadInput; }
    std::int64_t rooms = 0, props = 0;
    if (!session.integer("rooms", 2, 64, rooms, error) || !session.integer("props", 1, 40, props, error)) return core::BenchOutcome::BadInput;
    const jobs::ScopedStart pool;
    core::BenchOutcome outcome = core::BenchOutcome::Failed;
    std::unique_ptr<rhi::Device> dev = create_bench_device(session, outcome, error);
    if (!dev) return outcome;
    Renderer renderer(*dev);
    if (!renderer.init(error)) return core::BenchOutcome::Failed;
    ecs::World world;
    PortalScene scene;
    PortalSceneOptions options;
    options.rooms = static_cast<std::uint32_t>(rooms);
    options.props_per_side = static_cast<std::uint32_t>(props);
    RenderSettings settings = test_scene_settings();
    settings.shadows = false;
    if (sun != "off") {
        build_sun_hall(renderer, world, scene);
        sun_hall_settings(settings, sun);
        session.fact("sun", core::json::Value(std::string(sun)));
    } else {
        if (!build_portal_scene(renderer, world, options, scene, error)) return core::BenchOutcome::Failed;
        if (door == "shut") set_portal_scene_door(world, scene, 0, false);
    }
    settings.metal_quad_guard = false;
    settings.width = session.setup().width;
    settings.height = session.setup().height;
    settings.portals = portals == "on" ? Portals::On : Portals::Off;
    session.fact("portals", core::json::Value(std::string(portals)));
    session.fact("door", core::json::Value(std::string(door)));
    session.fact("instances", core::json::Value(static_cast<std::int64_t>(scene.props.size())));
    BenchState state{&world, &scene, &renderer, &session, sun != "off"};
    BenchFrameHooks hooks;
    hooks.user = &state;
    hooks.before_step = [](void* u, std::uint64_t step) {
        auto* st = static_cast<BenchState*>(u);
        if (st->hall) return;
        const float t = static_cast<float>(step % 240) / 240.0f;
        place_portal_scene_camera(*st->world, *st->scene, 0, 4.0f - 8.0f * (t < 0.5f ? t * 2 : 2 - t * 2), std::sin(t * 6.2831853f) * 25.0f);
    };
    hooks.after_step = [](void* u, std::uint64_t) {
        auto* st = static_cast<BenchState*>(u);
        const RenderStats& s = st->renderer->stats();
        st->session->counter("visible", s.visible);
        if (st->hall) {
            st->session->counter("sun_skipped", s.portal_sun_skipped ? 1 : 0);
            st->session->counter("sun_views", s.sun_shadow_views_rendered);
            st->session->counter("sun_contact", s.sun_contact ? 1 : 0);
            st->session->counter("sun_visibility", s.sun_visibility ? 1 : 0);
        }
        st->session->counter("portal_cells_visible", s.portal_cells_visible);
        st->session->counter("portal_instances_culled", s.portal_instances_culled);
        st->session->counter("portal_walk_ns", static_cast<std::int64_t>(s.portal_walk_us * 1000.0));
    };
    return run_bench_frames(session, *dev, renderer, world, settings, hooks, error);
}

constexpr core::BenchParameter kPortalsBenchParams[] = {
    {"portals", "on", "on: the walk through the open portals culls the cells it does not reach; off: frustum culling alone"},
    {"sun", "off", "low, medium or high: a still hall with a bent passage, portals off keeps the sun"},
    {"door", "open", "open: every door open; shut: the first door shut"},
    {"rooms", "8", "rooms in the row, 2 to 64"},
    {"props", "6", "boxes along each side of a room's floor square, 1 to 40"},
};

}  // namespace

}  // namespace jage::renderer

JAGE_TEST_SCENE_PROBE("portals", "renderer", &jage::renderer::probe_portals);
JAGE_BENCH_SCENE({
    .name = "renderer/portals",
    .subsystem = "renderer",
    .product = "engine",
    .summary = "cells and portals: a row of rooms joined by doors, the camera walking the first room, the walk on or off, the first door open or shut",
    .steps = 480,
    .warmup = 30,
    .width = 1920,
    .height = 1080,
    .tiers = {},
    .parameters = jage::renderer::kPortalsBenchParams,
    .run = &jage::renderer::run_portals_bench,
});
