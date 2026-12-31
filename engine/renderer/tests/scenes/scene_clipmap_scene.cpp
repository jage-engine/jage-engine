#include "jage/renderer/scene_clipmap_scene.hpp"
// source: duff2017, w3c2026, own, manual 15 "Scene clipmap scenes"

// The scene clipmap's acceptance scenes, `jage clipmap` and its test-scene probe (manual 15, "Scene clipmap scenes").
#include <limits>
#include <algorithm>
#include <array>
#include <functional>
#include <map>
#include <memory>
#include <span>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/core/command.hpp"
#include "jage/core/saturate.hpp"
#include "jage/core/probes.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/camera.hpp"
#include "jage/renderer/clipmap_irradiance.hpp"
#include "jage/renderer/gi_scene.hpp"
#include "jage/renderer/scene_clipmap_walk.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/renderer/scene_clipmap.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/scene/components.hpp"
#include "jage/core/detmath.hpp"
#include "probe_failure.hpp"

namespace jage::renderer {
namespace r = rhi;
namespace rg = rendergraph;

namespace {
ecs::Entity place(ecs::World& w, const schema::Vec3& pos, const schema::Quat& rot, const schema::Vec3& scale, std::span<const ecs::TypeId> extra) {
    std::vector<ecs::TypeId> types = {ecs::type_id<scene::Transform>()};
    types.insert(types.end(), extra.begin(), extra.end());
    const ecs::Entity e = w.create(types);
    scene::Transform* t = w.get<scene::Transform>(e);
    t->position = pos; t->rotation = rot; t->scale = scale;
    return e;
}
double percentile(std::vector<double> v, double q) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    return v[std::min(v.size() - 1, static_cast<std::size_t>(q * static_cast<double>(v.size() - 1) + 0.5))];
}
std::vector<std::uint8_t> to_rgba(const std::vector<float>& px, bool encode) {
    std::vector<std::uint8_t> out(px.size());
    for (std::size_t i = 0; i < px.size(); ++i) {
        if (i % 4 == 3) { out[i] = 255; continue; }
        float v = std::clamp(px[i], 0.0f, 1.0f);
        if (encode) v = v <= 0.0031308f ? v * 12.92f : 1.055f * std::pow(v, 1.0f / 2.4f) - 0.055f;
        out[i] = static_cast<std::uint8_t>(std::clamp(v, 0.0f, 1.0f) * 255.0f + 0.5f);
    }
    return out;
}
// a room of inner size w x h x d on the ground at `at`, walls `t` thick; `window` cuts a 1.6 x 1.2 m opening into the +z wall
void room(const std::function<void(const schema::Vec3&, const schema::Vec3&, std::uint32_t)>& shape, const schema::Vec3& at, float w, float h, float d, float t, bool window, std::uint32_t wall, std::uint32_t roof) {
    const float ow = w + 2 * t, od = d + 2 * t;
    shape({at.x, at.y + h + t / 2, at.z}, {ow, t, od}, roof);
    shape({at.x - w / 2 - t / 2, at.y + h / 2, at.z}, {t, h, od}, wall);
    shape({at.x + w / 2 + t / 2, at.y + h / 2, at.z}, {t, h, od}, wall);
    shape({at.x, at.y + h / 2, at.z - d / 2 - t / 2}, {w, h, t}, wall);
    const float zf = at.z + d / 2 + t / 2;
    if (!window) { shape({at.x, at.y + h / 2, zf}, {w, h, t}, wall); return; }
    const float ww = 1.6f, wh = 1.2f, sill = 0.9f;
    const float side = (w - ww) / 2;
    shape({at.x - ww / 2 - side / 2, at.y + h / 2, zf}, {side, h, t}, wall);
    shape({at.x + ww / 2 + side / 2, at.y + h / 2, zf}, {side, h, t}, wall);
    shape({at.x, at.y + sill / 2, zf}, {ww, sill, t}, wall);
    shape({at.x, at.y + sill + wh + (h - sill - wh) / 2, zf}, {ww, h - sill - wh, t}, wall);
}
}  // namespace

bool parse_clipmap_scene_kind(std::string_view name, ClipmapSceneKind& out) noexcept {
    if (name == "closed-room") out = ClipmapSceneKind::ClosedRoom;
    else if (name == "window") out = ClipmapSceneKind::Window;
    else if (name == "overhang") out = ClipmapSceneKind::Overhang;
    else if (name == "thin-walls") out = ClipmapSceneKind::ThinWalls;
    else if (name == "street") out = ClipmapSceneKind::Street;
    else return false;
    return true;
}
std::string_view clipmap_scene_kind_name(ClipmapSceneKind kind) noexcept {
    switch (kind) {
        case ClipmapSceneKind::ClosedRoom: return "closed-room";
        case ClipmapSceneKind::Window: return "window";
        case ClipmapSceneKind::Overhang: return "overhang";
        case ClipmapSceneKind::ThinWalls: return "thin-walls";
        case ClipmapSceneKind::Street: return "street";
    }
    return "closed-room";
}

bool build_clipmap_scene(Renderer& renderer, ecs::World& world, ClipmapSceneKind kind, ClipmapScene& out, std::string& error) {
    link_renderer_components();
    scene::link_builtin_components();
    out = ClipmapScene{};
    out.kind = kind;
    const std::uint32_t cube = renderer.meshes().add_primitive("clipmap/cube", make_cube(1));
    if (cube == 0) { error = "clipmap scene meshes did not upload"; return false; }
    auto material = [&](const char* key, float r_, float g_, float b_, float smoothness) {
        GpuMaterial m;
        m.sampler = renderer.textures().sampler();
        m.base_color[0] = r_; m.base_color[1] = g_; m.base_color[2] = b_;
        m.smoothness = smoothness;
        return renderer.materials().add(key, m, "Lit", false, false);
    };
    const std::uint32_t ground = material("clipmap/ground", 0.32f, 0.30f, 0.26f, 0.15f);
    const std::uint32_t plaster = material("clipmap/plaster", 0.62f, 0.60f, 0.55f, 0.1f);
    const std::uint32_t brick = material("clipmap/brick", 0.45f, 0.24f, 0.17f, 0.15f);
    const std::uint32_t wood = material("clipmap/wood", 0.30f, 0.19f, 0.11f, 0.35f);
    const std::uint32_t foliage = material("clipmap/foliage", 0.16f, 0.26f, 0.09f, 0.1f);
    std::uint64_t next_id = 584000;
    auto shape = [&](const schema::Vec3& pos, const schema::Vec3& scale, std::uint32_t mat) {
        const ecs::TypeId extra[] = {ecs::type_id<MeshRenderer>()};
        const ecs::Entity e = place(world, pos, {}, scale, extra);
        MeshRenderer* mr = world.get<MeshRenderer>(e);
        mr->mesh.id = next_id++; mr->material.id = next_id++;
        renderer.bind_mesh(mr->mesh.id, cube);
        renderer.bind_material(mr->material.id, mat);
        return e;
    };
    const std::function<void(const schema::Vec3&, const schema::Vec3&, std::uint32_t)> box = [&](const schema::Vec3& p, const schema::Vec3& s, std::uint32_t m) { (void)shape(p, s, m); };
    auto probe = [&](const char* name, const schema::Vec3& p, const schema::Vec3& n) { out.probes.push_back({p.x, p.y, p.z, n.x, n.y, n.z}); out.probe_names.emplace_back(name); };
    box({0, -0.1f, 0}, {120, 0.2f, 120}, ground);
    float ev100 = 13;
    switch (kind) {
        case ClipmapSceneKind::ClosedRoom: {
            room(box, {0, 0, 0}, 6, 3, 5, 0.25f, false, plaster, plaster);
            (void)shape({1.5f, 0.4f, -1.2f}, {1.2f, 0.8f, 0.6f}, wood);
            out.interiors.push_back({-3, 0, -2.5f, 3, 3, 2.5f});
            probe("inside floor", {0, 0.001f, 0}, {0, 1, 0});
            probe("inside wall", {-2.999f, 1.5f, 0}, {1, 0, 0});
            probe("outside ground", {14, 0.001f, 10}, {0, 1, 0});
            out.eye = {2.2f, 1.6f, 1.8f}; out.pitch = -14; out.yaw = 50;
            ev100 = 7;
            break;
        }
        case ClipmapSceneKind::Window: {
            room(box, {0, 0, 0}, 6, 3, 5, 0.25f, true, plaster, plaster);
            (void)shape({1.5f, 0.4f, -1.2f}, {1.2f, 0.8f, 0.6f}, wood);
            probe("floor before the window", {0, 0.001f, 1.6f}, {0, 1, 0});
            probe("far corner floor", {-2.6f, 0.001f, -2.1f}, {0, 1, 0});
            probe("back wall", {0, 1.5f, -2.499f}, {0, 0, 1});
            probe("outside ground", {14, 0.001f, 10}, {0, 1, 0});
            out.walls.push_back({"side wall", {-3, 1.5f, 0}, {1, 0, 0}, 2.0f, 1.1f});
            out.walls.push_back({"back wall", {0, 1.8f, -2.5f}, {0, 0, 1}, 2.2f, 0.8f});
            out.eye = {-2.3f, 1.6f, -1.9f}; out.pitch = -12; out.yaw = 207;
            ev100 = 8;
            break;
        }
        case ClipmapSceneKind::Overhang: {
            (void)shape({0, 2.6f, 0}, {5, 0.3f, 4}, plaster);
            (void)shape({-2.3f, 1.225f, -1.8f}, {0.3f, 2.45f, 0.3f}, wood);
            (void)shape({2.3f, 1.225f, -1.8f}, {0.3f, 2.45f, 0.3f}, wood);
            (void)shape({0, 1.225f, -1.85f}, {5, 2.45f, 0.3f}, brick);
            probe("under the slab", {0, 0.001f, 0}, {0, 1, 0});
            probe("beside the slab", {6, 0.001f, 3}, {0, 1, 0});
            out.eye = {6.5f, 1.7f, 6.5f}; out.pitch = -10; out.yaw = 45;
            break;
        }
        case ClipmapSceneKind::ThinWalls: {
            const float thickness[4] = {0.02f, 0.06f, 0.125f, 0.25f};
            const char* names[4] = {"inside 2 cm walls", "inside 6 cm walls", "inside 12.5 cm walls", "inside 25 cm walls"};
            for (int i = 0; i < 4; ++i) {
                const float x = -7.5f + 5.0f * static_cast<float>(i);
                room(box, {x, 0, 0}, 4, 3, 4, thickness[i], false, plaster, plaster);
                out.interiors.push_back({x - 2, 0, -2, x + 2, 3, 2});
                probe(names[i], {x, 0.001f, 0}, {0, 1, 0});
            }
            probe("outside ground", {0, 0.001f, 8}, {0, 1, 0});
            out.eye = {0, 4, 12}; out.pitch = -16; out.yaw = 0;
            break;
        }
        case ClipmapSceneKind::Street: {
            // a street canyon: two rows of houses, an arcade, a passage roofed over, trees as crowns on trunks
            for (int i = 0; i < 6; ++i) {
                const float z = -30.0f + 11.0f * static_cast<float>(i), hgt = 7.0f + static_cast<float>((i * 5) % 4) * 2.5f;
                (void)shape({-9, hgt / 2, z}, {8, hgt, 9}, i % 2 == 0 ? brick : plaster);
                (void)shape({9, (hgt + 2) / 2, z + 3}, {8, hgt + 2, 9}, i % 2 == 0 ? plaster : brick);
            }
            for (int i = 0; i < 6; ++i) (void)shape({-4.6f, 1.6f, -30.0f + 11.0f * static_cast<float>(i)}, {0.35f, 3.2f, 0.35f}, plaster);
            (void)shape({-3.9f, 3.35f, -2.5f}, {1.8f, 0.3f, 64}, plaster);
            (void)shape({0, 7.5f, 14}, {10, 1.0f, 6}, brick);
            for (int i = 0; i < 5; ++i) {
                const float z = -24.0f + 11.0f * static_cast<float>(i);
                (void)shape({3.2f, 1.5f, z}, {0.35f, 3, 0.35f}, wood);
                (void)shape({3.2f, 4.2f, z}, {3.2f, 2.6f, 3.2f}, foliage);
            }
            probe("under the arcade", {-3.9f, 0.001f, 0}, {0, 1, 0});
            probe("street middle", {0, 0.001f, 0}, {0, 1, 0});
            probe("under the passage", {0, 0.001f, 14}, {0, 1, 0});
            out.eye = {0.5f, 1.7f, -22}; out.pitch = -4; out.yaw = 180;
            break;
        }
    }
    // the mover: a 1 x 1.6 x 2 m box the tests drive (a static instance that moves becomes a dynamic box), parked far off
    out.mover = shape({40, 0.8f, 40}, {1, 1.6f, 2}, wood);
    const ecs::TypeId light_types[] = {ecs::type_id<Light>()};
    out.sun = place(world, {0, 20, 0}, quat_from_euler_degrees(-48, 35, 0), {1, 1, 1}, light_types);
    {
        Light* l = world.get<Light>(out.sun);
        l->kind = LightKind::Directional; l->intensity = 100000; l->color = {1, 0.96f, 0.9f, 1}; l->shadows = true;
    }
    {
        const ecs::TypeId extra[] = {ecs::type_id<Environment>()};
        out.environment = place(world, {}, {}, {1, 1, 1}, extra);
        Environment* env = world.get<Environment>(out.environment);
        const std::uint64_t sky_id = next_id++;
        renderer.bind_skybox(sky_id, default_sky());
        env->skybox.id = sky_id;
        env->sun.id = out.sun.id();
        env->ambient_mode = AmbientMode::Skybox;
        env->reflection_intensity = 1.0f;
        env->dynamic_gi = true;
    }
    {
        const ecs::TypeId extra[] = {ecs::type_id<Camera>()};
        out.camera = place(world, out.eye, quat_from_euler_degrees(out.pitch, out.yaw, 0), {1, 1, 1}, extra);
        Camera* cam = world.get<Camera>(out.camera);
        cam->fov = 70; cam->near_plane = 0.05f; cam->far_plane = 400; cam->msaa = 1; cam->main = true;
        cam->post_processing = true;
        cam->exposure_mode = ExposureMode::Fixed;
        cam->ev100 = ev100;
    }
    world.advance_tick();
    return true;
}

bool clipmap_cells_at(SceneClipmap& c, std::span<const GiPoint> points, std::vector<double>& luma, std::string& error) {
    luma.assign(points.size(), -1.0);
    for (std::uint32_t level = 0; level < c.stats().levels; ++level) {
        if (std::none_of(luma.begin(), luma.end(), [](double v) { return v < 0; })) break;
        SceneClipmap::Readback rb;
        if (!c.read_level(level, rb, error)) return false;
        if (rb.bounce.empty()) { error = "the cells hold no bounce: gi.bounce is off"; return false; }
        const double vs = scene_clipmap_voxel_size(level);
        const std::int32_t cc = static_cast<std::int32_t>(rb.cells);
        const std::int32_t o[3] = {rb.origin.x / 2, rb.origin.y / 2, rb.origin.z / 2};
        for (std::size_t i = 0; i < points.size(); ++i) {
            if (luma[i] >= 0) continue;
            // the cell of the voxel half a voxel off the surface, or the next one along the normal where that one holds no origin
            for (const double off : {0.5, 2.5}) {
                std::int32_t a[3];
                bool inside = true;
                for (std::size_t k = 0; k < 3; ++k) {
                    a[k] = clipmap_floor_div(jage::core::saturate_cast<std::int32_t>(std::floor(points[i].position[k] / vs + points[i].normal[k] * off)), 2);
                    inside = inside && a[k] > o[k] && a[k] < o[k] + cc - 1;
                }
                if (!inside) break;
                const auto wrap = [cc](std::int32_t v) { return static_cast<std::size_t>((v % cc + cc) % cc); };
                const std::size_t at = (wrap(a[2]) * static_cast<std::size_t>(cc) + wrap(a[1])) * static_cast<std::size_t>(cc) + wrap(a[0]);
                if (rb.bounce_dir[at * 4 + 3] < 128) continue;
                double along = 0;
                for (std::size_t k = 0; k < 3; ++k) along += (static_cast<double>(rb.bounce_dir[at * 4 + k]) / 255.0 * 2.0 - 1.0) * points[i].normal[k];
                const double mean = 0.2126 * clipmap_half_to_double(rb.bounce[at * 4]) + 0.7152 * clipmap_half_to_double(rb.bounce[at * 4 + 1]) + 0.0722 * clipmap_half_to_double(rb.bounce[at * 4 + 2]);
                luma[i] = std::max(mean * (1.0 + 2.0 * along), 0.0);
                break;
            }
        }
    }
    return true;
}

bool gi_scene_run(Renderer& renderer, ecs::World& world, GiScene& scene, const RenderSettings& settings, std::uint32_t frames, bool warm, std::string& error) {
    std::vector<std::uint8_t> img;
    for (std::uint32_t i = 0; i < frames; ++i) {
        gi_scene_step(world, scene, ++scene.frame);
        if (SceneClipmap* c = renderer.scene_clipmap()) c->set_catch_up(warm);
        const bool ok = renderer.render_to_image(world, settings, img, error);
        SceneClipmap* c = renderer.scene_clipmap();
        if (c != nullptr) c->set_catch_up(false);
        if (!ok) return false;
        if (c == nullptr) { error = "the renderer has no clipmap"; return false; }
        // a warm run ends once the windows stand and the walk owes what the moving boxes alone keep owed
        const SceneClipmapStats& st = c->stats();
        if (warm && i >= 8 && st.bricks_pending == 0 && st.windows_moving == 0 && st.light_events == 0 && st.light_walks_owed <= scene_clipmap_tier_params(st.tier).refine_walks + 1) return true;
    }
    if (warm) {
        const SceneClipmapStats& st = renderer.scene_clipmap()->stats();
        error = "the clipmap's light did not come to rest in " + std::to_string(frames) + " frames: " + std::to_string(st.bricks_pending) + " bricks pending, " + std::to_string(st.pending_tasks) +
                " trace regions, " + std::to_string(st.windows_moving) + " windows moving, " + std::to_string(st.light_events) + " event sets of " + std::to_string(st.light_event_bricks) + " bricks, " +
                std::to_string(st.light_walks_owed) + " walks owed, " + std::to_string(st.light_bricks) + " bricks lit in the last frame (" + std::to_string(st.light_first) + " for the first time, " +
                std::to_string(st.light_shares[0]) + " of the moving boxes, " + std::to_string(st.light_shares[2]) + " of the background's " + std::to_string(st.light_active) + ")";
        return false;
    }
    return true;
}

bool gi_scene_light(ecs::World& world, const GiScene& scene, bool on) {
    if (scene.lights.empty() || scene.desc.lights.empty()) return false;
    Light* light = world.get<Light>(scene.lights.front());
    if (light == nullptr) return false;
    light->intensity = on ? static_cast<float>(scene.desc.lights.front().lumen) : 0.0f;
    world.advance_tick();
    return true;
}

bool gi_response(Renderer& renderer, ecs::World& world, GiScene& scene, const RenderSettings& settings, std::uint32_t frames, GiResponse& out, std::string& error) {
    out = GiResponse{};
    const bool door = scene.desc.kind == GiSceneKind::Door;
    if (!door && scene.desc.kind != GiSceneKind::Lamp) { error = "the response is measured in the scenes lamp and door"; return false; }
    if (frames < 60) { error = "the response takes at least 60 frames"; return false; }
    // before the event: the lamp off, the door shut, the boxes moving
    scene.door_start = ~std::uint32_t{0};
    if (!door && !gi_scene_light(world, scene, false)) { error = "the scene has no lamp"; return false; }
    // the windows are built with the boxes at rest, then the boxes move until the light they changed has come to rest
    std::uint32_t still = 0;
    if (!settle_clipmap(renderer, world, settings, 3600, still, error)) return false;
    const std::uint32_t warm_from = scene.frame;
    if (!gi_scene_run(renderer, world, scene, settings, 7200, true, error) || !gi_scene_run(renderer, world, scene, settings, 120, false, error)) return false;
    out.warm_frames = still + scene.frame - warm_from;
    SceneClipmap* c = renderer.scene_clipmap();
    if (!clipmap_cells_at(*c, scene.desc.points, out.before, error)) return false;
    const std::uint32_t light_bricks = scene_clipmap_tier_params(c->tier()).light_bricks;
    // the event: the lamp goes on, or the door swings open over 60 frames and the count starts as it stops
    if (door) {
        scene.door_start = scene.frame;
        for (std::uint32_t i = 0; i < 60; ++i) {
            if (!gi_scene_run(renderer, world, scene, settings, 1, false, error)) return false;
            out.moving_bricks = std::max(out.moving_bricks, c->stats().light_moving_bricks);
            out.most_lit = std::max(out.most_lit, c->stats().light_bricks);
        }
    } else if (!gi_scene_light(world, scene, true)) {
        return false;
    }
    std::vector<std::vector<double>> series(frames);
    std::vector<std::int64_t> cpu;
    for (std::uint32_t f = 0; f < frames; ++f) {
        if (!gi_scene_run(renderer, world, scene, settings, 1, false, error)) return false;
        const SceneClipmapStats& st = c->stats();
        if (f < 2) { out.set_bricks += st.light_marked; out.rounds = std::max(out.rounds, st.light_rounds); out.active = std::max(out.active, st.light_active); }
        out.moving_bricks = std::max(out.moving_bricks, st.light_moving_bricks);
        if (st.light_events > 0) out.event_frames = f + 1;
        if (st.light_marked > 0) ++out.marks;
        out.most_lit = std::max(out.most_lit, st.light_bricks);
        cpu.push_back(st.cpu_ns);
        if (!clipmap_cells_at(*c, scene.desc.points, series[f], error)) return false;
    }
    out.model_frames = clipmap_response_frames(out.set_bricks, light_bricks, 0.5);
    const std::uint32_t share = clipmap_event_share(light_bricks);
    out.round_frames = out.rounds * ((out.set_bricks + share - 1) / share);
    std::sort(cpu.begin(), cpu.end());
    out.cpu_ns_median = cpu[cpu.size() / 2];
    out.cpu_ns_worst = cpu.back();
    const std::size_t count = scene.desc.points.size();
    out.settled.assign(count, 0.0);
    out.arrived.assign(count, 0.0);
    out.frames.assign(count, 0);
    const std::uint32_t rounds_end = std::clamp(out.event_frames, 1u, frames);
    for (std::size_t p = 0; p < count; ++p) {
        for (std::uint32_t f = frames - 30; f < frames; ++f) out.settled[p] += series[f][p] / 30.0;
        out.arrived[p] = series[rounds_end - 1][p];
        const double step = std::fabs(out.arrived[p] - out.before[p]);
        for (std::uint32_t f = 0; f < rounds_end; ++f) if (std::fabs(series[f][p] - out.arrived[p]) > 0.1 * step) out.frames[p] = f + 1;
    }
    return true;
}

bool trace_clipmap_rays(Renderer& renderer, ecs::World& world, const RenderSettings& settings, std::span<const ClipmapRay> rays, std::vector<ClipmapRayResult>& out, std::string& error) {
    out.clear();
    SceneClipmap* c = renderer.scene_clipmap();
    if (c == nullptr) { error = "the renderer has no clipmap: render a frame first"; return false; }
    if (!c->trace_rays(rays, error)) return false;
    world.advance_tick();
    std::vector<std::uint8_t> img;
    if (!renderer.render_to_image(world, settings, img, error)) return false;
    c = renderer.scene_clipmap();
    if (c == nullptr) { error = "the renderer has no clipmap"; return false; }
    return c->ray_results(out, error);
}

bool gi_emitter_response(Renderer& renderer, ecs::World& world, GiScene& scene, const RenderSettings& settings, GiEmitterResponse& out, std::string& error) {
    out = {};
    if (!world.alive(scene.emitter)) { error = "the scene needs a moving emitter"; return false; }
    const auto tier = settings.scene_clipmap;
    out.cap = clipmap_emitter_cap(tier);
    const unsigned limit = tier == SceneClipmapTier::Low ? 120u : tier == SceneClipmapTier::High ? 30u : 60u;
    const GiPoint pins[] = {{"old", {0.72, 0, 1}, {0, 1, 0}}, {"new", {-0.72, 0, 1}, {0, 1, 0}}, {"path", {-0.72, 0, 1.28}, {0, 1, 0}}};
    constexpr unsigned samples = kClipmapProbeRays / 3;
    const auto hemisphere = clipmap_cosine_directions({0, 1, 0}, samples);
    std::vector<ClipmapRay> rays;
    for (const auto& p : pins) for (const auto& d : hemisphere) rays.push_back({{p.position[0], 0.2, p.position[2]}, d});
    std::vector<ClipmapRayResult> hits;
    std::vector<double> cells;
    ClipmapIrradiance history[3], shorter;
    const auto luma = [](const std::array<double, 3>& v) { return 0.2126 * v[0] + 0.7152 * v[1] + 0.0722 * v[2]; };
    using Reading = std::array<double, 5>;
    auto read = [&](Reading& v) {
        if (!trace_clipmap_rays(renderer, world, settings, rays, hits, error)) return false;
        if (hits.size() != rays.size()) { error = "the emitter probes returned an incomplete sample"; return false; }
        for (std::size_t p = 0; p < 3; ++p) {
            const auto group = std::span<const ClipmapRayResult>(hits).subspan(p * samples, samples);
            const auto mean = ClipmapIrradiance::mean(group);
            v[p] = luma(history[p].update(mean, out.cap));
            if (p == 2) { v[3] = luma(mean); v[4] = luma(shorter.update(mean, std::max(1u, out.cap - 1))); }
        }
        return true;
    };
    auto cell_read = [&](std::array<double, 2>& value) {
        if (!clipmap_cells_at(*renderer.scene_clipmap(), pins, cells, error)) return false;
        std::copy_n(cells.begin(), 2, value.begin());
        return true;
    };
    Reading v{};
    if (!read(v) || !cell_read(out.first_cell)) return false;
    std::copy_n(v.begin(), 2, out.before.begin());
    world.get<scene::Transform>(scene.emitter)->position.x = -1;
    std::vector<Reading> series(limit + 30);
    for (std::size_t i = 0; i < series.size(); ++i) {
        if (!read(series[i])) return false;
        if (i + 1 == limit && !cell_read(out.at_bound)) return false;
    }
    if (!cell_read(out.last_cell)) return false;
    for (std::size_t p = 0; p < 2; ++p) {
        out.settled[p] = series.back()[p];
        out.frames[p] = 1;
        for (std::size_t k = 0; k < series.size(); ++k)
            if (std::fabs(series[k][p] - out.settled[p]) > 0.1 * out.settled[p]) out.frames[p] = static_cast<unsigned>(k + 2);
    }
    struct Change {
        double previous, sum = 0;
        std::array<double, 32> changes{};
        void add(unsigned i, double value) {
            changes[i] = std::fabs(value - previous);
            previous = value;
            sum += value;
        }
        double p95() {
            std::sort(changes.begin(), changes.end());
            return sum > 0 ? changes[30] * 32 / sum : -1;
        }
    };
    Change filtered{series.back()[2]}, instant{series.back()[3]}, faster{series.back()[4]}, field{cells[2]};
    for (unsigned i = 0; i < 32; ++i) {
        world.get<scene::Transform>(scene.emitter)->position.x = -1.0f + 0.05f * static_cast<float>(i + 1);
        if (!read(v) || !clipmap_cells_at(*renderer.scene_clipmap(), pins, cells, error)) return false;
        filtered.add(i, v[2]); instant.add(i, v[3]); faster.add(i, v[4]); field.add(i, cells[2]);
    }
    out.p95 = filtered.p95();
    out.raw_p95 = instant.p95();
    out.shorter_p95 = faster.p95();
    out.cell_p95 = field.p95();
    return true;
}

std::vector<std::array<float, 3>> clipmap_cosine_directions(const std::array<float, 3>& normal, std::uint32_t count) {
    std::vector<std::array<float, 3>> out(count);
    double n[3] = {static_cast<double>(normal[0]), static_cast<double>(normal[1]), static_cast<double>(normal[2])};
    const double len = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
    if (len > 0) { n[0] /= len; n[1] /= len; n[2] /= len; } else { n[0] = 0; n[1] = 0; n[2] = 1; }
    // Duff et al.'s orthonormal basis about n
    const double sign = n[2] >= 0 ? 1.0 : -1.0, a = -1.0 / (sign + n[2]), b = n[0] * n[1] * a;
    const double t[3] = {1.0 + sign * n[0] * n[0] * a, sign * b, -sign * n[0]}, bt[3] = {b, sign + n[1] * n[1] * a, -n[1]};
    constexpr double kGoldenAngle = 2.399963229728653;
    for (std::uint32_t i = 0; i < count; ++i) {
        const double u = (static_cast<double>(i) + 0.5) / static_cast<double>(count), r0 = std::sqrt(u), z = std::sqrt(1.0 - u);
        double sn = 0, cs = 1;
        core::detmath::sincos(kGoldenAngle * static_cast<double>(i), sn, cs);
        for (std::size_t k = 0; k < 3; ++k) out[i][k] = static_cast<float>(t[k] * r0 * cs + bt[k] * r0 * sn + n[k] * z);
    }
    return out;
}

double clipmap_half_to_double(std::uint16_t bits) noexcept {
    const int e = (bits >> 10) & 31, f = bits & 1023;
    if (e == 31) return std::numeric_limits<double>::quiet_NaN();
    const double v = e == 0 ? std::ldexp(static_cast<double>(f), -24) : std::ldexp(static_cast<double>(f + 1024), e - 25);
    return (bits & 0x8000) != 0 ? -v : v;
}

bool clipmap_bounce_sides(Renderer& renderer, ecs::World& world, const ClipmapScene& scene, const RenderSettings& settings, std::size_t room, double margin, ClipmapBounceSides& out,
                          std::string& error) {
    out = ClipmapBounceSides{};
    if (room >= scene.interiors.size()) { error = "the scene has no such interior"; return false; }
    const std::array<float, 6>& box = scene.interiors[room];
    world.get<scene::Transform>(scene.camera)->position = {(box[0] + box[3]) * 0.5f, (box[1] + box[4]) * 0.5f, (box[2] + box[5]) * 0.5f};
    std::uint32_t frames = 0;
    if (!settle_clipmap(renderer, world, settings, 3600, frames, error)) return false;
    SceneClipmap* c = renderer.scene_clipmap();
    SceneClipmap::Readback rb;
    if (c == nullptr || !c->read_level(0, rb, error)) return false;
    if (rb.bounce.empty()) { error = "the cells hold no bounce: gi.bounce is off"; return false; }
    const double cs = scene_clipmap_voxel_size(0) * kClipmapCell;
    const std::int32_t cc = static_cast<std::int32_t>(rb.cells);
    const std::int32_t o[3] = {rb.origin.x / 2, rb.origin.y / 2, rb.origin.z / 2};
    double sum = 0;
    for (std::int32_t z = 0; z < cc; ++z) for (std::int32_t y = 0; y < cc; ++y) for (std::int32_t x = 0; x < cc; ++x) {
        const std::int32_t a[3] = {o[0] + x, o[1] + y, o[2] + z};
        const auto wrap = [cc](std::int32_t v) { return static_cast<std::size_t>((v % cc + cc) % cc); };
        const std::size_t at = (wrap(a[2]) * static_cast<std::size_t>(cc) + wrap(a[1])) * static_cast<std::size_t>(cc) + wrap(a[0]);
        if (rb.bounce_dir[at * 4 + 3] < 128) continue;
        const double luma = 0.2126 * clipmap_half_to_double(rb.bounce[at * 4]) + 0.7152 * clipmap_half_to_double(rb.bounce[at * 4 + 1]) + 0.0722 * clipmap_half_to_double(rb.bounce[at * 4 + 2]);
        bool inside = true, clear = true;
        for (std::size_t k = 0; k < 3; ++k) {
            const double lo = static_cast<double>(a[k]) * cs, hi = static_cast<double>(a[k] + 1) * cs;
            inside = inside && lo >= static_cast<double>(box[k]) && hi <= static_cast<double>(box[k + 3]);
        }
        for (const std::array<float, 6>& other : scene.interiors) {
            bool apart = false;
            for (std::size_t k = 0; k < 3; ++k) apart = apart || static_cast<double>(a[k] + 1) * cs <= static_cast<double>(other[k]) - margin || static_cast<double>(a[k]) * cs >= static_cast<double>(other[k + 3]) + margin;
            clear = clear && apart;
        }
        if (inside) { out.inside = std::max(out.inside, luma); ++out.inside_cells; }
        else if (clear && a[1] >= 0) { sum += luma; ++out.outside_cells; }
    }
    out.outside = out.outside_cells > 0 ? sum / out.outside_cells : 0.0;
    return true;
}

bool clipmap_interior_leaks(Renderer& renderer, ecs::World& world, const ClipmapScene& scene, const RenderSettings& settings, std::vector<std::array<ClipmapLeak, kClipmapMaxLevels>>& out,
                            std::string& error, const schema::Vec3& shift) {
    out.assign(scene.interiors.size(), {});
    const schema::Vec3 kept_pos = world.get<scene::Transform>(scene.camera)->position;
    const schema::Quat kept_rot = world.get<scene::Transform>(scene.camera)->rotation;
    const ClipmapRays rays = clipmap_rays(scene_clipmap_tier_params(settings.scene_clipmap).rays);
    for (std::size_t i = 0; i < scene.interiors.size(); ++i) {
        const std::array<float, 6>& box = scene.interiors[i];
        world.get<scene::Transform>(scene.camera)->position = {(box[0] + box[3]) * 0.5f + shift.x, (box[1] + box[4]) * 0.5f + shift.y, (box[2] + box[5]) * 0.5f + shift.z};
        std::uint32_t frames = 0;
        if (!settle_clipmap(renderer, world, settings, 900, frames, error)) return false;
        SceneClipmap* c = renderer.scene_clipmap();
        if (c == nullptr || c->tier() == SceneClipmapTier::Off) { error = "the clipmap is off"; return false; }
        for (std::uint32_t l = 0; l < c->stats().levels; ++l) {
            SceneClipmap::Readback rb;
            if (!c->read_level(l, rb, error)) return false;
            const double cs = scene_clipmap_voxel_size(l) * kClipmapCell;
            const std::int32_t cc = static_cast<std::int32_t>(rb.cells), words = static_cast<std::int32_t>(rb.rays / 32);
            const ClipmapInt3 o{rb.origin.x / 2, rb.origin.y / 2, rb.origin.z / 2};
            ClipmapLeak& leak = out[i][l];
            for (std::int32_t z = 0; z < cc; ++z) for (std::int32_t y = 0; y < cc; ++y) for (std::int32_t x = 0; x < cc; ++x) {
                const std::int32_t a[3] = {o.x + x, o.y + y, o.z + z};
                bool inside = true;
                for (int k = 0; k < 3; ++k) inside = inside && static_cast<double>(a[k]) * cs >= static_cast<double>(box[static_cast<std::size_t>(k)]) && static_cast<double>(a[k] + 1) * cs <= static_cast<double>(box[static_cast<std::size_t>(k) + 3]);
                if (!inside) continue;
                const auto wrap = [cc](std::int32_t v) { return static_cast<std::size_t>((v % cc + cc) % cc); };
                const std::size_t at = (wrap(a[2]) * static_cast<std::size_t>(cc) + wrap(a[1])) * static_cast<std::size_t>(cc) + wrap(a[0]);
                const std::uint32_t reach = rb.reach[at];
                ++leak.inside;
                if ((reach & (1u << 31)) == 0) ++leak.unbuilt;
                if ((reach & (1u << 31)) == 0 || (reach & (1u << 29)) != 0) continue;
                const std::uint32_t sym = clipmap_cell_symmetry({a[0], a[1], a[2]});
                double up = 0, all = 0;
                for (std::uint32_t r = 0; r < rays.count; ++r) {
                    const std::array<std::int32_t, 3> d = clipmap_apply_symmetry({rays.dirs[r][0], rays.dirs[r][1], rays.dirs[r][2]}, sym);
                    const double cosine = std::max(0.0, static_cast<double>(d[1]) / std::hypot(static_cast<double>(d[0]), static_cast<double>(d[1]), static_cast<double>(d[2])));
                    all += cosine;
                    if ((rb.masks[at * static_cast<std::size_t>(words) + r / 32] >> (r % 32)) & 1u) up += cosine;
                }
                leak.max_visibility = std::max(leak.max_visibility, static_cast<float>(all > 0 ? up / all : 0.0));
                // every round's rays through the L1, upward
                const auto half = [](std::uint16_t h) {
                    const int e = (h >> 10) & 31, m = h & 1023;
                    const double v = e == 0 ? std::ldexp(m, -24) : std::ldexp(1024 + m, e - 25);
                    return (h & 0x8000) != 0 ? -v : v;
                };
                const double l1_up = 0.2820948 * half(rb.sky[at * 4]) + 0.3257350 * half(rb.sky[at * 4 + 2]);
                leak.max_visibility = std::max(leak.max_visibility, static_cast<float>(std::max(0.0, l1_up)));
                ++leak.cells;
            }
        }
    }
    world.get<scene::Transform>(scene.camera)->position = kept_pos;
    world.get<scene::Transform>(scene.camera)->rotation = kept_rot;
    world.advance_tick();
    return true;
}

namespace {
// a debug view without post processing gives its values as they are, a lit view the frame the player sees
bool render_view(Renderer& renderer, ecs::World& world, const ClipmapScene& sc, RenderSettings s, std::uint32_t debug, std::vector<float>& px, std::string& error) {
    s.debug_view = debug;
    world.get<Camera>(sc.camera)->post_processing = debug == 0;
    world.advance_tick();
    const bool ok = renderer.render_to_float(world, s, px, error);
    world.get<Camera>(sc.camera)->post_processing = true;
    world.advance_tick();
    return ok;
}
// the pixel a world point lands on through the scene camera; false off screen
bool project(ecs::World& world, const ClipmapScene& sc, std::uint32_t w, std::uint32_t h, const std::array<float, 6>& p, std::uint32_t& x, std::uint32_t& y) {
    const Camera* cam = world.get<Camera>(sc.camera);
    const Mat4 cw = Extractor::world_matrix(world, sc.camera);
    const Mat4 vp = camera_projection(*cam, static_cast<float>(w) / static_cast<float>(h)) * cw.inverse_rigid();
    const schema::Vec4 c = vp.transform({p[0] + p[3] * 0.01f, p[1] + p[4] * 0.01f, p[2] + p[5] * 0.01f, 1});
    if (c.w <= 0) return false;
    const float nx = c.x / c.w, ny = c.y / c.w;
    if (nx < -0.98f || nx > 0.98f || ny < -0.98f || ny > 0.98f) return false;
    x = static_cast<std::uint32_t>((nx * 0.5f + 0.5f) * static_cast<float>(w));
    y = static_cast<std::uint32_t>((0.5f - ny * 0.5f) * static_cast<float>(h));
    return true;
}
float sample_at(const std::vector<float>& px, std::uint32_t w, std::uint32_t h, std::uint32_t x, std::uint32_t y) {
    double sum = 0;
    int n = 0;
    for (int dy = -1; dy <= 1; ++dy) for (int dx = -1; dx <= 1; ++dx) {
        const int xx = static_cast<int>(x) + dx, yy = static_cast<int>(y) + dy;
        if (xx < 0 || yy < 0 || xx >= static_cast<int>(w) || yy >= static_cast<int>(h)) continue;
        sum += static_cast<double>(px[(static_cast<std::size_t>(yy) * w + static_cast<std::size_t>(xx)) * 4]);
        ++n;
    }
    return n > 0 ? static_cast<float>(sum / n) : -1.0f;
}
void move_camera(ecs::World& world, const ClipmapScene& sc, const schema::Vec3& pos, float pitch, float yaw) {
    scene::Transform* t = world.get<scene::Transform>(sc.camera);
    t->position = pos;
    t->rotation = quat_from_euler_degrees(pitch, yaw, 0);
}
// a probe's sky visibility seen by a camera placed `distance` metres from it along its normal and up, looking at it
float probe_visibility(Renderer& renderer, ecs::World& world, const ClipmapScene& sc, const RenderSettings& s, std::size_t i, float distance, std::string& error) {
    const std::array<float, 6>& p = sc.probes[i];
    schema::Vec3 eye{p[0] + p[3] * 0.6f, p[1] + p[4] * 0.6f + 0.6f, p[2] + p[5] * 0.6f};
    if (distance > 0) eye = {p[0] + distance * 0.7f, p[1] + distance * 0.5f + 1.0f, p[2] + distance * 0.5f};
    const float dx = p[0] - eye.x, dy = p[1] - eye.y, dz = p[2] - eye.z;
    const float yaw = core::detmath::atan2f(-dx, -dz) * 57.29578f, pitch = core::detmath::atan2f(dy, std::sqrt(dx * dx + dz * dz)) * 57.29578f;
    move_camera(world, sc, eye, pitch, yaw);
    std::uint32_t frames = 0;
    if (!settle_clipmap(renderer, world, s, 600, frames, error)) return -1;
    std::vector<float> px;
    if (!render_view(renderer, world, sc, s, 15, px, error)) return -1;
    std::uint32_t x = 0, y = 0;
    if (!project(world, sc, s.width, s.height, p, x, y)) { error = "probe off screen"; return -1; }
    return sample_at(px, s.width, s.height, x, y);
}
RenderSettings clipmap_settings(std::uint32_t w, std::uint32_t h, SceneClipmapTier tier) {
    RenderSettings s = test_scene_settings();
    s.width = w; s.height = h; s.msaa = 1;
    s.scene_clipmap = tier;
    return s;
}

constexpr std::uint32_t kMeasureRays = 1024;  // cosine rays of a point's cell row in measure
constexpr float kMeasureLift = 0.2f;          // metres a point's rays start off its surface, past the voxel that holds it

struct RaySum { std::array<double, 3> mean{}; std::uint32_t outcomes[5] = {0, 0, 0, 0, 0}; };
RaySum sum_rays(std::span<const ClipmapRayResult> results) {
    RaySum r0;
    for (const ClipmapRayResult& h : results) {
        for (std::size_t k = 0; k < 3; ++k) r0.mean[k] += static_cast<double>(h.radiance[k]);
        ++r0.outcomes[static_cast<std::size_t>(h.outcome)];
    }
    for (std::size_t k = 0; k < 3; ++k) r0.mean[k] /= static_cast<double>(std::max<std::size_t>(results.size(), 1));
    return r0;
}
// the camera at `from`, the clipmap settled, then `count` rays: one along `dir`, or more of them cosine-distributed about it
bool rays_from(Renderer& renderer, ecs::World& world, ecs::Entity camera, const RenderSettings& s, const std::array<double, 3>& from, const std::array<float, 3>& dir, std::uint32_t count,
               std::vector<ClipmapRay>& rays, std::vector<ClipmapRayResult>& results, std::uint32_t& settled, std::string& error) {
    world.get<scene::Transform>(camera)->position = {static_cast<float>(from[0]), static_cast<float>(from[1]), static_cast<float>(from[2])};
    if (!settle_clipmap(renderer, world, s, 3600, settled, error)) return false;
    rays.assign(count, ClipmapRay{from, dir});
    if (count > 1) {
        const std::vector<std::array<float, 3>> dirs = clipmap_cosine_directions(dir, count);
        for (std::uint32_t i = 0; i < count; ++i) rays[i].direction = dirs[i];
    }
    return trace_clipmap_rays(renderer, world, s, rays, results, error);
}

// jage clipmap rays: the scene with the camera at --from, its clipmap settled, and the rays' radiance, distance and outcome
int clipmap_rays_command(std::string_view scene_name, const std::array<double, 3>& from, const std::array<float, 3>& dir, std::uint32_t count, SceneClipmapTier tier, GiBounce bounce) {
    GiSceneKind gi = GiSceneKind::Bleed;
    ClipmapSceneKind kind = ClipmapSceneKind::ClosedRoom;
    const bool is_gi = parse_gi_scene_kind(scene_name, gi);
    if (!is_gi && !parse_clipmap_scene_kind(scene_name, kind)) { std::printf("unknown scene %s\n", std::string(scene_name).c_str()); return 2; }
    r::DeviceDesc dd;
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    if (!dev || dev->capabilities().backend == r::Backend::Null) { std::printf("clipmap: a native graphics device is required\n"); return 1; }
    if (!jobs::started()) jobs::start();
    struct JobsStop { ~JobsStop() { if (jobs::started()) jobs::stop(); } } jobs_stop;
    std::string error;
    Renderer renderer(*dev);
    ecs::World world;
    GiScene gs;
    ClipmapScene cs;
    if (!renderer.init(error) || !(is_gi ? build_gi_scene(renderer, world, gi, gs, error) : build_clipmap_scene(renderer, world, kind, cs, error))) { std::printf("clipmap: %s\n", error.c_str()); return 1; }
    RenderSettings s = clipmap_settings(160, 90, tier);
    s.gi_bounce = bounce;
    std::vector<ClipmapRay> rays;
    std::vector<ClipmapRayResult> results;
    std::uint32_t settled = 0;
    if (!rays_from(renderer, world, is_gi ? gs.camera : cs.camera, s, from, dir, count, rays, results, settled, error)) { std::printf("clipmap: %s\n", error.c_str()); return 1; }
    std::printf("%s: tier %s, gi.bounce %s, the camera at the rays' origin, the clipmap settled in %u frames\n", std::string(scene_name).c_str(), std::string(scene_clipmap_tier_name(tier)).c_str(),
                std::string(gi_bounce_name(bounce)).c_str(), settled);
    for (std::size_t i = 0; i < results.size(); ++i) {
        const ClipmapRayResult& h = results[i];
        std::printf("ray %zu: from %.3f %.3f %.3f along %.4f %.4f %.4f: %s, distance %.4f m, level %u, radiance %.5f %.5f %.5f\n", i, from[0], from[1], from[2], static_cast<double>(rays[i].direction[0]),
                    static_cast<double>(rays[i].direction[1]), static_cast<double>(rays[i].direction[2]), std::string(clipmap_ray_outcome_name(h.outcome)).c_str(), static_cast<double>(h.distance), h.level,
                    static_cast<double>(h.radiance[0]), static_cast<double>(h.radiance[1]), static_cast<double>(h.radiance[2]));
    }
    const RaySum sum = sum_rays(results);
    std::printf("%zu rays: %u hit, %u sky, %u box, %u outside, %u solid; mean radiance %.5f %.5f %.5f%s\n", results.size(), sum.outcomes[1], sum.outcomes[0], sum.outcomes[2], sum.outcomes[3], sum.outcomes[4],
                sum.mean[0], sum.mean[1], sum.mean[2], count > 1 ? " (cosine-distributed about the direction: the irradiance over pi on a surface facing it)" : "");
    return 0;
}

int cmd_clipmap(std::span<const std::string_view> args) {
    if (args.size() < 2) {
        std::printf("usage: jage clipmap measure|walk|sheet|cost|stream|cut|flash <scene> [options], measure|sheet <gi-scene> [options], or rays <scene|gi-scene> --from x,y,z --dir x,y,z [options]\n");
        return 2;
    }
    std::uint32_t width = 640, height = 360, frames = 240, fps = 60, paths = 4096, count = 1;
    SceneClipmapTier tier = SceneClipmapTier::High;
    GiBounce bounce = GiBounce::Off;
    float speed = 1.5f;
    std::string out, profile;
    std::array<double, 3> ray_from{};
    std::array<double, 3> along{};
    bool has_from = false, has_dir = false;
    for (std::size_t i = 2; i < args.size(); ++i) {
        const std::string_view a = args[i];
        const bool more = i + 1 < args.size();
        if (a == "--size" && more) { if (std::sscanf(std::string(args[++i]).c_str(), "%ux%u", &width, &height) != 2) return 2; }
        else if (a == "--tier" && more) { if (!parse_scene_clipmap_tier(args[++i], tier)) { std::printf("tier must be off, low, medium or high\n"); return 2; } }
        else if (a == "--bounce" && more) { if (!parse_gi_bounce(args[++i], bounce)) { std::printf("bounce must be off, vertex or pixel\n"); return 2; } }
        else if (a == "--frames" && more) frames = static_cast<std::uint32_t>(std::max(8, std::atoi(std::string(args[++i]).c_str())));
        else if (a == "--paths" && more) paths = static_cast<std::uint32_t>(std::max(1, std::atoi(std::string(args[++i]).c_str())));
        else if (a == "--fps" && more) fps = static_cast<std::uint32_t>(std::max(1, std::atoi(std::string(args[++i]).c_str())));
        else if (a == "--speed" && more) {
            const std::string v(args[++i]);
            speed = v == "walk" ? 1.5f : v == "drive" ? 14.0f : v == "fly" ? 60.0f : static_cast<float>(std::atof(v.c_str()));
        }
        else if (a == "--out" && more) out = std::string(args[++i]);
        else if (a == "--profile" && more) profile = std::string(args[++i]);
        else if (a == "--from" && more) { if (std::sscanf(std::string(args[++i]).c_str(), "%lf,%lf,%lf", &ray_from[0], &ray_from[1], &ray_from[2]) != 3) { std::printf("--from takes x,y,z\n"); return 2; } has_from = true; }
        else if (a == "--dir" && more) { if (std::sscanf(std::string(args[++i]).c_str(), "%lf,%lf,%lf", &along[0], &along[1], &along[2]) != 3) { std::printf("--dir takes x,y,z\n"); return 2; } has_dir = true; }
        else if (a == "--count" && more) count = static_cast<std::uint32_t>(std::clamp(std::atoi(std::string(args[++i]).c_str()), 1, static_cast<int>(kClipmapProbeRays)));
        else { std::printf("unknown option %s\n", std::string(a).c_str()); return 2; }
    }
    const auto given = [&](std::string_view option) { return std::find(args.begin(), args.end(), option) != args.end(); };
    if (args[0] == "rays") {
        for (const std::string_view refused : {"--size", "--frames", "--fps", "--speed", "--profile", "--out", "--paths"})
            if (given(refused)) { std::printf("%s does not apply to rays\n", std::string(refused).c_str()); return 2; }
        const double len = std::sqrt(along[0] * along[0] + along[1] * along[1] + along[2] * along[2]);
        if (!has_from || !has_dir || len <= 0) { std::printf("rays needs --from x,y,z and --dir x,y,z, a direction of any length but zero\n"); return 2; }
        if (tier == SceneClipmapTier::Off) { std::printf("rays needs a clipmap: --tier low, medium or high\n"); return 2; }
        const std::array<float, 3> dir{static_cast<float>(along[0] / len), static_cast<float>(along[1] / len), static_cast<float>(along[2] / len)};
        return clipmap_rays_command(args[1], ray_from, dir, count, tier, given("--bounce") ? bounce : GiBounce::Pixel);
    }
    for (const std::string_view refused : {"--from", "--dir", "--count"})
        if (given(refused)) { std::printf("%s applies to rays alone\n", std::string(refused).c_str()); return 2; }
    // a GI scene (manual 15, "GI scenes and the reference"): measure prints the CPU reference at the scene's points
    if (GiSceneKind gi; parse_gi_scene_kind(args[1], gi)) {
        if (args[0] != "measure" && args[0] != "sheet") { std::printf("%s takes the clipmap scenes; measure, sheet and rays take the GI scenes too\n", std::string(args[0]).c_str()); return 2; }
        for (const std::string_view refused : {"--frames", "--fps", "--speed", "--profile"})
            if (given(refused)) { std::printf("%s does not apply to a GI scene\n", std::string(refused).c_str()); return 2; }
        if (args[0] == "sheet") {
            // the scene drawn at --size with the clipmap at --tier, after its clipmap settled, into --out
            if (out.empty() || given("--paths")) { std::printf("sheet of a GI scene takes --out and no --paths\n"); return 2; }
            r::DeviceDesc gdd;
            std::unique_ptr<r::Device> gdev = r::create_device(gdd);
            if (!gdev || gdev->capabilities().backend == r::Backend::Null) { std::printf("clipmap: a native graphics device is required\n"); return 1; }
            if (!jobs::started()) jobs::start();
            struct GiJobsStop { ~GiJobsStop() { if (jobs::started()) jobs::stop(); } } gi_jobs_stop;
            std::string gerror;
            Renderer gr(*gdev);
            ecs::World gw;
            GiScene scene;
            if (!gr.init(gerror) || !build_gi_scene(gr, gw, gi, scene, gerror)) { std::printf("clipmap: %s\n", gerror.c_str()); return 1; }
            RenderSettings gs = clipmap_settings(width, height, tier);
            gs.gi_bounce = bounce;
            std::uint32_t settled = 0;
            std::vector<std::uint8_t> img;
            if (!settle_clipmap(gr, gw, gs, 900, settled, gerror) || !gr.render_to_image(gw, gs, img, gerror)) { std::printf("clipmap: %s\n", gerror.c_str()); return 1; }
            assets::Image png;
            png.width = width; png.height = height; png.pixels = img;
            if (!platform::write_file(out, assets::encode_png(png))) { std::printf("cannot write %s\n", out.c_str()); return 1; }
            std::printf("%s: %ux%u, tier %s, the clipmap settled in %u frames, written to %s\n", std::string(gi_scene_kind_name(gi)).c_str(), width, height, std::string(scene_clipmap_tier_name(tier)).c_str(), settled, out.c_str());
            return 0;
        }
        for (const std::string_view refused : {"--size", "--tier", "--out", "--bounce"})
            if (given(refused)) { std::printf("%s does not apply to measure of a GI scene: the reference is the CPU's, the cells' rows are tier high with gi.bounce pixel\n", std::string(refused).c_str()); return 2; }
        const GiSceneDesc desc = gi_scene_desc(gi);
        GiReferenceOptions o;
        o.paths = paths;
        for (const GiPoint& p : desc.points) {
            const std::array<double, 3> e = gi_reference(desc, p, o);
            std::printf("%-40s reference indirect irradiance over pi %.5f %.5f %.5f (%u paths, %u bounces)\n", p.name.c_str(), e[0], e[1], e[2], o.paths, o.bounces);
        }
        // the cells' value at the same points: cosine rays through trace_rays at tier high with gi.bounce pixel, the camera at each point
        r::DeviceDesc cdd;
        std::unique_ptr<r::Device> cdev = r::create_device(cdd);
        if (!cdev || cdev->capabilities().backend == r::Backend::Null) { std::printf("the cells' rows need a native backend: none here\n"); return 0; }
        if (!jobs::started()) jobs::start();
        struct CellJobsStop { ~CellJobsStop() { if (jobs::started()) jobs::stop(); } } cell_jobs_stop;
        std::string cerror;
        Renderer cr(*cdev);
        ecs::World cw;
        GiScene scene;
        if (!cr.init(cerror) || !build_gi_scene(cr, cw, gi, scene, cerror)) { std::printf("clipmap: %s\n", cerror.c_str()); return 1; }
        RenderSettings cs = clipmap_settings(160, 90, SceneClipmapTier::High);
        cs.gi_bounce = GiBounce::Pixel;
        for (const GiPoint& p : desc.points) {
            const std::array<float, 3> normal{static_cast<float>(p.normal[0]), static_cast<float>(p.normal[1]), static_cast<float>(p.normal[2])};
            std::array<double, 3> start{};
            for (std::size_t k = 0; k < 3; ++k) start[k] = p.position[k] + p.normal[k] * static_cast<double>(kMeasureLift);
            std::vector<ClipmapRay> rays;
            std::vector<ClipmapRayResult> results;
            std::uint32_t settled = 0;
            if (!rays_from(cr, cw, scene.camera, cs, start, normal, kMeasureRays, rays, results, settled, cerror)) { std::printf("clipmap: %s: %s\n", p.name.c_str(), cerror.c_str()); return 1; }
            const RaySum sum = sum_rays(results);
            std::printf("%-40s cells     indirect irradiance over pi %.5f %.5f %.5f (%u rays through trace_rays: %u hit, %u sky, %u box, %u outside, %u solid)\n", p.name.c_str(), sum.mean[0], sum.mean[1],
                        sum.mean[2], kMeasureRays, sum.outcomes[1], sum.outcomes[0], sum.outcomes[2], sum.outcomes[3], sum.outcomes[4]);
        }
        if (gi != GiSceneKind::Lamp && gi != GiSceneKind::Door && gi != GiSceneKind::Emissive) return 0;
        // the event set and the walk: the cells' response to the scene's event in every tier, the boxes moving
        for (const SceneClipmapTier t : {SceneClipmapTier::High, SceneClipmapTier::Medium, SceneClipmapTier::Low}) {
            Renderer rr(*cdev);
            ecs::World rw;
            GiScene rs;
            GiResponse resp;
            RenderSettings rset = clipmap_settings(160, 90, t);
            rset.gi_bounce = GiBounce::Pixel;
            if (!rr.init(cerror) || !build_gi_scene(rr, rw, gi, rs, cerror)) { std::printf("clipmap: %s\n", cerror.c_str()); return 1; }
            if (gi == GiSceneKind::Emissive) {
                GiEmitterResponse result;
                if (!gi_enable_emitter(rr, rw, rs, cerror) || !gi_scene_run(rr, rw, rs, rset, 900, true, cerror) || !gi_emitter_response(rr, rw, rs, rset, result, cerror)) {
                    std::printf("clipmap: %s\n", cerror.c_str());
                    return 1;
                }
                std::printf("tier %-6s old / new floor %u / %u frames, moving emitter p95 %.6f raw, %.6f at cap %u, %.6f at one less, %.6f in the cell\n",
                            std::string(scene_clipmap_tier_name(t)).c_str(), result.frames[0], result.frames[1], result.raw_p95, result.p95, result.cap, result.shorter_p95, result.cell_p95);
                continue;
            }
            if (!gi_response(rr, rw, rs, rset, 600, resp, cerror)) { std::printf("clipmap: %s\n", cerror.c_str()); return 1; }
            std::printf("tier %-6s event set %u bricks of %u active, %u rounds, owed for %u frames (its rounds take %u, the model gives %u); the moving boxes' set %u bricks; at most %u bricks lit a frame; "
                        "the clipmap's CPU time a frame %.3f ms median, %.3f ms worst\n",
                        std::string(scene_clipmap_tier_name(t)).c_str(), resp.set_bricks, resp.active, resp.rounds, resp.event_frames, resp.round_frames, resp.model_frames, resp.moving_bricks, resp.most_lit,
                        static_cast<double>(resp.cpu_ns_median) / 1e6, static_cast<double>(resp.cpu_ns_worst) / 1e6);
            for (std::size_t i = 0; i < desc.points.size(); ++i)
                std::printf("  %-38s cells %.5f to %.5f as the set's rounds end, 90 %% of that step after %u frames, %.5f settled\n", desc.points[i].name.c_str(), resp.before[i], resp.arrived[i], resp.frames[i], resp.settled[i]);
        }
        return 0;
    }
    ClipmapSceneKind kind;
    if (!parse_clipmap_scene_kind(args[1], kind)) {
        std::string names;
        for (const GiSceneKind k : gi_scene_kinds()) names += ", " + std::string(gi_scene_kind_name(k));
        std::printf("unknown scene %s (closed-room, window, overhang, thin-walls, street%s)\n", std::string(args[1]).c_str(), names.c_str());
        return 2;
    }
    r::DeviceDesc dd;
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    if (!dev || dev->capabilities().backend == r::Backend::Null) { std::printf("clipmap: a native graphics device is required\n"); return 1; }
    if (!jobs::started()) jobs::start();
    struct JobsStop { ~JobsStop() { if (jobs::started()) jobs::stop(); } } jobs_stop;
    std::string error;
    Renderer renderer(*dev);
    if (!renderer.init(error)) { std::printf("clipmap: %s\n", error.c_str()); return 1; }
    ecs::World world;
    ClipmapScene sc;
    if (!build_clipmap_scene(renderer, world, kind, sc, error)) { std::printf("clipmap: %s\n", error.c_str()); return 1; }
    RenderSettings s = profile.empty() ? clipmap_settings(width, height, tier) : test_scene_settings(profile);
    if (!profile.empty()) {
        s.width = width; s.height = height; s.msaa = 1;
        RenderSettings defaults;
        std::vector<std::string> issues;
        render_settings_from_json(renderer_profile_defaults(profile), defaults, issues);
        s.scene_clipmap = std::find(args.begin(), args.end(), std::string_view("--tier")) != args.end() ? tier : defaults.scene_clipmap;  // the profile's tier unless --tier names one
    }
    s.gi_bounce = bounce;
    const std::string_view what = args[0];
    if (what == "measure") {
        const std::uint32_t levels = scene_clipmap_tier_params(s.scene_clipmap).levels;
        for (std::size_t i = 0; i < sc.probes.size(); ++i) {
            const float v = probe_visibility(renderer, world, sc, s, i, 0, error);
            if (v < 0) { std::printf("clipmap: %s: %s\n", sc.probe_names[i].c_str(), error.c_str()); return 1; }
            std::printf("%-26s sky visibility %.5f\n", sc.probe_names[i].c_str(), static_cast<double>(v));
        }
        if (!sc.interiors.empty()) {
            std::vector<std::array<ClipmapLeak, kClipmapMaxLevels>> leaks;
            if (!clipmap_interior_leaks(renderer, world, sc, s, leaks, error)) { std::printf("clipmap: %s\n", error.c_str()); return 1; }
            for (std::size_t i = 0; i < leaks.size(); ++i) {
                std::printf("interior %zu, sky visibility of its free cells (largest):", i);
                for (std::uint32_t l = 0; l < levels; ++l) {
                    std::printf(" level %u %.4f (%u free of %u, %u unbuilt);", l, static_cast<double>(leaks[i][l].max_visibility), leaks[i][l].cells, leaks[i][l].inside, leaks[i][l].unbuilt);
                }
                std::printf("\n");
            }
        }
        if (!sc.interiors.empty() && s.gi_bounce != GiBounce::Off && s.scene_clipmap != SceneClipmapTier::Off) {
            // the cells' bounce on both sides of each closed room's walls in level 0
            for (std::size_t i = 0; i < sc.interiors.size(); ++i) {
                ClipmapBounceSides sides;
                if (!clipmap_bounce_sides(renderer, world, sc, s, i, 0.5, sides, error)) { std::printf("clipmap: %s\n", error.c_str()); return 1; }
                std::printf("interior %zu, bounce of its cells (largest luma) %.6f over %u cells; outside mean %.5f over %u cells: %.4f %% leaks\n", i, sides.inside, sides.inside_cells, sides.outside,
                            sides.outside_cells, sides.outside > 0 ? 100.0 * sides.inside / sides.outside : 0.0);
            }
        }
        for (std::size_t i = 0; i < sc.walls.size(); ++i) {
            ClipmapBanding b;
            if (!clipmap_wall_banding(renderer, world, sc, s, i, b, error)) { std::printf("clipmap: %s: %s\n", sc.walls[i].name.c_str(), error.c_str()); return 1; }
            std::printf("%-26s banding: mean visibility %.5f, ripple rms %.4f, worst %.4f of the mean; %u pixels\n", sc.walls[i].name.c_str(), static_cast<double>(b.mean),
                        static_cast<double>(b.rms), static_cast<double>(b.worst), b.pixels);
            if (!out.empty()) {
                assets::Image img;
                img.width = b.view_width; img.height = b.view_height;
                img.pixels = b.view;
                const std::string path = out.substr(0, out.size() >= 4 && out.ends_with(".png") ? out.size() - 4 : out.size()) + "-wall" + std::to_string(i) + ".png";
                if (!platform::write_file(path, assets::encode_png(img))) { std::printf("cannot write %s\n", path.c_str()); return 1; }
            }
        }
        move_camera(world, sc, sc.eye, sc.pitch, sc.yaw);
        std::uint32_t settled = 0;
        if (!settle_clipmap(renderer, world, s, 600, settled, error)) { std::printf("clipmap: %s\n", error.c_str()); return 1; }
        std::uint64_t first = 0, second = 0;
        if (!renderer.scene_clipmap()->digest(first, error)) { std::printf("clipmap: %s\n", error.c_str()); return 1; }
        renderer.scene_clipmap()->reset();
        if (!settle_clipmap(renderer, world, s, 600, settled, error) || !renderer.scene_clipmap()->digest(second, error)) { std::printf("clipmap: %s\n", error.c_str()); return 1; }
        const SceneClipmapStats& st = renderer.scene_clipmap()->stats();
        if (!st.reason.empty()) std::printf("off: %s\n", st.reason.c_str());
        std::size_t copies = 0;  // the meshes' CPU positions and indices, kept in every tier
        renderer.meshes().for_each_live([&](const GpuMesh& m) {
            if (m.geometry) copies += (m.geometry->positions.size() + m.geometry->indices.size()) * 4;
        });
        std::printf("tier %s: %u levels, digest %016llx, rebuilt %016llx (%s), GPU %.2f MiB, CPU %.2f MiB, mesh copies %.1f KiB, %u static sources, %u workers\n", std::string(scene_clipmap_tier_name(st.tier)).c_str(), st.levels,
                    static_cast<unsigned long long>(first), static_cast<unsigned long long>(second), first == second ? "equal" : "DIFFERENT", static_cast<double>(st.gpu_bytes) / 1048576.0,
                    static_cast<double>(st.cpu_bytes) / 1048576.0, static_cast<double>(copies) / 1024.0, st.sources, jobs::worker_count());
        const std::vector<ClipmapMap> maps = renderer.scene_clipmap()->maps(renderer);
        std::printf("maps the cells read: %zu\n", maps.size());
        for (const ClipmapMap& m : maps)
            std::printf("  %s: mean %.4f %.4f %.4f%s, %u materials, %u meshes\n", m.key.c_str(), static_cast<double>(m.mean[0]), static_cast<double>(m.mean[1]), static_cast<double>(m.mean[2]),
                        m.has_mean ? "" : " (no mean: white)", m.materials, m.meshes);
        return first == second ? 0 : 1;
    }
    if (what == "sheet") {
        if (out.empty()) { std::printf("sheet needs --out\n"); return 2; }
        std::uint32_t settled = 0;
        std::vector<float> before, after, vis, lev;
        RenderSettings off = s;
        off.scene_clipmap = SceneClipmapTier::Off;
        if (!render_view(renderer, world, sc, off, 0, before, error)) { std::printf("clipmap: %s\n", error.c_str()); return 1; }
        if (!settle_clipmap(renderer, world, s, 600, settled, error) || !render_view(renderer, world, sc, s, 0, after, error) || !render_view(renderer, world, sc, s, 15, vis, error) || !render_view(renderer, world, sc, s, 16, lev, error)) {
            std::printf("clipmap: %s\n", error.c_str()); return 1;
        }
        const std::vector<std::uint8_t> panels[4] = {to_rgba(before, true), to_rgba(after, true), to_rgba(vis, false), to_rgba(lev, false)};
        assets::Image img;
        img.width = s.width * 2; img.height = s.height * 2;
        img.pixels.assign(static_cast<std::size_t>(img.width) * img.height * 4, 0);
        for (std::uint32_t p = 0; p < 4; ++p) for (std::uint32_t y = 0; y < s.height; ++y)
            std::copy_n(panels[p].data() + static_cast<std::size_t>(y) * s.width * 4, s.width * 4, img.pixels.data() + ((static_cast<std::size_t>(y) + (p / 2) * s.height) * img.width + (p % 2) * s.width) * 4);
        if (!platform::write_file(out, assets::encode_png(img))) { std::printf("cannot write %s\n", out.c_str()); return 1; }
        std::printf("sheet %s: unshadowed ambient (before), shadowed sky light (after) / sky visibility, levels; settled in %u frames\n", out.c_str(), settled);
        return 0;
    }
    if (what == "flash") {
        ClipmapFlash f;
        if (!clipmap_flash(renderer, world, sc, s, speed, frames, fps, !out.empty(), f, error)) { std::printf("clipmap: %s\n", error.c_str()); return 1; }
        std::printf("%u frames at %.1f m/s, %u recentre frames, mean visibility %.4f\n", frames, static_cast<double>(speed), f.recentres, static_cast<double>(f.mean));
        std::printf("frame-to-frame jump of the mean (second difference over the mean): within 30 frames after a recentre %.5f (frame %u), elsewhere %.5f\n", static_cast<double>(f.near_jump), f.near_jump_at, static_cast<double>(f.far_jump));
        std::printf("pixel jump (mean absolute second difference over the mean): within 30 frames after a recentre %.5f, elsewhere %.5f\n", static_cast<double>(f.near_pixels), static_cast<double>(f.far_pixels));
        std::printf("largest spike of the mean (one frame above or below both neighbours, over the mean): %.5f (frame %u)\n", static_cast<double>(f.spike), f.spike_at);
        if (!out.empty() && !f.stills.empty()) {
            assets::Image img;
            img.width = s.width * static_cast<std::uint32_t>(f.stills.size()); img.height = s.height;
            img.pixels.assign(static_cast<std::size_t>(img.width) * img.height * 4, 0);
            for (std::size_t p = 0; p < f.stills.size(); ++p) {
                const std::vector<std::uint8_t> px = to_rgba(f.stills[p], true);
                for (std::uint32_t y = 0; y < s.height; ++y) std::copy_n(px.data() + static_cast<std::size_t>(y) * s.width * 4, s.width * 4, img.pixels.data() + (static_cast<std::size_t>(y) * img.width + p * s.width) * 4);
            }
            if (!platform::write_file(out, assets::encode_png(img))) { std::printf("cannot write %s\n", out.c_str()); return 1; }
            std::printf("stills %s: frames", out.c_str());
            for (const std::uint32_t k : f.still_at) std::printf(" %u", k);
            std::printf(" (the first recentre of the coarsest level at frame %d)\n", f.first_coarse);
        }
        return 0;
    }
    if (what == "walk" || what == "cost" || what == "stream" || what == "cut") {
        // GPU time per pass and CPU time per frame along a straight path at `speed` (cost: a still camera, the tier against off; cut: 300 m aside and back)
        constexpr std::uint32_t kCutFrames = 60;
        const bool cuts = what == "cut";
        r::TextureDesc td;
        td.width = s.width; td.height = s.height;
        td.format = r::Format::RGBA16Float;
        td.usage = r::TextureUsage::CopyDest | r::TextureUsage::CopySource;
        td.name = "clipmap-timing-target";
        const r::TextureHandle target = dev->create_texture(td);
        rg::Graph graph(*dev);
        graph.set_gpu_timing(rg::GpuTiming::On);
        std::map<std::string, std::vector<double>> per_pass;
        std::map<std::string, std::array<double, 3>> per_unit;  // a pass's GPU ms and the work it did, summed over the frames, and its dearest unit
        struct Heavy { double ms = 0; std::uint32_t frame = 0; std::string passes; };
        std::vector<Heavy> heavy;  // the frames with the most clipmap GPU time and their passes
        std::vector<double> clip_sum;
        std::array<std::vector<double>, 2> cut_gpu, cut_cpu;  // the frames after a cut, and in 1 the first of them
        // per frame of the path: the GPU span of the frame's passes and the time any clipmap pass ran (passes may overlap)
        std::map<std::uint32_t, double> span_at, wall_at;
        auto run = [&](const RenderSettings& rs, bool move, std::vector<double>& clip, std::vector<double>& forward, std::vector<double>& frame, std::vector<double>& cpu, std::uint32_t& worst_at, std::uint32_t& recentres) -> bool {
            std::uint32_t settled = 0;
            move_camera(world, sc, sc.eye, sc.pitch, sc.yaw);
            if (!settle_clipmap(renderer, world, rs, 600, settled, error)) return false;
            std::vector<ecs::Entity> streamed;
            double worst = -1;
            // the graph reports a frame's GPU times frames_in_flight frames later: each frame's clipmap work waits for them here
            struct Work { std::uint32_t k; SceneClipmapStats stats; };
            std::map<std::uint64_t, Work> pending;
            const std::uint32_t flush = 2 * std::max(1u, dev->frames_in_flight()) + 1;
            for (std::uint32_t k = 0; k < frames + flush; ++k) {
                const float t = static_cast<float>(std::min(k, frames - 1)) / static_cast<float>(fps);
                const float dz = move ? -speed * t : 0.0f;
                move_camera(world, sc, {sc.eye.x + (cuts && k / kCutFrames % 2 == 1 ? 300.0f : 0.0f), sc.eye.y, sc.eye.z + (sc.yaw > 90 && sc.yaw < 270 ? dz : -dz)}, sc.pitch, sc.yaw);
                if (what == "stream" && k % 30 == 0 && k < frames) {
                    // a chunk of 64 boxes arrives 40 m ahead and the oldest leaves
                    const float zc = sc.eye.z + (sc.yaw > 90 && sc.yaw < 270 ? dz - 40 : 40 - dz);
                    const std::uint32_t cube = renderer.meshes().find("clipmap/cube");
                    for (int b = 0; b < 64; ++b) {
                        const ecs::TypeId extra[] = {ecs::type_id<MeshRenderer>()};
                        const ecs::Entity e = place(world, {static_cast<float>(b % 8) * 3 - 12, 1.5f, zc + static_cast<float>(b / 8) * 3}, {}, {2, 3, 2}, extra);
                        MeshRenderer* mr = world.get<MeshRenderer>(e);
                        mr->mesh.id = 590000 + k * 64 + static_cast<std::uint32_t>(b); mr->material.id = mr->mesh.id + 100000;
                        renderer.bind_mesh(mr->mesh.id, cube);
                        renderer.bind_material(mr->material.id, renderer.materials().find("clipmap/brick"));
                        streamed.push_back(e);
                    }
                    if (streamed.size() > 256) { for (std::size_t q = 0; q < 64; ++q) world.destroy(streamed[q]); streamed.erase(streamed.begin(), streamed.begin() + 64); }
                }
                world.advance_tick();
                // a still's light walk has ended: each measured frame owes it again, so the light passes are in the times
                if (what == "cost" && rs.gi_bounce != GiBounce::Off) if (SceneClipmap* lit = renderer.scene_clipmap()) lit->owe_light_walks();
                dev->begin_frame();
                graph.begin();
                const rg::TextureId id = graph.import_texture(target, r::ResourceState::Common, "clipmap-timing-target");
                renderer.render(world, graph, id, rs);
                graph.export_resource(id, r::ResourceState::Common);
                if (!graph.compile()) { error = "render graph did not compile"; dev->end_frame(); return false; }
                graph.execute();
                dev->end_frame();
                // one frame on the GPU at a time: a pass's time is its own, not a wait on the frame before
                dev->wait_idle();
                const SceneClipmap* c = renderer.scene_clipmap();
                if (k < frames) {
                    pending[graph.frame_data().frame] = Work{k, c != nullptr ? c->stats() : SceneClipmapStats{}};
                    if (c != nullptr) recentres += c->stats().recentred;
                }
                const rg::FrameData& fd = graph.frame_data();
                const auto it = pending.find(fd.timed_frame);
                if (fd.timed.empty() || it == pending.end()) continue;
                const Work w = it->second;
                pending.erase(pending.begin(), std::next(it));
                if (w.k < 4) continue;
                std::uint64_t cl = 0, fw = 0, all = 0, first = ~std::uint64_t{0}, last = 0;
                std::vector<std::pair<std::uint64_t, std::uint64_t>> clip_runs;
                for (const rg::PassTime& p : fd.timed) {
                    if (p.gpu_ns == 0) continue;
                    first = std::min(first, p.begin_ns);
                    last = std::max(last, p.begin_ns + p.gpu_ns);
                    if (p.name.starts_with("clipmap-")) clip_runs.emplace_back(p.begin_ns, p.begin_ns + p.gpu_ns);
                }
                std::sort(clip_runs.begin(), clip_runs.end());
                std::uint64_t wall = 0, reach_to = 0;
                for (const auto& [b0, e0] : clip_runs) {
                    const std::uint64_t from = std::max(b0, reach_to);
                    if (e0 > from) wall += e0 - from;
                    reach_to = std::max(reach_to, e0);
                }
                span_at[w.k] = last > first ? static_cast<double>(last - first) / 1e6 : 0.0;
                wall_at[w.k] = static_cast<double>(wall) / 1e6;
                Heavy hv{0, w.k, {}};
                for (const rg::PassTime& p : fd.timed) {
                    all += p.gpu_ns;
                    if (p.name.starts_with("forward")) fw += p.gpu_ns;
                    if (!p.name.starts_with("clipmap-")) continue;
                    cl += p.gpu_ns;
                    per_pass[p.name].push_back(static_cast<double>(p.gpu_ns) / 1e6);
                    const bool light_pass = p.name == "clipmap-direct" || p.name == "clipmap-gather" || p.name == "clipmap-keep" || p.name == "clipmap-bounce-filter";
                    const double units = p.name == "clipmap-distance" ? w.stats.voxels_distanced : p.name == "clipmap-reach" ? w.stats.cells_reached : p.name == "clipmap-trace" ? w.stats.cells_traced : p.name == "clipmap-scatter" ? w.stats.bricks_uploaded : light_pass ? w.stats.light_bricks : 0;
                    if (units > 0) {
                        std::array<double, 3>& u = per_unit[p.name];
                        u[0] += static_cast<double>(p.gpu_ns) / 1e6;
                        u[1] += units;
                        // past a dispatch's fixed 20 us, in frames with enough work to tell
                        if (units >= (p.name == "clipmap-scatter" || light_pass ? 4.0 : 256.0)) u[2] = std::max(u[2], (static_cast<double>(p.gpu_ns) / 1e3 - 20.0) / units);
                    }
                    char part[64];
                    std::snprintf(part, sizeof part, " %s %.3f (%.0f)", p.name.c_str() + 8, static_cast<double>(p.gpu_ns) / 1e6, units);
                    hv.passes += part;
                }
                hv.ms = static_cast<double>(wall) / 1e6;
                hv.passes += "; " + std::to_string(w.stats.dispatches) + " dispatches";
                heavy.push_back(std::move(hv));
                std::sort(heavy.begin(), heavy.end(), [](const Heavy& x, const Heavy& y) { return x.ms > y.ms; });
                if (heavy.size() > 3) heavy.pop_back();
                clip.push_back(static_cast<double>(wall) / 1e6); clip_sum.push_back(static_cast<double>(cl) / 1e6); forward.push_back(static_cast<double>(fw) / 1e6); frame.push_back(static_cast<double>(all) / 1e6);
                cpu.push_back(static_cast<double>(w.stats.cpu_ns) / 1e6);
                if (cuts && w.k >= kCutFrames) {
                    const std::size_t first_of = w.k % kCutFrames == 0 ? 1 : 0;
                    cut_gpu[first_of].push_back(clip.back());
                    cut_cpu[first_of].push_back(cpu.back());
                }
                if (static_cast<double>(all) > worst) { worst = static_cast<double>(all); worst_at = w.k; }
            }
            dev->wait_idle();
            for (const ecs::Entity e : streamed) world.destroy(e);
            world.advance_tick();
            return true;
        };
        auto report = [&](const char* label, std::vector<double>& clip, std::vector<double>& forward, std::vector<double>& frame, std::vector<double>& cpu, std::uint32_t worst_at, std::uint32_t recentres) {
            std::printf("%s: clipmap GPU median %.4f p95 %.4f max %.4f ms; forward median %.4f ms; frame GPU median %.4f p95 %.4f max %.4f ms (frame %u); clipmap CPU median %.4f p95 %.4f max %.4f ms; %u recentres\n", label,
                        percentile(clip, 0.5), percentile(clip, 0.95), percentile(clip, 1.0), percentile(forward, 0.5), percentile(frame, 0.5), percentile(frame, 0.95), percentile(frame, 1.0), worst_at,
                        percentile(cpu, 0.5), percentile(cpu, 0.95), percentile(cpu, 1.0), recentres);
            // the clipmap GPU time above is the time any of its passes ran; the sum of their durations counts overlaps twice
            std::printf("  clipmap passes summed: median %.4f p95 %.4f max %.4f ms\n", percentile(clip_sum, 0.5), percentile(clip_sum, 0.95), percentile(clip_sum, 1.0));
            clip_sum.clear();
            // each pass over the frames it ran in: how often, its median and its largest GPU time
            for (auto& [name, v] : per_pass) std::printf("  %s: %zu frames, median %.4f max %.4f ms\n", name.c_str(), v.size(), percentile(v, 0.5), percentile(v, 1.0));
            // the cost of one unit of work: a voxel's distance, a cell's reach or trace, a brick's scatter
            for (const auto& [name, u] : per_unit) std::printf("  %s: %.0f units, %.3f us a thousand units, the dearest frame %.1f ns a unit\n", name.c_str(), u[1], u[0] * 1e6 / u[1], u[2] * 1e3);
            for (const Heavy& hv : heavy) std::printf("  frame %u: clipmap %.3f ms:%s\n", hv.frame, hv.ms, hv.passes.c_str());
            heavy.clear();
            per_pass.clear();
            per_unit.clear();
        };
        std::vector<double> clip, forward, frame, cpu;
        std::uint32_t worst_at = 0, recentres = 0;
        // the frame's GPU span with the tier against the same path with the clipmap off
        auto against_off = [&]() -> bool {
            const std::map<std::uint32_t, double> with = span_at, ran = wall_at;
            RenderSettings off = s;
            off.scene_clipmap = SceneClipmapTier::Off;
            std::vector<double> c2, f2, fr2, cp2;
            std::uint32_t w2 = 0, r2 = 0;
            span_at.clear();
            if (!run(off, what != "cost" && !cuts, c2, f2, fr2, cp2, w2, r2)) return false;
            std::vector<double> delta;
            double worst = -1e9;
            std::uint32_t worst_k = 0;
            for (const auto& [k, v] : with) {
                const auto it = span_at.find(k);
                if (it == span_at.end()) continue;
                delta.push_back(v - it->second);
                if (v - it->second > worst) { worst = v - it->second; worst_k = k; }
            }
            per_pass.clear(); per_unit.clear(); heavy.clear(); clip_sum.clear();
            std::printf("  frame GPU span against the clipmap off on the same path: median %+.4f p95 %+.4f max %+.4f ms (frame %u, clipmap passes ran %.4f ms of it)\n", percentile(delta, 0.5), percentile(delta, 0.95), percentile(delta, 1.0), worst_k,
                        ran.contains(worst_k) ? ran.at(worst_k) : 0.0);
            return true;
        };
        if (what == "cost") {
            RenderSettings off = s;
            off.scene_clipmap = SceneClipmapTier::Off;
            if (!run(off, false, clip, forward, frame, cpu, worst_at, recentres)) { std::printf("clipmap: %s\n", error.c_str()); return 1; }
            report("off, still", clip, forward, frame, cpu, worst_at, recentres);
            clip.clear(); forward.clear(); frame.clear(); cpu.clear(); recentres = 0;
            if (!run(s, false, clip, forward, frame, cpu, worst_at, recentres)) { std::printf("clipmap: %s\n", error.c_str()); return 1; }
            report((std::string(scene_clipmap_tier_name(s.scene_clipmap)) + ", still").c_str(), clip, forward, frame, cpu, worst_at, recentres);
        } else {
            if (!run(s, !cuts, clip, forward, frame, cpu, worst_at, recentres)) { std::printf("clipmap: %s\n", error.c_str()); return 1; }
            char label[128];
            std::snprintf(label, sizeof label, "%s, %s at %.1f m/s, %u frames at %u fps", std::string(scene_clipmap_tier_name(s.scene_clipmap)).c_str(), std::string(what).c_str(), static_cast<double>(speed), frames, fps);
            if (cuts) std::snprintf(label, sizeof label, "%s, a cut every %u frames, %u frames", std::string(scene_clipmap_tier_name(s.scene_clipmap)).c_str(), kCutFrames, frames);
            report(label, clip, forward, frame, cpu, worst_at, recentres);
            for (std::size_t k = 0; cuts && k < 2; ++k)
                std::printf("  %s (%zu): clipmap GPU median %.4f max %.4f ms, CPU median %.4f max %.4f ms\n", k == 1 ? "the frame of a cut" : "the frames after it", cut_gpu[k].size(), percentile(cut_gpu[k], 0.5), percentile(cut_gpu[k], 1.0),
                            percentile(cut_cpu[k], 0.5), percentile(cut_cpu[k], 1.0));
            const SceneClipmap* c = renderer.scene_clipmap();
            if (c != nullptr) std::printf("at the end: %u bricks pending, %u tasks, %u static sources, GPU %.2f MiB, CPU %.2f MiB\n", c->stats().bricks_pending, c->stats().pending_tasks, c->stats().sources,
                                          static_cast<double>(c->stats().gpu_bytes) / 1048576.0, static_cast<double>(c->stats().cpu_bytes) / 1048576.0);
            if (!against_off()) { std::printf("clipmap: %s\n", error.c_str()); return 1; }
        }
        graph.release();
        dev->destroy(target);
        return 0;
    }
    std::printf("unknown subcommand %s\n", std::string(what).c_str());
    return 2;
}

// The closed room at 160x90: the floor inside sees no sky, the ground outside all of it, and tier off records no clipmap pass.
bool probe_scene_clipmap() {
    constexpr std::string_view kProbe = "scene-clipmap";
    r::DeviceDesc dd;
    dd.validation = true;
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    if (!dev) return probe_failed(kProbe, "no device");
    if (dev->capabilities().backend == r::Backend::Null) return true;
    Renderer renderer(*dev);
    std::string error;
    if (!renderer.init(error)) return probe_failed(kProbe, "renderer init: " + error);
    ecs::World world;
    ClipmapScene sc;
    if (!build_clipmap_scene(renderer, world, ClipmapSceneKind::ClosedRoom, sc, error)) return probe_failed(kProbe, "scene: " + error);
    const RenderSettings s = clipmap_settings(160, 90, SceneClipmapTier::Low);
    const float inside = probe_visibility(renderer, world, sc, s, 0, 0, error);
    const float outside = probe_visibility(renderer, world, sc, s, 2, 0, error);
    RenderSettings off = s;
    off.scene_clipmap = SceneClipmapTier::Off;
    std::vector<std::uint8_t> img;
    world.advance_tick();
    if (!renderer.render_to_image(world, off, img, error)) return probe_failed(kProbe, "frame with the clipmap off: " + error);
    if (!(inside >= 0 && inside < 0.01f && outside > 0.9f)) return probe_failed(kProbe, "sky visibility inside the room " + std::to_string(inside) + " (0 to 0.01 expected), outside " + std::to_string(outside) + " (above 0.9 expected) " + error);
    if (renderer.stats().scene_clipmap != SceneClipmapTier::Off || dev->frame_stats().compute_encoders != 0) return probe_failed(kProbe, "the frame with the clipmap off still ran it or " + std::to_string(dev->frame_stats().compute_encoders) + " compute encoders");
    return true;
}

}  // namespace

bool clipmap_wall_banding(Renderer& renderer, ecs::World& world, const ClipmapScene& sc, const RenderSettings& s, std::size_t wall, ClipmapBanding& out, std::string& error) {
    out = ClipmapBanding{};
    if (wall >= sc.walls.size()) { error = "no such wall"; return false; }
    const ClipmapWall& w = sc.walls[wall];
    // the wall's in-plane axes: v up unless the wall is a floor or ceiling
    const bool flat = std::fabs(w.normal[1]) > 0.5f;
    const std::array<float, 3> v_axis = flat ? std::array<float, 3>{0, 0, 1} : std::array<float, 3>{0, 1, 0};
    const std::array<float, 3> u_axis = {v_axis[1] * w.normal[2] - v_axis[2] * w.normal[1], v_axis[2] * w.normal[0] - v_axis[0] * w.normal[2], v_axis[0] * w.normal[1] - v_axis[1] * w.normal[0]};
    const schema::Vec3 eye{w.centre[0] + w.normal[0] * 2.4f, w.centre[1] + w.normal[1] * 2.4f, w.centre[2] + w.normal[2] * 2.4f};
    const float yaw = core::detmath::atan2f(w.normal[0], w.normal[2]) * 57.29578f, pitch = -core::detmath::asinf(std::clamp(w.normal[1], -1.0f, 1.0f)) * 57.29578f;
    move_camera(world, sc, eye, pitch, yaw);
    std::uint32_t frames = 0;
    if (!settle_clipmap(renderer, world, s, 600, frames, error)) return false;
    std::vector<float> px;
    if (!render_view(renderer, world, sc, s, 15, px, error)) return false;
    std::uint32_t x0 = s.width, y0 = s.height, x1 = 0, y1 = 0;
    for (int k = 0; k < 4; ++k) {
        const float su = (k & 1) ? w.half_u : -w.half_u, sv = (k & 2) ? w.half_v : -w.half_v;
        const std::array<float, 6> p = {w.centre[0] + u_axis[0] * su + v_axis[0] * sv, w.centre[1] + u_axis[1] * su + v_axis[1] * sv, w.centre[2] + u_axis[2] * su + v_axis[2] * sv, w.normal[0], w.normal[1], w.normal[2]};
        std::uint32_t x = 0, y = 0;
        if (!project(world, sc, s.width, s.height, p, x, y)) { error = "the wall does not fit the view"; return false; }
        x0 = std::min(x0, x); x1 = std::max(x1, x); y0 = std::min(y0, y); y1 = std::max(y1, y);
    }
    if (x1 < x0 + 8 || y1 < y0 + 8) { error = "the wall covers too few pixels"; return false; }
    x0 += 2; y0 += 2; x1 -= 2; y1 -= 2;
    // the ripple: each pixel against the wall blurred over 30 cm (two box passes each way), away from the edges
    const std::uint32_t vw = x1 - x0 + 1, vh = y1 - y0 + 1;
    const double ppm = static_cast<double>(vw) / (2.0 * static_cast<double>(w.half_u));
    const auto r = static_cast<std::int32_t>(std::max(2.0, std::round(0.3 * ppm)));
    if (vw <= static_cast<std::uint32_t>(4 * r + 8) || vh <= static_cast<std::uint32_t>(4 * r + 8)) { error = "the wall covers too few pixels for the blur"; return false; }
    const auto box = [&](const std::vector<double>& in, std::vector<double>& outv, bool horizontal) {
        const std::int32_t len = static_cast<std::int32_t>(horizontal ? vw : vh), lines = static_cast<std::int32_t>(horizontal ? vh : vw);
        for (std::int32_t line = 0; line < lines; ++line) for (std::int32_t i = 0; i < len; ++i) {
            double acc = 0;
            std::int32_t cnt = 0;
            for (std::int32_t k = std::max(0, i - r); k <= std::min(len - 1, i + r); ++k) {
                acc += horizontal ? in[static_cast<std::size_t>(line) * vw + static_cast<std::size_t>(k)] : in[static_cast<std::size_t>(k) * vw + static_cast<std::size_t>(line)];
                ++cnt;
            }
            (horizontal ? outv[static_cast<std::size_t>(line) * vw + static_cast<std::size_t>(i)] : outv[static_cast<std::size_t>(i) * vw + static_cast<std::size_t>(line)]) = acc / cnt;
        }
    };
    // mean, rms and largest residual of the visibility against its blur, over the pixels at least two radii from the edges
    struct Ripple { double mean = 0, rms = 0, worst = 0; std::uint32_t n = 0; };
    const auto ripple = [&](const std::vector<double>& value) {
        std::vector<double> blur = value, tmp(value.size());
        for (int pass = 0; pass < 2; ++pass) { box(blur, tmp, true); box(tmp, blur, false); }
        Ripple out_r;
        double sum = 0, sq = 0;
        for (std::uint32_t y = static_cast<std::uint32_t>(2 * r); y + static_cast<std::uint32_t>(2 * r) < vh; ++y) for (std::uint32_t x = static_cast<std::uint32_t>(2 * r); x + static_cast<std::uint32_t>(2 * r) < vw; ++x) {
            const std::size_t i = static_cast<std::size_t>(y) * vw + x;
            const double d = value[i] - blur[i];
            sum += value[i];
            sq += d * d;
            out_r.worst = std::max(out_r.worst, std::fabs(d));
            ++out_r.n;
        }
        out_r.mean = out_r.n > 0 ? sum / out_r.n : 0;
        out_r.rms = out_r.n > 0 ? std::sqrt(sq / out_r.n) : 0;
        return out_r;
    };
    std::vector<double> value(static_cast<std::size_t>(vw) * vh);
    for (std::uint32_t y = 0; y < vh; ++y) for (std::uint32_t x = 0; x < vw; ++x) value[static_cast<std::size_t>(y) * vw + x] = static_cast<double>(px[(static_cast<std::size_t>(y + y0) * s.width + x + x0) * 4]);
    const Ripple vis = ripple(value);
    const std::uint32_t n = vis.n;
    const double mean = vis.mean;
    out.view_width = vw;
    out.view_height = vh;
    out.view.assign(static_cast<std::size_t>(out.view_width) * out.view_height * 4, 255);
    for (std::uint32_t y = y0; y <= y1; ++y) for (std::uint32_t x = x0; x <= x1; ++x) {
        const double v = static_cast<double>(px[(static_cast<std::size_t>(y) * s.width + x) * 4]);
        const double g = mean > 0 && v > 0 ? (std::log2(v / mean) + 6.0) / 8.0 : 0.0;  // 64 times below the mean is black, 4 times above white
        const auto b = static_cast<std::uint8_t>(std::clamp(g, 0.0, 1.0) * 255.0 + 0.5);
        std::uint8_t* d = &out.view[(static_cast<std::size_t>(y - y0) * out.view_width + (x - x0)) * 4];
        d[0] = d[1] = d[2] = b;
    }
    out.pixels = n;
    out.mean = static_cast<float>(mean);
    out.rms = mean > 0 ? static_cast<float>(vis.rms / mean) : 0.0f;
    out.worst = mean > 0 ? static_cast<float>(vis.worst / mean) : 0.0f;
    return true;
}

bool clipmap_flash(Renderer& renderer, ecs::World& world, const ClipmapScene& sc, const RenderSettings& s, float speed, std::uint32_t frames, std::uint32_t fps, bool stills, ClipmapFlash& out,
                   std::string& error) {
    out = ClipmapFlash{};
    std::uint32_t settled = 0;
    move_camera(world, sc, sc.eye, sc.pitch, sc.yaw);
    if (!settle_clipmap(renderer, world, s, 600, settled, error)) return false;
    std::vector<double> mean, local;
    std::vector<std::uint32_t> recentre_frames;
    std::vector<std::vector<float>> prev;
    const std::uint32_t offsets[] = {0, 1, 2, 3, 6, 12, 24};
    const std::uint32_t coarsest = renderer.scene_clipmap() != nullptr ? renderer.scene_clipmap()->stats().levels - 1 : 0;
    for (std::uint32_t k = 0; k < frames; ++k) {
        const float t = static_cast<float>(k) / static_cast<float>(fps), dz = -speed * t;
        move_camera(world, sc, {sc.eye.x, sc.eye.y, sc.eye.z + (sc.yaw > 90 && sc.yaw < 270 ? dz : -dz)}, sc.pitch, sc.yaw);
        const SceneClipmap* before = renderer.scene_clipmap();
        const std::array<std::int32_t, 6> was = before != nullptr ? before->stats().valid[coarsest] : std::array<std::int32_t, 6>{};
        std::vector<float> vis, lit;
        if (!render_view(renderer, world, sc, s, 15, vis, error)) return false;
        const SceneClipmap* c = renderer.scene_clipmap();
        if (c != nullptr && c->stats().recentred > 0) recentre_frames.push_back(k);
        // the coarsest level's move is the one no coarser level covers: the stills follow its first
        if (c != nullptr && out.first_coarse < 0 && k > 0 && c->stats().valid[coarsest] != was) out.first_coarse = static_cast<std::int32_t>(k);
        const bool capture = stills && ((out.first_coarse < 0 && k + 1 == frames) ||
                                        (out.first_coarse >= 0 && std::find(std::begin(offsets), std::end(offsets), k - static_cast<std::uint32_t>(out.first_coarse)) != std::end(offsets)));
        if (capture || (stills && out.first_coarse < 0)) { if (!render_view(renderer, world, sc, s, 0, lit, error)) return false; }
        if (stills && out.first_coarse < 0) { out.stills.assign(1, lit); out.still_at.assign(1, k); }  // the frame before
        else if (capture) { out.stills.push_back(lit); out.still_at.push_back(k); }
        double m = 0;
        for (std::size_t i = 0; i < vis.size(); i += 4) m += static_cast<double>(vis[i]);
        mean.push_back(m / static_cast<double>(vis.size() / 4));
        prev.push_back(std::move(vis));
        if (prev.size() == 3) {
            double d = 0;
            for (std::size_t i = 0; i < prev[0].size(); i += 4) d += std::fabs(static_cast<double>(prev[1][i]) - 0.5 * (static_cast<double>(prev[0][i]) + static_cast<double>(prev[2][i])));
            local.push_back(d / static_cast<double>(prev[0].size() / 4));
            prev.erase(prev.begin());
        }
    }
    double avg = 0;
    for (const double m : mean) avg += m;
    avg /= static_cast<double>(std::max<std::size_t>(mean.size(), 1));
    const double norm = std::max(avg, 1e-9);
    for (std::size_t k = 1; k + 1 < mean.size(); ++k) {
        const double sd = std::fabs(mean[k] - 0.5 * (mean[k - 1] + mean[k + 1])) / norm, lo = local[k - 1] / norm;
        const double up = mean[k] - mean[k - 1], down = mean[k] - mean[k + 1];
        const double spike = (up > 0) == (down > 0) ? std::min(std::fabs(up), std::fabs(down)) / norm : 0.0;
        if (spike > static_cast<double>(out.spike)) { out.spike = static_cast<float>(spike); out.spike_at = static_cast<std::uint32_t>(k); }
        bool near = false;
        for (const std::uint32_t r : recentre_frames) near = near || (k + 2 >= r && k <= r + 30);
        if (near) {
            if (sd > static_cast<double>(out.near_jump)) { out.near_jump = static_cast<float>(sd); out.near_jump_at = static_cast<std::uint32_t>(k); }
            out.near_pixels = std::max(out.near_pixels, static_cast<float>(lo));
        } else {
            out.far_jump = std::max(out.far_jump, static_cast<float>(sd));
            out.far_pixels = std::max(out.far_pixels, static_cast<float>(lo));
        }
    }
    out.mean = static_cast<float>(avg);
    out.recentres = static_cast<std::uint32_t>(recentre_frames.size());
    return true;
}
}  // namespace jage::renderer

JAGE_COMMAND("clipmap", "renderer", "the scene clipmap's acceptance scenes (a closed room, a room with a window, a slab over the ground, rooms with walls of 2 to 25 cm, a street): sky visibility at named points and per level, the determinism digest, memory, sheets before and after, GPU and CPU time per frame for a still, walking, driving or flying camera, while chunks stream and for a camera that cuts to another place and back, the frame of a cut beside those after it, the banding on the window room's walls, the visibility's jumps across recentres; --bounce vertex or pixel lights the cells (direct light, the bounce gather and its filter) and cost then times the three light passes; measure with --bounce pixel prints the bounce inside each closed room against the cells outside; measure of a GI scene (including cliff, a plain and its cave) prints its CPU reference's indirect irradiance at its points and the cells' value there, for emissive the moving light response and p95 in every tier, and for lamp and door the cells' response to the event in every tier (the event set, its rounds, the frames to 90 percent with the boxes moving), sheet draws it; rays traces rays through the cells of any scene, the camera at their origin: one along --dir or --count of them cosine-distributed about it, each with its outcome, distance and radiance, and their mean", "measure|sheet|walk|cost|stream|cut|flash closed-room|window|overhang|thin-walls|street [--size WxH] [--tier off|low|medium|high] [--bounce off|vertex|pixel] [--profile <name>] [--frames N] [--fps N] [--speed walk|drive|fly|<m/s>] [--out <png>] | measure bleed|two-walls|box|box-white|furnace|emissive|lamp|door|doorway|doorway-dark|gi-thin-walls|gi-thin-walls-panel|fog|fog-off [--paths N] | sheet <gi-scene> --out <png> [--size WxH] [--tier off|low|medium|high] [--bounce off|vertex|pixel] | rays <scene|gi-scene> --from x,y,z --dir x,y,z [--count N] [--tier low|medium|high] [--bounce off|vertex|pixel]", &jage::renderer::cmd_clipmap, None,
             {.values = "size tier bounce profile frames fps speed paths from dir count", .paths = "out"});
JAGE_TEST_SCENE_PROBE("renderer/scene-clipmap", "renderer", &jage::renderer::probe_scene_clipmap);
