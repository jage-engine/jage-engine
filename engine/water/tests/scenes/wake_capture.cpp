// The wake stills and their cost (manual 37, "Wakes"): `jage ocean wake`, a 2000 x 400 m lake under a low sun with three vessels
// (or twelve), seen from the cameras of the acceptance, before and after, each followed by consecutive frames at 60 Hz.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/core/saturate.hpp"
#include "jage/core/probes.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/rendergraph/graph.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/transform.hpp"
#include "jage/water/capture.hpp"
#include "jage/weather/render.hpp"
#include "jage/weather/weather.hpp"
#include "wake_render.hpp"

namespace jage::water {
namespace {
namespace rn = renderer;
namespace r = rhi;
namespace rg = rendergraph;
using core::json::Array;
using core::json::Object;
using core::json::Value;

constexpr double kPi = 3.14159265358979323846;
constexpr std::uint32_t kHz = 30;
// the moment of the stills (s) and the sun's height over the horizon (degrees), the replay's golden look
constexpr double kStillSeconds = 120;
constexpr double kSunElevation = 3.6;

// A vessel of the stills: where it is at the still's moment, its heading, speed and rate of turn, its hull
struct Vessel { const char* name; double x, z; float heading, speed, turn, length, beam, bluntness, propeller, freeboard, draft; };
constexpr Vessel kVessels[3] = {
    {"cargo", 120, -70, 86, 5.0f, 0.12f, 110, 11.4f, 0.85f, 0.6f, 5, 3},
    {"long", 330, 95, 91, 5.8f, 0, 135, 14, 0.5f, 0.5f, 6, 4},
    {"launch", 60, 40, 86, 4.17f, 0, 14.9f, 4.08f, 0.15f, 0.5f, 1.5f, 0.9f}};
// nine more for the cost with twelve tracks: launches and work boats over the lake
constexpr Vessel kMore[9] = {
    {"m1", -700, -120, 88, 4.5f, 0.3f, 18, 5, 0.5f, 0.6f, 2, 1}, {"m2", -520, 130, 270, 6.0f, -0.5f, 10, 3, 0.2f, 0.9f, 1, 0.4f},
    {"m3", -380, -40, 95, 3.0f, 0, 40, 8, 0.7f, 0.5f, 3, 2}, {"m4", -60, -150, 80, 7.0f, 0.8f, 9, 3, 0.2f, 1.0f, 1, 0.4f},
    {"m5", 40, 160, 268, 4.0f, 0, 25, 6, 0.6f, 0.5f, 2, 1.2f}, {"m6", 520, -130, 92, 5.0f, -0.4f, 30, 7, 0.5f, 0.6f, 2.5f, 1.5f},
    {"m7", 640, 30, 275, 3.5f, 0.2f, 60, 10, 0.8f, 0.4f, 4, 2.5f}, {"m8", 760, 150, 85, 6.5f, 0, 14, 4, 0.3f, 0.8f, 1.2f, 0.5f},
    {"m9", 880, -60, 265, 4.8f, 0.6f, 20, 5, 0.4f, 0.7f, 2, 1}};

// the vessel `t` seconds after the still's moment along its arc
void advance(const Vessel& v, double t, double& x, double& z, double& heading) {
    const double h0 = static_cast<double>(v.heading) * kPi / 180.0, w = static_cast<double>(v.turn) * kPi / 180.0, u = static_cast<double>(v.speed);
    heading = h0 + w * t;
    x = v.x + (std::fabs(w) > 1e-12 ? u * (std::cos(h0) - std::cos(heading)) / w : u * t * std::sin(h0));
    z = v.z + (std::fabs(w) > 1e-12 ? u * (std::sin(heading) - std::sin(h0)) / w : u * t * std::cos(h0));
}

schema::Quat look_rotation(double fx, double fy, double fz) {
    const double len = std::sqrt(fx * fx + fy * fy + fz * fz);
    const double yaw = std::atan2(-fx / len, -fz / len), pitch = std::asin(std::clamp(fy / len, -1.0, 1.0));
    const double cy = std::cos(yaw / 2), sy = std::sin(yaw / 2), cp = std::cos(pitch / 2), sp = std::sin(pitch / 2);
    return {static_cast<float>(cy * sp), static_cast<float>(sy * cp), static_cast<float>(-sy * sp), static_cast<float>(cy * cp)};
}

// A camera of the stills: its position and where it looks, from the vessels at the still's moment
// rest_load: under 0 the cargo vessel moves, else it rests with its propeller at that load (0 moored)
struct Shot { std::string name; double at[3], look[3]; float rest_load = -1; float fov = 50; };
std::vector<Shot> shots_of() {
    std::vector<Shot> out;
    const auto fwd = [](const Vessel& v) { const double h = static_cast<double>(v.heading) * kPi / 180.0; return std::array<double, 2>{std::sin(h), std::cos(h)}; };
    const Vessel& cargo = kVessels[0];
    const Vessel& launch = kVessels[2];
    const auto lf = fwd(launch), cf = fwd(cargo);
    out.push_back({"launch-6m", {launch.x - 34 * lf[0], 6, launch.z - 34 * lf[1]}, {launch.x + 60 * lf[0], 0, launch.z + 60 * lf[1]}});
    out.push_back({"cargo-50m", {cargo.x - 160 * cf[0], 50, cargo.z - 160 * cf[1]}, {cargo.x - 30 * cf[0], 0, cargo.z - 30 * cf[1]}});
    out.push_back({"oblique-250m", {-60, 250, -460}, {200, 0, 10}});
    // the launch from 6 m up on her starboard quarter, into the sun's glitter; from 3 m up abeam; from 60 m up astern
    const double lr[2] = {lf[1], -lf[0]};
    out.push_back({"launch-quarter-6m", {launch.x - 30 * lf[0] + 6 * lr[0], 6, launch.z - 30 * lf[1] + 6 * lr[1]}, {launch.x + 50 * lf[0], 0, launch.z + 50 * lf[1]}});
    out.push_back({"launch-abeam-3m", {launch.x - 10 * lf[0] + 30 * lr[0], 3, launch.z - 10 * lf[1] + 30 * lr[1]}, {launch.x - 25 * lf[0], 0, launch.z - 25 * lf[1]}});
    out.push_back({"launch-60m", {launch.x - 90 * lf[0], 60, launch.z - 90 * lf[1]}, {launch.x - 15 * lf[0], 0, launch.z - 15 * lf[1]}});
    // 250 m from the cargo vessel straight astern, looking down its lane 30 degrees below the horizon
    out.push_back({"cargo-250m-astern", {cargo.x - 216.5 * cf[0], 125, cargo.z - 216.5 * cf[1]}, {cargo.x, 0, cargo.z}});
    out.push_back({"top-1300m", {60, 1300, 0.01}, {60, 0, 0}});
    out.push_back({"top-300m", {cargo.x - 120 * cf[0], 300, cargo.z - 120 * cf[1] + 0.01}, {cargo.x - 120 * cf[0], 0, cargo.z - 120 * cf[1]}});
    // the film's rise: 300 m up straight down over the cargo vessel's wake, 500 m of water filling the picture's height
    out.push_back({"rise-300m", {cargo.x - 200 * cf[0], 300, cargo.z - 200 * cf[1] + 0.01}, {cargo.x - 200 * cf[0], 0, cargo.z - 200 * cf[1]}, -1, 79.6f});
    // the tablet's tour view: 85 m up, 330 m from the cargo vessel, 25 degrees off its stern line, looking at it
    const double tour = (static_cast<double>(cargo.heading) + 180.0 - 25.0) * kPi / 180.0;
    out.push_back({"tour-330m", {cargo.x + 330 * std::sin(tour), 85, cargo.z + 330 * std::cos(tour)}, {cargo.x, 0, cargo.z}});
    // 15 m off the cargo vessel's starboard side, 3 m up, at its waterline towards the bow: moving, moored, at rest under full load
    const double right[2] = {cf[1], -cf[0]}, side = 0.5 * static_cast<double>(cargo.beam);
    // the bow wave: 8 m up, 25 m off the cargo vessel's starboard bow quarter, looking at its stem at the waterline
    const double bow = 0.5 * static_cast<double>(cargo.length);
    out.push_back({"bow-8m", {cargo.x + right[0] * (side + 25) + (bow - 20) * cf[0], 8, cargo.z + right[1] * (side + 25) + (bow - 20) * cf[1]},
                   {cargo.x + right[0] * side * 0.5 + (bow - 4) * cf[0], 0.3, cargo.z + right[1] * side * 0.5 + (bow - 4) * cf[1]}});
    for (const float rest : {-1.0f, 0.0f, 1.0f})
        out.push_back({rest < 0 ? "waterline-3m" : rest == 0 ? "waterline-3m-rest" : "waterline-3m-load", {cargo.x + right[0] * (side + 15) - 8 * cf[0], 3, cargo.z + right[1] * (side + 15) - 8 * cf[1]},
                       {cargo.x + right[0] * side + 22 * cf[0], 0.2, cargo.z + right[1] * side + 22 * cf[1]}, rest});
    // the cargo vessel at rest under full load (casting off) from 50 m up astern, as cargo-50m
    Shot casting_off = out[1];
    casting_off.name = "cargo-50m-load";
    casting_off.rest_load = 1;
    out.push_back(casting_off);
    return out;
}

struct Scene {
    ecs::Entity camera, sky;
    std::vector<ecs::Entity> hulls;
    std::vector<std::uint64_t> meshes, materials;
};

// A hull as a unit prism (x across, y up, z forward, each from -0.5 to 0.5) whose bow tapers to the stem over a share of the length
// the bluntness sets; flat faces, the Transform's scale gives beam, height and length.
std::uint64_t hull_mesh(rn::Renderer& rnd, float bluntness) {
    const std::uint64_t mesh = rnd.create_mesh("wake-hull");
    rn::DynamicMesh* dm = rnd.dynamic_mesh(mesh);
    if (dm == nullptr) return mesh;
    const float bow = 0.5f - (0.04f + 0.18f * (1.0f - bluntness));
    const float outline[5][2] = {{-0.5f, -0.5f}, {0.5f, -0.5f}, {0.5f, bow}, {0.0f, 0.5f}, {-0.5f, bow}};
    std::vector<schema::Vec3> p, n;
    std::vector<schema::Vec2> uv;
    std::vector<schema::Vec4> t;
    std::vector<std::uint32_t> idx;
    const auto face = [&](std::initializer_list<schema::Vec3> corners) {
        const std::vector<schema::Vec3> c(corners);
        const schema::Vec3 a{c[1].x - c[0].x, c[1].y - c[0].y, c[1].z - c[0].z}, b{c[2].x - c[0].x, c[2].y - c[0].y, c[2].z - c[0].z};
        schema::Vec3 nn{a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
        const float l = std::sqrt(nn.x * nn.x + nn.y * nn.y + nn.z * nn.z);
        nn = {nn.x / l, nn.y / l, nn.z / l};
        const auto base = static_cast<std::uint32_t>(p.size());
        for (const schema::Vec3& q : c) { p.push_back(q); n.push_back(nn); uv.push_back({q.x + q.z, q.y}); t.push_back({1, 0, 0, 1}); }
        for (std::uint32_t k = 1; k + 1 < c.size(); ++k) idx.insert(idx.end(), {base, base + k, base + k + 1});
    };
    for (int i = 0; i < 5; ++i) {
        const float* a = outline[i];
        const float* b = outline[(i + 1) % 5];
        face({{a[0], -0.5f, a[1]}, {a[0], 0.5f, a[1]}, {b[0], 0.5f, b[1]}, {b[0], -0.5f, b[1]}});
    }
    face({{outline[4][0], 0.5f, outline[4][1]}, {outline[3][0], 0.5f, outline[3][1]}, {outline[2][0], 0.5f, outline[2][1]}, {outline[1][0], 0.5f, outline[1][1]}, {outline[0][0], 0.5f, outline[0][1]}});
    face({{outline[0][0], -0.5f, outline[0][1]}, {outline[1][0], -0.5f, outline[1][1]}, {outline[2][0], -0.5f, outline[2][1]}, {outline[3][0], -0.5f, outline[3][1]}, {outline[4][0], -0.5f, outline[4][1]}});
    dm->clear();
    (void)dm->set_index_format(rn::IndexFormat::UInt32);
    (void)dm->set_positions(p);
    (void)dm->set_normals(n);
    (void)dm->set_tangents(t);
    (void)dm->set_uvs(0, uv);
    dm->set_submesh_count(1);
    (void)dm->set_indices(idx, 0);
    return mesh;
}

// the lake, weather and sky of the replay's golden look, the sun 3.6 degrees up towards +x (without the look's fill light: on water
// it draws a second glitter path), an ambient, the camera, the hulls (dark red, black, grey, the others brown)
Scene build(ecs::World& w, rn::Renderer& rnd, std::uint32_t vessels, OceanTier tier, float wake_slope = 1, float wake_foam = 1) {
    link_water_components();
    rn::link_renderer_components();
    Scene sc;
    const ecs::Entity lake = w.create<scene::Transform, Water>();
    w.get<scene::Transform>(lake)->position = {0, -2, 0};
    Water& wa = *w.get<Water>(lake);
    wa.size = {2000, 4, 400};
    wa.clarity = 2;
    wa.roughness = 0.03f;
    wa.foam = 0;
    wa.deep_color = {0.16f, 0.2f, 0.2f, 1};
    wa.shallow_color = {0.22f, 0.26f, 0.24f, 1};
    wa.flow_cycle = 6;
    // the fine ripple band the film's water draws above Low (manual 37, "Fine ripples")
    wa.detail = 1;
    wa.wake_slope = wake_slope;
    wa.wake_foam = wake_foam;
    const ecs::Entity we = w.create<weather::Weather>();
    weather::Weather& wt = *w.get<weather::Weather>(we);
    wt.preset = weather::WeatherPreset::Custom;
    wt.wind_speed = 1.5f;
    wt.wind_direction = 270;
    wt.cloud_coverage = 0.3f;
    wt.cloud_density = 0.35f;
    wt.cirrus = 0.6f;
    wt.cloud_altitude = 3000;
    wt.cloud_thickness = 500;
    wt.seed = 11;
    wt.fog_density = 0.00002f;
    wt.fog_layer_density = 0.00004f;
    wt.fog_layer_height = 150;
    wt.fog_layer_albedo = 0.99f;
    wt.tier = static_cast<weather::WaterWeatherTier>(tier);
    sc.sky = w.create<weather::Sky>();
    weather::Sky& sky = *w.get<weather::Sky>(sc.sky);
    sky.sun_peak_elevation = 50;
    sky.star_brightness = 0.5f;
    const auto step = core::saturate_cast<std::uint64_t>(kStillSeconds * kHz);
    // the evening hour whose sun stands 3.6 degrees up, then the arc turned so the sun stands towards +x
    double lo = 12, hi = 21;
    for (int i = 0; i < 40; ++i) {
        sky.time_of_day = static_cast<float>((lo + hi) / 2);
        const weather::Frame f = weather::frame(w, step, kHz, kStillSeconds);
        (std::asin(static_cast<double>(f.sun.y)) * 180.0 / kPi > kSunElevation ? lo : hi) = (lo + hi) / 2;
    }
    const weather::Frame f0 = weather::frame(w, step, kHz, kStillSeconds);
    sky.sun_azimuth += static_cast<float>((std::atan2(static_cast<double>(f0.sun.x), static_cast<double>(f0.sun.z)) - kPi / 2) * 180.0 / kPi);
    sky.exposure_ev100 = 11.6f;
    const weather::Frame fr = weather::frame(w, step, kHz, kStillSeconds);
    const ecs::Entity sun = w.create<scene::Transform, rn::Light>();
    w.get<scene::Transform>(sun)->rotation = look_rotation(-static_cast<double>(fr.sun.x), -static_cast<double>(fr.sun.y), -static_cast<double>(fr.sun.z));
    rn::Light& l = *w.get<rn::Light>(sun);
    l.kind = rn::LightKind::Directional;
    const float peak = std::max({fr.sun_color.x, fr.sun_color.y, fr.sun_color.z, 1e-4f});
    l.intensity = peak;
    l.color = {fr.sun_color.x / peak, fr.sun_color.y / peak, fr.sun_color.z / peak, 1};
    l.shadows = true;
    w.get<weather::Sky>(sc.sky)->sun = schema::EntityRef{sun.id()};
    const ecs::Entity env = w.create<rn::Environment>();
    rn::Environment& e = *w.get<rn::Environment>(env);
    e.sun = schema::EntityRef{sun.id()};
    e.ambient_mode = rn::AmbientMode::Trilight;
    e.ambient_sky_color = {0.42f, 0.42f, 0.46f, 1};
    e.ambient_equator_color = {0.62f, 0.46f, 0.30f, 1};
    e.ambient_ground_color = {0.06f, 0.05f, 0.05f, 1};
    sc.camera = w.create<scene::Transform, rn::Camera>();
    rn::Camera& c = *w.get<rn::Camera>(sc.camera);
    c.fov = 50;
    c.far_plane = 8000;
    c.near_plane = 0.3f;
    c.main = true;
    constexpr float kPaint[4][3] = {{0.16f, 0.035f, 0.03f}, {0.035f, 0.035f, 0.04f}, {0.42f, 0.44f, 0.47f}, {0.2f, 0.16f, 0.09f}};
    for (std::uint32_t i = 0; i < vessels; ++i) {
        const Vessel& v = i < 3 ? kVessels[i] : kMore[i - 3];
        sc.meshes.push_back(hull_mesh(rnd, v.bluntness));
        rn::RuntimeMaterial m("Lit");
        const float* paint = kPaint[std::min(i, 3u)];
        (void)m.set_color("_BaseColor", {paint[0], paint[1], paint[2], 1});
        (void)m.set_float("_Smoothness", 0.35f);
        sc.materials.push_back(rnd.create_material("wake-hull", m));
        const ecs::Entity h = w.create<scene::Transform, rn::MeshRenderer>();
        w.get<scene::Transform>(h)->scale = {v.beam, v.freeboard + v.draft, v.length};
        rn::MeshRenderer& mr = *w.get<rn::MeshRenderer>(h);
        mr.mesh.id = rn::Renderer::submesh_id(sc.meshes.back(), 0);
        mr.material.id = sc.materials.back();
        sc.hulls.push_back(h);
    }
    return sc;
}
void release(rn::Renderer& rnd, const Scene& sc) {
    for (const std::uint64_t m : sc.meshes) (void)rnd.destroy_mesh(m);
    for (const std::uint64_t m : sc.materials) (void)rnd.destroy_material(m);
}

// the vessels' poses and tracks `t` seconds after the still's moment (a vessel at rest keeps its place and draws its contact band)
void pose(ecs::World& w, const Scene& sc, std::uint32_t vessels, double t, bool tracks, float cargo_rest_load) {
    clear_wakes(w);
    for (std::uint32_t i = 0; i < vessels; ++i) {
        const Vessel& v = i < 3 ? kVessels[i] : kMore[i - 3];
        const bool rest = cargo_rest_load >= 0 && i == 0;
        double x = v.x, z = v.z, h = static_cast<double>(v.heading) * kPi / 180.0;
        if (!rest) advance(v, t, x, z, h);
        scene::Transform& tr = *w.get<scene::Transform>(sc.hulls[i]);
        tr.position = {static_cast<float>(x), 0.5f * (v.freeboard - v.draft), static_cast<float>(z)};
        tr.rotation = {0, static_cast<float>(std::sin(h / 2)), 0, static_cast<float>(std::cos(h / 2))};
        if (tracks)
            submit_wake(w, steady_wake(x, z, static_cast<float>(h * 180.0 / kPi), rest ? 0.0f : v.speed, rest ? 0.0f : v.turn, 60, kStillSeconds + t, v.length, v.beam, v.bluntness, v.propeller, rest ? cargo_rest_load : 1.0f));
    }
}

rn::RenderSettings settings(const WakeCaptureOptions& o, double t) {
    rn::RenderSettings s;
    s.width = o.width;
    s.height = o.height;
    s.msaa = 4;
    s.shadow_distance = 400;
    s.time_seconds = kStillSeconds + t;
    s.post = false;
    s.water_weather_tier = static_cast<rn::WaterWeatherTier>(o.tier);
    return s;
}

bool write_png(const std::string& path, std::uint32_t w, std::uint32_t h, std::vector<std::uint8_t> px, std::string& error) {
    assets::Image img;
    img.width = w;
    img.height = h;
    img.pixels = std::move(px);
    if (platform::write_file(path, assets::encode_png(img))) return true;
    error = "cannot write " + path;
    return false;
}

// the value `share` of the way up the sorted values (0.5 the median, 0.1 the tenth percentile: frames another process's GPU work
// did not interrupt)
double quantile(std::vector<double> v, double share) {
    if (v.empty()) return 0.0;
    const auto at = core::saturate_cast<std::ptrdiff_t>(share * static_cast<double>(v.size() - 1));
    std::nth_element(v.begin(), v.begin() + at, v.end());
    return v[static_cast<std::size_t>(at)];
}
double median(const std::vector<double>& v) { return quantile(v, 0.5); }
}  // namespace

bool capture_wakes(const WakeCaptureOptions& o, std::vector<WakeShot>& out, std::string& error) {
    r::DeviceDesc dd;
    dd.name = "wake-capture";
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    if (!dev || dev->capabilities().backend == r::Backend::Null) { error = "a native graphics device is required"; return false; }
    rn::Renderer rnd(*dev);
    if (!rnd.init(error)) return false;
    attach_renderer(rnd);
    if (!o.out_dir.empty() && !platform::create_directories(o.out_dir)) { error = "cannot create " + o.out_dir; return false; }
    const std::uint32_t vessels = o.tracks >= 12 ? 12u : 3u;
    constexpr const char* kTiers[4] = {"auto", "low", "medium", "high"};
    const std::string tier = kTiers[static_cast<std::size_t>(o.tier)];
    {
        ecs::World w;
        const Scene sc = build(w, rnd, vessels, o.tier, o.wake_slope, o.wake_foam);
        pose(w, sc, vessels, 0, false, -1);
        scene::TransformSystem transforms;
        for (const Shot& shot : shots_of()) {
            if (!o.cameras.empty() && std::find(o.cameras.begin(), o.cameras.end(), shot.name) == o.cameras.end()) continue;
            scene::Transform& ct = *w.get<scene::Transform>(sc.camera);
            ct.position = {static_cast<float>(shot.at[0]), static_cast<float>(shot.at[1]), static_cast<float>(shot.at[2])};
            ct.rotation = look_rotation(shot.look[0] - shot.at[0], shot.look[1] - shot.at[1], shot.look[2] - shot.at[2]);
            w.get<rn::Camera>(sc.camera)->fov = shot.fov;
            WakeShot ws;
            ws.camera = shot.name;
            const std::string stem = o.out_dir.empty() ? std::string() : platform::join(o.out_dir, "wake-" + shot.name + "-" + tier + (vessels == 12 ? "-12" : ""));
            std::vector<std::uint8_t> px;
            // before and after, each the volumetric clouds' converged frame; after it the consecutive frames at 60 Hz
            for (const bool tracks : {false, true}) {
                pose(w, sc, vessels, 0, tracks, shot.rest_load);
                (void)transforms.update(w);
                if (!rnd.render_to_image(w, settings(o, 0), px, error)) return false;
                (void)transforms.update(w);
                weather::reset_cloud_history(rnd);
                for (std::uint32_t f = 0; f < weather::kCloudConvergedFrames; ++f) if (!rnd.render_to_image(w, settings(o, 0), px, error)) return false;
                if (!stem.empty() && !write_png(stem + (tracks ? "-after.png" : "-before.png"), o.width, o.height, px, error)) return false;
            }
            for (std::uint32_t k = 1; k <= o.sequence && !stem.empty(); ++k) {
                const double t = static_cast<double>(k) / 60.0;
                pose(w, sc, vessels, t, true, shot.rest_load);
                (void)transforms.update(w);
                if (!rnd.render_to_image(w, settings(o, t), px, error)) return false;
                if (!write_png(stem + "-f" + std::to_string(k) + ".png", o.width, o.height, px, error)) return false;
            }
            ws.path = stem.empty() ? std::string() : stem + "-after.png";
            // the cost: blocks of frames with and without the tracks in turn through one graph, so the GPU's clock moves both alike
            if (o.timing_frames > 0) {
                r::TextureDesc td;
                td.width = o.width;
                td.height = o.height;
                td.format = r::Format::RGBA16Float;
                td.usage = r::TextureUsage::CopyDest | r::TextureUsage::CopySource;
                td.name = "wake-capture-target";
                const r::TextureHandle target = dev->create_texture(td);
                rg::Graph graph(*dev);
                graph.set_gpu_timing(rg::GpuTiming::On);
                std::vector<double> frame[2], wake[2], shading[2], water[2], wall[2];
                // blocks of frames without and with the tracks in turn: a pass's timestamps resolve frames later, so a block's first
                // frames (whose timings are the other block's passes) are left out
                constexpr std::uint32_t kBlock = 30, kSettle = 8;
                const std::uint32_t blocks = std::max(1u, o.timing_frames / (kBlock - kSettle));
                for (std::uint32_t f = 0; f < blocks * 2 * kBlock; ++f) {
                    const std::size_t with = (f / kBlock) & 1u;
                    pose(w, sc, vessels, 0, with != 0, shot.rest_load);
                    (void)transforms.update(w);
                    const std::int64_t t0 = platform::monotonic_ns();
                    dev->begin_frame();
                    graph.begin();
                    const rg::TextureId id = graph.import_texture(target, r::ResourceState::Common, "wake-capture-target");
                    rnd.render(w, graph, id, settings(o, 0));
                    graph.export_resource(id, r::ResourceState::Common);
                    if (!graph.compile()) { error = "render graph did not compile"; break; }
                    graph.execute();
                    dev->end_frame();
                    // the frame's wall time to the GPU's end: what the timestamps of overlapping passes cannot tell
                    dev->wait_idle();
                    const double wall_ms = static_cast<double>(platform::monotonic_ns() - t0) / 1e6;
                    std::uint64_t all = 0, wk = 0, sh = 0, wt = 0;
                    for (const rg::PassStats& p : graph.frame_data().passes) {
                        all += p.gpu_ns;
                        if (p.name.starts_with("water-wake")) wk += p.gpu_ns;
                        if (p.name.starts_with("water-")) wt += p.gpu_ns;
                        if (p.name == "forward-transparent") sh += p.gpu_ns;
                    }
                    if (f % kBlock < kSettle || all == 0) continue;
                    frame[with].push_back(static_cast<double>(all) / 1e6);
                    wall[with].push_back(wall_ms);
                    wake[with].push_back(static_cast<double>(wk) / 1e6);
                    shading[with].push_back(static_cast<double>(sh) / 1e6);
                    water[with].push_back(static_cast<double>(wt) / 1e6);
                }
                dev->wait_idle();
                ws.gpu_ms = median(frame[1]);
                ws.before_gpu_ms = median(frame[0]);
                ws.wake_gpu_ms = median(wake[1]);
                ws.shading_gpu_ms = median(shading[1]);
                ws.before_shading_gpu_ms = median(shading[0]);
                ws.water_gpu_ms = median(water[1]);
                ws.wall_ms = median(wall[1]);
                ws.before_wall_ms = median(wall[0]);
                ws.gpu_ms_p10 = quantile(frame[1], 0.1);
                ws.before_gpu_ms_p10 = quantile(frame[0], 0.1);
                ws.wake_gpu_ms_p10 = quantile(wake[1], 0.1);
                ws.shading_gpu_ms_p10 = quantile(shading[1], 0.1);
                ws.before_shading_gpu_ms_p10 = quantile(shading[0], 0.1);
                ws.before_water_gpu_ms = median(water[0]);
                ws.frames = static_cast<std::uint32_t>(frame[1].size());
                graph.release();
                dev->destroy(target);
            }
            ws.tracks = render_stats(rnd).wake_tracks;
            out.push_back(ws);
            if (!error.empty()) break;
        }
        release(rnd, sc);
    }
    detach_renderer(rnd);
    if (const std::string gpu = r::gpu_error_text(*dev); !gpu.empty()) { error = gpu; return false; }
    return error.empty();
}

namespace {
// the wake field draws: no wake texture or pass without tracks; the stills' three tracks from above at 320 x 180 drawn into both levels,
// one moment the same bits twice; a track out of view draws nothing and runs no pass
bool probe_water_wake() {
    r::DeviceDesc dd;
    dd.name = "water-wake-probe";
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    if (!dev || dev->capabilities().backend == r::Backend::Null) return true;
    rn::Renderer rnd(*dev);
    std::string error;
    if (!rnd.init(error)) { core::emit(core::Severity::Error, "water", "renderer: " + error); return false; }
    attach_renderer(rnd);
    bool ok = true;
    std::vector<std::uint8_t> first, second;
    RenderStats none, some, culled;
    std::vector<std::uint8_t> culled_frame;
    std::uint32_t passes_before = 0;
    {
        ecs::World w;
        WakeCaptureOptions o;
        o.width = 320;
        o.height = 180;
        const Scene sc = build(w, rnd, 3, OceanTier::High);
        // the top view: all three vessels in view
        Shot top;
        for (const Shot& shot : shots_of()) if (shot.name == "top-1300m") top = shot;
        scene::Transform& ct = *w.get<scene::Transform>(sc.camera);
        ct.position = {static_cast<float>(top.at[0]), static_cast<float>(top.at[1]), static_cast<float>(top.at[2])};
        ct.rotation = look_rotation(top.look[0] - top.at[0], top.look[1] - top.at[1], top.look[2] - top.at[2]);
        scene::TransformSystem transforms;
        pose(w, sc, 3, 0, false, -1);
        (void)transforms.update(w);
        ok = rnd.render_to_image(w, settings(o, 0), first, error) && rnd.render_to_image(w, settings(o, 0), first, error);
        none = render_stats(rnd);
        pose(w, sc, 3, 0, true, -1);
        for (int run = 0; run < 2 && ok; ++run) {
            weather::reset_cloud_history(rnd);
            for (std::uint32_t f = 0; f < weather::kCloudConvergedFrames && ok; ++f) ok = rnd.render_to_image(w, settings(o, 0), run == 0 ? first : second, error);
        }
        some = render_stats(rnd);
        // a vessel 5 km off, out of view: drawn into no level and no pass a frame
        clear_wakes(w);
        submit_wake(w, steady_wake(5000, 5000, 90, 5.7f, 0, 60, kStillSeconds, 12, 3.5f, 0.3f, 0.8f));
        ok = ok && rnd.render_to_image(w, settings(o, 0), culled_frame, error);
        passes_before = render_stats(rnd).wake_passes;
        ok = ok && rnd.render_to_image(w, settings(o, 0), culled_frame, error);
        culled = render_stats(rnd);
        release(rnd, sc);
    }
    detach_renderer(rnd);
    if (!ok) { core::emit(core::Severity::Error, "water", "the wake scene did not render: " + error); return false; }
    if (const std::string gpu = r::gpu_error_text(*dev); !gpu.empty()) { core::emit(core::Severity::Error, "water", gpu); return false; }
    if (none.wake_textures || none.wake_passes != 0) { core::emit(core::Severity::Error, "water", "a lake without wake tracks made a wake texture or pass"); return false; }
    if (some.wake_tracks != 3 || some.wake_texels != wake_shape(OceanTier::High).fine.texels) { core::emit(core::Severity::Error, "water", "the three wake tracks were not drawn at the high tier"); return false; }
    if (first != second) { core::emit(core::Severity::Error, "water", "two frames of one moment with wakes differ: " + r::moment_difference(first, second, 320, nullptr, "water_wake")); return false; }
    if (culled.wake_tracks != 0 || culled.wake_levels != 0 || culled.wake_passes != passes_before) { core::emit(core::Severity::Error, "water", "a wake track out of view was drawn or ran a pass"); return false; }
    return true;
}
}  // namespace

namespace detail {
int wake_command(std::span<const std::string_view> rest) {
    const auto option = [&](std::string_view name, std::string_view fallback) {
        for (std::size_t i = 0; i + 1 < rest.size(); ++i) if (rest[i] == name) return std::string(rest[i + 1]);
        return std::string(fallback);
    };
    WakeCaptureOptions o;
    const std::string t = option("--tier", "high");
    o.tier = t == "low" ? OceanTier::Low : t == "medium" ? OceanTier::Medium : OceanTier::High;
    o.out_dir = option("--out", "");
    o.width = static_cast<std::uint32_t>(std::max(16, std::atoi(option("--width", "1920").c_str())));
    o.height = static_cast<std::uint32_t>(std::max(16, std::atoi(option("--height", "1080").c_str())));
    o.tracks = static_cast<std::uint32_t>(std::atoi(option("--tracks", "3").c_str()));
    o.sequence = static_cast<std::uint32_t>(std::clamp(std::atoi(option("--sequence", "5").c_str()), 0, 60));
    o.timing_frames = static_cast<std::uint32_t>(std::clamp(std::atoi(option("--frames", "0").c_str()), 0, 10000));
    const std::string cams = option("--camera", "");
    for (std::size_t at = 0; at < cams.size();) {
        const std::size_t end = cams.find(',', at);
        o.cameras.push_back(cams.substr(at, end == std::string::npos ? std::string::npos : end - at));
        at = end == std::string::npos ? cams.size() : end + 1;
    }
    o.wake_slope = std::clamp(static_cast<float>(std::atof(option("--wake-slope", "1").c_str())), 0.0f, 4.0f);
    o.wake_foam = std::clamp(static_cast<float>(std::atof(option("--wake-foam", "1").c_str())), 0.0f, 4.0f);
    if (o.tracks != 3 && o.tracks != 12) { std::printf("--tracks takes 3 or 12\n"); return 2; }
    if (o.out_dir.empty() && o.timing_frames == 0) { std::printf("usage: jage ocean wake [--out dir] [--tier low|medium|high] [--width w --height h] [--tracks 3|12] [--sequence n] [--frames n] [--camera name,...] [--wake-slope g] [--wake-foam g]\n"); return 2; }
    std::vector<WakeShot> shots;
    std::string error;
    if (!capture_wakes(o, shots, error)) { std::printf("ocean wake: %s\n", error.c_str()); return 1; }
    Array a;
    for (const WakeShot& s : shots)
        a.push_back(Value(Object{{"camera", Value(s.camera)}, {"path", Value(s.path)}, {"tracks", Value(static_cast<std::int64_t>(s.tracks))}, {"frames", Value(static_cast<std::int64_t>(s.frames))},
                                 {"gpu_ms", Value(s.gpu_ms)}, {"gpu_ms_without", Value(s.before_gpu_ms)}, {"wake_gpu_ms", Value(s.wake_gpu_ms)}, {"water_gpu_ms", Value(s.water_gpu_ms)},
                                 {"water_gpu_ms_without", Value(s.before_water_gpu_ms)}, {"shading_gpu_ms", Value(s.shading_gpu_ms)}, {"shading_gpu_ms_without", Value(s.before_shading_gpu_ms)},
                                 {"wall_ms", Value(s.wall_ms)}, {"wall_ms_without", Value(s.before_wall_ms)}, {"gpu_ms_p10", Value(s.gpu_ms_p10)}, {"gpu_ms_without_p10", Value(s.before_gpu_ms_p10)}, {"wake_gpu_ms_p10", Value(s.wake_gpu_ms_p10)},
                                 {"shading_gpu_ms_p10", Value(s.shading_gpu_ms_p10)}, {"shading_gpu_ms_without_p10", Value(s.before_shading_gpu_ms_p10)}}));
    std::printf("%s\n", core::json::write(Value(Object{{"tier", Value(t)}, {"width", Value(static_cast<std::int64_t>(o.width))}, {"height", Value(static_cast<std::int64_t>(o.height))}, {"shots", Value(std::move(a))}})).c_str());
    return 0;
}
}  // namespace detail
}  // namespace jage::water

JAGE_TEST_SCENE_PROBE("water_wake", "water", &jage::water::probe_water_wake);
