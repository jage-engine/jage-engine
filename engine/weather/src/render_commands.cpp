// The sky and weather renderer's commands (manual 38, "Captures"): the stills of the sky by stage, camera, hour and weather with their
// CPU and GPU cost per pass, camera paths, contact sheets, and the test-scene probes that draw the sky and the world stage.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "numeric_options.hpp"
#include "jage/assets/image.hpp"
#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/core/saturate.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/probes.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/post.hpp"
#include "jage/renderer/quality.hpp"
#include "jage/renderer/scene_clipmap.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/renderer/project_assets.hpp"
#include "jage/rendergraph/graph.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/transform.hpp"
#include "jage/weather/render.hpp"

namespace jage::weather {
namespace {
namespace rn = renderer;
namespace r = rhi;
namespace rg = rendergraph;
using core::json::Array;
using core::json::Object;
using core::json::Value;

constexpr double kPi = 3.14159265358979323846;
constexpr const char* kTierNames[4] = {"auto", "layer", "volumetric", "off"};
constexpr const char* kCameraNames[kCaptureCameras] = {"stage", "horizon", "lookup-45", "lookup-90", "above-600", "above-2600", "above-3600", "above-8000", "forest", "interior", "sun"};
constexpr const char* kWeatherNames[5] = {"clear", "scattered", "overcast", "rain", "storm"};
constexpr const char* kQualityNames[4] = {"auto", "low", "medium", "high"};
constexpr const char* kOffNames[17] = {"clouds", "fog", "tier", "night", "milky-way", "stars", "shafts", "overhead-map", "rain-drops", "rain-impacts", "wetness", "detail", "near", "alto", "cirrus", "far-deck", "cloud-shadows"};
// the stills' camera: 2 m above the ground at the origin, looking along -z and 20 degrees up, the sun 22 degrees to the right of it
constexpr float kCameraHeight = 2.0f;
constexpr float kPitchDegrees = 20.0f;
constexpr float kSunBearingDegrees = 22.0f;
constexpr std::uint64_t kPostProfile = 0x5EA7'C0DE'0000'0796ull;
constexpr double kPathHz = 60;

schema::Quat look_rotation(Vec3 forward) {
    // the rotation taking -z (where cameras and lights look) to `forward`: yaw, then pitch, no roll
    const float len = std::sqrt(forward.x * forward.x + forward.y * forward.y + forward.z * forward.z);
    const Vec3 f{forward.x / len, forward.y / len, forward.z / len};
    const float yaw = std::atan2(-f.x, -f.z), pitch = std::asin(std::clamp(f.y, -1.0f, 1.0f));
    const float cy = std::cos(yaw / 2), sy = std::sin(yaw / 2), cp = std::cos(pitch / 2), sp = std::sin(pitch / 2);
    return {cy * sp, sy * cp, -sy * sp, cy * cp};
}

// the azimuth that turns the sky's arc so the sun of `hours` stands `bearing` degrees right of -z
float azimuth_for(const Sky& sky, double hours, float bearing) {
    Sky probe = sky;
    probe.sun_azimuth = 0;
    const Vec3 d = sun_direction(probe, hours);
    const double have = std::atan2(static_cast<double>(d.z), static_cast<double>(d.x)) * 180.0 / kPi;
    const double want = std::atan2(-std::cos(static_cast<double>(bearing) * kPi / 180.0), std::sin(static_cast<double>(bearing) * kPi / 180.0)) * 180.0 / kPi;
    for (const double candidate : {have - want, want - have}) {
        probe.sun_azimuth = static_cast<float>(candidate);
        const Vec3 t = sun_direction(probe, hours);
        const double got = std::atan2(static_cast<double>(t.z), static_cast<double>(t.x)) * 180.0 / kPi;
        if (std::fabs(std::remainder(got - want, 360.0)) < 0.5) return static_cast<float>(candidate);
    }
    return 0;
}

using Staged = StageEntities;

// a rainy still shows the ground the rain has soaked, a dry one none of it
void soak(ecs::World& w, ecs::Entity carrier) {
    const ResolvedWeather held = resolve(w, 0, 60);
    if (!(held.rain > 0)) return;
    if (w.get_read<Wetness>(carrier) == nullptr) (void)w.add(carrier, ecs::type_id<Wetness>());
    Wetness& wet = *w.get<Wetness>(carrier);
    wet = wetness_settled(wet, held, sun_on_ground(find_sky(w), held, 0, 60));
}

struct StageAssets { std::uint32_t plane = 0, cube = 0, ground = 0, building = 0, hill = 0; };
// the meshes and materials of the stage, made once per renderer and found again by their keys
StageAssets stage_assets(rn::Renderer& rnd) {
    StageAssets a;
    a.plane = rnd.meshes().find("weather/plane");
    if (a.plane == 0) a.plane = rnd.meshes().add_primitive("weather/plane", rn::make_plane(24000, 6));
    a.cube = rnd.meshes().find("weather/cube");
    if (a.cube == 0) a.cube = rnd.meshes().add_primitive("weather/cube", rn::make_cube(1));
    auto material = [&](const char* key, float red, float green, float blue, float smooth) {
        if (const std::uint32_t found = rnd.materials().find(key); found != 0xFFFFFFFFu) return found;
        rn::GpuMaterial m;
        m.sampler = rnd.textures().sampler();
        m.base_color[0] = red; m.base_color[1] = green; m.base_color[2] = blue;
        m.smoothness = smooth;
        return rnd.materials().add(key, m, "Lit", false, false);
    };
    a.ground = material("weather/ground", 0.26f, 0.29f, 0.20f, 0.1f);
    a.building = material("weather/building", 0.62f, 0.60f, 0.57f, 0.2f);
    a.hill = material("weather/hill", 0.20f, 0.24f, 0.19f, 0.05f);
    return a;
}

double sun_elevation(const Sky& sky, double hours) { return std::asin(std::clamp(static_cast<double>(sun_direction(sky, hours).y), -1.0, 1.0)) * 180.0 / kPi; }
constinit WorldStageHooks g_world_hooks{};

}  // namespace

namespace {

// the camera, the sun's light, the sky at the hour and the weather over a stage's scenery
Staged rig(ecs::World& w, double hours, WeatherPreset preset, CloudTier tier) {
    Staged s;
    s.camera = w.create<scene::Transform, rn::Camera>();
    w.get<scene::Transform>(s.camera)->position = {0, kCameraHeight, 0};
    const float pitch = kPitchDegrees * static_cast<float>(kPi) / 180.0f;
    w.get<scene::Transform>(s.camera)->rotation = look_rotation({0, std::sin(pitch), -std::cos(pitch)});
    rn::Camera& c = *w.get<rn::Camera>(s.camera);
    c.fov = 70;
    c.near_plane = 0.3f;
    c.far_plane = 9000;
    c.main = true;
    s.light = w.create<scene::Transform, rn::Light>();
    rn::Light& l = *w.get<rn::Light>(s.light);
    l.kind = rn::LightKind::Directional;
    l.shadows = true;
    s.sky = w.create<Sky>();
    Sky& sky = *w.get<Sky>(s.sky);
    sky.time_of_day = static_cast<float>(hours);
    sky.sun = schema::EntityRef{s.light.id()};
    sky.sun_azimuth = azimuth_for(sky, hours, kSunBearingDegrees);
    s.weather = w.create<Weather>();
    Weather& we = *w.get<Weather>(s.weather);
    we.preset = preset;
    we.cloud_tier = tier;
    we.wind_direction = 200;
    we.mist = 0;  // the stage measures the sky and its clouds
    return s;
}

// the world of a still: a ground, a few buildings in view and a ridge on the horizon, the sun's light, the sky and the weather
Staged build_stage_with(rn::Renderer& rnd, ecs::World& w, const StageAssets& a, double hours, WeatherPreset preset, CloudTier tier, std::uint64_t& next_id) {
    rn::link_renderer_components();
    scene::link_builtin_components();
    link_weather_components();
    auto mesh_entity = [&](Vec3 at, Vec3 scale, std::uint32_t mesh, std::uint32_t material) {
        const ecs::Entity e = w.create<scene::Transform, rn::MeshRenderer>();
        w.get<scene::Transform>(e)->position = at;
        w.get<scene::Transform>(e)->scale = scale;
        rn::MeshRenderer* mr = w.get<rn::MeshRenderer>(e);
        mr->mesh.id = next_id++;
        mr->material.id = next_id++;
        rnd.bind_mesh(mr->mesh.id, mesh);
        rnd.bind_material(mr->material.id, material);
        return e;
    };
    (void)mesh_entity({0, 0, 0}, {1, 1, 1}, a.plane, a.ground);
    // buildings along the view, near to far; a ridge of blocks on the horizon
    const float rows[][4] = {{-14, 5, -34, 9}, {10, 9, -52, 12}, {-30, 14, -96, 16}, {26, 20, -150, 14}, {-6, 30, -260, 22}, {60, 24, -330, 30}};
    for (const auto& b : rows) (void)mesh_entity({b[0], b[1] / 2, b[2]}, {b[3], b[1], b[3]}, a.cube, a.building);
    for (int i = 0; i < 9; ++i) {
        const float x = -4200.0f + 1050.0f * static_cast<float>(i), h = 260.0f + 190.0f * static_cast<float>((i * 5) % 4);
        (void)mesh_entity({x, h / 2, -5200.0f - 250.0f * static_cast<float>(i % 3)}, {1500, h, 700}, a.cube, a.hill);
    }
    return rig(w, hours, preset, tier);
}

// where a named view stands on a stage; false where it needs the world stage
bool view_spot(const WorldStage* ws, CaptureCamera camera, float pitch, float yaw, float height, WorldSpot& spot) {
    spot = ws != nullptr ? ws->meadow : WorldSpot{{0, kCameraHeight, 0}, 0, kPitchDegrees};
    switch (camera) {
        case CaptureCamera::Stage: break;
        case CaptureCamera::Horizon: spot.pitch = 5; break;
        case CaptureCamera::LookUp45: spot.pitch = 45; break;
        case CaptureCamera::LookUp90: spot.pitch = 90; break;
        case CaptureCamera::Above600: spot.position.y = 600; spot.pitch = 8; break;
        case CaptureCamera::Above2600: spot.position.y = 2600; spot.pitch = -12; break;
        case CaptureCamera::Above3600: spot.position.y = 3600; spot.pitch = -12; break;
        case CaptureCamera::Above8000: spot.position.y = 8000; spot.pitch = -12; break;
        case CaptureCamera::Forest: if (ws == nullptr) return false; spot = ws->forest; break;
        case CaptureCamera::Interior: if (ws == nullptr) return false; spot = ws->interior; break;
        case CaptureCamera::Sun: spot.yaw = kSunBearingDegrees; spot.pitch = 0; break;
    }
    if (pitch != kKeepAngle) spot.pitch = pitch;
    if (yaw != kKeepAngle) spot.yaw = yaw;
    if (height > 0) spot.position.y = height;
    return true;
}

void pose_camera(ecs::World& w, const Staged& st, Vec3 at, float yaw_degrees, float pitch_degrees) {
    const float p = pitch_degrees * static_cast<float>(kPi) / 180.0f, y = yaw_degrees * static_cast<float>(kPi) / 180.0f;
    scene::Transform& t = *w.get<scene::Transform>(st.camera);
    t.position = at;
    t.rotation = look_rotation({std::sin(y) * std::cos(p), std::sin(p), -std::cos(y) * std::cos(p)});
    rn::Camera& c = *w.get<rn::Camera>(st.camera);
    c.far_plane = std::max(c.far_plane, at.y > 1000 ? 60000.0f : 9000.0f);
}

// the sun's view: towards the sun while it is up, else the moon, unless --pitch or --yaw say otherwise
void aim_at_body(ecs::World& w, const Staged& st, float pitch, float yaw, WorldSpot& spot) {
    const Sky* sky = w.get_read<Sky>(st.sky);
    if (sky == nullptr) return;
    const double hours = static_cast<double>(sky->time_of_day);
    const Vec3 sun = sun_direction(*sky, hours);
    const Vec3 body = sun.y > 0 ? sun : moon_direction(*sky, hours);
    if (pitch == kKeepAngle) spot.pitch = static_cast<float>(std::asin(std::clamp(static_cast<double>(body.y), -1.0, 1.0)) * 180.0 / kPi);
    if (yaw == kKeepAngle) spot.yaw = static_cast<float>(std::atan2(static_cast<double>(body.x), -static_cast<double>(body.z)) * 180.0 / kPi);
}

}  // namespace

const char* capture_camera_name(CaptureCamera camera) noexcept { return kCameraNames[static_cast<std::size_t>(camera)]; }
bool capture_camera_from(std::string_view name, CaptureCamera& out) noexcept {
    for (std::size_t i = 0; i < kCaptureCameras; ++i)
        if (name == kCameraNames[i]) { out = static_cast<CaptureCamera>(i); return true; }
    return false;
}
bool place_camera(ecs::World& w, const StageEntities& st, const WorldStage* ws, CaptureCamera camera, float pitch, float yaw, float height) {
    WorldSpot spot;
    if (!view_spot(ws, camera, pitch, yaw, height, spot)) return false;
    if (camera == CaptureCamera::Sun) aim_at_body(w, st, pitch, yaw, spot);
    pose_camera(w, st, spot.position, spot.yaw, spot.pitch);
    return true;
}

const char* capture_weather_name(CaptureWeather weather) noexcept { return kWeatherNames[static_cast<std::size_t>(weather)]; }
void apply_capture_weather(Weather& we, CaptureWeather which) {
    switch (which) {
        case CaptureWeather::Clear: we.preset = WeatherPreset::Clear; break;
        case CaptureWeather::Scattered: we.preset = WeatherPreset::Scattered; break;
        case CaptureWeather::Overcast: we.preset = WeatherPreset::Overcast; break;
        case CaptureWeather::Rain: we.preset = WeatherPreset::Rain; break;
        case CaptureWeather::Storm: we.preset = WeatherPreset::Storm; break;
    }
}

bool capture_time_from(std::string_view text, CaptureTime& out) {
    if (text == "noon") { out = {"noon", 12}; return true; }
    if (text == "night") { out = {"night", 23}; return true; }
    if (text == "low") {
        // the afternoon hour the default sky's sun stands 6 degrees high
        Sky sky{};
        double lo = 12, hi = 18;
        for (int i = 0; i < 40; ++i) {
            const double mid = (lo + hi) / 2;
            (sun_elevation(sky, mid) > 6 ? lo : hi) = mid;
        }
        out = {"low", (lo + hi) / 2};
        return true;
    }
    double h = 0;
    if (!detail::parse_number(text, h) || h < 0 || h >= 24) return false;
    char name[16];
    std::snprintf(name, sizeof name, "%02d%02d", static_cast<int>(h), jage::core::saturate_cast<int>(std::round((h - std::floor(h)) * 60.0)));
    out = {name, h};
    return true;
}

void prepare_capture(rn::Renderer& rnd, ecs::World& w, const StageEntities& st, CaptureWeather weather, const CaptureTime& time, bool post) {
    apply_capture_weather(*w.get<Weather>(st.weather), weather);
    Sky& sky = *w.get<Sky>(st.sky);
    if (sun_elevation(sky, time.hours) < 0) sky.sun_azimuth = azimuth_for(sky, time.hours, kSunBearingDegrees + 180);
    if (!post) return;
    rn::link_post_components();
    rn::VolumeProfile profile;
    profile.name = "weather-capture";
    profile.settings.tonemapping.mode = {rn::TonemappingMode::ACES, true};
    profile.settings.bloom.intensity = {0.3f, true};
    profile.settings.bloom.threshold = {1.0f, true};
    profile.settings.bloom.scatter = {0.7f, true};
    // a pixel feeds the bloom up to 16 times white, where the tonemapper is white: a sun or moon far past it stays a disc
    profile.settings.bloom.clamp = {16.0f, true};
    rnd.volumes().bind_profile(kPostProfile, profile);
    const ecs::Entity v = w.create<rn::Volume>();
    w.get<rn::Volume>(v)->profile.id = kPostProfile;
    w.get<rn::Camera>(st.camera)->post_processing = true;
}

void expose_stage(ecs::World& w, const StageEntities& st, CaptureExposure exposure, float ev100) {
    rn::Camera& c = *w.get<rn::Camera>(st.camera);
    c.exposure_mode = exposure == CaptureExposure::Fixed ? rn::ExposureMode::Fixed : rn::ExposureMode::Auto;
    if (exposure == CaptureExposure::Fixed) c.ev100 = ev100;
}

void register_world_stage(const WorldStageHooks& hooks) noexcept { g_world_hooks = hooks; }
bool world_stage_available() noexcept { return g_world_hooks.build != nullptr; }
bool build_world_stage(rn::Renderer& rnd, ecs::World& w, std::uint64_t seed, double hours, WeatherPreset preset, CloudTier tier, StageEntities& st, WorldStage& ws, std::string& error) {
    if (!world_stage_available()) { error = "the world stage is not linked: jage::water_render registers it (water::link_world_stage)"; return false; }
    rn::link_renderer_components();
    scene::link_builtin_components();
    link_weather_components();
    if (!g_world_hooks.build(rnd, w, seed, ws, error)) return false;
    st = rig(w, hours, preset, tier);
    w.get<rn::Camera>(st.camera)->far_plane = 40000;
    return place_camera(w, st, &ws, CaptureCamera::Horizon, kKeepAngle, kKeepAngle, 0);
}
void release_world_stage(rn::Renderer& rnd, ecs::World& w) { if (g_world_hooks.release != nullptr) g_world_hooks.release(rnd, w); }
void detach_world_stage(rn::Renderer& rnd) { if (g_world_hooks.detach != nullptr) g_world_hooks.detach(rnd); }

namespace {

rn::RenderSettings settings_of(const CaptureOptions& o, double seconds, WaterWeatherTier quality) {
    rn::RenderSettings s;
    s.width = o.width;
    s.height = o.height;
    s.msaa = 4;
    s.shadow_distance = 200;
    s.time_seconds = seconds;
    s.post = o.post;
    s.water_weather_tier = static_cast<rn::WaterWeatherTier>(quality);
    // as many drops as a game draws at that tier
    if (quality != WaterWeatherTier::Auto)
        for (const auto& [key, value] : rn::tier_defaults_applied(Value{}, nullptr, kQualityNames[static_cast<std::size_t>(quality)]))
            if (key == "rain_density") s.rain_density = static_cast<float>(value.as_double());
    return s;
}

double ms_of(std::uint64_t ns) { return static_cast<double>(ns) / 1e6; }
double median(std::vector<double> v) {
    if (v.empty()) return 0;
    std::nth_element(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(v.size() / 2), v.end());
    return v[v.size() / 2];
}

struct Cost { double cpu_ms = 0, gpu_ms = 0, cloud_gpu_ms = 0, history_gpu_ms = 0, composite_gpu_ms = 0, rain_gpu_ms = 0; std::vector<CaptureCost> gpu_passes, cpu_zones; };

// frames through one graph so the GPU timestamps of earlier frames resolve: the medians per frame, per pass, and the profiler's zones
class Timer {
public:
    Timer(r::Device& dev, const rn::RenderSettings& s) : dev_(dev), graph_(dev) {
        r::TextureDesc td;
        td.width = s.width;
        td.height = s.height;
        td.format = r::Format::RGBA16Float;
        td.usage = r::TextureUsage::CopyDest | r::TextureUsage::CopySource;
        td.name = "weather-capture-target";
        target_ = dev.create_texture(td);
        graph_.set_gpu_timing(rg::GpuTiming::On);
        core::reset();
    }
    ~Timer() { graph_.release(); dev_.destroy(target_); }
    Timer(const Timer&) = delete;
    Timer& operator=(const Timer&) = delete;
    bool frame(rn::Renderer& rnd, ecs::World& w, const rn::RenderSettings& s, std::string& error) {
        const std::int64_t t0 = platform::monotonic_ns();
        dev_.begin_frame();
        graph_.begin();
        const rg::TextureId id = graph_.import_texture(target_, r::ResourceState::Common, "weather-capture-target");
        rnd.render(w, graph_, id, s);
        graph_.export_resource(id, r::ResourceState::Common);
        if (!graph_.compile()) { error = "render graph did not compile"; return false; }
        graph_.execute();
        dev_.end_frame();
        cpu_.push_back(static_cast<double>(platform::monotonic_ns() - t0) / 1e6);
        ++frames_;
        std::uint64_t all = 0, cloud = 0, history = 0, composite = 0, rain = 0;
        std::map<std::string, std::uint64_t> passes;
        for (const rg::PassStats& p : graph_.frame_data().passes) {
            all += p.gpu_ns;
            passes[p.name] += p.gpu_ns;
            if (p.name.starts_with("weather-clouds")) cloud += p.gpu_ns;
            if (p.name == "weather-clouds-history") history += p.gpu_ns;
            if (p.name == "weather-clouds-composite") composite += p.gpu_ns;
            if (p.name.starts_with("weather-rain")) rain += p.gpu_ns;
        }
        if (all == 0) return true;
        gpu_[0].push_back(ms_of(all));
        gpu_[1].push_back(ms_of(cloud));
        gpu_[2].push_back(ms_of(history));
        gpu_[3].push_back(ms_of(composite));
        gpu_[4].push_back(ms_of(rain));
        for (const auto& [name, ns] : passes) per_pass_[name].push_back(ms_of(ns));
        return true;
    }
    Cost result() {
        dev_.wait_idle();
        Cost c;
        c.cpu_ms = median(cpu_);
        c.gpu_ms = median(gpu_[0]);
        c.cloud_gpu_ms = median(gpu_[1]);
        c.history_gpu_ms = median(gpu_[2]);
        c.composite_gpu_ms = median(gpu_[3]);
        c.rain_gpu_ms = median(gpu_[4]);
        for (const auto& [name, v] : per_pass_) c.gpu_passes.push_back({name, median(v)});
        std::sort(c.gpu_passes.begin(), c.gpu_passes.end(), [](const CaptureCost& a, const CaptureCost& b) { return a.ms > b.ms; });
        std::map<std::string, std::int64_t> zones;
        for (const auto profile_snapshot = core::capture(); const core::Zone& z : profile_snapshot.zones) zones[std::string(z.name)] += z.end - z.start;
        for (const auto& [name, ns] : zones) {
            const double ms = static_cast<double>(ns) / 1e6 / std::max<std::uint32_t>(1, frames_);
            if (ms >= 0.005) c.cpu_zones.push_back({name, ms});
        }
        std::sort(c.cpu_zones.begin(), c.cpu_zones.end(), [](const CaptureCost& a, const CaptureCost& b) { return a.ms > b.ms; });
        if (c.cpu_zones.size() > 32) c.cpu_zones.resize(32);
        return c;
    }

private:
    r::Device& dev_;
    rg::Graph graph_;
    r::TextureHandle target_{};
    std::vector<double> cpu_, gpu_[5];
    std::map<std::string, std::vector<double>> per_pass_;
    std::uint32_t frames_ = 0;
};

bool measure(r::Device& dev, rn::Renderer& rnd, ecs::World& w, const rn::RenderSettings& s, std::uint32_t frames, Cost& out, std::string& error) {
    Timer t(dev, s);
    for (std::uint32_t f = 0; f < frames; ++f) if (!t.frame(rnd, w, s, error)) return false;
    out = t.result();
    return true;
}

// ---- contact sheets: tiles downscaled by a whole factor, labelled with the engine's own 5 x 7 glyphs ----------------------------

constexpr const char kGlyphChars[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-.:/=,()%+";
constexpr std::uint8_t kGlyphs[][7] = {
    {0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}, {0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E}, {0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E}, {0x1E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x1E},
    {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F}, {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10}, {0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F}, {0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11},
    {0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E}, {0x07, 0x02, 0x02, 0x02, 0x02, 0x12, 0x0C}, {0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11}, {0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F},
    {0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11}, {0x11, 0x11, 0x19, 0x15, 0x13, 0x11, 0x11}, {0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E}, {0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10},
    {0x0E, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0D}, {0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11}, {0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E}, {0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04},
    {0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E}, {0x11, 0x11, 0x11, 0x11, 0x11, 0x0A, 0x04}, {0x11, 0x11, 0x11, 0x15, 0x15, 0x15, 0x0A}, {0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11},
    {0x11, 0x11, 0x0A, 0x04, 0x04, 0x04, 0x04}, {0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F}, {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E}, {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E},
    {0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F}, {0x1F, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0E}, {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02}, {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E},
    {0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E}, {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08}, {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E}, {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C},
    {0x00, 0x00, 0x00, 0x1F, 0x00, 0x00, 0x00}, {0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x0C}, {0x00, 0x0C, 0x0C, 0x00, 0x0C, 0x0C, 0x00}, {0x01, 0x01, 0x02, 0x04, 0x08, 0x10, 0x10},
    {0x00, 0x00, 0x1F, 0x00, 0x1F, 0x00, 0x00}, {0x00, 0x00, 0x00, 0x00, 0x0C, 0x04, 0x08}, {0x02, 0x04, 0x08, 0x08, 0x08, 0x04, 0x02}, {0x08, 0x04, 0x02, 0x02, 0x02, 0x04, 0x08},
    {0x18, 0x19, 0x02, 0x04, 0x08, 0x13, 0x03}, {0x00, 0x04, 0x04, 0x1F, 0x04, 0x04, 0x00}};
static_assert(std::size(kGlyphs) == std::size(kGlyphChars) - 1);

void draw_text(assets::Image& img, std::uint32_t x, std::uint32_t y, std::string_view text, std::uint32_t scale) {
    for (const char raw : text) {
        const char c = raw >= 'a' && raw <= 'z' ? static_cast<char>(raw - 'a' + 'A') : raw;
        const char* at = c == ' ' ? nullptr : std::char_traits<char>::find(kGlyphChars, std::size(kGlyphChars) - 1, c);
        if (at != nullptr) {
            const std::uint8_t* g = kGlyphs[at - kGlyphChars];
            for (std::uint32_t row = 0; row < 7; ++row)
                for (std::uint32_t col = 0; col < 5; ++col) {
                    if ((g[row] >> (4 - col) & 1) == 0) continue;
                    for (std::uint32_t dy = 0; dy < scale; ++dy)
                        for (std::uint32_t dx = 0; dx < scale; ++dx) {
                            const std::uint32_t px = x + col * scale + dx, py = y + row * scale + dy;
                            if (px >= img.width || py >= img.height) continue;
                            std::uint8_t* p = &img.pixels[(std::size_t{py} * img.width + px) * 4];
                            p[0] = p[1] = p[2] = 235;
                            p[3] = 255;
                        }
                }
        }
        x += 6 * scale;
    }
}

assets::Image downscale(const std::vector<std::uint8_t>& px, std::uint32_t width, std::uint32_t height, std::uint32_t factor) {
    assets::Image out;
    out.width = width / factor;
    out.height = height / factor;
    out.pixels.assign(std::size_t{out.width} * out.height * 4, 255);
    for (std::uint32_t y = 0; y < out.height; ++y)
        for (std::uint32_t x = 0; x < out.width; ++x)
            for (std::uint32_t c = 0; c < 3; ++c) {
                std::uint32_t sum = 0;
                for (std::uint32_t dy = 0; dy < factor; ++dy)
                    for (std::uint32_t dx = 0; dx < factor; ++dx) sum += px[((std::size_t{y} * factor + dy) * width + x * factor + dx) * 4 + c];
                out.pixels[(std::size_t{y} * out.width + x) * 4 + c] = static_cast<std::uint8_t>(sum / (factor * factor));
            }
    return out;
}

struct Tile { std::size_t sheet = 0, row = 0, col = 0; std::string line1, line2; assets::Image image; };
constexpr std::uint32_t kGap = 4, kLabel = 36, kTitle = 28;

// tiles on a grid, each with two lines of label above it, and a title line
bool write_sheet(const std::string& path, const std::string& title, const std::vector<const Tile*>& tiles, std::size_t rows, std::size_t cols, std::string& error) {
    if (tiles.empty()) return true;
    const std::uint32_t tw = tiles.front()->image.width, th = tiles.front()->image.height;
    assets::Image sheet;
    sheet.width = static_cast<std::uint32_t>(cols) * (tw + kGap) + kGap;
    sheet.height = kTitle + static_cast<std::uint32_t>(rows) * (th + kLabel + kGap) + kGap;
    sheet.pixels.assign(std::size_t{sheet.width} * sheet.height * 4, 24);
    for (std::size_t i = 3; i < sheet.pixels.size(); i += 4) sheet.pixels[i] = 255;
    draw_text(sheet, kGap, 6, title, 2);
    for (const Tile* t : tiles) {
        const std::uint32_t x0 = kGap + static_cast<std::uint32_t>(t->col) * (tw + kGap), y0 = kTitle + static_cast<std::uint32_t>(t->row) * (th + kLabel + kGap);
        draw_text(sheet, x0 + 2, y0 + 2, t->line1, 2);
        draw_text(sheet, x0 + 2, y0 + 19, t->line2, 2);
        for (std::uint32_t y = 0; y < std::min(th, t->image.height); ++y)
            std::copy_n(&t->image.pixels[std::size_t{y} * t->image.width * 4], std::size_t{std::min(tw, t->image.width)} * 4, &sheet.pixels[(std::size_t{y0 + kLabel + y} * sheet.width + x0) * 4]);
    }
    if (!platform::write_file(path, assets::encode_png(sheet))) { error = "cannot write " + path; return false; }
    return true;
}

std::string fixed(double v, int digits) {
    char b[32];
    std::snprintf(b, sizeof b, "%.*f", digits, v);
    return b;
}

// ---- the stills, the off-states, the paths --------------------------------------------------------------------------------

struct Capture {
    r::Device& dev;
    rn::Renderer& rnd;
    const CaptureOptions& o;
    std::vector<CaptureShot>& shots;
    std::vector<Tile>& tiles;
    std::string& error;
    std::vector<std::string> stems{};
};

struct View {
    ecs::World& w;
    const Staged& st;
    const WorldStage* ws;
    const CaptureTime& time;
    std::size_t time_index, weather_index, quality_index, camera_index, height_index;
    float height;
    CaptureWeather weather;
    WaterWeatherTier quality;
    CaptureCamera camera;
};

std::uint32_t still_frames(ecs::World& w, const Staged& st) {
    const Weather* we = w.get_read<Weather>(st.weather);
    return we != nullptr && (we->cloud_tier == CloudTier::Layer || we->cloud_tier == CloudTier::Off) ? 2u : kCloudConvergedFrames;
}

// a converged still: the history reset, the clouds' frames, the world's transforms after the first (the render children it made)
bool still(Capture& c, const View& v, const rn::RenderSettings& s, std::vector<std::uint8_t>* image, std::vector<float>* floats) {
    scene::TransformSystem transforms;
    if (v.ws != nullptr) (void)transforms.update(v.w);
    // a cut: the clipmap settles, then a metering camera snaps to its first metering, which the still includes, and the clouds start again (manual 15, "Stills and reference images")
    if (!rn::start_still(c.rnd, v.w, s, c.error)) return false;
    const std::uint32_t fif = static_cast<std::uint32_t>(c.dev.frames_in_flight());
    std::vector<std::uint8_t> px;
    if (!c.rnd.render_to_image(v.w, s, px, c.error)) return false;
    if (v.ws != nullptr) (void)transforms.update(v.w);
    std::uint32_t frames = std::max(still_frames(v.w, v.st), fif + 1u) - 1u;
    if (c.rnd.stats().exposure_auto) {
        // the metering and the weather's stop that follows it a frame later come before the clouds' history starts
        for (std::uint32_t f = 0; f < fif + 1u; ++f) if (!c.rnd.render_to_image(v.w, s, px, c.error)) return false;
        reset_cloud_history(c.rnd);
        frames = still_frames(v.w, v.st);
    }
    for (std::uint32_t f = 0; f < frames; ++f) {
        const bool last = f + 1 == frames;
        const bool ok = last && floats != nullptr ? c.rnd.render_to_float(v.w, s, *floats, c.error) : c.rnd.render_to_image(v.w, s, image != nullptr ? *image : px, c.error);
        if (!ok) return false;
    }
    return true;
}

float luminance(const float* c) { return 0.2126f * c[0] + 0.7152f * c[1] + 0.0722f * c[2]; }

// "-h" and the camera height to the millimetre without trailing zeros (2, 600.1); nothing at the camera's own height
std::string height_part(const View& v) {
    if (!(v.height > 0)) return {};
    char buf[32];
    std::snprintf(buf, sizeof buf, "%.3f", static_cast<double>(v.height));
    std::string h = buf;
    while (h.back() == '0') h.pop_back();
    if (h.back() == '.') h.pop_back();
    return "-h" + h;
}

std::string shot_stem(const CaptureOptions& o, const View& v) {
    if (v.camera == CaptureCamera::Stage && !(v.height > 0) && !o.world && o.qualities.size() == 1 && o.qualities.front() == WaterWeatherTier::Auto)
        return std::string("sky-") + v.time.name + "-" + kWeatherNames[static_cast<std::size_t>(v.weather)] + "-" + kTierNames[static_cast<std::size_t>(o.tier)];
    return std::string(o.world ? "world-" : "boxes-") + kCameraNames[static_cast<std::size_t>(v.camera)] + height_part(v) + "-" + v.time.name + "-" + kWeatherNames[static_cast<std::size_t>(v.weather)] + "-" + kQualityNames[static_cast<std::size_t>(v.quality)];
}

// a file name a capture has written already: refused, so no image silently replaces another
bool claim_stem(Capture& c, const std::string& stem) {
    if (std::find(c.stems.begin(), c.stems.end(), stem) == c.stems.end()) { c.stems.push_back(stem); return true; }
    c.error = "two shots of this capture name " + stem + ": give each view its own camera, height, time, weather or quality";
    return false;
}

void fill(CaptureShot& shot, const Cost& cost) {
    shot.cpu_ms = cost.cpu_ms;
    shot.gpu_ms = cost.gpu_ms;
    shot.cloud_gpu_ms = cost.cloud_gpu_ms;
    shot.cloud_history_gpu_ms = cost.history_gpu_ms;
    shot.cloud_composite_gpu_ms = cost.composite_gpu_ms;
    shot.rain_gpu_ms = cost.rain_gpu_ms;
    shot.gpu_passes = cost.gpu_passes;
    shot.cpu_zones = cost.cpu_zones;
}

// every view's moon: its phase, and its disc and share of the sky apart from its light
void apply_moon(Sky& sky, const CaptureOptions& o) {
    sky.moon_phase = o.moon_phase;
    sky.moon_angular_diameter = o.moon_diameter;
    sky.moon_disc = o.moon_disc;
    sky.moon_disc_white = o.moon_disc_white;
    sky.moon_sky = o.moon_sky;
}

std::uint32_t tile_factor(const CaptureOptions& o) { return std::max(1u, (o.width + 479) / 480); }

// one view: the still with post and its exposure, then each switched-off mechanism's image at the same exposure
bool shoot(Capture& c, const View& v) {
    const CaptureOptions& o = c.o;
    rn::RenderSettings s = settings_of(o, o.seconds, v.quality);
    Sky& sky = *v.w.get<Sky>(v.st.sky);
    apply_moon(sky, o);
    expose_stage(v.w, v.st, o.exposure, o.exposure_ev100);
    const std::string stem = shot_stem(o, v);
    if (!claim_stem(c, stem)) return false;
    for (std::size_t variant = 0; variant <= o.off.size(); ++variant) {
        CaptureShot shot;
        shot.hours = v.time.hours;
        shot.time = v.time.name;
        shot.camera = kCameraNames[static_cast<std::size_t>(v.camera)];
        shot.weather = v.weather;
        shot.tier = o.tier;
        shot.quality = v.quality;
        rn::RenderSettings sv = s;
        Weather& we = *v.w.get<Weather>(v.st.weather);
        const CloudTier tier_before = we.cloud_tier;
        const bool night_before = sky.night_sky;
        const float band_before = sky.milky_way, stars_before = sky.star_brightness;
        const CaptureOff off = variant > 0 ? o.off[variant - 1] : CaptureOff::Clouds;
        if (variant > 0) {
            shot.off = kOffNames[static_cast<std::size_t>(off)];
            if (off == CaptureOff::Clouds) we.cloud_tier = CloudTier::Off;
            if (off == CaptureOff::Fog) set_fog(c.rnd, false);
            if (off == CaptureOff::Tier) sv.water_weather_tier = rn::WaterWeatherTier::Low;
            if (off == CaptureOff::Night) sky.night_sky = false;
            if (off == CaptureOff::MilkyWay) sky.milky_way = 0;
            if (off == CaptureOff::Stars) sky.star_brightness = 0;
            if (off == CaptureOff::Shafts) sv.light_shafts = false;
            if (off == CaptureOff::OverheadMap) sv.overhead_map = false;
            if (off == CaptureOff::RainDrops) sv.rain_drops = false;
            if (off == CaptureOff::RainImpacts) sv.rain_impacts = false;
            if (off == CaptureOff::Wetness) sv.rain_wetness = false;
            if (off == CaptureOff::Detail) sv.cloud_detail = false;
            if (off == CaptureOff::Near) sv.cloud_near = false;
            if (off == CaptureOff::Alto) sv.cloud_alto = false;
            if (off == CaptureOff::Cirrus) sv.cloud_cirrus = false;
            if (off == CaptureOff::FarDeck) sv.cloud_far_deck = false;
            if (off == CaptureOff::CloudShadows) sv.cloud_shadows = false;
        }
        std::vector<std::uint8_t> pixels;
        bool ok = still(c, v, sv, &pixels, nullptr);
        shot.exposure_ev100 = c.rnd.stats().exposure_ev100;
        if (ok && !o.out_dir.empty()) {
            assets::Image img;
            img.width = sv.width;
            img.height = sv.height;
            img.pixels = pixels;
            shot.path = platform::join(o.out_dir, stem + (variant > 0 ? "-off-" + shot.off : std::string()) + ".png");
            if (!platform::write_file(shot.path, assets::encode_png(img))) { c.error = "cannot write " + shot.path; ok = false; }
        }
        Cost cost;
        if (ok && o.timing_frames > 0) ok = measure(c.dev, c.rnd, v.w, sv, o.timing_frames, cost, c.error);
        fill(shot, cost);
        // a frame that moves the sun a table step and a bake: its extra CPU time over the average
        if (ok && variant == 0 && o.timing_frames > 0) {
            const float hour = sky.time_of_day;
            sky.time_of_day = hour + 0.26f;
            Cost moved;
            ok = measure(c.dev, c.rnd, v.w, sv, 1, moved, c.error);
            const RenderStats moved_stats = render_stats(c.rnd);
            shot.table_ms = moved_stats.gpu_tables ? 0.0 : moved_stats.table_ms;
            shot.table_gpu_ms = moved_stats.gpu_tables ? moved_stats.table_gpu_ms : 0.0;
            shot.rebuild_ms = moved.cpu_ms;
            shot.bake_ms = std::max(0.0, moved.cpu_ms - shot.table_ms - cost.cpu_ms);
            sky.time_of_day = hour;
        }
        we.cloud_tier = tier_before;
        sky.night_sky = night_before;
        sky.milky_way = band_before;
        sky.star_brightness = stars_before;
        if (variant > 0 && off == CaptureOff::Fog) set_fog(c.rnd, true);
        if (!ok) return false;
        if (o.sheet && !pixels.empty()) {
            Tile t;
            t.sheet = v.weather_index * o.qualities.size() + v.quality_index;
            t.row = v.camera_index * std::max<std::size_t>(1, o.camera_heights.size()) + v.height_index;
            t.col = v.time_index * (o.off.size() + 1) + variant;
            t.line1 = shot.camera + (v.height > 0 ? " " + std::to_string(jage::core::saturate_cast<long>(std::round(v.height))) + " M" : std::string()) + " " + shot.time + (variant > 0 ? " OFF " + shot.off : std::string()) + " EV " + fixed(static_cast<double>(shot.exposure_ev100), 1);
            t.line2 = "GPU " + fixed(shot.gpu_ms, 2) + " CLOUDS " + fixed(shot.cloud_gpu_ms, 2) + " RAIN " + fixed(shot.rain_gpu_ms, 2) + " CPU " + fixed(shot.cpu_ms, 2);
            t.image = downscale(pixels, sv.width, sv.height, tile_factor(o));
            c.tiles.push_back(std::move(t));
        }
        c.shots.push_back(std::move(shot));
    }
    return true;
}

// a camera path at 60 Hz: move, fly, and the walk of 200 m and tilt of 5 to 90 degrees at the still's time (manual 38, "Captures")
struct PathPose { Vec3 at; float yaw, pitch; double seconds; };
std::uint32_t path_frames(CapturePath p) { return p == CapturePath::Move ? 120u : p == CapturePath::Fly ? 3600u : p == CapturePath::Stand ? 180u : 240u; }
PathPose path_pose(CapturePath p, const WorldSpot& spot, double base_seconds, std::uint32_t i) {
    const double t = static_cast<double>(i) / kPathHz;
    if (p == CapturePath::Fly) return {{spot.position.x, static_cast<float>(600.0 + 50.0 * t), spot.position.z}, spot.yaw, spot.pitch, base_seconds + t};
    if (p == CapturePath::Stand) return {spot.position, spot.yaw, spot.pitch, base_seconds + t};
    const float share = static_cast<float>(i) / static_cast<float>(path_frames(p) - 1);
    if (p == CapturePath::Tilt) return {spot.position, spot.yaw, 5.0f + 85.0f * share, base_seconds};
    if (p == CapturePath::Walk) {
        const float heading = spot.yaw * static_cast<float>(kPi) / 180.0f, d = 200.0f * share;
        return {{spot.position.x + std::sin(heading) * d, spot.position.y, spot.position.z - std::cos(heading) * d}, spot.yaw, spot.pitch, base_seconds};
    }
    const float yaw = spot.yaw * static_cast<float>(kPi) / 180.0f, d = static_cast<float>(10.0 * t);
    return {{spot.position.x + std::sin(yaw) * d, spot.position.y, spot.position.z - std::cos(yaw) * d}, spot.yaw + static_cast<float>(5.0 * t), spot.pitch, base_seconds + t};
}

// the path from a converged first frame on; the written frames read back, the others timed
bool run_path(Capture& c, const View& v, const WorldSpot& spot, const rn::RenderSettings& s0, CaptureShot& shot, std::vector<std::vector<std::uint8_t>>& written, std::vector<std::uint32_t>& indices) {
    const CaptureOptions& o = c.o;
    const std::uint32_t n = path_frames(o.path), count = std::clamp(o.sequence, 1u, n);
    indices.clear();
    for (std::uint32_t k = 0; k < count; ++k) indices.push_back(count == 1 ? 0u : jage::core::saturate_cast<std::uint32_t>(std::round(static_cast<double>(k) * (n - 1) / (count - 1))));
    rn::RenderSettings s = s0;
    PathPose p = path_pose(o.path, spot, o.seconds, 0);
    pose_camera(v.w, v.st, p.at, p.yaw, p.pitch);
    s.time_seconds = p.seconds;
    written.assign(1, {});
    if (!still(c, v, s, &written[0], nullptr)) return false;
    Timer timer(c.dev, s);
    std::size_t next = 1;
    for (std::uint32_t i = 1; i < n; ++i) {
        p = path_pose(o.path, spot, o.seconds, i);
        pose_camera(v.w, v.st, p.at, p.yaw, p.pitch);
        s.time_seconds = p.seconds;
        if (next < indices.size() && indices[next] == i) {
            written.emplace_back();
            if (!c.rnd.render_to_image(v.w, s, written.back(), c.error)) return false;
            ++next;
        } else if (!timer.frame(c.rnd, v.w, s, c.error)) {
            return false;
        }
    }
    fill(shot, timer.result());
    return true;
}

// weather.render.cloud_motion's measure on a move: the opacity over black and white of the path's last frame against a converged still
// at its pose and time; edges matched within 8 px away from the stage's geometry, and the sky along the silhouettes against further out
bool path_motion(Capture& c, const View& v, const WorldSpot& spot, rn::RenderSettings s, CaptureMotion& out) {
    const CaptureOptions& o = c.o;
    s.post = false;
    rn::Camera& cam = *v.w.get<rn::Camera>(v.st.camera);
    const rn::CameraClearFlags flags = cam.clear_flags;
    const schema::Color colour = cam.clear_color;
    const std::uint32_t n = path_frames(o.path);
    std::vector<float> moved[2], held[2], geometry;
    bool ok = true;
    for (int k = 0; k < 2 && ok; ++k) {
        cam.clear_flags = rn::CameraClearFlags::SolidColor;
        cam.clear_color = k == 0 ? schema::Color{0, 0, 0, 1} : schema::Color{1, 1, 1, 1};
        PathPose p = path_pose(o.path, spot, o.seconds, 0);
        pose_camera(v.w, v.st, p.at, p.yaw, p.pitch);
        s.time_seconds = p.seconds;
        ok = still(c, v, s, nullptr, &moved[k]);
        for (std::uint32_t i = 1; i < n && ok; ++i) {
            p = path_pose(o.path, spot, o.seconds, i);
            pose_camera(v.w, v.st, p.at, p.yaw, p.pitch);
            s.time_seconds = p.seconds;
            ok = c.rnd.render_to_float(v.w, s, moved[k], c.error);
        }
        ok = ok && still(c, v, s, nullptr, &held[k]);
    }
    if (ok) {
        // the geometry: what stands in front of a black background without clouds
        Weather& we = *v.w.get<Weather>(v.st.weather);
        const Weather keep = we;
        make_custom(we);
        we.cloud_coverage = 0;
        we.cirrus = 0;
        cam.clear_color = {0, 0, 0, 1};
        ok = still(c, v, s, nullptr, &geometry);
        we = keep;
    }
    cam.clear_flags = flags;
    cam.clear_color = colour;
    if (!ok) return false;
    const int W = static_cast<int>(s.width), H = static_cast<int>(s.height);
    constexpr int kReach = 8;
    const auto opacity = [&](const std::vector<float>* f, int x, int y) {
        const std::size_t i = (static_cast<std::size_t>(y) * static_cast<std::size_t>(W) + static_cast<std::size_t>(x)) * 4;
        return 1.0f - (luminance(&f[1][i]) - luminance(&f[0][i]));
    };
    std::vector<int> close_to(static_cast<std::size_t>(W) * static_cast<std::size_t>(H), 99);
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x) {
            if (luminance(&geometry[(static_cast<std::size_t>(y) * static_cast<std::size_t>(W) + static_cast<std::size_t>(x)) * 4]) < 1e-4f) continue;
            for (int dy = -kReach; dy <= kReach; ++dy)
                for (int dx = -kReach; dx <= kReach; ++dx) {
                    const int qx = x + dx, qy = y + dy;
                    if (qx < 0 || qy < 0 || qx >= W || qy >= H) continue;
                    int& m = close_to[static_cast<std::size_t>(qy) * static_cast<std::size_t>(W) + static_cast<std::size_t>(qx)];
                    m = std::min(m, std::max(std::abs(dx), std::abs(dy)));
                }
        }
    const auto crossing = [&](const std::vector<float>* f, int x, int y) {
        const double a = static_cast<double>(opacity(f, x, y)), b = static_cast<double>(opacity(f, x + 1, y));
        return x + (0.5 - a) / (b - a);
    };
    double offset = 0, ring = 0, field = 0;
    std::uint32_t matched = 0, rings = 0, fields = 0;
    for (int y = 0; y < H; ++y) {
        for (int x = kReach; x + kReach + 1 < W; ++x) {
            const float a = opacity(held, x, y), b = opacity(held, x + 1, y);
            if ((a < 0.5f) == (b < 0.5f) || close_to[static_cast<std::size_t>(y) * static_cast<std::size_t>(W) + static_cast<std::size_t>(x)] <= 3) continue;
            const double at = crossing(held, x, y);
            double best = 1e9;
            for (int m = x - kReach; m <= x + kReach; ++m) {
                const float e = opacity(moved, m, y), f = opacity(moved, m + 1, y);
                if ((e < 0.5f) == (f < 0.5f) || (f > e) != (b > a)) continue;
                best = std::min(best, std::fabs(crossing(moved, m, y) - at));
            }
            if (best > kReach) continue;
            offset += best;
            ++matched;
        }
        for (int x = 0; x < W; ++x) {
            const int m = close_to[static_cast<std::size_t>(y) * static_cast<std::size_t>(W) + static_cast<std::size_t>(x)];
            const double d = std::fabs(static_cast<double>(opacity(moved, x, y) - opacity(held, x, y)));
            if (m >= 1 && m <= 2) { ring += d; ++rings; }
            else if (m >= 5 && m <= 8) { field += d; ++fields; }
        }
    }
    out.measured = true;
    out.edges = matched;
    out.mean_px = offset / std::max(1u, matched);
    out.ring = ring / std::max(1u, rings);
    out.field = field / std::max(1u, fields);
    return true;
}

// a fly's pops (--motion): every frame read back, its mean change of luminance against the last over the mean, against the median of
// the 61 frames around it
bool path_pops(Capture& c, const View& v, const WorldSpot& spot, rn::RenderSettings s, CapturePops& out) {
    const CaptureOptions& o = c.o;
    const std::uint32_t n = path_frames(o.path);
    std::vector<std::uint8_t> now, last;
    std::vector<double> change;
    std::vector<bool> table_step;
    PathPose p = path_pose(o.path, spot, o.seconds, 0);
    pose_camera(v.w, v.st, p.at, p.yaw, p.pitch);
    s.time_seconds = p.seconds;
    if (!still(c, v, s, &last, nullptr)) return false;
    float altitude = render_stats(c.rnd).table_altitude;
    for (std::uint32_t i = 1; i < n; ++i) {
        p = path_pose(o.path, spot, o.seconds, i);
        pose_camera(v.w, v.st, p.at, p.yaw, p.pitch);
        s.time_seconds = p.seconds;
        if (!c.rnd.render_to_image(v.w, s, now, c.error)) return false;
        double d = 0, mean = 0;
        for (std::size_t k = 0; k + 3 < now.size(); k += 4) {
            const double a = 0.2126 * now[k] + 0.7152 * now[k + 1] + 0.0722 * now[k + 2], b = 0.2126 * last[k] + 0.7152 * last[k + 1] + 0.0722 * last[k + 2];
            d += std::fabs(a - b);
            mean += a;
        }
        change.push_back(d / std::max(mean, 1.0));
        const RenderStats rs = render_stats(c.rnd);
        if (out.near_start < 0 && rs.cloud_near) out.near_start = static_cast<std::int32_t>(i);
        table_step.push_back((!rs.gpu_tables && rs.table_altitude != altitude) || c.rnd.stats().environment_baked);
        altitude = rs.table_altitude;
        last.swap(now);
    }
    for (std::size_t i = 0; i < change.size(); ++i) {
        std::vector<double> around;
        for (std::size_t j = i >= 30 ? i - 30 : 0; j < std::min(change.size(), i + 31); ++j) if (j != i) around.push_back(change[j]);
        if (around.empty()) continue;
        std::nth_element(around.begin(), around.begin() + static_cast<std::ptrdiff_t>(around.size() / 2), around.end());
        const double ratio = change[i] / std::max(around[around.size() / 2], 1e-9);
        if (table_step[i]) out.worst_table = std::max(out.worst_table, ratio);
        else if (ratio > out.worst) { out.worst = ratio; out.worst_frame = static_cast<std::uint32_t>(i + 1); }
        if (static_cast<std::int32_t>(i + 1) == out.near_start) out.at_near_start = ratio;
    }
    out.frames = static_cast<std::uint32_t>(change.size());
    out.measured = true;
    return true;
}

bool shoot_path(Capture& c, const View& v) {
    const CaptureOptions& o = c.o;
    WorldSpot spot;
    if (!view_spot(v.ws, v.camera, o.pitch, o.yaw, v.height, spot)) { c.error = std::string("the view ") + kCameraNames[static_cast<std::size_t>(v.camera)] + " needs --stage world"; return false; }
    if (v.camera == CaptureCamera::Sun) aim_at_body(v.w, v.st, o.pitch, o.yaw, spot);
    rn::RenderSettings s = settings_of(o, o.seconds, v.quality);
    Sky& sky = *v.w.get<Sky>(v.st.sky);
    apply_moon(sky, o);
    expose_stage(v.w, v.st, o.exposure, o.exposure_ev100);
    const PathPose first = path_pose(o.path, spot, o.seconds, 0);
    pose_camera(v.w, v.st, first.at, first.yaw, first.pitch);
    CaptureShot shot;
    shot.hours = v.time.hours;
    shot.time = v.time.name;
    shot.camera = kCameraNames[static_cast<std::size_t>(v.camera)];
    shot.weather = v.weather;
    shot.tier = o.tier;
    shot.quality = v.quality;
    std::vector<std::vector<std::uint8_t>> written;
    std::vector<std::uint32_t> indices;
    c.rnd.reset_exposure();
    if (!run_path(c, v, spot, s, shot, written, indices)) return false;
    shot.exposure_ev100 = c.rnd.stats().exposure_ev100;
    const char* path_names[] = {"", "move-", "fly-", "walk-", "tilt-", "stand-"};
    const std::string stem = std::string(o.world ? "world-" : "boxes-") + path_names[static_cast<std::size_t>(o.path)] + shot.camera + height_part(v) + "-" + shot.time + "-" + kWeatherNames[static_cast<std::size_t>(v.weather)] + "-" + kQualityNames[static_cast<std::size_t>(v.quality)];
    if (!claim_stem(c, stem)) return false;
    std::vector<Tile> strip;
    for (std::size_t k = 0; k < written.size() && !o.out_dir.empty(); ++k) {
        char name[32];
        std::snprintf(name, sizeof name, "-f%04u.png", indices[k]);
        assets::Image img;
        img.width = s.width;
        img.height = s.height;
        img.pixels = written[k];
        const std::string path = platform::join(o.out_dir, stem + name);
        if (!platform::write_file(path, assets::encode_png(img))) { c.error = "cannot write " + path; return false; }
        shot.frames.push_back(path);
        Tile t;
        t.row = k / 6;
        t.col = k % 6;
        t.line1 = "FRAME " + std::to_string(indices[k]) + " T+" + fixed(static_cast<double>(indices[k]) / kPathHz, 2) + "S";
        const PathPose p = path_pose(o.path, spot, o.seconds, indices[k]);
        t.line2 = o.path == CapturePath::Walk ? "WALKED " + fixed(200.0 * indices[k] / (path_frames(o.path) - 1), 0) + "M" : o.path == CapturePath::Tilt ? "PITCH " + fixed(static_cast<double>(p.pitch), 1) : "Y " + fixed(static_cast<double>(p.at.y), 0) + "M YAW " + fixed(static_cast<double>(p.yaw), 1);
        t.image = downscale(written[k], s.width, s.height, tile_factor(o));
        strip.push_back(std::move(t));
    }
    if (!strip.empty()) {
        std::vector<const Tile*> ptrs;
        for (const Tile& t : strip) ptrs.push_back(&t);
        shot.strip = platform::join(o.out_dir, stem + "-strip.png");
        const char* path_titles[] = {"", "MOVE 10 M/S 5 DEG/S ", "FLY 50 M/S 600 TO 3600 M ", "WALK 200 M ", "TILT 5 TO 90 DEG ", "STAND 3 S "};
        const std::string title = std::string(path_titles[static_cast<std::size_t>(o.path)]) + shot.camera + " " + shot.time + " " + kWeatherNames[static_cast<std::size_t>(v.weather)] + " " + kQualityNames[static_cast<std::size_t>(v.quality)];
        if (!write_sheet(shot.strip, title, ptrs, (strip.size() + 5) / 6, std::min<std::size_t>(6, strip.size()), c.error)) return false;
    }
    if (o.motion && o.path == CapturePath::Move && !path_motion(c, v, spot, s, shot.motion)) return false;
    if (o.motion && o.path == CapturePath::Fly && !path_pops(c, v, spot, s, shot.pops)) return false;
    c.shots.push_back(std::move(shot));
    return true;
}

// the zones' cost: `n` boxes across the view one behind the other from 150 m out, 300 m apart, 4 km wide and 3 km tall, so every ray
// near the horizon crosses each; their fog, cloud cover and rain differ from the world's and from each other's
void add_zones(ecs::World& w, std::uint32_t n) {
    const Weather* world = find_weather(w);
    if (world == nullptr) return;
    const ResolvedWeather base = preset_weather(world->preset, *world);
    for (std::uint32_t i = 0; i < n; ++i) {
        const ecs::Entity e = w.create<scene::Transform, WeatherZone>();
        w.get<scene::Transform>(e)->position = {0, 0, -(150.0f + 300.0f * static_cast<float>(i)) - 125.0f};
        WeatherZone& z = *w.get<WeatherZone>(e);
        z.size = {4000, 3000, 250};
        z.blend = 40;
        z.preset = WeatherPreset::Custom;
        z.wind_speed = base.wind_speed + 2.0f * static_cast<float>(i + 1);
        z.wind_direction = base.wind_direction;
        z.gustiness = base.gustiness;
        z.cloud_coverage = std::min(1.0f, base.cloud_coverage + 0.3f + 0.05f * static_cast<float>(i));
        z.cloud_density = base.cloud_density;
        z.rain = std::min(1.0f, 0.3f + 0.05f * static_cast<float>(i));
        z.fog_density = base.fog_density + 0.0005f * static_cast<float>(i + 1);
        z.cirrus = base.cirrus;
    }
}

WeatherPreset preset_of(CaptureWeather c) {
    switch (c) {
        case CaptureWeather::Overcast: return WeatherPreset::Overcast;
        case CaptureWeather::Rain: return WeatherPreset::Rain;
        case CaptureWeather::Storm: return WeatherPreset::Storm;
        default: return WeatherPreset::Clear;
    }
}

}  // namespace

StageEntities build_stage(rn::Renderer& r, ecs::World& world, double hours, WeatherPreset preset, CloudTier tier) {
    std::uint64_t next_id = 1000;
    return build_stage_with(r, world, stage_assets(r), hours, preset, tier, next_id);
}

// the first view, height or switch a capture's options name twice ("" when none): each twin would write the other's files
std::string repeated_entry(const CaptureOptions& o) {
    std::vector<std::string> seen;
    const auto add = [&](const std::string& name) {
        if (std::find(seen.begin(), seen.end(), name) != seen.end()) return false;
        seen.push_back(name);
        return true;
    };
    for (const CaptureCamera cam : o.cameras) if (!add(std::string("camera ") + kCameraNames[static_cast<std::size_t>(cam)])) return std::string("camera ") + kCameraNames[static_cast<std::size_t>(cam)];
    for (const CaptureTime& t : o.times) if (!add("time " + t.name)) return "time " + t.name;
    for (const CaptureWeather w : o.weathers) if (!add(std::string("weather ") + kWeatherNames[static_cast<std::size_t>(w)])) return std::string("weather ") + kWeatherNames[static_cast<std::size_t>(w)];
    for (const WaterWeatherTier q : o.qualities) if (!add(std::string("quality ") + kQualityNames[static_cast<std::size_t>(q)])) return std::string("quality ") + kQualityNames[static_cast<std::size_t>(q)];
    for (const CaptureOff off : o.off) if (!add(std::string("--off ") + kOffNames[static_cast<std::size_t>(off)])) return std::string("--off ") + kOffNames[static_cast<std::size_t>(off)];
    for (const float h : o.camera_heights) {
        const std::string name = "height " + std::to_string(jage::core::saturate_cast<long long>(std::round(static_cast<double>(h) * 1000.0))) + " mm";
        if (!add(name)) return name;
    }
    return {};
}

bool run_cycle(const CycleOptions& o, CycleReport& out, std::string& error) {
    out = {};
    r::DeviceDesc dd;
    dd.name = "weather-cycle";
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    if (!dev || dev->capabilities().backend == r::Backend::Null) { error = "no native GPU backend"; return false; }
    rn::Renderer rnd(*dev);
    if (!rnd.init(error)) return false;
    attach_renderer(rnd);
    if (!jobs::started()) jobs::start(0);
    ecs::World w;
    Staged st;
    WorldStage ws;
    if (o.world) { if (!build_world_stage(rnd, w, 1, 0, WeatherPreset::Clear, CloudTier::Auto, st, ws, error)) { detach_renderer(rnd); return false; } }
    else st = build_stage(rnd, w, 0, WeatherPreset::Clear, CloudTier::Auto);
    Sky& sky = *w.get<Sky>(st.sky);
    sky.time_of_day = 0;
    sky.day_length_minutes = static_cast<float>(24.0 * 60.0 / o.speed);
    Weather& we = *w.get<Weather>(st.weather);
    we.target = WeatherPreset::Storm;
    we.transition_start = jage::core::saturate_cast<std::uint64_t>(std::round(o.transition_at * 3600.0 / o.speed * 1000.0));  // the tour drives its own 1000 Hz clock
    we.transition_seconds = static_cast<float>(o.transition_hours * 3600.0 / o.speed);
    w.get<rn::Camera>(st.camera)->exposure_mode = rn::ExposureMode::Auto;  // the player's camera follows the day
    out.frames = jage::core::saturate_cast<std::uint64_t>(std::round(o.hours * 3600.0 / o.speed * o.fps));
    rn::RenderSettings s;
    s.width = o.width;
    s.height = o.height;
    s.msaa = 4;
    s.shadow_distance = 200;
    s.environment_amortised = true;  // the player's: a bake spread over frames
    s.water_weather_tier = static_cast<rn::WaterWeatherTier>(o.quality);
    s.sky_gpu_tables = o.gpu_tables;
    s.sky_table_prefetch = o.prefetch;
    Timer timer(*dev, s);
    std::vector<double> cpu, table_gpu;
    cpu.reserve(static_cast<std::size_t>(out.frames));
    // the first second makes the pipelines and the first tables: reported apart from the cycle
    const auto warmup = jage::core::saturate_cast<std::uint64_t>(std::round(o.fps));
    const RenderStats before = render_stats(rnd);
    const std::uint32_t built_before = tables_built_in_frame(), waited_before = tables_waited_in_frame(), late_before = rnd.late_pipelines();
    bool ok = true;
    for (std::uint64_t i = 0; i < out.frames && ok; ++i) {
        s.time_seconds = static_cast<double>(i) / o.fps;
        s.sim_base_hz = 1000;
        s.sim_step = core::saturate_cast<std::uint64_t>(std::round(s.time_seconds * 1000.0));
        const std::uint32_t cpu_tables = render_stats(rnd).table_builds;
        const core::Nanoseconds z0 = core::now();
        const std::int64_t t0 = platform::monotonic_ns();
        ok = timer.frame(rnd, w, s, error);
        const double ms = static_cast<double>(platform::monotonic_ns() - t0) / 1e6;
        core::mark_frame();
        const RenderStats rs = render_stats(rnd);
        if (i < warmup) { out.warmup_worst_ms = std::max(out.warmup_worst_ms, ms); continue; }
        cpu.push_back(ms);
        const double hour = hours_at(sky, s.sim_step, s.sim_base_hz);
        const bool cpu_table = rs.table_builds != cpu_tables, bake = rnd.stats().environment_baked;
        if (ms > out.worst_ms) { out.worst_ms = ms; out.worst_hour = hour; }
        if (cpu_table) out.worst_cpu_table_ms = std::max(out.worst_cpu_table_ms, ms);
        if (rnd.stats().environment_bake_started) ++out.bakes;
        if (ms > 1000.0 / 60.0) { ++out.over_16; if (out.slow.size() < 64) out.slow.push_back({hour, ms, cpu_table, bake, i, {}}); }
        if (o.profile_over_ms > 0 && ms > o.profile_over_ms && out.profiled.size() < 64) {
            // the zones of every thread that overlap the frame, clipped to it, the longest twelve
            CycleFrame f{hour, ms, cpu_table, bake, i, {}};
            const core::Nanoseconds z1 = core::now();
            const core::Capture cap = core::capture();
            std::vector<const core::Zone*> hits;
            for (const core::Zone& z : cap.zones) if (z.end > z0 && z.start < z1) hits.push_back(&z);
            const auto inside = [&](const core::Zone* z) { return std::min(z->end, z1) - std::max(z->start, z0); };
            const std::size_t keep = std::min<std::size_t>(12, hits.size());
            std::partial_sort(hits.begin(), hits.begin() + static_cast<std::ptrdiff_t>(keep), hits.end(), [&](const core::Zone* a, const core::Zone* b) { return inside(a) > inside(b); });
            for (std::size_t k = 0; k < keep; ++k) f.zones.push_back({std::string(hits[k]->name), std::string(hits[k]->subsystem), hits[k]->thread, hits[k]->depth, static_cast<double>(inside(hits[k])) / 1e6});
            out.profiled.push_back(std::move(f));
        }
        if (ms > 1000.0 / 30.0) ++out.over_33;
        if (rs.gpu_tables && rs.table_gpu_ms > 0) table_gpu.push_back(rs.table_gpu_ms);
    }
    const RenderStats after = render_stats(rnd);
    std::sort(cpu.begin(), cpu.end());
    const auto pct = [&](double p) { return cpu.empty() ? 0.0 : cpu[std::min(cpu.size() - 1, static_cast<std::size_t>(p * static_cast<double>(cpu.size())))]; };
    out.median_ms = pct(0.5);
    out.p99_ms = pct(0.99);
    out.p999_ms = pct(0.999);
    out.tier = static_cast<WaterWeatherTier>(after.tier);
    out.cpu_tables = after.table_builds - before.table_builds;
    out.gpu_tables = after.gpu_table_builds - before.gpu_table_builds;
    out.built_in_frame = tables_built_in_frame() - built_before;
    out.waited = tables_waited_in_frame() - waited_before;
    out.late_pipelines = rnd.late_pipelines() - late_before;
    out.table_gpu_ms = median(table_gpu);
    if (o.world) { release_world_stage(rnd, w); detach_world_stage(rnd); }
    detach_renderer(rnd);
    return ok;
}

bool capture_sky(const CaptureOptions& o, std::vector<CaptureShot>& shots, std::string& error) {
    if (const std::string twice = repeated_entry(o); !twice.empty()) { error = "the capture names " + twice + " twice: both would write the same files"; return false; }
    r::DeviceDesc dd;
    dd.name = "weather-capture";
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    if (!dev || dev->capabilities().backend == r::Backend::Null) { error = "no native GPU backend"; return false; }
    rn::Renderer rnd(*dev);
    if (!rnd.init(error)) return false;
    attach_renderer(rnd);
    if (!jobs::started()) jobs::start(0);
    if (!o.out_dir.empty() && !platform::create_directories(o.out_dir)) { error = "cannot create " + o.out_dir; return false; }
    if (o.world && !world_stage_available()) { error = "the world stage is not linked: jage::water_render registers it"; return false; }
    std::vector<Tile> tiles;
    Capture c{*dev, rnd, o, shots, tiles, error};
    bool ok = true;
    for (std::size_t ti = 0; ti < o.times.size() && ok; ++ti) {
        for (std::size_t wi = 0; wi < o.weathers.size() && ok; ++wi) {
            const CaptureTime& time = o.times[ti];
            ecs::World w;
            Staged st;
            WorldStage ws;
            if (o.world) ok = build_world_stage(rnd, w, o.seed, time.hours, preset_of(o.weathers[wi]), o.tier, st, ws, error);
            else st = build_stage(rnd, w, time.hours, preset_of(o.weathers[wi]), o.tier);
            if (!ok) break;
            prepare_capture(rnd, w, st, o.weathers[wi], time, o.post);
            add_zones(w, o.zones);
            if (o.coverage >= 0 || o.cloud_altitude > 0 || o.cloud_thickness > 0) {
                Weather& we = *w.get<Weather>(st.weather);
                make_custom(we);
                if (o.coverage >= 0) we.cloud_coverage = o.coverage;
                if (o.cloud_altitude > 0) we.cloud_altitude = o.cloud_altitude;
                if (o.cloud_thickness > 0) we.cloud_thickness = o.cloud_thickness;
            }
            if (o.fog_layer > 0) {
                Weather& we = *w.get<Weather>(st.weather);
                make_custom(we);
                we.fog_layer_density = o.fog_layer;
                we.fog_layer_height = o.fog_layer_height;
            }
            soak(w, st.weather);
            for (std::size_t qi = 0; qi < o.qualities.size() && ok; ++qi) {
                const std::size_t heights = std::max<std::size_t>(1, o.camera_heights.size());
                for (std::size_t ci = 0; ci < o.cameras.size() && ok; ++ci) {
                    for (std::size_t hi = 0; hi < heights && ok; ++hi) {
                        const float height = o.camera_heights.empty() ? 0.0f : o.camera_heights[hi];
                        const View v{w, st, o.world ? &ws : nullptr, time, ti, wi, qi, ci, hi, height, o.weathers[wi], o.qualities[qi], o.cameras[ci]};
                        if (o.path != CapturePath::None) { ok = shoot_path(c, v); continue; }
                        if (!place_camera(w, st, v.ws, v.camera, o.pitch, o.yaw, v.height)) { error = std::string("the view ") + kCameraNames[static_cast<std::size_t>(v.camera)] + " needs --stage world"; ok = false; break; }
                        ok = shoot(c, v);
                    }
                }
            }
            if (o.world) release_world_stage(rnd, w);
        }
    }
    if (o.world) detach_world_stage(rnd);
    detach_renderer(rnd);
    if (!ok) return false;
    if (o.sheet && !o.out_dir.empty() && !shots.empty()) {
        const std::size_t rows = o.cameras.size() * std::max<std::size_t>(1, o.camera_heights.size()), cols = o.times.size() * (o.off.size() + 1);
        for (std::size_t wi = 0; wi < o.weathers.size(); ++wi)
            for (std::size_t qi = 0; qi < o.qualities.size(); ++qi) {
                std::vector<const Tile*> mine;
                for (const Tile& t : tiles) if (t.sheet == wi * o.qualities.size() + qi) mine.push_back(&t);
                if (mine.empty()) continue;
                const std::string name = std::string("sheet-") + (o.world ? "world-" : "boxes-") + kWeatherNames[static_cast<std::size_t>(o.weathers[wi])] + "-" + kQualityNames[static_cast<std::size_t>(o.qualities[qi])] + ".png";
                const std::string path = platform::join(o.out_dir, name);
                const std::string title = std::string(o.world ? "WORLD STAGE " : "BOX STAGE ") + kWeatherNames[static_cast<std::size_t>(o.weathers[wi])] + " QUALITY " + kQualityNames[static_cast<std::size_t>(o.qualities[qi])] + " " +
                                          std::to_string(o.width) + "X" + std::to_string(o.height) + (o.post ? " POST" : "");
                if (!write_sheet(path, title, mine, rows, cols, error)) return false;
                shots.back().sheets.push_back(path);
            }
    }
    return error.empty();
}

namespace {

std::string option(std::span<const std::string_view> args, std::string_view name, std::string_view fallback) {
    for (std::size_t i = 0; i + 1 < args.size(); ++i) if (args[i] == name) return std::string(args[i + 1]);
    return std::string(fallback);
}
bool has(std::span<const std::string_view> args, std::string_view name) { return std::find(args.begin(), args.end(), name) != args.end(); }
std::vector<std::string> split(const std::string& s) {
    std::vector<std::string> out;
    std::size_t at = 0;
    while (at <= s.size()) {
        const std::size_t comma = s.find(',', at);
        out.push_back(s.substr(at, comma == std::string::npos ? std::string::npos : comma - at));
        if (comma == std::string::npos) break;
        at = comma + 1;
    }
    return out;
}

constexpr const char* kUsage = "usage: jage weather capture --out dir [--stage boxes|world] [--seed n] [--camera stage|horizon|lookup-45|lookup-90|above-600|above-2600|above-3600|above-8000|forest|interior|sun|all,...] [--pitch deg] [--yaw deg] [--camera-height m,...] [--hours noon|low|night|h,...] [--weather clear|scattered|overcast|rain|storm,...] [--quality auto|low|medium|high,...] [--tier layer|volumetric|off] [--post on|off] [--exposure auto|ev] [--off clouds|fog|tier|night|milky-way|stars|shafts|overhead-map|rain-drops|rain-impacts|wetness|detail|near|alto|cirrus|far-deck|cloud-shadows,...] [--moon-phase p] [--moon-diameter deg] [--moon-disc s] [--moon-disc-white w] [--moon-sky s] [--path move|fly|walk|tilt|stand] [--sequence n] [--motion] [--sheet] [--width w --height h] [--frames n] [--seconds s] [--zones n] [--fog-layer d] [--layer-height m] [--coverage c] [--cloud-altitude m] [--cloud-thickness m]\n";

constexpr const char* kCycleUsage = "usage: jage weather cycle [--stage boxes|world] [--quality auto|low|medium|high] [--hours h] [--speed s] [--fps f] [--width w --height h] [--transition-at h] [--transition-hours h] [--gpu-tables on|off] [--prefetch on|off] [--profile-over ms]\n";

int cycle_command(std::span<const std::string_view> rest) {
    CycleOptions o;
    const std::string stage = option(rest, "--stage", "world"), quality = option(rest, "--quality", "auto");
    const auto on = [&](std::string_view name) { const std::string v = option(rest, name, "on"); return v == "on" ? 1 : v == "off" ? 0 : -1; };
    const int gpu = on("--gpu-tables"), prefetch = on("--prefetch");
    const bool tier_ok = quality == "auto" || quality == "low" || quality == "medium" || quality == "high";
    if (quality == "low") o.quality = WaterWeatherTier::Low;
    else if (quality == "medium") o.quality = WaterWeatherTier::Medium;
    else if (quality == "high") o.quality = WaterWeatherTier::High;
    o.world = stage == "world";
    const detail::NumericOptions numbers{rest};
    int width = static_cast<int>(o.width), height = static_cast<int>(o.height);
    if (!numbers.read("--hours", o.hours) || !numbers.read("--speed", o.speed) || !numbers.read("--fps", o.fps) ||
        !numbers.read("--transition-at", o.transition_at) || !numbers.read("--transition-hours", o.transition_hours) ||
        !numbers.read("--width", width) || !numbers.read("--height", height) || !numbers.read("--profile-over", o.profile_over_ms)) return 2;
    o.width = static_cast<std::uint32_t>(std::max(16, width));
    o.height = static_cast<std::uint32_t>(std::max(16, height));
    o.gpu_tables = gpu == 1;
    o.prefetch = prefetch == 1;
    o.profile_over_ms = std::max(0.0, o.profile_over_ms);
    if ((stage != "boxes" && stage != "world") || !tier_ok || gpu < 0 || prefetch < 0 || !(o.hours > 0) || !(o.speed > 0) || !(o.fps > 0) || !(o.transition_hours > 0)) { std::printf("%s", kCycleUsage); return 2; }
    CycleReport c;
    std::string error;
    if (!run_cycle(o, c, error)) { std::printf("weather cycle: %s\n", error.c_str()); return 1; }
    using core::json::Value;
    const auto n = [](std::uint64_t v) { return Value(static_cast<double>(v)); };
    core::json::Array slow;
    for (const CycleFrame& f : c.slow) slow.push_back(Value(Object{{"hour", Value(f.hour)}, {"ms", Value(f.ms)}, {"cpu_table", Value(f.cpu_table)}, {"bake", Value(f.bake)}}));
    core::json::Array profiled;
    for (const CycleFrame& f : c.profiled) {
        core::json::Array zones;
        for (const CycleZone& z : f.zones) zones.push_back(Value(Object{{"zone", Value(z.subsystem + "/" + z.name)}, {"thread", n(z.thread)}, {"depth", n(z.depth)}, {"ms", Value(z.ms)}}));
        profiled.push_back(Value(Object{{"frame", n(f.index)}, {"hour", Value(f.hour)}, {"ms", Value(f.ms)}, {"cpu_table", Value(f.cpu_table)}, {"bake", Value(f.bake)}, {"zones", Value(std::move(zones))}}));
    }
    Object out{{"frames", n(c.frames)}, {"game_hours", Value(o.hours)}, {"speed", Value(o.speed)}, {"fps", Value(o.fps)}, {"quality", Value(quality)}, {"gpu_tables", Value(o.gpu_tables)},
               {"prefetch", Value(o.prefetch)}, {"tier", Value(std::string(rn::water_weather_tier_name(static_cast<rn::WaterWeatherTier>(c.tier))))}, {"warmup_worst_frame_ms", Value(c.warmup_worst_ms)},
               {"worst_frame_ms", Value(c.worst_ms)}, {"worst_frame_hour", Value(c.worst_hour)}, {"worst_cpu_table_frame_ms", Value(c.worst_cpu_table_ms)}, {"median_frame_ms", Value(c.median_ms)},
               {"p99_frame_ms", Value(c.p99_ms)}, {"p999_frame_ms", Value(c.p999_ms)}, {"frames_over_16_7_ms", n(c.over_16)}, {"frames_over_33_3_ms", n(c.over_33)}, {"cpu_tables", n(c.cpu_tables)},
               {"gpu_tables_built", n(c.gpu_tables)}, {"atmosphere_tables_built_in_frame", n(c.built_in_frame)}, {"atmosphere_tables_waited_for", n(c.waited)}, {"bakes", n(c.bakes)},
               {"late_pipelines", n(c.late_pipelines)}, {"slow_frames", Value(std::move(slow))}, {"profiled_frames", Value(std::move(profiled))}, {"table_gpu_ms_median", Value(c.table_gpu_ms)}};
    std::printf("%s\n", core::json::write(Value(std::move(out))).c_str());
    return 0;
}

int render_command(std::string_view sub, std::span<const std::string_view> rest) {
    if (sub == "cycle") return cycle_command(rest);
    CaptureOptions o;
    o.out_dir = option(rest, "--out", "");
    if (o.out_dir.empty()) { std::printf("%s", kUsage); return 2; }
    const std::string stage = option(rest, "--stage", "boxes");
    if (stage != "boxes" && stage != "world") { std::printf("stages: boxes, world\n"); return 2; }
    o.world = stage == "world";
    const detail::NumericOptions numbers{rest};
    std::int64_t seed = 1;
    int width = 1280, height = 720, frame_count = 30, zones = 0, sequence = 12;
    double pitch = 0, yaw = 0, moon_phase = static_cast<double>(o.moon_phase);
    if (!numbers.read("--seed", seed) || !numbers.read("--width", width) || !numbers.read("--height", height) ||
        !numbers.read("--frames", frame_count) || !numbers.read("--seconds", o.seconds) || !numbers.read("--zones", zones) ||
        !numbers.read("--fog-layer", o.fog_layer) || !numbers.read("--layer-height", o.fog_layer_height) ||
        !numbers.read("--pitch", pitch) || !numbers.read("--yaw", yaw) || !numbers.read("--moon-phase", moon_phase) ||
        !numbers.read("--moon-diameter", o.moon_diameter) || !numbers.read("--moon-disc", o.moon_disc) || !numbers.read("--moon-disc-white", o.moon_disc_white) ||
        !numbers.read("--moon-sky", o.moon_sky) || !numbers.read("--sequence", sequence)) return 2;
    o.seed = static_cast<std::uint64_t>(std::max<std::int64_t>(0, seed));
    o.width = static_cast<std::uint32_t>(std::max(16, width));
    o.height = static_cast<std::uint32_t>(std::max(16, height));
    o.timing_frames = static_cast<std::uint32_t>(std::max(0, frame_count));
    o.zones = static_cast<std::uint32_t>(std::clamp(zones, 0, 64));
    o.sequence = static_cast<std::uint32_t>(std::clamp(sequence, 1, 3600));
    o.fog_layer = std::clamp(o.fog_layer, 0.0f, 0.1f);
    o.fog_layer_height = std::clamp(o.fog_layer_height, 1.0f, 5000.0f);
    double coverage = -1, cloud_altitude = -1, cloud_thickness = -1;
    if (!numbers.read("--coverage", coverage) || !numbers.read("--cloud-altitude", cloud_altitude) || !numbers.read("--cloud-thickness", cloud_thickness)) return 2;
    o.coverage = static_cast<float>(std::clamp(coverage, -1.0, 1.0));
    o.cloud_altitude = static_cast<float>(std::clamp(cloud_altitude, -1.0, 12000.0));
    o.cloud_thickness = static_cast<float>(std::clamp(cloud_thickness, -1.0, 6000.0));
    if (has(rest, "--camera-height")) {
        for (const std::string& h : split(option(rest, "--camera-height", ""))) {
            double m = 0;
            if (!detail::parse_number(h, m) || !(m > 0 && m <= 1000000)) { std::printf("--camera-height takes metres above 0, a list: 2,600,8000,100000\n"); return 2; }
            o.camera_heights.push_back(static_cast<float>(m));
        }
    }
    if (has(rest, "--pitch")) o.pitch = static_cast<float>(std::clamp(pitch, -90.0, 90.0));
    if (has(rest, "--yaw")) o.yaw = static_cast<float>(std::remainder(yaw, 360.0));
    constexpr std::string_view kTiers[] = {"auto", "layer", "volumetric", "off"};
    const std::string_view tier = core::named_choice(kTiers, option(rest, "--tier", "auto"));
    if (tier.empty()) { std::printf("--tier takes auto, layer, volumetric or off\n"); return 2; }
    o.tier = tier == "layer" ? CloudTier::Layer : tier == "volumetric" ? CloudTier::Volumetric : tier == "off" ? CloudTier::Off : CloudTier::Auto;
    o.times.clear();
    for (const std::string& h : split(std::string(numbers.value("--hours", o.world ? "noon" : "6,10,12,18,21")))) {
        CaptureTime t;
        if (!capture_time_from(h, t)) { std::printf("--hours takes noon, low, night or an hour from 0 to 24\n"); return 2; }
        o.times.push_back(t);
    }
    o.weathers.clear();
    for (const std::string& name : split(option(rest, "--weather", "clear,overcast,rain,storm"))) {
        bool found = false;
        for (std::size_t i = 0; i < std::size(kWeatherNames); ++i) if (name == kWeatherNames[i]) { o.weathers.push_back(static_cast<CaptureWeather>(i)); found = true; }
        if (!found) { std::printf("weathers: clear, scattered, overcast, rain, storm\n"); return 2; }
    }
    o.cameras.clear();
    for (const std::string& name : split(option(rest, "--camera", o.world ? "horizon" : "stage"))) {
        if (name == "all") {
            for (std::size_t i = 1; i < static_cast<std::size_t>(CaptureCamera::Sun); ++i) if (o.world || i < static_cast<std::size_t>(CaptureCamera::Forest)) o.cameras.push_back(static_cast<CaptureCamera>(i));
            continue;
        }
        CaptureCamera c;
        if (!capture_camera_from(name, c)) { std::printf("cameras: stage, horizon, lookup-45, lookup-90, above-600, above-2600, above-3600, above-8000, forest, interior, sun, all\n"); return 2; }
        if (!o.world && (c == CaptureCamera::Forest || c == CaptureCamera::Interior)) { std::printf("the view %s needs --stage world\n", name.c_str()); return 2; }
        o.cameras.push_back(c);
    }
    o.qualities.clear();
    for (const std::string& name : split(option(rest, "--quality", "auto"))) {
        bool found = false;
        for (std::size_t i = 0; i < std::size(kQualityNames); ++i) if (name == kQualityNames[i]) { o.qualities.push_back(static_cast<WaterWeatherTier>(i)); found = true; }
        if (!found) { std::printf("qualities: auto, low, medium, high\n"); return 2; }
    }
    if (has(rest, "--off")) {
        for (const std::string& name : split(option(rest, "--off", ""))) {
            bool found = false;
            for (std::size_t i = 0; i < std::size(kOffNames); ++i) if (name == kOffNames[i]) { o.off.push_back(static_cast<CaptureOff>(i)); found = true; }
            if (!found) { std::printf("--off takes clouds, fog, tier, night, milky-way, stars, shafts, overhead-map, rain-drops, rain-impacts, wetness, detail, near, alto, cirrus, far-deck, cloud-shadows\n"); return 2; }
        }
    }
    if (!(moon_phase >= 0.0 && moon_phase <= 1.0)) { std::printf("--moon-phase takes 0 to 1\n"); return 2; }
    o.moon_phase = static_cast<float>(moon_phase);
    if (!(o.moon_diameter >= 0.0f && o.moon_diameter <= 20.0f)) { std::printf("--moon-diameter takes 0 to 20\n"); return 2; }
    if (!(o.moon_disc >= 0.0f && o.moon_disc <= 4.0f)) { std::printf("--moon-disc takes 0 to 4\n"); return 2; }
    if (!(o.moon_disc_white >= 0.0f && o.moon_disc_white <= 64.0f)) { std::printf("--moon-disc-white takes 0 to 64\n"); return 2; }
    if (!(o.moon_sky >= 0.0f && o.moon_sky <= 1.0f)) { std::printf("--moon-sky takes 0 to 1\n"); return 2; }
    o.post = o.world;
    if (has(rest, "--post")) {
        const std::string post = option(rest, "--post", "on");
        o.post = post != "off";
    }
    const std::string_view exposure = numbers.value("--exposure", "auto");
    if (exposure == "auto") o.exposure = CaptureExposure::Auto;
    else {
        double ev = 0;
        if (!detail::parse_number(exposure, ev) || ev < -10 || ev > 25) { std::printf("--exposure takes auto or an EV100 from -10 to 25\n"); return 2; }
        o.exposure = CaptureExposure::Fixed;
        o.exposure_ev100 = static_cast<float>(ev);
    }
    const std::string path = option(rest, "--path", "");
    if (path == "move") o.path = CapturePath::Move;
    else if (path == "fly") o.path = CapturePath::Fly;
    else if (path == "walk") o.path = CapturePath::Walk;
    else if (path == "tilt") o.path = CapturePath::Tilt;
    else if (path == "stand") o.path = CapturePath::Stand;
    else if (!path.empty()) { std::printf("--path takes move, fly, walk, tilt or stand\n"); return 2; }
    o.motion = has(rest, "--motion");
    o.sheet = has(rest, "--sheet");
    if (o.motion && o.path != CapturePath::Move && o.path != CapturePath::Fly) { std::printf("--motion measures a --path move or fly\n"); return 2; }
    std::vector<CaptureShot> shots;
    std::string error;
    if (!capture_sky(o, shots, error)) { std::printf("weather capture: %s\n", error.c_str()); return 1; }
    const auto costs = [](const std::vector<CaptureCost>& v) {
        Object out;
        for (const CaptureCost& c : v) out.emplace_back(c.name, Value(c.ms));
        return Value(std::move(out));
    };
    Array a, sheets;
    for (const CaptureShot& s : shots) {
        Object shot{{"hours", Value(s.hours)}, {"time", Value(s.time)}, {"camera", Value(s.camera)}, {"weather", Value(kWeatherNames[static_cast<std::size_t>(s.weather)])},
                    {"quality", Value(kQualityNames[static_cast<std::size_t>(s.quality)])}, {"off", Value(s.off)}, {"exposure_ev100", Value(static_cast<double>(s.exposure_ev100))}, {"path", Value(s.path)},
                    {"cpu_ms", Value(s.cpu_ms)}, {"gpu_ms", Value(s.gpu_ms)}, {"cloud_gpu_ms", Value(s.cloud_gpu_ms)}, {"cloud_history_gpu_ms", Value(s.cloud_history_gpu_ms)},
                    {"cloud_composite_gpu_ms", Value(s.cloud_composite_gpu_ms)}, {"rain_gpu_ms", Value(s.rain_gpu_ms)}, {"table_ms", Value(s.table_ms)}, {"table_gpu_ms", Value(s.table_gpu_ms)}, {"rebuild_frame_ms", Value(s.rebuild_ms)},
                    {"bake_ms", Value(s.bake_ms)}, {"gpu_passes_ms", costs(s.gpu_passes)}, {"cpu_zones_ms", costs(s.cpu_zones)}};
        if (!s.frames.empty()) {
            Array frames;
            for (const std::string& f : s.frames) frames.push_back(Value(f));
            shot.emplace_back("frames", Value(std::move(frames)));
            shot.emplace_back("strip", Value(s.strip));
        }
        if (s.motion.measured)
            shot.emplace_back("cloud_motion", Value(Object{{"edges", Value(static_cast<std::int64_t>(s.motion.edges))}, {"mean_px", Value(s.motion.mean_px)}, {"ring", Value(s.motion.ring)}, {"field", Value(s.motion.field)}}));
        if (s.pops.measured)
            shot.emplace_back("fly_pops", Value(Object{{"frames", Value(static_cast<std::int64_t>(s.pops.frames))}, {"near_start", Value(static_cast<std::int64_t>(s.pops.near_start))}, {"at_near_start", Value(s.pops.at_near_start)},
                                                       {"worst", Value(s.pops.worst)}, {"worst_frame", Value(static_cast<std::int64_t>(s.pops.worst_frame))},
                                                       {"worst_table", Value(s.pops.worst_table)}}));
        for (const std::string& p : s.sheets) sheets.push_back(Value(p));
        a.push_back(Value(std::move(shot)));
    }
    std::printf("%s\n", core::json::write(Value(Object{{"stage", Value(stage)}, {"tier", Value(tier)}, {"width", Value(static_cast<std::int64_t>(o.width))}, {"height", Value(static_cast<std::int64_t>(o.height))},
                                                       {"zones", Value(static_cast<std::int64_t>(o.zones))}, {"fog_layer", Value(static_cast<double>(o.fog_layer))}, {"post", Value(o.post)}, {"exposure", Value(exposure)},
                                                       {"shots", Value(std::move(a))}, {"sheets", Value(std::move(sheets))}})).c_str());
    return 0;
}

// the sky renders: noon is blue and bright, the sunset horizon red, two frames of one moment are the same bits, the sun's light follows the Sky
bool probe_sky_render() {
    r::DeviceDesc dd;
    dd.name = "sky-render-probe";
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    if (!dev || dev->capabilities().backend == r::Backend::Null) return true;  // no GPU: the CPU probe covers the sky
    rn::Renderer rnd(*dev);
    std::string error;
    if (!rnd.init(error)) { core::emit(core::Severity::Error, "weather", "renderer: " + error); return false; }
    attach_renderer(rnd);
    struct Look { double hours; float zenith[3], horizon[3]; Vec3 sun; };
    Look noon{12, {}, {}, {}}, dusk{17.6, {}, {}, {}};
    for (Look* look : {&noon, &dusk}) {
        ecs::World w;
        const Staged st = build_stage(rnd, w, look->hours, WeatherPreset::Clear, CloudTier::Layer);
        w.get<Weather>(st.weather)->cloud_coverage = 0;
        w.get<Weather>(st.weather)->preset = WeatherPreset::Custom;
        w.get<Weather>(st.weather)->cirrus = 0;
        w.get<scene::Transform>(st.camera)->rotation = look_rotation({0, 1, 0.0001f});
        rn::RenderSettings s;
        s.width = 64;
        s.height = 36;
        s.msaa = 1;
        s.post = false;
        s.time_seconds = 3;
        std::vector<float> a, b, c;
        if (!rnd.render_to_float(w, s, a, error) || !rnd.render_to_float(w, s, b, error) || !rnd.render_to_float(w, s, c, error)) { core::emit(core::Severity::Error, "weather", "the sky did not render: " + error); return false; }
        if (const std::string gpu = r::gpu_error_text(*dev); !gpu.empty()) { core::emit(core::Severity::Error, "weather", gpu); return false; }
        if (b != c) {
            std::vector<float> d;
            const bool more = rnd.render_to_float(w, s, d, error);
            core::emit(core::Severity::Error, "weather", "two frames of one moment differ: " + r::moment_difference(b, c, s.width, more ? &d : nullptr, "sky_render-hour" + std::to_string(static_cast<int>(look->hours))));
            return false;
        }
        const std::size_t centre = (std::size_t{s.height / 2} * s.width + s.width / 2) * 4;
        for (int i = 0; i < 3; ++i) look->zenith[i] = c[centre + static_cast<std::size_t>(i)];
        const RenderStats stats = render_stats(rnd);
        look->sun = {stats.sun_direction[0], stats.sun_direction[1], stats.sun_direction[2]};
        // the horizon: the camera level, looking along -z
        w.get<scene::Transform>(st.camera)->rotation = look_rotation({0, 0.02f, -1});
        w.get<scene::Transform>(st.camera)->position = {0, 1.0f, 0};
        std::vector<float> h;
        if (!rnd.render_to_float(w, s, h, error)) return false;
        const std::size_t top = (std::size_t{s.height / 2 - 3} * s.width + s.width / 2) * 4;  // three rows above the horizon
        for (int i = 0; i < 3; ++i) look->horizon[i] = h[top + static_cast<std::size_t>(i)];
        // the sun's light follows the Sky
        const std::vector<rn::ExtractedLight>& lights = rnd.lights();
        if (lights.empty()) { core::emit(core::Severity::Error, "weather", "no light in the sky scene"); return false; }
        const rn::ExtractedLight& l = lights.front();
        const float dot = -(l.direction.x * look->sun.x + l.direction.y * look->sun.y + l.direction.z * look->sun.z);
        if (look->sun.y > 0.05f && dot < 0.9999f) { core::emit(core::Severity::Error, "weather", "the sun light does not point at the sun"); return false; }
    }
    detach_renderer(rnd);
    if (!(noon.zenith[2] > noon.zenith[0] && luminance(noon.zenith) > 0.02f)) { core::emit(core::Severity::Error, "weather", "the noon zenith is not blue"); return false; }
    if (!(dusk.horizon[0] > dusk.horizon[2])) { core::emit(core::Severity::Error, "weather", "the sunset horizon is not red"); return false; }
    return true;
}

// the clouds per tier (manual 38, "Quality tiers"): Auto the layer at Low, else the march at quarter resolution at Medium, half at High
bool probe_cloud_tiers() {
    r::DeviceDesc dd;
    dd.name = "cloud-tiers-probe";
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    if (!dev || dev->capabilities().backend == r::Backend::Null) return true;  // no GPU: nothing draws
    rn::Renderer rnd(*dev);
    std::string error;
    if (!rnd.init(error)) { core::emit(core::Severity::Error, "weather", "renderer: " + error); return false; }
    attach_renderer(rnd);
    struct Case { rn::WaterWeatherTier tier; CloudTier clouds; bool layer; std::uint32_t span; };
    const Case cases[] = {{rn::WaterWeatherTier::Low, CloudTier::Auto, true, 0}, {rn::WaterWeatherTier::Low, CloudTier::Volumetric, false, 4}, {rn::WaterWeatherTier::Medium, CloudTier::Auto, false, 4},
                          {rn::WaterWeatherTier::High, CloudTier::Auto, false, 2}};
    for (const Case& c : cases) {
        ecs::World w;
        (void)build_stage(rnd, w, 10, WeatherPreset::Overcast, c.clouds);
        rn::RenderSettings s;
        s.width = 64;
        s.height = 36;
        s.msaa = 1;
        s.post = false;
        s.time_seconds = 3;
        s.water_weather_tier = c.tier;
        std::vector<float> px;
        if (!rnd.render_to_float(w, s, px, error)) { core::emit(core::Severity::Error, "weather", "the clouds did not render: " + error); return false; }
        const RenderStats st = render_stats(rnd);
        if (st.layer_clouds != c.layer || st.volumetric_clouds == c.layer || st.cloud_span != c.span) {
            core::emit(core::Severity::Error, "weather", std::string(rn::water_weather_tier_name(c.tier)) + ": clouds layer " + std::to_string(st.layer_clouds) + ", march span " + std::to_string(st.cloud_span));
            return false;
        }
    }
    detach_renderer(rnd);
    return true;
}

// the weather zones on the GPU (manual 38, "Weather zones"): a fog bank ahead, rain around the camera and an overcast's footprint over a
// clear world; every zone read, two frames of one moment alike, and the bank hiding what stands behind it
bool probe_zones_render() {
    r::DeviceDesc dd;
    dd.name = "weather-zones-probe";
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    if (!dev || dev->capabilities().backend == r::Backend::Null) return true;  // no GPU: the CPU probe covers the zones
    rn::Renderer rnd(*dev);
    std::string error;
    if (!rnd.init(error)) { core::emit(core::Severity::Error, "weather", "renderer: " + error); return false; }
    attach_renderer(rnd);
    rn::RenderSettings s;
    s.width = 64;
    s.height = 36;
    s.msaa = 1;
    s.post = false;
    s.time_seconds = 3;
    std::vector<float> plain, a, b;
    bool ok = true;
    for (int zoned = 0; zoned < 2 && ok; ++zoned) {
        ecs::World w;
        const Staged st = build_stage(rnd, w, 10, WeatherPreset::Custom, CloudTier::Layer);
        w.get<Weather>(st.weather)->cloud_coverage = 0;
        w.get<Weather>(st.weather)->cirrus = 0;
        const auto zone = [&](Vec3 at, Vec3 size, float blend) -> WeatherZone& {
            const ecs::Entity e = w.create<scene::Transform, WeatherZone>();
            w.get<scene::Transform>(e)->position = at;
            WeatherZone& z = *w.get<WeatherZone>(e);
            z.size = size;
            z.blend = blend;
            z.preset = WeatherPreset::Custom;
            return z;
        };
        if (zoned == 1) {
            zone({0, 0, -150}, {200, 200, 100}, 20).fog_density = 0.05f;
            zone({0, 0, 0}, {100, 100, 100}, 10).rain = 0.6f;
            zone({3000, 1500, -3000}, {6000, 3000, 6000}, 200).cloud_coverage = 0.9f;
        }
        ok = rnd.render_to_float(w, s, zoned == 0 ? plain : a, error) && (zoned == 0 || (rnd.render_to_float(w, s, a, error) && rnd.render_to_float(w, s, b, error)));
    }
    const RenderStats stats = render_stats(rnd);
    detach_renderer(rnd);
    if (!ok) { core::emit(core::Severity::Error, "weather", "the weather zones did not render: " + error); return false; }
    if (const std::string gpu = r::gpu_error_text(*dev); !gpu.empty()) { core::emit(core::Severity::Error, "weather", gpu); return false; }
    if (a != b) { core::emit(core::Severity::Error, "weather", "two frames of one moment with weather zones differ: " + r::moment_difference(a, b, s.width, nullptr, "weather_zones_render")); return false; }
    if (stats.weather_zones != 3 || !stats.rain) { core::emit(core::Severity::Error, "weather", "the frame did not read its three weather zones or the rain around the camera"); return false; }
    std::size_t changed = 0;
    for (std::size_t i = 0; i + 3 < a.size(); i += 4) changed += std::fabs(a[i + 1] - plain[i + 1]) > 0.05f * std::max(plain[i + 1], 0.02f) ? 1u : 0u;
    if (changed * 5 < a.size() / 4) { core::emit(core::Severity::Error, "weather", "the fog bank leaves the picture as it was"); return false; }
    return true;
}

// the world stage (manual 38, "The world stage"): two builds place the same entities, the forest and the room's lights stand, and a
// small horizon frame with the layer clouds is the same bits twice
bool probe_world_stage() {
    r::DeviceDesc dd;
    dd.name = "world-stage-probe";
    std::unique_ptr<r::Device> dev = r::create_device(dd);
    if (!dev || dev->capabilities().backend == r::Backend::Null) return true;  // no GPU: nothing draws
    if (!world_stage_available()) { core::emit(core::Severity::Error, "weather", "the world stage is not linked"); return false; }
    rn::Renderer rnd(*dev);
    std::string error;
    if (!rnd.init(error)) { core::emit(core::Severity::Error, "weather", "renderer: " + error); return false; }
    attach_renderer(rnd);
    WorldStage stages[2];
    std::vector<float> a, b;
    bool ok = true;
    for (int k = 0; k < 2 && ok; ++k) {
        ecs::World w;
        Staged st;
        ok = build_world_stage(rnd, w, 1, 12, WeatherPreset::Overcast, CloudTier::Layer, st, stages[k], error);
        if (ok && k == 1) {
            rn::RenderSettings s;
            s.width = 64;
            s.height = 36;
            s.msaa = 1;
            s.post = false;
            s.time_seconds = 3;
            s.depth_normals_prepass = false;  // the contact shadows accumulate over still frames: two frames of one moment differ by design
            s.contact_shadows = rn::ContactShadowsTier::Off;
            scene::TransformSystem transforms;
            ok = rnd.render_to_float(w, s, a, error);
            (void)transforms.update(w);
            ok = ok && rnd.render_to_float(w, s, a, error) && rnd.render_to_float(w, s, b, error);
        }
        release_world_stage(rnd, w);
    }
    detach_world_stage(rnd);
    detach_renderer(rnd);
    if (!ok) { core::emit(core::Severity::Error, "weather", "the world stage did not build or render: " + error); return false; }
    if (const std::string gpu = r::gpu_error_text(*dev); !gpu.empty()) { core::emit(core::Severity::Error, "weather", gpu); return false; }
    if (stages[0].hash != stages[1].hash || stages[0].entities != stages[1].entities) { core::emit(core::Severity::Error, "weather", "two builds of the world stage differ"); return false; }
    if (stages[0].trees < 300 || stages[0].lights != 16) { core::emit(core::Severity::Error, "weather", "the world stage has " + std::to_string(stages[0].trees) + " trees and " + std::to_string(stages[0].lights) + " room lights"); return false; }
    if (a != b) { core::emit(core::Severity::Error, "weather", "two frames of one moment of the world stage differ: " + r::moment_difference(a, b, 64, nullptr, "world-stage")); return false; }
    return true;
}

[[maybe_unused]] const bool g_registered = (register_render_command(&render_command), true);

}  // namespace

namespace {
// The stills' stage under an overcast sky at ten: ground, buildings, ridge, the clouds at the profile's tier.
bool run_quality_stage(rn::Renderer& r, const rn::RenderSettings&, const rn::QualitySceneVisit& visit, std::string&) {
    attach_renderer(r);
    ecs::World w;
    (void)build_stage(r, w, 10.0, WeatherPreset::Overcast, CloudTier::Auto);
    const CaptureOptions o;
    const bool ok = visit(w, settings_of(o, o.seconds, WaterWeatherTier::Auto));
    detach_renderer(r);
    return ok;
}

// The stage in full rain at ten: the streaks the rain density thins.
bool run_quality_rain(rn::Renderer& r, const rn::RenderSettings&, const rn::QualitySceneVisit& visit, std::string&) {
    attach_renderer(r);
    ecs::World w;
    const StageEntities st = build_stage(r, w, 10.0, WeatherPreset::Rain, CloudTier::Layer);
    w.get<Weather>(st.weather)->rain = 1;
    soak(w, st.weather);
    const CaptureOptions o;
    const bool ok = visit(w, settings_of(o, o.seconds, WaterWeatherTier::Auto));
    detach_renderer(r);
    return ok;
}
}  // namespace

JAGE_QUALITY_SCENE("weather-stage", "weather", "the weather stills' stage: ground, buildings and a ridge under an overcast sky at 10:00", &run_quality_stage, "shadow_distance");
JAGE_QUALITY_SCENE("rain-stage", "weather", "the weather stills' stage in full rain under the cloud layer at 10:00", &run_quality_rain, "shadow_distance");
}  // namespace jage::weather

JAGE_TEST_SCENE_PROBE("sky_render", "weather", &jage::weather::probe_sky_render);
JAGE_TEST_SCENE_PROBE("weather_zones_render", "weather", &jage::weather::probe_zones_render);
JAGE_TEST_SCENE_PROBE("cloud_tiers", "weather", &jage::weather::probe_cloud_tiers);
JAGE_TEST_SCENE_PROBE("world-stage", "weather", &jage::weather::probe_world_stage);
