#include "jage/renderer/scene_clipmap_scene.hpp"
// The water and weather tiers on a coastal sea (manual 37, "Reflection per tier" and "Cost per tier"): the setting, the reflection, the fallback, the cost
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/aa_scene.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/math.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/quality_settings.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/rendergraph/graph.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/components.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/spline/spline.hpp"
#include "jage/test/reference.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "jage/water/render.hpp"
#include "jage/water/water.hpp"
#include "jage/weather/render.hpp"
#include "jage/weather/weather.hpp"
#include "../../renderer/tests/velocity_reader.hpp"

namespace wa = jage::water;
namespace wk = jage::weather;
namespace rn = jage::renderer;
namespace rg = jage::rendergraph;
namespace e = jage::ecs;
using jage::scene::Transform;
using Tier = rn::WaterWeatherTier;

// the water's steepest step of a pixel under a hull's reflection (share of its range) and its mean squared step (per mille of the range squared), at Medium and High
constexpr double kHullSteepest[2] = {0.24, 0.29}, kHullStep[2] = {1.35, 2.15};
namespace {
constexpr double kPi = 3.14159265358979323846;
// the Low tier's water, fog and clouds at 1280 x 800 (ms): about twice the most of three rounds measured on the machine (M5 Max 0.929 ms)
constexpr double kLowBudgetM5 = 1.9, kLowBudgetM1 = 3.9;

// A second view can borrow the first view's pool.
struct Rig {
    std::unique_ptr<jage::rhi::Device> dev;
    std::unique_ptr<rn::Renderer> rnd;
    bool started_jobs = false;
    ~Rig() {
        if (started_jobs) jage::jobs::stop();
    }
    [[nodiscard]] bool open(const char* name) {
        dev = jage::test::create_native_device(name, false, "water tier rendering");
        if (!dev) return false;
        if (!jage::jobs::started()) {
            jage::jobs::start(0);
            started_jobs = true;
        }
        rnd = std::make_unique<rn::Renderer>(*dev);
        std::string error;
        if (!rnd->init(error)) { std::printf("    renderer: %s\n", error.c_str()); return false; }
        wa::attach_renderer(*rnd);
        wk::attach_renderer(*rnd);
        return true;
    }
};

// an unlit material of one colour
std::uint32_t unlit(rn::Renderer& r, const char* key, float red, float green, float blue) {
    if (const std::uint32_t had = r.materials().find(key); had != 0xFFFFFFFFu) return had;
    rn::GpuMaterial m;
    m.sampler = r.textures().sampler();
    m.base_color[0] = red; m.base_color[1] = green; m.base_color[2] = blue;
    m.flags = rn::kUnlit;
    return r.materials().add(key, m, "Lit", false, false);
}
e::Entity cube(rn::Renderer& r, e::World& w, jage::schema::Vec3 at, jage::schema::Vec3 scale, std::uint64_t id, std::uint32_t material) {
    const e::Entity x = w.create<Transform, rn::MeshRenderer>();
    w.get<Transform>(x)->position = at;
    w.get<Transform>(x)->scale = scale;
    rn::MeshRenderer* mr = w.get<rn::MeshRenderer>(x);
    mr->mesh.id = id;
    mr->material.id = id + 1;
    r.bind_mesh(mr->mesh.id, r.meshes().find("weather/cube"));
    r.bind_material(mr->material.id, material);
    return x;
}

// The river-map game's sea at 17:00 (the Swell of seed 2026) from 3 m up, `pitch` degrees down along -z: a red tower 140 m ahead and, with `block`, a dark block 12 m ahead
constexpr float kCamera[3] = {-300, 3, 4700};
struct SeaStage { e::Entity camera, weather, ocean, tower; };
SeaStage sea_stage(Rig& rig, e::World& w, float pitch, wk::CloudTier clouds, bool block = true) {
    wa::link_water_components();
    const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 17, wk::WeatherPreset::Custom, clouds);
    // the stage's ground and buildings go: the sea is the ground here
    std::vector<e::Entity> drop;
    {
        e::Query q(w, e::QueryDesc{{e::type_id<rn::MeshRenderer>()}, {}, {}, {}, false});
        for (e::ChunkView& v : q.chunks()) for (std::uint32_t i = 0; i < v.count; ++i) drop.push_back(v.entities()[i]);
    }
    for (const e::Entity x : drop) w.destroy(x);
    wk::Sky& sky = *w.get<wk::Sky>(st.sky);
    sky.sun_azimuth = 90;
    sky.sun_peak_elevation = 45;
    // the EV100 a camera picks for the sun at 17:00 here: 13.5 at 6 degrees up, 14.5 at 20
    const double up = std::asin(std::clamp(static_cast<double>(wk::sun_direction(sky, 17).y), -1.0, 1.0)) * 180.0 / kPi;
    sky.exposure_ev100 = static_cast<float>(up <= 6 ? 11 + 2.5 * std::max(up, 0.0) / 6 : up <= 20 ? 13.5 + (up - 6) / 14 : up <= 40 ? 14.5 + 0.5 * (up - 20) / 20 : 15);
    wk::Weather& we = *w.get<wk::Weather>(st.weather);
    we.preset = wk::WeatherPreset::Custom;
    we.cloud_coverage = 0.35f;
    we.cloud_density = 0.5f;
    we.cirrus = 0;
    we.fog_density = 0.00027f;
    we.wind_speed = 6;
    we.wind_direction = 40;
    const e::Entity oe = w.create<Transform, wa::Ocean>();
    wa::Ocean& o = *w.get<wa::Ocean>(oe);
    o.preset = wa::OceanPreset::Swell;
    o.seed = 2026;
    o.weather = wa::WeatherLink::Follow;
    const float half = static_cast<float>(static_cast<double>(pitch) * kPi / 360.0);
    w.get<Transform>(st.camera)->position = {kCamera[0], kCamera[1], kCamera[2]};
    w.get<Transform>(st.camera)->rotation = {std::sin(-half), 0, 0, std::cos(half)};
    rn::Camera& cam = *w.get<rn::Camera>(st.camera);
    cam.fov = 58;
    cam.near_plane = 0.3f;
    cam.far_plane = 50000;
    cam.ev100 = w.get<wk::Sky>(st.sky)->exposure_ev100;
    const e::Entity tower = cube(*rig.rnd, w, {kCamera[0], 35, kCamera[2] - 140}, {20, 70, 20}, 9100001, unlit(*rig.rnd, "water-tiers/red", 0.9f, 0.08f, 0.05f));
    if (block) (void)cube(*rig.rnd, w, {kCamera[0] + 2, 0.8f, kCamera[2] - 12}, {3, 1.6f, 6}, 9100003, unlit(*rig.rnd, "water-tiers/dark", 0.05f, 0.05f, 0.06f));
    return {st.camera, st.weather, oe, tower};
}
// a reflection probe 80 m ahead and 10 m up whose box holds the sea in view, captured on the first frame
void add_probe(e::World& w) {
    const e::Entity p = w.create<Transform, rn::ReflectionProbe>();
    w.get<Transform>(p)->position = {kCamera[0], 10, kCamera[2] - 80};
    rn::ReflectionProbe& pr = *w.get<rn::ReflectionProbe>(p);
    pr.type = rn::ReflectionProbeType::Realtime;
    pr.refresh_mode = rn::ReflectionProbeRefreshMode::OnAwake;
    pr.time_slicing = rn::ReflectionProbeTimeSlicing::NoTimeSlicing;
    pr.resolution = 64;
    pr.box_size = {400, 200, 400};
    pr.far_clip = 2000;
}
rn::RenderSettings settings(std::uint32_t width, std::uint32_t height, Tier tier) {
    rn::RenderSettings s;
    s.width = width;
    s.height = height;
    s.msaa = 1;
    s.post = false;
    s.time_seconds = 40;
    s.water_weather_tier = tier;
    return s;
}
bool draw(Rig& rig, e::World& w, const rn::RenderSettings& s, std::vector<float>& px) {
    std::string error;
    if (rig.rnd->render_to_float(w, s, px, error)) return true;
    std::printf("    render failed: %s\n", error.c_str());
    return false;
}
// the mean red over green and blue of a column band's rows: the tower's red in the water under it
double redness(const std::vector<float>& px, std::uint32_t width, std::uint32_t x0, std::uint32_t x1, std::uint32_t y0, std::uint32_t y1) {
    double sum = 0;
    for (std::uint32_t y = y0; y < y1; ++y)
        for (std::uint32_t x = x0; x < x1; ++x) { const float* c = &px[(std::size_t{y} * width + x) * 4]; sum += static_cast<double>(c[0]) - 0.5 * static_cast<double>(c[1] + c[2]); }
    return sum / static_cast<double>((x1 - x0) * (y1 - y0));
}
// the screen-space reflection's mean weight and mean red share of its colour over the texels of a pixel band
struct Band { double weight = 0, red = 0; };
Band reflection_band(const std::vector<float>& t, std::uint32_t tw, std::uint32_t span, std::uint32_t x0, std::uint32_t x1, std::uint32_t y0, std::uint32_t y1) {
    Band b;
    double colour[3] = {0, 0, 0};
    std::uint32_t n = 0;
    for (std::uint32_t y = y0 / span; y < (y1 + span - 1) / span; ++y)
        for (std::uint32_t x = x0 / span; x < (x1 + span - 1) / span; ++x, ++n) {
            const float* c = &t[(std::size_t{y} * tw + x) * 4];
            b.weight += static_cast<double>(c[3]);
            for (int k = 0; k < 3; ++k) colour[k] += static_cast<double>(c[k]);
        }
    b.weight /= std::max(1u, n);
    b.red = colour[0] / std::max(1e-9, colour[0] + colour[1] + colour[2]);
    return b;
}
}  // namespace

namespace {
enum class ProbeWater { Sea, Lake, River, Basin };

void calm_surface(e::World& w, ProbeWater kind) {
    const auto sea = w.create<Transform, wa::Ocean>();
    auto& ocean = *w.get<wa::Ocean>(sea);
    ocean.preset = wa::OceanPreset::Calm;
    ocean.weather = wa::WeatherLink::Manual;
    ocean.foam = 0;
    ocean.roughness = 0.02f;
    if (kind == ProbeWater::Sea) return;
    w.get<Transform>(sea)->position.y = -500;
    if (kind == ProbeWater::River) {
        namespace sp = jage::spline;
        const auto body = w.create<Transform, sp::Spline, sp::SplineSweep, wa::Water>();
        auto& line = *w.get<sp::Spline>(body);
        line.points.clear();
        line.points.push_back({-60, 0, -16});
        line.points.push_back({60, 0, -16});
        auto& sweep = *w.get<sp::SplineSweep>(body);
        sweep.profile.clear();
        sweep.profile.push_back({-16, 0});
        sweep.profile.push_back({16, 0});
        auto& river = *w.get<wa::Water>(body);
        river.kind = wa::WaterKind::River;
        river.flow_speed = river.ripple_strength = river.foam = 0;
        river.roughness = 0.02f;
    } else {
        const auto body = w.create<Transform, wa::Water>();
        w.get<Transform>(body)->position = {0, -1, -16};
        auto& lake = *w.get<wa::Water>(body);
        lake.size = {120, 2, 64};
        lake.roughness = 0.02f;
        lake.ripple_strength = lake.foam = 0;
        if (kind == ProbeWater::Basin) {
            lake.ripple_scale = 3;
            lake.ripple_strength = 0.5f;
        }
    }
}

e::Entity wall_probe(e::World& w, float x, float blend) {
    const auto entity = w.create<Transform, rn::ReflectionProbe>();
    w.get<Transform>(entity)->position = {x, 2, 16};
    auto& p = *w.get<rn::ReflectionProbe>(entity);
    p.type = rn::ReflectionProbeType::Realtime;
    p.refresh_mode = rn::ReflectionProbeRefreshMode::OnAwake;
    p.time_slicing = rn::ReflectionProbeTimeSlicing::NoTimeSlicing;
    p.resolution = 32;
    p.box_projection = true;
    p.box_size = {40 + blend, 80, 128};
    p.box_offset = {0, -2, -16};
    p.blend_distance = blend;
    p.clear_flags = rn::ReflectionProbeClearFlags::SolidColor;
    p.background = {0.25f, 0.5f, 0.8f, 1};
    return entity;
}

struct ProbeView { float pitch, yaw, eye; };
constexpr ProbeView kProbeViews[] = {{10, 0, 1.8f}, {15, 0, 1.8f}, {8, 0, 1.8f}, {10, -12, 1.8f}, {10, 12, 1.8f}, {12, 0, 4}};
// halfway between the weight at which a box stops the blend and a full one
constexpr float kEdgeWeight = (rn::kProbeCovered + 1) / 2;

bool probe_crossing(Rig& rig, ProbeWater kind, Tier tier, float blend) {
    e::World w;
    calm_surface(w, kind);
    (void)w.create<rn::Environment>();
    const auto camera = w.create<Transform, rn::Camera>();
    w.get<rn::Camera>(camera)->main = true;
    w.get<rn::Camera>(camera)->fov = 40;
    w.get<rn::Camera>(camera)->msaa = 1;
    w.get<rn::Camera>(camera)->clear_color = {0, 0, 1, 1};
    const auto left = wall_probe(w, -20, blend);
    const auto right = wall_probe(w, 20, blend);
    // Behind the camera, two metres in front of the left capture only.
    (void)cube(*rig.rnd, w, {-20, 2, 14}, {12, 16, 0.5f}, 9650001, unlit(*rig.rnd, "water-tiers/wall", 0.01f, 0.01f, 0.01f));
    constexpr std::uint32_t kWidth = 161, kHeight = 91;
    constexpr std::size_t kCentre = (kWidth * kHeight / 2) * 4;
    auto s = settings(kWidth, kHeight, tier);
    s.reflection_probe_box_projection = true;
    s.scene_clipmap = rn::SceneClipmapTier::Off;
    s.effects.fog = false;
    const auto frame = [&](float a, float b, bool blending, std::vector<float>& out) {
        w.get<rn::ReflectionProbe>(left)->box_offset.x = a;
        w.get<rn::ReflectionProbe>(right)->box_offset.x = b;
        s.reflection_probe_blending = blending;
        w.advance_tick();
        return draw(rig, w, s, out) && out.size() == kWidth * kHeight * 4;
    };
    float worst = 0, step = 0, contrast = 1;
    const bool walk = kind == ProbeWater::River;
    for (const auto& view : kProbeViews) {
        const float pitch = view.pitch * static_cast<float>(kPi / 180), yaw = view.yaw * static_cast<float>(kPi / 180);
        const float distance = view.eye / std::tan(pitch);
        auto& pose = *w.get<Transform>(camera);
        pose.rotation = rn::quat_from_euler_degrees(-view.pitch, view.yaw, 0);
        const float target = walk ? 0.0f : blend * 0.2f;
        pose.position = {distance * std::sin(yaw) + target, view.eye, 0};
        std::vector<float> dark, light, pair, previous;
        if (&view == &kProbeViews[0]) {
            if (!frame(20, 40, false, dark)) return false;
            if (!rig.rnd->reflection_probe_captured(left.id()) || !rig.rnd->reflection_probe_captured(right.id())) return false;
            std::printf("    capture frame: centre blue %.5f\n", double(dark[kCentre + 2]));
        }
        // Move only the boxes. The two captures, water, sky and Fresnel stay the same.
        if (!frame(20, 40, false, dark) || !frame(-40, -20, false, light)) return false;
        contrast = std::min(contrast, light[kCentre + 2] - dark[kCentre + 2]);
        if (kind == ProbeWater::Lake) {
            std::vector<float> sky, old_fade, fade;
            if (!frame(-40, 40, false, sky)) return false;
            const std::size_t blue = kCentre + 2;
            if (!(sky[blue] > dark[blue] + 0.1f)) return false;
            if (!frame(target - blend * 0.25f, target + blend * 0.25f, true, pair)) return false;
            worst = std::max(worst, std::abs(pair[blue] - (0.25f * dark[blue] + 0.25f * light[blue] + 0.5f * sky[blue])));
            // At this weight the same dark box keeps the sky only where no other box reaches.
            const float edge = target + (kEdgeWeight - 0.5f) * blend;
            if (!frame(edge, 40, true, fade) || !frame(edge, 0, true, pair)) return false;
            const float share = fade[blue] - pair[blue], least = 0.6f * (1 - kEdgeWeight) * (sky[blue] - dark[blue]);
            std::printf("    dark box at %.4f: the sky's share %.5f without a second box, at least %.5f\n", double(kEdgeWeight), double(share), double(least));
            if (!(share > least)) return false;
            for (float weight : {0.25f, 0.75f, kEdgeWeight}) {
                const float offset = target + (0.5f - weight) * blend;
                if (!frame(-40, offset, false, old_fade) || !frame(-40, offset, true, fade)) return false;
                const bool same = std::memcmp(old_fade.data(), fade.data(), fade.size() * sizeof(float)) == 0;
                const float expected = std::lerp(sky[kCentre + 2], light[kCentre + 2], weight);
                std::printf("    one box at %.4f: blue %.5f, expected %.5f, same bits %d\n", double(weight), double(fade[kCentre + 2]), double(expected), int(same));
                if (!same || !(std::abs(fade[kCentre + 2] - expected) <= 2.0f / 255)) return false;
            }
        }
        rn::ProbeAtlasReadback atlas;
        for (int i = 0; i < (walk ? 6 : 1); ++i) {
            const float dx = walk ? (static_cast<float>(i) - 2.5f) * (1.5f / 60) : target;
            w.get<Transform>(camera)->position.x = distance * std::sin(yaw) + dx;
            if (!frame(0, kind == ProbeWater::Basin ? -blend * 0.25f : 0, true, pair)) return false;
            if (i == 0 && (!rig.rnd->read_probe_atlas(atlas) || atlas.records.size() != 2 || atlas.ids.size() != 2 || atlas.ids[0] != left.id())) return false;
            const auto weights = rn::blend_reflection_probes({dx, 0, -distance * std::cos(yaw)}, atlas.records, true);
            for (std::size_t c = kCentre; c < kCentre + 3; ++c) {
                const float expected = dark[c] * weights.weights[0] + light[c] * weights.weights[1];
                if (!std::isfinite(pair[c]) || !std::isfinite(expected)) return false;
                worst = std::max(worst, std::abs(pair[c] - expected));
                if (!previous.empty()) step = std::max(step, std::abs(pair[c] - previous[c]));
            }
            previous.swap(pair);
        }
        if (!walk) break;
    }
    std::printf("    surface %d, blend %.0f m: contrast %.4f, worst error %.5f, walking step %.3f/255\n",
                static_cast<int>(kind), double(blend), double(contrast), double(worst), double(step * 255));
    return contrast > 0.04f && worst <= 2.0f / 255 && step <= 2.0f / 255;
}
}  // namespace

JAGE_TEST(reflection, water_blends_the_walls_probe_with_its_neighbour) {
    Rig rig;
    if (!rig.open("water-probe-crossing")) return;
    wa::link_water_components();
    rn::link_renderer_components();
    jage::spline::link_spline_components();
    wa::set_screen_reflection(*rig.rnd, false);
    (void)rig.rnd->meshes().add_primitive("weather/cube", rn::make_cube(1));
    JAGE_CHECK(probe_crossing(rig, ProbeWater::River, Tier::Medium, 3));
    JAGE_CHECK(probe_crossing(rig, ProbeWater::River, Tier::High, 15));
    JAGE_CHECK(probe_crossing(rig, ProbeWater::Sea, Tier::Low, 3));
    JAGE_CHECK(probe_crossing(rig, ProbeWater::Lake, Tier::High, 3));
    JAGE_CHECK(probe_crossing(rig, ProbeWater::Basin, Tier::Medium, 15));
}

// Acceptance (manual 37, "Reflection per tier"): the probe at Low, the screen's reflection at half resolution in 32 steps at Medium and full in 64 at High
JAGE_TEST(reflection, each_tier_draws_its_reflection) {
    Rig rig;
    if (!rig.open("water-tiers-reflection-test")) return;
    constexpr std::uint32_t kW = 320, kH = 200;
    // the tower's column and the rows its mirror image covers on a flat sea: 1.2 to 27.5 degrees down, the camera 6 degrees down
    const double focal = kH / 2.0 / std::tan(29.0 * kPi / 180.0);
    const auto row = [&](double below) { return static_cast<std::uint32_t>(kH / 2.0 + std::tan((below - 6.0) * kPi / 180.0) * focal); };
    const std::uint32_t x0 = kW / 2 - 4, x1 = kW / 2 + 4, y0 = row(2.5), y1 = row(22.0);
    std::printf("the tower's reflection band: columns %u to %u, rows %u to %u\n", x0, x1, y0, y1);
    double red[4] = {0, 0, 0, 0};
    for (int k = 0; k < 4; ++k) {
        const Tier tier = k == 3 ? Tier::Low : static_cast<Tier>(k + 1);
        const bool probe = k == 0;
        e::World w;
        (void)sea_stage(rig, w, 6, wk::CloudTier::Layer);
        if (probe) add_probe(w);
        const rn::RenderSettings s = settings(kW, kH, tier);
        const std::uint32_t passes = wa::render_stats(*rig.rnd).reflection_passes;
        std::vector<float> a, b, c;
        JAGE_CHECK(draw(rig, w, s, a) && draw(rig, w, s, b) && draw(rig, w, s, c));
        if (c.empty()) return;
        const wa::RenderStats st = wa::render_stats(*rig.rnd);
        red[k] = redness(c, kW, x0, x1, y0, y1);
        std::printf("%s%s: reflection %u, target %u x %u, %u steps, %u passes; the band's red %.4f\n", std::string(rn::water_weather_tier_name(tier)).c_str(), probe ? " with the probe" : "",
                    static_cast<unsigned>(st.reflection), st.reflection_width, st.reflection_height, st.reflection_steps, st.reflection_passes - passes, red[k]);
        JAGE_CHECK(st.tier == static_cast<std::uint8_t>(tier));
        JAGE_CHECK(b == c);
        if (tier == Tier::Low) {
            JAGE_CHECK(st.reflection == 0 && st.reflection_width == 0 && st.reflection_passes == passes);
            continue;
        }
        const std::uint32_t span = tier == Tier::Medium ? 2u : 1u;
        JAGE_CHECK(st.reflection == (tier == Tier::Medium ? 1u : 2u) && st.reflection_steps == (tier == Tier::Medium ? 32u : 64u));
        JAGE_CHECK(st.reflection_width == (kW + span - 1) / span && st.reflection_height == (kH + span - 1) / span && st.reflection_passes - passes == 3);
        std::vector<float> t;
        std::uint32_t tw = 0, th = 0;
        JAGE_CHECK(wa::read_reflection(*rig.rnd, t, tw, th) && tw == st.reflection_width && th == st.reflection_height);
        if (t.empty()) continue;
        const Band band = reflection_band(t, tw, span, x0, x1, y0, y1);
        // the waves bend the rays: the weights along the band's rows are not one value
        double lo = 1, hi = 0;
        for (std::uint32_t y = y0 / span; y < y1 / span; ++y) { const double v = static_cast<double>(t[(std::size_t{y} * tw + x0 / span) * 4 + 3]); lo = std::min(lo, v); hi = std::max(hi, v); }
        std::printf("    the screen's reflection over the band: weight %.3f, red share %.3f, weights along the column %.3f to %.3f\n", band.weight, band.red, lo, hi);
        JAGE_CHECK(band.weight > 0.5 && band.red > 0.6 && hi > lo);
    }
    // the tower's red in the water: from the probe at Low, from the screen at Medium and High, against Low without a probe
    std::printf("the band's red: Low %.4f, with the probe %.4f, Medium %.4f, High %.4f\n", red[3], red[0], red[1], red[2]);
    JAGE_CHECK(red[0] > red[3] + 0.02 && red[1] > red[3] + 0.02 && red[2] > red[3] + 0.02);
}

JAGE_TEST(reflection, reflection_falls_back_to_probe_while_screen_reflection_builds_off_frame) {
    Rig rig;
    if (!rig.open("water-tiers-off-frame-reflection-test")) return;
    constexpr std::uint32_t kW = 320, kH = 200;
    e::World w;
    (void)sea_stage(rig, w, 6, wk::CloudTier::Layer);
    add_probe(w);
    std::vector<float> img;
    // warm the ocean surface at Low first so Medium only needs the screen-space reflection program
    JAGE_CHECK(draw(rig, w, settings(kW, kH, Tier::Low), img));
    const rn::RenderSettings s = settings(kW, kH, Tier::Medium);
    struct Guard {
        rn::Renderer* r;
        ~Guard() { jage::rhi::refuse_lazy_pipelines({}); if (r != nullptr) r->set_threaded_pipelines(false); }
    } guard{rig.rnd.get()};
    rig.rnd->set_threaded_pipelines(true, 0, 0);
    jage::rhi::refuse_lazy_pipelines("fullscreen-fsReflect");
    JAGE_CHECK(draw(rig, w, s, img));
    const wa::RenderStats pending = wa::render_stats(*rig.rnd);
    std::printf("    pending: reflection %u, passes %u\n", static_cast<unsigned>(pending.reflection), pending.reflection_passes);
    JAGE_CHECK(pending.reflection == 0 && pending.reflection_passes == 0);
    jage::rhi::refuse_lazy_pipelines({});
    // a fresh renderer builds fullscreen-fsReflect off the frame without refusal: Probe while pending, then ScreenHalf once ready
    Rig rig2;
    if (!rig2.open("water-tiers-off-frame-reflection-ready")) return;
    e::World w2;
    (void)sea_stage(rig2, w2, 6, wk::CloudTier::Layer);
    add_probe(w2);
    JAGE_CHECK(draw(rig2, w2, settings(kW, kH, Tier::Low), img));
    rig2.rnd->set_threaded_pipelines(true, 0, 0);
    bool ready = false, saw_mismatch = false;
    for (const jage::test::HangDeadline deadline; deadline.open();) {
        JAGE_CHECK(draw(rig2, w2, s, img));
        const wa::RenderStats st = wa::render_stats(*rig2.rnd);
        if (st.reflection != 0 && st.reflection_passes == 0) saw_mismatch = true;
        if (st.reflection == 1 && st.reflection_passes > 0) { ready = true; break; }
        jage::platform::sleep_ns(5000000);
    }
    rig2.rnd->set_threaded_pipelines(false);
    JAGE_CHECK(!saw_mismatch && ready);
}

// Bug: a ray a ripple turned below the water's plane marched under the water and took the colour of what stood in it (a bank's
// submerged side): dark dotted contours round every bright patch of the water. Below the plane the water reflects the sky.
JAGE_TEST(reflection, a_ray_under_the_water_meets_nothing_there) {
    Rig rig;
    if (!rig.open("water-tiers-under-test")) return;
    wa::link_water_components();
    rn::link_renderer_components();
    for (const Tier tier : {Tier::Medium, Tier::High}) {
        e::World w;
        // the stage's sky and sun; its ground and buildings go
        const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 17, wk::WeatherPreset::Custom, wk::CloudTier::Layer);
        std::vector<e::Entity> drop;
        {
            e::Query q(w, e::QueryDesc{{e::type_id<rn::MeshRenderer>()}, {}, {}, {}, false});
            for (e::ChunkView& v : q.chunks()) for (std::uint32_t i = 0; i < v.count; ++i) drop.push_back(v.entities()[i]);
        }
        for (const e::Entity x : drop) w.destroy(x);
        const e::Entity cam = st.camera;
        w.get<Transform>(cam)->position = {0, 3, 0};
        w.get<Transform>(cam)->rotation = {std::sin(-1.0f * static_cast<float>(kPi) / 360.0f), 0, 0, std::cos(1.0f * static_cast<float>(kPi) / 360.0f)};
        w.get<rn::Camera>(cam)->fov = 50;
        w.get<rn::Camera>(cam)->far_plane = 4000;
        const e::Entity oe = w.create<Transform, wa::Ocean>();
        w.get<Transform>(oe)->position = {0, -500, 0};
        w.get<wa::Ocean>(oe)->preset = wa::OceanPreset::Calm;
        w.get<wa::Ocean>(oe)->weather = wa::WeatherLink::Manual;
        const e::Entity lake = w.create<Transform, wa::Water>();
        w.get<Transform>(lake)->position = {0, -1, 0};
        w.get<wa::Water>(lake)->size = {400, 2, 400};
        w.get<wa::Water>(lake)->roughness = 0.02f;
        // 50 m ahead: green above the water's plane, blue under it
        (void)cube(*rig.rnd, w, {0, 0.6f, -50}, {300, 1.2f, 2}, 9200001, unlit(*rig.rnd, "water-tiers/above", 0.1f, 0.8f, 0.1f));
        (void)cube(*rig.rnd, w, {0, -4, -50}, {300, 8, 2}, 9200003, unlit(*rig.rnd, "water-tiers/under", 0.05f, 0.05f, 0.9f));
        const rn::RenderSettings s = settings(256, 144, tier);
        std::vector<float> px, t;
        std::uint32_t tw = 0, th = 0;
        JAGE_CHECK(draw(rig, w, s, px) && draw(rig, w, s, px) && wa::read_reflection(*rig.rnd, t, tw, th));
        std::size_t under = 0, above = 0, any = 0;
        for (std::size_t i = 0; i + 3 < t.size(); i += 4) {
            const float a = t[i + 3];
            any += a > 0 ? 1 : 0;
            if (a < 0.02f) continue;
            const float r = t[i] / a, g = t[i + 1] / a, b = t[i + 2] / a;
            under += b > 2 * (r + g) + 0.01f ? 1 : 0;
            above += g > 2 * (r + b) + 0.01f ? 1 : 0;
        }
        std::printf("%s: %zu texels reflect what is under the water, %zu what stands above it, %zu hit, %zu texels\n", std::string(rn::water_weather_tier_name(tier)).c_str(), under, above, any, t.size() / 4);
        JAGE_CHECK(under == 0 && above > 0);
    }
}

// a texel of 2 x 2 pixels takes a small lamp's edge whole: its mirror may hold that much of the lamp's light
constexpr double kLampMost = 1.25;

// Bug: a small bright lamp's reflection in rippled water broke into many full-strength points, every facet mirroring the whole lamp:
// the screen reflection's summed premultiplied green now stays within the lamp's own, and no reflected texel exceeds the lamp's brightness
JAGE_TEST(reflection, a_small_lamp_spreads_its_reflection_not_its_light) {
    Rig rig;
    if (!rig.open("water-tiers-lamp-test")) return;
    wa::link_water_components();
    rn::link_renderer_components();
    for (const Tier tier : {Tier::Medium, Tier::High}) {
        e::World w;
        const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 17, wk::WeatherPreset::Custom, wk::CloudTier::Layer);
        std::vector<e::Entity> drop;
        {
            e::Query q(w, e::QueryDesc{{e::type_id<rn::MeshRenderer>()}, {}, {}, {}, false});
            for (e::ChunkView& v : q.chunks()) for (std::uint32_t i = 0; i < v.count; ++i) drop.push_back(v.entities()[i]);
        }
        for (const e::Entity x : drop) w.destroy(x);
        w.get<Transform>(st.camera)->position = {0, 2, 0};
        w.get<Transform>(st.camera)->rotation = {std::sin(-3.0f * static_cast<float>(kPi) / 360.0f), 0, 0, std::cos(3.0f * static_cast<float>(kPi) / 360.0f)};
        w.get<rn::Camera>(st.camera)->fov = 40;
        w.get<rn::Camera>(st.camera)->far_plane = 4000;
        const e::Entity oe = w.create<Transform, wa::Ocean>();
        w.get<Transform>(oe)->position = {0, -500, 0};
        w.get<wa::Ocean>(oe)->preset = wa::OceanPreset::Calm;
        w.get<wa::Ocean>(oe)->weather = wa::WeatherLink::Manual;
        const e::Entity lake = w.create<Transform, wa::Water>();
        w.get<Transform>(lake)->position = {0, -1, 0};
        w.get<wa::Water>(lake)->size = {400, 2, 400};
        w.get<wa::Water>(lake)->detail = 1;
        // the lamp: a bright green cube of 0.3 m, 0.6 m over the water, 15 m ahead; at four places within a texel, for one place alone is luck
        const e::Entity bulb = cube(*rig.rnd, w, {0, 0.6f, -15}, {0.3f, 0.3f, 0.3f}, 9300001, unlit(*rig.rnd, "water-tiers/lamp", 0.2f, 8.0f, 0.2f));
        rn::RenderSettings s = settings(256, 144, tier);
        s.effects.clouds = false;  // the lamp's light alone, not the sky's
        std::vector<float> px, t;
        std::uint32_t tw = 0, th = 0;
        double lamp = 0, lamp_peak = 0, mirrored = 0, peak = 0, bright = 0;
        std::size_t lamp_pixels = 0;
        const double texel = tier == Tier::Medium ? 4.0 : 1.0;
        for (const float aside : {0.0f, 0.04f, 0.08f, 0.12f}) {
            w.get<Transform>(bulb)->position.x = aside;
            // the lamp's own light: its pixels in the frame without the water
            w.set_enabled(lake, false);
            JAGE_CHECK(draw(rig, w, s, px) && draw(rig, w, s, px));
            for (std::size_t i = 0; i + 3 < px.size(); i += 4)
                if (static_cast<double>(px[i + 1]) > 2.0 * static_cast<double>(px[i] + px[i + 2]) + 0.5) { lamp += static_cast<double>(px[i + 1]); lamp_peak = std::max(lamp_peak, static_cast<double>(px[i + 1])); ++lamp_pixels; }
            w.set_enabled(lake, true);
            JAGE_CHECK(draw(rig, w, s, px) && draw(rig, w, s, px) && draw(rig, w, s, px) && wa::read_reflection(*rig.rnd, t, tw, th));
            // Premultiplied reflected green over sky (coverage falls back to neutral probe via 1 - a) and texels over half the lamp.
            for (std::size_t i = 0; i + 3 < t.size(); i += 4) {
                const double g = static_cast<double>(t[i + 1]) - 0.5 * static_cast<double>(t[i] + t[i + 2]);
                if (g <= 0) continue;
                mirrored += g * texel;
                peak = std::max(peak, g);
                if (g > 0.5 * lamp_peak) bright += texel;
            }
        }
        std::printf("%s: the lamp's light %.2f over %zu pixels (brightest %.2f); its reflection's %.2f, %.0f pixels over half the lamp, brightest %.2f\n",
                    std::string(rn::water_weather_tier_name(tier)).c_str(), lamp, lamp_pixels, lamp_peak, mirrored, bright, peak);
        JAGE_CHECK(lamp > 0 && mirrored > 0 && mirrored <= lamp * kLampMost && bright <= static_cast<double>(lamp_pixels) && peak <= lamp_peak * 1.001);
    }
}

// Bug: over a visible bed the reflected cone's reads under the water dropped out uncounted, so every ripple mirrored the lamp whole;
// they lower the coverage as over open water, and the lamp still lights the bed
JAGE_TEST(reflection, a_small_lamp_over_a_visible_bed_spreads_its_reflection_and_lights_the_bed) {
    Rig rig;
    if (!rig.open("water-tiers-lamp-bed-test")) return;
    wa::link_water_components();
    rn::link_renderer_components();
    auto lit_bed = [&](const char* key) {
        if (const std::uint32_t had = rig.rnd->materials().find(key); had != 0xFFFFFFFFu) return had;
        rn::GpuMaterial m;
        m.sampler = rig.rnd->textures().sampler();
        m.base_color[0] = 0.35f; m.base_color[1] = 0.32f; m.base_color[2] = 0.26f;
        m.smoothness = 0.1f;
        return rig.rnd->materials().add(key, m, "Lit", false, false);
    };
    auto black_bed_mat = [&](const char* key) { return unlit(*rig.rnd, key, 0.0f, 0.0f, 0.0f); };
    for (const Tier tier : {Tier::Medium, Tier::High}) {
        const auto build_scene = [&](e::World& w, bool use_lake, bool use_pt, bool black_bed) {
            const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 17, wk::WeatherPreset::Custom, wk::CloudTier::Layer);
            std::vector<e::Entity> drop;
            {
                e::Query q(w, e::QueryDesc{{e::type_id<rn::MeshRenderer>()}, {}, {}, {}, false});
                for (e::ChunkView& v : q.chunks()) for (std::uint32_t i = 0; i < v.count; ++i) drop.push_back(v.entities()[i]);
            }
            for (const e::Entity x : drop) w.destroy(x);
            w.get<Transform>(st.camera)->position = {0, 2, 0};
            w.get<Transform>(st.camera)->rotation = {std::sin(-3.0f * static_cast<float>(kPi) / 360.0f), 0, 0, std::cos(3.0f * static_cast<float>(kPi) / 360.0f)};
            w.get<rn::Camera>(st.camera)->fov = 40;
            w.get<rn::Camera>(st.camera)->far_plane = 4000;
            const e::Entity oe = w.create<Transform, wa::Ocean>();
            w.get<Transform>(oe)->position = {0, -500, 0};
            w.get<wa::Ocean>(oe)->preset = wa::OceanPreset::Calm;
            w.get<wa::Ocean>(oe)->weather = wa::WeatherLink::Manual;
            if (use_lake) {
                const e::Entity lake = w.create<Transform, wa::Water>();
                w.get<Transform>(lake)->position = {0, -1, 0};
                w.get<wa::Water>(lake)->size = {400, 2, 400};
                w.get<wa::Water>(lake)->detail = 1;
                w.get<wa::Water>(lake)->clarity = 8;
            }
            // visible opaque river bed 2 m under the water, spanning the view behind and under the lamp
            (void)cube(*rig.rnd, w, {0, -2.5f, -100}, {400, 1.0f, 400}, black_bed ? 9300012 : 9300010,
                       black_bed ? black_bed_mat("water-tiers/river-bed-black") : lit_bed("water-tiers/river-bed"));
            // small emissive lamp bulb plus optional point light illuminating the river bed below it
            (void)cube(*rig.rnd, w, {0, 0.6f, -15}, {0.3f, 0.3f, 0.3f}, 9300011, unlit(*rig.rnd, "water-tiers/lamp", 0.2f, 8.0f, 0.2f));
            if (use_pt) {
                const e::Entity pt = w.create<Transform, rn::Light>();
                w.get<Transform>(pt)->position = {0, 0.6f, -15};
                rn::Light& pl = *w.get<rn::Light>(pt);
                pl.kind = rn::LightKind::Point;
                pl.color = {0.2f, 1.0f, 0.2f, 1.0f};
                pl.range = 12.0f;
                pl.shadows = false;
                rn::set_reference_intensity(pl, 80.0f);
            }
        };
        rn::RenderSettings s = settings(256, 144, tier);
        s.effects.clouds = false;  // the lamp's light alone, not the sky's
        auto mean_green = [](const std::vector<float>& img) {
            double sum = 0;
            std::size_t n = 0;
            for (std::uint32_t y = 88; y < 120; ++y)
                for (std::uint32_t x = 108; x < 148; ++x, ++n) sum += static_cast<double>(img[(std::size_t{y} * 256 + x) * 4 + 1]);
            return sum / static_cast<double>(n);
        };
        std::vector<float> px_unlit, px_lit, px_blk_unlit, px_blk_lit, px, t;
        std::uint32_t tw = 0, th = 0;
        // lamp's own pixels without water
        {
            e::World w;
            build_scene(w, false, false, false);
            JAGE_CHECK(draw(rig, w, s, px) && draw(rig, w, s, px));
        }
        double lamp = 0, lamp_peak = 0;
        std::size_t lamp_pixels = 0;
        for (std::size_t i = 0; i + 3 < px.size(); i += 4)
            if (static_cast<double>(px[i + 1]) > 2.0 * static_cast<double>(px[i] + px[i + 2]) + 0.5) { lamp += static_cast<double>(px[i + 1]); lamp_peak = std::max(lamp_peak, static_cast<double>(px[i + 1])); ++lamp_pixels; }
        // isolate the bed's own lighting below the lamp: subtract the identical-depth unlit black bed's water-only glint and body delta
        wa::set_screen_reflection(*rig.rnd, false);
        { e::World w; build_scene(w, true, false, false); JAGE_CHECK(draw(rig, w, s, px_unlit) && draw(rig, w, s, px_unlit)); }
        { e::World w; build_scene(w, true, true, false); JAGE_CHECK(draw(rig, w, s, px_lit) && draw(rig, w, s, px_lit)); }
        { e::World w; build_scene(w, true, false, true); JAGE_CHECK(draw(rig, w, s, px_blk_unlit) && draw(rig, w, s, px_blk_unlit)); }
        { e::World w; build_scene(w, true, true, true); JAGE_CHECK(draw(rig, w, s, px_blk_lit) && draw(rig, w, s, px_blk_lit)); }
        const double bed_unlit = mean_green(px_unlit), bed_lit = mean_green(px_lit);
        const double blk_unlit = mean_green(px_blk_unlit), blk_lit = mean_green(px_blk_lit);
        const double bed_delta = bed_lit - bed_unlit, water_delta = blk_lit - blk_unlit, bed_only = bed_delta - water_delta;
        // screen reflection on over the visible river bed
        wa::set_screen_reflection(*rig.rnd, true);
        {
            e::World w;
            build_scene(w, true, true, false);
            JAGE_CHECK(draw(rig, w, s, px) && draw(rig, w, s, px) && draw(rig, w, s, px) && wa::read_reflection(*rig.rnd, t, tw, th));
        }
        const double texel = tier == Tier::Medium ? 4.0 : 1.0;
        double mirrored = 0, peak = 0, bright = 0, min_water_lum = 1e30;
        for (std::size_t i = 0; i + 3 < t.size(); i += 4) {
            const double g = static_cast<double>(t[i + 1]) - 0.5 * static_cast<double>(t[i] + t[i + 2]);
            if (g <= 0) continue;
            mirrored += g * texel;
            peak = std::max(peak, g);
            if (g > 0.5 * lamp_peak) bright += texel;
        }
        for (std::uint32_t y = 88; y < 135; ++y)
            for (std::uint32_t x = 96; x < 160; ++x) {
                const float* c = &px[(std::size_t{y} * 256 + x) * 4];
                min_water_lum = std::min(min_water_lum, 0.2126 * static_cast<double>(c[0]) + 0.7152 * static_cast<double>(c[1]) + 0.0722 * static_cast<double>(c[2]));
            }
        std::printf("%s (bed): lamp %.2f over %zu px (peak %.2f); reflection %.2f, %.0f px over half, peak %.2f; "
                    "green delta %.4f with bed (%.4f -> %.4f) vs %.4f black bed (%.4f -> %.4f), bed-only +%.4f; min water lum %.4f\n",
                    std::string(rn::water_weather_tier_name(tier)).c_str(), lamp, lamp_pixels, lamp_peak, mirrored, bright, peak,
                    bed_delta, bed_unlit, bed_lit, water_delta, blk_unlit, blk_lit, bed_only, min_water_lum);
        JAGE_CHECK(lamp > 0 && mirrored > 0 && mirrored <= lamp * kLampMost && bright <= static_cast<double>(lamp_pixels) && peak <= lamp_peak * 1.001);
        JAGE_CHECK(bed_only > 0.05 && min_water_lum > 0.02);
    }
}

namespace {
// a flat lake under a camera 2 m up, `pitch` degrees down and rolled, before a wall 12 m ahead whose bands of half a metre brighten upwards
struct FlatStage { e::Entity camera, lake; };
FlatStage flat_stage(Rig& rig, e::World& w, float pitch, float roll, bool banded) {
    const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 17, wk::WeatherPreset::Custom, wk::CloudTier::Layer);
    std::vector<e::Entity> drop;
    {
        e::Query q(w, e::QueryDesc{{e::type_id<rn::MeshRenderer>()}, {}, {}, {}, false});
        for (e::ChunkView& v : q.chunks()) for (std::uint32_t i = 0; i < v.count; ++i) drop.push_back(v.entities()[i]);
    }
    for (const e::Entity x : drop) w.destroy(x);
    const float p = -pitch * static_cast<float>(kPi) / 360.0f, r = roll * static_cast<float>(kPi) / 360.0f;
    w.get<Transform>(st.camera)->position = {0, 2, 0};
    // the pitch about x after the roll about the view's own axis
    w.get<Transform>(st.camera)->rotation = {std::sin(p) * std::cos(r), -std::sin(p) * std::sin(r), std::cos(p) * std::sin(r), std::cos(p) * std::cos(r)};
    w.get<rn::Camera>(st.camera)->fov = 40;
    w.get<rn::Camera>(st.camera)->far_plane = 4000;
    const e::Entity lake = w.create<Transform, wa::Water>();
    w.get<Transform>(lake)->position = {0, -1, 0};
    w.get<wa::Water>(lake)->size = {400, 2, 400};
    w.get<wa::Water>(lake)->ripple_strength = 0;
    for (int k = 0; k < 16; ++k) {
        const float c = banded ? 0.05f + 0.06f * static_cast<float>(k) : 0.02f;
        const std::string key = "water-tiers/band" + std::to_string(banded ? k : 100);
        (void)cube(*rig.rnd, w, {0, -2.75f + 0.5f * static_cast<float>(k), -12}, {200, 0.5f, 0.2f}, 9300100 + 2 * static_cast<std::uint64_t>(k), unlit(*rig.rnd, key.c_str(), c, c, c));
    }
    return {st.camera, lake};
}
}  // namespace

// Bug: the reflected cone was laid through the projection's two scales and leaned towards the picture's long side when the camera
// rolled: at 45 degrees a lamp's column in smooth water stood 29 degrees from the picture's up. It stands along the world's up
JAGE_TEST(reflection, a_lamps_column_follows_the_cameras_roll) {
    Rig rig;
    if (!rig.open("water-tiers-roll-test")) return;
    wa::link_water_components();
    rn::link_renderer_components();
    for (const Tier tier : {Tier::Medium, Tier::High}) {
        for (const float roll : {0.0f, 45.0f, -30.0f}) {
            e::World w;
            const FlatStage st = flat_stage(rig, w, 20, roll, false);
            w.get<wa::Water>(st.lake)->roughness = 0.2f;
            (void)cube(*rig.rnd, w, {0, 1.6f, -10}, {0.08f, 0.08f, 0.08f}, 9300200, unlit(*rig.rnd, "water-tiers/lamp", 0.2f, 8.0f, 0.2f));
            const rn::RenderSettings s = settings(640, 360, tier);
            std::vector<float> px, t;
            std::uint32_t tw = 0, th = 0;
            JAGE_CHECK(draw(rig, w, s, px) && draw(rig, w, s, px) && wa::read_reflection(*rig.rnd, t, tw, th));
            double sum = 0, mx = 0, my = 0, xx = 0, yy = 0, xy = 0;
            const auto green = [&](std::size_t i) { return std::max(0.0, static_cast<double>(t[i * 4 + 1]) - 0.5 * static_cast<double>(t[i * 4] + t[i * 4 + 2]) - 0.01); };
            for (std::uint32_t y = 0; y < th; ++y)
                for (std::uint32_t x = 0; x < tw; ++x) { const double g = green(std::size_t{y} * tw + x); sum += g; mx += g * x; my += g * y; }
            JAGE_CHECK(sum > 0);
            if (sum <= 0) continue;
            mx /= sum; my /= sum;
            for (std::uint32_t y = 0; y < th; ++y)
                for (std::uint32_t x = 0; x < tw; ++x) { const double g = green(std::size_t{y} * tw + x) / sum; xx += g * (x - mx) * (x - mx); yy += g * (y - my) * (y - my); xy += g * (x - mx) * (y - my); }
            // the long axis from the picture's up, in degrees to the right, and the world's up there: a camera rolled to its left sees it right of the picture's
            const double lean = 0.5 * std::atan2(-2 * xy, yy - xx) * 180 / kPi;
            const double off = std::fabs(std::remainder(lean - static_cast<double>(roll), 180.0));
            const double mean = 0.5 * (xx + yy), half = std::hypot(0.5 * (xx - yy), xy), ratio = std::sqrt((mean + half) / std::max(mean - half, 1e-9));
            std::printf("    %s, roll %.0f: the lamp's column leans %.1f degrees, %.1f from the world's up, %.2f times as long as wide\n",
                        std::string(rn::water_weather_tier_name(tier)).c_str(), static_cast<double>(roll), lean, off, ratio);
            JAGE_CHECK(ratio > 1.4 && off < 5);
        }
    }
}

// Bug: the pre-pass normal holds straight up where no water lies, and the mean normal of a texel beside it took that in: on sloping
// water the mirrored image bent along every edge. A lake cut off beside a texel mirrors there what the uncut lake mirrors
JAGE_TEST(reflection, a_sloping_waters_edge_mirrors_as_its_middle) {
    Rig rig;
    if (!rig.open("water-tiers-edge-test")) return;
    wa::link_water_components();
    rn::link_renderer_components();
    for (const Tier tier : {Tier::Medium, Tier::High}) {
        std::vector<float> t[2], px;
        std::uint32_t tw = 0, th = 0;
        const rn::RenderSettings s = settings(640, 360, tier);
        for (int k = 0; k < 2; ++k) {
            e::World w;
            const FlatStage st = flat_stage(rig, w, 12, 0, true);
            // falling away from the camera by 8 degrees
            w.get<Transform>(st.lake)->rotation = {std::sin(-8.0f * static_cast<float>(kPi) / 360.0f), 0, 0, std::cos(8.0f * static_cast<float>(kPi) / 360.0f)};
            w.get<wa::Water>(st.lake)->size.x = k == 0 ? 400.0f : 2.0f;
            JAGE_CHECK(draw(rig, w, s, px) && draw(rig, w, s, px) && wa::read_reflection(*rig.rnd, t[k], tw, th));
        }
        std::size_t inside = 0, differ = 0;
        double most = 0;
        for (std::size_t i = 0; i + 3 < t[1].size() && i + 3 < t[0].size(); i += 4) {
            if (t[1][i + 3] < 0.2f) continue;
            ++inside;
            const double d = std::fabs(static_cast<double>(t[1][i] - t[0][i]));
            most = std::max(most, d);
            differ += d > 0.01 ? 1u : 0u;
        }
        std::printf("    %s: %zu of %zu texels of the cut lake mirror something else than the uncut one's, by %.4f at most\n", std::string(rn::water_weather_tier_name(tier)).c_str(), differ, inside, most);
        JAGE_CHECK(inside > 500 && differ == 0);
    }
}

// Bug: on gently rippled water (roughness 0.03, Water.detail 1) a dark hull before a bright overcast sky was mirrored as hard shards, each
// pixel's ray hitting the hull or missing it whole; the reflection's edges are soft: its mean squared step of a pixel is bounded
JAGE_TEST(reflection, a_dark_hull_before_a_bright_sky_is_mirrored_with_soft_edges) {
    Rig rig;
    if (!rig.open("water-tiers-hull-test")) return;
    wa::link_water_components();
    rn::link_renderer_components();
    for (const Tier tier : {Tier::Medium, Tier::High}) {
        e::World w;
        const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 13, wk::WeatherPreset::Overcast, wk::CloudTier::Layer);
        std::vector<e::Entity> drop;
        {
            e::Query q(w, e::QueryDesc{{e::type_id<rn::MeshRenderer>()}, {}, {}, {}, false});
            for (e::ChunkView& v : q.chunks()) for (std::uint32_t i = 0; i < v.count; ++i) drop.push_back(v.entities()[i]);
        }
        for (const e::Entity x : drop) w.destroy(x);
        w.get<Transform>(st.camera)->position = {0, 2, 0};
        w.get<Transform>(st.camera)->rotation = {std::sin(-4.0f * static_cast<float>(kPi) / 360.0f), 0, 0, std::cos(4.0f * static_cast<float>(kPi) / 360.0f)};
        w.get<rn::Camera>(st.camera)->fov = 40;
        w.get<rn::Camera>(st.camera)->far_plane = 4000;
        const e::Entity oe = w.create<Transform, wa::Ocean>();
        w.get<Transform>(oe)->position = {0, -500, 0};
        w.get<wa::Ocean>(oe)->preset = wa::OceanPreset::Calm;
        w.get<wa::Ocean>(oe)->weather = wa::WeatherLink::Manual;
        const e::Entity lake = w.create<Transform, wa::Water>();
        w.get<Transform>(lake)->position = {0, -1, 0};
        w.get<wa::Water>(lake)->size = {400, 2, 400};
        w.get<wa::Water>(lake)->detail = 1;
        w.get<wa::Water>(lake)->roughness = 0.03f;
        // the hull: a dark unlit wall 3 m over the water across the view 30 m ahead, a white superstructure 3 m high on it
        const e::Entity hull_box = cube(*rig.rnd, w, {0, 1.0f, -30}, {200, 4, 2}, 9300002, unlit(*rig.rnd, "water-tiers/hull", 0.03f, 0.03f, 0.035f));
        (void)cube(*rig.rnd, w, {0, 4.5f, -30.5f}, {200, 3, 2}, 9300003, unlit(*rig.rnd, "water-tiers/superstructure", 0.9f, 0.9f, 0.88f));
        constexpr std::uint32_t kW = 480, kH = 270;
        const rn::RenderSettings s = settings(kW, kH, tier);
        std::vector<float> px, refl;
        std::uint32_t rw = 0, rh = 0;
        JAGE_CHECK(draw(rig, w, s, px) && draw(rig, w, s, px) && draw(rig, w, s, px) && wa::read_reflection(*rig.rnd, refl, rw, rh));
        const auto lum = [&](std::uint32_t x, std::uint32_t y) { const float* c = &px[(std::size_t{y} * kW + x) * 4]; return 0.2126 * static_cast<double>(c[0]) + 0.7152 * static_cast<double>(c[1]) + 0.0722 * static_cast<double>(c[2]); };
        // the rows of the hull and the sky over it, found down the centre column, and the waterline of the hull's face, 29 m ahead and 2 m
        // under the camera: the hull's mirror below it is as dark as the hull
        std::uint32_t top = 0;
        const auto bottom = static_cast<std::uint32_t>(std::ceil(0.5 * kH * (1.0 - std::tan(4.0 * kPi / 180.0 - std::atan(2.0 / 29.0)) / std::tan(20.0 * kPi / 180.0))));
        double hull = 1e30, sky = 0;
        // the hull stands above the picture's middle; under a closed deck the water below can lie darker than the unlit hull
        for (std::uint32_t y = 0; y < kH / 2; ++y) { const double l = lum(kW / 2, y); if (l < hull) { hull = l; } }
        for (std::uint32_t y = 0; y < kH && top == 0; ++y) if (lum(kW / 2, y) < hull * 1.5 + 1e-4) top = y;
        for (std::uint32_t y = 0; y + 2 < top; ++y) sky = std::max(sky, lum(kW / 2, y));
        // the water's steepest step of a pixel, across or down, under the hull, over the hull's step to the sky (the sun disc's glints
        // held to the sky's luminance)
        const auto held = [&](std::uint32_t x, std::uint32_t y) { return std::clamp(lum(x, y), hull, sky); };
        double steepest = 0;
        for (std::uint32_t y = bottom + 1; y + 1 < kH; ++y)
            for (std::uint32_t x = 8; x + 9 < kW; ++x) steepest = std::max({steepest, std::abs(held(x + 1, y) - held(x, y)), std::abs(held(x, y + 1) - held(x, y))});
        // over the range the water spans under the hull (its sky's reflection is dimmer than the sky)
        double lo = 1e30, hi = 0;
        for (std::uint32_t y = bottom + 1; y < kH; ++y)
            for (std::uint32_t x = 8; x + 8 < kW; ++x) { lo = std::min(lo, held(x, y)); hi = std::max(hi, held(x, y)); }
        const double share = steepest / std::max(1e-9, hi - lo);
        // the mean squared step of a pixel over the range squared: an edge spread over n pixels gives 1 / n of a hard one
        double squares = 0;
        std::size_t pairs = 0;
        for (std::uint32_t y = bottom + 1; y + 1 < kH; ++y)
            for (std::uint32_t x = 8; x + 9 < kW; ++x, pairs += 2) {
                const double a = held(x + 1, y) - held(x, y), b = held(x, y + 1) - held(x, y);
                squares += a * a + b * b;
            }
        const double energy = 1e3 * squares / static_cast<double>(pairs) / std::max(1e-12, (hi - lo) * (hi - lo));
        // the reflection's weight in the rows right below the hull
        const auto waterline = [&](const std::vector<float>& r) {
            const std::uint32_t span = tier == Tier::Medium ? 2u : 1u;
            double sum = 0;
            for (std::uint32_t y = bottom + 1; y < std::min(kH, bottom + 9); ++y)
                for (std::uint32_t x = 8; x + 8 < kW; ++x) sum += static_cast<double>(r[(std::size_t{std::min(rh - 1, y / span)} * rw + std::min(rw - 1, x / span)) * 4 + 3]);
            return sum / (8.0 * (kW - 16));
        };
        const double wet = waterline(refl);
        // the same hull ending at the water: its cone's reads under the waterline miss and lower the weight, which the hull's own part under water must not
        w.set_enabled(hull_box, false);
        (void)cube(*rig.rnd, w, {0, 1.5f, -30}, {200, 3, 2}, 9300004, unlit(*rig.rnd, "water-tiers/hull", 0.03f, 0.03f, 0.035f));
        std::vector<float> cut_px, cut_refl;
        JAGE_CHECK(draw(rig, w, s, cut_px) && draw(rig, w, s, cut_px) && draw(rig, w, s, cut_px) && wa::read_reflection(*rig.rnd, cut_refl, rw, rh));
        const double cut = waterline(cut_refl);
        std::printf("%s: hull rows %u to %u, hull %.4f, sky %.4f; the water %.4f to %.4f, its steepest step %.4f, %.2f of its range; mean squared step %.3f per mille of the range squared; weight at the waterline %.4f, of a hull ending there %.4f\n",
                    std::string(rn::water_weather_tier_name(tier)).c_str(), top, bottom, hull, sky, lo, hi, steepest, share, energy, wet, cut);
        JAGE_CHECK(top > 0 && bottom > top && sky > 4 * hull && share > 0 && share < kHullSteepest[tier == Tier::Medium ? 0 : 1] && energy < kHullStep[tier == Tier::Medium ? 0 : 1]);
        JAGE_CHECK(cut > 0 && wet > 1.05 * cut);
    }
}

// Acceptance (manual 37, "The cascades' mip level"): no fragment program of the water reads across lanes, which a split pass changes
JAGE_TEST(reflection, the_waters_fragments_read_no_rasteriser_derivative) {
    namespace sh = jage::shaders;
    const std::string lib = sh::engine_library_path();
    struct Entry { const char* dir; const char* file; const char* entry; };
    const Entry entries[] = {{"renderer", "water.slang", "fsMain0"}, {"renderer", "water.slang", "fsMain3"}, {"renderer", "water.slang", "fsMain7"}, {"renderer", "water.slang", "fsMain8"}, {"renderer", "water.slang", "fsMain15"}, {"renderer", "water.slang", "fsMain16"}, {"renderer", "water.slang", "fsMain23"}, {"renderer", "water.slang", "fsMain31"}, {"renderer", "water.slang", "fsMain35"}, {"renderer", "water.slang", "fsMain36"}, {"renderer", "water.slang", "fsMain37"}, {"renderer", "water.slang", "fsMain38"}, {"renderer", "water.slang", "fsMain39"}, {"renderer", "water.slang", "fsMain40"}, {"renderer", "water.slang", "fsMain41"}, {"renderer", "water.slang", "fsMain48"}, {"renderer", "water.slang", "fsMain52"}, {"water", "ocean.slang", "fsFrontDepth"}, {"water", "ocean.slang", "fsFrontDepthNormal"}, {"water", "ocean.slang", "fsFrontDepthDry"}, {"water", "ocean.slang", "fsFrontDepthNormalDry"}, {"water", "ocean.slang", "fsFrontDepthSided"}, {"water", "ocean.slang", "fsFrontDepthNormalSided"}, {"renderer", "water_reflection.slang", "fsReflect"},
                             {"renderer", "water_fall.slang", "fsMain0"}, {"renderer", "water_fall.slang", "fsMain1"}, {"renderer", "water_fall.slang", "fsMain2"}, {"renderer", "water_fall.slang", "fsMain3"}, {"renderer", "water_fall.slang", "fsMain4"}, {"renderer", "water_fall.slang", "fsMain5"}, {"renderer", "water_fall.slang", "fsMain6"}, {"renderer", "water_fall.slang", "fsMain7"}};
    // what HLSL calls a read across lanes, which a split pass changes: implicit mip level, derivative, quad or wave intrinsic
    const char* const quad_reads[] = {".Sample(", ".SampleBias(", ".SampleCmp(", ".SampleCmpBias(", ".CalculateLevelOfDetail", "ddx(", "ddy(", "ddx_fine(", "ddy_fine(", "ddx_coarse(", "ddy_coarse(", "fwidth(",
                                      "QuadRead", "QuadAny(", "QuadAll(", "WaveActive", "WavePrefix", "WaveMultiPrefix", "WaveMatch(", "WaveReadLane", "WaveGetLaneIndex(", "WaveIsFirstLane("};
    for (const Entry& e : entries) {
        sh::CompileRequest req;
        req.source_path = jage::platform::join(jage::platform::join(lib, e.dir), e.file);
        req.search_paths = {jage::platform::join(lib, "rhi"), jage::platform::join(lib, "renderer")};
        req.entry = e.entry;
        req.stage = sh::Stage::Fragment;
        req.target = sh::Target::Hlsl;
        const sh::CompileResult r = sh::compile(req);
        JAGE_CHECK(r.ok && !r.code.empty());
        if (!r.ok) std::printf("    %s %s: %s\n", e.file, e.entry, r.diagnostics.c_str());
        const std::string text(r.code.begin(), r.code.end());
        std::string found;
        for (const char* word : quad_reads) if (text.find(word) != std::string::npos) found += std::string(found.empty() ? "" : " ") + word;
        std::printf("%s %s: %zu bytes of HLSL, reads across lanes: %s\n", e.file, e.entry, text.size(), found.empty() ? "none" : found.c_str());
        JAGE_CHECK(found.empty());
    }
}

// Acceptance (manual 37, "Reflection per tier"): where the reflected ray leaves the screen the water reflects the probe, the frame the probe-only frame's bits
JAGE_TEST(fallback, the_probe_reflects_where_the_ray_leaves_the_screen) {
    Rig rig;
    if (!rig.open("water-tiers-fallback-test")) return;
    constexpr std::uint32_t kW = 192, kH = 120;
    for (const Tier tier : {Tier::Medium, Tier::High}) {
        const rn::RenderSettings s = settings(kW, kH, tier);
        const std::uint32_t span = tier == Tier::Medium ? 2u : 1u;
        // along the sea: the screen reflects the tower
        {
            e::World w;
            (void)sea_stage(rig, w, 6, wk::CloudTier::Layer);
            add_probe(w);
            std::vector<float> px, t;
            std::uint32_t tw = 0, th = 0;
            JAGE_CHECK(draw(rig, w, s, px) && draw(rig, w, s, px) && wa::read_reflection(*rig.rnd, t, tw, th));
            if (t.empty()) continue;
            const double focal = kH / 2.0 / std::tan(29.0 * kPi / 180.0);
            const auto row = [&](double below) { return static_cast<std::uint32_t>(kH / 2.0 + std::tan((below - 6.0) * kPi / 180.0) * focal); };
            const Band band = reflection_band(t, tw, span, kW / 2 - 3, kW / 2 + 3, row(2.5), row(22.0));
            std::printf("%s, 6 degrees down: the screen's reflection under the tower weighs %.3f\n", std::string(rn::water_weather_tier_name(tier)).c_str(), band.weight);
            JAGE_CHECK(band.weight > 0.5);
        }
        // 40 degrees down without the block: every ray leaves through the top of the frame
        std::vector<float> with_screen, probe_only, no_probe, t;
        for (int k = 0; k < 3; ++k) {
            e::World w;
            (void)sea_stage(rig, w, 40, wk::CloudTier::Layer, false);
            if (k < 2) add_probe(w);
            wa::set_screen_reflection(*rig.rnd, k != 1);
            std::vector<float>& px = k == 0 ? with_screen : k == 1 ? probe_only : no_probe;
            JAGE_CHECK(draw(rig, w, s, px) && draw(rig, w, s, px) && draw(rig, w, s, px));
            if (k == 0) {
                std::uint32_t tw = 0, th = 0;
                JAGE_CHECK(wa::read_reflection(*rig.rnd, t, tw, th) && tw == (kW + span - 1) / span);
            }
        }
        wa::set_screen_reflection(*rig.rnd, true);
        float most = 0;
        for (std::size_t i = 3; i < t.size(); i += 4) most = std::max(most, std::fabs(t[i]));
        const double from_probe = redness(probe_only, kW, kW / 2 - 6, kW / 2 + 6, 0, kH / 2), without = redness(no_probe, kW, kW / 2 - 6, kW / 2 + 6, 0, kH / 2);
        std::printf("%s, 40 degrees down: the largest weight %.4f, the frame %s the probe-only frame, the upper band's red %.4f with the probe and %.4f without\n",
                    std::string(rn::water_weather_tier_name(tier)).c_str(), static_cast<double>(most), with_screen == probe_only ? "is" : "is not", from_probe, without);
        JAGE_CHECK(!t.empty() && most == 0.0f);
        JAGE_CHECK(with_screen == probe_only);
        JAGE_CHECK(from_probe > without + 0.02);
    }
}

// Acceptance (manual 37, "Fog on the water"): at every tier the water fogs through the Weather's medium, the fog layer thinning with height as on the CPU
JAGE_TEST(fog, the_water_fogs_through_the_medium_at_every_tier) {
    Rig rig;
    if (!rig.open("water-tiers-fog-test")) return;
    wa::link_water_components();
    constexpr std::uint32_t kW = 64, kH = 40, kX = 32, kY = 20;
    constexpr double kFov = 60, kHaze = 0.0002, kLayer = 0.0039, kLayerHeight = 150;
    struct View { float height; double pitch; };
    const View views[] = {{2, 3}, {300, 45}};
    // the green of the pixel over a lake at y = 0 of a white or a black body, with the fog or without; the sun goes, so the toggle leaves the water's light alone
    wk::Atmosphere medium;
    const auto frame = [&](const View& v, Tier tier, float body, bool fog) {
        e::World w;
        const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 10, wk::WeatherPreset::Custom, wk::CloudTier::Layer);
        std::vector<e::Entity> drop{st.light};
        {
            e::Query q(w, e::QueryDesc{{e::type_id<rn::MeshRenderer>()}, {}, {}, {}, false});
            for (e::ChunkView& c : q.chunks()) for (std::uint32_t i = 0; i < c.count; ++i) drop.push_back(c.entities()[i]);
        }
        for (const e::Entity x : drop) w.destroy(x);
        wk::Weather& we = *w.get<wk::Weather>(st.weather);
        we.cloud_coverage = 0;
        we.cirrus = 0;
        we.rain = 0;
        we.fog_density = static_cast<float>(kHaze);
        we.fog_layer_density = static_cast<float>(kLayer);
        we.fog_layer_height = static_cast<float>(kLayerHeight);
        const float half = static_cast<float>(v.pitch * kPi / 360.0);
        w.get<Transform>(st.camera)->position = {0, v.height, 0};
        w.get<Transform>(st.camera)->rotation = {std::sin(-half), 0, 0, std::cos(half)};
        rn::Camera& cam = *w.get<rn::Camera>(st.camera);
        cam.fov = static_cast<float>(kFov);
        cam.near_plane = 0.1f;
        cam.far_plane = 20000;
        const e::Entity lake = w.create<Transform, wa::Water>();
        w.get<Transform>(lake)->position = {0, -1, -2000};
        wa::Water& water = *w.get<wa::Water>(lake);
        water.size = {4000, 2, 4000};
        water.deep_color = {body, body, body, 1};
        water.foam = 0;
        medium = wk::atmosphere_of(*w.get<wk::Sky>(st.sky), wk::frame(w, 3000, 1000, 3.0).resolved);
        wk::set_fog(*rig.rnd, fog);
        std::vector<float> px;
        const bool ok = draw(rig, w, settings(kW, kH, tier), px) && draw(rig, w, settings(kW, kH, tier), px);
        wk::set_fog(*rig.rnd, true);
        return ok && px.size() == std::size_t{kW} * kH * 4 ? static_cast<double>(px[(std::size_t{kY} * kW + kX) * 4 + 1]) : -1.0;
    };
    for (const View& v : views) {
        // the pixel's ray (the camera pitched down about x) and its length to the lake
        const double tan_y = std::tan(kFov * kPi / 360.0), tan_x = tan_y * kW / kH, th = v.pitch * kPi / 180.0;
        const double vx = ((kX + 0.5) / kW * 2.0 - 1.0) * tan_x, vy = (1.0 - (kY + 0.5) / kH * 2.0) * tan_y;
        const double dy = vy * std::cos(th) - std::sin(th), dz = -vy * std::sin(th) - std::cos(th), dir_y = dy / std::sqrt(vx * vx + dy * dy + dz * dz);
        const double h = static_cast<double>(v.height), t = h / -dir_y;
        double cpu = -1, plain = -1, first = -1;
        for (const Tier tier : {Tier::Low, Tier::Medium, Tier::High}) {
            const double bright = frame(v, tier, 1, true), on = bright - frame(v, tier, 0, true), off = frame(v, tier, 1, false) - frame(v, tier, 0, false);
            // aerial.slang's closed form: each exponential layer's depth over the straight ray from the camera's height
            const auto depth = [&](double sigma, double scale) { const double x = dir_y * t / scale; return sigma * std::exp(-h / scale) * t * (std::fabs(x) < 1e-3 ? 1.0 - 0.5 * x : (1.0 - std::exp(-x)) / x); };
            cpu = std::exp(-(depth(static_cast<double>(medium.rayleigh_scattering.y), medium.rayleigh_height) + depth(medium.mie_scattering + medium.mie_absorption, medium.mie_height) + depth(medium.fog_layer, medium.fog_layer_height)));
            plain = std::exp(-(kLayer + kHaze) * t);
            const double gpu = off > 0 ? on / off : -1;
            std::printf("%s, %.0f m up, %.0f degrees down: the body's green %.5f with the fog over %.5f without, %.4f; the medium on the CPU over %.1f m %.4f (%.2f%% off), a plain exponential fog %.4f\n",
                        std::string(rn::water_weather_tier_name(tier)).c_str(), h, v.pitch, on, off, gpu, t, cpu, std::fabs(gpu / cpu - 1) * 100.0, plain);
            JAGE_CHECK(off > 1e-3 && std::fabs(gpu / cpu - 1) < 0.03);
            if (first < 0) first = gpu;
            else JAGE_CHECK(std::fabs(gpu - first) * off < 2.01 * std::ldexp(1.0, std::ilogb(std::max(bright, 1e-4)) - 10));  // the light with the fog is a difference of two half floats, each a step off at most
        }
        JAGE_CHECK(std::fabs(plain / cpu - 1) > 0.1 || h < 10);  // at 300 m the layer's falloff is what the check sees
    }
}

// Acceptance (manual 37, "Fog on the water"): the screen's reflection of a tower in the haze is fogged as the tower is, along the camera's ray to it and once
JAGE_TEST(reflection_fog, the_screens_reflection_is_fogged_once) {
    Rig rig;
    if (!rig.open("water-tiers-reflection-fog-test")) return;
    constexpr std::uint32_t kW = 320, kH = 200;
    const double focal = kH / 2.0 / std::tan(29.0 * kPi / 180.0);
    const auto row = [&](double below) { return static_cast<std::uint32_t>(kH / 2.0 + std::tan((below - 6.0) * kPi / 180.0) * focal); };
    // the tower seen 2.5 to 22 degrees up, its mirror image 2.5 to 12 degrees down (the water 69 m to 14 m ahead)
    const std::uint32_t x0 = kW / 2 - 4, x1 = kW / 2 + 4, direct0 = row(-22.0), direct1 = row(-2.5), mirror0 = row(2.5), mirror1 = row(12.0);
    const auto green = [&](const std::vector<float>& px, std::uint32_t y0, std::uint32_t y1) {
        double sum = 0;
        for (std::uint32_t y = y0; y < y1; ++y) for (std::uint32_t x = x0; x < x1; ++x) sum += static_cast<double>(px[(std::size_t{y} * kW + x) * 4 + 1]);
        return sum / static_cast<double>((x1 - x0) * (y1 - y0));
    };
    for (const Tier tier : {Tier::Medium, Tier::High}) {
        double direct[2][2] = {}, mirror[2][2] = {};  // [fog][white]
        for (int k = 0; k < 4; ++k) {
            const bool fog = k < 2, white = k % 2 == 0;
            e::World w;
            const SeaStage st = sea_stage(rig, w, 6, wk::CloudTier::Layer, false);
            w.get<wk::Weather>(st.weather)->fog_density = 0.006f;
            const float c = white ? 0.8f : 0.0f;
            rig.rnd->bind_material(w.get<rn::MeshRenderer>(st.tower)->material.id, unlit(*rig.rnd, white ? "water-tiers/white" : "water-tiers/black", c, c, c));
            wk::set_fog(*rig.rnd, fog);
            std::vector<float> px;
            const bool ok = draw(rig, w, settings(kW, kH, tier), px) && draw(rig, w, settings(kW, kH, tier), px);
            wk::set_fog(*rig.rnd, true);
            JAGE_CHECK(ok && px.size() == std::size_t{kW} * kH * 4);
            if (!ok || px.size() != std::size_t{kW} * kH * 4) return;
            direct[fog ? 1 : 0][white ? 1 : 0] = green(px, direct0, direct1);
            mirror[fog ? 1 : 0][white ? 1 : 0] = green(px, mirror0, mirror1);
        }
        const double seen = (direct[1][1] - direct[1][0]) / (direct[0][1] - direct[0][0]), mirrored = (mirror[1][1] - mirror[1][0]) / (mirror[0][1] - mirror[0][0]);
        std::printf("%s: the tower's white over its black through the haze of 0.006, seen %.4f of it without the fog, in the water %.4f (%.4f of the seen; the white's mirror image %.4f over the black's without the fog)\n",
                    std::string(rn::water_weather_tier_name(tier)).c_str(), seen, mirrored, mirrored / seen, mirror[0][1] - mirror[0][0]);
        JAGE_CHECK(mirror[0][1] - mirror[0][0] > 0.01 && seen > 0.2 && seen < 0.8);
        JAGE_CHECK(std::fabs(mirrored / seen - 1) < 0.07);
    }
}

// Acceptance (manual 37, "Fog on the water"): a floor under 0.4 m of water loses to a haze what the same floor beside the water loses
JAGE_TEST(reflection_fog, the_refracted_ground_is_fogged_once) {
    Rig rig;
    if (!rig.open("water-tiers-refraction-fog-test")) return;
    constexpr std::uint32_t kW = 320, kH = 200;
    for (const Tier tier : {Tier::Low, Tier::Medium, Tier::High}) {
        double beside[2][2] = {}, under[2][2] = {};  // [fog][white]
        for (int k = 0; k < 4; ++k) {
            const bool fog = k < 2, white = k % 2 == 0;
            e::World w;
            const SeaStage st = sea_stage(rig, w, 25, wk::CloudTier::Layer, false);
            w.destroy(st.ocean);
            w.destroy(st.tower);
            w.get<wk::Weather>(st.weather)->fog_density = 0.006f;
            w.get<Transform>(st.camera)->position.y = 30;
            const float c = white ? 0.8f : 0.0f;
            (void)cube(*rig.rnd, w, {kCamera[0], -1.4f, kCamera[2] - 64}, {200, 2, 100}, 9100011, unlit(*rig.rnd, white ? "water-tiers/white-floor" : "water-tiers/black-floor", c, c, c));
            const e::Entity lake = w.create<Transform, wa::Water>();
            w.get<Transform>(lake)->position = {kCamera[0] + 50, -1, kCamera[2] - 64};
            wa::Water& water = *w.get<wa::Water>(lake);
            water.size = {100, 2, 100};
            water.foam = 0;
            wk::set_fog(*rig.rnd, fog);
            std::vector<float> px;
            const bool ok = draw(rig, w, settings(kW, kH, tier), px) && draw(rig, w, settings(kW, kH, tier), px);
            wk::set_fog(*rig.rnd, true);
            JAGE_CHECK(ok && px.size() == std::size_t{kW} * kH * 4);
            if (!ok || px.size() != std::size_t{kW} * kH * 4) return;
            for (std::uint32_t y = kH / 2 - 4; y < kH / 2 + 4; ++y)
                for (std::uint32_t x = 30; x < 60; ++x) {
                    beside[fog ? 1 : 0][white ? 1 : 0] += static_cast<double>(px[(std::size_t{y} * kW + kW / 2 - x) * 4 + 1]) / 240;
                    under[fog ? 1 : 0][white ? 1 : 0] += static_cast<double>(px[(std::size_t{y} * kW + kW / 2 + x) * 4 + 1]) / 240;
                }
        }
        const double seen = (beside[1][1] - beside[1][0]) / (beside[0][1] - beside[0][0]), through = (under[1][1] - under[1][0]) / (under[0][1] - under[0][0]);
        std::printf("%s: a white floor over a black one keeps %.4f in the haze beside the water and %.4f under it, %.4f of the other\n", std::string(rn::water_weather_tier_name(tier)).c_str(), seen, through, through / seen);
        JAGE_CHECK(under[0][1] - under[0][0] > 0.05 && seen > 0.2 && seen < 0.8);
        JAGE_CHECK(std::fabs(through / seen - 1) < 0.05);
    }
}

namespace {
// a deck from 1200 to 2100 m over the reflection stage's Swell at 14:00 (`coverage` 1 covers the sky, 0 leaves it clear), the camera `height` m up and
// `pitch` degrees down along -z; `orange` paints the sea's body orange, so a pixel that changes with it shows the sea
e::Entity deck_stage(Rig& rig, e::World& w, float height, float pitch, float coverage, bool orange) {
    wa::link_water_components();
    const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 14, wk::WeatherPreset::Custom, wk::CloudTier::Volumetric);
    std::vector<e::Entity> drop;
    {
        e::Query q(w, e::QueryDesc{{e::type_id<rn::MeshRenderer>()}, {}, {}, {}, false});
        for (e::ChunkView& v : q.chunks()) for (std::uint32_t i = 0; i < v.count; ++i) drop.push_back(v.entities()[i]);
    }
    for (const e::Entity x : drop) w.destroy(x);
    wk::Sky& sky = *w.get<wk::Sky>(st.sky);
    sky.sun_azimuth = 90;
    sky.sun_peak_elevation = 45;
    sky.exposure_ev100 = 15;
    wk::Weather& we = *w.get<wk::Weather>(st.weather);
    we.preset = wk::WeatherPreset::Custom;
    we.cloud_coverage = coverage;
    we.cloud_density = 0.8f;
    we.cloud_altitude = 1200;
    we.cloud_thickness = 900;
    we.cirrus = 0;
    we.fog_density = 0.00005f;
    we.wind_speed = 6;
    we.wind_direction = 40;
    const e::Entity oe = w.create<Transform, wa::Ocean>();
    wa::Ocean& o = *w.get<wa::Ocean>(oe);
    o.preset = wa::OceanPreset::Swell;
    o.seed = 2026;
    o.weather = wa::WeatherLink::Follow;
    if (orange) {
        o.deep_color = {0.45f, 0.2f, 0.02f, 1};
        o.scatter_color = {0.5f, 0.25f, 0.03f, 1};
    }
    const float half = static_cast<float>(static_cast<double>(pitch) * kPi / 360.0);
    w.get<Transform>(st.camera)->position = {kCamera[0], height, kCamera[2]};
    w.get<Transform>(st.camera)->rotation = {std::sin(-half), 0, 0, std::cos(half)};
    rn::Camera& cam = *w.get<rn::Camera>(st.camera);
    cam.fov = 58;
    cam.near_plane = 0.3f;
    cam.far_plane = 50000;
    cam.ev100 = 15;
    return st.camera;
}
// the share of a row band's pixels whose colour differs between two frames by more than `levels` in a channel
double differing(const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b, std::uint32_t width, std::uint32_t y0, std::uint32_t y1, int levels) {
    std::size_t n = 0;
    for (std::uint32_t y = y0; y < y1; ++y)
        for (std::uint32_t x = 0; x < width; ++x) {
            const std::size_t i = (std::size_t{y} * width + x) * 4;
            bool off = false;
            for (std::size_t k = 0; k < 3; ++k) off = off || std::abs(static_cast<int>(a[i + k]) - static_cast<int>(b[i + k])) > levels;
            if (off) ++n;
        }
    return y1 > y0 ? static_cast<double>(n) / static_cast<double>((y1 - y0) * width) : 0.0;
}
// the names of the passes a frame's graph kept, drawn once more after the frames before it
std::vector<std::string> kept_passes(Rig& rig, e::World& w, const rn::RenderSettings& s) {
    jage::rhi::Device& dev = *rig.dev;
    jage::rhi::TextureDesc td;
    td.width = s.width;
    td.height = s.height;
    td.format = jage::rhi::Format::RGBA16Float;
    td.usage = jage::rhi::TextureUsage::CopyDest | jage::rhi::TextureUsage::CopySource;
    td.name = "water-tiers-passes";
    const jage::rhi::TextureHandle target = dev.create_texture(td);
    std::vector<std::string> names;
    {
        rg::Graph graph(dev);
        dev.begin_frame();
        graph.begin();
        const rg::TextureId id = graph.import_texture(target, jage::rhi::ResourceState::Common, "water-tiers-passes");
        rig.rnd->render(w, graph, id, s);
        graph.export_resource(id, jage::rhi::ResourceState::Common);
        if (graph.compile()) {
            graph.execute();
            for (const rg::PassStats& p : graph.frame_data().passes) if (!p.culled) names.push_back(p.name);
        }
        dev.end_frame();
        dev.wait_idle();
    }
    dev.destroy(target);
    return names;
}
}  // namespace

namespace {
namespace json = jage::core::json;
namespace platform = jage::platform;
constexpr std::size_t kColumns = 16, kRows = 9;
using Blocks = std::array<double, kColumns * kRows>;

struct SunFrame {
    Blocks linear{}, display{};
    std::string values;
};

double luma(double r, double g, double b) { return 0.2126 * r + 0.7152 * g + 0.0722 * b; }

bool measure_picture(SunFrame& frame, const std::vector<float>& pixels, double exposure, std::uint32_t width, std::uint32_t height, const std::string& file) {
    if (pixels.size() != std::size_t{width} * height * 4 || !(exposure > 0)) return false;
    jage::assets::Image image;
    image.width = width;
    image.height = height;
    if (!file.empty()) image.pixels.resize(pixels.size(), 255);
    const auto code = [](float v) {
        v = std::clamp(v, 0.0f, 1.0f);
        v = v <= 0.0031308f ? v * 12.92f : 1.055f * std::pow(v, 1.0f / 2.4f) - 0.055f;
        return static_cast<std::uint8_t>(v * 255.0f + 0.5f);
    };
    for (std::size_t b = 0; b < frame.linear.size(); ++b) {
        const std::size_t x = b % kColumns, y = b / kColumns;
        const std::size_t left = x * width / kColumns, right = (x + 1) * width / kColumns;
        const std::size_t top = y * height / kRows, bottom = (y + 1) * height / kRows;
        for (std::size_t row = top; row < bottom; ++row) {
            for (std::size_t col = left; col < right; ++col) {
                const std::size_t i = 4 * (row * width + col);
                const float* p = pixels.data() + i;
                if (!std::isfinite(p[0]) || !std::isfinite(p[1]) || !std::isfinite(p[2])) return false;
                frame.linear[b] += luma(static_cast<double>(p[0]), static_cast<double>(p[1]), static_cast<double>(p[2]));
                const std::uint8_t r = code(p[0]), g = code(p[1]), blue = code(p[2]);
                frame.display[b] += luma(r, g, blue);
                if (!file.empty()) {
                    image.pixels[i] = r;
                    image.pixels[i + 1] = g;
                    image.pixels[i + 2] = blue;
                }
            }
        }
        const double count = static_cast<double>((right - left) * (bottom - top));
        frame.linear[b] /= count * exposure;
        frame.display[b] /= count;
    }
    return file.empty() || platform::write_file(file, jage::assets::encode_png(image));
}

struct Step {
    double largest = 0;
    std::size_t block = 0, count = 0;
};

Step sun_step(const std::vector<SunFrame>& frames, std::size_t i, Blocks SunFrame::*channel, double floor) {
    Step result;
    if (i == 0) return result;
    for (std::size_t b = 0; b < kColumns * kRows; ++b) {
        const auto delta = [&](std::size_t j) { return std::abs((frames[j].*channel)[b] - (frames[j - 1].*channel)[b]); };
        std::array<double, 8> neighbours{};
        std::size_t n = 0;
        for (std::size_t j = i > 4 ? i - 4 : 1; j <= i + 4 && j < frames.size(); ++j)
            if (j != i) neighbours[n++] = delta(j);
        std::sort(neighbours.begin(), neighbours.begin() + static_cast<std::ptrdiff_t>(n));
        const double median = (neighbours[n / 2] + neighbours[(n - 1) / 2]) * 0.5;
        const double change = delta(i);
        if (change > 4 * median && change > floor) {
            ++result.count;
            if (change > result.largest) { result.largest = change; result.block = b; }
        }
    }
    return result;
}

bool report_sun(const std::vector<SunFrame>& frames, const std::string& out) {
    std::string csv = "frame,hour,ms,ev,cloud_ev,sun_y,above,below,direct,shadow,history,decks,bake,switched,probe,gpu,cpu,map_y,shaft";
    csv += ",linear_step,linear_block,linear_count,display_step,display_block,display_count";
    for (const char* name : {"linear", "display"})
        for (std::size_t b = 0; b < kColumns * kRows; ++b) csv += "," + std::string(name) + std::to_string(b);
    csv += "\n";
    double worst = 0;
    std::size_t steps = 0, where = 0;
    for (std::size_t i = 0; i < frames.size(); ++i) {
        const SunFrame& f = frames[i];
        csv += f.values;
        const Step display = sun_step(frames, i, &SunFrame::display, 1);
        for (const Step step : {sun_step(frames, i, &SunFrame::linear, 0.0001), display})
            csv += "," + json::shortest_number(step.largest) + "," + std::to_string(step.block) + "," + std::to_string(step.count);
        for (const Blocks* values : {&f.linear, &f.display})
            for (const double v : *values) { csv += ','; json::append_number(csv, v); }
        csv += "\n";
        if (display.count != 0) ++steps;
        if (display.largest > worst) { worst = display.largest; where = i; }
    }
    std::printf("%s: %zu frames, %zu with a display step, largest %.4f at %zu\n", out.c_str(), frames.size(), steps, worst, where);
    return platform::write_text(out + ".csv", csv);
}

e::Entity sunset(e::World& world, bool water) {
    jage::scene::link_builtin_components();
    rn::link_renderer_components();
    wk::link_weather_components();
    wa::link_water_components();
    jage::spline::link_spline_components();
    const auto camera = world.create<Transform, rn::Camera>();
    const auto light = world.create<Transform, rn::Light>();
    world.get<rn::Light>(light)->kind = rn::LightKind::Directional;
    const auto sky = world.create<wk::Sky>();
    (void)world.create<wk::Weather>();
    if (water) (void)world.create<Transform, wa::Ocean>();
    auto& cam = *world.get<rn::Camera>(camera);
    cam.fov = 60;
    cam.main = true;
    cam.far_plane = 20000;
    cam.post_processing = false;
    cam.exposure_mode = rn::ExposureMode::Auto;
    auto& pose = *world.get<Transform>(camera);
    pose.position = {0, 2, 10};
    const float yaw = static_cast<float>(95 * kPi / 360), pitch = static_cast<float>(4 * kPi / 360);
    pose.rotation = {std::cos(yaw) * std::sin(pitch), std::sin(yaw) * std::cos(pitch), -std::sin(yaw) * std::sin(pitch), std::cos(yaw) * std::cos(pitch)};
    return sky;
}

bool sun_series(const json::Value& run, const json::Array& hours) {
    const auto number = [&](const char* key, std::uint32_t fallback, int low, int high) {
        const auto* v = run.find(key);
        if (!v) return fallback;
        return v->is_number() && v->as_int() >= low && v->as_int() <= high ? static_cast<std::uint32_t>(v->as_int()) : 0u;
    };
    const auto* out = run.find("out");
    if (!out || out->as_string().empty()) return false;
    const auto width = number("width", 270, 16, 8192), height = number("height", 480, 9, 8192);
    const auto hz = number("hz", 60, 1, 1000), warm = number("warm", 90, 1, 3600);
    if (!width || !height || !hz || !warm) return false;
    rn::QualityRequest q;
    q.tier = run.find("tier") ? std::string_view(run.find("tier")->as_string()) : "high";
    q.command_keys = run.find("set");
    if (q.command_keys) {
        if (q.command_keys->type() != json::Type::Object) return false;
        for (const auto& [key, value] : q.command_keys->as_object()) {
            std::string error;
            if (!rn::validate_quality_value(key, value, error)) { std::printf("%s\n", error.c_str()); return false; }
        }
    }
    const auto quality = rn::resolve_quality(q);
    for (const auto& issue : quality.issues) std::printf("%s\n", issue.c_str());
    if (!quality.issues.empty()) return false;
    Rig rig;
    if (!rig.open("sun-series")) return false;
    e::World world;
    const auto sky = sunset(world, !run.find("dry") || !run.find("dry")->as_bool());
    if (run.find("ambient") || run.find("reflection")) {
        const auto entity = world.create<rn::Environment>();
        auto& env = *world.get<rn::Environment>(entity);
        if (const auto* v = run.find("ambient")) env.ambient_intensity = v->as_bool() ? 1.0f : 0.0f;
        if (const auto* v = run.find("reflection")) env.reflection_intensity = v->as_bool() ? 1.0f : 0.0f;
    }
    rn::RenderSettings s = quality.settings;
    s.width = width;
    s.height = height;
    s.post = false;
    s.scene_hdr = true;
    s.fixed_frames = true;
    s.sim_base_hz = hz;
    const bool freeze = run.find("freeze") && run.find("freeze")->as_bool();
    std::vector<float> pixels;
    std::vector<SunFrame> frames(hours.size());
    const auto* stills = run.find("stills");
    if (stills && stills->type() != json::Type::Array) return false;
    for (std::size_t tick = 0; tick < hours.size() + warm; ++tick) {
        const std::size_t i = tick < warm ? 0 : tick - warm;
        const float hour = static_cast<float>(hours[i].as_double());
        world.get<wk::Sky>(sky)->time_of_day = hour;
        s.sim_step = freeze ? warm : tick + 1;
        s.time_seconds = static_cast<double>(s.sim_step) / hz;
        if (freeze) s.exposure_seconds = static_cast<double>(tick + 1) / hz;
        const auto start = platform::monotonic_ns();
        if (!draw(rig, world, s, pixels)) return false;
        const double ms = static_cast<double>(platform::monotonic_ns() - start) * 1e-6;
        if (tick < warm) continue;
        SunFrame& f = frames[i];
        std::string file;
        if (stills) for (const auto& n : stills->as_array())
            if (n.as_int() == static_cast<std::int64_t>(i)) file = out->as_string() + "-" + std::to_string(i) + ".png";
        if (!measure_picture(f, pixels, static_cast<double>(rig.rnd->frame_pre_exposure()), width, height, file)) return false;
        const auto w = wk::render_stats(*rig.rnd);
        const auto& r = rig.rnd->stats();
        const auto green = [&](const float* rgb) { return static_cast<double>(rgb[1]) * std::exp2(static_cast<double>(w.table_ev100) - 15); };
        f.values = std::to_string(i);
        const auto* map = rig.rnd->cloud_shadow();
        const double values[] = {static_cast<double>(hour), ms, static_cast<double>(r.exposure_ev100), static_cast<double>(w.cloud_ev100), static_cast<double>(w.sun_direction[1]), green(w.cloud_ambient_top), green(w.cloud_ambient_low),
                                 green(w.cloud_direct), static_cast<double>(w.cloud_shadow_share), static_cast<double>(w.cloud_history_frames), static_cast<double>(w.sky_decks),
                                 r.environment_bake_started ? 1.0 : 0.0, r.environment_switched ? 1.0 : 0.0, static_cast<double>(rig.rnd->ambient_probe()[7]),
                                 static_cast<double>(w.gpu_table_builds), static_cast<double>(w.table_builds),
                                 map ? static_cast<double>(map->sun[1]) : 0.0, static_cast<double>(w.shaft_sunlight)};
        for (const double v : values) { f.values += ','; json::append_number(f.values, v); }
    }
    return report_sun(frames, out->as_string());
}
}  // namespace

JAGE_TEST(cloud_deck, measure_the_sun_over_the_sea) {
    std::string path;
    if (!platform::get_env("JAGE_SUN_SERIES", path)) return;
    std::string text;
    json::Value data;
    json::ParseError error;
    if (!platform::read_text(path, text) || !json::parse(text, data, error)) { JAGE_CHECK(false); return; }
    const auto* hours = data.find("hours");
    const auto* runs = data.find("runs");
    if (!hours || hours->type() != json::Type::Array || hours->as_array().size() < 300 ||
        !runs || runs->type() != json::Type::Array || runs->as_array().empty()) { JAGE_CHECK(false); return; }
    for (const auto& hour : hours->as_array()) {
        if (!hour.is_number() || !(hour.as_double() >= 0 && hour.as_double() <= 24)) { JAGE_CHECK(false); return; }
    }
    for (const auto& run : runs->as_array()) JAGE_CHECK(sun_series(run, hours->as_array()));
}

// A low sun turns 0.0375 degrees per frame across the gaps between clouds.
JAGE_TEST(cloud_deck, the_sun_in_the_air_and_on_the_water_moves_with_the_disc) {
    Rig rig;
    if (!rig.open("sea-sunset") || !rn::Renderer::cloud_shadow_capable(*rig.dev)) return;
    for (const bool surfaces : {true, false}) {
        if (!surfaces && !rn::light_shafts_capable(*rig.dev)) continue;
        e::World world;
        const auto sky = sunset(world, true);
        auto s = settings(144, 256, Tier::High);
        s.cloud_shadows = surfaces;
        s.light_shafts = true;
        s.clouds_full_resolution = true;
        s.fixed_frames = true;
        s.sim_base_hz = 60;
        std::vector<float> pixels;
        std::size_t stale = 0;
        double worst = 0;
        for (std::uint32_t i = 0; i < 48; ++i) {
            s.sim_step = i + 1;
            s.time_seconds = static_cast<double>(s.sim_step) / 60;
            world.get<wk::Sky>(sky)->time_of_day = 17.48f + static_cast<float>(i) * 0.0025f;
            if (!draw(rig, world, s, pixels)) { JAGE_CHECK(false); return; }
            if (i < 4) continue;
            const auto* map = rig.rnd->cloud_shadow();
            if (!map) { JAGE_CHECK(false); return; }
            const auto w = wk::render_stats(*rig.rnd);
            const double miss = std::hypot(static_cast<double>(map->sun[0] - w.sun_direction[0]), static_cast<double>(map->sun[1] - w.sun_direction[1]), static_cast<double>(map->sun[2] - w.sun_direction[2]));
            worst = std::max(worst, miss);
            if (miss > 1e-6) ++stale;
        }
        std::printf("cloud shadow on %s: %zu stale frames in 44, worst error %.4f degrees\n", surfaces ? "air and sea" : "air", stale, 360 * std::asin(worst / 2) / kPi);
        JAGE_CHECK(stale == 0);
    }
}

JAGE_TEST(cloud_deck, a_moving_sun_lights_the_sea_between_complete_decks) {
    Rig rig;
    if (!rig.open("sea-deck-light")) return;
    e::World world;
    const auto sky = sunset(world, true);
    auto s = settings(144, 256, Tier::High);
    s.cloud_shadows = true;
    s.fixed_frames = true;
    s.sim_base_hz = 60;
    std::vector<float> pixels;
    std::uint32_t changes = 0, arrivals = 0, decks = 0;
    double previous = 0, largest = 0, start = 0;
    for (std::uint32_t i = 0; i < 80; ++i) {
        s.sim_step = i + 1;
        s.time_seconds = static_cast<double>(s.sim_step) / 60;
        world.get<wk::Sky>(sky)->time_of_day = 15.0f + static_cast<float>(std::clamp(i, 8u, 48u) - 8u) * 0.05f;
        if (!draw(rig, world, s, pixels)) { JAGE_CHECK(false); return; }
        const auto count = wk::render_stats(*rig.rnd).sky_decks;
        const double light = static_cast<double>(rig.rnd->ambient_probe()[7]);
        if (i == 8) start = light;
        if (i > 8) {
            if (count != decks) ++arrivals;
            if (std::abs(light - previous) > 1e-6) ++changes;
            largest = std::max(largest, std::abs(light - previous));
        }
        decks = count;
        previous = light;
    }
    std::printf("sea: %u decks, %u changes, largest %.6f over %.6f to %.6f\n", arrivals, changes, largest, start, previous);
    JAGE_CHECK(arrivals >= 4 && changes >= 32 && largest < std::abs(start - previous) * 0.1);
    JAGE_CHECK(!rig.rnd->environment_behind());
}

namespace {
template<class Read>
void check_sunset_light(const char* name, Read read, bool spread = false, bool shafts = false) {
    Rig rig;
    if (!rig.open(name) || (shafts && !rn::light_shafts_capable(*rig.dev))) return;
    e::World world;
    const auto sky = sunset(world, false);
    auto s = settings(90, 160, Tier::High);
    s.cloud_shadows = false;
    s.light_shafts = true;
    s.environment_amortised = spread;
    s.fixed_frames = true;
    s.sim_base_hz = 60;
    std::vector<float> pixels;
    std::uint32_t changes = 0, longest = 0, still = 0;
    double previous = 0, largest = 0, distance = 0;
    for (std::uint32_t i = 0; i < 144; ++i) {
        s.sim_step = i + 1;
        s.time_seconds = static_cast<double>(s.sim_step) / 60;
        world.get<wk::Sky>(sky)->time_of_day = 17.30f + static_cast<float>(i) * 0.0007f;
        if (!draw(rig, world, s, pixels)) { JAGE_CHECK(false); return; }
        const double light = read(*rig.rnd);
        if (i >= 48) {
            const double step = std::abs(light - previous);
            if (step > 1e-9) { ++changes; still = 0; }
            else longest = std::max(longest, ++still);
            largest = std::max(largest, step);
            distance += step;
        }
        previous = light;
    }
    std::printf("%s, spread %d: %u changes in 96, longest hold %u, largest %.8f of %.8f\n", name, spread ? 1 : 0, changes, longest, largest, distance);
    JAGE_CHECK(changes >= 80 && longest <= 4 && largest < distance * 0.1);
}
}  // namespace

JAGE_TEST(cloud_deck, overhead_light_follows_the_sun_between_sky_keys) {
    check_sunset_light("cloud-zenith", [](rn::Renderer& renderer) {
        const auto w = wk::render_stats(renderer);
        return static_cast<double>(w.cloud_ambient_top[1]) * std::exp2(static_cast<double>(w.table_ev100) - 15);
    });
}

JAGE_TEST(cloud_deck, shaft_light_follows_the_sun_between_plan_samples) {
    check_sunset_light("shaft-mean", [](rn::Renderer& renderer) {
        return static_cast<double>(wk::render_stats(renderer).shaft_sunlight);
    }, false, true);
}

JAGE_TEST(cloud_deck, the_probe_moves_between_sky_keys) {
    const auto probe = [](rn::Renderer& renderer) { return static_cast<double>(renderer.ambient_probe()[7]); };
    check_sunset_light("sky-probe", probe);
    check_sunset_light("sky-probe", probe, true);
}

JAGE_TEST(cloud_deck, a_table_built_over_many_small_turns_is_no_cut) {
    Rig rig;
    if (!rig.open("sun-cpu-table")) return;
    e::World world;
    const auto sky = sunset(world, false);
    auto s = settings(90, 160, Tier::High);
    s.cloud_shadows = false;
    s.sky_gpu_tables = false;
    s.environment_amortised = s.fixed_frames = true;
    s.sim_base_hz = 60;
    std::vector<float> pixels;
    double previous = 0, worst = 0;
    std::uint32_t changes = 0;
    for (std::uint32_t i = 0; i < 192; ++i) {
        s.sim_step = i + 1;
        s.time_seconds = static_cast<double>(s.sim_step) / 60;
        world.get<wk::Sky>(sky)->time_of_day = 14.0f + static_cast<float>(std::min(i, 60u)) * 0.05f;
        if (!draw(rig, world, s, pixels)) { JAGE_CHECK(false); return; }
        const auto w = wk::render_stats(*rig.rnd);
        const double y = static_cast<double>(w.lut_sun_direction[1]);
        if (i > 0) {
            if (previous != y) ++changes;
            worst = std::max(worst, std::abs(y - previous));
        }
        previous = y;
    }
    std::printf("CPU table: %u changes, largest step of the light's height %.6f\n", changes, worst);
    JAGE_CHECK(changes > 40 && worst < 0.02);
    JAGE_CHECK(!rig.rnd->environment_behind() && !wk::render_stats(*rig.rnd).table_pending);
}

JAGE_TEST(cloud_deck, measure_the_shadow_pass_on_alternate_turns) {
    std::string file;
    if (!platform::get_env("JAGE_SUN_GPU", file) || file.empty()) return;
    Rig rig;
    if (!rig.open("sun-pass")) return;
    e::World world;
    const auto sky = sunset(world, false);
    auto s = settings(270, 480, Tier::Medium);
    s.fixed_frames = true;
    s.sim_base_hz = 60;
    s.cloud_shadows = true;
    auto& dev = *rig.dev;
    jage::rhi::TextureDesc td;
    td.width = s.width;
    td.height = s.height;
    td.format = jage::rhi::Format::RGBA16Float;
    td.usage = jage::rhi::TextureUsage::CopyDest | jage::rhi::TextureUsage::CopySource;
    td.name = "sun-pass-target";
    const auto target = dev.create_texture(td);
    if (!target.valid()) { JAGE_CHECK(false); return; }
    rg::Graph graph(dev);
    graph.set_gpu_timing(rg::GpuTiming::On);
    std::string csv = "tick,turn,shadow_ns,overlap_ns\n";
    const std::uint32_t lag = std::max(1u, dev.frames_in_flight());
    for (std::uint32_t i = 0; i < 660 + lag; ++i) {
        s.sim_step = i + 1;
        s.time_seconds = static_cast<double>(s.sim_step) / 60;
        world.get<wk::Sky>(sky)->time_of_day = 17.48f + static_cast<float>(i / 2) * 0.00048f;
        dev.begin_frame();
        graph.begin();
        const auto id = graph.import_texture(target, jage::rhi::ResourceState::Common, td.name);
        rig.rnd->render(world, graph, id, s);
        graph.export_resource(id, jage::rhi::ResourceState::Common);
        if (!graph.compile()) { dev.end_frame(); JAGE_CHECK(false); break; }
        graph.execute();
        dev.end_frame();
        const auto& data = graph.frame_data();
        if (i < 60 + lag || data.timed_frame + lag != data.frame) continue;
        for (const auto& p : data.timed) if (p.name == "weather-clouds-shadow-map" && p.gpu_ns > 0) {
            csv += std::to_string(i - lag) + "," + std::to_string(1 - (i - lag) % 2) + "," + std::to_string(p.gpu_ns) + "," + std::to_string(p.beside_ns) + "\n";
        }
    }
    dev.wait_idle();
    graph.release();
    dev.destroy(target);
    JAGE_CHECK(platform::write_text(file, csv));
}

JAGE_TEST(cloud_deck, the_deck_over_the_sea_follows_the_frame_exposure) {
    Rig rig;
    if (!rig.open("water-cloud-exposure-test")) return;
    e::World w;
    const e::Entity camera = deck_stage(rig, w, 2600, 40, 1, false);
    rn::RenderSettings s = settings(96, 60, Tier::High);
    s.clouds_full_resolution = true;
    s.sky_gpu_tables = false;
    s.environment_amortised = true;
    rn::Camera& cam = *w.get<rn::Camera>(camera);
    cam.exposure_mode = rn::ExposureMode::Fixed;
    std::vector<float> base, bright;
    if (!draw(rig, w, s, base)) { JAGE_CHECK(false); return; }
    const auto frame = [&](float ev100, std::vector<float>& px) {
        cam.ev100 = ev100;
        wk::reset_cloud_history(*rig.rnd);
        return draw(rig, w, s, px) && rig.rnd->stats().over_water > 0;
    };
    if (!frame(15, base) || !frame(14, bright)) { JAGE_CHECK(false); return; }
    JAGE_CHECK(wk::render_stats(*rig.rnd).table_pending);
    if (base.empty() || base.size() != bright.size()) { JAGE_CHECK(false); return; }
    std::size_t wrong = 0;
    for (std::size_t i = 0; i < base.size(); ++i) {
        if (i % 4 == 3) continue;
        const float want = base[i] * 2;
        if (!(std::fabs(bright[i] - want) <= 0.002f * std::fabs(want) + 1e-6f)) ++wrong;
    }
    std::printf("clouds over water: %zu channels outside one stop\n", wrong);
    JAGE_CHECK(wrong == 0);
}

// Acceptance (manual 38, "The shape noise"): live over the sea with an empty cache no frame makes a program of the clouds, and none of the
// frames in which they fade in makes any program at all: every one comes from the pipelines' workers
JAGE_TEST(cloud_deck, a_live_start_makes_no_program_of_the_clouds_on_a_frame) {
    namespace p = jage::platform;
    Rig rig;
    if (!rig.open("water-cloud-programs-test")) return;
    const jage::test::TempDir tmp("water-cloud-programs", false);
    const std::string dir = tmp.path();
    wk::set_cloud_noise_directory(dir);
    rig.rnd->set_await_assets(true);
    rig.rnd->set_threaded_pipelines(true, 0, 0);
    e::World w;
    (void)deck_stage(rig, w, 2600, 40, 0.6f, false);
    const rn::RenderSettings s = settings(160, 100, Tier::High);
    std::vector<float> px;
    jage::rhi::note_objects(true);
    (void)jage::rhi::take_noted_objects();
    std::size_t frames = 0, fading = 0, clouds_here = 0, clouds_beside = 0, in_fade = 0;
    double longest = 0;
    bool over = false, stands = false;
    const jage::test::HangDeadline deadline(240);
    while (!(stands && over && !rig.rnd->unsettled()) && deadline.open()) {
        const std::int64_t t0 = p::monotonic_ns();
        JAGE_CHECK(draw(rig, w, s, px));
        const double ms = static_cast<double>(p::monotonic_ns() - t0) / 1e6;
        const wk::RenderStats st = wk::render_stats(*rig.rnd);
        const bool fades = st.volumetric_clouds && st.cloud_fade < 1;
        over = rig.rnd->stats().over_water > 0;
        JAGE_CHECK(!st.volumetric_clouds || over || rig.rnd->unsettled());  // a view at rest draws on until they cover the water
        stands = st.volumetric_clouds && st.cloud_fade == 1;
        ++frames;
        if (fades) { ++fading; longest = std::max(longest, ms); }
        for (const jage::rhi::NotedObject& o : jage::rhi::take_noted_objects()) {
            if (o.kind != "shader" && !o.kind.ends_with("pipeline")) continue;
            const bool here = o.thread == p::current_thread_id(), cloud = o.name.contains("cloud");
            if (cloud) ++(here ? clouds_here : clouds_beside);
            if (here && fades) ++in_fade;
            if (here && (cloud || fades)) std::printf("    on frame %zu (fade %.2f): %s %s\n", frames, static_cast<double>(st.cloud_fade), o.kind.c_str(), o.name.c_str());
        }
    }
    jage::rhi::note_objects(false);
    std::printf("clouds over the sea, live: %zu frames, %zu of the fade, the longest of them %.1f ms; programs of the clouds on a frame %zu, beside %zu; any in the fade %zu\n", frames, fading, longest,
                clouds_here, clouds_beside, in_fade);
    JAGE_CHECK(stands && over && fading > 0 && clouds_beside > 0 && clouds_here == 0 && in_fade == 0);
    rig.rnd->set_threaded_pipelines(false);
    rig.rnd->set_await_assets(false);
    wk::set_cloud_noise_directory({});
}

// Bug: the first frame with a sea made the mist's program for it, and a still of a fresh start came without the mist and did not say so
JAGE_TEST(fog, a_live_start_makes_no_program_of_the_mist_on_a_frame_and_a_still_waits_for_it) {
    for (const bool still : {false, true}) {
        Rig rig;
        if (!rig.open("water-mist-programs-test")) return;
        rig.rnd->set_await_assets(true);
        rig.rnd->set_threaded_pipelines(true, 0, 0);
        rig.rnd->set_whole_frames(still);
        e::World w;
        (void)deck_stage(rig, w, 300, 20, 0, false);
        e::Query skies(w, e::QueryDesc{{e::type_id<wk::Weather>()}, {}, {}, {}, false});
        for (e::ChunkView& v : skies.chunks()) for (std::uint32_t i = 0; i < v.count; ++i) w.get<wk::Weather>(v.entities()[i])->mist = 1;
        const rn::RenderSettings s = settings(160, 100, Tier::High);
        std::vector<float> px;
        jage::rhi::note_objects(true);
        (void)jage::rhi::take_noted_objects();
        std::size_t frames = 0, bare = 0, here = 0, beside = 0;
        bool over = false;
        const jage::test::HangDeadline deadline(240);
        while (!over && deadline.open()) {
            JAGE_CHECK(draw(rig, w, s, px));
            ++frames;
            over = rig.rnd->stats().over_water > 0;
            // the water's own programs come first; from then on a view at rest draws on until the mist covers it, and a still has both at once
            if (!over && rig.rnd->stats().water_draws > 0) { ++bare; JAGE_CHECK(rig.rnd->unsettled()); }
            for (const jage::rhi::NotedObject& o : jage::rhi::take_noted_objects())
                if (o.kind.ends_with("pipeline") && o.name.contains("mist")) ++(o.thread == jage::platform::current_thread_id() ? here : beside);
        }
        jage::rhi::note_objects(false);
        std::printf("the mist over the sea, %s: there in frame %zu after %zu with a bare sea, its programs on a frame %zu, beside %zu\n", still ? "a still" : "live", frames, bare, here, beside);
        JAGE_CHECK(over && (still ? bare == 0 : here == 0 && beside > 0));
        rig.rnd->set_whole_frames(false);
        rig.rnd->set_threaded_pipelines(false);
        rig.rnd->set_await_assets(false);
    }
}

// Bug: what an eye under water sees took the mist over the sea
JAGE_TEST(fog, an_eye_under_water_sees_no_mist) {
    Rig rig;
    if (!rig.open("water-tiers-mist-lens-test")) return;
    std::size_t changed[2] = {};
    for (const bool under : {false, true}) {
        std::vector<float> px[2];
        for (int k = 0; k < 2; ++k) {
            e::World w;
            (void)deck_stage(rig, w, under ? -12.0f : 12.0f, 0, 0, false);
            e::Query skies(w, e::QueryDesc{{e::type_id<wk::Weather>()}, {}, {}, {}, false});
            for (e::ChunkView& v : skies.chunks()) for (std::uint32_t i = 0; i < v.count; ++i) {
                w.get<wk::Weather>(v.entities()[i])->mist = static_cast<float>(k);
                w.get<wk::Weather>(v.entities()[i])->mist_density = 0.05f;
            }
            (void)cube(*rig.rnd, w, {kCamera[0], under ? -12.0f : 12.0f, kCamera[2] - 12}, {6, 6, 2}, 9100301, unlit(*rig.rnd, "water-tiers/lens", 0.6f, 0.6f, 0.6f));
            const rn::RenderSettings s = settings(160, 100, Tier::High);
            for (int f = 0; f < 3; ++f) JAGE_CHECK(draw(rig, w, s, px[k]));
            JAGE_CHECK((wa::render_stats(*rig.rnd).lens == rn::WaterLens::Under) == under);
        }
        JAGE_CHECK(!px[0].empty() && px[0].size() == px[1].size());
        if (px[0].size() == px[1].size()) for (std::size_t i = 0; i < px[0].size(); ++i) changed[under ? 1 : 0] += std::fabs(px[0][i] - px[1][i]) > 0.002f ? 1u : 0u;
    }
    std::printf("a mist changes %zu channels of a view over the sea, %zu of one under it\n", changed[0], changed[1]);
    JAGE_CHECK(changed[0] > 1000 && changed[1] == 0);
}

// A slow turn of the sun keeps the history, including the old dark cloud colour at a clear texel.
JAGE_TEST(cloud_deck, the_afternoon_sun_leaves_no_dark_line_around_a_far_cloud) {
    Rig rig;
    if (!rig.open("water-tiers-cloud-outline-test")) return;
    wa::link_water_components();
    wk::link_weather_components();
    e::World w;
    const auto camera = w.create<Transform, rn::Camera>();
    const float yaw = static_cast<float>(95 * kPi / 360), pitch = static_cast<float>(4 * kPi / 360);
    w.get<Transform>(camera)->position = {0, 2, 10};
    w.get<Transform>(camera)->rotation = {std::cos(yaw) * std::sin(pitch), std::sin(yaw) * std::cos(pitch), -std::sin(yaw) * std::sin(pitch), std::cos(yaw) * std::cos(pitch)};
    rn::Camera& cam = *w.get<rn::Camera>(camera);
    cam.fov = 60;
    cam.far_plane = 20000;
    cam.main = true;
    cam.exposure_mode = rn::ExposureMode::Auto;
    const auto sun = w.create<Transform, rn::Light>();
    w.get<Transform>(sun)->rotation = {-0.3535534f, 0.3535534f, 0.1464466f, 0.8535534f};
    rn::Light& light = *w.get<rn::Light>(sun);
    light.kind = rn::LightKind::Directional;
    rn::set_reference_intensity(light, 1.3f);
    light.color = {1, 0.95f, 0.88f, 1};
    const auto sky = w.create<Transform, wk::Sky>();
    const auto weather = w.create<Transform, wk::Weather>();
    w.get<wk::Weather>(weather)->cloud_tier = wk::CloudTier::Volumetric;
    (void)w.create<Transform, wa::Ocean>();
    std::vector<std::uint8_t> px;
    std::string error;
    for (const std::uint32_t scale : {1u, 2u}) {
        for (const Tier tier : {Tier::High, Tier::Medium, Tier::Low}) {
            rn::RenderSettings s = settings(1080 * scale, 1920 * scale, tier);
            s.time_seconds = 3;
            s.fixed_frames = true;
            wk::reset_cloud_history(*rig.rnd);
            for (int k = 0; k <= 32; ++k) {
                w.get<wk::Sky>(sky)->time_of_day = 15.32f + static_cast<float>(k) * 0.025f;
                w.advance_tick();
                if (!rig.rnd->render_to_image(w, s, px, error)) { std::printf("    %s\n", error.c_str()); JAGE_CHECK(false); return; }
            }
            JAGE_CHECK(wk::render_stats(*rig.rnd).cloud_history_frames == 32);
            if (px.size() != std::size_t{s.width} * s.height * 4) { JAGE_CHECK(false); return; }
            // The lower rim spans rows 949 to 953. Sample the cloud and clear sky nine pixels either side of its centre.
            int dip = 0, contrast = 0;
            for (std::uint32_t x = 996 * scale; x < 1009 * scale; ++x) {
                const auto luma = [&](std::uint32_t y) {
                    const auto* rgb = px.data() + (y * s.width + x) * 4;
                    return (54 * rgb[0] + 183 * rgb[1] + 19 * rgb[2] + 128) / 256;
                };
                const int cloud = luma(942 * scale), clear = luma(960 * scale);
                contrast = std::max(contrast, cloud - clear);
                for (std::uint32_t y = 949 * scale; y < 954 * scale; ++y)
                    dip = std::max(dip, std::min(cloud, clear) - luma(y));
            }
            std::printf("    %u by %u, tier %u, contrast %d, dark rim %d levels of 255\n", s.width, s.height, static_cast<unsigned>(tier), contrast, dip);
            JAGE_CHECK(contrast > 0 && dip == 0);
        }
    }
}

// Bug: with MSAA the sea covers a part of the samples of its horizon's pixels, and it was drawn over the clouds before them.
JAGE_TEST(cloud_deck, the_seas_horizon_draws_no_line_across_a_cloud) {
    Rig rig;
    if (!rig.open("water-tiers-cloud-horizon-test")) return;
    constexpr std::uint32_t kW = 160, kH = 100;
    rn::RenderSettings s = settings(kW, kH, Tier::High);
    s.msaa = 4;
    s.light_shafts = false;
    std::uint32_t changed = 0;
    // the horizon at four heights within a pixel, from inside a closed deck, the sea in its own colour and orange
    for (int k = 0; k < 4; ++k) {
        std::vector<std::uint8_t> px[2];
        for (int orange = 0; orange < 2; ++orange) {
            e::World w;
            deck_stage(rig, w, 1650, 2.0f + 0.145f * static_cast<float>(k), 1, orange == 1);
            wk::reset_cloud_history(*rig.rnd);
            std::string error;
            for (int f = 0; f < 8; ++f) JAGE_CHECK(rig.rnd->render_to_image(w, s, px[orange], error));
            JAGE_CHECK(rig.rnd->stats().over_water == 1);
        }
        if (px[0].size() != std::size_t{kW} * kH * 4 || px[1].size() != px[0].size()) { JAGE_CHECK(false); return; }
        for (std::size_t i = 0; i < px[0].size(); i += 4) changed += std::abs(int{px[0][i]} - int{px[1][i]}) > 6 ? 1u : 0u;
    }
    std::printf("an orange sea shows in %u pixels of four views from inside the deck\n", changed);
    JAGE_CHECK(changed == 0);
}

// Acceptance (manual 38, "Clouds over the water"): from 2600 m over a closed deck (one sample, MSAA 2, temporal) and from inside it the clouds
// hide the sea, from 3 m under it the sea shows, a late opaque in front keeps its colour; no pass is added; a frame without a cloud is main's
JAGE_TEST(cloud_deck, the_clouds_between_the_camera_and_the_sea_cover_it) {
    Rig rig;
    if (!rig.open("water-tiers-cloud-deck-test")) return;
    constexpr std::uint32_t kW = 160, kH = 100, kFrames = 8;
    constexpr int kLevels = 12;
    struct View { const char* name; float height, pitch; std::uint32_t msaa; rn::AaMethod aa; };
    const View views[] = {{"above", 2600, 40, 1, rn::AaMethod::None}, {"inside", 1650, 25, 1, rn::AaMethod::None}, {"below", 3, 4, 1, rn::AaMethod::None},
                          {"above at MSAA 2", 2600, 40, 2, rn::AaMethod::None}, {"above, temporal", 2600, 40, 1, rn::AaMethod::Temporal}};
    // the first row whose rays look more than a degree down at the sea
    const double tan_y = std::tan(29.0 * kPi / 180.0);
    const auto sea_row = [&](const View& v) {
        const double th = static_cast<double>(v.pitch) * kPi / 180.0;
        for (std::uint32_t y = 0; y < kH; ++y) {
            const double vy = (1.0 - (y + 0.5) / kH * 2.0) * tan_y, dy = vy * std::cos(th) - std::sin(th), dz = -vy * std::sin(th) - std::cos(th);
            if (dy / std::sqrt(dy * dy + dz * dz) < -0.02) return y;
        }
        return kH;
    };
    const auto view_settings = [&](const View& v) {
        rn::RenderSettings s = settings(kW, kH, Tier::High);
        s.msaa = v.msaa;
        s.aa_method = v.aa;
        s.light_shafts = false;  // the clouds' own light, as the reference holds it
        return s;
    };
    // `ortho` draws through an orthographic camera; `passes` takes the kept passes of one frame more; `plate` 1 or 2 a green or red late opaque
    const auto frame = [&](const View& v, float coverage, bool orange, bool ortho, std::vector<std::uint8_t>& out, std::uint32_t& over_water, std::vector<std::string>* passes, int plate = 0) {
        e::World w;
        deck_stage(rig, w, v.height, v.pitch, coverage, orange);
        if (plate != 0) {
            // queue 2600 draws after the depth copy; 250 m under the camera it covers the view in front of the deck
            const std::uint32_t m = plate == 1 ? unlit(*rig.rnd, "water-tiers/late-green", 0.1f, 0.8f, 0.1f) : unlit(*rig.rnd, "water-tiers/late-red", 0.8f, 0.1f, 0.1f);
            rig.rnd->materials().set_queue(m, 2600);
            (void)cube(*rig.rnd, w, {kCamera[0], v.height - 250, kCamera[2] - 1500}, {4000, 10, 4000}, 9100101, m);
        }
        if (ortho) {
            e::Query q(w, e::QueryDesc{{e::type_id<rn::Camera>()}, {}, {}, {}, false});
            for (e::ChunkView& c : q.chunks()) for (std::uint32_t i = 0; i < c.count; ++i) { rn::Camera& cam = *w.get<rn::Camera>(c.entities()[i]); cam.orthographic = true; cam.ortho_size = 3000; }
        }
        wk::reset_cloud_history(*rig.rnd);
        const rn::RenderSettings s = view_settings(v);
        std::string error;
        bool ok = true;
        for (std::uint32_t f = 0; f < kFrames && ok; ++f) ok = rig.rnd->render_to_image(w, s, out, error);
        if (!ok) std::printf("    render failed: %s\n", error.c_str());
        over_water = rig.rnd->stats().over_water;
        if (ok && passes != nullptr) *passes = kept_passes(rig, w, s);
        return ok && out.size() == std::size_t{kW} * kH * 4;
    };
    const jage::rhi::Backend backend = rig.dev->capabilities().backend;
    const bool metal = backend == jage::rhi::Backend::Metal, vulkan = backend == jage::rhi::Backend::Vulkan;
    // Metal's file: Metal within `levels` in at most `most` bytes, Vulkan within 4 levels in one byte in 200, D3D12 within 8 in one in 50
    const auto compare = [&](const char* stem, const std::vector<std::uint8_t>& frames, int levels, std::size_t most) {
        const std::string file = std::string(JAGE_WATER_REFS) + "/" + stem + ".rgba";
        std::vector<std::uint8_t> ref;
        if (!jage::test::load_reference(file, frames, ref, metal)) return;
        const int bound = metal ? levels : vulkan ? 4 : 8;
        const std::size_t diff = jage::rhi::compare_reference(frames, ref, bound), limit = metal ? most : frames.size() / (vulkan ? 200u : 50u);
        std::printf("%s: %zu bytes beyond %d levels (at most %zu)\n", file.c_str(), diff, bound, limit);
        if (diff > limit) jage::test::keep_actual(file, frames);
        JAGE_CHECK(diff <= limit);
    };
    std::vector<std::uint8_t> sheet;
    std::vector<std::string> cloudy_passes;
    for (const View& v : views) {
        std::vector<std::uint8_t> sea, orange;
        std::uint32_t over_sea = 0, over_orange = 0;
        const bool first = &v == &views[0];
        if (!frame(v, 1, false, false, sea, over_sea, first ? &cloudy_passes : nullptr) || !frame(v, 1, true, false, orange, over_orange, nullptr)) { JAGE_CHECK(false); return; }
        const std::uint32_t y0 = sea_row(v);
        const double shown = differing(sea, orange, kW, y0, kH, kLevels);
        std::printf("%s (%.0f m up, %.0f degrees down): rows %u to %u look at the sea, %.1f%% of their pixels show its colour; draws over the water %u and %u\n", v.name,
                    static_cast<double>(v.height), static_cast<double>(v.pitch), y0, kH, shown * 100.0, over_sea, over_orange);
        JAGE_CHECK(over_sea == 1 && over_orange == 1 && y0 < kH);
        if (v.height > 1000) JAGE_CHECK(shown < 0.1);
        else JAGE_CHECK(shown > 0.75);
        if (v.msaa == 1 && v.aa == rn::AaMethod::None) sheet.insert(sheet.end(), sea.begin(), sea.end());
    }
    compare("cloud-deck", sheet, 4, sheet.size() / 200u);
    // a late opaque between the camera and the deck keeps its colour: the clouds over the water lie behind it
    const View* plated[] = {&views[0], &views[3]};
    for (const View* v : plated) {
        std::vector<std::uint8_t> green, red;
        std::uint32_t over_green = 0, over_red = 0;
        if (!frame(*v, 1, false, false, green, over_green, nullptr, 1) || !frame(*v, 1, false, false, red, over_red, nullptr, 2)) { JAGE_CHECK(false); return; }
        const double shown = differing(green, red, kW, 0, kH, kLevels);
        std::printf("%s with a late opaque 250 m under the camera: %.1f%% of the pixels show its colour; draws over the water %u and %u\n", v->name, shown * 100.0, over_green, over_red);
        JAGE_CHECK(over_green == 1 && over_red == 1 && shown > 0.9);
    }
    // without a cloud and through an orthographic camera the clouds draw nothing over the water: main's frame (on Metal bit for bit) and passes
    std::vector<std::uint8_t> clear, ortho;
    std::vector<std::string> clear_passes;
    std::uint32_t over_clear = 1, over_ortho = 1;
    JAGE_CHECK(frame(views[0], 0, false, false, clear, over_clear, &clear_passes));
    JAGE_CHECK(frame(views[0], 1, false, true, ortho, over_ortho, nullptr));
    JAGE_CHECK(over_clear == 0 && over_ortho == 0);
    compare("cloud-deck-clear", clear, 0, 0);
    // the cloudy frame keeps the clear frame's passes in their order and adds the clouds' shadow map, march, history and composite alone
    std::vector<std::string> without;
    std::size_t clouds = 0;
    for (const std::string& n : cloudy_passes) {
        if (n == "weather-clouds-shadow-map" || n == "weather-clouds-march" || n == "weather-clouds-history" || n == "weather-clouds-composite") ++clouds;
        else without.push_back(n);
    }
    std::printf("passes: %zu without a cloud, %zu with the deck (%zu of the clouds)\n", clear_passes.size(), cloudy_passes.size(), clouds);
    JAGE_CHECK(clouds == 4 && without == clear_passes);
}

// Under the temporal method clouds overhead carry their own motion over the sky's, and a broken deck a fast camera flies under stays
// near the converged one (manual 38)
JAGE_TEST(cloud_deck, the_deck_writes_its_own_motion_under_the_temporal_method) {
    Rig rig;
    if (!rig.open("water-tiers-cloud-motion-test")) return;
    if (!rn::temporal_capable(rig.dev->capabilities())) return;
    auto reader = std::make_unique<rn::test::VelocityReader>(*rig.dev);
    rn::test::VelocityReader* velocity = reader.get();
    rig.rnd->add_feature(std::move(reader));
    constexpr std::uint32_t kW = 160, kH = 100;
    static constexpr float kStep = 20;
    // the camera's last frame at a cover, `still` converged at the place it ends
    const auto fly = [&](float coverage, rn::AaMethod method, bool still, std::vector<float>& px, float step = kStep, bool shafts = false) {
        e::World w;
        const e::Entity camera = deck_stage(rig, w, 3, -89, coverage, false);
        wk::reset_cloud_history(*rig.rnd);
        rig.rnd->reset_history();
        rn::RenderSettings s = settings(kW, kH, Tier::High);
        s.aa_method = method;
        s.aa_sharpness = 0;
        s.light_shafts = shafts;
        for (int k = 0; k < (still ? 64 : 24); ++k) {
            w.get<Transform>(camera)->position.x = kCamera[0] + step * static_cast<float>(still ? 23 : k);
            if (!draw(rig, w, s, px)) return false;
        }
        return true;
    };
    std::vector<float> px;
    double mean[2] = {0, 0}, reactive = 0;
    for (std::size_t cloudy = 0; cloudy < 2; ++cloudy) {
        JAGE_CHECK(fly(cloudy != 0 ? 1.0f : 0.0f, rn::AaMethod::Temporal, false, px));
        const std::vector<float> motion = velocity->pixels();
        JAGE_CHECK(motion.size() == std::size_t{kW} * kH * 2);
        if (motion.size() != std::size_t{kW} * kH * 2) return;
        for (std::uint32_t y = 40; y < 60; ++y) for (std::uint32_t x = 60; x < 100; ++x) mean[cloudy] += static_cast<double>(motion[(std::size_t{y} * kW + x) * 2]) / 800;
        for (const float a : velocity->reactive()) reactive = std::max(reactive, static_cast<double>(a));
    }
    // the deck's base 1197 m over the camera, its top 2097 m
    const double pixels = static_cast<double>(kStep) * static_cast<double>(kH) / (2 * std::tan(29 * kPi / 180)), nearest = pixels / 1197, farthest = pixels / 2097;
    std::printf("    %.3f pixels a frame without a cloud, %.3f with the deck (its near and far side %.3f and %.3f), reactive at most %.3f\n", mean[0], mean[1], nearest, farthest, reactive);
    JAGE_CHECK(std::fabs(mean[0]) < 0.01 && std::fabs(mean[1]) > 0.9 * farthest && std::fabs(mean[1]) < 1.1 * nearest && reactive == 0);
    // at a metre a frame, alone and with its light shafts: what the flight's own frames keep from the converged picture the history adds little to
    for (const bool shafts : {false, true}) {
        std::vector<float> still;
        double apart[2] = {0, 0};
        if (!fly(0.8f, rn::AaMethod::None, true, still, 1, shafts)) { JAGE_CHECK(false); return; }
        for (std::size_t held = 0; held < 2; ++held) {
            if (!fly(0.8f, held != 0 ? rn::AaMethod::Temporal : rn::AaMethod::None, false, px, 1, shafts) || still.size() != px.size()) { JAGE_CHECK(false); return; }
            for (std::size_t i = 0; i < px.size(); ++i) if (i % 4 != 3) apart[held] += std::fabs(rn::aa_level(static_cast<double>(px[i])) - rn::aa_level(static_cast<double>(still[i]))) / (3.0 * kW * kH);
        }
        std::printf("    a broken deck at 1 m a frame%s: %.3f levels of 255 to the converged one, %.3f without the temporal method, %.2f times\n", shafts ? " with light shafts" : "", apart[1], apart[0], apart[1] / std::max(apart[0], 1e-9));
        JAGE_CHECK(apart[0] > 0.3 && apart[1] < 1.4 * apart[0]);
    }
}

// Bug: before the sky a cloud's motion entered the motion target by its opacity, so the temporal history held the rims of slow clouds
// back by up to three quarters of a pixel. At a metre a frame the picture's rims stand where the converged one's do, Medium's too
JAGE_TEST(cloud_deck, the_rims_of_slow_clouds_do_not_lag_behind) {
    Rig rig;
    if (!rig.open("water-tiers-cloud-lag-test")) return;
    if (!rn::temporal_capable(rig.dev->capabilities())) return;
    constexpr std::uint32_t kW = 320, kH = 200;
    constexpr int kFrames = 64;
    for (const Tier tier : {Tier::High, Tier::Medium}) {
        const auto fly = [&](rn::AaMethod method, bool still, std::vector<double>& levels) {
            e::World w;
            const e::Entity camera = deck_stage(rig, w, 3, -89, 0.6f, false);
            wk::reset_cloud_history(*rig.rnd);
            rig.rnd->reset_history();
            rn::RenderSettings s = settings(kW, kH, tier);
            s.aa_method = method;
            s.aa_sharpness = 0;
            s.light_shafts = false;
            std::vector<float> px;
            for (int k = 0; k < kFrames; ++k) {
                w.get<Transform>(camera)->position.x = kCamera[0] + static_cast<float>(still ? kFrames - 1 : k);
                if (!draw(rig, w, s, px)) return false;
            }
            levels.assign(std::size_t{kW} * kH, 0);
            for (std::size_t i = 0; i < px.size(); ++i) if (i % 4 != 3) levels[i / 4] += rn::aa_level(static_cast<double>(px[i])) / 3;
            return true;
        };
        std::vector<double> still, plain, held;
        JAGE_CHECK(fly(rn::AaMethod::None, true, still) && fly(rn::AaMethod::None, false, plain) && fly(rn::AaMethod::Temporal, false, held));
        if (held.size() != still.size() || plain.size() != still.size()) return;
        // over the pixels where the still picture changes along the flight, the move that brings it nearest to the other, and how far they are apart
        struct Rims { double lag = 0, apart = 0; std::size_t pixels = 0; };
        const auto rims = [&](const std::vector<double>& other) {
            Rims r;
            double along = 0, steep = 0;
            for (std::uint32_t y = 8; y + 8 < kH; ++y)
                for (std::uint32_t x = 8; x + 8 < kW; ++x) {
                    const std::size_t i = std::size_t{y} * kW + x;
                    const double slope = (still[i + 1] - still[i - 1]) / 2, off = other[i] - still[i];
                    if (std::fabs(slope) < 4) continue;
                    along += slope * off;
                    steep += slope * slope;
                    r.apart += std::fabs(off);
                    ++r.pixels;
                }
            r.lag = -along / std::max(steep, 1e-9);
            r.apart /= static_cast<double>(std::max<std::size_t>(r.pixels, 1));
            return r;
        };
        const Rims without = rims(plain), with = rims(held);
        std::printf("    %s: %zu pixels at the rims stand %.3f pixels off and %.2f levels apart under the temporal method, %.3f and %.2f without it\n", tier == Tier::High ? "High" : "Medium", with.pixels, with.lag, with.apart,
                    without.lag, without.apart);
        JAGE_CHECK(with.pixels > 1000 && std::fabs(with.lag) < 0.25);
    }
}

// Bug: a cloud's rim beside a thing before the sky took the nearest march texel's distance, which was the thing's: the motion of a point a few
// metres away. A camera flies a metre a frame along a bar 8 m over it, and the pixels beside the bar move as the clouds 1200 m up do
JAGE_TEST(cloud_deck, a_thing_before_the_sky_lends_the_clouds_beside_it_no_motion) {
    Rig rig;
    if (!rig.open("water-tiers-cloud-bar-test")) return;
    if (!rn::temporal_capable(rig.dev->capabilities())) return;
    auto reader = std::make_unique<rn::test::VelocityReader>(*rig.dev);
    rn::test::VelocityReader* velocity = reader.get();
    rig.rnd->add_feature(std::move(reader));
    constexpr std::uint32_t kW = 320, kH = 200;
    const std::uint32_t dark = unlit(*rig.rnd, "water-tiers/bar", 0.1f, 0.1f, 0.1f);
    for (const Tier tier : {Tier::High, Tier::Medium}) {
        e::World w;
        const e::Entity camera = deck_stage(rig, w, 3, -90, 0.6f, false);
        (void)cube(*rig.rnd, w, {kCamera[0], 11, kCamera[2]}, {400, 0.5f, 0.5f}, 9100201, dark);
        wk::reset_cloud_history(*rig.rnd);
        rig.rnd->reset_history();
        rn::RenderSettings s = settings(kW, kH, tier);
        s.aa_method = rn::AaMethod::Temporal;
        s.light_shafts = false;
        std::vector<float> px;
        for (int k = 0; k < 32; ++k) {
            w.get<Transform>(camera)->position.x = kCamera[0] + static_cast<float>(k);
            JAGE_CHECK(draw(rig, w, s, px));
        }
        const std::vector<float> motion = velocity->pixels();
        if (motion.size() != std::size_t{kW} * kH * 2) { JAGE_CHECK(false); return; }
        const auto fastest = [&](std::uint32_t from, std::uint32_t to) {
            double most = 0;
            for (std::uint32_t off = from; off < to; ++off)
                for (const std::uint32_t y : {kH / 2 - 1 - off, kH / 2 + off})
                    for (std::uint32_t x = 8; x + 8 < kW; ++x) most = std::max(most, std::fabs(static_cast<double>(motion[(std::size_t{y} * kW + x) * 2])));
            return most;
        };
        // the bar reaches 6 pixels to either side of the middle row, the clouds move by 0.15 of one
        const double bar = fastest(0, 3), beside = fastest(8, 16);
        std::printf("    %s: the bar moves by %.2f pixels a frame, the clouds beside it by %.3f at most\n", tier == Tier::High ? "High" : "Medium", bar, beside);
        JAGE_CHECK(bar > 15 && beside > 0.05 && beside < 0.3);
    }
}

// Acceptance (manual 37, "Quality tiers and the sampled sea"): the water takes the Ocean's tier, the Weather's, the settings'; the clouds never the Ocean's
JAGE_TEST(setting, the_ocean_then_the_weather_then_the_profile_choose_the_tier) {
    Rig rig;
    if (!rig.open("water-tiers-setting-test")) return;
    struct Case { Tier settings; wa::OceanTier ocean; wk::WaterWeatherTier weather; Tier water, sky; };
    const Case cases[] = {{Tier::Medium, wa::OceanTier::Auto, wk::WaterWeatherTier::Auto, Tier::Medium, Tier::Medium},
                          {Tier::Medium, wa::OceanTier::Auto, wk::WaterWeatherTier::High, Tier::High, Tier::High},
                          {Tier::Medium, wa::OceanTier::Low, wk::WaterWeatherTier::High, Tier::Low, Tier::High},
                          {Tier::High, wa::OceanTier::Medium, wk::WaterWeatherTier::Auto, Tier::Medium, Tier::High},
                          {Tier::Low, wa::OceanTier::Auto, wk::WaterWeatherTier::Auto, Tier::Low, Tier::Low}};
    for (const Case& c : cases) {
        e::World w;
        const SeaStage st = sea_stage(rig, w, 6, wk::CloudTier::Auto);
        w.get<wa::Ocean>(st.ocean)->tier = c.ocean;
        w.get<wk::Weather>(st.weather)->tier = c.weather;
        std::vector<float> px;
        JAGE_CHECK(draw(rig, w, settings(64, 40, c.settings), px) && draw(rig, w, settings(64, 40, c.settings), px));  // the renderer's first frame with water drew no screen reflection
        const wa::RenderStats ws = wa::render_stats(*rig.rnd);
        const wk::RenderStats ks = wk::render_stats(*rig.rnd);
        std::printf("settings %s, Ocean.tier %u, Weather.tier %u: the water %u (small table %u, reflection %u), the weather %u (layer %d)\n", std::string(rn::water_weather_tier_name(c.settings)).c_str(),
                    static_cast<unsigned>(c.ocean), static_cast<unsigned>(c.weather), static_cast<unsigned>(ws.tier), ws.small_table_size, static_cast<unsigned>(ws.reflection), static_cast<unsigned>(ks.tier),
                    ks.layer_clouds ? 1 : 0);
        JAGE_CHECK(ws.tier == static_cast<std::uint8_t>(c.water) && ks.tier == static_cast<wk::WaterWeatherTier>(c.sky));
        JAGE_CHECK(ws.small_table_size == (c.water == Tier::Low ? 64u : c.water == Tier::Medium ? 128u : 256u) && ws.reflection == static_cast<std::uint8_t>(c.water) - 1u);
        JAGE_CHECK(ks.layer_clouds == (c.sky == Tier::Low));
    }
}

JAGE_TEST(setting, quality_snapshots_override_render_tiers_without_changing_components) {
    rn::QualitySettings quality;
    quality.configure({}, {}, {});
    JAGE_CHECK(quality.set("water.ocean_tier", "auto"));
    JAGE_CHECK(quality.set("weather.tier", "low"));
    JAGE_CHECK(quality.set("weather.clouds", "layer"));
    JAGE_CHECK(quality.active().settings.quality_ocean_tier == 255 && quality.frame_boundary());
    JAGE_CHECK(quality.active().settings.quality_ocean_tier == 0 && quality.active().settings.quality_weather_tier == 1);
    Rig rig;
    if (!rig.open("water-quality-settings-test")) return;
    e::World world;
    const SeaStage stage = sea_stage(rig, world, 6, wk::CloudTier::Volumetric);
    world.get<wa::Ocean>(stage.ocean)->tier = wa::OceanTier::High;
    world.get<wk::Weather>(stage.weather)->tier = wk::WaterWeatherTier::High;
    auto s = settings(64, 40, Tier::Medium);
    const auto render = [&] {
        s.quality_ocean_tier = quality.active().settings.quality_ocean_tier;
        s.quality_weather_tier = quality.active().settings.quality_weather_tier;
        s.quality_clouds = quality.active().settings.quality_clouds;
        std::vector<float> pixels;
        JAGE_CHECK(draw(rig, world, s, pixels) && draw(rig, world, s, pixels));
    };
    render();
    JAGE_CHECK(wa::render_stats(*rig.rnd).tier == static_cast<std::uint8_t>(Tier::Low));
    JAGE_CHECK(wk::render_stats(*rig.rnd).tier == wk::WaterWeatherTier::Low && wk::render_stats(*rig.rnd).layer_clouds);
    JAGE_CHECK(quality.set("water.ocean_tier", "high") && quality.set("weather.tier", "auto") && quality.frame_boundary());
    render();
    JAGE_CHECK(wa::render_stats(*rig.rnd).tier == static_cast<std::uint8_t>(Tier::High));
    JAGE_CHECK(wk::render_stats(*rig.rnd).tier == wk::WaterWeatherTier::Medium && wk::render_stats(*rig.rnd).layer_clouds);
    JAGE_CHECK(world.get_read<wa::Ocean>(stage.ocean)->tier == wa::OceanTier::High);
    JAGE_CHECK(world.get_read<wk::Weather>(stage.weather)->tier == wk::WaterWeatherTier::High);
}

namespace {
// one block of frames, the fog on and off in turn: per pass the median of the fog's frames (ms), the fog the median over neighbouring frames' forward passes
struct PassTimes { double frame = 0, water = 0, prepass = 0, reflection = 0, cascades = 0, transparent = 0, opaque = 0, skybox = 0, clouds = 0, fog = 0, fog_opaque = 0, cpu = 0; };
bool time_block(Rig& rig, e::World& w, const rn::RenderSettings& s, std::uint32_t pairs, PassTimes& out) {
    jage::rhi::Device& dev = *rig.dev;
    jage::rhi::TextureDesc td;
    td.width = s.width;
    td.height = s.height;
    td.format = jage::rhi::Format::RGBA16Float;
    td.usage = jage::rhi::TextureUsage::CopyDest | jage::rhi::TextureUsage::CopySource;
    td.name = "water-tiers-target";
    const jage::rhi::TextureHandle target = dev.create_texture(td);
    rg::Graph graph(dev);
    graph.set_gpu_timing(rg::GpuTiming::On);
    std::vector<std::vector<double>> v(9);
    std::vector<double> fog, fog_opaque, cpu;
    // a frame's times resolve `lag` frames after it; the frame f - lag had the fog when it was even
    const std::uint32_t lag = std::max(1u, dev.frames_in_flight()), warm = 8;
    double last[2] = {-1, -1};
    bool last_fog = false;
    for (std::uint32_t f = 0; f < warm + lag + 2 * pairs; ++f) {
        wk::set_fog(*rig.rnd, f % 2 == 0);
        dev.begin_frame();
        graph.begin();
        const rg::TextureId id = graph.import_texture(target, jage::rhi::ResourceState::Common, "water-tiers-target");
        const auto start = jage::platform::monotonic_ns();
        rig.rnd->render(w, graph, id, s);
        if (f >= warm && f % 2 == 0) cpu.push_back(static_cast<double>(jage::platform::monotonic_ns() - start) / 1e6);
        graph.export_resource(id, jage::rhi::ResourceState::Common);
        if (!graph.compile()) { dev.end_frame(); break; }
        graph.execute();
        dev.end_frame();
        if (f < warm + lag) continue;
        double t[9] = {0, 0, 0, 0, 0, 0, 0, 0, 0};
        for (const rg::PassStats& p : graph.frame_data().passes) {
            const double ms = static_cast<double>(p.gpu_ns) / 1e6;
            t[0] += ms;
            if (p.name.starts_with("water-")) t[1] += ms;
            if (p.name.starts_with("water-depth")) t[2] += ms;
            if (p.name == "water-reflection") t[3] += ms;
            if (p.name.starts_with("water-") && !p.name.starts_with("water-depth") && p.name != "water-reflection") t[4] += ms;
            if (p.name == "forward-transparent") t[5] += ms;
            if (p.name == "forward-opaque") t[6] += ms;
            if (p.name == "skybox") t[7] += ms;
            if (p.name.starts_with("weather-clouds")) t[8] += ms;
        }
        if (t[0] <= 0) { last[0] = -1; continue; }
        const bool with_fog = (f - lag) % 2 == 0;
        const double forward = t[5] + t[6] + t[7];
        if (with_fog) for (int k = 0; k < 9; ++k) v[static_cast<std::size_t>(k)].push_back(t[k]);
        if (last[0] >= 0 && last_fog != with_fog) {
            fog.push_back(with_fog ? forward - last[0] : last[0] - forward);
            fog_opaque.push_back(with_fog ? t[6] - last[1] : last[1] - t[6]);
        }
        last[0] = forward;
        last[1] = t[6];
        last_fog = with_fog;
    }
    wk::set_fog(*rig.rnd, true);
    dev.wait_idle();
    graph.release();
    dev.destroy(target);
    auto median = [](std::vector<double> x) { if (x.empty()) return 0.0; std::nth_element(x.begin(), x.begin() + static_cast<std::ptrdiff_t>(x.size() / 2), x.end()); return x[x.size() / 2]; };
    out = {median(v[0]), median(v[1]), median(v[2]), median(v[3]), median(v[4]), median(v[5]), median(v[6]), median(v[7]), median(v[8]), median(fog), median(fog_opaque), median(cpu)};
    return !v[0].empty() && !fog.empty();
}
}  // namespace

// Acceptance (manual 37, "Cost per tier"): the passes per tier at 1280 x 800; three rounds with Low within the budget by processor name, one short round where none judges
JAGE_TEST(cost, the_tiers_cost_within_their_budget) {
    Rig rig;
    if (!rig.open("water-tiers-cost-test")) return;
    const std::string cpu = jage::platform::processor_name();
    const double machine = cpu == "Apple M5 Max" || cpu == "Apple M5 Pro" ? kLowBudgetM5 : cpu == "Apple M1 Max" ? kLowBudgetM1 : 0.0;
    const double budget = jage::test::timing_asserted() ? machine : 0.0;  // the sanitizer presets report timing, never assert it
    // no budget: one round of two pairs still renders every variant and resolves its passes
    const int rounds = budget > 0 ? 3 : 1;
    const std::uint32_t pairs = budget > 0 ? 40 : 2;
    // Low draws with the scene clipmap's tier of the low preset
    rn::SceneClipmapTier low_clipmap = rn::SceneClipmapTier::High;
    const jage::core::json::Value low_preset = rn::quality_preset("low");
    const jage::core::json::Value* low_key = low_preset.find("scene_clipmap");
    JAGE_CHECK(low_key != nullptr && low_key->type() == jage::core::json::Type::String && rn::parse_scene_clipmap_tier(low_key->as_string(), low_clipmap));
    e::World w;
    const SeaStage st = sea_stage(rig, w, 6, wk::CloudTier::Auto);
    struct Variant { Tier tier; bool screen; wk::CloudTier clouds; const char* name; };
    const Variant variants[] = {{Tier::Low, true, wk::CloudTier::Auto, "low"}, {Tier::Low, true, wk::CloudTier::Volumetric, "low, volumetric clouds"},
                                {Tier::Medium, true, wk::CloudTier::Auto, "medium"}, {Tier::Medium, false, wk::CloudTier::Auto, "medium, no screen reflection"},
                                {Tier::High, true, wk::CloudTier::Auto, "high"}, {Tier::High, false, wk::CloudTier::Auto, "high, no screen reflection"}};
    constexpr std::size_t kVariants = std::size(variants);
    std::vector<PassTimes> runs[kVariants];
    std::vector<double> low_total;
    // the least of the rounds' totals for Low's water, fog and clouds
    const auto measure_rounds = [&] {
        for (std::vector<PassTimes>& r : runs) r.clear();
        low_total.clear();
        for (int round = 0; round < rounds; ++round) {
            for (std::size_t i = 0; i < kVariants; ++i) {
                const Variant& v = variants[i];
                wa::set_screen_reflection(*rig.rnd, v.screen);
                w.get<wk::Weather>(st.weather)->cloud_tier = v.clouds;
                rn::RenderSettings s = settings(1280, 800, v.tier);
                s.msaa = 4;
                s.dynamic_gi = true;
                if (v.tier == Tier::Low) s.scene_clipmap = low_clipmap;
                // a block times one clipmap tier: the switch's rebuild settles first
                std::uint32_t settle_frames = 0;
                std::string settle_error;
                const bool settled = rn::settle_clipmap(*rig.rnd, w, s, 900, settle_frames, settle_error);
                std::printf("round %d, %-28s the clipmap settled in %u frames%s%s\n", round + 1, v.name, settle_frames, settled ? "" : ", NOT SETTLED: ", settle_error.c_str());
                JAGE_CHECK(settled);
                PassTimes t;
                JAGE_CHECK(time_block(rig, w, s, pairs, t));
                runs[i].push_back(t);
                std::printf("round %d, %-28s frame %.3f ms: water %.3f (pre-pass %.3f, reflection %.3f, cascades %.3f), transparent %.3f, opaque %.3f, sky %.3f, clouds %.3f, the fog %.4f (opaque %.4f)\n", round + 1, v.name,
                            t.frame, t.water, t.prepass, t.reflection, t.cascades, t.transparent, t.opaque, t.skybox, t.clouds, t.fog, t.fog_opaque);
            }
            const PassTimes& low = runs[0].back();
            low_total.push_back(low.water + low.transparent + low.skybox + low.clouds + std::max(0.0, low.fog_opaque));
            std::printf("round %d, Low's water, fog and clouds %.3f ms\n", round + 1, low_total.back());
        }
        wa::set_screen_reflection(*rig.rnd, true);
        return *std::min_element(low_total.begin(), low_total.end());
    };
    // the budget on the two machines measured; a miss runs all the rounds again
    if (machine > 0) jage::test::timing_bound("water.cost Low's water, fog and clouds", jage::test::Bound::AtMost, machine, "ms (the least of the rounds)", measure_rounds);
    else (void)measure_rounds();
    std::printf("%s: the least of %d rounds of Low's water, fog and clouds %.3f ms (its budget %.2f ms, none on other machines)\n", cpu.c_str(), rounds, *std::min_element(low_total.begin(), low_total.end()), machine);
    // the medians of the rounds per tier
    auto median = [](std::vector<double> x) { std::nth_element(x.begin(), x.begin() + static_cast<std::ptrdiff_t>(x.size() / 2), x.end()); return x[x.size() / 2]; };
    auto of = [&](std::size_t i, double PassTimes::*f) { std::vector<double> x; for (const PassTimes& t : runs[i]) x.push_back(t.*f); return median(x); };
    for (const std::size_t i : {std::size_t{0}, std::size_t{2}, std::size_t{4}}) {
        std::printf("%-6s medians: frame %.3f ms, water %.3f (pre-pass %.3f, reflection %.3f, cascades %.3f), transparent %.3f, sky %.3f, clouds %.3f, the fog %.4f\n", variants[i].name, of(i, &PassTimes::frame),
                    of(i, &PassTimes::water), of(i, &PassTimes::prepass), of(i, &PassTimes::reflection), of(i, &PassTimes::cascades), of(i, &PassTimes::transparent), of(i, &PassTimes::skybox),
                    of(i, &PassTimes::clouds), of(i, &PassTimes::fog));
        if (i > 0) std::printf("%-6s without the screen's reflection: water %.3f ms (pre-pass %.3f) and transparent %.3f ms\n", variants[i].name, of(i + 1, &PassTimes::water), of(i + 1, &PassTimes::prepass),
                               of(i + 1, &PassTimes::transparent));
    }
    std::printf("low, volumetric clouds at quarter resolution: clouds %.3f ms, sky %.3f ms, against the layer's sky %.3f ms\n", of(1, &PassTimes::clouds), of(1, &PassTimes::skybox), of(0, &PassTimes::skybox));
}

// The far sea of frames that follow each other takes no colour for a single frame: over 240 frames of a rising and turning camera while
// the haze, the fog layer and the hour change, no frame's strip of sea under the horizon leaves the frames before and after it
JAGE_TEST(fog, the_far_sea_shows_no_single_frame_spike) {
    Rig rig;
    if (!rig.open("water-tiers-far-sea")) return;
    constexpr std::uint32_t kW = 160, kH = 90, kFrames = 240;
    for (const bool lake : {false, true}) for (const Tier tier : {Tier::Low, Tier::High}) {
        e::World w;
        const SeaStage st = sea_stage(rig, w, 0, wk::CloudTier::Layer, false);
        w.get<wa::Ocean>(st.ocean)->surf_height = 1;
        w.destroy(st.tower);
        if (lake) {
            w.destroy(st.ocean);
            const e::Entity l = w.create<Transform, wa::Water>();
            w.get<Transform>(l)->position = {kCamera[0], -1, kCamera[2]};
            w.get<wa::Water>(l)->size = {20000, 2, 20000};
            w.get<wa::Water>(l)->surf_height = 1;
        }
        std::vector<double> strip;
        std::vector<float> px;
        for (std::uint32_t k = 0; k < kFrames; ++k) {
            const float t = static_cast<float>(k) / 60;
            wk::Weather& we = *w.get<wk::Weather>(st.weather);
            we.fog_density = 0.0002f + 0.0002f * std::sin(1.3f * t) * std::sin(1.3f * t);
            we.fog_layer_density = 0.0009f * (1 + std::sin(2.1f * t));
            const float yaw = 0.2f * std::sin(0.7f * t);
            w.get<Transform>(st.camera)->position.y = kCamera[1] + 6 * t * t;
            w.get<Transform>(st.camera)->rotation = {0, std::sin(yaw), 0, std::cos(yaw)};
            w.advance_tick();
            rn::RenderSettings s = settings(kW, kH, tier);
            s.time_seconds = 100 + static_cast<double>(t);
            s.environment_amortised = true;
            if (!draw(rig, w, s, px) || px.size() != std::size_t{kW} * kH * 4) { JAGE_CHECK(false); return; }
            // the sea under the horizon: the camera looks level, so rows 47 to 51 are 0.8 to 4 degrees down
            double sum = 0;
            for (std::uint32_t y = 46; y < 52; ++y)
                for (std::uint32_t x = 0; x < kW; ++x) { const float* c = &px[(std::size_t{y} * kW + x) * 4]; sum += 0.2126 * static_cast<double>(c[0]) + 0.7152 * static_cast<double>(c[1]) + 0.0722 * static_cast<double>(c[2]); }
            strip.push_back(sum);
        }
        double spike = 0, step = 0;
        std::uint32_t at = 0;
        for (std::uint32_t k = 2; k + 1 < kFrames; ++k) {
            const double middle = std::max(std::min(strip[k - 1], strip[k + 1]), std::min(std::max(strip[k - 1], strip[k + 1]), strip[k])), out = std::fabs(strip[k] - middle) / middle;
            if (out > spike) { spike = out; at = k; }
            step = std::max(step, std::fabs(strip[k] - strip[k - 1]) / strip[k - 1]);
        }
        std::printf("    %s, %s: a frame leaves its neighbours by at most %.4f of its light (frame %u), the widest step is %.4f\n", lake ? "a lake" : "the ocean", std::string(rn::water_weather_tier_name(tier)).c_str(), spike, at, step);
        JAGE_CHECK(spike < 0.02);
    }
}

JAGE_TEST(reflection, water_receives_cell_bounce_at_low_and_full_detail) {
    Rig rig;
    if (!rig.open("jage-water-bounce")) return;
    if (!rn::feature_refusal(rig.dev->capabilities(), "gi.bounce").empty()) return;
    e::World w;
    (void)sea_stage(rig, w, 75, wk::CloudTier::Layer, false);
    rn::GpuMaterial m;
    m.sampler = rig.rnd->textures().sampler();
    m.emission_color[0] = 50;
    const auto red = rig.rnd->materials().add("jage/water-source", m, "Lit", false, false);
    (void)cube(*rig.rnd, w, {kCamera[0] + 2, 1, kCamera[2]}, {0.25f, 4, 5}, 9100009, red);
    for (const Tier tier : {Tier::Low, Tier::High}) {
        rn::RenderSettings s = settings(160, 90, tier);
        s.dynamic_gi = true;
        s.scene_clipmap = rn::SceneClipmapTier::Low;
        s.debug_view = 45;
        double result[2]{};
        for (unsigned k = 0; k < 2; ++k) {
            s.gi_bounce = k == 0 ? rn::GiBounce::Off : rn::GiBounce::Pixel;
            std::uint32_t frames = 0;
            std::string error;
            JAGE_CHECK(rn::settle_clipmap(*rig.rnd, w, s, 1800, frames, error));
            std::vector<float> px;
            if (!draw(rig, w, s, px)) { JAGE_CHECK(false); return; }
            for (unsigned y = 35; y < 55; ++y)
                for (unsigned x = 70; x < 90; ++x) result[k] += static_cast<double>(px[(160 * y + x) * 4]) / 400;
        }
        std::printf("    water bounce %.6f off %.6f\n", result[1], result[0]);
        JAGE_CHECK(result[1] > result[0] + 0.01);
    }
}

// Bug: a thin post over open water drew columns of dark specks: the reflected cone read the sky's dark ground below the horizon
JAGE_TEST(reflection, thin_objects_over_open_water_reflect_without_black_specks) {
    Rig rig;
    if (!rig.open("water-tiers-specks-test")) return;
    wa::link_water_components();
    rn::link_renderer_components();
    constexpr std::uint32_t kW = 960, kH = 540;
    // allows for the luminance step between the horizon's sky and the fallback environment 14 degrees up
    constexpr double kDarkBound = 0.035;
    for (const Tier tier : {Tier::Medium, Tier::High}) for (const float bright : {1.0f, 2.0f}) {
        e::World w;
        const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 17.0, wk::WeatherPreset::Custom, wk::CloudTier::Layer);
        std::vector<e::Entity> drop;
        {
            e::Query q(w, e::QueryDesc{{e::type_id<rn::MeshRenderer>()}, {}, {}, {}, false});
            for (e::ChunkView& v : q.chunks()) for (std::uint32_t i = 0; i < v.count; ++i) drop.push_back(v.entities()[i]);
        }
        for (const e::Entity x : drop) w.destroy(x);
        wk::Sky& sky = *w.get<wk::Sky>(st.sky);
        sky.sun_azimuth = 120;
        sky.sun_peak_elevation = 40;
        sky.exposure_ev100 = 11.6f;
        wk::Weather& we = *w.get<wk::Weather>(st.weather);
        we.preset = wk::WeatherPreset::Custom;
        we.cloud_coverage = 0.35f;
        we.cloud_density = 0.5f;
        we.fog_density = 0.0004f;
        we.wind_speed = 6;
        we.wind_direction = 40;
        const float half = static_cast<float>(3.0 * kPi / 360.0);
        w.get<Transform>(st.camera)->position = {0, 3.0f, 0};
        w.get<Transform>(st.camera)->rotation = {std::sin(-half), 0, 0, std::cos(half)};
        rn::Camera& cam = *w.get<rn::Camera>(st.camera);
        cam.fov = 40;
        cam.near_plane = 0.3f;
        cam.far_plane = 8000;
        cam.ev100 = 11.6f;
        const e::Entity oe = w.create<Transform, wa::Ocean>();
        w.get<Transform>(oe)->position = {0, -500.0f, 0};
        w.get<wa::Ocean>(oe)->preset = wa::OceanPreset::Calm;
        w.get<wa::Ocean>(oe)->weather = wa::WeatherLink::Manual;
        const e::Entity lake = w.create<Transform, wa::Water>();
        w.get<Transform>(lake)->position = {0, -1, -200};
        wa::Water& wt = *w.get<wa::Water>(lake);
        wt.size = {600, 2, 600};
        wt.detail = 1;
        wt.roughness = 0.03f;
        wt.deep_color = {0.10f, 0.14f, 0.18f, 1.0f};
        // thin vertical post (0.18 m wide, 6 m tall, 45 m ahead -> ~2.5 px wide) standing in open water
        const std::uint32_t post_mat = unlit(*rig.rnd, bright > 1.5f ? "water-tiers/thin-post-bright" : "water-tiers/thin-post", 0.035f * bright, 0.034f * bright, 0.032f * bright);
        const e::Entity post = cube(*rig.rnd, w, {0.0f, 3.0f, -45.0f}, {0.18f, 6.0f, 0.18f}, 9500001, post_mat);
        rn::RenderSettings s = settings(kW, kH, tier);
        s.msaa = 4;
        s.post = false;
        const auto lum_of = [](const float* c) { return 0.2126 * static_cast<double>(c[0]) + 0.7152 * static_cast<double>(c[1]) + 0.0722 * static_cast<double>(c[2]); };
        // direct post and above-horizon sky luminance without water
        w.set_enabled(lake, false);
        std::vector<float> opaque_px;
        JAGE_CHECK(draw(rig, w, s, opaque_px) && draw(rig, w, s, opaque_px));
        const double sky_above = lum_of(&opaque_px[(std::size_t{kH / 4} * kW + 100) * 4]);
        double post_lum = 0;
        for (std::uint32_t y = kH / 2 - 40; y < kH / 2 + 10; ++y) post_lum = std::max(post_lum, lum_of(&opaque_px[(std::size_t{y} * kW + kW / 2) * 4]));
        // the water without the post, its mirror of the clouds included, and with it
        w.set_enabled(lake, true);
        w.set_enabled(post, false);
        std::vector<float> miss_px, hit_px, plain, ref;
        std::uint32_t tw = 0, th = 0;
        JAGE_CHECK(draw(rig, w, s, miss_px) && draw(rig, w, s, miss_px) && draw(rig, w, s, miss_px) && wa::read_reflection(*rig.rnd, plain, tw, th));
        w.set_enabled(post, true);
        JAGE_CHECK(draw(rig, w, s, hit_px) && draw(rig, w, s, hit_px) && draw(rig, w, s, hit_px));
        JAGE_CHECK(wa::read_reflection(*rig.rnd, ref, tw, th) && ref.size() == plain.size());
        const std::uint32_t span = tier == Tier::Medium ? 2u : 1u;
        // the bright post outshines the sky behind it, so its mirror never darkens the water; the plain one stands before brighter cloud and may
        std::size_t hits = 0, dark_px = 0, dark_ref = 0, bright_ref = 0;
        double worst_drop = 0, worst_rise = 0, min_ref_lum = 1e30, max_ref_lum = 0;
        for (std::uint32_t y = kH / 2 + 25; y + 10 < kH; ++y) {
            for (std::uint32_t x = kW / 2 - 25; x <= kW / 2 + 25; ++x) {
                const float* c = &hit_px[(std::size_t{y} * kW + x) * 4];
                const float* m = &miss_px[(std::size_t{y} * kW + x) * 4];
                const float* t = &ref[(std::size_t{y / span} * tw + x / span) * 4];
                const float* bare = &plain[(std::size_t{y / span} * tw + x / span) * 4];
                const double lc = lum_of(c), lm = lum_of(m);
                const double floor_lum = std::min(lm, post_lum);
                worst_drop = std::max(worst_drop, floor_lum - lc);
                worst_rise = std::max(worst_rise, lc - lm);
                if (lc < floor_lum - kDarkBound) ++dark_px;
                if (t[3] > 0.05f && !std::equal(t, t + 4, bare)) {
                    ++hits;
                    const double rlum = lum_of(t) / static_cast<double>(t[3]);
                    min_ref_lum = std::min(min_ref_lum, rlum);
                    max_ref_lum = std::max(max_ref_lum, rlum);
                    const double behind = bare[3] > 0.05f ? lum_of(bare) / static_cast<double>(bare[3]) : sky_above;
                    if (rlum < std::min(post_lum, behind) * 0.9) ++dark_ref;
                    if (rlum > std::max(post_lum, behind) * 1.05) ++bright_ref;
                }
            }
        }
        std::printf("%s: post %.3f, sky %.3f, %zu hit pixels, %zu dark water pixels (worst drop %.4f, bound %.3f; the mirror lightens the water by %.4f), %zu dark and %zu bright reflection texels (%.4f to %.4f)\n",
                    std::string(rn::water_weather_tier_name(tier)).c_str(), post_lum, sky_above, hits, dark_px, worst_drop, kDarkBound, worst_rise, dark_ref, bright_ref, min_ref_lum, max_ref_lum);
        JAGE_CHECK(hits > 50 && (bright < 1.5f || dark_px == 0) && dark_ref == 0 && bright_ref == 0);
    }
}

// Bug: at four samples the sea was missing along everything opaque before it: a pixel's one depth is the edge's, so the water beside the
// edge took itself for a waterline and the ground behind it showed. Around the objects no pixel may be brighter than the water alone
JAGE_TEST(edge, water_behind_an_opaque_edge_hides_the_ground_at_four_samples) {
    Rig rig;
    if (!rig.open("water-tiers-edge-test")) return;
    constexpr std::uint32_t kW = 320, kH = 200;
    // over the water alone: a fixed part for the dark sea and a share for the bright lake
    constexpr double kBound = 0.02, kShare = 0.05;
    struct Case { const char* name; bool lake; float bed; };
    struct View { const char* name; std::uint32_t msaa; float aside; rn::AaMethod aa; int frames; };
    const Case cases[] = {{"the open sea", false, -30}, {"a clear lake", true, -2.5f}};
    // the third a third of a pixel aside at the objects; the temporal one over whole turns of its jitter, so both pictures end on one phase
    const View views[] = {{"one sample", 1, 0, rn::AaMethod::None, 2}, {"four samples", 4, 0, rn::AaMethod::None, 2}, {"four samples, the camera aside", 4, 0.022f, rn::AaMethod::None, 2}, {"temporal", 1, 0, rn::AaMethod::Temporal, 16}};
    for (const Case& c : cases) for (const Tier tier : {Tier::Low, Tier::High}) {
        e::World w;
        const SeaStage st = sea_stage(rig, w, 20, wk::CloudTier::Layer, false);
        w.destroy(st.tower);
        const float x0 = kCamera[0], z0 = kCamera[2] - 12;
        // over the highest waves and under the horizon
        w.get<Transform>(st.camera)->position.y = 9;
        if (c.lake) {
            w.destroy(st.ocean);
            const e::Entity l = w.create<Transform, wa::Water>();
            w.get<Transform>(l)->position = {x0, -1, kCamera[2]};
            w.get<wa::Water>(l)->size = {4000, 2, 4000};
            w.get<wa::Water>(l)->clarity = 6;
        }
        (void)cube(*rig.rnd, w, {x0, c.bed - 0.5f, kCamera[2]}, {8000, 1, 8000}, 9700001, unlit(*rig.rnd, "water-tiers/bright-bed", 3.0f, 2.8f, 2.4f));
        // a leaning post, a rope thinner than a pixel and slats whose gaps are narrower than one, all below the horizon
        const std::uint32_t dark = unlit(*rig.rnd, "water-tiers/dark-edge", 0.01f, 0.01f, 0.01f);
        std::vector<e::Entity> things;
        const auto lean = [&](e::Entity x, float degrees) { const float h = static_cast<float>(static_cast<double>(degrees) * kPi / 360.0); w.get<Transform>(x)->rotation = {0, 0, std::sin(h), std::cos(h)}; };
        things.push_back(cube(*rig.rnd, w, {x0 - 3, 5, z0}, {0.6f, 2.6f, 0.6f}, 9700003, dark));
        lean(things.back(), 9);
        things.push_back(cube(*rig.rnd, w, {x0, 5, z0}, {0.03f, 3.4f, 0.03f}, 9700005, dark));
        lean(things.back(), 62);
        for (std::uint32_t k = 0; k < 24; ++k) {
            things.push_back(cube(*rig.rnd, w, {x0 + 2.5f + 0.0665f * static_cast<float>(k), 5, z0}, {0.045f, 2.2f, 0.045f}, 9700007 + std::uint64_t{k} * 2, dark));
            lean(things.back(), 2);
        }
        // the pixels the objects change at one sample, and two beside them
        std::vector<char> around(std::size_t{kW} * kH, 0);
        for (const View& v : views) {
            w.get<Transform>(st.camera)->position.x = x0 + v.aside;
            rn::RenderSettings s = settings(kW, kH, tier);
            s.msaa = v.msaa;
            s.aa_method = v.aa;
            const auto picture = [&](bool shown, std::vector<float>& px) {
                for (const e::Entity x : things) w.set_enabled(x, shown);
                for (int k = 0; k < v.frames; ++k) if (!draw(rig, w, s, px)) return false;
                return true;
            };
            std::vector<float> alone, with;
            JAGE_CHECK(picture(false, alone) && picture(true, with));
            if (alone.size() != std::size_t{kW} * kH * 4 || with.size() != alone.size()) return;
            const auto lum = [](const std::vector<float>& px, std::size_t i) { return 0.2126 * static_cast<double>(px[i * 4]) + 0.7152 * static_cast<double>(px[i * 4 + 1]) + 0.0722 * static_cast<double>(px[i * 4 + 2]); };
            std::size_t changed = 0, bright = 0;
            double worst = 0;
            for (std::uint32_t y = kH / 4; y < kH; ++y) for (std::uint32_t x = 0; x < kW; ++x) {
                const std::size_t i = std::size_t{y} * kW + x;
                // the sea can be as dark as the objects: they differ in colour
                float apart = 0;
                for (std::size_t k = 0; k < 3; ++k) apart = std::max(apart, std::fabs(with[i * 4 + k] - alone[i * 4 + k]));
                if (apart > 0.005f) {
                    ++changed;
                    if (&v == views) for (std::uint32_t b = y - 2; b <= std::min(y + 2, kH - 1); ++b) for (std::uint32_t a = x < 2 ? 0 : x - 2; a <= std::min(x + 2, kW - 1); ++a) around[std::size_t{b} * kW + a] = 1;
                }
            }
            for (std::size_t i = 0; i < around.size(); ++i) if (around[i] != 0) {
                const double water = lum(alone, i), rise = lum(with, i) - water;
                bright += rise > kBound + kShare * water ? 1 : 0;
                worst = std::max(worst, rise);
            }
            std::printf("%s, %s, %s: the objects change %zu pixels, around them %zu are brighter than the water alone (worst %.4f, bound %.2f and %.2f of the water)\n", c.name, std::string(rn::water_weather_tier_name(tier)).c_str(), v.name,
                        changed, bright, worst, kBound, kShare);
            JAGE_CHECK(changed > 500 && bright == 0);
        }
    }
}

namespace {
// A lake at y = 0 under an overcast sky, still but for a tenth of the wind's ripples, on a dark bed 2 m down, seen from 1.9 m up along -z;
// 960 x 540 at 32.2 degrees: a pixel spans the angle of one of 1920 x 1080 at 60
constexpr std::uint32_t kLakeW = 960, kLakeH = 540;
constexpr double kLakeEye = 1.9, kLakeFov = 32.2, kLakeDark = 0.03;
e::Entity still_lake(Rig& rig, e::World& w, double pitch, double eye = kLakeEye, double fov = kLakeFov, wk::StageEntities* stage = nullptr) {
    const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 13, wk::WeatherPreset::Overcast, wk::CloudTier::Layer);
    std::vector<e::Entity> drop;
    {
        e::Query q(w, e::QueryDesc{{e::type_id<rn::MeshRenderer>()}, {}, {}, {}, false});
        for (e::ChunkView& v : q.chunks()) for (std::uint32_t i = 0; i < v.count; ++i) drop.push_back(v.entities()[i]);
    }
    for (const e::Entity x : drop) w.destroy(x);
    if (stage != nullptr) *stage = st;
    const float half = static_cast<float>(pitch * kPi / 360.0);
    w.get<Transform>(st.camera)->position = {0, static_cast<float>(eye), 0};
    w.get<Transform>(st.camera)->rotation = {std::sin(-half), 0, 0, std::cos(half)};
    w.get<rn::Camera>(st.camera)->fov = static_cast<float>(fov);
    w.get<rn::Camera>(st.camera)->far_plane = 4000;
    const e::Entity oe = w.create<Transform, wa::Ocean>();
    w.get<Transform>(oe)->position = {0, -500, 0};
    w.get<wa::Ocean>(oe)->preset = wa::OceanPreset::Calm;
    w.get<wa::Ocean>(oe)->weather = wa::WeatherLink::Manual;
    const e::Entity lake = w.create<Transform, wa::Water>();
    w.get<Transform>(lake)->position = {0, -1, 0};
    wa::Water& wt = *w.get<wa::Water>(lake);
    wt.size = {600, 2, 600};
    wt.roughness = 0.02f;
    wt.ripple_strength = 0.1f;
    wt.foam = 0;
    (void)cube(*rig.rnd, w, {0, -2.25f, 0}, {600, 0.5f, 600}, 9600001, unlit(*rig.rnd, "water-tiers/bed", 0.05f, 0.05f, 0.05f));
    return lake;
}
std::uint32_t lake_dark(Rig& rig) { return unlit(*rig.rnd, "water-tiers/lake-dark", static_cast<float>(kLakeDark), static_cast<float>(kLakeDark), static_cast<float>(kLakeDark)); }

// The same water over the same black object, with the sky, black and the screen as its reflection.
struct Mirrored { double least = 0, at = 0; std::uint32_t rows = 0; double sides = 0; };  // sides: over the columns 20 to 50 from both sides
Mirrored mirrored(Rig& rig, e::World& w, Tier tier, double pitch, std::uint32_t half, double far_m, double near_m, double eye = kLakeEye) {
    auto s = settings(kLakeW, kLakeH, tier);
    s.effects.fog = false;
    s.scene_clipmap = rn::SceneClipmapTier::Off;
    const auto env = w.create<rn::Environment>();
    const auto frame = [&](float intensity, std::vector<float>& px) {
        w.get<rn::Environment>(env)->reflection_intensity = intensity;
        return draw(rig, w, s, px) && px.size() == std::size_t{kLakeW} * kLakeH * 4;
    };
    std::vector<float> sky, black, mirror, front;
    wa::set_screen_reflection(*rig.rnd, false);
    const bool controls = frame(1, sky) && frame(1, sky) && frame(1, sky) && frame(0, black);
    wa::set_screen_reflection(*rig.rnd, true);
    std::uint32_t fw = 0, fh = 0;
    if (!controls || !frame(1, mirror) || !frame(1, mirror) || !frame(1, mirror) ||
        !wa::read_front_depth(*rig.rnd, front, fw, fh) || fw != kLakeW || fh != kLakeH || front.size() != std::size_t{kLakeW} * kLakeH) return {};

    const double focal = kLakeH / 2.0 / std::tan(kLakeFov * kPi / 360.0);
    Mirrored m{1e9, 0, 0};
    double side_taken = 0, side_available = 0;
    for (std::uint32_t y = 0; y < kLakeH; ++y) {
        const double down = pitch * kPi / 180.0 + std::atan((y + 0.5 - kLakeH / 2.0) / focal);
        const double metres = down > 0 ? eye / std::tan(down) : 1e9;
        if (metres > far_m || metres < near_m) continue;
        // Fresnel and the shore fade multiply both differences by the same amount, even in the first row.
        double taken = 0, available = 0;
        std::uint32_t wet = 0;
        for (std::uint32_t x = kLakeW / 2 - half; x < kLakeW / 2 + half; ++x) {
            const std::size_t i = std::size_t{y} * kLakeW + x;
            if (!(front[i] > 0 && front[i] < 1e29f)) continue;
            for (std::size_t c = i * 4; c < i * 4 + 3; ++c) {
                taken += static_cast<double>(sky[c]) - static_cast<double>(mirror[c]);
                available += static_cast<double>(sky[c]) - static_cast<double>(black[c]);
            }
            ++wet;
        }
        for (std::uint32_t k = 20; k < 50; ++k)
            for (const std::uint32_t x : {k, kLakeW - 1 - k})
                for (std::size_t c = (std::size_t{y} * kLakeW + x) * 4, end = c + 3; c < end; ++c) {
                    side_taken += static_cast<double>(sky[c]) - static_cast<double>(mirror[c]);
                    side_available += static_cast<double>(sky[c]) - static_cast<double>(black[c]);
                }
        if (wet * 4 < 2 * half || !(available > 1e-6 * wet) || !std::isfinite(available) || !std::isfinite(taken)) {
            std::printf("    row %u at %.3f m: %u water pixels, sky minus black %.6f, sky minus mirror %.6f\n", y, metres, wet, available, taken);
            return {0, metres, m.rows};
        }
        const double share = taken / available;
        if (m.rows == 0)
            std::printf("    row %u at %.3f m: sky minus black %.6f, sky minus mirror %.6f, share %.4f\n", y, metres, available / wet, taken / wet, share);
        ++m.rows;
        if (share < m.least) { m.least = share; m.at = metres; }
    }
    m.sides = side_available > 0 ? side_taken / side_available : 0;
    return m;
}

}  // namespace

JAGE_TEST(reflection, a_still_lake_mirrors_what_stands_in_it_down_to_its_foot) {
    Rig rig;
    if (!rig.open("water-tiers-foot-test")) return;
    wa::link_water_components();
    rn::link_renderer_components();
    constexpr double kPitch = 5.7;
    for (const Tier tier : {Tier::Medium, Tier::High}) {
        for (const bool plant : {false, true}) {
            e::World w;
            (void)still_lake(rig, w, kPitch);
            const auto black = unlit(*rig.rnd, "water-tiers/black", 0, 0, 0);
            (void)cube(*rig.rnd, w, {0, 0.5f, -16.5f}, {8, 5, 3}, 9600003, black);
            if (plant) {
                (void)cube(*rig.rnd, w, {0, -0.6f, -14}, {0.05f, 2.8f, 0.05f}, 9600005, black);
                for (int i = 0; i < 6; ++i)
                    (void)cube(*rig.rnd, w, {-0.27f + 0.1f * static_cast<float>(i), 0.13f + 0.08f * static_cast<float>(i), -14}, {0.15f, 0.03f, 0.15f}, 9600007 + 2 * static_cast<std::uint64_t>(i), black);
            }
            const Mirrored m = mirrored(rig, w, tier, kPitch, plant ? 1u : 120u, plant ? 13.975 : 15, 8);
            std::printf("%s, %s: %u rows of water down to 8 m ahead mirror at least %.3f of it, the least %.2f m ahead\n", std::string(rn::water_weather_tier_name(tier)).c_str(), plant ? "a plant before a box" : "a box", m.rows, m.least, m.at);
            JAGE_CHECK(m.rows > 40 && m.least > 0.9);
        }
    }
}

// The first row at a quay, seen through a long lens with no shore foam.
JAGE_TEST(reflection, the_foot_of_a_distant_quay_has_no_bright_row) {
    Rig rig;
    if (!rig.open("water-tiers-quay-test")) return;
    wa::link_water_components();
    rn::link_renderer_components();
    constexpr double eye = 32, fov = 12;
    for (const float distance : {140.0f, 240.0f}) {
        e::World w;
        const double pitch = std::atan(eye / static_cast<double>(distance)) * 180.0 / kPi;
        const e::Entity lake = still_lake(rig, w, pitch, eye, fov);
        w.get<wa::Water>(lake)->ripple_strength = 0;
        (void)cube(*rig.rnd, w, {0, 4, -distance - 1}, {120, 12, 2}, 9600003, lake_dark(rig));
        rn::RenderSettings s = settings(kLakeW, kLakeH, Tier::High);
        s.aa_method = rn::AaMethod::Temporal;
        std::vector<float> px, hits;
        for (int k = 0; k < 16; ++k) if (!draw(rig, w, s, px)) { JAGE_CHECK(false); return; }
        std::uint32_t width = 0, height = 0;
        JAGE_CHECK(wa::read_reflection(*rig.rnd, hits, width, height) && width == kLakeW && height == kLakeH);
        if (hits.size() != std::size_t{kLakeW} * kLakeH * 4 || px.size() != hits.size()) { JAGE_CHECK(false); return; }
        const auto light = [&](std::size_t i) { return 0.2126 * static_cast<double>(px[i]) + 0.7152 * static_cast<double>(px[i + 1]) + 0.0722 * static_cast<double>(px[i + 2]); };
        std::uint32_t bright = 0;
        double least = 1;
        for (std::uint32_t x = 35; x < kLakeW - 35; ++x) {
            double peak = 0;
            for (std::uint32_t y = kLakeH / 2 - 1; y <= kLakeH / 2 + 2; ++y) {
                const std::size_t i = (std::size_t{y} * kLakeW + x) * 4;
                const double neighbour = std::max(light(i - 4 * kLakeW), light(i + 4 * kLakeW));
                peak = std::max(peak, (light(i) - neighbour) / std::max(1e-6, neighbour));
                if (x >= 64 && x < kLakeW - 64 && y >= kLakeH / 2 + 1) least = std::min(least, static_cast<double>(hits[i + 3]));
            }
            if (peak > 0.1) ++bright;
        }
        std::printf("quay at %.0f m: %u bright peaks in 890 columns, least mirror weight %.3f\n", static_cast<double>(distance), bright, least);
        JAGE_CHECK(bright < 89 && least > 0.9);
    }
}

// The bank 40 m ahead of a standing eye, and one 290 m ahead of an eye 10 m up, where a texel spans over 8 m of water
JAGE_TEST(reflection, a_still_lake_mirrors_the_far_bank) {
    Rig rig;
    if (!rig.open("water-tiers-far-bank-test")) return;
    wa::link_water_components();
    rn::link_renderer_components();
    constexpr double kPitch = 3.0;
    struct Bank { double eye; float at, height; double from, to; };
    for (const Bank& b : {Bank{kLakeEye, 40, 12, 40, 12}, Bank{10, 290, 60, 285, 60}, Bank{kLakeEye, 2500, 700, 40, 12}})
        for (const Tier tier : {Tier::Medium, Tier::High}) {
            e::World w;
            (void)still_lake(rig, w, kPitch, b.eye);
            (void)cube(*rig.rnd, w, {0, b.height * 0.5f - 1, -b.at - 1.5f}, {b.at * 3, b.height + 2, 3}, 9600003, unlit(*rig.rnd, "water-tiers/black", 0, 0, 0));
            const Mirrored m = mirrored(rig, w, tier, kPitch, 200, b.from, b.to, b.eye);
            std::printf("%s, eye %.1f m: %u rows of water from %.0f to %.0f m ahead mirror at least %.3f of the wall, the least %.2f m ahead, and %.3f beside the picture's sides\n", std::string(rn::water_weather_tier_name(tier)).c_str(), b.eye, m.rows, b.from, b.to, m.least, m.at, m.sides);
            JAGE_CHECK(m.rows > 60 && m.least > 0.9 && m.sides > 0.9);
        }
}

// Behind a low roof the picture shows the lake but not what that lake mirrors: the roof hides it, and no sky is there either. The first roof
// hides the horizon, under the second the foot of the bank shows
JAGE_TEST(reflection, water_behind_a_low_roof_does_not_mirror_the_sky_the_roof_hides) {
    Rig rig;
    if (!rig.open("water-tiers-roof-test")) return;
    wa::link_water_components();
    rn::link_renderer_components();
    constexpr double kPitch = 3.0;
    struct Roof { float eaves; double from, to; };
    for (const Roof& roof : {Roof{1.0f, 78, 46}, Roof{2.1f, 98, 64}})
        for (const Tier tier : {Tier::Medium, Tier::High}) {
            e::World w;
            (void)still_lake(rig, w, kPitch);
            (void)cube(*rig.rnd, w, {0, roof.eaves + 5, -40.5f}, {60, 10, 1}, 9600003, unlit(*rig.rnd, "water-tiers/black", 0, 0, 0));
            (void)cube(*rig.rnd, w, {0, 29, -291.5f}, {870, 62, 3}, 9600004, unlit(*rig.rnd, "water-tiers/black", 0, 0, 0));
            const Mirrored m = mirrored(rig, w, tier, kPitch, 200, roof.from, roof.to);
            std::printf("%s, eaves at %.1f m: %u rows of water ahead mirror at least %.3f of the bank behind the roof, the least %.2f m ahead\n", std::string(rn::water_weather_tier_name(tier)).c_str(), static_cast<double>(roof.eaves), m.rows, m.least, m.at);
            JAGE_CHECK(m.rows > 6 && m.least > 0.9);
        }
}

// Where a texel spans many waves its own normal is one sample of them: with it a texel hits and misses a dark coast by turns, as torn specks that flicker before it
JAGE_TEST(reflection, the_open_sea_before_a_far_coast_shows_no_specks) {
    Rig rig;
    if (!rig.open("water-tiers-far-coast-test")) return;
    wa::link_water_components();
    rn::link_renderer_components();
    constexpr double kEye = 10, kPitch = 1, kNear = 280, kFar = 480;
    const double focal = kLakeH / 2.0 / std::tan(kLakeFov * kPi / 360.0);
    for (const Tier tier : {Tier::Medium, Tier::High}) {
        e::World w;
        w.destroy(still_lake(rig, w, kPitch, kEye));
        {
            e::Query q(w, e::QueryDesc{{e::type_id<wa::Ocean>()}, {}, {}, {}, false});
            for (e::ChunkView& v : q.chunks())
                for (std::uint32_t i = 0; i < v.count; ++i) {
                    w.get<Transform>(v.entities()[i])->position = {0, 0, 0};
                    w.get<wa::Ocean>(v.entities()[i])->preset = wa::OceanPreset::Swell;
                }
        }
        (void)cube(*rig.rnd, w, {0, -1, -501.5f}, {1500, 18, 3}, 9600003, lake_dark(rig));  // 8 m high: a wave turns the ray over it
        rn::RenderSettings s = settings(kLakeW, kLakeH, tier);
        s.effects.clouds = false;  // the coast alone
        std::vector<float> px, hits, later;
        for (int k = 0; k < 3; ++k) if (!draw(rig, w, s, px)) { JAGE_CHECK(false); return; }
        std::uint32_t width = 0, height = 0;
        JAGE_CHECK(wa::read_reflection(*rig.rnd, hits, width, height) && width > 0 && hits.size() == std::size_t{width} * height * 4);
        if (width == 0 || hits.size() != std::size_t{width} * height * 4) return;
        s.time_seconds += 1.0 / 60.0;
        JAGE_CHECK(draw(rig, w, s, px) && wa::read_reflection(*rig.rnd, later, width, height) && later.size() == hits.size());
        if (later.size() != hits.size()) return;
        const double span = static_cast<double>(kLakeW) / width;
        double sum = 0, change = 0;
        std::size_t n = 0;
        for (std::uint32_t y = 0; y < height; ++y) {
            const double down = kPitch * kPi / 180.0 + std::atan(((y + 0.5) * span - kLakeH / 2.0) / focal);
            const double metres = down > 0 ? kEye / std::tan(down) : 1e9;
            if (metres < kNear || metres > kFar) continue;
            for (std::uint32_t x = width / 8; x < width * 7 / 8; ++x, ++n) {
                const std::size_t weight = (std::size_t{y} * width + x) * 4 + 3;
                sum += static_cast<double>(hits[weight]);
                change += std::fabs(static_cast<double>(later[weight]) - static_cast<double>(hits[weight]));
            }
        }
        const double mean = sum / static_cast<double>(std::max<std::size_t>(1, n)), flicker = change / static_cast<double>(std::max<std::size_t>(1, n));
        std::printf("%s: %zu texels of sea from %.0f to %.0f m ahead mirror %.3f of the coast, a frame changes it by %.4f\n", std::string(rn::water_weather_tier_name(tier)).c_str(), n, kNear, kFar, mean, flicker);
        JAGE_CHECK(n > 1000 && mean > 0.2 && flicker < 0.008);
    }
}

JAGE_TEST(cost, wet_banks_on_a_sloping_shore) {
    Rig rig;
    if (!rig.open("water-bank-cost-test")) return;
    e::World w;
    (void)still_lake(rig, w, 9.0, 1.7);
    const auto beach = cube(*rig.rnd, w, {0, -1, -18}, {40, 2, 28}, 9600003, rig.rnd->materials().default_material());
    w.get<Transform>(beach)->rotation = {0, 0, 0.04997917f, 0.99875027f};
    rn::RenderSettings s;
    s.width = 1280;
    s.height = 800;
    s.post = false;
    s.scene_clipmap = rn::SceneClipmapTier::Off;
    const std::uint32_t pairs = jage::test::timing_asserted() ? 16u : 2u;
    for (const Tier tier : {Tier::Low, Tier::Medium, Tier::High}) {
        s.water_weather_tier = tier;
        PassTimes dry, wet;
        rig.rnd->set_wet_surfaces_packed(false);
        JAGE_CHECK(time_block(rig, w, s, pairs, dry));
        rig.rnd->set_wet_surfaces_packed(true);
        JAGE_CHECK(time_block(rig, w, s, pairs, wet));
        std::printf("    tier %u, dry and wet (ms): CPU record %.4f %.4f, opaque GPU %.4f %.4f, frame GPU %.4f %.4f\n",
                    static_cast<unsigned>(tier), dry.cpu, wet.cpu, dry.opaque, wet.opaque, dry.frame, wet.frame);
    }
}

namespace {
// The texels of a reflection's rows from `y0` down whose weight stands apart from both neighbours, across or down, and those at an edge at all
struct Alternating { std::size_t apart = 0, edge = 0; };
Alternating alternating(const std::vector<float>& refl, std::uint32_t rw, std::uint32_t rh, std::uint32_t y0) {
    constexpr float kStep = 0.4f;
    const auto a = [&](std::uint32_t x, std::uint32_t y) { return refl[(std::size_t{y} * rw + x) * 4 + 3]; };
    Alternating n;
    for (std::uint32_t y = std::max(1u, y0); y + 1 < rh; ++y)
        for (std::uint32_t x = 1; x + 1 < rw; ++x) {
            const float l = a(x, y) - a(x - 1, y), r = a(x, y) - a(x + 1, y), u = a(x, y) - a(x, y - 1), d = a(x, y) - a(x, y + 1);
            n.edge += std::max({std::fabs(l), std::fabs(r), std::fabs(u), std::fabs(d)}) > kStep ? 1 : 0;
            n.apart += (l * r > 0 && std::min(std::fabs(l), std::fabs(r)) > kStep) || (u * d > 0 && std::min(std::fabs(u), std::fabs(d)) > kStep) ? 1 : 0;
        }
    return n;
}
// a dark wall with battlements 20 m ahead of the eye over the rippled lake
void battlements(Rig& rig, e::World& w) {
    const std::uint32_t dark = unlit(*rig.rnd, "water-tiers/lake-dark", 0.03f, 0.03f, 0.03f);
    const e::Entity lake = still_lake(rig, w, 9);
    w.get<wa::Water>(lake)->ripple_strength = 0.6f;
    w.get<wa::Water>(lake)->detail = 0;  // the fine ripples break the edge themselves
    (void)cube(*rig.rnd, w, {0, 0.5f, -21}, {60, 5, 2}, 9600201, dark);
    for (int i = 0; i < 9; ++i)
        (void)cube(*rig.rnd, w, {-8.0f + 2.0f * static_cast<float>(i), 3.4f + 0.2f * static_cast<float>(i % 3), -21}, {0.9f, 1.6f, 0.8f}, 9600203 + 2 * static_cast<std::uint64_t>(i), dark);
}
}  // namespace

// Bug: every texel's ray took steps of its own, so an edge of the mirror image was a raster of dots
JAGE_TEST(reflection, the_edge_of_a_mirrored_wall_is_a_line) {
    Rig rig;
    if (!rig.open("water-tiers-wall-edge-test")) return;
    wa::link_water_components();
    rn::link_renderer_components();
    for (const Tier tier : {Tier::Medium, Tier::High}) {
        e::World w;
        battlements(rig, w);
        const rn::RenderSettings s = settings(kLakeW, kLakeH, tier);
        std::vector<float> px, refl;
        std::uint32_t rw = 0, rh = 0;
        JAGE_CHECK(draw(rig, w, s, px) && draw(rig, w, s, px) && draw(rig, w, s, px) && wa::read_reflection(*rig.rnd, refl, rw, rh));
        if (refl.empty()) return;
        const Alternating n = alternating(refl, rw, rh, rh / 2);
        std::printf("%s: %zu of %zu texels at the mirror image's edges stand apart from both neighbours\n", std::string(rn::water_weather_tier_name(tier)).c_str(), n.apart, n.edge);
        JAGE_CHECK(n.edge > 300 && n.apart * 20 < n.edge);
    }
}

namespace {
constexpr double kDegree = kPi / 180.0;
constexpr std::uint32_t kMirrorW = 640, kMirrorH = 360;
constexpr double kMirrorFov = 78.0;

wk::StageEntities cloud_lake(Rig& rig, e::World& w, double pitch, double eye, wk::CloudTier clouds) {
    wk::StageEntities st;
    const auto lake = still_lake(rig, w, pitch, eye, kMirrorFov, &st);
    w.get<wa::Water>(lake)->ripple_strength = 0;
    wk::Sky& sky = *w.get<wk::Sky>(st.sky);
    sky.time_of_day = 12;
    sky.sun_azimuth = 90;
    wk::Weather& we = *w.get<wk::Weather>(st.weather);
    we.preset = wk::WeatherPreset::Custom;
    we.cloud_tier = clouds;
    we.cloud_coverage = 0.43f;
    we.cloud_type = 0.67f;
    we.cirrus = 0;
    we.fog_density = 0.00006f;
    return st;
}

struct MirrorFrame {
    std::vector<float> picture, reflection;
    std::uint32_t width = 0, height = 0;
    bool read(Rig& rig, e::World& w, const rn::RenderSettings& s) {
        const std::uint32_t span = s.water_weather_tier == Tier::Medium ? 2u : 1u;
        return draw(rig, w, s, picture) && picture.size() == std::size_t{s.width} * s.height * 4 &&
               wa::read_reflection(*rig.rnd, reflection, width, height) && width * span == s.width && height * span == s.height &&
               reflection.size() == std::size_t{width} * height * 4;
    }
    const float* at(std::uint32_t x, std::uint32_t y) const { return &reflection[(std::size_t{y} * width + x) * 4]; }
};

// Undo the camera pitch, mirror the elevation, then project back into the same frame.
struct SkyPoint { double x, y; };
SkyPoint mirrored_pixel(double x, double y, double pitch) {
    const double f = kMirrorH * 0.5 / std::tan(kMirrorFov * kDegree * 0.5);
    const double a = std::atan((y - kMirrorH * 0.5) / f);
    const double b = a + 2 * pitch * kDegree;
    return {kMirrorW * 0.5 + (x - kMirrorW * 0.5) * std::cos(a) / std::cos(b), kMirrorH * 0.5 - f * std::tan(b)};
}

// Search the picture for the reflected cloud pattern over two degrees on either side, in both axes.
void cloud_place(const MirrorFrame& frame, double pitch, double eye, bool half) {
    const std::uint32_t span = kMirrorW / frame.width;
    const double f = kMirrorH * 0.5 / std::tan(kMirrorFov * kDegree * 0.5);
    const auto green = [&](double x, double y) {
        const double u = x - 0.5, v = y - 0.5;
        const auto col = static_cast<std::uint32_t>(u), row = static_cast<std::uint32_t>(v);
        const auto line = [&](std::uint32_t j) {
            const float* c = &frame.picture[(std::size_t{j} * kMirrorW + col) * 4 + 1];
            return std::lerp(static_cast<double>(c[0]), static_cast<double>(c[4]), u - col);
        };
        return std::lerp(line(row), line(row + 1), v - row);
    };
    double error[9][9]{}, contrast = 0, energy = 0;
    std::size_t count = 0;
    for (std::uint32_t y = 0; y < frame.height; ++y) {
        const double row = y * span + 0.5;
        const double elevation = pitch + std::atan((row - kMirrorH * 0.5) / f) / kDegree;
        if (elevation < 9 || elevation > (pitch == 0 ? 31 : 14)) continue;
        for (std::uint32_t x = frame.width / 4; x < frame.width * 3 / 4; x += 2) {
            const float* c = frame.at(x, y);
            if (c[3] < 0.25f) continue;
            const SkyPoint p = mirrored_pixel(x * span + 0.5, row, pitch);
            const double mirror = static_cast<double>(c[1]) / static_cast<double>(c[3]), change = green(p.x + 8, p.y) - green(p.x - 8, p.y);
            contrast += change * change;
            energy += mirror * mirror;
            for (int j = -4; j <= 4; ++j)
                for (int i = -4; i <= 4; ++i) {
                    const double diff = mirror - green(p.x + i * 0.5 * kDegree * f, p.y + j * 0.5 * kDegree * f);
                    error[j + 4][i + 4] += diff * diff;
                }
            ++count;
        }
    }
    double best = error[4][4], shift = 0;
    for (int j = -4; j <= 4; ++j)
        for (int i = -4; i <= 4; ++i)
            if (error[j + 4][i + 4] < best) { best = error[j + 4][i + 4]; shift = 0.5 * std::hypot(i, j); }
    std::printf("mirror %u, the transparents' copy at %s size, eye %.1f, pitch %.0f: %zu samples, best offset %.2f degrees, relative RMS %.5f, contrast %.5f\n",
                span, half ? "half" : "full", eye, pitch, count, shift, std::sqrt(best / std::max(energy, 1e-12)), std::sqrt(contrast / std::max(energy, 1e-12)));
    JAGE_CHECK(count > 300 && energy > 0 && contrast > energy * 1e-6);
    JAGE_CHECK(shift <= 1.0 && best < 0.0025 * energy && best < 0.25 * contrast);
}
}  // namespace

JAGE_TEST(sky_mirror, the_lake_mirrors_the_clouds_of_this_frame) {
    Rig rig;
    if (!rig.open("water-cloud-place")) return;
    wa::link_water_components();
    // the mirror reads the full-size copy whatever size the transparents ask for
    for (const auto& [tier, half] : {std::pair{Tier::Medium, true}, std::pair{Tier::Medium, false}, std::pair{Tier::High, false}}) {
        for (const double eye : {1.9, 10.0}) for (const double pitch : {0.0, 20.0}) {
            e::World w;
            (void)cloud_lake(rig, w, pitch, eye, wk::CloudTier::Volumetric);
            auto s = settings(kMirrorW, kMirrorH, tier);
            s.opaque_downsampling = half ? 1 : 0;
            MirrorFrame frame;
            if (!draw(rig, w, s, frame.picture) || !frame.read(rig, w, s)) { JAGE_CHECK(false); return; }
            cloud_place(frame, pitch, eye, half);
            if (pitch == 0 && eye == 1.9) {
                const auto before = frame.reflection;
                s.time_seconds += 45;
                if (!frame.read(rig, w, s)) { JAGE_CHECK(false); return; }
                JAGE_CHECK(frame.reflection != before);
                cloud_place(frame, pitch, eye, half);
            }
        }
    }
}

JAGE_TEST(sky_mirror, only_clouds_enter_the_mirror_and_the_sun_shines_once) {
    Rig rig;
    if (!rig.open("water-cloud-disc")) return;
    wa::link_water_components();
    const double focal = kMirrorH * 0.5 / std::tan(kMirrorFov * kDegree * 0.5);
    for (const Tier tier : {Tier::Medium, Tier::High}) {
        e::World w;
        const auto st = cloud_lake(rig, w, 0, 1.9, wk::CloudTier::Layer);
        auto s = settings(kMirrorW, kMirrorH, tier);
        w.get<wk::Weather>(st.weather)->cloud_coverage = 0;
        w.get<wk::Sky>(st.sky)->sun_azimuth = 0;
        MirrorFrame frame;
        std::vector<float> clear;
        wa::set_screen_reflection(*rig.rnd, false);
        const bool ok = draw(rig, w, s, clear) && draw(rig, w, s, clear);
        wa::set_screen_reflection(*rig.rnd, true);
        if (!ok || !frame.read(rig, w, s) || clear.size() != frame.picture.size()) { JAGE_CHECK(false); return; }
        double most = 0;
        for (std::size_t i = clear.size() / 2; i < clear.size(); ++i)
            most = std::max(most, std::abs(static_cast<double>(clear[i]) - static_cast<double>(frame.picture[i])));
        std::printf("clear lake: largest change %.4f of 255\n", most * 255);
        JAGE_CHECK(most <= 2.0 / 255);
        w.get<wk::Weather>(st.weather)->cirrus = 0.08f;
        const std::uint32_t span = kMirrorW / frame.width;
        for (const float elevation : {8.0f, 27.0f}) {
            w.get<wk::Sky>(st.sky)->sun_peak_elevation = elevation;
            if (!frame.read(rig, w, s)) { JAGE_CHECK(false); return; }
            const auto y = static_cast<std::uint32_t>(kMirrorH * 0.5 + focal * std::tan(static_cast<double>(elevation) * kDegree)) / span;
            JAGE_CHECK(frame.at(frame.width / 2, y)[3] == 0);
            JAGE_CHECK(frame.at(frame.width / 2 + 20 / span, y)[3] > 0.95f);
        }
        // A wall starts beyond the mirror point. The whole cone hits the same unlit face with or without clouds.
        s.effects.fog = false;
        const auto wall = cube(*rig.rnd, w, {0, 3, -15}, {12, 8, 1}, 9600013, lake_dark(rig));
        if (!frame.read(rig, w, s)) { JAGE_CHECK(false); return; }
        const auto wall_row = static_cast<std::uint32_t>(kMirrorH * 0.5 + focal * 0.35) / span;
        const auto cloudy = frame.reflection;
        s.effects.clouds = false;
        if (!frame.read(rig, w, s)) { JAGE_CHECK(false); return; }
        const auto i = (std::size_t{wall_row} * frame.width + frame.width / 2) * 4;
        JAGE_CHECK(cloudy[i + 3] > 0.95f && std::equal(&cloudy[i], &cloudy[i] + 4, &frame.reflection[i]));
        w.destroy(wall);
        s.effects.clouds = true;
        // This card covers the sky from the eye. The ray from the water starts behind it.
        (void)cube(*rig.rnd, w, {0, 2.4f, -2}, {0.4f, 0.2f, 0.1f}, 9600011, lake_dark(rig));
        if (!frame.read(rig, w, s)) { JAGE_CHECK(false); return; }
        const auto row = static_cast<std::uint32_t>(kMirrorH * 0.5 + focal * 0.25) / span;
        JAGE_CHECK(frame.at(frame.width / 2, row)[3] == 0);
        JAGE_CHECK(frame.at(frame.width / 2 + 35 / span, row)[3] > 0.95f);
    }
}

namespace {
void turn_camera(e::World& w, e::Entity camera, double down, double yaw) {
    const double p = -down * kDegree * 0.5, a = yaw * kDegree * 0.5;
    w.get<Transform>(camera)->rotation = {static_cast<float>(std::sin(p) * std::cos(a)), static_cast<float>(std::cos(p) * std::sin(a)),
                                         static_cast<float>(-std::sin(p) * std::sin(a)), static_cast<float>(std::cos(p) * std::cos(a))};
}
}  // namespace

JAGE_TEST(sky_mirror, the_top_of_the_picture_gives_way_to_the_map_by_angle) {
    Rig rig;
    if (!rig.open("water-cloud-rim")) return;
    wa::link_water_components();
    e::World w;
    const auto st = cloud_lake(rig, w, 0, 1.9, wk::CloudTier::Layer);
    auto s = settings(kMirrorW, kMirrorH, Tier::High);
    MirrorFrame frame;
    const double focal = kMirrorH * 0.5 / std::tan(kMirrorFov * kDegree * 0.5);
    std::size_t inside = 0, fade = 0, outside = 0;
    double worst = 0;
    if (!draw(rig, w, s, frame.picture)) { JAGE_CHECK(false); return; }
    for (int step = 0; step <= 16; ++step) {
        const double degrees = step * 90.0 / 16;
        turn_camera(w, st.camera, degrees, degrees);
        s.time_seconds = 40 + step * 0.25;
        if (!frame.read(rig, w, s)) { JAGE_CHECK(false); return; }
        for (std::uint32_t y = 0; y < kMirrorH; ++y) {
            const double elevation = degrees + std::atan((y + 0.5 - kMirrorH * 0.5) / focal) / kDegree;
            if (elevation < 9 || elevation > 75) continue;
            const double margin = kMirrorFov * 0.5 - degrees - elevation;
            const double t = std::clamp(std::sin(std::max(margin, 0.0) * kDegree) / std::sin(8 * kDegree), 0.0, 1.0);
            worst = std::max(worst, std::abs(static_cast<double>(frame.at(kMirrorW / 2, y)[3]) - t * t * (3 - 2 * t)));
            if (t <= 0) ++outside;
            else if (t >= 1) ++inside;
            else ++fade;
        }
    }
    std::printf("turn: %zu inside, %zu blending, %zu above the picture, largest weight error %.5f\n", inside, fade, outside, worst);
    JAGE_CHECK(inside > 0 && fade > 0 && outside > 0 && worst < 0.01);
}

namespace {
bool cloud_picture(Rig& rig, e::World& w, const rn::RenderSettings& s, const std::string& directory, const std::string& name, bool pair) {
    std::string error;
    jage::assets::Image img;
    img.width = s.width;
    img.height = s.height;
    if (!rig.rnd->render_to_image(w, s, img.pixels, error)) { std::printf("    capture: %s\n", error.c_str()); return false; }
    const auto save = [&](const std::string& file) { return jage::platform::write_file(jage::platform::join(directory, file + ".png"), jage::assets::encode_png(img)); };
    if (!save(name)) return false;
    if (!pair) return true;
    const auto original = img.pixels;
    const std::size_t row = std::size_t{s.width} * 4;
    img.width *= 2;
    img.height /= 2;
    for (std::size_t y = 0; y < img.height; ++y) {
        std::memcpy(img.pixels.data() + 2 * y * row, original.data() + (img.height - 1 - y) * row, row);
        std::memcpy(img.pixels.data() + (2 * y + 1) * row, original.data() + (img.height + y) * row, row);
    }
    return save(name + "-sky-and-water");
}
}  // namespace

JAGE_TEST(sky_mirror, the_open_sea_keeps_the_sky_within_its_range) {
    Rig rig;
    if (!rig.open("water-cloud-sea")) return;
    std::string directory;
    const bool capture = jage::platform::get_env("JAGE_WATER_SKY_OUT", directory) && !directory.empty();
    for (const Tier tier : {Tier::Medium, Tier::High}) {
        e::World w;
        const auto st = sea_stage(rig, w, 6, wk::CloudTier::Volumetric, false);
        w.destroy(st.tower);
        w.get<wk::Weather>(st.weather)->wind_speed = 8;
        auto s = settings(capture ? 1920u : kMirrorW, capture ? 1080u : kMirrorH, tier);
        MirrorFrame frame;
        if (!draw(rig, w, s, frame.picture) || !frame.read(rig, w, s)) { JAGE_CHECK(false); return; }
        // The copy precedes the water. Read the entire sky, including directions the wave crests hide.
        w.set_enabled(st.ocean, false);
        std::vector<float> sky;
        if (!draw(rig, w, s, sky) || sky.size() != frame.picture.size()) { JAGE_CHECK(false); return; }
        w.set_enabled(st.ocean, true);
        double brightest = 0;
        for (std::size_t i = 1; i < sky.size() / 2; i += 4) brightest = std::max(brightest, static_cast<double>(sky[i]));
        std::size_t flashes = 0, samples = 0;
        for (std::size_t i = 0; i < frame.reflection.size(); i += 4) {
            const float* p = &frame.reflection[i];
            if (p[3] < 0.05f) continue;
            ++samples;
            if (!(p[1] >= 0 && static_cast<double>(p[1]) <= brightest * 1.05 * static_cast<double>(p[3]))) ++flashes;
        }
        const std::string name(rn::water_weather_tier_name(tier));
        std::printf("%s: %zu sea samples, %zu flashes\n", name.c_str(), samples, flashes);
        JAGE_CHECK(samples > 0 && flashes == 0);
        if (!capture) continue;
        PassTimes times;
        JAGE_CHECK(time_block(rig, w, s, 60, times));
        std::printf("%s 1080p GPU ms: frame %.4f, reflection %.4f, transparent %.4f\n", name.c_str(), times.frame, times.reflection, times.transparent);
        s.post = true;
        JAGE_CHECK(cloud_picture(rig, w, s, directory, "sea-" + name, false));
    }
    if (!capture) return;
    e::World w;
    const auto st = cloud_lake(rig, w, 0, 1.9, wk::CloudTier::Volumetric);
    auto s = settings(1920, 1080, Tier::High);
    s.post = true;
    std::vector<float> warm;
    for (std::uint32_t i = 0; i < wk::kCloudConvergedFrames; ++i) if (!draw(rig, w, s, warm)) { JAGE_CHECK(false); return; }
    JAGE_CHECK(cloud_picture(rig, w, s, directory, "lake", true));
    for (int step = 0; step <= 120; ++step) {
        turn_camera(w, st.camera, 12, 0.75 * step);
        s.time_seconds = 40 + step / 30.0;
        if (!cloud_picture(rig, w, s, directory, "turn-" + std::to_string(1000 + step), false)) { JAGE_CHECK(false); return; }
    }
}
