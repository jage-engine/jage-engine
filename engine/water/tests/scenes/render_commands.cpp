#include "jage/core/command_part.hpp"
// The water renderer's commands (manual 37, "Captures"): the stills of the acceptance scenes per weather and tier with their CPU and
// GPU cost, and the test-scene probe that draws the ocean.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/core/bench.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/core/profiler.hpp"
#include "jage/csg/body.hpp"
#include "jage/csg/render.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/bench.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/quality.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/renderer/scene_clipmap.hpp"
#include "jage/rendergraph/graph.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/transform.hpp"
#include "jage/core/saturate.hpp"
#include "jage/core/probes.hpp"
#include "jage/renderer/runtime_material.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/spline/render.hpp"
#include "jage/spline/spline.hpp"
#include "jage/water/capture.hpp"
#include "jage/weather/render.hpp"
#include "jage/weather/weather.hpp"
#include "dry_capture.hpp"
#include "fall_capture.hpp"
#include "wake_render.hpp"

namespace jage::water {
namespace {
namespace rn = renderer;
namespace r = rhi;
namespace rg = rendergraph;
using core::json::Array;
using core::json::Object;
using core::json::Value;

constexpr const char* kWeatherNames[3] = {"calm", "medium", "rough"};
constexpr const char* kSceneNames[3] = {"open-sea", "canal-city", "coast"};
constexpr std::uint32_t kSceneHz = 30;
// the stills' cameras: the open sea from south-west of the tower (the dock and the boat's route in view), the city canal from its
// upstream quay along the crates' way, the beach from offshore
constexpr const char* kLensNames[4] = {"air", "surface", "under", "dry-volume"};
constexpr Vec3 kCameraAt[3] = {{-62, 9, -78}, {-118, 9, -24}, {196, 60, -104}};
constexpr Vec3 kCameraLook[3] = {{4, 1, 6}, {-40, 0, 6}, {110, 50, -40}};

schema::Quat look_rotation(Vec3 forward) {
    // the rotation taking -z (where cameras and lights look) to `forward`: yaw, then pitch, no roll
    const float len = std::sqrt(forward.x * forward.x + forward.y * forward.y + forward.z * forward.z);
    const Vec3 f{forward.x / len, forward.y / len, forward.z / len};
    const float yaw = std::atan2(-f.x, -f.z), pitch = std::asin(std::clamp(f.y, -1.0f, 1.0f));
    const float cy = std::cos(yaw / 2), sy = std::sin(yaw / 2), cp = std::cos(pitch / 2), sp = std::sin(pitch / 2);
    return {cy * sp, sy * cp, -sy * sp, cy * cp};
}

// what the stills need beside the scene: the camera, the sun (the sky's, posed from the weather's frame), an ambient environment
void stage(ecs::World& w, AcceptanceScene scene, std::uint32_t steps) {
    rn::link_renderer_components();
    const auto si = static_cast<std::size_t>(scene);
    const ecs::TypeId cam_types[] = {ecs::type_id<scene::Transform>(), ecs::type_id<rn::Camera>()};
    const ecs::Entity cam = w.create(cam_types);
    w.get<scene::Transform>(cam)->position = kCameraAt[si];
    w.get<scene::Transform>(cam)->rotation = look_rotation({kCameraLook[si].x - kCameraAt[si].x, kCameraLook[si].y - kCameraAt[si].y, kCameraLook[si].z - kCameraAt[si].z});
    rn::Camera& c = *w.get<rn::Camera>(cam);
    c.fov = 50;
    c.far_plane = 6000;
    c.near_plane = 0.3f;
    c.main = true;
    c.clear_color = {0.45f, 0.58f, 0.72f, 1};
    const double seconds = static_cast<double>(steps) / kSceneHz;
    // the stills' camera meters, as a player's does: a still includes its first metering (manual 15)
    c.exposure_mode = rn::ExposureMode::Auto;
    ecs::Entity sky_entity{};
    (void)weather::find_sky(w, &sky_entity);
    const weather::Frame fr = weather::frame(w, steps, kSceneHz, seconds);
    const ecs::TypeId light_types[] = {ecs::type_id<scene::Transform>(), ecs::type_id<rn::Light>()};
    const ecs::Entity sun = w.create(light_types);
    w.get<scene::Transform>(sun)->rotation = look_rotation({-fr.sun.x, -fr.sun.y, -fr.sun.z});
    rn::Light& l = *w.get<rn::Light>(sun);
    l.kind = rn::LightKind::Directional;
    const float peak = std::max({fr.sun_color.x, fr.sun_color.y, fr.sun_color.z, 1e-4f});
    rn::set_reference_intensity(l, peak);
    l.color = {fr.sun_color.x / peak, fr.sun_color.y / peak, fr.sun_color.z / peak, 1};
    l.shadows = true;
    if (sky_entity.valid()) w.get<weather::Sky>(sky_entity)->sun = schema::EntityRef{sun.id()};
    const ecs::TypeId env_types[] = {ecs::type_id<rn::Environment>()};
    const ecs::Entity env = w.create(env_types);
    rn::Environment& e = *w.get<rn::Environment>(env);
    e.sun = schema::EntityRef{sun.id()};
    e.ambient_mode = rn::AmbientMode::Trilight;
    const float lit = fr.weather ? fr.resolved.lighting : 1.0f;
    e.ambient_sky_color = {0.22f * lit, 0.30f * lit, 0.42f * lit, 1};
    e.ambient_equator_color = {0.16f * lit, 0.19f * lit, 0.22f * lit, 1};
    e.ambient_ground_color = {0.05f, 0.06f, 0.07f, 1};
    // the floating bodies: graybox shapes of their colliders riding with them (render only; the scene's physics has finished)
    std::vector<ecs::Entity> floating;
    {
        ecs::Query q(w, ecs::QueryDesc{{ecs::type_id<Buoyant>(), ecs::type_id<physics::Collider>(), ecs::type_id<scene::Transform>()}, {}, {}, {}, false});
        for (ecs::ChunkView& v : q.chunks())
            for (std::uint32_t r = 0; r < v.count; ++r) floating.push_back(v.entities()[r]);
    }
    for (const ecs::Entity f : floating) {
        const scene::Transform pose = *w.get_read<scene::Transform>(f);
        const physics::Collider col = *w.get_read<physics::Collider>(f);
        const ecs::TypeId shape_types[] = {ecs::type_id<scene::Transform>(), ecs::type_id<csg::CsgBody>()};
        const ecs::Entity he = w.create(shape_types);
        *w.get<scene::Transform>(he) = pose;
        csg::CsgBody& body = *w.get<csg::CsgBody>(he);
        body.source.kind = col.shape == physics::ShapeKind::Sphere ? csg::CsgShapeKind::Sphere : csg::CsgShapeKind::Box;
        body.source.size = col.size;
    }
    csg::update(w, true);
}

// the lights' cost: a grid of unshadowed Point lights over the camera's target, four to a row, each reaching the near sea
void add_lights(ecs::World& w, AcceptanceScene where, std::uint32_t n) {
    const Vec3 look = kCameraLook[static_cast<std::size_t>(where)];
    const ecs::TypeId types[] = {ecs::type_id<scene::Transform>(), ecs::type_id<rn::Light>()};
    for (std::uint32_t i = 0; i < n; ++i) {
        const ecs::Entity e = w.create(types);
        w.get<scene::Transform>(e)->position = {look.x + (static_cast<float>(i % 4) - 1.5f) * 12, look.y + 6, look.z + (static_cast<float>(i / 4) - 1.5f) * 12};
        rn::Light& l = *w.get<rn::Light>(e);
        l.kind = rn::LightKind::Point;
        l.color = {1, 0.85f, 0.6f, 1};
        rn::set_reference_intensity(l, 40);
        l.range = 150;
        l.shadows = false;
    }
}

// the coast's ground as a drawn mesh (sand to grass by height) where the heightfield collider lies
struct Ground { std::uint64_t mesh = 0, material = 0; };
Ground draw_ground(rn::Renderer& rnd, ecs::World& w, const CoastGround& g) {
    Ground out;
    out.mesh = rnd.create_mesh("coast");
    rn::DynamicMesh* dm = rnd.dynamic_mesh(out.mesh);
    if (dm == nullptr) return out;
    const std::uint32_t n = g.samples;
    const float half = static_cast<float>(n - 1) * g.spacing * 0.5f;
    std::vector<schema::Vec3> p, nn;
    std::vector<schema::Vec2> uv;
    std::vector<schema::Vec4> t;
    std::vector<std::uint32_t> idx;
    auto h = [&](std::uint32_t x, std::uint32_t z) { return g.heights[std::size_t{std::min(z, n - 1)} * n + std::min(x, n - 1)]; };
    for (std::uint32_t z = 0; z < n; ++z)
        for (std::uint32_t x = 0; x < n; ++x) {
            p.push_back({static_cast<float>(x) * g.spacing - half, h(x, z), static_cast<float>(z) * g.spacing - half});
            const float dx = h(x + 1, z) - h(x > 0 ? x - 1 : 0, z), dz = h(x, z + 1) - h(x, z > 0 ? z - 1 : 0);
            const float len = std::sqrt(dx * dx + dz * dz + 4 * g.spacing * g.spacing);
            nn.push_back({-dx / len, 2 * g.spacing / len, -dz / len});
            uv.push_back({static_cast<float>(x) / 8.0f, static_cast<float>(z) / 8.0f});
            t.push_back({1, 0, 0, 1});
        }
    for (std::uint32_t z = 0; z + 1 < n; ++z)
        for (std::uint32_t x = 0; x + 1 < n; ++x) {
            const std::uint32_t a = z * n + x, b = a + n;
            idx.insert(idx.end(), {a, b, a + 1, a + 1, b, b + 1});
        }
    dm->clear();
    (void)dm->set_index_format(rn::IndexFormat::UInt32);
    (void)dm->set_positions(p);
    (void)dm->set_normals(nn);
    (void)dm->set_tangents(t);
    (void)dm->set_uvs(0, uv);
    dm->set_submesh_count(1);
    (void)dm->set_indices(idx, 0);
    rn::RuntimeMaterial m("Lit");
    (void)m.set_color("_BaseColor", {0.52f, 0.47f, 0.36f, 1});
    (void)m.set_float("_Smoothness", 0.15f);
    out.material = rnd.create_material("coast-ground", m);
    const ecs::TypeId types[] = {ecs::type_id<scene::Transform>(), ecs::type_id<rn::MeshRenderer>()};
    const ecs::Entity e = w.create(types);
    rn::MeshRenderer& mr = *w.get<rn::MeshRenderer>(e);
    mr.mesh.id = rn::Renderer::submesh_id(out.mesh, 0);
    mr.material.id = out.material;
    return out;
}

// the capture's look overrides on the ocean and every lake and river
void look(ecs::World& w, const CaptureOptions& o) {
    auto apply = [&](auto& x) {
        if (o.foam >= 0) x.foam = o.foam;
        if (o.roughness >= 0) x.roughness = o.roughness;
        if (o.clarity >= 0) x.clarity = o.clarity;
        if (o.deep) x.deep_color = o.deep_color;
        if (o.caustics >= 0) x.caustics = o.caustics;
        if (o.shafts >= 0) x.shafts = o.shafts;
        if (o.distortion >= 0) x.underwater_distortion = o.distortion;
        // the coast draws its surf unless an override says otherwise
        const bool coast = o.scene == AcceptanceScene::Coast;
        const float given[10] = {o.surf_height, o.surf_wavelength, o.surf_speed, o.surf_band, o.surf_reach, o.surf_foam, o.surf_variation, o.surf_breakup, o.surf_channels, o.surf_drying};
        float* field[10] = {&x.surf_height, &x.surf_wavelength, &x.surf_speed, &x.surf_band, &x.surf_reach, &x.surf_foam, &x.surf_variation, &x.surf_breakup, &x.surf_channels, &x.surf_drying};
        for (std::size_t k = 0; k < 10; ++k) {
            if (given[k] >= 0) *field[k] = given[k];
            else if (coast && k < 6) *field[k] = kCoastSurf[k];
        }
    };
    if (o.clear_hour >= 0) {
        ecs::Query wx(w, ecs::QueryDesc{{ecs::type_id<weather::Weather>()}, {}, {}, {}, false});
        for (ecs::ChunkView& v : wx.chunks()) for (weather::Weather& x : v.get<weather::Weather>()) x.preset = x.target = weather::WeatherPreset::Clear;
        ecs::Query sky(w, ecs::QueryDesc{{ecs::type_id<weather::Sky>()}, {}, {}, {}, false});
        for (ecs::ChunkView& v : sky.chunks()) for (weather::Sky& x : v.get<weather::Sky>()) x.time_of_day = o.clear_hour;
    }
    ecs::Query oq(w, ecs::QueryDesc{{ecs::type_id<Ocean>()}, {}, {}, {}, false});
    for (ecs::ChunkView& v : oq.chunks()) for (Ocean& x : v.get<Ocean>()) apply(x);
    ecs::Query wq(w, ecs::QueryDesc{{ecs::type_id<Water>()}, {}, {}, {}, false});
    for (ecs::ChunkView& v : wq.chunks()) for (Water& x : v.get<Water>()) apply(x);
}

// the coast's surf on a Lake over the whole tile at the sea level in place of the Ocean, which goes with its surf
void surf_on_lake(ecs::World& w) {
    ecs::Query oq(w, ecs::QueryDesc{{ecs::type_id<Ocean>(), ecs::type_id<scene::Transform>()}, {}, {}, {}, false});
    std::vector<ecs::Entity> oceans;
    float level = 0;
    Ocean surf;
    for (ecs::ChunkView& v : oq.chunks())
        for (std::uint32_t r = 0; r < v.count; ++r) { oceans.push_back(v.entities()[r]); level = v.get_read<scene::Transform>()[r].position.y; surf = v.get_read<Ocean>()[r]; }
    for (const ecs::Entity e : oceans) w.remove(e, ecs::type_id<Ocean>());
    const ecs::Entity lake = w.create<scene::Transform, Water>();
    w.get<scene::Transform>(lake)->position = {0, level - 1, 0};
    Water& wa = *w.get<Water>(lake);
    wa.kind = WaterKind::Lake;
    wa.size = {1200, 2, 1200};
    wa.surf_height = surf.surf_height; wa.surf_wavelength = surf.surf_wavelength; wa.surf_speed = surf.surf_speed;
    wa.surf_band = surf.surf_band; wa.surf_reach = surf.surf_reach; wa.surf_foam = surf.surf_foam;
    wa.surf_variation = surf.surf_variation; wa.surf_breakup = surf.surf_breakup; wa.surf_channels = surf.surf_channels; wa.surf_drying = surf.surf_drying;
    wa.caustics = surf.caustics; wa.shafts = surf.shafts; wa.underwater_distortion = surf.underwater_distortion;
}

rn::RenderSettings settings_of(std::uint32_t width, std::uint32_t height, double seconds) {
    rn::RenderSettings s;
    s.width = width;
    s.height = height;
    s.msaa = 4;
    s.shadow_distance = 160;
    s.time_seconds = seconds;
    s.post = false;
    return s;
}

// the cost of a zone's sea: a weather zone of its own wind 400 m wide from 20 m right of the camera (the k-th 450 m further right),
// 4 km along its view, blending over 60 m, otherwise the world's weather
void add_edge_zone(ecs::World& w, AcceptanceScene where, float wind, std::size_t k) {
    const weather::Weather* world = weather::find_weather(w);
    if (world == nullptr) return;
    const Vec3 at = kCameraAt[static_cast<std::size_t>(where)], look = kCameraLook[static_cast<std::size_t>(where)];
    const float fx = look.x - at.x, fz = look.z - at.z, len = std::sqrt(fx * fx + fz * fz);
    const Vec3 forward{fx / len, 0, fz / len}, right{-forward.z, 0, forward.x};
    const weather::ResolvedWeather base = weather::preset_weather(world->preset, *world);
    const ecs::Entity e = w.create<scene::Transform, weather::WeatherZone>();
    scene::Transform& t = *w.get<scene::Transform>(e);
    const float aside = 220.0f + 450.0f * static_cast<float>(k);
    t.position = {at.x + right.x * aside + forward.x * 1500, 0, at.z + right.z * aside + forward.z * 1500};
    const float yaw = std::atan2(-right.z, right.x);
    t.rotation = {0, std::sin(yaw / 2), 0, std::cos(yaw / 2)};
    weather::WeatherZone& z = *w.get<weather::WeatherZone>(e);
    z.size = {400, 400, 4000};
    z.blend = 60;
    z.preset = weather::WeatherPreset::Custom;
    z.wind_speed = wind;
    z.wind_direction = base.wind_direction;
    z.gustiness = base.gustiness;
    z.cloud_coverage = base.cloud_coverage;
    z.cloud_density = base.cloud_density;
    z.rain = base.rain;
    z.fog_density = base.fog_density;
    z.cirrus = base.cirrus;
}

// The medians of a frame's cost over `frames` frames through one graph: the CPU's recording, the GPU's frame and passes (manual 37,
// "Flow fields" on what they measure); `serial`: each frame waits for the GPU, `wall_ms` and `wall_least_ms` from recording to its end
struct FrameCost { double cpu_ms = 0, gpu_ms = 0, water_gpu_ms = 0, shading_gpu_ms = 0, zone_gpu_ms = 0, wall_ms = 0, wall_least_ms = 0, prepass_gpu_ms = 0, reflection_gpu_ms = 0, wake_gpu_ms = 0; std::vector<PassCost> passes; };
FrameCost frame_cost(r::Device& dev, rn::Renderer& rnd, ecs::World& w, const rn::RenderSettings& s, std::uint32_t frames, std::string& error, bool serial = false) {
    FrameCost out;
    r::TextureDesc td;
    td.width = s.width;
    td.height = s.height;
    td.format = r::Format::RGBA16Float;
    td.usage = r::TextureUsage::CopyDest | r::TextureUsage::CopySource;
    td.name = "ocean-capture-target";
    const r::TextureHandle target = dev.create_texture(td);
    rg::Graph graph(dev);
    graph.set_gpu_timing(rg::GpuTiming::On);
    std::vector<double> cpu, all, water, shading, zone, wall, prepass, reflection, wake;
    std::vector<std::pair<std::string, std::vector<double>>> named;
    for (std::uint32_t f = 0; f < frames; ++f) {
        const std::int64_t t0 = platform::monotonic_ns();
        dev.begin_frame();
        graph.begin();
        const rg::TextureId id = graph.import_texture(target, r::ResourceState::Common, "ocean-capture-target");
        rnd.render(w, graph, id, s);
        graph.export_resource(id, r::ResourceState::Common);
        if (!graph.compile()) { error = "render graph did not compile"; break; }
        graph.execute();
        dev.end_frame();
        cpu.push_back(static_cast<double>(platform::monotonic_ns() - t0) / 1e6);
        if (serial) {
            dev.wait_idle();
            wall.push_back(static_cast<double>(platform::monotonic_ns() - t0) / 1e6);
        }
        std::uint64_t a = 0, wn = 0, sn = 0, zn = 0, pn = 0, rn_ = 0, kn = 0;
        const std::size_t timed = all.size();
        for (const rg::PassStats& p : graph.frame_data().passes) {
            a += p.gpu_ns;
            if (p.gpu_ns > 0) {
                auto at = std::find_if(named.begin(), named.end(), [&](const auto& e) { return e.first == p.name; });
                if (at == named.end()) at = named.insert(named.end(), {p.name, {}});
                at->second.resize(timed + 1, 0.0);
                at->second[timed] += static_cast<double>(p.gpu_ns) / 1e6;
            }
            if (p.name.starts_with("water-depth")) pn += p.gpu_ns;
            if (p.name == "water-reflection") rn_ += p.gpu_ns;
            if (p.name.starts_with("water-wake")) kn += p.gpu_ns;
            if (p.name.starts_with("water-")) wn += p.gpu_ns;
            if (p.name.starts_with("water-zone-")) zn += p.gpu_ns;
            if (p.name == "forward-transparent") sn += p.gpu_ns;
        }
        if (a > 0) {
            all.push_back(static_cast<double>(a) / 1e6); water.push_back(static_cast<double>(wn) / 1e6); shading.push_back(static_cast<double>(sn) / 1e6); zone.push_back(static_cast<double>(zn) / 1e6);
            prepass.push_back(static_cast<double>(pn) / 1e6); reflection.push_back(static_cast<double>(rn_) / 1e6); wake.push_back(static_cast<double>(kn) / 1e6);
        }
    }
    dev.wait_idle();
    auto median = [](std::vector<double> v) { if (v.empty()) return 0.0; std::nth_element(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(v.size() / 2), v.end()); return v[v.size() / 2]; };
    out.cpu_ms = median(cpu);
    out.gpu_ms = median(all);
    out.water_gpu_ms = median(water);
    out.shading_gpu_ms = median(shading);
    out.zone_gpu_ms = median(zone);
    out.prepass_gpu_ms = median(prepass);
    out.reflection_gpu_ms = median(reflection);
    out.wake_gpu_ms = median(wake);
    for (auto& [name, ms] : named) {
        ms.resize(all.size(), 0.0);
        std::sort(ms.begin(), ms.end());
        const auto at = [&](double share) { return ms.empty() ? 0.0 : ms[std::min(ms.size() - 1, core::saturate_cast<std::size_t>(share * static_cast<double>(ms.size())))]; };
        out.passes.push_back({name, at(0.5), at(0.1), at(0.9)});
    }
    out.wall_ms = median(wall);
    out.wall_least_ms = wall.empty() ? 0.0 : *std::min_element(wall.begin(), wall.end());
    graph.release();
    dev.destroy(target);
    return out;
}

// one staging sequence for captures, quality scenes and the bench scene
Ground stage_acceptance(rn::Renderer& rnd, ecs::World& world, AcceptanceScene scene, OceanTier tier, std::uint32_t steps, const CaptureOptions* capture, const CoastGround* coast) {
    if (tier != OceanTier::Auto) {
        for (const ecs::Entity e : {ocean_at(world, steps, kSceneHz, false).entity})
            if (Ocean* oc = world.get<Ocean>(e)) oc->tier = tier;
    }
    if (capture != nullptr) look(world, *capture);
    stage(world, scene, steps);
    if (capture != nullptr) {
        add_lights(world, scene, capture->lights);
        for (std::size_t k = 0; k < capture->zone_winds.size(); ++k) add_edge_zone(world, scene, capture->zone_winds[k], k);
    }
    if (capture != nullptr && capture->surf_time >= 0) set_surface_time(world, capture->surf_time);
    if (capture != nullptr && capture->surf_lake && scene == AcceptanceScene::Coast) surf_on_lake(world);
    if (capture != nullptr && capture->view) {
        ecs::Query cq(world, ecs::QueryDesc{{ecs::type_id<rn::Camera>(), ecs::type_id<scene::Transform>()}, {}, {}, {}, false});
        std::vector<ecs::Entity> cams;
        for (ecs::ChunkView& v : cq.chunks())
            for (std::uint32_t r = 0; r < v.count; ++r) cams.push_back(v.entities()[r]);
        for (const ecs::Entity e : cams) {
            scene::Transform& t = *world.get<scene::Transform>(e);
            t.position = {capture->eye[0], capture->eye[1], capture->eye[2]};
            t.rotation = look_rotation({capture->target[0] - capture->eye[0], capture->target[1] - capture->eye[1], capture->target[2] - capture->eye[2]});
        }
    }
    Ground ground;
    if (scene == AcceptanceScene::Coast && coast != nullptr) ground = draw_ground(rnd, world, *coast);
    csg::sync_render(rnd, world);
    spline::sync_render(rnd, world);
    scene::TransformSystem transforms;
    (void)transforms.update(world);
    return ground;
}

// one staged open-sea world for captures, quality scenes and the bench scene
struct OpenSeaStage {
    OceanTier tier = OceanTier::Auto;
    std::uint32_t weather = 1;
    double seconds = 20.0;
    std::uint32_t width = 1280, height = 720;
    const CaptureOptions* capture = nullptr;
};
using OpenSeaVisit = std::function<bool(ecs::World& world, rn::RenderSettings& settings, std::uint32_t steps)>;

bool stage_open_sea(rn::Renderer& rnd, const OpenSeaStage& spec, const OpenSeaVisit& visit, std::string& error) {
    const auto steps = core::saturate_cast<std::uint32_t>(std::round(spec.seconds * kSceneHz));
    ecs::World w;
    bool ok = false, ran = false;
    (void)simulate_open_sea(w, std::min(spec.weather, 2u), steps, kSceneHz, [&](ecs::World& world) {
        (void)stage_acceptance(rnd, world, AcceptanceScene::OpenSea, spec.tier, steps, spec.capture, nullptr);
        rn::RenderSettings s = settings_of(spec.width, spec.height, static_cast<double>(steps) / kSceneHz);
        ok = visit(world, s, steps);
        ran = true;
    });
    physics::release(w);
    csg::release(w);
    spline::release(w);
    if (!ran && error.empty()) error = "the open sea did not simulate";
    return ok && ran;
}

// renders the still and measures timing frames for an already-staged acceptance scene
bool shoot_staged_scene(r::Device& dev, rn::Renderer& rnd, ecs::World& w, const CaptureOptions& o, std::uint32_t weather, std::uint32_t steps, const rn::RenderSettings& s, std::vector<CaptureShot>& shots, std::string& error) {
    std::vector<std::uint8_t> pixels;
    CaptureShot shot;
    shot.weather = weather;
    const OceanBinding ob = ocean_at(w, steps, kSceneHz);
    shot.significant_wave_height = ob.sampler ? ob.sampler->significant_wave_height() : 0;
    // the staged entities got their LocalToWorld during staging; the render children the first frame makes (the water's runtime materials too) get theirs before the still
    scene::TransformSystem transforms;
    if (!rn::start_still(rnd, w, s, error)) return false;
    if (!rnd.render_to_image(w, s, pixels, error) || !past_early_frames(rnd, w, s, pixels, error)) return false;
    (void)transforms.update(w);
    // a metering camera's first metering and the weather's stop that follows it come before the clouds' history (manual 38, "Accumulation")
    if (rnd.stats().exposure_auto) for (std::uint32_t f = 0; f < dev.frames_in_flight() + 1u; ++f) if (!rnd.render_to_image(w, s, pixels, error)) return false;
    weather::reset_cloud_history(rnd);
    for (std::uint32_t f = 0; f < weather::kCloudConvergedFrames; ++f) if (!rnd.render_to_image(w, s, pixels, error)) return false;
    if (!o.out_dir.empty()) {
        assets::Image img;
        img.width = s.width;
        img.height = s.height;
        img.pixels = std::move(pixels);
        constexpr const char* kTiers[4] = {"auto", "low", "medium", "high"};
        const std::string weather_name = o.scene == AcceptanceScene::OpenSea ? kWeatherNames[std::min(weather, 2u)] : o.scene == AcceptanceScene::CanalCity ? "rain" : "overcast-to-rain";
        shot.path = platform::join(o.out_dir, std::string(kSceneNames[static_cast<std::size_t>(o.scene)]) + "-" + weather_name + "-" + kTiers[static_cast<std::size_t>(o.tier)] + (o.tag.empty() ? "" : "-" + o.tag) + ".png");
        if (!platform::write_file(shot.path, assets::encode_png(img))) { error = "cannot write " + shot.path; return false; }
    }
    // the cost: frames through one graph so the GPU timestamps of earlier frames resolve
    if (o.timing_frames > 0) {
        const FrameCost c = frame_cost(dev, rnd, w, s, o.timing_frames, error);
        shot.cpu_ms = c.cpu_ms;
        shot.gpu_ms = c.gpu_ms;
        shot.water_gpu_ms = c.water_gpu_ms;
        shot.shading_gpu_ms = c.shading_gpu_ms;
        shot.zone_gpu_ms = c.zone_gpu_ms;
        shot.passes = c.passes;
        shot.zone_seas = render_stats(rnd).zone_seas;
        shot.lens = render_stats(rnd).lens;
        shot.lens_height = render_stats(rnd).lens_height;
    }
    shots.push_back(shot);
    return error.empty();
}

// one still of a non-open-sea scene after its run, and the cost of its frames
bool shoot_scene(r::Device& dev, rn::Renderer& rnd, ecs::World& w, const CaptureOptions& o, std::uint32_t weather, std::uint32_t steps, const CoastGround& coast, std::vector<CaptureShot>& shots, std::string& error) {
    const Ground ground = stage_acceptance(rnd, w, o.scene, o.tier, steps, &o, &coast);
    const rn::RenderSettings s = settings_of(o.width, o.height, static_cast<double>(steps) / kSceneHz);
    const bool ok = shoot_staged_scene(dev, rnd, w, o, weather, steps, s, shots, error);
    if (ground.mesh != 0) { (void)rnd.destroy_mesh(ground.mesh); (void)rnd.destroy_material(ground.material); }
    return ok;
}

}  // namespace

bool capture_open_sea(const CaptureOptions& o, std::vector<CaptureShot>& shots, std::string& error) {
    r::DeviceDesc dd;
    dd.name = "ocean-capture";
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    if (!dev || dev->capabilities().backend == r::Backend::Null) { error = "a native graphics device is required"; return false; }
    rn::Renderer rnd(*dev);
    if (!rnd.init(error)) return false;
    attach_renderer(rnd);
    if (!o.out_dir.empty() && !platform::create_directories(o.out_dir)) { error = "cannot create " + o.out_dir; return false; }
    const auto steps = core::saturate_cast<std::uint32_t>(std::round(o.seconds * kSceneHz));
    CoastGround coast;
    if (o.scene == AcceptanceScene::Coast && !load_coast(coast, error)) return false;
    const std::vector<std::uint32_t> weathers = o.scene == AcceptanceScene::OpenSea ? o.weathers : std::vector<std::uint32_t>{1};
    for (const std::uint32_t weather : weathers) {
        bool ok = true;
        if (o.scene == AcceptanceScene::OpenSea) {
            const OpenSeaStage spec{o.tier, weather, o.seconds, o.width, o.height, &o};
            ok = stage_open_sea(rnd, spec, [&](ecs::World& world, rn::RenderSettings& s, std::uint32_t sim_steps) {
                return shoot_staged_scene(*dev, rnd, world, o, weather, sim_steps, s, shots, error);
            }, error);
        } else {
            ecs::World w;
            // the stills render while the scene's simulation is alive: the CSG results and colliders are its world's
            const AfterRun shoot = [&](ecs::World& world) { ok = shoot_scene(*dev, rnd, world, o, weather, steps, coast, shots, error); };
            (void)simulate_scene(w, o.scene, steps, kSceneHz, &coast, shoot);
            physics::release(w);
            csg::release(w);
            spline::release(w);
        }
        if (!ok) break;
    }
    detach_renderer(rnd);
    return error.empty();
}

namespace {

std::string option(std::span<const std::string_view> args, std::string_view name, std::string_view fallback) {
    for (std::size_t i = 0; i + 1 < args.size(); ++i) if (args[i] == name) return std::string(args[i + 1]);
    return std::string(fallback);
}
OceanTier tier_of(std::string_view s) { return s == "low" ? OceanTier::Low : s == "medium" ? OceanTier::Medium : OceanTier::High; }
// ---- the flow stills (manual 37, "Flow fields") ----
// the flow lake: 600 x 300 m with its surface at y 0, a groyne from the south bank, a still basin on the north bank
constexpr float kFlowLakeLength = 600, kFlowLakeWidth = 300, kFlowCell = 2, kFlowStream = 1.5f;
constexpr float kFlowSun = 3.6f;  // degrees: the harbour film's evening sun
constexpr float kGroyne[4] = {-123, -117, -150, -95};  // x from, x to, z from, z to
constexpr float kBasin[4] = {40, 200, 70, 150};

float smooth(float a, float b, float x) { const float t = std::clamp((x - a) / (b - a), 0.0f, 1.0f); return t * t * (3 - 2 * t); }

// --mouth: a basin's mouth 60 m wide in a quay line at z 70: the module's linear blend over 60 m, or a narrow shear layer (3 m at
// the upstream corner, widening 1 in 10) with a slow gyre inside (manual 37, "Flow foam")
enum class Mouth { None, Wide, Narrow };
constexpr float kMouth[3] = {60, 120, 70};  // x from, x to, the quay line's z

// the flow lake's field in cells of 2 m (1 m with a mouth): the stream along +x slowing at the banks, still in the basin behind a
// 20 m blend, turbulent along the basin's mouth and in the groyne's lee, pushed aside and quicker past its head
FlowField flow_lake_field(Mouth mouth_kind = Mouth::None) {
    FlowField f;
    const float cell = mouth_kind == Mouth::None ? kFlowCell : 1.0f;
    f.min = {-kFlowLakeLength / 2, -kFlowLakeWidth / 2};
    f.max = {kFlowLakeLength / 2, kFlowLakeWidth / 2};
    f.width = core::saturate_cast<std::uint32_t>(kFlowLakeLength / cell);
    f.height = core::saturate_cast<std::uint32_t>(kFlowLakeWidth / cell);
    f.cells.resize(std::size_t{f.width} * f.height);
    for (std::uint32_t j = 0; j < f.height; ++j) {
        for (std::uint32_t i = 0; i < f.width; ++i) {
            const float x = f.min.x + (static_cast<float>(i) + 0.5f) * cell, z = f.min.y + (static_cast<float>(j) + 0.5f) * cell;
            float vx = kFlowStream * (1 - std::pow(std::min(1.0f, std::fabs(z) / (kFlowLakeWidth / 2)), 6.0f)), vz = 0, turbulence = 0;
            if (mouth_kind == Mouth::None) {
                const float outside = std::max({kBasin[0] - x, x - kBasin[1], kBasin[2] - z});
                vx *= smooth(-5, 20, outside);
                const float mouth = smooth(kBasin[0] - 10, kBasin[0] + 10, x) * (1 - smooth(kBasin[1] - 10, kBasin[1] + 10, x));
                turbulence = std::max(turbulence, 0.55f * mouth * std::exp(-((z - kBasin[2] - 4) / 7) * ((z - kBasin[2] - 4) / 7)));
            } else if (x >= kMouth[0] - 5 && x <= kMouth[1] + 5) {
                // the module's turbulence band, 0.5 over 15 m along the mouth
                turbulence = 0.5f * std::exp(-((z - kMouth[2]) / 7.5f) * ((z - kMouth[2]) / 7.5f));
                if (mouth_kind == Mouth::Wide) vx *= std::clamp((kMouth[2] + 30 - z) / 60, 0.0f, 1.0f);
                else {
                    const float layer = 3 + 0.1f * std::max(0.0f, x - kMouth[0]);
                    vx *= 1 - smooth(kMouth[2] - layer / 2, kMouth[2] + layer / 2, z);
                    // a slow gyre inside the entrance, about a point 30 m in
                    const float gx = x - (kMouth[0] + kMouth[1]) / 2, gz = z - (kMouth[2] + 30), r = std::sqrt(gx * gx + gz * gz);
                    const float g = 0.12f * smooth(kMouth[2], kMouth[2] + 6, z) * (r / 25) * std::exp(1 - r / 25);
                    if (r > 1e-3f) { vx += -g * gz / r; vz += g * gx / r; }
                }
            }
            const float lee_x = x - kGroyne[1];
            if (x >= kGroyne[0] && x <= kGroyne[1] && z <= kGroyne[3]) { vx = 0; turbulence = 0.6f; }
            else if (lee_x > 0) {
                const float edge = kGroyne[3] + 0.08f * lee_x, width = 8 + 0.15f * lee_x;
                const float lee = std::exp(-lee_x / 90) * (1 - smooth(edge - width, edge, z));
                vx *= 1 - 0.85f * lee;
                turbulence = std::max(turbulence, 0.95f * std::exp(-lee_x / 35) * std::exp(-((z - edge) / width) * ((z - edge) / width)));
            } else {
                const float ahead = std::exp((x - kGroyne[0]) / 25) * (1 - smooth(kGroyne[3] - 5, kGroyne[3] + 5, z));
                vx *= 1 - 0.5f * ahead;
                vz += 0.5f * ahead * kFlowStream;
            }
            const float head = std::exp(-((x - kGroyne[0]) / 30) * ((x - kGroyne[0]) / 30)) * std::exp(-((z - kGroyne[3] - 12) / 15) * ((z - kGroyne[3] - 12) / 15));
            vx *= 1 + 0.25f * head;
            f.cells[std::size_t{j} * f.width + i] = {vx, vz, turbulence};
        }
    }
    return f;
}

// axis-aligned boxes as one Lit mesh (min x, y, z, max x, y, z each)
struct Boxes { std::uint64_t mesh = 0, material = 0; };
Boxes draw_boxes(rn::Renderer& rnd, ecs::World& w, std::span<const std::array<float, 6>> boxes, schema::Color colour, std::string_view name, schema::Color glow = {0, 0, 0, 0}) {
    Boxes out;
    out.mesh = rnd.create_mesh(name);
    rn::DynamicMesh* dm = rnd.dynamic_mesh(out.mesh);
    if (dm == nullptr) return out;
    std::vector<schema::Vec3> p, n;
    std::vector<schema::Vec2> uv;
    std::vector<schema::Vec4> t;
    std::vector<std::uint32_t> idx;
    for (const std::array<float, 6>& b : boxes) {
        const float lo[3] = {b[0], b[1], b[2]}, hi[3] = {b[3], b[4], b[5]};
        for (int axis = 0; axis < 3; ++axis) {
            for (int side = 0; side < 2; ++side) {
                const int u = (axis + 1) % 3, v = (axis + 2) % 3;
                const auto base = static_cast<std::uint32_t>(p.size());
                for (int c = 0; c < 4; ++c) {
                    float q[3];
                    q[axis] = side != 0 ? hi[axis] : lo[axis];
                    q[u] = (c == 1 || c == 2) ? hi[u] : lo[u];
                    q[v] = c >= 2 ? hi[v] : lo[v];
                    p.push_back({q[0], q[1], q[2]});
                    float nn[3] = {0, 0, 0};
                    nn[axis] = side != 0 ? 1.0f : -1.0f;
                    n.push_back({nn[0], nn[1], nn[2]});
                    uv.push_back({q[u] / 8, q[v] / 8});
                    t.push_back({1, 0, 0, 1});
                }
                if (side != 0) idx.insert(idx.end(), {base, base + 1, base + 2, base, base + 2, base + 3});
                else idx.insert(idx.end(), {base, base + 2, base + 1, base, base + 3, base + 2});
            }
        }
    }
    dm->clear();
    (void)dm->set_index_format(rn::IndexFormat::UInt32);
    (void)dm->set_positions(p);
    (void)dm->set_normals(n);
    (void)dm->set_tangents(t);
    (void)dm->set_uvs(0, uv);
    dm->set_submesh_count(1);
    (void)dm->set_indices(idx, 0);
    rn::RuntimeMaterial m("Lit");
    (void)m.set_color("_BaseColor", colour);
    (void)m.set_float("_Smoothness", 0.1f);
    if (glow.a > 0) (void)m.set_color("_EmissionColor", glow);
    out.material = rnd.create_material(name, m);
    const ecs::Entity e = w.create<scene::Transform, rn::MeshRenderer>();
    rn::MeshRenderer& mr = *w.get<rn::MeshRenderer>(e);
    mr.mesh.id = rn::Renderer::submesh_id(out.mesh, 0);
    mr.material.id = out.material;
    return out;
}

// the flow lake's world: the lake, a low golden sun towards +x, some clouds, the banks and the groyne; returns the lake
ecs::Entity build_flow_lake(rn::Renderer& rnd, ecs::World& w, double seconds, OceanTier tier, std::vector<Boxes>& meshes) {
    rn::link_renderer_components();
    link_water_components();
    weather::link_weather_components();
    const ecs::Entity lake = w.create<scene::Transform, Water>();
    w.get<scene::Transform>(lake)->position = {0, -1, 0};
    Water& wa = *w.get<Water>(lake);
    wa.size = {kFlowLakeLength, 2, kFlowLakeWidth};
    wa.flow = {kFlowStream, 0};
    // the film's river water
    wa.deep_color = {0.16f, 0.2f, 0.2f, 1};
    wa.shallow_color = {0.22f, 0.26f, 0.24f, 1};
    wa.detail = 1;
    wa.roughness = 0.03f;
    weather::Weather& we = *w.get<weather::Weather>(w.create<weather::Weather>());
    we.preset = weather::WeatherPreset::Custom;
    we.wind_speed = 3;
    we.wind_direction = 70;
    // the harbour film's golden look: its clouds, cirrus and thin haze
    we.cloud_coverage = 0.3f;
    we.cloud_density = 0.35f;
    we.cirrus = 0.6f;
    we.fog_density = 0.00002f;
    we.fog_layer_density = 0.00004f;
    we.tier = static_cast<weather::WaterWeatherTier>(tier);
    const ecs::Entity sky_entity = w.create<weather::Sky>();
    // the hour of a 3.6 degree sun, then the arc turned so the sun stands over +x
    const auto sun_at = [&](float hours, float azimuth) { w.get<weather::Sky>(sky_entity)->time_of_day = hours; w.get<weather::Sky>(sky_entity)->sun_azimuth = azimuth; return weather::frame(w, 0, 60, seconds).sun; };
    float hours = 18;
    for (int k = 0; k < 40; ++k) hours -= (std::asin(std::clamp(sun_at(hours, 0).y, -1.0f, 1.0f)) * 57.29578f < kFlowSun ? 0.02f : -0.01f);
    const Vec3 s0 = sun_at(hours, 0), s90 = sun_at(hours, 90);
    const float a0 = std::atan2(s0.z, s0.x) * 57.29578f, a90 = std::atan2(s90.z, s90.x) * 57.29578f;
    const float turn = std::remainder(a90 - a0, 360.0f) > 0 ? -1.0f : 1.0f;
    (void)sun_at(hours, turn * a0);
    const std::array<float, 6> banks[] = {{-900, -6, kFlowLakeWidth / 2, 900, 1, 700}, {-900, -6, -700, 900, 1, -kFlowLakeWidth / 2},
                                          {-900, -6, -kFlowLakeWidth / 2, -kFlowLakeLength / 2, 1, kFlowLakeWidth / 2}, {kFlowLakeLength / 2, -6, -kFlowLakeWidth / 2, 900, 1, kFlowLakeWidth / 2}};
    meshes.push_back(draw_boxes(rnd, w, banks, {0.34f, 0.31f, 0.22f, 1}, "flow-banks"));
    // and a quay wall 6 m high at the east end, whose shadow lies over the water towards the low sun's camera
    const std::array<float, 6> obstacles[] = {{kGroyne[0], -6, kGroyne[2], kGroyne[1], 1.6f, kGroyne[3]}, {kFlowLakeLength / 2 - 8, -6, -60, kFlowLakeLength / 2, 6, 60}};
    meshes.push_back(draw_boxes(rnd, w, obstacles, {0.42f, 0.4f, 0.37f, 1}, "flow-groyne"));
    return lake;
}

// the flow stills' cameras: 5 m up along the stream into the sun and away from it, 50 m up oblique over the groyne's lee, 300 m up
// steep, 2 m up in the stream across the basin's mouth, 300 m and 1300 m straight down, 2 m up 29 m off a vessel's side (--vessel)
struct FlowCamera { const char* name; Vec3 at, look; };
constexpr FlowCamera kFlowCameras[15] = {{"low-sun", {-150, 5, -40}, {100, 0, -40}}, {"low-away", {150, 5, -40}, {-100, 0, -40}},
                                        {"oblique", {-170, 50, -175}, {-80, 0, -95}}, {"steep", {0, 300, -110}, {0, 0, 0}},
                                        {"shear", {95, 2, 35}, {150, 0, 110}}, {"down-300", {0, 300, 0}, {0, 0, -0.5f}},
                                        {"down-1300", {0, 1300, 0}, {0, 0, -0.5f}}, {"beam", {0, 2, -60}, {40, 0, -25}},
                                         {"mouth-m", {90, 15, 20}, {90, 0, 72}}, {"mouth-quay", {10, 5, 68.5f}, {100, 0, 71}}, {"mouth-oblique", {-60, 170, -150}, {95, 0, 70}},
                                         {"mouth-sun", {-197, 85, 70}, {120, 0, 70}}, {"mouth-300", {90, 300, 70}, {90, 0, 69.5f}}, {"mouth-1300", {90, 1300, 70}, {90, 0, 69.5f}},
                                         {"mouth-corner", {50, 40, 88}, {220, 0, 62}}};

// `jage ocean flow`: the flow lake's stills without and with its field from four cameras, consecutive frames at 60 Hz, and the cost
int flow_command(std::span<const std::string_view> rest) {
    const OceanTier tier = tier_of(option(rest, "--tier", "high"));
    const auto width = static_cast<std::uint32_t>(std::max(16, std::atoi(option(rest, "--width", "1920").c_str())));
    const auto height = static_cast<std::uint32_t>(std::max(16, std::atoi(option(rest, "--height", "1080").c_str())));
    const double seconds = std::atof(option(rest, "--seconds", "20").c_str());
    const auto motion = static_cast<std::uint32_t>(std::clamp(std::atoi(option(rest, "--motion", "5").c_str()), 0, 120));
    const auto frames = static_cast<std::uint32_t>(std::clamp(std::atoi(option(rest, "--cost", "0").c_str()), 0, 200));
    const auto block = static_cast<std::uint32_t>(std::clamp(std::atoi(option(rest, "--block", "60").c_str()), 4, 2000));
    // a replay at `--replay` times its recording: the surface time (drift, wakes) that many times the film's seconds, the evolution the film's
    const double replay = std::clamp(std::atof(option(rest, "--replay", "0").c_str()), 0.0, 64.0);
    // a small bright lamp 1 m over the water 12 m ahead of the camera 2 m up (the screen reflection of a navigation light)
    const bool with_lamp = std::find(rest.begin(), rest.end(), std::string_view("--lamp")) != rest.end();
    // a vessel's side 29 m off the camera "beam": a dark hull under a white superstructure, a green side light and a row of lit panes (the harbour film's camera L)
    const bool with_vessel = std::find(rest.begin(), rest.end(), std::string_view("--vessel")) != rest.end();
    // thin vertical posts standing in open water ahead of the camera "beam" (screen-space reflection of lamp posts and masts)
    const bool with_posts = std::find(rest.begin(), rest.end(), std::string_view("--posts")) != rest.end();
    // twelve vessels' wake tracks on the lake, drawn with the field (stills and cost); the surface detail over the tier's (manual 37, "Surface detail")
    const std::string track_count = option(rest, "--tracks", "0"), detail_name = option(rest, "--surface-detail", "auto");
    rn::WaterSurfaceDetail detail = rn::WaterSurfaceDetail::Auto;
    if ((track_count != "0" && track_count != "12") || !rn::parse_water_surface_detail(detail_name, detail)) { std::printf("ocean flow: --tracks takes 0 or 12, --surface-detail auto, low or full\n"); return 2; }
    const bool with_tracks = track_count == "12";
    // the film's basin mouth (manual 37, "Flow foam"): the module's wide blend or a narrow shear layer, its quay line and cameras
    const std::string mouth_name = option(rest, "--mouth", "none");
    if (mouth_name != "none" && mouth_name != "wide" && mouth_name != "narrow") { std::printf("ocean flow: --mouth takes none, wide or narrow\n"); return 2; }
    const Mouth mouth = mouth_name == "wide" ? Mouth::Wide : mouth_name == "narrow" ? Mouth::Narrow : Mouth::None;
    // the basin north of the quay line as a body of its own, it and the stream with their own ripples (manual 37, "A body's own ripples")
    const std::string basin_ripples = option(rest, "--basin-ripples", ""), stream_ripples = option(rest, "--stream-ripples", "");
    float basin_scale = 1, basin_strength = 1, stream_scale = 1, stream_strength = 1;
    const auto own_ripples = [&](const std::string& text, const char* name, float& scale, float& strength) {
        if (text.empty()) return true;
        const std::size_t comma = text.find(',');
        char* end = nullptr;
        if (comma != std::string::npos) scale = std::strtof(text.c_str(), &end);
        const bool scale_ok = comma != std::string::npos && end == text.c_str() + comma;
        if (scale_ok) strength = std::strtof(text.c_str() + comma + 1, &end);
        if (mouth == Mouth::None) { std::printf("ocean flow: %s needs --mouth wide or narrow: the basin is the water behind the quay line\n", name); return false; }
        if (!scale_ok || *end != '\0' || !(scale >= 1 && scale <= 8) || !(strength >= 0 && strength <= 4)) { std::printf("ocean flow: %s takes scale,strength (1 to 8, 0 to 4)\n", name); return false; }
        return true;
    };
    if (!own_ripples(basin_ripples, "--basin-ripples", basin_scale, basin_strength) || !own_ripples(stream_ripples, "--stream-ripples", stream_scale, stream_strength)) return 2;
    const std::string out = option(rest, "--out", ""), fields = option(rest, "--field", "both"), cameras = option(rest, "--cameras", "low-sun,low-away,oblique,steep,shear,down-300,down-1300,beam");
    if (out.empty() && frames == 0) { std::printf("usage: jage ocean flow [--out dir] [--tier t] [--width w --height h] [--cameras low-sun,low-away,oblique,steep,shear,down-300,down-1300,beam] [--seconds s] [--motion n] [--cost blocks] [--block frames] [--replay rate] [--lamp] [--vessel] [--posts] [--tracks 0|12] [--surface-detail auto|low|full] [--mouth none|wide|narrow] [--basin-ripples scale,strength] [--stream-ripples scale,strength] [--field on|off|both]\n"); return 2; }
    r::DeviceDesc dd;
    dd.name = "ocean-flow";
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    if (!dev || dev->capabilities().backend == r::Backend::Null) { std::printf("ocean flow: a native graphics device is required\n"); return 1; }
    rn::Renderer rnd(*dev);
    std::string error;
    if (!rnd.init(error)) { std::printf("ocean flow: %s\n", error.c_str()); return 1; }
    attach_renderer(rnd);
    if (!out.empty() && !platform::create_directories(out)) { std::printf("ocean flow: cannot create %s\n", out.c_str()); return 1; }
    Array shots;
    {
        ecs::World w;
        std::vector<Boxes> meshes;
        const ecs::Entity lake = build_flow_lake(rnd, w, seconds, tier, meshes);
        ecs::Entity basin{};
        if (!basin_ripples.empty() || !stream_ripples.empty()) {
            // the basin's water is the mouth's width, between the quays
            const float split = kMouth[2], south = -kFlowLakeWidth / 2, north = kFlowLakeWidth / 2;
            w.get<scene::Transform>(lake)->position = {0, -1, (south + split) / 2};
            w.get<Water>(lake)->size.z = split - south;
            const Water river = *w.get<Water>(lake);
            w.get<Water>(lake)->ripple_scale = stream_scale;
            w.get<Water>(lake)->ripple_strength = stream_strength;
            basin = w.create<scene::Transform, Water>();
            w.get<scene::Transform>(basin)->position = {(kMouth[0] + kMouth[1]) / 2, -1, (split + north) / 2};
            Water& b = *w.get<Water>(basin);
            b = river;
            b.size.x = kMouth[1] - kMouth[0];
            b.size.z = north - split;
            b.ripple_scale = basin_scale;
            b.ripple_strength = basin_strength;
        }
        if (mouth != Mouth::None) {
            // the quay line 1.5 m over the water on both sides of the mouth, its deck reaching over the basin's water beyond
            const std::array<float, 6> quay[] = {{-300, -2, kMouth[2], kMouth[0], 1.5f, 150}, {kMouth[1], -2, kMouth[2], 300, 1.5f, 150}};
            meshes.push_back(draw_boxes(rnd, w, quay, {0.42f, 0.4f, 0.37f, 1}, "flow-mouth-quay"));
        }
        if (with_vessel) {
            const std::array<float, 6> hull[] = {{-20, -2, -31, 100, 2.5f, -27}};
            meshes.push_back(draw_boxes(rnd, w, hull, {0.05f, 0.05f, 0.06f, 1}, "flow-hull"));
            const std::array<float, 6> upper[] = {{-10, 2.5f, -30.6f, 90, 6, -27.4f}};
            meshes.push_back(draw_boxes(rnd, w, upper, {0.9f, 0.9f, 0.88f, 1}, "flow-superstructure", {0.35f, 0.33f, 0.3f, 1}));
            const std::array<float, 6> light[] = {{30, 4.35f, -30.9f, 30.3f, 4.65f, -30.6f}};
            meshes.push_back(draw_boxes(rnd, w, light, {0.05f, 0.4f, 0.1f, 1}, "flow-side-light", {0.2f, 6.0f, 0.4f, 1}));
            std::vector<std::array<float, 6>> panes;
            for (int k = 0; k < 6; ++k) panes.push_back({40.0f + 5.0f * static_cast<float>(k), 3.2f, -30.7f, 40.6f + 5.0f * static_cast<float>(k), 3.8f, -30.6f});
            meshes.push_back(draw_boxes(rnd, w, panes, {0.4f, 0.3f, 0.15f, 1}, "flow-panes", {4.0f, 2.6f, 1.2f, 1}));
        }
        if (with_lamp) {
            const std::array<float, 6> lamp[] = {{100.9f, 0.9f, 44.9f, 101.15f, 1.15f, 45.15f}};
            meshes.push_back(draw_boxes(rnd, w, lamp, {0.05f, 0.4f, 0.1f, 1}, "flow-lamp", {0.2f, 6.0f, 0.4f, 1}));
        }
        if (with_posts) {
            const std::array<float, 6> posts[] = {
                {13.92f, -2.0f, -48.08f, 14.08f, 5.5f, -47.92f},
                {21.90f, -2.0f, -41.10f, 22.10f, 8.0f, -40.90f},
                {31.89f, -2.0f, -32.11f, 32.11f, 10.0f, -31.89f},
            };
            meshes.push_back(draw_boxes(rnd, w, posts, {0.62f, 0.60f, 0.56f, 1}, "flow-posts"));
        }
        const weather::Frame fr = weather::frame(w, 0, 60, seconds);
        ecs::Entity sky_entity{};
        (void)weather::find_sky(w, &sky_entity);
        // the harbour film's exposure
        w.get<weather::Sky>(sky_entity)->exposure_ev100 = 11.6f;
        const ecs::Entity sun = w.create<scene::Transform, rn::Light>();
        w.get<scene::Transform>(sun)->rotation = look_rotation({-fr.sun.x, -fr.sun.y, -fr.sun.z});
        rn::Light& l = *w.get<rn::Light>(sun);
        l.kind = rn::LightKind::Directional;
        const float peak = std::max({fr.sun_color.x, fr.sun_color.y, fr.sun_color.z, 1e-4f});
        l.intensity = peak;
        l.color = {fr.sun_color.x / peak, fr.sun_color.y / peak, fr.sun_color.z / peak, 1};
        l.shadows = true;
        w.get<weather::Sky>(sky_entity)->sun = schema::EntityRef{sun.id()};
        rn::Environment& e = *w.get<rn::Environment>(w.create<rn::Environment>());
        e.sun = schema::EntityRef{sun.id()};
        e.ambient_mode = rn::AmbientMode::Trilight;
        e.ambient_sky_color = {0.22f, 0.26f, 0.34f, 1};
        e.ambient_equator_color = {0.2f, 0.17f, 0.13f, 1};
        e.ambient_ground_color = {0.05f, 0.05f, 0.04f, 1};
        const ecs::Entity cam = w.create<scene::Transform, rn::Camera>();
        rn::Camera& c = *w.get<rn::Camera>(cam);
        c.fov = 55;
        c.far_plane = 8000;
        c.near_plane = 0.3f;
        c.main = true;
        const FlowField field = flow_lake_field(mouth);
        rn::RenderSettings s;
        s.width = width;
        s.height = height;
        s.msaa = 4;
        s.shadow_distance = 200;
        s.post = false;
        s.water_surface_detail = detail;
        // the tracks with the field: launches and work boats crossing the lake, steady over their last minute
        const auto set_tracks = [&](bool on) {
            clear_wakes(w);
            if (!on || !with_tracks) return;
            for (int k = 0; k < 12; ++k) {
                const double x = -165.0 + 30.0 * k, z = (k % 2 == 0 ? -40.0 : 45.0) + 6.0 * (k % 3);
                const float heading = k % 2 == 0 ? 88.0f : 268.0f, speed = 3.0f + 0.4f * static_cast<float>(k % 5), length = 10.0f + 6.0f * static_cast<float>(k % 4);
                submit_wake(w, steady_wake(x, z, heading, speed, 0.0f, 60, seconds, length, 0.3f * length, 0.5f, 0.6f));
            }
        };
        for (const FlowCamera& fc : kFlowCameras) {
            if (cameras.find(fc.name) == std::string::npos) continue;
            w.get<scene::Transform>(cam)->position = fc.at;
            w.get<scene::Transform>(cam)->rotation = look_rotation({fc.look.x - fc.at.x, fc.look.y - fc.at.y, fc.look.z - fc.at.z});
            for (const bool on : {false, true}) {
                if (out.empty() || (on && fields == "off") || (!on && fields == "on")) continue;
                for (const ecs::Entity body : {lake, basin}) {
                    if (!w.alive(body)) continue;
                    if (on) (void)set_flow_field(w, body, field);
                    else clear_flow_field(w, body);
                }
                set_tracks(on);
                scene::TransformSystem transforms;
                (void)transforms.update(w);
                std::vector<std::uint8_t> pixels;
                Object shot{{"camera", Value(fc.name)}, {"field", Value(on)}};
                // the volumetric clouds' history converges over the frames before the still, the clock running at 60 Hz
                weather::reset_cloud_history(rnd);
                const std::uint32_t lead = weather::kCloudConvergedFrames, count = lead + (on ? std::max(motion, 1u) : 1u);
                for (std::uint32_t f = 0; f < count && error.empty(); ++f) {
                    s.time_seconds = seconds + (static_cast<double>(f) - static_cast<double>(lead)) / 60.0;
                    if (replay > 0) {
                        set_surface_time(w, replay * s.time_seconds);
                        set_surface_evolution_time(w, s.time_seconds);
                    }
                    if (!rnd.render_to_image(w, s, pixels, error)) break;
                    if (f == 0) (void)transforms.update(w);
                    if (f < lead || out.empty()) continue;
                    assets::Image img;
                    img.width = s.width;
                    img.height = s.height;
                    img.pixels = pixels;
                    const std::string name = std::string("flow-") + fc.name + (on ? "-after" : "-before") + (f == lead ? std::string() : "-f" + std::to_string(f - lead)) + ".png";
                    if (!platform::write_file(platform::join(out, name), assets::encode_png(img))) error = "cannot write " + name;
                }
                const RenderStats st = render_stats(rnd);
                shot.emplace_back("flow_fields", Value(static_cast<std::int64_t>(st.flow_fields)));
                shots.push_back(Value(std::move(shot)));
                if (!error.empty()) break;
            }
            // the field's cost: blocks of `--block` timed frames without and with it in turn, each after four frames that take the change
            // (the record takes a new look a frame on), so the GPU's clock cancels in the difference of neighbouring blocks
            if (frames > 0 && error.empty()) {
                s.time_seconds = seconds;
                std::vector<double> with[6], without[6], added[6];
                std::vector<std::uint8_t> pixels;
                for (std::uint32_t b = 0; b < 2 * frames && error.empty(); ++b) {
                    const bool on = b % 2 == 1;
                    for (const ecs::Entity body : {lake, basin}) {
                        if (!w.alive(body)) continue;
                        if (on) (void)set_flow_field(w, body, field);
                        else clear_flow_field(w, body);
                    }
                    set_tracks(on);
                    for (int f = 0; f < 4 && error.empty(); ++f) (void)rnd.render_to_image(w, s, pixels, error);
                    // a frame waits for the one before it to end: its time is its own
                    dev->wait_idle();
                    const FrameCost fcost = frame_cost(*dev, rnd, w, s, block, error, true);
                    const RenderStats bst = render_stats(rnd);
                    if (bst.flow_fields != (on ? 1u : 0u)) error = std::string("a block ") + (on ? "with" : "without") + " the field bound " + std::to_string(bst.flow_fields) + " fields";
                    if (with_tracks && (bst.wake_tracks > 0) != on) error = std::string("a block ") + (on ? "with" : "without") + " the tracks drew " + std::to_string(bst.wake_tracks);
                    // the least frame of a block: another process's work on the GPU only ever adds to a frame
                    const double v[6] = {fcost.wall_least_ms, fcost.water_gpu_ms, fcost.shading_gpu_ms, fcost.prepass_gpu_ms, fcost.reflection_gpu_ms, fcost.wake_gpu_ms};
                    for (int k = 0; k < 6; ++k) {
                        (on ? with : without)[k].push_back(v[k]);
                        if (on) added[k].push_back(v[k] - without[k].back());
                    }
                }
                auto median = [](std::vector<double> v) { if (v.empty()) return 0.0; std::nth_element(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(v.size() / 2), v.end()); return v[v.size() / 2]; };
                constexpr const char* kNames[6] = {"frame_ms", "water_gpu_ms", "shading_gpu_ms", "prepass_gpu_ms", "reflection_gpu_ms", "wake_gpu_ms"};
                Object cost{{"camera", Value(fc.name)}, {"blocks", Value(static_cast<std::int64_t>(frames))}, {"block_frames", Value(static_cast<std::int64_t>(block))}};
                Array shading_with, shading_without, frame_with, frame_without;
                for (std::size_t b = 0; b < with[2].size(); ++b) { shading_with.push_back(Value(with[2][b])); shading_without.push_back(Value(without[2][b])); frame_with.push_back(Value(with[0][b])); frame_without.push_back(Value(without[0][b])); }
                cost.emplace_back("frame_ms_blocks_without", Value(std::move(frame_without)));
                cost.emplace_back("frame_ms_blocks_with", Value(std::move(frame_with)));
                cost.emplace_back("shading_gpu_ms_blocks_without", Value(std::move(shading_without)));
                cost.emplace_back("shading_gpu_ms_blocks_with", Value(std::move(shading_with)));
                for (int k = 0; k < 6; ++k) {
                    cost.emplace_back(std::string(kNames[k]) + "_without", Value(median(without[k])));
                    cost.emplace_back(std::string(kNames[k]) + "_with", Value(median(with[k])));
                    cost.emplace_back(std::string(kNames[k]) + "_added", Value(median(added[k])));
                }
                shots.push_back(Value(std::move(cost)));
            }
            if (!error.empty()) break;
        }
        for (const Boxes& b : meshes) { (void)rnd.destroy_mesh(b.mesh); (void)rnd.destroy_material(b.material); }
    }
    detach_renderer(rnd);
    if (!error.empty()) { std::printf("ocean flow: %s\n", error.c_str()); return 1; }
    constexpr const char* kTiers[4] = {"auto", "low", "medium", "high"};
    std::printf("%s\n", core::json::write(Value(Object{{"tier", Value(kTiers[static_cast<std::size_t>(tier)])}, {"surface_detail", Value(std::string(rn::water_surface_detail_name(detail)))}, {"width", Value(static_cast<std::int64_t>(width))}, {"height", Value(static_cast<std::int64_t>(height))}, {"shots", Value(std::move(shots))}})).c_str());
    return 0;
}


// `jage ocean epoch`: frames at 60 Hz up to and across the 64 s epochs of a sea some days into a session, and what the frames that
// cross one pay for the spectrum turned to it (manual 37, "The epoch's cost")
int epoch_command(std::span<const std::string_view> rest) {
    const unsigned threads = static_cast<unsigned>(std::atoi(option(rest, "--threads", "0").c_str()));
    if (!jobs::started()) jobs::start(threads);
    const std::string preset_name = option(rest, "--preset", "storm");
    OceanPreset preset = OceanPreset::Storm;
    if (!ocean_preset_from(preset_name, preset)) { std::printf("unknown preset %s\n", preset_name.c_str()); return 2; }
    const std::string tier_name = option(rest, "--tier", "high");
    const double days = std::clamp(std::atof(option(rest, "--days", "30").c_str()), 0.0, 36500.0);
    const auto epochs = static_cast<std::uint32_t>(std::clamp(std::atoi(option(rest, "--epochs", "5").c_str()), 1, 1000));
    const auto lead = static_cast<std::uint32_t>(std::clamp(std::atoi(option(rest, "--frames", "120").c_str()), 1, 3840));
    std::vector<float> winds;
    const std::string list = option(rest, "--zone-wind", "");
    for (std::size_t at = 0; at < list.size() && winds.size() < kMaxSeas - 1;) {
        const std::size_t end = list.find(',', at);
        winds.push_back(static_cast<float>(std::clamp(std::atof(list.substr(at, end - at).c_str()), 0.0, 60.0)));
        at = end == std::string::npos ? list.size() : end + 1;
    }
    const std::string capture_path = option(rest, "--capture", "");
    r::DeviceDesc dd;
    dd.name = "ocean-epoch";
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    if (!dev || dev->capabilities().backend == r::Backend::Null) { std::printf("ocean epoch: a native graphics device is required\n"); return 1; }
    rn::Renderer rnd(*dev);
    std::string error;
    if (!rnd.init(error)) { std::printf("ocean epoch: %s\n", error.c_str()); return 1; }
    attach_renderer(rnd);
    rn::link_renderer_components();
    link_water_components();
    weather::link_weather_components();
    ecs::World w;
    const ecs::Entity oe = w.create<scene::Transform, Ocean>();
    Ocean& ocean = *w.get<Ocean>(oe);
    ocean.preset = preset;
    ocean.tier = tier_of(tier_name);
    ocean.weather = WeatherLink::Manual;
    // the zones' seas: strips of 60 m side by side from 100 m right of the camera, each a wind of its own over the world's weather
    if (!winds.empty()) {
        weather::Weather& x = *w.get<weather::Weather>(w.create<weather::Weather>());
        x.preset = weather::WeatherPreset::Custom;
        x.wind_speed = sea_state(ocean).wind_speed;
        ocean.weather = WeatherLink::Follow;
        for (std::size_t k = 0; k < winds.size(); ++k) {
            const ecs::Entity e = w.create<scene::Transform, weather::WeatherZone>();
            w.get<scene::Transform>(e)->position = {130.0f + 80.0f * static_cast<float>(k), 0, 0};
            weather::WeatherZone& z = *w.get<weather::WeatherZone>(e);
            z.size = {60, 400, 4000};
            z.blend = 10;
            z.preset = weather::WeatherPreset::Custom;
            z.wind_speed = winds[k];
            z.wind_direction = x.wind_direction;
            z.gustiness = x.gustiness;
            z.cloud_coverage = x.cloud_coverage;
            z.cloud_density = x.cloud_density;
            z.fog_density = x.fog_density;
            z.cirrus = x.cirrus;
        }
    }
    const ecs::Entity cam = w.create<scene::Transform, rn::Camera>();
    w.get<scene::Transform>(cam)->position = {0, 8, 0};
    w.get<scene::Transform>(cam)->rotation = {-0.2588f, 0, 0, 0.9659f};
    w.get<rn::Camera>(cam)->main = true;
    w.get<rn::Camera>(cam)->far_plane = 6000;
    scene::TransformSystem transforms;
    (void)transforms.update(w);
    rn::RenderSettings s;
    s.width = 320;
    s.height = 180;
    s.post = false;
    r::TextureDesc td;
    td.width = s.width;
    td.height = s.height;
    td.format = r::Format::RGBA16Float;
    td.usage = r::TextureUsage::CopyDest | r::TextureUsage::CopySource;
    td.name = "ocean-epoch-target";
    const r::TextureHandle target = dev->create_texture(td);
    rg::Graph graph(*dev);
    bool ok = true;
    const auto frame = [&](double seconds) {
        s.time_seconds = seconds;
        const std::int64_t t0 = platform::monotonic_ns();
        dev->begin_frame();
        graph.begin();
        const rg::TextureId id = graph.import_texture(target, r::ResourceState::Common, "ocean-epoch-target");
        rnd.render(w, graph, id, s);
        graph.export_resource(id, r::ResourceState::Common);
        if (!graph.compile()) { ok = false; return 0.0; }
        graph.execute();
        dev->end_frame();
        return static_cast<double>(platform::monotonic_ns() - t0) / 1e6;
    };
    constexpr double kEpoch = 64, kHz = 60;
    const double first = (std::floor(days * 86400.0 / kEpoch) + 1) * kEpoch;
    // the pipelines, the spectra and the first epoch are made by the frames before the measured ones
    for (std::uint32_t f = 0; f < 16 && ok; ++f) (void)frame(first - (lead + 16 - f) / kHz);
    std::vector<double> steady, crossing, turned, jobs_ms;
    std::uint32_t ahead = 0;
    std::int64_t stage = 0;
    std::string zones_text;
    for (std::uint32_t e = 0; e < epochs && ok; ++e) {
        const double boundary = first + kEpoch * e;
        core::reset();
        for (std::uint32_t f = lead; f > 0 && ok; --f) steady.push_back(frame(boundary - f / kHz));
        const core::Nanoseconds before = core::now();
        const std::uint32_t ahead_before = render_stats(rnd).epoch_uploads_ahead;
        crossing.push_back(frame(boundary));
        ahead += render_stats(rnd).epoch_uploads_ahead - ahead_before;
        for (std::uint32_t f = 1; f <= 4 && ok; ++f) steady.push_back(frame(boundary + f / kHz));
        std::int64_t on_frame = 0, on_jobs = 0;
        zones_text.clear();
        for (const auto profile_snapshot = core::capture(); const core::Zone& z : profile_snapshot.zones) {
            if (!z.name.starts_with("water.render.epoch")) continue;
            if (z.id != 0) on_jobs += z.end - z.start;
            else if (z.name == "water.render.epoch-stage") stage = std::max<std::int64_t>(stage, z.end - z.start);
            else if (z.start >= before) on_frame += z.end - z.start;
            zones_text += core::format_zone(z) + "\n";
        }
        turned.push_back(static_cast<double>(on_frame) / 1e6);
        jobs_ms.push_back(static_cast<double>(on_jobs) / 1e6);
    }
    dev->wait_idle();
    const RenderStats st = render_stats(rnd);
    graph.release();
    dev->destroy(target);
    detach_renderer(rnd);
    if (!ok) { std::printf("ocean epoch: render graph did not compile\n"); return 1; }
    if (!capture_path.empty() && !platform::write_file(capture_path, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(zones_text.data()), zones_text.size()))) { std::printf("ocean epoch: cannot write %s\n", capture_path.c_str()); return 1; }
    const auto median = [](std::vector<double> v) { if (v.empty()) return 0.0; std::nth_element(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(v.size() / 2), v.end()); return v[v.size() / 2]; };
    const auto worst = [](const std::vector<double>& v) { return v.empty() ? 0.0 : *std::max_element(v.begin(), v.end()); };
    const std::uint64_t modes = (std::uint64_t{st.table_size} * st.table_size * 2 + std::uint64_t{st.small_table_size} * st.small_table_size) * (1 + st.zone_seas);
    std::printf("%s\n", core::json::write(Value(Object{{"preset", Value(preset_name)}, {"tier", Value(tier_name)}, {"days", Value(days)}, {"first_epoch_s", Value(first)}, {"epochs", Value(static_cast<std::int64_t>(epochs))},
        {"seas", Value(static_cast<std::int64_t>(1 + st.zone_seas))}, {"modes", Value(static_cast<std::int64_t>(modes))}, {"workers", Value(static_cast<std::int64_t>(jobs::worker_count()))},
        {"uploads_ahead", Value(static_cast<std::int64_t>(ahead))}, {"epoch_ms", Value(median(turned))}, {"epoch_worst_ms", Value(worst(turned))}, {"epoch_jobs_ms", Value(median(jobs_ms))}, {"stage_worst_ms", Value(static_cast<double>(stage) / 1e6)},
        {"crossing_frame_ms", Value(median(crossing))}, {"crossing_frame_worst_ms", Value(worst(crossing))}, {"frame_ms", Value(median(steady))}})).c_str());
    return 0;
}

int render_command(std::string_view sub, std::span<const std::string_view> rest) {
    if (sub == "epoch") return epoch_command(rest);
    if (sub == "flow") return flow_command(rest);
    if (sub == "wake") return detail::wake_command(rest);
    if (sub == "dry") return detail::dry_command(rest);
    if (sub == "fall") return detail::fall_command(rest);
    CaptureOptions o;
    o.tier = tier_of(option(rest, "--tier", "high"));
    o.width = static_cast<std::uint32_t>(std::max(16, std::atoi(option(rest, "--width", "1280").c_str())));
    o.height = static_cast<std::uint32_t>(std::max(16, std::atoi(option(rest, "--height", "720").c_str())));
    o.seconds = std::atof(option(rest, "--seconds", "20").c_str());
    o.timing_frames = static_cast<std::uint32_t>(std::max(0, std::atoi(option(rest, "--frames", "30").c_str())));
    o.foam = static_cast<float>(std::clamp(std::atof(option(rest, "--foam", "-1").c_str()), -1.0, 4.0));
    o.roughness = static_cast<float>(std::clamp(std::atof(option(rest, "--roughness", "-1").c_str()), -1.0, 1.0));
    o.clarity = static_cast<float>(std::clamp(std::atof(option(rest, "--clarity", "-1").c_str()), -1.0, 100.0));
    const std::string deep = option(rest, "--deep", "");
    if (!deep.empty()) {
        float c[3] = {0, 0, 0};
        std::size_t at = 0;
        for (float& x : c) {
            const std::size_t end = deep.find(',', at);
            x = static_cast<float>(std::clamp(std::atof(deep.substr(at, end - at).c_str()), 0.0, 1.0));
            at = end == std::string::npos ? deep.size() : end + 1;
        }
        o.deep = true;
        o.deep_color = {c[0], c[1], c[2], 1};
    }
    o.tag = option(rest, "--tag", "");
    {
        const char* names[14] = {"--surf-height", "--surf-wavelength", "--surf-speed", "--surf-band", "--surf-reach", "--surf-foam", "--surf-variation", "--surf-breakup", "--surf-channels", "--surf-drying", "--caustics", "--shafts", "--underwater-distortion", "--clear-sky"};
        const double hi[14] = {10, 500, 40, 500, 200, 4, 1, 1, 1, 15, 1, 1, 1, 24}, lo[14] = {0, 2, 0.5, 0.5, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
        float* field[14] = {&o.surf_height, &o.surf_wavelength, &o.surf_speed, &o.surf_band, &o.surf_reach, &o.surf_foam, &o.surf_variation, &o.surf_breakup, &o.surf_channels, &o.surf_drying, &o.caustics, &o.shafts, &o.distortion, &o.clear_hour};
        for (std::size_t k = 0; k < 14; ++k) {
            const std::string v = option(rest, names[k], "");
            if (v.empty()) continue;
            const double x = std::atof(v.c_str());
            if (!std::isfinite(x) || x < lo[k] || x > hi[k]) { std::printf("%s takes %g to %g\n", names[k], lo[k], hi[k]); return 2; }
            *field[k] = static_cast<float>(x);
        }
        const std::string t = option(rest, "--surf-time", "");
        if (!t.empty()) {
            o.surf_time = std::atof(t.c_str());
            if (!std::isfinite(o.surf_time) || o.surf_time < 0) { std::printf("--surf-time takes seconds of the water clock, 0 or more\n"); return 2; }
        }
        o.surf_lake = std::find(rest.begin(), rest.end(), std::string_view("--surf-lake")) != rest.end();
    }
    if (const std::string v = option(rest, "--view", ""); !v.empty()) {
        double e[6] = {0, 0, 0, 0, 0, 0};
        if (std::sscanf(v.c_str(), "%lf,%lf,%lf,%lf,%lf,%lf", &e[0], &e[1], &e[2], &e[3], &e[4], &e[5]) != 6 || !std::all_of(e, e + 6, [](double x) { return std::isfinite(x); }) ||
            (e[0] == e[3] && e[1] == e[4] && e[2] == e[5])) { std::printf("--view takes ex,ey,ez,tx,ty,tz: the eye and another point it looks at\n"); return 2; }
        o.view = true;
        for (int k = 0; k < 3; ++k) { o.eye[k] = static_cast<float>(e[k]); o.target[k] = static_cast<float>(e[3 + k]); }
    }
    o.lights = static_cast<std::uint32_t>(std::clamp(std::atoi(option(rest, "--lights", "0").c_str()), 0, 64));
    const std::string winds = option(rest, "--zone-wind", "");
    for (std::size_t at = 0; at < winds.size() && o.zone_winds.size() < kMaxSeas - 1;) {
        const std::size_t end = winds.find(',', at);
        o.zone_winds.push_back(static_cast<float>(std::clamp(std::atof(winds.substr(at, end - at).c_str()), 0.0, 60.0)));
        at = end == std::string::npos ? winds.size() : end + 1;
    }
    if (o.tag.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-") != std::string::npos) { std::printf("--tag takes lower-case letters, digits and dashes\n"); return 2; }
    if (sub == "capture") {
        o.out_dir = option(rest, "--out", "");
        if (o.out_dir.empty()) { std::printf("usage: jage ocean capture --out dir [--scene open-sea|canal-city|coast] [--tier low|medium|high] [--weather calm,medium,rough] [--width w --height h] [--seconds s] [--frames n] [--foam f] [--roughness r] [--clarity m] [--deep r,g,b] [--tag name] [--lights n] [--zone-wind m/s,...] [--surf-height m] [--surf-wavelength m] [--surf-speed m/s] [--surf-band m] [--surf-reach m] [--surf-foam f] [--surf-variation 0..1] [--surf-breakup 0..1] [--surf-channels 0..1] [--surf-drying s] [--caustics 0..1] [--shafts 0..1] [--underwater-distortion 0..1] [--clear-sky hour] [--surf-time s] [--surf-lake] [--view ex,ey,ez,tx,ty,tz]\n"); return 2; }
        const std::string scene = option(rest, "--scene", "open-sea");
        if (scene == "canal-city") o.scene = AcceptanceScene::CanalCity;
        else if (scene == "coast") o.scene = AcceptanceScene::Coast;
        else if (scene != "open-sea") { std::printf("unknown scene %s: open-sea, canal-city or coast\n", scene.c_str()); return 2; }
        const std::string list = option(rest, "--weather", "calm,medium,rough");
        o.weathers.clear();
        for (std::uint32_t i = 0; i < 3; ++i) if (list.find(kWeatherNames[i]) != std::string::npos) o.weathers.push_back(i);
    } else {
        o.weathers = {1};
    }
    std::vector<CaptureShot> shots;
    std::string error;
    if (!capture_open_sea(o, shots, error)) { std::printf("ocean %.*s: %s\n", static_cast<int>(sub.size()), sub.data(), error.c_str()); return 1; }
    Array a;
    for (const CaptureShot& s : shots) {
        Object passes, low, high;
        for (const PassCost& p : s.passes) { passes.emplace_back(p.name, Value(p.gpu_ms)); low.emplace_back(p.name, Value(p.gpu_ms_p10)); high.emplace_back(p.name, Value(p.gpu_ms_p90)); }
        a.push_back(Value(Object{{"scene", Value(kSceneNames[static_cast<std::size_t>(o.scene)])}, {"weather", Value(o.scene == AcceptanceScene::OpenSea ? kWeatherNames[std::min(s.weather, 2u)] : "scene")}, {"path", Value(s.path)}, {"cpu_ms", Value(s.cpu_ms)}, {"gpu_ms", Value(s.gpu_ms)},
                                 {"water_gpu_ms", Value(s.water_gpu_ms)}, {"shading_gpu_ms", Value(s.shading_gpu_ms)}, {"zone_gpu_ms", Value(s.zone_gpu_ms)}, {"zone_seas", Value(static_cast<std::int64_t>(s.zone_seas))}, {"lens", Value(kLensNames[static_cast<std::size_t>(s.lens)])}, {"lens_height", Value(static_cast<double>(s.lens_height))}, {"significant_wave_height", Value(static_cast<double>(s.significant_wave_height))}, {"passes", Value(std::move(passes))}, {"passes_p10", Value(std::move(low))}, {"passes_p90", Value(std::move(high))}}));
    }
    std::printf("%s\n", core::json::write(Value(Object{{"tier", Value(option(rest, "--tier", "high"))}, {"width", Value(static_cast<std::int64_t>(o.width))}, {"height", Value(static_cast<std::int64_t>(o.height))}, {"lights", Value(static_cast<std::int64_t>(o.lights))}, {"zone_winds", Value(static_cast<std::int64_t>(o.zone_winds.size()))},
        {"surf_lake", Value(o.surf_lake)}, {"surf_time", Value(o.surf_time)}, {"shots", Value(std::move(a))}})).c_str());
    return 0;
}

// the ocean draws: the open sea in medium weather renders with its grid and the cascades of the high tier
bool probe_ocean_render() {
    r::DeviceDesc dd;
    dd.name = "ocean-render-probe";
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    if (!dev || dev->capabilities().backend == r::Backend::Null) return true;  // no GPU: the CPU probes cover the sea
    rn::Renderer rnd(*dev);
    std::string error;
    if (!rnd.init(error)) { core::emit(core::Severity::Error, "water", "renderer: " + error); return false; }
    attach_renderer(rnd);
    ecs::World w;
    CaptureOptions o;
    o.width = 160;
    o.height = 90;
    std::vector<std::uint8_t> first, second;
    bool ok = false;
    RenderStats st;
    (void)simulate_open_sea(w, 1, 60, kSceneHz, [&](ecs::World& world) {
        stage(world, AcceptanceScene::OpenSea, 60);
        const rn::RenderSettings s = settings_of(o.width, o.height, 2.0);
        scene::TransformSystem transforms;
        (void)transforms.update(world);
        ok = rnd.render_to_image(world, s, first, error);
        (void)transforms.update(world);
        // one moment is the same bits at the same frame of every history (exposure, scene clipmap, clouds): here twice the converged one
        for (int run = 0; run < 2; ++run) {
            ok = ok && rn::start_still(rnd, world, s, error);
            for (std::uint32_t f = 0; f < dev->frames_in_flight() + 2u; ++f) ok = ok && rnd.render_to_image(world, s, run == 0 ? first : second, error);
            weather::reset_cloud_history(rnd);
            for (std::uint32_t f = 0; f < weather::kCloudConvergedFrames; ++f) ok = ok && rnd.render_to_image(world, s, run == 0 ? first : second, error);
        }
        st = render_stats(rnd);
    });
    physics::release(w);
    csg::release(w);
    detach_renderer(rnd);
    if (!ok) { core::emit(core::Severity::Error, "water", "the open sea did not render: " + error); return false; }
    if (const std::string gpu = r::gpu_error_text(*dev); !gpu.empty()) { core::emit(core::Severity::Error, "water", gpu); return false; }
    if (st.surfaces == 0 || st.table_size != kReferenceSize || st.small_table_size != 256) { core::emit(core::Severity::Error, "water", "the ocean grid was not drawn at the high tier"); return false; }
    if (first != second) { core::emit(core::Severity::Error, "water", "two frames of one moment differ: " + r::moment_difference(first, second, o.width, nullptr, "ocean_render")); return false; }
    return true;
}

// the reflection per tier (manual 37, "Reflection per tier"): the probe at Low, the screen's at half and full resolution, each moment the same bits twice
bool probe_water_reflection() {
    r::DeviceDesc dd;
    dd.name = "water-reflection-probe";
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    if (!dev || dev->capabilities().backend == r::Backend::Null) return true;  // no GPU: nothing draws
    rn::Renderer rnd(*dev);
    std::string error;
    if (!rnd.init(error)) { core::emit(core::Severity::Error, "water", "renderer: " + error); return false; }
    attach_renderer(rnd);
    ecs::World w;
    CaptureOptions o;
    o.width = 160;
    o.height = 90;
    std::string failed;
    (void)simulate_open_sea(w, 1, 60, kSceneHz, [&](ecs::World& world) {
        stage(world, AcceptanceScene::OpenSea, 60);
        scene::TransformSystem transforms;
        (void)transforms.update(world);
        // the cloud layer: the volumetric clouds' history moves every frame
        ecs::Entity we;
        if (weather::find_weather(world, &we) != nullptr) world.get<weather::Weather>(we)->cloud_tier = weather::CloudTier::Layer;
        for (const rn::WaterWeatherTier tier : {rn::WaterWeatherTier::Low, rn::WaterWeatherTier::Medium, rn::WaterWeatherTier::High}) {
            rn::RenderSettings s = settings_of(o.width, o.height, 2.0);
            s.water_weather_tier = tier;
            std::vector<std::uint8_t> a, b, c;
            if (!rn::start_still(rnd, world, s, error)) { failed = "the open sea did not render: " + error; return; }
            for (std::uint32_t f = 0; f < dev->frames_in_flight() + 2u; ++f) if (!rnd.render_to_image(world, s, a, error)) { failed = "the open sea did not render: " + error; return; }
            if (!rnd.render_to_image(world, s, a, error) || !rnd.render_to_image(world, s, b, error) || !rnd.render_to_image(world, s, c, error)) { failed = "the open sea did not render: " + error; return; }
            if (const std::string gpu = r::gpu_error_text(*dev); !gpu.empty()) { failed = std::string(rn::water_weather_tier_name(tier)) + ": " + gpu; return; }
            const RenderStats st = render_stats(rnd);
            const std::uint32_t mode = tier == rn::WaterWeatherTier::Low ? 0u : tier == rn::WaterWeatherTier::Medium ? 1u : 2u, span = mode == 1 ? 2u : 1u;
            if (st.reflection != mode || (mode != 0 && st.reflection_width != (o.width + span - 1) / span)) failed = std::string(rn::water_weather_tier_name(tier)) + " drew reflection " + std::to_string(st.reflection) + " at " + std::to_string(st.reflection_width) + " texels";
            else if (b != c) {
                std::vector<std::uint8_t> d;
                const bool more = rnd.render_to_image(world, s, d, error);
                const std::string tier_name(rn::water_weather_tier_name(tier));
                failed = tier_name + ": two frames of one moment differ: " + r::moment_difference(b, c, o.width, more ? &d : nullptr, "water_reflection-" + tier_name);
            }
            if (!failed.empty()) return;
        }
    });
    physics::release(w);
    csg::release(w);
    detach_renderer(rnd);
    if (failed.empty()) failed = r::gpu_error_text(*dev);
    if (!failed.empty()) { core::emit(core::Severity::Error, "water", failed); return false; }
    return true;
}

// the flow lake (manual 37, "Flow fields") at 160 x 90 from the oblique camera: its field binds one texture, uploaded once, and a moment
// is the same bits twice; skipped without a native GPU
bool probe_water_flow() {
    r::DeviceDesc dd;
    dd.name = "water-flow-probe";
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    if (!dev || dev->capabilities().backend == r::Backend::Null) return true;
    rn::Renderer rnd(*dev);
    std::string error;
    if (!rnd.init(error)) { core::emit(core::Severity::Error, "water", "renderer: " + error); return false; }
    attach_renderer(rnd);
    std::string failed;
    {
        ecs::World w;
        std::vector<Boxes> meshes;
        const ecs::Entity lake = build_flow_lake(rnd, w, 20, OceanTier::Low, meshes);
        const ecs::Entity cam = w.create<scene::Transform, rn::Camera>();
        const FlowCamera& fc = kFlowCameras[2];
        w.get<scene::Transform>(cam)->position = fc.at;
        w.get<scene::Transform>(cam)->rotation = look_rotation({fc.look.x - fc.at.x, fc.look.y - fc.at.y, fc.look.z - fc.at.z});
        w.get<rn::Camera>(cam)->main = true;
        w.get<rn::Camera>(cam)->far_plane = 4000;
        (void)set_flow_field(w, lake, flow_lake_field());
        scene::TransformSystem transforms;
        (void)transforms.update(w);
        rn::RenderSettings s;
        s.width = 160;
        s.height = 90;
        s.time_seconds = 20;
        s.post = false;
        std::vector<std::uint8_t> a, b;
        if (!rnd.render_to_image(w, s, a, error) || !rnd.render_to_image(w, s, a, error) || !rnd.render_to_image(w, s, b, error)) failed = "the flow lake did not render: " + error;
        else if (const RenderStats st = render_stats(rnd); st.flow_fields != 1 || st.flow_uploads != 1) failed = "the flow lake bound " + std::to_string(st.flow_fields) + " fields after " + std::to_string(st.flow_uploads) + " uploads";
        else if (a != b) failed = "two frames of one moment differ: " + r::moment_difference(a, b, s.width, nullptr, "water_flow");
        for (const Boxes& m : meshes) { (void)rnd.destroy_mesh(m.mesh); (void)rnd.destroy_material(m.material); }
    }
    detach_renderer(rnd);
    if (failed.empty()) failed = r::gpu_error_text(*dev);
    if (!failed.empty()) { core::emit(core::Severity::Error, "water", failed); return false; }
    return true;
}

// a camera over, at and under a calm sea: where the lens is, and from inside a picture with the water's colour and no GPU error
bool probe_underwater() {
    r::DeviceDesc dd;
    dd.name = "underwater-probe";
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    if (!dev || dev->capabilities().backend == r::Backend::Null) return true;
    rn::Renderer rnd(*dev);
    std::string error;
    if (!rnd.init(error)) { core::emit(core::Severity::Error, "water", "renderer: " + error); return false; }
    attach_renderer(rnd);
    std::string failed;
    {
        ecs::World w;
        const ecs::Entity cam = w.create<scene::Transform, rn::Camera>();
        w.get<rn::Camera>(cam)->main = true;
        const ecs::Entity sea = w.create<scene::Transform, Ocean>();
        w.get<Ocean>(sea)->preset = OceanPreset::Calm;
        w.get<Ocean>(sea)->weather = WeatherLink::Manual;
        rn::RenderSettings s;
        s.width = 160;
        s.height = 90;
        s.time_seconds = 20;
        s.post = false;
        const std::pair<float, rn::WaterLens> cases[] = {{20.0f, rn::WaterLens::Air}, {0.0f, rn::WaterLens::AtSurface}, {-6.0f, rn::WaterLens::Under}};
        std::vector<std::uint8_t> px;
        for (const auto& [y, lens] : cases) {
            w.get<scene::Transform>(cam)->position = {0, y, 0};
            for (int k = 0; k < 3 && failed.empty(); ++k) if (!rnd.render_to_image(w, s, px, error)) failed = "the sea did not render: " + error;
            if (failed.empty() && render_stats(rnd).lens != lens) failed = "at " + std::to_string(y) + " m the lens is in state " + std::to_string(static_cast<int>(render_stats(rnd).lens));
        }
        const std::size_t mid = (std::size_t{45} * 160 + 80) * 4;
        if (failed.empty() && (px.size() < mid + 4 || px[mid + 2] <= px[mid])) failed = "the water around the camera is not blue";
    }
    detach_renderer(rnd);
    if (failed.empty()) failed = r::gpu_error_text(*dev);
    if (!failed.empty()) { core::emit(core::Severity::Error, "water", failed); return false; }
    return true;
}

// the water's shaders compile in the low profile without diagnostics: the material, the cascades' kernels, the pre-passes, the reflection
bool probe_water_shaders_low_profile() {
    const std::string lib = shaders::engine_library_path();
    struct Entry { const char* dir; const char* file; const char* entry; shaders::Stage stage; };
    static const Entry entries[] = {
        {"renderer", "water.slang", "vsMain", shaders::Stage::Vertex}, {"renderer", "water.slang", "fsMain0", shaders::Stage::Fragment},
        {"renderer", "water.slang", "fsMain3", shaders::Stage::Fragment}, {"renderer", "water.slang", "fsMain7", shaders::Stage::Fragment},
        {"renderer", "water.slang", "fsMain8", shaders::Stage::Fragment}, {"renderer", "water.slang", "fsMain15", shaders::Stage::Fragment},
        {"renderer", "water.slang", "fsMain16", shaders::Stage::Fragment}, {"renderer", "water.slang", "fsMain23", shaders::Stage::Fragment},
        {"renderer", "water.slang", "fsMain37", shaders::Stage::Fragment}, {"renderer", "water.slang", "fsMain39", shaders::Stage::Fragment}, {"renderer", "water.slang", "fsMain40", shaders::Stage::Fragment},
        {"renderer", "water_fall.slang", "vsMain", shaders::Stage::Vertex}, {"renderer", "water_fall.slang", "fsMain0", shaders::Stage::Fragment}, {"renderer", "water_fall.slang", "fsMain1", shaders::Stage::Fragment},
        {"water", "ocean.slang", "fsFrontDepthSided", shaders::Stage::Fragment},
        {"water", "ocean.slang", "csEvolve", shaders::Stage::Compute}, {"water", "ocean.slang", "csFftLines", shaders::Stage::Compute}, {"water", "ocean.slang", "csUnpack", shaders::Stage::Compute},
        {"water", "ocean.slang", "csDownsample", shaders::Stage::Compute}, {"water", "ocean.slang", "vsFrontDepth", shaders::Stage::Vertex}, {"water", "ocean.slang", "fsFrontDepth", shaders::Stage::Fragment},
        {"water", "ocean.slang", "vsFrontDepthNormal", shaders::Stage::Vertex}, {"water", "ocean.slang", "fsFrontDepthNormal", shaders::Stage::Fragment},
        {"water", "ocean.slang", "vsFrontDepthDry", shaders::Stage::Vertex}, {"water", "ocean.slang", "fsFrontDepthDry", shaders::Stage::Fragment}, {"water", "ocean.slang", "fsFrontDepthNormalDry", shaders::Stage::Fragment},
        {"renderer", "water_reflection.slang", "fsReflect", shaders::Stage::Fragment}};
    for (const Entry& e : entries) {
        shaders::CompileRequest req;
        req.source_path = platform::join(platform::join(lib, e.dir), e.file);
        req.search_paths = {platform::join(lib, "rhi"), platform::join(lib, "renderer")};
        req.entry = e.entry;
        req.stage = e.stage;
        req.target = shaders::Target::Spirv;
        req.profile = "low";
        const shaders::CompileResult r = shaders::compile(req);
        if (!r.ok || !r.non_uniform.empty() || !r.diagnostics.empty()) {
            core::emit(core::Severity::Error, "water", std::string(e.file) + " " + e.entry + " in the low profile: " + r.diagnostics);
            return false;
        }
    }
    return true;
}

int cmd_capture(std::span<const std::string_view> args) {
    return render_command(args.front(), args.subspan(1));
}

[[maybe_unused]] const bool g_registered = (link_world_stage(), true);

}  // namespace

namespace {
// The open sea of the stills after two seconds: the swell, the sky and its clouds, the floating bodies.
bool run_quality_sea(rn::Renderer& r, const rn::RenderSettings&, const rn::QualitySceneVisit& visit, std::string& error) {
    attach_renderer(r);
    const OpenSeaStage spec{OceanTier::Auto, 1, 2.0, 1280, 720, nullptr};
    const bool ok = stage_open_sea(r, spec, [&](ecs::World& world, rn::RenderSettings& s, std::uint32_t) { return visit(world, s); }, error);
    detach_renderer(r);
    return ok;
}

constexpr core::BenchParameter kOpenSeaParams[] = {
    {"weather", "medium", "calm, medium or rough"},
    {"seconds", "20", "simulation seconds before measuring"},
};

bool parse_weather(std::string_view name, std::uint32_t& out) noexcept {
    for (std::uint32_t i = 0; i < 3; ++i)
        if (name == kWeatherNames[i]) { out = i; return true; }
    return false;
}

core::BenchOutcome run_bench_open_sea(core::BenchSession& session, const void*, std::string& error) {
    std::uint32_t weather = 1;
    if (!parse_weather(session.text("weather"), weather)) {
        error = "weather is calm, medium or rough";
        return core::BenchOutcome::BadInput;
    }
    std::int64_t seconds = 0;
    if (!session.integer("seconds", 0, 3600, seconds, error)) return core::BenchOutcome::BadInput;
    rn::WaterWeatherTier tier = rn::WaterWeatherTier::High;
    const std::string_view water_tier = session.setup().tier == "deck" ? std::string_view("low") : std::string_view(session.setup().tier);
    if (!rn::parse_water_weather_tier(water_tier, tier)) {
        error = "unknown tier " + session.setup().tier;
        return core::BenchOutcome::BadInput;
    }

    const jobs::ScopedStart pool;
    core::BenchOutcome outcome = core::BenchOutcome::Failed;
    std::unique_ptr<r::Device> dev = rn::create_bench_device(session, outcome, error);
    if (!dev) return outcome;
    rn::Renderer rnd(*dev);
    if (!rnd.init(error)) return core::BenchOutcome::Failed;
    attach_renderer(rnd);
    const OpenSeaStage spec{static_cast<OceanTier>(tier), weather, static_cast<double>(seconds), session.setup().width, session.setup().height, nullptr};
    const bool ok = stage_open_sea(rnd, spec, [&](ecs::World& world, rn::RenderSettings& s, std::uint32_t) {
        outcome = rn::run_bench_frames(session, *dev, rnd, world, s, {}, error);
        return outcome == core::BenchOutcome::Ran;
    }, error);
    detach_renderer(rnd);
    if (!ok) return outcome == core::BenchOutcome::Unsupported ? core::BenchOutcome::Unsupported : core::BenchOutcome::Failed;
    return outcome;
}
}  // namespace

JAGE_QUALITY_SCENE("open-sea", "water", "the open sea of the stills: a swell under the sky with floating bodies", &run_quality_sea, "shadow_distance");
}  // namespace jage::water

JAGE_BENCH_SCENE({
    .name = "water/open-sea",
    .subsystem = "water",
    .product = "engine",
    .summary = "the open sea of manual 37 at MSAA 4 in a given weather and tier",
    .steps = 600,
    .warmup = 60,
    .width = 1280,
    .height = 720,
    .tiers = jage::renderer::kQualityTiers,
    .default_tier = "high",
    .parameters = jage::water::kOpenSeaParams,
    .run = &jage::water::run_bench_open_sea,
});

JAGE_TEST_SCENE_PROBE("ocean_render", "water", &jage::water::probe_ocean_render);
JAGE_TEST_SCENE_PROBE("water_shaders_low_profile", "water", &jage::water::probe_water_shaders_low_profile);
JAGE_TEST_SCENE_PROBE("water_reflection", "water", &jage::water::probe_water_reflection);
JAGE_TEST_SCENE_PROBE("water_flow", "water", &jage::water::probe_water_flow);
JAGE_TEST_SCENE_PROBE("underwater", "water", &jage::water::probe_underwater);

JAGE_REGISTER(::jage::core::command_parts, ::jage::core::CommandPart{"ocean", "capture", "--out dir [--scene open-sea|canal-city|coast] [--tier low|medium|high] [--weather calm,medium,rough] [--width w --height h] [--seconds s] [--frames n] [--foam f] [--roughness r] [--clarity m] [--deep r,g,b] [--tag name] [--lights n] [--zone-wind m/s,...] [--surf-height m] [--surf-wavelength m] [--surf-speed m/s] [--surf-band m] [--surf-reach m] [--surf-foam f] [--surf-variation 0..1] [--surf-breakup 0..1] [--surf-channels 0..1] [--surf-drying s] [--caustics 0..1] [--shafts 0..1] [--underwater-distortion 0..1] [--clear-sky hour] [--surf-time s] [--surf-lake] [--view ex,ey,ez,tx,ty,tz]", &jage::water::cmd_capture,
              {.values = "tier width height seconds frames foam roughness clarity deep tag lights zone-wind surf-height surf-wavelength surf-speed surf-band surf-reach surf-foam surf-variation surf-breakup surf-channels surf-drying caustics shafts underwater-distortion clear-sky surf-time view", .paths = "out", .flags = "surf-lake"}});
JAGE_REGISTER(::jage::core::command_parts, ::jage::core::CommandPart{"ocean", "gpu", "[--tier t] [--frames n] [--lights n]", &jage::water::cmd_capture});
JAGE_REGISTER(::jage::core::command_parts, ::jage::core::CommandPart{"ocean", "epoch", "[--preset p] [--tier t] [--days d] [--epochs n] [--frames n] [--zone-wind m/s,...] [--threads n] [--capture file]", &jage::water::cmd_capture,
              {.values = "days epochs", .paths = "capture"}});
JAGE_REGISTER(::jage::core::command_parts, ::jage::core::CommandPart{"ocean", "flow", "[--out dir] [--tier t] [--width w --height h] [--cameras low-sun,low-away,oblique,steep,shear,down-300,down-1300,beam] [--seconds s] [--motion n] [--cost blocks] [--block frames] [--replay rate] [--lamp] [--vessel] [--posts] [--tracks 0|12] [--surface-detail auto|low|full] [--mouth none|wide|narrow] [--basin-ripples scale,strength] [--stream-ripples scale,strength] [--field on|off|both]", &jage::water::cmd_capture,
              {.values = "cameras motion cost block replay tracks surface-detail mouth basin-ripples stream-ripples field", .flags = "lamp vessel posts"}});
JAGE_REGISTER(::jage::core::command_parts, ::jage::core::CommandPart{"ocean", "wake", "[--out dir] [--tier t] [--width w --height h] [--tracks 3|12] [--sequence n] [--frames n] [--camera name,...] [--wake-slope g] [--wake-foam g]", &jage::water::cmd_capture,
              {.values = "sequence camera wake-slope wake-foam"}});
JAGE_REGISTER(::jage::core::command_parts, ::jage::core::CommandPart{"ocean", "dry", "[--out dir] [--tier t] [--width w --height h] [--camera name,...] [--seconds s] [--frames n] [--volumes 0,10,300]", &jage::water::cmd_capture,
              {.values = "volumes"}});
JAGE_REGISTER(::jage::core::command_parts, ::jage::core::CommandPart{"ocean", "fall", "[--out dir] [--site lake,river,sea] [--camera name,...] [--parts sheet,pool,spray,wet] [--tier t] [--width w --height h] [--drop m] [--strands 0..1] [--seconds s] [--clip s] [--shade] [--sheer] [--count 1..8] [--frames n]", &jage::water::cmd_capture,
              {.values = "site parts drop strands clip count", .flags = "shade sheer"}});
