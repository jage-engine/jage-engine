// The sky and weather renderer (manual 38, "Rendering"): the sky against the CPU table, the sun's light, the bake cadence, both cloud tiers, the rain, the fog
// and the weather zones' fog, rain and clouds.
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <complex>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <memory>
#include <numeric>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/assets/image.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/json.hpp"
#include "jage/core/sha256.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/aa_scene.hpp"
#include "jage/renderer/graph_materials.hpp"
#include "jage/renderer/quality.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/rendergraph/graph.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/origin.hpp"
#include "jage/spline/spline.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/shadergraph/material.hpp"
#include "jage/shadergraph/tools.hpp"
#include "jage/test/rhi.hpp"
#include "jage/sim/sim.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "jage/vfx/curves.hpp"
#include "jage/vfx/vfx.hpp"
#include "jage/weather/cloud_ground.hpp"
#include "jage/weather/clouds.hpp"
#include "jage/weather/gusts.hpp"
#include "jage/weather/rain.hpp"
#include "jage/weather/render.hpp"
#include "jage/weather/weather.hpp"

#include "../../renderer/tests/velocity_reader.hpp"
#include "../src/rain_cells.hpp"
#include "flat_origin.hpp"

namespace wk = jage::weather;
namespace rn = jage::renderer;
namespace e = jage::ecs;
namespace sg = jage::shadergraph;
namespace json = jage::core::json;
using jage::scene::Transform;

namespace {
constexpr double kPi = 3.14159265358979323846;

// a device and a renderer with the weather renderer attached
struct Rig {
    std::unique_ptr<jage::rhi::Device> dev;
    std::unique_ptr<rn::Renderer> rnd;
    ~Rig() { if (rnd) wk::detach_renderer(*rnd); }
    [[nodiscard]] bool open(const char* name) {
        dev = jage::test::create_native_device(name);
        if (!dev) return false;
        if (!jage::jobs::started()) jage::jobs::start(0);
        rnd = std::make_unique<rn::Renderer>(*dev);
        std::string error;
        const bool opened = rnd->init(error);
        if (!opened) std::printf("    renderer: %s\n", error.c_str());
        JAGE_CHECK(opened);
        if (!opened) return false;
        wk::attach_renderer(*rnd);
        return true;
    }
};

rn::RenderSettings small(std::uint32_t width, std::uint32_t height, float seconds) {
    rn::RenderSettings s;
    s.width = width;
    s.height = height;
    s.msaa = 1;
    s.post = false;
    s.shadow_distance = 200;
    s.time_seconds = static_cast<double>(seconds);
    return s;
}

// a Fixed camera at the Sky's EV: the picture in the display units the expectations below are written in (manual 38, "Exposure")
void expose_at_sky(e::World& w) {
    const wk::Sky* sky = wk::find_sky(w);
    if (sky == nullptr) return;
    e::Query q(w, e::QueryDesc{{e::type_id<rn::Camera>()}, {}, {}, {}, false});
    for (e::ChunkView& v : q.chunks())
        for (rn::Camera& c : v.get<rn::Camera>()) if (c.exposure_mode == rn::ExposureMode::Fixed) c.ev100 = sky->exposure_ev100;
}

bool draw(Rig& rig, e::World& w, const rn::RenderSettings& s, std::vector<float>& px) {
    expose_at_sky(w);
    std::string error;
    if (rig.rnd->render_to_float(w, s, px, error)) return true;
    std::printf("    render failed: %s\n", error.c_str());
    return false;
}

// the first frame makes the runtime textures and the pipelines; the picture is the second
bool still(Rig& rig, e::World& w, const rn::RenderSettings& s, std::vector<float>& px) { return draw(rig, w, s, px) && draw(rig, w, s, px); }
// a still of the volumetric clouds: their history started again and averaged over the frames that converge it (1: the first frame alone)
bool converged(Rig& rig, e::World& w, const rn::RenderSettings& s, std::vector<float>& px, std::uint32_t frames = wk::kCloudConvergedFrames) {
    wk::reset_cloud_history(*rig.rnd);
    for (std::uint32_t f = 0; f < frames; ++f) if (!draw(rig, w, s, px)) return false;
    return true;
}

// the programs made since the journal was last taken: those of a name that holds one of `parts` by who made them, a frame or a thread beside it
struct ProgramsMade {
    std::size_t here = 0, beside = 0;
    void take(std::initializer_list<std::string_view> parts) {
        for (const jage::rhi::NotedObject& o : jage::rhi::take_noted_objects()) {
            if (o.kind != "shader" && !o.kind.ends_with("pipeline")) continue;
            if (std::none_of(parts.begin(), parts.end(), [&](std::string_view part) { return o.name.contains(part); })) continue;
            const bool frame = o.thread == jage::platform::current_thread_id();
            if (frame) std::printf("    made on a frame: %s %s\n", o.kind.c_str(), o.name.c_str());
            ++(frame ? here : beside);
        }
    }
};
// a view in play: its programs come from the pipelines' worker while its frames go on
struct InPlay {
    rn::Renderer& r;
    explicit InPlay(rn::Renderer& renderer) : r(renderer) {
        r.set_await_assets(true);
        r.set_threaded_pipelines(true, 0, 0);
        jage::rhi::note_objects(true);
        (void)jage::rhi::take_noted_objects();
    }
    ~InPlay() {
        jage::rhi::note_objects(false);
        r.set_threaded_pipelines(false);
        r.set_await_assets(false);
    }
};

// a still picture of rain has its splashes once the map from above is read back, some frames after its first
template <typename Next>
bool splashes_stand(Rig& rig, Next&& next) {
    for (int f = 0; f < 32; ++f) {
        if (!next()) return false;
        if (wk::render_stats(*rig.rnd).rain_splashes > 0) return true;
    }
    std::printf("    no splash in 32 frames of rain\n");
    return false;
}

// the fog density whose medium is `whole` once a rain that falls all over adds its own, to the bit
float air_less_rain(float whole, float rain) {
    const float takes = static_cast<float>(wk::rain_extinction(static_cast<double>(rain)));
    float air = whole - takes;
    for (int k = 0; k < 8 && air + takes != whole; ++k) air = std::nextafter(air, air + takes < whole ? 1.0f : 0.0f);
    return air;
}

const float* texel(const std::vector<float>& px, std::uint32_t width, std::uint32_t x, std::uint32_t y) { return &px[(std::size_t{y} * width + x) * 4]; }

// the worst error of (c - b) / (b - a) that the RGBA16F target's rounding, half a step per value, leaves in it
float half_ratio_resolution(float a, float b, float c) {
    const auto step = [](float v) { return std::ldexp(1.0f, std::ilogb(v) - 10); };
    return (step(a) + step(b)) / 2 / std::fabs(a - b) + (step(b) + step(c)) / 2 / std::fabs(b - c);
}

float luminance(const float* c) { return 0.2126f * c[0] + 0.7152f * c[1] + 0.0722f * c[2]; }

// the share of pixels in rows [y0, y1) whose luminance differs from the other picture's by more than `relative`
double changed_share(const std::vector<float>& a, const std::vector<float>& b, std::uint32_t width, std::uint32_t y0, std::uint32_t y1, float relative) {
    std::size_t changed = 0, total = 0;
    for (std::uint32_t y = y0; y < y1; ++y) {
        for (std::uint32_t x = 0; x < width; ++x) {
            const float la = luminance(texel(a, width, x, y)), lb = luminance(texel(b, width, x, y));
            if (std::fabs(la - lb) > relative * std::max(std::max(la, lb), 0.02f)) ++changed;
            ++total;
        }
    }
    return total > 0 ? static_cast<double>(changed) / static_cast<double>(total) : 0.0;
}

float relative_error(float got, float want) { return std::fabs(got - want) / std::max(std::fabs(want), 1e-6f); }
}  // namespace

// The world's Snow reaches the surfaces in the numbers their law reads, and its going takes the snow away.
JAGE_TEST(snow, the_worlds_snow_lies_on_the_surfaces_until_its_entity_goes) {
    Rig rig;
    if (!rig.open("weather-snow-test")) return;
    e::World w;
    (void)wk::build_stage(*rig.rnd, w, 12, wk::WeatherPreset::Clear, wk::CloudTier::Layer);
    std::vector<float> px;
    const rn::FrameOverride::LyingSnow& shown = rig.rnd->frame_override().snow;
    JAGE_CHECK(draw(rig, w, small(32, 18, 1), px) && shown.amount == 0.0f);
    const e::Entity fallen = w.create<Transform, wk::Snow>();
    *w.get<wk::Snow>(fallen) = {.amount = 0.6f, .height = 1950, .height_band = 700, .slope = 50, .wind_direction = 90};
    JAGE_CHECK(draw(rig, w, small(32, 18, 1), px) && shown.amount == 0.6f && shown.height == 1950.0f && shown.band == 700.0f);
    JAGE_CHECK(std::fabs(shown.steepest - 0.64279f) < 1e-4f && std::fabs(shown.whole - 0.76604f) < 1e-4f && std::fabs(shown.towards[0] - 1.0f) < 1e-5f && std::fabs(shown.towards[1]) < 1e-5f);
    w.destroy(fallen);
    JAGE_CHECK(draw(rig, w, small(32, 18, 1), px) && shown.amount == 0.0f);
}

// Acceptance: the physical sky's zenith pixel is the CPU sky-view table's luminance times pi times the display scale of the sky's exposure,
// within 5%, and the table the renderer samples is the CPU's sky luminance.
JAGE_TEST(table, the_zenith_pixel_is_the_cpu_table_after_exposure) {
    Rig rig;
    if (!rig.open("weather-table-test")) return;
    e::World w;
    const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 12, wk::WeatherPreset::Clear, wk::CloudTier::Layer);
    wk::Weather& we = *w.get<wk::Weather>(st.weather);
    we.preset = wk::WeatherPreset::Custom;
    we.cloud_coverage = 0;
    we.cirrus = 0;
    w.get<Transform>(st.camera)->rotation = {0.70710678f, 0, 0, 0.70710678f};  // straight up
    const rn::RenderSettings s = small(96, 54, 3);
    std::vector<float> px;
    JAGE_CHECK(still(rig, w, s, px));
    if (px.empty()) return;
    const wk::Sky& sky = *w.get_read<wk::Sky>(st.sky);
    const wk::ResolvedWeather rw = wk::resolve_quantized(*w.get_read<wk::Weather>(st.weather), 3000, 1000);
    const std::shared_ptr<const wk::AtmosphereTables> tables = wk::cached_tables(wk::atmosphere_of(sky, rw));
    // the zenith pixel reads the table's first texel: 1.67 degrees from the zenith towards the table's sun (Hillaire's mapping at v = 0.5 / 108,
    // u = 0.5 / 192); with the fog in the aerosol the sky brightens towards the sun there by 9 percent
    const wk::RenderStats rs = wk::render_stats(*rig.rnd);
    const wk::Vec3 sun{rs.lut_sun_direction[0], rs.lut_sun_direction[1], rs.lut_sun_direction[2]};
    const double horizon_zenith = kPi / 2.0 + std::acos(6360000.0 / 6360002.0), row = 1.0 - 2.0 * (0.5 / 108.0), elev = kPi / 2.0 - horizon_zenith * (1.0 - row * row);
    const double u = 0.5 / 192.0, cos_az = 1.0 - 2.0 * u * u, sun_az = std::atan2(static_cast<double>(sun.z), static_cast<double>(sun.x)), az = sun_az + std::acos(cos_az);
    const wk::Vec3 first{static_cast<float>(std::cos(elev) * std::cos(az)), static_cast<float>(std::sin(elev)), static_cast<float>(std::cos(elev) * std::sin(az))};
    const wk::Vec3 cpu = wk::sky_luminance(*tables, 2, first, sun, sky.sun_illuminance);
    const float k = static_cast<float>(kPi) * wk::display_scale(sky.exposure_ev100);
    const float want[3] = {cpu.x * k, cpu.y * k, cpu.z * k};
    std::vector<float> rgb;
    std::uint32_t tw = 0, th = 0;
    JAGE_CHECK(wk::read_sky_table(*rig.rnd, rgb, tw, th));
    JAGE_CHECK(tw == 192 && th == 108 && rgb.size() == std::size_t{192} * 108 * 3);
    const float* pixel = texel(px, s.width, s.width / 2, s.height / 2);
    float worst_pixel = 0, worst_table = 0;
    for (std::size_t c = 0; c < 3; ++c) {
        worst_pixel = std::max(worst_pixel, relative_error(pixel[c], want[c]));
        if (rgb.size() >= 3) worst_table = std::max(worst_table, relative_error(rgb[c], want[c]));
    }
    std::printf("zenith pixel %.4f %.4f %.4f, cpu %.4f %.4f %.4f: worst %.2f%%, table %.2f%%\n", static_cast<double>(pixel[0]), static_cast<double>(pixel[1]), static_cast<double>(pixel[2]), static_cast<double>(want[0]),
                static_cast<double>(want[1]), static_cast<double>(want[2]), static_cast<double>(worst_pixel) * 100.0, static_cast<double>(worst_table) * 100.0);
    JAGE_CHECK(worst_pixel < 0.05f);
    JAGE_CHECK(worst_table < 0.05f);
    JAGE_CHECK(pixel[2] > pixel[0]);
}

JAGE_TEST(sun, moving_from_the_free_arc_to_a_winter_noon_moves_the_light) {
    Rig rig;
    if (!rig.open("weather-solar-noon")) return;
    e::World world;
    const auto stage = wk::build_stage(*rig.rnd, world, 12, wk::WeatherPreset::Clear, wk::CloudTier::Layer);
    auto& sky = *world.get<wk::Sky>(stage.sky);
    sky.latitude = 47.3f;
    sky.day_of_year = 355;
    sky.north_degrees = 180;
    std::string dir;
    namespace pf = jage::platform;
    const bool keep = pf::get_env("JAGE_SOLAR_PICTURES", dir) && !dir.empty();
    const auto settings = keep ? small(1920, 1080, 0) : small(160, 90, 0);
    expose_at_sky(world);
    for (bool located : {false, true}) {
        world.get<wk::Sky>(stage.sky)->sun_by_location = located;
        jage::assets::Image image;
        image.width = settings.width;
        image.height = settings.height;
        std::string error;
        for (int i = 0; i < 3; ++i) JAGE_CHECK(rig.rnd->render_to_image(world, settings, image.pixels, error));
        JAGE_CHECK(rig.rnd->lights().size() == 1);
        if (rig.rnd->lights().empty()) return;
        const auto d = rig.rnd->lights().front().direction;
        if (located) JAGE_CHECK(std::abs(d.x) < 0.001f && d.z > 0.93f && -d.y > 0.32f && -d.y < 0.34f);
        else JAGE_CHECK(-d.y > 0.8f);
        if (keep) JAGE_CHECK(pf::create_directories(dir) && pf::write_file(pf::join(dir, located ? "after.png" : "before.png"), jage::assets::encode_png(image)));
    }
}

// Acceptance: the sky owns the sun's light: the directional light aims at the sun (the moon at night) and takes its colour from the
// atmosphere, as a presentation of the frame: the entity's Light and Transform are never written.
JAGE_TEST(sun, the_light_follows_the_time_of_day_and_no_component_is_written) {
    Rig rig;
    if (!rig.open("weather-sun-test")) return;
    float intensity[4] = {0, 0, 0, 0};
    const double hours[4] = {8, 12, 16, 23};
    for (int i = 0; i < 4; ++i) {
        e::World w;
        const wk::StageEntities st = wk::build_stage(*rig.rnd, w, hours[i], wk::WeatherPreset::Clear, wk::CloudTier::Layer);
        const rn::Light light_before = *w.get_read<rn::Light>(st.light);
        const Transform transform_before = *w.get_read<Transform>(st.light);
        std::vector<float> px;
        JAGE_CHECK(still(rig, w, small(64, 36, 3), px));
        const wk::Sky& sky = *w.get_read<wk::Sky>(st.sky);
        const wk::Vec3 sun = wk::sun_direction(sky, hours[i]), moon = wk::moon_direction(sky, hours[i]);
        const std::vector<rn::ExtractedLight>& lights = rig.rnd->lights();
        JAGE_CHECK(lights.size() == 1);
        if (lights.size() != 1) continue;
        const wk::Vec3 body = sun.y > 0.0f ? sun : moon;
        const rn::ExtractedLight& l = lights.front();
        const float dot = -(l.direction.x * body.x + l.direction.y * body.y + l.direction.z * body.z);
        // the light's photometric value: a directional light's intensity is lux at the ground
        const float lux = l.light.intensity;
        std::printf("%.0f:00 light aims at the %s: dot %.6f, %.3f lux\n", hours[i], sun.y > 0.0f ? "sun" : "moon", static_cast<double>(dot), static_cast<double>(lux));
        JAGE_CHECK(dot > 0.9999f);
        JAGE_CHECK(l.light.intensity > 0.0f);
        intensity[i] = lux;
        const rn::Light& light_after = *w.get_read<rn::Light>(st.light);
        const Transform& transform_after = *w.get_read<Transform>(st.light);
        JAGE_CHECK(light_after.intensity == light_before.intensity && light_after.color.r == light_before.color.r && light_after.color.g == light_before.color.g && light_after.color.b == light_before.color.b);
        JAGE_CHECK(light_after.shadow_strength == light_before.shadow_strength && light_after.color_temperature == light_before.color_temperature);
        JAGE_CHECK(transform_after.rotation.x == transform_before.rotation.x && transform_after.rotation.y == transform_before.rotation.y && transform_after.rotation.z == transform_before.rotation.z &&
                   transform_after.rotation.w == transform_before.rotation.w && transform_after.position.x == transform_before.position.x && transform_after.position.y == transform_before.position.y);
    }
    // the sun at noon outshines the low sun, which outshines the moon of the night by orders of magnitude
    JAGE_CHECK(intensity[1] > intensity[0] && intensity[1] > intensity[2]);
    JAGE_CHECK(intensity[3] < intensity[1] * 0.001f);
    // the moon's light follows its phase (Schaefer 1993's law): full at 00:00, first quarter at 21:00, a crescent of 135 degrees at 20:00
    const float phases[3] = {0.5f, 0.25f, 0.125f};
    const double phase_hours[3] = {24, 21, 20};
    for (int i = 0; i < 3; ++i) {
        e::World w;
        const wk::StageEntities st = wk::build_stage(*rig.rnd, w, phase_hours[i], wk::WeatherPreset::Clear, wk::CloudTier::Layer);
        w.get<wk::Sky>(st.sky)->moon_phase = phases[i];
        std::vector<float> px;
        JAGE_CHECK(still(rig, w, small(64, 36, 3), px));
        const wk::Sky& sky = *w.get_read<wk::Sky>(st.sky);
        const double h = wk::hours_at(sky, 3000, 1000);
        const wk::Vec3 sun = wk::sun_direction(sky, h), moon = wk::moon_direction(sky, h);
        const wk::ResolvedWeather rw = wk::resolve_quantized(*w.get_read<wk::Weather>(st.weather), 3000, 1000);
        const wk::Vec3 t = wk::transmittance_towards(*wk::cached_tables(wk::atmosphere_of(sky, rw)), 2, moon);
        const float angle = wk::moon_phase_angle(sun, moon);
        const double want = static_cast<double>(sky.moon_illuminance * wk::moon_brightness(angle) * std::max({t.x, t.y, t.z}) * rw.lighting);
        const std::vector<rn::ExtractedLight>& lights = rig.rnd->lights();
        const double lux = lights.size() == 1 ? static_cast<double>(lights.front().light.intensity) : 0.0;
        std::printf("moon phase %.3f (phase angle %.1f, %.4f of full): %.5f lux against %.5f\n", static_cast<double>(phases[i]), static_cast<double>(angle) * 180.0 / kPi,
                    static_cast<double>(wk::moon_brightness(angle)), lux, want);
        JAGE_CHECK(moon.y > 0.05f && std::fabs(lux / want - 1) < 0.01);
    }

    // no light named by the Sky: the brightest directional light is the sun, the other keeps its authored light
    e::World w;
    const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 12, wk::WeatherPreset::Clear, wk::CloudTier::Layer);
    w.get<wk::Sky>(st.sky)->sun = jage::schema::EntityRef{};
    const e::Entity extra = w.create<Transform, rn::Light>();
    rn::Light& xl = *w.get<rn::Light>(extra);
    xl.kind = rn::LightKind::Directional;
    xl.intensity = w.get_read<rn::Light>(st.light)->intensity + 3.0f;
    std::vector<float> px;
    JAGE_CHECK(still(rig, w, small(64, 36, 3), px));
    const wk::Vec3 sun = wk::sun_direction(*w.get_read<wk::Sky>(st.sky), 12);
    int aimed = 0, authored = 0;
    for (const rn::ExtractedLight& l : rig.rnd->lights()) {
        if (l.entity == extra.id()) {
            aimed += -(l.direction.x * sun.x + l.direction.y * sun.y + l.direction.z * sun.z) > 0.9999f ? 1 : 0;
        } else if (l.entity == st.light.id()) {
            authored += -(l.direction.x * sun.x + l.direction.y * sun.y + l.direction.z * sun.z) < 0.999f && l.light.intensity == w.get_read<rn::Light>(st.light)->intensity ? 1 : 0;
        }
    }
    std::printf("no Sky.sun: brightest aimed %d, the other kept %d\n", aimed, authored);
    JAGE_CHECK(aimed == 1 && authored == 1);
}

// Acceptance (manual 38, "The sun from the ground to space"): the sun's disc keeps its angular size and carries the sun's light through
// the air above the camera, the CPU's transmittance there, from 2 m to 100 km at noon and with the sun 6 degrees high.
JAGE_TEST(sun_disc, the_disc_keeps_its_size_and_follows_the_air_above_the_camera) {
    Rig rig;
    if (!rig.open("weather-sun-disc-test")) return;
    constexpr std::uint32_t kSize = 256;
    constexpr float kFov = 5.0f;
    const double pixel = 2.0 * std::tan(static_cast<double>(kFov) * kPi / 360.0) / kSize;  // the pixel's side at the centre, radians
    const double degrees_per_pixel = static_cast<double>(kFov) / kSize;
    const double hours[2] = {12.0, 17.5};
    const float heights[6] = {2, 600, 2600, 8000, 30000, 100000};
    double smallest = 1e9, largest = 0, worst_flux = 0, worst_peak = 0;
    for (const double hour : hours) {
        for (const float height : heights) {
            e::World w;
            const wk::StageEntities st = wk::build_stage(*rig.rnd, w, hour, wk::WeatherPreset::Clear, wk::CloudTier::Layer);
            // the stage's ground and hills go: the low sun stands behind them from 2 m
            std::vector<e::Entity> drop;
            {
                e::Query q(w, e::QueryDesc{{e::type_id<rn::MeshRenderer>()}, {}, {}, {}, false});
                for (e::ChunkView& v : q.chunks()) for (std::uint32_t i = 0; i < v.count; ++i) drop.push_back(v.entities()[i]);
            }
            for (const e::Entity x : drop) w.destroy(x);
            wk::Weather& we = *w.get<wk::Weather>(st.weather);
            we.preset = wk::WeatherPreset::Custom;
            we.cloud_coverage = 0;
            we.cirrus = 0;
            w.get<wk::Sky>(st.sky)->exposure_ev100 = 15;
            JAGE_CHECK(wk::place_camera(w, st, nullptr, wk::CaptureCamera::Sun, wk::kKeepAngle, wk::kKeepAngle, height));
            rn::Camera& cam = *w.get<rn::Camera>(st.camera);
            cam.fov = kFov;
            cam.far_plane = 60000;
            std::vector<float> px;
            JAGE_CHECK(still(rig, w, small(kSize, kSize, 3), px));
            if (px.empty()) return;
            const wk::Sky& sky = *w.get_read<wk::Sky>(st.sky);
            const wk::Vec3 sun = wk::sun_direction(sky, hour);
            const wk::ResolvedWeather rw = wk::resolve_quantized(*w.get_read<wk::Weather>(st.weather), 3000, 1000);
            const std::shared_ptr<const wk::AtmosphereTables> tables = wk::cached_tables(wk::atmosphere_of(sky, rw));
            const float display = wk::display_scale(sky.exposure_ev100);
            const double want_flux = static_cast<double>(sky.sun_illuminance * display * wk::transmittance_towards(*tables, height, sun).y);
            const double radius = static_cast<double>(sky.sun_angular_diameter) * kPi / 360.0, versine = 2.0 * std::sin(radius / 2) * std::sin(radius / 2);
            const double want_peak = want_flux * kPi / (2.0 * kPi * versine) * 1.25;
            // the peak, the sky in a ring around the disc, and the disc's light over it
            std::uint32_t px_peak = 0;
            for (std::uint32_t i = 0; i < kSize * kSize; ++i) if (px[i * 4 + 1] > px[px_peak * 4 + 1]) px_peak = i;
            const int cx = static_cast<int>(px_peak % kSize), cy = static_cast<int>(px_peak / kSize);
            std::vector<float> ring;
            double flux = 0;
            for (int y = 0; y < static_cast<int>(kSize); ++y) {
                for (int x = 0; x < static_cast<int>(kSize); ++x) {
                    const double r = std::hypot(x - cx, y - cy);
                    if (r > 34 && r < 44) ring.push_back(px[(static_cast<std::size_t>(y) * kSize + static_cast<std::size_t>(x)) * 4 + 1]);
                }
            }
            std::nth_element(ring.begin(), ring.begin() + static_cast<std::ptrdiff_t>(ring.size() / 2), ring.end());
            const double sky_g = ring.empty() ? 0.0 : static_cast<double>(ring[ring.size() / 2]);
            const double peak = static_cast<double>(px[px_peak * 4 + 1]) - sky_g;
            std::uint32_t inside = 0;
            for (int y = 0; y < static_cast<int>(kSize); ++y) {
                for (int x = 0; x < static_cast<int>(kSize); ++x) {
                    if (std::hypot(x - cx, y - cy) > 24) continue;
                    const double g = static_cast<double>(px[(static_cast<std::size_t>(y) * kSize + static_cast<std::size_t>(x)) * 4 + 1]) - sky_g;
                    flux += g * pixel * pixel / kPi;
                    if (g > 0.2 * peak) ++inside;
                }
            }
            const double diameter = 2.0 * std::sqrt(static_cast<double>(inside) / kPi) * degrees_per_pixel;
            const double flux_error = std::fabs(flux / want_flux - 1), peak_error = std::fabs(peak / want_peak - 1);
            std::printf("%.1f h at %.0f m: disc %.4f degrees, light %.4f against the cpu %.4f (%.2f%%), peak %.0f against %.0f (%.2f%%)\n", hour, static_cast<double>(height), diameter, flux, want_flux,
                        flux_error * 100.0, peak, want_peak, peak_error * 100.0);
            smallest = std::min(smallest, diameter);
            largest = std::max(largest, diameter);
            worst_flux = std::max(worst_flux, flux_error);
            worst_peak = std::max(worst_peak, peak_error);
        }
    }
    std::printf("disc from %.4f to %.4f degrees (0.53 authored), light within %.2f%%, peak within %.2f%% of the cpu\n", smallest, largest, worst_flux * 100.0, worst_peak * 100.0);
    JAGE_CHECK(smallest > 0.53 * 0.96 && largest < 0.53 * 1.04);
    JAGE_CHECK(largest - smallest < degrees_per_pixel);
    JAGE_CHECK(worst_flux < 0.03);
    JAGE_CHECK(worst_peak < 0.03);
}

namespace {
// the disc's light in the square of `size` pixels at column x0 of a frame `width` wide: the green above the sky's in a ring 34 to 44 px out
double disc_light(const std::vector<float>& px, std::uint32_t width, std::uint32_t x0, std::uint32_t size, double pixel) {
    const auto g = [&](int x, int y) { return static_cast<double>(px[(static_cast<std::size_t>(y) * width + x0 + static_cast<std::size_t>(x)) * 4 + 1]); };
    const int n = static_cast<int>(size);
    int cx = 0, cy = 0;
    for (int y = 0; y < n; ++y) for (int x = 0; x < n; ++x) if (g(x, y) > g(cx, cy)) { cx = x; cy = y; }
    std::vector<double> ring;
    for (int y = 0; y < n; ++y) for (int x = 0; x < n; ++x) { const double r = std::hypot(x - cx, y - cy); if (r > 34 && r < 44) ring.push_back(g(x, y)); }
    if (ring.empty()) return 0;
    std::nth_element(ring.begin(), ring.begin() + static_cast<std::ptrdiff_t>(ring.size() / 2), ring.end());
    const double sky = ring[ring.size() / 2];
    double flux = 0;
    for (int y = 0; y < n; ++y) for (int x = 0; x < n; ++x) if (std::hypot(x - cx, y - cy) <= 24) flux += (g(x, y) - sky) * pixel * pixel / kPi;
    return flux;
}
}  // namespace

// Acceptance (manual 38, "The sun and the moon"): each view's disc is the light through the air above its own camera: the first frame
// after a cut from 30 km to 2 m, and both halves of a split screen with one camera at each height, within 3 percent of the CPU's.
JAGE_TEST(sun_disc, every_view_takes_the_disc_through_the_air_above_its_own_camera) {
    Rig rig;
    if (!rig.open("weather-sun-disc-views-test")) return;
    constexpr std::uint32_t kSize = 256;
    constexpr float kFov = 5.0f;
    const double pixel = 2.0 * std::tan(static_cast<double>(kFov) * kPi / 360.0) / kSize;
    constexpr double kHour = 17.5;
    e::World w;
    const wk::StageEntities st = wk::build_stage(*rig.rnd, w, kHour, wk::WeatherPreset::Clear, wk::CloudTier::Layer);
    std::vector<e::Entity> drop;
    {
        e::Query q(w, e::QueryDesc{{e::type_id<rn::MeshRenderer>()}, {}, {}, {}, false});
        for (e::ChunkView& v : q.chunks()) for (std::uint32_t i = 0; i < v.count; ++i) drop.push_back(v.entities()[i]);
    }
    for (const e::Entity x : drop) w.destroy(x);
    wk::Weather& we = *w.get<wk::Weather>(st.weather);
    we.preset = wk::WeatherPreset::Custom;
    we.cloud_coverage = 0;
    we.cirrus = 0;
    w.get<wk::Sky>(st.sky)->exposure_ev100 = 15;
    rn::Camera& cam = *w.get<rn::Camera>(st.camera);
    cam.fov = kFov;
    cam.far_plane = 60000;
    const wk::Sky sky = *w.get_read<wk::Sky>(st.sky);
    const wk::Vec3 sun = wk::sun_direction(sky, kHour);
    const std::shared_ptr<const wk::AtmosphereTables> tables = wk::cached_tables(wk::atmosphere_of(sky, wk::resolve_quantized(*w.get_read<wk::Weather>(st.weather), 3000, 1000)));
    const auto want = [&](float height) { return static_cast<double>(sky.sun_illuminance * wk::display_scale(sky.exposure_ev100) * wk::transmittance_towards(*tables, height, sun).y); };
    std::vector<float> px;
    // a cut: 30 km, then the first frame at 2 m
    JAGE_CHECK(wk::place_camera(w, st, nullptr, wk::CaptureCamera::Sun, wk::kKeepAngle, wk::kKeepAngle, 30000));
    JAGE_CHECK(still(rig, w, small(kSize, kSize, 3), px));
    if (px.empty()) return;
    const double high = disc_light(px, kSize, 0, kSize, pixel);
    JAGE_CHECK(wk::place_camera(w, st, nullptr, wk::CaptureCamera::Sun, wk::kKeepAngle, wk::kKeepAngle, 2));
    JAGE_CHECK(draw(rig, w, small(kSize, kSize, 3), px));
    const double cut = disc_light(px, kSize, 0, kSize, pixel);
    // a split screen: the frame camera at 30 km on the left, a camera at 2 m on the right
    JAGE_CHECK(wk::place_camera(w, st, nullptr, wk::CaptureCamera::Sun, wk::kKeepAngle, wk::kKeepAngle, 30000));
    cam.viewport = {0, 0, 0.5f, 1};
    cam.priority = 1;
    const e::Entity low = w.create<Transform, rn::Camera>();
    *w.get<Transform>(low) = *w.get_read<Transform>(st.camera);
    w.get<Transform>(low)->position.y = 2;
    rn::Camera& lc = *w.get<rn::Camera>(low);
    lc = *w.get_read<rn::Camera>(st.camera);
    lc.viewport = {0.5f, 0, 0.5f, 1};
    lc.priority = 0;
    JAGE_CHECK(still(rig, w, small(2 * kSize, kSize, 3), px));
    const double left = disc_light(px, 2 * kSize, 0, kSize, pixel), right = disc_light(px, 2 * kSize, kSize, kSize, pixel);
    const double e_high = std::fabs(high / want(30000) - 1), e_cut = std::fabs(cut / want(2) - 1), e_left = std::fabs(left / want(30000) - 1), e_right = std::fabs(right / want(2) - 1);
    std::printf("the cpu's disc %.4f at 30 km, %.4f at 2 m; still at 30 km %.4f (%.2f%%), first frame after the cut %.4f (%.2f%%), split left %.4f (%.2f%%), right %.4f (%.2f%%)\n", want(30000), want(2), high,
                e_high * 100.0, cut, e_cut * 100.0, left, e_left * 100.0, right, e_right * 100.0);
    JAGE_CHECK(e_high < 0.03 && e_cut < 0.03 && e_left < 0.03 && e_right < 0.03);
}

// Acceptance (chapter 15, the environment bake): a presented sky is baked from the frame camera's view, whatever camera of the frame
// renders first: under a cloud layer seen through a fog layer, a split screen whose first camera stands 3000 m up bakes the frame camera's probe.
JAGE_TEST(bakes, the_frame_camera_bakes_the_sky_every_view_reads) {
    const auto ambient = [&](bool split, std::vector<float>& out) {
        Rig rig;
        if (!rig.open("weather-bake-owner-test")) return false;
        e::World w;
        const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 10, wk::WeatherPreset::Clear, wk::CloudTier::Layer);
        wk::Weather& we = *w.get<wk::Weather>(st.weather);
        we.preset = wk::WeatherPreset::Custom;
        we.cloud_coverage = 0.6f;
        we.cloud_density = 1;
        we.cirrus = 0;
        we.fog_layer_density = 0.0039f;
        we.fog_layer_height = 150;
        w.get<Transform>(st.camera)->position = {0, 2, 0};
        if (split) {
            rn::Camera& cam = *w.get<rn::Camera>(st.camera);
            cam.viewport = {0, 0, 0.5f, 1};
            cam.priority = 1;
            const rn::Camera frame_cam = cam;
            const Transform at = *w.get_read<Transform>(st.camera);
            const e::Entity high = w.create<Transform, rn::Camera>();
            *w.get<Transform>(high) = at;
            w.get<Transform>(high)->position.y = 3000;
            rn::Camera& hc = *w.get<rn::Camera>(high);
            hc = frame_cam;
            hc.viewport = {0.5f, 0, 0.5f, 1};
            hc.priority = 0;
        }
        std::vector<float> px;
        if (!still(rig, w, small(128, 64, 3), px)) return false;
        const std::span<const float, 28> sh = rig.rnd->ambient_probe();
        out.assign(sh.begin(), sh.end());
        return true;
    };
    std::vector<float> alone, split;
    if (!jage::test::create_native_device("weather-bake-owner-probe")) return;
    JAGE_CHECK(ambient(false, alone) && ambient(true, split));
    if (alone.size() != 28 || split.size() != 28) return;
    double worst = 0, largest = 0;
    for (std::size_t i = 0; i < 28; ++i) {
        worst = std::max(worst, static_cast<double>(std::fabs(split[i] - alone[i])));
        largest = std::max(largest, static_cast<double>(std::fabs(alone[i])));
    }
    std::printf("ambient probe: the frame camera alone against a split screen whose first camera is 3000 m up: largest difference %.4g of a largest term %.4g (alone %.4g %.4g %.4g, split %.4g %.4g %.4g)\n", worst, largest,
                static_cast<double>(alone[0]), static_cast<double>(alone[1]), static_cast<double>(alone[2]), static_cast<double>(split[0]), static_cast<double>(split[1]), static_cast<double>(split[2]));
    JAGE_CHECK(largest > 0 && worst <= 1e-3 * largest);
}

namespace {
// the GPU table against the CPU's for the same inputs: the worst and the 99.9th percentile of the texels' relative luminance error, over
// the texels above a thousandth of the table's brightest
struct TableAgreement { double worst = 0, p999 = 0, mean = 0; std::size_t texels = 0; };
TableAgreement agreement(const std::vector<float>& gpu, const std::vector<float>& cpu) {
    TableAgreement a;
    if (gpu.size() != cpu.size() || cpu.empty()) return a;
    const auto lum = [](const float* c) { return 0.2126 * static_cast<double>(c[0]) + 0.7152 * static_cast<double>(c[1]) + 0.0722 * static_cast<double>(c[2]); };
    double top = 0;
    for (std::size_t i = 0; i < cpu.size(); i += 3) top = std::max(top, lum(&cpu[i]));
    std::vector<double> errors;
    for (std::size_t i = 0; i < cpu.size(); i += 3) {
        const double want = lum(&cpu[i]);
        if (!(want > top * 1e-3)) continue;
        errors.push_back(std::fabs(lum(&gpu[i]) - want) / want);
    }
    if (errors.empty()) return a;
    std::sort(errors.begin(), errors.end());
    a.texels = errors.size();
    a.worst = errors.back();
    a.p999 = errors[std::min(errors.size() - 1, errors.size() * 999 / 1000)];
    for (const double e : errors) a.mean += e;
    a.mean /= static_cast<double>(errors.size());
    return a;
}
}  // namespace

// Acceptance (manual 38, "The sky-view table on the GPU"): the table the GPU builds is the CPU's for the same inputs, every view and light
// of the slices: noon, a low sun, night with the airglow, a fog layer, 3 km and 120 km up, an overcast's shade, haze with no level beam left.
JAGE_TEST(gpu_tables, the_gpu_table_is_the_cpus_for_the_same_inputs) {
    Rig rig;
    if (!rig.open("weather-gpu-tables-test")) return;
    struct Case { const char* name; double hours; float height, layer, coverage, moon_phase, ev100, haze = 0.0002f; };
    const Case cases[] = {{"noon", 12, 2, 0, 0, 0.5f, 15}, {"low sun", 17.4, 2, 0, 0, 0.5f, 12}, {"night, quarter moon", 23, 2, 0, 0, 0.25f, -4}, {"fog layer", 9, 2, 0.0039f, 0, 0.5f, 14.5f},
                          {"3 km", 15, 3000, 0, 0, 0.5f, 15}, {"120 km", 12, 120000, 0, 0, 0.5f, 15}, {"overcast", 11, 2, 0, 0.95f, 0.5f, 13},
                          {"thick haze over a fog layer", 9, 2, 0.0039f, 0, 0.5f, 14, 0.003f}};
    double worst_p999 = 0, worst = 0, worst_air = 0;
    for (const Case& c : cases) {
        e::World w;
        const wk::StageEntities st = wk::build_stage(*rig.rnd, w, c.hours, wk::WeatherPreset::Clear, wk::CloudTier::Layer);
        wk::Weather& we = *w.get<wk::Weather>(st.weather);
        we.preset = wk::WeatherPreset::Custom;
        we.cloud_coverage = c.coverage;
        we.cloud_density = 1;
        we.cirrus = 0;
        we.fog_density = c.haze;
        we.fog_layer_density = c.layer;
        we.fog_layer_height = 150;
        w.get<wk::Sky>(st.sky)->moon_phase = c.moon_phase;
        w.get<wk::Sky>(st.sky)->exposure_ev100 = c.ev100;
        w.get<Transform>(st.camera)->position = {0, c.height, 0};
        rn::RenderSettings s = small(64, 36, 3);
        s.sky_gpu_tables = true;
        std::vector<float> px, gpu, cpu;
        std::uint32_t tw = 0, th = 0;
        std::vector<float> gpu_air, cpu_air;
        JAGE_CHECK(still(rig, w, s, px) && wk::read_sky_table(*rig.rnd, gpu, tw, th) && wk::cpu_sky_table(*rig.rnd, cpu));
        JAGE_CHECK(wk::read_sky_table(*rig.rnd, gpu_air, tw, th, true) && wk::cpu_sky_table(*rig.rnd, cpu_air, true));
        const wk::RenderStats rs = wk::render_stats(*rig.rnd);
        JAGE_CHECK(rs.gpu_tables && rs.gpu_table_builds > 0);
        const TableAgreement a = agreement(gpu, cpu), air = agreement(gpu_air, cpu_air);
        std::printf("%s: the air, worst %.4f%%, 99.9th percentile %.4f%%\n", c.name, air.worst * 100.0, air.p999 * 100.0);
        JAGE_CHECK(air.texels > 1000 && air.p999 < 0.01);
        worst_air = std::max(worst_air, air.worst);
        std::printf("%s: %zu texels, relative luminance error worst %.4f%%, 99.9th percentile %.4f%%, mean %.5f%%; GPU %.4f ms\n", c.name, a.texels, a.worst * 100.0, a.p999 * 100.0, a.mean * 100.0, rs.table_gpu_ms);
        JAGE_CHECK(a.texels > 1000);
        worst_p999 = std::max(worst_p999, a.p999);
        worst = std::max(worst, a.worst);
    }
    std::printf("over the cases: 99.9th percentile %.4f%%, worst texel %.4f%%\n", worst_p999 * 100.0, worst * 100.0);
    JAGE_CHECK(worst_p999 < 0.01 && worst < 0.0004 && worst_air < 0.0004);
}

// Acceptance: no CPU table on a steady frame or while the sun moves: a sun crossing 7.5 degrees builds every changed frame's table on the
// GPU and none on the CPU, a still sky builds one; switched off, the CPU builds the table at the sun's steps and the GPU none.
JAGE_TEST(gpu_tables, twilight_has_no_isolated_step_on_either_table) {
    Rig rig;
    if (!rig.open("weather-twilight-test")) return;
    e::World w;
    const auto st = wk::build_stage(*rig.rnd, w, 18, wk::WeatherPreset::Custom, wk::CloudTier::Layer);
    auto& sky = *w.get<wk::Sky>(st.sky);
    sky.sun_peak_elevation = 90;
    sky.sun_illuminance = 110000;
    sky.moon_illuminance = 0;
    sky.exposure_ev100 = 4;
    w.get<wk::Weather>(st.weather)->cloud_coverage = 0;
    w.get<Transform>(st.camera)->position = {0, 2, 0};
    rn::RenderSettings s = small(64, 36, 3);
    s.sky_gpu_tables = true;
    std::vector<float> px, gpu, cpu;
    std::uint32_t width = 0, height = 0;
    const auto mean = [](const std::vector<float>& rgb) {
        double sum = 0;
        for (std::size_t k = 0; k < rgb.size(); k += 3)
            sum += 0.2126 * static_cast<double>(rgb[k]) + 0.7152 * static_cast<double>(rgb[k + 1]) + 0.0722 * static_cast<double>(rgb[k + 2]);
        return sum * 3 / static_cast<double>(rgb.size());
    };
    double values[2][181]{}, error = 0;
    for (int i = 0; i <= 180; ++i) {
        sky.time_of_day = 18.0f + static_cast<float>(i) / 150.0f;
        if (!draw(rig, w, s, px) || !wk::read_sky_table(*rig.rnd, gpu, width, height) || !wk::cpu_sky_table(*rig.rnd, cpu) ||
            gpu.empty() || gpu.size() != cpu.size()) { JAGE_CHECK(false); return; }
        values[0][i] = mean(cpu);
        values[1][i] = mean(gpu);
        error = std::max(error, std::abs(values[0][i] - values[1][i]) / std::max(values[0][i], 1e-12));
    }
    std::printf("twilight mean GPU to CPU relative error %.6g\n", error);
    JAGE_CHECK(error < 0.01);
    for (const auto& v : values) {
        const auto step = [&](int i) { return std::abs(v[i] - v[i - 1]); };
        double worst = 0;
        int at = 0;
        for (int i = 2; i < 180; ++i) {
            const double ratio = step(i) / std::max(std::min(step(i - 1), step(i + 1)), 1e-12);
            if (ratio > worst) { worst = ratio; at = i; }
        }
        std::printf("twilight worst step %.5g at %.1f degrees, means %.6g %.6g %.6g %.6g\n", worst, 0.1 * at,
                    v[std::max(0, at - 2)], v[std::max(0, at - 1)], v[at], v[at + 1]);
        JAGE_CHECK(v[0] > v[90] && v[90] > v[180] && worst <= 1.5);
    }
}

JAGE_TEST(gpu_tables, the_sun_moves_without_a_cpu_table) {
    Rig rig;
    if (!rig.open("weather-gpu-cadence-test")) return;
    const auto run = [&](bool gpu, float day_minutes, std::uint32_t& cpu_builds, std::uint32_t& gpu_builds, std::uint32_t& frames) {
        e::World w;
        const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 10, wk::WeatherPreset::Clear, wk::CloudTier::Layer);
        w.get<wk::Sky>(st.sky)->day_length_minutes = day_minutes;
        const wk::RenderStats before = wk::render_stats(*rig.rnd);
        frames = 0;
        for (double t = 0; t <= 30.0 + 1e-9; t += 0.25) {
            rn::RenderSettings s = small(64, 36, static_cast<float>(t));
            s.sky_gpu_tables = gpu;
            std::vector<float> px;
            if (!draw(rig, w, s, px)) return false;
            ++frames;
        }
        const wk::RenderStats after = wk::render_stats(*rig.rnd);
        cpu_builds = after.table_builds - before.table_builds;
        gpu_builds = after.gpu_table_builds - before.gpu_table_builds;
        return after.gpu_tables == gpu;
    };
    std::uint32_t cpu = 0, gpu = 0, frames = 0;
    JAGE_CHECK(run(true, 24, cpu, gpu, frames));
    std::printf("sun moving 7.5 degrees in 30 s, GPU tables: %u frames, %u CPU tables, %u GPU tables\n", frames, cpu, gpu);
    JAGE_CHECK(cpu == 0 && gpu == frames);
    JAGE_CHECK(run(true, 0, cpu, gpu, frames));
    std::printf("a still sky: %u frames, %u CPU tables, %u GPU tables\n", frames, cpu, gpu);
    JAGE_CHECK(cpu == 0 && gpu == 1);
    JAGE_CHECK(run(false, 24, cpu, gpu, frames));
    std::printf("switched off, the sun moving: %u frames, %u CPU tables, %u GPU tables\n", frames, cpu, gpu);
    JAGE_CHECK(cpu > 20 && cpu < frames && gpu == 0);
}

// Acceptance: a weather transition builds no atmosphere table in a frame after its first: each frame starts the next two stairs' on a
// worker, and the frame that reaches a stair finds it (an air no other test uses, so the cache holds none of its stairs).
JAGE_TEST(gpu_tables, a_transition_finds_its_stairs_built_ahead) {
    Rig rig;
    if (!rig.open("weather-prefetch-test")) return;
    e::World w;
    const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 14, wk::WeatherPreset::Clear, wk::CloudTier::Layer);
    w.get<wk::Sky>(st.sky)->turbidity = 1.37f;
    wk::Weather& we = *w.get<wk::Weather>(st.weather);
    we.target = wk::WeatherPreset::Storm;
    we.transition_seconds = 12;
    we.transition_start = 0;
    const std::uint32_t before = wk::tables_built_in_frame(), waited_before = wk::tables_waited_in_frame();
    std::uint32_t frames = 0, stairs = 0;
    double blend = -1;
    for (std::uint32_t i = 0; i <= 250; ++i) {
        const double t = 0.05 * i;
        std::vector<float> px;
        // frames at 30 a second of wall time, as a player shows them: a stair every third of a second
        const auto next = std::chrono::steady_clock::now() + std::chrono::milliseconds(33);
        if (!draw(rig, w, small(64, 36, static_cast<float>(t)), px)) break;
        std::this_thread::sleep_until(next);
        ++frames;
        const double b = static_cast<double>(wk::resolve_quantized(we, static_cast<std::uint64_t>(std::llround(t * 1000.0)), 1000).blend);
        if (b != blend) ++stairs;
        blend = b;
    }
    const std::uint32_t built = wk::tables_built_in_frame() - before, waited = wk::tables_waited_in_frame() - waited_before;
    std::printf("Clear to Storm over 12 s: %u frames, %u stairs, %u atmosphere tables built in a frame, %u waited for\n", frames, stairs, built, waited);
    JAGE_CHECK(frames == 251 && stairs >= 20);
    JAGE_CHECK(built == 1 && waited <= 1);
}

// a player's frame: it follows the one before it, 33 ms apart
bool follow(Rig& rig, e::World& w, float seconds, std::vector<float>& px) {
    const auto next = std::chrono::steady_clock::now() + std::chrono::milliseconds(33);
    rn::RenderSettings s = small(64, 36, seconds);
    s.environment_amortised = true;
    const bool drawn = draw(rig, w, s, px);
    std::this_thread::sleep_until(next);
    return drawn;
}
wk::Atmosphere air_of(e::World& w, const wk::StageEntities& st, float seconds) {
    return wk::atmosphere_of(*w.get_read<wk::Sky>(st.sky), wk::resolve_quantized(*w.get_read<wk::Weather>(st.weather), static_cast<std::uint64_t>(std::llround(static_cast<double>(seconds) * 1000.0)), 1000));
}

// Acceptance: a frame that follows another keeps the last air while a changed one builds, neither building nor waiting; a still shows its
// own air at once. The stairs of a route are compared with the same frames whose air was built beforehand.
JAGE_TEST(gpu_tables, a_changed_medium_never_builds_or_waits_in_the_frame) {
    Rig rig;
    if (!rig.open("weather-medium-frame-test")) return;
    e::World w;
    const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 14, wk::WeatherPreset::Clear, wk::CloudTier::Layer);
    w.get<wk::Sky>(st.sky)->turbidity = 1.46917f;
    wk::Weather& we = *w.get<wk::Weather>(st.weather);
    we.preset = wk::WeatherPreset::Custom;
    we.fog_layer_density = 0.0007f;
    std::vector<float> px;
    JAGE_CHECK(follow(rig, w, 0, px));
    const auto shown = [&] { return rig.rnd->frame_override().fog_layer[0]; };
    const auto waits = [&] { return rig.rnd->frame_override().environment_air_shown != rig.rnd->frame_override().environment_air; };
    JAGE_CHECK(shown() == 0.0007f && !waits());
    std::uint32_t built = wk::tables_built_in_frame();
    const std::uint32_t waited = wk::tables_waited_in_frame();
    we.fog_layer_density = 0.0031f;
    JAGE_CHECK(follow(rig, w, 0, px));
    // the cover of a loading screen reads this: the frame's sky is not yet the one that was asked for
    JAGE_CHECK(shown() == 0.0007f && waits());
    std::uint32_t frames = 1;
    jage::test::HangDeadline ready(30.0);
    for (; shown() != 0.0031f && ready.open(); ++frames) JAGE_CHECK(follow(rig, w, 0, px));
    JAGE_CHECK(shown() == 0.0031f && !waits());
    // an air that changes every frame moves on with each finished build
    const std::uint32_t before_moving = wk::tables_built_in_frame();
    std::uint32_t moves = 0;
    jage::test::HangDeadline moving_deadline(30.0);
    for (std::uint32_t i = 1; moves < 3 && moving_deadline.open(); ++i) {
        const float last = shown();
        we.fog_layer_density = 0.0031f + static_cast<float>(i) * 0.00001f;
        JAGE_CHECK(follow(rig, w, 0, px));
        if (shown() != last) ++moves;
    }
    JAGE_CHECK(moves == 3 && before_moving == built);
    JAGE_CHECK(wk::tables_built_in_frame() == built && wk::tables_waited_in_frame() == waited);
    // a still shows the air it is asked for
    we.fog_layer_density = 0.0019f;
    JAGE_CHECK(draw(rig, w, small(64, 36, 0), px));
    JAGE_CHECK(shown() == 0.0019f && wk::tables_built_in_frame() == ++built);

    constexpr std::uint32_t kFrames = 48, kStair = 12;
    const auto route = [&](const char* name, bool ahead, float turbidity, std::vector<std::vector<float>>& pictures, std::vector<float>& airs) {
        Rig r;
        if (!r.open(name)) return;
        e::World world;
        const wk::StageEntities stage = wk::build_stage(*r.rnd, world, 14, wk::WeatherPreset::Clear, wk::CloudTier::Layer);
        world.get<wk::Sky>(stage.sky)->turbidity = turbidity;
        for (std::uint32_t frame = 0; frame < kFrames; ++frame) {
            const float seconds = static_cast<float>(frame) / 60.0f;
            wk::Weather& medium = *world.get<wk::Weather>(stage.weather);
            medium.preset = wk::WeatherPreset::Custom;
            medium.fog_layer_density = 0.0008f + static_cast<float>(frame / kStair) * 0.0006f;
            world.get<Transform>(stage.camera)->position.y = 2.0f + static_cast<float>(frame) * 16.0f;
            if (ahead) (void)wk::cached_tables(air_of(world, stage, seconds));
            JAGE_CHECK(follow(r, world, seconds, px));
            pictures.push_back(px);
            airs.push_back(r.rnd->frame_override().fog_layer[0]);
        }
    };
    float turbidity = 1.78917f;
    jage::test::timing_bound("a route whose air changes", jage::test::Bound::Below, kStair, "frames behind", [&] {
        // an air of its own for each measurement: none of its tables is kept
        turbidity += 0.01f;
        std::vector<std::vector<float>> moving, exact;
        std::vector<float> moving_airs, exact_airs;
        route("weather-moving-medium-test", false, turbidity, moving, moving_airs);
        route("weather-exact-medium-test", true, turbidity, exact, exact_airs);
        std::uint32_t lag = 0;
        float largest = 0;
        if (moving.size() != kFrames || exact.size() != kFrames) return 0.0;
        for (std::uint32_t frame = 0, run = 0; frame < kFrames; ++frame) {
            run = moving_airs[frame] == exact_airs[frame] ? 0 : run + 1;
            lag = std::max(lag, run);
            for (std::size_t i = 0; i < px.size(); ++i) largest = std::max(largest, std::fabs(moving[frame][i] - exact[frame][i]));
        }
        std::printf("a changed air: on screen after %u frames; a route of %u frames: %u frames behind at most, largest pixel difference %.6f\n", frames, kFrames, lag, static_cast<double>(largest));
        return static_cast<double>(lag);
    });
}

// Acceptance: an air that changes every frame has one build on its way and no more, so the last one shows after the build in flight and
// its own, and a loading screen waits for the air of one frame, not for the newest.
JAGE_TEST(gpu_tables, an_air_that_changes_every_frame_queues_no_builds) {
    if (jage::jobs::started()) jage::jobs::stop();
    jage::jobs::start(2);
    {
        Rig rig;
        if (!rig.open("weather-restless-air-test")) return;
        e::World w;
        const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 14, wk::WeatherPreset::Clear, wk::CloudTier::Layer);
        w.get<wk::Sky>(st.sky)->turbidity = 1.61917f;
        wk::Weather& we = *w.get<wk::Weather>(st.weather);
        we.preset = wk::WeatherPreset::Custom;
        std::vector<float> px;
        rn::RenderSettings s = small(64, 36, 0);
        s.environment_amortised = true;
        const rn::FrameOverride& o = rig.rnd->frame_override();
        constexpr std::uint32_t kFrames = 120, kCover = 40;
        const std::uint32_t before = wk::tables_prefetched();
        std::uint32_t arrivals = 0, shown = 0, cover = 0, cover_builds = 0, cover_left = 0;
        bool covered = false;
        for (std::uint32_t frame = 0; frame < kFrames; ++frame) {
            we.fog_layer_density = 0.0021f + static_cast<float>(frame) * 0.00001f;
            JAGE_CHECK(draw(rig, w, s, px));
            if (frame > 0 && o.environment_air_shown != shown) ++arrivals;
            shown = o.environment_air_shown;
            if (frame == kCover) { covered = true; cover = o.environment_air; cover_builds = wk::tables_prefetched(); }
            if (covered && cover_left == 0 && shown >= cover) cover_left = wk::tables_prefetched() - cover_builds;
        }
        const std::uint32_t started = wk::tables_prefetched() - before, at_stop = wk::tables_prefetched();
        jage::test::HangDeadline last(30.0);
        while (o.environment_air_shown != o.environment_air && last.open()) {
            JAGE_CHECK(draw(rig, w, s, px));
            if (cover_left == 0 && o.environment_air_shown >= cover) cover_left = wk::tables_prefetched() - cover_builds;
        }
        const std::uint32_t after = wk::tables_prefetched() - at_stop;
        std::printf("an air changed in each of %u frames: %u builds, %u shown; %u builds after the last change; a screen's air after %u\n", kFrames, started, arrivals, after, cover_left);
        JAGE_CHECK(started <= arrivals + 1);
        JAGE_CHECK(o.fog_layer[0] == we.fog_layer_density && after <= 1);
        JAGE_CHECK(cover_left <= 2);
    }
    jage::jobs::stop();
}

// Acceptance (manual 38, "The table's cadence"): a fixed-rate run shows each air at the same frame whatever the workers did, on the GPU path and the
// CPU's: a jump, an air that changes every frame and a transition with one worker and with four.
JAGE_TEST(gpu_tables, a_fixed_rate_run_shows_each_air_at_the_same_frame) {
    constexpr std::uint32_t kFrames = 72, kJump = 5, kDue = 4;
    struct Run { std::vector<std::vector<float>> pictures; std::vector<std::uint32_t> airs; };
    const auto run = [&](unsigned workers, bool gpu, Run& out) {
        if (jage::jobs::started()) jage::jobs::stop();
        jage::jobs::start(workers);
        {
            Rig rig;
            if (!rig.open("weather-fixed-rate-air-test")) return;
            e::World w;
            const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 14, wk::WeatherPreset::Clear, wk::CloudTier::Layer);
            w.get<wk::Sky>(st.sky)->turbidity = gpu ? 1.71917f : 1.73917f;
            std::vector<float> px;
            for (std::uint32_t frame = 0; frame < kFrames; ++frame) {
                wk::Weather& we = *w.get<wk::Weather>(st.weather);
                we.preset = wk::WeatherPreset::Custom;
                we.fog_layer_density = frame < kJump ? 0.0007f : frame < 24 ? 0.0024f : 0.0024f + static_cast<float>(std::min(frame, 36u) - 24) * 0.0001f;
                if (frame == 48) { we.target = wk::WeatherPreset::Storm; we.transition_seconds = 2.0f; we.transition_start = 48; }
                rn::RenderSettings s = small(64, 36, static_cast<float>(frame) / 60.0f);
                s.sim_base_hz = 60;
                s.sim_step = frame;
                s.environment_amortised = s.fixed_frames = true;
                s.sky_gpu_tables = gpu;
                JAGE_CHECK(draw(rig, w, s, px));
                out.pictures.push_back(px);
                out.airs.push_back(rig.rnd->frame_override().environment_air_shown);
            }
        }
        jage::jobs::stop();
    };
    for (const bool gpu : {true, false}) {
        Run one, four;
        run(1, gpu, one);
        run(4, gpu, four);
        if (one.airs.size() != kFrames || four.airs.size() != kFrames) return;
        std::uint32_t shown = 0;
        for (std::uint32_t frame = 1; frame < kFrames; ++frame) shown += one.airs[frame] != one.airs[frame - 1] ? 1u : 0u;
        std::printf("%s path: %u airs shown over %u frames at the same frames with one worker and four: %s\n", gpu ? "GPU" : "CPU", shown, kFrames, one.airs == four.airs ? "yes" : "no");
        JAGE_CHECK(one.airs[kJump + kDue - 1] == one.airs[0] && one.airs[kJump + kDue] != one.airs[0]);
        JAGE_CHECK(shown >= 5 && one.airs == four.airs);
        JAGE_CHECK(one.pictures == four.pictures);
    }
}

// Acceptance (manual 38, "The table's cadence"): jage weather cycle's day: on the GPU path a moving sun builds GPU tables and no CPU
// table, with it off CPU tables, a transition's stairs come from the prefetch, and the report counts what it ran.
JAGE_TEST(gpu_tables, a_short_day_cycle_reports_its_frames_and_tables) {
    Rig rig;
    if (!rig.open("weather-cycle-test")) return;
    wk::CycleOptions o;
    o.world = false;
    o.hours = 0.1;
    o.transition_at = 0.03;
    o.transition_hours = 0.04;
    o.width = 160;
    o.height = 90;
    wk::CycleReport on, off;
    std::string error;
    JAGE_CHECK(wk::run_cycle(o, on, error));
    o.gpu_tables = false;
    JAGE_CHECK(wk::run_cycle(o, off, error));
    std::printf("a 6 minute day at 60 times: %llu frames; GPU path %u GPU tables, %u CPU, %u stairs built in a frame, %u waited for, median %.3f ms; CPU path %u CPU tables, worst table frame %.2f ms\n",
                static_cast<unsigned long long>(on.frames), on.gpu_tables, on.cpu_tables, on.built_in_frame, on.waited, on.median_ms, off.cpu_tables, off.worst_cpu_table_ms);
    JAGE_CHECK(on.frames == 360 && off.frames == 360);
    JAGE_CHECK(on.gpu_tables > 200 && on.cpu_tables == 0 && on.median_ms > 0 && on.worst_ms >= on.p99_ms && on.p99_ms >= on.median_ms);
    JAGE_CHECK(off.gpu_tables == 0 && off.cpu_tables > 0 && off.worst_cpu_table_ms > 0);
    JAGE_CHECK(on.built_in_frame <= 1);
}

namespace {
struct BakeRun { std::uint32_t frames = 0, bakes = 0, key_changes = 0, stair_changes = 0, table_builds = 0, maps_shown = 0; bool bake_without_key = false; };

// frames every quarter second for `seconds` on one world: how often the environment bakes, and whether each bake follows a new key
BakeRun bake_run(Rig& rig, e::World& w, double seconds) {
    BakeRun run;
    // a still's start: the world's weather map builds whole in the first frame, not over frames behind the last world's
    wk::reset_cloud_history(*rig.rnd);
    std::uint64_t key = 0, map = 0;
    double blend = -1;
    const std::uint32_t builds_before = wk::render_stats(*rig.rnd).table_builds;
    const wk::Weather* we = wk::find_weather(w);
    for (double t = 0; t <= seconds + 1e-9; t += 0.25) {
        std::vector<float> px;
        if (!draw(rig, w, small(64, 36, static_cast<float>(t)), px)) break;
        ++run.frames;
        const wk::RenderStats rs = wk::render_stats(*rig.rnd);
        if (run.frames > 1 && rs.cloud_map_hash != map) ++run.maps_shown;
        map = rs.cloud_map_hash;
        const bool changed = rs.sky_key != key;
        if (changed) ++run.key_changes;
        key = rs.sky_key;
        if (rig.rnd->stats().environment_baked) {
            ++run.bakes;
            if (!changed && run.frames > 1) run.bake_without_key = true;
        }
        if (we != nullptr) {
            const double b = static_cast<double>(wk::resolve_quantized(*we, static_cast<std::uint64_t>(std::llround(t * 1000.0)), 1000).blend);
            if (b != blend) ++run.stair_changes;
            blend = b;
        }
    }
    run.table_builds = wk::render_stats(*rig.rnd).table_builds - builds_before;
    return run;
}
}  // namespace

JAGE_TEST(bakes, returning_from_gpu_tables_bakes_only_the_replacement) {
    Rig rig;
    if (!rig.open("jage-weather-table-bake")) return;
    e::World w;
    const auto st = wk::build_stage(*rig.rnd, w, 10, wk::WeatherPreset::Clear, wk::CloudTier::Layer);
    auto& sky = *w.get<wk::Sky>(st.sky);
    rn::RenderSettings s = small(64, 36, 0);
    s.environment_amortised = true;
    s.sky_gpu_tables = false;
    std::vector<float> px;
    if (!draw(rig, w, s, px)) { JAGE_CHECK(false); return; }
    for (const bool interrupted : {false, true}) {
        const auto old_key = wk::render_stats(*rig.rnd).sky_key;
        if (interrupted) {
            sky.time_of_day = 11;
            if (!draw(rig, w, s, px)) { JAGE_CHECK(false); return; }
            JAGE_CHECK(wk::render_stats(*rig.rnd).table_pending);
        }
        s.sky_gpu_tables = true;
        sky.time_of_day = 12;
        for (int i = 0; i < 32; ++i) if (!draw(rig, w, s, px)) { JAGE_CHECK(false); return; }
        const auto gpu = wk::render_stats(*rig.rnd);
        JAGE_CHECK(gpu.gpu_tables && gpu.sky_key != old_key && !rig.rnd->stats().environment_baked);
        s.sky_gpu_tables = false;
        sky.time_of_day = interrupted ? 15.0f : 14.0f;
        unsigned starts = 0, pending = 0, stale = 0;
        jage::test::HangDeadline wait(30.0);
        bool switched = false;
        while (wait.open()) {
            if (!draw(rig, w, s, px)) { JAGE_CHECK(false); return; }
            const auto now = wk::render_stats(*rig.rnd);
            if (now.table_pending) {
                ++pending;
                if (now.sky_key != gpu.sky_key) ++stale;
            }
            const auto& stats = rig.rnd->stats();
            if (stats.environment_bake_started) ++starts;
            if (!now.table_pending && stats.environment_switched && !stats.environment_baked) { switched = true; break; }
        }
        const auto cpu = wk::render_stats(*rig.rnd);
        std::printf("    GPU to CPU, interrupted %d: %u frames pending, %u with a stale bake key, %u bake starts\n", interrupted, pending, stale, starts);
        JAGE_CHECK(switched && !cpu.gpu_tables && cpu.sky_key != old_key && cpu.sky_key != gpu.sky_key);
        JAGE_CHECK(pending > 0 && stale == 0 && starts == 1);
    }
}

// Acceptance: the image-based light rebakes only on the weather's staircase or a step of the sun: a static sky bakes once, a 12 second
// transition from Clear to Storm bakes at most once per stair (24 and the first), a moving sun a bounded number of times.
JAGE_TEST(bakes, the_environment_rebakes_on_the_staircase_and_the_sun_steps_only) {
    Rig rig;
    if (!rig.open("weather-bakes-test")) return;
    {
        e::World w;
        (void)wk::build_stage(*rig.rnd, w, 14, wk::WeatherPreset::Rain, wk::CloudTier::Layer);
        const BakeRun run = bake_run(rig, w, 5);
        std::printf("static sky: %u frames, %u bakes, %u table builds\n", run.frames, run.bakes, run.table_builds);
        JAGE_CHECK(run.frames == 21);
        JAGE_CHECK(run.bakes == 1);
        JAGE_CHECK(!run.bake_without_key);
    }
    {
        e::World w;
        const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 14, wk::WeatherPreset::Clear, wk::CloudTier::Layer);
        wk::Weather& we = *w.get<wk::Weather>(st.weather);
        we.target = wk::WeatherPreset::Storm;
        we.transition_seconds = 12;
        we.transition_start = 0;
        const BakeRun run = bake_run(rig, w, 12);
        std::printf("Clear to Storm over 12 s: %u frames, %u bakes, %u key changes, %u stairs, %u table builds, %u maps shown\n", run.frames, run.bakes, run.key_changes,
                    run.stair_changes, run.table_builds, run.maps_shown);
        JAGE_CHECK(run.frames == 49);
        JAGE_CHECK(run.bakes == run.key_changes && !run.bake_without_key);
        // a stair or a newly shown weather map (the layer's cells) rebakes; a map takes 16 frames to build
        JAGE_CHECK(run.maps_shown <= run.frames / 16 + 1 && run.bakes <= wk::kTransitionSteps + 1 + run.maps_shown);
        JAGE_CHECK(run.bakes + 1 >= run.stair_changes / 2 && run.bakes >= 10);
        JAGE_CHECK(run.table_builds <= run.bakes);
    }
    {
        e::World w;
        const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 10, wk::WeatherPreset::Clear, wk::CloudTier::Layer);
        w.get<wk::Sky>(st.sky)->day_length_minutes = 24;   // one hour of the day per real minute: the sun moves 7.5 degrees in the 30 seconds
        const BakeRun run = bake_run(rig, w, 30);
        std::printf("sun moving 7.5 degrees in 30 s: %u frames, %u bakes, %u table builds\n", run.frames, run.bakes, run.table_builds);
        JAGE_CHECK(run.frames == 121);
        JAGE_CHECK(run.bakes == run.key_changes && !run.bake_without_key);
        JAGE_CHECK(run.bakes >= 20 && run.bakes <= 2 * 30 + 2);
        JAGE_CHECK(run.bakes < run.frames / 2);
        // a quarter moon below the horizon by day keys nothing: the same bakes
        e::World wq;
        const wk::StageEntities sq = wk::build_stage(*rig.rnd, wq, 10, wk::WeatherPreset::Clear, wk::CloudTier::Layer);
        wq.get<wk::Sky>(sq.sky)->day_length_minutes = 24;
        wq.get<wk::Sky>(sq.sky)->moon_phase = 0.25f;
        const BakeRun quarter = bake_run(rig, wq, 30);
        std::printf("the same with a quarter moon: %u bakes, %u table builds\n", quarter.bakes, quarter.table_builds);
        JAGE_CHECK(quarter.bakes == run.bakes && quarter.table_builds == run.table_builds);
    }
}

// Acceptance: both cloud tiers draw: the layer is the sky's, the volumetric a pass of its own, and each changes the sky against a world
// without clouds; the opaque ground and buildings keep their light between the tiers.
JAGE_TEST(tiers, the_layer_and_the_volumetric_clouds_both_draw) {
    Rig rig;
    if (!rig.open("weather-tiers-test")) return;
    const rn::RenderSettings s = small(128, 72, 40);
    std::vector<float> none, layer, volumetric;
    std::uint32_t passes[3] = {0, 0, 0};
    wk::RenderStats rs[3];
    bool probe_finite = true;
    for (int i = 0; i < 3; ++i) {
        e::World w;
        const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 10, wk::WeatherPreset::Overcast, i == 2 ? wk::CloudTier::Volumetric : wk::CloudTier::Layer);
        if (i == 0) {
            wk::Weather& we = *w.get<wk::Weather>(st.weather);
            we.preset = wk::WeatherPreset::Custom;
            we.cloud_coverage = 0;
            we.cirrus = 0;
            we.cloud_density = 0.5f;
        }
        std::vector<float>& out = i == 0 ? none : i == 1 ? layer : volumetric;
        JAGE_CHECK(still(rig, w, s, out));
        passes[i] = rig.rnd->stats().feature_passes;
        rs[i] = wk::render_stats(*rig.rnd);
        // the bake of a sky whose table was rebuilt in its frame read the copy half done (Metal): NaN in the ambient probe, a lit pixel at 250 times the light
        bool finite = true;
        for (const float v : rig.rnd->ambient_probe()) finite = finite && std::isfinite(v);
        JAGE_CHECK(finite);
        probe_finite = probe_finite && finite;
    }
    if (none.empty() || layer.empty() || volumetric.empty()) return;
    std::printf("feature passes: none %u, layer %u, volumetric %u; ambient probes finite %s\n", passes[0], passes[1], passes[2], probe_finite ? "yes" : "no");
    JAGE_CHECK(!rs[0].layer_clouds && !rs[0].volumetric_clouds);
    JAGE_CHECK(rs[1].layer_clouds && !rs[1].volumetric_clouds);
    JAGE_CHECK(!rs[2].layer_clouds && rs[2].volumetric_clouds);
    JAGE_CHECK(passes[2] > passes[1] && passes[1] == passes[0] + 1);  // the layer's own pass draws its shadow map
    const double layer_changed = changed_share(layer, none, s.width, 0, s.height / 3, 0.05f);
    const double volumetric_changed = changed_share(volumetric, none, s.width, 0, s.height / 3, 0.05f);
    const double tiers_differ = changed_share(layer, volumetric, s.width, 0, s.height / 3, 0.05f);
    std::printf("sky rows changed against a cloudless sky: layer %.1f%%, volumetric %.1f%%; the tiers differ in %.1f%%\n", layer_changed * 100.0, volumetric_changed * 100.0, tiers_differ * 100.0);
    JAGE_CHECK(layer_changed > 0.2);
    JAGE_CHECK(volumetric_changed > 0.2);
    JAGE_CHECK(tiers_differ > 0.05);
    // a building pixel in front of the sky: the clouds are composited behind it
    const float* b_layer = texel(layer, s.width, 42, 54);
    const float* b_volumetric = texel(volumetric, s.width, 42, 54);
    const float ratio = luminance(b_volumetric) / std::max(luminance(b_layer), 1e-6f);
    std::printf("building pixel: none %.4f layer %.4f volumetric %.4f (ratio %.3f)\n", static_cast<double>(luminance(texel(none, s.width, 42, 54))), static_cast<double>(luminance(b_layer)), static_cast<double>(luminance(b_volumetric)), static_cast<double>(ratio));
    JAGE_CHECK(ratio > 0.7f && ratio < 1.4f);
}

namespace {
// the rotation taking -z (where cameras look) to `f`: yaw, then pitch, no roll
jage::schema::Quat look_along(wk::Vec3 f) {
    const float yaw = std::atan2(-f.x, -f.z), pitch = std::asin(std::clamp(f.y, -1.0f, 1.0f));
    const float cy = std::cos(yaw / 2), sy = std::sin(yaw / 2), cp = std::cos(pitch / 2), sp = std::sin(pitch / 2);
    return {cy * sp, sy * cp, -sy * sp, cy * cp};
}
// the Sea scene's fog in the meaning of the Weather's one medium: 0.00027 per metre at sea level, about 13 km of visibility (its Sea scene's
// 0.006 was the opaques' fog alone; as the medium it is a sea fog of 650 m)
constexpr float kFloodFog = 0.00027f;
// the EV100 a camera picks for a sun this many degrees up: 11 at the horizon, 13.5 at 6, 14.5 at 20, 15 from 40
float day_ev100(double elevation) {
    const double table[][2] = {{0, 11}, {6, 13.5}, {20, 14.5}, {40, 15}};
    if (elevation <= 0) return 11;
    for (std::size_t i = 1; i < std::size(table); ++i)
        if (elevation <= table[i][0]) return static_cast<float>(table[i - 1][1] + (table[i][1] - table[i - 1][1]) * (elevation - table[i - 1][0]) / (table[i][0] - table[i - 1][0]));
    return 15;
}
// The river-map game's sky (its Sea scene), at 17:00 unless told: the arc turned 90 degrees, Custom weather with its clouds and sea fog
void flood_look(wk::Sky& sky, wk::Weather& we, float coverage, float fog, double hours = 17) {
    sky.sun_azimuth = 90;
    sky.sun_peak_elevation = 45;
    sky.exposure_ev100 = day_ev100(std::asin(std::clamp(static_cast<double>(wk::sun_direction(sky, hours).y), -1.0, 1.0)) * 180.0 / kPi);
    we.preset = wk::WeatherPreset::Custom;
    we.cloud_coverage = coverage;
    we.cloud_density = 0.5f;
    we.cirrus = 0;
    we.fog_density = fog;
    we.wind_speed = 6;
    we.wind_direction = 40;
}
// the camera 3 m up and 4.7 km out at 58 degrees, aimed 7.5 degrees up under the sun (3 degrees above the centre)
constexpr float kFloodCamera[3] = {-300, 3, 4700};
wk::Vec3 flood_forward() {
    wk::Sky sky;
    wk::Weather we;
    flood_look(sky, we, 0, 0);
    const wk::Vec3 sun = wk::sun_direction(sky, 17);
    const float tilt = 7.5f * static_cast<float>(kPi) / 180.0f, flat = std::sqrt(sun.x * sun.x + sun.z * sun.z);
    return {sun.x / flat * std::cos(tilt), std::sin(tilt), sun.z / flat * std::cos(tilt)};
}
// the view ray through a pixel of that camera at 1280 x 720, as the cloud march forms it; `f` its aim
wk::Vec3 flood_ray(std::uint32_t x, std::uint32_t y, const wk::Vec3& f = flood_forward()) {
    const float rl = std::sqrt(f.z * f.z + f.x * f.x);
    const wk::Vec3 right{-f.z / rl, 0, f.x / rl}, up{right.y * f.z - right.z * f.y, right.z * f.x - right.x * f.z, right.x * f.y - right.y * f.x};
    const float tan_y = std::tan(29.0f * static_cast<float>(kPi) / 180.0f), tan_x = tan_y * 1280.0f / 720.0f;
    const float nx = (static_cast<float>(x) + 0.5f) / 1280.0f * 2.0f - 1.0f, ny = 1.0f - (static_cast<float>(y) + 0.5f) / 720.0f * 2.0f;
    const wk::Vec3 r{f.x + right.x * tan_x * nx + up.x * tan_y * ny, f.y + right.y * tan_x * nx + up.y * tan_y * ny, f.z + right.z * tan_x * nx + up.z * tan_y * ny};
    const float l = std::sqrt(r.x * r.x + r.y * r.y + r.z * r.z);
    return {r.x / l, r.y / l, r.z / l};
}
// the aim away from the sun: the flood scene's turned about, 14 degrees up
wk::Vec3 flood_away() {
    const wk::Vec3 f = flood_forward();
    const float y = f.y + 0.12f, l = std::sqrt(f.x * f.x + y * y + f.z * f.z);
    return {-f.x / l, y / l, -f.z / l};
}
// the camera keeps its 17:00 aim at every hour
struct FloodView { float coverage = 0.35f; bool at_sun = false; const float* background = nullptr; float fog = kFloodFog; double hours = 17; };
wk::StageEntities flood_world(Rig& rig, e::World& w, const FloodView& v) {
    const wk::StageEntities st = wk::build_stage(*rig.rnd, w, v.hours, wk::WeatherPreset::Custom, wk::CloudTier::Volumetric);
    wk::Sky& sky = *w.get<wk::Sky>(st.sky);
    flood_look(sky, *w.get<wk::Weather>(st.weather), v.coverage, v.fog, v.hours);
    w.get<Transform>(st.camera)->position = {kFloodCamera[0], kFloodCamera[1], kFloodCamera[2]};
    w.get<Transform>(st.camera)->rotation = look_along(v.at_sun ? wk::sun_direction(sky, v.hours) : flood_forward());
    rn::Camera& cam = *w.get<rn::Camera>(st.camera);
    cam.fov = 58;
    cam.far_plane = 50000;
    if (v.background != nullptr) {
        // the clear colour is a scene value the camera exposes: this one shows as the background at the Sky's EV100
        const float k = static_cast<float>(std::exp2(static_cast<double>(sky.exposure_ev100) - rn::kReferenceEv100));
        cam.clear_flags = rn::CameraClearFlags::SolidColor;
        cam.clear_color = {v.background[0] * k, v.background[1] * k, v.background[2] * k, 1};
    }
    return st;
}
rn::RenderSettings flood_settings() {
    rn::RenderSettings s = small(1280, 720, 40);
    s.light_shafts = false;  // the clouds' own light and edges
    return s;
}
bool flood_frame(Rig& rig, const FloodView& v, std::vector<float>& px) {
    e::World w;
    (void)flood_world(rig, w, v);
    return converged(rig, w, flood_settings(), px);
}
// the optical depth of an exponential layer over a straight ray (aerial.slang's layer_depth, in double)
double layer_depth(double y0, double dir_y, double t, double h) {
    const double x = dir_y * t / h;
    return std::exp(-std::max(y0, 0.0) / h) * t * (std::fabs(x) < 1e-6 ? 1.0 : (1.0 - std::exp(-x)) / x);
}
// the aerosol's extinction at sea level the sky takes from a weather
double aerosol_of(const wk::Sky& sky, const wk::ResolvedWeather& rw) {
    const wk::Atmosphere a = wk::atmosphere_of(sky, rw);
    return a.mie_scattering + a.mie_absorption;
}
constexpr float kBlack[3] = {0, 0, 0}, kWhite[3] = {1, 1, 1};
// a cloud pixel's opacity from the frames over black and white
float opacity_at(const std::vector<float>& black, const std::vector<float>& white, std::uint32_t x, std::uint32_t y) {
    return 1.0f - (luminance(texel(white, 1280, x, y)) - luminance(texel(black, 1280, x, y)));
}
std::vector<float> opacity_of(const std::vector<float>& black, const std::vector<float>& white) {
    std::vector<float> o(std::size_t{1280} * 720);
    for (std::uint32_t y = 0; y < 720; ++y)
        for (std::uint32_t x = 0; x < 1280; ++x) o[std::size_t{y} * 1280 + x] = opacity_at(black, white, x, y);
    return o;
}
// the sky's layer clouds over its gradient: each pixel's luminance against the mean of the 129 pixels of its row around it, less 1
std::vector<float> detail_of(const std::vector<float>& px) {
    constexpr std::uint32_t W = 1280, kHalf = 64;
    std::vector<float> d(std::size_t{W} * 720);
    std::vector<double> sum(W + 1, 0.0);
    for (std::uint32_t y = 0; y < 720; ++y) {
        for (std::uint32_t x = 0; x < W; ++x) sum[x + 1] = sum[x] + static_cast<double>(luminance(texel(px, W, x, y)));
        for (std::uint32_t x = 0; x < W; ++x) {
            const std::uint32_t lo = x < kHalf ? 0 : x - kHalf, hi = std::min(W, x + kHalf + 1);
            const double mean = (sum[hi] - sum[lo]) / static_cast<double>(hi - lo);
            d[std::size_t{y} * W + x] = static_cast<float>((sum[x + 1] - sum[x]) / std::max(mean, 1e-9) - 1.0);
        }
    }
    return d;
}
// the shift that best carries row y of `a` onto `b` (b at x + lag against a at x) within `reach` pixels, its correlation added to
// `total` per shift; false for a row without clouds
bool row_lag(const std::vector<float>& a, const std::vector<float>& b, std::uint32_t y, int reach, int& lag, std::vector<double>& total) {
    constexpr int W = 1280;
    std::vector<double> ra(W), rb(W);
    double ma = 0, mb = 0;
    for (int x = 0; x < W; ++x) {
        ra[static_cast<std::size_t>(x)] = static_cast<double>(a[static_cast<std::size_t>(y) * W + static_cast<std::size_t>(x)]);
        rb[static_cast<std::size_t>(x)] = static_cast<double>(b[static_cast<std::size_t>(y) * W + static_cast<std::size_t>(x)]);
        ma += ra[static_cast<std::size_t>(x)];
        mb += rb[static_cast<std::size_t>(x)];
    }
    double va = 0;
    for (std::size_t x = 0; x < W; ++x) {
        ra[x] -= ma / W;
        rb[x] -= mb / W;
        va += ra[x] * ra[x];
    }
    if (va / W < 1e-3) return false;
    double best = -1e300;
    for (int l = -reach; l <= reach; ++l) {
        double c = 0;
        for (int x = reach; x + reach < W; ++x) c += ra[static_cast<std::size_t>(x)] * rb[static_cast<std::size_t>(x + l)];
        total[static_cast<std::size_t>(l + reach)] += c;
        if (c > best) { best = c; lag = l; }
    }
    return true;
}
// the Sea scene's clouds' opacity per pixel, `frames` frames after a history reset (1: the tent of a first frame), at half or full resolution
bool flood_opacity(Rig& rig, std::uint32_t frames, bool full, std::vector<float>& opacity) {
    std::vector<float> px[2];
    wk::set_cloud_full_resolution(*rig.rnd, full);
    for (int k = 0; k < 2; ++k) {
        e::World w;
        FloodView v;
        v.background = k == 0 ? kBlack : kWhite;
        (void)flood_world(rig, w, v);
        if (!converged(rig, w, small(1280, 720, 40), px[k], frames)) return false;
    }
    wk::set_cloud_full_resolution(*rig.rnd, false);
    opacity = opacity_of(px[0], px[1]);
    return true;
}
// the 10 to 90 percent rise of the opacity across the edge whose half crossing lies within 3 pixels of x in row y (`rising`: the opacity
// grows with x), in pixels; negative without that crossing or without both levels within 12 pixels of it
double edge_width(const std::vector<float>& opacity, int x, int y, bool rising) {
    const float* row = &opacity[static_cast<std::size_t>(y) * 1280];
    auto inside = [](int i) { return i >= 0 && i < 1280; };
    auto at = [&](int i) { return static_cast<double>(rising ? row[i] : 1.0f - row[i]); };
    int c = -1;
    for (int d = 0; d <= 3 && c < 0; ++d)
        for (const int i : {x - d, x + d})
            if (c < 0 && inside(i) && inside(i + 1) && at(i) < 0.5 && at(i + 1) >= 0.5) c = i;
    if (c < 0) return -1;
    double low = 0, high = 0;
    bool found_low = false, found_high = false;
    for (int i = c; i >= c - 12 && !found_low; --i) {
        if (!inside(i)) return -1;
        if (at(i) <= 0.1) { low = i + (0.1 - at(i)) / std::max(1e-6, at(i + 1) - at(i)); found_low = true; }
    }
    for (int j = c + 1; j <= c + 13 && !found_high; ++j) {
        if (!inside(j)) return -1;
        if (at(j) >= 0.9) { high = (j - 1) + (0.9 - at(j - 1)) / std::max(1e-6, at(j) - at(j - 1)); found_high = true; }
    }
    return found_low && found_high ? high - low : -1;
}
// where the opacity of row y crosses one half between x and x + 1, as a fraction of a pixel past x
double half_crossing(const std::vector<float>& opacity, int x, int y) {
    const std::size_t i = static_cast<std::size_t>(y) * 1280 + static_cast<std::size_t>(x);
    const double a = static_cast<double>(opacity[i]), b = static_cast<double>(opacity[i + 1]);
    return x + (0.5 - a) / (b - a);
}
// a direction turned about the vertical by `degrees`
wk::Vec3 yawed(wk::Vec3 f, float degrees) {
    const float a = degrees * static_cast<float>(kPi) / 180.0f, c = std::cos(a), sn = std::sin(a);
    return {f.x * c + f.z * sn, f.y, -f.x * sn + f.z * c};
}
// an unlit material of one grey
std::uint32_t unlit_material(Rig& rig, const char* key, float c) {
    if (const std::uint32_t had = rig.rnd->materials().find(key); had != 0xFFFFFFFFu) return had;
    rn::GpuMaterial m;
    m.sampler = rig.rnd->textures().sampler();
    m.base_color[0] = m.base_color[1] = m.base_color[2] = c;
    m.flags = rn::kUnlit;
    return rig.rnd->materials().add(key, m, "Lit", false, false);
}
// An unlit black plate on the building's face isolates the air in front.
void add_fog_plate(Rig& rig, e::World& w) {
    const e::Entity plate = w.create<Transform, rn::MeshRenderer>();
    w.get<Transform>(plate)->position = {-6, 15, -248};
    w.get<Transform>(plate)->scale = {22, 30, 1};
    rn::MeshRenderer& mr = *w.get<rn::MeshRenderer>(plate);
    mr.mesh.id = 9000041;
    mr.material.id = 9000042;
    rig.rnd->bind_mesh(mr.mesh.id, rig.rnd->meshes().find("weather/cube"));
    rig.rnd->bind_material(mr.material.id, unlit_material(rig, "weather-test/fog-black", 0.0f));
}
// a tower 40 m wide and 200 m tall, 600 m out and 6 degrees left of the Sea scene's aim: an opaque silhouette across the clouds
void add_tower(Rig& rig, e::World& w, std::uint32_t material) {
    const wk::Vec3 f = yawed(flood_forward(), -6);
    const float l = std::sqrt(f.x * f.x + f.z * f.z);
    const e::Entity e = w.create<Transform, rn::MeshRenderer>();
    w.get<Transform>(e)->position = {kFloodCamera[0] + f.x / l * 600.0f, 100, kFloodCamera[2] + f.z / l * 600.0f};
    w.get<Transform>(e)->rotation = look_along({f.x / l, 0, f.z / l});
    w.get<Transform>(e)->scale = {40, 200, 40};
    rn::MeshRenderer* mr = w.get<rn::MeshRenderer>(e);
    mr->mesh.id = 9000011;
    mr->material.id = 9000100 + static_cast<std::uint64_t>(material);
    rig.rnd->bind_mesh(mr->mesh.id, rig.rnd->meshes().find("weather/cube"));
    rig.rnd->bind_material(mr->material.id, material);
}

// The converged 720p frames of the Sea scene's clouds that the cases of cloud_light share: one renderer, each frame drawn on first use.
// the far band's frames at a cover whose cells reach across the band (at the scene's 0.35 its smooth pixels lie within 11.1 to 11.3 km)
constexpr float kFarBandCoverage = 0.75f;
enum class CloudFrame : std::size_t { Black, White, OwnLight, ClearBlack, ClearWhite, FogBlack, FogWhite, Hits, FarBlack, FarWhite, FarHits, Disc, Count };
struct CloudShared {
    Rig rig;
    bool tried = false, open = false;
    std::vector<float> px[static_cast<std::size_t>(CloudFrame::Count)];
    bool drawn[static_cast<std::size_t>(CloudFrame::Count)] = {};
};
std::unique_ptr<CloudShared> g_cloud;
CloudShared* cloud_shared() {
    if (!g_cloud) g_cloud = std::make_unique<CloudShared>();
    CloudShared& c = *g_cloud;
    if (!c.tried) {
        c.tried = true;
        c.open = c.rig.open("weather-cloud-light-test");
        JAGE_CHECK(c.open || !c.rig.dev);  // a device whose renderer does not start fails the suite
    }
    return c.open ? &c : nullptr;
}
const std::vector<float>& cloud_frame(CloudShared& c, CloudFrame frame) {
    const auto i = static_cast<std::size_t>(frame);
    if (c.drawn[i]) return c.px[i];
    c.drawn[i] = true;
    FloodView v;
    wk::CloudDebug debug = wk::CloudDebug::Off;
    switch (frame) {
    case CloudFrame::Black: v.background = kBlack; break;
    case CloudFrame::White: v.background = kWhite; break;
    case CloudFrame::OwnLight: v.background = kBlack; debug = wk::CloudDebug::OwnLight; break;
    case CloudFrame::ClearBlack: v.fog = 0; v.background = kBlack; debug = wk::CloudDebug::AerialTransmittance; break;
    case CloudFrame::ClearWhite: v.fog = 0; v.background = kWhite; debug = wk::CloudDebug::AerialTransmittance; break;
    case CloudFrame::FogBlack: v.background = kBlack; debug = wk::CloudDebug::AerialTransmittance; break;
    case CloudFrame::FogWhite: v.background = kWhite; debug = wk::CloudDebug::AerialTransmittance; break;
    case CloudFrame::Hits: v.background = kBlack; debug = wk::CloudDebug::HitDistance; break;
    case CloudFrame::FarBlack: v.coverage = kFarBandCoverage; v.background = kBlack; debug = wk::CloudDebug::AerialTransmittance; break;
    case CloudFrame::FarWhite: v.coverage = kFarBandCoverage; v.background = kWhite; debug = wk::CloudDebug::AerialTransmittance; break;
    case CloudFrame::FarHits: v.coverage = kFarBandCoverage; v.background = kBlack; debug = wk::CloudDebug::HitDistance; break;
    case CloudFrame::Disc: v.coverage = 0; v.at_sun = true; break;
    case CloudFrame::Count: break;
    }
    wk::set_cloud_debug(*c.rig.rnd, debug);
    const bool ok = flood_frame(c.rig, v, c.px[i]);
    wk::set_cloud_debug(*c.rig.rnd, wk::CloudDebug::Off);
    JAGE_CHECK(ok);
    if (!ok) c.px[i].clear();
    return c.px[i];
}
}  // namespace

// Bug: the volumetric clouds and the rain drew over the Scene view's normals, unlit and lighting views. A view of the surfaces is the same picture
// under clouds and rain as without a sky's weather.
JAGE_TEST(tiers, a_view_of_the_surfaces_has_no_clouds_and_no_rain_over_it) {
    Rig rig;
    if (!rig.open("weather-view-test")) return;
    rn::RenderSettings s = small(128, 72, 40);
    std::vector<float> clear, weather;
    std::uint32_t passes[2] = {0, 0};
    for (int i = 0; i < 2; ++i) {
        e::World w;
        const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 10, wk::WeatherPreset::Overcast, wk::CloudTier::Volumetric);
        wk::Weather& we = *w.get<wk::Weather>(st.weather);
        we.preset = wk::WeatherPreset::Custom;
        we.cloud_coverage = i == 0 ? 0.0f : 0.9f;
        we.cirrus = 0;
        we.cloud_density = 0.5f;
        we.rain = i == 0 ? 0.0f : 1.0f;
        s.debug_view = 0;
        std::vector<float> lit;
        JAGE_CHECK(still(rig, w, s, lit) && wk::render_stats(*rig.rnd).volumetric_clouds == (i == 1) && wk::render_stats(*rig.rnd).rain == (i == 1));
        s.debug_view = 2;
        JAGE_CHECK(still(rig, w, s, i == 0 ? clear : weather));
        passes[i] = rig.rnd->stats().feature_passes;
    }
    if (clear.empty() || weather.size() != clear.size()) { JAGE_CHECK(false); return; }
    // the surfaces: the horizon runs through row 54 of 72, where the sky still stands beside the hills
    std::size_t changed = 0;
    for (std::size_t i = std::size_t{s.width} * (s.height * 3 / 4 + 1) * 4; i < clear.size(); ++i) changed += clear[i] != weather[i] ? 1u : 0u;
    std::printf("feature passes in view 2: clear %u, clouds and rain %u; %zu values of the ground differ\n", passes[0], passes[1], changed);
    JAGE_CHECK(passes[1] <= passes[0] + 1 && changed == 0);  // the clouds' shadow map, for the views that light the surfaces
}

// Acceptance (the river-map game's sea): in sea fog the volumetric clouds keep their shape and light, sinking into the haze as far as the Weather's medium
// dims them; a backlit edge next to the sun glows above the cloud's body, more within 2 degrees of the sun; a clear sky's disc is the sky's.
JAGE_TEST(cloud_light, the_clouds_keep_their_light_in_fog_and_glow_at_the_sun) {
    // the floors: the uniform fog left a spread of 0.100 (1.132 now) and an edge 1.30 of the body (1.49); without the narrow lobe the rim's
    // own light within 2 degrees is 0.90 of its light at 4 to 6 (4.49 now), without the aerial perspective the haze 1.0 against the sky's 0.13
    constexpr double kSpreadFloor = 0.5, kRimOverBody = 1.10, kNearRimOverFar = 2.0, kHazeTolerance = 0.25;
    constexpr float kClearDisc = 9955.44f;
    CloudShared* shared = cloud_shared();
    if (shared == nullptr) return;
    Rig& rig = shared->rig;
    // over a black and a white background the clouds give their own light and their transmittance per pixel
    const std::vector<float>& black = cloud_frame(*shared, CloudFrame::Black);
    const std::vector<float>& white = cloud_frame(*shared, CloudFrame::White);
    JAGE_CHECK(wk::render_stats(*rig.rnd).volumetric_clouds);
    if (black.empty() || white.empty()) return;
    constexpr std::uint32_t W = 1280, kHorizon = 430, kSunX = 640, kSunY = 325;
    // the narrow lobe on its own: the clouds' own light without the air, the rim within 2 degrees of the sun against 4 to 6
    const std::vector<float>& own_light = cloud_frame(*shared, CloudFrame::OwnLight);
    if (own_light.empty()) return;
    double sum = 0, sum2 = 0, edge = 0, body = 0, near_rim = 0, far_rim = 0;
    std::uint32_t clouds = 0, edges = 0, bodies = 0, nears = 0, fars = 0;
    for (std::uint32_t y = 0; y < kHorizon; ++y) {
        for (std::uint32_t x = 0; x < W; ++x) {
            const float own = luminance(texel(black, W, x, y)), opacity = opacity_at(black, white, x, y);
            if (opacity < 0.15f) continue;
            const double colour = static_cast<double>(own / opacity);
            if (opacity > 0.9f) { sum += colour; sum2 += colour * colour; ++clouds; }
            // within 6 degrees of the sun (11.3 pixels a degree), outside its disc
            const double d = std::hypot(static_cast<double>(x) - kSunX, static_cast<double>(y) - kSunY) / 11.3;
            if (d < 0.6 || d > 6.0) continue;
            if (opacity < 0.85f) {
                edge += colour;
                ++edges;
                const double lit = static_cast<double>(luminance(texel(own_light, W, x, y)) / opacity);
                if (d < 2.0) { near_rim += lit; ++nears; }
                else if (d > 4.0) { far_rim += lit; ++fars; }
            } else if (opacity > 0.97f) { body += colour; ++bodies; }
        }
    }
    const double mean = clouds > 0 ? sum / clouds : 0, spread = clouds > 0 ? std::sqrt(std::max(0.0, sum2 / clouds - mean * mean)) / std::max(mean, 1e-9) : 0;
    const double rim = edges > 0 ? edge / edges : 0, core = bodies > 0 ? body / bodies : 0;
    const double rim_near = nears > 0 ? near_rim / nears : 0, rim_far = fars > 0 ? far_rim / fars : 0;
    std::printf("clouds in fog: %u pixels, light %.4f mean, %.3f relative spread; next to the sun the edge %.4f over %u pixels, the body %.4f over %u (%.2f)\n", clouds, mean, spread, rim, edges, core, bodies,
                rim / std::max(core, 1e-9));
    std::printf("the narrow lobe: the rim's own light within 2 degrees of the sun %.4f over %u pixels, at 4 to 6 degrees %.4f over %u (%.2f)\n", rim_near, nears, rim_far, fars, rim_near / std::max(rim_far, 1e-9));
    JAGE_CHECK(clouds > 20000 && spread > kSpreadFloor);
    JAGE_CHECK(edges > 50 && bodies > 50 && rim > kRimOverBody * core);
    JAGE_CHECK(nears > 20 && fars > 20 && rim_near > kNearRimOverFar * rim_far);
    // the sun through the fog: what the medium leaves of it, from the sky's own tables
    wk::Sky sky;
    wk::Weather we;
    flood_look(sky, we, 0.35f, kFloodFog);
    const wk::Vec3 sun_dir = wk::sun_direction(sky, 17);
    const wk::Vec3 with = wk::transmittance_towards(*wk::cached_tables(wk::atmosphere_of(sky, wk::resolve(we, 0, 1000))), 3, sun_dir);
    const wk::Vec3 without = wk::transmittance_towards(*wk::cached_tables(wk::atmosphere_of(sky, wk::ResolvedWeather{})), 3, sun_dir);
    std::printf("the sun at 17:00 (%.1f degrees up) through the fog: green %.4f, without the Weather %.4f (a factor of %.3f)\n", std::asin(static_cast<double>(sun_dir.y)) * 180.0 / kPi,
                static_cast<double>(with.y), static_cast<double>(without.y), static_cast<double>(with.y / without.y));
    // the haze: the clouds' aerial transmittance (their own light 1, no in-scatter) at fog 0 and at the Sea scene's fog in the far cumuli (rows 300
    // to 400, 10 to 25 km), against the sky's medium on the CPU at each pixel's first hit
    const std::vector<float>& clear_b = cloud_frame(*shared, CloudFrame::ClearBlack);
    const std::vector<float>& clear_w = cloud_frame(*shared, CloudFrame::ClearWhite);
    const std::vector<float>& fog_w = cloud_frame(*shared, CloudFrame::FogWhite);
    const std::vector<float>& fog_b = cloud_frame(*shared, CloudFrame::FogBlack);
    const std::vector<float>& hits = cloud_frame(*shared, CloudFrame::Hits);
    if (clear_b.empty() || clear_w.empty() || fog_b.empty() || fog_w.empty() || hits.empty()) return;
    wk::Weather none = we;
    none.fog_density = 0;
    const double extra = aerosol_of(sky, wk::resolve(we, 0, 1000)) - aerosol_of(sky, wk::resolve(none, 0, 1000));
    double got = 0, want = 0, distance = 0;
    std::uint32_t far_clouds = 0;
    for (std::uint32_t y = 300; y < 400; ++y) {
        for (std::uint32_t x = 0; x < W; ++x) {
            const float oc = opacity_at(clear_b, clear_w, x, y), of = opacity_at(fog_b, fog_w, x, y);
            if (oc < 0.9f || of < 0.9f) continue;
            const double t = static_cast<double>(texel(hits, W, x, y)[1] / of) * 1000.0;
            got += static_cast<double>((texel(fog_b, W, x, y)[1] / of) / std::max(texel(clear_b, W, x, y)[1] / oc, 1e-6f));
            want += std::exp(-extra * layer_depth(static_cast<double>(kFloodCamera[1]), static_cast<double>(flood_ray(x, y).y), t, 1200.0));
            distance += t;
            ++far_clouds;
        }
    }
    const double haze = far_clouds > 0 ? got / far_clouds : 0, expected = far_clouds > 0 ? want / far_clouds : 0;
    std::printf("the haze over %u far cloud pixels (%.1f km on average): the fog keeps %.4f of their light, the sky's medium %.4f (%.1f%% off)\n", far_clouds, distance / std::max(1u, far_clouds) / 1000.0, haze,
                expected, std::fabs(haze - expected) / std::max(expected, 1e-9) * 100.0);
    JAGE_CHECK(far_clouds > 5000 && std::fabs(haze - expected) < kHazeTolerance * expected);
    // without clouds the sun's disc is the sky's alone
    const std::vector<float>& disc = cloud_frame(*shared, CloudFrame::Disc);
    if (disc.empty()) return;
    float sun = 0;
    for (std::uint32_t y = 356; y <= 364; ++y)
        for (std::uint32_t x = kSunX - 4; x <= kSunX + 4; ++x) sun = std::max(sun, luminance(texel(disc, W, x, y)));
    std::printf("clear sky: the disc's brightest pixel %.2f\n", static_cast<double>(sun));
    JAGE_CHECK(!wk::render_stats(*rig.rnd).volumetric_clouds && relative_error(sun, kClearDisc) < 0.01f);
}

// Acceptance (the river-map game's sea): a Weather owns one fog medium: an opaque and a cloud at the same distance and height keep the same share of their
// light, within 2 percent, at the nearest, the median and the farthest opaque cloud pixel of the Sea scene's far band.
JAGE_TEST(cloud_light, an_opaque_and_a_cloud_at_one_point_keep_the_same_light) {
    CloudShared* shared = cloud_shared();
    if (shared == nullptr) return;
    Rig& rig = shared->rig;
    constexpr std::uint32_t W = 1280;
    const std::vector<float>& black = cloud_frame(*shared, CloudFrame::FarBlack);
    const std::vector<float>& white = cloud_frame(*shared, CloudFrame::FarWhite);
    const std::vector<float>& hits = cloud_frame(*shared, CloudFrame::FarHits);
    if (black.empty() || white.empty() || hits.empty()) return;
    // opaque cloud pixels whose texels within the composite's reach (two texels, four pixels) are opaque at nearly the same first hit
    struct Hit { std::uint32_t x, y; float t; float air[3]; };
    std::vector<Hit> found;
    for (std::uint32_t y = 300; y < 420; ++y) {
        for (std::uint32_t x = 4; x + 4 < W; ++x) {
            const float o = opacity_at(black, white, x, y);
            if (o < 0.98f) continue;
            const float t = texel(hits, W, x, y)[1] / o * 1000.0f;
            bool smooth = true;
            for (std::uint32_t ny = y - 4; smooth && ny <= y + 4; ny += 2) {
                for (std::uint32_t nx = x - 4; smooth && nx <= x + 4; nx += 2) {
                    const float on = opacity_at(black, white, nx, ny);
                    smooth = on > 0.98f && std::fabs(texel(hits, W, nx, ny)[1] / on * 1000.0f - t) < 0.005f * t;
                }
            }
            if (!smooth) continue;
            const float* c = texel(black, W, x, y);
            found.push_back(Hit{x, y, t, {c[0] / o, c[1] / o, c[2] / o}});
        }
    }
    std::printf("smooth opaque cloud pixels of the far band: %zu\n", found.size());
    // 102 smooth pixels on Vulkan from 7.3 to 13.4 km, 107 on Metal to 14.9 km
    JAGE_CHECK(found.size() >= 30);
    if (found.size() < 3) return;
    std::sort(found.begin(), found.end(), [](const Hit& a, const Hit& b) { return a.t < b.t; });
    std::printf("the far band's smooth pixels from %.0f m to %.0f m\n", static_cast<double>(found.front().t), static_cast<double>(found.back().t));
    // an opaque plate at each point, unlit black and white: the difference is its transmittance; no clouds in front of it
    const std::uint32_t dark = unlit_material(rig, "weather-test/unlit-black", 0), light = unlit_material(rig, "weather-test/unlit-white", 1);
    double least = 1, most = 0;
    std::vector<double> kept;
    for (const Hit& h : {found.front(), found[found.size() / 2], found.back()}) {
        const wk::Vec3 ray = flood_ray(h.x, h.y);
        float plate[2][3] = {};
        for (int k = 0; k < 2; ++k) {
            e::World w;
            FloodView open;
            open.coverage = 0;
            (void)flood_world(rig, w, open);
            const e::Entity e = w.create<Transform, rn::MeshRenderer>();
            const float size = 0.006f * h.t;
            w.get<Transform>(e)->position = {kFloodCamera[0] + ray.x * h.t, kFloodCamera[1] + ray.y * h.t, kFloodCamera[2] + ray.z * h.t};
            w.get<Transform>(e)->rotation = look_along(ray);
            w.get<Transform>(e)->scale = {size, size, 0.02f};
            rn::MeshRenderer* mr = w.get<rn::MeshRenderer>(e);
            mr->mesh.id = 9000001;
            mr->material.id = 9000002 + static_cast<std::uint64_t>(k);
            rig.rnd->bind_mesh(mr->mesh.id, rig.rnd->meshes().find("weather/cube"));
            rig.rnd->bind_material(mr->material.id, k == 0 ? dark : light);
            std::vector<float> px;
            JAGE_CHECK(still(rig, w, small(1280, 720, 40), px));
            if (px.empty()) return;
            // unlit white is 1 in scene units: the frame exposes it as the rest
            const float pre = rig.rnd->frame_pre_exposure();
            for (std::size_t c = 0; c < 3; ++c) plate[k][c] = texel(px, W, h.x, h.y)[c] / pre;
        }
        // the air ends at the depth the cloud's light comes from, which lies behind its first hit: how far, by the plate's extinction
        const double plate_air = static_cast<double>(plate[1][1] - plate[0][1]), behind = static_cast<double>(h.t) * std::log(plate_air / std::max(static_cast<double>(h.air[1]), 1e-6)) / -std::log(plate_air);
        std::printf("at %.0f m and %.0f m up: the cloud keeps %.4f %.4f %.4f of its light, the plate %.4f %.4f %.4f; the air ends %.0f m behind the first hit\n", static_cast<double>(h.t),
                    static_cast<double>(kFloodCamera[1] + ray.y * h.t), static_cast<double>(h.air[0]), static_cast<double>(h.air[1]), static_cast<double>(h.air[2]),
                    static_cast<double>(plate[1][0] - plate[0][0]), plate_air, static_cast<double>(plate[1][2] - plate[0][2]), behind);
        least = std::min(least, behind / static_cast<double>(h.t));
        most = std::max(most, behind);
        kept.push_back(plate_air);
    }
    // the points lie far apart in the medium: the air before the farthest keeps less than half of what it keeps before the nearest
    JAGE_CHECK(kept.back() < 0.5 * kept.front());
    JAGE_CHECK(least > -0.01 && most < 800.0);
}

// Acceptance (the river-map game's sea): the half resolution clouds reach the picture without their texel grid: the clouds' gradient energy between the
// two pixels inside a texel pair over the energy across a texel's centre is 2 for a bilinear hard edge, 4 for its noise, 1 without a grid.
JAGE_TEST(cloud_light, the_cloud_base_shows_no_half_resolution_steps) {
    // the kernels' own ratios: bilinear 2 for an edge and 4 for noise, the tent 1.2 and 1.6; measured 1.224 four taps, 1.062 the tent, 1.055 accumulated
    // over the slab, 1.172 over the map's cells (the far band's cell edges; the base's erosion, the light's jitter and the clamp's colours ruled out)
    constexpr double kGridCeiling = 1.20;
    CloudShared* shared = cloud_shared();
    if (shared == nullptr) return;
    const std::vector<float>& px = cloud_frame(*shared, CloudFrame::Black);
    if (px.empty()) return;
    // over black the picture is the clouds' own light; the cloud base meets the haze in rows 370 to 420; pixels x and x + 1 lie inside
    // one texel pair when x is odd
    constexpr std::uint32_t W = 1280, kBaseTop = 370, kBaseBottom = 420;
    double inside = 0, across = 0;
    for (std::uint32_t y = kBaseTop; y < kBaseBottom; ++y) {
        for (std::uint32_t x = 0; x + 1 < W; ++x) {
            const float l = luminance(texel(px, W, x, y));
            const double gx = static_cast<double>(luminance(texel(px, W, x + 1, y)) - l), gy = static_cast<double>(luminance(texel(px, W, x, y + 1)) - l);
            (x % 2 == 1 ? inside : across) += gx * gx;
            (y % 2 == 1 ? inside : across) += gy * gy;
        }
    }
    const double ratio = inside / std::max(across, 1e-12);
    std::printf("cloud base: gradient energy inside a texel pair %.4g, across a texel's centre %.4g (%.3f)\n", inside, across, ratio);
    JAGE_CHECK(across > 0 && ratio < kGridCeiling);
}

// Acceptance (the river-map game's sea): the cloud bodies show no vertical curtains: in the opaque bodies of the noon view the gradient energy across x over
// the energy along y stays under a ceiling that the coverage mask extruded through the slab exceeds.
JAGE_TEST(cloud_walls, the_cloud_bodies_show_no_vertical_curtains) {
    // the hanging lobes stand side by side, so the bodies read 0.741; with their noise the same at every height 0.834 (differences over 4 pixels)
    constexpr double kCurtainCeiling = 0.79;
    constexpr std::uint32_t W = 1280, kHorizon = 430, kStep = 4;
    Rig rig;
    if (!rig.open("weather-cloud-walls-test")) return;
    FloodView view;
    view.hours = 12;
    std::vector<float> black, white;
    view.background = kBlack;
    JAGE_CHECK(flood_frame(rig, view, black));
    view.background = kWhite;
    JAGE_CHECK(flood_frame(rig, view, white));
    if (black.empty() || white.empty()) return;
    double across = 0, along = 0;
    std::uint32_t pixels = 0;
    for (std::uint32_t y = 0; y + kStep < kHorizon; ++y) {
        for (std::uint32_t x = 0; x + kStep < W; ++x) {
            if (opacity_at(black, white, x, y) < 0.9f || opacity_at(black, white, x + kStep, y) < 0.9f || opacity_at(black, white, x, y + kStep) < 0.9f) continue;
            const double l = static_cast<double>(luminance(texel(black, W, x, y)));
            const double gx = static_cast<double>(luminance(texel(black, W, x + kStep, y))) - l, gy = static_cast<double>(luminance(texel(black, W, x, y + kStep))) - l;
            across += gx * gx;
            along += gy * gy;
            ++pixels;
        }
    }
    const double ratio = across / std::max(along, 1e-12);
    std::printf("cloud bodies at noon: %u pixels, gradient energy across x %.4g, along y %.4g (%.3f)\n", pixels, across, along, ratio);
    // the map's cells leave sky between the bodies: 93194 body pixels with the types' model
    JAGE_CHECK(pixels > 50000 && ratio < kCurtainCeiling);
}

// Acceptance (bug): the clouds move with the wind, the way the rain blows: a camera looking across the Sea scene's wind sees each tier's clouds
// of 50 s shifted against those of 40 s towards the side the wind blows to (they slid upwind before).
JAGE_TEST(cloud_drift, the_clouds_move_with_the_wind) {
    Rig rig;
    if (!rig.open("weather-cloud-drift-test")) return;
    constexpr std::uint32_t kRows = 400;
    constexpr int kReach = 32;
    for (const wk::CloudTier tier : {wk::CloudTier::Volumetric, wk::CloudTier::Layer}) {
        // the volumetric clouds' opacity from frames over black and white; the layer is the sky's, so its detail over the sky
        const bool layer = tier == wk::CloudTier::Layer;
        std::vector<float> signal[2];
        for (int k = 0; k < 2; ++k) {
            std::vector<float> px[2];
            for (int b = 0; b < (layer ? 1 : 2); ++b) {
                e::World w;
                FloodView v;
                v.background = layer ? nullptr : b == 0 ? kBlack : kWhite;
                if (layer) v.fog = 0;
                const wk::StageEntities st = flood_world(rig, w, v);
                wk::Weather& we = *w.get<wk::Weather>(st.weather);
                we.cloud_tier = tier;
                // 15 degrees up, the wind blowing towards the camera's right
                const float a = we.wind_direction * static_cast<float>(kPi) / 180.0f, tilt = 15.0f * static_cast<float>(kPi) / 180.0f;
                w.get<Transform>(st.camera)->rotation = look_along({std::cos(a) * std::cos(tilt), std::sin(tilt), -std::sin(a) * std::cos(tilt)});
                rn::RenderSettings frame = small(1280, 720, k == 0 ? 40.0f : 50.0f);
                frame.light_shafts = !layer;  // the layer's pattern alone, without its shadow in the air or the haze before it
                JAGE_CHECK(layer ? still(rig, w, frame, px[b]) : converged(rig, w, frame, px[b]));  // the layer keeps no history
                if (px[b].empty()) return;
            }
            signal[k] = layer ? detail_of(px[0]) : opacity_of(px[0], px[1]);
        }
        std::vector<int> lags;
        std::vector<double> total(2 * kReach + 1, 0.0);
        for (std::uint32_t y = 0; y < kRows; y += 4) {
            int lag = 0;
            if (row_lag(signal[0], signal[1], y, kReach, lag, total)) lags.push_back(lag);
        }
        const int shift = static_cast<int>(std::max_element(total.begin(), total.end()) - total.begin()) - kReach;
        const auto downwind = static_cast<std::size_t>(std::count_if(lags.begin(), lags.end(), [](int l) { return l > 0; }));
        std::printf("%s clouds after 10 s of wind across the view: %zu rows with clouds, %zu shifted to the side the wind blows to, all rows %d px\n", layer ? "layer" : "volumetric",
                    lags.size(), downwind, shift);
        JAGE_CHECK(lags.size() > 20 && downwind * 10 >= lags.size() * 8 && shift >= 2);
    }
}

// Acceptance (the river-map game's sea): the accumulated clouds keep their edges: the 10 to 90 percent rise of the opacity across the cloud edges and the
// rim next to the sun at 17:00 is narrower than the tent filter (a history's first frame) and within a pixel of a full-resolution march.
JAGE_TEST(cloud_light, the_accumulated_clouds_keep_their_edges_sharp) {
    CloudShared* shared = cloud_shared();
    if (shared == nullptr) return;
    Rig& rig = shared->rig;
    // measured: 8.49 px at full resolution, 8.49 accumulated, 11.32 the tent; the rim 4.88, 4.87 and 7.54
    std::vector<float> maps[3];  // full resolution, accumulated (the shared frames over black and white), the tent
    const std::vector<float>& black = cloud_frame(*shared, CloudFrame::Black);
    const std::vector<float>& white = cloud_frame(*shared, CloudFrame::White);
    if (black.empty() || white.empty()) return;
    maps[1] = opacity_of(black, white);
    JAGE_CHECK(flood_opacity(rig, wk::kCloudConvergedFrames, true, maps[0]) && flood_opacity(rig, 1, false, maps[2]));
    if (maps[0].empty() || maps[1].empty() || maps[2].empty()) return;
    constexpr int W = 1280, kHorizon = 430, kSunX = 640, kSunY = 325;
    double sum[2][3] = {};
    std::uint32_t count[2] = {0, 0};
    for (int y = 0; y < kHorizon; ++y) {
        for (int x = 0; x + 1 < W; ++x) {
            if ((maps[0][static_cast<std::size_t>(y * W + x)] < 0.5f) == (maps[0][static_cast<std::size_t>(y * W + x + 1)] < 0.5f)) continue;
            const bool rising = maps[0][static_cast<std::size_t>(y * W + x + 1)] > maps[0][static_cast<std::size_t>(y * W + x)];
            const double width[3] = {edge_width(maps[0], x, y, rising), edge_width(maps[1], x, y, rising), edge_width(maps[2], x, y, rising)};
            if (width[0] < 0 || width[1] < 0 || width[2] < 0) continue;
            // the rim: within 6 degrees of the sun (11.3 pixels a degree), outside its disc
            const double d = std::hypot(x + 0.5 - kSunX, static_cast<double>(y - kSunY)) / 11.3;
            const int set = d > 0.6 && d < 6.0 ? 1 : 0;
            for (int k = 0; k < 3; ++k) sum[set][k] += width[k];
            ++count[set];
        }
    }
    JAGE_CHECK(count[0] > 200 && count[1] > 20);
    for (int set = 0; set < 2; ++set) {
        const double n = std::max(1u, count[set]), full = sum[set][0] / n, accumulated = sum[set][1] / n, tent = sum[set][2] / n;
        std::printf("%s: %u edges, the 10 to 90 percent rise %.2f px at full resolution, %.2f accumulated, %.2f with the tent\n", set == 0 ? "cloud edges" : "the rim next to the sun", count[set], full, accumulated, tent);
        JAGE_CHECK(accumulated < tent && std::fabs(accumulated - full) < 1.0);
    }
}

// Acceptance (the river-map game's sea): a camera pan and the wind's drift leave no ghosting: after 30 frames panning 15 degrees, 15 s of the Sea scene's wind in
// them, the cloud edges sit within a pixel of a converged still at the same camera and time.
JAGE_TEST(cloud_motion, a_pan_and_the_drift_leave_no_ghosting) {
    Rig rig;
    if (!rig.open("weather-cloud-motion-test")) return;
    // High's half resolution march and Medium's quarter resolution one
    const auto tiered = [](rn::WaterWeatherTier t, std::uint32_t width, std::uint32_t height, float seconds) { rn::RenderSettings r = small(width, height, seconds); r.water_weather_tier = t; return r; };
    const std::uint32_t dark = unlit_material(rig, "weather-test/unlit-black", 0), light = unlit_material(rig, "weather-test/unlit-white", 1);
    for (const rn::WaterWeatherTier tier : {rn::WaterWeatherTier::High, rn::WaterWeatherTier::Medium}) {
        std::vector<float> pan[2], still_px[2], tower;
        for (int k = 0; k < 2; ++k) {
            e::World w;
            FloodView v;
            v.background = k == 0 ? kBlack : kWhite;
            // the map's cells leave the tower's sky clear at the river-map game's 0.35: a deck behind it
            v.coverage = 0.7f;
            const wk::StageEntities st = flood_world(rig, w, v);
            add_tower(rig, w, dark);
            w.get<Transform>(st.camera)->rotation = look_along(yawed(flood_forward(), -15));
            JAGE_CHECK(converged(rig, w, tiered(tier, 1280, 720, 40), pan[k]));
            for (int i = 1; i <= 30; ++i) {
                w.get<Transform>(st.camera)->rotation = look_along(yawed(flood_forward(), -15.0f + 0.5f * static_cast<float>(i)));
                JAGE_CHECK(draw(rig, w, tiered(tier, 1280, 720, 40.0f + 0.5f * static_cast<float>(i)), pan[k]));
            }
            JAGE_CHECK(converged(rig, w, tiered(tier, 1280, 720, 55), still_px[k]));
        }
        {
            // the tower's pixels: unlit white over black without clouds
            e::World w;
            FloodView v;
            v.background = kBlack;
            v.coverage = 0;
            (void)flood_world(rig, w, v);
            add_tower(rig, w, light);
            JAGE_CHECK(still(rig, w, tiered(tier, 1280, 720, 55), tower));
        }
        if (pan[0].empty() || pan[1].empty() || still_px[0].empty() || still_px[1].empty() || tower.empty()) return;
        const std::vector<float> moved = opacity_of(pan[0], pan[1]), held = opacity_of(still_px[0], still_px[1]);
        constexpr int W = 1280, H = 720, kHorizon = 430, kReach = 8;
        // each pixel's distance to the tower (the larger of its x and y distance, up to 8)
        std::vector<int> near(std::size_t{W} * H, 99);
        for (int y = 0; y < H; ++y)
            for (int x = 0; x < W; ++x) {
                if (luminance(texel(tower, W, static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(y))) < 0.25f) continue;
                for (int dy = -8; dy <= 8; ++dy)
                    for (int dx = -8; dx <= 8; ++dx) {
                        const int qx = x + dx, qy = y + dy;
                        if (qx < 0 || qy < 0 || qx >= W || qy >= H) continue;
                        int& n = near[static_cast<std::size_t>(qy * W + qx)];
                        n = std::min(n, std::max(std::abs(dx), std::abs(dy)));
                    }
            }
        double offset = 0;
        std::uint32_t matched = 0;
        for (int y = 0; y < kHorizon; ++y) {
            for (int x = kReach; x + kReach + 1 < W; ++x) {
                const float a = held[static_cast<std::size_t>(y * W + x)], b = held[static_cast<std::size_t>(y * W + x + 1)];
                if ((a < 0.5f) == (b < 0.5f) || near[static_cast<std::size_t>(y * W + x)] <= 3) continue;
                const double at = half_crossing(held, x, y);
                double best = 1e9;
                for (int m = x - kReach; m <= x + kReach; ++m) {
                    const float c = moved[static_cast<std::size_t>(y * W + m)], d = moved[static_cast<std::size_t>(y * W + m + 1)];
                    if ((c < 0.5f) == (d < 0.5f) || (d > c) != (b > a)) continue;
                    best = std::min(best, std::fabs(half_crossing(moved, m, y) - at));
                }
                if (best > kReach) continue;
                offset += best;
                ++matched;
            }
        }
        const double mean = offset / std::max(1u, matched);
        std::printf("%s: after the pan: %u edges of the still matched, %.3f px from it on average\n", rn::water_weather_tier_name(tier).data(), matched, mean);
        // a quarter resolution texel is 4 px: Medium's edges trail by 1.195 px (0.30 texels; High 0.543 px, 0.27 texels)
        JAGE_CHECK(matched > 200 && mean < (tier == rn::WaterWeatherTier::High ? 1.0 : 1.25));
        // the sky along the tower's silhouette against the sky further out: how far the pan's opacity is from the still's
        double ring = 0, field = 0;
        std::uint32_t rings = 0, fields = 0;
        for (int y = 0; y < kHorizon; ++y)
            for (int x = 0; x < W; ++x) {
                const int n = near[static_cast<std::size_t>(y * W + x)];
                const double d = std::fabs(static_cast<double>(moved[static_cast<std::size_t>(y * W + x)] - held[static_cast<std::size_t>(y * W + x)]));
                if (n >= 1 && n <= 2) { ring += d; ++rings; }
                else if (n >= 5 && n <= 8) { field += d; ++fields; }
            }
        ring /= std::max(1u, rings);
        field /= std::max(1u, fields);
        std::printf("%s: along the tower: %u sky pixels within 2 px differ from the still by %.4f, %u at 5 to 8 px by %.4f\n", rn::water_weather_tier_name(tier).data(), rings, ring, fields, field);
        // over a closed deck the field differs by nothing, so a thousandth of opacity is let through beside it
        JAGE_CHECK(rings > 500 && fields > 500 && ring < 2.0 * field + 0.001);
    }
}

// Acceptance (the river-map game's sea): a still is the same bits on every run: two converged stills of one moment, each 32 frames after a history reset.
JAGE_TEST(cloud_light, a_converged_still_is_the_same_bits_every_time) {
    // the last case of the suite: the shared renderer goes with it
    const struct Release { ~Release() { g_cloud.reset(); } } release;
    CloudShared* shared = cloud_shared();
    if (shared == nullptr) return;
    // the shared black frame against a second render of the same moment, after every other frame the renderer has drawn since
    const std::vector<float>& first = cloud_frame(*shared, CloudFrame::Black);
    std::vector<float> second;
    FloodView v;
    v.background = kBlack;
    JAGE_CHECK(flood_frame(shared->rig, v, second));
    if (first.empty() || second.empty()) return;
    std::size_t differ = 0;
    for (std::size_t i = 0; i < first.size(); ++i) differ += first[i] != second[i] ? 1u : 0u;
    std::printf("two converged stills of one moment: %zu of %zu values differ\n", differ, first.size());
    JAGE_CHECK(differ == 0);
}

// Acceptance (bug): the clouds' history survives a weather transition, whose 24 stairs each restarted it, and starts again after a
// frame without the volumetric clouds, whose picture it would have reprojected as the last frame's.
JAGE_TEST(cloud_history, the_history_survives_a_transition_and_restarts_after_a_gap) {
    Rig rig;
    if (!rig.open("weather-cloud-history-test")) return;
    e::World w;
    const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 14, wk::WeatherPreset::Overcast, wk::CloudTier::Volumetric);
    wk::Weather& we = *w.get<wk::Weather>(st.weather);
    we.target = wk::WeatherPreset::Storm;
    we.transition_seconds = 12;
    we.transition_start = 8 * 30;  // after the 32 frames that converge the history, so all 24 stairs fall on a converged one
    std::vector<float> px;
    std::uint32_t frames = 0, lowest = wk::kCloudConvergedFrames;
    for (double t = 0; t <= 20.0 + 1e-9; t += 0.25) {
        if (!draw(rig, w, small(64, 36, static_cast<float>(t)), px)) return;
        if (++frames > wk::kCloudConvergedFrames) lowest = std::min(lowest, wk::render_stats(*rig.rnd).cloud_history_frames);
    }
    std::printf("Overcast to Storm over 12 s: %u frames, the history held at least %u frames after the first %u\n", frames, lowest, wk::kCloudConvergedFrames);
    JAGE_CHECK(frames == 81 && lowest == wk::kCloudConvergedFrames);
    // one frame of the layer tier between frames of the volumetric
    we.cloud_tier = wk::CloudTier::Layer;
    JAGE_CHECK(draw(rig, w, small(64, 36, 20.25f), px));
    we.cloud_tier = wk::CloudTier::Volumetric;
    JAGE_CHECK(draw(rig, w, small(64, 36, 20.5f), px));
    const std::uint32_t after = wk::render_stats(*rig.rnd).cloud_history_frames;
    std::printf("after a frame of the layer tier the history holds %u frames\n", after);
    JAGE_CHECK(after == 1);
}

// A reference-offset frame reads the clouds' converged history and advances none of it: at no offset it draws the converged frame again,
// and the frame after two reference frames is byte for byte that of a run without them, with the same history count.
JAGE_TEST(cloud_history, a_reference_frame_reads_the_history_and_advances_none) {
    Rig a, b;
    if (!a.open("weather-cloud-reference-a") || !b.open("weather-cloud-reference-b")) return;
    e::World wa_, wb;
    (void)wk::build_stage(*a.rnd, wa_, 14, wk::WeatherPreset::Overcast, wk::CloudTier::Volumetric);
    (void)wk::build_stage(*b.rnd, wb, 14, wk::WeatherPreset::Overcast, wk::CloudTier::Volumetric);
    const rn::RenderSettings s = small(64, 36, 30);
    std::vector<float> pa, pb, last, again, shifted;
    JAGE_CHECK(converged(a, wa_, s, last) && converged(b, wb, s, pb));
    const std::uint32_t frames = wk::render_stats(*a.rnd).cloud_history_frames;
    rn::RenderSettings ref = s;
    ref.reference_offset = true;
    JAGE_CHECK(draw(a, wa_, ref, again));
    ref.reference_offset_pixels[0] = 0.3f;
    ref.reference_offset_pixels[1] = -0.2f;
    JAGE_CHECK(draw(a, wa_, ref, shifted));
    float largest = 0;
    for (std::size_t i = 0; i < again.size() && i < last.size(); ++i) largest = std::max(largest, std::fabs(again[i] - last[i]));
    JAGE_CHECK(draw(a, wa_, s, pa) && draw(b, wb, s, pb));
    const std::uint32_t frames_a = wk::render_stats(*a.rnd).cloud_history_frames, frames_b = wk::render_stats(*b.rnd).cloud_history_frames;
    std::printf("    the reference frame at no offset at most %.6f from the converged frame; the next frame equal to the run without them %d, history frames %u, %u and %u\n",
                static_cast<double>(largest), pa == pb ? 1 : 0, frames, frames_a, frames_b);
    JAGE_CHECK(!again.empty() && largest < 1e-3f);
    JAGE_CHECK(pa == pb && frames_a == frames_b);
}

// Bug: every whole stop of the exposure dropped the clouds' history, so they went noisy for a moment on the way from light into shade.
// The clouds without their exposure step from frame to frame as under a fixed one, and the bake of the sky they stand in is no cut
JAGE_TEST(cloud_history, the_clouds_keep_their_detail_while_the_exposure_passes_its_stops) {
    Rig rig;
    if (!rig.open("weather-cloud-exposure-test")) return;
    constexpr std::uint32_t kStart = 48, kFrames = 288;
    constexpr double kStill = 0.001;  // of the light, a frame's step nobody sees
    struct Way { const char* name; bool metering; double (*stops)(std::uint32_t); };
    const Way ways[] = {{"a fixed exposure", false, [](std::uint32_t) { return 0.0; }},
                        {"metering, three stops in four seconds", true, [](std::uint32_t f) { return std::clamp((f - 48.0) / 240.0, 0.0, 1.0) * 3.0; }},
                        {"metering, three stops at once", true, [](std::uint32_t f) { return f < 48 ? 0.0 : 3.0; }},
                        {"a fixed camera's, a part of a stop every frame", false, [](std::uint32_t f) { return std::clamp((f - 48.0) / 240.0, 0.0, 1.0) * 3.0; }},
                        {"a fixed camera's, three stops in a frame", false, [](std::uint32_t f) { return f < 100 ? 0.0 : 3.0; }}};
    std::vector<std::vector<float>> steady;
    double drift = 0;
    for (const Way& way : ways) {
        e::World w;
        const auto st = wk::build_stage(*rig.rnd, w, 14, wk::WeatherPreset::Overcast, wk::CloudTier::Volumetric);
        w.get<Transform>(st.camera)->rotation = {0.38268343f, 0, 0, 0.92387953f};
        rn::Camera& cam = *w.get<rn::Camera>(st.camera);
        cam.exposure_mode = way.metering ? rn::ExposureMode::Auto : rn::ExposureMode::Fixed;
        rig.rnd->reset_history();
        rig.rnd->reset_exposure();
        wk::reset_cloud_history(*rig.rnd);
        std::vector<float> last, now;
        double at_stop = 0, between = 0, apart = 0;
        std::uint32_t stops = 0, lowest = wk::kCloudConvergedFrames, cuts = 0;
        float stored = 0;
        for (std::uint32_t f = 0; f < kFrames; ++f) {
            rn::RenderSettings s = small(192, 108, 20.0f + static_cast<float>(f) / 60.0f);
            s.environment_amortised = true;
            if (way.metering) cam.exposure_compensation = static_cast<float>(way.stops(f));
            else cam.ev100 = 13.0f - static_cast<float>(way.stops(f));
            std::string error;
            if (!rig.rnd->render_to_float(w, s, now, error)) { std::printf("    %s\n", error.c_str()); JAGE_CHECK(false); return; }
            for (float& v : now) v /= rig.rnd->frame_pre_exposure();
            const wk::RenderStats stats = wk::render_stats(*rig.rnd);
            const std::uint32_t raised = rig.rnd->frame_override().sky_cuts;
            const bool stop = f > 0 && stats.cloud_ev100 != stored;
            stored = stats.cloud_ev100;
            if (f >= kStart) {
                double step = 0, sum = 0, off = 0;
                const std::vector<float>* same = steady.size() > f - kStart ? &steady[f - kStart] : nullptr;
                for (std::size_t i = 0; i < now.size(); ++i) {
                    if (i % 4 == 3) continue;
                    step += std::fabs(static_cast<double>(now[i]) - static_cast<double>(last[i]));
                    sum += static_cast<double>(now[i]);
                    if (same != nullptr) off += std::fabs(static_cast<double>(now[i]) - static_cast<double>((*same)[i]));
                }
                (stop ? at_stop : between) = std::max(stop ? at_stop : between, step / sum);
                apart = std::max(apart, off / sum);
                stops += stop ? 1u : 0u;
                lowest = std::min(lowest, stats.cloud_history_frames);
                if (&way == ways) steady.push_back(now);
            }
            if (f + 1 == kStart) cuts = raised;
            if (f + 1 == kFrames) cuts = raised - cuts;
            last = now;
        }
        if (&way == ways) drift = between;
        std::printf("    %s: %u stops, a frame's step at a stop %.5f of the light, between them %.5f, at most %.5f from the fixed exposure's frame, the history at least %u frames, %u cuts of the sky\n", way.name, stops, at_stop,
                    between, apart, lowest, cuts);
        JAGE_CHECK(lowest == wk::kCloudConvergedFrames && cuts == 0 && drift > 0 && between < kStill);
        JAGE_CHECK(&way == ways ? stops == 0 : stops > 0 && at_stop < kStill && apart < 0.01);
    }
}

JAGE_TEST(cloud_history, night_clouds_change_storage_on_the_first_frame_of_a_ten_stop_jump) {
    Rig rig;
    if (!rig.open("jage-night-cloud-exposure")) return;
    e::World w;
    const auto st = wk::build_stage(*rig.rnd, w, 0, wk::WeatherPreset::Overcast, wk::CloudTier::Volumetric);
    w.get<Transform>(st.camera)->rotation = {0.70710678f, 0, 0, 0.70710678f};
    auto& camera = *w.get<rn::Camera>(st.camera);
    camera.exposure_mode = rn::ExposureMode::Fixed;
    rn::RenderSettings s = small(96, 54, 0);
    s.clouds_full_resolution = true;
    s.sky_gpu_tables = false;
    s.environment_amortised = true;
    std::string error;
    const auto frame = [&](float ev, std::vector<float>& px) {
        camera.ev100 = ev;
        return rig.rnd->render_to_float(w, s, px, error) && px.size() == std::size_t{s.width} * s.height * 4;
    };
    std::vector<float> old, jump, settled;
    if (!frame(15, old) || !frame(15, old)) { JAGE_CHECK(false); return; }
    const auto before = wk::render_stats(*rig.rnd);
    if (!frame(5, jump)) { JAGE_CHECK(false); return; }
    const auto first = wk::render_stats(*rig.rnd);
    JAGE_CHECK(before.cloud_history_frames > 1 && first.volumetric_clouds && first.table_pending);
    JAGE_CHECK(first.table_blocking == before.table_blocking && first.cloud_history_frames == 1);
    s.environment_amortised = false;
    if (!frame(5, settled)) { JAGE_CHECK(false); return; }
    const auto landed = wk::render_stats(*rig.rnd);
    JAGE_CHECK(!landed.table_pending && landed.cloud_history_frames == 2);
    wk::reset_cloud_history(*rig.rnd);
    if (!frame(5, settled)) { JAGE_CHECK(false); return; }
    std::size_t lit = 0, wrong = 0;
    for (std::size_t i = 0; i < settled.size(); ++i) {
        if (i % 4 == 3) continue;
        if (settled[i] > 1e-6f) ++lit;
        if (!(std::fabs(jump[i] - settled[i]) <= 0.002f * std::fabs(settled[i]) + 1e-7f)) ++wrong;
    }
    std::printf("    EV100 15 to 5: history %u to %u, %zu lit channels, %zu differ from a fresh night frame\n",
                before.cloud_history_frames, first.cloud_history_frames, lit, wrong);
    JAGE_CHECK(lit > settled.size() / 4 && wrong == 0);
    s.environment_amortised = true;
    if (!frame(15, old)) { JAGE_CHECK(false); return; }
    const auto back = wk::render_stats(*rig.rnd);
    JAGE_CHECK(back.table_hits > first.table_hits && !back.table_pending && back.cloud_history_frames == 1);
}

JAGE_TEST(rain, every_cloud_and_rain_pixel_follows_the_frame_across_a_stop) {
    Rig rig;
    if (!rig.open("weather-composite-exposure-test")) return;
    rn::RenderSettings s = small(128, 72, 40);
    s.clouds_full_resolution = true;
    s.aa_sharpness = 0;  // it weighs contrast as the display shows it, so it follows no stop
    struct Case { const char* name; wk::WeatherPreset preset; wk::CloudTier clouds; rn::AaMethod aa; };
    const Case cases[] = {{"clouds", wk::WeatherPreset::Overcast, wk::CloudTier::Volumetric, rn::AaMethod::None},
                          {"rain", wk::WeatherPreset::Rain, wk::CloudTier::Layer, rn::AaMethod::None},
                          {"reactive rain", wk::WeatherPreset::Storm, wk::CloudTier::Volumetric, rn::AaMethod::Temporal}};
    for (const Case& c : cases) {
        if (c.aa == rn::AaMethod::Temporal && !rn::temporal_capable(rig.dev->capabilities())) continue;
        s.aa_method = c.aa;
        e::World w;
        const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 10, c.preset, c.clouds);
        rn::Camera& cam = *w.get<rn::Camera>(st.camera);
        cam.exposure_mode = rn::ExposureMode::Fixed;
        const auto frame = [&](float ev, bool gpu, bool spread, std::vector<float>& px) {
            cam.ev100 = ev;
            w.get<wk::Sky>(st.sky)->exposure_ev100 = ev == 15 ? 11.0f : 17.0f;
            s.sky_gpu_tables = gpu;
            s.environment_amortised = spread;
            rig.rnd->reset_history();
            std::string error;
            return rig.rnd->render_to_float(w, s, px, error) && px.size() == std::size_t{s.width} * s.height * 4;
        };
        std::vector<float> cpu, gpu, bright;
        // the first frame lights the drops before the sky they carry stands
        if (!frame(15, false, false, cpu) || !frame(15, false, false, cpu)) { JAGE_CHECK(false); return; }
        if (c.preset != wk::WeatherPreset::Overcast && !splashes_stand(rig, [&] { return frame(15, false, false, cpu); })) { JAGE_CHECK(false); return; }
        const float pre = rig.rnd->frame_pre_exposure();
        const auto check_stop = [&](const std::vector<float>& base, bool use_gpu, bool spread) {
            if (!frame(14, use_gpu, spread, bright)) { JAGE_CHECK(false); return; }
            const wk::RenderStats stats = wk::render_stats(*rig.rnd);
            JAGE_CHECK(c.clouds == wk::CloudTier::Layer ? stats.layer_clouds : stats.volumetric_clouds);
            JAGE_CHECK(c.preset == wk::WeatherPreset::Overcast ? !stats.rain : stats.rain_streaks > 0);
            JAGE_CHECK(rig.rnd->stats().aa_method == static_cast<std::uint32_t>(c.aa));
            if (!use_gpu) JAGE_CHECK(stats.table_pending == spread);
            const float ratio = rig.rnd->frame_pre_exposure() / pre;
            JAGE_CHECK(ratio == 2);
            std::size_t wrong = 0, lit = 0;
            for (std::size_t i = 0; i < base.size(); ++i) {
                if (i % 4 == 3) continue;
                const float want = base[i] * ratio;
                if (want > 0.001f) ++lit;
                if (!(std::fabs(bright[i] - want) <= 0.002f * std::fabs(want) + 1e-6f)) ++wrong;
            }
            std::printf("%s, %s table, pending %d: %zu lit channels, %zu outside one stop\n", c.name,
                        stats.gpu_tables ? "GPU" : "CPU", stats.table_pending ? 1 : 0, lit, wrong);
            JAGE_CHECK(lit > base.size() / 4 && wrong == 0);
        };
        check_stop(cpu, false, true);
        if (!frame(15, true, true, gpu)) { JAGE_CHECK(false); return; }
        if (wk::render_stats(*rig.rnd).gpu_tables) {
            check_stop(gpu, true, true);
            check_stop(cpu, false, true);
        }
        check_stop(cpu, false, false);
    }
}

// Bug: the clouds and the rain were composited without the camera's pre-exposure, so under a metering camera they kept their
// brightness while the scene around them followed the exposure. Half a stop of compensation brightens both halves by the square root of 2.
JAGE_TEST(rain, a_metering_camera_scales_the_clouds_and_the_rain_as_the_scene) {
    Rig rig;
    if (!rig.open("weather-rain-exposure-test")) return;
    const rn::RenderSettings s = small(128, 72, 40);
    double mean[2][2] = {};
    for (int i = 0; i < 2; ++i) {
        e::World w;
        const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 10, wk::WeatherPreset::Storm, wk::CloudTier::Volumetric);
        rn::Camera& cam = *w.get<rn::Camera>(st.camera);
        cam.exposure_mode = rn::ExposureMode::Auto;
        cam.exposure_compensation = i == 0 ? 0.0f : 0.5f;
        std::vector<float> px;
        // time stands: the first metering stays, so it is of a settled picture
        JAGE_CHECK(still(rig, w, s, px) && splashes_stand(rig, [&] { return draw(rig, w, s, px); }));
        rig.rnd->reset_exposure();
        JAGE_CHECK(converged(rig, w, s, px));
        if (px.empty()) return;
        std::printf("compensation %.1f: EV100 %.3f, metering %d\n", static_cast<double>(cam.exposure_compensation), static_cast<double>(rig.rnd->stats().exposure_ev100), rig.rnd->stats().exposure_auto ? 1 : 0);
        for (std::uint32_t y = 0; y < s.height; ++y)
            for (std::uint32_t x = 0; x < s.width; ++x) {
                const float* p = &px[(static_cast<std::size_t>(y) * s.width + x) * 4];
                mean[i][y < s.height / 2 ? 0 : 1] += 0.2126 * static_cast<double>(p[0]) + 0.7152 * static_cast<double>(p[1]) + 0.0722 * static_cast<double>(p[2]);
            }
    }
    const double sky = mean[1][0] / mean[0][0], ground = mean[1][1] / mean[0][1];
    std::printf("half a stop of compensation: the clouds' half %.4f, the rain's half %.4f (sqrt 2 = 1.4142)\n", sky, ground);
    JAGE_CHECK(std::fabs(sky / std::sqrt(2.0) - 1) < 0.02 && std::fabs(ground / std::sqrt(2.0) - 1) < 0.02);
}

namespace {
// the most rain on the points of a grid that reaches `reach` metres from a place
float most_rain_about(const wk::CloudSky& sky, wk::Vec3 c, float reach) {
    float most = 0;
    for (int k = 0; k < 441; ++k) {
        const wk::Vec3 p{c.x + reach * (static_cast<float>(k % 21) / 10.0f - 1), c.y, c.z + reach * (static_cast<float>(k / 21) / 10.0f - 1)};
        most = std::max(most, wk::rain_here(sky, wk::blend_zones(sky.weather, sky.zones, p), p));
    }
    return most;
}
}  // namespace

JAGE_TEST(weather_clock, picture_time_keeps_the_integer_clock_and_the_fraction_after_days) {
    rn::RenderSettings s;
    s.time_seconds = 3.25;
    s.sim_alpha = 0.25;
    JAGE_CHECK(wk::render_seconds(s) == 3.25);
    s.sim_base_hz = 30;
    JAGE_CHECK(wk::render_seconds(s) == 0);
    s.sim_step = 30 * 86400 * 10 + 1;
    const auto clock = wk::render_clock(s);
    JAGE_CHECK(clock.step == s.sim_step && clock.hz == 30);
    const double early = wk::render_seconds(s);
    s.sim_alpha = 0.75;
    JAGE_CHECK(early == (864'000'000'000'000.0 + 0.25 * 33'333'333) / 1e9);
    JAGE_CHECK(wk::render_seconds(s) == (864'000'000'000'000.0 + 0.75 * 33'333'333) / 1e9);
    s.fixed_frames = true;
    JAGE_CHECK(wk::render_seconds(s) == static_cast<double>(jage::sim::Clock{30, 0, s.sim_step}.elapsed_ns(s.sim_step)) / 1e9);
}

JAGE_TEST(weather_clock, rain_holds_the_accumulated_offset_until_the_live_picture_catches_up) {
    wk::RainTravel travel;
    rn::RenderSettings s;
    s.sim_base_hz = 30;
    s.sim_step = 18001;
    const auto offset = [&](double share, double wind, std::uint64_t world = 1) {
        s.sim_alpha = share;
        const double speed[2] = {0.7 * wind, 0};
        travel.advance(world, s, wk::render_seconds(s), speed);
        return travel.metres[0];
    };
    JAGE_CHECK(offset(0, 0) == 0);
    const double paused = offset(1, 10);
    JAGE_CHECK(std::fabs(paused - 7.0 / 30) < 1e-7);
    JAGE_CHECK(offset(0.5, 10) == paused && offset(0.75, 10) == paused);
    ++s.sim_step;
    JAGE_CHECK(offset(0, 10) == paused);
    JAGE_CHECK(std::fabs(offset(0.5, 10) - 0.35) < 1e-7);
    s.sim_step = 301;
    JAGE_CHECK(offset(0, 10) == 70);
    JAGE_CHECK(offset(0, 5, 2) == 35);
}

JAGE_TEST(weather_clock, rain_and_wind_follow_the_simulation_step_at_both_rates) {
    Rig rig;
    if (!rig.open("weather-clock")) return;
    for (const std::uint32_t rate : {30u, 60u}) {
        e::World w;
        const auto st = wk::build_stage(*rig.rnd, w, 10, wk::WeatherPreset::Clear, wk::CloudTier::Layer);
        auto& we = *w.get<wk::Weather>(st.weather);
        we.target = wk::WeatherPreset::Rain;
        we.transition_start = 240;
        we.transition_seconds = 2;
        for (const std::uint32_t step : {239u, 240u, 240u + rate, 240u + 2 * rate}) {
            auto s = small(128, 72, 12);
            s.sim_step = step;
            s.sim_base_hz = rate;
            const auto resolved = wk::resolve(we, step, rate);
            // A whole-step picture takes the step's time even when the preview clock differs.
            const auto wind = wk::wind_vector(resolved.wind_speed, resolved.wind_direction), there = wk::wind_sample(w, step, rate, {40, 0, 25}).velocity;
            std::vector<float> px;
            JAGE_CHECK(still(rig, w, s, px));
            const auto& frame = rig.rnd->frame_override();
            // a broken sky rains under its large clouds alone, and halfway the sky is still broken
            const wk::CloudMoment moment = wk::cloud_moment(w, step, rate);
            const float about = most_rain_about(moment.sky(), w.get<Transform>(st.camera)->position, 160);
            JAGE_CHECK(about > 0.05f ? wk::render_stats(*rig.rnd).rain : about > 0 || !wk::render_stats(*rig.rnd).rain);
            JAGE_CHECK(frame.wind && frame.wind_velocity[0] == wind.x && frame.wind_velocity[2] == wind.z);
            const rn::SceneWind front = rn::scene_wind_at(frame, 40, 25);
            JAGE_CHECK(std::fabs(front.velocity[0] - there.x) < 1e-4f && std::fabs(front.velocity[2] - there.z) < 1e-4f);
        }
    }
}

// A view without the storm's clouds, rain and fog presents none of them in either light, and with them the picture is the one from before.
JAGE_TEST(rain, a_view_without_the_weathers_effects_leaves_the_world_alone) {
    Rig rig;
    if (!rig.open("weather-neutral-test")) return;
    e::World w;
    (void)wk::build_stage(*rig.rnd, w, 10, wk::WeatherPreset::Storm, wk::CloudTier::Volumetric);
    rn::RenderSettings s = small(128, 72, 40);
    std::vector<float> storm, bare, neutral, again;
    JAGE_CHECK(converged(rig, w, s, storm) && rig.rnd->frame_override().active && rig.rnd->frame_override().fog);
    s.effects.clouds = s.effects.fog = s.effects.precipitation = false;
    JAGE_CHECK(still(rig, w, s, bare) && !wk::render_stats(*rig.rnd).rain && !wk::render_stats(*rig.rnd).volumetric_clouds);
    s.neutral_light = true;
    JAGE_CHECK(still(rig, w, s, neutral) && !wk::render_stats(*rig.rnd).rain && !wk::render_stats(*rig.rnd).volumetric_clouds && neutral != bare);
    s.neutral_light = false;
    s.effects = {};
    JAGE_CHECK(converged(rig, w, s, again) && again == storm);
    if (storm.empty() || bare.empty()) return;
    const double changed = changed_share(storm, bare, s.width, 0, s.height, 0.05f);
    std::printf("without its effects %.2f of the storm's picture changes\n", changed);
    JAGE_CHECK(changed > 0.15);
}

// A camera's own choice leaves out what the view's switches leave out, and a second camera beside it still draws the storm from one froxel volume.
JAGE_TEST(rain, a_camera_leaves_the_weathers_effects_out_of_its_own_picture_alone) {
    Rig rig;
    if (!rig.open("weather-camera-effects-test")) return;
    e::World w;
    const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 10, wk::WeatherPreset::Storm, wk::CloudTier::Volumetric);
    rn::RenderSettings s = small(128, 72, 40);
    s.cloud_shadows = s.rain_impacts = false;  // a camera without clouds keeps their shade, one without rain what the rain leaves on the ground
    std::vector<float> storm, bare, chosen;
    JAGE_CHECK(converged(rig, w, s, storm));
    s.effects.clouds = s.effects.fog = s.effects.precipitation = false;
    JAGE_CHECK(still(rig, w, s, bare));
    s.effects = {};
    rn::CameraEffects& own = w.get<rn::Camera>(st.camera)->effects;
    own.clouds = own.fog = own.precipitation = false;
    JAGE_CHECK(still(rig, w, s, chosen));
    if (storm.empty() || bare.empty() || chosen.empty()) return;
    const double same = changed_share(bare, chosen, s.width, 0, s.height, 0.05f), gone = changed_share(storm, chosen, s.width, 0, s.height, 0.05f);
    std::printf("the camera's choice changes %.4f of the view without them and %.2f of the storm\n", same, gone);
    JAGE_CHECK(same < 0.002 && gone > 0.15);
    const e::Entity second = w.create<Transform, rn::Camera>();
    *w.get<Transform>(second) = *w.get_read<Transform>(st.camera);
    rn::Camera beside = *w.get_read<rn::Camera>(st.camera);
    beside.effects = {};
    beside.target_texture.id = rig.rnd->create_render_texture("weather/second", s.width, s.height);
    *w.get<rn::Camera>(second) = beside;
    s.cloud_shadows = true;
    JAGE_CHECK(still(rig, w, s, chosen) && still(rig, w, s, chosen));
    const std::uint32_t volumes = rig.rnd->stats().light_shafts_atlases;
    JAGE_CHECK(still(rig, w, s, chosen) && rig.rnd->stats().light_shafts_atlases == volumes);
    jage::assets::Image img;
    JAGE_CHECK(rig.rnd->read_render_texture(beside.target_texture.id, img) && img.pixels.size() == chosen.size() * sizeof(float));
    if (img.pixels.size() != chosen.size() * sizeof(float)) return;
    std::vector<float> other(chosen.size());
    std::memcpy(other.data(), img.pixels.data(), img.pixels.size());
    const double weather = changed_share(other, chosen, s.width, 0, s.height, 0.05f);
    std::printf("beside it %.2f of the second camera's picture is weather, from %u froxel volumes\n", weather, volumes);
    JAGE_CHECK(volumes > 0 && weather > 0.15);
}

// A further camera that sees no surface draws no prepass and no shadow, and a lamp still glints in its rain.
JAGE_TEST(rain, a_lamp_glints_in_the_rain_of_a_further_camera_without_a_surface) {
    Rig rig;
    if (!rig.open("weather-rain-without-surface-test")) return;
    e::World w;
    const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 23, wk::WeatherPreset::Rain, wk::CloudTier::Layer);
    rn::RenderSettings s = small(320, 180, 40);
    s.rain_impacts = false;
    s.depth_normals_prepass = true;
    w.get<Transform>(st.camera)->rotation = {0, 0, 0, 1};
    const e::Entity lamp = w.create<Transform, rn::Light>();
    w.get<Transform>(lamp)->position = {0, 2, -6};
    rn::Light& l = *w.get<rn::Light>(lamp);
    l.kind = rn::LightKind::Point;
    l.range = 4;
    l.shadows = false;
    const e::Entity second = w.create<Transform, rn::Camera>();
    *w.get<Transform>(second) = *w.get_read<Transform>(st.camera);
    rn::Camera beside = *w.get_read<rn::Camera>(st.camera);
    beside.layers = 0;
    beside.target_texture.id = rig.rnd->create_render_texture("weather/no-surface", s.width, s.height);
    *w.get<rn::Camera>(second) = beside;
    std::vector<float> px;
    const auto pictured = [&](float intensity) {
        rn::set_reference_intensity(*w.get<rn::Light>(lamp), intensity);
        w.advance_tick();
        std::vector<float> out;
        jage::assets::Image img;
        JAGE_CHECK(still(rig, w, s, px) && rig.rnd->read_render_texture(beside.target_texture.id, img) && img.pixels.size() == px.size() * sizeof(float));
        out.resize(img.pixels.size() / sizeof(float));
        std::memcpy(out.data(), img.pixels.data(), out.size() * sizeof(float));
        return out;
    };
    const std::vector<float> dark = pictured(0), lit = pictured(40);
    double sum = 0, base = 0;
    for (std::size_t i = 0; i + 3 < std::min(dark.size(), lit.size()); i += 4) {
        const double dx = static_cast<double>(i / 4 % s.width) - 160, dy = static_cast<double>(i / 4 / s.width) - 90;
        if (dx * dx + dy * dy > 1600) continue;
        sum += static_cast<double>(luminance(&lit[i]) - luminance(&dark[i]));
        base += static_cast<double>(luminance(&dark[i]));
    }
    bool surfaces = false;
    for (std::size_t g = 0; g < rig.rnd->camera_graphs().size(); ++g) {
        if (rig.rnd->camera_graph_place(g) != 1) continue;
        for (const jage::rendergraph::PassStats& pass : rig.rnd->camera_graphs()[g]->frame_data().passes)
            surfaces = surfaces || (!pass.culled && (pass.name.find("depth-normals") != std::string::npos || pass.name == "shadows"));
    }
    std::printf("    the lamp adds %.3f of the light around it to the rain\n", base > 0 ? sum / base : 0.0);
    JAGE_CHECK(base > 0 && sum > 0.01 * base && !surfaces);
}

namespace {
std::uint32_t rain_pipelines(const Rig& rig) {
    const auto& caps = rig.dev->capabilities();
    return caps.compute && caps.compute_buffers && caps.storage_buffers_graphics && caps.indirect_draws && caps.binding != jage::rhi::BindingModel::TextureSlots ? 10u : 3u;
}
}  // namespace

// The dry frame also prepares the depth draw and drop kernels where supported.
JAGE_TEST(rain, the_rain_pipeline_is_built_before_the_first_rain) {
    Rig rig;
    if (!rig.open("weather-rain-pipeline-test")) return;
    const rn::RenderSettings s = small(64, 36, 1);
    e::World w;
    const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 10, wk::WeatherPreset::Clear, wk::CloudTier::Layer);
    std::vector<float> px;
    JAGE_CHECK(still(rig, w, s, px));
    const wk::RenderStats dry = wk::render_stats(*rig.rnd);
    w.get<wk::Weather>(st.weather)->preset = wk::WeatherPreset::Custom;
    w.get<wk::Weather>(st.weather)->rain = 0.8f;
    JAGE_CHECK(still(rig, w, s, px));
    const wk::RenderStats wet = wk::render_stats(*rig.rnd);
    std::printf("rain pipelines: %u while dry, %u with the rain drawing %u streaks\n", dry.rain_pipelines, wet.rain_pipelines, wet.rain_streaks);
    JAGE_CHECK(!dry.rain && dry.rain_pipelines == rain_pipelines(rig) && wet.rain && wet.rain_streaks > 0 && wet.rain_pipelines == rain_pipelines(rig));
}

// Bug: a dry frame in play made the rain's programs itself, also while the worker made them for a rain that had come and gone
JAGE_TEST(rain, a_live_start_makes_no_program_of_the_rain_on_a_frame) {
    for (const bool wet : {false, true}) {
        Rig rig;
        if (!rig.open("weather-rain-live-test")) return;
        const rn::RenderSettings s = small(64, 36, 1);
        e::World w;
        wk::Weather& we = *w.get<wk::Weather>(wk::build_stage(*rig.rnd, w, 10, wk::WeatherPreset::Clear, wk::CloudTier::Layer).weather);
        wk::make_custom(we);
        const InPlay play(*rig.rnd);
        ProgramsMade made;
        std::vector<float> px;
        std::uint32_t frames = 0;
        // the weather changes with every frame until the programs stand
        for (const jage::test::HangDeadline deadline(240); wk::render_stats(*rig.rnd).rain_pipelines < rain_pipelines(rig) && deadline.open(); ++frames) {
            we.rain = (frames % 2 == 0) == wet ? 0.8f : 0.0f;
            JAGE_CHECK(draw(rig, w, s, px));
            made.take({"rain"});
        }
        we.rain = 0.8f;
        JAGE_CHECK(draw(rig, w, s, px));
        made.take({"rain"});
        const wk::RenderStats rs = wk::render_stats(*rig.rnd);
        std::printf("a start %s: the rain's programs stand after %u frames, %zu made on a frame, %zu beside; %u streaks in the next one\n", wet ? "in the rain" : "in the dry", frames, made.here, made.beside, rs.rain_streaks);
        JAGE_CHECK(rs.rain_pipelines == rain_pipelines(rig) && rs.rain && rs.rain_streaks > 0 && made.here == 0 && made.beside > 0);
    }
}

namespace {
// one of the stage's buildings: its cube and its material
rn::MeshRenderer stage_block(e::World& w) {
    rn::MeshRenderer block;
    e::Query q(w, e::QueryDesc{{e::type_id<rn::MeshRenderer>(), e::type_id<Transform>()}, {}, {}, {}, false});
    for (e::ChunkView& v : q.chunks()) for (std::size_t i = 0; i < v.count; ++i) if (v.get<Transform>()[i].position.x == -14.0f) block = v.get<rn::MeshRenderer>()[i];
    return block;
}
e::Entity roof_at(e::World& w, float height, const rn::MeshRenderer& block, float wide = 60) {
    const e::Entity roof = w.create<Transform, rn::MeshRenderer>();
    w.get<Transform>(roof)->position = {0, height, 0};
    w.get<Transform>(roof)->scale = {wide, 0.2f, wide};
    *w.get<rn::MeshRenderer>(roof) = block;
    return roof;
}
}  // namespace

// In a hall 100 m wide with a wall 45 m ahead the picture of full rain is the dry one, past the 32 m the map from above reaches too: it holds
// the roof along the rain's slant, whatever casts it a shadow. Without the map, or under a roof that covers nothing, the rain falls through.
JAGE_TEST(roof, no_streak_falls_under_a_roof) {
    Rig rig;
    if (!rig.open("weather-roof-test")) return;
    e::World w;
    const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 10, wk::WeatherPreset::Rain, wk::CloudTier::Layer);
    const float fog = [&] { wk::Weather& we = *w.get<wk::Weather>(st.weather); wk::make_custom(we); we.wind_speed = 10; we.wind_direction = 60; return we.fog_density; }();
    rn::MeshRenderer block = stage_block(w);
    JAGE_CHECK(block.mesh.id != 0);
    const e::Entity roof = roof_at(w, 6, block, 100), wall = roof_at(w, 3, block);
    w.get<Transform>(wall)->position = {0, 3, -45};
    w.get<Transform>(wall)->scale = {100, 8, 0.5f};
    rn::RenderSettings s = small(128, 72, 40);
    using Cover = rn::WeatherCover;
    // the share of the picture that the rain changes, against the same air without it (the rain's own haze as fog)
    const auto streaks = [&](rn::ShadowCastingMode shadows, rn::WeatherCover cover) {
        block.shadow_casting_mode = shadows;
        block.weather_cover = cover;
        *w.get<rn::MeshRenderer>(roof) = block;
        std::vector<float> dry, wet;
        wk::Weather* we = w.get<wk::Weather>(st.weather);
        we->rain = 0;
        we->fog_density = fog + static_cast<float>(wk::rain_extinction(static_cast<double>(0.8f)));
        JAGE_CHECK(still(rig, w, s, dry));
        we = w.get<wk::Weather>(st.weather);
        we->rain = 0.8f;
        we->fog_density = fog;
        JAGE_CHECK(still(rig, w, s, wet));
        JAGE_CHECK(wk::render_stats(*rig.rnd).rain_streaks > 1000 && wk::render_stats(*rig.rnd).overhead == s.overhead_map);
        // through a roof nobody sees one looks at the rain above it: that case counts from the top of the wall down, which no ray passes
        return changed_share(dry, wet, s.width, cover == Cover::Only ? s.height * 7 / 10 : 0, s.height, 0.02f);
    };
    using Shadow = rn::ShadowCastingMode;
    const double plain = streaks(Shadow::On, Cover::Auto), marked = streaks(Shadow::Off, Cover::On), proxy = streaks(Shadow::Off, Cover::Only);
    const double shadowless = streaks(Shadow::Off, Cover::Auto), refused = streaks(Shadow::On, Cover::Off);
    s.overhead_map = false;
    const double without = streaks(Shadow::On, Cover::Auto);
    s.overhead_map = true;
    // ten metres from its gate the hall lets one see the rain outside
    w.get<Transform>(roof)->position = {0, 6, 40};
    w.get<Transform>(wall)->position = {0, 3, 80};
    const double gate = streaks(Shadow::On, Cover::Auto);
    std::printf("    pixels the rain changes in the hall: %.4f, casting no shadow but marked %.4f, an unseen proxy %.4f; no cover: %.3f without a shadow, %.3f refused, %.3f without the map; seen through the gate %.3f\n", plain, marked, proxy, shadowless, refused, without, gate);
    JAGE_CHECK(plain < 0.002 && marked < 0.002 && proxy < 0.002);
    JAGE_CHECK(shadowless > 0.05 && refused > 0.05 && without > 0.05 && gate > 0.05);
}

// The map from above follows what falls: along the rain's mean slant in whole degrees, straight down over lying snow, none in dry air;
// and no rain falls over the clouds.
JAGE_TEST(roof, the_map_looks_along_the_fall_and_goes_with_the_rain) {
    Rig rig;
    if (!rig.open("weather-roof-map-test")) return;
    e::World w;
    const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 10, wk::WeatherPreset::Rain, wk::CloudTier::Layer);
    wk::make_custom(*w.get<wk::Weather>(st.weather));
    w.get<wk::Weather>(st.weather)->wind_speed = 10;
    w.get<wk::Weather>(st.weather)->wind_direction = 60;
    w.get<wk::Weather>(st.weather)->gustiness = 1;
    const rn::OverheadMap& map = rig.rnd->overhead_map();
    std::vector<float> px;
    std::uint64_t first = 0;
    // ten seconds of gusts: the mean wind stands, so does the map
    for (int f = 0; f < 10; ++f) {
        JAGE_CHECK(draw(rig, w, small(32, 18, 40.0f + static_cast<float>(f)), px));
        if (f == 0) first = map.places;
    }
    const wk::Vec3 downwind = wk::wind_vector(1, 60);
    const double lean = std::atan2(std::hypot(static_cast<double>(map.direction.x), static_cast<double>(map.direction.z)), -static_cast<double>(map.direction.y)) * 180 / kPi;
    std::printf("    the map leans %.3f degrees, %llu places in ten seconds of gusts\n", lean, static_cast<unsigned long long>(map.places));
    JAGE_CHECK(map.valid && map.places == first && std::fabs(lean - 47) < 0.01 && map.direction.x * downwind.x + map.direction.z * downwind.z > 0.6f);
    const e::Entity snow = w.create<Transform, wk::Snow>();
    *w.get<wk::Snow>(snow) = {.amount = 1, .height = -10};
    JAGE_CHECK(draw(rig, w, small(32, 18, 51), px) && map.valid && map.direction.y == -1.0f);
    w.destroy(snow);
    // over the deck and its rain a camera sees none
    const float over = w.get_read<wk::Weather>(st.weather)->cloud_altitude + w.get_read<wk::Weather>(st.weather)->cloud_thickness;
    w.get<Transform>(st.camera)->position.y = over;
    JAGE_CHECK(draw(rig, w, small(32, 18, 52), px) && wk::render_stats(*rig.rnd).rain && wk::render_stats(*rig.rnd).rain_streaks == 0);
    w.get<Transform>(st.camera)->position.y = 2;
    w.get<wk::Weather>(st.weather)->rain = 0;
    JAGE_CHECK(draw(rig, w, small(32, 18, 53), px) && !map.valid && !wk::render_stats(*rig.rnd).overhead);
}

namespace {
// The stage in full rain under an open sky at 10:00, the camera 2 m up and turned by `pitch` degrees.
wk::StageEntities rain_alone(Rig& rig, e::World& w, double pitch) {
    const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 10, wk::WeatherPreset::Rain, wk::CloudTier::Layer);
    wk::Weather& we = *w.get<wk::Weather>(st.weather);
    wk::make_custom(we);
    we.rain = 0.8f;
    we.cloud_coverage = we.cloud_density = we.cirrus = we.gustiness = 0;
    we.wind_speed = 5;
    we.wind_direction = 90;
    w.get<Transform>(st.camera)->rotation = {static_cast<float>(std::sin(pitch * kPi / 360)), 0, 0, static_cast<float>(std::cos(pitch * kPi / 360))};
    return st;
}
constexpr double kShown = 12;  // render.cpp's kRainShown: what the drops change before the ground and a wall grows with it
// a dark wall 16 m ahead over the whole picture: before it a drop only adds light
e::Entity dark_wall(e::World& w) {
    const e::Entity wall = w.create<Transform, rn::MeshRenderer>();
    *w.get<rn::MeshRenderer>(wall) = stage_block(w);
    w.get<Transform>(wall)->position = {0, 0, -16};
    w.get<Transform>(wall)->scale = {90, 60, 0.5f};
    return wall;
}
double added_light(const std::vector<float>& wet, const std::vector<float>& dry) {
    double sum = 0;
    for (std::size_t i = 0; i + 3 < wet.size(); i += 4) sum += static_cast<double>(luminance(&wet[i]) - luminance(&dry[i]));
    return sum;
}
}  // namespace

JAGE_TEST(weather_clock, the_drawn_gust_and_clouds_travel_twenty_centimetres_each_picture) {
    Rig rig;
    if (!rig.open("weather-front-clock")) return;
    e::World w;
    const auto st = wk::build_stage(*rig.rnd, w, 10, wk::WeatherPreset::Scattered, wk::CloudTier::Layer);
    auto& we = *w.get<wk::Weather>(st.weather);
    wk::make_custom(we);
    we.wind_speed = 12;
    we.wind_direction = 90;
    we.gustiness = 1;
    auto s = small(128, 72, 0);
    s.sim_base_hz = 30;
    double previous = 0, drift = 0;
    std::vector<float> px;
    for (std::uint64_t i = 0; i < 5; ++i) {
        s.sim_step = 361 + i / 2;
        s.sim_alpha = i % 2 == 0 ? 0 : 0.5;
        JAGE_CHECK(draw(rig, w, s, px));
        const auto& gust = rig.rnd->frame_override().gusts;
        const double x = gust.layers[0].carried_x, cloud = wk::render_stats(*rig.rnd).cloud_drift[0];
        JAGE_CHECK(!px.empty() && gust.active);
        if (i > 0) {
            JAGE_CHECK(std::fabs(x - previous - 0.2) < 1e-6);
            JAGE_CHECK(std::fabs(std::fabs(cloud - drift) - 0.2) < 1e-5);
        }
        previous = x;
        drift = cloud;
    }
}

JAGE_TEST(weather_clock, every_picture_of_rain_matches_a_clock_at_sixty_hz) {
    Rig rig;
    if (!rig.open("weather-drop-clock")) return;
    e::World w;
    const auto st = rain_alone(rig, w, -10);
    w.get<wk::Weather>(st.weather)->wind_speed = 0;
    dark_wall(w);
    auto s = small(160, 90, 12);
    s.rain_impacts = false;
    s.sim_base_hz = 30;
    std::vector<float> previous, px, reference;
    for (std::uint64_t i = 0; i < 5; ++i) {
        s.sim_step = 361 + i / 2;
        s.sim_alpha = i % 2 == 0 ? 0 : 0.5;
        const double start = std::floor(static_cast<double>(i / 2) * 1e9 / 30);
        const double end = std::floor(static_cast<double>(i / 2 + 1) * 1e9 / 30);
        auto expected = s;
        expected.sim_base_hz = 0;
        expected.time_seconds = (12e9 + start + (end - start) * s.sim_alpha) / 1e9;
        if (i == 0) JAGE_CHECK(still(rig, w, expected, reference));
        JAGE_CHECK(draw(rig, w, s, px) && wk::render_stats(*rig.rnd).rain_streaks > 0);
        JAGE_CHECK(draw(rig, w, expected, reference) && px == reference && px != previous);
        previous = px;
    }
    s.fixed_frames = true;
    s.time_seconds = static_cast<double>(jage::sim::Clock{30, 0, s.sim_step}.elapsed_ns(s.sim_step)) / 1e9;
    auto whole = s;
    whole.sim_base_hz = 0;
    JAGE_CHECK(draw(rig, w, s, px) && draw(rig, w, whole, reference));
    const auto bytes = px.size() * sizeof(float);
    JAGE_CHECK(bytes && reference.size() == px.size() && std::memcmp(px.data(), reference.data(), bytes) == 0);
    s.sim_alpha = 1;
    JAGE_CHECK(draw(rig, w, s, previous) && bytes && previous.size() == px.size() && std::memcmp(px.data(), previous.data(), bytes) == 0);
    std::printf("    fixed rain %016llx\n", static_cast<unsigned long long>(jage::core::xxh64(px.data(), bytes)));
}

// Acceptance (manual 38, "The rain's drops"): heavy rain before a dark wall is many faint streaks and no few white ones; before a bright sky it all but
// vanishes; and it goes on behind the single drops, finer and finer.
JAGE_TEST(rain_drops, heavy_rain_is_many_faint_streaks_near_and_finer_ones_far) {
    Rig rig;
    if (!rig.open("weather-rain-look")) return;
    e::World w;
    const wk::StageEntities st = rain_alone(rig, w, 12);
    w.get<wk::Weather>(st.weather)->rain = 1;
    rn::RenderSettings s = small(1280, 720, 40);
    s.rain_impacts = false;
    const e::Entity wall = w.create<Transform, rn::MeshRenderer>();
    *w.get<rn::MeshRenderer>(wall) = stage_block(w);
    struct Seen { double strongest = 0, covered = 0, mean = 0; };
    // the columns [x0, x1) of the upper half: what the drops change, in shares of the sky's brightness
    const auto look = [&](std::uint32_t x0, std::uint32_t x1) {
        Seen out;
        std::vector<float> dry, wet;
        s.rain_drops = false;
        JAGE_CHECK(still(rig, w, s, dry));
        s.rain_drops = true;
        JAGE_CHECK(still(rig, w, s, wet));
        if (dry.size() != wet.size() || dry.empty()) return out;
        const double sky = static_cast<double>(luminance(texel(dry, s.width, s.width - 40, 100)));
        std::vector<double> change;
        for (std::uint32_t y = 20; y < s.height / 2; ++y)
            for (std::uint32_t x = x0; x < x1; ++x) change.push_back(static_cast<double>(luminance(texel(wet, s.width, x, y)) - luminance(texel(dry, s.width, x, y))) / sky);
        for (const double c : change) { out.mean += c / static_cast<double>(change.size()); out.covered += std::fabs(c) > 0.001 * kShown ? 1.0 / static_cast<double>(change.size()) : 0.0; }
        std::nth_element(change.begin(), change.begin() + static_cast<std::ptrdiff_t>(change.size() / 1000), change.end(), std::greater<>());
        out.strongest = change[change.size() / 1000];
        return out;
    };
    const auto wall_at = [&](float metres) {
        w.get<Transform>(wall)->position = {-metres, 0, -metres};
        w.get<Transform>(wall)->scale = {2 * metres, 4 * metres, 0.5f};
        return look(40, s.width / 2 - 40);
    };
    const Seen near = wall_at(16), far = wall_at(120);
    std::string dir;
    namespace pf = jage::platform;
    if (pf::get_env("JAGE_RAIN_PICTURES", dir) && !dir.empty()) {
        jage::assets::Image image;
        image.width = s.width;
        image.height = s.height;
        std::string error;
        JAGE_CHECK(rig.rnd->render_to_image(w, s, image.pixels, error));
        JAGE_CHECK(pf::create_directories(dir) && pf::write_file(pf::join(dir, "rain.png"), jage::assets::encode_png(image)));
    }
    auto& lens = *w.get<rn::Camera>(st.camera);
    const float saved_near = lens.near_plane;
    lens.near_plane = 0.02f;
    const Seen close_clip = wall_at(120);
    lens.near_plane = saved_near;
    JAGE_CHECK(close_clip.covered > 1.15 * near.covered && close_clip.mean > near.mean);
    // the even sky, the sun behind the camera: before its glow a drop throws light out of the way
    w.get<wk::Sky>(st.sky)->sun_azimuth += 180;
    const Seen sky = look(s.width / 2 + 40, s.width - 40);
    std::printf("    in shares of the sky: a wall 16 m off, the thousandth %.4f, %.3f of it covered, mean %.5f; 120 m off %.4f, %.3f, %.5f; the sky mean %.5f\n", near.strongest, near.covered, near.mean, far.strongest, far.covered, far.mean, sky.mean);
    JAGE_CHECK(near.strongest < 0.2 && near.covered > 0.25);
    JAGE_CHECK(far.covered > 1.15 * near.covered && far.mean > near.mean);
    JAGE_CHECK(std::fabs(sky.mean) < 0.02);
}

// Acceptance (bug): half the rain's density shows the light of the whole, over twelve moments, before a wall 16 m off and before one 120 m off; and before the
// near one, a tree in a forest, it falls as evenly: with half of the near sheets gone the rain comes in surges, with bare crowns between.
JAGE_TEST(rain_drops, half_the_density_rains_as_evenly_before_a_near_wall) {
    Rig rig;
    if (!rig.open("weather-rain-even")) return;
    e::World w;
    const wk::StageEntities st = rain_alone(rig, w, 12);
    w.get<wk::Weather>(st.weather)->rain = 1;
    const e::Entity wall = dark_wall(w);
    rn::RenderSettings s = small(1280, 720, 40);
    s.rain_impacts = false;
    constexpr std::uint32_t kBlock = 80;
    constexpr int kMoments = 12;
    for (const float metres : {16.0f, 120.0f}) {
        w.get<Transform>(wall)->position = {0, 0, -metres};
        w.get<Transform>(wall)->scale = {90 * metres / 16, 60 * metres / 16, 0.5f};
        std::vector<double> blocks[2];
        std::vector<float> dry, wet;
        s.time_seconds = 40;
        s.rain_density = 1;
        s.rain_drops = false;
        JAGE_CHECK(still(rig, w, s, dry));
        s.rain_drops = true;
        for (int moment = 0; moment < kMoments; ++moment) {
            s.time_seconds = 40 + 7 * moment;
            for (int k = 0; k < 2; ++k) {
                s.rain_density = k == 0 ? 1.0f : 0.5f;
                JAGE_CHECK(still(rig, w, s, wet));
                if (dry.size() != wet.size() || dry.empty()) return;
                for (std::uint32_t y = 0; y + kBlock <= s.height / 2; y += kBlock)
                    for (std::uint32_t x = 0; x + kBlock <= s.width; x += kBlock) {
                        double sum = 0;
                        for (std::uint32_t j = 0; j < kBlock; ++j)
                            for (std::uint32_t i = 0; i < kBlock; ++i) sum += static_cast<double>(luminance(texel(wet, s.width, x + i, y + j)) - luminance(texel(dry, s.width, x + i, y + j)));
                        blocks[k].push_back(sum);
                    }
            }
        }
        double mean[2] = {0, 0}, spread[2] = {0, 0}, light[2][kMoments] = {};
        for (int k = 0; k < 2; ++k) {
            const std::size_t each = blocks[k].size() / kMoments;
            for (const double b : blocks[k]) mean[k] += b / static_cast<double>(blocks[k].size());
            for (const double b : blocks[k]) spread[k] += (b / mean[k] - 1) * (b / mean[k] - 1) / static_cast<double>(blocks[k].size());
            spread[k] = std::sqrt(spread[k]);
            for (std::size_t m = 0; m < static_cast<std::size_t>(kMoments); ++m) {
                for (std::size_t i = 0; i < each; ++i) light[k][m] += blocks[k][m * each + i] / static_cast<double>(each);
            }
        }
        std::printf("    a wall %.0f m off: half the density shows %.3f of the light; blocks and moments differ by %.3f of the mean, %.3f at the whole density; each moment's light, half and whole, in shares of the whole's mean:", static_cast<double>(metres), mean[1] / mean[0], spread[1], spread[0]);
        for (int m = 0; m < kMoments; ++m) std::printf(" %.2f/%.2f", light[1][m] / mean[0], light[0][m] / mean[0]);
        std::printf("\n");
        JAGE_CHECK(mean[0] > 0 && std::fabs(mean[1] / mean[0] - 1) < 0.15);
        if (metres < 20) JAGE_CHECK(spread[1] < 1.15 * spread[0]);
    }
}

JAGE_TEST(rain_drops, rain_buffers_fit_below_the_vertex_streams) {
    namespace sh = jage::shaders;
    const std::string lib = sh::engine_library_path();
    sh::CompileRequest req;
    req.source_path = jage::platform::join(lib, "weather/rain.slang");
    req.search_paths = {jage::platform::join(lib, "rhi"), jage::platform::join(lib, "renderer")};
    req.target = sh::Target::Metal;
    std::string text;
    JAGE_CHECK(jage::platform::read_text(req.source_path, text));
    for (const auto& [entry, stage] : sh::declared_entries(text)) {
        req.entry = entry;
        req.stage = stage;
        const auto result = sh::compile(req);
        JAGE_CHECK(result.ok);
        for (const sh::Binding& b : result.bindings) {
            if (b.kind != sh::BindingKind::StorageBuffer && b.kind != sh::BindingKind::ConstantBuffer) continue;
            if (b.slot >= 24) std::printf("    %s: %s at buffer index %u\n", entry.c_str(), b.name.c_str(), b.slot);
            JAGE_CHECK(b.slot < 24);
        }
    }
}

JAGE_TEST(rain_drops, each_drop_has_one_lighting_lane_and_each_sheet_one_lattice) {
    namespace sh = jage::shaders;
    const std::string lib = jage::shaders::engine_library_path();
    for (const auto target : {sh::Target::Spirv, sh::Target::Metal, sh::Target::Hlsl}) {
        const auto compile = [&](const char* entry, sh::Stage stage) {
            sh::CompileRequest req;
            req.source_path = jage::platform::join(lib, std::string_view(entry) == "csOrder" ? "weather/rain_order.slang" : "weather/rain.slang");
            req.search_paths = {jage::platform::join(lib, "rhi"), jage::platform::join(lib, "renderer")};
            req.entry = entry;
            req.stage = stage;
            req.target = target;
            auto result = sh::compile(req);
            if (!result.ok) std::printf("    %s: %s\n", entry, result.diagnostics.c_str());
            return result;
        };
        const auto find = compile("csFind", sh::Stage::Compute);
        const auto light = compile("csDrops", sh::Stage::Compute), draw = compile("vsDrops", sh::Stage::Vertex);
        const auto order = compile("csOrder", sh::Stage::Compute), sheet = compile("fsSheet", sh::Stage::Fragment);
        const auto triangle = compile("vsRainDepth", sh::Stage::Vertex), depth = compile("fsRainDepth", sh::Stage::Fragment);
        const auto binds = [](const sh::CompileResult& stage, std::string_view name, bool written, std::uint32_t bytes = 0) {
            return std::any_of(stage.bindings.begin(), stage.bindings.end(), [&](const sh::Binding& b) { return b.name == name && b.writable == written && (!bytes || bytes == b.size); });
        };
        const std::vector<std::uint32_t> group{wk::kDropBlock, 1, 1};
        JAGE_CHECK(light.ok && light.threadgroup == group && binds(light, "gDropCells", false) && binds(light, "gDropOut", true));
        const std::vector<std::uint32_t> scan{128, 1, 1};
        JAGE_CHECK(find.ok && find.threadgroup == group && binds(find, "gMasksOut", true) && !binds(find, "gDropOut", true));
        JAGE_CHECK(binds(light, "gOrder", false) && order.ok && order.threadgroup == scan && binds(order, "gMasks", false));
        JAGE_CHECK(binds(order, "gOrderOut", true) && binds(order, "gDrawOut", true) && binds(order, "gPush", false, 16));
        JAGE_CHECK(draw.ok && binds(draw, "gOrder", false) && binds(draw, "gDrops", false) && !binds(draw, "gClusterLights", false));
        JAGE_CHECK(sheet.ok && binds(sheet, "gSheets", false, 15840));
        const auto plain = compile("fsSheetPlain", sh::Stage::Fragment);
        JAGE_CHECK(plain.ok && binds(plain, "gSheets", false, 15840) && !binds(plain, "gCamera", false));
        const auto lines = compile("fsSheetLines", sh::Stage::Fragment), patches = compile("fsSheetPatches", sh::Stage::Fragment);
        JAGE_CHECK(lines.ok && !binds(lines, "gSheets", false) && patches.ok && binds(patches, "gSheets", false, 15840));
        JAGE_CHECK(triangle.ok && (!binds(triangle, "gPush", false) || binds(triangle, "gPush", false, 32)));
        JAGE_CHECK(depth.ok && binds(depth, "gRain", false, 1968) && binds(depth, "gPush", false, 32));
    }
}

// No two cells of the rain hold the same drops, and the quality's share of the rain is a share of its sheets behind the nearest too, the same ones in the next frame.
JAGE_TEST(rain_drops, every_cell_has_drops_of_its_own_and_half_the_density_half_the_sheets) {
    wk::CloudSky sky;
    sky.weather.rain = 1;
    wk::RainView v;
    v.eye[1] = v.origin[1] = 2;
    v.rain = 1;
    v.top = 4000;
    v.sky = &sky;
    const auto keys = [&](float density, double seconds, bool drops) {
        wk::RainSeen seen;
        v.density = density;
        v.seconds = seconds;
        wk::see_rain(v, seen);
        std::vector<std::uint32_t> out;
        for (const wk::RainCell& c : drops ? seen.drops : seen.sheets) out.push_back(c.key);
        std::sort(out.begin(), out.end());
        return out;
    };
    const std::vector<std::uint32_t> all = keys(1, 40, false), half = keys(0.5f, 40, false), next = keys(0.5f, 40 + 1.0 / 60, false), drops = keys(1, 40, true);
    std::vector<std::uint32_t> kept;
    std::set_intersection(half.begin(), half.end(), next.begin(), next.end(), std::back_inserter(kept));
    const auto own = [](std::vector<std::uint32_t> k) { return static_cast<std::size_t>(std::unique(k.begin(), k.end()) - k.begin()); };
    std::printf("    %zu blocks of drops, %zu of their own; %zu sheets, %zu of their own, %zu at half the density, %zu of them in the next frame\n", drops.size(), own(drops), all.size(), own(all), half.size(), kept.size());
    JAGE_CHECK(own(drops) * 100 > drops.size() * 99 && own(all) * 100 > all.size() * 99);
    JAGE_CHECK(std::includes(all.begin(), all.end(), half.begin(), half.end()));
    // the key's own 20 bits, then 3 of the octave
    const auto nearest = [](const std::vector<std::uint32_t>& k) { return static_cast<std::size_t>(std::count_if(k.begin(), k.end(), [](std::uint32_t c) { return ((c >> 9) & 7) < wk::kSheetWhole; })); };
    const std::size_t behind = all.size() - nearest(all), left = half.size() - nearest(half);
    JAGE_CHECK(nearest(all) > 0 && nearest(half) == nearest(all));
    JAGE_CHECK(left > behind * 4 / 10 && left < behind * 6 / 10 && kept.size() > half.size() * 9 / 10);
}

// Before the dark ground drops add light, before the sky they take no more than their share, and a lamp lights the ones around it; without them the rain's haze stays.
JAGE_TEST(rain_drops, drops_show_what_is_round_them_and_a_lamp_lights_them) {
    Rig rig;
    if (!rig.open("weather-rain-drops")) return;
    rn::RenderSettings s = small(320, 180, 40);
    s.rain_impacts = false;
    e::World w;
    const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 10, wk::WeatherPreset::Rain, wk::CloudTier::Layer);
    std::vector<float> dry, wet;
    const auto pair = [&] {
        s.rain_drops = false;
        const bool ok = still(rig, w, s, dry);
        const wk::RenderStats off = wk::render_stats(*rig.rnd);
        s.rain_drops = true;
        return ok && off.rain && off.rain_streaks == 0 && !off.overhead && still(rig, w, s, wet) && wk::render_stats(*rig.rnd).rain_streaks > 1000;
    };
    JAGE_CHECK(pair());
    if (dry.empty() || wet.empty()) return;
    // over the ground, the lower third, and against the sky, the upper one
    double brighter = 0, darker = 0, ground = 0;
    for (std::size_t i = std::size_t{s.width} * (s.height * 2 / 3) * 4; i < wet.size(); i += 4) {
        const double a = static_cast<double>(luminance(&wet[i])), b = static_cast<double>(luminance(&dry[i]));
        (a > b ? brighter : darker) += std::fabs(a - b);
        ground += b;
    }
    double taken = 0, sky = 0;
    for (std::size_t i = 0; i < std::size_t{s.width} * (s.height / 3) * 4; i += 4) { taken += static_cast<double>(luminance(&dry[i]) - luminance(&wet[i])); sky += static_cast<double>(luminance(&dry[i])); }
    std::printf("    at 10:00 the drops add %.4f of the ground's light and take %.4f of it, and %.4f of the sky's\n", brighter / ground, darker / ground, taken / sky);
    // a drop takes no light: before a ground as bright as the mean of what stands round it the drops change nothing in sum
    JAGE_CHECK(brighter > 0.001 * kShown * ground && std::fabs(brighter - darker) < 0.002 * kShown * ground && std::fabs(taken / sky) < 0.03);
    // at night, a lamp of 4 m reach 6 m ahead at the eye's height
    w.get<wk::Sky>(st.sky)->time_of_day = 23;
    w.get<Transform>(st.camera)->rotation = {0, 0, 0, 1};
    const e::Entity lamp = w.create<Transform, rn::Light>();
    w.get<Transform>(lamp)->position = {0, 2, -6};
    rn::Light& l = *w.get<rn::Light>(lamp);
    l.kind = rn::LightKind::Point;
    rn::set_reference_intensity(l, 40);
    l.range = 4;
    l.shadows = false;
    // the light the drops add a pixel within 40 pixels of the lamp, and in the left fifth of the picture
    const auto added = [&](bool near) {
        double sum = 0;
        std::size_t n = 0;
        for (std::uint32_t y = 0; y < s.height; ++y)
            for (std::uint32_t x = 0; x < s.width; ++x) {
                const double dx = static_cast<double>(x) - 160, dy = static_cast<double>(y) - 90;
                if (near ? dx * dx + dy * dy > 1600 : x >= s.width / 5) continue;
                sum += static_cast<double>(luminance(texel(wet, s.width, x, y)) - luminance(texel(dry, s.width, x, y)));
                ++n;
            }
        return sum / static_cast<double>(n);
    };
    JAGE_CHECK(pair());
    const double near = added(true), far = added(false);
    // fog of 0.1 per metre takes about half of it on the way
    wk::Weather& air = *w.get<wk::Weather>(st.weather);
    wk::make_custom(air);  // a preset keeps its own fog
    air.fog_density = 0.1f;
    JAGE_CHECK(pair());
    const double fogged = added(true);
    double glow = 0;
    for (std::uint32_t y = 50; y < 130; ++y) for (std::uint32_t x = 120; x < 200; ++x) glow += static_cast<double>(luminance(texel(dry, s.width, x, y))) / 6400;
    std::printf("    at night the drops add %.2e a pixel near the lamp, %.2e far from it, %.2e near it in thick fog that glows by %.3f\n", near, far, fogged, glow);
    JAGE_CHECK(near > 0 && near > 3 * far && fogged > 0 && fogged < 0.8 * near);
}

namespace {
// `n` frames of a running world at 60 Hz, its effects among them when it has a vfx system; the impacts of each into `out`
bool rain_frames(Rig& rig, e::World& w, rn::RenderSettings& s, int n, std::vector<float>& px, std::vector<wk::RainImpact>* out = nullptr) {
    for (int f = 0; f < n; ++f) {
        s.time_seconds += 1.0 / 60.0;
        if (jage::vfx::System* sys = jage::vfx::system_of(w)) sys->update(1.0f / 60, 1);
        if (!draw(rig, w, s, px)) return false;
        if (out == nullptr) continue;
        const std::vector<wk::RainImpact> frame = wk::rain_impacts(*rig.rnd);
        out->insert(out->end(), frame.begin(), frame.end());
    }
    return true;
}
}  // namespace

static void check_splash_clock(int hz) {
    Rig rig;
    if (!rig.open("weather-splash-clock")) return;
    e::World w;
    const auto st = rain_alone(rig, w, -25);
    w.get<wk::Weather>(st.weather)->wind_speed = 0;
    auto s = small(160, 90, 12);
    s.water_weather_tier = rn::WaterWeatherTier::High;
    s.rain_drops = false;
    s.sim_base_hz = 30;
    s.sim_step = 360;
    std::vector<float> px, still_px;
    JAGE_CHECK(splashes_stand(rig, [&] { return draw(rig, w, s, px); }));
    const int frames = hz / 30;
    int picked = 0, moved = 0;
    double ms = 0;
    for (int i = 0; i < hz; ++i) {
        if (i % frames == 0) ++s.sim_step;
        s.sim_alpha = static_cast<double>(i % frames + 1) / frames;
        still_px.swap(px);
        JAGE_CHECK(draw(rig, w, s, px));
        const auto stats = wk::render_stats(*rig.rnd);
        ms += stats.rain_impacts_ms;
        if (stats.rain_impacts > 0) ++picked;
        if (px != still_px && stats.rain_splashes > 0) ++moved;
    }
    std::printf("    High at %d Hz: %.5f ms per picture for rain impacts, %d picks, %d changed pictures\n", hz, ms / hz, picked, moved);
    JAGE_CHECK(picked == 30 && moved == hz);
    JAGE_CHECK(draw(rig, w, s, still_px) && wk::render_stats(*rig.rnd).rain_impacts == 0 && still_px == px);
}

JAGE_TEST(rain_impacts, splashes_move_at_sixty_hz_and_pick_at_thirty) { check_splash_clock(60); }
JAGE_TEST(rain_impacts, splashes_move_at_one_hundred_twenty_hz_and_pick_at_thirty) { check_splash_clock(120); }

// Acceptance: the rain ends on what it meets first, as many times a second as the tier says, within the tier's reach; none in a dry zone,
// none without the map from above or with the switch off, and its splashes only ever add light.
JAGE_TEST(rain_impacts, the_rain_ends_on_the_ground_or_on_the_roof_over_it) {
    Rig rig;
    if (!rig.open("weather-rain-impacts")) return;
    e::World w;
    const wk::StageEntities st = rain_alone(rig, w, -25);
    rn::RenderSettings s = small(320, 180, 40);
    s.rain_drops = false;
    std::vector<float> px;
    std::vector<wk::RainImpact> hits;
    const auto far = [&](const wk::RainImpact& h) { return std::hypot(h.position[0], h.position[2]); };
    struct Tier { rn::WaterWeatherTier tier; double rate, reach; };
    for (const Tier& t : {Tier{rn::WaterWeatherTier::High, 64 * 60, 14}, Tier{rn::WaterWeatherTier::Medium, 48 * 60, 12}, Tier{rn::WaterWeatherTier::Low, 24 * 60, 9}}) {
        s.water_weather_tier = t.tier;
        JAGE_CHECK(rain_frames(rig, w, s, 8, px));
        hits.clear();
        const std::uint64_t before = wk::render_stats(*rig.rnd).rain_impacts_total;
        JAGE_CHECK(rain_frames(rig, w, s, 60, px, &hits));
        const wk::RenderStats stats = wk::render_stats(*rig.rnd);
        const double made = static_cast<double>(stats.rain_impacts_total - before);
        double low = 1e9, high = -1e9, reach = 0;
        for (const wk::RainImpact& h : hits) { low = std::min(low, h.position[1]); high = std::max(high, h.position[1]); reach = std::max(reach, far(h)); }
        std::printf("    tier %d: %.0f impacts a second, %.0f in 60 frames from %.3f to %.3f m high, the farthest %.2f m away, %u splashes, %.3f ms\n", static_cast<int>(t.tier), static_cast<double>(stats.rain_impact_rate), made,
                    low, high, reach, stats.rain_splashes, stats.rain_impacts_ms);
        JAGE_CHECK(std::fabs(static_cast<double>(stats.rain_impact_rate) - 0.8 * t.rate) < 1 && made > 0.9 * 0.8 * t.rate && made < 1.02 * 0.8 * t.rate && made == static_cast<double>(hits.size()));
        JAGE_CHECK(low > -0.05 && high < 0.05 && reach > 0.8 * t.reach && reach < t.reach + 0.3);
        JAGE_CHECK(stats.rain_impacts_water == 0 && stats.rain_splashes > 0 && rig.rnd->frame_override().rain_rings == 0.8f);
    }
    s.water_weather_tier = rn::WaterWeatherTier::High;
    // the splashes add light and take none
    std::vector<float> without;
    JAGE_CHECK(rain_frames(rig, w, s, 8, px));
    s.rain_impacts = false;
    JAGE_CHECK(draw(rig, w, s, without));
    std::size_t brighter = 0, darker = 0;
    for (std::size_t i = 0; i + 3 < px.size() && px.size() == without.size(); i += 4) {
        const float a = luminance(&px[i]), b = luminance(&without[i]);
        if (a > b * 1.02f) ++brighter;
        if (a < b * 0.98f) ++darker;
    }
    const wk::RenderStats off = wk::render_stats(*rig.rnd);
    std::printf("    the splashes brighten %zu pixels and darken %zu\n", brighter, darker);
    JAGE_CHECK(brighter > 100 && darker == 0);
    JAGE_CHECK(off.rain_impacts == 0 && off.rain_splashes == 0 && off.rain_impact_rate == 0 && !off.overhead && rig.rnd->frame_override().rain_rings < 0);
    s.rain_impacts = true;
    s.overhead_map = false;
    JAGE_CHECK(rain_frames(rig, w, s, 8, px) && wk::render_stats(*rig.rnd).rain_impacts == 0);
    s.overhead_map = true;
    // a dry zone to the right of the camera
    const e::Entity dry = w.create<Transform, wk::WeatherZone>();
    w.get<Transform>(dry)->position = {40, 0, 0};
    {
        const wk::Weather& we = *w.get_read<wk::Weather>(st.weather);
        wk::WeatherZone& z = *w.get<wk::WeatherZone>(dry);
        z.size = {80, 200, 200};
        z.blend = 0.5f;
        z.preset = wk::WeatherPreset::Custom;
        z.wind_speed = we.wind_speed;
        z.wind_direction = we.wind_direction;
        z.gustiness = 0;
        z.rain = 0;
    }
    hits.clear();
    JAGE_CHECK(rain_frames(rig, w, s, 30, px, &hits));
    std::size_t left = 0, right = 0;
    for (const wk::RainImpact& h : hits) ++(h.position[0] > 1 ? right : left);
    std::printf("    beside a dry zone: %zu impacts in the rain, %zu in the zone\n", left, right);
    JAGE_CHECK(left > 100 && right == 0);
    w.destroy(dry);
    // a roof over the camera takes them all
    (void)roof_at(w, 6, stage_block(w));
    JAGE_CHECK(rain_frames(rig, w, s, 8, px));
    hits.clear();
    JAGE_CHECK(rain_frames(rig, w, s, 30, px, &hits));
    std::size_t under = 0;
    for (const wk::RainImpact& h : hits) if (h.position[1] < 6.0) ++under;
    std::printf("    under a roof: %zu impacts, %zu of them below it\n", hits.size(), under);
    JAGE_CHECK(hits.size() > 100 && under == 0);
}

// Acceptance (manual 38, "Wetness"): the world's Wetness wets the ground in view and none of it under a roof, a zone shows its own, and a
// dry or switched off one leaves the bits of a world without it.
JAGE_TEST(wetness, the_ground_is_wet_in_the_open_and_dry_under_a_roof_and_in_a_dry_zone) {
    Rig rig;
    if (!rig.open("weather-wetness-test")) return;
    e::World w;
    const wk::StageEntities st = rain_alone(rig, w, -45);
    w.get<wk::Weather>(st.weather)->rain = 0;
    rn::RenderSettings s = small(160, 90, 3);
    const rn::FrameOverride::Wet& shown = rig.rnd->frame_override().wet;
    // the share of the pixels in columns [x0, x1) that two pictures show more than 3 percent apart
    const auto apart = [&](const std::vector<float>& a, const std::vector<float>& b, std::uint32_t x0, std::uint32_t x1) {
        std::size_t n = 0;
        for (std::uint32_t y = 0; y < s.height; ++y) for (std::uint32_t x = x0; x < x1; ++x) n += std::fabs(luminance(texel(a, s.width, x, y)) - luminance(texel(b, s.width, x, y))) > 0.03f * luminance(texel(b, s.width, x, y)) ? 1u : 0u;
        return static_cast<double>(n) / static_cast<double>(std::size_t{s.height} * (x1 - x0));
    };
    std::vector<float> none, dry, wet;
    JAGE_CHECK(still(rig, w, s, none) && !shown.any() && !wk::render_stats(*rig.rnd).overhead);
    const e::Entity ground = w.create<wk::Wetness>();
    JAGE_CHECK(still(rig, w, s, dry) && !shown.any() && dry == none);
    *w.get<wk::Wetness>(ground) = {.level = 1, .water = 0.5f, .puddles = 0.4f};
    JAGE_CHECK(still(rig, w, s, wet) && shown.film == 1.0f && std::fabs(shown.share - 0.2f) < 1e-6f && shown.zones == 0 && wk::render_stats(*rig.rnd).overhead);
    if (none.empty() || dry.size() != none.size() || wet.size() != none.size()) return;
    const double open = apart(wet, none, 0, s.width);
    s.rain_wetness = false;
    JAGE_CHECK(still(rig, w, s, dry) && !shown.any() && dry == none);
    s.rain_wetness = true;
    // a dry zone to the right of the camera
    const e::Entity zone = w.create<Transform, wk::WeatherZone, wk::Wetness>();
    w.get<Transform>(zone)->position = {40, 0, 0};
    wk::WeatherZone& z = *w.get<wk::WeatherZone>(zone);
    z.size = {80, 200, 200};
    z.blend = 0.5f;
    w.get<wk::Wetness>(ground)->level = w.get<wk::Wetness>(ground)->water = 0;
    JAGE_CHECK(still(rig, w, s, dry) && !shown.any());
    w.get<wk::Wetness>(ground)->level = 1;
    JAGE_CHECK(still(rig, w, s, wet) && shown.zones == 1 && shown.zone[0][0] == 0.0f);
    const double left = apart(wet, dry, 0, s.width / 2 - 8), right = apart(wet, dry, s.width * 3 / 4, s.width);
    w.destroy(zone);
    // under a roof over all the camera sees
    const e::Entity roof = roof_at(w, 6, stage_block(w));
    w.get<wk::Wetness>(ground)->level = 0;
    JAGE_CHECK(still(rig, w, s, dry));
    w.get<wk::Wetness>(ground)->level = 1;
    JAGE_CHECK(still(rig, w, s, wet) && shown.film == 1.0f);
    const double under = apart(wet, dry, 0, s.width);
    w.destroy(roof);
    std::printf("    pixels the wetness changes: %.3f in the open, %.3f beside a dry zone, %.4f in it, %.4f under a roof\n", open, left, right, under);
    JAGE_CHECK(open > 0.9 && left > 0.9 && right < 0.01 && under < 0.01);
}

// Acceptance: the impacts leave decals within the tier's budget, none with their switch off, and a project's effect stands for the built-in splashes.
JAGE_TEST(rain_impacts, decals_stay_in_the_budget_and_a_projects_effect_replaces_the_splashes) {
    namespace v = jage::vfx;
    Rig rig;
    if (!rig.open("weather-rain-impact-effect")) return;
    e::World w;
    v::link_vfx_components();
    const wk::StageEntities st = rain_alone(rig, w, -25);
    v::System& sys = v::system_for(w);
    rn::RenderSettings s = small(160, 90, 40);
    std::vector<float> px;
    std::uint32_t most = 0;
    for (int f = 0; f < 240; ++f) {
        JAGE_CHECK(rain_frames(rig, w, s, 1, px));
        most = std::max(most, sys.decal_count());
    }
    std::uint32_t ripples = 0;
    for (std::uint32_t i = 0; i < sys.decal_count(); ++i) if (sys.decal(i).look == v::ParticleDecalLook::Ripple) ++ripples;
    const std::uint64_t placed = wk::render_stats(*rig.rnd).rain_decals_total;
    std::printf("    four seconds of rain: %llu decals, at most %u at once, %u of the last %u ripples\n", static_cast<unsigned long long>(placed), most, ripples, sys.decal_count());
    JAGE_CHECK(placed > 24 && most > 12 && most <= 24 && ripples > 0 && ripples < sys.decal_count());
    s.rain_decals = false;
    JAGE_CHECK(rain_frames(rig, w, s, 30, px) && wk::render_stats(*rig.rnd).rain_decals_total == placed && wk::render_stats(*rig.rnd).rain_splashes > 0);
    // three grains a hit, thrown up from a source far away
    const e::Entity effect = w.create<Transform, v::ParticleEmitter>();
    w.get<Transform>(effect)->position = {500, 80, 0};
    {
        v::ParticleEmitter& m = *w.get<v::ParticleEmitter>(effect);
        m.play_on_awake = m.loop = m.auto_random_seed = false;
        m.seed = 7;
        m.simulation_space = v::ParticleSpace::World;
        m.path = v::ParticlePath::Cpu;
        m.emission_rate = v::constant(0);
        m.start_lifetime = v::constant(0.2f);
        m.start_speed = v::constant(1);
        m.start_size = v::constant(0.01f);
        m.max_particles = 4000;
        m.bursts.push_back({0, 3, 3});
    }
    w.get<wk::Weather>(st.weather)->rain_impact_effect = jage::schema::EntityRef{effect.id()};
    JAGE_CHECK(rain_frames(rig, w, s, 40, px));
    const v::ParticleData* data = w.get_read<v::ParticleData>(effect);
    const std::size_t grains = data != nullptr ? data->particles.size() : 0;
    float far = 0;
    if (data != nullptr) for (const v::Particle& p : data->particles) far = std::max(far, std::hypot(p.position.x, p.position.z));
    std::printf("    the project's effect: %zu grains in the air, the farthest %.2f m from the camera, %u built-in splashes\n", grains, static_cast<double>(far), wk::render_stats(*rig.rnd).rain_splashes);
    JAGE_CHECK(grains > 300 && far < 15 && wk::render_stats(*rig.rnd).rain_splashes == 0);
    v::release_system(w);
}

// Rain blown away along the view shows short streaks: they carry the light of the long ones seen from the side.
JAGE_TEST(rain_drops, a_drop_seen_along_its_fall_carries_its_light) {
    Rig rig;
    if (!rig.open("weather-rain-drop-light")) return;
    rn::RenderSettings s = small(320, 180, 40);
    s.rain_impacts = false;
    // a quarter of the drops at four times the light: a long streak of a small drop is less than the picture's half floats add up
    s.rain_density = 0.25f;
    e::World w;
    const wk::StageEntities st = rain_alone(rig, w, -6);
    const e::Entity wall = dark_wall(w);
    w.get<wk::Weather>(st.weather)->wind_speed = 30;
    const auto blown = [&](float towards) {
        w.get<wk::Weather>(st.weather)->wind_direction = towards;
        double sum = 0;
        std::vector<float> dry, wet;
        // the single drops before a wall 5 m off, others in every frame: a wind across the view leaves them as far away as they were
        for (int f = 0; f < 24; ++f) {
            s.time_seconds += 0.4;
            w.get<Transform>(st.camera)->position.z = 1.1f * static_cast<float>(f);
            w.get<Transform>(wall)->position.z = 1.1f * static_cast<float>(f) - 5;
            s.rain_drops = false;
            if (!draw(rig, w, s, dry)) return -1.0;
            s.rain_drops = true;
            if (!draw(rig, w, s, wet)) return -1.0;
            sum += added_light(wet, dry);
        }
        return sum;
    };
    const double across = blown(90), along = blown(180);
    std::printf("    a 30 m/s wind across the view: %.3f added, along it %.3f, ratio %.2f\n", across, along, across > 0 ? along / across : 0.0);
    JAGE_CHECK(across > 0 && along > 0.85 * across && along < 1.2 * across);
}

// Bug: the wind of the moment stood for the wind since the start, so a gust of 0.2 m/s after 40 s set every drop six metres aside.
JAGE_TEST(rain_drops, a_gust_moves_the_drops_from_where_they_are) {
    Rig rig;
    if (!rig.open("weather-rain-gust")) return;
    rn::RenderSettings s = small(160, 90, 40);
    s.rain_impacts = false;
    e::World w;
    const wk::StageEntities st = rain_alone(rig, w, -10);
    dark_wall(w);
    // the frame after 40 s, in the wind that blew and in the gust; and what a camera on its way at 10 m/s sees in the same frame
    const auto last = [&](float speed, float moved, std::vector<float>& px) {
        w.get<wk::Weather>(st.weather)->wind_speed = 5;
        w.get<Transform>(st.camera)->position.x = -moved / 60.0f;
        s.time_seconds = 40;
        if (!draw(rig, w, s, px)) return false;
        w.get<wk::Weather>(st.weather)->wind_speed = speed;
        w.get<Transform>(st.camera)->position.x = 0;
        s.time_seconds = 40 + 1.0 / 60.0;
        return draw(rig, w, s, px);
    };
    std::vector<float> dry, steady, gust, moving;
    s.rain_drops = false;
    JAGE_CHECK(last(5, 0, dry));
    s.rain_drops = true;
    JAGE_CHECK(last(5, 0, steady) && last(5.2f, 0, gust) && last(5, 10, moving));
    if (dry.empty() || steady.empty() || gust.empty() || moving.empty()) return;
    const auto apart = [&](const std::vector<float>& a) {
        double sum = 0;
        for (std::size_t i = 0; i < a.size(); i += 4) sum += static_cast<double>(std::fabs(luminance(&a[i]) - luminance(&steady[i])));
        return sum / added_light(steady, dry);
    };
    const double gusted = apart(gust), blurred = apart(moving);
    std::printf("    apart from the steady rain, in shares of its light: the gust %.3f, the moving camera's blur %.3f\n", gusted, blurred);
    JAGE_CHECK(gusted < 0.7 && blurred > 0.2);
}

// Under the temporal method the rain falls over the reconstructed picture: the surfaces behind it keep their history, and no history holds a drop, so
// the frame after the last drop is the one of a rain that never drew any.
JAGE_TEST(rain, temporal_streaks_keep_their_contribution_and_leave_no_next_frame_trail) {
    struct Frames {
        std::vector<float> pixels, reactive;
    } wet[2], dry[2], ended[2], plain_wet, plain_dry;
    enum class Drops { None, All, UntilTheLast };
    const auto run = [](bool temporal, Drops drops, rn::AaTemporalQuality quality, Frames& out) {
        Rig rig;
        if (!rig.open("weather-temporal-rain-contribution")) return false;
        if (!rn::temporal_capable(rig.dev->capabilities())) return false;
        auto reader = std::make_unique<rn::test::VelocityReader>(*rig.dev);
        rn::test::VelocityReader* velocity = reader.get();
        rig.rnd->add_feature(std::move(reader));
        e::World world;
        const wk::StageEntities stage = wk::build_stage(*rig.rnd, world, 10, wk::WeatherPreset::Custom, wk::CloudTier::Layer);
        wk::Weather& weather = *world.get<wk::Weather>(stage.weather);
        weather.rain = 0.8f;
        weather.fog_density = air_less_rain(0.0024f, weather.rain);
        weather.cloud_coverage = 0;
        weather.cloud_density = 0;
        weather.cirrus = 0;
        rn::RenderSettings settings = small(128, 72, 40);
        settings.rain_impacts = false;
        settings.rain_drops = drops != Drops::None;
        settings.aa_method = temporal ? rn::AaMethod::Temporal : rn::AaMethod::None;
        settings.aa_temporal_quality = quality;
        for (std::uint32_t frame = 1; frame <= 64; ++frame) {
            settings.time_seconds = 40.0 + static_cast<double>(frame) / 60.0;
            if (frame == 64 && drops == Drops::UntilTheLast) settings.rain_drops = false;
            if (!draw(rig, world, settings, out.pixels)) return false;
            if (frame == 64) out.reactive = velocity->reactive();
        }
        return true;
    };
    Rig capability;
    if (!capability.open("weather-temporal-rain-capability")) return;
    if (!rn::temporal_capable(capability.dev->capabilities())) return;
    const rn::AaTemporalQuality qualities[2] = {rn::AaTemporalQuality::High, rn::AaTemporalQuality::Low};
    JAGE_CHECK(run(false, Drops::All, qualities[0], plain_wet) && run(false, Drops::None, qualities[0], plain_dry));
    if (plain_wet.pixels.empty() || plain_dry.pixels.empty()) return;
    const auto apart = [](const std::vector<float>& a, const std::vector<float>& b, std::size_t base) {
        double sum = 0;
        for (std::size_t channel = 0; channel < 3; ++channel) sum += std::fabs(rn::aa_level(static_cast<double>(a[base + channel])) - rn::aa_level(static_cast<double>(b[base + channel])));
        return sum / 3;
    };
    for (std::size_t q = 0; q < 2; ++q) {
        JAGE_CHECK(run(true, Drops::All, qualities[q], wet[q]) && run(true, Drops::None, qualities[q], dry[q]) && run(true, Drops::UntilTheLast, qualities[q], ended[q]));
        if (wet[q].pixels.empty() || dry[q].pixels.empty() || ended[q].pixels.empty()) return;
        double method = 0, plain = 0, trail = 0;
        std::size_t contributing = 0;
        for (std::size_t base = 0; base + 3 < wet[q].pixels.size(); base += 4) {
            trail = std::max(trail, apart(ended[q].pixels, dry[q].pixels, base));
            const double once = apart(plain_wet.pixels, plain_dry.pixels, base);
            if (once <= 1.0) continue;
            method += apart(wet[q].pixels, dry[q].pixels, base);
            plain += once;
            ++contributing;
        }
        const double ratio = plain > 0 ? method / plain : 0;
        std::printf("    %s rain contribution %.3f over %zu pixels; the frame after the last drop at most %.3f levels from one without\n", q == 0 ? "high" : "low", ratio, contributing, trail);
        JAGE_CHECK(contributing > 50 && ratio >= 0.95 && ratio <= 1.05);
        JAGE_CHECK(trail < 0.1);
        JAGE_CHECK(!wet[q].reactive.empty() && wet[q].reactive == dry[q].reactive);
    }
}

// Acceptance: rain draws only with rain above zero: the streak pass is there with the Rain preset and absent with Clear, its streaks
// scale with the rain, and the picture changes.
JAGE_TEST(rain, the_streaks_draw_only_with_rain) {
    Rig rig;
    if (!rig.open("weather-rain-test")) return;
    const rn::RenderSettings s = small(128, 72, 40);
    std::vector<float> dry, wet;
    wk::RenderStats stats_dry, stats_wet;
    std::uint32_t passes_dry = 0, passes_wet = 0;
    for (int i = 0; i < 2; ++i) {
        e::World w;
        const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 10, i == 0 ? wk::WeatherPreset::Clear : wk::WeatherPreset::Rain, wk::CloudTier::Layer);
        if (i == 1) {
            // the same overcast and fog as the dry world, only the rain differs
            wk::Weather& we = *w.get<wk::Weather>(st.weather);
            const wk::ResolvedWeather rain = wk::preset_weather(wk::WeatherPreset::Rain, we);
            we.preset = wk::WeatherPreset::Custom;
            we.cloud_coverage = rain.cloud_coverage;
            we.cloud_density = rain.cloud_density;
            we.cirrus = rain.cirrus;
            we.fog_density = rain.fog_density;
            we.rain = 0.8f;
        }
        std::vector<float>& out = i == 0 ? dry : wet;
        JAGE_CHECK(still(rig, w, s, out));
        (i == 0 ? passes_dry : passes_wet) = rig.rnd->stats().feature_passes;
        (i == 0 ? stats_dry : stats_wet) = wk::render_stats(*rig.rnd);
    }
    if (dry.empty() || wet.empty()) return;
    std::printf("rain: dry %u streaks %u passes, wet %u streaks %u passes\n", stats_dry.rain_streaks, passes_dry, stats_wet.rain_streaks, passes_wet);
    JAGE_CHECK(!stats_dry.rain && stats_dry.rain_streaks == 0);
    JAGE_CHECK(stats_wet.rain && stats_wet.rain_streaks > 1000);
    JAGE_CHECK(passes_wet == passes_dry + 1);
    JAGE_CHECK(changed_share(dry, wet, s.width, s.height / 2, s.height, 0.02f) > 0.3);
    // the streaks scale with the amount: half the rain, half the streaks
    e::World w;
    const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 10, wk::WeatherPreset::Custom, wk::CloudTier::Layer);
    w.get<wk::Weather>(st.weather)->rain = 0.4f;
    std::vector<float> half;
    JAGE_CHECK(still(rig, w, s, half));
    const wk::RenderStats stats_half = wk::render_stats(*rig.rnd);
    JAGE_CHECK(stats_half.rain_streaks > 0 && stats_half.rain_streaks < stats_wet.rain_streaks);
    // the quality's rain density (key weather.rain_density) halves the streaks of the same rain
    rn::RenderSettings sparse = s;
    sparse.rain_density = 0.5f;
    JAGE_CHECK(still(rig, w, sparse, half));
    const std::uint32_t thinned = wk::render_stats(*rig.rnd).rain_streaks;
    std::printf("rain: 0.4 of the rain %u streaks, at density 0.5 %u\n", stats_half.rain_streaks, thinned);
    JAGE_CHECK(thinned * 2 >= stats_half.rain_streaks - 1 && thinned * 2 <= stats_half.rain_streaks + 1);
    // a world without weather draws no rain: the stage minus its Weather
    e::World bare;
    const wk::StageEntities sb = wk::build_stage(*rig.rnd, bare, 10, wk::WeatherPreset::Clear, wk::CloudTier::Layer);
    bare.destroy(sb.weather);
    std::vector<float> none;
    JAGE_CHECK(still(rig, bare, s, none));
    JAGE_CHECK(wk::render_stats(*rig.rnd).rain_streaks == 0 && !wk::render_stats(*rig.rnd).rain);
}

JAGE_TEST(fog, air_against_black_follows_the_camera_while_the_sky_table_builds) {
    Rig rig;
    if (!rig.open("weather-fog-exposure-test")) return;
    e::World w;
    const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 12, wk::WeatherPreset::Clear, wk::CloudTier::Layer);
    w.get<Transform>(st.camera)->rotation = {0, 0, 0, 1};
    add_fog_plate(rig, w);
    rn::RenderSettings s = small(96, 54, 3);
    s.sky_gpu_tables = false;
    s.environment_amortised = true;
    std::string error;
    std::vector<float> base, bright;
    rn::Camera& cam = *w.get<rn::Camera>(st.camera);
    cam.exposure_mode = rn::ExposureMode::Fixed;
    cam.ev100 = 15;
    if (!rig.rnd->render_to_float(w, s, base, error)) { JAGE_CHECK(false); return; }
    cam.ev100 = 14;
    if (!rig.rnd->render_to_float(w, s, bright, error)) { JAGE_CHECK(false); return; }
    JAGE_CHECK(wk::render_stats(*rig.rnd).table_pending);
    const float a = luminance(texel(base, s.width, 47, 24)), b = luminance(texel(bright, s.width, 47, 24));
    std::printf("fog on black at EV100 15 and 14: %.6f and %.6f\n", static_cast<double>(a), static_cast<double>(b));
    JAGE_CHECK(a > 0 && relative_error(b, 2 * a) < 0.002f);
}

// Acceptance: with a Weather the fog is its medium along the ray (manual 38, "The medium"): dense fog takes a distant building to the sky
// behind it, thin fog leaves it, and the building's light falls with distance by the medium's extinction at its height, per channel.
JAGE_TEST(fog, the_fog_is_the_weathers_medium_along_the_ray) {
    Rig rig;
    if (!rig.open("weather-fog-test")) return;
    const rn::RenderSettings s = small(96, 54, 3);
    // the pixel left of the centre and above the horizon sees the building 249 m ahead of the origin, in the middle of its face; the stage's
    // camera has 70 degrees
    const float tan_y = std::tan(35.0f * static_cast<float>(kPi) / 180.0f), tan_x = tan_y * 96.0f / 54.0f;
    const float nx = 47.5f / 96.0f * 2.0f - 1.0f, ny = 1.0f - 24.5f / 54.0f * 2.0f, dl = std::sqrt(nx * nx * tan_x * tan_x + ny * ny * tan_y * tan_y + 1.0f);
    const wk::Vec3 dir{nx * tan_x / dl, ny * tan_y / dl, -1.0f / dl};
    double aerosol = 0;
    wk::Vec3 rayleigh{};
    auto building = [&](float density, float camera_z, float* rgb, float* sky_rgb, bool black = false) {
        e::World w;
        const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 12, wk::WeatherPreset::Clear, wk::CloudTier::Layer);
        wk::Weather& we = *w.get<wk::Weather>(st.weather);
        we.preset = wk::WeatherPreset::Custom;
        we.cloud_coverage = 0;
        we.cirrus = 0;
        we.fog_density = density;
        if (black) add_fog_plate(rig, w);
        w.get<Transform>(st.camera)->position = {0, 2, camera_z};
        w.get<Transform>(st.camera)->rotation = {0, 0, 0, 1};  // level along -z
        std::vector<float> px;
        if (!still(rig, w, s, px) || px.empty()) return false;
        const float* c = texel(px, s.width, 47, 24);
        for (std::size_t k = 0; k < 3; ++k) rgb[k] = c[k];
        // the sky the building sinks into: the sky's luminance in the pixel's direction from the CPU tables, in display units
        const wk::Sky& sky = *w.get<wk::Sky>(st.sky);
        const wk::Frame f = wk::frame(w, 3000, 1000, 3.0);
        const wk::Atmosphere a = wk::atmosphere_of(sky, f.resolved);
        aerosol = a.mie_scattering + a.mie_absorption;
        rayleigh = a.rayleigh_scattering;
        const wk::Vec3 l = wk::sky_luminance(*wk::cached_tables(a), 2, dir, f.sun, sky.sun_illuminance);
        const float k = wk::display_scale(sky.exposure_ev100) * static_cast<float>(kPi);
        sky_rgb[0] = l.x * k; sky_rgb[1] = l.y * k; sky_rgb[2] = l.z * k;
        return true;
    };
    float thin[3], dense[3], sky_thin[3], sky_dense[3];
    JAGE_CHECK(building(0.0002f, 0, thin, sky_thin));
    JAGE_CHECK(building(0.02f, 0, dense, sky_dense));
    float dense_error = 0, thin_error = 0;
    for (std::size_t k = 0; k < 3; ++k) {
        dense_error = std::max(dense_error, relative_error(dense[k], sky_dense[k]));
        thin_error = std::max(thin_error, relative_error(thin[k], sky_thin[k]));
    }
    std::printf("fog: dense %.4f %.4f %.4f (the sky behind %.4f, %.1f%% off), thin %.4f %.4f %.4f (the sky %.4f, %.1f%% off)\n", static_cast<double>(dense[0]), static_cast<double>(dense[1]), static_cast<double>(dense[2]),
                static_cast<double>(sky_dense[1]), static_cast<double>(dense_error) * 100.0, static_cast<double>(thin[0]), static_cast<double>(thin[1]), static_cast<double>(thin[2]), static_cast<double>(sky_thin[1]),
                static_cast<double>(thin_error) * 100.0);
    JAGE_CHECK(dense_error < 0.1f);
    JAGE_CHECK(thin_error > 0.2f);
    // a thin fog, a black plate on the building's face, the camera 80 and 160 m further back: the in-scatter's growth keeps
    // exp(-extinction * 80 m along the ray) per step; the extinction is the medium's at 2 m: Rayleigh's and the aerosol's with the fog in it
    constexpr float kDensity = 0.001f;
    float at0[3], at80[3], at160[3], sky0[3], sky1[3], sky2[3];
    JAGE_CHECK(building(kDensity, 0, at0, sky0, true) && building(kDensity, 80, at80, sky1, true) && building(kDensity, 160, at160, sky2, true));
    const double step = 80.0 / std::fabs(static_cast<double>(dir.z));
    float worst = 0, resolution = 0;
    for (std::size_t k = 0; k < 3; ++k) {
        const double r = k == 0 ? static_cast<double>(rayleigh.x) : k == 1 ? static_cast<double>(rayleigh.y) : static_cast<double>(rayleigh.z);
        const double extinction = r * std::exp(-2.0 / 8000.0) + aerosol * std::exp(-2.0 / 1200.0);
        worst = std::max(worst, relative_error((at160[k] - at80[k]) / (at80[k] - at0[k]), static_cast<float>(std::exp(-extinction * step))));
        resolution = std::max(resolution, half_ratio_resolution(at0[k], at80[k], at160[k]));
    }
    std::printf("fog falloff over 80 and 160 m: green %.5f %.5f %.5f, worst %.2f%% from the medium's exp(-%.5f d) (the target resolves %.2f%%)\n", static_cast<double>(at0[1]), static_cast<double>(at80[1]),
                static_cast<double>(at160[1]), static_cast<double>(worst) * 100.0, aerosol * std::exp(-2.0 / 1200.0) + static_cast<double>(rayleigh.y) * std::exp(-2.0 / 8000.0), static_cast<double>(resolution) * 100.0);
    JAGE_CHECK(resolution < 0.01f);
    JAGE_CHECK(worst < 0.05f);
}

// Bug: from a camera at or below y = 0 the ray to the ground had no length, so a wall 20 m ahead took all the in-scatter of the sky's
// table just below the horizon, a bright line; it takes 20 m of air, as from 2 m up.
JAGE_TEST(fog, a_near_wall_seen_from_below_zero_takes_only_the_air_before_it) {
    Rig rig;
    if (!rig.open("weather-fog-below-zero-test")) return;
    const rn::RenderSettings s = small(32, 512, 3);
    const std::uint32_t black = unlit_material(rig, "weather-test/fog-below-zero-black", 0.0f);
    const auto brightest = [&](float height, float& out) {
        e::World w;
        const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 12, wk::WeatherPreset::Clear, wk::CloudTier::Layer);
        const e::Entity e = w.create<Transform, rn::MeshRenderer>();
        w.get<Transform>(e)->position = {3000, 0, -25};
        w.get<Transform>(e)->scale = {400, 400, 10};
        rn::MeshRenderer* mr = w.get<rn::MeshRenderer>(e);
        mr->mesh.id = 9000051;
        mr->material.id = 9000052;
        rig.rnd->bind_mesh(mr->mesh.id, rig.rnd->meshes().find("weather/cube"));
        rig.rnd->bind_material(mr->material.id, black);
        w.get<Transform>(st.camera)->position = {3000, height, 0};
        w.get<Transform>(st.camera)->rotation = {0, 0, 0, 1};
        std::vector<float> px;
        if (!still(rig, w, s, px) || px.empty()) return false;
        out = 0;
        // 2.5 degrees about the horizon: no ground of the stage in it
        for (std::uint32_t y = s.height / 2 - 16; y < s.height / 2 + 16; ++y) out = std::max(out, luminance(texel(px, s.width, 16, y)));
        return true;
    };
    float above = 0, below = 0, at = 0;
    JAGE_CHECK(brightest(2, above) && brightest(-5, below) && brightest(0, at));
    std::printf("a black wall 20 m ahead: the brightest row %.6f from 2 m, %.6f from 0, %.6f from -5 m\n", static_cast<double>(above), static_cast<double>(at), static_cast<double>(below));
    JAGE_CHECK(above > 0 && below < 1.5f * above && at < 1.5f * above);
}

// Bug: the fog's share of the sky's table took the table's ray for one over flat ground, so from a height every wall had a band up to a
// fifth too bright between eye level and the horizon, cut off along the horizon; a wall's haze changes slowly with the view's height.
JAGE_TEST(fog, a_far_wall_seen_from_a_height_has_no_band_at_the_horizon) {
    Rig rig;
    if (!rig.open("weather-fog-horizon-band-test")) return;
    const rn::RenderSettings s = small(32, 512, 3);
    const std::uint32_t black = unlit_material(rig, "weather-test/fog-horizon-black", 0.0f);
    e::World w;
    const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 12, wk::WeatherPreset::Clear, wk::CloudTier::Off);
    wk::Weather& we = *w.get<wk::Weather>(st.weather);
    we.preset = wk::WeatherPreset::Custom;
    we.cloud_coverage = we.cirrus = 0;
    we.fog_density = 0.00005f;
    we.fog_layer_density = 0;
    const e::Entity e = w.create<Transform, rn::MeshRenderer>();
    w.get<Transform>(e)->position = {3000, 300, -8005};
    w.get<Transform>(e)->scale = {4000, 4000, 10};
    rn::MeshRenderer* mr = w.get<rn::MeshRenderer>(e);
    mr->mesh.id = 9000071;
    mr->material.id = 9000072;
    rig.rnd->bind_mesh(mr->mesh.id, rig.rnd->meshes().find("weather/cube"));
    rig.rnd->bind_material(mr->material.id, black);
    w.get<Transform>(st.camera)->position = {3000, 300, 0};
    w.get<Transform>(st.camera)->rotation = {0, 0, 0, 1};
    rn::Camera& cam = *w.get<rn::Camera>(st.camera);
    cam.fov = 6;
    cam.far_plane = 20000;
    std::vector<float> px;
    JAGE_CHECK(still(rig, w, s, px));
    if (px.empty()) return;
    // the horizon lies 0.56 degrees under eye level, 48 rows of the 512: the rows from 100 over eye level to 150 under it
    float least = 1e9f, most = 0, step = 0, last = 0;
    for (std::uint32_t y = s.height / 2 - 100; y < s.height / 2 + 150; ++y) {
        const float v = luminance(texel(px, s.width, 16, y));
        least = std::min(least, v);
        most = std::max(most, v);
        if (last > 0) step = std::max(step, std::fabs(v - last) / last);
        last = v;
    }
    std::printf("a black wall 8 km ahead from 300 m: the haze before it %.5f to %.5f over 3 degrees about the horizon, the largest step between two rows %.4f\n", static_cast<double>(least), static_cast<double>(most), static_cast<double>(step));
    JAGE_CHECK(least > 0 && most < 1.08f * least);
    JAGE_CHECK(step < 0.01f);
}

// Bug: a camera between two heights of the sky-view table read, below the horizon, the light of a shorter ray than its own: a bright line
// along the horizon and no haze on the land under it. The haze before a black plain at noon has no line and is the medium's opacity.
JAGE_TEST(fog, the_haze_before_a_plain_runs_through_the_horizon) {
    Rig rig;
    if (!rig.open("weather-fog-horizon-test")) return;
    const std::uint32_t black = unlit_material(rig, "weather-test/fog-horizon-black", 0.0f);
    constexpr std::uint32_t kRows = 1080;
    constexpr double kCamera = 60;
    for (const bool gpu : {true, false})
        for (const float ground : {0.0f, -400.0f}) {
            rn::RenderSettings s = small(16, kRows, 3);
            s.sky_gpu_tables = gpu;
            e::World w;
            const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 12, wk::WeatherPreset::Clear, wk::CloudTier::Layer);
            wk::Weather& we = *w.get<wk::Weather>(st.weather);
            we.preset = wk::WeatherPreset::Custom;
            we.cloud_coverage = we.cirrus = 0;
            we.fog_density = 0.00005f;
            // the stage's ground and ridge would stand before the plain
            std::vector<e::Entity> scenery;
            e::Query q(w, e::QueryDesc{{e::type_id<rn::MeshRenderer>()}, {}, {}, {}, false});
            for (e::ChunkView& v : q.chunks())
                for (std::uint32_t i = 0; i < v.count; ++i) scenery.push_back(v.entities()[i]);
            for (const e::Entity x : scenery) w.destroy(x);
            const e::Entity plain = w.create<Transform, rn::MeshRenderer>();
            w.get<Transform>(plain)->position = {3000, ground - 50, 0};
            w.get<Transform>(plain)->scale = {4e6f, 100, 4e6f};
            rn::MeshRenderer& mr = *w.get<rn::MeshRenderer>(plain);
            mr.mesh.id = 9000061;
            mr.material.id = 9000062;
            rig.rnd->bind_mesh(mr.mesh.id, rig.rnd->meshes().find("weather/cube"));
            rig.rnd->bind_material(mr.material.id, black);
            w.get<Transform>(st.camera)->position = {3000, static_cast<float>(kCamera), 0};
            w.get<Transform>(st.camera)->rotation = {0, 0, 0, 1};
            rn::Camera& cam = *w.get<rn::Camera>(st.camera);
            cam.fov = 45;
            cam.far_plane = 4e6f;
            std::vector<float> px;
            JAGE_CHECK(still(rig, w, s, px) && !px.empty());
            if (px.empty()) return;
            const auto green = [&](std::uint32_t y) { return static_cast<double>(texel(px, s.width, 8, y)[1]); };
            // the picture as shown, the brightest row at 0.8 of white
            double top = 1e-9, line = 0;
            for (std::uint32_t y = 0; y < kRows; ++y) top = std::max(top, green(y));
            const auto shown = [&](std::uint32_t y) { const double v = 0.8 * green(y) / top; return 255.0 * (v > 0.0031308 ? 1.055 * std::pow(v, 1.0 / 2.4) - 0.055 : 12.92 * v); };
            std::uint32_t at = 0;
            for (std::uint32_t y = 1; y + 1 < kRows; ++y)
                if (const double over = shown(y) - std::max(shown(y - 1), shown(y + 1)); over > line) { line = over; at = y; }
            const wk::Frame f = wk::frame(w, 3000, 1000, 3.0);
            const wk::Atmosphere a = wk::atmosphere_of(*w.get<wk::Sky>(st.sky), f.resolved);
            const double tan_half = std::tan(22.5 * kPi / 180.0), level = green(kRows / 2 - 1);
            double worst = 0;
            for (const double down : {0.5, 1.0, 2.0}) {
                const auto y = static_cast<std::uint32_t>(kRows * 0.5 * (1.0 + std::tan(down * kPi / 180.0) / tan_half));
                const double slope = ((y + 0.5) / kRows * 2.0 - 1.0) * tan_half, dir_y = -slope / std::sqrt(1.0 + slope * slope), t = (static_cast<double>(ground) - kCamera) / dir_y;
                const double depth = static_cast<double>(a.rayleigh_scattering.y) * layer_depth(kCamera, dir_y, t, 8000) + aerosol_of(*w.get<wk::Sky>(st.sky), f.resolved) * layer_depth(kCamera, dir_y, t, 1200);
                const double want = 1.0 - std::exp(-depth), got = green(y) / level;
                worst = std::max(worst, std::fabs(got / want - 1.0));
                std::printf("%s table, a black plain at %.0f m, %.1f degrees down: %.4f of the horizon's light, the medium's opacity %.4f\n", gpu ? "GPU" : "CPU", static_cast<double>(ground), down, got, want);
            }
            std::printf("the brightest line stands %.2f steps of 255 over its neighbours, row %u of %u\n", line, at, kRows);
            JAGE_CHECK(line <= 1.0);
            JAGE_CHECK(worst < 0.15);
        }
}

// The green haze of a long path through an air lit by a white directional light of `lux` and an even ambient light of `ambient`, in scene units
double lit_haze(const wk::Atmosphere& air, double lux, double ambient) { return static_cast<double>(wk::air_albedo(air).y) * (0.25 * lux / rn::kReferenceIlluminance + ambient); }
// A black wall 3 km before the stage's camera, which looks level past the scenery
void black_wall(Rig& rig, e::World& w, const wk::StageEntities& st) {
    const e::Entity wall = w.create<Transform, rn::MeshRenderer>();
    w.get<Transform>(wall)->position = {3000, 0, -3000};
    w.get<Transform>(wall)->scale = {8000, 8000, 10};
    rn::MeshRenderer& mr = *w.get<rn::MeshRenderer>(wall);
    mr.mesh.id = 9000061;
    mr.material.id = 9000062;
    rig.rnd->bind_mesh(mr.mesh.id, rig.rnd->meshes().find("weather/cube"));
    rig.rnd->bind_material(mr.material.id, unlit_material(rig, "weather-test/fog-wall-black", 0.0f));
    w.get<Transform>(st.camera)->position = {3000, 2, 0};
    w.get<Transform>(st.camera)->rotation = {0, 0, 0, 1};
}
// Every kind of air a weather has: haze, fog layer, mist, rain all over and a zone of thick fog about the camera
wk::Weather thick_weather(wk::FogSource fog) {
    wk::Weather we;
    we.preset = wk::WeatherPreset::Custom;
    we.cloud_tier = wk::CloudTier::Off;
    we.rain = 0.7f;
    we.fog_density = 0.01f;
    we.fog_layer_density = 0.003f;
    we.mist_density = 0.01f;
    we.fog_source = fog;
    return we;
}
void thick_zone(e::World& w, wk::Vec3 at) {
    const e::Entity z = w.create<Transform, wk::WeatherZone>();
    w.get<Transform>(z)->position = at;
    wk::WeatherZone& zone = *w.get<wk::WeatherZone>(z);
    zone.preset = wk::WeatherPreset::Custom;
    zone.rain = 0.7f;
    zone.fog_density = 0.05f;
}

// Bug: a Weather took the place of the scene's fog, and by night without a Sky it drew the haze of a sunny morning. With `fog_source` Environment
// its air leaves every byte of the picture alone, whatever the scene's fog, and the rain falls.
JAGE_TEST(fog, rain_by_night_leaves_a_scene_its_own_fog) {
    Rig rig;
    if (!rig.open("weather-own-fog-test")) return;
    rn::RenderSettings s = small(320, 180, 40);
    s.rain_impacts = false;
    s.water_weather_tier = rn::WaterWeatherTier::High;
    e::World w;
    const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 23, wk::WeatherPreset::Clear, wk::CloudTier::Off);
    w.destroy(st.sky);
    w.destroy(st.weather);
    w.get<rn::Light>(st.light)->intensity = 0.2f;
    rn::Camera& cam = *w.get<rn::Camera>(st.camera);
    cam.exposure_mode = rn::ExposureMode::Fixed;
    cam.ev100 = 1;
    const e::Entity lamp = w.create<Transform, rn::Light>();
    w.get<Transform>(lamp)->position = {0, 4, -12};
    w.get<rn::Light>(lamp)->kind = rn::LightKind::Point;
    w.get<rn::Light>(lamp)->range = 20;
    thick_zone(w, {0, 2, 0});
    const e::Entity environment = w.create<rn::Environment>();
    rn::Environment& env = *w.get<rn::Environment>(environment);
    env.ambient_mode = rn::AmbientMode::Flat;
    env.ambient_sky_color = {2e-6f, 2e-6f, 3e-6f, 1};
    env.fog_color = {4e-6f, 5e-6f, 7e-6f, 1};
    env.fog_density = 0.004f;
    env.fog_end = 400;
    std::vector<float> without, with, rained;
    for (const int mode : {0, 1, 2, 3}) {
        env.fog = mode != 0;
        if (mode != 0) env.fog_mode = static_cast<rn::FogMode>(mode);
        s.rain_drops = false;
        // a changed fog is two frames old before the picture to compare with: without a Weather too the first two differ from the later ones in a pixel
        JAGE_CHECK(still(rig, w, s, without) && still(rig, w, s, without));
        const e::Entity weather = w.create<wk::Weather>();
        wk::Weather& we = *w.get<wk::Weather>(weather);
        we = thick_weather(wk::FogSource::Environment);
        we.cloud_tier = wk::CloudTier::Auto;
        we.cloud_coverage = 0.9f;
        JAGE_CHECK(still(rig, w, s, with) && wk::render_stats(*rig.rnd).rain);
        s.rain_drops = true;
        JAGE_CHECK(still(rig, w, s, rained) && wk::render_stats(*rig.rnd).rain_streaks > 1000);
        if (without.empty() || with.size() != without.size() || rained.size() != without.size()) return;
        std::size_t moved = 0, drops = 0;
        for (std::size_t i = 0; i < without.size(); i += 4) {
            moved += std::memcmp(&without[i], &with[i], 4 * sizeof(float)) != 0 ? 1u : 0u;
            drops += std::memcmp(&without[i], &rained[i], 4 * sizeof(float)) != 0 ? 1u : 0u;
        }
        std::printf("    fog mode %d: the weather's air moves %zu of %zu pixels, its drops %zu\n", mode, moved, without.size() / 4, drops);
        JAGE_CHECK(moved == 0 && drops > 1000);
        w.destroy(weather);
    }
}

// Bug: without a Sky the haze was lit by the sun of a Sky's defaults, 110,000 lux at 10:00, and by night it stood over the whole picture. It is lit by what
// lights the scene: fog gives back no more of a light than it takes, so a wall of it is never brighter than a white wall in the same light, and black in none.
JAGE_TEST(fog, without_a_sky_the_haze_is_lit_by_the_scene) {
    Rig rig;
    if (!rig.open("weather-scene-haze-test")) return;
    rn::RenderSettings s = small(96, 54, 3);
    s.rain_drops = s.rain_impacts = false;
    e::World w;
    const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 23, wk::WeatherPreset::Clear, wk::CloudTier::Off);
    w.destroy(st.sky);
    black_wall(rig, w, st);
    wk::Weather& we = *w.get<wk::Weather>(st.weather);
    we = thick_weather(wk::FogSource::Weather);
    rn::Light& light = *w.get<rn::Light>(st.light);
    light.color = {1, 1, 1, 1};
    rn::Camera& cam = *w.get<rn::Camera>(st.camera);
    cam.exposure_mode = rn::ExposureMode::Fixed;
    const e::Entity environment = w.create<rn::Environment>();
    rn::Environment& env = *w.get<rn::Environment>(environment);
    env.ambient_mode = rn::AmbientMode::Flat;
    const wk::Sky morning;
    const wk::ResolvedWeather rw = wk::resolve_quantized(we, 3000, 1000);
    const wk::Atmosphere air = wk::atmosphere_of(morning, rw);
    const double before = static_cast<double>(wk::horizon_haze(*wk::cached_tables(air), 2, wk::sun_direction(morning, wk::hours_at(morning, 3000, 1000)), morning.sun_illuminance, wk::cloud_shade(rw)).y) / rn::kReferenceLuminance;
    struct Case { const char* name; float lux, ambient, ev; };
    for (const Case& c : {Case{"no light", 0, 0, 1}, Case{"a moonlit night", 0.2f, 2e-6f, 1}, Case{"a sunny day", 70000, 0.14f, 15}}) {
        light.intensity = c.lux;
        env.ambient_sky_color = {c.ambient, c.ambient, c.ambient, 1};
        cam.ev100 = c.ev;
        std::vector<float> px;
        JAGE_CHECK(still(rig, w, s, px));
        if (px.empty()) return;
        const double got = static_cast<double>(texel(px, s.width, 48, 20)[1]) / rn::pre_exposure(static_cast<double>(c.ev));
        const double white = static_cast<double>(c.lux) / rn::kReferenceIlluminance + static_cast<double>(c.ambient), want = lit_haze(air, static_cast<double>(c.lux), static_cast<double>(c.ambient));
        std::printf("    %s: a wall of fog %.4g, a white wall %.4g, the scene's light scattered %.4g, the haze of a Sky's defaults %.4g\n", c.name, got, white, want, before);
        JAGE_CHECK(got <= white);
        JAGE_CHECK(c.lux > 0 ? std::fabs(got / want - 1) < 0.01 : got == 0);
    }
}

// With a Sky too the surfaces keep the Environment's fog alone: no haze, fog layer, mist, zone fog or shafts over them.
JAGE_TEST(fog, under_a_sky_the_surfaces_can_keep_the_fog_of_the_environment) {
    Rig rig;
    if (!rig.open("weather-sky-own-fog-test")) return;
    rn::RenderSettings s = small(96, 54, 3);
    s.rain_drops = s.rain_impacts = false;
    s.water_weather_tier = rn::WaterWeatherTier::High;
    e::World w;
    const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 12, wk::WeatherPreset::Clear, wk::CloudTier::Off);
    black_wall(rig, w, st);
    thick_zone(w, {3000, 2, 0});
    const e::Entity environment = w.create<rn::Environment>();
    w.get<rn::Environment>(environment)->fog_density = 0.01f;
    w.get<rn::Environment>(environment)->fog_color = {0.1f, 0.2f, 0.3f, 1};
    std::vector<float> px;
    const auto wall = [&](wk::FogSource source, bool fog) {
        *w.get<wk::Weather>(st.weather) = thick_weather(source);
        w.get<rn::Environment>(environment)->fog = fog;
        JAGE_CHECK(still(rig, w, s, px) && !px.empty());
        const float* at = px.empty() ? nullptr : texel(px, s.width, 48, 20);
        return at == nullptr ? std::array<float, 3>{-1, -1, -1} : std::array<float, 3>{at[0], at[1], at[2]};
    };
    const std::array<float, 3> weather = wall(wk::FogSource::Weather, true), none = wall(wk::FogSource::Environment, false), own = wall(wk::FogSource::Environment, true);
    std::printf("    a black wall under a Sky at noon: the weather's fog %.4f, the Environment's off %.4f, on %.4f %.4f %.4f\n", static_cast<double>(weather[1]), static_cast<double>(none[1]),
                static_cast<double>(own[0]), static_cast<double>(own[1]), static_cast<double>(own[2]));
    JAGE_CHECK(weather[1] > 0.05f && none[0] == 0 && none[1] == 0 && none[2] == 0);
    JAGE_CHECK(std::fabs(own[0] - 0.1f) < 1e-3f && std::fabs(own[1] - 0.2f) < 1e-3f && std::fabs(own[2] - 0.3f) < 1e-3f);
}

// Bug: without a Sky the ground took the whole horizon haze however near it was; it takes the haze of the air in front of it.
JAGE_TEST(fog, without_a_sky_the_ground_takes_only_the_haze_in_front_of_it) {
    Rig rig;
    if (!rig.open("weather-fog-no-sky-test")) return;
    const rn::RenderSettings s = small(96, 54, 3);
    constexpr float kEv = 15;
    e::World w;
    const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 12, wk::WeatherPreset::Clear, wk::CloudTier::Layer);
    w.destroy(st.sky);
    wk::Weather& we = *w.get<wk::Weather>(st.weather);
    we.preset = wk::WeatherPreset::Custom;
    we.cloud_coverage = we.cirrus = 0;
    we.fog_density = 0.0004f;
    we.fog_layer_density = 0;
    rn::Light& sun = *w.get<rn::Light>(st.light);
    sun.color = {1, 1, 1, 1};
    sun.intensity = 60000;
    // a black floor 1 m up, the camera 1.65 m over it
    const e::Entity floor = w.create<Transform, rn::MeshRenderer>();
    w.get<Transform>(floor)->position = {3000, -4, 0};
    w.get<Transform>(floor)->scale = {4000, 10, 4000};
    rn::MeshRenderer& mr = *w.get<rn::MeshRenderer>(floor);
    mr.mesh.id = 9000061;
    mr.material.id = 9000062;
    rig.rnd->bind_mesh(mr.mesh.id, rig.rnd->meshes().find("weather/cube"));
    rig.rnd->bind_material(mr.material.id, unlit_material(rig, "weather-test/fog-no-sky-black", 0.0f));
    w.get<Transform>(st.camera)->position = {3000, 2.65f, 0};
    w.get<Transform>(st.camera)->rotation = {0, 0, 0, 1};
    rn::Camera& cam = *w.get<rn::Camera>(st.camera);
    cam.exposure_mode = rn::ExposureMode::Fixed;
    cam.ev100 = kEv;
    std::vector<float> px;
    JAGE_CHECK(still(rig, w, s, px));
    if (px.empty()) return;
    const wk::Atmosphere air = wk::atmosphere_of(wk::Sky{}, wk::resolve_quantized(we, 3000, 1000));
    const std::span<const float, 28> probe = rig.rnd->ambient_probe();
    const double haze = lit_haze(air, static_cast<double>(sun.intensity), static_cast<double>(probe[7]) + static_cast<double>(probe[18]) / 3), extinction = static_cast<double>(air.rayleigh_scattering.y) + static_cast<double>(air.mie_scattering + air.mie_absorption);
    const double tan_y = std::tan(35.0 * kPi / 180.0), tan_x = tan_y * 96.0 / 54.0, nx = 47.5 / 48.0 - 1.0;
    JAGE_CHECK(haze > 0.01);
    // the rows that see the floor 10 m and 127 m away
    for (const std::uint32_t y : {33u, 27u}) {
        const double down = ((y + 0.5) / 27.0 - 1.0) * tan_y, t = 1.65 / down * std::sqrt(1.0 + down * down + nx * nx * tan_x * tan_x);
        const double got = static_cast<double>(texel(px, s.width, 47, y)[1]) / haze, want = 1.0 - std::exp(-extinction * t);
        std::printf("a black floor %.1f m away without a Sky: %.5f of the horizon haze, the air in front of it %.5f\n", t, got, want);
        JAGE_CHECK(std::fabs(got - want) < 0.003);
        JAGE_CHECK(y != 33u || got < 0.01);
    }
}

JAGE_TEST(fog, shadergraph_fog_node_and_unlit_fog_match_weather_medium_with_and_without_zone) {
    Rig rig;
    if (!rig.open("weather-shadergraph-fog-test")) return;
    const rn::RenderSettings s = small(96, 54, 3);
    const std::array<float, 3> base = {3000.0f, 1500.0f, 600.0f};  // scene radiance in cd/m^2 (unexposed)
    auto arr3 = [](float a, float b, float c) {
        json::Array v;
        v.push_back(sg::float_value(a)); v.push_back(sg::float_value(b)); v.push_back(sg::float_value(c));
        return json::Value(std::move(v));
    };
    auto arr4 = [](float a, float b, float c, float d) {
        json::Array v;
        v.push_back(sg::float_value(a)); v.push_back(sg::float_value(b)); v.push_back(sg::float_value(c)); v.push_back(sg::float_value(d));
        return json::Value(std::move(v));
    };
    auto block_of = [](sg::Graph& g, std::string_view desc) {
        std::string err;
        for (const std::string& b : g.fragment_blocks) if (g.find_node(b)->setting("descriptor") == desc) return b;
        std::string id;
        JAGE_CHECK(sg::add_block(g, desc, id, err));
        return id;
    };
    auto add_graph_mat = [&](const char* key, const sg::Graph& g) {
        json::Value m = sg::default_material(g, key, key);
        std::vector<std::string> issues;
        const rn::MaterialTextureLoader none;
        const std::uint32_t idx = rn::add_graph_material(rig.rnd->materials(), rig.rnd->textures(), key, g, key, m, none, sg::GenerateOptions{}, issues);
        for (const std::string& is : issues) std::printf("    graph issue: %s\n", is.c_str());
        JAGE_CHECK(issues.empty());
        return idx;
    };

    auto connect_linear_base = [&](sg::Graph& g, std::string_view block_desc) {
        std::string err, comb;
        JAGE_CHECK(sg::add_node(g, "Combine", 0, 0, json::Value(json::Object{}), comb, err));
        JAGE_CHECK(sg::set_input(g, comb, 0, sg::float_value(base[0]), err));
        JAGE_CHECK(sg::set_input(g, comb, 1, sg::float_value(base[1]), err));
        JAGE_CHECK(sg::set_input(g, comb, 2, sg::float_value(base[2]), err));
        JAGE_CHECK(sg::connect(g, comb, 5, block_of(g, block_desc), 0, err));
    };

    // 1. Unlit graph fog=false (unfogged)
    sg::Graph g_unlit_off = sg::new_graph("wfog-unlit-off", sg::TargetMaterial::Unlit);
    {
        std::string err;
        JAGE_CHECK(sg::set_target(g_unlit_off, "render_face", json::Value("both"), err));
        JAGE_CHECK(sg::set_target(g_unlit_off, "fog", json::Value(false), err));
        connect_linear_base(g_unlit_off, "SurfaceDescription.BaseColor");
    }
    const std::uint32_t m_unlit_off = add_graph_mat("wfog/unlit-off", g_unlit_off);

    // 2. Unlit graph fog=true (built-in mix_fog)
    sg::Graph g_unlit_on = sg::new_graph("wfog-unlit-on", sg::TargetMaterial::Unlit);
    {
        std::string err;
        JAGE_CHECK(sg::set_target(g_unlit_on, "render_face", json::Value("both"), err));
        JAGE_CHECK(sg::set_target(g_unlit_on, "fog", json::Value(true), err));
        connect_linear_base(g_unlit_on, "SurfaceDescription.BaseColor");
    }
    const std::uint32_t m_unlit_on = add_graph_mat("wfog/unlit-on", g_unlit_on);

    // 3. Unlit graph fog=false using Fog node lerp(base, Fog.Color, Fog.Density)
    sg::Graph g_unlit_node = sg::new_graph("wfog-unlit-node", sg::TargetMaterial::Unlit);
    {
        std::string err, fog, lrp;
        JAGE_CHECK(sg::set_target(g_unlit_node, "render_face", json::Value("both"), err));
        JAGE_CHECK(sg::set_target(g_unlit_node, "fog", json::Value(false), err));
        JAGE_CHECK(sg::add_node(g_unlit_node, "Fog", 0, 0, json::Value(json::Object{}), fog, err));
        JAGE_CHECK(sg::add_node(g_unlit_node, "Lerp", 0, 0, json::Value(json::Object{}), lrp, err));
        JAGE_CHECK(sg::set_input(g_unlit_node, lrp, 0, arr4(base[0], base[1], base[2], 1.0f), err));
        JAGE_CHECK(sg::connect(g_unlit_node, fog, 0, lrp, 1, err));
        JAGE_CHECK(sg::connect(g_unlit_node, fog, 1, lrp, 2, err));
        JAGE_CHECK(sg::connect(g_unlit_node, lrp, 3, block_of(g_unlit_node, "SurfaceDescription.BaseColor"), 0, err));
    }
    const std::uint32_t m_unlit_node = add_graph_mat("wfog/unlit-node", g_unlit_node);

    // 4. Unlit graph reading Fog.Density directly into BaseColor (scaled by 10000 for RGBA16F resolution)
    sg::Graph g_density = sg::new_graph("wfog-density", sg::TargetMaterial::Unlit);
    {
        std::string err, fog, mul;
        JAGE_CHECK(sg::set_target(g_density, "render_face", json::Value("both"), err));
        JAGE_CHECK(sg::set_target(g_density, "fog", json::Value(false), err));
        JAGE_CHECK(sg::add_node(g_density, "Fog", 0, 0, json::Value(json::Object{}), fog, err));
        JAGE_CHECK(sg::add_node(g_density, "Multiply", 0, 0, json::Value(json::Object{}), mul, err));
        JAGE_CHECK(sg::connect(g_density, fog, 1, mul, 0, err));
        JAGE_CHECK(sg::set_input(g_density, mul, 1, arr3(10000.0f, 10000.0f, 10000.0f), err));
        JAGE_CHECK(sg::connect(g_density, mul, 2, block_of(g_density, "SurfaceDescription.BaseColor"), 0, err));
    }
    const std::uint32_t m_density = add_graph_mat("wfog/density", g_density);

    // 5. Lit graph (Specular workflow, zero diffuse/specular, pure Emission = base)
    sg::Graph g_lit_builtin = sg::new_graph("wfog-lit-builtin", sg::TargetMaterial::Lit);
    {
        std::string err;
        JAGE_CHECK(sg::set_target(g_lit_builtin, "render_face", json::Value("both"), err));
        JAGE_CHECK(sg::set_target(g_lit_builtin, "workflow", json::Value("specular"), err));
        JAGE_CHECK(sg::set_input(g_lit_builtin, block_of(g_lit_builtin, "SurfaceDescription.BaseColor"), 0, arr3(0, 0, 0), err));
        JAGE_CHECK(sg::set_input(g_lit_builtin, block_of(g_lit_builtin, "SurfaceDescription.Specular"), 0, arr3(0, 0, 0), err));
        JAGE_CHECK(sg::set_input(g_lit_builtin, block_of(g_lit_builtin, "SurfaceDescription.Occlusion"), 0, json::Value(0.0), err));
        connect_linear_base(g_lit_builtin, "SurfaceDescription.Emission");
    }
    const std::uint32_t m_lit_builtin = add_graph_mat("wfog/lit-builtin", g_lit_builtin);
    // 5b. Lit graph with fog_max = 0.85 (keeps 15% of lit colour under full weather-medium fog)
    std::uint32_t m_lit_cap85 = 0;
    {
        json::Value m = sg::default_material(g_lit_builtin, "wfog/lit-cap85", "wfog/lit-cap85");
        m.find("properties")->set("fog_max", json::Value(0.85));
        std::vector<std::string> issues;
        const rn::MaterialTextureLoader none;
        m_lit_cap85 = rn::add_graph_material(rig.rnd->materials(), rig.rnd->textures(), "wfog/lit-cap85", g_lit_builtin, "wfog/lit-cap85", m, none, sg::GenerateOptions{}, issues);
        JAGE_CHECK(issues.empty());
    }

    // 6. Lit graph reading Fog node Density into Emission (pure emission = 10000 * Fog.Density, fogged by Lit pass)
    sg::Graph g_lit_node = sg::new_graph("wfog-lit-node", sg::TargetMaterial::Lit);
    {
        std::string err, fog, mul;
        JAGE_CHECK(sg::set_target(g_lit_node, "render_face", json::Value("both"), err));
        JAGE_CHECK(sg::set_target(g_lit_node, "workflow", json::Value("specular"), err));
        JAGE_CHECK(sg::add_node(g_lit_node, "Fog", 0, 0, json::Value(json::Object{}), fog, err));
        JAGE_CHECK(sg::add_node(g_lit_node, "Multiply", 0, 0, json::Value(json::Object{}), mul, err));
        JAGE_CHECK(sg::connect(g_lit_node, fog, 1, mul, 0, err));
        JAGE_CHECK(sg::set_input(g_lit_node, mul, 1, arr3(10000.0f, 10000.0f, 10000.0f), err));
        JAGE_CHECK(sg::set_input(g_lit_node, block_of(g_lit_node, "SurfaceDescription.BaseColor"), 0, arr3(0, 0, 0), err));
        JAGE_CHECK(sg::set_input(g_lit_node, block_of(g_lit_node, "SurfaceDescription.Specular"), 0, arr3(0, 0, 0), err));
        JAGE_CHECK(sg::set_input(g_lit_node, block_of(g_lit_node, "SurfaceDescription.Occlusion"), 0, json::Value(0.0), err));
        JAGE_CHECK(sg::connect(g_lit_node, mul, 2, block_of(g_lit_node, "SurfaceDescription.Emission"), 0, err));
    }
    const std::uint32_t m_lit_node = add_graph_mat("wfog/lit-node", g_lit_node);

    // Built-in Unlit black plate to read exact mix_fog(0) in-scatter
    const std::uint32_t m_black = unlit_material(rig, "wfog/builtin-black", 0.0f);

    struct Case { const char* name; float world_fog; float zone_fog; bool has_zone; };
    const Case cases[] = {
        {"no-zone", 0.003f, 0.0f, false},
        {"thick-zone", 0.001f, 0.012f, true},
        {"clear-zone", 0.005f, 0.0002f, true},
    };
    float dens_no_zone = 0.0f, dens_thick_zone = 0.0f;
    for (const Case& c : cases) {
        e::World w;
        const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 12, wk::WeatherPreset::Clear, wk::CloudTier::Layer);
        wk::Weather& we = *w.get<wk::Weather>(st.weather);
        we.preset = wk::WeatherPreset::Custom;
        we.cloud_coverage = 0;
        we.cirrus = 0;
        we.fog_density = c.world_fog;
        we.fog_layer_density = 0.0015f;
        we.fog_layer_height = 150.0f;
        w.get<Transform>(st.camera)->position = {0, 2, 0};
        w.get<Transform>(st.camera)->rotation = {0, 0, 0, 1};
        if (c.has_zone) {
            const e::Entity z = w.create<Transform, wk::WeatherZone>();
            w.get<Transform>(z)->position = {0, 0, -125};
            wk::WeatherZone& wz = *w.get<wk::WeatherZone>(z);
            wz.shape = wk::ZoneShape::Box;
            wz.size = {300, 400, 120};
            wz.blend = 15;
            wz.preset = wk::WeatherPreset::Custom;
            wz.cloud_coverage = 0;
            wz.cirrus = 0;
            wz.rain = 0;
            wz.fog_density = c.zone_fog;
            wz.fog_layer_density = we.fog_layer_density;
        }
        const e::Entity plate = w.create<Transform, rn::MeshRenderer>();
        w.get<Transform>(plate)->position = {0, 15, -248};
        w.get<Transform>(plate)->scale = {200, 80, 1};
        rn::MeshRenderer* mr = w.get<rn::MeshRenderer>(plate);
        mr->mesh.id = 9000101;
        rig.rnd->bind_mesh(mr->mesh.id, rig.rnd->meshes().find("weather/cube"));

        auto render_plate = [&](std::uint32_t mat_idx, float out_rgb[3]) {
            w.get<rn::MeshRenderer>(plate)->material.id = 9000102 + mat_idx;
            w.advance_tick();
            rig.rnd->bind_material(9000102 + mat_idx, mat_idx);
            std::vector<float> px;
            if (!still(rig, w, s, px) || px.empty()) return false;
            const float* t = texel(px, s.width, 48, 26);
            for (int k = 0; k < 3; ++k) out_rgb[k] = t[k];
            return true;
        };

        float p_off[3], p_on[3], p_node[3], p_dens[3], p_lit[3], p_lit_node[3], p_black[3];
        JAGE_CHECK(render_plate(m_unlit_off, p_off));
        JAGE_CHECK(render_plate(m_unlit_on, p_on));
        JAGE_CHECK(render_plate(m_unlit_node, p_node));
        JAGE_CHECK(render_plate(m_density, p_dens));
        JAGE_CHECK(render_plate(m_lit_builtin, p_lit));
        JAGE_CHECK(render_plate(m_lit_node, p_lit_node));
        JAGE_CHECK(render_plate(m_black, p_black));

        // Verify unlit fog=true and Fog node lerp both match lit built-in mix_fog closely
        float max_on_lit = 0.0f, max_node_lit = 0.0f;
        for (int k = 0; k < 3; ++k) {
            max_on_lit = std::max(max_on_lit, relative_error(p_on[k], p_lit[k]));
            max_node_lit = std::max(max_node_lit, relative_error(p_node[k], p_lit[k]));
        }
        // Unlit fog=false must differ substantially from fogged output (not fogged)
        const float off_vs_on = relative_error(p_off[2], p_on[2]);
        // Fog.Density must be strictly positive under mode 4 (and visible in both Unlit and Lit graphs)
        const float lit_node_delta = p_lit_node[1] - p_black[1];
        std::printf("shadergraph fog mode 4 [%s]: unlit_on vs lit %.3f%%, fog_node lerp vs mix_fog %.3f%%, unlit_off diff %.1f%%, density_raw %.4f, lit_node_delta %.4f\n",
                    c.name, static_cast<double>(max_on_lit) * 100.0, static_cast<double>(max_node_lit) * 100.0,
                    static_cast<double>(off_vs_on) * 100.0, static_cast<double>(p_dens[1]), static_cast<double>(lit_node_delta));
        JAGE_CHECK(max_on_lit < 0.01f);
        JAGE_CHECK(max_node_lit < 0.02f);
        JAGE_CHECK(off_vs_on > 0.1f);
        JAGE_CHECK(p_dens[1] > 0.01f);
        JAGE_CHECK(lit_node_delta > 0.005f);
        if (std::string_view(c.name) == "no-zone") dens_no_zone = p_dens[1];
        if (std::string_view(c.name) == "thick-zone") dens_thick_zone = p_dens[1];
    }
    JAGE_CHECK(dens_thick_zone > dens_no_zone);

    // Real Weather medium integration for Lit fog_max = 0.85 under thick sky-view + fog layer.
    {
        e::World w;
        const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 12, wk::WeatherPreset::Clear, wk::CloudTier::Layer);
        wk::Weather& we = *w.get<wk::Weather>(st.weather);
        we.preset = wk::WeatherPreset::Custom;
        we.cloud_coverage = 0;
        we.cirrus = 0;
        we.fog_density = 0.06f;
        we.fog_layer_density = 0.02f;
        we.fog_layer_height = 150.0f;
        w.get<Transform>(st.camera)->position = {0, 2, 0};
        w.get<Transform>(st.camera)->rotation = {0, 0, 0, 1};
        const e::Entity plate = w.create<Transform, rn::MeshRenderer>();
        w.get<Transform>(plate)->position = {0, 15, -248};
        w.get<Transform>(plate)->scale = {200, 80, 1};
        rn::MeshRenderer* mr = w.get<rn::MeshRenderer>(plate);
        mr->mesh.id = 9000101;
        rig.rnd->bind_mesh(mr->mesh.id, rig.rnd->meshes().find("weather/cube"));
        auto render_plate = [&](std::uint32_t mat_idx, float out_rgb[3]) {
            w.get<rn::MeshRenderer>(plate)->material.id = 9000202 + mat_idx;
            w.advance_tick();
            rig.rnd->bind_material(9000202 + mat_idx, mat_idx);
            std::vector<float> px;
            if (!still(rig, w, s, px) || px.empty()) return false;
            const float* t = texel(px, s.width, 48, 26);
            for (int k = 0; k < 3; ++k) out_rgb[k] = t[k];
            return true;
        };
        float p_unfog[3], p_full[3], p_cap85[3];
        JAGE_CHECK(render_plate(m_unlit_off, p_unfog));
        JAGE_CHECK(render_plate(m_lit_builtin, p_full));
        JAGE_CHECK(render_plate(m_lit_cap85, p_cap85));
        // Under heavy optical depth (tau > 15, trans ~ 0), fog_max = 0.85 must equal 0.15 * unfog + 0.85 * full_fog.
        float max_err = 0.0f;
        for (int k = 0; k < 3; ++k) {
            const float want = 0.15f * p_unfog[k] + 0.85f * p_full[k];
            max_err = std::max(max_err, relative_error(p_cap85[k], want));
        }
        std::printf("shadergraph lit fog_max=0.85 weather medium: max rel err %.3f%%\n", static_cast<double>(max_err) * 100.0);
        JAGE_CHECK(max_err < 0.02f);
    }
}

// Acceptance: a renderer settings apply removes every renderer feature (URP's renderer asset replaces the list): the weather renderer
// finds its clouds, their shadows and the rain gone and makes them again, so the rain still draws and nothing dangles.
JAGE_TEST(features, the_features_come_back_after_a_settings_apply_removed_them) {
    Rig rig;
    if (!rig.open("weather-features-test")) return;
    e::World w;
    const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 10, wk::WeatherPreset::Rain, wk::CloudTier::Volumetric);
    (void)st;
    const rn::RenderSettings s = small(96, 54, 40);
    std::vector<float> before, after;
    JAGE_CHECK(still(rig, w, s, before));
    const std::uint32_t passes = rig.rnd->stats().feature_passes;
    const std::uint32_t streaks = wk::render_stats(*rig.rnd).rain_streaks;
    JAGE_CHECK(passes == 3 && streaks > 0);
    while (!rig.rnd->features().empty()) JAGE_CHECK(rig.rnd->remove_feature(rig.rnd->features().front()->name()));
    JAGE_CHECK(still(rig, w, s, after));
    std::printf("feature passes %u before, %u after; streaks %u before, %u after\n", passes, rig.rnd->stats().feature_passes, streaks, wk::render_stats(*rig.rnd).rain_streaks);
    JAGE_CHECK(rig.rnd->stats().feature_passes == passes);
    JAGE_CHECK(wk::render_stats(*rig.rnd).rain_streaks == streaks);
    JAGE_CHECK(before == after);
}

// The scenery sways in the Weather's mean wind with the gust front at its place; a world without a Weather in the Weather's default wind.
JAGE_TEST(features, the_frame_override_hands_the_worlds_wind_to_the_scenery_sway) {
    const wk::Vec3 calm = wk::wind_vector(5, 30);
    std::printf("the default wind %.7f %.7f, the renderer's constant %.7f %.7f\n", static_cast<double>(calm.x), static_cast<double>(calm.z), static_cast<double>(rn::kDefaultSceneWind.velocity[0]),
                static_cast<double>(rn::kDefaultSceneWind.velocity[2]));
    JAGE_CHECK(std::fabs(calm.x - rn::kDefaultSceneWind.velocity[0]) < 1e-6f && std::fabs(calm.z - rn::kDefaultSceneWind.velocity[2]) < 1e-6f && calm.y == 0.0f);
    JAGE_CHECK(rn::scene_wind(rn::FrameOverride{}).speed == rn::kDefaultSceneWind.speed);
    Rig rig;
    if (!rig.open("weather-wind-sway")) return;
    e::World w;
    const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 10, wk::WeatherPreset::Storm, wk::CloudTier::Layer);
    (void)st;
    const double seconds = 40.25;
    const rn::RenderSettings s = small(64, 36, static_cast<float>(seconds));
    std::vector<float> px;
    JAGE_CHECK(still(rig, w, s, px));
    const rn::FrameOverride& o = rig.rnd->frame_override();
    const wk::Frame f = wk::frame_staircase(w, static_cast<std::uint64_t>(std::llround(seconds * 1000.0)), 1000, seconds);
    const wk::Vec3 air = wk::wind_vector(f.resolved.wind_speed, f.resolved.wind_direction);
    const rn::SceneWind sway = rig.rnd->scene_wind();
    std::printf("storm wind %.4f %.4f m/s, the sway's %.4f %.4f at %.4f m/s\n", static_cast<double>(air.x), static_cast<double>(air.z), static_cast<double>(sway.velocity[0]),
                static_cast<double>(sway.velocity[2]), static_cast<double>(sway.speed));
    JAGE_CHECK(o.wind && f.weather);
    JAGE_CHECK(sway.velocity[0] == air.x && sway.velocity[2] == air.z && sway.speed > 5.0f);
    float least = 1e9f, most = 0, off = 0;
    for (int i = 0; i < 400; ++i) {
        const float x = static_cast<float>(i % 20) * 6.0f - 60.0f, z = static_cast<float>(i / 20) * 6.0f - 60.0f;
        const rn::SceneWind here = rn::scene_wind_at(o, static_cast<double>(x), static_cast<double>(z));
        const wk::Vec3 want = wk::wind_sample(w, static_cast<std::uint64_t>(std::llround(seconds * 1000.0)), 1000, {x, 0, z}).velocity;
        off = std::max({off, std::fabs(here.velocity[0] - want.x), std::fabs(here.velocity[2] - want.z)});
        least = std::min(least, here.speed); most = std::max(most, here.speed);
    }
    std::printf("over 120 m the storm blows at %.2f to %.2f m/s, at most %.6f off the weather's own wind there\n", static_cast<double>(least), static_cast<double>(most), static_cast<double>(off));
    JAGE_CHECK(off < 1e-3f && most > 1.3f * least);
}

// Global pass enumerator: weather census lists volumetric cloud march/history/composite and rain pipelines across tier samples.
JAGE_TEST(features, the_census_lists_cloud_and_rain_pipelines) {
    namespace r = jage::rhi;
    std::vector<std::uint8_t> list;
    {
        Rig rig;
        if (!rig.open("weather-census-rec")) return;
        r::record_pipelines(true);
        rn::RenderSettings s = small(64, 36, 1);
        s.msaa = 4;
        s.scene_clipmap = rn::SceneClipmapTier::Off;
        JAGE_CHECK(rig.rnd->census(s, rn::ShaderCensus{}) > 0);
        list = r::recorded_pipelines();
        r::record_pipelines(false);
    }
    {
        Rig rig;
        if (!rig.open("weather-census-play")) return;
        const std::size_t replayed = r::replay_pipelines(*rig.dev, list);
        JAGE_CHECK(replayed > 0);
        e::World w;
        const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 10, wk::WeatherPreset::Rain, wk::CloudTier::Volumetric);
        (void)st;
        rn::RenderSettings s = small(64, 36, 40);
        s.msaa = 4;
        s.scene_clipmap = rn::SceneClipmapTier::Off;
        std::vector<float> px;
        r::note_objects(true);
        (void)r::take_noted_objects();
        JAGE_CHECK(still(rig, w, s, px));
        s.msaa = 1;
        JAGE_CHECK(still(rig, w, s, px));
        const std::vector<r::NotedObject> noted = r::take_noted_objects();
        r::note_objects(false);
        std::size_t weather_made = 0;
        for (const r::NotedObject& o : noted) {
            if (o.kind != "pipeline" && o.kind != "compute pipeline") continue;
            if (o.name.starts_with("weather-")) {
                ++weather_made;
                std::printf("    weather pipeline built in play: %s\n", o.name.c_str());
            }
        }
        const wk::RenderStats ws = wk::render_stats(*rig.rnd);
        std::printf("    [weather] replayed %zu, volumetric %d, rain_streaks %u, weather built in play: %zu\n", replayed, ws.volumetric_clouds ? 1 : 0, ws.rain_streaks, weather_made);
        JAGE_CHECK(ws.volumetric_clouds && ws.rain_streaks > 0 && weather_made == 0);
    }
}

// Acceptance: a 1920 x 1080 frame the engine writes as PNG is small enough for image viewers to show it as it is: the Sea scene's sky at most
// a quarter of its raw bytes and decoded bit for bit (stored deflate blocks were 100 percent, which viewers re-encoded into rings)
JAGE_TEST(frame_png, a_1080p_frame_is_written_deflated) {
    Rig rig;
    if (!rig.open("weather-frame-png-test")) return;
    e::World w;
    const wk::StageEntities st = flood_world(rig, w, FloodView{});
    w.get<wk::Weather>(st.weather)->cloud_tier = wk::CloudTier::Layer;  // the encoder is under test, not the 1080p march
    const rn::RenderSettings s = small(1920, 1080, 40);
    std::vector<std::uint8_t> px;
    std::string error;
    JAGE_CHECK(rig.rnd->render_to_image(w, s, px, error) && rig.rnd->render_to_image(w, s, px, error));
    if (px.size() != std::size_t{1920} * 1080 * 4) return;
    jage::assets::Image img;
    img.width = 1920;
    img.height = 1080;
    img.pixels = px;
    const auto start = std::chrono::steady_clock::now();
    const std::vector<std::uint8_t> png = jage::assets::encode_png(img);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    jage::assets::Image back;
    JAGE_CHECK(jage::assets::decode_png(png, back, error) && back.width == 1920 && back.height == 1080 && back.pixels == img.pixels);
    const double share = static_cast<double>(png.size()) / static_cast<double>(px.size());
    std::printf("1920 x 1080: %zu bytes of %zu raw (%.1f percent), encoded in %.0f ms\n", png.size(), px.size(), share * 100.0, ms);
    JAGE_CHECK(share <= 0.25);
    // the file and its filtered rows for an independent inflater (weather.render.frame_png_zlib, Python's zlib)
    namespace pf = jage::platform;
    if (std::string dir; pf::get_env("JAGE_PNG_STREAM_OUT", dir))
        JAGE_CHECK(pf::create_directories(dir) && pf::write_file(pf::join(dir, "frame-1080.png"), png) && pf::write_file(pf::join(dir, "frame-1080.rows"), jage::assets::png_rows(img)));
}

namespace {
// a weather zone box at a world position with the world's values (the caller changes what differs)
e::Entity zone_box(e::World& w, wk::Vec3 at, wk::Vec3 size, float blend, wk::Weather world) {
    const e::Entity z = w.create<Transform, wk::WeatherZone>();
    w.get<Transform>(z)->position = at;
    wk::WeatherZone& zone = *w.get<wk::WeatherZone>(z);
    const wk::ResolvedWeather base = wk::preset_weather(world.preset, world);
    zone.size = size;
    zone.blend = blend;
    zone.preset = wk::WeatherPreset::Custom;
    zone.wind_speed = base.wind_speed;
    zone.wind_direction = base.wind_direction;
    zone.gustiness = base.gustiness;
    zone.cloud_coverage = base.cloud_coverage;
    zone.cloud_density = base.cloud_density;
    zone.rain = base.rain;
    zone.fog_density = base.fog_density;
    zone.cirrus = base.cirrus;
    return z;
}
// an unlit black wall that glows `glow`: its pixel is glow times the fog's transmittance plus the in-scatter
e::Entity glowing_wall(Rig& rig, e::World& w, wk::Vec3 at, wk::Vec3 size, float glow, std::uint64_t id) {
    const std::string key = "weather-test/glow-" + std::to_string(glow);
    std::uint32_t material = rig.rnd->materials().find(key);
    if (material == 0xFFFFFFFFu) {
        rn::GpuMaterial m;
        m.sampler = rig.rnd->textures().sampler();
        m.flags = rn::kUnlit;
        m.base_color[0] = m.base_color[1] = m.base_color[2] = 0;
        m.emission_color[0] = m.emission_color[1] = m.emission_color[2] = glow;
        material = rig.rnd->materials().add(key, m, "Lit", false, false);
    }
    const e::Entity e = w.create<Transform, rn::MeshRenderer>();
    w.get<Transform>(e)->position = at;
    w.get<Transform>(e)->scale = size;
    rn::MeshRenderer& mr = *w.get<rn::MeshRenderer>(e);
    mr.mesh.id = id;
    mr.material.id = id + 1;
    rig.rnd->bind_mesh(id, rig.rnd->meshes().find("weather/cube"));
    rig.rnd->bind_material(id + 1, material);
    return e;
}
// a camera level along -z with the stage's 70 degrees: the pixel nearest a direction (degrees right of -z, above the horizon) and the
// ray through its centre
struct Pixel { std::uint32_t x = 0, y = 0; wk::Vec3 dir{}; };
Pixel pixel_towards(const rn::RenderSettings& s, double right_degrees, double up_degrees) {
    const double width = s.width, height = s.height;
    const double tan_y = std::tan(35.0 * kPi / 180.0), tan_x = tan_y * width / height;
    const double nx = std::tan(right_degrees * kPi / 180.0) / tan_x, ny = std::tan(up_degrees * kPi / 180.0) / std::cos(right_degrees * kPi / 180.0) / tan_y;
    Pixel p;
    p.x = static_cast<std::uint32_t>(std::clamp(std::floor((nx + 1.0) / 2.0 * width), 0.0, width - 1.0));
    p.y = static_cast<std::uint32_t>(std::clamp(std::floor((1.0 - ny) / 2.0 * height), 0.0, height - 1.0));
    const double cx = (p.x + 0.5) / width * 2.0 - 1.0, cy = 1.0 - (p.y + 0.5) / height * 2.0;
    const double l = std::sqrt(cx * cx * tan_x * tan_x + cy * cy * tan_y * tan_y + 1.0);
    p.dir = {static_cast<float>(cx * tan_x / l), static_cast<float>(cy * tan_y / l), static_cast<float>(-1.0 / l)};
    return p;
}
// the zones' optical depth along a ray on the CPU: the blended medium less the world's over the first `t_end` metres, with its height
// falloff (1.2 km scale height)
double zone_depth_cpu(e::World& w, std::uint64_t step, wk::Vec3 from, wk::Vec3 dir, double t_end) {
    const wk::ResolvedWeather outside = wk::resolve(w, step, 1000);
    const std::vector<wk::ResolvedZone> zones = wk::zones_at(w, step, 1000, false);
    const double base = static_cast<double>(wk::fog_medium(outside));
    constexpr int kSteps = 6000;
    const double dt = t_end / kSteps;
    double depth = 0;
    for (int i = 0; i < kSteps; ++i) {
        const double t = (i + 0.5) * dt;
        const wk::Vec3 p{static_cast<float>(static_cast<double>(from.x) + static_cast<double>(dir.x) * t), static_cast<float>(static_cast<double>(from.y) + static_cast<double>(dir.y) * t),
                         static_cast<float>(static_cast<double>(from.z) + static_cast<double>(dir.z) * t)};
        depth += (static_cast<double>(wk::fog_medium(wk::blend_zones(outside, zones, p))) - base) * std::exp(-std::max(static_cast<double>(p.y), 0.0) / 1200.0) * dt;
    }
    return depth;
}
double green(const std::vector<float>& px, std::uint32_t width, const Pixel& p) { return static_cast<double>(texel(px, width, p.x, p.y)[1]); }
// a ground, one box, one directional light aimed as the Sky's noon sun, and a camera beside the box's shadow
struct SunlitBox {
    e::World w;
    e::Entity camera, light;
    wk::Vec3 sun{}, lit{}, shaded{}, eye{};
    void build(Rig& rig, bool environment, bool environment_names_sun) {
        rn::link_renderer_components();
        jage::scene::link_builtin_components();
        wk::link_weather_components();
        wk::Sky noon;
        noon.time_of_day = 12;
        sun = wk::sun_direction(noon, 12);
        const float flat = std::sqrt(sun.x * sun.x + sun.z * sun.z);
        const wk::Vec3 towards{sun.x / flat, 0, sun.z / flat}, side{-towards.z, 0, towards.x};
        // the box is 2 x 8 x 2 m: the ray from `shaded` to the sun passes through its centre
        const float reach = 4.0f * flat / sun.y;
        shaded = {-towards.x * reach, 0, -towards.z * reach};
        lit = {towards.x * 6, 0, towards.z * 6};
        eye = {side.x * 14, 10, side.z * 14};
        std::uint32_t plane = rig.rnd->meshes().find("weather/plane"), cube = rig.rnd->meshes().find("weather/cube");
        if (plane == 0) plane = rig.rnd->meshes().add_primitive("weather/plane", rn::make_plane(24000, 6));
        if (cube == 0) cube = rig.rnd->meshes().add_primitive("weather/cube", rn::make_cube(1));
        rn::GpuMaterial white;
        white.sampler = rig.rnd->textures().sampler();
        white.smoothness = 0;
        std::uint32_t material = rig.rnd->materials().find("weather-test/sunlit-white");
        if (material == 0xFFFFFFFFu) material = rig.rnd->materials().add("weather-test/sunlit-white", white, "Lit", false, false);
        rig.rnd->bind_mesh(7301, plane);
        rig.rnd->bind_mesh(7302, cube);
        rig.rnd->bind_material(7303, material);
        const e::Entity ground = w.create<Transform, rn::MeshRenderer>();
        w.get<rn::MeshRenderer>(ground)->mesh.id = 7301;
        w.get<rn::MeshRenderer>(ground)->material.id = 7303;
        const e::Entity box = w.create<Transform, rn::MeshRenderer>();
        w.get<Transform>(box)->position = {0, 4, 0};
        w.get<Transform>(box)->scale = {2, 8, 2};
        w.get<rn::MeshRenderer>(box)->mesh.id = 7302;
        w.get<rn::MeshRenderer>(box)->material.id = 7303;
        camera = w.create<Transform, rn::Camera>();
        w.get<Transform>(camera)->position = {eye.x, eye.y, eye.z};
        rn::Camera& c = *w.get<rn::Camera>(camera);
        c.fov = 40;
        c.near_plane = 0.3f;
        c.far_plane = 2000;
        c.main = true;
        light = w.create<Transform, rn::Light>();
        w.get<Transform>(light)->rotation = look_along({-sun.x, -sun.y, -sun.z});
        rn::Light& l = *w.get<rn::Light>(light);
        l.kind = rn::LightKind::Directional;
        l.shadows = true;
        l.intensity = 197652;
        if (environment) {
            const e::Entity env = w.create<rn::Environment>();
            if (environment_names_sun) w.get<rn::Environment>(env)->sun = jage::schema::EntityRef{light.id()};
        }
    }
    // `zeroed`: 1 the Weather, 2 the Sky too hold 0 in every field not set here, as a struct a C# script makes with new; 3 the Sky's sun alone gives 0
    void add_sky(float coverage, bool sky_names_sun, int zeroed) {
        const e::Entity sky = w.create<wk::Sky>();
        wk::Sky& k = *w.get<wk::Sky>(sky);
        if (zeroed == 2) {
            std::memset(static_cast<void*>(&k), 0, sizeof k);
            k.sun_peak_elevation = wk::Sky{}.sun_peak_elevation;
        }
        k.time_of_day = 12;
        k.sun_illuminance = zeroed == 3 ? 0.0f : 130000.0f;
        if (sky_names_sun) k.sun = jage::schema::EntityRef{light.id()};
        const e::Entity weather = w.create<wk::Weather>();
        wk::Weather& we = *w.get<wk::Weather>(weather);
        if (zeroed == 1 || zeroed == 2) std::memset(static_cast<void*>(&we), 0, sizeof we);
        we.preset = wk::WeatherPreset::Custom;
        we.cloud_coverage = coverage;
    }
    // the green of the ground at a point: the picture's centre with the camera aimed at it
    [[nodiscard]] bool read(Rig& rig, const rn::RenderSettings& s, wk::Vec3 point, double& out) {
        const wk::Vec3 d{point.x - eye.x, point.y - eye.y, point.z - eye.z};
        const float n = std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z);
        w.get<Transform>(camera)->rotation = look_along({d.x / n, d.y / n, d.z / n});
        std::vector<float> px;
        if (!draw(rig, w, s, px) || px.empty()) return false;
        out = green(px, s.width, {s.width / 2, s.height / 2});
        return true;
    }
};

// the weather's lines that say why a risen sun gives no light
struct DarkSunLines {
    int scale = 0, illuminance = 0;
    DarkSunLines() { jage::core::set_diagnostic_listener(&listen, this, nullptr); }
    ~DarkSunLines() { jage::core::set_diagnostic_listener(nullptr, nullptr, nullptr); }
    DarkSunLines(const DarkSunLines&) = delete;
    DarkSunLines& operator=(const DarkSunLines&) = delete;
    static void listen(const jage::core::Diagnostic& d, void* user, void*) {
        DarkSunLines& l = *static_cast<DarkSunLines*>(user);
        if (d.subsystem != "weather" || d.severity != jage::core::Severity::Warning) return;
        if (d.message.starts_with("Weather.sun_light_scale is 0")) ++l.scale;
        if (d.message.starts_with("Sky.sun_illuminance is 0")) ++l.illuminance;
    }
};

// A Sky and a Weather that join a world whose frames already run light it as those that were there before the first frame: the ground
// in the sun, the box's shadow, and the light the renderer presents. One whose values take the sun's light away says so once.
JAGE_TEST(sun, a_sky_added_while_the_frames_run_keeps_the_direct_light_and_the_shadow) {
    Rig rig;
    if (!rig.open("weather-sun-added-test")) return;
    struct Case { const char* name; bool environment, environment_names_sun, sky_names_sun; float coverage; bool amortised; int zeroed = 0; };
    const Case cases[] = {
        {"Sky.sun, clear", true, false, true, 0, false},
        {"Sky.sun, cover 0.35", true, false, true, 0.35f, false},
        {"Environment.sun, clear", true, true, false, 0, false},
        {"no sun named, clear", true, false, false, 0, false},
        {"no Environment, clear", false, false, false, 0, false},
        {"Sky.sun, cover 0.35, a player's frames", true, false, true, 0.35f, true},
        {"Sky.sun, cover 0.35, a Weather of zeros", true, false, true, 0.35f, false, 1},
        {"Sky.sun, cover 0.35, a Weather and a Sky of zeros", true, false, true, 0.35f, false, 2},
        {"Sky.sun, clear, a Sky of no illuminance", true, false, true, 0, false, 3},
    };
    const int kBefore = 8, kAfter = 40;
    for (const Case& c : cases) {
        rn::RenderSettings s = small(64, 36, 3);
        s.environment_amortised = c.amortised;
        double lit[2] = {0, 0}, shaded[2] = {0, 0}, lux[2] = {0, 0}, strength[2] = {0, 0}, own_lit = 0, own_shaded = 0, first_lit = 0, first_shaded = 0;
        // 0: the Sky is there before the first frame; 1: it joins after kBefore frames under the box's own light
        for (int late = 0; late < 2; ++late) {
            SunlitBox b;
            const DarkSunLines lines;
            b.build(rig, c.environment, c.environment_names_sun);
            bool ok = true;
            if (late == 0) b.add_sky(c.coverage, c.sky_names_sun, c.zeroed);
            else {
                for (int f = 0; f < kBefore && ok; ++f) ok = b.read(rig, s, b.lit, own_lit) && b.read(rig, s, b.shaded, own_shaded);
                b.add_sky(c.coverage, c.sky_names_sun, c.zeroed);
                ok = ok && b.read(rig, s, b.lit, first_lit) && b.read(rig, s, b.shaded, first_shaded);
            }
            for (int f = 0; f < kAfter && ok; ++f) ok = b.read(rig, s, b.lit, lit[late]) && b.read(rig, s, b.shaded, shaded[late]);
            JAGE_CHECK(ok);
            if (!ok) return;
            for (const rn::ExtractedLight& l : rig.rnd->lights()) {
                if (l.entity != b.light.id()) continue;
                lux[late] = static_cast<double>(l.light.intensity);
                strength[late] = static_cast<double>(l.light.shadow_strength);
            }
            JAGE_CHECK(rig.rnd->sun_entity() == b.light.id());
            JAGE_CHECK(lines.scale == (c.zeroed == 1 || c.zeroed == 2 ? 1 : 0) && lines.illuminance == (c.zeroed == 3 ? 1 : 0));
        }
        std::printf("%s: there from the start lit %.5f shaded %.5f (%.0f lux, shadow strength %.3f); joined after %d frames lit %.5f shaded %.5f (%.0f lux, shadow strength %.3f), "
                    "its first frame lit %.5f shaded %.5f; under the light alone lit %.5f shaded %.5f\n",
                    c.name, lit[0], shaded[0], lux[0], strength[0], kBefore, lit[1], shaded[1], lux[1], strength[1], first_lit, first_shaded, own_lit, own_shaded);
        if (c.zeroed > 0) {
            JAGE_CHECK(lux[0] == 0 && lux[1] == 0);
            continue;
        }
        // the light alone casts the box's shadow, and so does the Sky's sun in both orders
        JAGE_CHECK(own_shaded < own_lit * 0.5);
        for (int late = 0; late < 2; ++late) JAGE_CHECK(lux[late] > 20000 && strength[late] > 0.5 && shaded[late] < lit[late] * 0.6);
        JAGE_CHECK(std::fabs(lit[1] / lit[0] - 1) < 0.02 && std::fabs(shaded[1] / shaded[0] - 1) < 0.05 && std::fabs(lux[1] / lux[0] - 1) < 0.001);
    }
}

// the share of pixels in a rectangle whose luminance differs from the other picture's by more than `relative`
double changed_in(const std::vector<float>& a, const std::vector<float>& b, std::uint32_t width, std::uint32_t x0, std::uint32_t x1, std::uint32_t y0, std::uint32_t y1, float relative) {
    std::size_t changed = 0, total = 0;
    for (std::uint32_t y = y0; y < y1; ++y) {
        for (std::uint32_t x = x0; x < x1; ++x) {
            const float la = luminance(texel(a, width, x, y)), lb = luminance(texel(b, width, x, y));
            if (std::fabs(la - lb) > relative * std::max(std::max(la, lb), 0.02f)) ++changed;
            ++total;
        }
    }
    return total > 0 ? static_cast<double>(changed) / static_cast<double>(total) : 0.0;
}
// whether a rectangle of two pictures holds the same bits
bool same_in(const std::vector<float>& a, const std::vector<float>& b, std::uint32_t width, std::uint32_t x0, std::uint32_t x1, std::uint32_t y0, std::uint32_t y1) {
    for (std::uint32_t y = y0; y < y1; ++y)
        if (std::memcmp(texel(a, width, x0, y), texel(b, width, x0, y), sizeof(float) * 4 * (x1 - x0)) != 0) return false;
    return true;
}
}  // namespace

// Bug: the impacts asked the zones with a place of the frame, so far out in a flat world a rain zone's streaks fell and nothing splashed.
JAGE_TEST(rain_impacts, a_rain_zone_far_out_in_a_flat_world_splashes_where_its_streaks_fall) {
    Rig rig;
    if (!rig.open("weather-rain-impacts-flat")) return;
    e::World w;
    const wk::StageEntities st = rain_alone(rig, w, -25);
    const wk::Weather raining = *w.get<wk::Weather>(st.weather);
    w.get<wk::Weather>(st.weather)->rain = 0;
    jage::scene::set_world_space(w, jage::scene::WorldSpace::Flat);
    auto& origin = *w.get<jage::scene::SceneOrigin>(w.create<jage::scene::SceneOrigin>());
    origin.space = jage::scene::WorldSpace::Flat;
    origin.ecef = {700000, 0, 700000};
    (void)zone_box(w, {0, 0, 0}, {200, 200, 200}, 10, raining);
    rn::RenderSettings s = small(320, 180, 40);
    std::vector<float> px;
    std::vector<wk::RainImpact> hits;
    JAGE_CHECK(rain_frames(rig, w, s, 8, px) && rain_frames(rig, w, s, 30, px, &hits));
    const wk::RenderStats stats = wk::render_stats(*rig.rnd);
    std::printf("    in the zone: %u streaks, %zu impacts in 30 frames\n", stats.rain_streaks, hits.size());
    JAGE_CHECK(stats.rain && stats.rain_streaks > 0 && hits.size() > 100);
}

// Acceptance (manual 38, "Weather zones"): a fog bank reads as a bank from 300 m (under 0.3 through it, the CPU's integral, over 0.8 beside
// it), hides the wall, the sky and the clouds behind it alike, and driving in steps no more than 2 percent of the range a frame.
JAGE_TEST(fog_bank, a_fog_bank_reads_as_a_bank_from_300_m) {
    Rig rig;
    if (!rig.open("weather-fog-bank-test")) return;
    rn::RenderSettings s = small(128, 72, 3);
    constexpr std::uint64_t kStep = 3000;  // the frame's step on the renderer's millisecond clock
    const wk::Vec3 eye{0, 2, 2000};
    // the stage at noon, clear and thin fog, the camera level along -z; a wall 300 m ahead; a bank 240 m wide on the left, 100 to 200 m out
    const auto scene = [&](e::World& w, float glow, float bank, wk::CloudTier tier, float coverage) {
        const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 12, wk::WeatherPreset::Clear, tier);
        wk::Weather& we = *w.get<wk::Weather>(st.weather);
        we.preset = wk::WeatherPreset::Custom;
        we.cloud_coverage = coverage;
        we.cloud_density = 0.6f;
        we.cirrus = 0;
        we.fog_density = 0.0002f;
        w.get<Transform>(st.camera)->position = eye;
        w.get<Transform>(st.camera)->rotation = {0, 0, 0, 1};
        glowing_wall(rig, w, {0, 20, 1699}, {1600, 40, 2}, glow, 7000);
        if (bank > 0) w.get<wk::WeatherZone>(zone_box(w, {-140, 0, 1850}, {240, 400, 100}, 20, *w.get<wk::Weather>(st.weather)))->fog_density = bank;
        return st;
    };
    const Pixel through = pixel_towards(s, -35, 3), beside = pixel_towards(s, 20, 3);
    double t_gpu[2] = {0, 0}, t_cpu[2] = {0, 0};
    {
        std::vector<float> px[2][2];  // [bank][glow]
        for (int bank = 0; bank < 2; ++bank) {
            for (int g = 0; g < 2; ++g) {
                e::World w;
                (void)scene(w, g == 0 ? 1.0f : 3.0f, bank == 1 ? 0.02f : 0.0f, wk::CloudTier::Layer, 0);
                JAGE_CHECK(still(rig, w, s, px[bank][g]));
                if (px[bank][g].empty()) return;
            }
        }
        e::World probe;
        (void)scene(probe, 1, 0.02f, wk::CloudTier::Layer, 0);
        for (int k = 0; k < 2; ++k) {
            const Pixel& p = k == 0 ? through : beside;
            t_gpu[k] = (green(px[1][1], s.width, p) - green(px[1][0], s.width, p)) / (green(px[0][1], s.width, p) - green(px[0][0], s.width, p));
            t_cpu[k] = std::exp(-zone_depth_cpu(probe, kStep, eye, p.dir, 300.0 / -static_cast<double>(p.dir.z)));
        }
    }
    std::printf("fog bank from 300 m: through it %.4f (the CPU's integral %.4f), beside it %.4f (%.4f)\n", t_gpu[0], t_cpu[0], t_gpu[1], t_cpu[1]);
    JAGE_CHECK(t_gpu[0] < 0.3 && std::fabs(t_gpu[0] - t_cpu[0]) < 0.02);
    JAGE_CHECK(t_gpu[1] > 0.8 && std::fabs(t_gpu[1] - t_cpu[1]) < 0.02);
    // a dense bank: the wall, the sky above it and an overcast's volumetric clouds behind the bank all turn to the same haze; beside the
    // bank the sky keeps its own light
    const Pixel wall = pixel_towards(s, -35, 2), sky = pixel_towards(s, -35, 20), sky_beside = pixel_towards(s, 20, 20);
    for (const int look : {0, 1, 2}) {
        const wk::CloudTier tier = look == 0 ? wk::CloudTier::Layer : wk::CloudTier::Volumetric;
        const float coverage = look == 0 ? 0.0f : 0.85f;
        s.light_shafts = look == 2;
        std::vector<float> dense, clear;
        e::World a, b;
        (void)scene(a, 1, 0.1f, tier, coverage);
        (void)scene(b, 1, 0.0f, tier, coverage);
        JAGE_CHECK(converged(rig, a, s, dense) && converged(rig, b, s, clear));
        if (dense.empty() || clear.empty()) return;
        const double haze = green(dense, s.width, wall), behind = green(dense, s.width, sky), own = green(clear, s.width, sky);
        const double beside_dense = green(dense, s.width, sky_beside), beside_clear = green(clear, s.width, sky_beside);
        std::printf("dense bank, %s: the wall %.5f, the sky behind %.5f (%.2f%% off; without the bank %.5f), the sky beside %.5f (without %.5f)\n",
                    look == 0 ? "clear sky" : look == 1 ? "volumetric overcast" : "volumetric overcast with shafts", haze, behind, std::fabs(behind - haze) / haze * 100.0, own, beside_dense, beside_clear);
        JAGE_CHECK(std::fabs(behind - haze) < (look == 2 ? 0.02 : 0.01) * haze);
        if (look != 2) JAGE_CHECK(std::fabs(own - haze) > 0.05 * haze);
        JAGE_CHECK(std::fabs(beside_dense - beside_clear) < 1e-4 * beside_clear);
    }
    // driving into a bank 200 m deep with a 50 m blend at 30 m/s and 60 frames a second, from 50 m before it to the end of its blend;
    // the wall ahead steps against what the bank takes from it
    e::World w;
    const wk::StageEntities st = scene(w, 1, 0.0f, wk::CloudTier::Layer, 0);
    const Pixel ahead = pixel_towards(s, 0, 2);
    std::vector<float> px;
    JAGE_CHECK(still(rig, w, s, px));
    if (px.empty()) return;
    const double without = green(px, s.width, ahead);
    w.get<wk::WeatherZone>(zone_box(w, {0, 0, 1850}, {300, 200, 200}, 50, *w.get<wk::Weather>(st.weather)))->fog_density = 0.02f;
    std::vector<double> density, glow;
    for (int f = 0; f <= 200; ++f) {
        const wk::Vec3 at{0, 2, 2000.0f - 0.5f * static_cast<float>(f)};
        w.get<Transform>(st.camera)->position = at;
        if (!(f == 0 ? still(rig, w, s, px) : draw(rig, w, s, px)) || px.empty()) { JAGE_CHECK(false); return; }
        density.push_back(static_cast<double>(wk::fog_medium(wk::resolve(w, kStep, 1000, at))));
        glow.push_back(green(px, s.width, ahead));
    }
    const auto worst_step = [](const std::vector<double>& v, double range) {
        double step = 0;
        for (std::size_t i = 1; i < v.size(); ++i) step = std::max(step, std::fabs(v[i] - v[i - 1]));
        return range > 0 ? step / range : 1.0;
    };
    const double density_step = worst_step(density, density.back() - density.front()), glow_step = worst_step(glow, std::fabs(without - glow.front()));
    std::printf("driving in: the density at the camera %.5f to %.5f, worst step %.2f%% of that a frame; the wall ahead %.5f without the bank, %.5f to %.5f, worst step %.2f%% of what the bank takes\n",
                density.front(), density.back(), density_step * 100.0, without, glow.front(), glow.back(), glow_step * 100.0);
    JAGE_CHECK(density.back() > density.front() * 10 && density_step <= 0.02);
    JAGE_CHECK(glow.back() != glow.front() && glow_step <= 0.02);
}

// Acceptance (manual 38, "Weather zones"): a thick bank has the colour of the sky 2 degrees over the horizon, in clear air as well,
// whose light grows with the length of its ray over the round ground.
JAGE_TEST(fog_bank, a_thick_bank_has_the_colour_of_the_sky_above_the_horizon) {
    Rig rig;
    if (!rig.open("weather-fog-bank-colour-test")) return;
    const rn::RenderSettings s = small(16, 1080, 3);
    const Pixel at = pixel_towards(s, 0, 2);
    for (const float height : {2.0f, 3000.0f}) {
        std::vector<float> px[3];  // without the bank, through it, and the sky alone
        for (int view = 0; view < 3; ++view) {
            e::World w;
            const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 12, wk::WeatherPreset::Clear, wk::CloudTier::Layer);
            wk::Weather& we = *w.get<wk::Weather>(st.weather);
            we.preset = wk::WeatherPreset::Custom;
            we.cloud_coverage = we.cirrus = we.fog_density = 0;
            // past the ridge on the stage's horizon, which hides the sky 2 degrees up from 2 m
            w.get<Transform>(st.camera)->position = {0, height, -8000};
            w.get<Transform>(st.camera)->rotation = {0, 0, 0, 1};
            if (view == 1) w.get<wk::WeatherZone>(zone_box(w, {0, height, -9100}, {4000, 2000, 2000}, 20, we))->fog_density = 0.1f;
            std::vector<e::Entity> drop;
            if (view == 2) {
                e::Query q(w, e::QueryDesc{{e::type_id<rn::MeshRenderer>()}, {}, {}, {}, false});
                for (e::ChunkView& v : q.chunks()) for (std::uint32_t i = 0; i < v.count; ++i) drop.push_back(v.entities()[i]);
            }
            for (const e::Entity x : drop) w.destroy(x);
            JAGE_CHECK(still(rig, w, s, px[view]));
            if (px[view].empty()) return;
        }
        const float *sky = texel(px[0], s.width, at.x, at.y), *haze = texel(px[1], s.width, at.x, at.y), *alone = texel(px[2], s.width, at.x, at.y);
        std::printf("a thick bank in clear air from %.0f m: red %.4f green %.4f blue %.4f of the sky's behind it; that sky %.4f %.4f %.4f of the one without the stage\n", static_cast<double>(height),
                    static_cast<double>(haze[0] / sky[0]), static_cast<double>(haze[1] / sky[1]), static_cast<double>(haze[2] / sky[2]),
                    static_cast<double>(sky[0] / alone[0]), static_cast<double>(sky[1] / alone[1]), static_cast<double>(sky[2] / alone[2]));
        for (int c = 0; c < 3; ++c) JAGE_CHECK(std::fabs(sky[c] / alone[c] - 1.0f) < 0.001f);  // no mesh of the stage stands before it
        for (int c = 0; c < 3; ++c) JAGE_CHECK(std::fabs(haze[c] / sky[c] - 1.0f) < 0.03f);
    }
}

// Bug: a long bank's fog is integrated as finely as a short one's: looking along a bank 1 km long with a 50 m blend, 20 m inside its
// side's blend, the transmittance through it is the CPU's integral within 0.02 and its optical depth within 1 percent.
JAGE_TEST(zone_bank_long, a_long_bank_is_integrated_within_the_short_banks_tolerance) {
    Rig rig;
    if (!rig.open("weather-zone-bank-long-test")) return;
    const rn::RenderSettings s = small(128, 72, 3);
    constexpr std::uint64_t kStep = 3000;
    const wk::Vec3 eye{0, 2, 2000};
    const auto scene = [&](e::World& w, float glow, bool bank) {
        const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 12, wk::WeatherPreset::Clear, wk::CloudTier::Layer);
        wk::Weather& we = *w.get<wk::Weather>(st.weather);
        we.preset = wk::WeatherPreset::Custom;
        we.cloud_coverage = 0;
        we.cirrus = 0;
        we.fog_density = 0.0002f;
        w.get<Transform>(st.camera)->position = eye;
        w.get<Transform>(st.camera)->rotation = {0, 0, 0, 1};
        glowing_wall(rig, w, {0, 20, 600}, {1600, 40, 2}, glow, 7200);
        // 200 m wide and 1 km long from 300 m ahead; its left side 80 m left of the camera's centre column
        if (bank) w.get<wk::WeatherZone>(zone_box(w, {80, 0, 1200}, {200, 400, 1000}, 50, we))->fog_density = 0.002f;
    };
    std::vector<float> px[2][2];  // [bank][glow]
    for (int bank = 0; bank < 2; ++bank) {
        for (int g = 0; g < 2; ++g) {
            e::World w;
            scene(w, g == 0 ? 1.0f : 3.0f, bank == 1);
            JAGE_CHECK(still(rig, w, s, px[bank][g]));
            if (px[bank][g].empty()) return;
        }
    }
    const Pixel through = pixel_towards(s, 0, 1);
    const double t_gpu = (green(px[1][1], s.width, through) - green(px[1][0], s.width, through)) / (green(px[0][1], s.width, through) - green(px[0][0], s.width, through));
    e::World probe;
    scene(probe, 1, true);
    const double depth_cpu = zone_depth_cpu(probe, kStep, eye, through.dir, 1400.0 / -static_cast<double>(through.dir.z)), depth_gpu = -std::log(t_gpu);
    std::printf("along a 1 km bank: transmittance %.4f (the CPU's integral %.4f), optical depth %.4f against %.4f (%.2f%% off)\n", t_gpu, std::exp(-depth_cpu), depth_gpu, depth_cpu,
                std::fabs(depth_gpu - depth_cpu) / depth_cpu * 100.0);
    JAGE_CHECK(depth_cpu > 0.5 && std::fabs(t_gpu - std::exp(-depth_cpu)) < 0.02);
    JAGE_CHECK(std::fabs(depth_gpu - depth_cpu) < 0.01 * depth_cpu);
}

// Acceptance (manual 38, "Weather zones"): rain starts and stops at a zone's edge: on its surface the streaks fall on its side only, the
// other half the dry world's bits; 60 m outside it is seen in the zone alone, 200 m outside no rain draws, deep inside the world's streaks at the zone's rain.
JAGE_TEST(zone_rain, the_rain_starts_and_stops_at_the_zones_edge) {
    Rig rig;
    if (!rig.open("weather-zone-rain-test")) return;
    const rn::RenderSettings s = small(128, 72, 40);
    // the rain adds its extinction to the medium (fog_medium): the fog takes it off, so only the streaks differ
    const auto scene = [&](e::World& w, bool zone, float world_rain, float x) {
        const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 10, wk::WeatherPreset::Custom, wk::CloudTier::Layer);
        wk::Weather& we = *w.get<wk::Weather>(st.weather);
        we.rain = world_rain;
        we.fog_density = air_less_rain(0.0024f, world_rain);
        // a cloudless sky behind the streaks: what changes is the rain's alone
        we.cloud_coverage = 0;
        w.get<Transform>(st.camera)->position.x = x;
        if (zone) {
            wk::WeatherZone& z = *w.get<wk::WeatherZone>(zone_box(w, {200, 0, 0}, {400, 400, 2000}, 10, *w.get<wk::Weather>(st.weather)));
            z.rain = 0.5f;
            z.fog_density = air_less_rain(0.0024f, 0.5f);
        }
    };
    const std::uint32_t half = s.width / 2;
    const auto pictures = [&](float x, std::vector<float>& dry, std::vector<float>& wet, wk::RenderStats& stats) {
        e::World a, b;
        scene(a, false, 0, x);
        scene(b, true, 0, x);
        const bool ok = still(rig, a, s, dry) && still(rig, b, s, wet);
        stats = wk::render_stats(*rig.rnd);
        return ok && !dry.empty() && !wet.empty();
    };
    // on the surface: the zone to the right
    std::vector<float> dry, wet;
    wk::RenderStats edge;
    JAGE_CHECK(pictures(0, dry, wet, edge));
    if (dry.empty()) return;
    const double left = changed_in(dry, wet, s.width, 0, half, 0, s.height, 0.02f), right = changed_in(dry, wet, s.width, half, s.width, 0, s.height, 0.02f);
    std::printf("on the zone's surface: %u streaks; outside the zone %.4f of the pixels changed (the same bits: %s), inside it %.4f\n", edge.rain_streaks, left,
                same_in(dry, wet, s.width, 0, half - 1, 0, s.height) ? "yes" : "no", right);
    JAGE_CHECK(edge.rain && edge.rain_streaks > 0);
    JAGE_CHECK(same_in(dry, wet, s.width, 0, half - 1, 0, s.height) && left == 0.0);
    JAGE_CHECK(right > 0.002);
    // 60 m outside: no drop is near, the rain in the zone stands far off to the right
    wk::RenderStats outside;
    JAGE_CHECK(pictures(-60, dry, wet, outside));
    const double beside = changed_in(dry, wet, s.width, half, s.width, 0, s.height, 0.0005f);
    std::printf("60 m outside: %u drops, %.4f of the zone's side changed\n", outside.rain_streaks, beside);
    JAGE_CHECK(outside.rain && outside.rain_streaks == 0 && beside > 0.002 && same_in(dry, wet, s.width, 0, half, 0, s.height));
    // 200 m outside: no rain draws and the picture is the dry world's
    JAGE_CHECK(pictures(-200, dry, wet, outside));
    JAGE_CHECK(!outside.rain && outside.rain_streaks == 0 && same_in(dry, wet, s.width, 0, s.width, 0, s.height));
    // deep inside: the streaks of a world raining as the zone does, over the whole picture
    wk::RenderStats inside;
    JAGE_CHECK(pictures(120, dry, wet, inside));
    e::World raining;
    scene(raining, false, 0.5f, 120);
    std::vector<float> world_wet;
    JAGE_CHECK(still(rig, raining, s, world_wet));
    const wk::RenderStats world_stats = wk::render_stats(*rig.rnd);
    const double inside_left = changed_in(dry, wet, s.width, 0, half, 0, s.height, 0.02f);
    std::printf("deep inside: %u streaks (a world raining 0.5: %u), %.4f of the left half changed\n", inside.rain_streaks, world_stats.rain_streaks, inside_left);
    JAGE_CHECK(inside.rain && inside.rain_streaks == world_stats.rain_streaks && inside_left > 0.01 && right > 0.1 * inside_left);
}

namespace {
constexpr float kShowerSeconds = 40;
// a broken sky at noon that rains `rain` under its large clouds, the camera at `eye` level along -z
wk::StageEntities shower_scene(Rig& rig, e::World& w, wk::Vec3 eye, wk::CloudTier tier, float rain) {
    const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 12, wk::WeatherPreset::Clear, tier);
    wk::Weather& we = *w.get<wk::Weather>(st.weather);
    we.preset = wk::WeatherPreset::Custom;
    we.cloud_coverage = 0.45f;
    we.cloud_density = 0.9f;
    we.cloud_type = 0.8f;
    we.wind_speed = 8;
    we.wind_direction = 90;
    we.fog_density = 0.0001f;
    we.gustiness = we.cirrus = 0;
    we.rain = rain;
    w.get<Transform>(st.camera)->position = eye;
    w.get<Transform>(st.camera)->rotation = {0, 0, 0, 1};
    return st;
}
// the clouds' moment of a still at kShowerSeconds: the way the wind has gone since 0
wk::CloudSky shower_moment(e::World& w) {
    static wk::CloudMoment now;
    now = wk::cloud_moment(w, 40000, 1000);
    return now.sky();
}
std::shared_ptr<const wk::CloudGround> two_ridges(double x_at = 0, double z_at = 0);
float rain_of(const wk::CloudSky& sky, double x, double y, double z) { return wk::rain_here(sky, sky.weather, jage::schema::Vec3d{x, y, z}); }
// the optical depth of the showers along a ray over `to` metres, up to the clouds' underside
double showers_depth(const wk::CloudSky& sky, wk::Vec3 eye, wk::Vec3 dir, double to, double step = 25) {
    const double base = static_cast<double>(wk::rain_base(sky.weather));
    double depth = 0;
    for (double t = 0.5 * step; t < to; t += step) {
        const double y = static_cast<double>(eye.y) + static_cast<double>(dir.y) * t;
        if (y > base) break;
        depth += wk::rain_extinction(static_cast<double>(rain_of(sky, static_cast<double>(eye.x) + static_cast<double>(dir.x) * t, y, static_cast<double>(eye.z) + static_cast<double>(dir.z) * t))) * step;
    }
    return depth;
}
}  // namespace

// Acceptance (manual 38, "Rain from the clouds"): from 10 km a veil hangs under a cloud that rains and none under a dry one, in both tiers of the clouds.
JAGE_TEST(showers, a_veil_hangs_under_a_raining_cloud_and_none_under_a_dry_one) {
    Rig rig;
    if (!rig.open("weather-showers-veil")) return;
    const rn::RenderSettings s = small(256, 144, kShowerSeconds);
    constexpr double kUp = 6;  // over it the clouds' underside is 9 km off
    e::World probe;
    (void)shower_scene(rig, probe, {0, 2, 0}, wk::CloudTier::Layer, 0.8f);
    const wk::CloudSky sky = shower_moment(probe);
    std::vector<Pixel> pixels;
    for (double right = -48; right <= 48; right += 4) pixels.push_back(pixel_towards(s, right, kUp));
    // a place with a shower 6 to 9 km off in some columns, none up to the clouds in others and half a step of the layer's march beside them; a nearer one's says nothing
    const auto clear = [&](wk::Vec3 from, double right) {
        for (const double beside : {-4.5, -3.0, -1.5, 1.5, 3.0, 4.5})
            if (showers_depth(sky, from, pixel_towards(s, right + beside, kUp).dir, 45000, 100) > 0) return false;
        return true;
    };
    wk::Vec3 eye{0, 2, 0};
    std::vector<double> depth(pixels.size());
    bool found = false;
    for (int k = 0; k < 3600 && !found; ++k) {
        eye = {static_cast<float>(k % 60) * 750.0f - 22500.0f, 2, static_cast<float>(k / 60) * 750.0f - 22500.0f};
        std::size_t rains = 0, dry = 0;
        for (std::size_t i = 0; i < pixels.size(); ++i) {
            depth[i] = showers_depth(sky, eye, pixels[i].dir, 6000, 200) == 0 ? showers_depth(sky, eye, pixels[i].dir, 45000, 100) : -1;
            rains += depth[i] > 0.8 ? 1 : 0;
        }
        for (std::size_t i = 0; rains >= 2 && i < pixels.size(); ++i) {
            if (depth[i] == 0 && !clear(eye, -48 + 4 * static_cast<double>(i))) depth[i] = -1;
            dry += depth[i] == 0 ? 1 : 0;
        }
        found = rains >= 2 && dry >= 2;
    }
    JAGE_CHECK(found);
    if (!found) return;
    double low[2] = {0, 0};  // the wet sky's light over the dry one's where it meets the ground, by tier
    for (const wk::CloudTier tier : {wk::CloudTier::Volumetric, wk::CloudTier::Layer}) {
        std::vector<float> px[2];
        for (int rains = 0; rains < 2; ++rains) {
            e::World w;
            (void)shower_scene(rig, w, eye, tier, rains == 0 ? 0.0f : 0.8f);
            JAGE_CHECK(converged(rig, w, s, px[rains]));
            if (px[rains].empty()) return;
        }
        double veiled = 0, beside = 0;
        std::size_t n = 0;
        for (std::size_t i = 0; i < pixels.size(); ++i) {
            const double dry = static_cast<double>(luminance(texel(px[0], s.width, pixels[i].x, pixels[i].y))), wet = static_cast<double>(luminance(texel(px[1], s.width, pixels[i].x, pixels[i].y)));
            const double change = std::fabs(wet - dry) / dry;
            if (depth[i] > 0.8) { veiled += change; ++n; }
            if (depth[i] == 0) beside = std::max(beside, change);
        }
        std::printf("    %s, from (%.0f, %.0f): the sky under the raining clouds changes by %.3f (%zu columns), under the dry ones by at most %.4f\n",
                    tier == wk::CloudTier::Layer ? "layer" : "volumetric", static_cast<double>(eye.x), static_cast<double>(eye.z), veiled / static_cast<double>(n), n, beside);
        JAGE_CHECK(veiled / static_cast<double>(n) > 0.08 && beside < 0.01);
        double sum[2] = {0, 0}, ground = 0;
        for (int rains = 0; rains < 2; ++rains)
            for (double right = -48; right <= 48; right += 1) {
                const Pixel at = pixel_towards(s, right, 1.5);
                sum[rains] += static_cast<double>(luminance(texel(px[rains], s.width, at.x, at.y)));
            }
        for (double right = -48; right <= 48; right += 1) {
            const Pixel at = pixel_towards(s, right, -1.0);
            const double dry = static_cast<double>(luminance(texel(px[0], s.width, at.x, at.y)));
            ground = std::max(ground, std::fabs(static_cast<double>(luminance(texel(px[1], s.width, at.x, at.y))) - dry) / dry);
        }
        low[tier == wk::CloudTier::Layer ? 1 : 0] = sum[1] / sum[0];
        std::printf("    1.5 degrees up the rain leaves %.3f of the sky's light, on the planet's ground before it changes at most %.3f\n", sum[1] / sum[0], ground);
        JAGE_CHECK(ground < 0.02);
    }
    // the air before a far veil shines as the sky's does: both tiers show it as pale
    JAGE_CHECK(std::fabs(low[1] - low[0]) < 0.1);
}

// Acceptance: a low sun behind a veil makes it far brighter than the same sun in the camera's back; at noon the veil stands pale before a dark cloud and takes
// from the bright sky.
JAGE_TEST(showers, a_low_sun_behind_a_veil_makes_it_bright_and_a_dark_cloud_lets_it_stand_pale) {
    Rig rig;
    if (!rig.open("weather-showers-light")) return;
    const rn::RenderSettings s = small(256, 144, kShowerSeconds);
    e::World probe;
    const wk::StageEntities stage = shower_scene(rig, probe, {0, 2, 0}, wk::CloudTier::Volumetric, 0.8f);
    const wk::CloudSky sky = shower_moment(probe);
    // the hour of a sun 8 degrees up and the turn that puts it ahead of the camera
    wk::Sky low = *probe.get<wk::Sky>(stage.sky);
    double hour = 18;
    while (hour > 13 && wk::sun_direction(low, hour).y < 0.139f) hour -= 0.05;
    float ahead = 0, best = -2;
    for (int turn = 0; turn < 360; turn += 2) {
        low.sun_azimuth = static_cast<float>(turn);
        const float facing = -wk::sun_direction(low, hour).z;
        if (facing > best) { best = facing; ahead = low.sun_azimuth; }
    }
    JAGE_CHECK(best > 0.98f);
    std::vector<Pixel> pixels;
    for (double up = 3; up <= 21; up += 3)
        for (double right = -44; right <= 44; right += 4) pixels.push_back(pixel_towards(s, right, up));
    // a place under the open sky with veils before the sun and to the sides
    wk::Vec3 eye{0, 2, 0};
    std::vector<double> depth(pixels.size());
    bool found = false;
    for (int k = 0; k < 900 && !found; ++k) {
        eye = {static_cast<float>(k % 30) * 1500.0f - 22500.0f, 2, static_cast<float>(k / 30) * 1500.0f - 22500.0f};
        if (rain_of(sky, static_cast<double>(eye.x), 2, static_cast<double>(eye.z)) > 0) continue;
        std::size_t before_sun = 0, all = 0;
        for (std::size_t i = 0; i < pixels.size(); ++i) {
            depth[i] = showers_depth(sky, eye, pixels[i].dir, 20000, 200);
            all += depth[i] > 0.5 ? 1 : 0;
            before_sun += depth[i] > 0.5 && std::fabs(pixels[i].dir.x) < 0.35f ? 1 : 0;
        }
        found = before_sun >= 8 && all >= 30;
    }
    JAGE_CHECK(found);
    if (!found) return;
    const auto picture = [&](double hours, float azimuth, float rain, std::vector<float>& px) {
        e::World w;
        const wk::StageEntities st = shower_scene(rig, w, eye, wk::CloudTier::Volumetric, rain);
        wk::Sky& sun = *w.get<wk::Sky>(st.sky);
        sun.time_of_day = static_cast<float>(hours);
        sun.sun_azimuth = azimuth;
        return converged(rig, w, s, px) && !px.empty();
    };
    const auto light = [&](const std::vector<float>& px, const Pixel& p) { return static_cast<double>(luminance(texel(px, s.width, p.x, p.y))); };
    // what a white wall's worth of veil sends to the camera, the light through it taken away
    double sent[2] = {0, 0}, through[2] = {0, 0};
    for (int behind = 0; behind < 2; ++behind) {
        std::vector<float> dry, wet;
        const float azimuth = behind == 1 ? ahead : ahead + 180.0f;
        JAGE_CHECK(picture(hour, azimuth, 0, dry) && picture(hour, azimuth, 0.8f, wet));
        if (dry.empty() || wet.empty()) return;
        int n = 0;
        for (std::size_t i = 0; i < pixels.size(); ++i) {
            if (depth[i] <= 0.5 || std::fabs(pixels[i].dir.x) >= 0.35f) continue;
            const double left = std::exp(-depth[i]);
            sent[behind] += (light(wet, pixels[i]) - left * light(dry, pixels[i])) / (1 - left);
            through[behind] += light(dry, pixels[i]);
            ++n;
        }
        sent[behind] /= n;
        through[behind] /= n;
    }
    std::printf("    a sun 8 degrees up: the veil sends %.4f before it (the sky there %.4f), %.4f with the sun behind the camera (%.4f)\n", sent[1], through[1], sent[0], through[0]);
    JAGE_CHECK(sent[1] > 3 * sent[0] && sent[0] > 0);
    std::vector<float> dry, wet;
    JAGE_CHECK(picture(12, ahead, 0, dry) && picture(12, ahead, 0.8f, wet));
    if (dry.empty() || wet.empty()) return;
    std::vector<std::array<double, 2>> seen;  // the light behind a veil, the veil's before it
    for (std::size_t i = 0; i < pixels.size(); ++i)
        if (depth[i] > 0.5) seen.push_back({light(dry, pixels[i]), light(wet, pixels[i])});
    std::sort(seen.begin(), seen.end());
    // the dark undersides are few among the clouds and the haze of the horizon
    const std::size_t undersides = 3, fifth = std::max<std::size_t>(seen.size() / 5, 1);
    JAGE_CHECK(seen.size() > 15);
    if (seen.size() <= 15) return;
    double dark = 0, bright = 0;
    for (std::size_t i = 0; i < undersides; ++i) dark += seen[i][1] / seen[i][0] / static_cast<double>(undersides);
    for (std::size_t i = 0; i < fifth; ++i) bright += seen[seen.size() - 1 - i][1] / seen[seen.size() - 1 - i][0] / static_cast<double>(fifth);
    std::printf("    at noon the veil makes the darkest three places behind it %.3f as bright (from %.4f, %.4f and %.4f), the brightest fifth %.3f (from %.4f)\n", dark, seen[0][0], seen[1][0], seen[2][0], bright, seen.back()[0]);
    JAGE_CHECK(dark > 1.03 && bright < 0.97);
}

// Acceptance: on the way into a shower the light it takes from walls 60, 300 and 1200 m ahead is the one function's at every place: no seam between the
// far veil and the rain round the camera.
JAGE_TEST(showers, a_camera_on_its_way_into_the_veil_meets_no_seam) {
    Rig rig;
    if (!rig.open("weather-showers-seam")) return;
    rn::RenderSettings s = small(192, 108, kShowerSeconds);
    s.rain_drops = s.rain_impacts = false;
    e::World probe;
    (void)shower_scene(rig, probe, {0, 2, 0}, wk::CloudTier::Volumetric, 1);
    const wk::CloudSky sky = shower_moment(probe);
    // a shower with a dry start 1800 m before its heavy middle
    wk::Vec3 heart{0, 2, 0};
    bool found = false;
    for (int k = 0; k < 10000 && !found; ++k) {
        heart = {static_cast<float>(k % 100) * 300.0f - 15000.0f, 2, static_cast<float>(k / 100) * 300.0f - 15000.0f};
        const auto along = [&](double z) { return rain_of(sky, static_cast<double>(heart.x), 2, static_cast<double>(heart.z) + z); };
        found = along(0) > 0.75f && along(-200) > 0.6f && along(1800) == 0 && along(1500) == 0;
    }
    JAGE_CHECK(found);
    if (!found) return;
    const double far[3] = {60, 300, 1200}, right[3] = {-28, 0, 28};
    const Pixel at[3] = {pixel_towards(s, right[0], 1.5), pixel_towards(s, right[1], 1.5), pixel_towards(s, right[2], 1.5)};
    double worst[3] = {0, 0, 0}, before[3] = {0, 0, 0};
    for (int place = 0; place <= 10; ++place) {
        const wk::Vec3 eye{heart.x, 2, heart.z + 1800.0f - 180.0f * static_cast<float>(place)};
        double g[2][2][3];
        for (std::size_t rains = 0; rains < 2; ++rains)
            for (std::size_t glow = 0; glow < 2; ++glow) {
                e::World w;
                (void)shower_scene(rig, w, eye, wk::CloudTier::Volumetric, rains == 0 ? 0.0f : 1.0f);
                for (std::size_t k = 0; k < 3; ++k) {
                    const float d = static_cast<float>(far[k]), x = d * static_cast<float>(std::tan(right[k] * kPi / 180));
                    glowing_wall(rig, w, {eye.x + x, 0, eye.z - d - 1}, {0.3f * d, 0.4f * d, 2}, glow == 0 ? 1.0f : 3.0f, 7000 + 10 * static_cast<std::uint64_t>(k));
                }
                std::vector<float> px;
                JAGE_CHECK(converged(rig, w, s, px));
                if (px.empty()) return;
                for (std::size_t k = 0; k < 3; ++k) g[rains][glow][k] = green(px, s.width, at[k]);
            }
        std::printf("    %4d m on, rain %.2f:", 180 * place, static_cast<double>(rain_of(sky, static_cast<double>(eye.x), 2, static_cast<double>(eye.z))));
        for (std::size_t k = 0; k < 3; ++k) {
            const double kept = (g[1][1][k] - g[1][0][k]) / (g[0][1][k] - g[0][0][k]);
            const double want = std::exp(-showers_depth(sky, eye, at[k].dir, far[k] / -static_cast<double>(at[k].dir.z), 10));
            std::printf("  %.0f m keep %.3f (%.3f)", far[k], kept, want);
            worst[k] = std::max(worst[k], std::fabs(kept - want));
            before[k] = kept;
        }
        std::printf("\n");
    }
    std::printf("    at most %.3f, %.3f and %.3f of the light apart\n", worst[0], worst[1], worst[2]);
    // far off a step is wider than a shower's rim
    JAGE_CHECK(worst[0] < 0.03 && worst[1] < 0.05 && worst[2] < 0.12 && before[0] > before[1] && before[1] > before[2] && before[2] < 0.35);
}

// Acceptance (bug): under a closed deck it rains all over, and the picture of a rain that asks for clouds is that of one that asks for none.
JAGE_TEST(showers, a_closed_deck_rains_as_rain_without_clouds_does) {
    Rig rig;
    if (!rig.open("weather-showers-closed")) return;
    const rn::RenderSettings s = small(192, 108, kShowerSeconds);
    for (const wk::CloudTier tier : {wk::CloudTier::Volumetric, wk::CloudTier::Layer})
        for (const wk::WeatherPreset preset : {wk::WeatherPreset::Rain, wk::WeatherPreset::Storm}) {
            std::vector<float> px[2];
            for (int k = 0; k < 2; ++k) {
                e::World w;
                const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 12, preset, tier);
                w.get<wk::Weather>(st.weather)->rain_source = k == 0 ? wk::RainSource::Everywhere : wk::RainSource::Clouds;
                // the clock stands, so the splashes and the map from above of the world before would stay: a frame without rain drops them
                rn::RenderSettings bare = s;
                bare.rain_drops = bare.rain_impacts = false;
                JAGE_CHECK(draw(rig, w, bare, px[k]) && splashes_stand(rig, [&] { return draw(rig, w, s, px[k]); }));
                JAGE_CHECK(converged(rig, w, s, px[k]));
                if (px[k].empty()) return;
            }
            double most = 0;
            for (std::uint32_t y = 0; y < s.height; ++y)
                for (std::uint32_t x = 0; x < s.width; ++x) {
                    const double all = static_cast<double>(luminance(texel(px[0], s.width, x, y))), clouds = static_cast<double>(luminance(texel(px[1], s.width, x, y)));
                    most = std::max(most, std::fabs(clouds / std::max(all, 1e-6) - 1));
                }
            std::printf("    %s, %s: at most %.4f apart\n", tier == wk::CloudTier::Layer ? "layer" : "volumetric", preset == wk::WeatherPreset::Rain ? "Rain" : "Storm", most);
            JAGE_CHECK(most < 0.01);
        }
}

// Acceptance (bug): the sun's glint in a shower goes by a drop's own share of a pixel, not by the twelve of them the rain is shown with: those stirred a dark wall
// 15 times as much in a gap of the clouds as in the shade and read as sleet.
JAGE_TEST(showers, the_sun_in_a_gap_of_the_clouds_makes_no_sleet_of_a_shower) {
    Rig rig;
    if (!rig.open("weather-showers-sun")) return;
    e::World w;
    const wk::StageEntities st = shower_scene(rig, w, {0, 2, 0}, wk::CloudTier::Volumetric, 0.9f);
    // the turn that puts the noon's sun ahead of the camera
    wk::Sky& noon = *w.get<wk::Sky>(st.sky);
    float ahead = 0, best = -2;
    for (int turn = 0; turn < 360; turn += 2) {
        noon.sun_azimuth = static_cast<float>(turn);
        const float facing = -wk::sun_direction(noon, 12).z;
        if (facing > best) { best = facing; ahead = noon.sun_azimuth; }
    }
    noon.sun_azimuth = ahead;
    const wk::Vec3 sun = wk::sun_direction(noon, 12);
    const wk::CloudSky sky = shower_moment(w);
    const wk::CloudShell shell = wk::cloud_shell(sky, 0, 0, 1);
    // a place in the rain from which, and from 120 m to every side of it, no cloud stands on the way to the sun
    wk::Vec3 eye{0, 2, 0};
    const auto passes = [&](double x, double z) {
        for (double up = static_cast<double>(shell.low); up < static_cast<double>(shell.high); up += 50) {
            const wk::CloudOver over = wk::cloud_over(sky, x + static_cast<double>(sun.x / sun.y) * up, z + static_cast<double>(sun.z / sun.y) * up);
            if (over.cloud && up >= static_cast<double>(over.base) && up <= static_cast<double>(over.top)) return false;
        }
        return true;
    };
    bool found = false;
    for (int k = 0; k < 40000 && !found; ++k) {
        eye = {static_cast<float>(k % 200) * 150.0f - 15000.0f, 2, static_cast<float>(k / 200) * 150.0f - 15000.0f};
        const double x = static_cast<double>(eye.x), z = static_cast<double>(eye.z);
        found = true;
        for (int i = 0; i < 9 && found; ++i) found = rain_of(sky, x + 50.0 * (i % 3 - 1), 2, z - 50.0 * (i / 3)) > 0.6f;
        found = found && passes(x, z) && passes(x - 120, z) && passes(x + 120, z) && passes(x, z - 120) && passes(x, z + 120);
    }
    JAGE_CHECK(found);
    if (!found) return;
    w.get<Transform>(st.camera)->position = eye;
    w.get<Transform>(st.camera)->rotation = {static_cast<float>(std::sin(12 * kPi / 360)), 0, 0, static_cast<float>(std::cos(12 * kPi / 360))};
    // a dark wall over the whole picture that keeps no sun off the drops
    const e::Entity wall = dark_wall(w);
    w.get<rn::MeshRenderer>(wall)->shadow_casting_mode = rn::ShadowCastingMode::Off;
    w.get<Transform>(wall)->position = {eye.x, 0, eye.z - 16};
    rn::RenderSettings s = small(1280, 720, kShowerSeconds);
    s.rain_impacts = false;
    double stir[2] = {0, 0};  // in the shade and in the sun
    for (int lit = 0; lit < 2; ++lit) {
        w.get<wk::Weather>(st.weather)->sun_light_scale = static_cast<float>(lit);
        std::vector<float> dry, wet;
        s.rain_drops = false;
        JAGE_CHECK(still(rig, w, s, dry));
        s.rain_drops = true;
        JAGE_CHECK(still(rig, w, s, wet));
        if (dry.size() != wet.size() || dry.empty()) return;
        for (std::size_t i = 0; i + 3 < wet.size(); i += 4) {
            const double change = static_cast<double>(luminance(&wet[i]) - luminance(&dry[i]));
            stir[lit] += change * change;
        }
        stir[lit] = std::sqrt(stir[lit] / (static_cast<double>(s.width) * s.height));
    }
    std::printf("    from (%.0f, %.0f), the sun %.0f degrees up: the rain stirs a dark wall by %.5f in the shade and by %.5f in the sun, %.2f times\n", static_cast<double>(eye.x), static_cast<double>(eye.z), std::asin(static_cast<double>(sun.y)) * 180 / kPi, stir[0], stir[1], stir[1] / stir[0]);
    JAGE_CHECK(stir[0] > 0 && stir[1] < 4 * stir[0]);
}

// Acceptance (bug): with the sky drawn from its map a shower takes from the sky what stands of it before the sky, not what the haze round the camera would, and
// the map a camera baked under a shower holds nothing of it once the camera is out: the picture there is the one after a dry sky at the same place.
JAGE_TEST(showers, the_sky_map_holds_no_shower) {
    Rig rig, dry_before;
    if (!rig.open("weather-showers-map") || !dry_before.open("weather-showers-map-dry")) return;
    rn::RenderSettings s = small(256, 144, kShowerSeconds);
    s.water_weather_tier = rn::WaterWeatherTier::Low;
    s.rain_drops = s.rain_impacts = false;
    e::World probe;
    (void)shower_scene(rig, probe, {0, 2, 0}, wk::CloudTier::Layer, 1);
    const wk::CloudSky sky = shower_moment(probe);
    std::vector<Pixel> pixels;
    for (double up = 4; up <= 28; up += 4)
        for (double right = -44; right <= 44; right += 4) pixels.push_back(pixel_towards(s, right, up));
    // under a shower's rim, with a dry way out ahead; and a place without a shower in reach
    wk::Vec3 eye{0, 2, 0}, out{0, 2, 0};
    std::vector<double> depth(pixels.size());
    bool found = false, dry_found = false;
    for (int k = 0; k < 40000 && !(found && dry_found); ++k) {
        const wk::Vec3 p{static_cast<float>(k % 200) * 150.0f - 15000.0f, 2, static_cast<float>(k / 200) * 150.0f - 15000.0f};
        const float here = rain_of(sky, static_cast<double>(p.x), 2, static_cast<double>(p.z));
        if (!dry_found && most_rain_about(sky, p, 1500) == 0) { out = p; dry_found = true; }
        if (found || here < 0.4f || rain_of(sky, static_cast<double>(p.x), 2, static_cast<double>(p.z) - 400) > 0) continue;
        std::size_t open = 0;
        for (std::size_t i = 0; i < pixels.size(); ++i) {
            depth[i] = showers_depth(sky, p, pixels[i].dir, 30000, 50);
            open += depth[i] < 0.12 ? 1 : 0;
        }
        if (open >= 12) { eye = p; found = true; }
    }
    JAGE_CHECK(found && dry_found);
    if (!found || !dry_found) return;
    std::vector<float> dry, wet, left, never;
    const auto picture = [&](Rig& on, wk::Vec3 at, float rain, std::vector<float>& px) {
        e::World w;
        (void)shower_scene(on, w, at, wk::CloudTier::Layer, rain);
        return still(on, w, s, px) && !px.empty();
    };
    JAGE_CHECK(picture(dry_before, eye, 0, dry) && picture(rig, eye, 1, wet) && picture(rig, out, 1, left) && picture(dry_before, out, 1, never));
    if (dry.empty() || wet.empty() || left.size() != never.size() || left.empty()) return;
    double change = 0, haze = 0, stays = 0;
    std::size_t n = 0;
    const double at_camera = static_cast<double>(rain_of(sky, static_cast<double>(eye.x), 2, static_cast<double>(eye.z)));
    for (std::size_t i = 0; i < pixels.size(); ++i) {
        if (depth[i] >= 0.12) continue;
        const float *a = texel(dry, s.width, pixels[i].x, pixels[i].y), *b = texel(wet, s.width, pixels[i].x, pixels[i].y);
        for (int c = 0; c < 3; ++c) change += std::fabs(static_cast<double>(b[c]) / static_cast<double>(a[c]) - 1) / 3;
        ++n;
    }
    for (std::size_t i = 0; i < left.size(); ++i) stays = std::max(stays, std::fabs(static_cast<double>(left[i] - never[i])) / std::max(static_cast<double>(never[i]), 1e-3));
    haze = 1 - std::exp(-wk::rain_extinction(at_camera) * 1200);
    std::printf("    rain %.2f at the camera: %zu sky pixels past the shower change by %.3f (the haze would take %.3f of them); out of it the picture is %.4f from the one after a dry sky\n", at_camera, n,
                change / static_cast<double>(n), haze, stays);
    // what of a shower's rim stands on the way takes up to 0.12, half a step's softness as much again; the haze would take far more
    JAGE_CHECK(change / static_cast<double>(n) < 0.25 * haze && stays < 0.002);
}

// Acceptance: drops fall round a camera under a shower and none round one beside it; the wet ground in the picture lies where the CPU says the showers passed.
JAGE_TEST(showers, the_drops_and_the_wet_ground_lie_under_the_clouds_that_rain) {
    Rig rig;
    if (!rig.open("weather-showers-ground")) return;
    rn::RenderSettings s = small(192, 108, kShowerSeconds);
    s.rain_impacts = s.overhead_map = false;
    e::World probe;
    (void)shower_scene(rig, probe, {0, 2, 0}, wk::CloudTier::Layer, 1);
    const wk::CloudSky sky = shower_moment(probe);
    wk::Vec3 wet_at{0, 2, 0}, dry_at{0, 2, 0};
    bool wet = false, dry = false;
    for (int k = 0; k < 10000 && !(wet && dry); ++k) {
        const wk::Vec3 p{static_cast<float>(k % 100) * 300.0f - 15000.0f, 2, static_cast<float>(k / 100) * 300.0f - 15000.0f};
        float least = 1, most = 0;
        for (int i = 0; i < 9; ++i) {
            const float r = rain_of(sky, static_cast<double>(p.x) + 200.0 * (i % 3 - 1), 2, static_cast<double>(p.z) + 200.0 * (i / 3 - 1));
            least = std::min(least, r);
            most = std::max(most, r);
        }
        if (!wet && least > 0.5f) { wet_at = p; wet = true; }
        if (!dry && most == 0) { dry_at = p; dry = true; }
    }
    JAGE_CHECK(wet && dry);
    if (!wet || !dry) return;
    std::vector<float> px;
    for (const bool under : {true, false}) {
        e::World w;
        (void)shower_scene(rig, w, under ? wet_at : dry_at, wk::CloudTier::Layer, 1);
        JAGE_CHECK(still(rig, w, s, px));
        const wk::RenderStats stats = wk::render_stats(*rig.rnd);
        std::printf("    %s: %u drops\n", under ? "under a shower" : "beside it", stats.rain_streaks);
        JAGE_CHECK(under ? stats.rain && stats.rain_streaks > 10000 : !stats.rain && stats.rain_streaks == 0);
    }
    // the ground from 500 m up, where a shower's trail ends in the picture; the third time the showers ended there 40 s ago, under a wind that has turned
    s.rain_drops = false;
    for (const int form : {0, 1, 2}) {
        const bool land = form == 1, ended = form == 2;
        e::World w;
        const wk::StageEntities st = shower_scene(rig, w, {0, 500, 0}, wk::CloudTier::Layer, 1);
        w.get<Transform>(st.camera)->rotation = {-0.70710678f, 0, 0, 0.70710678f};
        const e::Entity plate = w.create<Transform, rn::MeshRenderer>(), ground = w.create<wk::Wetness>();
        *w.get<rn::MeshRenderer>(plate) = stage_block(w);
        w.get<Transform>(plate)->scale = {3000, 1, 3000};
        const double tan_y = std::tan(35.0 * kPi / 180.0), tan_x = tan_y * s.width / s.height;
        const auto seen_at = [&](wk::Vec3 eye, std::uint32_t x, std::uint32_t y) {
            return std::array<double, 2>{static_cast<double>(eye.x) + ((x + 0.5) / s.width * 2 - 1) * tan_x * 499, static_cast<double>(eye.z) - (1 - (y + 0.5) / s.height * 2) * tan_y * 499};
        };
        if (land) wk::set_cloud_ground(w, two_ridges());
        const wk::CloudSky level = shower_moment(probe);
        const wk::CloudMoment held = wk::cloud_moment(w, 40000, 1000);
        const wk::CloudSky there = held.sky();
        JAGE_CHECK((there.ground != nullptr) == land);
        wk::Wetness& we = *w.get<wk::Wetness>(ground);
        wk::Wetness between{.level = 1, .water = 0, .level_gap = 1, .puddles = 0};
        if (ended) {
            const std::array<double, 2> plan = wk::rain_plan(there.drift, there.weather);
            between.shower_rain = 1;
            between.shower_coverage = 0.5f;
            between.shower_wind = {0, 9};
            between.shower_at = {static_cast<float>(plan[0]) + 320.0f, static_cast<float>(plan[1])};
        }
        we = between;
        wk::Vec3 eye{0, 500, 0};
        wk::RainTrail trail = wk::trail_of(between, there, 0);
        JAGE_CHECK(ended ? std::fabs(trail.aside[0] - 320) < 0.1f && trail.wind[0] == 0 && trail.wind[1] == 9 : trail.aside[0] == 0);
        // over level country the first place with both; between the ridges the one of them where the ridges change most
        bool found = false;
        wk::Vec3 best = eye;
        double most_moved = 0;
        const int across = land ? 80 : 50;
        for (int k = 0; k < across * across && (land || !found); ++k) {
            const float apart = land ? 150.0f : 600.0f;
            eye = {static_cast<float>(k % across - across / 2) * apart, 500, static_cast<float>(k / across - across / 2) * apart};
            if (k == 0) {
                w.get<Transform>(st.camera)->position = eye;
                JAGE_CHECK(draw(rig, w, s, px));
                const rn::RainShowers& shown = rig.rnd->frame_override().showers;
                trail.rates.soaks[0] = shown.soaks;
                trail.rates.dries[0] = shown.dries;
                JAGE_CHECK(shown.soaks > 0 && shown.dries > 0);
            }
            int low = 0, high = 0;
            double moved = 0;
            for (std::uint32_t y = 6; y < s.height; y += 24)
                for (std::uint32_t x = 8; x < s.width; x += 24) {
                    const std::array<double, 2> p = seen_at(eye, x, y);
                    const float left = wk::rain_trail(there, trail, p[0], 1, p[1])[0];
                    low += left < 0.1f ? 1 : 0;
                    high += left > 0.9f ? 1 : 0;
                    if (land) moved += static_cast<double>(std::fabs(left - wk::rain_trail(level, trail, p[0], 1, p[1])[0]));
                }
            if (low < (land ? 3 : 6) || high < (land ? 3 : 6) || (land && moved <= most_moved)) continue;
            found = true;
            most_moved = moved;
            best = eye;
        }
        JAGE_CHECK(found);
        if (!found) return;
        eye = best;
        w.get<Transform>(st.camera)->position = eye;
        w.get<Transform>(plate)->position = {eye.x, 0.5f, eye.z};
        std::vector<float> bare, whole, trails;
        we = {.level = 0, .water = 0, .puddles = 0};
        JAGE_CHECK(still(rig, w, s, bare));
        we = {.level = 1, .water = 0, .puddles = 0};
        JAGE_CHECK(still(rig, w, s, whole));
        we = between;
        JAGE_CHECK(still(rig, w, s, trails));
        if (bare.empty() || whole.size() != bare.size() || trails.size() != bare.size()) return;
        double low = 0, high = 0;
        std::size_t lows = 0, highs = 0, wrong = 0;
        double off = 0, off_level = 0;  // how far the picture is from the CPU's film, and from the one without the ridges
        for (std::uint32_t y = 0; y < s.height; y += 3)
            for (std::uint32_t x = 0; x < s.width; x += 3) {
                const double a = static_cast<double>(luminance(texel(bare, s.width, x, y))), b = static_cast<double>(luminance(texel(whole, s.width, x, y))), c = static_cast<double>(luminance(texel(trails, s.width, x, y)));
                const std::array<double, 2> p = seen_at(eye, x, y);
                const float left = wk::rain_trail(there, trail, p[0], 1, p[1])[0];
                const double wetted = (a - c) / (a - b);
                off += std::fabs(wetted - static_cast<double>(left)) * 9 / (s.width * s.height);
                if (land) off_level += std::fabs(wetted - static_cast<double>(wk::rain_trail(level, trail, p[0], 1, p[1])[0])) * 9 / (s.width * s.height);
                if (left < 0.1f) { low += wetted; ++lows; wrong += wetted > 0.4 ? 1 : 0; }
                if (left > 0.9f) { high += wetted; ++highs; wrong += wetted < 0.6 ? 1 : 0; }
            }
        std::printf("    the ground from 500 m%s: %.3f of the film where the CPU leaves less than 0.1 (%zu pixels), %.3f where it leaves more than 0.9 (%zu), %zu pixels on the wrong side; %.3f off it in the mean, %.3f off the one without ridges\n",
                    land ? " under a sky between ridges" : ended ? " after the showers" : "", low / static_cast<double>(lows), lows, high / static_cast<double>(highs), highs, wrong, off, off_level);
        JAGE_CHECK(low / static_cast<double>(lows) < 0.2 && high / static_cast<double>(highs) > 0.8 && (land ? wrong * 50 < lows + highs && off_level > 0.15 && off < 0.5 * off_level : wrong == 0));
    }
}

// Acceptance: rain asked for under a cover without a cloud that could give it falls, and one warning names the cover and the way out.
JAGE_TEST(showers, rain_under_a_cover_too_thin_falls_and_says_so) {
    Rig rig;
    if (!rig.open("weather-showers-thin")) return;
    rn::RenderSettings s = small(64, 36, kShowerSeconds);
    s.rain_impacts = false;
    struct Heard { int count = 0; std::string text; } heard;
    void* user = nullptr;
    const jage::core::DiagnosticSink sink = jage::core::diagnostic_sink(&user);
    jage::core::replace_diagnostic_sink([](const jage::core::Diagnostic& d, void* to) {
        if (std::string_view(d.message).find("asks for rain under a cover") == std::string_view::npos) return;
        ++static_cast<Heard*>(to)->count;
        static_cast<Heard*>(to)->text = d.message;
    }, &heard);
    e::World w;
    const wk::StageEntities st = shower_scene(rig, w, {0, 2, 0}, wk::CloudTier::Layer, 0.8f);
    w.get<wk::Weather>(st.weather)->cloud_coverage = 0.1f;
    std::vector<float> px;
    const bool drawn = still(rig, w, s, px) && still(rig, w, s, px);
    const wk::RenderStats stats = wk::render_stats(*rig.rnd);
    jage::core::replace_diagnostic_sink(sink, user);
    std::printf("    %d warning: %s\n", heard.count, heard.text.c_str());
    JAGE_CHECK(drawn && stats.rain && stats.rain_streaks > 1000);
    JAGE_CHECK(heard.count == 1 && heard.text.find("10 percent") != std::string::npos && heard.text.find("rain_source") != std::string::npos);
}

// Acceptance (manual 38, "Weather zones"): in both tiers an overcast zone over a clear world draws clouds over its footprint, and the
// sky beside it keeps the clear world's bits (the march's 2D early-out reads the zone's cover).
JAGE_TEST(zone_clouds, the_cloud_cover_follows_the_zones) {
    Rig rig;
    if (!rig.open("weather-zone-clouds-test")) return;
    rn::RenderSettings s = small(128, 72, 40);
    s.light_shafts = false;  // the zone's clouds shade the air beside their footprint
    for (const wk::CloudTier tier : {wk::CloudTier::Layer, wk::CloudTier::Volumetric}) {
        std::vector<float> px[2];
        bool volumetric = false;
        for (int zone = 0; zone < 2; ++zone) {
            e::World w;
            const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 10, wk::WeatherPreset::Custom, tier);
            wk::Weather& we = *w.get<wk::Weather>(st.weather);
            we.cloud_coverage = 0;
            we.cirrus = 0;
            if (zone == 1) {
                // the footprint from 50 m right of the camera, 12 km across and ahead
                wk::WeatherZone& z = *w.get<wk::WeatherZone>(zone_box(w, {6050, 1500, -6000}, {12000, 4000, 12000}, 200, we));
                z.cloud_coverage = 0.9f;
                z.cloud_density = 0.8f;
            }
            JAGE_CHECK(converged(rig, w, s, px[zone]));
            if (zone == 1) volumetric = wk::render_stats(*rig.rnd).volumetric_clouds;
        }
        if (px[0].empty() || px[1].empty()) return;
        const std::uint32_t rows = s.height / 4, half = s.width / 2;
        const double right = changed_in(px[0], px[1], s.width, half, s.width, 0, rows, 0.02f);
        const bool left = same_in(px[0], px[1], s.width, 0, half - 4, 0, rows);
        std::printf("%s: the sky over the zone %.3f changed, outside it the same bits: %s\n", tier == wk::CloudTier::Layer ? "layer" : "volumetric", right, left ? "yes" : "no");
        JAGE_CHECK(right > 0.3 && left);
        if (tier == wk::CloudTier::Volumetric) JAGE_CHECK(volumetric);
    }
}

// Bug: the sun under a zone's clouds reads the footprint weight the clouds' march reads, so a camera above a short overcast box (outside
// the box, under its clouds) has the overcast's sun light and shadow strength; beside the footprint the clear world's.
JAGE_TEST(zone_sun, the_sun_under_a_zones_clouds_follows_its_footprint) {
    Rig rig;
    if (!rig.open("weather-zone-sun-test")) return;
    const rn::RenderSettings s = small(64, 36, 3);
    const auto light = [&](bool zone, float x, float& intensity, float& shadow) {
        e::World w;
        const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 12, wk::WeatherPreset::Custom, wk::CloudTier::Layer);
        wk::Weather& we = *w.get<wk::Weather>(st.weather);
        we.cloud_coverage = 0;
        we.cirrus = 0;
        w.get<Transform>(st.camera)->position = {x, 100, 0};
        if (zone) {
            // 20 m tall with a 5 m blend (its footprint weight 1 inside), the camera 80 m above its top
            wk::WeatherZone& z = *w.get<wk::WeatherZone>(zone_box(w, {0, 10, 0}, {400, 20, 400}, 5, we));
            z.cloud_coverage = 0.9f;
            z.cloud_density = 0.8f;
        }
        std::vector<float> px;
        if (!still(rig, w, s, px) || rig.rnd->lights().size() != 1) return false;
        intensity = rig.rnd->lights().front().light.intensity;
        shadow = rig.rnd->lights().front().light.shadow_strength;
        return true;
    };
    float clear = 0, clear_shadow = 0, above = 0, above_shadow = 0, beside = 0, beside_shadow = 0;
    JAGE_CHECK(light(false, 0, clear, clear_shadow) && light(true, 0, above, above_shadow) && light(true, 400, beside, beside_shadow));
    if (clear <= 0) return;
    // the overcast's share: 1 - 0.9 * (0.25 + 0.65 * 0.8)
    const float want = 1.0f - 0.9f * (0.25f + 0.65f * 0.8f);
    std::printf("above the box: the sun %.4f of the clear world's, shadow strength %.4f (the overcast's %.4f); beside it %.4f, %.4f\n", static_cast<double>(above / clear),
                static_cast<double>(above_shadow), static_cast<double>(want), static_cast<double>(beside / clear), static_cast<double>(beside_shadow));
    JAGE_CHECK(std::fabs(above / clear - want) < 1e-4f && std::fabs(above_shadow - want) < 1e-4f);
    JAGE_CHECK(beside == clear && beside_shadow == clear_shadow && clear_shadow == 1.0f);
}

// Weather and WeatherZone sun_light_scale scale directional sun and volumetric clouds without rekeying the sky table or IBL bake.
JAGE_TEST(zone_sun, sun_light_scale_scales_ground_sun_and_clouds_without_rekeying_sky_or_bake) {
    Rig rig;
    if (!rig.open("weather-sun-light-scale-test")) return;
    const rn::RenderSettings s = small(64, 36, 3);
    e::World w;
    const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 12, wk::WeatherPreset::Custom, wk::CloudTier::Layer);
    wk::Weather& we = *w.get<wk::Weather>(st.weather);
    we.cloud_coverage = 0;
    we.cirrus = 0;
    w.get<Transform>(st.camera)->position = {0, 2, 0};
    w.get<Transform>(st.camera)->rotation = jage::schema::Quat{0.70710678f, 0, 0, 0.70710678f};

    std::vector<float> sky_one, sky_scaled;
    JAGE_CHECK(still(rig, w, s, sky_one) && rig.rnd->lights().size() == 1);
    const float base_intensity = rig.rnd->lights().front().light.intensity;
    const float base_shadow = rig.rnd->lights().front().light.shadow_strength;
    const wk::RenderStats st0 = wk::render_stats(*rig.rnd);
    const std::uint32_t builds0 = st0.table_builds + st0.gpu_table_builds;
    if (base_intensity <= 0) return;

    // World sun_light_scale = 0.30: ground sun scales by 0.30, shadow strength, sky_key, table builds, IBL bake count and drawn sky stay unchanged.
    we.sun_light_scale = 0.30f;
    JAGE_CHECK(draw(rig, w, s, sky_scaled) && rig.rnd->lights().size() == 1);
    const float scaled_intensity = rig.rnd->lights().front().light.intensity;
    const float scaled_shadow = rig.rnd->lights().front().light.shadow_strength;
    const wk::RenderStats st1 = wk::render_stats(*rig.rnd);
    const std::uint32_t builds1 = st1.table_builds + st1.gpu_table_builds;
    const bool baked_on_scale = rig.rnd->stats().environment_baked;
    std::printf("    world sun_light_scale=0.30: ratio=%.5f shadow=%.4f/%.4f sky_key_eq=%d new_builds=%u baked=%d sky_bits_eq=%d\n",
                static_cast<double>(scaled_intensity / base_intensity), static_cast<double>(scaled_shadow), static_cast<double>(base_shadow),
                st1.sky_key == st0.sky_key ? 1 : 0, builds1 - builds0, baked_on_scale ? 1 : 0,
                std::memcmp(sky_one.data(), sky_scaled.data(), sky_one.size() * sizeof(float)) == 0 ? 1 : 0);
    JAGE_CHECK(std::fabs(scaled_intensity / base_intensity - 0.30f) < 1e-4f);
    JAGE_CHECK(scaled_shadow == base_shadow);
    JAGE_CHECK(st1.sky_key == st0.sky_key && builds1 == builds0 && !baked_on_scale);
    JAGE_CHECK(std::memcmp(sky_one.data(), sky_scaled.data(), sky_one.size() * sizeof(float)) == 0);

    // Sphere WeatherZone of radius 120 m and blend 60 m at (0, 0, 0) with sun_light_scale = 0.30: blends outside -> mid -> inside with zero re-bakes.
    we.sun_light_scale = 1.0f;
    const e::Entity ze = w.create<Transform, wk::WeatherZone>();
    w.get<Transform>(ze)->position = {0, 0, 0};
    wk::WeatherZone& z = *w.get<wk::WeatherZone>(ze);
    z.shape = wk::ZoneShape::Sphere;
    z.radius = 120;
    z.blend = 60;
    z.preset = wk::WeatherPreset::Custom;
    z.cloud_coverage = 0;
    z.cirrus = 0;
    z.fog_density = we.fog_density;
    z.sun_light_scale = 0.30f;

    auto sample_at = [&](float x, float& out_ratio, float& out_shadow, bool& out_baked) -> bool {
        w.get<Transform>(st.camera)->position = {x, 2, 0};
        std::vector<float> px;
        if (!draw(rig, w, s, px) || rig.rnd->lights().size() != 1) return false;
        out_ratio = rig.rnd->lights().front().light.intensity / base_intensity;
        out_shadow = rig.rnd->lights().front().light.shadow_strength;
        out_baked = rig.rnd->stats().environment_baked;
        return true;
    };
    float r_out = 0, r_mid = 0, r_in = 0, r_ctr = 0, s_out = 0, s_mid = 0, s_in = 0, s_ctr = 0;
    bool b_out = false, b_mid = false, b_in = false, b_ctr = false;
    JAGE_CHECK(sample_at(150, r_out, s_out, b_out) && sample_at(90, r_mid, s_mid, b_mid) &&
               sample_at(55, r_in, s_in, b_in) && sample_at(0, r_ctr, s_ctr, b_ctr));
    const wk::RenderStats st2 = wk::render_stats(*rig.rnd);
    std::printf("    zone sun_light_scale: out=%.4f mid=%.4f in=%.4f ctr=%.4f sky_key_eq=%d new_builds=%u bakes=%d\n",
                static_cast<double>(r_out), static_cast<double>(r_mid), static_cast<double>(r_in), static_cast<double>(r_ctr),
                st2.sky_key == st0.sky_key ? 1 : 0, (st2.table_builds + st2.gpu_table_builds) - builds0,
                (b_out || b_mid || b_in || b_ctr) ? 1 : 0);
    JAGE_CHECK(r_out == 1.0f);
    JAGE_CHECK(r_mid > 0.60f && r_mid < 0.70f);
    JAGE_CHECK(std::fabs(r_in - 0.30f) < 1e-4f && std::fabs(r_ctr - 0.30f) < 1e-4f);
    JAGE_CHECK(s_out == base_shadow && s_mid == base_shadow && s_in == base_shadow && s_ctr == base_shadow);
    JAGE_CHECK(st2.sky_key == st0.sky_key && (st2.table_builds + st2.gpu_table_builds) == builds0 && !b_out && !b_mid && !b_in && !b_ctr);

    // >16 overlapping zones at the camera: camera sun_light_scale evaluates against all zones before the 16-zone GPU slice.
    {
        e::World w19;
        const wk::StageEntities st19 = wk::build_stage(*rig.rnd, w19, 12, wk::WeatherPreset::Custom, wk::CloudTier::Layer);
        wk::Weather& we19 = *w19.get<wk::Weather>(st19.weather);
        we19.cloud_coverage = 0; we19.cirrus = 0; we19.sun_light_scale = 1.0f;
        w19.get<Transform>(st19.camera)->position = {0, 2, 0};
        w19.get<Transform>(st19.camera)->rotation = jage::schema::Quat{0.70710678f, 0, 0, 0.70710678f};
        for (int i = 0; i < 18; ++i) {
            const e::Entity e = w19.create<Transform, wk::WeatherZone>();
            w19.get<Transform>(e)->position = {0, 0, 0};
            wk::WeatherZone& zi = *w19.get<wk::WeatherZone>(e);
            zi.shape = wk::ZoneShape::Sphere; zi.radius = 500; zi.blend = 10; zi.priority = 1;
            zi.preset = wk::WeatherPreset::Custom; zi.cloud_coverage = 0; zi.cirrus = 0; zi.sun_light_scale = 1.0f;
        }
        const e::Entity hi = w19.create<Transform, wk::WeatherZone>();
        w19.get<Transform>(hi)->position = {0, 0, 0};
        wk::WeatherZone& zhi = *w19.get<wk::WeatherZone>(hi);
        zhi.shape = wk::ZoneShape::Sphere; zhi.radius = 100; zhi.blend = 10; zhi.priority = 10;
        zhi.preset = wk::WeatherPreset::Custom; zhi.cloud_coverage = 0; zhi.cirrus = 0; zhi.sun_light_scale = 0.25f;
        std::vector<float> px19;
        JAGE_CHECK(draw(rig, w19, s, px19) && rig.rnd->lights().size() == 1);
        const float ratio19 = rig.rnd->lights().front().light.intensity / base_intensity;
        const wk::RenderStats st19r = wk::render_stats(*rig.rnd);
        std::printf("    >16 overlapping zones (%u total): ratio=%.4f\n", st19r.weather_zones_total, static_cast<double>(ratio19));
        JAGE_CHECK(st19r.weather_zones_total == 19u && std::fabs(ratio19 - 0.25f) < 1e-4f);
    }

    // Volumetric clouds' lit side dims with sun_light_scale while clear sky pixels keep their bits.
    {
        e::World cw;
        const wk::StageEntities cst = wk::build_stage(*rig.rnd, cw, 12, wk::WeatherPreset::Custom, wk::CloudTier::Volumetric);
        wk::Weather& cwe = *cw.get<wk::Weather>(cst.weather);
        cwe.cloud_coverage = 0.55f;
        cwe.cloud_density = 0.6f;
        cwe.cirrus = 0;
        cw.get<Transform>(cst.camera)->position = {0, 2, 0};
        cw.get<Transform>(cst.camera)->rotation = jage::schema::Quat{0.70710678f, 0, 0, 0.70710678f};
        cw.get<rn::Camera>(cst.camera)->clear_flags = rn::CameraClearFlags::SolidColor;
        cw.get<rn::Camera>(cst.camera)->clear_color = {0, 0, 0, 1};
        wk::set_cloud_debug(*rig.rnd, wk::CloudDebug::OwnLight);
        std::vector<float> c_one, c_dim;
        cwe.sun_light_scale = 1.0f;
        const bool ok1 = converged(rig, cw, s, c_one, 4);
        cwe.sun_light_scale = 0.30f;
        const bool ok2 = converged(rig, cw, s, c_dim, 4);
        wk::set_cloud_debug(*rig.rnd, wk::CloudDebug::Off);
        JAGE_CHECK(ok1 && ok2 && c_one.size() == c_dim.size());
        double sum1 = 0, sum2 = 0;
        std::size_t ncloud = 0, nclear = 0, nclear_same = 0;
        for (std::size_t i = 0; i < c_one.size(); i += 4) {
            const float l1 = luminance(&c_one[i]), l2 = luminance(&c_dim[i]);
            if (l1 == 0.0f) { ++nclear; if (std::memcmp(&c_one[i], &c_dim[i], 16) == 0) ++nclear_same; continue; }
            if (l1 > 0.05f) { sum1 += static_cast<double>(l1); sum2 += static_cast<double>(l2); ++ncloud; }
        }
        std::printf("    volumetric cloud own light: %zu cloud pixels ratio=%.4f; %zu/%zu clear pixels unchanged\n", ncloud, sum1 > 0 ? sum2 / sum1 : 0.0, nclear_same, nclear);
        JAGE_CHECK(ncloud > 20 && sum1 > 0 && sum2 < sum1 * 0.85 && sum2 > sum1 * 0.25 && nclear_same == nclear);
    }
}

// Bug: inside a zone of less fog its values override the world's for the sky too: in a storm's fog with a clear zone around the camera,
// the horizon sky above a black wall at the zone's far face keeps of its haze over the zenith the share the wall keeps of its in-scatter.
JAGE_TEST(zone_sky, a_zone_of_less_fog_thins_the_sky_as_it_thins_the_opaques) {
    Rig rig;
    if (!rig.open("weather-zone-sky-test")) return;
    const rn::RenderSettings s = small(128, 72, 3);
    const auto scene = [&](e::World& w, bool zone, bool up) {
        const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 12, wk::WeatherPreset::Custom, wk::CloudTier::Layer);
        wk::Weather& we = *w.get<wk::Weather>(st.weather);
        we.cloud_coverage = 0;
        we.cirrus = 0;
        we.rain = 0;
        we.fog_density = 0.003f;
        w.get<Transform>(st.camera)->position = {0, 2, 2000};
        w.get<Transform>(st.camera)->rotation = up ? jage::schema::Quat{0.70710678f, 0, 0, 0.70710678f} : jage::schema::Quat{0, 0, 0, 1};
        // a black wall whose face stands where the clear zone around the camera ends, 1 km ahead
        glowing_wall(rig, w, {0, 20, 999}, {1600, 40, 2}, 0, 7100);
        if (zone) w.get<wk::WeatherZone>(zone_box(w, {0, 0, 2000}, {4000, 4000, 2000}, 20, we))->fog_density = 0.00015f;
    };
    std::vector<float> px[2], zenith;
    for (int zone = 0; zone < 2; ++zone) {
        e::World w;
        scene(w, zone == 1, false);
        JAGE_CHECK(still(rig, w, s, px[zone]));
        if (px[zone].empty()) return;
    }
    e::World look_up;
    scene(look_up, true, true);
    JAGE_CHECK(still(rig, look_up, s, zenith));
    if (zenith.empty()) return;
    const Pixel wall = pixel_towards(s, 0, 1), sky = pixel_towards(s, 0, 2.6);
    const double z = static_cast<double>(texel(zenith, s.width, s.width / 2, s.height / 2)[1]);
    const double wall_keep = green(px[1], s.width, wall) / green(px[0], s.width, wall);
    const double sky_keep = (green(px[1], s.width, sky) - z) / (green(px[0], s.width, sky) - z);
    std::printf("thick haze, clear zone: the black wall keeps %.4f of its in-scatter, the sky beside it %.4f of its haze over the zenith (sky %.5f against %.5f, zenith %.5f)\n",
                wall_keep, sky_keep, green(px[1], s.width, sky), green(px[0], s.width, sky), z);
    JAGE_CHECK(wall_keep > 0.05 && wall_keep < 0.5);
    JAGE_CHECK(std::fabs(sky_keep - wall_keep) < 0.02);
}

namespace {
std::uint32_t g_zone_warnings = 0;
void count_zone_warnings(const jage::core::Diagnostic& d, void*) {
    if (d.severity == jage::core::Severity::Warning && d.subsystem == "weather" && d.message.find("reach the view") != std::string_view::npos) ++g_zone_warnings;
}
}  // namespace

// Bug: the picture reads every zone the view reaches, not the eight nearest: a bank behind eight nearer zones hides the wall as the CPU's
// integral says; past the GPU's records the nearest draw, RenderStats counts them all and the world says so once.
JAGE_TEST(zone_limit, a_far_bank_past_eight_nearer_zones_draws) {
    Rig rig;
    if (!rig.open("weather-zone-limit-test")) return;
    jage::core::set_diagnostic_sink(&count_zone_warnings, nullptr);
    const rn::RenderSettings s = small(128, 72, 3);
    constexpr std::uint64_t kStep = 3000;
    const wk::Vec3 eye{0, 2, 2000};
    // the fog bank of fog_bank 100 to 200 m out on the left, and `near` zones of the world's own weather 20 to 60 m behind the camera
    const auto scene = [&](e::World& w, float glow, bool bank, int near) {
        const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 12, wk::WeatherPreset::Clear, wk::CloudTier::Layer);
        wk::Weather& we = *w.get<wk::Weather>(st.weather);
        we.preset = wk::WeatherPreset::Custom;
        we.cloud_coverage = 0;
        we.cirrus = 0;
        we.fog_density = 0.0002f;
        w.get<Transform>(st.camera)->position = eye;
        w.get<Transform>(st.camera)->rotation = {0, 0, 0, 1};
        glowing_wall(rig, w, {0, 20, 1699}, {1600, 40, 2}, glow, 7300);
        for (int i = 0; i < near; ++i) (void)zone_box(w, {static_cast<float>(i % 4) * 15.0f - 22.5f, 2, 2030.0f + static_cast<float>(i / 4) * 12.0f}, {10, 10, 10}, 2, we);
        if (bank) w.get<wk::WeatherZone>(zone_box(w, {-140, 0, 1850}, {240, 400, 100}, 20, we))->fog_density = 0.02f;
        return st;
    };
    std::vector<float> px[2][2];  // [bank][glow]
    for (int bank = 0; bank < 2; ++bank) {
        for (int g = 0; g < 2; ++g) {
            e::World w;
            (void)scene(w, g == 0 ? 1.0f : 3.0f, bank == 1, 8);
            JAGE_CHECK(still(rig, w, s, px[bank][g]));
            if (px[bank][g].empty()) return;
        }
    }
    const wk::RenderStats nine = wk::render_stats(*rig.rnd);
    const Pixel through = pixel_towards(s, -35, 3);
    const double t_gpu = (green(px[1][1], s.width, through) - green(px[1][0], s.width, through)) / (green(px[0][1], s.width, through) - green(px[0][0], s.width, through));
    e::World probe;
    (void)scene(probe, 1, true, 8);
    const double t_cpu = std::exp(-zone_depth_cpu(probe, kStep, eye, through.dir, 300.0 / -static_cast<double>(through.dir.z)));
    std::printf("a bank behind eight nearer zones: through it %.4f (the CPU's integral %.4f); zones drawn %u of %u reached, %u in the world\n", t_gpu, t_cpu, nine.weather_zones,
                nine.weather_zones_reached, nine.weather_zones_total);
    JAGE_CHECK(nine.weather_zones == 9 && nine.weather_zones_reached == 9 && nine.weather_zones_total == 9);
    JAGE_CHECK(t_gpu < 0.3 && std::fabs(t_gpu - t_cpu) < 0.02);
    // twenty near zones and the bank: the GPU's sixteen nearest draw, the world says so once
    const std::uint32_t before = g_zone_warnings;
    e::World crowd;
    (void)scene(crowd, 1, true, 20);
    std::vector<float> img;
    JAGE_CHECK(still(rig, crowd, s, img) && draw(rig, crowd, s, img));
    const wk::RenderStats many = wk::render_stats(*rig.rnd);
    std::printf("twenty-one zones: %u drawn of %u reached, %u in the world, %u warning(s)\n", many.weather_zones, many.weather_zones_reached, many.weather_zones_total, g_zone_warnings - before);
    JAGE_CHECK(many.weather_zones == rn::kWeatherZones && many.weather_zones_reached == 21 && many.weather_zones_total == 21 && g_zone_warnings - before == 1);
    jage::core::set_diagnostic_sink(nullptr, nullptr);
}

namespace {
// the plate of a view from 100 m up: Lit's, or an unlit shader graph reading a runtime lighting term out (the main light through sg_main_light, the translucency)
enum class Plate { Lit, MainLight, Translucency };
// the stage at 10:00 with a 150 m fog layer (or a zone's), a black tower 1 km ahead and from 100 m up a lit plate 10 m under the eye
struct LayerLook { float layer = 0; float haze = 0.0002f; bool zone = false; bool tower = true; float ev100 = 0; float fov = 0; float coverage = 0; wk::CloudTier tier = wk::CloudTier::Layer; float albedo = -1; Plate plate = Plate::Lit; };
// a graph whose BaseColor is sg_main_light's colour or sg_light_translucency (power 1, no ambient, a camera looking into the light): the light a lit surface would get
std::uint32_t light_graph(Rig& rig, Plate plate) {
    const bool translucent = plate == Plate::Translucency;
    const std::string key = translucent ? "weather-test/sg-translucency" : "weather-test/sg-main-light";
    if (const std::uint32_t found = rig.rnd->materials().find(key); found != 0xFFFFFFFFu) return found;
    sg::Graph g = sg::new_graph(key, sg::TargetMaterial::Unlit);
    std::string error, position, normal, call, block;
    json::Value space = json::Value(json::Object{});
    space.set("space", json::Value("world"));
    json::Value fn = json::Value(json::Object{});
    fn.set("function", json::Value(translucent ? "Translucency" : "MainLight"));
    fn.set("source_type", json::Value("string"));
    fn.set("body", json::Value(translucent ? "Out = sg_light_translucency(PositionWS, NormalWS, 0.0, 1.0, 1.0, 0.0, 0.0);" : "float shadow;\nfloat3 direction = sg_main_light(PositionWS, NormalWS, Out, shadow);"));
    const auto port = [](int id, const char* name) { json::Value p = json::Value(json::Object{}); p.set("id", json::Value(id)); p.set("name", json::Value(name)); p.set("type", json::Value("vector3")); return p; };
    json::Array ins, outs;
    ins.push_back(port(0, "PositionWS"));
    ins.push_back(port(1, "NormalWS"));
    outs.push_back(port(2, "Out"));
    fn.set("inputs", json::Value(std::move(ins)));
    fn.set("outputs", json::Value(std::move(outs)));
    for (const std::string& b : g.fragment_blocks) if (g.find_node(b)->setting("descriptor") == "SurfaceDescription.BaseColor") block = b;
    if (block.empty()) (void)sg::add_block(g, "SurfaceDescription.BaseColor", block, error);
    const bool ok = sg::set_target(g, "render_face", json::Value("both"), error) && sg::add_node(g, "Position", 0, 0, space, position, error) && sg::add_node(g, "NormalVector", 0, 0, space, normal, error) &&
                    sg::add_node(g, "CustomFunction", 0, 0, fn, call, error) && sg::connect(g, position, 0, call, 0, error) && sg::connect(g, normal, 0, call, 1, error) && !block.empty() &&
                    sg::connect(g, call, 2, block, 0, error);
    if (!ok) std::printf("    graph %s: %s\n", key.c_str(), error.c_str());
    json::Value m = sg::default_material(g, key, key);
    m.set("textures", json::Value(json::Object{}));
    std::vector<std::string> issues;
    const rn::MaterialTextureLoader none;
    const std::uint32_t index = rn::add_graph_material(rig.rnd->materials(), rig.rnd->textures(), key, g, key, m, none, sg::GenerateOptions{}, issues);
    for (const std::string& i : issues) std::printf("    %s\n", i.c_str());
    JAGE_CHECK(ok && issues.empty());
    return index;
}
void layer_world(Rig& rig, e::World& w, const LayerLook& v, wk::Vec3 eye, wk::Vec3 forward) {
    const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 10, wk::WeatherPreset::Custom, v.tier);
    wk::Weather& we = *w.get<wk::Weather>(st.weather);
    we.cloud_coverage = v.coverage;
    we.cloud_density = 0.6f;
    we.cirrus = 0;
    we.rain = 0;
    we.fog_density = v.haze;
    we.fog_layer_density = v.zone ? 0.0f : v.layer;
    we.fog_layer_height = 150;
    if (v.zone) w.get<wk::WeatherZone>(zone_box(w, {0, 0, 1500}, {4000, 4000, 2000}, 20, we))->fog_layer_density = v.layer;
    if (v.ev100 > 0) w.get<wk::Sky>(st.sky)->exposure_ev100 = v.ev100;
    if (v.albedo >= 0) w.get<wk::Sky>(st.sky)->ground_albedo = {v.albedo, v.albedo, v.albedo, 1};
    w.get<Transform>(st.camera)->position = eye;
    w.get<Transform>(st.camera)->rotation = look_along(forward);
    w.get<rn::Camera>(st.camera)->far_plane = 20000;
    if (v.fov > 0) w.get<rn::Camera>(st.camera)->fov = v.fov;
    if (v.tower) glowing_wall(rig, w, {0, 100, 1000}, {40, 200, 40}, 0, 7200);
    if (eye.y < 100) return;
    std::uint32_t grey = rig.rnd->materials().find("weather-test/lit-grey");
    if (grey == 0xFFFFFFFFu) {
        rn::GpuMaterial m;
        m.sampler = rig.rnd->textures().sampler();
        m.base_color[0] = m.base_color[1] = m.base_color[2] = 0.5f;
        grey = rig.rnd->materials().add("weather-test/lit-grey", m, "Lit", false, false);
    }
    const std::uint32_t material = v.plate == Plate::Lit ? grey : light_graph(rig, v.plate);
    // a translucency plate stands 30 m ahead of a camera that looks at the sun; the others 15 m below and ahead
    const wk::Vec3 at = v.plate == Plate::Translucency ? wk::Vec3{eye.x + forward.x * 30, eye.y + forward.y * 30, eye.z + forward.z * 30} : wk::Vec3{eye.x, eye.y - 15, eye.z - 15};
    const e::Entity plate = w.create<Transform, rn::MeshRenderer>();
    w.get<Transform>(plate)->position = at;
    w.get<Transform>(plate)->scale = {10, 10, 10};
    rn::MeshRenderer& mr = *w.get<rn::MeshRenderer>(plate);
    mr.mesh.id = 7210;
    mr.material.id = 7211;
    rig.rnd->bind_mesh(7210, rig.rnd->meshes().find("weather/cube"));
    rig.rnd->bind_material(7211, material);
}
// a pixel's contrast against the same pixel without the landmark: the share of the brighter green the darker lacks
double contrast(const std::vector<float>& with, const std::vector<float>& without, std::uint32_t width, const Pixel& p) {
    const double x = green(with, width, p), y = green(without, width, p);
    return std::fabs(x - y) / std::max(std::max(x, y), 1e-9);
}
// the brightest green within 4 pixels of the centre: the sun's disc of a camera aimed at it
double disc_green(const std::vector<float>& px, std::uint32_t width, std::uint32_t height) {
    double best = 0;
    for (std::uint32_t y = height / 2 - 4; y <= height / 2 + 4; ++y)
        for (std::uint32_t x = width / 2 - 4; x <= width / 2 + 4; ++x) best = std::max(best, static_cast<double>(texel(px, width, x, y)[1]));
    return best;
}
}  // namespace

// Acceptance (manual 38, "The fog layer"): a tower lost at 1 km, the ground lit, the clear day above the layer, the clouds sunk in.
JAGE_TEST(fog_layer, a_kilometre_hides_the_tower_and_the_sky_above_stays_clear) {
    Rig rig;
    if (!rig.open("weather-fog-layer-test")) return;
    const rn::RenderSettings s = small(256, 144, 3);
    const wk::Vec3 eye{0, 2, 2000}, ahead{0, 0, -1}, high{0, 1000, 2000};
    const auto frame = [&](const LayerLook& v, wk::Vec3 at, wk::Vec3 f, std::vector<float>& px) {
        e::World w;
        layer_world(rig, w, v, at, f);
        return still(rig, w, s, px) && !px.empty();
    };
    // the tower 1 km ahead just over the horizon; the stage's lit ground 11 m ahead
    const Pixel tower = pixel_towards(s, 0, 0.3), ground = pixel_towards(s, 0, -10);
    LayerLook looks[4];  // clear, layer, haze, zone
    looks[1].layer = looks[3].layer = 0.0039f;
    looks[3].zone = true;
    looks[2].haze = 0.0039f;
    std::vector<float> with[4], without[4];
    double k[4] = {};
    for (int i = 0; i < 4; ++i) {
        LayerLook bare = looks[i];
        bare.tower = false;
        if (!frame(looks[i], eye, ahead, with[i]) || !frame(bare, eye, ahead, without[i])) { JAGE_CHECK(false); return; }
        k[i] = contrast(with[i], without[i], s.width, tower);
    }
    const double gl = green(with[1], s.width, ground) / green(with[0], s.width, ground), gh = green(with[2], s.width, ground) / green(with[0], s.width, ground);
    std::printf("tower at 1 km: contrast %.4f clear, %.4f in the layer, %.4f in the haze, %.4f in a zone's layer; the lit ground %.3f of clear in the layer, %.3f in the haze\n", k[0], k[1],
                k[2], k[3], gl, gh);
    JAGE_CHECK(k[0] > 0.5 && k[1] < 0.02 && k[3] < 0.02);
    // a haze that scatters nearly all it stops keeps the ground lit: 0.6 of clear through a depth of 4.7
    JAGE_CHECK(gl > 0.6 && gh > 0.4 && gh < 0.8);
    // from 1000 m the disc (10 degrees of view, 5 stops darker: under the clamp), the zenith and the plate; from the ground the disc
    e::World probe;
    layer_world(rig, probe, looks[0], high, ahead);
    const wk::Vec3 sun = wk::frame(probe, 3000, 1000, 3.0).sun, up{0, 1, 0}, down{0, -0.5547f, -0.8321f};
    LayerLook dim_clear = looks[0], dim_layer = looks[1];
    dim_clear.ev100 = dim_layer.ev100 = wk::find_sky(probe)->exposure_ev100 + 5;
    dim_clear.fov = dim_layer.fov = 10;
    std::vector<float> cs, ls, cz, lz, cd, ld, gs, gz;
    if (!frame(dim_clear, high, sun, cs) || !frame(dim_layer, high, sun, ls) || !frame(looks[0], high, up, cz) || !frame(looks[1], high, up, lz) || !frame(looks[0], high, down, cd) ||
        !frame(looks[1], high, down, ld) || !frame(dim_clear, eye, sun, gs) || !frame(dim_layer, eye, sun, gz)) { JAGE_CHECK(false); return; }
    const std::uint32_t cx = s.width / 2, cy = s.height / 2;
    const auto ratio = [&](const std::vector<float>& a, const std::vector<float>& b) { return static_cast<double>(texel(a, s.width, cx, cy)[1]) / static_cast<double>(texel(b, s.width, cx, cy)[1]); };
    const double disc = disc_green(ls, s.width, s.height) / disc_green(cs, s.width, s.height), zenith = ratio(lz, cz), plate = ratio(ld, cd);
    const double ground_disc = disc_green(gz, s.width, s.height) / disc_green(gs, s.width, s.height);
    std::printf("from 1000 m over the clear day: sun disc %.5f (green %.1f), zenith %.5f, plate %.5f; from the ground the sun disc %.4f (green %.1f in the layer, %.1f clear)\n", disc,
                disc_green(cs, s.width, s.height), zenith, plate, ground_disc, disc_green(gz, s.width, s.height), disc_green(gs, s.width, s.height));
    JAGE_CHECK(disc_green(cs, s.width, s.height) < 50000);
    JAGE_CHECK(std::fabs(disc - 1) < 0.02 && std::fabs(zenith - 1) < 0.03 && std::fabs(plate - 1) < 0.03);
    JAGE_CHECK(ground_disc > 0.3 && ground_disc < 0.6);
    // the zenith from the ground (the CPU's 1.85); from 1000 m the planet 3 degrees down: over the layer only the fog's own albedo gain
    std::vector<float> gc, gl2, a0[2], a1[2];
    if (!frame(looks[0], eye, up, gc) || !frame(looks[1], eye, up, gl2)) { JAGE_CHECK(false); return; }
    const double ground_zenith = ratio(gl2, gc);
    for (int i = 0; i < 2; ++i) {
        LayerLook dark = looks[i], bright = looks[i];
        dark.albedo = 0;
        bright.albedo = 0.6f;
        if (!frame(dark, high, ahead, a0[i]) || !frame(bright, high, ahead, a1[i])) { JAGE_CHECK(false); return; }
    }
    const Pixel below = pixel_towards(s, 0, -3);
    const double planet_clear = green(a1[0], s.width, below) / green(a0[0], s.width, below) - 1, planet_layer = green(a1[1], s.width, below) / green(a0[1], s.width, below) - 1;
    const auto cpu_planet = [&](float albedo) {
        e::World w;
        LayerLook v = looks[1];
        v.albedo = albedo;
        layer_world(rig, w, v, high, ahead);
        const wk::Frame fr = wk::frame(w, 3000, 1000, 3.0);
        const wk::Sky& sky = *wk::find_sky(w);
        return static_cast<double>(wk::sky_luminance(*wk::cached_tables(wk::atmosphere_of(sky, fr.resolved)), 1000, below.dir, fr.sun, sky.sun_illuminance).y);
    };
    const double planet_cpu = cpu_planet(0.6f) / cpu_planet(0) - 1;
    std::printf("from the ground the zenith %.3f of the clear day's; from 1000 m the planet 3 degrees down gains %.4f from an albedo of 0.6 over 0 on the clear day, %.4f over the layer (the CPU's fog %.4f)\n",
                ground_zenith, planet_clear, planet_layer, planet_cpu);
    JAGE_CHECK(ground_zenith > 1.3 && ground_zenith < 2.5);
    JAGE_CHECK(planet_clear > 0.2 && std::fabs(planet_layer - planet_cpu) < 0.03);
    // 30 degrees up away from the sun the clouds keep about exp(-column / sin 30) = 0.315 through the layer, all of it from 1000 m
    const float flat = std::sqrt(sun.x * sun.x + sun.z * sun.z);
    const wk::Vec3 away{-sun.x / flat * 0.8660254f, 0.5f, -sun.z / flat * 0.8660254f};
    const double through = std::exp(-0.0039 * 150.0 * std::exp(-2.0 / 150.0) / 0.5);
    const auto cloud_difference = [&](LayerLook v, wk::Vec3 at) {
        std::vector<float> cloudy, bare;
        v.tower = false;
        e::World a, b;
        v.coverage = 0.6f;
        layer_world(rig, a, v, at, away);
        v.coverage = 0;
        layer_world(rig, b, v, at, away);
        const bool ok = v.tier == wk::CloudTier::Volumetric ? converged(rig, a, s, cloudy) && converged(rig, b, s, bare, 2) : still(rig, a, s, cloudy) && still(rig, b, s, bare);
        if (!ok || cloudy.empty() || bare.empty()) return -1.0;
        // the clouds' pattern: the difference less its mean, which is the shade they cast on the air below them
        std::vector<double> diffs;
        for (std::uint32_t y = s.height / 4; y < s.height * 3 / 4; ++y)
            for (std::uint32_t x = s.width / 4; x < s.width * 3 / 4; ++x) diffs.push_back(static_cast<double>(texel(cloudy, s.width, x, y)[1] - texel(bare, s.width, x, y)[1]));
        double average = 0, sum = 0;
        for (const double q : diffs) average += q / static_cast<double>(diffs.size());
        for (const double q : diffs) sum += std::fabs(q - average);
        return sum / static_cast<double>(diffs.size());
    };
    for (const wk::CloudTier tier : {wk::CloudTier::Layer, wk::CloudTier::Volumetric}) {
        LayerLook a = looks[0], b = looks[1];
        a.tier = b.tier = tier;
        const double dc = cloud_difference(a, eye), dl = cloud_difference(b, eye), hc = cloud_difference(a, high), hl = cloud_difference(b, high);
        std::printf("%s clouds 30 degrees up: their pattern over the cloudless sky %.4f clear, %.4f over the layer: %.3f (the layer's transmittance %.3f); from 1000 m %.4f clear, %.3f over the layer\n",
                    tier == wk::CloudTier::Layer ? "layer" : "volumetric", dc, dl, dl / dc, through, hc, hl / hc);
        JAGE_CHECK(dc > 0.01 && dl >= 0 && dl / dc < 0.6);
        // from 1000 m the march's bases take the layer top's delta-Eddington bounce: 0.954; 0.905 without its upward part, 1.310 all sent up
        JAGE_CHECK(tier == wk::CloudTier::Layer || (hc > 0.01 && hl / hc > 0.93 && hl / hc < 1.05));
    }
}

// Bug: a lit surface lost the light the layer gives back at its height for single frames while the hour ran.
JAGE_TEST(fog_layer, the_main_light_stays_finite_above_dense_horizon_fog) {
    Rig rig;
    if (!rig.open("weather-horizon-layer-test")) return;
    const rn::RenderSettings settings = small(64, 36, 3);
    for (float angle : {0.3f, 0.0f, -0.3f, 5.0f, 30.0f, 60.0f}) {
        const float y = angle < 1 ? 200.0f : 0.0f;
        double clear = 0;
        for (float density : {0.0f, 0.0122f}) {
            e::World w;
            const auto st = wk::build_stage(*rig.rnd, w, 6.0, wk::WeatherPreset::Custom, wk::CloudTier::Layer);
            auto& we = *w.get<wk::Weather>(st.weather);
            we.cloud_coverage = 0;
            we.cirrus = 0;
            we.fog_layer_density = density;
            we.fog_layer_height = 80;
            auto& sky = *w.get<wk::Sky>(st.sky);
            sky.moon_illuminance = 0;
            sky.sun_peak_elevation = 90;
            sky.time_of_day = 6 + angle / 15;
            w.get<Transform>(st.camera)->position = {0, y + 1, 2000};
            std::vector<float> px;
            if (!still(rig, w, settings, px) || px.empty()) { JAGE_CHECK(false); return; }
            const auto& f = rig.rnd->frame_override();
            const auto& layer = f.fog_layer;
            const float light = f.light_color[0] * f.light_intensity;
            if (density == 0) { clear = static_cast<double>(light); continue; }
            const float factor = std::exp(layer[2] * (layer[3] - std::exp(-y / layer[1])));
            const double expected = clear * std::exp(-static_cast<double>(layer[2]) * std::exp(-static_cast<double>(y) / 80.0));
            const double actual = static_cast<double>(light * factor);
            std::printf("horizon layer at %.2f degrees: depth %.5g, red %.8g, expected %.8g\n", static_cast<double>(angle), static_cast<double>(layer[2]), actual, expected);
            JAGE_CHECK(std::isfinite(actual) && std::abs(actual - expected) <= 0.01 * expected);
            if (angle >= 0) JAGE_CHECK(clear > 0 && layer[2] > 0);
        }
    }
}

JAGE_TEST(fog_layer, a_lit_surface_keeps_its_light_while_the_hour_runs) {
    Rig rig;
    if (!rig.open("weather-fog-layer-hour-test")) return;
    const rn::RenderSettings s = small(64, 36, 3);
    e::World w;
    const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 16.162975, wk::WeatherPreset::Custom, wk::CloudTier::Layer);
    wk::Weather& we = *w.get<wk::Weather>(st.weather);
    we.cloud_coverage = 0;
    we.cirrus = 0;
    we.fog_layer_density = 0.0033f;
    we.fog_layer_height = 80;
    wk::Sky& sky = *w.get<wk::Sky>(st.sky);
    sky.sun_peak_elevation = 67.400383f;
    sky.sun_azimuth = -180;
    w.get<Transform>(st.camera)->position = {0, 75, 2000};
    w.get<Transform>(st.camera)->rotation = look_along({0, -0.5547f, -0.8321f});
    rn::GpuMaterial white;
    white.sampler = rig.rnd->textures().sampler();
    const e::Entity plate = w.create<Transform, rn::MeshRenderer>();
    w.get<Transform>(plate)->position = {0, 59.5f, 1980};
    w.get<Transform>(plate)->scale = {100, 1, 100};
    rn::MeshRenderer& mr = *w.get<rn::MeshRenderer>(plate);
    mr.mesh.id = 7220;
    mr.material.id = 7221;
    rig.rnd->bind_mesh(7220, rig.rnd->meshes().find("weather/cube"));
    rig.rnd->bind_material(7221, rig.rnd->materials().add("weather-test/lit-white", white, "Lit", false, false));
    std::vector<float> px;
    double last = 0, worst = 0, least = 1e9;
    int without = 0;
    for (int i = -1; i < 40; ++i) {
        sky.time_of_day = static_cast<float>(16.162975 + 0.00004 * std::max(i, 0));
        if (!draw(rig, w, s, px) || px.empty()) { JAGE_CHECK(false); return; }
        if (i < 0) continue;
        const double g = green(px, s.width, {s.width / 2, s.height / 2});
        if (i > 0) worst = std::max(worst, std::fabs(g / last - 1));
        least = std::min(least, g);
        last = g;
        if (!(rig.rnd->frame_override().fog_layer[2] > 0)) ++without;
    }
    std::printf("a lit plate at y = 60 over 40 frames of the hour: green at least %.4f, at most %.5f of a change from frame to frame, %d frames without the layer's depth\n", least, worst, without);
    JAGE_CHECK(least > 0.05 && worst < 0.001 && without == 0);
}

// Acceptance (manual 38, "The fog layer"): at 1000 m each site that reads the main light's colour gives the clear day's within 3 percent, one that left the layer out 0.44 of it (the water's: water.render.fog_layer).
JAGE_TEST(fog_layer, every_site_that_reads_the_main_light_takes_the_layer) {
    Rig rig;
    if (!rig.open("weather-fog-layer-sites-test")) return;
    const rn::RenderSettings clustered = small(256, 144, 3);
    rn::RenderSettings reduced = clustered;
    reduced.sh_evaluation = rn::ShEvaluation::PerVertex;
    const wk::Vec3 high{0, 1000, 2000}, down{0, -0.5547f, -0.8321f};
    e::World probe;
    LayerLook bare;
    layer_world(rig, probe, bare, high, {0, 0, -1});
    const wk::Vec3 sun = wk::frame(probe, 3000, 1000, 3.0).sun;
    struct Site { const char* name; Plate plate; wk::Vec3 look; const rn::RenderSettings* settings; double ratio = 0; double clear = 0; };
    Site sites[] = {{"Lit, clustered lights", Plate::Lit, down, &clustered}, {"Lit, the main light alone", Plate::Lit, down, &reduced},
                    {"shader graph sg_main_light", Plate::MainLight, down, &clustered}, {"shader graph translucency", Plate::Translucency, sun, &clustered}};
    for (Site& site : sites) {
        std::vector<float> clear, layer;
        const auto frame = [&](float density, std::vector<float>& px) {
            LayerLook v;
            v.layer = density;
            v.tower = false;
            v.plate = site.plate;
            if (site.plate == Plate::Translucency) v.fov = 20;
            e::World w;
            layer_world(rig, w, v, high, site.look);
            return still(rig, w, *site.settings, px) && !px.empty();
        };
        if (!frame(0, clear) || !frame(0.0039f, layer)) { JAGE_CHECK(false); return; }
        const std::uint32_t cx = site.settings->width / 2, cy = site.settings->height / 2;
        site.clear = static_cast<double>(texel(clear, site.settings->width, cx, cy)[1]);
        site.ratio = static_cast<double>(texel(layer, site.settings->width, cx, cy)[1]) / std::max(site.clear, 1e-9);
        std::printf("from 1000 m the plate under %s: green %.4f on the clear day, %.5f of it through the layer's day\n", site.name, site.clear, site.ratio);
        JAGE_CHECK(site.clear > 0.01 && std::fabs(site.ratio - 1) < 0.03);
    }
}

// Acceptance (manual 38, "Quality tiers"): Auto clouds the layer at Low, else the march at half resolution at High and quarter at Medium and Low
// (Medium marches as Low did); Weather.tier first
JAGE_TEST(cloud_tiers, the_tier_picks_the_clouds_and_their_resolution) {
    Rig rig;
    if (!rig.open("weather-cloud-tiers-test")) return;
    using T = rn::WaterWeatherTier;
    struct Case { T tier; wk::CloudTier clouds; wk::WaterWeatherTier own; bool layer; std::uint32_t span; };
    const Case cases[] = {{T::Low, wk::CloudTier::Auto, wk::WaterWeatherTier::Auto, true, 0}, {T::Medium, wk::CloudTier::Auto, wk::WaterWeatherTier::Auto, false, 4},
                          {T::High, wk::CloudTier::Auto, wk::WaterWeatherTier::Auto, false, 2}, {T::Low, wk::CloudTier::Volumetric, wk::WaterWeatherTier::Auto, false, 4},
                          {T::Medium, wk::CloudTier::Volumetric, wk::WaterWeatherTier::Auto, false, 4},
                          {T::High, wk::CloudTier::Volumetric, wk::WaterWeatherTier::Auto, false, 2}, {T::High, wk::CloudTier::Auto, wk::WaterWeatherTier::Low, true, 0}};
    std::vector<float> quarter, half;
    rn::RenderSettings s = small(256, 144, 40);
    for (const Case& c : cases) {
        e::World w;
        const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 10, wk::WeatherPreset::Overcast, c.clouds);
        w.get<wk::Weather>(st.weather)->tier = c.own;
        s.water_weather_tier = c.tier;
        s.light_shafts = c.clouds != wk::CloudTier::Volumetric;  // Low has none: the marches are compared without
        std::vector<float> px;
        JAGE_CHECK(converged(rig, w, s, px));
        const wk::RenderStats rs = wk::render_stats(*rig.rnd);
        const T expected = c.own != wk::WaterWeatherTier::Auto ? static_cast<T>(c.own) : c.tier;
        std::printf("settings %s, Weather.tier %u, clouds %u: tier %u, layer %d, volumetric %d, march span %u\n", std::string(rn::water_weather_tier_name(c.tier)).c_str(), static_cast<unsigned>(c.own),
                    static_cast<unsigned>(c.clouds), static_cast<unsigned>(rs.tier), rs.layer_clouds ? 1 : 0, rs.volumetric_clouds ? 1 : 0, rs.cloud_span);
        JAGE_CHECK(rs.tier == static_cast<wk::WaterWeatherTier>(expected));
        JAGE_CHECK(rs.layer_clouds == c.layer && rs.volumetric_clouds == !c.layer && rs.cloud_span == c.span);
        if (c.clouds == wk::CloudTier::Volumetric) (c.tier == T::High ? half : quarter) = px;
    }
    if (quarter.empty() || half.empty()) return;
    // the quarter's clouds against the half's in the sky's rows: the same clouds, softer
    const double differ = changed_share(quarter, half, s.width, 0, s.height / 3, 0.1f);
    std::printf("sky rows differing by more than 10 percent between the quarter and the half resolution march: %.1f%%\n", differ * 100.0);
    JAGE_CHECK(differ < 0.25);
    // RenderSettings::clouds_full_resolution: every pixel marched at Medium and at Low, a layer tier left alone
    s.clouds_full_resolution = true;
    for (const T tier : {T::Medium, T::Low}) {
        e::World w;
        (void)wk::build_stage(*rig.rnd, w, 10, wk::WeatherPreset::Overcast, wk::CloudTier::Volumetric);
        s.water_weather_tier = tier;
        std::vector<float> px;
        JAGE_CHECK(converged(rig, w, s, px));
        const wk::RenderStats rs = wk::render_stats(*rig.rnd);
        std::printf("clouds_full_resolution at %s: march span %u\n", std::string(rn::water_weather_tier_name(tier)).c_str(), rs.cloud_span);
        JAGE_CHECK(rs.volumetric_clouds && rs.cloud_span == 1);
    }
}

// a boxes stage under a capture weather with the volumetric clouds, the camera at `height` looking `pitch` degrees up
wk::StageEntities cloud_stage(Rig& rig, e::World& w, wk::CaptureWeather weather, float height, float pitch, double hours = 12) {
    const wk::StageEntities st = wk::build_stage(*rig.rnd, w, hours, wk::WeatherPreset::Clear, wk::CloudTier::Volumetric);
    wk::apply_capture_weather(*w.get<wk::Weather>(st.weather), weather);
    (void)wk::place_camera(w, st, nullptr, wk::CaptureCamera::Stage, pitch, 0, height);
    return st;
}

// a picture's fine structure along one axis, the high pass of means over eight lines: how it repeats 4, 8 and 12 pixels further on, its size,
// and its power at a period of four pixels over the power beside it
struct Fine { std::array<double, 3> repeat{}; double size = 0, line = 0; };
Fine fine_structure(const std::vector<float>& px, std::uint32_t width, std::uint32_t x0, std::uint32_t y0, std::uint32_t w, std::uint32_t h, bool down) {
    const std::uint32_t lines = down ? w : h, along = down ? h : w;
    Fine out;
    double own = 0, line = 0, beside = 0;
    for (std::uint32_t at = 0; at + 8 <= lines; at += 8) {
        std::vector<double> mean(along), high(along);
        for (std::uint32_t i = 0; i < along; ++i)
            for (std::uint32_t k = 0; k < 8; ++k) mean[i] += static_cast<double>(luminance(texel(px, width, x0 + (down ? at + k : i), y0 + (down ? i : at + k)))) / 8;
        for (std::uint32_t i = 2; i + 2 < along; ++i) high[i] = mean[i] - (mean[i - 2] + mean[i - 1] + mean[i + 1] + mean[i + 2]) / 4;
        for (std::uint32_t i = 2; i + 2 < along; ++i) {
            own += high[i] * high[i];
            for (std::uint32_t k = 0; k < 3; ++k) out.repeat[k] += i + 4 * k + 6 < along ? high[i] * high[i + 4 * k + 4] : 0.0;
        }
        for (const double offset : {-0.018, -0.015, -0.012, -0.003, 0.0, 0.003, 0.012, 0.015, 0.018}) {
            std::complex<double> sum;
            for (std::uint32_t i = 0; i < along; ++i) sum += high[i] * (0.5 - 0.5 * std::cos(2 * kPi * i / (along - 1))) * std::polar(1.0, -2 * kPi * (0.25 + offset) * i);
            (std::abs(offset) < 0.01 ? line : beside) += std::norm(sum) / (std::abs(offset) < 0.01 ? 3 : 6);
        }
    }
    for (double& r : out.repeat) r /= std::max(own, 1e-30);
    out.size = std::sqrt(own);
    out.line = line / std::max(beside, 1e-30);
    return out;
}

// how rough eight rows are along themselves (the high pass) and across (the next row), `from` rows in from the edge where the picture enters
std::array<double, 2> roughness(const std::vector<float>& px, std::uint32_t width, std::uint32_t height, bool down, bool far_side, std::uint32_t from) {
    const auto value = [&](std::uint32_t in, std::uint32_t along) {
        const std::uint32_t k = far_side ? (down ? height : width) - 1 - in : in;
        return static_cast<double>(luminance(texel(px, width, down ? along : k, down ? k : along)));
    };
    std::array<double, 2> sum{};
    for (std::uint32_t in = from; in < from + 8; ++in)
        for (std::uint32_t i = 2; i + 2 < (down ? width : height); ++i) {
            const double high = value(in, i) - (value(in, i - 2) + value(in, i - 1) + value(in, i + 1) + value(in, i + 2)) / 4, step = value(in + 1, i) - value(in, i);
            sum[0] += high * high;
            sum[1] += step * step;
        }
    return {std::sqrt(sum[0]), std::sqrt(sum[1])};
}

// Acceptance (bug): a view that turns by less than two pixels a frame shows no comb of the march's 4 x 4 blocks in the clouds and no teeth where new sky
// enters, and keeps more of their fine structure
JAGE_TEST(cloud_comb, a_slow_turn_draws_no_lines_four_pixels_apart) {
    Rig rig;
    if (!rig.open("weather-cloud-comb-test")) return;
    constexpr std::uint32_t W = 320, H = 200;
    constexpr int kFrames = 64;
    struct Turn { bool down; float speed; };   // pixels a frame, up or to the right
    constexpr Turn kTurns[] = {{false, 0.0f}, {false, 0.3f}, {false, 0.6f}, {false, -0.95f}, {false, 1.7f}, {true, 0.3f}, {true, 0.6f}, {true, 1.7f}};
    for (const rn::WaterWeatherTier tier : {rn::WaterWeatherTier::Medium, rn::WaterWeatherTier::High}) {
        const bool medium = tier == rn::WaterWeatherTier::Medium;
        e::World w;
        const wk::StageEntities st = cloud_stage(rig, w, wk::CaptureWeather::Scattered, 2.0f, 30.0f, 15.9);
        w.get<rn::Camera>(st.camera)->fov = 12.1f;   // a piece of the picture of 1920 x 1080 at 60 degrees
        const auto place = [&](const Turn& turn, int frame) {
            const float turned = turn.speed * 12.1f / static_cast<float>(H) * static_cast<float>(frame - kFrames);
            (void)wk::place_camera(w, st, nullptr, wk::CaptureCamera::Stage, 44.6f + (turn.down ? turned : 0.0f), 119.8f + (turn.down ? 0.0f : turned), 2.0f);
        };
        const auto at = [&](int frame) { rn::RenderSettings s = small(W, H, 40.0f + static_cast<float>(frame) / 60.0f); s.water_weather_tier = tier; return s; };
        std::vector<float> px, before, held;
        place(kTurns[0], kFrames);
        JAGE_CHECK(converged(rig, w, at(kFrames), held));
        for (const Turn& turn : kTurns) {
            if (!medium && turn.speed != 0.0f && turn.speed != 0.6f) continue;
            wk::reset_cloud_history(*rig.rnd);
            double flicker = 0, light = 0;
            for (int frame = 1; frame <= kFrames; ++frame) {
                place(turn, frame);
                before.swap(px);
                JAGE_CHECK(draw(rig, w, at(frame), px));
                if (frame > kFrames - 16)
                    for (std::size_t i = 0; i < px.size() && i < before.size(); i += 4) { flicker += std::abs(static_cast<double>(px[i + 1]) - static_cast<double>(before[i + 1])); light += static_cast<double>(px[i + 1]); }
            }
            if (px.empty() || held.empty()) return;
            const Fine moving = fine_structure(px, W, 8, 4, 304, 192, turn.down), held_still = fine_structure(held, W, 8, 4, 304, 192, turn.down);
            // the rows new sky came into in the last frames against the ones further in, each over the still picture's
            const bool far_side = turn.speed > 0 && !turn.down;
            std::array<double, 2> teeth{};
            for (std::size_t k = 0; k < 2; ++k) {
                const auto share = [&](std::uint32_t from) { return roughness(px, W, H, turn.down, far_side, from)[k] / std::max(roughness(held, W, H, turn.down, far_side, from)[k], 1e-30); };
                teeth[k] = share(0) / ((share(16) + share(24) + share(32)) / 3);
            }
            std::printf("%s, %s %.2f px a frame: at 4, 8, 12 px %.2f %.2f %.2f, the still %.2f %.2f %.2f; a period of four %.1f times what is beside it, the still %.1f; size %.2f of the still's; the entering edge %.2f along and %.2f across; frame to frame %.3f%%\n",
                        rn::water_weather_tier_name(tier).data(), turn.down ? "down" : "across", static_cast<double>(turn.speed), moving.repeat[0], moving.repeat[1], moving.repeat[2], held_still.repeat[0], held_still.repeat[1], held_still.repeat[2], moving.line, held_still.line, moving.size / held_still.size,
                        teeth[0], teeth[1], 100 * flicker / light);
            // High draws no comb: a turn softens its picture, which alone lifts the repeat 4 pixels on
            for (std::size_t k = 0; k < 3; ++k) JAGE_CHECK(moving.repeat[k] < held_still.repeat[k] + (turn.speed > 1 ? 0.15 : medium ? 0.06 : 0.09));
            JAGE_CHECK(moving.line < 2.2 && moving.size > (medium ? 0.68 : 0.52) * held_still.size && flicker < (turn.speed == 0.0f ? 0.0013 : 1.0) * light);
            if (medium && turn.speed != 0.0f) JAGE_CHECK(teeth[0] < 1.5 && teeth[1] < 1.6);
        }
    }
}

// the first hit's height per pixel where the clouds are opaque (CloudDebug::HitDistance over black and white), -1 elsewhere
std::vector<double> hit_heights(Rig& rig, e::World& w, const wk::StageEntities& st, const rn::RenderSettings& s, double eye_y, bool down, std::vector<double>* opacity = nullptr) {
    std::vector<float> px[2];
    rn::Camera& cam = *w.get<rn::Camera>(st.camera);
    cam.clear_flags = rn::CameraClearFlags::SolidColor;
    cam.layers = 0;
    wk::set_cloud_debug(*rig.rnd, wk::CloudDebug::HitDistance);
    for (int k = 0; k < 2; ++k) {
        cam.clear_color = k == 0 ? jage::schema::Color{0, 0, 0, 1} : jage::schema::Color{1, 1, 1, 1};
        if (!converged(rig, w, s, px[k])) px[k].clear();
    }
    wk::set_cloud_debug(*rig.rnd, wk::CloudDebug::Off);
    std::vector<double> out;
    if (px[0].empty() || px[1].empty()) return out;
    const double tan_y = std::tan(static_cast<double>(cam.fov) * kPi / 360.0), tan_x = tan_y * s.width / s.height;
    out.assign(std::size_t{s.width} * s.height, -1.0);
    if (opacity != nullptr) opacity->assign(out.size(), 0.0);
    for (std::uint32_t y = 0; y < s.height; ++y)
        for (std::uint32_t x = 0; x < s.width; ++x) {
            const std::size_t i = std::size_t{y} * s.width + x;
            const double op = 1.0 - (static_cast<double>(px[1][i * 4 + 1]) - static_cast<double>(px[0][i * 4 + 1]));
            if (opacity != nullptr) (*opacity)[i] = op;
            if (op < 0.5) continue;
            const double km = static_cast<double>(px[0][i * 4 + 1]) / op;
            const double nx = ((x + 0.5) / s.width * 2.0 - 1.0) * tan_x, ny = (1.0 - (y + 0.5) / s.height * 2.0) * tan_y;
            const double along = 1.0 / std::sqrt(1.0 + nx * nx + ny * ny);
            out[i] = down ? eye_y - km * 1000.0 * along : eye_y + km * 1000.0 * along;
        }
    return out;
}

namespace {
const wk::CloudNoise* disc_noise();
// two ridges along x, their peaks 1800 m high and 2600 m apart, a valley of 6 km between them, the middle at (x, z)
std::shared_ptr<const wk::CloudGround> two_ridges(double x_at, double z_at) {
    wk::GroundHeights h;
    h.x = x_at - 6000;
    h.z = z_at - 6000;
    h.step = 32;
    h.width = h.depth = 376;
    h.key = 7;
    h.row = [](std::uint32_t z, std::span<float> out) {
        const float side = (std::fabs(-6000.0f + 32.0f * static_cast<float>(z)) - 3000.0f) / 1100.0f;
        for (std::size_t x = 0; x < out.size(); ++x) out[x] = 1800.0f * std::exp(-side * side) * (0.72f + 0.28f * std::cos((-6000.0f + 32.0f * static_cast<float>(x)) * 2.0f * static_cast<float>(kPi) / 2600.0f));
    };
    return wk::build_cloud_ground(h);
}
// the height where a ray enters the first cloud the CPU finds on it, -1 without one
double cpu_hit(const wk::CloudSky& sky, const double (&eye)[3], const double (&dir)[3], double low, double high) {
    for (double y = low; y < high; y += 15) {
        const double t = (y - eye[1]) / dir[1], x = eye[0] + dir[0] * t, z = eye[2] + dir[2] * t;
        for (std::uint32_t layer = 0; layer < (sky.weather.second_coverage > 0 ? 2u : 1u); ++layer) {
            const wk::CloudOver c = wk::cloud_over(sky, x, z, layer);
            if (c.cloud && y >= static_cast<double>(c.base) && y <= static_cast<double>(c.top)) return y;
        }
    }
    return -1;
}
}  // namespace

// Acceptance (manual 38, "Clouds and the land"): the clouds a view draws over mountains, in two layers and with a spread of their bases, are the
// ones the CPU finds for the game, in place and in height, as close as over level country; the CPU's sky without the land finds others.
JAGE_TEST(cloud_land, the_view_draws_the_clouds_the_cpu_finds_over_the_land) {
    Rig rig;
    if (!rig.open("weather-cloud-land-test")) return;
    const std::shared_ptr<const wk::CloudGround> land = two_ridges();
    struct Case { const char* name; bool land; float spread, second; bool above; };
    double level = 0;  // m the drawn undersides lie over the columns' without the land
    for (const Case c : {Case{"level country", false, 0, 0, false}, Case{"the land", true, 0, 0, false}, Case{"a spread and a second layer", true, 500, 0.5f, false}, Case{"heights above the ground", true, 0, 0, true}}) {
        e::World w;
        const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 12, wk::WeatherPreset::Custom, wk::CloudTier::Volumetric);
        wk::Weather& we = *w.get<wk::Weather>(st.weather);
        we.cloud_coverage = 0.42f;
        we.cloud_density = 0.8f;
        we.cloud_altitude = 1500;
        we.cloud_type = 0.62f;
        we.cirrus = 0;
        we.wind_speed = 2;
        we.wind_direction = 0;
        we.fog_density = 0;
        we.seed = 3;
        we.cloud_spread = c.spread;
        we.second_coverage = c.second;
        we.second_altitude = 3400;
        we.cloud_altitude_above = c.above ? wk::CloudHeight::Ground : wk::CloudHeight::Sea;
        wk::set_cloud_ground(w, c.land ? land : nullptr);
        (void)wk::place_camera(w, st, nullptr, wk::CaptureCamera::Stage, 89.9f, 0, 5);
        Transform& at = *w.get<Transform>(st.camera);
        at.position = {0, 5, 1800};
        rn::Camera& cam = *w.get<rn::Camera>(st.camera);
        cam.fov = 100;
        const rn::RenderSettings s = small(48, 48, 40);
        std::vector<double> drawn;
        const std::vector<double> gpu = hit_heights(rig, w, st, s, 5, false, &drawn);
        JAGE_CHECK(gpu.size() == 48u * 48u);
        if (gpu.size() != 48u * 48u) return;
        const wk::CloudMoment moment = wk::cloud_moment(w, 2400, 60);
        const wk::CloudSky here = moment.sky();
        wk::CloudSky flat = here;
        flat.ground = nullptr;
        const double tan_y = std::tan(static_cast<double>(cam.fov) * kPi / 360.0), eye[3] = {0, 5, 1800};
        const jage::schema::Quat q = at.rotation;
        const auto turned = [&](double x, double y, double z) {
            const double qx = static_cast<double>(q.x), qy = static_cast<double>(q.y), qz = static_cast<double>(q.z), qw = static_cast<double>(q.w);
            const double tx = 2 * (qy * z - qz * y), ty = 2 * (qz * x - qx * z), tz = 2 * (qx * y - qy * x);
            return std::array<double, 3>{x + qw * tx + qy * tz - qz * ty, y + qw * ty + qz * tx - qx * tz, z + qw * tz + qx * ty - qy * tx};
        };
        const float fade = wk::cloud_detail_fade(static_cast<float>(tan_y), 48, 2);
        std::vector<double> found[2], over[2];
        for (std::uint32_t y = 0; y < 48; ++y)
            for (std::uint32_t x = 0; x < 48; ++x) {
                const std::array<double, 3> d = turned(((x + 0.5) / 24.0 - 1.0) * tan_y, (1.0 - (y + 0.5) / 24.0) * tan_y, -1);
                const double dir[3] = {d[0], d[1], d[2]}, hit = gpu[std::size_t{y} * 48 + x];
                const wk::Vec3 ray{static_cast<float>(d[0]), static_cast<float>(d[1]), static_cast<float>(d[2])};
                for (int k = 0; k < 2; ++k) {
                    const wk::CloudSky& sky = k == 0 ? here : flat;
                    found[k].push_back(1.0 - static_cast<double>(wk::sun_disc_transmittance(sky, {0, 5, 1800}, ray, true, disc_noise(), fade)));
                    const double want = hit < 0 || found[k].back() < 0.5 ? -1 : cpu_hit(sky, eye, dir, 500, 5000);
                    if (want >= 0) over[k].push_back(hit - want);
                }
            }
        const auto alike = [&](const std::vector<double>& o) {
            double a = 0, b = 0, aa = 0, bb = 0, ab = 0;
            for (std::size_t i = 0; i < o.size(); ++i) { a += o[i]; b += drawn[i]; aa += o[i] * o[i]; bb += drawn[i] * drawn[i]; ab += o[i] * drawn[i]; }
            const auto n = static_cast<double>(o.size());
            return (n * ab - a * b) / std::sqrt(std::max((n * aa - a * a) * (n * bb - b * b), 1e-12));
        };
        const auto median = [](std::vector<double>& o) { std::sort(o.begin(), o.end()); return o.empty() ? 1e9 : o[o.size() / 2]; };
        const double like[2] = {alike(found[0]), alike(found[1])}, high[2] = {median(over[0]), median(over[1])};
        std::printf("    %s: the view's opacity and the CPU's go together by %.3f, its undersides %.0f m over the columns' (%zu pixels); without the land %.3f and %.0f m\n", c.name, like[0], high[0], over[0].size(), like[1], high[1]);
        JAGE_CHECK(like[0] > 0.85 && over[0].size() > 100);
        if (!c.land) { level = high[0]; continue; }
        JAGE_CHECK(std::fabs(high[0] - level) < 60 && like[1] < like[0] - 0.3);
    }
}

// Acceptance (manual 38, "Clouds and the land"): over mountains, with a second layer, the sun's shadow strength is the one the CPU finds for the
// disc, and the picture shows the disc dimmed by it.
JAGE_TEST(cloud_land, the_disc_is_dimmed_as_the_cpu_finds_it_over_the_land) {
    Rig rig;
    if (!rig.open("weather-cloud-land-disc-test")) return;
    constexpr double kHours = 9;
    const std::shared_ptr<const wk::CloudGround> land = two_ridges();
    wk::Vec3 sun{};
    const auto stage = [&](e::World& w, float coverage) {
        const wk::StageEntities st = wk::build_stage(*rig.rnd, w, kHours, wk::WeatherPreset::Custom, wk::CloudTier::Volumetric);
        wk::Weather& we = *w.get<wk::Weather>(st.weather);
        we.cloud_coverage = coverage;
        we.second_coverage = coverage > 0 ? 0.3f : 0.0f;
        we.cloud_density = 0.6f;
        we.cirrus = 0;
        we.seed = 11;
        we.cloud_altitude = 1500;
        we.wind_speed = 10;
        we.wind_direction = 0;
        we.fog_density = 0;
        we.sun_shadow = wk::SunShadow::Disc;
        wk::set_cloud_ground(w, land);
        sun = wk::sun_direction(*w.get<wk::Sky>(st.sky), kHours);
        Transform& t = *w.get<Transform>(st.camera);
        t.position = {0, 2, 1500};
        t.rotation = look_along(sun);
        w.get<rn::Camera>(st.camera)->fov = 4;
    };
    const float fade = wk::cloud_detail_fade(std::tan(2.0f * static_cast<float>(kPi) / 180.0f), 64, 2);
    e::World probe;
    stage(probe, 0.45f);
    const auto seen = [&](double seconds, bool flat = false) {
        const wk::CloudMoment m = wk::cloud_moment(probe, static_cast<std::uint64_t>(seconds * 4 + 0.5), 4);
        wk::CloudSky sky = m.sky();
        if (flat) sky.ground = nullptr;
        return static_cast<double>(wk::sun_disc_transmittance(sky, {0, 2, 1500}, sun, true, disc_noise(), fade));
    };
    double at[3] = {-1, -1, -1};
    for (int s = 10; s < 3600 && (at[0] < 0 || at[1] < 0 || at[2] < 0); s += 3) {
        const double t = seen(s);
        if (at[0] < 0 && t >= 1 && seen(s - 6) >= 1 && seen(s + 6) >= 1) at[0] = s;
        if (at[1] < 0 && t > 0.35 && t < 0.65) at[1] = s;
        if (at[2] < 0 && t < 0.05) at[2] = s;
    }
    JAGE_CHECK(at[0] >= 0 && at[1] >= 0 && at[2] >= 0);
    const auto light = [&](float coverage, double seconds, float& strength) {
        e::World w;
        stage(w, coverage);
        std::vector<float> px;
        if (!converged(rig, w, small(64, 64, static_cast<float>(seconds)), px) || rig.rnd->lights().empty()) return -1.0;
        strength = rig.rnd->lights().front().light.shadow_strength;
        double sum = 0;
        for (std::uint32_t y = 0; y < 64; ++y)
            for (std::uint32_t x = 0; x < 64; ++x)
                if (std::hypot(x - 31.5, y - 31.5) < 5.5) sum += static_cast<double>(luminance(texel(px, 64, x, y)));
        return sum;
    };
    int level_wrong = 0;  // moments the CPU's sky without the land misses the picture
    for (const double seconds : at) {
        if (seconds < 0) continue;
        float clear_strength = 0, strength = 0;
        const double clear = light(0, seconds, clear_strength), shown = light(0.45f, seconds, strength) / std::max(clear, 1e-9), t = seen(seconds);
        // through a heap the view takes 0.243 of the extinction (kHeapSee), the light the whole
        double least[2] = {1, 1}, most[2] = {0, 0};
        for (int k = -7; k <= 7; ++k)
            for (int flat = 0; flat < 2; ++flat) {
                const double near = std::pow(seen(seconds + k, flat != 0), 0.243);
                least[flat] = std::min(least[flat], near);
                most[flat] = std::max(most[flat], near);
            }
        const wk::ResolvedWeather r = wk::cloud_moment(probe, static_cast<std::uint64_t>(seconds * 4), 4).weather;
        const float want = wk::sun_shadow_strength(r, r.lighting, static_cast<float>(t));
        std::printf("    at %.0f s: the disc keeps %.3f of its light, the CPU's %.3f (%.3f to %.3f within 7 s; without the land %.3f to %.3f); shadow strength %.4f (the CPU's %.4f)\n", seconds, shown, std::pow(t, 0.243), least[0], most[0], least[1],
                    most[1], static_cast<double>(strength), static_cast<double>(want));
        JAGE_CHECK(clear > 0 && std::fabs(strength - want) < 1e-5f && shown > least[0] - 0.1 && shown < most[0] + 0.1);
        level_wrong += shown < least[1] - 0.1 || shown > most[1] + 0.1 ? 1 : 0;
    }
    JAGE_CHECK(level_wrong >= 2);
}

// Acceptance (manual 38, "Clouds and the land"): the Low tier's layer stands where the CPU finds it over mountains, with the second layer over it,
// in the sky's pixels and in the shadows on the ground
JAGE_TEST(cloud_land, the_layer_takes_the_land_and_the_second_layer) {
    Rig rig;
    if (!rig.open("weather-cloud-land-layer-test")) return;
    const std::shared_ptr<const wk::CloudGround> land = two_ridges();
    const auto alike = [](const std::vector<double>& p, const std::vector<double>& q) {
        double a = 0, b = 0, aa = 0, bb = 0, ab = 0;
        for (std::size_t i = 0; i < p.size(); ++i) { a += p[i]; b += q[i]; aa += p[i] * p[i]; bb += q[i] * q[i]; ab += p[i] * q[i]; }
        const auto n = static_cast<double>(p.size());
        return (n * ab - a * b) / std::sqrt(std::max((n * aa - a * a) * (n * bb - b * b), 1e-12));
    };
    for (const bool shadows : {false, true}) {
        if (shadows && !rn::Renderer::cloud_shadow_capable(*rig.dev)) continue;
        for (const float second : {0.0f, 0.4f}) {
            e::World w;
            const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 12, wk::WeatherPreset::Custom, wk::CloudTier::Auto);
            wk::Weather& we = *w.get<wk::Weather>(st.weather);
            we.cloud_density = 0.8f;
            we.cloud_altitude = 1500;
            we.cloud_type = 0.62f;
            we.cirrus = 0;
            we.wind_speed = 2;
            we.wind_direction = 0;
            we.fog_density = 0;
            we.seed = 3;
            we.second_altitude = 3400;
            wk::set_cloud_ground(w, land);
            const float height = shadows ? 1300.0f : 5.0f;
            (void)wk::place_camera(w, st, nullptr, wk::CaptureCamera::Stage, shadows ? -89.9f : 89.9f, 0, height);
            Transform& at = *w.get<Transform>(st.camera);
            at.position = {0, height, 1800};
            rn::Camera& cam = *w.get<rn::Camera>(st.camera);
            cam.fov = shadows ? 120.0f : 100.0f;
            cam.far_plane = 20000;
            rn::RenderSettings s = small(64, 64, 40);
            s.water_weather_tier = rn::WaterWeatherTier::Low;
            wk::Sky& sky = *w.get<wk::Sky>(st.sky);
            if (!shadows) {
                // a moon wider than the view: the share of its disc's light that arrives is the layer's own transmittance, whatever light the clouds have
                sky.time_of_day = 0;
                sky.sun_peak_elevation = 90;
                sky.moon_angular_diameter = 160;
                sky.star_brightness = sky.milky_way = 0;
                sky.exposure_ev100 = -4;
            }
            std::vector<float> on[2], off[2];  // with [0] and without [1] the disc
            for (int k = 0; k < (shadows ? 1 : 2); ++k) {
                if (!shadows) { sky.moon_disc = k == 0 ? 1.0f : 0.0f; sky.moon_disc_white = k == 0 ? 1.0f : 0.0f; }
                we.cloud_coverage = we.second_coverage = 0;
                JAGE_CHECK(converged(rig, w, s, off[k], 2));
                we.cloud_coverage = 0.42f;
                we.second_coverage = second;
                JAGE_CHECK(converged(rig, w, s, on[k], 2));
                if (on[k].empty() || off[k].empty()) return;
            }
            JAGE_CHECK(wk::render_stats(*rig.rnd).layer_clouds);
            const wk::CloudMoment moment = wk::cloud_moment(w, 2400, 60);
            const wk::CloudSky here = moment.sky();
            wk::CloudSky flat = here;
            flat.ground = nullptr;
            wk::CloudSky alone = here;
            alone.weather.second_coverage = 0;
            const wk::Vec3 sun = wk::sun_direction(sky, 12);
            const double tan_y = std::tan(static_cast<double>(cam.fov) * kPi / 360.0);
            const jage::schema::Quat q = at.rotation;
            std::vector<double> drawn, found[3];
            for (std::uint32_t y = 0; y < 64; ++y)
                for (std::uint32_t x = 0; x < 64; ++x) {
                    const double px = ((x + 0.5) / 32.0 - 1.0) * tan_y, py = (1.0 - (y + 0.5) / 32.0) * tan_y;
                    const double qx = static_cast<double>(q.x), qy = static_cast<double>(q.y), qz = static_cast<double>(q.z), qw = static_cast<double>(q.w);
                    const double tx = 2 * (-qy - qz * py), ty = 2 * (qz * px + qx), tz = 2 * (qx * py - qy * px);
                    const wk::Vec3 d{static_cast<float>(px + qw * tx + qy * tz - qz * ty), static_cast<float>(py + qw * ty + qz * tx - qx * tz), static_cast<float>(-1 + qw * tz + qx * ty - qy * tx)};
                    const float down = shadows ? -height / d.y : 0.0f;
                    const wk::Vec3 from = shadows ? wk::Vec3{d.x * down, 0, 1800 + d.z * down} : wk::Vec3{0, height, 1800};
                    const auto light = [&](const std::vector<float>(&px)[2]) { return static_cast<double>(luminance(texel(px[0], 64, x, y))) - (shadows ? 0.0 : static_cast<double>(luminance(texel(px[1], 64, x, y)))); };
                    drawn.push_back(1.0 - light(on) / std::max(light(off), 1e-9));
                    const wk::CloudSky* skies[3] = {&here, &flat, &alone};
                    for (int k = 0; k < 3; ++k) found[k].push_back(1.0 - static_cast<double>(wk::sun_disc_transmittance(*skies[k], from, shadows ? sun : d, false)));
                }
            const double like[3] = {alike(found[0], drawn), alike(found[1], drawn), alike(found[2], drawn)};
            std::printf("    %s, second layer %.1f: drawn and found go together by %.3f; without the land %.3f, without the second layer %.3f\n", shadows ? "shadows on the ground" : "the sky",
                        static_cast<double>(second), like[0], like[1], like[2]);
            JAGE_CHECK(like[0] > 0.85 && like[1] < like[0] - (second > 0 ? 0.03 : 0.1));
            if (second > 0) JAGE_CHECK(like[2] < like[0] - (shadows ? 0.1 : 0.04));
        }
    }
}

// Acceptance (manual 38, "Clouds and the land"): a Flat world's origin that moves leaves the clouds where the land and a zone hold them, in the march
// and the layer, in their shadows, in the lit haze and before the sun's disc; land that moved with the origin gives another picture
JAGE_TEST(cloud_land, a_moved_flat_origin_leaves_the_clouds_of_the_land_where_they_stand) {
    constexpr jage::schema::Vec3d kBy{517, 300, -313};
    struct Case { const char* name; wk::CloudTier tier; float height, pitch; };
    for (const Case& c : {Case{"the march", wk::CloudTier::Volumetric, 40, 25}, Case{"the layer", wk::CloudTier::Layer, 40, 25}, Case{"the march's shadows", wk::CloudTier::Volumetric, 1000, -35}, Case{"the layer's shadows", wk::CloudTier::Layer, 1000, -35}}) {
        Rig rig;
        if (!rig.open("weather-land-flat-origin-test")) return;
        const rn::RenderSettings s = small(128, 72, 3);
        e::World w;
        const wk::StageEntities st = cloud_stage(rig, w, wk::CaptureWeather::Scattered, c.height, c.pitch);
        wk::Weather& we = *w.get<wk::Weather>(st.weather);
        wk::make_custom(we);
        we.cloud_tier = c.tier;
        we.cloud_altitude = 1500;
        we.cloud_spread = 300;
        we.second_coverage = 0.4f;
        we.second_altitude = 3400;
        we.sun_shadow = wk::SunShadow::Disc;
        w.get<Transform>(st.camera)->position.z = 1800;
        w.get<wk::WeatherZone>(zone_box(w, {-1500, 1500, -1500}, {3000, 6000, 3000}, 400, we))->cloud_altitude = 2100;
        wk::set_cloud_ground(w, two_ridges());
        const e::Entity origin = wk::test::flat_origin(w);
        std::vector<float> before, after, left;
        JAGE_CHECK(converged(rig, w, s, before) && !before.empty());
        const float disc = wk::render_stats(*rig.rnd).sun_disc;
        wk::test::move_flat_origin(w, origin, kBy);
        JAGE_CHECK(converged(rig, w, s, after) && after.size() == before.size());
        const float disc_after = wk::render_stats(*rig.rnd).sun_disc;
        wk::set_cloud_ground(w, two_ridges(kBy.x, kBy.z));
        JAGE_CHECK(converged(rig, w, s, left) && left.size() == before.size());
        if (before.empty() || after.size() != before.size() || left.size() != before.size()) return;
        const auto apart = [&](const std::vector<float>& px) {
            double d = 0, whole = 0;
            for (std::size_t i = 0; i < before.size(); ++i) {
                if (i % 4 == 3) continue;
                d += std::fabs(static_cast<double>(before[i]) - static_cast<double>(px[i]));
                whole += std::fabs(static_cast<double>(before[i]));
            }
            return d / std::max(whole, 1e-6);
        };
        const double moved = apart(after), wrong = apart(left);
        std::printf("    %s across a shift of (517, 300, -313): %.6f of the light apart, the disc %.4f and %.4f; land that moved along %.6f\n", c.name, moved, static_cast<double>(disc), static_cast<double>(disc_after), wrong);
        // land that moved along breaks the limit the moved origin keeps
        JAGE_CHECK(moved < 0.003 && std::fabs(disc - disc_after) < 1e-3f && wrong > 5 * moved && wrong > 0.003);
    }
}

// Acceptance (manual 38, "Cloud types"): seen from above the scattered cumulus' tops differ by cloud
// (a deviation of at least 220 m; 160 m where every heap is as high as the next), and seen from below their bases lie in the cumulus band
JAGE_TEST(cloud_tops, each_cloud_has_its_own_top_and_the_bases_keep_their_band) {
    Rig rig;
    if (!rig.open("weather-cloud-tops-test")) return;
    const rn::RenderSettings s = small(320, 180, 40);
    double stats[2][3] = {};
    for (int view = 0; view < 2; ++view) {
        e::World w;
        const bool down = view == 0;
        const double eye = down ? 9000.0 : 2.0;
        const wk::StageEntities st = cloud_stage(rig, w, wk::CaptureWeather::Scattered, static_cast<float>(eye), down ? -89.0f : 89.0f);
        const std::vector<double> h = hit_heights(rig, w, st, s, eye, down);
        std::vector<double> seen;
        double sum = 0, sq = 0;
        for (const double v : h) {
            if (v < 0) continue;
            seen.push_back(v);
            sum += v; sq += v * v;
        }
        const double n = static_cast<double>(seen.size()), mean = n > 0 ? sum / n : 0, dev = n > 1 ? std::sqrt(std::max(0.0, sq / n - mean * mean)) : 0;
        std::sort(seen.begin(), seen.end());
        stats[view][0] = n; stats[view][1] = dev; stats[view][2] = seen.empty() ? 0 : seen[seen.size() / 2];
        std::printf("%s: %.0f opaque pixels, height mean %.0f m, median %.0f m, deviation %.0f m, 5th percentile %.0f m\n", down ? "tops from 9000 m" : "bases from 2 m", n, mean, stats[view][2], dev,
                    seen.empty() ? 0.0 : seen[seen.size() / 20]);
    }
    // Scattered is cumulus to stratocumulus (types 0.54 to 0.70): bases from 1386 to 1500 m; a first hit from below lies at most the ramp above
    JAGE_CHECK(stats[0][0] > 2000 && stats[1][0] > 2000);
    JAGE_CHECK(stats[0][1] >= 220.0);
    JAGE_CHECK(stats[1][2] >= 1386.0 && stats[1][2] <= 1650.0);
}

// Acceptance (manual 38, "Cloud types"): Storm's cumulonimbus rise as towers, their tops kilometres above the cumulus band, and spread
// into anvils: seen straight down from 14 km, half the first hits lie above 6 km and the anvils hold more than 0.385 of them above 7 km
JAGE_TEST(cloud_storm, storm_clouds_rise_as_towers_and_spread_into_anvils) {
    Rig rig;
    if (!rig.open("weather-cloud-storm-test")) return;
    const rn::RenderSettings s = small(320, 180, 40);
    e::World w;
    const double eye = 14000.0;
    const wk::StageEntities st = cloud_stage(rig, w, wk::CaptureWeather::Storm, static_cast<float>(eye), -89.0f);
    const std::vector<double> h = hit_heights(rig, w, st, s, eye, true);
    std::vector<double> seen;
    for (const double v : h) if (v >= 0) seen.push_back(v);
    if (seen.empty()) { JAGE_CHECK(!seen.empty()); return; }
    std::sort(seen.begin(), seen.end());
    const double median = seen[seen.size() / 2];
    std::size_t high = 0;
    for (const double v : seen) high += v > 7000.0 ? 1u : 0u;
    const double share = static_cast<double>(high) / static_cast<double>(seen.size());
    std::printf("Storm from 14 km: %zu opaque pixels, tops median %.0f m, 75th percentile %.0f m; %.3f of them above 7 km\n", seen.size(), median, seen[seen.size() * 3 / 4], share);
    JAGE_CHECK(seen.size() > 2000 && median > 6000.0);
    JAGE_CHECK(share > 0.385);
}

// Bug: a zone changed the cover and the density but never the type: a Storm zone (type 0.9) over a stratus world, seen straight down from
// 14 km, raises cumulonimbus over its footprint where the world alone keeps the stratus deck
JAGE_TEST(zone_cloud_type, a_storm_zone_raises_cumulonimbus_over_its_footprint_in_a_stratus_world) {
    Rig rig;
    if (!rig.open("weather-zone-cloud-type-test")) return;
    const rn::RenderSettings s = small(320, 180, 40);
    const double eye = 14000.0;
    double median[2] = {}, high[2] = {};
    for (int zone = 0; zone < 2; ++zone) {
        e::World w;
        const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 12, wk::WeatherPreset::Custom, wk::CloudTier::Volumetric);
        wk::Weather& we = *w.get<wk::Weather>(st.weather);
        we.cloud_type = 0;
        we.cloud_coverage = 0.6f;
        we.cloud_density = 0.8f;
        we.cirrus = 0;
        (void)wk::place_camera(w, st, nullptr, wk::CaptureCamera::Stage, -89.0f, 0, static_cast<float>(eye));
        const auto at = w.get<Transform>(st.camera)->position;
        // the footprint 60 km across under the camera, the box below it; its preset's type, cover and density
        if (zone == 1) w.get<wk::WeatherZone>(zone_box(w, {at.x, 1500, at.z}, {60000, 3000, 60000}, 1000, we))->preset = wk::WeatherPreset::Storm;
        const std::vector<double> h = hit_heights(rig, w, st, s, eye, true);
        std::vector<double> seen;
        for (const double v : h) if (v >= 0) seen.push_back(v);
        if (seen.size() < 2000) { JAGE_CHECK(seen.size() >= 2000); return; }
        std::sort(seen.begin(), seen.end());
        median[zone] = seen[seen.size() / 2];
        high[zone] = seen[seen.size() * 9 / 10];
        std::printf("%s: %zu opaque pixels, tops median %.0f m, 90th percentile %.0f m\n", zone == 1 ? "a Storm zone in a stratus world" : "the stratus world", seen.size(), median[zone], high[zone]);
    }
    // the world's types 0 to 0.08 top out at 1568 m; Storm's 0.9 at 1217 m plus 5062 to 7406 m
    JAGE_CHECK(high[0] < 1700.0);
    JAGE_CHECK(median[1] > 4000.0);
}

// Bug: a Custom zone took the Weather's Custom-only type (0.62) instead of the world's resolved one, so a Custom fog zone in a Storm
// world turned its footprint to cumulus; seen straight down from 14 km the Storm's tops stay with the zone
JAGE_TEST(zone_custom_type, a_custom_fog_zone_in_a_storm_world_keeps_the_storm_tops) {
    {
        wk::Weather world;
        world.preset = wk::WeatherPreset::Storm;
        wk::WeatherZone zone;
        zone.preset = wk::WeatherPreset::Custom;
        const float type = wk::zone_weather(zone, world, 0, 1000, false).cloud_type, outside = wk::resolve(world, 0, 1000).cloud_type;
        std::printf("a Custom zone in a Storm world: type %.3f, the world's %.3f\n", static_cast<double>(type), static_cast<double>(outside));
        JAGE_CHECK(type == outside);
    }
    Rig rig;
    if (!rig.open("weather-zone-custom-type-test")) return;
    const rn::RenderSettings s = small(320, 180, 40);
    const double eye = 14000.0;
    double median[2] = {};
    for (int zone = 0; zone < 2; ++zone) {
        e::World w;
        const wk::StageEntities st = cloud_stage(rig, w, wk::CaptureWeather::Storm, static_cast<float>(eye), -89.0f);
        const auto at = w.get<Transform>(st.camera)->position;
        // a clear fog zone 60 km across under the camera, Custom with the Storm's other values
        if (zone == 1) w.get<wk::WeatherZone>(zone_box(w, {at.x, 1500, at.z}, {60000, 3000, 60000}, 1000, *w.get<wk::Weather>(st.weather)))->fog_density = 0.0002f;
        const std::vector<double> h = hit_heights(rig, w, st, s, eye, true);
        std::vector<double> seen;
        for (const double v : h) if (v >= 0) seen.push_back(v);
        if (seen.size() < 2000) { JAGE_CHECK(seen.size() >= 2000); return; }
        std::sort(seen.begin(), seen.end());
        median[zone] = seen[seen.size() / 2];
        std::printf("%s: %zu opaque pixels, tops median %.0f m\n", zone == 1 ? "a Custom fog zone in Storm" : "Storm", seen.size(), median[zone]);
    }
    JAGE_CHECK(median[0] > 6000.0 && median[1] > 6000.0 && std::fabs(median[1] - median[0]) < 200.0);
}

// Bug: the shell spanned the zones in reach, so a zone crossing the reach moved the lean's origin and the shell in one frame; a Storm
// zone behind the camera 1 m inside and 1 m outside the clouds' 120 km reach gives the same bits
JAGE_TEST(zone_reach_shell, a_zone_crossing_the_reach_leaves_the_frame_the_same) {
    Rig rig;
    if (!rig.open("weather-zone-reach-shell-test")) return;
    const rn::RenderSettings s = small(160, 90, 40);
    std::vector<float> px[2];
    std::uint32_t drawn[2] = {};
    for (int k = 0; k < 2; ++k) {
        e::World w;
        const wk::StageEntities st = cloud_stage(rig, w, wk::CaptureWeather::Scattered, 2.0f, 30.0f);
        wk::Weather& we = *w.get<wk::Weather>(st.weather);
        wk::make_custom(we);
        we.fog_density = 0.0005f;
        w.get<rn::Camera>(st.camera)->far_plane = 20000;
        const auto at = w.get<Transform>(st.camera)->position;
        // the box's near face 120 km behind the camera along +z (the view looks along -z), the camera's height inside its band
        const float face = k == 0 ? 119999.0f : 120001.0f;
        w.get<wk::WeatherZone>(zone_box(w, {at.x, at.y, at.z + face + 5000.0f}, {10000, 3000, 10000}, 100, we))->preset = wk::WeatherPreset::Storm;
        JAGE_CHECK(converged(rig, w, s, px[k]));
        drawn[k] = wk::render_stats(*rig.rnd).weather_zones;
    }
    const bool same = !px[0].empty() && px[0] == px[1];
    std::size_t off = 0;
    double far_off = 0;
    for (std::size_t i = 0; i < std::min(px[0].size(), px[1].size()); ++i) if (px[0][i] != px[1][i]) { ++off; far_off = std::max(far_off, std::fabs(static_cast<double>(px[0][i]) - static_cast<double>(px[1][i])) / std::max(static_cast<double>(px[1][i]), 1e-6)); }
    std::printf("a Storm zone 1 m inside and outside the reach: %u and %u zones drawn, the same bits: %s (%zu values differ, by %.5f at most)\n", drawn[0], drawn[1], same ? "yes" : "no", off, far_off);
    JAGE_CHECK(drawn[0] == 1 && drawn[1] == 0 && same);
}

// Bug: the zone record held five rows and no cloud type; the CPU's record carries the type and the clouds' heights into its sixth row, and every shader block
// that holds the records reflects at the size its C++ mirror's static_assert pins; `last` names the row at its end, so its place is pinned too
JAGE_TEST(zone_records, every_mirror_holds_six_rows_and_the_type_round_trips) {
    wk::ResolvedZone z;
    z.weather.cloud_type = 0.9f;
    z.weather.cloud_coverage = 0.7f;
    z.weather.cloud_density = 0.6f;
    z.weather.rain = 0.3f;
    z.weather.cloud_altitude = 1700.0f;
    z.weather.cloud_terrain = 0.6f;
    z.weather.cloud_peaks = 0.2f;
    float f[wk::kZoneRecordFloats];
    wk::zone_record(z, 3.0f, f);
    static_assert(sizeof(rn::WeatherZoneGpu) == sizeof f, "the record is the GPU's zone");
    rn::WeatherZoneGpu g;
    std::memcpy(&g, f, sizeof g);
    JAGE_CHECK(g.clouds[0] == 0.9f && g.clouds[1] == 1700.0f && g.clouds[2] == 0.6f && g.clouds[3] == 0.2f);
    JAGE_CHECK(g.values[1] == 0.7f && g.values[2] == 0.6f && g.values[3] == 0.3f && g.extent[2] == 3.0f);
    struct Mirror { const char* file; const char* entry; jage::shaders::Stage stage; const char* block; std::uint32_t bytes; const char* last = nullptr; };
    constexpr Mirror kMirrors[] = {
        {"weather/clouds.slang", "fsMarch", jage::shaders::Stage::Fragment, "gCloud", 2752},
        {"weather/rain.slang", "vsMain", jage::shaders::Stage::Vertex, "gRain", 1968},
        {"water/ocean.slang", "vsFrontDepth", jage::shaders::Stage::Vertex, "gWaterPass", 2592},
        {"renderer/water.slang", "vsMain", jage::shaders::Stage::Vertex, "gWater", 2384},
        {"renderer/decal.slang", "vsDecal", jage::shaders::Stage::Vertex, "gCamera", 4976, "prev_wind_way"},
    };
    for (const Mirror& m : kMirrors) {
        for (const jage::shaders::Target target : {jage::shaders::Target::Spirv, jage::shaders::Target::Metal, jage::shaders::Target::Hlsl}) {
            jage::shaders::CompileRequest req;
            const std::string lib = jage::shaders::engine_library_path();
            req.source_path = jage::platform::join(lib, m.file);
            req.search_paths = {jage::platform::join(lib, "rhi"), jage::platform::join(lib, "renderer")};
            req.entry = m.entry;
            req.stage = m.stage;
            req.target = target;
            const jage::shaders::CompileResult r = jage::shaders::compile(req);
            std::uint32_t size = 0;
            for (const jage::shaders::Binding& b : r.bindings)
                if (b.name == m.block) size = b.size;
            const std::string_view name = jage::shaders::target_name(target);
            std::printf("%s %s %.*s: %u bytes (the C++ mirror %u)%s%.300s\n", m.file, m.block, static_cast<int>(name.size()), name.data(), size, m.bytes, r.ok ? "" : ", not compiled: ", r.diagnostics.c_str());
            JAGE_CHECK(r.ok && size == m.bytes);
            if (m.last == nullptr || target == jage::shaders::Target::Spirv) continue;
            const std::string_view text(reinterpret_cast<const char*>(r.code.data()), r.code.size());
            const std::size_t at = text.find(m.last), end = text.find(';', at), next = text.find_first_not_of("; \r\n\t", end);
            JAGE_CHECK(at != std::string_view::npos && next != std::string_view::npos && text[next] == '}');
        }
    }
}

// mean luminance of the pixels the clouds change, and the 99.5th percentile of their luminance difference after a 3 x 3 box, between two frames
void step_error(const std::vector<float>& a, const std::vector<float>& ref, const std::vector<float>& bare, std::uint32_t w, std::uint32_t h, double& mean, double& p995, double& typical) {
    const auto lum = [&](const std::vector<float>& f, std::uint32_t x, std::uint32_t y) { const float* t = texel(f, w, x, y); return 0.2126 * static_cast<double>(t[0]) + 0.7152 * static_cast<double>(t[1]) + 0.0722 * static_cast<double>(t[2]); };
    std::vector<double> diffs;
    double sum = 0;
    for (std::uint32_t y = 1; y + 1 < h; ++y)
        for (std::uint32_t x = 1; x + 1 < w; ++x) {
            if (std::fabs(lum(ref, x, y) - lum(bare, x, y)) < 0.01 * std::max(lum(bare, x, y), 1e-3)) continue;
            double da = 0, dr = 0;
            for (std::uint32_t k = 0; k < 9; ++k) { da += lum(a, x + k % 3 - 1, y + k / 3 - 1); dr += lum(ref, x + k % 3 - 1, y + k / 3 - 1); }
            diffs.push_back(std::fabs(da - dr) / 9.0);
            sum += lum(ref, x, y);
        }
    mean = diffs.empty() ? 0 : sum / static_cast<double>(diffs.size());
    if (diffs.empty()) { p995 = 1e9; return; }
    std::sort(diffs.begin(), diffs.end());
    p995 = diffs[std::min(diffs.size() - 1, diffs.size() * 995 / 1000)];
    typical = diffs[diffs.size() / 2];
    std::printf("boxed difference percentiles 90 %.5f, 95 %.5f, 98 %.5f, 99 %.5f over %zu cloud pixels\n", diffs[diffs.size() * 90 / 100], diffs[diffs.size() * 95 / 100], diffs[diffs.size() * 98 / 100], diffs[diffs.size() * 99 / 100], diffs.size());
}

// the ground's luminance in the middle half of the view: its mean, and the quantiles 5 and 95 over that
struct Ground { double lo = 0, hi = 0, mean = 0; };
Ground ground_of(const std::vector<float>& p, const rn::RenderSettings& s) {
    std::vector<double> v;
    for (std::uint32_t y = s.height / 4; y < s.height * 3 / 4; ++y)
        for (std::uint32_t x = s.width / 4; x < s.width * 3 / 4; ++x) v.push_back(static_cast<double>(luminance(&p[(std::size_t{y} * s.width + x) * 4])));
    std::sort(v.begin(), v.end());
    Ground g;
    for (const double l : v) g.mean += l;
    g.mean /= static_cast<double>(v.size());
    g.lo = v[v.size() / 20] / std::max(g.mean, 1e-9);
    g.hi = v[v.size() * 19 / 20] / std::max(g.mean, 1e-9);
    return g;
}

namespace {
bool takes_cloud_shadows(Rig& rig) {
    if (rn::Renderer::cloud_shadow_capable(*rig.dev)) return true;
    std::printf("    skipped: the device reads no shadow map of the clouds\n");
    return false;
}
}  // namespace

// Acceptance (manual 38, "Cloud shadows"): Scattered at noon shadows the ground in patches; off, the dimmed sun lights it evenly
JAGE_TEST(cloud_shadow, the_clouds_shadow_the_ground_and_off_dims_the_sun_evenly) {
    Rig rig;
    if (!rig.open("weather-cloud-shadow-test")) return;
    rn::RenderSettings s = small(320, 180, 40);
    e::World w;
    (void)cloud_stage(rig, w, wk::CaptureWeather::Scattered, 300.0f, -35.0f, 12.0);
    std::vector<float> px[2];
    wk::RenderStats rs[2];
    for (int on = 0; on < 2; ++on) {
        s.cloud_shadows = on == 1;
        JAGE_CHECK(converged(rig, w, s, px[on]));
        rs[on] = wk::render_stats(*rig.rnd);
    }
    if (px[0].empty() || px[1].empty()) return;
    const Ground g[2] = {ground_of(px[0], s), ground_of(px[1], s)};
    std::printf("ground from 300 m: off 5th %.4f 95th %.4f of the mean %.5f; on 5th %.4f 95th %.4f of the mean %.5f; map %u / %u texels\n", g[0].lo, g[0].hi, g[0].mean, g[1].lo, g[1].hi, g[1].mean,
                rs[0].cloud_shadow, rs[1].cloud_shadow);
    JAGE_CHECK(rs[0].cloud_shadow == 0 && rs[1].cloud_shadow > 0);
    JAGE_CHECK(g[0].hi / std::max(g[0].lo, 1e-9) < 1.2);
    JAGE_CHECK(g[1].hi / std::max(g[1].lo, 1e-9) > 1.6);
}

// Acceptance (manual 38, "Cloud shadows"): at Low the cloud layer shadows the ground in patches too, and under its closed deck the ground
// keeps the light of the even dimming, over 25 spots 4 km apart
JAGE_TEST(cloud_shadow, the_layer_shadows_the_ground_at_low) {
    Rig rig;
    if (!rig.open("weather-layer-shadow-test")) return;
    const bool capable = rn::Renderer::cloud_shadow_capable(*rig.dev);
    rn::RenderSettings s = small(320, 180, 40);
    s.water_weather_tier = rn::WaterWeatherTier::Low;
    {
        e::World w;
        const wk::StageEntities st = cloud_stage(rig, w, wk::CaptureWeather::Scattered, 300.0f, -35.0f, 12.0);
        w.get<wk::Weather>(st.weather)->cloud_tier = wk::CloudTier::Auto;
        Ground g[2];
        std::uint32_t map[2] = {};
        for (int on = 0; on < 2; ++on) {
            s.cloud_shadows = on == 1;
            std::vector<float> px;
            JAGE_CHECK(converged(rig, w, s, px, 2));
            if (px.empty()) return;
            g[on] = ground_of(px, s);
            JAGE_CHECK(wk::render_stats(*rig.rnd).layer_clouds);
            map[on] = wk::render_stats(*rig.rnd).cloud_shadow;
        }
        std::printf("low, scattered from 300 m: 95th over 5th percentile off %.3f, on %.3f, the mean on %.3f of off; map %u / %u texels\n", g[0].hi / std::max(g[0].lo, 1e-9), g[1].hi / std::max(g[1].lo, 1e-9),
                    g[1].mean / std::max(g[0].mean, 1e-9), map[0], map[1]);
        JAGE_CHECK(map[0] == 0 && map[1] == (capable ? 192u : 0u));
        JAGE_CHECK(g[0].hi / std::max(g[0].lo, 1e-9) < 1.2);
        if (capable) JAGE_CHECK(g[1].hi / std::max(g[1].lo, 1e-9) > 1.6);
    }
    s.width = 64;
    s.height = 36;
    e::World w;
    const wk::StageEntities st = cloud_stage(rig, w, wk::CaptureWeather::Overcast, 300.0f, -35.0f, 12.0);
    w.get<wk::Weather>(st.weather)->cloud_tier = wk::CloudTier::Auto;
    double mean[2] = {};
    for (int on = 0; on < 2; ++on) {
        s.cloud_shadows = on == 1;
        for (int k = 0; k < 25; ++k) {
            w.get<Transform>(st.camera)->position.x = static_cast<float>(k % 5 - 2) * 4000.0f;
            w.get<Transform>(st.camera)->position.z = static_cast<float>(k / 5 - 2) * 4000.0f;
            std::vector<float> px;
            JAGE_CHECK(converged(rig, w, s, px, 2));
            if (px.empty()) return;
            mean[on] += ground_of(px, s).mean / 25.0;
        }
    }
    std::printf("low, overcast: the ground's mean light off %.5f, on %.5f, %.3f times\n", mean[0], mean[1], mean[1] / std::max(mean[0], 1e-9));
    JAGE_CHECK(std::fabs(mean[1] / std::max(mean[0], 1e-9) - 1.0) < 0.25);
}

// what a frame changed: the picture's mean absolute luminance change over its mean without the two rows of pixels that change most, where the
// ground's far edge moves a row
double frame_change(const std::vector<float>& last, const std::vector<float>& px, std::uint32_t width) {
    std::vector<double> moved;
    double mean = 0;
    for (std::size_t k = 0; k < px.size(); k += 4) {
        moved.push_back(std::fabs(static_cast<double>(luminance(&px[k]) - luminance(&last[k]))));
        mean += static_cast<double>(luminance(&px[k]));
    }
    const auto rest = moved.end() - 2 * static_cast<std::ptrdiff_t>(width);
    std::nth_element(moved.begin(), rest, moved.end());
    return std::accumulate(moved.begin(), rest, 0.0) / std::max(mean, 1e-9);
}
// the frame that changes most over the median of the 61 around it, a thousandth at least: a pop stands at three times and more
struct Pop { double worst = 0, worst_change = 0, largest = 0, median = 0; std::size_t frame = 0; };
Pop worst_pop(const std::vector<double>& change) {
    Pop out;
    for (std::size_t i = 0; i < change.size(); ++i) {
        std::vector<double> around;
        for (std::size_t j = i >= 30 ? i - 30 : 0; j < std::min(change.size(), i + 31); ++j) if (j != i) around.push_back(change[j]);
        if (around.empty()) continue;
        std::nth_element(around.begin(), around.begin() + static_cast<std::ptrdiff_t>(around.size() / 2), around.end());
        const double median = around[around.size() / 2], ratio = change[i] / std::max(median, 1e-3);
        out.largest = std::max(out.largest, change[i]);
        if (ratio > out.worst) { out.worst = ratio; out.worst_change = change[i]; out.median = median; out.frame = i; }
    }
    return out;
}

// how far one picture's ground stands from another's in its middle, in parts of the second's light
double ground_apart(const std::vector<float>& a, const std::vector<float>& b, const rn::RenderSettings& s) {
    double d = 0, sum = 0;
    for (std::uint32_t y = s.height / 4; y < s.height * 3 / 4; ++y)
        for (std::uint32_t x = s.width / 4; x < s.width * 3 / 4; ++x) {
            const double la = static_cast<double>(luminance(texel(a, s.width, x, y))), lb = static_cast<double>(luminance(texel(b, s.width, x, y)));
            d += std::fabs(la - lb);
            sum += lb;
        }
    return d / std::max(sum, 1e-9);
}

// Acceptance (manual 38, "Cloud shadows"): the wind carries the layer's shadow map, so 40 s of a 10 m/s wind draw no second one, the ground
// then lies in the shadows a renderer started at that moment draws, and the map after 512 m of wind comes without a jump
JAGE_TEST(cloud_shadow, the_wind_moves_the_layers_map_without_a_new_one) {
    rn::RenderSettings s = small(320, 180, 10);
    s.water_weather_tier = rn::WaterWeatherTier::Low;
    const auto stage = [&](Rig& rig, e::World& w) {
        const wk::StageEntities st = cloud_stage(rig, w, wk::CaptureWeather::Scattered, 300.0f, -35.0f, 12.0);
        wk::Weather& we = *w.get<wk::Weather>(st.weather);
        wk::make_custom(we);
        we.cloud_tier = wk::CloudTier::Auto;
        we.wind_speed = 10;
        we.wind_direction = 0;
    };
    std::vector<float> first, last, fresh;
    std::vector<double> change;
    std::uint32_t draws = 0;
    {
        Rig rig;
        if (!rig.open("weather-layer-shadow-wind-test")) return;
        if (!takes_cloud_shadows(rig)) return;
        e::World w;
        stage(rig, w);
        JAGE_CHECK(converged(rig, w, s, first, 2));
        for (int k = 1; k <= 80; ++k) {
            s.time_seconds = 10.0 + 0.5 * k;
            JAGE_CHECK(draw(rig, w, s, last));
        }
        draws = wk::render_stats(*rig.rnd).layer_shadow_draws;
        // 60 to 63.5 s: 500 to 535 m from where the first map stood, the step after 512 m and its fade
        std::vector<float> px, before;
        for (int k = 0; k <= 240; ++k) {
            s.time_seconds = 59.5 + k / 60.0;
            JAGE_CHECK(draw(rig, w, s, px));
            if (k > 30) change.push_back(frame_change(before, px, s.width));
            before = px;
        }
        s.time_seconds = 50.0;
    }
    {
        Rig rig;
        if (!rig.open("weather-layer-shadow-wind-test")) return;
        e::World w;
        stage(rig, w);
        JAGE_CHECK(converged(rig, w, s, fresh, 2));
    }
    if (first.empty() || last.empty() || fresh.empty()) return;
    const double moved = ground_apart(first, last, s), off = ground_apart(last, fresh, s);
    const Pop pop = worst_pop(change);
    std::printf("the layer's shadows over 40 s of wind: the ground moved by %.4f of its light, %.4f from a fresh renderer's; %u maps drawn; past 512 m the worst frame changes %.3f%% of the picture, %.2f times the frames around it\n", moved, off,
                draws, pop.worst_change * 100, pop.worst);
    JAGE_CHECK(draws == 1);
    JAGE_CHECK(moved > 0.05 && off < 0.3 * moved);
    JAGE_CHECK(pop.worst > 0 && pop.worst < 3.0);
}

// Bug: a new middle of the layer's map showed all of itself in one frame. Acceptance (manual 38, "Cloud shadows"): it fades in over a second at
// any frame rate; a teleport and a history reset take it at once
JAGE_TEST(cloud_shadow, a_step_of_the_layers_map_fades_in_and_a_cut_takes_it_at_once) {
    rn::RenderSettings s = small(320, 180, 10);
    s.water_weather_tier = rn::WaterWeatherTier::Low;
    Rig rig;
    if (!rig.open("weather-layer-shadow-fade-test")) return;
    if (!takes_cloud_shadows(rig)) return;
    e::World w;
    const wk::StageEntities st = cloud_stage(rig, w, wk::CaptureWeather::Scattered, 300.0f, -35.0f, 12.0);
    wk::Weather& we = *w.get<wk::Weather>(st.weather);
    wk::make_custom(we);
    we.cloud_tier = wk::CloudTier::Auto;
    we.wind_speed = 0;
    std::vector<float> px;
    const auto run = [&](int frames, double rate) {
        for (int k = 0; k < frames; ++k) {
            s.time_seconds += 1.0 / rate;
            JAGE_CHECK(draw(rig, w, s, px));
        }
        return px;
    };
    // two moves of 300 m, each too short for a teleport, bring the camera 600 m from the map's middle
    const auto step = [&](double rate) {
        for (int k = 0; k < 2; ++k) {
            w.get<Transform>(st.camera)->position.x += 300;
            (void)run(1, rate);
        }
        return px;
    };
    JAGE_CHECK(converged(rig, w, s, px, 2));
    if (px.empty()) return;
    const std::vector<float> first = step(60), half = run(29, 60), ended = run(45, 60);
    const double whole = ground_apart(first, ended, s), share = ground_apart(half, ended, s) / std::max(whole, 1e-9);
    (void)step(15);
    const std::vector<float> slow = run(15, 15);
    const double after = ground_apart(slow, run(15, 15), s);
    w.get<Transform>(st.camera)->position.x += 3000;
    const std::vector<float> there = run(1, 60);
    const double teleport = ground_apart(there, run(90, 60), s);
    (void)step(60);
    (void)run(10, 60);
    wk::reset_cloud_history(*rig.rnd);
    const std::vector<float> still = run(1, 60);
    const double reset = ground_apart(still, run(90, 60), s);
    std::printf("a step of the layer's map moves the ground by %.4f of its light, half a second later %.2f of that is left; a second later at 15 frames a second %.5f, right after a teleport %.5f, after a reset %.5f\n", whole, share, after, teleport, reset);
    JAGE_CHECK(whole > 0.01 && share > 0.35 && share < 0.65);
    JAGE_CHECK(after < 0.1 * whole && teleport < 0.1 * whole && reset < 0.1 * whole);
}

// Bug: the frames between two steps of a simulation counted for the fade beside the steps, so it was over in 0.4 s at 120 frames a second, and a view
// at rest stopped drawing inside it. Acceptance (manual 38, "Cloud shadows"): a second at any frame rate, and unsettled until its end
JAGE_TEST(cloud_shadow, a_fade_takes_a_second_between_the_steps_of_a_simulation_and_ends_in_a_view_at_rest) {
    rn::RenderSettings s = small(160, 90, 10);
    s.water_weather_tier = rn::WaterWeatherTier::Low;
    Rig rig;
    if (!rig.open("weather-layer-shadow-clock-test")) return;
    if (!takes_cloud_shadows(rig)) return;
    e::World w;
    const wk::StageEntities st = cloud_stage(rig, w, wk::CaptureWeather::Scattered, 300.0f, -35.0f, 12.0);
    wk::Weather& we = *w.get<wk::Weather>(st.weather);
    wk::make_custom(we);
    we.cloud_tier = wk::CloudTier::Auto;
    we.wind_speed = 0;
    std::vector<float> px;
    const auto share = [&] { return wk::render_stats(*rig.rnd).cloud_shadow_share; };
    const auto step = [&] {
        for (int k = 0; k < 2; ++k) {
            w.get<Transform>(st.camera)->position.x += 300;
            s.time_seconds += 1.0 / 30.0;
            JAGE_CHECK(draw(rig, w, s, px));
        }
    };
    JAGE_CHECK(converged(rig, w, s, px, 2) && share() == 1);
    for (const int frames : {1, 4, 8}) {
        step();
        JAGE_CHECK(share() < 1);
        const double from = s.time_seconds;
        for (int k = 0; k < 90 && share() < 1; ++k) {
            for (int f = 1; f < frames; ++f) JAGE_CHECK(draw(rig, w, s, px));
            s.time_seconds += 1.0 / 30.0;
            JAGE_CHECK(draw(rig, w, s, px));
        }
        std::printf("    %d frames a step at 30 steps a second: the fade takes %.3f s\n", frames, s.time_seconds - from);
        JAGE_CHECK(s.time_seconds - from > 0.9 && s.time_seconds - from < 1.1);
    }
    step();
    const bool draws_on = share() < 1 && rig.rnd->unsettled();
    int rest = 0;
    for (; rest < 400 && rig.rnd->unsettled(); ++rest) JAGE_CHECK(draw(rig, w, s, px));
    std::printf("    a view at rest: drawn for %d more frames, the new map's share %.3f\n", rest, static_cast<double>(share()));
    JAGE_CHECK(draws_on && share() == 1 && rest <= 150);
}

// A Flat world's origin that moves takes the clouds' map along: the ground keeps its shadows in the frame of the move and in those after it
JAGE_TEST(cloud_shadow, a_moved_flat_origin_leaves_the_shadows_where_they_lie) {
    for (const wk::CloudTier tier : {wk::CloudTier::Volumetric, wk::CloudTier::Layer}) {
        rn::RenderSettings s = small(320, 180, 10);
        Rig rig;
        if (!rig.open("weather-shadow-flat-origin-test")) return;
        if (!rn::Renderer::cloud_shadow_capable(*rig.dev)) return;
        e::World w;
        const wk::StageEntities st = cloud_stage(rig, w, wk::CaptureWeather::Scattered, 300.0f, -35.0f, 12.0);
        wk::Weather& we = *w.get<wk::Weather>(st.weather);
        wk::make_custom(we);
        we.cloud_tier = tier;
        we.wind_speed = 0;
        const e::Entity origin = wk::test::flat_origin(w);
        std::vector<float> px;
        JAGE_CHECK(converged(rig, w, s, px));
        if (px.empty()) return;
        const std::vector<float> before = px;
        // how far the worst of some frames lies from the picture before the move
        const auto worst_of = [&](int frames) {
            double worst = 0;
            for (int k = 0; k < frames; ++k) {
                s.time_seconds += 1.0 / 60.0;
                JAGE_CHECK(draw(rig, w, s, px));
                worst = std::max(worst, ground_apart(px, before, s));
            }
            return worst;
        };
        const double standing = worst_of(10);
        wk::test::move_flat_origin(w, origin, {400, 0, -300});
        const double moved = worst_of(45);
        std::printf("    %s: the ground's light is off by %.5f at most over 10 frames that stand and by %.5f over 45 after the move\n", tier == wk::CloudTier::Layer ? "layer" : "volumetric", standing, moved);
        JAGE_CHECK(moved < 0.02);
    }
}

// Acceptance (manual 38, "The march's forms"): a sky without a second layer, or without the land and a spread either, marches without their reads
// and draws what the whole form draws, the clouds' shadows on the ground among it
JAGE_TEST(cloud_land, a_sky_leaves_out_of_the_march_what_it_has_none_of) {
    namespace sh = jage::shaders;
    std::size_t reads[3] = {}, views[3] = {};
    for (std::size_t form = 0; form < 3; ++form) {
        sh::CompileRequest req;
        const std::string lib = sh::engine_library_path();
        req.source_path = jage::platform::join(lib, "weather/clouds.slang");
        req.search_paths = {jage::platform::join(lib, "rhi"), jage::platform::join(lib, "renderer")};
        req.entry = "fsMarch";
        req.stage = sh::Stage::Fragment;
        req.target = sh::Target::Metal;
        if (form > 0) req.defines = {form == 1 ? "JAGE_CLOUD_LAND=1" : "JAGE_CLOUD_LAND=0", "JAGE_CLOUD_SECOND=0"};
        const sh::CompileResult r = sh::compile(req);
        JAGE_CHECK(r.ok);
        const std::string_view text(reinterpret_cast<const char*>(r.code.data()), r.code.size());
        for (std::size_t at = text.find(".sample("); at != std::string_view::npos; at = text.find(".sample(", at + 1)) ++reads[form];
        for (const std::string_view view : {"air_heights_0.z) == 4U", "air_heights_0.z) == 5U"})
            for (std::size_t at = text.find(view); at != std::string_view::npos; at = text.find(view, at + 1)) ++views[form];
    }
    std::printf("    texture reads in the march's text: whole %zu, without a second layer %zu, without the land either %zu; branches of the views that count %zu, %zu, %zu\n", reads[0], reads[1], reads[2], views[0], views[1], views[2]);
    JAGE_CHECK(reads[0] >= reads[1] && reads[1] > reads[2] && reads[2] > 0);
    JAGE_CHECK(views[0] > 0 && views[1] == 0 && views[2] == 0);
    struct Sky { const char* name; float spread, second; std::uint32_t form; };
    constexpr Sky kSkies[] = {{"a plain sky", 0, 0, 2}, {"a spread", 400, 0, 1}, {"a spread and a second layer", 400, 0.5f, 0}};
    for (const Sky& sky : kSkies) {
        for (const bool down : {false, true}) {
            Rig rig;
            if (!rig.open("weather-cloud-forms-test")) return;
            const rn::RenderSettings s = small(128, 72, 3);
            e::World w;
            const wk::StageEntities st = cloud_stage(rig, w, wk::CaptureWeather::Scattered, down ? 1000.0f : 40.0f, down ? -35.0f : 25.0f);
            wk::Weather& we = *w.get<wk::Weather>(st.weather);
            wk::make_custom(we);
            we.cloud_tier = wk::CloudTier::Volumetric;
            we.cloud_spread = sky.spread;
            we.second_coverage = sky.second;
            std::vector<float> small_form, whole_form;
            JAGE_CHECK(converged(rig, w, s, small_form) && !small_form.empty());
            const std::uint32_t took = wk::render_stats(*rig.rnd).cloud_march_form;
            wk::set_cloud_whole_form(*rig.rnd, true);
            JAGE_CHECK(converged(rig, w, s, whole_form) && whole_form.size() == small_form.size());
            JAGE_CHECK(took == sky.form && wk::render_stats(*rig.rnd).cloud_march_form == 0);
            if (small_form.empty() || whole_form.size() != small_form.size()) return;
            double apart = 0, whole = 0;
            for (std::size_t i = 0; i < whole_form.size(); ++i) {
                if (i % 4 == 3) continue;
                apart += std::fabs(static_cast<double>(whole_form[i]) - static_cast<double>(small_form[i]));
                whole += std::fabs(static_cast<double>(whole_form[i]));
            }
            std::printf("    %s, %s: form %u, %.6f of the light from the whole form\n", sky.name, down ? "the ground" : "the sky", took, apart / std::max(whole, 1e-6));
            JAGE_CHECK(apart < 0.0005 * whole);
        }
    }
}

// Acceptance (manual 38, "The land worked out once"): what the land makes of a sky is worked out when the land, the weather or the moisture moved
// on, and by no camera and no frame of a sky at rest.
JAGE_TEST(cloud_land, the_land_is_worked_out_once_until_it_or_the_sky_changes) {
    Rig rig;
    if (!rig.open("weather-cloud-land-once-test")) return;
    rn::RenderSettings s = small(96, 54, 3);
    e::World w;
    const wk::StageEntities st = cloud_stage(rig, w, wk::CaptureWeather::Scattered, 40.0f, 25.0f);
    wk::Weather& we = *w.get<wk::Weather>(st.weather);
    wk::make_custom(we);
    we.cloud_tier = wk::CloudTier::Volumetric;
    we.wind_speed = 0;
    std::vector<float> px;
    const auto drawn = [&](double seconds, int frames) {
        const std::uint32_t before = wk::render_stats(*rig.rnd).cloud_land_draws;
        for (int f = 0; f < frames; ++f) {
            s.time_seconds += seconds / frames;
            JAGE_CHECK(draw(rig, w, s, px));
        }
        return wk::render_stats(*rig.rnd).cloud_land_draws - before;
    };
    const std::uint32_t level = drawn(0, 2);
    wk::set_cloud_ground(w, two_ridges());
    const std::uint32_t first = drawn(0, 3);
    w.get<Transform>(st.camera)->position.x += 900;
    const std::uint32_t moved = drawn(0, 3);
    we.cloud_coverage += 0.1f;
    const std::uint32_t covered = drawn(0, 3);
    we.wind_speed = 10;
    (void)drawn(0, 3);
    const std::uint32_t windy = drawn(1, 60);
    std::printf("    drawn over level country %u, with the land %u, for another camera %u, for more cover %u, in 60 frames of a 10 m/s wind %u\n", level, first, moved, covered, windy);
    JAGE_CHECK(level == 0 && first == 1 && moved == 0 && covered == 1 && windy > 0 && windy < 40);
}

constexpr double kBlockApart = 0.03;
constexpr double kSpansLook = 0.9;  // of the places whole rays look at: most of them lie in clouds, which the spans keep
// the most that a block of 8 x 8 pixels of two pictures lies apart, as a share of the second one's mean light: a cloud that is missing, not the march's noise
double worst_block(const std::vector<float>& a, const std::vector<float>& b, std::uint32_t width) {
    if (a.size() != b.size() || a.empty()) return 1e9;
    const std::size_t height = a.size() / 4 / width;
    double worst = 0, whole = 0;
    for (std::size_t i = 0; i < b.size(); i += 4) whole += static_cast<double>(b[i] + b[i + 1] + b[i + 2]) * 4 / static_cast<double>(b.size());
    for (std::size_t y = 0; y + 8 <= height; y += 8)
        for (std::size_t x = 0; x + 8 <= width; x += 8) {
            double off = 0;
            for (std::size_t k = 0; k < 64; ++k) {
                const std::size_t t = ((y + k / 8) * width + x + k % 8) * 4;
                off += static_cast<double>((a[t] + a[t + 1] + a[t + 2]) - (b[t] + b[t + 1] + b[t + 2])) / 64;
            }
            worst = std::max(worst, std::fabs(off));
        }
    return worst / std::max(whole, 1e-6);
}

// what the march's jitter leaves in a settled picture: the worst block between three pictures of one way through the clouds, 64 frames apart
double own_scatter(Rig& rig, e::World& w, const rn::RenderSettings& s, bool spans) {
    std::vector<float> px[3];
    wk::set_cloud_spans(*rig.rnd, spans);
    JAGE_CHECK(converged(rig, w, s, px[0]));
    for (int k = 1; k < 3; ++k)
        for (std::uint32_t f = 0; f < 2 * wk::kCloudConvergedFrames; ++f) JAGE_CHECK(draw(rig, w, s, px[k]));
    return std::max({worst_block(px[0], px[1], s.width), worst_block(px[0], px[2], s.width), worst_block(px[1], px[2], s.width)});
}

// the most a pixel holds of what the whole rays find outside their spans, over `frames` of jitter: 0 where no tile lies wrong
float lost_clouds(Rig& rig, e::World& w, const rn::RenderSettings& s, std::uint32_t frames) {
    std::vector<float> px;
    float most = 0;
    wk::set_cloud_debug(*rig.rnd, wk::CloudDebug::Lost);
    wk::reset_cloud_history(*rig.rnd);
    for (std::uint32_t f = 0; f < frames; ++f) {
        JAGE_CHECK(draw(rig, w, s, px) && !px.empty());
        std::size_t marched = 0;
        for (std::size_t i = 0; i < px.size(); i += 4) { most = std::max(most, px[i]); marched += px[i + 1] > 0.5f ? 1u : 0u; }
        JAGE_CHECK(marched > px.size() / 16);
    }
    wk::set_cloud_debug(*rig.rnd, wk::CloudDebug::Off);
    return most;
}

// Acceptance (manual 38, "The spans of a ray"): no cloud a whole ray finds lies outside its spans, within them the march looks at fewer places
// and draws the same clouds, over level country, over land, with a spread and with grown storm clouds
JAGE_TEST(cloud_land, the_march_looks_only_where_the_tiles_hold_clouds) {
    // a broken sky over land or with a spread has empty ways to save; under a closed one every ray meets the clouds at once and may only look
    // at no more, and over level country no tiles are drawn
    struct Sky { const char* name; bool land; float spread; wk::CaptureWeather weather; double most; };
    constexpr Sky kSkies[] = {{"level country", false, 0, wk::CaptureWeather::Scattered, 1.02}, {"a spread", false, 500, wk::CaptureWeather::Scattered, kSpansLook}, {"two ridges", true, 0, wk::CaptureWeather::Scattered, kSpansLook},
                              {"storm clouds over two ridges", true, 0, wk::CaptureWeather::Storm, 1.02}, {"a deck over two ridges", true, 0, wk::CaptureWeather::Overcast, 1.02}};
    for (const Sky& sky : kSkies) {
        Rig rig;
        if (!rig.open("weather-cloud-tiles-test")) return;
        if (rig.dev->capabilities().binding == jage::rhi::BindingModel::TextureSlots) {
            std::printf("    textures bound by slots: the march takes the whole ray\n");
            return;
        }
        const rn::RenderSettings s = small(160, 90, 3);
        e::World w;
        const wk::StageEntities st = cloud_stage(rig, w, sky.weather, 40.0f, 14.0f);
        wk::Weather& we = *w.get<wk::Weather>(st.weather);
        wk::make_custom(we);
        we.cloud_tier = wk::CloudTier::Volumetric;
        if (sky.weather == wk::CaptureWeather::Scattered) we.cloud_coverage = 0.42f;
        we.cloud_spread = sky.spread;
        we.wind_speed = we.rain = 0;  // rain falls before the count's picture too
        if (sky.land) wk::set_cloud_ground(w, two_ridges());
        std::vector<float> px[2], steps[2];
        double looked[2] = {};
        for (int k = 0; k < 2; ++k) {
            wk::set_cloud_spans(*rig.rnd, k == 0);
            JAGE_CHECK(converged(rig, w, s, px[k]) && !px[k].empty() && wk::render_stats(*rig.rnd).cloud_spans == (k == 0 && (sky.land || sky.spread > 0)));
            wk::set_cloud_debug(*rig.rnd, wk::CloudDebug::Steps);
            JAGE_CHECK(converged(rig, w, s, steps[k], 4) && steps[k].size() == px[k].size());
            wk::set_cloud_debug(*rig.rnd, wk::CloudDebug::Off);
            for (std::size_t i = 0; i < steps[k].size(); i += 4) looked[k] += static_cast<double>(steps[k][i]) * 400.0 / static_cast<double>(steps[k].size());
        }
        if (px[0].empty() || px[0].size() != px[1].size()) return;
        wk::set_cloud_spans(*rig.rnd, true);
        const float lost = lost_clouds(rig, w, s, 8);
        double apart = 0, whole = 0;
        for (std::size_t i = 0; i < px[0].size(); ++i) {
            if (i % 4 == 3) continue;
            apart += std::fabs(static_cast<double>(px[0][i]) - static_cast<double>(px[1][i]));
            whole += static_cast<double>(px[1][i]);
        }
        const double share = apart / std::max(whole, 1e-6), block = worst_block(px[0], px[1], 160);
        std::printf("    %s: %.1f places a pixel with the spans, %.1f without, %g lost, %.5f of the light apart, the worst block %.4f\n", sky.name, looked[0], looked[1], static_cast<double>(lost), share, block);
        JAGE_CHECK(looked[1] > 1.0 && looked[0] < sky.most * looked[1] && (sky.land || sky.spread > 0 || wk::render_stats(*rig.rnd).cloud_tile_draws == 0));
        double most = kBlockApart;
        if (block >= most) {  // no more than either way through the clouds lies from itself in this sky on this device
            const double own[2] = {own_scatter(rig, w, s, true), own_scatter(rig, w, s, false)};
            most = 1.25 * std::max(own[0], own[1]);
            std::printf("      64 and 128 frames on the spans lie %.4f from themselves in their worst block, whole rays %.4f\n", own[0], own[1]);
        }
        JAGE_CHECK(lost == 0 && share < 0.01 && block < most);
    }
}

// Acceptance (manual 38, "The spans of a ray"): tiles told to be empty take their cloud out of the picture, and the count of what is lost sees it
JAGE_TEST(cloud_land, tiles_told_to_be_empty_take_their_cloud_out_of_the_picture) {
    Rig rig;
    if (!rig.open("weather-cloud-tile-empty-test")) return;
    if (rig.dev->capabilities().binding == jage::rhi::BindingModel::TextureSlots) return;
    const rn::RenderSettings s = small(160, 90, 3);
    e::World w;
    const wk::StageEntities st = cloud_stage(rig, w, wk::CaptureWeather::Scattered, 40.0f, 14.0f);
    wk::Weather& we = *w.get<wk::Weather>(st.weather);
    wk::make_custom(we);
    we.cloud_tier = wk::CloudTier::Volumetric;
    we.wind_speed = 0;
    wk::set_cloud_ground(w, two_ridges());
    // the tallest cloud within 4 km, seen from 2.5 km beside it
    const wk::CloudMoment moment = wk::cloud_moment(w, 0, 60);
    const wk::CloudSky sky = moment.sky();
    wk::CloudOver tallest;
    double at[2] = {0, 0};
    for (int z = -40; z <= 40; ++z)
        for (int x = -40; x <= 40; ++x) {
            const wk::CloudOver c = wk::cloud_over(sky, x * 100.0, z * 100.0);
            if (!c.cloud || c.top - c.base <= tallest.top - tallest.base) continue;
            tallest = c;
            at[0] = x * 100.0;
            at[1] = z * 100.0;
        }
    JAGE_CHECK(tallest.cloud);
    Transform& tr = *w.get<Transform>(st.camera);
    const float up = 0.5f * (tallest.base + tallest.top) - 40.0f, far = std::sqrt(2500.0f * 2500.0f + up * up);
    tr.position = {static_cast<float>(at[0]) - 2500.0f, 40.0f, static_cast<float>(at[1])};
    tr.rotation = look_along({2500.0f / far, up / far, 0});
    std::vector<float> every, again, spans, emptied;
    wk::set_cloud_spans(*rig.rnd, false);
    JAGE_CHECK(converged(rig, w, s, every) && converged(rig, w, s, again, wk::kCloudConvergedFrames + 11));
    wk::set_cloud_spans(*rig.rnd, true);
    JAGE_CHECK(converged(rig, w, s, spans));
    const float right = lost_clouds(rig, w, s, 16);
    wk::empty_cloud_tiles(*rig.rnd, at[0], at[1], 2500);
    JAGE_CHECK(converged(rig, w, s, emptied) && emptied.size() == every.size());
    const float low = lost_clouds(rig, w, s, 16);
    const double noise = worst_block(again, every, 160), apart = worst_block(spans, every, 160), gone = worst_block(emptied, spans, 160);
    std::printf("    a cloud from %.0f to %.0f m: %g lost, %g with its tiles told to be empty; the worst block %.4f from whole rays, which eleven frames on lie %.4f from themselves, and %.4f from the picture with the empty tiles\n", static_cast<double>(tallest.base),
                static_cast<double>(tallest.top), static_cast<double>(right), static_cast<double>(low), apart, noise, gone);
    JAGE_CHECK(right == 0 && low > 0.1f && gone > kBlockApart && apart < 1.25 * noise);
}

// Acceptance (manual 38, "The spans of a ray"): a still draws a table of the tiles at once and again after 32 m of drift, not every frame
JAGE_TEST(cloud_land, the_tiles_are_worked_out_once_until_the_clouds_have_drifted) {
    Rig rig;
    if (!rig.open("weather-cloud-tiles-kept-test")) return;
    if (rig.dev->capabilities().binding == jage::rhi::BindingModel::TextureSlots) return;
    rn::RenderSettings s = small(64, 36, 3);
    e::World w;
    const wk::StageEntities st = cloud_stage(rig, w, wk::CaptureWeather::Scattered, 40.0f, 14.0f);
    wk::Weather& we = *w.get<wk::Weather>(st.weather);
    wk::make_custom(we);
    we.cloud_tier = wk::CloudTier::Volumetric;
    we.wind_speed = 0;
    wk::set_cloud_ground(w, two_ridges());
    std::vector<float> px;
    const auto drawn = [&](double seconds, int frames) {
        const std::uint32_t before = wk::render_stats(*rig.rnd).cloud_tile_draws;
        for (int f = 0; f < frames; ++f) {
            s.time_seconds += seconds / frames;
            JAGE_CHECK(draw(rig, w, s, px));
        }
        return wk::render_stats(*rig.rnd).cloud_tile_draws - before;
    };
    const std::uint32_t first = drawn(0, 4), still = drawn(0, 4);
    we.cloud_coverage += 0.1f;
    const std::uint32_t covered = drawn(0, 4);
    we.wind_speed = 10;
    (void)drawn(0, 4);
    const std::uint32_t windy = drawn(20, 40);
    std::printf("    a table of the tiles drawn %u times at first, %u for the same sky, %u for more cover, in 40 frames of 200 m of drift over the ridges %u\n", first, still, covered, windy);
    JAGE_CHECK(first == 1 && still == 0 && covered == 1 && windy >= 5 && windy <= 13);
}

// Acceptance (manual 38, "The spans of a ray"): in live play a frame draws eight of a table's 256 rows at the most, one under way is finished through changes of
// the weather, no cloud is lost at the drift a table is read at last, and neither its coming nor its going shows
JAGE_TEST(cloud_land, live_play_draws_the_tiles_in_strips_and_shows_no_jump) {
    struct View { Rig rig; e::World w; wk::Weather* we = nullptr; e::Entity camera; std::vector<float> px; };
    View views[2];  // with the spans, and whole rays throughout
    rn::RenderSettings s = small(160, 90, 3);
    for (View& v : views) {
        if (!v.rig.open("weather-cloud-tiles-live-test")) return;
        if (v.rig.dev->capabilities().binding == jage::rhi::BindingModel::TextureSlots) return;
        wk::set_cloud_spans(*v.rig.rnd, &v == &views[0]);
        const wk::StageEntities st = cloud_stage(v.rig, v.w, wk::CaptureWeather::Scattered, 40.0f, 14.0f);
        v.we = v.w.get<wk::Weather>(st.weather);
        v.camera = st.camera;
        wk::make_custom(*v.we);
        v.we->cloud_tier = wk::CloudTier::Volumetric;
        v.we->cloud_coverage = 0.42f;
        v.we->wind_speed = 10;
        wk::set_cloud_ground(v.w, two_ridges());
        JAGE_CHECK(converged(v.rig, v.w, s, v.px) && !v.px.empty());
        v.rig.rnd->set_await_assets(true);
    }
    Rig& rig = views[0].rig;
    struct Run { std::uint32_t tables; double apart; };
    std::uint32_t most = 0;
    const auto run = [&](int frames, double drift, auto&& change) {
        const std::uint32_t tables = wk::render_stats(*rig.rnd).cloud_tile_draws;
        double apart = 0;
        for (int f = 0; f < frames; ++f) {
            const std::uint32_t rows = wk::render_stats(*rig.rnd).cloud_tile_rows;
            s.time_seconds += drift / 10;
            for (View& v : views) {
                change(*v.we, f);
                JAGE_CHECK(draw(v.rig, v.w, s, v.px));
            }
            most = std::max(most, wk::render_stats(*rig.rnd).cloud_tile_rows - rows);
            double sum = 0, whole = 0;
            for (std::size_t i = 0; i < views[0].px.size(); ++i) {
                if (i % 4 == 3) continue;
                sum += std::fabs(static_cast<double>(views[0].px[i]) - static_cast<double>(views[1].px[i]));
                whole += static_cast<double>(views[1].px[i]);
            }
            apart = std::max(apart, sum / std::max(whole, 1e-6));
        }
        return Run{wk::render_stats(*rig.rnd).cloud_tile_draws - tables, apart};
    };
    const auto none = [](wk::Weather&, int) {};
    const Run calm = run(64, 1.0 / 6, none), windy = run(96, 1.0, none), changing = run(96, 0, [](wk::Weather& we, int f) { if (f % 8 == 0) we.cloud_coverage += 0.002f; });
    const Run after = run(64, 0, none);
    struct Count { float lost; int spans, marched, early; };
    std::uint32_t maps = 0;
    int since = 0;  // frames since the map came that a change asked for
    const auto count = [&](int frames, double drift, auto&& change, auto&& enough) {
        Count c{0, 0, 0, 0};
        std::vector<float> px;
        wk::set_cloud_debug(*rig.rnd, wk::CloudDebug::Lost);
        for (int f = 0; f < frames && !enough(); ++f) {
            s.time_seconds += drift / 10;
            change(*views[0].we, f);
            JAGE_CHECK(draw(rig, views[0].w, s, px));
            const wk::RenderStats stats = wk::render_stats(*rig.rnd);
            c.spans += stats.cloud_spans ? 1 : 0;
            c.early += stats.cloud_spans && since > 0 && since < 31 ? 1 : 0;
            if (!stats.volumetric_clouds) continue;  // the layer stands for the march until a far place has its map
            ++c.marched;
            for (std::size_t i = 0; i < px.size(); i += 4) c.lost = std::max(c.lost, px[i]);
        }
        wk::set_cloud_debug(*rig.rnd, wk::CloudDebug::Off);
        return c;
    };
    // a metre a frame: the next table stands when the clouds have gone on by all a table is read at; 200 m/s at 60 frames a second: none ever does
    const auto never = [] { return false; };
    const Count slow = count(96, 1.0 / 6, none, never), edge = count(96, 1.0, none, never), storm = count(96, 200.0 / 60, none, never);
    const Count turns = count(96, 0, [](wk::Weather& we, int f) { if (f % 40 == 0) we.cloud_coverage += 0.05f; }, never);
    // a new place and another seed: the map comes from a job many frames after them, and no table of the map before is read with it
    const auto landed = [&](auto&& change) {
        const auto built = [&] { return wk::render_stats(*rig.rnd).cloud_map_builds; };
        maps = built();
        since = 0;
        const Count c = count(2000, 0, [&](wk::Weather& we, int f) { if (f == 8) change(we); }, [&] { return built() != maps && ++since > 64; });
        JAGE_CHECK(since > 64 && c.lost == 0 && c.early == 0 && c.spans > 8 && c.spans < c.marched);
        return c;
    };
    const Count jump = landed([&](wk::Weather&) { views[0].w.get<Transform>(views[0].camera)->position.x += 30000; });
    const Count seed = landed([](wk::Weather& we) { ++we.seed; });
    for (View& v : views) v.rig.rnd->set_await_assets(false);
    std::printf("    lost, and frames of 96 with spans: 10 m/s %g, %d; 60 m/s %g, %d; 200 m/s %g, %d; more cover every 40 frames %g, %d\n", static_cast<double>(slow.lost), slow.spans, static_cast<double>(edge.lost), edge.spans,
                static_cast<double>(storm.lost), storm.spans, static_cast<double>(turns.lost), turns.spans);
    std::printf("    lost, frames with spans, of them in the 30 after the new map, and marched: 30 km further %g, %d, %d, %d; another seed %g, %d, %d, %d\n", static_cast<double>(jump.lost), jump.spans, jump.early, jump.marched,
                static_cast<double>(seed.lost), seed.spans, seed.early, seed.marched);
    JAGE_CHECK(slow.lost == 0 && edge.lost == 0 && storm.lost == 0 && turns.lost == 0);
    JAGE_CHECK(slow.spans == 96 && edge.spans > 64 && storm.spans < 32 && turns.spans > 0 && turns.spans < 64);
    JAGE_CHECK(slow.marched == 96 && edge.marched == 96 && storm.marched == 96 && turns.marched == 96);
    std::printf("    %u rows a frame at most; tables finished and the light apart from whole rays: calm %u, %.5f; a metre a frame %u, %.5f; the cover changing every 8 frames %u, %.5f; after it %u, %.5f\n", most, calm.tables, calm.apart,
                windy.tables, windy.apart, changing.tables, changing.apart, after.tables, after.apart);
    JAGE_CHECK(most == 8 && calm.tables <= 1 && windy.tables >= 2 && windy.tables <= 3 && changing.tables >= 2 && after.tables >= 1);
    JAGE_CHECK(std::max({calm.apart, windy.apart, changing.apart, after.apart}) < 0.01);
}

// Acceptance (manual 38, "The march's forms"): where a second layer or a spread comes or goes in live play no frame waits for the new form, the
// whole one draws until it is made, and every frame is the one of a view that keeps the whole form
JAGE_TEST(cloud_land, a_change_of_the_marchs_form_in_live_play_waits_on_no_frame_and_shows_no_jump) {
    struct View { Rig rig; e::World w; wk::Weather* we = nullptr; std::vector<float> px, last; };
    View views[2];  // the forms, and the whole one throughout
    const rn::RenderSettings s = small(128, 72, 3);
    for (View& v : views) {
        if (!v.rig.open("weather-cloud-forms-live-test")) return;
        wk::set_cloud_whole_form(*v.rig.rnd, &v == &views[1]);
        v.we = v.w.get<wk::Weather>(cloud_stage(v.rig, v.w, wk::CaptureWeather::Scattered, 40.0f, 25.0f).weather);
        wk::make_custom(*v.we);
        v.we->cloud_tier = wk::CloudTier::Volumetric;
        v.we->wind_speed = 0;
        v.we->second_coverage = 0.002f;
        JAGE_CHECK(converged(v.rig, v.w, s, v.px) && !v.px.empty());
    }
    const jage::core::FrameThread marked("cloud-forms-live-test");
    jage::core::reset_frame_load_waits();
    const jage::test::HangDeadline deadline(120);
    for (View& v : views) {
        v.rig.rnd->set_await_assets(true);
        jage::rhi::set_lazy_pipelines_off_frame(*v.rig.dev, true);
    }
    const auto form = [&] { return wk::render_stats(*views[0].rig.rnd).cloud_march_form; };
    const auto apart = [](const std::vector<float>& a, const std::vector<float>& b) {
        double sum = 0, whole = 0;
        for (std::size_t i = 0; i < std::min(a.size(), b.size()); ++i) {
            if (i % 4 == 3) continue;
            sum += std::fabs(static_cast<double>(a[i]) - static_cast<double>(b[i]));
            whole += std::fabs(static_cast<double>(b[i]));
        }
        return sum / std::max(whole, 1e-6);
    };
    double between = 0, step[2] = {};  // the two views' largest distance, and each one's from its frame before
    const auto frame = [&] {
        for (int k = 0; k < 2; ++k) {
            View& v = views[k];
            v.last = v.px;
            JAGE_CHECK(draw(v.rig, v.w, s, v.px) && v.px.size() == v.last.size());
            while (jage::jobs::outstanding() != 0 && deadline.open()) std::this_thread::yield();
            step[k] = std::max(step[k], apart(v.px, v.last));
        }
        between = std::max(between, apart(views[0].px, views[1].px));
    };
    struct Step { const char* name; float spread, second; std::uint32_t form; bool made; };
    constexpr Step kSteps[] = {{"the second layer goes", 0, 0, 2, false}, {"a second layer comes", 0, 0.002f, 0, true}, {"it gives way to a spread", 1, 0, 1, false}, {"the spread goes", 0, 0, 2, true}};
    for (const Step& c : kSteps) {
        between = step[0] = step[1] = 0;
        for (int i = 0; i < 8; ++i) frame();
        const double still = step[0];
        // no pass is made from before the change on, so a form that is not made yet stays away for the frames below
        jage::test::MakersHeld held(*views[0].rig.dev);
        for (View& v : views) { v.we->cloud_spread = c.spread; v.we->second_coverage = c.second; }
        int stood_in = 0;
        for (int i = 0; i < 6; ++i) {
            frame();
            stood_in += form() == 0 ? 1 : 0;
            if (c.made) JAGE_CHECK(form() == c.form);
        }
        JAGE_CHECK(c.made || stood_in == 6);
        held.release();
        while (form() != c.form && deadline.open()) frame();
        for (int i = 0; i < 4; ++i) frame();
        std::printf("    %s: form %u, %d frames drawn whole before it; %.6f of the light from the view of the whole form; a frame lies %.6f from the last one, there %.6f, at rest %.6f\n", c.name, form(), c.made ? 0 : stood_in,
                    between, step[0], step[1], still);
        JAGE_CHECK(form() == c.form && wk::render_stats(*views[1].rig.rnd).cloud_march_form == 0 && between < 0.0005);
    }
    int waits = 0;
    for (const std::string& cause : jage::core::frame_load_waits().causes) waits += cause.contains("cloud") ? 1 : 0;
    JAGE_CHECK(waits == 0);
    for (View& v : views) {
        jage::rhi::set_lazy_pipelines_off_frame(*v.rig.dev, false);
        v.rig.rnd->set_await_assets(false);
    }
}

// Acceptance (manual 38, "The march's origin"): the clouds, their finest lobes among them, and the light they give the ground stand still in the world
// when a Flat world's origin moves, when the camera passes the end of the march's frame and when the wind has carried the clouds their noises' period
JAGE_TEST(cloud_shadow, no_moved_origin_no_way_of_the_camera_and_no_wind_makes_the_clouds_jump) {
    struct Case { const char* name; float height, pitch, z; double x, time; jage::schema::Vec3d moved; float walked; double blown, limit; };
    // the camera and the wind go on by 2 cm, which a picture shows by itself
    constexpr Case kCases[] = {{"the sky, the origin moved by (517, 300, -313) m", 40, 25, 1800, 0, 3, {517, 300, -313}, 0, 0, 0.001},
                               {"the ground, the origin moved by (517, 300, -313) m", 1000, -35, 1800, 0, 3, {517, 300, -313}, 0, 0, 0.001},
                               {"the ground, the origin moved by (24300, 0, -24600) m", 1000, -35, 1800, 0, 3, {24300, 0, -24600}, 0, 0, 0.001},
                               {"the camera across 12 km", 900, 20, 0, 11999.99, 3, {0, 0, 0}, 0.02f, 0, 0.003},
                               {"the wind across 24 km", 900, 20, 0, 0, 2399.999, {0, 0, 0}, 0, 0.002, 0.003}};
    for (const Case& c : kCases) {
        Rig rig;
        if (!rig.open("weather-clouds-stand-still-test")) return;
        if (!rn::Renderer::cloud_shadow_capable(*rig.dev)) return;
        rn::RenderSettings s = small(128, 72, 3);
        s.time_seconds = c.time;
        e::World w;
        const wk::StageEntities st = cloud_stage(rig, w, wk::CaptureWeather::Scattered, c.height, c.pitch);
        wk::Weather& we = *w.get<wk::Weather>(st.weather);
        wk::make_custom(we);
        we.cloud_tier = wk::CloudTier::Volumetric;
        we.wind_speed = 10;
        we.wind_direction = 90;
        Transform& tr = *w.get<Transform>(st.camera);
        tr.position.x = static_cast<float>(c.x);
        tr.position.z = c.z;
        const e::Entity origin = wk::test::flat_origin(w);
        std::vector<float> before, after;
        JAGE_CHECK(converged(rig, w, s, before) && !before.empty());
        w.get<Transform>(st.camera)->position.x += c.walked;
        s.time_seconds += c.blown;
        wk::test::move_flat_origin(w, origin, c.moved);
        JAGE_CHECK(converged(rig, w, s, after) && after.size() == before.size());
        if (before.empty() || after.size() != before.size()) return;
        double apart = 0, whole = 0;
        for (std::size_t i = 0; i < before.size(); ++i) {
            if (i % 4 == 3) continue;
            apart += std::fabs(static_cast<double>(before[i]) - static_cast<double>(after[i]));
            whole += std::fabs(static_cast<double>(before[i]));
        }
        std::printf("    %s: %.6f of the light apart\n", c.name, apart / std::max(whole, 1e-6));
        JAGE_CHECK(apart < c.limit * whole);
    }
}

// Acceptance (manual 38, "Cloud shadows"): a step of the layer's map that falls due while the last one fades in waits for its end and starts from
// the picture on the screen. The camera stands but for four moves, in a wind that carries the map over its step twice
JAGE_TEST(cloud_shadow, steps_of_the_layers_map_fade_one_after_the_other) {
    rn::RenderSettings s = small(320, 180, 10);
    s.water_weather_tier = rn::WaterWeatherTier::Low;
    Rig rig;
    if (!rig.open("weather-layer-shadow-steps-test")) return;
    if (!takes_cloud_shadows(rig)) return;
    e::World w;
    const wk::StageEntities st = cloud_stage(rig, w, wk::CaptureWeather::Scattered, 300.0f, -35.0f, 12.0);
    wk::Weather& we = *w.get<wk::Weather>(st.weather);
    wk::make_custom(we);
    we.cloud_tier = wk::CloudTier::Auto;
    we.wind_speed = 10;
    we.wind_direction = 0;
    std::vector<float> px, before;
    JAGE_CHECK(converged(rig, w, s, px, 2));
    if (px.empty()) return;
    std::vector<double> change;
    std::vector<int> drawn;
    std::uint32_t maps = wk::render_stats(*rig.rnd).layer_shadow_draws;
    for (int k = 0; k < 230; ++k) {
        // 505 m off the middle, the wind takes it over 512 m 42 frames later; the same again 20 frames into the fade
        const bool move = k < 2 || k == 64 || k == 65;
        if (move) w.get<Transform>(st.camera)->position.z -= 252.5f;
        before = px;
        s.time_seconds += 1.0 / 60.0;
        JAGE_CHECK(draw(rig, w, s, px));
        if (!move) change.push_back(frame_change(before, px, s.width));
        const std::uint32_t now = wk::render_stats(*rig.rnd).layer_shadow_draws;
        for (; maps < now; ++maps) drawn.push_back(k);
    }
    const Pop pop = worst_pop(change);
    std::printf("two steps of the layer's map: drawn at frames %d and %d of %zu maps, the worst frame changes %.3f%% of the picture, %.2f times the frames around it\n", drawn.empty() ? -1 : drawn.front(), drawn.empty() ? -1 : drawn.back(), drawn.size(),
                pop.worst_change * 100, pop.worst);
    JAGE_CHECK(drawn.size() == 2 && drawn.back() - drawn.front() >= 58 && drawn.back() - drawn.front() <= 62);
    JAGE_CHECK(pop.worst > 0 && pop.worst < 3.0);
}

// Bug: the layer's map is drawn once, so a frame whose graph never ran, as in a window that takes another size, left the ground in the shadows of
// another place until the next step
JAGE_TEST(cloud_shadow, a_dropped_graph_draws_the_layers_map_again) {
    rn::RenderSettings s = small(320, 180, 10);
    s.water_weather_tier = rn::WaterWeatherTier::Low;
    std::vector<float> after, fresh;
    double moved = 0;
    for (const bool drops : {true, false}) {
        Rig rig;
        if (!rig.open("weather-layer-shadow-drop-test")) return;
        if (!takes_cloud_shadows(rig)) return;
        e::World w;
        const wk::StageEntities st = cloud_stage(rig, w, wk::CaptureWeather::Scattered, 300.0f, -35.0f, 12.0);
        w.get<wk::Weather>(st.weather)->cloud_tier = wk::CloudTier::Auto;
        std::vector<float> px, last;
        if (drops) JAGE_CHECK(converged(rig, w, s, last, 2));
        w.get<Transform>(st.camera)->position.x += 3000;
        if (drops) {
            jage::rhi::TextureDesc td;
            td.width = s.width; td.height = s.height;
            td.format = jage::rhi::Format::RGBA16Float;
            td.usage = jage::rhi::TextureUsage::CopyDest | jage::rhi::TextureUsage::CopySource;
            const jage::rhi::TextureHandle target = rig.dev->create_texture(td);
            jage::rendergraph::Graph dropped(*rig.dev);
            rig.dev->begin_frame();
            dropped.begin();
            rig.rnd->render(w, dropped, dropped.import_texture(target, jage::rhi::ResourceState::Common, "target"), s);
            rig.dev->end_frame();
            dropped.release();
            rig.dev->destroy(target);
        }
        for (int k = 0; k < 2; ++k) JAGE_CHECK(draw(rig, w, s, px));
        (drops ? after : fresh) = px;
        if (drops) moved = ground_apart(last, px, s);
    }
    if (after.empty() || fresh.empty()) return;
    const double off = ground_apart(after, fresh, s);
    std::printf("after a dropped graph the ground 3000 m on lies %.4f of its light from a fresh renderer's, %.4f from the last place's\n", off, moved);
    JAGE_CHECK(moved > 0.05 && off < 0.2 * moved);
}

// Acceptance (manual 38, "Cloud shadows"): a still's map has its middle under the camera, so 5 m from where the last map was drawn the picture is
// a fresh renderer's but for the last step of its half floats: the sky's bake keeps the spot it was drawn from
JAGE_TEST(cloud_shadow, a_still_takes_a_map_around_the_camera_after_a_move) {
    rn::RenderSettings s = small(320, 180, 10);
    s.water_weather_tier = rn::WaterWeatherTier::Low;
    std::vector<float> moved, fresh;
    for (const bool move : {true, false}) {
        Rig rig;
        if (!rig.open("weather-layer-shadow-still-test")) return;
        if (!takes_cloud_shadows(rig)) return;
        e::World w;
        const wk::StageEntities st = cloud_stage(rig, w, wk::CaptureWeather::Scattered, 300.0f, -35.0f, 12.0);
        w.get<wk::Weather>(st.weather)->cloud_tier = wk::CloudTier::Auto;
        std::vector<float> px;
        if (move) JAGE_CHECK(converged(rig, w, s, px, 2));
        w.get<Transform>(st.camera)->position.x += 5;
        JAGE_CHECK(converged(rig, w, s, move ? moved : fresh, 2));
    }
    if (moved.empty() || fresh.empty()) return;
    double most = 0;
    std::size_t differ = 0;
    for (std::size_t k = 0; k < fresh.size(); ++k) {
        const double off = std::fabs(static_cast<double>(moved[k] - fresh[k]));
        differ += off > 0 ? 1 : 0;
        most = std::max(most, off / std::max(std::fabs(static_cast<double>(fresh[k])), 1e-3));
    }
    std::printf("a still 5 m from the last map: %.6f of the ground's light from a fresh renderer's, %zu of %zu values differ, by %.6f of themselves at most\n", ground_apart(moved, fresh, s), differ, fresh.size(), most);
    JAGE_CHECK(ground_apart(moved, fresh, s) < 0.001 && most < 0.002);
}

// Acceptance (manual 38, "Cloud shadows"): the march's map of two layers holds their heights beside the depth, so the map it fades in over holds
// them too: half way through two steps and after them the ground lies in the shadows a renderer started there draws
JAGE_TEST(cloud_shadow, a_step_of_two_layers_map_fades_in_over_one_of_its_kind) {
    rn::RenderSettings s = small(320, 180, 10);
    s.water_weather_tier = rn::WaterWeatherTier::High;
    const auto stage = [&](Rig& rig, e::World& w) {
        const wk::StageEntities st = cloud_stage(rig, w, wk::CaptureWeather::Scattered, 300.0f, -35.0f, 12.0);
        wk::Weather& we = *w.get<wk::Weather>(st.weather);
        wk::make_custom(we);
        we.wind_speed = 0;
        we.second_coverage = 0.4f;
        return st.camera;
    };
    std::vector<float> first;
    std::array<std::vector<float>, 2> half, ended, fresh;
    std::uint64_t one = 0, two = 0;
    std::uint32_t side = 0;
    {
        Rig rig;
        if (!rig.open("weather-two-layers-shadow-fade-test")) return;
        if (!rn::Renderer::cloud_shadow_capable(*rig.dev)) return;
        e::World w;
        const e::Entity camera = stage(rig, w);
        JAGE_CHECK(converged(rig, w, s, first));
        one = wk::render_stats(*rig.rnd).cloud_shadow_bytes;
        side = wk::render_stats(*rig.rnd).cloud_shadow;
        for (std::size_t k = 0; k < 2; ++k)
            for (int f = 0; f < 75; ++f) {
                if (f < 2) w.get<Transform>(camera)->position.x += 300;
                s.time_seconds += 1.0 / 60.0;
                JAGE_CHECK(draw(rig, w, s, f < 30 ? half[k] : ended[k]));
                // read after the first step: the second leads past the sky deck's reach, which makes a deck
                if (k == 0) two = wk::render_stats(*rig.rnd).cloud_shadow_bytes;
            }
    }
    for (std::size_t k = 0; k < 2; ++k) {
        Rig rig;
        if (!rig.open("weather-two-layers-shadow-fade-test")) return;
        e::World w;
        w.get<Transform>(stage(rig, w))->position.x += 600.0f * static_cast<float>(k + 1);
        JAGE_CHECK(converged(rig, w, s, fresh[k]));
    }
    if (first.empty() || ended[1].empty() || fresh[0].empty() || fresh[1].empty()) return;
    const double moved = ground_apart(first, fresh[0], s);
    std::printf("two layers' map of %u texels: 600 m move the ground by %.4f of its light;", side, moved);
    for (std::size_t k = 0; k < 2; ++k) {
        const double fading = ground_apart(half[k], fresh[k], s), after = ground_apart(ended[k], fresh[k], s);
        std::printf(" step %zu lies %.4f from a fresh renderer's half way and %.4f after it;", k + 1, fading, after);
        // 0.06 and 0.05 of it; 0.12 and 0.26 where the last map keeps no heights
        JAGE_CHECK(fading < 0.1 * moved && after < 0.1 * moved);
    }
    std::printf(" the second map takes %llu bytes\n", static_cast<unsigned long long>(two - one));
    JAGE_CHECK(side > 0 && moved > 0.05 && two - one == std::uint64_t{side} * side * 8u);
}

// Bug: the layer's map is drawn along the bent ray and read along the straight one, so under a low sun its shadows slid away from the heaps'
// until the sun had gone half a degree: before that the ground lies in the shadows a renderer started at that moment draws
JAGE_TEST(cloud_shadow, the_layers_shadows_follow_a_low_sun) {
    rn::RenderSettings s = small(320, 180, 10);
    s.water_weather_tier = rn::WaterWeatherTier::Low;
    const auto stage = [&](Rig& rig, e::World& w, float elevation) {
        const wk::StageEntities st = cloud_stage(rig, w, wk::CaptureWeather::Scattered, 300.0f, -35.0f, 12.0);
        wk::Weather& we = *w.get<wk::Weather>(st.weather);
        wk::make_custom(we);
        we.cloud_tier = wk::CloudTier::Auto;
        we.wind_speed = 0;
        w.get<rn::Environment>(w.create<rn::Environment>())->ambient_intensity = 0;  // the sun's light alone
        w.get<wk::Sky>(st.sky)->sun_peak_elevation = elevation;
        return st.sky;
    };
    constexpr float kFrom = 7.0f, kStep = 0.05f;
    constexpr int kSteps = 9;
    std::vector<float> first, last, fresh;
    std::uint32_t draws = 0;
    {
        Rig rig;
        if (!rig.open("weather-layer-shadow-sun-test") || !takes_cloud_shadows(rig)) return;
        e::World w;
        const e::Entity sky = stage(rig, w, kFrom);
        JAGE_CHECK(converged(rig, w, s, first, 2));
        for (int k = 1; k <= kSteps; ++k) {
            w.get<wk::Sky>(sky)->sun_peak_elevation = kFrom - kStep * static_cast<float>(k);
            JAGE_CHECK(draw(rig, w, s, last));
        }
        draws = wk::render_stats(*rig.rnd).layer_shadow_draws;
    }
    {
        Rig rig;
        if (!rig.open("weather-layer-shadow-sun-test")) return;
        e::World w;
        (void)stage(rig, w, kFrom - kStep * static_cast<float>(kSteps));
        JAGE_CHECK(converged(rig, w, s, fresh, 2));
    }
    if (first.empty() || last.empty() || fresh.empty()) return;
    const double moved = ground_apart(first, last, s), off = ground_apart(last, fresh, s);
    std::printf("the layer's shadows while the sun sinks from 7 to 6.55 degrees: the ground changed by %.4f of its light, %.4f from a fresh renderer's; %u maps drawn\n", moved, off, draws);
    JAGE_CHECK(moved > 0.05 && off < 0.3 * moved);
}

// Acceptance (manual 38, "Cloud shadows"): under the Storm deck at a 6 degree sun the ground lies darker than the deck's underside
JAGE_TEST(cloud_shadow, under_the_storm_at_low_sun_the_ground_is_darker_than_the_deck) {
    Rig rig;
    if (!rig.open("weather-cloud-storm-test")) return;
    rn::RenderSettings s = small(320, 180, 40);
    wk::CaptureTime low;
    JAGE_CHECK(wk::capture_time_from("low", low));
    e::World w;
    (void)cloud_stage(rig, w, wk::CaptureWeather::Storm, 2.0f, 12.0f, low.hours);
    const auto median_rows = [&](const std::vector<float>& p, std::uint32_t y0, std::uint32_t y1) {
        std::vector<float> v;
        for (std::uint32_t y = y0; y < y1; ++y)
            for (std::uint32_t x = 0; x < s.width; ++x) v.push_back(luminance(&p[(std::size_t{y} * s.width + x) * 4]));
        std::nth_element(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(v.size() / 2), v.end());
        return v[v.size() / 2];
    };
    float deck[2] = {0, 0}, ground[2] = {0, 0}, streak[2] = {0, 0};
    for (int on = 0; on < 2; ++on) {
        s.cloud_shadows = on == 1;
        std::vector<float> px;
        JAGE_CHECK(converged(rig, w, s, px));
        if (px.empty()) return;
        deck[on] = median_rows(px, 0, s.height / 4);
        ground[on] = median_rows(px, s.height * 7 / 8, s.height);
        // the rain's streaks over the deck: the deck rows' 99th luminance percentile over their median
        std::vector<float> v;
        for (std::uint32_t y = 0; y < s.height / 4; ++y)
            for (std::uint32_t x = 0; x < s.width; ++x) v.push_back(luminance(&px[(std::size_t{y} * s.width + x) * 4]));
        std::sort(v.begin(), v.end());
        streak[on] = v[v.size() * 99 / 100] / std::max(v[v.size() / 2], 1e-9f);
    }
    std::printf("storm's streaks over the deck (99th over median): off %.2f, on %.2f\n", static_cast<double>(streak[0]), static_cast<double>(streak[1]));
    std::printf("storm at %.2f h, the ground's median over the deck's: off %.3f (%.5f / %.5f), on %.3f (%.5f / %.5f)\n", low.hours, static_cast<double>(ground[0] / std::max(deck[0], 1e-9f)),
                static_cast<double>(ground[0]), static_cast<double>(deck[0]), static_cast<double>(ground[1] / std::max(deck[1], 1e-9f)), static_cast<double>(ground[1]), static_cast<double>(deck[1]));
    JAGE_CHECK(ground[1] > 0 && ground[1] < deck[1]);
    JAGE_CHECK(streak[1] < 3.0f);
}

// Bug: the shadow map's steps lay 400 m to two kilometres apart along the light, which went past the clouds between them: where the sun's
// disc is behind a cloud the ground lies in its shadow
JAGE_TEST(cloud_shadow, the_ground_is_dark_where_a_cloud_hides_the_sun) {
    Rig rig;
    if (!rig.open("weather-low-shadow-test") || !takes_cloud_shadows(rig)) return;
    rn::RenderSettings s = small(32, 32, 30);
    s.light_shafts = false;
    e::World w;
    const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 12, wk::WeatherPreset::Custom, wk::CloudTier::Volumetric);
    wk::Sky& sky = *w.get<wk::Sky>(st.sky);
    sky.sun_azimuth = 0;
    wk::Weather& we = *w.get<wk::Weather>(st.weather);
    we.cloud_coverage = 0.3f;
    we.cloud_density = 0.4f;
    we.cirrus = we.fog_density = we.wind_speed = 0;
    const wk::ResolvedWeather r = wk::resolve(we, 0, 30);
    std::uint32_t grey = rig.rnd->materials().find("weather-test/lit-grey");
    if (grey == 0xFFFFFFFFu) {
        rn::GpuMaterial m;
        m.sampler = rig.rnd->textures().sampler();
        m.base_color[0] = m.base_color[1] = m.base_color[2] = 0.5f;
        grey = rig.rnd->materials().add("weather-test/lit-grey", m, "Lit", false, false);
    }
    const e::Entity plate = w.create<Transform, rn::MeshRenderer>();
    w.get<Transform>(plate)->scale = {400, 1, 400};
    rn::MeshRenderer& mr = *w.get<rn::MeshRenderer>(plate);
    mr.mesh.id = 7220;
    mr.material.id = 7221;
    rig.rnd->bind_mesh(7220, rig.rnd->meshes().find("weather/cube"));
    rig.rnd->bind_material(7221, grey);
    w.get<rn::Camera>(st.camera)->fov = 20;
    w.get<rn::Environment>(w.create<rn::Environment>())->ambient_intensity = 0;  // the sun's light alone
    const wk::CloudNoise noise = wk::build_cloud_noise();
    // the places whose sun is clear, and hidden by a cloud, for some metres around: a thick one under a low sun, any under a high one
    struct Sun { float up, around, through; };
    for (const Sun& c : {Sun{12, 150, 0.0001f}, Sun{50, 60, 0.1f}}) {
        sky.sun_peak_elevation = c.up;
        const wk::Vec3 sun = wk::sun_direction(sky, 12);
        std::vector<double> clear, hidden;
        for (int i = 0; i < 1600 && (clear.size() < 12 || hidden.size() < 24); ++i) {
            const wk::Vec3 at{static_cast<float>(i % 20) * 1713.0f, 0, 2000.0f + static_cast<float>(i / 20) * 1931.0f};
            float least = 1, most = 0;
            for (int k = 0; k < 9 && (least > 0.99f || most < c.through); ++k) {
                const float t = wk::sun_disc_transmittance(r, {}, {at.x + static_cast<float>(k % 3 - 1) * c.around, 2, at.z + static_cast<float>(k / 3 - 1) * c.around}, sun, 0, true, &noise);
                least = std::min(least, t);
                most = std::max(most, t);
            }
            const bool open = least > 0.99f;
            if ((!open && most >= c.through) || (open ? clear.size() >= 12 : hidden.size() >= 24)) continue;
            w.get<Transform>(plate)->position = {at.x, 0, at.z};
            w.get<Transform>(st.camera)->position = {at.x, 300, at.z};
            w.get<Transform>(st.camera)->rotation = {-0.70710678f, 0, 0, 0.70710678f};
            std::vector<float> px;
            JAGE_CHECK(still(rig, w, s, px));
            if (px.empty()) return;
            (open ? clear : hidden).push_back(static_cast<double>(luminance(texel(px, s.width, s.width / 2, s.height / 2))));
        }
        JAGE_CHECK(clear.size() >= 6 && hidden.size() == 24);
        if (clear.size() < 6 || hidden.empty()) return;
        std::sort(clear.begin(), clear.end());
        std::sort(hidden.begin(), hidden.end());
        const double full = clear[clear.size() / 2], dark = hidden.front(), half = 0.5 * (full + dark);
        const auto bright = std::count_if(hidden.begin(), hidden.end(), [&](double v) { return v > half; });
        std::printf("a sun %.0f degrees up: the ground reads %.4f in %zu clear places, %.4f to %.4f in %zu behind a cloud, %td of them brighter than halfway\n", static_cast<double>(c.up), full, clear.size(), dark, hidden.back(), hidden.size(), bright);
        JAGE_CHECK(dark < 0.7 * full && bright <= 2);
    }
}

// Bug: a fresh renderer's first frame had neither the map nor the sky deck, so an automatic exposure metered a ground the next frames did not
// show. The ground of the first frame is the settled one's.
JAGE_TEST(cloud_shadow, the_first_frame_has_the_map_and_the_deck) {
    rn::RenderSettings s = small(320, 180, 40);
    for (const wk::CaptureWeather weather : {wk::CaptureWeather::Scattered, wk::CaptureWeather::Storm}) {
        Rig rig;
        if (!rig.open("weather-cloud-start-test")) return;
        e::World w;
        (void)cloud_stage(rig, w, weather, 300.0f, -35.0f, 10.0);
        double mean[33] = {}, worst = 0;
        std::uint32_t decks = 0;
        for (int f = 0; f < 33; ++f) {
            std::vector<float> px;
            JAGE_CHECK(draw(rig, w, s, px));
            if (px.empty()) return;
            for (std::size_t i = 0; i < px.size(); i += 4) mean[f] += static_cast<double>(luminance(&px[i]));
            mean[f] /= static_cast<double>(px.size() / 4);
            const wk::RenderStats rs = wk::render_stats(*rig.rnd);
            JAGE_CHECK(rs.cloud_shadow == 384 || !rn::Renderer::cloud_shadow_capable(*rig.dev));
            if (f == 0) decks = rs.sky_decks;
        }
        for (int f = 0; f < 32; ++f) worst = std::max(worst, std::fabs(mean[f] / mean[32] - 1.0));
        std::printf("%s from 300 m: the ground's mean in frames 1, 2, 10 and 33: %.6f %.6f %.6f %.6f, at most %.4f off the last; %u decks in frame 1, %u after\n", weather == wk::CaptureWeather::Storm ? "storm" : "scattered",
                    mean[0], mean[1], mean[9], mean[32], worst, decks, wk::render_stats(*rig.rnd).sky_decks);
        JAGE_CHECK(decks == 1 && wk::render_stats(*rig.rnd).sky_decks == 1);
        JAGE_CHECK(worst < 0.01);
    }
}

// Acceptance (manual 38, "Cloud shadows"): the ambient light on level ground is that of the clouds the view draws over it: the probe upwards
// against the cosine-weighted mean of the pictures of the whole sky, with the sky deck within a fifth, twice as near as with the cloud layer in the bake
JAGE_TEST(cloud_shadow, the_bakes_light_from_above_is_the_clouds_the_view_draws) {
    Rig rig;
    if (!rig.open("weather-sky-deck-test")) return;
    rn::RenderSettings s = small(128, 128, 40);
    wk::CaptureTime low;
    JAGE_CHECK(wk::capture_time_from("low", low));
    struct Sky { const char* name; wk::CaptureWeather weather; double hours; };
    for (const Sky& sky : {Sky{"overcast", wk::CaptureWeather::Overcast, 12.0}, Sky{"overcast", wk::CaptureWeather::Overcast, low.hours}, Sky{"dry storm", wk::CaptureWeather::Storm, low.hours}, Sky{"broken", wk::CaptureWeather::Scattered, 9.0}}) {
        e::World w;
        const wk::StageEntities st = cloud_stage(rig, w, sky.weather, 400.0f, 90.0f, sky.hours);
        wk::make_custom(*w.get<wk::Weather>(st.weather));
        w.get<wk::Weather>(st.weather)->rain = 0;
        rn::Camera& cam = *w.get<rn::Camera>(st.camera);
        const double tan_half = std::tan(75.0 * kPi / 180.0);
        const jage::schema::Quat up_view = w.get<Transform>(st.camera)->rotation;
        double ratio[2] = {}, above = 0, band = 0;
        for (int on = 0; on < 2; ++on) {
            s.cloud_shadows = on == 1;
            std::vector<float> px;
            cam.fov = 150;
            w.get<Transform>(st.camera)->rotation = up_view;
            JAGE_CHECK(converged(rig, w, s, px));
            if (px.empty()) return;
            double sum = 0, weight = 0;
            for (std::uint32_t y = 0; y < s.height; ++y)
                for (std::uint32_t x = 0; x < s.width; ++x) {
                    const double nx = ((x + 0.5) / s.width * 2.0 - 1.0) * tan_half, ny = ((y + 0.5) / s.height * 2.0 - 1.0) * tan_half;
                    const double c = 1.0 / (1.0 + nx * nx + ny * ny);  // the cosine squared: a pixel's solid angle goes with the cosine cubed, its light on level ground with one more
                    sum += static_cast<double>(luminance(texel(px, s.width, x, y))) * c * c;
                    weight += c * c;
                }
            const std::span<const float, 28> probe = rig.rnd->ambient_probe();
            float sh[7][4];
            std::memcpy(sh, probe.data(), sizeof sh);
            const std::array<float, 3> up = rn::evaluate_sh(sh, 0, 1, 0);
            above = sum / weight;
            // the ring under that picture's edge, 15 degrees high, where a low sun's glow lies: four level views, in the first one's unit of area
            cam.fov = 90;
            double low_sum = 0, low_weight = 0;
            for (int side = 0; side < 4; ++side) {
                w.get<Transform>(st.camera)->rotation = look_along({side == 0 ? 1.0f : side == 1 ? -1.0f : 0.0f, 0, side == 2 ? 1.0f : side == 3 ? -1.0f : 0.0f});
                JAGE_CHECK(converged(rig, w, s, px));
                if (px.empty()) return;
                for (std::uint32_t y = 0; y < s.height; ++y)
                    for (std::uint32_t x = 0; x < s.width; ++x) {
                        const double nx = (x + 0.5) / s.width * 2.0 - 1.0, ny = 1.0 - (y + 0.5) / s.height * 2.0;
                        if (ny <= 0 || ny * tan_half > 1.0) continue;
                        const double c = 1.0 / (1.0 + nx * nx + ny * ny), share = ny * c * c / (tan_half * tan_half);
                        low_sum += static_cast<double>(luminance(texel(px, s.width, x, y))) * share;
                        low_weight += share;
                    }
            }
            band = low_sum / low_weight;
            ratio[on] = static_cast<double>(luminance(up.data())) / std::max((sum + low_sum) / (weight + low_weight), 1e-9);
        }
        std::printf("%s at %.2f h, the probe upwards over the whole sky's pictures (above %.5f, the lowest 15 degrees %.5f): with the layer in the bake %.3f, with the sky deck %.3f; %u decks\n", sky.name, sky.hours, above, band, ratio[0],
                    ratio[1], wk::render_stats(*rig.rnd).sky_decks);
        JAGE_CHECK(std::fabs(ratio[1] - 1.0) < 0.2);
    }
}

// Acceptance (manual 38): the converged march matches the reference of view and light steps a quarter as long:
// no hatch along the flanks seen from 2600 m, no terraces of the light march in the undersides seen from the ground at low sun
JAGE_TEST(cloud_steps, the_flanks_and_the_undersides_show_no_hatch_and_no_terraces) {
    Rig rig;
    if (!rig.open("weather-cloud-steps-test")) return;
    const rn::RenderSettings s = small(320, 180, 40);
    struct View { const char* name; float height, pitch; double hours; };
    constexpr View kViews[] = {{"the flanks from 2600 m", 2600.0f, -12.0f, 12.0}, {"the undersides from 2 m at low sun", 2.0f, 45.0f, 17.5}};
    for (const View& v : kViews) {
        e::World w;
        const wk::StageEntities st = cloud_stage(rig, w, wk::CaptureWeather::Overcast, v.height, v.pitch, v.hours);
        std::vector<float> march, ref, bare;
        JAGE_CHECK(converged(rig, w, s, march));
        wk::set_cloud_reference(*rig.rnd, true);
        JAGE_CHECK(converged(rig, w, s, ref));
        wk::set_cloud_reference(*rig.rnd, false);
        wk::Weather& we = *w.get<wk::Weather>(st.weather);
        wk::make_custom(we);
        we.cloud_coverage = 0;
        JAGE_CHECK(converged(rig, w, s, bare));
        double mean = 0, p995 = 0, typical = 0;
        step_error(march, ref, bare, s.width, s.height, mean, p995, typical);
        std::printf("%s: cloud pixels' mean luminance %.5f, boxed difference to the reference: median %.5f (%.2f%%), 99.5th percentile %.5f (%.2f%% of the mean)\n", v.name, mean, typical,
                    mean > 0 ? typical / mean * 100.0 : 0.0, p995, mean > 0 ? p995 / mean * 100.0 : 0.0);
        JAGE_CHECK(mean > 0 && p995 <= 0.02 * mean);
    }
}

// Acceptance (manual 38, "Lighting"): at night the clouds take the moon's light, so a moonlit cloud stands brighter than
// the night sky behind it, where the set sun left it a dark silhouette
JAGE_TEST(cloud_moon, the_night_clouds_are_lit_by_the_moon) {
    Rig rig;
    if (!rig.open("weather-cloud-moon-test")) return;
    const rn::RenderSettings s = small(320, 180, 40);
    e::World w;
    const wk::StageEntities st = cloud_stage(rig, w, wk::CaptureWeather::Scattered, 2.0f, 45.0f, 23.0);
    std::vector<float> lit, bare;
    JAGE_CHECK(converged(rig, w, s, lit));
    const wk::RenderStats rs = wk::render_stats(*rig.rnd);
    wk::Weather& we = *w.get<wk::Weather>(st.weather);
    wk::make_custom(we);
    we.cloud_coverage = 0;
    JAGE_CHECK(converged(rig, w, s, bare));
    if (lit.empty() || bare.empty()) return;
    std::vector<double> over;
    for (std::size_t i = 0; i < lit.size(); i += 4) {
        const double a = static_cast<double>(luminance(&lit[i])), b = static_cast<double>(luminance(&bare[i]));
        if (b > 0 && std::fabs(a - b) >= 0.05 * b) over.push_back(a / b);
    }
    std::sort(over.begin(), over.end());
    const std::size_t n = over.size();
    const double shaded = n > 0 ? over[n / 4] : 0, median = n > 0 ? over[n / 2] : 0, bright = n > 0 ? over[n * 9 / 10] : 0;
    std::printf("night: moonlit %s, %zu cloud pixels over the sky behind them: a quarter under %.2f, half under %.2f, a tenth over %.2f\n", rs.cloud_moonlit ? "yes" : "no", n, shaded, median, bright);
    JAGE_CHECK(rs.volumetric_clouds && rs.cloud_moonlit);
    // the heaps' moonlit sides stand out, their own shade stays near the sky's light
    JAGE_CHECK(n > 2000 && bright > 1.5 && shaded > 0.5);
}

JAGE_TEST(cloud_switch, a_hidden_view_and_a_distant_zone_keep_the_cloud_targets) {
    Rig rig;
    if (!rig.open("weather-cloud-targets-test")) return;
    rn::RenderSettings s = small(160, 90, 40);
    e::World w;
    const wk::StageEntities st = cloud_stage(rig, w, wk::CaptureWeather::Scattered, 2.0f, 30.0f);
    wk::Weather& we = *w.get<wk::Weather>(st.weather);
    wk::make_custom(we);
    we.cloud_tier = wk::CloudTier::Volumetric;
    we.cloud_coverage = we.second_coverage = 0;
    const e::Entity zone = zone_box(w, {0, 0, 0}, {4000, 4000, 4000}, 100, we);
    w.get<wk::WeatherZone>(zone)->cloud_coverage = 0.6f;
    std::vector<float> px;
    const auto frame = [&] {
        JAGE_CHECK(draw(rig, w, s, px));
        return wk::render_stats(*rig.rnd);
    };
    const auto first = frame();
    JAGE_CHECK(first.volumetric_clouds && first.cloud_history_bytes != 0 && first.cloud_noise_bytes != 0);
    s.effects.clouds = false;
    const auto hidden = frame();
    s.effects.clouds = true;
    const auto shown = frame();
    w.get<Transform>(zone)->position.x = 1000000;
    const auto clear = frame();
    w.get<Transform>(zone)->position.x = 0;
    const auto back = frame();
    std::printf("cloud history bytes: first %llu, hidden %llu, out of reach %llu, back %llu, samples after gaps %u %u\n",
                static_cast<unsigned long long>(first.cloud_history_bytes), static_cast<unsigned long long>(hidden.cloud_history_bytes),
                static_cast<unsigned long long>(clear.cloud_history_bytes), static_cast<unsigned long long>(back.cloud_history_bytes),
                shown.cloud_history_frames, back.cloud_history_frames);
    JAGE_CHECK(!hidden.volumetric_clouds && hidden.cloud_history_bytes == first.cloud_history_bytes);
    JAGE_CHECK(!clear.volumetric_clouds && clear.cloud_history_bytes == first.cloud_history_bytes && clear.cloud_noise_bytes == first.cloud_noise_bytes);
    JAGE_CHECK(shown.cloud_history_frames == 1 && back.cloud_history_frames == 1 && back.cloud_history_bytes == first.cloud_history_bytes);
    s.quality_clouds = static_cast<std::uint8_t>(wk::CloudTier::Layer);
    const auto layer = frame();
    JAGE_CHECK(layer.layer_clouds && layer.cloud_history_bytes == 0 && layer.cloud_noise_bytes == 0);
}

// Acceptance (manual 38, "Switches"): the quality key weather.clouds picks the clouds over Weather.cloud_tier, off draws neither tier, builds no
// map and adds no pass; the first volumetric clouds after the layer build a map of their own whole, a later map builds over 32 frames
JAGE_TEST(cloud_switch, the_settings_switch_the_clouds_and_off_pays_nothing) {
    Rig rig;
    if (!rig.open("weather-cloud-switches-test")) return;
    rn::RenderSettings s = small(160, 90, 40);
    e::World w;
    const wk::StageEntities st = cloud_stage(rig, w, wk::CaptureWeather::Scattered, 2.0f, 30.0f);
    wk::Weather& we = *w.get<wk::Weather>(st.weather);
    we.cloud_tier = wk::CloudTier::Auto;
    std::vector<float> px;
    std::uint32_t passes[4] = {};
    wk::RenderStats rs[4];
    // weather.clouds off, layer and volumetric (quality_clouds 3, 1, 2), then unset (255) over the component's Volumetric
    const std::uint8_t modes[4] = {3, 1, 2, 255};
    for (int i = 0; i < 4; ++i) {
        s.quality_clouds = modes[i];
        if (i == 3) we.cloud_tier = wk::CloudTier::Volumetric;
        JAGE_CHECK(still(rig, w, s, px));
        passes[i] = rig.rnd->stats().feature_passes;
        rs[i] = wk::render_stats(*rig.rnd);
    }
    std::printf("feature passes: off %u, layer %u, volumetric %u, the component's volumetric %u; maps built %u %u %u\n", passes[0], passes[1], passes[2], passes[3], rs[0].cloud_map_builds, rs[1].cloud_map_builds, rs[2].cloud_map_builds);
    JAGE_CHECK(!rs[0].layer_clouds && !rs[0].volumetric_clouds && rs[0].cloud_map_builds == 0);
    // the layer tier reads the weather map (manual 38, "The layer tier"): it builds one and adds the pass of its shadow map alone
    JAGE_CHECK(rs[1].layer_clouds && !rs[1].volumetric_clouds && rs[1].cloud_map_builds == 1 && passes[1] == passes[0] + 1 && rs[1].cloud_shadow > 0);
    JAGE_CHECK(!rs[2].layer_clouds && rs[2].volumetric_clouds && rs[2].cloud_map_builds == 2 && rs[2].cloud_map_frames == 1 && passes[2] > passes[0]);
    JAGE_CHECK(rs[3].volumetric_clouds);
    // off keeps no history and no map: the volumetric frame held them, the next frame off frees them
    JAGE_CHECK(rs[2].cloud_history_bytes > 0 && rs[2].cloud_map_bytes > 0 && rs[2].cloud_noise_bytes > 0);
    {
        s.quality_clouds = 3;
        JAGE_CHECK(draw(rig, w, s, px));
        const wk::RenderStats off = wk::render_stats(*rig.rnd);
        std::printf("off after volumetric: history %llu bytes, map %llu bytes, noises %llu bytes (%llu before)\n", static_cast<unsigned long long>(off.cloud_history_bytes),
                    static_cast<unsigned long long>(off.cloud_map_bytes), static_cast<unsigned long long>(off.cloud_noise_bytes), static_cast<unsigned long long>(rs[2].cloud_noise_bytes));
        JAGE_CHECK(off.cloud_history_bytes == 0 && off.cloud_map_bytes == 0 && off.cloud_noise_bytes == 0);
        s.quality_clouds = 255;
        JAGE_CHECK(still(rig, w, s, px));
        rs[3] = wk::render_stats(*rig.rnd);
    }
    // a new seed: the shown map stays for 31 frames, the 32nd shows the new one
    const std::uint64_t first = rs[3].cloud_map_hash;
    we.seed += 1;
    for (int f = 0; f < 31; ++f) JAGE_CHECK(draw(rig, w, s, px));
    const wk::RenderStats during = wk::render_stats(*rig.rnd);
    JAGE_CHECK(draw(rig, w, s, px));
    const wk::RenderStats after = wk::render_stats(*rig.rnd);
    std::printf("a new map: %u frames, %.2f ms in all, %.2f ms at its most expensive frame\n", after.cloud_map_frames, after.cloud_map_ms, after.cloud_map_frame_ms);
    JAGE_CHECK(during.cloud_map_hash == first && during.cloud_map_builds == rs[3].cloud_map_builds);
    JAGE_CHECK(after.cloud_map_hash != first && after.cloud_map_builds == rs[3].cloud_map_builds + 1 && after.cloud_map_frames == 32);
    // a world that loses its Weather and its Sky frees them too
    w.destroy(st.weather);
    w.destroy(st.sky);
    JAGE_CHECK(draw(rig, w, s, px));
    const wk::RenderStats gone = wk::render_stats(*rig.rnd);
    std::printf("without a Weather or a Sky: history %llu bytes, map %llu bytes\n", static_cast<unsigned long long>(gone.cloud_history_bytes), static_cast<unsigned long long>(gone.cloud_map_bytes));
    JAGE_CHECK(gone.cloud_history_bytes == 0 && gone.cloud_map_bytes == 0 && gone.cloud_noise_bytes == 0);
}

// Bug: a frame that left the clouds while their programs were made read what the worker was writing, and features that went then left their programs behind
JAGE_TEST(cloud_switch, the_sky_changes_while_the_programs_of_the_clouds_are_made) {
    for (const bool removed : {false, true}) {
        Rig rig;
        if (!rig.open("weather-clouds-change-live-test")) return;
        rn::RenderSettings s = small(64, 36, 40);
        e::World w;
        wk::Weather& we = *w.get<wk::Weather>(cloud_stage(rig, w, wk::CaptureWeather::Scattered, 2.0f, 30.0f).weather);
        wk::make_custom(we);
        const InPlay play(*rig.rnd);
        ProgramsMade made;
        std::vector<float> px;
        std::uint32_t frames = 0;
        const jage::test::HangDeadline deadline(240);
        // volumetric, the layer and none in turn, the mist in every other frame, until the worker has nothing left to make
        constexpr std::uint8_t kClouds[] = {2, 1, 3};
        for (; (frames < 6 || jage::rhi::lazy_work().unfinished != 0) && deadline.open(); ++frames) {
            s.quality_clouds = kClouds[frames % 3];
            we.mist = frames % 2 == 0 ? 1.0f : 0.0f;
            JAGE_CHECK(draw(rig, w, s, px));
            made.take({"cloud", "mist"});
            if (removed && frames == 1) while (!rig.rnd->features().empty()) JAGE_CHECK(rig.rnd->remove_feature(rig.rnd->features().front()->name()));
        }
        const std::uint32_t changing = frames;
        s.quality_clouds = 2;
        we.mist = 1;
        do {
            JAGE_CHECK(draw(rig, w, s, px));
            made.take({"cloud", "mist"});
            ++frames;
        } while (!wk::render_stats(*rig.rnd).volumetric_clouds && deadline.open());
        std::printf("the sky changes for %u frames%s, the clouds draw in frame %u: %zu programs made on a frame, %zu beside\n", changing, removed ? ", the features go in the second" : "", frames, made.here, made.beside);
        JAGE_CHECK(wk::render_stats(*rig.rnd).volumetric_clouds && made.here == 0 && made.beside > 0);
    }
}

// Bug: outside live play the volumetric clouds after the layer stood 31 frames in the layer's map, whose type is its own
JAGE_TEST(cloud_switch, the_first_volumetric_clouds_after_the_layer_are_a_fresh_starts) {
    rn::RenderSettings s = small(160, 90, 40);
    std::vector<float> px[2];
    std::uint64_t maps[2] = {};
    for (int k = 0; k < 2; ++k) {
        Rig rig;
        if (!rig.open("weather-cloud-after-layer-test")) return;
        e::World w;
        (void)cloud_stage(rig, w, wk::CaptureWeather::Scattered, 2.0f, 30.0f);
        s.quality_clouds = 1;
        if (k == 1) JAGE_CHECK(still(rig, w, s, px[k]) && wk::render_stats(*rig.rnd).layer_clouds);
        s.quality_clouds = 2;
        JAGE_CHECK(still(rig, w, s, px[k]));
        const wk::RenderStats rs = wk::render_stats(*rig.rnd);
        maps[k] = rs.cloud_map_hash;
        JAGE_CHECK(rs.volumetric_clouds && !rs.layer_clouds);
    }
    if (px[0].empty() || px[0].size() != px[1].size()) return;
    double sum = 0, most = 0;
    for (std::size_t i = 0; i < px[0].size(); ++i) {
        const double d = std::fabs(static_cast<double>(px[0][i] - px[1][i]));
        sum += d;
        most = std::max(most, d);
    }
    std::printf("the volumetric clouds after the layer against a fresh start's: %s map, mean difference %.6f, largest %.6f\n", maps[0] == maps[1] ? "the same" : "another", sum / static_cast<double>(px[0].size()), most);
    JAGE_CHECK(maps[0] != 0 && maps[0] == maps[1]);
    JAGE_CHECK(most < 1e-3);
}

JAGE_TEST(cloud_switch, a_live_tier_change_never_marches_the_layers_map) {
    // Keep the noises resident so a cold load cannot hide the first frames of the march.
    Rig fresh;
    if (!fresh.open("weather-fresh-map-test")) return;
    e::World reference;
    (void)wk::build_stage(*fresh.rnd, reference, 10, wk::WeatherPreset::Overcast, wk::CloudTier::Auto);
    std::vector<float> px;
    JAGE_CHECK(still(fresh, reference, small(320, 180, 0), px));
    const std::uint64_t wanted = wk::render_stats(*fresh.rnd).cloud_map_hash;
    JAGE_CHECK(wanted != 0 && wk::render_stats(*fresh.rnd).volumetric_clouds);
    for (const char* tier : {"medium", "high"}) {
        Rig rig;
        if (!rig.open("weather-live-tier-test")) return;
        rn::QualityRequest q;
        q.profile = "desktop";
        q.tier = "low";
        const rn::QualityResolution start = rn::resolve_quality(q);
        rn::RenderSettings s = start.settings;
        std::vector<std::string> issues;
        JAGE_CHECK(rn::apply_renderer_json(*rig.rnd, start.renderer, {}, s, issues));
        s.width = 320;
        s.height = 180;
        e::World w;
        (void)wk::build_stage(*rig.rnd, w, 10, wk::WeatherPreset::Overcast, wk::CloudTier::Auto);
        const InPlay play(*rig.rnd);
        const jage::test::HangDeadline deadline(120);
        do JAGE_CHECK(draw(rig, w, s, px)); while (rig.rnd->unsettled() && deadline.open());
        const wk::RenderStats low = wk::render_stats(*rig.rnd);
        JAGE_CHECK(low.layer_clouds && low.cloud_map_hash != 0 && low.cloud_map_hash != wanted && low.cloud_map_frames == 0);

        rn::QualityChange change;
        q.tier = tier;
        change.request(rn::resolve_quality(q));
        std::string error;
        while (change.pending() && deadline.open()) {
            JAGE_CHECK(change.after_frame(*rig.rnd, w, s, false, error));
            s = change.frame_settings(s);
            if (change.pending()) JAGE_CHECK(draw(rig, w, s, px));
        }
        JAGE_CHECK(change.committed());
        const wk::RenderStats hidden = wk::render_stats(*rig.rnd);
        std::uint32_t frames = 0, first = 0, wrong = 0, replaced = 0;
        wk::RenderStats shown;
        std::vector<std::uint8_t> image;
        do {
            JAGE_CHECK(rig.rnd->render_to_image(w, s, image, error));
            shown = wk::render_stats(*rig.rnd);
            ++frames;
            if (shown.cloud_map_hash == wanted && replaced == 0) replaced = frames;
            if (shown.volumetric_clouds) {
                if (first == 0) first = frames;
                if (shown.cloud_map_hash != wanted) ++wrong;
            } else {
                JAGE_CHECK(shown.layer_clouds && (shown.cloud_map_hash == low.cloud_map_hash || shown.cloud_map_hash == wanted));
                JAGE_CHECK(rig.rnd->unsettled());
            }
        } while ((first == 0 || frames < 32) && deadline.open());
        std::printf("live low to %s: hidden %s, first visible march %u, target map at %u, wrong map in %u of %u visible frames, map built over %u frames, %.2f ms build, %.2f ms on frame\n",
                    tier, hidden.volumetric_clouds ? "march" : "layer", first, replaced, wrong, frames, shown.cloud_map_frames, shown.cloud_map_ms, shown.cloud_map_frame_ms);
        JAGE_CHECK(hidden.layer_clouds && hidden.cloud_map_hash == low.cloud_map_hash && hidden.cloud_shadow == low.cloud_shadow);
        JAGE_CHECK(first != 0 && wrong == 0 && shown.volumetric_clouds && shown.cloud_map_hash == wanted);
        JAGE_CHECK(shown.cloud_map_builds == low.cloud_map_builds + 1 && shown.cloud_map_frames == 0);
    }
}

JAGE_TEST(cloud_switch, returning_to_the_shown_map_cancels_the_layers_rows) {
    Rig rig;
    if (!rig.open("weather-map-return-test")) return;
    e::World w;
    (void)wk::build_stage(*rig.rnd, w, 10, wk::WeatherPreset::Overcast, wk::CloudTier::Auto);
    rn::RenderSettings s = small(160, 90, 0);
    s.cloud_shadows = false;
    s.light_shafts = false;
    s.quality_clouds = 2;
    std::vector<float> px;
    JAGE_CHECK(still(rig, w, s, px));
    const wk::RenderStats start = wk::render_stats(*rig.rnd);
    JAGE_CHECK(start.volumetric_clouds && start.cloud_map_hash != 0);

    rig.rnd->set_await_assets(true);
    s.quality_clouds = 1;
    JAGE_CHECK(draw(rig, w, s, px));
    const wk::RenderStats layer = wk::render_stats(*rig.rnd);
    JAGE_CHECK(layer.layer_clouds && layer.cloud_map_hash == start.cloud_map_hash && rig.rnd->unsettled());
    s.quality_clouds = 2;
    const jage::test::HangDeadline deadline(120);
    wk::RenderStats back;
    do {
        JAGE_CHECK(draw(rig, w, s, px));
        back = wk::render_stats(*rig.rnd);
    } while ((!back.volumetric_clouds || back.cloud_fade < 1) && deadline.open());
    std::printf("back after one frame of the layer: %u maps before, %u after, unsettled %d\n", start.cloud_map_builds, back.cloud_map_builds, rig.rnd->unsettled());
    JAGE_CHECK(back.volumetric_clouds && back.cloud_fade == 1 && !rig.rnd->unsettled());
    JAGE_CHECK(back.cloud_map_hash == start.cloud_map_hash && back.cloud_map_builds == start.cloud_map_builds);
    rig.rnd->set_await_assets(false);
}

// a converged still of the clouds alone (the geometry hidden) over black and white, as each pixel's opacity
bool cloud_opacity(Rig& rig, e::World& w, const wk::StageEntities& st, const rn::RenderSettings& s, std::vector<float>& op) {
    std::vector<float> px[2];
    rn::Camera& cam = *w.get<rn::Camera>(st.camera);
    cam.clear_flags = rn::CameraClearFlags::SolidColor;
    cam.layers = 0;
    for (int k = 0; k < 2; ++k) {
        cam.clear_color = k == 0 ? jage::schema::Color{0, 0, 0, 1} : jage::schema::Color{1, 1, 1, 1};
        if (!converged(rig, w, s, px[k])) return false;
    }
    op.assign(std::size_t{s.width} * s.height, 0.0f);
    for (std::size_t i = 0; i < op.size(); ++i) op[i] = 1.0f - (luminance(&px[1][i * 4]) - luminance(&px[0][i * 4]));
    return true;
}

// the edge band's high-frequency energy: the opacity less the mean of its 7 x 7 box, squared, over the pixels of opacity 0.1 to 0.9
double edge_energy(const std::vector<float>& op, std::uint32_t w, std::uint32_t h, std::uint32_t& band) {
    double sum = 0;
    band = 0;
    for (std::uint32_t y = 3; y + 3 < h; ++y)
        for (std::uint32_t x = 3; x + 3 < w; ++x) {
            const float o = op[std::size_t{y} * w + x];
            if (o < 0.1f || o > 0.9f) continue;
            double box = 0;
            for (int k = 0; k < 49; ++k) box += static_cast<double>(op[std::size_t{y + static_cast<std::uint32_t>(k / 7) - 3} * w + x + static_cast<std::uint32_t>(k % 7) - 3]);
            const double hf = static_cast<double>(o) - box / 49.0;
            sum += hf * hf;
            ++band;
        }
    return band > 0 ? sum / band : 0.0;
}

// Acceptance (manual 38, "The closed deck", "The far deck"): Overcast seen from 3600 m is a closed deck to the
// horizon: opacity at least 0.98 in at least 99 % of the pixels below the horizon
JAGE_TEST(deck_closed, overcast_from_3600_m_is_closed_to_the_horizon) {
    Rig rig;
    if (!rig.open("weather-deck-closed-test")) return;
    const rn::RenderSettings s = small(480, 270, 40);
    constexpr float kPitch = -20.0f;
    const double kDeckDip = 2.0 * std::sqrt((3600.0 - 1500.0) * 7.848e-8);  // the deck's horizon on the round earth: 2100 m under the eye, 164 km out
    e::World w;
    const wk::StageEntities st = cloud_stage(rig, w, wk::CaptureWeather::Overcast, 3600.0f, kPitch);
    std::vector<float> op;
    JAGE_CHECK(cloud_opacity(rig, w, st, s, op));
    if (op.empty()) return;
    const rn::Camera& cam = *w.get<rn::Camera>(st.camera);
    const double tan_y = std::tan(static_cast<double>(cam.fov) * kPi / 360.0), pitch = static_cast<double>(kPitch) * kPi / 180.0;
    std::uint32_t below = 0, closed = 0, far_below = 0, far_closed = 0, open_near = 0;
    double open_sum = 0, open_min = 1, open_dist = 0;
    for (std::uint32_t y = 0; y < s.height; ++y) {
        const double up = (1.0 - 2.0 * (y + 0.5) / s.height) * tan_y, dir_y = std::sin(pitch) + std::cos(pitch) * up;
        if (dir_y >= -kDeckDip) continue;
        // the rows that meet the deck's top (2400 m at most) beyond 30 km, where the march fades into the far deck
        const bool far = -dir_y < 1200.0 / 30000.0;
        for (std::uint32_t x = 0; x < s.width; ++x) {
            const bool opaque = op[std::size_t{y} * s.width + x] >= 0.98f;
            ++below;
            closed += opaque ? 1u : 0u;
            far_below += far ? 1u : 0u;
            far_closed += far && opaque ? 1u : 0u;
            open_near += !opaque && -dir_y > 1200.0 / 10000.0 ? 1u : 0u;
            if (!opaque) { const double o = static_cast<double>(op[std::size_t{y} * s.width + x]); open_sum += o; open_min = std::min(open_min, o); open_dist += 1200.0 / -dir_y; }
        }
    }
    std::printf("overcast from 3600 m: %u of %u pixels below the deck's horizon at opacity 0.98 or more (%.2f%%), %u of the %u beyond 30 km, %u open within 10 km\n", closed,
                below, below > 0 ? 100.0 * closed / below : 0.0, far_closed, far_below, open_near);
    if (closed < below) std::printf("the open pixels: opacity %.3f on average, %.3f at least, the deck's top %.1f km out on average\n", open_sum / (below - closed), open_min, open_dist / (below - closed) / 1000.0);
    JAGE_CHECK(below > 20000 && far_below > 0 && static_cast<double>(closed) >= 0.99 * below);
    // the far deck's switch: off, the march fades out and the rows beyond 30 km open (manual 38, "The far deck")
    rn::RenderSettings off = s;
    off.cloud_far_deck = false;
    JAGE_CHECK(cloud_opacity(rig, w, st, off, op));
    std::uint32_t far_off = 0;
    for (std::uint32_t y = 0; y < s.height; ++y) {
        const double up = (1.0 - 2.0 * (y + 0.5) / s.height) * tan_y, dir_y = std::sin(pitch) + std::cos(pitch) * up;
        if (dir_y >= -kDeckDip || -dir_y >= 1200.0 / 30000.0) continue;
        for (std::uint32_t x = 0; x < s.width; ++x) far_off += op[std::size_t{y} * s.width + x] >= 0.98f ? 1u : 0u;
    }
    std::printf("without the far deck: %u of the %u pixels beyond 30 km closed\n", far_off, far_below);
    JAGE_CHECK(!wk::render_stats(*rig.rnd).cloud_far_deck && static_cast<double>(far_off) < 0.5 * far_below);
}

// Bug: the far deck ended 120 km out, so from 8 km over a closed sky a strip under its horizon was open. Its horizon lies 250 km away there
JAGE_TEST(deck_closed, overcast_from_8000_m_reaches_its_own_horizon) {
    Rig rig;
    if (!rig.open("weather-deck-high-test")) return;
    rn::RenderSettings s = small(320, 320, 40);
    s.cloud_alto = s.cloud_cirrus = false;  // the upper layers close the strip on their own
    constexpr float kPitch = -3.0f, kHeight = 8000.0f;
    e::World w;
    const wk::StageEntities st = cloud_stage(rig, w, wk::CaptureWeather::Overcast, kHeight, kPitch);
    w.get<rn::Camera>(st.camera)->fov = 8;
    std::vector<float> op;
    JAGE_CHECK(cloud_opacity(rig, w, st, s, op));
    if (op.empty()) return;
    // the deck's plane at three quarters of its depth, as the far deck takes it: 5825 m under the eye
    const double drop = static_cast<double>(kHeight) - 1500.0 - 0.75 * 900.0, bend = 7.848e-8, dip = 2.0 * std::sqrt(drop * bend), at_reach = drop / 120000.0 + bend * 120000.0;
    const double pixel = 2.0 * std::tan(4.0 * kPi / 180.0) / s.height;  // the march's texel is two of them
    std::uint32_t strip = 0, closed = 0, above = 0, above_closed = 0;
    for (std::uint32_t y = 0; y < s.height; ++y) {
        const double down = -static_cast<double>(kPitch) * kPi / 180.0 + (2.0 * (y + 0.5) / s.height - 1.0) * std::tan(4.0 * kPi / 180.0);
        for (std::uint32_t x = 0; x < s.width; ++x) {
            const bool opaque = op[std::size_t{y} * s.width + x] >= 0.98f;
            if (down > dip + 3.0 * pixel && down < at_reach * 0.99) { ++strip; closed += opaque ? 1u : 0u; }
            if (down < dip * 0.9) { ++above; above_closed += opaque ? 1u : 0u; }
        }
    }
    std::printf("overcast from 8000 m: %u of the %u pixels between 120 km and the deck's horizon closed, %u of the %u above it\n", closed, strip, above_closed, above);
    JAGE_CHECK(strip > 2000 && static_cast<double>(closed) >= 0.98 * strip);
    JAGE_CHECK(above > 2000 && above_closed == 0);
}

// Acceptance (bug, manual 38 "The far deck"): a broken cover is marched past the 40 km a closed deck's march ends at: what stands under 1.8 degrees
// from the ground lies further out and is there without the far deck, which drew it as walls and flat strips
JAGE_TEST(deck_closed, a_broken_cover_is_marched_to_the_horizon) {
    Rig rig;
    if (!rig.open("weather-deck-broken-test")) return;
    const rn::RenderSettings s = small(480, 270, 40);
    constexpr double kPitch = 2.0 * kPi / 180.0;
    e::World w;
    const wk::StageEntities st = cloud_stage(rig, w, wk::CaptureWeather::Scattered, 2.0f, 2.0f);
    w.get<rn::Camera>(st.camera)->fov = 10.0f;
    wk::Weather& we = *w.get<wk::Weather>(st.weather);
    wk::make_custom(we);
    we.wind_speed = 0;
    we.cloud_altitude = 1500.0f;
    std::vector<float> with_deck, without_deck;
    JAGE_CHECK(cloud_opacity(rig, w, st, s, with_deck));
    rn::RenderSettings off = s;
    off.cloud_far_deck = false;
    JAGE_CHECK(cloud_opacity(rig, w, st, off, without_deck));
    if (with_deck.empty() || with_deck.size() != without_deck.size()) return;
    const double tan_y = std::tan(static_cast<double>(w.get<rn::Camera>(st.camera)->fov) * kPi / 360.0);
    std::uint32_t far = 0, cloudy = 0, changed = 0;
    for (std::uint32_t y = 0; y < s.height; ++y) {
        const double v = (1.0 - 2.0 * (y + 0.5) / s.height) * tan_y, up = std::atan2(std::sin(kPitch) + std::cos(kPitch) * v, std::cos(kPitch) - std::sin(kPitch) * v) * 180.0 / kPi;
        if (up < 0.8 || up > 1.8) continue;
        for (std::uint32_t x = 0; x < s.width; ++x) {
            const std::size_t i = std::size_t{y} * s.width + x;
            ++far;
            cloudy += without_deck[i] > 0.5f ? 1u : 0u;
            changed += std::fabs(with_deck[i] - without_deck[i]) > 0.02f ? 1u : 0u;
        }
    }
    std::printf("a broken cover from the ground, 0.8 to 1.8 degrees up: %u of %u pixels cloudy without the far deck, %u changed by it\n", cloudy, far, changed);
    JAGE_CHECK(far > 5000 && cloudy * 4 > far && changed == 0);
}

// Acceptance (bug, manual 38 "The fog layer"): a fog layer of 0.1 per metre and 2000 m at noon leaves the frame and the clouds' ambient
// finite: the light above the layer is read through the air, not as the light below it times an overflowing gain
JAGE_TEST(cloud_dense_fog, a_dense_tall_fog_layer_leaves_the_clouds_finite) {
    Rig rig;
    if (!rig.open("weather-cloud-dense-fog-test")) return;
    e::World w;
    const wk::StageEntities st = cloud_stage(rig, w, wk::CaptureWeather::Scattered, 2.0f, 30.0f);
    wk::Weather& we = *w.get<wk::Weather>(st.weather);
    wk::make_custom(we);
    we.fog_layer_density = 0.1f;
    we.fog_layer_height = 2000.0f;
    std::vector<float> px;
    JAGE_CHECK(converged(rig, w, small(160, 90, 40), px, 4));
    std::size_t bad = 0;
    for (float v : px) bad += std::isfinite(v) ? 0u : 1u;
    const wk::RenderStats st_after = wk::render_stats(*rig.rnd);
    const float* low = st_after.cloud_ambient_low;
    std::printf("a fog layer of 0.1 per metre and 2000 m at noon: %zu of %zu values not finite, the clouds' ambient at their base %g %g %g\n", bad,
                px.size(), static_cast<double>(low[0]), static_cast<double>(low[1]), static_cast<double>(low[2]));
    JAGE_CHECK(!px.empty() && bad == 0);
    for (int i = 0; i < 3; ++i) JAGE_CHECK(std::isfinite(low[i]) && low[i] > 0.0f);
}

// Acceptance (bug, manual 38 "The way of the wind"): the drift integrates the wind over the frames' time: a wind 1 m/s stronger an hour
// in moves the field by a frame's worth, not 3.6 km, and a million seconds in a frame's step is the wind's to the micrometre
JAGE_TEST(cloud_wind_change, the_drift_integrates_the_wind) {
    Rig rig;
    if (!rig.open("weather-cloud-wind-change-test")) return;
    e::World w;
    const wk::StageEntities st = cloud_stage(rig, w, wk::CaptureWeather::Scattered, 2.0f, 30.0f);
    wk::Weather& we = *w.get<wk::Weather>(st.weather);
    wk::make_custom(we);
    we.wind_speed = 5;
    std::vector<float> a, b;
    const double t0 = 3600.0, frame = 1.0 / 30.0;
    for (int f = 0; f < 3; ++f) JAGE_CHECK(draw(rig, w, small(160, 90, static_cast<float>(t0 + f * frame)), a));
    const wk::RenderStats before = wk::render_stats(*rig.rnd);
    we.wind_speed = 6;
    rn::RenderSettings s = small(160, 90, 0);
    s.time_seconds = t0 + 3 * frame;
    JAGE_CHECK(draw(rig, w, s, b));
    const wk::RenderStats after = wk::render_stats(*rig.rnd);
    const double moved = std::hypot(after.cloud_drift[0] - before.cloud_drift[0], after.cloud_drift[1] - before.cloud_drift[1]);
    // a million seconds in: one frame's step against the wind's
    s.time_seconds = 1e6;
    JAGE_CHECK(draw(rig, w, s, b));
    const wk::RenderStats far0 = wk::render_stats(*rig.rnd);
    s.time_seconds = 1e6 + frame;
    JAGE_CHECK(draw(rig, w, s, b));
    const wk::RenderStats far1 = wk::render_stats(*rig.rnd);
    const double step = std::hypot(far1.cloud_drift[0] - far0.cloud_drift[0], far1.cloud_drift[1] - far0.cloud_drift[1]);
    std::printf("the wind 5 -> 6 m/s an hour in: the field moved %.4f m in the frame; a million seconds in a frame's step is %.9f m (the wind's %.9f)\n", moved, step, 6.0 * frame);
    JAGE_CHECK(moved < 1.0 && std::fabs(step - 6.0 * frame) < 1e-6);
    // a turn of the wind by a degree an hour in: the cirrus fibres over the camera move by a frame's travel, not about a far point
    const auto wrapped = [](double d) { return d - 8100.0 * std::round(d / 8100.0); };  // the fibres' frame's period
    we.wind_speed = 5;
    s.time_seconds = t0;
    JAGE_CHECK(draw(rig, w, s, b));
    s.time_seconds = t0 + frame;
    JAGE_CHECK(draw(rig, w, s, b));
    const wk::RenderStats straight = wk::render_stats(*rig.rnd);
    we.wind_direction += 1.0f;
    s.time_seconds = t0 + 2 * frame;
    JAGE_CHECK(draw(rig, w, s, b));
    const wk::RenderStats turned = wk::render_stats(*rig.rnd);
    const double along = wrapped(turned.cloud_cirrus_at_camera[0] - straight.cloud_cirrus_at_camera[0]), across = wrapped(turned.cloud_cirrus_at_camera[1] - straight.cloud_cirrus_at_camera[1]);
    const double cirrus = std::hypot(along * 4.0, across);  // clouds.slang's kCirrusFibreLength
    const double unanchored = std::hypot(wrapped(along - turned.cloud_cirrus_offset[0] + straight.cloud_cirrus_offset[0]) * 4.0, wrapped(across - turned.cloud_cirrus_offset[1] + straight.cloud_cirrus_offset[1]));
    std::printf("the wind turned a degree an hour in: the cirrus over the camera moved %.4f m in the frame (the wind's %.4f; %.1f m without the offset)\n", cirrus, 5.0 * frame, unanchored);
    JAGE_CHECK(straight.cloud_cirrus_axis[0] != turned.cloud_cirrus_axis[0] && cirrus < 5.0 * frame + 0.05);
}

// The clouds are drawn where the simulation's way puts them, after two changes and a written wind, by a renderer that saw them and by one that starts then
JAGE_TEST(cloud_way, the_renderer_draws_the_way_the_simulation_keeps) {
    Rig rig;
    if (!rig.open("weather-cloud-way-test")) return;
    e::World w;
    const wk::StageEntities st = cloud_stage(rig, w, wk::CaptureWeather::Scattered, 2.0f, 30.0f);
    constexpr std::uint32_t kHz = 30;
    jage::sim::Simulation sim(w, kHz);
    const auto drawn = [&] {
        rn::RenderSettings s = small(160, 90, 0);
        s.time_seconds = sim.elapsed_seconds();
        s.sim_step = sim.step();
        s.sim_base_hz = kHz;
        std::vector<float> px;
        JAGE_CHECK(draw(rig, w, s, px));
        const wk::RenderStats stats = wk::render_stats(*rig.rnd);
        return std::array<double, 2>{stats.cloud_drift[0], stats.cloud_drift[1]};
    };
    const auto kept = [&] { const wk::CloudMoment m = wk::cloud_moment(w, sim.step(), kHz); return std::array<double, 2>{m.drift[0], m.drift[1]}; };
    std::array<double, 2> before = drawn();
    double furthest = 0;
    bool same = true;
    const auto play = [&](int steps) {
        for (int k = 0; k < steps; ++k) {
            (void)sim.run(1);
            if (k > 1 && k % 15 != 0) { before = kept(); continue; }
            const std::array<double, 2> now = drawn();
            furthest = std::max(furthest, std::hypot(now[0] - before[0], now[1] - before[1]));
            same = same && now == kept() && rig.rnd->frame_override().wind_way == wk::wind_way(w, static_cast<double>(sim.step()) / kHz, kHz).length;
            before = now;
        }
    };
    play(60);
    wk::Weather* we = w.get<wk::Weather>(st.weather);
    we->target = wk::WeatherPreset::Storm; we->transition_seconds = 1; we->transition_start = sim.step();
    play(60);
    we = w.get<wk::Weather>(st.weather);
    we->preset = wk::WeatherPreset::Storm; we->target = wk::WeatherPreset::Rain; we->transition_start = sim.step();
    play(20);
    we = w.get<wk::Weather>(st.weather);
    wk::make_custom(*we);
    we->transition_seconds = 0; we->wind_speed = 9; we->wind_direction = 250;
    play(40);
    wk::detach_renderer(*rig.rnd);
    wk::attach_renderer(*rig.rnd);
    const std::array<double, 2> started = drawn();
    std::printf("the drift %.6f %.6f, a renderer started there %.6f %.6f; at most %.3f m in a frame (a storm's %.3f)\n", before[0], before[1], started[0], started[1], furthest, 24.0 / kHz);
    JAGE_CHECK(same && started == kept() && started == before);
    JAGE_CHECK(furthest < 24.0 / kHz + 0.01);
}

JAGE_TEST(cloud_silhouette, half_history_keeps_a_white_deck_off_posts_and_branches) {
    Rig rig;
    if (!rig.open("weather-cloud-history-edge-test")) return;
    rn::RenderSettings s = small(112, 72, 40);
    s.water_weather_tier = rn::WaterWeatherTier::High;
    s.cloud_shadows = s.light_shafts = false;
    e::World w;
    const wk::StageEntities st = cloud_stage(rig, w, wk::CaptureWeather::Overcast, 100, 90);
    w.get<rn::Light>(st.light)->shadows = false;
    wk::Weather& we = *w.get<wk::Weather>(st.weather);
    wk::make_custom(we);
    we.cloud_type = we.wind_speed = we.fog_density = we.fog_layer_density = we.cirrus = 0;
    we.cloud_coverage = we.cloud_density = 1;
    rn::Camera& cam = *w.get<rn::Camera>(st.camera);
    cam.fov = 20;
    cam.clear_flags = rn::CameraClearFlags::SolidColor;
    w.get<Transform>(st.camera)->position = {0, 100, 0};

    // Looking straight up. Dimensions in pixels at the initial pose, including posts on alternate columns of the history.
    const float unit = 40.0f * std::tan(cam.fov * static_cast<float>(kPi / 360.0)) / static_cast<float>(s.height);
    std::uint64_t id = 71000;
    const auto wood = [&](float x, float z, float width, float height, float angle) {
        const e::Entity part = glowing_wall(rig, w, {x * unit, 120, z * unit}, {width * unit, 0.04f, height * unit}, 0, id);
        id += 2;
        w.get<Transform>(part)->rotation = {0, std::sin(angle * 0.5f), 0, std::cos(angle * 0.5f)};
    };
    wood(-37.5f, 0, 1, 54, 0);
    wood(-30.5f, 0, 1, 50, 0);
    wood(34, 0, 2, 52, 0);
    wood(0, -9, 9, 48, 0);
    for (float side : {-1.0f, 1.0f}) {
        wood(side * 10, 4, 2, 32, side * 0.72f);
        wood(side * 8, 15, 1, 26, side * 0.48f);
        wood(side * 15, 16, 1.5f, 23, side * 0.95f);
        wood(side * 18, 19, 1, 21, -side * 0.32f);
    }

    constexpr int kFrames = 60;
    const std::size_t count = std::size_t{s.width} * s.height;
    std::vector<float> px;
    std::vector<std::uint8_t> solid(kFrames * count);
    std::vector<float> full(kFrames * count);
    wk::set_cloud_debug(*rig.rnd, wk::CloudDebug::AerialTransmittance);
    for (std::uint32_t samples : {1u, 4u}) for (bool moving : {false, true}) {
        s.msaa = cam.msaa = samples;
        const auto frame = [&](int f) {
            // A sixth of a pixel per frame about the camera's up axis.
            const float a = moving ? static_cast<float>(f) * unit / 240.0f : 0.0f;
            const float c = 0.70710678f * std::cos(a), d = 0.70710678f * std::sin(a);
            w.get<Transform>(st.camera)->rotation = {c, d, d, c};
            return draw(rig, w, s, px) && px.size() == 4 * count;
        };
        // White clear behind unlit black geometry. Even one covered sample sets the nearest scene depth.
        we.cloud_tier = wk::CloudTier::Off;
        cam.clear_color = {1, 1, 1, 1};
        std::size_t partial = 0;
        for (int f = 0; f < (moving ? kFrames : 1); ++f) {
            if (!frame(f)) { JAGE_CHECK(false); return; }
            const float white = px[0];
            JAGE_CHECK(white > 0);
            for (std::size_t i = 0; i < count; ++i) {
                solid[static_cast<std::size_t>(f) * count + i] = px[4 * i] < 0.9f * white;
                if (px[4 * i] > 0.1f * white && px[4 * i] < 0.9f * white) ++partial;
            }
        }
        JAGE_CHECK((samples == 4) == (partial > 0));
        we.cloud_tier = wk::CloudTier::Volumetric;
        cam.clear_color = {0, 0, 0, 1};
        for (std::uint32_t march : {2u, 4u}) {
            s.cloud_march_divisor = march;
            jage::core::Sha256Stream control;
            std::size_t leaks = 0, rims = 0, open = 0;
            float brightest = 0, darkest = 0;
            for (std::uint32_t divisor : {1u, 2u}) {
                s.cloud_history_divisor = divisor;
                wk::reset_cloud_history(*rig.rnd);
                for (int f = 0; f < kFrames; ++f) {
                    if (!frame(f)) { JAGE_CHECK(false); return; }
                    const wk::RenderStats stats = wk::render_stats(*rig.rnd);
                    JAGE_CHECK(stats.cloud_span == march && stats.cloud_history_span == divisor);
                    JAGE_CHECK((stats.cloud_history_frames == 1) == (f == 0));
                    float* ref = full.data() + static_cast<std::size_t>(f) * count;
                    if (divisor == 1) {
                        control.update(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(px.data()), px.size() * sizeof(float)));
                        for (std::size_t i = 0; i < count; ++i) ref[i] = luminance(&px[4 * i]);
                        continue;
                    }
                    const auto* mask = solid.data() + (moving ? static_cast<std::size_t>(f) * count : 0);
                    std::size_t wood_pixels = 0, sky_pixels = 0;
                    float noise = 0;
                    // The clear strip along the left edge gives this frame's variation in the white deck.
                    for (std::size_t i = 0; i < count; i += s.width)
                        noise = std::max(noise, std::abs(ref[i] - luminance(&px[4 * i])));
                    for (std::size_t i = s.width; i + s.width < count; ++i) {
                        const float delta = luminance(&px[4 * i]) - ref[i];
                        // A lone sample of wood can lie in the colour and not in the depth the clouds stop at.
                        if (mask[i] && ref[i] > 0.5f) {
                            ++open;
                        } else if (mask[i]) {
                            ++wood_pixels;
                            brightest = std::max(brightest, delta);
                            if (!(delta <= 0.001f)) ++leaks;
                        } else if (mask[i - 1] || mask[i + 1] || mask[i - s.width] || mask[i + s.width]) {
                            if (ref[i] > 0.5f) ++sky_pixels;
                            darkest = std::max(darkest, -delta);
                            if (!(-delta <= noise + 0.025f)) ++rims;
                        }
                    }
                    JAGE_CHECK(wood_pixels > 400 && sky_pixels > 200 && noise < 0.1f);
                }
            }
            std::printf("cloud edge %ux march %u moving %d full %s, wood %zu (+%.5f), sky %zu (-%.5f), open %zu\n",
                        samples, march, moving ? 1 : 0, control.finish().hex().c_str(), leaks, static_cast<double>(brightest), rims, static_cast<double>(darkest), open);
            JAGE_CHECK(leaks == 0 && rims == 0 && open < 10);
        }
    }
}

// Acceptance (bug, manual 38 "The march's origin"): at Medium without a history the boxes' silhouettes and thin poles read the
// same with the volumetric clouds as with the layer tier, whose clouds lie in the sky behind them: no cloud lands on a surface in front
JAGE_TEST(cloud_silhouette, the_upsample_puts_no_cloud_on_a_surface_in_front) {
    Rig rig;
    if (!rig.open("weather-cloud-silhouette-test")) return;
    rn::RenderSettings s = small(320, 180, 40);
    s.water_weather_tier = rn::WaterWeatherTier::Medium;
    s.cloud_shadows = s.light_shafts = false;  // each tier's clouds would shade the boxes and the air their own way
    s.neutral_light = true;
    std::vector<float> geo[2], tier[2];
    e::World w;
    const wk::StageEntities st = cloud_stage(rig, w, wk::CaptureWeather::Scattered, 2.0f, 8.0f);
    // five poles 0.25 m thick 30 m out, about a pixel wide: thinner than the march's 4 px texels
    rn::MeshRenderer building{};
    e::Query meshes(w, e::QueryDesc{{e::type_id<Transform>(), e::type_id<rn::MeshRenderer>()}, {}, {}, {}, false});
    meshes.each_chunk([&](e::ChunkView& v) {
        const auto t = v.get<Transform>();
        const auto m = v.get<rn::MeshRenderer>();
        for (std::size_t i = 0; i < v.count; ++i)
            if (t[i].scale.y == 5.0f) building = m[i];
    });
    for (int k = 0; k < 5; ++k) {
        const e::Entity pole = w.create<Transform, rn::MeshRenderer>();
        w.get<Transform>(pole)->position = {-8.0f + 4.0f * static_cast<float>(k), 20.0f, -30.0f};
        w.get<Transform>(pole)->scale = {0.25f, 40.0f, 0.25f};
        *w.get<rn::MeshRenderer>(pole) = building;
    }
    wk::Weather& we = *w.get<wk::Weather>(st.weather);
    rn::Camera& cam = *w.get<rn::Camera>(st.camera);
    // the geometry's pixels: those two clear colours do not change, the clouds off
    we.cloud_tier = wk::CloudTier::Off;
    cam.clear_flags = rn::CameraClearFlags::SolidColor;
    for (int k = 0; k < 2; ++k) {
        cam.clear_color = k == 0 ? jage::schema::Color{0, 0, 0, 1} : jage::schema::Color{1, 0, 1, 1};
        JAGE_CHECK(draw(rig, w, s, geo[k]));
    }
    cam.clear_flags = rn::CameraClearFlags::Skybox;
    for (int k = 0; k < 2; ++k) {
        we.cloud_tier = k == 0 ? wk::CloudTier::Layer : wk::CloudTier::Volumetric;
        wk::reset_cloud_history(*rig.rnd);
        JAGE_CHECK(draw(rig, w, s, tier[k]));
    }
    if (geo[0].empty() || geo[1].empty() || tier[0].empty() || tier[1].empty()) return;
    const auto solid = [&](int x, int y) { const std::size_t i = (std::size_t(y) * s.width + std::size_t(x)) * 4; return std::fabs(geo[0][i] - geo[1][i]) + std::fabs(geo[0][i + 2] - geo[1][i + 2]) < 1e-4f; };
    // over the horizon: the ground's own edge lies in kilometres of haze, which each tier's sky lights its own way
    const double tan_y = std::tan(static_cast<double>(cam.fov) * kPi / 360.0);
    const int horizon = static_cast<int>((0.5 + 0.5 * std::tan(8.0 * kPi / 180.0) / tan_y) * s.height) - 4;
    double edge = 0, inner = 0, thin = 0;
    std::uint32_t edges = 0, inners = 0, thins = 0;
    for (int y = 3; y < std::min(horizon, static_cast<int>(s.height) - 3); ++y)
        for (int x = 3; x + 3 < static_cast<int>(s.width); ++x) {
            if (!solid(x, y)) continue;
            bool near_sky = false;
            for (int dy = -3; dy <= 3 && !near_sky; ++dy)
                for (int dx = -3; dx <= 3 && !near_sky; ++dx) near_sky = !solid(x + dx, y + dy);
            const std::size_t i = (std::size_t(y) * s.width + std::size_t(x)) * 4;
            const double d = std::fabs(static_cast<double>(luminance(&tier[1][i]) - luminance(&tier[0][i])));
            (near_sky ? edge : inner) += d;
            ++(near_sky ? edges : inners);
            // a pole's pixel: sky two pixels to either side
            if (!solid(x - 2, y) && !solid(x + 2, y)) { thin += d; ++thins; }
        }
    std::printf("the boxes at Medium without a history: %u silhouette pixels change by %.5f with the volumetric clouds, %u inner ones by %.5f\n", edges,
                edges > 0 ? edge / edges : 0.0, inners, inners > 0 ? inner / inners : 0.0);
    std::printf("the poles: %u pixels change by %.5f\n", thins, thins > 0 ? thin / thins : 0.0);
    JAGE_CHECK(edges > 100 && edge / edges < 0.002 && thins > 20 && thin / thins < 0.002);
}

// Acceptance (bug, manual 38 "The cloud model"): a still after a teleport 100 km away matches the still of a camera that was there all
// along: the jump takes a whole map at once and restarts the history with it, so no frame accumulates the old window's clamped edge
JAGE_TEST(cloud_teleport, a_still_after_a_teleport_matches_one_taken_there) {
    const rn::RenderSettings s = small(160, 90, 40);
    std::vector<float> px[2];
    for (int k = 0; k < 2; ++k) {
        Rig rig;
        if (!rig.open("weather-cloud-teleport-test")) return;
        e::World w;
        const wk::StageEntities st = cloud_stage(rig, w, wk::CaptureWeather::Scattered, 2.0f, 30.0f);
        w.get<rn::Camera>(st.camera)->layers = 0;
        Transform& tr = *w.get<Transform>(st.camera);
        // a first frame at the world's origin for both: the renderer's origin starts there, so both stills draw about the same one
        JAGE_CHECK(draw(rig, w, s, px[k]));
        if (k == 1) tr.position.x = 100000.0f;
        for (int f = 0; f < 40; ++f) JAGE_CHECK(draw(rig, w, s, px[k]));
        tr.position.x = 100000.0f;
        // the teleport's first frame reads the new camera: the whole map and the history's restart come with it
        JAGE_CHECK(converged(rig, w, s, px[k]));
    }
    if (px[0].empty() || px[1].empty()) return;
    double sum = 0, most = 0;
    for (std::size_t i = 0; i < px[0].size(); ++i) {
        const double d = std::fabs(static_cast<double>(px[0][i] - px[1][i]));
        sum += d;
        most = std::max(most, d);
    }
    std::printf("a still after a 100 km teleport against one taken there: mean difference %.6f, largest %.6f\n", sum / static_cast<double>(px[0].size()), most);
    JAGE_CHECK(most < 1e-3);
}

// Bug (manual 05, "Frame threads and loading"): live, a source's first map, a teleport's and the one of clouds that come back were built whole on a frame
JAGE_TEST(cloud_teleport, live_play_builds_no_whole_map_on_a_frame) {
    Rig rig;
    if (!rig.open("weather-cloud-map-live-test")) return;
    if (!jage::jobs::started()) jage::jobs::start(0);
    rig.rnd->set_await_assets(true);
    e::World w;
    const wk::StageEntities st = cloud_stage(rig, w, wk::CaptureWeather::Scattered, 2.0f, 30.0f);
    rn::RenderSettings s = small(160, 90, 40);
    std::vector<float> px;
    // the frames until a map built after `builds` shows, the pool run empty after each; 0 when none came in 16
    const auto frames_to_map = [&](std::uint32_t builds) -> std::uint32_t {
        for (std::uint32_t f = 1; f <= 16; ++f) {
            if (!draw(rig, w, s, px)) return 0;
            if (wk::render_stats(*rig.rnd).cloud_map_builds > builds) return f;
            const jage::test::HangDeadline deadline(120);
            while (jage::jobs::outstanding() != 0 && deadline.open()) std::this_thread::yield();
        }
        return 0;
    };
    const std::uint32_t first = frames_to_map(0);
    wk::RenderStats rs = wk::render_stats(*rig.rnd);
    std::printf("live: the first map stood in frame %u, built over %u frames\n", first, rs.cloud_map_frames);
    JAGE_CHECK(first >= 2 && first <= 3 && rs.cloud_map_builds == 1 && rs.cloud_map_frames == 0);
    w.get<Transform>(st.camera)->position.x = 100000.0f;
    const std::uint32_t moved = frames_to_map(1);
    rs = wk::render_stats(*rig.rnd);
    std::printf("live: a teleport's map stood in frame %u, built over %u frames\n", moved, rs.cloud_map_frames);
    JAGE_CHECK(moved >= 2 && moved <= 3 && rs.cloud_map_builds == 2 && rs.cloud_map_frames == 0);
    s.quality_clouds = 3;  // off: the map goes
    for (int f = 0; f < 3; ++f) JAGE_CHECK(draw(rig, w, s, px));
    JAGE_CHECK(!wk::render_stats(*rig.rnd).volumetric_clouds && !wk::render_stats(*rig.rnd).layer_clouds);
    s.quality_clouds = 255;
    const std::uint32_t back = frames_to_map(2);
    rs = wk::render_stats(*rig.rnd);
    std::printf("live: the map of clouds that come back stood in frame %u, built over %u frames\n", back, rs.cloud_map_frames);
    JAGE_CHECK(back >= 2 && back <= 3 && rs.cloud_map_builds == 3 && rs.cloud_map_frames == 0);
    rig.rnd->set_await_assets(false);
}

// Acceptance (bug, manual 38 "The cloud model"): at 30 frames a second an Overcast to Storm transition's stairs (15 frames each) do not
// starve the map: a build in flight finishes and the newest stair's starts after it, so the shown map follows the transition
JAGE_TEST(cloud_map_stairs, the_map_follows_a_transition_whose_stairs_are_shorter_than_a_build) {
    Rig rig;
    if (!rig.open("weather-cloud-map-stairs-test")) return;
    e::World w;
    const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 14, wk::WeatherPreset::Overcast, wk::CloudTier::Volumetric);
    wk::Weather& we = *w.get<wk::Weather>(st.weather);
    we.target = wk::WeatherPreset::Storm;
    we.transition_seconds = 12;
    we.transition_start = 1;
    std::vector<float> px;
    std::uint32_t first = 0, during = 0;
    for (int frame = 0; frame <= 30 * 13; ++frame) {
        if (!draw(rig, w, small(64, 36, static_cast<float>(frame) / 30.0f), px)) return;
        const std::uint32_t builds = wk::render_stats(*rig.rnd).cloud_map_builds;
        if (frame == 30) first = builds;
        if (frame == 30 * 13) during = builds - first;
    }
    std::printf("Overcast to Storm over 12 s at 30 frames a second: %u maps shown during the transition\n", during);
    JAGE_CHECK(first >= 1 && during >= 8);
}

// Acceptance (bug, manual 38 "Switches"): clouds Off draws no cloud anywhere: Overcast with its clouds Off renders the boxes and the sky
// the same with another seed, which would move the cirrus and the bake's layer if either were left
JAGE_TEST(clouds_off, off_leaves_no_cirrus_and_no_clouds_in_the_bake) {
    Rig rig;
    if (!rig.open("weather-clouds-off-test")) return;
    const rn::RenderSettings s = small(160, 90, 40);
    std::vector<float> px[2];
    for (int k = 0; k < 2; ++k) {
        e::World w;
        const wk::StageEntities st = cloud_stage(rig, w, wk::CaptureWeather::Overcast, 2.0f, 30.0f);
        wk::Weather& we = *w.get<wk::Weather>(st.weather);
        we.cloud_tier = wk::CloudTier::Off;
        if (k == 1) we.seed = 7;
        JAGE_CHECK(converged(rig, w, s, px[k]));
    }
    if (px[0].empty() || px[1].empty()) return;
    double most = 0;
    for (std::size_t i = 0; i < px[0].size(); ++i) most = std::max(most, std::fabs(static_cast<double>(px[0][i] - px[1][i])));
    std::printf("Overcast with its clouds off against another seed: the largest difference %.6f\n", most);
    JAGE_CHECK(most < 1e-4);
}

// Acceptance (manual 38, "The layer tier"): the layer draws its clouds where the weather map places cells, as the
// volumetric tier does: straight up at Scattered it adds next to nothing over empty cells and clouds over whole ones
JAGE_TEST(layer_map, the_layer_tier_reads_the_volumetric_clouds_map) {
    Rig rig;
    if (!rig.open("weather-layer-map-test")) return;
    const rn::RenderSettings s = small(64, 64, 0);
    std::vector<std::array<double, 2>> empty, whole;
    for (int i = 0; i < 400 && (empty.size() < 4 || whole.size() < 4); ++i) {
        const double x = 3000.0 * (i % 20), z = 3000.0 * (i / 20);
        const float place = wk::cloud_placement(1, x, z);
        if (place < 0.45f && empty.size() < 4) empty.push_back({x, z});
        if (place > 0.9f && whole.size() < 4) whole.push_back({x, z});
    }
    JAGE_CHECK(empty.size() == 4 && whole.size() == 4);
    double added[2][2] = {{0, 0}, {0, 0}};
    for (int k = 0; k < 2; ++k)
        for (int set = 0; set < 2; ++set)
            for (const auto& at : set == 0 ? empty : whole) {
                e::World w;
                const wk::StageEntities st = cloud_stage(rig, w, wk::CaptureWeather::Scattered, 2.0f, 89.9f);
                wk::Weather& we = *w.get<wk::Weather>(st.weather);
                we.seed = 1;
                rn::Camera& cam = *w.get<rn::Camera>(st.camera);
                cam.layers = 0;
                cam.fov = 4;
                w.get<Transform>(st.camera)->position = {static_cast<float>(at[0]), 2.0f, static_cast<float>(at[1])};
                std::vector<float> on, off;
                we.cloud_tier = k == 0 ? wk::CloudTier::Layer : wk::CloudTier::Volumetric;
                JAGE_CHECK(converged(rig, w, s, on));
                we.cloud_tier = wk::CloudTier::Off;
                JAGE_CHECK(converged(rig, w, s, off));
                if (on.empty() || off.empty()) return;
                double sum = 0;
                for (std::size_t i = 0; i < std::size_t{s.width} * s.height; ++i) sum += std::fabs(static_cast<double>(luminance(&on[i * 4]) - luminance(&off[i * 4])));
                added[k][set] += sum / static_cast<double>(std::size_t{s.width} * s.height) / 4.0;
            }
    std::printf("straight up at Scattered, the change the clouds add over empty and whole cells: layer %.4f and %.4f, volumetric %.4f and %.4f\n", added[0][0],
                added[0][1], added[1][0], added[1][1]);
    JAGE_CHECK(added[0][1] > 4.0 * added[0][0] && added[1][1] > 4.0 * added[1][0]);
}

// Bug: a live view of the layer called itself settled while its map, the relief or its shadow's pipeline were on their way, so an editor's
// view at rest kept the soft clouds
JAGE_TEST(layer_map, a_live_view_at_rest_draws_on_until_its_clouds_stand) {
    Rig rig;
    if (!rig.open("weather-layer-settled-test")) return;
    rig.rnd->set_await_assets(true);
    e::World w, bare;
    const wk::StageEntities st = cloud_stage(rig, w, wk::CaptureWeather::Scattered, 2.0f, 30.0f);
    wk::Weather& we = *w.get<wk::Weather>(st.weather);
    we.cloud_tier = wk::CloudTier::Layer;
    const wk::StageEntities none = cloud_stage(rig, bare, wk::CaptureWeather::Scattered, 2.0f, 30.0f);
    bare.destroy(none.sky);
    bare.destroy(none.weather);
    rn::RenderSettings s = small(160, 90, 40);
    s.light_shafts = false;
    s.cloud_shadows = false;
    std::vector<float> px;
    const jage::test::HangDeadline deadline(120);
    const auto settle = [&] {
        std::size_t frames = 0;
        do { JAGE_CHECK(draw(rig, w, s, px)); ++frames; } while (rig.rnd->unsettled() && deadline.open());
        return frames;
    };
    const std::size_t first = settle();
    const std::vector<float> rest = px;
    // whatever still runs beside the frames lands now, and the picture at rest keeps its clouds
    for (int k = 0; k < 40; ++k) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        JAGE_CHECK(draw(rig, w, s, px));
    }
    double light = 0, moved = 0;
    for (std::size_t i = 0; i < px.size() && i < rest.size(); i += 4) {
        light += static_cast<double>(luminance(&rest[i]));
        moved += std::fabs(static_cast<double>(luminance(&px[i]) - luminance(&rest[i])));
    }
    const std::uint32_t maps = wk::render_stats(*rig.rnd).cloud_map_builds;
    // another seed's map is built behind the one that stands
    we.seed += 1;
    const std::size_t second = settle();
    const std::uint32_t maps_after = wk::render_stats(*rig.rnd).cloud_map_builds;
    // the shadow's pipeline on a slow worker; a world without a sky lacks nothing meanwhile
    rig.rnd->set_threaded_pipelines(true, 0, 100'000'000);
    s.cloud_shadows = true;
    JAGE_CHECK(draw(rig, w, s, px));
    const bool waits = rig.rnd->unsettled();
    JAGE_CHECK(draw(rig, bare, s, px));
    const bool waits_bare = rig.rnd->unsettled();
    (void)settle();
    const std::uint32_t shadow = wk::render_stats(*rig.rnd).cloud_shadow;
    std::printf("the layer live: settled after %zu frames, then the picture moves by %.5f of its light; another seed %zu frames; its shadow waits %d, in a world without a sky %d, then %u texels\n", first, moved / light, second,
                waits ? 1 : 0, waits_bare ? 1 : 0, shadow);
    JAGE_CHECK(first > 1 && maps == 1 && moved < 1e-3 * light);
    JAGE_CHECK(second > 1 && maps_after == 2);
    const bool shadowed = rn::Renderer::cloud_shadow_capable(*rig.dev);
    JAGE_CHECK(waits == shadowed && !waits_bare && (shadow != 0) == shadowed);
    rig.rnd->set_threaded_pipelines(false);
    rig.rnd->set_await_assets(false);
}

// Acceptance (bug, manual 38 "The layer tier"): the low tier's clouds have edges of their own: along the picture's rows next to no strong
// step stands in a run of six or more equal ones, the ramp a texel of the sky's map draws
JAGE_TEST(layer_edges, no_edge_at_low_shows_the_texels_of_the_skys_map) {
    Rig rig;
    if (!rig.open("weather-layer-edges-test")) return;
    rn::RenderSettings s = small(640, 360, 40);
    s.water_weather_tier = rn::WaterWeatherTier::Low;
    e::World w;
    const wk::StageEntities st = cloud_stage(rig, w, wk::CaptureWeather::Scattered, 2.0f, 35.0f, 12.0);
    w.get<wk::Weather>(st.weather)->cloud_tier = wk::CloudTier::Auto;
    rn::Camera& cam = *w.get<rn::Camera>(st.camera);
    cam.layers = 0;
    cam.fov = 30;  // 12 pixels a degree: a texel of the map spans 8
    std::vector<float> px;
    JAGE_CHECK(converged(rig, w, s, px, 2));
    if (px.empty()) return;
    std::vector<float> light(std::size_t{s.width} * s.height);
    for (std::size_t i = 0; i < light.size(); ++i) light[i] = luminance(&px[i * 4]);
    std::vector<float> order = light;
    std::sort(order.begin(), order.end());
    const float range = order[order.size() * 95 / 100] - order[order.size() * 5 / 100];
    std::size_t strong = 0, even = 0;
    for (std::uint32_t y = 0; y < s.height; ++y) {
        const float* row = &light[std::size_t{y} * s.width];
        for (std::uint32_t x = 0; x + 1 < s.width;) {
            const float first = row[x + 1] - row[x];
            std::uint32_t end = x + 1;
            if (std::fabs(first) > 0.02f * range) {
                while (end + 1 < s.width && std::fabs(row[end + 1] - row[end] - first) <= 0.1f * std::fabs(first)) ++end;
                strong += end - x;
                if (end - x >= 6) even += end - x;
            }
            x = end;
        }
    }
    const double share = static_cast<double>(even) / static_cast<double>(std::max<std::size_t>(strong, 1));
    std::printf("scattered at low: %zu strong steps along the rows, %.3f of them in runs of six or more equal ones\n", strong, share);
    JAGE_CHECK(wk::render_stats(*rig.rnd).layer_clouds);
    JAGE_CHECK(strong > 2000);
    JAGE_CHECK(share < 0.08);
}

// Acceptance (manual 38, "The layer tier"): a cloud of Low has the marched clouds' soft rims, no cut paper, under a high sun, a low one and the
// moon: from a tenth to nine tenths of the step between sky and cloud a rim is as wide as Medium's within a third, and as seldom under three pixels
JAGE_TEST(layer_edges, the_rims_at_low_are_as_soft_as_the_marched_clouds) {
    struct Light { const char* name; double hours; };
    constexpr Light kLights[] = {{"the sun high", 12.0}, {"the sun low", 17.0}, {"the moon high", 23.0}};
    Rig rig;
    if (!rig.open("weather-layer-rims-test")) return;
    for (const Light& light : kLights) {
        double wide[2] = {}, sharp[2] = {};
        for (int k = 0; k < 2; ++k) {
            rn::RenderSettings s = small(1280, 720, 40);
            s.water_weather_tier = k == 0 ? rn::WaterWeatherTier::Low : rn::WaterWeatherTier::Medium;
            s.light_shafts = false;
            e::World w;
            const wk::StageEntities st = cloud_stage(rig, w, wk::CaptureWeather::Scattered, 2.0f, 25.0f, light.hours);
            w.get<wk::Weather>(st.weather)->cloud_tier = wk::CloudTier::Auto;
            w.get<rn::Camera>(st.camera)->layers = 0;
            std::vector<float> px;
            JAGE_CHECK(converged(rig, w, s, px, k == 0 ? 2 : 12));
            if (px.empty()) return;
            // red over blue parts the clouds from the sky whatever their light
            std::vector<float> tint(std::size_t{s.width} * s.height);
            for (std::size_t i = 0; i < tint.size(); ++i) tint[i] = px[i * 4] / std::max(px[i * 4 + 2], 1e-6f);
            std::vector<int> widths;
            for (std::uint32_t y = 0; y < s.height; y += 3) {
                const float* row = &tint[std::size_t{y} * s.width];
                for (std::uint32_t x = 16; x + 16 < s.width; ++x) {
                    const float from = row[x - 16], to = row[x + 16], step = to - from;
                    if (std::fabs(step) < 0.25f || (row[x] - from - 0.5f * step) * (row[x + 1] - from - 0.5f * step) > 0) continue;
                    int first = -16, last = 16;
                    while (first < 16 && (row[static_cast<std::ptrdiff_t>(x) + first] - from) / step < 0.1f) ++first;
                    while (last > first && (row[static_cast<std::ptrdiff_t>(x) + last] - from) / step > 0.9f) --last;
                    widths.push_back(last - first + 1);
                    x += 8;
                }
            }
            JAGE_CHECK(widths.size() > 200);
            if (widths.empty()) return;
            std::sort(widths.begin(), widths.end());
            wide[k] = widths[widths.size() / 2];
            sharp[k] = static_cast<double>(std::count_if(widths.begin(), widths.end(), [](int v) { return v < 3; })) / static_cast<double>(widths.size());
            std::printf("    %s, %s: %zu rims along the rows, half of them within %.0f pixels, %.3f under three\n", light.name, k == 0 ? "Low" : "Medium", widths.size(), wide[k], sharp[k]);
        }
        JAGE_CHECK(sharp[0] < sharp[1] + 0.01);
        JAGE_CHECK(wide[0] > wide[1] * 2.0 / 3.0);
    }
}

// Acceptance (manual 38, "The layer tier"): an underside is lighter on its half towards the light. The same heaps straight above with a low sun
// right of the picture and left of it: along a row through a cloud the first picture over the second rises towards the right
JAGE_TEST(layer_light, an_underside_is_lighter_on_its_half_towards_the_light) {
    Rig rig;
    if (!rig.open("weather-layer-underside-test")) return;
    rn::RenderSettings s = small(640, 360, 40);
    s.light_shafts = false;
    s.water_weather_tier = rn::WaterWeatherTier::Low;
    std::vector<float> sky, right, left;
    for (std::vector<float>* px : {&sky, &right, &left}) {
        e::World w;
        const wk::StageEntities st = cloud_stage(rig, w, wk::CaptureWeather::Scattered, 2.0f, 85.0f, 16.5);
        wk::Sky& here = *w.get<wk::Sky>(st.sky);
        const wk::Vec3 sun = wk::sun_direction(here, static_cast<double>(here.time_of_day));
        const float yaw = std::atan2(sun.x, -sun.z) * 180.0f / static_cast<float>(kPi) - 90.0f;
        (void)wk::place_camera(w, st, nullptr, wk::CaptureCamera::Stage, 85.0f, yaw, 2.0f);
        if (px == &left) here.sun_azimuth += 180.0f;
        w.get<rn::Camera>(st.camera)->layers = 0;
        w.get<wk::Weather>(st.weather)->cloud_tier = px == &sky ? wk::CloudTier::Off : wk::CloudTier::Auto;
        JAGE_CHECK(converged(rig, w, s, *px, 4));
        if (px->empty()) return;
    }
    const auto light = [&](const std::vector<float>& px, std::uint32_t x, std::uint32_t y) { return std::max(static_cast<double>(luminance(texel(px, s.width, x, y))), 1e-9); };
    const auto tint = [&](const std::vector<float>& px, std::uint32_t x, std::uint32_t y) { const float* c = texel(px, s.width, x, y); return c[0] / std::max(c[2], 1e-6f); };
    double rises = 0;
    std::size_t undersides = 0;
    for (std::uint32_t y = 0; y < s.height; y += 2) {
        for (std::uint32_t x = 0, from = 0; x < s.width; ++x) {
            if (tint(right, x, y) > tint(sky, x, y) + 0.15f) continue;
            const std::uint32_t across = x - from, edge = across / 8, third = across / 3;
            if (from > 0 && across >= 48) {
                double rise = 0;
                for (std::uint32_t i = edge; i < third; ++i) rise += std::log(light(right, x - 1 - i, y) / light(left, x - 1 - i, y)) - std::log(light(right, from + i, y) / light(left, from + i, y));
                rises += rise / static_cast<double>(third - edge);
                ++undersides;
            }
            from = x + 1;
        }
    }
    const double towards = undersides > 0 ? std::exp(0.5 * rises / static_cast<double>(undersides)) : 0.0;
    std::printf("    %zu undersides along the rows: the half towards the sun %.3f times as bright as the other\n", undersides, towards);
    JAGE_CHECK(undersides > 100);
    JAGE_CHECK(towards > 1.25);
}

// Bug (manual 38, "The layer tier"): a Weather at Low or with the layer named kept the older layer's flat patches wherever the renderer ran
// above Low. The same heaps stand in the picture on every way to the layer, over the sky's map and over the full sky.
JAGE_TEST(layer_edges, every_way_to_the_layer_draws_the_same_heaps) {
    struct Way { const char* name; rn::WaterWeatherTier renderer; wk::WaterWeatherTier weather; wk::CloudTier clouds; };
    constexpr Way kWays[] = {{"the renderer at Low", rn::WaterWeatherTier::Low, wk::WaterWeatherTier::Auto, wk::CloudTier::Auto},
                             {"the Weather at Low, the renderer at Medium", rn::WaterWeatherTier::Medium, wk::WaterWeatherTier::Low, wk::CloudTier::Auto},
                             {"the layer named, the renderer at Medium", rn::WaterWeatherTier::Medium, wk::WaterWeatherTier::Auto, wk::CloudTier::Layer},
                             {"the layer named, the renderer at High", rn::WaterWeatherTier::High, wk::WaterWeatherTier::Auto, wk::CloudTier::Layer}};
    Rig rig;
    if (!rig.open("weather-layer-ways-test")) return;
    std::vector<double> first;
    for (const Way& way : kWays) {
        rn::RenderSettings s = small(640, 360, 40);
        s.water_weather_tier = way.renderer;
        s.light_shafts = false;  // Low has none: elsewhere the clouds' shadows in the haze beside them are up to 4.9 percent of the picture
        e::World w;
        const wk::StageEntities st = cloud_stage(rig, w, wk::CaptureWeather::Scattered, 2.0f, 35.0f, 12.0);
        wk::Weather& we = *w.get<wk::Weather>(st.weather);
        we.tier = way.weather;
        we.cloud_tier = way.clouds;
        w.get<rn::Camera>(st.camera)->layers = 0;
        std::vector<float> px;
        JAGE_CHECK(converged(rig, w, s, px, 2));
        if (px.empty()) return;
        JAGE_CHECK(wk::render_stats(*rig.rnd).layer_clouds);
        std::vector<double> light(std::size_t{s.width} * s.height);
        for (std::size_t i = 0; i < light.size(); ++i) light[i] = static_cast<double>(luminance(&px[i * 4]));
        if (first.empty()) { first = light; continue; }
        std::vector<double> order = first;
        std::sort(order.begin(), order.end());
        const double range = order[order.size() * 95 / 100] - order[order.size() * 5 / 100];
        std::size_t apart = 0;
        for (std::size_t i = 0; i < light.size(); ++i) apart += std::fabs(light[i] - first[i]) > 0.1 * range ? 1u : 0u;
        const double share = static_cast<double>(apart) / static_cast<double>(light.size());
        std::printf("    %s: %.4f of the pixels stand over a tenth of the light's range off the picture at Low\n", way.name, share);
        JAGE_CHECK(range > 0 && share < 0.03);
    }
}

// Bug (manual 38, "The layer tier"): the layer at Low had half to two thirds of the marched clouds' light, and no light of the moon at all: dark
// clouds on a bright night sky. Over the sky behind them, pixel by pixel, Low's and Medium's stand alike by day, under the moon and as a deck.
JAGE_TEST(layer_light, the_layer_stands_as_bright_in_the_sky_as_the_marched_clouds) {
    struct Hour { const char* name; wk::CaptureWeather weather; double hours; bool moon; bool hill = false; };
    constexpr Hour kHours[] = {{"the sun high", wk::CaptureWeather::Scattered, 12.0, false}, {"the sun low", wk::CaptureWeather::Scattered, 17.0, false},
                               {"the moon high", wk::CaptureWeather::Scattered, 23.0, true}, {"the moon low", wk::CaptureWeather::Scattered, 19.0, true},
                               {"a closed deck", wk::CaptureWeather::Overcast, 10.0, false}, {"a storm's deck", wk::CaptureWeather::Storm, 12.0, false},
                               {"a moon with a face, 200 m under seven tenths of cloud", wk::CaptureWeather::Scattered, 23.0, true, true}};
    Rig rig;
    if (!rig.open("weather-layer-light-test")) return;
    rn::RenderSettings s = small(320, 180, 40);
    s.light_shafts = false;  // the clouds' shadows in the haze stand beside them at Medium alone
    constexpr std::uint32_t kFace = 1024;
    constexpr std::uint64_t kFaceAsset = 0x600dface;
    const std::uint64_t face = rig.rnd->create_texture("weather-test/layer-moon-face", kFace, kFace, rn::TextureFormat::RGBA8, true);
    if (rn::RuntimeTexture* t = rig.rnd->runtime_texture(face)) JAGE_CHECK(t->set_pixels32(std::vector<rn::Color32>(std::size_t{kFace} * kFace, rn::Color32{160, 160, 160, 255})) && rig.rnd->apply_texture(face));
    rig.rnd->bind_asset_texture(kFaceAsset, rn::Renderer::texture_reference(face));
    for (const Hour& h : kHours) {
        double over[2] = {0, 0};
        for (int k = 0; k < 2; ++k) {
            s.water_weather_tier = k == 0 ? rn::WaterWeatherTier::Low : rn::WaterWeatherTier::Medium;
            double sum = 0;
            std::size_t pixels = 0;
            for (const float yaw : {0.0f, 90.0f, 180.0f, 270.0f}) {
                e::World w;
                const wk::StageEntities st = cloud_stage(rig, w, h.weather, 2.0f, 40.0f, h.hours);
                (void)wk::place_camera(w, st, nullptr, wk::CaptureCamera::Stage, 40.0f, yaw, h.hill ? 700.0f : 2.0f);
                w.get<rn::Camera>(st.camera)->layers = 0;
                wk::Weather& we = *w.get<wk::Weather>(st.weather);
                if (h.hill) {
                    wk::make_custom(we);
                    we.cloud_coverage = 0.7f;
                    we.cloud_altitude = 900;
                    w.get<wk::Sky>(st.sky)->moon_face.id = kFaceAsset;
                }
                std::vector<float> on, off;
                we.cloud_tier = wk::CloudTier::Auto;
                JAGE_CHECK(converged(rig, w, s, on, k == 0 ? 4 : wk::kCloudConvergedFrames));
                const wk::RenderStats rst = wk::render_stats(*rig.rnd);
                JAGE_CHECK(k == 0 ? rst.layer_clouds : rst.volumetric_clouds && rst.cloud_moonlit == h.moon);
                JAGE_CHECK(rst.moon_face == h.hill);
                we.cloud_tier = wk::CloudTier::Off;
                JAGE_CHECK(converged(rig, w, s, off, 4));
                if (on.empty() || off.empty()) return;
                for (std::size_t i = 0; i < on.size(); i += 4) {
                    const double a = static_cast<double>(luminance(&on[i])), b = static_cast<double>(luminance(&off[i]));
                    // a clear pixel says nothing under heaps; a deck hides them all
                    if (a > 0 && b > 0 && (h.weather != wk::CaptureWeather::Scattered || std::fabs(a - b) >= 0.1 * b)) { sum += std::log(a / b); ++pixels; }
                }
            }
            over[k] = pixels > 0 ? std::exp(sum / static_cast<double>(pixels)) : 0;
        }
        std::printf("    %s: the clouds over the sky behind them %.2f at Low, %.2f at Medium, %.2f of it\n", h.name, over[0], over[1], over[1] > 0 ? over[0] / over[1] : 0.0);
        JAGE_CHECK(over[1] > 0 && std::fabs(over[0] / over[1] - 1.0) < 0.25);
    }
}

// Acceptance (manual 38, "The alto shell and the cirrus"): from 3600 m under Overcast the alto shell covers much of the sky
// above, the cirrus volume shows from 6000 m under Scattered at High, and each switch off takes its layer out of the march
JAGE_TEST(cloud_layers, the_alto_shell_and_the_cirrus_volume_draw_and_switch_off) {
    Rig rig;
    if (!rig.open("weather-cloud-layers-test")) return;
    rn::RenderSettings s = small(320, 180, 40);
    s.water_weather_tier = rn::WaterWeatherTier::High;
    const auto mean_above = [&](wk::CaptureWeather weather, float height, rn::RenderSettings rs, bool& drew_alto, bool& drew_cirrus) {
        e::World w;
        const wk::StageEntities st = cloud_stage(rig, w, weather, height, 50.0f);
        std::vector<float> op;
        if (!cloud_opacity(rig, w, st, rs, op) || op.empty()) return -1.0;
        const wk::RenderStats rst = wk::render_stats(*rig.rnd);
        drew_alto = rst.cloud_alto;
        drew_cirrus = rst.cloud_cirrus;
        double sum = 0;
        for (float v : op) sum += static_cast<double>(v);
        return sum / static_cast<double>(op.size());
    };
    bool alto = false, cirrus = false;
    const double alto_on = mean_above(wk::CaptureWeather::Overcast, 3600.0f, s, alto, cirrus);
    const bool alto_drew = alto;
    rn::RenderSettings no_alto = s;
    no_alto.cloud_alto = false;
    const double alto_off = mean_above(wk::CaptureWeather::Overcast, 3600.0f, no_alto, alto, cirrus);
    const bool alto_off_drew = alto;
    const double cirrus_on = mean_above(wk::CaptureWeather::Scattered, 6000.0f, s, alto, cirrus);
    const bool cirrus_drew = cirrus;
    rn::RenderSettings no_cirrus = s;
    no_cirrus.cloud_cirrus = false;
    const double cirrus_off = mean_above(wk::CaptureWeather::Scattered, 6000.0f, no_cirrus, alto, cirrus);
    std::printf("the sky above 3600 m in Overcast: opacity %.3f with the alto shell, %.3f without; above 6000 m in Scattered: %.3f with the cirrus volume, %.3f without\n",
                alto_on, alto_off, cirrus_on, cirrus_off);
    JAGE_CHECK(alto_drew && !alto_off_drew && alto_on - alto_off > 0.3);
    // from 6000 m, above the alto shell, looking 30 degrees down at the closed deck: the alto lies in front of the opaque low shell
    double seen = 0;
    {
        std::vector<float> on, off;
        e::World w;
        const wk::StageEntities st = cloud_stage(rig, w, wk::CaptureWeather::Overcast, 6000.0f, -30.0f);
        w.get<rn::Camera>(st.camera)->layers = 0;
        JAGE_CHECK(converged(rig, w, s, on));
        JAGE_CHECK(converged(rig, w, no_alto, off));
        for (std::size_t i = 0; i + 3 < on.size() && on.size() == off.size(); i += 4) seen += std::fabs(static_cast<double>(luminance(&on[i]) - luminance(&off[i])));
        seen /= static_cast<double>(std::max<std::size_t>(on.size() / 4, 1));
    }
    std::printf("from 6000 m down onto Overcast: the alto shell changes the picture by %.4f on average\n", seen);
    JAGE_CHECK(seen > 0.005);
    JAGE_CHECK(cirrus_drew && !cirrus && cirrus_on > 0.005 && cirrus_off < 0.001);
}

// Acceptance (manual 38, "The shape noise"): the noises are built once and stored, a later process reads them with the
// same hashes, and a damaged file is built again
JAGE_TEST(cloud_noise, the_cache_stores_reads_and_rebuilds_a_damaged_file) {
    const jage::test::TempDir tmp("weather-cloud-noise", false);
    const std::string dir = tmp.path();
    bool cached = true;
    const wk::CloudNoise built = wk::load_cloud_noise(dir, cached);
    JAGE_CHECK(!cached && built.hash == 0xc63ad4f8065b0d71ull);
    const wk::CloudNoise read = wk::load_cloud_noise(dir, cached);
    JAGE_CHECK(cached && read.hash == built.hash && read.detail_hash == built.detail_hash && read.quantiles == built.quantiles && read.mean == built.mean);
    // the cirrus fibres' mean, where the march cannot resolve them: the fibre over the detail noise's texels
    const float fibre = wk::cloud_cirrus_fibre_mean(built);
    std::printf("a cirrus fibre's mean over the detail noise: %.4f\n", static_cast<double>(fibre));
    JAGE_CHECK(fibre > 0.05f && fibre < 0.95f);
    char name[64];
    (void)std::snprintf(name, sizeof name, "jage.weather.cloud-noise.%016llx.%016llx", static_cast<unsigned long long>(wk::CloudNoise::kShapeHash),
                        static_cast<unsigned long long>(wk::CloudNoise::kDetailHash));
    const std::string file = jage::assets::DerivationCache(dir).path_of(jage::core::sha256(std::string_view(name)));
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(jage::platform::read_file(file, bytes) && bytes.size() > 4096);
    if (bytes.size() > 4096) {
        bytes[4096] ^= 0x5au;
        JAGE_CHECK(jage::platform::write_file(file, bytes));
        const wk::CloudNoise again = wk::load_cloud_noise(dir, cached);
        JAGE_CHECK(!cached && again.hash == built.hash);
    }
}

// Acceptance (manual 38, "The shape noise"): in live play with an empty cache no frame waits for the noise: the layer draws until it is
// built off the frame, then the volumetric clouds fade in over it
JAGE_TEST(cloud_noise, an_empty_cache_holds_no_live_frame_and_the_clouds_fade_in) {
    {
        // the device's driver builds the layer's and the clouds' pipelines here, so the frames below measure the noise's load alone
        Rig warm;
        if (!warm.open("weather-cloud-noise-warm-test")) return;
        e::World w;
        (void)cloud_stage(warm, w, wk::CaptureWeather::Scattered, 2.0f, 30.0f);
        std::vector<float> px;
        rn::RenderSettings s = small(160, 90, 40);
        JAGE_CHECK(converged(warm, w, s, px));
        s.quality_clouds = 1;  // the layer
        JAGE_CHECK(draw(warm, w, s, px));
    }
    Rig rig;
    if (!rig.open("weather-cloud-noise-live-test")) return;
    const jage::test::TempDir tmp("weather-cloud-noise-live", false);
    const std::string dir = tmp.path();
    wk::set_cloud_noise_directory(dir);
    rig.rnd->set_await_assets(true);
    e::World w;
    (void)cloud_stage(rig, w, wk::CaptureWeather::Scattered, 2.0f, 30.0f);
    rn::RenderSettings s = small(160, 90, 40);
    std::vector<float> px;
    std::vector<float> fades;
    std::size_t layered = 0;
    double worst = 0;
    constexpr std::size_t kHeld = 12;
    wk::hold_cloud_noise(true);  // however fast the noise is there: twelve frames show whether one waits for it
    const std::int64_t t0 = jage::platform::monotonic_ns();
    while (fades.empty() || fades.back() < 1) {
        const std::int64_t f0 = jage::platform::monotonic_ns();
        JAGE_CHECK(draw(rig, w, s, px));
        const std::int64_t f1 = jage::platform::monotonic_ns();
        const wk::RenderStats st = wk::render_stats(*rig.rnd);
        JAGE_CHECK(rig.rnd->unsettled() == (!st.volumetric_clouds || st.cloud_fade < 1 || st.shaft_sunlight_pending));  // a view at rest draws on until they stand
        if (st.volumetric_clouds) fades.push_back(st.cloud_fade);
        else { JAGE_CHECK(st.layer_clouds); if (++layered > 2) worst = std::max(worst, static_cast<double>(f1 - f0) / 1e6); }  // the first two make the pipelines
        if (layered == kHeld) wk::hold_cloud_noise(false);
        if (px.empty() || f1 - t0 > 120'000'000'000) break;
    }
    std::printf("an empty cache: %zu frames of the layer, the longest %.1f ms, the noise %.0f ms, then %zu frames of fade\n", layered, worst, wk::render_stats(*rig.rnd).cloud_noise_ms, fades.size());
    wk::hold_cloud_noise(false);
    JAGE_CHECK(layered >= kHeld && fades.size() > 9 && fades.front() < 0.5f && fades.back() == 1 && std::is_sorted(fades.begin(), fades.end()));
    JAGE_CHECK(worst < wk::render_stats(*rig.rnd).cloud_noise_ms / 4);  // no frame of the layer waits for the build
    rig.rnd->set_await_assets(false);
    wk::set_cloud_noise_directory({});
}

// Bug: two views wait for one load; the first took its noises and went, and the second, which still held the load, drew from an emptied one.
JAGE_TEST(cloud_noise, a_view_that_waited_beside_another_draws_after_it_has_gone) {
    Rig stays;
    if (!stays.open("weather-cloud-noise-stays-test")) return;
    const jage::test::TempDir tmp("weather-cloud-noise-two", false);
    const std::string dir = tmp.path();
    wk::set_cloud_noise_directory(dir);
    e::World w;
    stays.rnd->set_await_assets(true);
    (void)cloud_stage(stays, w, wk::CaptureWeather::Scattered, 2.0f, 30.0f);
    const rn::RenderSettings s = small(160, 90, 40);
    std::vector<float> px;
    {
        Rig goes;
        JAGE_CHECK(goes.open("weather-cloud-noise-goes-test"));
        if (!goes.rnd) return;
        e::World w2;
        goes.rnd->set_await_assets(true);
        (void)cloud_stage(goes, w2, wk::CaptureWeather::Scattered, 2.0f, 30.0f);
        JAGE_CHECK(draw(stays, w, s, px) && wk::render_stats(*stays.rnd).layer_clouds);
        const std::int64_t t0 = jage::platform::monotonic_ns();
        do JAGE_CHECK(draw(goes, w2, s, px)); while (!wk::render_stats(*goes.rnd).volumetric_clouds && jage::platform::monotonic_ns() - t0 < 120'000'000'000);
        JAGE_CHECK(wk::render_stats(*goes.rnd).volumetric_clouds);
    }
    // a picture of the view that stayed: the clouds whole in its first frame
    stays.rnd->set_whole_frames(true);
    JAGE_CHECK(draw(stays, w, s, px));
    const wk::RenderStats st = wk::render_stats(*stays.rnd);
    JAGE_CHECK(st.volumetric_clouds && st.cloud_fade == 1 && !stays.rnd->unsettled());
    stays.rnd->set_whole_frames(false);
    wk::set_cloud_noise_directory({});
}

// Acceptance (manual 38, "Detail"): looking straight up at scattered cumulus the detail erosion puts fine structure into
// the edges and the base: the opacity's high-frequency energy in the edge band rises over the shape alone, and the switch turns it off
JAGE_TEST(cloud_detail, the_edges_and_the_base_carry_fine_structure) {
    Rig rig;
    if (!rig.open("weather-cloud-detail-test")) return;
    rn::RenderSettings s = small(960, 540, 40);
    double energy[2] = {};
    std::uint32_t band[2] = {};
    bool eroded[2] = {};
    for (int k = 0; k < 2; ++k) {
        s.cloud_detail = k == 0;
        e::World w;
        const wk::StageEntities st = cloud_stage(rig, w, wk::CaptureWeather::Scattered, 2.0f, 89.0f);
        std::vector<float> op;
        JAGE_CHECK(cloud_opacity(rig, w, st, s, op));
        eroded[k] = wk::render_stats(*rig.rnd).cloud_detail;
        if (!op.empty()) energy[k] = edge_energy(op, s.width, s.height, band[k]);
    }
    std::printf("the edge band's high-frequency energy: %.6f over %u pixels with the detail, %.6f over %u without (%.2fx)\n", energy[0], band[0], energy[1], band[1],
                energy[1] > 0 ? energy[0] / energy[1] : 0.0);
    JAGE_CHECK(eroded[0] && !eroded[1]);
    JAGE_CHECK(band[0] > 2000 && band[1] > 2000 && energy[0] > 2.0 * energy[1]);
}

// Bug: the smallest lobes were 50 m wide and a small cloud's rim a ramp of up to 350 m, so a cloud 1 km away was a blur.
JAGE_TEST(cloud_detail, a_cloud_close_by_keeps_lobes_of_twenty_metres) {
    Rig rig;
    if (!rig.open("weather-cloud-close-test")) return;
    const rn::RenderSettings s = small(960, 540, 40);
    e::World w;
    const wk::StageEntities st = cloud_stage(rig, w, wk::CaptureWeather::Scattered, 2.0f, 89.0f);
    wk::Weather& we = *w.get<wk::Weather>(st.weather);
    wk::make_custom(we);
    we.cloud_altitude = 900;
    we.cirrus = 0;
    w.get<rn::Camera>(st.camera)->fov = 40;
    std::vector<float> op;
    JAGE_CHECK(cloud_opacity(rig, w, st, s, op));
    if (op.empty()) return;
    // the mean opacity of boxes of 6 m against the mean of the 24 m around them, where that is an edge
    const double metres = 2.0 * 900.0 * std::tan(20.0 * kPi / 180.0) / s.height;
    const int fine = std::max(static_cast<int>(6.0 / metres + 0.5), 1), wide = static_cast<int>(24.0 / metres / fine) | 1, across = static_cast<int>(s.width) / fine, down = static_cast<int>(s.height) / fine;
    std::vector<double> box(static_cast<std::size_t>(across) * static_cast<std::size_t>(down), 0.0);
    for (int y = 0; y < down * fine; ++y)
        for (int x = 0; x < across * fine; ++x) box[static_cast<std::size_t>(y / fine) * static_cast<std::size_t>(across) + static_cast<std::size_t>(x / fine)] += static_cast<double>(op[static_cast<std::size_t>(y) * s.width + static_cast<std::size_t>(x)]) / (fine * fine);
    double sum = 0;
    std::uint32_t edge = 0;
    for (int y = wide / 2; y + wide / 2 < down; ++y)
        for (int x = wide / 2; x + wide / 2 < across; ++x) {
            double mean = 0;
            for (int k = 0; k < wide * wide; ++k) mean += box[static_cast<std::size_t>(y + k / wide - wide / 2) * static_cast<std::size_t>(across) + static_cast<std::size_t>(x + k % wide - wide / 2)];
            mean /= wide * wide;
            if (mean < 0.2 || mean > 0.8) continue;
            const double off = box[static_cast<std::size_t>(y) * static_cast<std::size_t>(across) + static_cast<std::size_t>(x)] - mean;
            sum += off * off;
            ++edge;
        }
    const double rough = std::sqrt(sum / std::max(edge, 1u));
    std::printf("the edges of clouds 900 m above: 6 m of them stand %.3f from the opacity of the 24 m around, over %u places of %.2f m a pixel\n", rough, edge, metres);
    JAGE_CHECK(edge > 800 && rough > 0.05);
}

// Bug: a large cloud's underside was one flat grey; its folds lie in shade and what hangs out of them is lighter.
JAGE_TEST(cloud_detail, an_underside_shows_its_folds) {
    Rig rig;
    if (!rig.open("weather-cloud-underside-test")) return;
    const rn::RenderSettings s = small(960, 540, 40);
    e::World w;
    const wk::StageEntities st = cloud_stage(rig, w, wk::CaptureWeather::Scattered, 2.0f, 89.0f);
    wk::Weather& we = *w.get<wk::Weather>(st.weather);
    wk::make_custom(we);
    we.cloud_altitude = 1200;
    we.cloud_coverage = 0.6f;
    we.cirrus = 0;
    std::vector<float> op, px;
    JAGE_CHECK(cloud_opacity(rig, w, st, s, op));
    rn::Camera& cam = *w.get<rn::Camera>(st.camera);
    cam.clear_color = {0, 0, 0, 1};
    JAGE_CHECK(converged(rig, w, s, px));
    if (op.empty() || px.empty()) return;
    // blocks of 40 m wholly inside clouds against the 280 m around them
    const double metres = 2.0 * 1200.0 * std::tan(static_cast<double>(cam.fov) * kPi / 360.0) / s.height;
    const int block = std::max(static_cast<int>(40.0 / metres + 0.5), 1), across = static_cast<int>(s.width) / block, down = static_cast<int>(s.height) / block;
    std::vector<double> light(static_cast<std::size_t>(across) * static_cast<std::size_t>(down), 0.0), least(light.size(), 1.0);
    for (int y = 0; y < down * block; ++y)
        for (int x = 0; x < across * block; ++x) {
            const std::size_t at = static_cast<std::size_t>(y / block) * static_cast<std::size_t>(across) + static_cast<std::size_t>(x / block), i = static_cast<std::size_t>(y) * s.width + static_cast<std::size_t>(x);
            light[at] += static_cast<double>(luminance(&px[i * 4])) / (block * block);
            least[at] = std::min(least[at], static_cast<double>(op[i]));
        }
    double sum = 0;
    std::uint32_t inside = 0;
    for (int y = 3; y + 3 < down; ++y)
        for (int x = 3; x + 3 < across; ++x) {
            double mean = 0, lowest = 1;
            for (int k = 0; k < 49; ++k) {
                const std::size_t at = static_cast<std::size_t>(y + k / 7 - 3) * static_cast<std::size_t>(across) + static_cast<std::size_t>(x + k % 7 - 3);
                mean += std::log2(std::max(light[at], 1e-9)) / 49.0;
                lowest = std::min(lowest, least[at]);
            }
            if (lowest < 0.98) continue;
            const double off = std::log2(std::max(light[static_cast<std::size_t>(y) * static_cast<std::size_t>(across) + static_cast<std::size_t>(x)], 1e-9)) - mean;
            sum += off * off;
            ++inside;
        }
    const double folds = std::sqrt(sum / std::max(inside, 1u));
    std::printf("the undersides 1200 m above: 40 m of them stand %.3f stops from the light of the 280 m around, over %u places\n", folds, inside);
    JAGE_CHECK(inside > 300 && folds > 0.08);
}

// the distance in pixels at which the opacity's autocorrelation along (dx, dy) falls under a half, at most `reach`
int correlation_length(const std::vector<float>& op, std::uint32_t w, std::uint32_t h, int dx, int dy, int reach) {
    double mean = 0;
    for (float v : op) mean += static_cast<double>(v);
    mean /= static_cast<double>(std::max<std::size_t>(op.size(), 1));
    double var = 0;
    for (float v : op) var += (static_cast<double>(v) - mean) * (static_cast<double>(v) - mean);
    var /= static_cast<double>(std::max<std::size_t>(op.size(), 1));
    if (var <= 0) return 0;
    for (int lag = 1; lag <= reach; ++lag) {
        double sum = 0, n = 0;
        for (std::uint32_t y = 0; y < h; ++y)
            for (std::uint32_t x = 0; x < w; ++x) {
                const int x2 = static_cast<int>(x) + dx * lag, y2 = static_cast<int>(y) + dy * lag;
                if (x2 < 0 || y2 < 0 || x2 >= static_cast<int>(w) || y2 >= static_cast<int>(h)) continue;
                sum += (static_cast<double>(op[std::size_t{y} * w + x]) - mean) * (static_cast<double>(op[static_cast<std::size_t>(y2) * w + static_cast<std::size_t>(x2)]) - mean);
                n += 1;
            }
        if (n > 0 && sum / n < 0.5 * var) return lag;
    }
    return reach;
}

// the shift in pixels along x that best matches b to a, within +-reach
int best_shift(const std::vector<float>& a, const std::vector<float>& b, std::uint32_t w, std::uint32_t h, int reach) {
    int best = 0;
    double least = 1e30;
    for (int d = -reach; d <= reach; ++d) {
        double sum = 0, n = 0;
        for (std::uint32_t y = 0; y < h; ++y)
            for (std::uint32_t x = static_cast<std::uint32_t>(reach); x + static_cast<std::uint32_t>(reach) < w; ++x) {
                const double e = static_cast<double>(a[std::size_t{y} * w + x]) - static_cast<double>(b[std::size_t{y} * w + static_cast<std::size_t>(static_cast<int>(x) + d)]);
                sum += e * e;
                n += 1;
            }
        if (n > 0 && sum / n < least) { least = sum / n; best = d; }
    }
    return best;
}

// Acceptance (manual 38, "The alto shell and the cirrus"): fibres in patches, not bands across the view; a walk moves it as a layer at 9 km
JAGE_TEST(cloud_cirrus, the_cirrus_is_fibres_with_the_parallax_of_its_height) {
    Rig rig;
    if (!rig.open("weather-cloud-cirrus-test")) return;
    rn::RenderSettings s = small(960, 540, 40);
    s.water_weather_tier = rn::WaterWeatherTier::High;
    e::World w;
    const wk::StageEntities st = cloud_stage(rig, w, wk::CaptureWeather::Scattered, 2.0f, 89.9f);
    wk::Weather& we = *w.get<wk::Weather>(st.weather);
    wk::make_custom(we);
    we.cloud_coverage = 0.01f;  // the cirrus and next to nothing under it
    std::vector<float> start, walked;
    JAGE_CHECK(cloud_opacity(rig, w, st, s, start));
    JAGE_CHECK(wk::render_stats(*rig.rnd).cloud_cirrus);
    double cover = 0;
    for (float v : start) cover += static_cast<double>(v);
    cover /= static_cast<double>(std::max<std::size_t>(start.size(), 1));
    int longest = 0;
    const int dirs[4][2] = {{1, 0}, {0, 1}, {1, 1}, {1, -1}};
    for (const auto& d : dirs) longest = std::max(longest, correlation_length(start, s.width, s.height, d[0], d[1], 240));
    w.get<Transform>(st.camera)->position.x += 600.0f;
    JAGE_CHECK(cloud_opacity(rig, w, st, s, walked));
    const double tan_y = std::tan(static_cast<double>(w.get<rn::Camera>(st.camera)->fov) * kPi / 360.0);
    const double expected = 600.0 / 9000.0 * (s.height * 0.5 / tan_y);  // the cirrus layer's middle
    const int shift = start.size() == walked.size() ? std::abs(best_shift(start, walked, s.width, s.height, 80)) : 0;
    std::printf("the cirrus from the ground: mean opacity %.4f, the longest autocorrelation half length %d px; a 600 m walk moves it %d px, a layer at 9 km %.1f px\n",
                cover, longest, shift, expected);
    JAGE_CHECK(cover > 0.003);
    JAGE_CHECK(longest < 160);
    JAGE_CHECK(std::fabs(static_cast<double>(shift) - expected) <= 0.15 * expected + 1.0);
}

// Bug: one set of fibres, cut out hard and everywhere, drew even ribs through every patch. Straight up half the blocks of a patch are smooth
// but for a slope; and a walk along the wind leaves the fibres where they were: C++ and the shader stretched them by two lengths
JAGE_TEST(cloud_cirrus, the_fibres_draw_no_ribs_and_stay_over_the_ground) {
    Rig rig;
    if (!rig.open("weather-cirrus-ribs-test")) return;
    constexpr std::uint32_t W = 960, H = 540;
    rn::RenderSettings s = small(W, H, 40);
    s.water_weather_tier = rn::WaterWeatherTier::High;
    e::World w;
    const wk::StageEntities st = cloud_stage(rig, w, wk::CaptureWeather::Scattered, 2.0f, 89.9f);
    wk::Weather& we = *w.get<wk::Weather>(st.weather);
    wk::make_custom(we);
    we.cloud_coverage = 0.002f;
    we.wind_direction = 90;
    std::vector<float> patches, op[2];
    JAGE_CHECK(cloud_opacity(rig, w, st, s, patches));
    // a walk over 12 km, where the march's origin moves on, under a full sky of fibres
    const double lines = 0.5 * H / std::tan(static_cast<double>(w.get<rn::Camera>(st.camera)->fov) * kPi / 360.0);
    constexpr int kShift = 200;
    const double walk = kShift * 9000.0 / lines;
    we.cirrus = 1;
    for (int k = 0; k < 2; ++k) {
        w.get<Transform>(st.camera)->position.x = static_cast<float>(12000.0 + (k - 0.5) * walk);
        JAGE_CHECK(cloud_opacity(rig, w, st, s, op[k]));
    }
    if (patches.size() != std::size_t{W} * H || op[0].size() != patches.size() || op[1].size() != patches.size()) return;
    std::vector<float> by_size = patches;
    std::sort(by_size.begin(), by_size.end());
    const float top = by_size[by_size.size() * 199 / 200];
    constexpr int kBlock = 24;
    std::vector<double> rough;
    for (std::uint32_t by = 0; by + kBlock <= H; by += kBlock)
        for (std::uint32_t bx = 0; bx + kBlock <= W; bx += kBlock) {
            double mean = 0, gx = 0, gy = 0, left = 0;
            const auto each = [&](auto&& f) { for (int y = 0; y < kBlock; ++y) for (int x = 0; x < kBlock; ++x) f(x - 0.5 * (kBlock - 1), y - 0.5 * (kBlock - 1), static_cast<double>(patches[(std::size_t{by} + static_cast<std::size_t>(y)) * W + bx + static_cast<std::size_t>(x)])); };
            each([&](double x, double y, double v) { mean += v; gx += v * x; gy += v * y; });
            constexpr double kCount = kBlock * kBlock, kSpread = (kBlock * kBlock - 1) / 12.0;
            mean /= kCount;
            gx /= kCount * kSpread;
            gy /= kCount * kSpread;
            if (mean < 0.3 * static_cast<double>(top)) continue;
            each([&](double x, double y, double v) { const double d = v - mean - gx * x - gy * y; left += d * d; });
            rough.push_back(std::sqrt(left / kCount) / mean);
        }
    std::sort(rough.begin(), rough.end());
    // the fibres alone (a pixel less those six away on both sides), the second still moved by the walk, along either axis and way
    double best = -1;
    for (const auto& d : {std::pair{kShift, 0}, std::pair{-kShift, 0}, std::pair{0, kShift}, std::pair{0, -kShift}})
        for (const bool upright : {true, false}) {
            const int ax = upright ? 0 : 6, ay = upright ? 6 : 0;
            double aa = 0, bb = 0, ab = 0;
            for (int y = 6; y + 6 < static_cast<int>(H); ++y)
                for (int x = 6; x + 6 < static_cast<int>(W); ++x) {
                    const int u = x + d.first, v = y + d.second;
                    if (u < 6 || v < 6 || u + 6 >= static_cast<int>(W) || v + 6 >= static_cast<int>(H)) continue;
                    const auto fine = [&](const std::vector<float>& o, int px, int py) {
                        const auto at = [&](int i, int j) { return static_cast<double>(o[static_cast<std::size_t>(j) * W + static_cast<std::size_t>(i)]); };
                        return at(px, py) - 0.5 * (at(px - ax, py - ay) + at(px + ax, py + ay));
                    };
                    const double a = fine(op[0], x, y), b = fine(op[1], u, v);
                    aa += a * a;
                    bb += b * b;
                    ab += a * b;
                }
            best = std::max(best, ab / std::sqrt(std::max(aa * bb, 1e-30)));
        }
    std::printf("the cirrus straight up: %zu blocks inside patches, a tenth rougher than %.3f, half than %.3f; after a walk of %d px along the wind the fibres agree by %.3f\n", rough.size(),
                rough.empty() ? 0.0 : rough[rough.size() * 9 / 10], rough.empty() ? 0.0 : rough[rough.size() / 2], kShift, best);
    JAGE_CHECK(rough.size() > 40 && rough[rough.size() / 2] < 0.09);
    JAGE_CHECK(best > 0.8);
}

// Bug: the air before a cloud took the sky's whole glow around the sun, also where the cloud's own shadow lies in it: under a low sun a cloud
// was as bright as the glow behind it. Where one covers the sun for a kilometre around, it is darker than the sky it hides
JAGE_TEST(cloud_air, a_cloud_shades_the_air_before_it_from_the_low_sun) {
    Rig rig;
    if (!rig.open("weather-cloud-air-test")) return;
    rn::RenderSettings s = small(320, 180, 40);
    s.cloud_cirrus = false;
    for (const bool shafts : {true, false}) {
        s.light_shafts = shafts;
        e::World w;
        const wk::StageEntities st = cloud_stage(rig, w, wk::CaptureWeather::Scattered, 2.0f, 20.0f, 8.0);
        wk::Weather& we = *w.get<wk::Weather>(st.weather);
        wk::make_custom(we);
        we.wind_speed = 0;
        const wk::Vec3 sun = wk::sun_direction(*w.get<wk::Sky>(st.sky), 8.0);
        const wk::ResolvedWeather r = wk::resolve(we, 0, 0);
        float x = 0;
        for (int i = 0; i < 400; ++i) {
            x = static_cast<float>(i) * 1500;
            float most = 0;
            for (int k = 0; k < 25 && most < 0.01f; ++k) most = std::max(most, wk::sun_disc_transmittance(r, {}, {x + static_cast<float>(k % 5 - 2) * 500, 2, 2000 + static_cast<float>(k / 5 - 2) * 500}, sun, 0, true));
            if (most < 0.01f) break;
        }
        w.get<Transform>(st.camera)->position = {x, 2, 2000};
        w.get<Transform>(st.camera)->rotation = look_along(sun);
        w.get<rn::Camera>(st.camera)->fov = 16;
        std::vector<float> op, clouds, sky;
        const rn::CameraClearFlags drawn = w.get<rn::Camera>(st.camera)->clear_flags;
        JAGE_CHECK(cloud_opacity(rig, w, st, s, op));
        w.get<rn::Camera>(st.camera)->clear_flags = drawn;
        JAGE_CHECK(converged(rig, w, s, clouds));
        we.cloud_coverage = we.cirrus = 0;  // the same air without its clouds
        JAGE_CHECK(converged(rig, w, s, sky));
        std::vector<double> held;
        for (std::size_t i = 0; i < op.size() && clouds.size() == sky.size(); ++i)
            if (op[i] >= 0.98f) held.push_back(static_cast<double>(luminance(&clouds[i * 4])) / std::max(static_cast<double>(luminance(&sky[i * 4])), 1e-9));
        std::sort(held.begin(), held.end());
        const std::size_t n = held.size();
        std::printf("towards a low sun behind a cloud (x %.0f), %s, %zu opaque cloud pixels hold of the light of the sky behind them: a quarter under %.3f, half under %.3f, a tenth over %.3f\n", static_cast<double>(x),
                    shafts ? "the shafts' volume" : "no shafts", n, n > 0 ? held[n / 4] : 0.0, n > 0 ? held[n / 2] : 0.0, n > 0 ? held[n * 9 / 10] : 0.0);
        JAGE_CHECK(n > 2000 && held[n / 2] < 0.7);
    }
}

// Acceptance (manual 38, "Detail"): looking straight up at scattered cumulus the fringe of opacity 0.1 to 0.9 is small against the body
JAGE_TEST(cloud_edges, the_cumulus_edges_are_crisp_from_below) {
    Rig rig;
    if (!rig.open("weather-cloud-edges-test")) return;
    rn::RenderSettings s = small(960, 540, 40);
    s.cloud_cirrus = false;
    e::World w;
    const wk::StageEntities st = cloud_stage(rig, w, wk::CaptureWeather::Scattered, 2.0f, 89.0f);
    std::vector<float> op;
    JAGE_CHECK(cloud_opacity(rig, w, st, s, op));
    std::size_t fringe = 0, body = 0;
    for (float v : op) {
        if (v >= 0.1f && v <= 0.9f) ++fringe;
        else if (v > 0.9f) ++body;
    }
    const double share = body > 0 ? static_cast<double>(fringe) / static_cast<double>(body) : 1e9;
    std::printf("looking up at scattered cumulus: %zu fringe pixels (opacity 0.1 to 0.9) against %zu opaque, %.3f\n", fringe, body, share);
    JAGE_CHECK(body > 20000 && share < 0.85);
}

// Acceptance (manual 38, "The closed deck"): Overcast from below is a deck of cells, not an even grey: the luminance of 9 x 9 pixel
// blocks over the frame's middle spreads by more than a tenth of its mean
JAGE_TEST(deck_cells, the_closed_deck_shows_its_cells_from_below) {
    Rig rig;
    if (!rig.open("weather-deck-cells-test")) return;
    rn::RenderSettings s = small(480, 270, 40);
    s.cloud_cirrus = false;
    e::World w;
    (void)cloud_stage(rig, w, wk::CaptureWeather::Overcast, 2.0f, 89.0f);
    std::vector<float> px;
    JAGE_CHECK(converged(rig, w, s, px));
    if (px.empty()) return;
    std::vector<double> blocks;
    for (std::uint32_t by = s.height / 4; by + 9 <= s.height * 3 / 4; by += 9)
        for (std::uint32_t bx = s.width / 4; bx + 9 <= s.width * 3 / 4; bx += 9) {
            double sum = 0;
            for (std::uint32_t y = by; y < by + 9; ++y)
                for (std::uint32_t x = bx; x < bx + 9; ++x) sum += static_cast<double>(luminance(&px[(std::size_t{y} * s.width + x) * 4]));
            blocks.push_back(sum / 81.0);
        }
    double mean = 0, var = 0;
    for (double b : blocks) mean += b;
    mean /= static_cast<double>(blocks.size());
    for (double b : blocks) var += (b - mean) * (b - mean);
    const double spread = std::sqrt(var / static_cast<double>(blocks.size())) / std::max(mean, 1e-9);
    std::printf("overcast from below: %zu blocks of 9 x 9 pixels, their luminance spreads by %.4f of its mean\n", blocks.size(), spread);
    JAGE_CHECK(blocks.size() > 300 && spread > 0.1);
}

// Acceptance (manual 38, "The closed deck"): a closed deck lets the sun through as diffuse light, so Overcast straight up is at least as
// bright as 10 degrees over the horizon, where the haze lies in front of it
JAGE_TEST(deck_cells, the_closed_deck_is_no_darker_overhead_than_near_the_horizon) {
    Rig rig;
    if (!rig.open("weather-deck-light-test")) return;
    rn::RenderSettings s = small(480, 270, 40);
    s.cloud_cirrus = false;
    double mean[2] = {0, 0};
    for (int k = 0; k < 2; ++k) {
        e::World w;
        (void)cloud_stage(rig, w, wk::CaptureWeather::Overcast, 2.0f, k == 0 ? 89.0f : 10.0f);
        std::vector<float> px;
        JAGE_CHECK(converged(rig, w, s, px));
        if (px.empty()) return;
        std::uint32_t n = 0;
        for (std::uint32_t y = s.height / 2 - 10; y < s.height / 2 + 10; ++y)
            for (std::uint32_t x = s.width / 4; x < s.width * 3 / 4; ++x, ++n) mean[k] += static_cast<double>(luminance(&px[(std::size_t{y} * s.width + x) * 4]));
        mean[k] /= n;
    }
    std::printf("overcast from below: %.4f straight up, %.4f at 10 degrees, ratio %.3f\n", mean[0], mean[1], mean[0] / std::max(mean[1], 1e-9));
    JAGE_CHECK(mean[1] > 0.0 && mean[0] >= mean[1]);
}

// How much 9 x 9 pixel blocks four apart in a row differ in luminance, as a share of it, in the median over the frame's middle
double block_steps(const std::vector<float>& px, const rn::RenderSettings& s) {
    std::vector<double> steps;
    for (std::uint32_t by = s.height / 4; by + 9 <= s.height * 3 / 4; by += 9) {
        std::vector<double> row;
        for (std::uint32_t bx = s.width / 4; bx + 9 <= s.width * 3 / 4; bx += 9) {
            double sum = 0;
            for (std::uint32_t y = by; y < by + 9; ++y)
                for (std::uint32_t x = bx; x < bx + 9; ++x) sum += static_cast<double>(luminance(&px[(std::size_t{y} * s.width + x) * 4]));
            row.push_back(sum);
        }
        for (std::size_t i = 0; i + 4 < row.size(); ++i) steps.push_back(2.0 * std::fabs(row[i] - row[i + 4]) / std::max(row[i] + row[i + 4], 1e-9));
    }
    if (steps.empty()) return 0;
    std::nth_element(steps.begin(), steps.begin() + static_cast<std::ptrdiff_t>(steps.size() / 2), steps.end());
    return steps[steps.size() / 2];
}

// Acceptance (manual 38, "The storm's base"): a storm's base hangs in lobes: straight up, without the air before it, blocks of the deck's own
// light differ by more than 11 percent, 7 to 8 without the lobes
JAGE_TEST(deck_cells, the_storms_base_hangs_in_lobes) {
    Rig rig;
    if (!rig.open("weather-storm-base-test")) return;
    rn::RenderSettings s = small(480, 270, 40);
    s.cloud_cirrus = false;
    e::World w;
    (void)cloud_stage(rig, w, wk::CaptureWeather::Storm, 2.0f, 89.0f);
    wk::set_cloud_debug(*rig.rnd, wk::CloudDebug::OwnLight);
    std::vector<float> px;
    JAGE_CHECK(converged(rig, w, s, px));
    if (px.empty()) return;
    const double steps = block_steps(px, s);
    std::printf("a storm's own light from below: blocks four apart differ by %.4f in the median\n", steps);
    JAGE_CHECK(steps > 0.11);
}

// A broken cover's clouds stand on their base: few of the clouded columns begin over 400 m above it, none ends in its column's top as a
// plate, they cloud the share of the plan the coverage names, and no underside is a plane: it begins at heights of its own; needs no device
JAGE_TEST(cloud_base, a_broken_cover_stands_on_its_base) {
    const wk::CloudNoise noise = wk::build_cloud_noise();
    const wk::CloudTypeColumns types = wk::cloud_type_columns(1500, 1800);
    const wk::WeatherMapInputs in{1, 0.62f};
    constexpr std::uint32_t kN = wk::CloudNoise::kSize;
    const auto texel = [](double at) { const double f = at / static_cast<double>(wk::CloudNoise::kTile); return static_cast<std::uint32_t>((f - std::floor(f)) * kN) % kN; };
    constexpr int kSide = 160;
    int clouded = 0, hanging = 0, cut = 0;
    std::vector<float> under, rim;  // where the cloud begins well inside its outline, and near it
    for (int i = 0; i < kSide * kSide; ++i) {
        const double x = (i % kSide) * 397.0, z = (i / kSide) * 397.0;
        const wk::CloudColumn c = wk::cloud_column(in, types, x, z, 0.45f, 0);
        if (!c.cloudy()) continue;
        float depth = 0, first = -1, last = 0;
        for (float y = c.base + 10; y < c.top; y += 20) {
            const std::uint8_t* t = &noise.rgba[((std::size_t{texel(z)} * kN + texel(static_cast<double>(wk::cloud_heap_noise_height(c, y)))) * kN + texel(x)) * 4];
            const float n[4] = {t[0] / 255.0f, t[1] / 255.0f, t[2] / 255.0f, t[3] / 255.0f}, d = wk::cloud_heap_density(c, n, y);
            depth += d;
            if (d <= 0.02f) continue;
            if (first < 0.0f) first = y - c.base;
            last = y;
        }
        if (depth < 0.5f) continue;  // a rim the sky shows through: less than an optical depth of 1 at a cloud density of 0.4
        ++clouded;
        if (first > 400.0f || first < 0.0f) ++hanging;
        const float inside = c.size * (1.0f - c.rho);
        if (c.size > 500.0f && inside > 300.0f) under.push_back(first);
        if (c.size > 500.0f && inside < 60.0f) rim.push_back(first);
        if (last > c.top - 20.0f) ++cut;
    }
    const double cover = static_cast<double>(clouded) / (kSide * kSide), share = static_cast<double>(hanging) / std::max(clouded, 1);
    std::printf("coverage 0.45 clouds %.3f of the plan, %.3f of it begins over 400 m above its base, %d columns end in their top\n", cover, share, cut);
    JAGE_CHECK(cover > 0.28 && cover < 0.42 && share < 0.08 && cut == 0);  // the torn rims let the sky through: less than the map covers
    JAGE_CHECK(under.size() > 200 && rim.size() > 100);
    if (under.empty() || rim.empty()) return;
    std::sort(under.begin(), under.end());
    std::sort(rim.begin(), rim.end());
    const float low = under[under.size() / 10], high = under[under.size() * 9 / 10], bend = rim[rim.size() / 2] - under[under.size() / 2];
    std::printf("%zu undersides begin %.0f to %.0f m above the base, %zu at the rim %.0f m higher\n", under.size(), static_cast<double>(low), static_cast<double>(high), rim.size(), static_cast<double>(bend));
    JAGE_CHECK(high - low > 40.0f && high - low < 200.0f && bend > 80.0f && bend < 160.0f);
}

// Bug: where a small cloud lay at a tall one's side the map took the small one's height: the tall one ended in a wall down to its base.
// Between points 100 m apart inside a cloud the height moves by the dome's own slope, never by the whole cloud; needs no device
JAGE_TEST(cloud_base, a_tall_clouds_side_is_no_wall) {
    const wk::CloudTypeColumns types = wk::cloud_type_columns(1500, 1800);
    int pairs = 0, walls = 0;
    for (const std::uint32_t seed : {1u, 5u, 7u}) {
        const wk::WeatherMapInputs in{seed, 0.62f};
        for (int row = 0; row < 60; ++row) {
            float before = -1;
            for (int i = 0; i < 400; ++i) {
                const wk::CloudColumn c = wk::cloud_column(in, types, i * 100.0, row * 733.0, 0.35f, 0);
                // 150 m and more inside the outline, where a dome's own side is no longer steep
                const float inside = c.gap > 0.0f ? 0.0f : c.size * (1.0f - c.rho), high = inside > 150.0f ? c.rise * (c.top - c.base) : -1.0f;
                if (high > 0.0f && before > 0.0f) {
                    ++pairs;
                    walls += std::fabs(high - before) > 0.45f * std::max(high, before) && std::fabs(high - before) > 250.0f ? 1 : 0;
                }
                before = high;
            }
        }
    }
    std::printf("of %d neighbours inside clouds %d differ by a wall\n", pairs, walls);
    JAGE_CHECK(pairs > 2000 && walls * 500 < pairs);  // what is left stands where two clouds of different heights touch
}

// Bug: a few percent of anvil on every cloud drew the plan's cells as thin plates with straight sides. A cloud under 900 m of radius
// carries none and is a heap alone, a grown one under a storm's type spreads its own; needs no device
JAGE_TEST(cloud_base, a_scrap_carries_no_anvil) {
    const wk::CloudTypeColumns types = wk::cloud_type_columns(1500, 1800);
    const wk::WeatherMapInputs in{1, 0.95f};
    int scraps = 0, plates = 0, closed = 0, anvils = 0;
    for (const float cover : {0.06f, 0.6f, 1.0f})
        for (int i = 0; i < 160 * 160; ++i) {
            const wk::CloudColumn c = wk::cloud_column(in, types, (i % 160) * 397.0, (i / 160) * 397.0, cover, 0);
            if (c.gap > 300.0f) continue;
            if (cover < 1.0f && c.size < 900.0f) { ++scraps; plates += c.heap < 1.0f ? 1 : 0; }
            if (cover == 1.0f) { ++closed; anvils += c.anvil > 0.5f ? 1 : 0; }
        }
    std::printf("of %d columns at small clouds %d carry an anvil's plate, of %d under a closed storm %d stand under one\n", scraps, plates, closed, anvils);
    JAGE_CHECK(scraps > 1000 && plates == 0 && anvils > 100);
}

// Bug: clouds low over the horizon stood white on the ground line. Through each fair preset's own air a sunlit cloud (2.5 times the horizon's
// sky) fades steadily towards the horizon, to under 1.08 of the sky at 1 degree as in photographs (1.04 to 1.08); needs no device
JAGE_TEST(cloud_horizon, the_rows_sink_into_the_air) {
    constexpr double kDegrees[] = {5, 3, 2, 1, 0.5};
    constexpr int kSeeds = 24, kRays = 12;
    for (const wk::WeatherPreset preset : {wk::WeatherPreset::Clear, wk::WeatherPreset::Scattered}) {
        double contrast[5] = {}, distance[5] = {};
        for (int seed = 0; seed < kSeeds; ++seed) {
            wk::Weather own;
            own.preset = preset;
            own.seed = static_cast<std::uint32_t>(seed + 1);
            const wk::ResolvedWeather w = wk::resolve(own, 0, 60);
            const wk::Atmosphere air;
            const wk::WeatherMapInputs in = wk::weather_map_inputs(w);
            const wk::CloudTypeColumns types = wk::cloud_type_columns(w.cloud_altitude, w.cloud_thickness);
            for (int e = 0; e < 5; ++e)
                for (int r = 0; r < kRays; ++r) {
                    const double up = kDegrees[e] * 0.0174532925, turn = r * 0.5235988;
                    double depth = 0, t = 0;
                    bool met = false;
                    while (t < 160000 && !met) {
                        const auto height = [&](double at) { return 1.7 + at * std::sin(up) + 7.848e-8 * at * at; };
                        const wk::CloudColumn c = wk::cloud_column(in, types, t * std::cos(turn), t * std::sin(turn), w.cloud_coverage, 0);
                        met = c.rise > 0.0f && height(t) > static_cast<double>(c.base) && height(t) < static_cast<double>(c.base + c.rise * (c.top - c.base));
                        if (met) break;
                        const double step = std::max(150.0, static_cast<double>(c.gap)), y = height(t + 0.5 * step);
                        depth += step * (static_cast<double>(w.fog_density) * std::exp(-y / 1200.0) + static_cast<double>(air.rayleigh_scattering.y) * std::exp(-y / air.rayleigh_height));
                        t += step;
                    }
                    contrast[e] += 1.0 + (met ? 1.5 * std::exp(-depth) : 0.0);
                    distance[e] += t;
                }
        }
        for (double& c : contrast) c /= kSeeds * kRays;
        for (double& d : distance) d /= kSeeds * kRays * 1000.0;
        std::printf("preset %d: a sunlit cloud over the sky at 5, 3, 2, 1 and 0.5 degrees: %.3f %.3f %.3f %.3f %.3f, first met at %.0f %.0f %.0f %.0f %.0f km\n", static_cast<int>(preset),
                    contrast[0], contrast[1], contrast[2], contrast[3], contrast[4], distance[0], distance[1], distance[2], distance[3], distance[4]);
        for (int e = 1; e < 5; ++e) JAGE_CHECK(contrast[e] <= contrast[e - 1]);
        JAGE_CHECK(contrast[0] < 1.55 && contrast[1] < 1.30 && contrast[3] < 1.08);
    }
}

// The same in a frame: over a free horizon the brightest clouds stand well over the sky from 6 degrees on and nowhere within the last degree
JAGE_TEST(cloud_horizon, no_white_cloud_meets_the_ground) {
    Rig rig;
    if (!rig.open("weather-cloud-horizon-test")) return;
    constexpr std::uint32_t W = 640, H = 360;
    constexpr double kPitch = 6;
    rn::RenderSettings s = small(W, H, 40);
    s.cloud_cirrus = false;
    e::World w;
    const wk::StageEntities st = cloud_stage(rig, w, wk::CaptureWeather::Scattered, 2.0f, static_cast<float>(kPitch), 9.0);
    rn::Camera& cam = *w.get<rn::Camera>(st.camera);
    cam.layers = 0;
    const double lines = 0.5 * H / std::tan(0.5 * static_cast<double>(cam.fov) * 0.0174532925);
    std::vector<float> clouds, sky;
    JAGE_CHECK(converged(rig, w, s, clouds));
    wk::Weather& we = *w.get<wk::Weather>(st.weather);
    we.preset = wk::WeatherPreset::Custom;  // Scattered's air without its clouds
    we.fog_density = 0.00015f;
    we.cloud_coverage = we.cirrus = 0;
    JAGE_CHECK(converged(rig, w, s, sky));
    if (clouds.size() != sky.size() || clouds.empty()) return;
    std::vector<double> low, high;
    for (std::uint32_t y = 0; y < H; ++y) {
        const double up = kPitch + std::atan((0.5 * H - y - 0.5) / lines) * 57.2957795;
        if (up < 0.1 || (up > 1 && up < 6) || up > 14) continue;
        for (std::uint32_t x = W * 3 / 8; x < W * 5 / 8; ++x)
            (up <= 1 ? low : high).push_back(static_cast<double>(luminance(texel(clouds, W, x, y))) / std::max(static_cast<double>(luminance(texel(sky, W, x, y))), 1e-9));
    }
    std::sort(low.begin(), low.end());
    std::sort(high.begin(), high.end());
    const double near = low[low.size() * 99 / 100], far = high[high.size() * 95 / 100];
    std::printf("over the sky without clouds: the brightest hundredth of the last degree %.3f, the brightest twentieth of 6 to 14 degrees %.3f\n", near, far);
    JAGE_CHECK(near < 1.25 && far > 1.4);
}

// Bug: each heap stood on the base of its own type, 114 m apart in one sky, and a small one was a tower as high as a large one. The heaps
// of a sky stand on one height, and one of under 400 m rises less than half as high as a grown one; needs no device
JAGE_TEST(cloud_base, a_skys_heaps_share_one_base_and_a_small_one_stays_low) {
    const wk::CloudTypeColumns types = wk::cloud_type_columns(1500, 1800);
    const wk::WeatherMapInputs in{1, 0.62f};
    float lo = 1e9f, hi = 0, own_lo = 1e9f, own_hi = 0, small = 0, large = 0;
    for (int i = 0; i < 160 * 160; ++i) {
        const wk::CloudColumn c = wk::cloud_column(in, types, (i % 160) * 397.0, (i / 160) * 397.0, 0.3f, 0);
        if (!c.cloudy()) continue;
        lo = std::min(lo, c.base);
        hi = std::max(hi, c.base);
        const float own = wk::cloud_type_column(types, wk::weather_map_texel(in, (i % 160) * 397.0, (i / 160) * 397.0).type).base;
        own_lo = std::min(own_lo, own);
        own_hi = std::max(own_hi, own);
        if (c.gap > 0.0f) continue;
        bool alone = c.size < 200.0f;  // a scrap of its own, not a grown cloud's side
        for (int k = 0; k < 8 && alone; ++k)
            alone = wk::cloud_column(in, types, (i % 160) * 397.0 + 500.0 * std::cos(k * 0.785), (i / 160) * 397.0 + 500.0 * std::sin(k * 0.785), 0.3f, 0).size < 350.0f;
        float& most = c.size < 200.0f ? small : large;
        if (alone || c.size >= 200.0f) most = std::max(most, c.rise * (c.top - c.base));
    }
    std::printf("the heaps' bases lie from %.1f to %.1f m, their own types' from %.1f to %.1f; a small one's dome rises to %.0f m, a grown one's to %.0f\n", static_cast<double>(lo), static_cast<double>(hi), static_cast<double>(own_lo), static_cast<double>(own_hi), static_cast<double>(small),
                static_cast<double>(large));
    // 5 m: a type close to the anvil's keeps that share of its own base, here a metre
    JAGE_CHECK(hi - lo < 5.0f && own_hi - own_lo > 50.0f && large > 300.0f && small < 0.5f * large);
}

// Bug: towers ran up into cones and fingers. A heap is wider than high: of its columns over 300 m few stand nearer than a quarter of
// their height to a place where the cloud reaches less than two fifths as high; needs no device
JAGE_TEST(cloud_base, a_heap_is_wider_than_high) {
    const wk::CloudNoise noise = wk::build_cloud_noise();
    const wk::CloudTypeColumns types = wk::cloud_type_columns(1500, 1800);
    const wk::WeatherMapInputs in{1, 0.62f};
    constexpr std::uint32_t kN = wk::CloudNoise::kSize;
    const auto texel = [](double at) { const double f = at / static_cast<double>(wk::CloudNoise::kTile); return static_cast<std::uint32_t>((f - std::floor(f)) * kN) % kN; };
    constexpr int kSide = 400, kReach = 12;
    constexpr double kStep = 50;
    std::vector<float> top(static_cast<std::size_t>(kSide) * kSide, 0.0f);
    for (int i = 0; i < kSide * kSide; ++i) {
        const double x = (i % kSide) * kStep, z = (i / kSide) * kStep;
        const wk::CloudColumn c = wk::cloud_column(in, types, x, z, 0.3f, 0);
        if (!c.cloudy()) continue;
        for (float y = c.top; y > c.base && top[static_cast<std::size_t>(i)] <= 0.0f; y -= 15) {
            const std::uint8_t* t = &noise.rgba[((std::size_t{texel(z)} * kN + texel(static_cast<double>(wk::cloud_heap_noise_height(c, y)))) * kN + texel(x)) * 4];
            const float n[4] = {t[0] / 255.0f, t[1] / 255.0f, t[2] / 255.0f, t[3] / 255.0f};
            if (wk::cloud_heap_density(c, n, y) > 0.02f) top[static_cast<std::size_t>(i)] = y - c.base;
        }
    }
    int clouded = 0, narrow = 0;
    for (int z = kReach; z < kSide - kReach; ++z)
        for (int x = kReach; x < kSide - kReach; ++x) {
            const float h = top[static_cast<std::size_t>(z * kSide + x)];
            if (h <= 0.0f) continue;
            ++clouded;
            bool slim = false;
            for (int b = -kReach; b <= kReach && h > 300.0f && !slim; ++b)
                for (int a = -kReach; a <= kReach && !slim; ++a)
                    slim = kStep * std::sqrt(static_cast<double>(a * a + b * b)) < 0.25 * static_cast<double>(h) && top[static_cast<std::size_t>((z + b) * kSide + x + a)] < 0.4f * h;
            narrow += slim ? 1 : 0;
        }
    const double share = static_cast<double>(narrow) / std::max(clouded, 1);
    std::printf("coverage 0.3: %.3f of the clouded columns stand nearer than a quarter of their height to the cloud's side\n", share);
    JAGE_CHECK(clouded > 10000 && share < 0.50);  // twice as high they reach 0.69
}

// Bug (manual 05, "Frame threads and loading"): the frame that shows another world built the map of its land itself, in live play as well
JAGE_TEST(cloud_land, live_play_takes_the_land_of_another_world_from_a_job) {
    Rig rig;
    if (!rig.open("weather-cloud-land-live-test")) return;
    const std::shared_ptr<const wk::CloudGround> land = two_ridges();
    const auto stage = [&](e::World& w) {
        const wk::StageEntities st = cloud_stage(rig, w, wk::CaptureWeather::Scattered, 2.0f, 30.0f);
        w.get<wk::Weather>(st.weather)->cloud_tier = wk::CloudTier::Layer;
    };
    e::World level, hills, others, again;
    for (e::World* w : {&level, &hills, &others, &again}) stage(*w);
    wk::set_cloud_ground(hills, land);
    wk::set_cloud_ground(others, two_ridges());
    wk::set_cloud_ground(again, land);
    const auto waits = [] {
        int n = 0;
        for (const std::string& cause : jage::core::frame_load_waits().causes) n += cause.contains("the land under the clouds") ? 1 : 0;
        return n;
    };
    const auto bytes = [&] { return wk::render_stats(*rig.rnd).cloud_map_bytes; };
    const rn::RenderSettings s = small(160, 90, 40);
    std::vector<float> px;
    const jage::core::FrameThread marked("cloud-land-live-test");
    jage::core::reset_frame_load_waits();
    const jage::test::HangDeadline deadline(120);
    rig.rnd->set_await_assets(true);
    do JAGE_CHECK(draw(rig, level, s, px)); while (rig.rnd->unsettled() && deadline.open());
    const std::uint64_t bare = bytes();
    JAGE_CHECK(draw(rig, hills, s, px));
    const std::uint64_t first = bytes();
    const bool on = rig.rnd->unsettled();
    std::size_t frames = 1;
    while (rig.rnd->unsettled() && deadline.open()) { JAGE_CHECK(draw(rig, hills, s, px)); ++frames; }
    const std::uint64_t stands = bytes();
    // the mountains of the world before do not stand over the next one
    JAGE_CHECK(draw(rig, others, s, px));
    const std::uint64_t next = bytes();
    const int live = waits();
    // a picture has the land in its first frame and names the wait
    rig.rnd->set_await_assets(false);
    JAGE_CHECK(draw(rig, again, s, px));
    std::printf("another world's land: %llu bytes in the first live frame, %llu after %zu, %d waits; a picture %llu and %d\n", static_cast<unsigned long long>(first - bare), static_cast<unsigned long long>(stands - bare), frames, live,
                static_cast<unsigned long long>(bytes() - bare), waits());
    JAGE_CHECK(first == bare && on && stands > bare && next == bare && live == 0);
    JAGE_CHECK(bytes() == stands && waits() == 1);
}

// Bug: at the tops of clouds taller than wide solid egg-shaped pieces stood alone in the sky: notches went right through the tower,
// and the metres over it counted by its width. Pieces of a field of towers with nothing below them; needs no device
JAGE_TEST(cloud_base, no_solid_piece_stands_loose_over_a_tower) {
    const wk::CloudNoise noise = wk::build_cloud_noise();
    const wk::CloudTypeColumns types = wk::cloud_type_columns(1800, 2200);
    constexpr std::uint32_t kN = wk::CloudNoise::kSize;
    const auto texel = [](double at) { const double f = at / static_cast<double>(wk::CloudNoise::kTile); return static_cast<std::uint32_t>((f - std::floor(f)) * kN) % kN; };
    constexpr int kSide = 240, kHigh = 100;
    constexpr double kStep = 50, kRise = 25;
    int loose = 0, clouds = 0;
    double solid = 0, all = 0;
    for (const std::uint32_t seed : {1u, 4u, 11u}) {
        const wk::WeatherMapInputs in{seed, 0.7f};
        std::vector<float> d(static_cast<std::size_t>(kSide) * kSide * kHigh, 0.0f);
        for (int i = 0; i < kSide * kSide; ++i) {
            const double x = (i % kSide) * kStep, z = (i / kSide) * kStep;
            const wk::CloudColumn c = wk::cloud_column(in, types, x, z, 0.2f, 0);
            if (!c.cloudy() || c.heap < 1.0f) continue;
            for (int k = 0; k < kHigh && kRise * k < static_cast<double>(c.top - c.base); ++k) {
                const float y = c.base + static_cast<float>(kRise * k);
                const std::uint8_t* t = &noise.rgba[((std::size_t{texel(z)} * kN + texel(static_cast<double>(wk::cloud_heap_noise_height(c, y)))) * kN + texel(x)) * 4];
                const float n[4] = {t[0] / 255.0f, t[1] / 255.0f, t[2] / 255.0f, t[3] / 255.0f};
                d[static_cast<std::size_t>(k * kSide * kSide + i)] = wk::cloud_heap_density(c, n, y);
            }
        }
        std::vector<char> seen(d.size(), 0);
        std::vector<int> open;
        for (int from = 0; from < static_cast<int>(d.size()); ++from) {
            if (seen[static_cast<std::size_t>(from)] != 0 || d[static_cast<std::size_t>(from)] <= 0.15f) continue;
            int lowest = kHigh, cells = 0;
            double sum = 0;
            open.assign(1, from);
            seen[static_cast<std::size_t>(from)] = 1;
            while (!open.empty()) {
                const int at = open.back(), k = at / (kSide * kSide), z = at / kSide % kSide, x = at % kSide;
                open.pop_back();
                lowest = std::min(lowest, k);
                ++cells;
                sum += static_cast<double>(d[static_cast<std::size_t>(at)]);
                const auto go = [&](bool inside, int to) {
                    if (!inside || seen[static_cast<std::size_t>(to)] != 0 || d[static_cast<std::size_t>(to)] <= 0.15f) return;
                    seen[static_cast<std::size_t>(to)] = 1;
                    open.push_back(to);
                };
                go(x > 0, at - 1);
                go(x + 1 < kSide, at + 1);
                go(z > 0, at - kSide);
                go(z + 1 < kSide, at + kSide);
                go(k > 0, at - kSide * kSide);
                go(k + 1 < kHigh, at + kSide * kSide);
            }
            all += sum;
            if (cells < 8) continue;
            ++clouds;
            if (lowest * kRise > 400.0) { ++loose; solid += sum; }
        }
    }
    std::printf("towers: %d of %d pieces stand loose over 400 m above the base, %.4f of the cloud\n", loose, clouds, solid / std::max(all, 1e-9));
    JAGE_CHECK(clouds > 30 && solid < 0.0015 * all);  // 0.0036 before, 0.0009 with it
}

// Acceptance (manual 38, "Flying through"): climbing at 50 m/s into the deck, the near span starts and no frame pops;
// inside the deck the near span brings the converged picture closer to the reference march
JAGE_TEST(cloud_fly, the_near_span_starts_without_a_pop_and_nears_the_reference) {
    Rig rig;
    if (!rig.open("weather-cloud-fly-test")) return;
    rn::RenderSettings s = small(320, 180, 40);
    s.cloud_cirrus = false;  // the low shell's near span alone; cloud_cirrus pins the cirrus
    // Scattered's lowest base: its map holds types 0.54 to 0.70
    const float base = wk::cloud_type_column(wk::cloud_type_columns(1500, 1800), 0.54f).base;
    e::World w;
    const wk::StageEntities st = cloud_stage(rig, w, wk::CaptureWeather::Scattered, base - 400.0f, 25.0f);
    std::vector<float> px, last;
    JAGE_CHECK(converged(rig, w, s, last));
    constexpr int kFrames = 480;
    constexpr float kDiscLuminance = 100;
    std::vector<double> change;
    std::vector<bool> table_step;
    int start = -1;
    float altitude = wk::render_stats(*rig.rnd).table_altitude;
    for (int i = 1; i <= kFrames && !last.empty(); ++i) {
        w.get<Transform>(st.camera)->position.y = base - 400.0f + 50.0f * static_cast<float>(i) / 60.0f;
        s.time_seconds = 40.0 + static_cast<double>(i) / 60.0;
        if (!draw(rig, w, s, px)) break;
        double d = 0, mean = 0;
        // the sun's disc left out: its one pixel at 21149 of the clouds' 5 to 8 carried 93% of a frame's change (manual 38, "Flying through")
        for (std::size_t k = 0; k < px.size(); k += 4) {
            const float now = luminance(&px[k]), then = luminance(&last[k]);
            if (std::max(now, then) > kDiscLuminance) continue;
            d += std::fabs(static_cast<double>(now - then));
            mean += static_cast<double>(now);
        }
        change.push_back(d / std::max(mean, 1e-9));
        const wk::RenderStats rs = wk::render_stats(*rig.rnd);
        if (start < 0 && rs.cloud_near) start = static_cast<int>(change.size()) - 1;
        // the sky's steps in altitude, the CPU table's and the environment bake's: their frames are the sky's, not the clouds'
        table_step.push_back((!rs.gpu_tables && rs.table_altitude != altitude) || rig.rnd->stats().environment_baked);
        altitude = rs.table_altitude;
        last.swap(px);
    }
    // each frame's change against the median of the 61 around it
    double worst = 0, at_start = 0, worst_table = 0;
    std::size_t worst_frame = 0;
    for (std::size_t i = 0; i < change.size(); ++i) {
        std::vector<double> around;
        for (std::size_t j = i >= 30 ? i - 30 : 0; j < std::min(change.size(), i + 31); ++j) if (j != i) around.push_back(change[j]);
        std::nth_element(around.begin(), around.begin() + static_cast<std::ptrdiff_t>(around.size() / 2), around.end());
        const double ratio = change[i] / std::max(around[around.size() / 2], 1e-9);
        if (table_step[i]) worst_table = std::max(worst_table, ratio);
        else if (ratio > worst) { worst = ratio; worst_frame = i; }
        if (static_cast<int>(i) == start) at_start = ratio;
    }
    std::printf("climbing into the deck: the near span starts at frame %d (%.0f m under the base), its change %.2fx the median around it, the worst frame %zu %.2fx, the sky table's steps %.2fx\n",
                start, start >= 0 ? 400.0 - 50.0 * (start + 1) / 60.0 : 0.0, at_start, worst_frame, worst, worst_table);
    JAGE_CHECK(start > 200 && start < 280);
    // measured on Metal 1.00x, 1.19x and 0.99x without the sun's disc
    JAGE_CHECK(at_start < 1.5 && worst < 1.5 && worst_table < 1.5);
    // inside the deck: the march with and without the near span against the reference march of quarter steps
    w.get<Transform>(st.camera)->position.y = base + 100.0f;
    s.time_seconds = 40;
    std::vector<float> march, ref, bare, plain;
    JAGE_CHECK(converged(rig, w, s, march));
    const bool near_drew = wk::render_stats(*rig.rnd).cloud_near;
    s.cloud_near = false;
    JAGE_CHECK(converged(rig, w, s, plain));
    s.cloud_near = true;
    wk::set_cloud_reference(*rig.rnd, true);
    JAGE_CHECK(converged(rig, w, s, ref));
    wk::set_cloud_reference(*rig.rnd, false);
    wk::Weather& we = *w.get<wk::Weather>(st.weather);
    wk::make_custom(we);
    we.cloud_coverage = 0;
    JAGE_CHECK(converged(rig, w, s, bare));
    double mean = 0, p995 = 0, typical = 0, plain_mean = 0, plain_p995 = 0, plain_typical = 0;
    step_error(march, ref, bare, s.width, s.height, mean, p995, typical);
    step_error(plain, ref, bare, s.width, s.height, plain_mean, plain_p995, plain_typical);
    std::printf("inside the deck: cloud pixels' mean %.5f, boxed difference to the reference: median %.2f%%, 99.5th percentile %.2f%% of the mean with the near span (%s), %.2f%% without\n", mean,
                mean > 0 ? typical / mean * 100.0 : 0.0, mean > 0 ? p995 / mean * 100.0 : 0.0, near_drew ? "on" : "off", mean > 0 ? plain_p995 / mean * 100.0 : 0.0);
    // the near span brings the march closer to the reference: 5.33% against 6.78% without it (320x180)
    JAGE_CHECK(near_drew && mean > 0 && p995 < plain_p995 && p995 <= 0.074 * mean);
}


// A 40 m fog layer of 0.004 per metre, the camera level towards the sun, a black unlit wall 150 m ahead and a lit one behind it whose
// shadow starts 50 m ahead on the centre pixel's ray: the pixel is the in-scatter in front of the wall
struct ShaftWorld { wk::Vec3 sun{}, forward{}; double elevation = 0, extinction = 0; wk::SunShare share; float exposure = 15; };
constexpr double kShaftWall = 150, kShaftLit = 50;
bool shaft_world(Rig& rig, e::World& w, ShaftWorld& out, bool orthographic = false, wk::WaterWeatherTier own = wk::WaterWeatherTier::Auto) {
    const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 8, wk::WeatherPreset::Clear, wk::CloudTier::Layer);
    wk::Weather& we = *w.get<wk::Weather>(st.weather);
    we.preset = wk::WeatherPreset::Custom;
    we.cloud_coverage = 0;
    we.cirrus = 0;
    we.fog_density = 0.0002f;
    we.fog_layer_density = 0.004f;
    we.fog_layer_height = 40;
    we.tier = own;
    const wk::Sky& sky = *w.get<wk::Sky>(st.sky);
    const wk::Frame f = wk::frame(w, 3000, 1000, 3.0);
    const wk::Atmosphere a = wk::atmosphere_of(sky, f.resolved);
    out.sun = f.sun;
    const float flat = std::sqrt(f.sun.x * f.sun.x + f.sun.z * f.sun.z);
    if (!(flat > 0.1f) || !(f.sun.y > 0.05f)) return false;
    out.forward = {f.sun.x / flat, 0, f.sun.z / flat};
    out.elevation = std::atan2(static_cast<double>(f.sun.y), static_cast<double>(flat));
    out.extinction = static_cast<double>(a.rayleigh_scattering.y) * std::exp(-2.0 / 8000.0) + (a.mie_scattering + a.mie_absorption) * std::exp(-2.0 / 1200.0) +
                     static_cast<double>(a.fog_layer) * std::exp(-2.0 / static_cast<double>(a.fog_layer_height));
    out.share = wk::sun_share(*wk::cached_tables(a), 2, f.sun);
    const wk::Vec3 eye{0, 2, 2000};
    w.get<Transform>(st.camera)->position = eye;
    w.get<Transform>(st.camera)->rotation = look_along(out.forward);
    if (orthographic) { w.get<rn::Camera>(st.camera)->orthographic = true; w.get<rn::Camera>(st.camera)->ortho_size = 20; }
    const float top = 2.0f + static_cast<float>((kShaftWall - kShaftLit) * std::tan(out.elevation));
    const e::Entity e = w.create<Transform, rn::MeshRenderer>();
    w.get<Transform>(e)->position = {eye.x + out.forward.x * static_cast<float>(kShaftWall + 0.5), top / 2, eye.z + out.forward.z * static_cast<float>(kShaftWall + 0.5)};
    w.get<Transform>(e)->rotation = look_along(out.forward);
    w.get<Transform>(e)->scale = {1200, top, 1};
    rn::MeshRenderer* mr = w.get<rn::MeshRenderer>(e);
    mr->mesh.id = 9000051;
    mr->material.id = 9000052;
    rig.rnd->bind_mesh(mr->mesh.id, rig.rnd->meshes().find("weather/cube"));
    rig.rnd->bind_material(mr->material.id, unlit_material(rig, "weather-test/shaft-black", 0.0f));
    // an unlit material casts no shadow: a lit wall stands behind the black one
    std::uint32_t grey = rig.rnd->materials().find("weather-test/shaft-grey");
    if (grey == 0xFFFFFFFFu) {
        rn::GpuMaterial m;
        m.sampler = rig.rnd->textures().sampler();
        m.base_color[0] = m.base_color[1] = m.base_color[2] = 0.5f;
        grey = rig.rnd->materials().add("weather-test/shaft-grey", m, "Lit", false, false);
    }
    const e::Entity caster = w.create<Transform, rn::MeshRenderer>();
    w.get<Transform>(caster)->position = {eye.x + out.forward.x * static_cast<float>(kShaftWall + 2), top / 2, eye.z + out.forward.z * static_cast<float>(kShaftWall + 2)};
    w.get<Transform>(caster)->rotation = look_along(out.forward);
    w.get<Transform>(caster)->scale = {1200, top, 2};
    rn::MeshRenderer* cr = w.get<rn::MeshRenderer>(caster);
    cr->mesh.id = 9000053;
    cr->material.id = 9000054;
    rig.rnd->bind_mesh(cr->mesh.id, rig.rnd->meshes().find("weather/cube"));
    rig.rnd->bind_material(cr->material.id, grey);
    return true;
}
rn::RenderSettings shaft_settings(rn::WaterWeatherTier tier, bool shafts) {
    rn::RenderSettings s = small(192, 108, 3);
    s.shadow_distance = 400;
    s.water_weather_tier = tier;
    s.light_shafts = shafts;
    return s;
}

JAGE_TEST(light_shafts, a_walls_shadow_takes_the_suns_first_order_from_the_fog_in_front_of_it) {
    Rig rig;
    if (!rig.open("weather-light-shafts-test")) return;
    e::World w;
    ShaftWorld sw;
    JAGE_CHECK(shaft_world(rig, w, sw));
    const rn::RenderSettings on = shaft_settings(rn::WaterWeatherTier::High, true), off = shaft_settings(rn::WaterWeatherTier::High, false);
    std::vector<float> lit, plain;
    JAGE_CHECK(still(rig, w, on, lit));
    const rn::LightShaftsGrid grid = rig.rnd->stats().light_shafts;
    JAGE_CHECK(still(rig, w, off, plain));
    JAGE_CHECK(rig.rnd->stats().light_shafts.slices == 0);
    if (!rn::light_shafts_capable(*rig.dev)) {
        // a device that writes no volume keeps the fog bit for bit
        std::printf("light shafts: this device writes no volume, the fog stays as it is\n");
        JAGE_CHECK(grid.slices == 0 && lit.size() == plain.size() && std::memcmp(lit.data(), plain.data(), plain.size() * sizeof(float)) == 0);
        return;
    }
    JAGE_CHECK(grid.width == 160 && grid.height == 90 && grid.slices == 64);
    // the centre pixel: lit air to 50 m, the wall's shadow from there to a slice's length before the wall
    const double mu = std::cos(sw.elevation), g = static_cast<double>(sw.share.g);
    const double rayleigh = 3.0 / (16.0 * kPi) * (1.0 + mu * mu);
    const double mie = 3.0 / (8.0 * kPi) * (1.0 - g * g) * (1.0 + mu * mu) / ((2.0 + g * g) * std::pow(1.0 + g * g - 2.0 * g * mu, 1.5));
    const double first = static_cast<double>(sw.share.rayleigh) * rayleigh + static_cast<double>(sw.share.aerosol) * mie, share = first / (first + 1.0);
    const double ratio = std::exp(std::log(400.0 / static_cast<double>(rn::kLightShaftsNear)) / 64.0);
    const double dark_end = kShaftWall / (1.0 + (ratio - 1.0) / std::sqrt(ratio) * std::cos(sw.elevation));
    const auto through = [&](double d) { return std::exp(-sw.extinction * d); };
    const double expected = 1.0 - share * (through(kShaftLit) - through(dark_end)) / (1.0 - through(kShaftWall));
    const float* a = texel(lit, on.width, 96, 54);
    const float* b = texel(plain, on.width, 96, 54);
    const double kept = static_cast<double>(a[1]) / static_cast<double>(b[1]);
    std::printf("light shafts: sun %.1f degrees up, first order share %.3f, the fog in front of the wall keeps %.3f of %.5f (expected %.3f)\n", sw.elevation * 180.0 / kPi, share, kept, static_cast<double>(b[1]), expected);
    JAGE_CHECK(expected < 0.8);
    JAGE_CHECK(std::fabs(kept - expected) < 0.04);
    // a ray 15 degrees above the sun stays above the shadow: the sky there keeps its bits
    const Pixel up = pixel_towards(on, 0, sw.elevation * 180.0 / kPi + 15.0);
    JAGE_CHECK(std::memcmp(texel(lit, on.width, up.x, up.y), texel(plain, on.width, up.x, up.y), 3 * sizeof(float)) == 0);
}

// A caster beside the picture darkens the fog of a further camera that sees no surface as it does with a grain in view.
JAGE_TEST(light_shafts, a_further_camera_without_a_surface_keeps_the_shadows_in_its_fog) {
    Rig rig;
    if (!rig.open("weather-light-shafts-without-surface-test")) return;
    if (!rn::light_shafts_capable(*rig.dev)) { std::printf("light shafts: this device writes no volume, the fog stays as it is\n"); return; }
    e::World w;
    ShaftWorld sw;
    JAGE_CHECK(shaft_world(rig, w, sw));
    e::Entity eye{}, wall{};
    {
        e::Query cameras(w, e::QueryDesc{{e::type_id<rn::Camera>()}, {}, {}, {}, false}), meshes(w, e::QueryDesc{{e::type_id<rn::MeshRenderer>()}, {}, {}, {}, false});
        for (e::ChunkView& v : cameras.chunks()) for (std::size_t i = 0; i < v.count; ++i) eye = v.entities()[i];
        for (e::ChunkView& v : meshes.chunks()) for (std::size_t i = 0; i < v.count; ++i) if (v.get<rn::MeshRenderer>()[i].mesh.id == 9000053) wall = v.entities()[i];
    }
    JAGE_CHECK(w.alive(eye) && w.alive(wall));
    if (!w.alive(eye) || !w.alive(wall)) return;
    // on layer 4 the wall casts alone, and a grain near the eye is all a camera with layer 8 sees besides
    w.get<rn::MeshRenderer>(wall)->layers = 4;
    w.get<rn::MeshRenderer>(wall)->shadow_casting_mode = rn::ShadowCastingMode::ShadowsOnly;
    const e::Entity grain = w.create<Transform, rn::MeshRenderer>();
    const wk::Vec3 at = w.get_read<Transform>(eye)->position;
    w.get<Transform>(grain)->position = {at.x + sw.forward.x * 20, at.y - 6, at.z + sw.forward.z * 20};
    w.get<Transform>(grain)->scale = {0.01f, 0.01f, 0.01f};
    *w.get<rn::MeshRenderer>(grain) = *w.get_read<rn::MeshRenderer>(wall);
    w.get<rn::MeshRenderer>(grain)->layers = 8;
    w.get<rn::MeshRenderer>(grain)->shadow_casting_mode = rn::ShadowCastingMode::Off;
    rn::RenderSettings s = shaft_settings(rn::WaterWeatherTier::High, true);
    s.depth_normals_prepass = true;
    const e::Entity second = w.create<Transform, rn::Camera>();
    *w.get<Transform>(second) = *w.get_read<Transform>(eye);
    rn::Camera beside = *w.get_read<rn::Camera>(eye);
    beside.target_texture.id = rig.rnd->create_render_texture("weather/no-surface-shafts", s.width, s.height);
    *w.get<rn::Camera>(second) = beside;
    bool prepass = false, levels = false;
    std::vector<float> px;
    const auto pictured = [&](std::uint32_t layers) {
        w.get<rn::Camera>(second)->layers = layers;
        w.advance_tick();
        std::vector<float> out;
        jage::assets::Image img;
        JAGE_CHECK(still(rig, w, s, px) && rig.rnd->read_render_texture(beside.target_texture.id, img) && img.pixels.size() == px.size() * sizeof(float));
        out.resize(img.pixels.size() / sizeof(float));
        std::memcpy(out.data(), img.pixels.data(), out.size() * sizeof(float));
        prepass = levels = false;
        for (std::size_t g = 0; g < rig.rnd->camera_graphs().size(); ++g) {
            if (rig.rnd->camera_graph_place(g) != 1) continue;
            for (const jage::rendergraph::PassStats& pass : rig.rnd->camera_graphs()[g]->frame_data().passes) if (!pass.culled) {
                prepass = prepass || pass.name.find("depth-normals") != std::string::npos;
                levels = levels || pass.name == "shadows";
            }
        }
        return out;
    };
    const std::vector<float> with_grain = pictured(4 | 8);
    JAGE_CHECK(prepass && levels);
    const std::vector<float> alone = pictured(4);
    JAGE_CHECK(!prepass && levels);
    const std::vector<float> unshaded = pictured(16);
    JAGE_CHECK(!prepass && !levels);
    const double same = changed_share(with_grain, alone, s.width, 0, s.height, 0.01f), shaded = changed_share(alone, unshaded, s.width, 0, s.height, 0.01f);
    std::printf("light shafts: without a surface %.4f of the picture differs from the one with a grain in view, the wall's shadow changes %.3f of it\n", same, shaded);
    JAGE_CHECK(same < 0.001 && shaded > 0.02);
}

JAGE_TEST(light_shafts, the_tiers_pick_the_grid_and_the_fog_without_one_is_the_switched_off_fog) {
    Rig rig;
    if (!rig.open("weather-light-shafts-tiers-test")) return;
    if (!rn::light_shafts_capable(*rig.dev)) { std::printf("light shafts: this device writes no volume, the fog stays as it is\n"); return; }
    e::World w;
    ShaftWorld sw;
    JAGE_CHECK(shaft_world(rig, w, sw));
    std::vector<float> px, plain, unshadowed;
    JAGE_CHECK(still(rig, w, shaft_settings(rn::WaterWeatherTier::Medium, true), px));
    const rn::LightShaftsGrid medium = rig.rnd->stats().light_shafts;
    JAGE_CHECK(medium.width == 80 && medium.height == 45 && medium.slices == 32);
    JAGE_CHECK(still(rig, w, shaft_settings(rn::WaterWeatherTier::Medium, false), plain));
    const double kept = static_cast<double>(texel(px, 192, 96, 54)[1]) / static_cast<double>(texel(plain, 192, 96, 54)[1]);
    std::printf("light shafts: the medium tier keeps %.3f in front of the wall\n", kept);
    JAGE_CHECK(kept < 0.85);
    const auto same = [](const std::vector<float>& a, const std::vector<float>& b) { return a.size() == b.size() && std::memcmp(a.data(), b.data(), b.size() * sizeof(float)) == 0; };
    // Low has no volume and is the switched-off frame bit for bit
    JAGE_CHECK(still(rig, w, shaft_settings(rn::WaterWeatherTier::Low, true), px));
    JAGE_CHECK(rig.rnd->stats().light_shafts.slices == 0);
    JAGE_CHECK(still(rig, w, shaft_settings(rn::WaterWeatherTier::Low, false), plain));
    JAGE_CHECK(same(px, plain));
    // a Low profile draws the sky from its map: a Weather.tier above it gets no volume either
    e::World raised;
    ShaftWorld rw;
    JAGE_CHECK(shaft_world(rig, raised, rw, false, wk::WaterWeatherTier::High));
    JAGE_CHECK(still(rig, raised, shaft_settings(rn::WaterWeatherTier::Low, true), px));
    JAGE_CHECK(rig.rnd->stats().light_shafts.slices == 0);
    JAGE_CHECK(still(rig, raised, shaft_settings(rn::WaterWeatherTier::Low, false), plain));
    JAGE_CHECK(same(px, plain));
    // without the sun's shadows there is no volume, and the frame is the switched-off one bit for bit
    rn::RenderSettings none = shaft_settings(rn::WaterWeatherTier::High, true);
    none.shadows = false;
    rn::RenderSettings none_off = none;
    none_off.light_shafts = false;
    JAGE_CHECK(still(rig, w, none, unshadowed));
    JAGE_CHECK(rig.rnd->stats().light_shafts.slices == 0);
    JAGE_CHECK(still(rig, w, none_off, plain));
    JAGE_CHECK(same(unshadowed, plain));
    // an orthographic camera has no froxels and draws the switched-off frame bit for bit
    e::World flat;
    ShaftWorld fw;
    JAGE_CHECK(shaft_world(rig, flat, fw, true));
    const rn::RenderSettings high = shaft_settings(rn::WaterWeatherTier::High, true);
    JAGE_CHECK(still(rig, flat, high, px));
    JAGE_CHECK(rig.rnd->stats().light_shafts.slices == 0);
    JAGE_CHECK(still(rig, flat, shaft_settings(rn::WaterWeatherTier::High, false), plain));
    JAGE_CHECK(same(px, plain));
    // a camera without froxels leaves the atlas to the frame's other cameras: none is made while the two take turns
    JAGE_CHECK(still(rig, w, high, px));
    const std::uint32_t made = rig.rnd->stats().light_shafts_atlases;
    JAGE_CHECK(made > 0 && rig.rnd->stats().light_shafts.slices == 64);
    for (int turn = 0; turn < 3; ++turn) {
        JAGE_CHECK(still(rig, flat, high, plain));
        JAGE_CHECK(still(rig, w, high, px));
    }
    JAGE_CHECK(rig.rnd->stats().light_shafts.slices == 64);
    JAGE_CHECK(rig.rnd->stats().light_shafts_atlases == made);
}

// A black wall 8 km out measures only the air between two cloud banks and in their shadows.
JAGE_TEST(light_shafts, a_low_sun_reaches_the_air_in_a_gap_with_or_without_shadow_levels) {
    Rig rig;
    if (!rig.open("jage-cloud-gap")) return;
    const bool capable = rn::light_shafts_capable(*rig.dev);
    for (const auto tier : {wk::CloudTier::Layer, wk::CloudTier::Volumetric}) {
        e::World w;
        const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 12, wk::WeatherPreset::Custom, tier);
        wk::Sky& sky = *w.get<wk::Sky>(st.sky);
        sky.sun_peak_elevation = 12;
        sky.sun_azimuth = 0;
        w.get<Transform>(st.camera)->position = {20000, 200, 2000};
        w.get<Transform>(st.camera)->rotation = look_along({0, 0, -1});
        wk::Weather& we = *w.get<wk::Weather>(st.weather);
        we.cloud_coverage = 0;
        we.cirrus = 0;
        we.fog_density = 0.00008f;
        we.wind_speed = 0;
        glowing_wall(rig, w, {20000, 600, -6000}, {24000, 1400, 1}, 0, 9000061);
        for (const float side : {-1.0f, 1.0f}) {
            const e::Entity bank = zone_box(w, {20000 + side * 6400, 2000, -13000}, {12000, 4000, 24000}, 80, we);
            wk::WeatherZone& zone = *w.get<wk::WeatherZone>(bank);
            zone.cloud_coverage = 1;
            zone.cloud_density = 1;
        }
        for (const auto quality : {rn::WaterWeatherTier::High, rn::WaterWeatherTier::Medium, rn::WaterWeatherTier::Low}) {
            rn::RenderSettings s = shaft_settings(quality, false);
            s.shadows = quality != rn::WaterWeatherTier::Medium;
            std::vector<float> off, on, restored;
            const auto render = [&](bool shafts, std::vector<float>& px) {
                s.light_shafts = shafts;
                if (!capable || quality == rn::WaterWeatherTier::Low) wk::reset_cloud_history(*rig.rnd);
                return still(rig, w, s, px);
            };
            wk::reset_cloud_history(*rig.rnd);
            JAGE_CHECK(render(false, off));
            JAGE_CHECK(rig.rnd->stats().light_shafts.slices == 0);
            JAGE_CHECK(render(true, on));
            const auto slices = rig.rnd->stats().light_shafts.slices;
            JAGE_CHECK(render(false, restored));
            JAGE_CHECK(rig.rnd->stats().light_shafts.slices == 0);
            if (tier == wk::CloudTier::Volumetric && capable && quality != rn::WaterWeatherTier::Low) {
                JAGE_CHECK(wk::render_stats(*rig.rnd).cloud_history_frames == 2);
            }
            if (off.empty() || on.size() != off.size() || restored.size() != off.size()) { JAGE_CHECK(false); return; }
            JAGE_CHECK(std::memcmp(off.data(), restored.data(), off.size() * sizeof(float)) == 0);
            if (!capable || quality == rn::WaterWeatherTier::Low) {
                JAGE_CHECK(slices == 0 && std::memcmp(off.data(), on.data(), off.size() * sizeof(float)) == 0);
                continue;
            }
            const auto kept = [&](double degrees) {
                const Pixel p = pixel_towards(s, degrees, 2);
                return texel(on, s.width, p.x, p.y)[1] / std::max(texel(off, s.width, p.x, p.y)[1], 1e-8f);
            };
            const float gap = kept(0), left = kept(-20), right = kept(20);
            std::printf("cloud form %u, %u slices: wall fog keeps %.3f left, %.3f in gap, %.3f right\n", static_cast<unsigned>(tier), slices, static_cast<double>(left), static_cast<double>(gap), static_cast<double>(right));
            JAGE_CHECK(slices == (s.shadows ? 64u : 32u));
            JAGE_CHECK(gap > 0.99f && left < 0.90f && right < 0.90f);
        }
    }
}

// the air one sees is shaded by the bank that stands towards the sun, not by the one above it: a view ray past the bank's footprint too
JAGE_TEST(light_shafts, a_bank_towards_the_sun_shades_the_air_beside_its_footprint) {
    Rig rig;
    if (!rig.open("jage-bank-shadow") || !rn::light_shafts_capable(*rig.dev)) return;
    e::World w;
    const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 12, wk::WeatherPreset::Custom, wk::CloudTier::Layer);
    wk::Sky& sky = *w.get<wk::Sky>(st.sky);
    sky.sun_peak_elevation = 12;
    sky.sun_azimuth = 0;
    // the sun 25 degrees to the right of the view
    const float turn = 25 * 3.14159265f / 180;
    w.get<Transform>(st.camera)->position = {20000, 200, 2000};
    const wk::Vec3 ahead{-std::sin(turn), 0, -std::cos(turn)}, right{std::cos(turn), 0, -std::sin(turn)};
    w.get<Transform>(st.camera)->rotation = look_along(ahead);
    wk::Weather& we = *w.get<wk::Weather>(st.weather);
    we.cloud_coverage = 0;
    we.cirrus = 0;
    we.fog_density = 0.00008f;
    we.wind_speed = 0;
    // the shadow of a bank 1500 m up falls 6 km from it: onto the air 1 to 7 km ahead
    const auto to = [&](float along, float side) { return wk::Vec3{20000 + ahead.x * along + right.x * side, 2000, 2000 + ahead.z * along + right.z * side}; };
    glowing_wall(rig, w, {20000 + ahead.x * 8000, 600, 2000 + ahead.z * 8000}, {40000, 1400, 1}, 0, 9000071);
    const wk::Vec3 centre = to(4000 + 6100 * std::cos(turn), 6100 * std::sin(turn));
    const e::Entity bank = zone_box(w, centre, {2600, 4000, 6000}, 80, we);
    wk::WeatherZone& zone = *w.get<wk::WeatherZone>(bank);
    zone.cloud_coverage = 1;
    zone.cloud_density = 1;
    rn::RenderSettings s = shaft_settings(rn::WaterWeatherTier::High, false);
    std::vector<float> off, on;
    s.light_shafts = false;
    JAGE_CHECK(still(rig, w, s, off));
    s.light_shafts = true;
    JAGE_CHECK(still(rig, w, s, on));
    if (off.empty() || on.size() != off.size()) { JAGE_CHECK(false); return; }
    const std::uint32_t row = pixel_towards(s, 0, 2).y;
    const auto kept = [&](std::uint32_t x) { return texel(on, s.width, x, row)[1] / std::max(texel(off, s.width, x, row)[1], 1e-8f); };
    float edge = 0;
    for (std::uint32_t x = s.width * 9 / 20; x < s.width; ++x) edge = std::max(edge, std::abs(kept(x) - kept(x - 1)));
    std::printf("beside the bank's footprint the fog keeps %.3f, the largest step between two pixels %.3f\n", static_cast<double>(kept(s.width / 2)), static_cast<double>(edge));
    JAGE_CHECK(kept(s.width / 2) < 0.5f && edge < 0.12f);
}

// the multiple scattering the volume divides by, read between its seven heights, against the tables
JAGE_TEST(light_shafts, the_rest_of_the_light_is_the_tables_at_every_height) {
    float worst = 1, layered = 1;
    for (const wk::WeatherPreset preset : {wk::WeatherPreset::Clear, wk::WeatherPreset::Overcast, wk::WeatherPreset::Rain, wk::WeatherPreset::Storm}) for (const float layer : {0.0f, 0.004f}) {
        wk::Weather we;
        we.preset = preset;
        wk::ResolvedWeather r = wk::resolve(we, 0, 30);
        r.fog_layer_density = layer;
        r.fog_layer_height = 40;
        const wk::Atmosphere a = wk::atmosphere_of(wk::Sky{}, r);
        const auto t = wk::cached_tables(a);
        for (const float elevation : {8.0f, 30.0f, 55.0f}) for (const float camera : {2.0f, 2600.0f, 8000.0f}) {
            const float sun_y = std::sin(elevation * 3.14159265f / 180), top = std::max(3000.0f, camera);
            const wk::RestCurve curve = wk::rest_curve(*t, sun_y, top);
            float off = 1;
            for (float h = 1; h < top; h = h * 1.3f + 5) {
                const float table = t->multiple_at(static_cast<float>(a.planet_radius) + h, sun_y).y, read = wk::rest_at(curve, h).y;
                off = std::max(off, std::max(table, 1e-6f) / std::max(read, 1e-6f));
                off = std::max(off, std::max(read, 1e-6f) / std::max(table, 1e-6f));
            }
            (layer > 0 ? layered : worst) = std::max(layer > 0 ? layered : worst, off);
            if (camera > 7000) std::printf("    preset %d, layer %.3f, sun %.0f, camera %.0f m: at most %.3f times off, the ground's %.5f\n", static_cast<int>(preset), static_cast<double>(layer), static_cast<double>(elevation), static_cast<double>(camera), static_cast<double>(off), static_cast<double>(t->multiple_at(static_cast<float>(a.planet_radius) + 1, sun_y).y));
        }
    }
    JAGE_CHECK(worst < 1.25f && layered < 1.25f);
}

// from above the clouds the air under a bank is as dark as from below them
JAGE_TEST(light_shafts, the_air_seen_from_above_the_clouds_keeps_its_shade) {
    Rig rig;
    if (!rig.open("jage-shade-from-above") || !rn::light_shafts_capable(*rig.dev)) return;
    float below = 0;
    for (const float height : {1400.0f, 2600.0f, 8000.0f}) {
        e::World w;
        const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 12, wk::WeatherPreset::Custom, wk::CloudTier::Layer);
        wk::Sky& sky = *w.get<wk::Sky>(st.sky);
        sky.sun_peak_elevation = 20;
        sky.sun_azimuth = 0;
        wk::Weather& we = *w.get<wk::Weather>(st.weather);
        we.cloud_coverage = 0;
        we.cirrus = 0;
        we.fog_density = 0.0003f;
        we.wind_speed = 0;
        w.get<rn::Camera>(st.camera)->far_plane = 60000;
        // the view goes 40 degrees down towards the sun over a black ground and passes the base height just before the bank
        const float slope = std::tan(40 * 3.14159265f / 180);
        const wk::Vec3 eye{20000, height, 2000};
        const float edge = eye.z - std::max(height - 1500, 0.0f) / slope - 300;
        glowing_wall(rig, w, {20000, -0.5f, 2000}, {60000, 1, 60000}, 0, 9000091);
        wk::WeatherZone& zone = *w.get<wk::WeatherZone>(zone_box(w, {20000, 5000, edge - 5000}, {12000, 12000, 10000}, 80, we));
        zone.cloud_coverage = 1;
        zone.cloud_density = 1;
        w.get<Transform>(st.camera)->position = eye;
        w.get<Transform>(st.camera)->rotation = look_along({0, -slope / std::sqrt(1 + slope * slope), -1 / std::sqrt(1 + slope * slope)});
        rn::RenderSettings s = shaft_settings(rn::WaterWeatherTier::High, false);
        std::vector<float> off, on;
        s.light_shafts = false;
        JAGE_CHECK(still(rig, w, s, off));
        s.light_shafts = true;
        JAGE_CHECK(still(rig, w, s, on));
        if (off.empty() || on.size() != off.size()) { JAGE_CHECK(false); return; }
        const float kept = texel(on, s.width, s.width / 2, s.height / 2)[1] / std::max(texel(off, s.width, s.width / 2, s.height / 2)[1], 1e-8f);
        std::printf("    from %.0f m the shaded air over the ground keeps %.3f of its light\n", static_cast<double>(height), static_cast<double>(kept));
        if (height < 1500) below = kept;
        JAGE_CHECK(kept < 0.85f && std::abs(kept - below) < 0.15f);
    }
}

// Bug: a summit in cloud brought the height that parts the air under and over the clouds down to the valley, so the haze before a shaded wall lost
// half its light from one row to the next at eye level
JAGE_TEST(light_shafts, no_level_line_stands_before_a_wall_where_the_land_holds_the_clouds) {
    Rig rig;
    if (!rig.open("jage-shafts-level-line") || !rn::light_shafts_capable(*rig.dev)) return;
    double part[2] = {};
    for (const bool over_land : {false, true}) {
        e::World w;
        const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 12, wk::WeatherPreset::Custom, wk::CloudTier::Volumetric);
        wk::Sky& sky = *w.get<wk::Sky>(st.sky);
        sky.sun_peak_elevation = 14;
        sky.sun_azimuth = 0;
        sky.aerosol_anisotropy = 0;  // no glow around the sun, which stands over the wall
        wk::Weather& we = *w.get<wk::Weather>(st.weather);
        we.cloud_coverage = 0.75f;
        we.cloud_density = 0.9f;
        we.cloud_altitude = 1500;
        we.cirrus = 0;
        we.fog_density = 0.0001f;
        we.wind_speed = 0;
        we.seed = 3;
        wk::set_cloud_ground(w, over_land ? two_ridges() : nullptr);
        w.get<rn::Camera>(st.camera)->far_plane = 60000;
        w.get<Transform>(st.camera)->position = {0, 420, 1000};
        w.get<Transform>(st.camera)->rotation = look_along({0, 0, -1});
        glowing_wall(rig, w, {0, 1000, -2400}, {20000, 4000, 1}, 0, 9000097);
        rn::RenderSettings s = shaft_settings(rn::WaterWeatherTier::High, false);
        std::vector<float> off, on;
        JAGE_CHECK(still(rig, w, s, off));
        s.light_shafts = true;
        JAGE_CHECK(still(rig, w, s, on));
        if (off.empty() || on.size() != off.size()) { JAGE_CHECK(false); return; }
        const auto light = [&](const std::vector<float>& px, std::uint32_t y0, std::uint32_t y1) {
            double a = 0;
            for (std::uint32_t y = y0; y < y1; ++y)
                for (std::uint32_t x = 0; x < s.width; ++x) a += static_cast<double>(texel(px, s.width, x, y)[1]);
            return a;
        };
        // the haze is brighter over eye level by itself: each side by what it is without the shafts
        const double over = light(on, 50, 53) / std::max(light(off, 50, 53), 1e-9), below = light(on, 56, 59) / std::max(light(off, 56, 59), 1e-9);
        part[over_land ? 1 : 0] = over / std::max(below, 1e-9);
        std::printf("    %s: the shafts leave %.3f of the haze just over eye level and %.3f just below it\n", over_land ? "over the land" : "over level country", over, below);
    }
    JAGE_CHECK(std::fabs(part[0] - 1) < 0.12 && std::fabs(part[1] - 1) < 0.12);
}

// a roof's shadow in the haze beside a camera that climbs away from the clouds' tops fades out, it never goes from one metre to the next
JAGE_TEST(light_shafts, the_scenes_own_shafts_fade_as_the_camera_rises_over_the_clouds) {
    float last = rn::light_shafts_near(-100, 400);
    bool steady = last == rn::kLightShaftsNear;
    for (float over = -99; over < 20000; over += 1) {
        const float now = rn::light_shafts_near(over, 400);
        steady = steady && now >= last && now - last < 1.01f && (now <= over || now == rn::kLightShaftsNear);
        last = now;
    }
    JAGE_CHECK(steady && last > 15000);
    Rig rig;
    if (!rig.open("jage-shafts-over-clouds") || !rn::light_shafts_capable(*rig.dev)) return;
    std::vector<float> taken;
    for (const float over : {300.0f, 420.0f, 500.0f, 600.0f, 700.0f, 820.0f}) {
        e::World w;
        const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 12, wk::WeatherPreset::Custom, wk::CloudTier::Layer);
        wk::Sky& sky = *w.get<wk::Sky>(st.sky);
        sky.sun_peak_elevation = 20;
        sky.sun_azimuth = 0;
        wk::Weather& we = *w.get<wk::Weather>(st.weather);
        we.cloud_coverage = 0;
        we.cloud_altitude = 300;
        we.cloud_thickness = 100;
        we.cirrus = 0;
        we.fog_density = 0.0004f;
        we.wind_speed = 0;
        w.get<rn::Camera>(st.camera)->far_plane = 60000;
        // the clouds stand in a zone 30 km away: the volume is theirs, the shade is the roof's alone
        const wk::Vec3 eye{20000, 400 + over, 2000};
        wk::WeatherZone& zone = *w.get<wk::WeatherZone>(zone_box(w, {50000, 5000, 2000}, {12000, 12000, 12000}, 80, we));
        zone.cloud_coverage = 1;
        zone.cloud_density = 1;
        glowing_wall(rig, w, {eye.x, -0.5f, eye.z}, {60000, 1, 60000}, 0, 9000091);
        // the roof hangs 30 m over the view, which goes 20 degrees down towards the sun: its shadow covers the ray to the shadow distance
        std::uint32_t grey = rig.rnd->materials().find("weather-test/shaft-grey");
        if (grey == 0xFFFFFFFFu) {
            rn::GpuMaterial m;
            m.sampler = rig.rnd->textures().sampler();
            m.base_color[0] = m.base_color[1] = m.base_color[2] = 0.5f;
            grey = rig.rnd->materials().add("weather-test/shaft-grey", m, "Lit", false, false);
        }
        const e::Entity roof = w.create<Transform, rn::MeshRenderer>();
        w.get<Transform>(roof)->position = {eye.x, eye.y + 30, eye.z - 550};
        w.get<Transform>(roof)->scale = {1200, 2, 1500};
        rn::MeshRenderer& mr = *w.get<rn::MeshRenderer>(roof);
        mr.mesh.id = 9000095;
        mr.material.id = 9000096;
        rig.rnd->bind_mesh(mr.mesh.id, rig.rnd->meshes().find("weather/cube"));
        rig.rnd->bind_material(mr.material.id, grey);
        w.get<Transform>(st.camera)->position = eye;
        w.get<Transform>(st.camera)->rotation = look_along({0, -std::sin(20 * 3.14159265f / 180), -std::cos(20 * 3.14159265f / 180)});
        rn::RenderSettings s = shaft_settings(rn::WaterWeatherTier::High, false);
        std::vector<float> off, on;
        JAGE_CHECK(still(rig, w, s, off));
        s.light_shafts = true;
        JAGE_CHECK(still(rig, w, s, on));
        if (off.empty() || on.size() != off.size()) { JAGE_CHECK(false); return; }
        double lit = 0, plain = 0;
        for (std::uint32_t y = s.height / 2 - 4; y < s.height / 2 + 4; ++y) for (std::uint32_t x = s.width / 2 - 8; x < s.width / 2 + 8; ++x) {
            lit += static_cast<double>(texel(on, s.width, x, y)[1]);
            plain += static_cast<double>(texel(off, s.width, x, y)[1]);
        }
        taken.push_back(static_cast<float>(1 - lit / std::max(plain, 1e-9)));
        std::printf("    %.0f m over the clouds the roof's shadow takes %.4f of the air's light\n", static_cast<double>(over), static_cast<double>(taken.back()));
    }
    // full below the shadow distance of 400 m, gone at twice that, and no step between takes half of it
    const float full = taken.front();
    JAGE_CHECK(full > 0.005f && taken[1] > 0.6f * full && std::abs(taken.back()) < 0.1f * full);
    for (std::size_t i = 1; i < taken.size(); ++i) JAGE_CHECK(taken[i - 1] - taken[i] < 0.5f * full && taken[i] - taken[i - 1] < 0.1f * full);
}

// Bug: a layer on the ground, cloud_altitude 0, divided by its height: its mean sunlight is the one a metre up, a number between 0 and 1
JAGE_TEST(light_shafts, a_layer_on_the_ground_has_a_mean_sunlight) {
    wk::Weather we;
    wk::make_custom(we);
    we.cloud_coverage = 0.45f;
    we.cloud_density = 0.5f;
    const wk::WeatherMap plan = wk::mean_sun_plan(wk::resolve(we, 0, 30).seed);
    float light[2] = {};
    for (int k = 0; k < 2; ++k) {
        we.cloud_altitude = static_cast<float>(k);
        light[k] = wk::mean_sun_transmittance(wk::resolve(we, 0, 30), 0.3f, false, plan);
    }
    std::printf("    the mean sunlight under a layer 0 and 1 m up: %.4f and %.4f\n", static_cast<double>(light[0]), static_cast<double>(light[1]));
    JAGE_CHECK(light[0] > 0 && light[0] < 1 && light[0] == light[1]);
}

// the mean sunlight under a deck, the shafts' measure of a gap, against the sky's own clouds over 70 km
JAGE_TEST(light_shafts, the_mean_sunlight_under_a_deck_is_the_skys) {
    float worst = 0, thinnest = 0;
    const wk::WeatherMap plan = wk::mean_sun_plan(wk::resolve(wk::Weather{}, 0, 30).seed);
    for (const bool volumetric : {false, true}) for (const float density : {0.05f, 0.2f, 1.0f}) for (const float elevation : {8.0f, 30.0f, 60.0f}) for (const float cover : {0.2f, 0.4f, 0.85f, 1.0f}) {
        wk::Weather we;
        we.preset = wk::WeatherPreset::Custom;
        we.cloud_coverage = cover; we.cloud_density = density; we.cirrus = 0; we.wind_speed = 0;
        const wk::ResolvedWeather r = wk::resolve(we, 0, 30);
        const float a = elevation * 3.14159265f / 180;
        const wk::Vec3 sun{0, std::sin(a), -std::cos(a)};
        float sum = 0;
        for (int i = 0; i < 1600; ++i) sum += wk::sun_disc_transmittance(r, {}, {static_cast<float>(i % 40) * 1713, 2, static_cast<float>(i / 40) * 1931}, sun, 0, volumetric);
        const float off = std::abs(sum / 1600 - wk::mean_sun_transmittance(r, sun.y, volumetric, plan));
        float& most = density < 0.2f ? thinnest : worst;
        most = std::max(most, off);
    }
    std::printf("    the mean is off by %.3f at most, %.3f below a density of 0.2\n", static_cast<double>(worst), static_cast<double>(thinnest));
    JAGE_CHECK(worst < 0.08f && thinnest < 0.12f);
    wk::ResolvedWeather clear;
    clear.cloud_coverage = 0;
    JAGE_CHECK(wk::mean_sun_transmittance(clear, 0.3f, true, plan) == 1.0f);
}

// Bug (manual 05, "Frame threads and loading"): a frame of live play built the plan of a new seed's mean sunlight
JAGE_TEST(light_shafts, live_play_takes_a_new_seeds_mean_sunlight_from_a_job_and_shows_no_jump) {
    Rig rig;
    if (!rig.open("jage-shaft-mean-live") || !rn::light_shafts_capable(*rig.dev)) return;
    e::World w;
    const auto st = wk::build_stage(*rig.rnd, w, 12, wk::WeatherPreset::Custom, wk::CloudTier::Layer);
    w.get<wk::Sky>(st.sky)->sun_peak_elevation = 14;
    wk::Weather& we = *w.get<wk::Weather>(st.weather);
    we.cloud_density = 0.6f;
    we.cirrus = we.wind_speed = 0;
    const auto weather = [&](int k) { we.seed = k == 0 ? 11 : 12; we.cloud_coverage = k == 0 ? 0.5f : 0.8f; };
    const auto waits = [] {
        int n = 0;
        for (const std::string& cause : jage::core::frame_load_waits().causes) n += cause.contains("mean sunlight") ? 1 : 0;
        return n;
    };
    const rn::RenderSettings s = shaft_settings(rn::WaterWeatherTier::High, true);
    std::vector<float> px;
    const jage::core::FrameThread marked("shaft-mean-test");
    // the frame of a new seed keeps the last mean, 1 before the first, the pool run empty after each frame; the new one comes in by steps
    rig.rnd->set_await_assets(true);
    float live[2] = {}, last = 1;
    for (const int k : {0, 1}) {
        weather(k);
        jage::core::reset_frame_load_waits();
        std::vector<float> taken;
        bool pending = true;
        const jage::test::HangDeadline deadline(120);
        while (pending && deadline.open()) {
            if (!draw(rig, w, s, px)) { JAGE_CHECK(false); return; }
            const wk::RenderStats rs = wk::render_stats(*rig.rnd);
            pending = rs.shaft_sunlight_pending;
            JAGE_CHECK(!pending || rig.rnd->unsettled());  // a view at rest draws on until it stands
            taken.push_back(rs.shaft_sunlight);
            while (jage::jobs::outstanding() != 0 && deadline.open()) std::this_thread::yield();
        }
        live[k] = taken.back();
        float step = 0;
        for (std::size_t i = 1; i < taken.size(); ++i) step = std::max(step, std::fabs(taken[i] - taken[i - 1]));
        std::printf("    live, seed %d: the mean %.4f in the first frame, %.4f after %zu, a step of %.4f at most, %d waits\n", k == 0 ? 11 : 12, static_cast<double>(taken.front()), static_cast<double>(taken.back()), taken.size(), static_cast<double>(step), waits());
        JAGE_CHECK(!pending && taken.front() == last && taken.size() > 10 && std::fabs(live[k] - last) > 0.05f);
        JAGE_CHECK(step <= 0.101f * std::fabs(live[k] - last) && waits() == 0);
        last = live[k];
    }
    // a picture waits for the plan, by name, and has in its first frame the mean the live frames ended on
    rig.rnd->set_await_assets(false);
    for (const int k : {0, 1}) {
        weather(k);
        jage::core::reset_frame_load_waits();
        JAGE_CHECK(draw(rig, w, s, px));
        const wk::RenderStats rs = wk::render_stats(*rig.rnd);
        std::printf("    a picture, seed %d: the mean %.4f, %d waits\n", k == 0 ? 11 : 12, static_cast<double>(rs.shaft_sunlight), waits());
        JAGE_CHECK(rs.shaft_sunlight == live[k] && !rs.shaft_sunlight_pending && waits() == 1);
    }
}

// under a cloud neither the fog before a wall nor the sky has an aureole at any height of the sun, nor a hole: the shafts take the beam alone
JAGE_TEST(light_shafts, a_cloud_before_the_sun_leaves_a_veil_and_no_aureole) {
    Rig rig;
    if (!rig.open("jage-closed-deck-glow") || !rn::light_shafts_capable(*rig.dev)) return;
    for (const int view : {0, 1}) for (const wk::WeatherPreset preset : {wk::WeatherPreset::Overcast, wk::WeatherPreset::Rain}) for (const float elevation : {8.0f, 15.0f, 30.0f, 55.0f}) {
        e::World w;
        const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 12, preset, wk::CloudTier::Volumetric);
        wk::Sky& sky = *w.get<wk::Sky>(st.sky);
        sky.sun_peak_elevation = elevation;
        sky.sun_azimuth = 0;
        const float up = elevation * 3.14159265f / 180;
        const wk::Vec3 sun{0, std::sin(up), -std::cos(up)};
        const wk::ResolvedWeather r = wk::frame(w, 0, 1000, 0).resolved;
        // a place whose sun a cloud covers for 2 km around
        float x = 0;
        for (int i = 0; i < 400; ++i) {
            x = static_cast<float>(i) * 1500;
            float most = 0;
            for (int k = 0; k < 25; ++k) most = std::max(most, wk::sun_disc_transmittance(r, {}, {x + static_cast<float>(k % 5 - 2) * 1000, 2, 2000 + static_cast<float>(k / 5 - 2) * 1000}, sun, 0, true));
            if (most < 0.01f) break;
        }
        w.get<Transform>(st.camera)->position = {x, 2, 2000};
        w.get<Transform>(st.camera)->rotation = look_along(sun);
        const bool open = view == 1;
        if (!open) glowing_wall(rig, w, {x, 700, 1100}, {8000, 1400, 1}, 0, 9000081);
        rn::RenderSettings s = shaft_settings(rn::WaterWeatherTier::High, false);
        s.shadows = false;
        double glow[2] = {};
        for (int k = 0; k < 2; ++k) {
            s.light_shafts = k == 1;
            std::vector<float> px;
            JAGE_CHECK(still(rig, w, s, px));
            if (px.empty()) return;
            // the light towards the sun over the light at the view's left and right edge, at one height
            double at = 0, beside = 0;
            for (std::uint32_t v = s.height / 2 - 4; v < s.height / 2 + 4; ++v) for (std::uint32_t u = 0; u < 8; ++u) {
                at += static_cast<double>(texel(px, s.width, s.width / 2 - 4 + u, v)[1]);
                beside += 0.5 * static_cast<double>(texel(px, s.width, u, v)[1] + texel(px, s.width, s.width - 1 - u, v)[1]);
            }
            glow[k] = at / beside;
        }
        std::printf("    %s%s, the sun %.0f degrees up at %.0f m: towards the sun %.2f of the light beside it, %.2f without shafts\n", open ? "the sky in " : "", preset == wk::WeatherPreset::Rain ? "rain" : "overcast", static_cast<double>(elevation), static_cast<double>(x), glow[1], glow[0]);
        JAGE_CHECK(glow[1] > 0.85 * glow[0] && glow[1] < (open ? 3.0 : 2.5));  // no hole towards the hidden sun, and no aureole
    }
}

JAGE_TEST(light_shafts, the_lit_air_moves_with_the_layer_over_the_sun_disc) {
    Rig rig;
    if (!rig.open("jage-shaft-drift") || !rn::light_shafts_capable(*rig.dev)) return;
    e::World w;
    const auto st = wk::build_stage(*rig.rnd, w, 12, wk::WeatherPreset::Custom, wk::CloudTier::Layer);
    wk::Sky& sky = *w.get<wk::Sky>(st.sky);
    sky.sun_peak_elevation = 14;
    sky.sun_azimuth = 0;
    const auto sun = wk::sun_direction(sky, 12);
    const wk::Vec3 eye{0, 200, 2000};
    w.get<Transform>(st.camera)->position = eye;
    w.get<Transform>(st.camera)->rotation = look_along(sun);
    wk::Weather& we = *w.get<wk::Weather>(st.weather);
    we.cloud_coverage = 0.5f;
    we.cloud_density = 0.6f;
    we.cirrus = 0;
    we.seed = 11;
    we.wind_direction = 90;
    we.wind_speed = 10;
    const auto weather = wk::resolve(we, 0, 30);
    glowing_wall(rig, w, {0, 300, 1600}, {1200, 600, 1}, 0, 9000063);
    rn::RenderSettings s = shaft_settings(rn::WaterWeatherTier::High, false);
    std::vector<float> off, on;
    JAGE_CHECK(still(rig, w, s, off));
    if (off.empty()) return;
    const float plain = texel(off, s.width, 96, 54)[1];
    JAGE_CHECK(plain > 0);
    s.light_shafts = true;
    // two moments of the drift with a gap and with a cloud before the disc, each for 20 s around
    for (const bool open : {true, false}) {
        double seconds = -1;
        for (int i = 1; i < 400 && seconds < 0; ++i) {
            bool holds = true;
            for (const int k : {-1, 0, 1}) {
                const float t = wk::sun_disc_transmittance(weather, {}, eye, sun, 20.0 * i + 10.0 * k, false);
                holds = holds && (open ? t > 0.99f : t < 0.01f);
            }
            if (holds) seconds = 20.0 * i;
        }
        JAGE_CHECK(seconds > 0);
        if (seconds < 0) return;
        const float disc = wk::sun_disc_transmittance(weather, {}, eye, sun, seconds, false);
        s.time_seconds = seconds;
        JAGE_CHECK(still(rig, w, s, on));
        if (on.empty()) return;
        const float kept = texel(on, s.width, 96, 54)[1] / std::max(plain, 1e-8f);
        std::printf("drift %.0f s: disc %.3f, fog over mean %.3f\n", seconds, static_cast<double>(disc), static_cast<double>(kept));
        JAGE_CHECK(open ? kept > 1.15f : kept < 0.65f);
    }
    // A clear zone in a closed deck still admits a direct beam.
    we.cloud_coverage = 1;
    we.cloud_density = 1;
    const auto window = zone_box(w, {0, 2000, -5000}, {2000, 4000, 13000}, 80, we);
    w.get<wk::WeatherZone>(window)->cloud_coverage = 0;
    s.light_shafts = false;
    JAGE_CHECK(still(rig, w, s, off));
    s.light_shafts = true;
    JAGE_CHECK(still(rig, w, s, on));
    if (off.empty() || on.empty()) return;
    const float beam = texel(on, s.width, 96, 54)[1] / std::max(texel(off, s.width, 96, 54)[1], 1e-8f);
    std::printf("clear zone in a closed deck: fog over mean %.3f\n", static_cast<double>(beam));
    JAGE_CHECK(beam > 1.1f);
}

// Acceptance (manual 38, "Light shafts"): the haze is lit through the layer as the sky draws it over mountains and with the second layer: where the
// land puts a cloud before the sun's disc, and where only the second layer has one or a gap
JAGE_TEST(light_shafts, the_lit_air_follows_the_layer_over_the_land_and_the_second_layer) {
    Rig rig;
    if (!rig.open("jage-shaft-land") || !rn::light_shafts_capable(*rig.dev)) return;
    const std::shared_ptr<const wk::CloudGround> land = two_ridges();
    for (const bool second : {false, true})
        for (const bool open : {true, false}) {
            if (!second && open) continue;  // over land a cloud comes before the sun, hardly ever does one go
            e::World w;
            const auto st = wk::build_stage(*rig.rnd, w, 12, wk::WeatherPreset::Custom, wk::CloudTier::Layer);
            wk::Sky& sky = *w.get<wk::Sky>(st.sky);
            sky.sun_peak_elevation = 20;
            sky.sun_azimuth = 0;
            const auto sun = wk::sun_direction(sky, 12);
            wk::Weather& we = *w.get<wk::Weather>(st.weather);
            we.cloud_coverage = second ? 0.0f : 0.5f;
            we.second_coverage = second ? 0.5f : 0.0f;
            we.cloud_density = we.second_density = 0.6f;
            we.cloud_type = 0.62f;
            we.second_altitude = 2600;
            we.cirrus = 0;
            we.seed = 11;
            we.wind_direction = 90;
            we.wind_speed = 10;
            wk::set_cloud_ground(w, land);
            // an eye and a moment that hold for 20 s: the disc behind the land's own cloud with level country's sky open, or by the second layer alone
            double seconds = -1;
            wk::Vec3 eye{};
            for (const float z : {500.0f, 3600.0f, -200.0f, 2600.0f})
                for (int i = 1; i < 200 && seconds < 0; ++i) {
                    eye = {0, 200, z};
                    bool holds = true;
                    for (const int k : {-1, 0, 1}) {
                        const wk::CloudMoment m = wk::cloud_moment(w, static_cast<std::uint64_t>(20 * i + 10 * k), 1);
                        wk::CloudSky flat = m.sky();
                        flat.ground = nullptr;
                        flat.weather.second_coverage = 0;
                        const float t = wk::sun_disc_transmittance(m.sky(), eye, sun, false), level = wk::sun_disc_transmittance(flat, eye, sun, false);
                        holds = holds && (open ? t > 0.99f : t < 0.01f) && (second || level > 0.99f);
                    }
                    if (holds) seconds = 20.0 * i;
                }
            JAGE_CHECK(seconds > 0);
            if (seconds < 0) continue;
            w.get<Transform>(st.camera)->position = eye;
            w.get<Transform>(st.camera)->rotation = look_along(sun);
            glowing_wall(rig, w, {0, 350, eye.z - 400}, {1200, 700, 1}, 0, 9000101);
            rn::RenderSettings s = shaft_settings(rn::WaterWeatherTier::High, false);
            s.time_seconds = seconds;
            std::vector<float> off, on;
            JAGE_CHECK(still(rig, w, s, off));
            s.light_shafts = true;
            JAGE_CHECK(still(rig, w, s, on));
            if (off.empty() || on.empty()) return;
            const float kept = texel(on, s.width, 96, 54)[1] / std::max(texel(off, s.width, 96, 54)[1], 1e-8f);
            std::printf("    %s %s at %.0f s from z %.0f: fog over mean %.3f\n", second ? "the second layer" : "the land's", open ? "gap" : "cloud", seconds, static_cast<double>(eye.z), static_cast<double>(kept));
            JAGE_CHECK(open ? kept > 1.15f : kept < 0.65f);
        }
}

// Acceptance (manual 38, "Light shafts"): the volumetric clouds' own shadow map lights the air through their gaps, with the lit shaders reading it or not
JAGE_TEST(light_shafts, the_air_under_the_volumetric_clouds_follows_the_sun_disc) {
    Rig rig;
    if (!rig.open("jage-shaft-volume") || !rn::light_shafts_capable(*rig.dev) || !rn::Renderer::cloud_shadow_capable(*rig.dev)) return;
    e::World w;
    const auto st = wk::build_stage(*rig.rnd, w, 12, wk::WeatherPreset::Custom, wk::CloudTier::Volumetric);
    wk::Sky& sky = *w.get<wk::Sky>(st.sky);
    sky.sun_peak_elevation = 14;
    sky.sun_azimuth = 0;
    const auto sun = wk::sun_direction(sky, 12);
    wk::Weather& we = *w.get<wk::Weather>(st.weather);
    we.cloud_coverage = 0.2f;
    we.cloud_density = 0.6f;
    we.cirrus = 0;
    we.wind_speed = 0;
    const auto weather = wk::resolve(we, 0, 30);
    // places whose sun is clear, and covered, for 400 m around
    float at[2] = {-1, -1};
    for (int i = 0; i < 2000 && (at[0] < 0 || at[1] < 0); ++i) {
        const float x = static_cast<float>(i) * 700;
        float least = 1, most = 0;
        for (int k = 0; k < 25 && (least > 0.98f || most < 0.02f); ++k) {
            const float t = wk::sun_disc_transmittance(weather, {}, {x + static_cast<float>(k % 5 - 2) * 200, 200, 2000 + static_cast<float>(k / 5 - 2) * 200}, sun, 0, true);
            least = std::min(least, t);
            most = std::max(most, t);
        }
        if (at[0] < 0 && least > 0.98f) at[0] = x;
        if (at[1] < 0 && most < 0.02f) at[1] = x;
    }
    JAGE_CHECK(at[0] >= 0 && at[1] >= 0);
    if (at[0] < 0 || at[1] < 0) return;
    rn::RenderSettings s = shaft_settings(rn::WaterWeatherTier::High, false);
    for (int covered = 0; covered < 2; ++covered) {
        const float x = at[covered];
        w.get<Transform>(st.camera)->position = {x, 200, 2000};
        w.get<Transform>(st.camera)->rotation = look_along(sun);
        glowing_wall(rig, w, {x, 300, 1600}, {1200, 600, 1}, 0, 9000101 + static_cast<std::uint64_t>(covered) * 2);
        for (const bool lights : {true, false}) {
            s.cloud_shadows = lights;
            std::vector<float> off, on;
            s.light_shafts = false;
            JAGE_CHECK(still(rig, w, s, off));
            s.light_shafts = true;
            JAGE_CHECK(still(rig, w, s, on));
            if (off.empty() || on.empty()) return;
            const float kept = texel(on, s.width, 96, 54)[1] / std::max(texel(off, s.width, 96, 54)[1], 1e-8f);
            std::printf("    %s sun, the lit shaders %s the map: fog over mean %.3f\n", covered != 0 ? "covered" : "clear", lights ? "read" : "leave", static_cast<double>(kept));
            JAGE_CHECK(covered != 0 ? kept < 0.65f : kept > 1.1f);
        }
    }
}

// Acceptance (manual 38, "Quality tiers"): every tier fogs through the medium, its falloff at 2 m and 600 m up within 5 percent of the CPU's, read to 1 percent, the same bits
JAGE_TEST(fog_tiers, every_tier_fogs_through_the_medium_at_every_height) {
    Rig rig;
    if (!rig.open("weather-fog-tiers-test")) return;
    rn::RenderSettings s = small(96, 54, 3);
    constexpr float kDensity = 0.004f;
    // a white wall in the dark air near the ground, a black one in the bright haze 600 m up
    const std::uint32_t white = unlit_material(rig, "weather-test/fog-tiers-white", 1.0f), black = unlit_material(rig, "weather-test/fog-tiers-black", 0.0f);
    // the pixel left of the centre, a row above it: an unlit wall 1.4 km high 300 m ahead, away from the stage's buildings
    const float tan_y = std::tan(35.0f * static_cast<float>(kPi) / 180.0f), tan_x = tan_y * 96.0f / 54.0f;
    const float nx = 47.5f / 96.0f * 2.0f - 1.0f, ny = 1.0f - 26.5f / 54.0f * 2.0f, dl = std::sqrt(nx * nx * tan_x * tan_x + ny * ny * tan_y * tan_y + 1.0f);
    const double along = 1.0 / static_cast<double>(dl);
    double rayleigh = 0, aerosol = 0;
    auto wall = [&](float height, float back, rn::WaterWeatherTier tier, float* rgb) {
        e::World w;
        const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 12, wk::WeatherPreset::Clear, wk::CloudTier::Layer);
        wk::Weather& we = *w.get<wk::Weather>(st.weather);
        we.preset = wk::WeatherPreset::Custom;
        we.cloud_coverage = 0;
        we.cirrus = 0;
        we.fog_density = kDensity;
        const e::Entity e = w.create<Transform, rn::MeshRenderer>();
        w.get<Transform>(e)->position = {3000, 700, -300};
        w.get<Transform>(e)->scale = {900, 1400, 10};
        rn::MeshRenderer* mr = w.get<rn::MeshRenderer>(e);
        mr->mesh.id = 9000031;
        mr->material.id = 9000032;
        rig.rnd->bind_mesh(mr->mesh.id, rig.rnd->meshes().find("weather/cube"));
        rig.rnd->bind_material(mr->material.id, height > 100 ? black : white);
        w.get<Transform>(st.camera)->position = {3000, height, back};
        w.get<Transform>(st.camera)->rotation = {0, 0, 0, 1};
        s.water_weather_tier = tier;
        std::vector<float> px;
        if (!still(rig, w, s, px) || px.empty()) return false;
        const float* c = texel(px, s.width, 47, 26);
        for (std::size_t k = 0; k < 3; ++k) rgb[k] = c[k];
        const wk::Atmosphere a = wk::atmosphere_of(*w.get<wk::Sky>(st.sky), wk::frame(w, 3000, 1000, 3.0).resolved);
        rayleigh = static_cast<double>(a.rayleigh_scattering.y);
        aerosol = a.mie_scattering + a.mie_absorption;
        return true;
    };
    for (const float height : {2.0f, 600.0f}) {
        const float metres = height > 100 ? 160.0f : 200.0f;  // over 80 m the wall nears the bright haze by few steps of the half: too coarse a reading
        float first[3][3] = {};
        for (const rn::WaterWeatherTier tier : {rn::WaterWeatherTier::Low, rn::WaterWeatherTier::Medium, rn::WaterWeatherTier::High}) {
            float at[3][3];
            JAGE_CHECK(wall(height, 0, tier, at[0]) && wall(height, metres, tier, at[1]) && wall(height, 2 * metres, tier, at[2]));
            const double h = static_cast<double>(height);
            const double extinction = rayleigh * std::exp(-h / 8000.0) + aerosol * std::exp(-h / 1200.0);
            const float want = static_cast<float>(std::exp(-extinction * static_cast<double>(metres) / along));
            const float got = (at[2][1] - at[1][1]) / (at[1][1] - at[0][1]);
            const float g0 = at[0][1], g1 = at[1][1], g2 = at[2][1], resolution = half_ratio_resolution(g0, g1, g2);
            std::printf("%s, %.0f m up: green %.5f %.5f %.5f, over %.0f m %.4f, the medium's exp(-%.5f d) %.4f (%.2f%% off, the target resolves %.2f%%)\n", std::string(rn::water_weather_tier_name(tier)).c_str(), h,
                        static_cast<double>(g0), static_cast<double>(g1), static_cast<double>(g2), static_cast<double>(metres), static_cast<double>(got), extinction, static_cast<double>(want), static_cast<double>(relative_error(got, want)) * 100.0,
                        static_cast<double>(resolution) * 100.0);
            JAGE_CHECK(resolution < 0.01f);
            JAGE_CHECK(relative_error(got, want) < 0.05f);
            if (tier == rn::WaterWeatherTier::Low) std::memcpy(first, at, sizeof first);
            else JAGE_CHECK(std::memcmp(first, at, sizeof first) == 0);
        }
    }
}

// Acceptance (manual 38, "The medium"): the thinnest aerosol the Sky accepts (100 m) fogs a plate seen straight down from 12 km to a
// finite light at every tier: the aerial perspective never divides an underflow by an overflow.
JAGE_TEST(fog_tiers, the_thinnest_aerosol_fogs_the_ground_from_12_km) {
    Rig rig;
    if (!rig.open("weather-fog-thin-aerosol-test")) return;
    rn::RenderSettings s = small(96, 54, 3);
    const std::uint32_t white = unlit_material(rig, "weather-test/fog-thin-white", 1.0f);
    for (const rn::WaterWeatherTier tier : {rn::WaterWeatherTier::Low, rn::WaterWeatherTier::Medium, rn::WaterWeatherTier::High}) {
        e::World w;
        const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 12, wk::WeatherPreset::Clear, wk::CloudTier::Layer);
        wk::Weather& we = *w.get<wk::Weather>(st.weather);
        we.preset = wk::WeatherPreset::Custom;
        we.cloud_coverage = 0;
        we.cirrus = 0;
        we.fog_density = 0.003f;
        w.get<wk::Sky>(st.sky)->aerosol_height = 100;
        const e::Entity plate = w.create<Transform, rn::MeshRenderer>();
        w.get<Transform>(plate)->position = {0, 0, 0};
        w.get<Transform>(plate)->scale = {30000, 1, 30000};
        rn::MeshRenderer* mr = w.get<rn::MeshRenderer>(plate);
        mr->mesh.id = 9000041;
        mr->material.id = 9000042;
        rig.rnd->bind_mesh(mr->mesh.id, rig.rnd->meshes().find("weather/cube"));
        rig.rnd->bind_material(mr->material.id, white);
        w.get<Transform>(st.camera)->position = {0, 12000, 0};
        w.get<Transform>(st.camera)->rotation = {-0.70710678f, 0, 0, 0.70710678f};
        w.get<rn::Camera>(st.camera)->far_plane = 60000;
        s.water_weather_tier = tier;
        std::vector<float> px;
        JAGE_CHECK(still(rig, w, s, px));
        if (px.empty()) return;
        std::size_t bad = 0;
        for (const float v : px) if (!std::isfinite(v)) ++bad;
        const float* c = texel(px, s.width, s.width / 2, s.height / 2);
        std::printf("%s: %zu of %zu values not finite, the plate below %.4f %.4f %.4f\n", std::string(rn::water_weather_tier_name(tier)).c_str(), bad, px.size(), static_cast<double>(c[0]), static_cast<double>(c[1]),
                    static_cast<double>(c[2]));
        JAGE_CHECK(bad == 0);
        JAGE_CHECK(c[1] > 0.0f);
    }
}

// Acceptance (manual 38, "The night sky"): the moon's disc carries its phase's light, lit on the sun's side; the frame's haze and the
// stage's exposure follow the moon at night.
JAGE_TEST(moon_disc, the_moon_disc_carries_its_phase_and_the_night_follows_the_moon) {
    Rig rig;
    if (!rig.open("weather-moon-disc-test")) return;
    constexpr std::uint32_t kSize = 160;
    constexpr float kFov = 2.0f;
    const double pixel = 2.0 * std::tan(static_cast<double>(kFov) * kPi / 360.0) / kSize;
    struct Case { float phase; double hour; };
    const Case cases[2] = {{0.5f, 0.0}, {0.25f, 21.0}};
    double worst = 0, sided = 1;
    for (const Case& c : cases) {
        e::World w;
        const wk::StageEntities st = wk::build_stage(*rig.rnd, w, c.hour, wk::WeatherPreset::Clear, wk::CloudTier::Layer);
        std::vector<e::Entity> drop;
        {
            e::Query q(w, e::QueryDesc{{e::type_id<rn::MeshRenderer>()}, {}, {}, {}, false});
            for (e::ChunkView& v : q.chunks()) for (std::uint32_t i = 0; i < v.count; ++i) drop.push_back(v.entities()[i]);
        }
        for (const e::Entity x : drop) w.destroy(x);
        wk::Weather& we = *w.get<wk::Weather>(st.weather);
        we.preset = wk::WeatherPreset::Custom;
        we.cloud_coverage = 0;
        we.cirrus = 0;
        wk::Sky& sk = *w.get<wk::Sky>(st.sky);
        sk.moon_phase = c.phase;
        sk.night_sky = false;
        sk.exposure_ev100 = 8;
        JAGE_CHECK(wk::place_camera(w, st, nullptr, wk::CaptureCamera::Sun, wk::kKeepAngle, wk::kKeepAngle, 2));
        rn::Camera& cam = *w.get<rn::Camera>(st.camera);
        cam.fov = kFov;
        cam.far_plane = 60000;
        std::vector<float> px;
        JAGE_CHECK(still(rig, w, small(kSize, kSize, 3), px));
        if (px.empty()) return;
        const wk::Sky& sky = *w.get_read<wk::Sky>(st.sky);
        const double hours = wk::hours_at(sky, 3000, 1000);
        const wk::Vec3 sun = wk::sun_direction(sky, hours), moon = wk::moon_direction(sky, hours);
        const wk::ResolvedWeather rw = wk::resolve_quantized(*w.get_read<wk::Weather>(st.weather), 3000, 1000);
        const auto tables = wk::cached_tables(wk::atmosphere_of(sky, rw));
        const double want = static_cast<double>(sky.moon_illuminance * wk::moon_brightness(wk::moon_phase_angle(sun, moon)) * wk::display_scale(sky.exposure_ev100) *
                                                wk::transmittance_towards(*tables, 2, moon).y);
        // the disc's light over the sky in a ring around it, and on which side of the disc it lies
        const double radius = static_cast<double>(sky.sun_angular_diameter) * kPi / 360.0 / pixel;
        const double cx = kSize / 2.0, cy = kSize / 2.0;
        std::vector<float> ring;
        for (std::uint32_t y = 0; y < kSize; ++y)
            for (std::uint32_t x = 0; x < kSize; ++x) {
                const double r = std::hypot(x + 0.5 - cx, y + 0.5 - cy);
                if (r > radius * 1.6 && r < radius * 2.0) ring.push_back(px[(y * kSize + x) * 4 + 1]);
            }
        std::nth_element(ring.begin(), ring.begin() + static_cast<std::ptrdiff_t>(ring.size() / 2), ring.end());
        const double sky_g = static_cast<double>(ring[ring.size() / 2]);
        double flux = 0, right = 0, left = 0;
        for (std::uint32_t y = 0; y < kSize; ++y)
            for (std::uint32_t x = 0; x < kSize; ++x) {
                if (std::hypot(x + 0.5 - cx, y + 0.5 - cy) > radius * 1.3) continue;
                const double g = (static_cast<double>(px[(y * kSize + x) * 4 + 1]) - sky_g) * pixel * pixel / kPi;
                flux += g;
                (x + 0.5 < cx ? left : right) += g;
            }
        // the camera's level right in the world, across the view of the moon
        const double fx = static_cast<double>(moon.x), fz = static_cast<double>(moon.z), fl = std::hypot(fx, fz);
        const double sun_right = (static_cast<double>(sun.x) * -fz + static_cast<double>(sun.z) * fx) / fl;
        const double lit_side = (right - left) / flux;
        std::printf("moon phase %.2f at %.0f:00: disc light %.4g against %.4g (%.2f%%), the lit side %+.3f with the sun %s\n", static_cast<double>(c.phase), c.hour, flux, want,
                    (flux / want - 1) * 100.0, lit_side, sun_right > 0 ? "right" : "left");
        worst = std::max(worst, std::fabs(flux / want - 1));
        if (c.phase != 0.5f) sided = lit_side * (sun_right > 0 ? 1.0 : -1.0);
    }
    // the night's haze under a full moon
    e::World w;
    (void)wk::build_stage(*rig.rnd, w, 0.0, wk::WeatherPreset::Clear, wk::CloudTier::Layer);
    const wk::Frame f = wk::frame(w, 0, 1000, 0.0);
    const double haze = 0.2126 * static_cast<double>(f.haze.x) + 0.7152 * static_cast<double>(f.haze.y) + 0.0722 * static_cast<double>(f.haze.z);
    std::printf("full moon night haze %.4g in display units\n", haze);
    JAGE_CHECK(worst < 0.1 && sided > 0.3);
    JAGE_CHECK(haze > 0);
}

namespace {
// a clear night of the boxes stage at the Sky's EV100 -4 without stars, the camera towards the moon (or the sun by day) at `pitch`
struct MoonNight {
    e::World w;
    wk::StageEntities st;
    MoonNight(Rig& rig, double hour, float phase, float pitch, float fov) : st(wk::build_stage(*rig.rnd, w, hour, wk::WeatherPreset::Clear, wk::CloudTier::Layer)) {
        wk::Weather& we = *w.get<wk::Weather>(st.weather);
        we.preset = wk::WeatherPreset::Custom;
        we.cloud_coverage = 0;
        we.cirrus = 0;
        wk::Sky& sk = *w.get<wk::Sky>(st.sky);
        sk.moon_phase = phase;
        sk.night_sky = false;
        sk.exposure_ev100 = -4;
        (void)wk::place_camera(w, st, nullptr, wk::CaptureCamera::Sun, pitch, wk::kKeepAngle, 2);
        rn::Camera& cam = *w.get<rn::Camera>(st.camera);
        cam.fov = fov;
        cam.far_plane = 60000;
    }
    [[nodiscard]] wk::Sky& sky() { return *w.get<wk::Sky>(st.sky); }
    void clear_stage() {
        std::vector<e::Entity> drop;
        {
            e::Query q(w, e::QueryDesc{{e::type_id<rn::MeshRenderer>()}, {}, {}, {}, false});
            for (e::ChunkView& v : q.chunks()) for (std::uint32_t i = 0; i < v.count; ++i) drop.push_back(v.entities()[i]);
        }
        for (const e::Entity x : drop) w.destroy(x);
    }
};

// a probe under a disc of 10 degrees held at half the white, with none of the moon's light in the air: the brightest texel is the disc's
e::Entity moon_probe(MoonNight& n, rn::ReflectionProbeRefreshMode mode, bool light = false) {
    n.clear_stage();
    if (!light) n.w.destroy(n.st.light);  // a moon that lights the ground stays out of a probe
    n.sky().moon_angular_diameter = 10.0f;
    n.sky().moon_disc_white = 0.5f;
    n.sky().moon_sky = 0;
    const e::Entity probe = n.w.create<Transform, rn::ReflectionProbe>();
    n.w.get<Transform>(probe)->position = {0, 2, 0};
    rn::ReflectionProbe& pr = *n.w.get<rn::ReflectionProbe>(probe);
    pr.type = rn::ReflectionProbeType::Realtime;
    pr.refresh_mode = mode;
    pr.time_slicing = rn::ReflectionProbeTimeSlicing::NoTimeSlicing;
    pr.resolution = 128;
    pr.far_clip = 60000;
    n.w.advance_tick();
    return probe;
}
// frames until the probe holds a picture, at most 12; 0: none came
int frames_to_capture(Rig& rig, MoonNight& n, e::Entity probe, const rn::RenderSettings& s, rn::ReflectionProbeReadback& rb) {
    std::vector<float> px;
    std::string error;
    for (int f = 1; f <= 12; ++f) {
        JAGE_CHECK(rig.rnd->render_to_float(n.w, s, px, error));
        (void)rig.rnd->read_reflection_probe(probe.id(), rb);
        if (rb.has_content) return f;
    }
    std::printf("    the probe was not captured in 12 frames\n");
    return 0;
}
// the brightest texel of a probe's chain in cd/m2: it holds scene units over its scale
double chain_peak(const rn::ReflectionProbeReadback& rb) {
    const auto half = [](std::uint16_t h) {
        const int exponent = (h >> 10) & 31, mantissa = h & 1023;
        return exponent == 0 ? std::ldexp(static_cast<float>(mantissa), -24) : std::ldexp(static_cast<float>(mantissa + 1024), exponent - 25);
    };
    double peak = 0;
    for (std::size_t i = 1; i < rb.chain.size(); i += 4) peak = std::max(peak, static_cast<double>(half(rb.chain[i]) * rb.inverse_scale) * rn::kReferenceLuminance);
    return peak;
}

// a disc in the middle of a square picture: its light over the sky in a ring around it, its mean inside 0.8 of its radius left and
// right of the middle, its largest value, and the diameter of what stands over half of that in pixels
struct DiscLight { double flux = 0, left = 0, right = 0, peak = 0, diameter = 0, low = 0, high = 0; };
DiscLight disc_light(const std::vector<float>& px, std::uint32_t size, double radius, std::size_t channel = 1) {
    DiscLight d;
    const double c = size / 2.0;
    std::vector<float> ring, inside;
    for (std::uint32_t y = 0; y < size; ++y)
        for (std::uint32_t x = 0; x < size; ++x) {
            const double r = std::hypot(x + 0.5 - c, y + 0.5 - c);
            if (r > radius * 1.6 && r < radius * 2.0) ring.push_back(px[(std::size_t{y} * size + x) * 4 + channel]);
        }
    if (ring.empty()) return d;
    std::nth_element(ring.begin(), ring.begin() + static_cast<std::ptrdiff_t>(ring.size() / 2), ring.end());
    const double sky = static_cast<double>(ring[ring.size() / 2]);
    std::size_t n_left = 0, n_right = 0;
    for (std::uint32_t y = 0; y < size; ++y)
        for (std::uint32_t x = 0; x < size; ++x) {
            const double r = std::hypot(x + 0.5 - c, y + 0.5 - c);
            if (r > radius * 1.3) continue;
            const double g = static_cast<double>(px[(std::size_t{y} * size + x) * 4 + channel]) - sky;
            d.flux += g;
            d.peak = std::max(d.peak, g);
            if (r > radius * 0.8) continue;
            inside.push_back(static_cast<float>(g));
            if (x + 0.5 < c) { d.left += g; ++n_left; } else { d.right += g; ++n_right; }
        }
    d.left /= static_cast<double>(std::max<std::size_t>(n_left, 1));
    d.right /= static_cast<double>(std::max<std::size_t>(n_right, 1));
    std::size_t over = 0;
    for (std::uint32_t y = 0; y < size; ++y)
        for (std::uint32_t x = 0; x < size; ++x) if (static_cast<double>(px[(std::size_t{y} * size + x) * 4 + channel]) - sky > 0.5 * d.peak) ++over;
    d.diameter = 2.0 * std::sqrt(static_cast<double>(over) / kPi);
    if (!inside.empty()) {
        std::sort(inside.begin(), inside.end());
        d.low = static_cast<double>(inside[inside.size() / 10]);
        d.high = static_cast<double>(inside[inside.size() * 9 / 10]);
    }
    return d;
}
}  // namespace

// Acceptance (manual 38, "The moon apart from its light"): at Sky.moon_sky 0.25 the sky 10 degrees from the full moon keeps a quarter
// of the moon's part and the ground its light within half a percent, on the GPU's tables and the CPU's; a mirror shows the darker sky.
JAGE_TEST(moon_disc, a_share_of_the_moon_darkens_the_sky_and_leaves_the_ground_its_light) {
    Rig rig;
    if (!rig.open("weather-moon-sky-share-test")) return;
    constexpr std::uint32_t kSize = 192;
    constexpr float kFov = 30.0f;
    // a ground of 4 km in place of the stage: the stage's own, a black one and a mirror
    const auto surface = [&](const char* key, float red, float green, float blue, float metallic, float smoothness) {
        rn::GpuMaterial g;
        g.sampler = rig.rnd->textures().sampler();
        g.base_color[0] = red; g.base_color[1] = green; g.base_color[2] = blue;
        g.metallic = metallic;
        g.smoothness = smoothness;
        return rig.rnd->materials().add(key, g, "Lit", false, false);
    };
    const std::uint32_t plain = surface("weather-test/moon-ground", 0.26f, 0.29f, 0.20f, 0, 0.1f), black = surface("weather-test/moon-ground-black", 0, 0, 0, 0, 0.1f);
    const std::uint32_t mirror = surface("weather-test/moon-mirror", 1, 1, 1, 1, 1);
    const auto lay = [&](MoonNight& night, std::uint32_t material) {
        night.clear_stage();
        const e::Entity m = night.w.create<Transform, rn::MeshRenderer>();
        night.w.get<Transform>(m)->position = {0, 0, 0};
        night.w.get<Transform>(m)->scale = {4000, 0.02f, 4000};
        rn::MeshRenderer* mr = night.w.get<rn::MeshRenderer>(m);
        mr->mesh.id = 9100011;
        mr->material.id = 9100012;
        rig.rnd->bind_mesh(mr->mesh.id, rig.rnd->meshes().find("weather/cube"));
        rig.rnd->bind_material(mr->material.id, material);
    };
    for (const bool gpu_tables : {true, false}) {
        rn::RenderSettings s = small(kSize, kSize, 3);
        s.sky_gpu_tables = gpu_tables;
        struct Shot { double sky = 0, ground = 0, over = 0, haze = 0; wk::Vec3 moon_color{}; bool ambient = false, gpu = false; std::array<float, 28> probe{}; };
        const auto shoot = [&](float share, Shot& out) {
            // the sky; the ground; the black ground, which holds what lies over the other's light: its reflection of the sky and the haze before it
            for (int view = 0; view < 3; ++view) {
                MoonNight night(rig, 0.0, 0.5f, view > 0 ? -20.0f : wk::kKeepAngle, kFov);
                if (view > 0) lay(night, view == 1 ? plain : black);
                night.sky().moon_sky = share;
                std::vector<float> px;
                if (!still(rig, night.w, s, px) || px.empty()) return false;
                const wk::RenderStats stats = wk::render_stats(*rig.rnd);
                out.ambient = stats.table_ambient;
                out.gpu = stats.gpu_tables;
                if (view > 0) {
                    double sum = 0;
                    for (std::size_t i = 0; i < px.size() / 4; ++i) sum += static_cast<double>(px[i * 4 + 1]);
                    (view == 1 ? out.ground : out.over) = sum / static_cast<double>(px.size() / 4);
                    const std::span<const float, 28> probe = rig.rnd->ambient_probe();
                    std::copy(probe.begin(), probe.end(), out.probe.begin());
                } else {
                    // 10 degrees above the moon in the middle of the picture
                    const auto row = static_cast<std::uint32_t>(kSize / 2.0 - std::tan(10.0 * kPi / 180.0) / std::tan(static_cast<double>(kFov) * kPi / 360.0) * kSize / 2.0);
                    double sum = 0;
                    for (std::uint32_t y = row - 3; y <= row + 3; ++y) for (std::uint32_t x = kSize / 2 - 3; x <= kSize / 2 + 3; ++x) sum += static_cast<double>(texel(px, kSize, x, y)[1]);
                    out.sky = sum / 49.0;
                    const wk::Frame f = wk::frame(night.w, 0, 1000, 0.0);
                    out.haze = static_cast<double>(f.haze.y);
                    out.moon_color = f.moon_color;
                }
            }
            out.ground -= out.over;
            return true;
        };
        Shot whole, quarter, none;
        JAGE_CHECK(shoot(1.0f, whole) && shoot(0.25f, quarter) && shoot(0.0f, none));
        if (whole.sky <= 0) return;
        const double kept = (quarter.sky - none.sky) / (whole.sky - none.sky);
        // the ambient probe's largest term and the furthest a share moves any term from it
        double largest = 0, moved = 0;
        for (std::size_t i = 0; i < whole.probe.size(); ++i) {
            largest = std::max(largest, static_cast<double>(std::fabs(whole.probe[i])));
            moved = std::max({moved, static_cast<double>(std::fabs(quarter.probe[i] - whole.probe[i])), static_cast<double>(std::fabs(none.probe[i] - whole.probe[i]))});
        }
        std::printf("%s tables (%s): the sky 10 degrees from the full moon %.5g, with a quarter of the moon %.5g, with none %.5g: %.4f of the moon's part; the light of the ground looking 20 degrees down %.6g, %.6g and %.6g "
                    "(%+.3f%% and %+.3f%%), over it the sky's reflection and the haze %.4g, %.4g and %.4g; the ambient probe's largest term %.5g, moved by %.3f%% at most; the haze %.4g, %.4g, %.4g\n", gpu_tables ? "GPU" : "CPU", whole.gpu ? "on the GPU" : "on the CPU", whole.sky, quarter.sky, none.sky, kept, whole.ground,
                    quarter.ground, none.ground, (quarter.ground / whole.ground - 1) * 100.0, (none.ground / whole.ground - 1) * 100.0, whole.over, quarter.over, none.over, largest, largest > 0 ? moved / largest * 100.0 : 0.0, whole.haze, quarter.haze, none.haze);
        JAGE_CHECK(whole.gpu == quarter.gpu && whole.gpu == none.gpu);
        JAGE_CHECK(std::fabs(kept / 0.25 - 1) < 0.02);
        JAGE_CHECK(whole.ground > 0 && std::fabs(quarter.ground / whole.ground - 1) < 0.005 && std::fabs(none.ground / whole.ground - 1) < 0.005);
        JAGE_CHECK(largest > 0 && moved < 0.02 * largest);
        JAGE_CHECK(whole.haze > 0 && std::fabs(quarter.haze / whole.haze / 0.25 - 1) < 0.01 && none.haze < 0.01 * whole.haze);
        JAGE_CHECK(!whole.ambient && quarter.ambient && none.ambient);
        JAGE_CHECK(std::memcmp(&whole.moon_color, &quarter.moon_color, sizeof whole.moon_color) == 0 && std::memcmp(&whole.moon_color, &none.moon_color, sizeof whole.moon_color) == 0);
        if (!whole.gpu && gpu_tables) break;  // no GPU tables on this device: the CPU's ran
    }
    // a mirror lying on the ground shows the sky the picture shows: its light falls with the share
    {
        const rn::RenderSettings s = small(kSize, kSize, 3);
        double seen[2] = {0, 0};
        int at = 0;
        for (const float share : {1.0f, 0.25f}) {
            MoonNight night(rig, 0.0, 0.5f, -20.0f, kFov);
            lay(night, mirror);
            night.sky().moon_sky = share;
            std::vector<float> px;
            JAGE_CHECK(still(rig, night.w, s, px));
            if (px.empty()) return;
            // the picture's lower rows: the mirror away from the moon's own glint
            double sum = 0;
            for (std::uint32_t y = kSize * 3 / 4; y < kSize; ++y) for (std::uint32_t x = 0; x < kSize; ++x) sum += static_cast<double>(texel(px, kSize, x, y)[1]);
            seen[at++] = sum / (kSize * kSize / 4.0);
        }
        std::printf("a mirror on the ground under the full moon: %.5g, with a quarter of the moon in the sky %.5g (%.3f)\n", seen[0], seen[1], seen[1] / seen[0]);
        JAGE_CHECK(seen[0] > 0 && seen[1] / seen[0] < 0.5);
    }
}

// Acceptance (manual 38, "The moon apart from its light"): the disc takes a factor, a share of white, a size and a face while the
// moon's light stays to the bit; at EV100 -4 the full and the quarter moon peak at the asked half of white; no moon up, no frame changes.
JAGE_TEST(moon_disc, the_disc_takes_its_own_size_and_luminance_and_the_ground_keeps_the_moons_light) {
    Rig rig;
    if (!rig.open("weather-moon-disc-apart-test")) return;
    constexpr std::uint32_t kSize = 160;
    constexpr float kFov = 2.0f;
    const double pixel = 2.0 * std::tan(static_cast<double>(kFov) * kPi / 360.0) / kSize;
    const double radius = 0.53 * kPi / 360.0 / pixel;
    const rn::RenderSettings s = small(kSize, kSize, 3);
    struct Set { float disc = 1, white = 0, diameter = 0; std::uint64_t face = 0; };
    const auto shoot = [&](float phase, double hour, const Set& set, std::vector<float>& px, wk::Vec3* moon_color = nullptr, bool* face = nullptr) {
        MoonNight night(rig, hour, phase, wk::kKeepAngle, kFov);
        night.clear_stage();
        wk::Sky& sk = night.sky();
        sk.moon_disc = set.disc;
        sk.moon_disc_white = set.white;
        sk.moon_angular_diameter = set.diameter;
        sk.moon_face.id = set.face;
        if (!still(rig, night.w, s, px) || px.empty()) return false;
        if (moon_color != nullptr) *moon_color = wk::frame(night.w, 0, 1000, 0.0).moon_color;
        if (face != nullptr) *face = wk::render_stats(*rig.rnd).moon_face;
        return true;
    };
    std::vector<float> plain, named, tenth, dim, white, wide, quarter, faced;
    wk::Vec3 light_plain{}, light_dim{}, light_white{};
    JAGE_CHECK(shoot(0.5f, 0.0, Set{}, plain, &light_plain) && shoot(0.5f, 0.0, Set{1, 0, 0.53f}, named) && shoot(0.5f, 0.0, Set{0.01f}, tenth) && shoot(0.5f, 0.0, Set{0.001f}, dim, &light_dim) &&
               shoot(0.5f, 0.0, Set{1, 0.5f}, white, &light_white) && shoot(0.5f, 0.0, Set{0.001f, 0, 1.06f}, wide) && shoot(0.25f, 21.0, Set{1, 0.5f}, quarter));
    if (plain.empty() || named.empty() || tenth.empty() || dim.empty() || white.empty() || wide.empty() || quarter.empty()) return;
    const DiscLight p = disc_light(plain, kSize, radius), t = disc_light(tenth, kSize, radius), d = disc_light(dim, kSize, radius), wh = disc_light(white, kSize, radius, 0), wd = disc_light(wide, kSize, 2 * radius), q = disc_light(quarter, kSize, radius, 0);
    std::printf("the full moon at EV100 -4: the disc's peak %.0f times white as it comes; at a thousandth %.5f of its light and %.4f of a hundredth's; at half of white its middle %.3f and %.3f, the tenth and ninetieth of its values "
                "%.3f and %.3f, its peak %.3f; twice as wide %.2f times the diameter with %.4f of the light; the quarter at half of white: the tenth and ninetieth %.4f and %.4f, its peak %.3f\n", p.peak,
                d.flux / p.flux, d.flux / t.flux, wh.left, wh.right, wh.low, wh.high, wh.peak, wd.diameter / d.diameter, wd.flux / d.flux, q.low, q.high, q.peak);
    // the moon's own diameter named as the sun's is the picture of the default
    JAGE_CHECK(std::memcmp(plain.data(), named.data(), plain.size() * sizeof(float)) == 0);
    JAGE_CHECK(p.peak > 1000.0);
    JAGE_CHECK(t.flux > 0 && std::fabs(d.flux / t.flux / 0.1 - 1) < 0.03);
    // the brightest point and channel, the red one through the air, at half of white: the full disc's mean at 0.4, the maria stand out
    JAGE_CHECK(wh.peak > 0.4 && wh.peak < 0.51 && std::fabs(0.5 * (wh.left + wh.right) / 0.4 - 1) < 0.15 && wh.high - wh.low > 0.05);
    JAGE_CHECK(std::fabs(wd.diameter / d.diameter / 2.0 - 1) < 0.05 && std::fabs(wd.flux / d.flux - 1) < 0.05);
    // the quarter at the same value: its sunward limb at half of white, a lit part and a dark one
    JAGE_CHECK(q.peak > 0.3 && q.peak < 0.51 && q.high > 0.1 && q.low < 0.05 * q.high);
    // the light on the ground is the moon's own, to the bit
    JAGE_CHECK(light_plain.y > 0 && std::memcmp(&light_plain, &light_dim, sizeof light_plain) == 0 && std::memcmp(&light_plain, &light_white, sizeof light_plain) == 0);
    // a face: white on the left half of its disc, black on the right and outside it; white stands for the maria's 1.25
    constexpr std::uint32_t kFace = 64;
    constexpr std::uint64_t kFaceAsset = 0x600dface;
    const std::uint64_t tex = rig.rnd->create_texture("weather-test/moon-face", kFace, kFace, rn::TextureFormat::RGBA8, true);
    JAGE_CHECK(tex != 0);
    if (rn::RuntimeTexture* face_texture = rig.rnd->runtime_texture(tex)) {
        std::vector<rn::Color32> texels(std::size_t{kFace} * kFace);
        for (std::uint32_t y = 0; y < kFace; ++y)
            for (std::uint32_t x = 0; x < kFace; ++x) {
                const bool in = std::hypot(x + 0.5 - kFace / 2.0, y + 0.5 - kFace / 2.0) < kFace / 2.0 && x < kFace / 2;
                const std::uint8_t v = in ? 255 : 0;
                texels[std::size_t{y} * kFace + x] = rn::Color32{v, v, v, 255};
            }
        JAGE_CHECK(face_texture->set_pixels32(texels) && rig.rnd->apply_texture(tex));
    }
    rig.rnd->bind_asset_texture(kFaceAsset, rn::Renderer::texture_reference(tex));
    bool face_drawn = false;
    JAGE_CHECK(shoot(0.5f, 0.0, Set{0.001f, 0, 0, kFaceAsset}, faced, nullptr, &face_drawn));
    if (faced.empty()) return;
    const DiscLight fc = disc_light(faced, kSize, radius);
    std::printf("with a face white on one half: the halves %.4f and %.4f, %.3f of the light of the built-in maria\n", fc.left, fc.right, fc.flux / d.flux);
    JAGE_CHECK(face_drawn);
    JAGE_CHECK(std::min(fc.left, fc.right) < 0.1 * std::max(fc.left, fc.right) && fc.flux / d.flux > 0.5 && fc.flux / d.flux < 0.75);
    // the new moon at midnight and the full moon at noon stand under the horizon: every control leaves the stage's picture as it was
    for (const auto& [phase, hour] : {std::pair{0.0f, 0.0}, std::pair{0.5f, 12.0}}) {
        std::vector<float> before, after;
        for (const bool set : {false, true}) {
            e::World w;
            const wk::StageEntities st = wk::build_stage(*rig.rnd, w, hour, wk::WeatherPreset::Clear, wk::CloudTier::Layer);
            wk::Sky& sk = *w.get<wk::Sky>(st.sky);
            sk.moon_phase = phase;
            if (set) { sk.moon_sky = 0.25f; sk.moon_disc = 0.01f; sk.moon_disc_white = 0.5f; sk.moon_angular_diameter = 1.0f; }
            JAGE_CHECK(still(rig, w, small(160, 90, 3), set ? after : before));
            JAGE_CHECK(!wk::render_stats(*rig.rnd).table_ambient);
        }
        JAGE_CHECK(!before.empty() && before.size() == after.size() && std::memcmp(before.data(), after.data(), before.size() * sizeof(float)) == 0);
    }
    // the new moon by day stands beside the sun and lights no table: a share of it changes no bit
    {
        std::vector<float> before, after;
        for (const bool set : {false, true}) {
            e::World w;
            const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 12.0, wk::WeatherPreset::Clear, wk::CloudTier::Layer);
            wk::Sky& sk = *w.get<wk::Sky>(st.sky);
            sk.moon_phase = 0.0f;
            if (set) sk.moon_sky = 0.25f;
            JAGE_CHECK(still(rig, w, small(160, 90, 3), set ? after : before));
        }
        JAGE_CHECK(!before.empty() && before.size() == after.size() && std::memcmp(before.data(), after.data(), before.size() * sizeof(float)) == 0);
    }
}

// Acceptance (manual 38, "The moon apart from its light"): moon_disc_white is a share of the white of the EV the camera renders at;
// a metering camera's adapted EV, not the whole stop the tables hold: half a stop of compensation leaves the disc where it was.
JAGE_TEST(moon_disc, the_discs_white_follows_a_metering_cameras_own_exposure) {
    Rig rig;
    if (!rig.open("weather-moon-disc-auto-test")) return;
    constexpr std::uint32_t kSize = 320;
    constexpr float kFov = 8.0f;
    const double radius = 0.53 * kPi / 360.0 / (2.0 * std::tan(static_cast<double>(kFov) * kPi / 360.0) / kSize);
    const rn::RenderSettings s = small(kSize, kSize, 3);
    double mean[2] = {0, 0}, peak[2] = {0, 0}, ev[2] = {0, 0};
    for (int i = 0; i < 2; ++i) {
        MoonNight night(rig, 0.0, 0.5f, wk::kKeepAngle, kFov);
        night.clear_stage();
        night.sky().moon_disc_white = 0.5f;
        rn::Camera& cam = *night.w.get<rn::Camera>(night.st.camera);
        cam.exposure_mode = rn::ExposureMode::Auto;
        cam.exposure_compensation = i == 0 ? 0.0f : 0.5f;
        std::vector<float> px;
        JAGE_CHECK(still(rig, night.w, s, px));
        rig.rnd->reset_exposure();
        JAGE_CHECK(converged(rig, night.w, s, px));
        if (px.empty()) return;
        const DiscLight d = disc_light(px, kSize, radius, 0);
        mean[i] = 0.5 * (d.left + d.right);
        peak[i] = d.peak;
        ev[i] = static_cast<double>(rig.rnd->stats().exposure_ev100);
        JAGE_CHECK(rig.rnd->stats().exposure_auto);
        std::printf("compensation %.1f: EV100 %.3f, the full disc's mean %.4f of white and its peak %.4f (asked: a peak of 0.5, a mean of 0.4)\n", static_cast<double>(cam.exposure_compensation), ev[i], mean[i], peak[i]);
    }
    // the two exposures stand apart, and neither on the other's whole stop
    JAGE_CHECK(std::fabs(std::fabs(ev[0] - ev[1]) - 0.5) < 0.1);
    JAGE_CHECK(std::fabs(mean[0] / 0.4 - 1) < 0.08 && std::fabs(mean[1] / 0.4 - 1) < 0.08 && peak[0] < 0.52 && peak[1] < 0.52);
    JAGE_CHECK(std::fabs(mean[1] / mean[0] - 1) < 0.03);
}

// Acceptance (manual 38, "The moon apart from its light"): the bake draws no body, so a disc that changes its luminance, its white or
// its size every frame starts no bake and keeps the sky's key.
JAGE_TEST(moon_disc, a_disc_that_changes_each_frame_starts_no_bake) {
    Rig rig;
    if (!rig.open("weather-moon-disc-bake-test")) return;
    e::World w;
    const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 0.0, wk::WeatherPreset::Clear, wk::CloudTier::Layer);
    const rn::RenderSettings s = small(96, 54, 3);
    std::vector<float> px;
    for (int f = 0; f < 4; ++f) JAGE_CHECK(draw(rig, w, s, px));
    const std::uint64_t key = wk::render_stats(*rig.rnd).sky_key;
    std::uint32_t bakes = 0, keys = 0;
    for (int f = 0; f < 12; ++f) {
        wk::Sky& sk = *w.get<wk::Sky>(st.sky);
        sk.moon_disc = 0.9f - 0.05f * static_cast<float>(f);
        sk.moon_disc_white = f >= 4 ? 0.1f * static_cast<float>(f) : 0.0f;
        sk.moon_angular_diameter = f >= 8 ? 0.5f + 0.1f * static_cast<float>(f) : 0.0f;
        JAGE_CHECK(draw(rig, w, s, px));
        if (rig.rnd->stats().environment_baked) ++bakes;
        if (wk::render_stats(*rig.rnd).sky_key != key) ++keys;
    }
    std::printf("12 frames with a new moon_disc, moon_disc_white and diameter each: %u bakes, %u frames with another sky key\n", bakes, keys);
    JAGE_CHECK(key != 0 && bakes == 0 && keys == 0);
}

// Acceptance (manual 38, "The moon apart from its light"): a share set in a running night brings the CPU's second table with a
// fade like every other table's: the sky near the moon passes through values between the old and the new one.
JAGE_TEST(moon_disc, a_share_that_is_set_in_a_running_night_fades_in) {
    Rig rig;
    if (!rig.open("weather-moon-share-fade-test")) return;
    constexpr std::uint32_t kSize = 96, kStill = 60, kAfter = 180;
    MoonNight night(rig, 0.0, 0.5f, wk::kKeepAngle, 30.0f);
    std::vector<double> sky;
    std::vector<float> px;
    bool second_at_quarter = false;
    for (std::uint32_t f = 0; f < kStill + 2 * kAfter; ++f) {
        if (f == kStill) night.sky().moon_sky = 0.25f;
        if (f == kStill + kAfter) { second_at_quarter = wk::render_stats(*rig.rnd).table_ambient; night.sky().moon_sky = 1.0f; }
        rn::RenderSettings s = small(kSize, kSize, static_cast<float>(f) / 60.0f);
        s.environment_amortised = s.fixed_frames = true;
        s.sky_gpu_tables = false;
        if (!draw(rig, night.w, s, px) || px.empty()) return;
        // 10 degrees above the moon in the middle of the picture
        const auto row = static_cast<std::uint32_t>(kSize / 2.0 - std::tan(10.0 * kPi / 180.0) / std::tan(15.0 * kPi / 180.0) * kSize / 2.0);
        sky.push_back(static_cast<double>(texel(px, kSize, kSize / 2, row)[1]) / static_cast<double>(rig.rnd->frame_pre_exposure()));
    }
    const double before = sky[kStill - 1], after = sky[kStill + kAfter - 1], again = sky.back();
    const auto inside = [&](double v) { return v < before - 0.05 * (before - after) && v > after + 0.05 * (before - after); };
    std::uint32_t between = 0, first = 0, last = 0, back = 0, back_first = 0, back_last = 0;
    for (std::uint32_t f = kStill; f < kStill + kAfter; ++f) {
        if (!inside(sky[f])) continue;
        if (between++ == 0) first = f;
        last = f;
    }
    for (std::uint32_t f = kStill + kAfter; f < sky.size(); ++f) {
        if (!inside(sky[f])) continue;
        if (back++ == 0) back_first = f;
        back_last = f;
    }
    const bool second_at_end = wk::render_stats(*rig.rnd).table_ambient;
    std::printf("the sky 10 degrees from the moon: %.5g with the whole moon, %.5g with a quarter of it; %u frames between them (frames %u to %u after the share was set at %u), the second table %s\n",
                before, after, between, first, last, kStill, second_at_quarter ? "there" : "missing");
    std::printf("the share back at 1 at frame %u: %.5g at the end, %u frames between (frames %u to %u), the second table %s\n", kStill + kAfter, again, back, back_first, back_last, second_at_end ? "still there" : "gone");
    JAGE_CHECK(before > 0 && after < 0.6 * before && second_at_quarter && !wk::render_stats(*rig.rnd).gpu_tables);
    JAGE_CHECK(between >= 8);
    // the share back at 1: the second table leaves through a fade as well and the sky is the one of before
    JAGE_CHECK(back >= 8 && !second_at_end && std::fabs(again / before - 1) < 0.01);
}

// Acceptance (manual 38, "The night sky", order and switches): inside a moon of 10 degrees, dark side included, no pixel changes with
// the stars' brightness while the sky beside it does, at the tiers High and Low; a moon without light hides none.
JAGE_TEST(moon_disc, the_moon_hides_the_stars_behind_it) {
    Rig rig;
    if (!rig.open("weather-moon-hides-stars-test")) return;
    constexpr std::uint32_t kSize = 256;
    constexpr float kFov = 30.0f;
    const double radius = 10.0 * kPi / 360.0 / (2.0 * std::tan(static_cast<double>(kFov) * kPi / 360.0) / kSize);
    struct Case { rn::WaterWeatherTier tier; bool moonlight; const char* name; };
    const Case cases[] = {{rn::WaterWeatherTier::High, true, "the tier High"}, {rn::WaterWeatherTier::Low, true, "the tier Low"},
                          {rn::WaterWeatherTier::High, false, "the tier High, a moon without light"}, {rn::WaterWeatherTier::Low, false, "the tier Low, a moon without light"}};
    for (const Case& c : cases) {
        rn::RenderSettings s = small(kSize, kSize, 3);
        s.water_weather_tier = c.tier;
        std::vector<float> with, without;
        for (const bool stars : {true, false}) {
            MoonNight night(rig, 21.0, 0.25f, wk::kKeepAngle, kFov);
            night.clear_stage();
            wk::Sky& sk = night.sky();
            sk.night_sky = true;
            sk.milky_way = 0;
            sk.star_brightness = stars ? 1.0f : 0.0f;
            sk.moon_angular_diameter = 10.0f;
            if (!c.moonlight) sk.moon_illuminance = 0;
            JAGE_CHECK(still(rig, night.w, s, stars ? with : without));
        }
        if (with.empty() || without.empty()) return;
        std::size_t inside = 0, lit_inside = 0, beside = 0, lit_beside = 0;
        for (std::uint32_t y = 0; y < kSize; ++y)
            for (std::uint32_t x = 0; x < kSize; ++x) {
                const double r = std::hypot(x + 0.5 - kSize / 2.0, y + 0.5 - kSize / 2.0);
                const bool differs = std::memcmp(texel(with, kSize, x, y), texel(without, kSize, x, y), 3 * sizeof(float)) != 0;
                if (r < 0.88 * radius) { ++inside; lit_inside += differs ? 1 : 0; }
                if (r > 1.15 * radius) { ++beside; lit_beside += differs ? 1 : 0; }
            }
        std::printf("%s, a quarter moon of 10 degrees: the stars change %zu of %zu pixels inside the disc and %zu of %zu beside it\n", c.name, lit_inside, inside, lit_beside, beside);
        JAGE_CHECK(inside > 1000 && lit_beside > 20);
        if (c.moonlight) JAGE_CHECK(lit_inside == 0);
        else JAGE_CHECK(lit_inside > 0);
    }
}

// Acceptance (manual 38, "The moon apart from its light"): a disc of 10 degrees whose centre sets keeps the part of it that still
// stands over the horizon: 0.1 degrees under it the upper half shows as it did 0.1 degrees over it.
JAGE_TEST(moon_disc, a_large_disc_whose_centre_sets_keeps_its_upper_part) {
    Rig rig;
    if (!rig.open("weather-moon-sets-test")) return;
    constexpr std::uint32_t kSize = 160;
    constexpr float kFov = 30.0f;
    const rn::RenderSettings s = small(kSize, kSize, 0);
    // a gibbous moon sets about 03:36 with the sun far under the horizon: the hours its centre stands 0.1 degrees over and under it
    const auto hour_at = [](double degrees) {
        wk::Sky sky;
        sky.moon_phase = 0.4f;
        double lo = 25.0, hi = 29.0;
        for (int i = 0; i < 50; ++i) {
            const double mid = 0.5 * (lo + hi);
            (std::asin(static_cast<double>(wk::moon_direction(sky, std::fmod(mid, 24.0)).y)) * 180.0 / kPi > degrees ? lo : hi) = mid;
        }
        return std::fmod(lo, 24.0);
    };
    // through clear air, and through a fog layer, whose depth towards a body on the horizon has no end
    double clear = 0;
    for (const float fog : {0.0f, 0.0004f}) {
        double part[2] = {0, 0}, height[2] = {0, 0};
        for (int i = 0; i < 2; ++i) {
            const double hour = hour_at(i == 0 ? 0.1 : -0.1);
            MoonNight night(rig, hour, 0.4f, 0.0f, kFov);
            night.clear_stage();
            night.sky().moon_angular_diameter = 10.0f;
            // without the haze, whose own dimming between the two heights is a fifth
            wk::Weather& we = *night.w.get<wk::Weather>(night.st.weather);
            we.fog_density = 0;
            we.fog_layer_density = fog;
            we.fog_layer_height = 150;
            std::vector<float> px;
            JAGE_CHECK(still(rig, night.w, s, px));
            if (px.empty()) return;
            height[i] = std::asin(static_cast<double>(wk::moon_direction(night.sky(), hour).y)) * 180.0 / kPi;
            // the rows 1.1 to 3.4 degrees over the horizon: the disc's middle columns over the sky far beside it
            double disc = 0, beside = 0;
            for (std::uint32_t y = 62; y < 74; ++y) {
                for (std::uint32_t x = 75; x < 85; ++x) disc += static_cast<double>(texel(px, kSize, x, y)[1]);
                for (std::uint32_t x = 5; x < 15; ++x) beside += static_cast<double>(texel(px, kSize, x, y)[1]);
            }
            part[i] = (disc - beside) / 120.0;
        }
        if (fog == 0.0f) clear = part[0];
        std::printf("a moon of 10 degrees, fog layer %.4f: its centre %.3f degrees up, the part over the horizon %.5g; %.3f degrees up, %.5g (%.4f of the clear air's)\n",
                    static_cast<double>(fog), height[0], part[0], height[1], part[1], clear > 0 ? part[0] / clear : 0.0);
        JAGE_CHECK(std::fabs(height[0] - 0.1) < 0.02 && std::fabs(height[1] + 0.1) < 0.02);
        JAGE_CHECK(part[0] > 0 && part[1] > 0 && std::fabs(part[1] / part[0] - 1) < 0.15);
        // the fog layer leaves a part of the disc that a picture shows, not the nothing of a column along the horizon
        if (fog > 0.0f) JAGE_CHECK(part[0] > 0.002 * clear && part[0] < 0.5 * clear);
    }
}

// Acceptance (manual 38, "The moon apart from its light"): a reflection probe's capture holds the disc at the white of the frame's
// camera, not at the one its faces are stored at: moon_disc_white 0.5 at EV100 -4 leaves at most 0.0375 cd/m2 in the cube.
JAGE_TEST(moon_disc, a_probes_capture_holds_the_disc_at_the_frame_cameras_white) {
    Rig rig;
    if (!rig.open("weather-moon-disc-probe-test")) return;
    MoonNight night(rig, 0.0, 0.5f, wk::kKeepAngle, 30.0f);
    night.clear_stage();
    night.sky().moon_angular_diameter = 10.0f;
    night.sky().moon_disc_white = 0.5f;
    // none of the moon's light in the air in front of it: the brightest texel is the disc's
    night.sky().moon_sky = 0;
    night.w.destroy(night.st.light);  // a moon that lights the ground stays out of a probe
    const e::Entity probe = night.w.create<Transform, rn::ReflectionProbe>();
    night.w.get<Transform>(probe)->position = {0, 2, 0};
    rn::ReflectionProbe& pr = *night.w.get<rn::ReflectionProbe>(probe);
    pr.type = rn::ReflectionProbeType::Realtime;
    pr.resolution = 128;
    pr.far_clip = 60000;
    night.w.advance_tick();
    const rn::RenderSettings s = small(128, 128, 3);
    std::vector<float> px;
    JAGE_CHECK(still(rig, night.w, s, px));
    jage::assets::Image faces;
    std::string error;
    JAGE_CHECK(rig.rnd->capture_reflection_probe(night.w, s, probe.id(), faces, error));
    if (faces.pixels.size() != std::size_t{6} * 128 * 128 * 16) { std::printf("    probe capture: %s\n", error.c_str()); return; }
    // the faces hold scene units: a value times kReferenceLuminance is cd/m2
    std::vector<float> greens(std::size_t{6} * 128 * 128);
    for (std::size_t i = 0; i < greens.size(); ++i) std::memcpy(&greens[i], faces.pixels.data() + (i * 4 + 1) * sizeof(float), sizeof(float));
    const double peak = static_cast<double>(*std::max_element(greens.begin(), greens.end())) * rn::kReferenceLuminance;
    std::size_t disc = 0;
    for (const float g : greens) if (static_cast<double>(g) * rn::kReferenceLuminance > 0.5 * peak) ++disc;
    std::nth_element(greens.begin(), greens.begin() + static_cast<std::ptrdiff_t>(greens.size() / 2), greens.end());
    const double white = 1.2 * std::exp2(-4.0);
    std::printf("a probe's cube at EV100 -4 (white %.4f cd/m2), moon_disc_white 0.5: the brightest texel %.5g cd/m2 (asked: at most %.4f), %zu texels over half of it, the cube's median %.3g cd/m2\n",
                white, peak, 0.5 * white, disc, static_cast<double>(greens[greens.size() / 2]) * rn::kReferenceLuminance);
    // the disc is there (a full moon of 10 degrees covers 100 to 280 texels of a face of 128) and no brighter than asked
    JAGE_CHECK(disc > 30 && disc < 400);
    JAGE_CHECK(peak > 0.5 * 0.5 * white && peak <= 0.52 * white);
}

// Acceptance (manual 38, "The moon apart from its light"): an OnAwake probe captured in an Auto camera's first frame, before anything
// is metered, holds the disc at the white of the camera's own EV, not of the initial 15, and is renewed once at the metered EV.
JAGE_TEST(moon_disc, a_probe_captured_before_the_first_metering_holds_the_disc_at_the_cameras_own_ev) {
    Rig rig;
    if (!rig.open("weather-moon-disc-first-probe-test")) return;
    const rn::RenderSettings s = small(128, 128, 3);
    std::string error;
    std::vector<float> px;
    {
        // the pipelines, the probe's programs and the sky's tables, through a Fixed camera at another EV
        MoonNight warm(rig, 0.0, 0.5f, wk::kKeepAngle, 30.0f);
        const e::Entity probe = moon_probe(warm, rn::ReflectionProbeRefreshMode::EveryFrame);
        warm.w.get<rn::Camera>(warm.st.camera)->ev100 = 2;
        rn::ReflectionProbeReadback rb;
        JAGE_CHECK(frames_to_capture(rig, warm, probe, s, rb) != 0);
    }
    MoonNight night(rig, 0.0, 0.5f, wk::kKeepAngle, 30.0f);
    const e::Entity probe = moon_probe(night, rn::ReflectionProbeRefreshMode::OnAwake);
    rn::Camera& cam = *night.w.get<rn::Camera>(night.st.camera);
    cam.exposure_mode = rn::ExposureMode::Auto;
    cam.ev100 = -4;
    rn::ReflectionProbeReadback rb;
    const int frames = frames_to_capture(rig, night, probe, s, rb);
    if (frames == 0) { JAGE_CHECK(false); return; }
    const double peak = chain_peak(rb);
    const double white = 1.2 * std::exp2(-4.0);
    std::printf("an OnAwake probe of an Auto camera with ev100 -4 after a Fixed camera at 2: captured in frame %d (update %u, scale 1/%.0f), exposure EV100 %.3f, the chain's brightest texel %.5g cd/m2 (asked: at most %.4f)\n",
                frames, rb.update_count, 1.0 / static_cast<double>(rb.inverse_scale), static_cast<double>(rig.rnd->stats().exposure_ev100), peak, 0.5 * white);
    // the first frame: nothing is metered yet
    JAGE_CHECK(frames == 1 && rb.update_count == 1);
    JAGE_CHECK(peak > 0.5 * 0.5 * white && peak <= 0.52 * white);
    // the metering comes: the cube follows the EV the camera renders at once, and a night at rest draws it no further time
    const auto later = [&](int count, double& ev, std::uint32_t& updates) {
        for (int f = 0; f < count; ++f) JAGE_CHECK(rig.rnd->render_to_float(night.w, s, px, error));
        rn::ReflectionProbeReadback now;
        if (!rig.rnd->read_reflection_probe(probe.id(), now)) return 0.0;
        ev = static_cast<double>(rig.rnd->stats().exposure_ev100);
        updates = now.update_count;
        return chain_peak(now);
    };
    double ev_metered = 0, ev_rest = 0;
    std::uint32_t updates_metered = 0, updates_rest = 0;
    const double peak_metered = later(12, ev_metered, updates_metered), peak_rest = later(24, ev_rest, updates_rest);
    const double white_metered = 1.2 * std::exp2(ev_metered);
    std::printf("12 frames on: exposure EV100 %.3f (metered %s), white %.4f cd/m2, the brightest texel %.5g cd/m2 after %u updates; 24 more: EV100 %.3f, %.5g cd/m2, %u updates\n",
                ev_metered, rig.rnd->stats().exposure_auto ? "yes" : "no", white_metered, peak_metered, updates_metered, ev_rest, peak_rest, updates_rest);
    JAGE_CHECK(std::fabs(ev_metered + 4) >= 1 && std::fabs(ev_rest - ev_metered) < 0.25);
    JAGE_CHECK(peak_metered > 0.5 * 0.5 * white_metered && peak_metered <= 0.52 * white_metered);
    JAGE_CHECK(updates_metered == 2 && updates_rest == 2);
}

// Bug: the EV metered in one world stood for the first frame of the next, whose camera has the same id: a probe of the night was
// captured at the day's EV and stayed so.
JAGE_TEST(moon_disc, a_probe_of_a_new_world_does_not_take_the_ev_metered_in_the_last_one) {
    Rig rig;
    if (!rig.open("weather-moon-disc-next-world-test")) return;
    const rn::RenderSettings s = small(128, 128, 3);
    std::string error;
    std::vector<float> px;
    std::uint64_t day_camera = 0;
    {
        MoonNight day(rig, 12.0, 0.5f, wk::kKeepAngle, 30.0f);
        const e::Entity probe = moon_probe(day, rn::ReflectionProbeRefreshMode::EveryFrame);
        rn::Camera& cam = *day.w.get<rn::Camera>(day.st.camera);
        cam.exposure_mode = rn::ExposureMode::Auto;
        cam.ev100 = 4;
        day_camera = day.st.camera.id();
        rn::ReflectionProbeReadback rb;
        JAGE_CHECK(frames_to_capture(rig, day, probe, s, rb) != 0);
        for (int f = 0; f < 12; ++f) JAGE_CHECK(rig.rnd->render_to_float(day.w, s, px, error));
        std::printf("the day's camera with ev100 4 has metered EV100 %.3f\n", static_cast<double>(rig.rnd->stats().exposure_ev100));
        JAGE_CHECK(rig.rnd->stats().exposure_auto && rig.rnd->stats().exposure_ev100 > 8);
    }
    MoonNight night(rig, 0.0, 0.5f, wk::kKeepAngle, 30.0f);
    const e::Entity probe = moon_probe(night, rn::ReflectionProbeRefreshMode::OnAwake);
    JAGE_CHECK(night.st.camera.id() == day_camera);
    rn::Camera& cam = *night.w.get<rn::Camera>(night.st.camera);
    cam.exposure_mode = rn::ExposureMode::Auto;
    cam.ev100 = -4;
    rn::ReflectionProbeReadback rb;
    const int frames = frames_to_capture(rig, night, probe, s, rb);
    const double peak = chain_peak(rb), white = 1.2 * std::exp2(-4.0);
    std::printf("the night after it, camera ev100 -4: captured in frame %d, the brightest texel %.5g cd/m2 (asked: at most %.4f)\n", frames, peak, 0.5 * white);
    JAGE_CHECK(frames == 1 && peak > 0.5 * 0.5 * white && peak <= 0.52 * white);
}

// Acceptance (manual 15, "The sun and the moon in a probe"): the body whose light the scene has is not in a probe's picture as well, the
// one without a light is; the camera's sky holds the disc either way, in the tier of the sky's map too.
JAGE_TEST(moon_disc, a_probe_leaves_out_the_body_whose_light_the_scene_has) {
    Rig rig;
    if (!rig.open("weather-probe-body-test")) return;
    for (const rn::WaterWeatherTier tier : {rn::WaterWeatherTier::High, rn::WaterWeatherTier::Low})
        for (const double hour : {0.0, 12.0}) {
            rn::RenderSettings s = small(128, 128, 3);
            s.water_weather_tier = tier;
            double probe_peak[2] = {0, 0}, seen[2] = {0, 0}, beside[2] = {0, 0};
            for (const bool light : {false, true}) {
                MoonNight day(rig, hour, 0.5f, wk::kKeepAngle, 30.0f);
                const e::Entity probe = moon_probe(day, rn::ReflectionProbeRefreshMode::OnAwake, light);
                day.sky().sun_angular_diameter = 10.0f;
                if (hour > 0) day.sky().exposure_ev100 = 15;
                const wk::Vec3 body = hour > 0 ? wk::sun_direction(day.sky(), hour) : wk::moon_direction(day.sky(), hour);
                constexpr float kDegrees = 57.2957795f;
                day.w.get<Transform>(day.st.camera)->rotation = rn::quat_from_euler_degrees(std::asin(body.y) * kDegrees, std::atan2(-body.x, -body.z) * kDegrees, 0);
                std::vector<float> px;
                std::string error;
                rn::ReflectionProbeReadback rb;
                JAGE_CHECK(frames_to_capture(rig, day, probe, s, rb) != 0);
                JAGE_CHECK(rig.rnd->render_to_float(day.w, s, px, error));
                if (px.empty()) return;
                probe_peak[light] = chain_peak(rb);
                seen[light] = static_cast<double>(texel(px, 128, 64, 64)[1]);
                beside[light] = static_cast<double>(texel(px, 128, 110, 64)[1]);
            }
            std::printf("%s, %.0f:00: the probe's brightest texel %.5g cd/m2 without a light, %.5g with it; the camera's disc %.5g and %.5g, the sky beside it %.5g and %.5g\n",
                        tier == rn::WaterWeatherTier::Low ? "low" : "high", hour, probe_peak[0], probe_peak[1], seen[0], seen[1], beside[0], beside[1]);
            JAGE_CHECK(probe_peak[0] > 0 && probe_peak[1] < 0.25 * probe_peak[0]);
            JAGE_CHECK(seen[0] > 4 * beside[0] && seen[1] > 4 * beside[1] && std::fabs(seen[1] / seen[0] - 1) < 0.01);
        }
}

// Acceptance (manual 38, "The stars"): at a moonless midnight the stars' light in a cone of 15 degrees is the CPU field's through the
// air; none shows through an overcast or below the horizon; the twinkle is the same bits for one moment and moves the next 60th.
JAGE_TEST(night_stars, the_stars_are_the_catalogues_through_the_air_and_never_through_clouds_or_ground) {
    Rig rig;
    if (!rig.open("weather-night-stars-test")) return;
    constexpr std::uint32_t kSize = 384;
    constexpr float kFov = 40.0f, kEv = -4.0f;
    constexpr double kCone = 15.0 * kPi / 180.0;
    const double half = std::tan(static_cast<double>(kFov) * kPi / 360.0), step = 2.0 * half / kSize;
    float milky = 0, fog_layer = 0;
    rn::WaterWeatherTier tier = rn::WaterWeatherTier::Auto;
    bool profile_night = true, sky_night = true;
    float height = 2;
    const auto render = [&](float pitch, float stars, float coverage, double seconds, std::vector<float>& px) {
        e::World w;
        const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 0.0, wk::WeatherPreset::Clear, wk::CloudTier::Layer);
        std::vector<e::Entity> drop;
        {
            e::Query q(w, e::QueryDesc{{e::type_id<rn::MeshRenderer>()}, {}, {}, {}, false});
            for (e::ChunkView& v : q.chunks()) for (std::uint32_t i = 0; i < v.count; ++i) drop.push_back(v.entities()[i]);
        }
        for (const e::Entity x : drop) w.destroy(x);
        wk::Sky& sky = *w.get<wk::Sky>(st.sky);
        sky.moon_phase = 0;
        sky.milky_way = milky;
        sky.star_brightness = stars;
        sky.exposure_ev100 = kEv;
        sky.night_sky = sky_night;
        wk::Weather& we = *w.get<wk::Weather>(st.weather);
        we.preset = wk::WeatherPreset::Custom;
        we.cloud_coverage = coverage;
        we.cloud_density = 1;
        we.cirrus = 0;
        we.fog_density = 0;
        we.fog_layer_density = fog_layer;
        we.fog_layer_height = 150;
        const float p = pitch * static_cast<float>(kPi) / 180.0f;
        w.get<Transform>(st.camera)->position = {0, height, 0};
        w.get<Transform>(st.camera)->rotation = look_along({0, std::sin(p), -std::cos(p)});
        rn::Camera& cam = *w.get<rn::Camera>(st.camera);
        cam.fov = kFov;
        cam.far_plane = 60000;
        rn::RenderSettings s = small(kSize, kSize, static_cast<float>(seconds));
        s.water_weather_tier = tier;
        s.sky_night = profile_night;
        return still(rig, w, s, px) && !px.empty();
    };
    // the stars' light in the cone ahead, in display irradiance: what `on` has over `off`
    const auto cone_light = [&](const std::vector<float>& on, const std::vector<float>& off) {
        double sum = 0;
        for (std::uint32_t y = 0; y < kSize; ++y) {
            for (std::uint32_t x = 0; x < kSize; ++x) {
                double omega = 0;
                const double u = ((x + 0.5) / kSize * 2.0 - 1.0) * half, v = (1.0 - (y + 0.5) / kSize * 2.0) * half, pr = 60.0 * kPi / 180.0;
                omega = step * step / std::pow(1.0 + u * u + v * v, 1.5);
                const double l = std::sqrt(1.0 + u * u + v * v);
                const double dy = (v * std::cos(pr) + std::sin(pr)) / l, dz = (v * std::sin(pr) - std::cos(pr)) / l;
                const double c = (dy * std::sin(pr) - dz * std::cos(pr));
                if (std::acos(std::clamp(c, -1.0, 1.0)) > kCone) continue;
                sum += static_cast<double>(luminance(texel(on, kSize, x, y)) - luminance(texel(off, kSize, x, y))) * omega / kPi;
            }
        }
        return sum;
    };
    // a pixel's direction and solid angle for a camera pitched up about +x
    const auto pixel_dir = [&](float pitch, std::uint32_t x, std::uint32_t y, double& omega) {
        const double u = ((x + 0.5) / kSize * 2.0 - 1.0) * half, v = (1.0 - (y + 0.5) / kSize * 2.0) * half, p = static_cast<double>(pitch) * kPi / 180.0;
        omega = step * step / std::pow(1.0 + u * u + v * v, 1.5);
        const double l = std::sqrt(1.0 + u * u + v * v);
        return wk::Vec3{static_cast<float>(u / l), static_cast<float>((v * std::cos(p) + std::sin(p)) / l), static_cast<float>((v * std::sin(p) - std::cos(p)) / l)};
    };
    constexpr float kUp = 60.0f;
    const wk::Vec3 ahead{0, std::sin(kUp * static_cast<float>(kPi) / 180.0f), -std::cos(kUp * static_cast<float>(kPi) / 180.0f)};
    const auto angle = [](wk::Vec3 a, wk::Vec3 b) { return std::acos(std::clamp(static_cast<double>(a.x * b.x + a.y * b.y + a.z * b.z), -1.0, 1.0)); };
    std::vector<float> lit, dark, again, later, cloudy, cloudy_dark, down, down_dark;
    if (!render(kUp, 1, 0, 3.0, lit) || !render(kUp, 0, 0, 3.0, dark) || !render(kUp, 1, 0, 3.0, again) || !render(kUp, 1, 0, 3.0 + 1.0 / 60.0, later)) { JAGE_CHECK(false); return; }
    if (!render(kUp, 1, 1, 3.0, cloudy) || !render(kUp, 0, 1, 3.0, cloudy_dark) || !render(-10, 1, 0, 3.0, down) || !render(-10, 0, 0, 3.0, down_dark)) { JAGE_CHECK(false); return; }
    double gpu = 0, overcast = 0;
    std::uint32_t same = 0, moved = 0;
    for (std::uint32_t y = 0; y < kSize; ++y) {
        for (std::uint32_t x = 0; x < kSize; ++x) {
            double omega = 0;
            const wk::Vec3 d = pixel_dir(kUp, x, y, omega);
            if (angle(d, ahead) > kCone) continue;
            gpu += static_cast<double>(luminance(texel(lit, kSize, x, y)) - luminance(texel(dark, kSize, x, y))) * omega / kPi;
            overcast += static_cast<double>(luminance(texel(cloudy, kSize, x, y)) - luminance(texel(cloudy_dark, kSize, x, y))) * omega / kPi;
        }
    }
    for (std::size_t i = 0; i < lit.size(); ++i) { same += lit[i] == again[i] ? 1u : 0u; moved += lit[i] != later[i] ? 1u : 0u; }
    // below the horizon: not one pixel brighter for the stars
    double below = 0;
    std::uint32_t below_n = 0;
    for (std::uint32_t y = 0; y < kSize; ++y) {
        for (std::uint32_t x = 0; x < kSize; ++x) {
            double omega = 0;
            if (pixel_dir(-10, x, y, omega).y > -0.005f) continue;
            below = std::max(below, std::fabs(static_cast<double>(luminance(texel(down, kSize, x, y)) - luminance(texel(down_dark, kSize, x, y)))));
            ++below_n;
        }
    }
    // the CPU field in the same cone, turned by the hour angle into the world, through the air by Schaefer's airmass
    e::World w;
    const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 0.0, wk::WeatherPreset::Clear, wk::CloudTier::Layer);
    const wk::Sky& sky = *w.get_read<wk::Sky>(st.sky);
    const double hours = wk::hours_at(sky, 3000, 1000), a = std::fmod(hours * 15.0, 360.0) * kPi / 180.0;
    const double pk = static_cast<double>(sky.sun_peak_elevation) * kPi / 180.0, az = static_cast<double>(sky.sun_azimuth) * kPi / 180.0;
    const double ax = std::sin(pk) * std::sin(az), ay = std::cos(pk), azz = std::sin(pk) * std::cos(az);
    wk::ResolvedWeather clear;
    const auto tables = wk::cached_tables(wk::atmosphere_of(sky, clear));
    const double zenith_t = static_cast<double>(wk::transmittance_towards(*tables, 2, {0, 1, 0}).y);
    const double display = static_cast<double>(wk::display_scale(kEv));
    double cpu = 0;
    std::uint32_t in_cone = 0;
    for (const wk::Star& s : wk::star_field()) {
        const double dx = static_cast<double>(s.direction.x), dy = static_cast<double>(s.direction.y), dz = static_cast<double>(s.direction.z), c = std::cos(a), sn = std::sin(a), k = ax * dx + ay * dy + azz * dz;
        const wk::Vec3 d{static_cast<float>(dx * c + (ay * dz - azz * dy) * sn + ax * k * (1 - c)), static_cast<float>(dy * c + (azz * dx - ax * dz) * sn + ay * k * (1 - c)),
                         static_cast<float>(dz * c + (ax * dy - ay * dx) * sn + azz * k * (1 - c))};
        if (angle(d, ahead) > kCone) continue;
        const double cz = std::max(0.0, static_cast<double>(d.y)), airmass = 1.0 / (cz + 0.025 * std::exp(-11.0 * cz));
        cpu += 2.538e-6 * std::pow(10.0, -0.4 * static_cast<double>(s.magnitude)) * std::pow(zenith_t, airmass) * display;
        ++in_cone;
    }
    // a star by an edge of its cube face reaches over it: a 90 degree view across the +y and -z faces' edge, the far face's pixels within
    // 3 sigma of each star there carrying a share of its light
    constexpr std::uint32_t kWide = 512;
    const double wide_half = 1.0, wide_step = 2.0 * wide_half / kWide, sigma = 0.6 * wide_step, pr = 45.0 * kPi / 180.0;
    const auto render_wide = [&](float stars, std::vector<float>& px) {
        e::World w;
        const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 0.0, wk::WeatherPreset::Clear, wk::CloudTier::Layer);
        std::vector<e::Entity> drop;
        {
            e::Query q(w, e::QueryDesc{{e::type_id<rn::MeshRenderer>()}, {}, {}, {}, false});
            for (e::ChunkView& v : q.chunks()) for (std::uint32_t i = 0; i < v.count; ++i) drop.push_back(v.entities()[i]);
        }
        for (const e::Entity x : drop) w.destroy(x);
        wk::Sky& sk = *w.get<wk::Sky>(st.sky);
        sk.moon_phase = 0;
        sk.milky_way = 0;
        sk.star_brightness = stars;
        sk.exposure_ev100 = kEv;
        wk::Weather& we = *w.get<wk::Weather>(st.weather);
        we.preset = wk::WeatherPreset::Custom;
        we.cloud_coverage = 0;
        we.cirrus = 0;
        we.fog_density = 0;
        w.get<Transform>(st.camera)->position = {0, 2, 0};
        w.get<Transform>(st.camera)->rotation = look_along({0, static_cast<float>(std::sin(pr)), static_cast<float>(-std::cos(pr))});
        rn::Camera& cam = *w.get<rn::Camera>(st.camera);
        cam.fov = 90;
        cam.far_plane = 60000;
        return still(rig, w, small(kWide, kWide, 3), px) && !px.empty();
    };
    const auto wide_dir = [&](std::uint32_t x, std::uint32_t y) {
        const double u = ((x + 0.5) / kWide * 2.0 - 1.0) * wide_half, v = (1.0 - (y + 0.5) / kWide * 2.0) * wide_half, l = std::sqrt(1.0 + u * u + v * v);
        return wk::Vec3{static_cast<float>(u / l), static_cast<float>((v * std::cos(pr) + std::sin(pr)) / l), static_cast<float>((v * std::sin(pr) - std::cos(pr)) / l)};
    };
    const auto turn = [&](wk::Vec3 v, double angle_rad) {
        const double vx = static_cast<double>(v.x), vy = static_cast<double>(v.y), vz = static_cast<double>(v.z), c = std::cos(angle_rad), sn = std::sin(angle_rad), k = ax * vx + ay * vy + azz * vz;
        return wk::Vec3{static_cast<float>(vx * c + (ay * vz - azz * vy) * sn + ax * k * (1 - c)), static_cast<float>(vy * c + (azz * vx - ax * vz) * sn + ay * k * (1 - c)),
                        static_cast<float>(vz * c + (ax * vy - ay * vx) * sn + azz * k * (1 - c))};
    };
    const auto face_of = [](wk::Vec3 v) { const float x = std::fabs(v.x), y = std::fabs(v.y), z = std::fabs(v.z); return x >= y && x >= z ? (v.x > 0 ? 0 : 1) : y >= z ? (v.y > 0 ? 2 : 3) : (v.z > 0 ? 4 : 5); };
    std::vector<float> wide_lit, wide_dark;
    JAGE_CHECK(render_wide(1, wide_lit) && render_wide(0, wide_dark));
    double far_light = 0, near_light = 0;
    std::uint32_t seam_stars = 0;
    for (const wk::Star& s : wk::star_field()) {
        const float x = std::fabs(s.direction.x), y = std::fabs(s.direction.y), z = std::fabs(s.direction.z);
        const float m0 = std::max({x, y, z}), m1 = x + y + z - m0 - std::min({x, y, z});
        if (m1 / m0 < 1.0f - 0.65f / 90.0f) continue;
        const wk::Vec3 d = turn(s.direction, a);
        const double zc = static_cast<double>(d.y) * std::sin(pr) - static_cast<double>(d.z) * std::cos(pr);
        if (zc <= 0) continue;
        const double u = static_cast<double>(d.x) / zc, v = (static_cast<double>(d.y) * std::cos(pr) + static_cast<double>(d.z) * std::sin(pr)) / zc;
        const int px0 = static_cast<int>((u / wide_half + 1.0) * 0.5 * kWide), py0 = static_cast<int>((1.0 - v / wide_half) * 0.5 * kWide);
        if (px0 < 8 || py0 < 8 || px0 >= static_cast<int>(kWide) - 8 || py0 >= static_cast<int>(kWide) - 8 || d.y < 0.1f) continue;
        ++seam_stars;
        const int own_face = face_of(s.direction);
        for (int py = py0 - 6; py <= py0 + 6; ++py) {
            for (int px = px0 - 6; px <= px0 + 6; ++px) {
                const wk::Vec3 pd = wide_dir(static_cast<std::uint32_t>(px), static_cast<std::uint32_t>(py));
                if (angle(pd, d) > 3.0 * sigma) continue;
                const double l = static_cast<double>(luminance(texel(wide_lit, kWide, static_cast<std::uint32_t>(px), static_cast<std::uint32_t>(py))) - luminance(texel(wide_dark, kWide, static_cast<std::uint32_t>(px), static_cast<std::uint32_t>(py))));
                (face_of(turn(pd, -a)) == own_face ? near_light : far_light) += l;
            }
        }
    }
    std::printf("stars within 0.65 of a cell of a cube-face edge in a 90 degree view: %u, their light over the edge %.4g against %.4g on their own face (%.4f)\n", seam_stars, far_light, near_light,
                near_light > 0 ? far_light / near_light : 0.0);
    JAGE_CHECK(seam_stars > 0 && far_light > 0.02 * near_light);
    // the Milky Way's texture: made once for the stars' axis on the CPU
    milky = 1;
    std::vector<float> with_band;
    JAGE_CHECK(render(kUp, 1, 0, 3.0, with_band));
    const double band_ms = wk::render_stats(*rig.rnd).milky_way_ms;
    std::printf("the Milky Way's texture %.1f ms on the CPU\n", band_ms);
    JAGE_CHECK(band_ms > 0 && wk::render_stats(*rig.rnd).milky_way_bytes == 512u * 512u);
    double band_light = 0;
    for (std::size_t i = 0; i < lit.size(); i += 4) band_light = std::max(band_light, static_cast<double>(with_band[i + 1] - lit[i + 1]));
    std::printf("the Milky Way adds up to %.4g in display units ahead\n", band_light);
    JAGE_CHECK(band_light > 0);
    std::printf("stars in the cone: %u; their light %.4g on the gpu against %.4g on the cpu (%.2f%%); under an overcast %.4g (%.4f of it); below the horizon %u pixels, the largest difference %.3g; one moment %zu of %zu values the same, the next 60th %u differ\n",
                in_cone, gpu, cpu, (gpu / cpu - 1) * 100.0, overcast, overcast / gpu, below_n, below, static_cast<std::size_t>(same), lit.size(), moved);
    JAGE_CHECK(in_cone > 50 && std::fabs(gpu / cpu - 1) < 0.1);
    JAGE_CHECK(overcast / gpu < 0.02);
    JAGE_CHECK(below_n > 1000 && below == 0);
    // every 60 Hz frame its own twinkle
    std::vector<float> f1, f2, f3;
    // the twinkle's index each 60th (the disc's w), counted apart from the rest of the picture's motion
    const auto twinkle = [&]() { const auto it = rig.rnd->frame_override().skybox.colors.find("_SunDisc"); return it == rig.rnd->frame_override().skybox.colors.end() ? -1.0f : it->second[3]; };
    JAGE_CHECK(render(kUp, 1, 0, 3.0 + 1.0 / 60.0, f1));
    const float t1 = twinkle();
    JAGE_CHECK(render(kUp, 1, 0, 3.0 + 2.0 / 60.0, f2));
    const float t2 = twinkle();
    JAGE_CHECK(render(kUp, 1, 0, 3.0 + 3.0 / 60.0, f3));
    const float t3 = twinkle();
    std::printf("twinkle index at 3 s plus 1, 2 and 3 60ths: %.0f %.0f %.0f\n", static_cast<double>(t1), static_cast<double>(t2), static_cast<double>(t3));
    JAGE_CHECK(t2 == t1 + 1 && t3 == t2 + 1);
    const auto differ = [](const std::vector<float>& a, const std::vector<float>& b) { std::uint32_t n = 0; for (std::size_t i = 0; i < a.size(); ++i) n += a[i] != b[i] ? 1u : 0u; return n; };
    const std::uint32_t d12 = differ(later, f2), d23 = differ(f2, f3);
    // a fog layer under an opaque cloud layer: still no star
    fog_layer = 0.0039f;
    std::vector<float> fog_clear, fog_clear_dark, fog_cloudy, fog_cloudy_dark;
    JAGE_CHECK(render(kUp, 1, 0, 3.0, fog_clear) && render(kUp, 0, 0, 3.0, fog_clear_dark) && render(kUp, 1, 1, 3.0, fog_cloudy) && render(kUp, 0, 1, 3.0, fog_cloudy_dark));
    fog_layer = 0;
    const double through_fog = cone_light(fog_clear, fog_clear_dark), fog_overcast = cone_light(fog_cloudy, fog_cloudy_dark);
    // the low tier draws the stars through its sky map, and no Milky Way texture lives there
    tier = rn::WaterWeatherTier::Low;
    std::vector<float> low, low_dark, low_up;
    JAGE_CHECK(render(kUp, 1, 0, 3.0, low) && render(kUp, 0, 0, 3.0, low_dark));
    const double low_light = cone_light(low, low_dark);
    std::vector<float> low_fog, low_fog_dark;
    fog_layer = 0.0039f;
    JAGE_CHECK(render(kUp, 1, 1, 3.0, low_fog) && render(kUp, 0, 1, 3.0, low_fog_dark));
    fog_layer = 0;
    const double low_overcast = cone_light(low_fog, low_fog_dark);
    milky = 1;
    JAGE_CHECK(render(kUp, 1, 0, 3.0, low));
    const std::uint32_t low_band_bytes = wk::render_stats(*rig.rnd).milky_way_bytes;
    // a camera rising within the table's step bakes no new sky map
    height = 120;
    JAGE_CHECK(render(kUp, 1, 0, 3.0, low_up));
    const bool rebaked = rig.rnd->stats().sky_map_baked;
    height = 2;
    milky = 0;
    tier = rn::WaterWeatherTier::Auto;
    // the profile's switch is the Sky's: no stars, no Milky Way, no airglow
    std::vector<float> profile_off, sky_off;
    profile_night = false;
    JAGE_CHECK(render(kUp, 1, 0, 3.0, profile_off));
    profile_night = true;
    sky_night = false;
    JAGE_CHECK(render(kUp, 1, 0, 3.0, sky_off));
    sky_night = true;
    std::printf("twinkle: the 2nd and 3rd 60th %u values differ, the 3rd and 4th %u; a fog layer: stars %.4g, under the opaque layer %.4g (%.4f); low tier stars %.4g (%.2f of the cpu's), its Milky Way texture %u bytes, a camera 118 m up rebakes the sky map %d; the profile's switch against the Sky's: %u values differ\n",
                d12, d23, through_fog, fog_overcast, fog_overcast / through_fog, low_light, low_light / cpu, low_band_bytes, rebaked ? 1 : 0, differ(profile_off, sky_off));
    JAGE_CHECK(d12 > 1000 && d23 > 1000);
    std::printf("under the opaque layer and the fog at Low: stars %.4g\n", low_overcast);
    JAGE_CHECK(through_fog > 0.3 * gpu && fog_overcast < 0.02 * through_fog && low_overcast < 0.02 * through_fog);
    JAGE_CHECK(std::fabs(low_light / cpu - 1) < 0.1);
    JAGE_CHECK(low_band_bytes == 0 && !rebaked);
    JAGE_CHECK(differ(profile_off, sky_off) == 0);
    JAGE_CHECK(same == lit.size() && moved > 0);
}

JAGE_TEST(capture, sky_and_capture_refuse_malformed_numbers_and_name_the_option) {
    const std::string self = jage::platform::executable_path();
    const jage::test::TempDir dir("weather-bad-number", false);
    const auto refused = [&](std::string_view sub, std::string_view key, std::string_view value) {
        jage::platform::ProcessResult result;
        std::vector<std::string_view> args{"weather", sub};
        if (sub == "capture") args.insert(args.end(), {"--out", dir.path(), "--motion"});
        args.push_back(key);
        args.push_back(value);
        return jage::test::run_process(self, args, result, 2) && result.stdout_text.find(key) != std::string::npos;
    };
    JAGE_CHECK(refused("cycle", "--hours", "0.001h"));
    JAGE_CHECK(refused("resolve", "--seconds", "2x"));
    JAGE_CHECK(refused("resolve", "--at", "1e25"));
    JAGE_CHECK(refused("zones", "--zones", "4.5"));
    JAGE_CHECK(refused("sky", "--moon-phase", "abc"));
    JAGE_CHECK(refused("sky", "--aerosol-tint", "1,1,1junk"));
    JAGE_CHECK(refused("capture", "--camera-height", "2,x"));
    JAGE_CHECK(refused("capture", "--camera-height", "2,600x"));
    JAGE_CHECK(refused("capture", "--width", "32.5"));
    JAGE_CHECK(refused("capture", "--seconds", "1e999"));
    JAGE_CHECK(refused("capture", "--hours", "noon,"));
    JAGE_CHECK(!jage::platform::exists(dir.path()));
}

// Acceptance (manual 38, "Captures"): every view of a capture writes its own file: the stage camera at several heights, fractional
// heights among them, never overwrites an earlier image, and a capture that names a height or a switch twice is refused before it renders.
JAGE_TEST(capture, every_height_writes_its_own_image) {
    if (!jage::test::create_native_device("weather-capture-names-test")) return;
    wk::CaptureOptions o;
    o.width = 64;
    o.height = 36;
    o.seconds = 1;
    o.timing_frames = 1;
    o.times = {{"noon", 12}};
    o.weathers = {wk::CaptureWeather::Clear};
    o.camera_heights = {2, 600, 600.1f, 600.4f};
    const jage::test::TempDir out_dir("weather-capture-names", false);
    o.out_dir = out_dir.path();
    std::vector<wk::CaptureShot> shots;
    std::string error;
    JAGE_CHECK(wk::capture_sky(o, shots, error));
    std::vector<std::string> paths;
    for (const wk::CaptureShot& s : shots) { paths.push_back(s.path); std::printf("%s\n", s.path.c_str()); }
    std::vector<std::string> unique = paths;
    std::sort(unique.begin(), unique.end());
    unique.erase(std::unique(unique.begin(), unique.end()), unique.end());
    JAGE_CHECK(shots.size() == 4 && unique.size() == 4);
    std::vector<std::uint8_t> ground, high;
    JAGE_CHECK(shots.size() == 4 && jage::platform::read_file(shots[0].path, ground) && jage::platform::read_file(shots[1].path, high) && ground != high);
    // one height twice: refused before anything is overwritten
    o.camera_heights = {600, 600};
    shots.clear();
    error.clear();
    JAGE_CHECK(!wk::capture_sky(o, shots, error) && error.find("name") != std::string::npos);
    std::printf("twice: %s\n", error.c_str());
    // a switched-off mechanism twice: refused before the first shot renders
    o.camera_heights = {2};
    o.off = {wk::CaptureOff::Fog, wk::CaptureOff::Fog};
    shots.clear();
    error.clear();
    JAGE_CHECK(!wk::capture_sky(o, shots, error) && shots.empty() && error.find("--off fog") != std::string::npos);
    std::printf("off twice: %s\n", error.c_str());
    (void)jage::platform::remove_directory(o.out_dir);
}

// The renderer keys cloud_march_divisor and cloud_march_steps (the most steps a ray takes): the tier's values when 0, the same pixels when set to
// them, and their own otherwise
JAGE_TEST(cloud_tiers, the_march_keys_override_the_tiers_resolution_and_steps) {
    std::vector<std::string> issues;
    rn::RenderSettings parsed;
    jage::core::json::Value keys;
    jage::core::json::ParseError perr;
    JAGE_CHECK(jage::core::json::parse(R"({ "cloud_march_divisor": 8, "cloud_march_steps": 24 })", keys, perr));
    rn::render_settings_from_json(keys, parsed, issues);
    JAGE_CHECK(issues.empty() && parsed.cloud_march_divisor == 8 && parsed.cloud_march_steps == 24);
    JAGE_CHECK(jage::core::json::parse(R"({ "cloud_march_divisor": 3, "cloud_march_steps": 7 })", keys, perr));
    rn::render_settings_from_json(keys, parsed, issues);
    JAGE_CHECK(issues.size() == 2 && parsed.cloud_march_divisor == 8 && parsed.cloud_march_steps == 24);
    Rig rig;
    if (!rig.open("weather-cloud-march-keys-test")) return;
    rn::RenderSettings s = small(256, 144, 40);
    s.water_weather_tier = rn::WaterWeatherTier::Medium;
    const auto frame = [&](std::uint32_t divisor, std::uint32_t steps, std::vector<float>& px) {
        e::World w;
        (void)wk::build_stage(*rig.rnd, w, 10, wk::WeatherPreset::Overcast, wk::CloudTier::Volumetric);
        rn::RenderSettings k = s;
        k.cloud_march_divisor = divisor;
        k.cloud_march_steps = steps;
        return converged(rig, w, k, px);
    };
    // Medium's own march: quarter resolution, at most 96 steps a ray (manual 38, "The march")
    std::vector<float> tier, same, eighth, fewer;
    JAGE_CHECK(frame(0, 0, tier) && wk::render_stats(*rig.rnd).cloud_span == 4 && wk::render_stats(*rig.rnd).cloud_steps == 96);
    JAGE_CHECK(frame(4, 96, same) && wk::render_stats(*rig.rnd).cloud_span == 4);
    JAGE_CHECK(!tier.empty() && tier == same);
    JAGE_CHECK(frame(8, 0, eighth) && wk::render_stats(*rig.rnd).cloud_span == 8);
    JAGE_CHECK(frame(0, 24, fewer) && wk::render_stats(*rig.rnd).cloud_span == 4 && wk::render_stats(*rig.rnd).cloud_steps == 24);
    const double eighth_differ = changed_share(eighth, tier, s.width, 0, s.height / 3, 0.1f), fewer_differ = changed_share(fewer, tier, s.width, 0, s.height / 3, 0.1f);
    std::printf("sky rows differing by more than 10 percent from the tier's march: divisor 8 %.1f%%, 24 steps %.1f%%\n", eighth_differ * 100.0, fewer_differ * 100.0);
    JAGE_CHECK(eighth != tier && fewer != tier && eighth_differ < 0.5 && fewer_differ < 0.5);
}

// Acceptance (manual 38, "The march"): the march by groups of rays covers every texel once, and with the pixels its empty groups let end early
// the clouds are those of the drawn march, at rest and while the view turns under moving clouds from the first frame on
JAGE_TEST(cloud_history, the_march_by_groups_gives_the_clouds_of_the_drawn_one) {
    struct View { Rig rig; e::World w; wk::StageEntities st; std::vector<float> px; };
    for (const rn::WaterWeatherTier tier : {rn::WaterWeatherTier::High, rn::WaterWeatherTier::Medium}) {
        View views[2];  // by groups, and drawn
        rn::RenderSettings s = small(244, 140, 3);  // the last group of a row and of a column stands over the edge
        s.water_weather_tier = tier;
        const auto turn = [&](View& v, float yaw) { (void)wk::place_camera(v.w, v.st, nullptr, wk::CaptureCamera::Stage, 25.0f, yaw, 40.0f); };
        for (View& v : views) {
            if (!v.rig.open("weather-cloud-march-groups-test")) return;
            wk::set_cloud_whole_form(*v.rig.rnd, true);
            wk::set_cloud_march_groups(*v.rig.rnd, &v == &views[0]);
            v.st = cloud_stage(v.rig, v.w, wk::CaptureWeather::Scattered, 40.0f, 25.0f);
            wk::Weather& we = *v.w.get<wk::Weather>(v.st.weather);
            wk::make_custom(we);
            we.cloud_tier = wk::CloudTier::Volumetric;
            we.cloud_coverage = 0.3f;
            we.second_coverage = we.cirrus = 0;
            we.wind_speed = 20;
        }
        const auto apart = [&] {
            double sum = 0, whole = 0;
            for (std::size_t i = 0; i < views[1].px.size(); ++i) {
                if (i % 4 == 3) continue;
                sum += std::fabs(static_cast<double>(views[0].px[i]) - static_cast<double>(views[1].px[i]));
                whole += std::fabs(static_cast<double>(views[1].px[i]));
            }
            return sum / std::max(whole, 1e-6);
        };
        for (View& v : views) JAGE_CHECK(converged(v.rig, v.w, s, v.px) && !v.px.empty());
        if (views[0].px.empty() || views[0].px.size() != views[1].px.size()) return;
        const wk::RenderStats groups = wk::render_stats(*views[0].rig.rnd), drawn = wk::render_stats(*views[1].rig.rnd);
        const bool can = views[0].rig.dev->capabilities().storage_textures && views[0].rig.dev->capabilities().binding != jage::rhi::BindingModel::TextureSlots;
        const std::uint32_t texels[2] = {(s.width + groups.cloud_span - 1) / groups.cloud_span, (s.height + groups.cloud_span - 1) / groups.cloud_span};
        const double still = apart(), block = worst_block(views[0].px, views[1].px, s.width);
        double moving = 0, moving_block = 0;
        for (View& v : views) wk::reset_cloud_history(*v.rig.rnd);
        for (int f = 0; f < 40; ++f) {
            s.time_seconds += 0.25;
            for (View& v : views) { turn(v, 0.5f * static_cast<float>(f)); JAGE_CHECK(draw(v.rig, v.w, s, v.px)); }
            moving = std::max(moving, apart());
            moving_block = std::max(moving_block, worst_block(views[0].px, views[1].px, s.width));
        }
        std::printf("    %u x %u rays: %u groups, %u drawn; of the light apart %.6f at rest, %.6f while it turns, the worst block %.5f and %.5f\n", texels[0], texels[1], groups.cloud_march_groups, drawn.cloud_march_groups, still, moving, block,
                    moving_block);
        JAGE_CHECK(groups.cloud_march_groups == (can ? (texels[0] + 7) / 8 * ((texels[1] + 7) / 8) : 0) && drawn.cloud_march_groups == 0);
        JAGE_CHECK(still < 0.0005 && moving < 0.001 && block < 0.01 && moving_block < 0.01);
    }
}

// Acceptance (bug, manual 38 "Accumulation"): a gap a pixel wide that opens in a wall before the clouds takes its first own sample whole where the
// march's groups saw no cloud beside it: the samples counted on the wall are none of the sky's
JAGE_TEST(cloud_history, a_narrow_gap_that_opens_shows_its_clouds_at_once) {
    Rig rig;
    if (!rig.open("weather-cloud-gap-test")) return;
    rn::RenderSettings s = small(112, 72, 40);
    s.cloud_shadows = s.light_shafts = false;
    e::World w;
    const wk::StageEntities st = cloud_stage(rig, w, wk::CaptureWeather::Overcast, 100, 90);
    w.get<rn::Light>(st.light)->shadows = false;
    wk::Weather& we = *w.get<wk::Weather>(st.weather);
    wk::make_custom(we);
    we.cloud_type = we.wind_speed = we.fog_density = we.fog_layer_density = we.cirrus = 0;
    we.cloud_coverage = we.cloud_density = 1;
    rn::Camera& cam = *w.get<rn::Camera>(st.camera);
    cam.fov = 20;
    w.get<Transform>(st.camera)->position = {0, 100, 0};
    // straight up: gaps of a pixel at an even and an odd column, far from each other, and a lid under both; sizes in pixels
    const float unit = 40.0f * std::tan(cam.fov * static_cast<float>(kPi / 360.0)) / static_cast<float>(s.height);
    std::uint64_t id = 72000;
    const auto part = [&](float x, float width) { id += 2; return glowing_wall(rig, w, {x * unit, 120, 0}, {width * unit, 0.04f, 90 * unit}, 0, id); };
    (void)part(-45.5f, 29);
    (void)part(0, 60);
    (void)part(45.5f, 29);
    const e::Entity lid = part(0, 130);
    wk::set_cloud_whole_form(*rig.rnd, true);
    for (const rn::WaterWeatherTier tier : {rn::WaterWeatherTier::High, rn::WaterWeatherTier::Medium}) {
        s.water_weather_tier = tier;
        std::vector<double> light[2][2];  // by groups and drawn, per gap, in every frame until each pixel had its sample
        for (int drawn = 0; drawn < 2; ++drawn) {
            wk::set_cloud_march_groups(*rig.rnd, drawn == 0);
            wk::reset_cloud_history(*rig.rnd);
            std::vector<float> px;
            const std::uint32_t closed = 160;  // the wall's pixels count as many samples as a history keeps
            w.get<Transform>(lid)->position.y = 119;
            for (std::uint32_t f = 0; f < closed; ++f) if (!draw(rig, w, s, px)) { JAGE_CHECK(false); return; }
            w.get<Transform>(lid)->position.y = 40;
            const std::uint32_t span = wk::render_stats(*rig.rnd).cloud_span;
            for (std::uint32_t f = 0; f < span * span; ++f) {
                if (!draw(rig, w, s, px)) { JAGE_CHECK(false); return; }
                for (int gap = 0; gap < 2; ++gap) {
                    double sum = 0;
                    for (std::uint32_t y = 0; y < s.height; ++y) sum += static_cast<double>(luminance(texel(px, s.width, gap == 0 ? 25 : 86, y))) / s.height;
                    light[drawn][gap].push_back(sum);
                }
            }
        }
        for (int gap = 0; gap < 2; ++gap) {
            double apart = 0, most = 0, least = 1e9;
            for (std::size_t f = 0; f < light[1][gap].size(); ++f) {
                apart = std::max(apart, std::fabs(light[0][gap][f] - light[1][gap][f]));
                most = std::max(most, light[1][gap][f]);
                least = std::min(least, light[1][gap][f]);
            }
            std::printf("    a gap a pixel wide in its first %zu frames: %.4f to %.4f drawn, by groups at most %.5f apart\n", light[1][gap].size(), least, most, apart);
            JAGE_CHECK(most > 2 * least && apart < 0.02 * (most - least));
        }
    }
}

// The renderer key cloud_history_divisor: 0 and 1 the full resolution history, the same pixels; 2 a texel per 2 x 2 pixels, close to the full one
JAGE_TEST(cloud_history, a_half_resolution_history_keeps_the_clouds_of_the_full_one) {
    std::vector<std::string> issues;
    rn::RenderSettings parsed;
    jage::core::json::Value keys;
    jage::core::json::ParseError perr;
    JAGE_CHECK(jage::core::json::parse(R"({ "cloud_history_divisor": 2 })", keys, perr));
    rn::render_settings_from_json(keys, parsed, issues);
    JAGE_CHECK(issues.empty() && parsed.cloud_history_divisor == 2);
    JAGE_CHECK(jage::core::json::parse(R"({ "cloud_history_divisor": 4 })", keys, perr));
    rn::render_settings_from_json(keys, parsed, issues);
    JAGE_CHECK(issues.size() == 1 && parsed.cloud_history_divisor == 2);
    Rig rig;
    if (!rig.open("weather-cloud-history-divisor-test")) return;
    rn::RenderSettings s = small(256, 144, 40);
    s.water_weather_tier = rn::WaterWeatherTier::Medium;
    const auto frame = [&](std::uint32_t divisor, std::vector<float>& px) {
        e::World w;
        (void)wk::build_stage(*rig.rnd, w, 10, wk::WeatherPreset::Overcast, wk::CloudTier::Volumetric);
        rn::RenderSettings k = s;
        k.cloud_history_divisor = divisor;
        return converged(rig, w, k, px);
    };
    std::vector<float> full, one, half;
    JAGE_CHECK(frame(0, full) && wk::render_stats(*rig.rnd).cloud_history_span == 1);
    JAGE_CHECK(frame(1, one) && wk::render_stats(*rig.rnd).cloud_history_span == 1);
    JAGE_CHECK(!full.empty() && full == one);
    JAGE_CHECK(frame(2, half) && wk::render_stats(*rig.rnd).cloud_history_span == 2 && wk::render_stats(*rig.rnd).cloud_history_frames > 1);
    const double differ = changed_share(half, full, s.width, 0, s.height / 3, 0.1f);
    std::printf("sky rows differing by more than 10 percent between the half and the full resolution history: %.1f%%\n", differ * 100.0);
    JAGE_CHECK(half != full && differ < 0.25);
}

namespace {
// the harbour's sky and weather at 17:41 with a 150 m fog layer
void harbour_sky(e::World& w, const wk::StageEntities& st) {
    wk::Sky& sky = *w.get<wk::Sky>(st.sky);
    sky.time_of_day = 17.68f;
    sky.day_length_minutes = 0;
    sky.sun_azimuth = -40;
    sky.sun_peak_elevation = 50;
    sky.exposure_ev100 = 11.6f;
    sky.star_brightness = 0.5f;
    wk::Weather& we = *w.get<wk::Weather>(st.weather);
    we.preset = wk::WeatherPreset::Custom;
    we.wind_speed = 1.5f;
    we.wind_direction = 270;
    we.cloud_coverage = 0.3f;
    we.cloud_density = 0.35f;
    we.fog_density = 2e-5f;
    we.fog_layer_density = 4e-5f;
    we.fog_layer_height = 150;
    we.fog_layer_albedo = 0.99f;
    we.cirrus = 0.6f;
    we.cloud_altitude = 3000;
    we.cloud_thickness = 500;
    we.rain = 0;
    we.seed = 11;
}
// the camera orbiting a point on the ground while a pinch takes it from 60 to 600 m and back over `frames`
void orbit(e::World& w, const wk::StageEntities& st, std::uint32_t frame, std::uint32_t frames) {
    const float phase = static_cast<float>(frame) / static_cast<float>(frames);
    const float altitude = 60.0f + 540.0f * 0.5f * (1.0f - std::cos(phase * 2.0f * static_cast<float>(kPi)));
    const float yaw = phase * 2.0f * static_cast<float>(kPi), across = altitude / 0.6f * 0.8f;
    const wk::Vec3 at{std::sin(yaw) * across, altitude, std::cos(yaw) * across};
    const float l = std::sqrt(at.x * at.x + at.y * at.y + at.z * at.z);
    w.get<Transform>(st.camera)->position = at;
    w.get<Transform>(st.camera)->rotation = look_along({-at.x / l, -at.y / l, -at.z / l});
}
struct Sweep { std::uint32_t frames = 0, builds = 0, blocking = 0, hits = 0; double frame_ms = 0, worst_ms = 0; };
rn::RenderSettings following(std::uint32_t frame) {
    rn::RenderSettings s = small(320, 180, static_cast<float>(frame) / 60.0f);
    s.environment_amortised = true;
    s.sky_gpu_tables = false;  // the CPU path's cadence
    return s;
}
Sweep sweep(Rig& rig, e::World& w, const wk::StageEntities& st, std::uint32_t frames, std::uint32_t& frame) {
    Sweep out;
    std::vector<float> px;
    const wk::RenderStats before = wk::render_stats(*rig.rnd);
    for (std::uint32_t f = 0; f < frames; ++f) {
        orbit(w, st, f, frames);
        const auto t0 = std::chrono::steady_clock::now();
        if (!draw(rig, w, following(frame++), px)) return out;
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        ++out.frames;
        out.worst_ms = std::max(out.worst_ms, ms);
        out.frame_ms += ms;
    }
    const wk::RenderStats after = wk::render_stats(*rig.rnd);
    out.builds = after.table_builds - before.table_builds;
    out.blocking = after.table_blocking - before.table_blocking;
    out.hits = after.table_hits - before.table_hits;
    return out;
}
}  // namespace

// Acceptance: frames that follow each other never wait for a sky-view table after the first, in an orbit through the fog layer's steps; a
// step is built once; a stop's table shows within 32 frames (manual 38, "The table's cadence") and equals the synchronous one.
JAGE_TEST(sky_sweep, an_orbit_through_the_table_altitudes_never_waits_for_a_build) {
    std::vector<float> spread, sync;
    float spread_altitude = 0;
    {
        Rig rig;
        if (!rig.open("weather-sky-sweep-test")) return;
        e::World w;
        const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 17.68, wk::WeatherPreset::Clear, wk::CloudTier::Layer);
        harbour_sky(w, st);
        std::uint32_t frame = 0;
        std::vector<float> px;
        orbit(w, st, 0, 240);
        JAGE_CHECK(draw(rig, w, following(frame++), px));
        JAGE_CHECK(wk::render_stats(*rig.rnd).table_blocking == 1);
        const Sweep first = sweep(rig, w, st, 240, frame), second = sweep(rig, w, st, 240, frame), third = sweep(rig, w, st, 240, frame);
        std::printf("orbit 60 to 600 m in 240 frames: %u tables built, %u shown again, %u waited for; frame mean %.2f ms, worst %.2f ms\n", first.builds, first.hits, first.blocking,
                    first.frame_ms / first.frames, first.worst_ms);
        for (const Sweep* again : {&second, &third})
            std::printf("the same orbit again: %u built, %u shown again, %u waited for; frame mean %.2f ms, worst %.2f ms\n", again->builds, again->hits, again->blocking,
                        again->frame_ms / again->frames, again->worst_ms);
        JAGE_CHECK(first.frames == 240 && second.frames == 240 && third.frames == 240);
        JAGE_CHECK(first.blocking == 0 && second.blocking == 0 && third.blocking == 0);
        // the orbit crosses 16 steps from 37.5 to 600 m: each built at most once, kept tables reused, and no frame waits under any load
        const std::uint32_t total_builds = first.builds + second.builds + third.builds;
        JAGE_CHECK(first.builds >= 1 && total_builds <= 16 && first.hits + second.hits + third.hits >= 1);
        // the camera stops at 905 m, a step the orbit never built: the table follows from the pool without waiting
        w.get<Transform>(st.camera)->position = {0, 905, 555};
        std::uint32_t converged = 0;
        jage::test::HangDeadline wait(30.0);
        for (std::uint32_t f = 1; converged == 0 && wait.open(); ++f) {
            JAGE_CHECK(draw(rig, w, following(frame++), px));
            const wk::RenderStats rs = wk::render_stats(*rig.rnd);
            if (rs.table_altitude == 900.0f && !rs.table_pending) converged = f;
        }
        std::printf("the table of the camera's stop shows after %u frames\n", converged);
        JAGE_CHECK(converged >= 1);
        JAGE_CHECK(wk::render_stats(*rig.rnd).table_blocking == 1);
        std::uint32_t tw = 0, th = 0;
        JAGE_CHECK(wk::read_sky_table(*rig.rnd, spread, tw, th));
        spread_altitude = wk::render_stats(*rig.rnd).table_altitude;
    }
    Rig rig;
    if (!rig.open("weather-sky-sweep-sync-test")) return;
    e::World w;
    const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 17.68, wk::WeatherPreset::Clear, wk::CloudTier::Layer);
    harbour_sky(w, st);
    w.get<Transform>(st.camera)->position = {0, 905, 555};
    std::vector<float> px;
    rn::RenderSettings cpu = small(320, 180, 0);
    cpu.sky_gpu_tables = false;  // the CPU path's synchronous table
    JAGE_CHECK(still(rig, w, cpu, px));
    std::uint32_t tw = 0, th = 0;
    JAGE_CHECK(wk::read_sky_table(*rig.rnd, sync, tw, th));
    std::size_t differ = 0;
    for (std::size_t i = 0; i < std::min(sync.size(), spread.size()); ++i) differ += std::memcmp(&sync[i], &spread[i], sizeof(float)) != 0 ? 1 : 0;
    std::printf("the converged table against the synchronous one at %.1f m: %zu of %zu values differ\n", static_cast<double>(spread_altitude), differ, sync.size());
    JAGE_CHECK(!sync.empty() && sync.size() == spread.size() && differ == 0 && spread_altitude == wk::render_stats(*rig.rnd).table_altitude);
}

namespace {
// the process's cloud noises for the CPU's disc, as the renderer holds them 
const wk::CloudNoise* disc_noise() {
    static const wk::CloudNoise noise = [] {
        bool cached = false;
        const jage::test::TempDir dir("weather-disc-noise", false);
        return wk::load_cloud_noise(dir.path(), cached);
    }();
    return &noise;
}
}  // namespace

// Acceptance: with Weather.sun_shadow Disc the light's shadow strength is the CPU's from the clouds before the disc, and that
// transmittance is what the picture shows of the disc: a camera looking at the sun sees its disc dimmed by it, in both cloud tiers.
JAGE_TEST(sun_disc, the_shadow_strength_agrees_with_the_disc_the_sky_draws) {
    Rig rig;
    if (!rig.open("weather-sun-disc-test")) return;
    constexpr float kFov = 4.0f;  // degrees: the disc 0.53 degrees across, about 8 pixels of 64
    constexpr double kHours = 7.65;
    const auto stage = [&](e::World& w, wk::CloudTier tier, float coverage, wk::SunShadow mode, wk::Vec3& sun, float density = 0.6f, wk::CloudForm form = wk::CloudForm::Types) {
        const wk::StageEntities st = wk::build_stage(*rig.rnd, w, kHours, wk::WeatherPreset::Custom, tier);
        wk::Weather& we = *w.get<wk::Weather>(st.weather);
        we.cloud_coverage = coverage;
        we.cloud_density = density;
        we.cirrus = 0;
        we.seed = 11;
        we.cloud_altitude = 3000;
        we.cloud_thickness = 500;
        we.wind_speed = 10;
        we.wind_direction = 90;
        we.fog_density = 0;
        we.sun_shadow = mode;
        we.cloud_form = form;
        sun = wk::sun_direction(*w.get<wk::Sky>(st.sky), kHours);
        Transform& t = *w.get<Transform>(st.camera);
        t.position = {0, 2, 0};
        const float yaw = std::atan2(-sun.x, -sun.z), pitch = std::asin(std::clamp(sun.y, -1.0f, 1.0f));
        const float cy = std::cos(yaw / 2), sy = std::sin(yaw / 2), cp = std::cos(pitch / 2), sp = std::sin(pitch / 2);
        t.rotation = {cy * sp, sy * cp, -sy * sp, cy * cp};
        w.get<rn::Camera>(st.camera)->fov = kFov;
        return st;
    };
    // the disc's light: the sum over the pixels within its radius plus a pixel around the centre
    const auto disc_light = [&](const std::vector<float>& px, std::uint32_t size) {
        double sum = 0;
        for (std::uint32_t y = 0; y < size; ++y)
            for (std::uint32_t x = 0; x < size; ++x)
                if (std::hypot(static_cast<double>(x) + 0.5 - size / 2.0, static_cast<double>(y) + 0.5 - size / 2.0) < 5.5 * size / 64.0) sum += static_cast<double>(luminance(texel(px, size, x, y)));
        return sum;
    };
    // at 64 pixels the detail and the steepened edges have faded out before the clouds, at 256 the edges are steepened there; then the field form
    struct Case { wk::CloudTier tier; std::uint32_t size; wk::CloudForm form = wk::CloudForm::Types; };
    for (const Case c : {Case{wk::CloudTier::Volumetric, 64}, Case{wk::CloudTier::Volumetric, 256}, Case{wk::CloudTier::Layer, 64}, Case{wk::CloudTier::Volumetric, 64, wk::CloudForm::Field},
                         Case{wk::CloudTier::Layer, 64, wk::CloudForm::Field}}) {
        const wk::CloudTier tier = c.tier;
        const bool volumetric = tier == wk::CloudTier::Volumetric;
        const float fade = wk::cloud_detail_fade(std::tan(kFov * static_cast<float>(kPi) / 360.0f), c.size, 2);
        e::World probe;
        wk::Vec3 sun{};
        const wk::StageEntities probe_stage = stage(probe, tier, 0.5f, wk::SunShadow::Disc, sun, 0.6f, c.form);
        const wk::ResolvedWeather r = wk::resolve(*probe.get<wk::Weather>(probe_stage.weather), 0, 1000);
        // a clear, a partly covered and a covered moment of the drift, by the CPU's transmittance from the camera
        double at[3] = {-1, -1, -1};
        for (int s = 0; s < 3600 && (at[0] < 0 || at[1] < 0 || at[2] < 0); ++s) {
            const float t = wk::sun_disc_transmittance(r, {}, {0, 2, 0}, sun, static_cast<double>(s), volumetric, volumetric ? disc_noise() : nullptr, fade);
            // clear for 20 s around: no cloud edge within the march's upsampling of the disc
            bool open = t >= 1.0f;
            for (int k = -10; open && k <= 10; ++k) open = wk::sun_disc_transmittance(r, {}, {0, 2, 0}, sun, static_cast<double>(s + k), volumetric, volumetric ? disc_noise() : nullptr, fade) >= 1.0f;
            if (open && s >= 10 && at[0] < 0) at[0] = s;
            if (t > 0.35f && t < 0.65f && at[1] < 0) at[1] = s;
            if (t < 0.05f && at[2] < 0) at[2] = s;
        }
        JAGE_CHECK(at[0] >= 0 && at[1] >= 0 && at[2] >= 0);
        if (at[0] < 0 || at[1] < 0 || at[2] < 0) continue;
        for (const double seconds : at) {
            const rn::RenderSettings s = small(c.size, c.size, static_cast<float>(seconds));
            e::World clear_world, cloud_world;
            (void)stage(clear_world, tier, 0, wk::SunShadow::Disc, sun, 0.6f, c.form);
            (void)stage(cloud_world, tier, 0.5f, wk::SunShadow::Disc, sun, 0.6f, c.form);
            std::vector<float> clear_px, cloud_px;
            const bool ok = volumetric ? converged(rig, clear_world, s, clear_px) && converged(rig, cloud_world, s, cloud_px) : still(rig, clear_world, s, clear_px) && still(rig, cloud_world, s, cloud_px);
            JAGE_CHECK(ok && rig.rnd->lights().size() == 1);
            if (!ok || rig.rnd->lights().empty()) return;
            const float strength = rig.rnd->lights().front().light.shadow_strength;
            const float t = wk::sun_disc_transmittance(r, {}, {0, 2, 0}, sun, seconds, volumetric, volumetric ? disc_noise() : nullptr, fade);
            const float want = wk::sun_shadow_strength(r, r.lighting, t);
            // the CPU's outline lies within a cloud's tear of the drawn one, 70 m of drift, the layer's within a fifth of a map texel
            double least = 1, most = 0;
            for (int k = -4; k <= 4; ++k) {
                const double near = static_cast<double>(wk::sun_disc_transmittance(r, {}, {0, 2, 0}, sun, seconds + k * (volumetric ? 1.75 : 0.5), volumetric, volumetric ? disc_noise() : nullptr, fade));
                least = std::min(least, near);
                most = std::max(most, near);
            }
            // through a heap the view takes 0.243 of the extinction (kHeapSee), the light the whole
            const double seen = volumetric && c.form == wk::CloudForm::Types ? 0.243 : 1.0;
            least = std::pow(least, seen);
            most = std::pow(most, seen);
            const double shown = disc_light(cloud_px, c.size) / std::max(disc_light(clear_px, c.size), 1e-9);
            std::printf("    %s%s, %u pixels, at %.0f s: the disc keeps %.3f of its light, the CPU's transmittance %.3f; shadow strength %.4f (the CPU's %.4f, the cover's %.4f)\n", c.form == wk::CloudForm::Field ? "field " : "", volumetric ? "volumetric" : "layer", c.size,
                        seconds, shown, static_cast<double>(t), static_cast<double>(strength), static_cast<double>(want), static_cast<double>(r.lighting));
            JAGE_CHECK(std::fabs(strength - want) < 1e-6f && shown > least - 0.1 && shown < most + 0.1);
        }
    }
    // a thin closed deck: its cells let the disc through in turns, and the CPU takes the cells the march draws
    {
        constexpr float kThin = 0.025f;
        e::World probe, clear_world;
        wk::Vec3 sun{};
        const wk::StageEntities probe_stage = stage(probe, wk::CloudTier::Volumetric, 1.0f, wk::SunShadow::Disc, sun, kThin);
        const wk::ResolvedWeather r = wk::resolve(*probe.get<wk::Weather>(probe_stage.weather), 0, 1000);
        const float fade = wk::cloud_detail_fade(std::tan(kFov * static_cast<float>(kPi) / 360.0f), 64, 2);
        double at[2] = {0, 0};
        float least = 2, most = -1;
        for (int s = 0; s < 600; s += 5) {
            const float t = wk::sun_disc_transmittance(r, {}, {0, 2, 0}, sun, static_cast<double>(s), true, disc_noise(), fade);
            if (t < least) { least = t; at[0] = s; }
            if (t > most) { most = t; at[1] = s; }
        }
        (void)stage(clear_world, wk::CloudTier::Volumetric, 0, wk::SunShadow::Disc, sun);
        double shown[2] = {};
        for (int k = 0; k < 2; ++k) {
            const rn::RenderSettings s = small(64, 64, static_cast<float>(at[k]));
            e::World cloud_world;
            (void)stage(cloud_world, wk::CloudTier::Volumetric, 1.0f, wk::SunShadow::Disc, sun, kThin);
            std::vector<float> clear_px, cloud_px;
            const bool ok = converged(rig, clear_world, s, clear_px) && converged(rig, cloud_world, s, cloud_px);
            JAGE_CHECK(ok);
            if (!ok) return;
            shown[k] = disc_light(cloud_px, 64) / std::max(disc_light(clear_px, 64), 1e-9);
        }
        std::printf("    a thin closed deck: the CPU's transmittance %.3f at %.0f s and %.3f at %.0f s, the disc keeps %.3f and %.3f\n", static_cast<double>(least), at[0], static_cast<double>(most), at[1], shown[0], shown[1]);
        JAGE_CHECK(most - least > 0.15f && std::fabs(shown[0] - static_cast<double>(least)) < 0.1 && std::fabs(shown[1] - static_cast<double>(most)) < 0.1);
    }
}

namespace {
// a cumulus sky of seed 11 drifting along +x, the sun 20 degrees up and the reference point near the ground at the origin
wk::ResolvedWeather disc_sky(wk::SunShadow mode) {
    wk::Weather we;
    we.preset = wk::WeatherPreset::Custom;
    we.cloud_coverage = 0.5f;
    we.cloud_density = 0.6f;
    we.cirrus = 0;
    we.seed = 11;
    we.cloud_altitude = 3000;
    we.cloud_thickness = 500;
    we.wind_speed = 10;
    we.wind_direction = 90;
    we.sun_shadow = mode;
    return wk::resolve(we, 0, 30);
}

// Bug: the disc's cover read the world's cloud type over a zone's footprint: from above a stratus deck a Storm zone's towers stand before
// the sun, where the same zone with the world's type leaves the line clear
JAGE_TEST(sun_disc, a_zones_cloud_type_shades_the_disc) {
    wk::Weather we;
    we.preset = we.target = wk::WeatherPreset::Custom;
    we.cloud_type = 0;
    we.cloud_coverage = 0.6f;
    we.cloud_density = 0.8f;
    we.cirrus = 0;
    const wk::ResolvedWeather r = wk::resolve(we, 0, 1000);
    wk::ResolvedZone zone;
    zone.centre = {0, 1500, 0};
    zone.half = {30000, 1500, 30000};
    zone.blend = 1000;
    zone.weather = r;
    int shaded[2] = {};
    for (int typed = 0; typed < 2; ++typed) {
        zone.weather.cloud_type = typed == 1 ? 0.9f : r.cloud_type;
        for (int s = 0; s < 7200; s += 60)
            shaded[typed] += wk::sun_disc_transmittance(r, {&zone, 1}, {0, 3000, 0}, {0.2f, 0.9f, 0.1f}, static_cast<double>(s), true, disc_noise()) < 0.5f ? 1 : 0;
    }
    std::printf("the sun from 3000 m over a stratus world shaded in %d of 120 minutes under a zone of the world's type, %d under a Storm zone\n", shaded[0], shaded[1]);
    JAGE_CHECK(shaded[0] == 0 && shaded[1] >= 30);
}
constexpr wk::Vec3 kDiscFrom{0, 2, 0};
const wk::Vec3 kDiscSun{0.6427876f, 0.3420201f, -0.6853f};
}  // namespace

// Acceptance: with Disc the sun's shadow strength is 1 while its disc is clear and the cover's lighting under a cloud, falling
// monotonically as a cloud drifts across (a layer's rim has folds that give a little back), smoothly in time and place; Mean keeps the cover's.
JAGE_TEST(sun_disc, the_shadow_follows_the_clouds_before_the_suns_disc) {
    const wk::ResolvedWeather mean = disc_sky(wk::SunShadow::Mean), disc = disc_sky(wk::SunShadow::Disc);
    const float lighting = mean.lighting;
    // Mean: today's number whatever the disc shows
    JAGE_CHECK(wk::sun_shadow_strength(mean, lighting, 0.0f) == lighting && wk::sun_shadow_strength(mean, lighting, 1.0f) == lighting);
    wk::Weather golden;
    golden.preset = wk::WeatherPreset::Custom;
    golden.cloud_coverage = 0.3f;
    golden.cloud_density = 0.35f;
    const wk::ResolvedWeather g = wk::resolve(golden, 0, 30);
    std::printf("    Mean: cover 0.3 at density 0.35 gives %.6f\n", static_cast<double>(wk::sun_shadow_strength(g, g.lighting, 1.0f)));
    JAGE_CHECK(std::fabs(wk::sun_shadow_strength(g, g.lighting, 1.0f) - (1.0f - 0.3f * (0.25f + 0.65f * 0.35f))) < 1e-6f);
    for (const bool volumetric : {true, false}) {
        // an hour of drift in seconds: the clear and covered moments, the strength at each, the largest change per second
        double clear_at = -1, covered_at = -1, steepest = 0;
        float previous = wk::sun_disc_transmittance(disc, {}, kDiscFrom, kDiscSun, 0.0, volumetric, volumetric ? disc_noise() : nullptr);
        std::size_t clear = 0, covered = 0;
        const auto began = std::chrono::steady_clock::now();
        for (int s = 1; s <= 3600; ++s) {
            const float t = wk::sun_disc_transmittance(disc, {}, kDiscFrom, kDiscSun, static_cast<double>(s), volumetric, volumetric ? disc_noise() : nullptr);
            steepest = std::max(steepest, static_cast<double>(std::fabs(t - previous)));
            previous = t;
            if (t >= 1.0f) { ++clear; if (clear_at < 0) clear_at = s; }
            if (t <= 0.05f) { ++covered; if (covered_at < 0 && clear_at >= 0) covered_at = s; }
        }
        const double us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - began).count() / 3600.0;
        std::printf("    %s: %.1f microseconds an evaluation\n", volumetric ? "volumetric" : "layer", us);
        JAGE_CHECK(clear > 100 && covered > 100 && clear_at >= 0 && covered_at > clear_at);
        if (!(covered_at > clear_at)) continue;
        // the cloud's arrival: from the last clear second before it to the covered one, in tenths of a second
        double from = covered_at;
        while (from > clear_at && wk::sun_disc_transmittance(disc, {}, kDiscFrom, kDiscSun, from - 1.0, volumetric, volumetric ? disc_noise() : nullptr) < 1.0f) from -= 1.0;
        from -= 1.0;
        float least = 1.0f, back = 0.0f;
        for (double s = from; s <= covered_at; s += 0.1) {
            const float t = wk::sun_disc_transmittance(disc, {}, kDiscFrom, kDiscSun, s, volumetric, volumetric ? disc_noise() : nullptr);
            back = std::max(back, t - least);
            least = std::min(least, t);
        }
        const float s_clear = wk::sun_shadow_strength(disc, lighting, wk::sun_disc_transmittance(disc, {}, kDiscFrom, kDiscSun, from, volumetric, volumetric ? disc_noise() : nullptr));
        const float s_covered = wk::sun_shadow_strength(disc, lighting, wk::sun_disc_transmittance(disc, {}, kDiscFrom, kDiscSun, covered_at, volumetric, volumetric ? disc_noise() : nullptr));
        // the reference point moved a metre at a time over 2 km: the strength's largest step
        double moved = 0;
        float at = wk::sun_disc_transmittance(disc, {}, kDiscFrom, kDiscSun, covered_at, volumetric, volumetric ? disc_noise() : nullptr);
        for (int m = 1; m <= 2000; ++m) {
            const float t = wk::sun_disc_transmittance(disc, {}, {static_cast<float>(m), 2, static_cast<float>(m) * 0.5f}, kDiscSun, covered_at, volumetric, volumetric ? disc_noise() : nullptr);
            moved = std::max(moved, static_cast<double>(std::fabs(t - at)));
            at = t;
        }
        std::printf("    %s: clear %zu s and covered %zu s of 3600; a cloud arrives over %.0f s (from %.0f s), %.4f of the light back at most between; strength %.4f clear, %.4f covered (the cover's %.4f);"
                    " largest change %.4f a second, %.4f a metre of the reference point\n",
                    volumetric ? "volumetric" : "layer", clear, covered, covered_at - from, from, static_cast<double>(back), static_cast<double>(s_clear), static_cast<double>(s_covered),
                    static_cast<double>(lighting), steepest, moved);
        JAGE_CHECK(back <= (volumetric ? 1e-4f : 0.05f) && s_clear == 1.0f && std::fabs(s_covered - lighting) < 0.05f * (1.0f - lighting));
        // a 10 m/s drift: at 60 frames a second a frame moves the strength (1 - lighting of the transmittance's change) by under 0.005, a
        // metre of the reference point by under 0.01
        const double span = static_cast<double>(1.0f - lighting);
        std::printf("    %s: the strength's largest change %.5f a frame at 60 frames a second, %.5f a metre\n", volumetric ? "volumetric" : "layer", steepest * span / 60.0, moved * span);
        JAGE_CHECK(steepest * span / 60.0 < 0.005 && moved * span < 0.01);
        // a pure function: the same answer twice
        JAGE_CHECK(wk::sun_disc_transmittance(disc, {}, kDiscFrom, kDiscSun, 1234.5, volumetric, volumetric ? disc_noise() : nullptr) == wk::sun_disc_transmittance(disc, {}, kDiscFrom, kDiscSun, 1234.5, volumetric, volumetric ? disc_noise() : nullptr));
    }
}

// Acceptance: under the weather's sky Environment.ambient_intensity scales the ambient probe alone: lit pixels are linear in it,
// the default draws today's picture, and the sky and a mirror's reflection keep their bits.
JAGE_TEST(ambient, the_environments_ambient_intensity_scales_the_ambient_alone_under_the_sky) {
    Rig rig;
    if (!rig.open("weather-ambient-test")) return;
    constexpr std::uint32_t W = 160, H = 90;
    const rn::RenderSettings s = small(W, H, 3);
    rn::GpuMaterial mirror_material;
    mirror_material.sampler = rig.rnd->textures().sampler();
    mirror_material.base_color[0] = mirror_material.base_color[1] = mirror_material.base_color[2] = 1;
    mirror_material.metallic = 1;
    mirror_material.smoothness = 1;
    const std::uint32_t mirror = rig.rnd->materials().add("weather-test/mirror", mirror_material, "Lit", false, false);
    // -1: no Environment entity; else one with that ambient intensity
    const auto frame = [&](float intensity, std::vector<float>& px) {
        e::World w;
        (void)wk::build_stage(*rig.rnd, w, 16.5, wk::WeatherPreset::Clear, wk::CloudTier::Layer);
        if (intensity >= 0) {
            const e::Entity env = w.create<rn::Environment>();
            w.get<rn::Environment>(env)->ambient_intensity = intensity;
        }
        // a mirror 12 m wide lying 10 m ahead of the camera, a little above the ground
        const e::Entity m = w.create<Transform, rn::MeshRenderer>();
        w.get<Transform>(m)->position = {0, 0.3f, -10};
        w.get<Transform>(m)->scale = {12, 0.02f, 4};
        rn::MeshRenderer* mr = w.get<rn::MeshRenderer>(m);
        mr->mesh.id = 9100001;
        mr->material.id = 9100002;
        rig.rnd->bind_mesh(mr->mesh.id, rig.rnd->meshes().find("weather/cube"));
        rig.rnd->bind_material(mr->material.id, mirror);
        return still(rig, w, s, px);
    };
    std::vector<float> none, one, half, zero;
    JAGE_CHECK(frame(-1, none) && frame(1, one) && frame(0.5f, half) && frame(0, zero));
    if (none.empty() || one.empty() || half.empty() || zero.empty()) return;
    // the default: an Environment of intensity 1 draws the picture of a scene without one
    JAGE_CHECK(std::memcmp(none.data(), one.data(), none.size() * sizeof(float)) == 0);
    // the lit surfaces: half the intensity is half the way between no ambient and the full one
    double ambient = 0, worst = 0;
    std::size_t lit = 0, same = 0, sky = 0, mirror_px = 0;
    for (std::uint32_t y = 0; y < H; ++y) {
        for (std::uint32_t x = 0; x < W; ++x) {
            const float l1 = luminance(texel(one, W, x, y)), l5 = luminance(texel(half, W, x, y)), l0 = luminance(texel(zero, W, x, y));
            if (l1 == l0) {
                ++same;
                const bool identical = std::memcmp(texel(one, W, x, y), texel(half, W, x, y), 16) == 0 && std::memcmp(texel(one, W, x, y), texel(zero, W, x, y), 16) == 0;
                if (identical && y < H / 3) ++sky;
                continue;
            }
            const float term = l1 - l0;
            if (term < 0.02f * std::max(l1, 1e-3f)) continue;
            ambient += static_cast<double>(term / l1);
            worst = std::max(worst, static_cast<double>(std::fabs((l5 - l0) / term - 0.5f)));  // the RGBA16F target's rounding allows about 0.01
            ++lit;
        }
    }
    // the mirror's pixels (rays from the camera 2 m up, looking 20 degrees up through 70 degrees, that meet its top inside its edges) reflect
    // the sky alone: the same bits at every intensity
    std::size_t mirror_all = 0;
    const float p = 20.0f * static_cast<float>(kPi) / 180.0f, th = std::tan(35.0f * static_cast<float>(kPi) / 180.0f), aspect = static_cast<float>(W) / static_cast<float>(H);
    for (std::uint32_t y = 0; y < H; ++y)
        for (std::uint32_t x = 0; x < W; ++x) {
            const float lx = (2 * (static_cast<float>(x) + 0.5f) / W - 1) * th * aspect, ly = (1 - 2 * (static_cast<float>(y) + 0.5f) / H) * th;
            const float dy = ly * std::cos(p) + std::sin(p), dz = ly * std::sin(p) - std::cos(p);
            if (dy >= -1e-4f) continue;
            const float t = (0.31f - 2.0f) / dy, hx = lx * t, hz = dz * t;
            if (std::fabs(hx) > 5.8f || hz > -8.2f || hz < -11.8f) continue;
            ++mirror_all;
            mirror_px += std::memcmp(texel(one, W, x, y), texel(half, W, x, y), 16) == 0 && std::memcmp(texel(one, W, x, y), texel(zero, W, x, y), 16) == 0 ? 1u : 0u;
        }
    std::printf("    %zu lit pixels: the ambient is %.3f of their light on average, half the intensity gives half of it within %.4f; %zu pixels unchanged, %zu of them sky rows, %zu of %zu mirror pixels\n", lit,
                lit > 0 ? ambient / static_cast<double>(lit) : 0.0, worst, same, sky, mirror_px, mirror_all);
    JAGE_CHECK(lit > 2000 && worst < 0.02 && sky > W * H / 4 && mirror_all > 100 && mirror_px == mirror_all);
}

namespace {
// The Sea scene's clouds over black at a sun 5 degrees up, the camera looking away from it so the bodies are lit from the side
struct ShadingMeasure { std::size_t pixels = 0; double spread = 0, fine = 0, coarse = 0; std::vector<float> picture; };
ShadingMeasure cloud_shading_measure(Rig& rig, wk::CloudShading mode, wk::CloudForm form) {
    e::World w;
    FloodView v;
    v.background = kBlack;
    v.hours = 17.528;
    v.fog = 0;
    const wk::StageEntities st = flood_world(rig, w, v);
    w.get<wk::Weather>(st.weather)->cloud_shading = mode;
    w.get<wk::Weather>(st.weather)->cloud_form = form;
    const wk::Vec3 f = flood_forward();
    w.get<Transform>(st.camera)->rotation = look_along({-f.x, f.y + 0.12f, -f.z});
    std::vector<float> px;
    ShadingMeasure m;
    if (!converged(rig, w, small(1280, 720, 40), px)) return m;
    // the clouds' own light where they are near opaque: luminance over black, its spread and its gradient energy at one and four pixels
    std::vector<double> lum;
    double e1 = 0, e4 = 0;
    for (std::uint32_t y = 4; y < 440; ++y)  // above the stage's buildings and horizon
        for (std::uint32_t x = 4; x + 4 < 1280; ++x) {
            const float l = luminance(texel(px, 1280, x, y));
            const float lx1 = luminance(texel(px, 1280, x + 1, y)), ly1 = luminance(texel(px, 1280, x, y + 1));
            const float lx4 = luminance(texel(px, 1280, x + 4, y)), ly4 = luminance(texel(px, 1280, x, y + 4));
            if (std::min({l, lx1, ly1, lx4, ly4}) < 0.02f) continue;  // the black sky or a cloud's thin edge
            lum.push_back(static_cast<double>(l));
            e1 += static_cast<double>(std::fabs(lx1 - l) + std::fabs(ly1 - l)) / static_cast<double>(l);
            e4 += static_cast<double>(std::fabs(lx4 - l) + std::fabs(ly4 - l)) / static_cast<double>(l);
        }
    m.pixels = lum.size();
    if (lum.empty()) return m;
    std::sort(lum.begin(), lum.end());
    m.spread = lum[lum.size() * 9 / 10] / std::max(lum[lum.size() / 10], 1e-9);
    m.fine = e1 / static_cast<double>(lum.size());
    m.coarse = e4 / static_cast<double>(lum.size());
    m.picture = std::move(px);
    return m;
}
}  // namespace

// Acceptance (manual 38, "Cloud shading"): with Volume the Field form's clouds at a sun 5 degrees up show more detail at one and four pixels
// than Shell's and keep their light's spread (90th over 10th percentile): the shading inside is the march's own in both.
JAGE_TEST(cloud_shading, volume_clouds_shade_inside_and_show_detail) {
    // measured 0.925, 1.011 and 1.007 (shell 3.445, 0.0747, 0.2821; volume 3.186, 0.0755, 0.2842)
    constexpr double kVolumeSpread = 0.85, kVolumeFine = 1.0, kVolumeCoarse = 1.0;
    Rig rig;
    if (!rig.open("weather-cloud-shading-test")) return;
    if (!jage::jobs::started()) jage::jobs::start(0);
    const ShadingMeasure shell = cloud_shading_measure(rig, wk::CloudShading::Shell, wk::CloudForm::Field), volume = cloud_shading_measure(rig, wk::CloudShading::Volume, wk::CloudForm::Field);
    std::printf("    shell: %zu pixels, spread %.3f, gradient energy %.4f at 1 px and %.4f at 4 px\n", shell.pixels, shell.spread, shell.fine, shell.coarse);
    std::printf("    volume: %zu pixels, spread %.3f, gradient energy %.4f at 1 px and %.4f at 4 px\n", volume.pixels, volume.spread, volume.fine, volume.coarse);
    JAGE_CHECK(shell.pixels > 20000 && volume.pixels > 20000);
    JAGE_CHECK(volume.spread > kVolumeSpread * shell.spread && volume.fine > kVolumeFine * shell.fine && volume.coarse > kVolumeCoarse * shell.coarse);
}

// Acceptance (bug, manual 38 "Cloud shading"): Volume leaves single clouds as Shell draws them; its warp drew their lobes out sideways into streaks
JAGE_TEST(cloud_shading, volume_leaves_single_clouds_alone) {
    Rig rig;
    if (!rig.open("weather-cloud-warp-test")) return;
    if (!jage::jobs::started()) jage::jobs::start(0);
    const ShadingMeasure shell = cloud_shading_measure(rig, wk::CloudShading::Shell, wk::CloudForm::Types), volume = cloud_shading_measure(rig, wk::CloudShading::Volume, wk::CloudForm::Types);
    float most = 0;
    for (std::size_t i = 0; i < shell.picture.size() && i < volume.picture.size(); ++i) most = std::max(most, std::fabs(shell.picture[i] - volume.picture[i]));
    std::printf("    single clouds: %zu pixels, the two shadings differ by %.6f at most\n", shell.pixels, static_cast<double>(most));
    JAGE_CHECK(shell.pixels > 20000 && shell.picture.size() == volume.picture.size() && most < 1e-3f);
}

namespace {
// The flood scene under broken cover (coverage 0.4): the opacity over black and white, and per opaque pixel the sun's share of the
// clouds' own light, twice the difference between the sun at full and at half, over the light of a white sheet facing the sun
struct BrokenView { std::vector<float> opacity, sun_share; };
float luminance_of(const wk::Vec3& c) { return 0.2126f * c.x + 0.7152f * c.y + 0.0722f * c.z; }
bool broken_view(Rig& rig, bool away, bool light, BrokenView& out) {
    std::vector<float> px[4];
    float sheet = 0;
    for (int k = 0; k < (light ? 4 : 2); ++k) {
        e::World w;
        FloodView v;
        v.coverage = 0.4f;
        v.background = k == 1 ? kWhite : kBlack;
        const wk::StageEntities st = flood_world(rig, w, v);
        if (away) w.get<Transform>(st.camera)->rotation = look_along(flood_away());
        wk::Weather& we = *w.get<wk::Weather>(st.weather);
        we.cloud_form = wk::CloudForm::Field;
        if (k == 3) we.sun_light_scale = 0.5f;
        if (k == 0) {
            const wk::Sky& sky = *w.get<wk::Sky>(st.sky);
            const wk::ResolvedWeather rw = wk::resolve(we, 0, 1000);
            // the Field form lights the clouds with the sun as it reaches the ground: at the base this haze would leave it four times as strong
            const wk::Vec3 t = wk::transmittance_towards(*wk::cached_tables(wk::atmosphere_of(sky, rw)), 2, wk::sun_direction(sky, v.hours));
            sheet = sky.sun_illuminance * wk::display_scale(sky.exposure_ev100) * luminance_of(t);
        }
        wk::set_cloud_debug(*rig.rnd, k >= 2 ? wk::CloudDebug::OwnLight : wk::CloudDebug::Off);
        const bool ok = converged(rig, w, flood_settings(), px[k]);
        wk::set_cloud_debug(*rig.rnd, wk::CloudDebug::Off);
        if (!ok) return false;
    }
    out.opacity = opacity_of(px[0], px[1]);
    if (!light) return true;
    if (!(sheet > 0)) return false;
    out.sun_share.assign(out.opacity.size(), 0.0f);
    for (std::size_t i = 0; i < out.opacity.size(); ++i)
        if (out.opacity[i] > 0.95f) out.sun_share[i] = 2.0f * (luminance(&px[2][i * 4]) - luminance(&px[3][i * 4])) / out.opacity[i] / sheet;
    return true;
}
// the rows above the stage and the horizon's last degree
constexpr std::uint32_t kBrokenRows = 430;
}  // namespace

// Bug: under broken cover the clouds burnt out towards the sun and shone twice as bright as a real cloud everywhere else. Limits between the
// figures of its CPU twin (manual 38, "Broken cover"): 3 to 10 degrees from the sun 9.9 before and 1.1 after, further out 1.02 and 0.65, opposite 0.89 and 0.47.
JAGE_TEST(cloud_broken, the_clouds_keep_a_real_clouds_light_around_the_sun) {
    Rig rig;
    if (!rig.open("weather-cloud-broken-light-test")) return;
    if (!jage::jobs::started()) jage::jobs::start(0);
    BrokenView towards, away;
    JAGE_CHECK(broken_view(rig, false, true, towards) && broken_view(rig, true, true, away));
    if (towards.sun_share.empty() || away.sun_share.empty()) return;
    wk::Sky sky;
    wk::Weather we;
    flood_look(sky, we, 0, kFloodFog);
    const wk::Vec3 sun = wk::sun_direction(sky, 17);
    std::vector<float> near_sun, beside, opposite;
    for (std::uint32_t y = 0; y < kBrokenRows; ++y)
        for (std::uint32_t x = 0; x < 1280; ++x) {
            const std::size_t i = std::size_t{y} * 1280 + x;
            if (away.opacity[i] > 0.95f) opposite.push_back(away.sun_share[i]);
            if (towards.opacity[i] <= 0.95f) continue;
            const wk::Vec3 d = flood_ray(x, y);
            const double off = std::acos(std::clamp(static_cast<double>(d.x * sun.x + d.y * sun.y + d.z * sun.z), -1.0, 1.0)) * 180.0 / kPi;
            if (off >= 3 && off < 10) near_sun.push_back(towards.sun_share[i]);
            else if (off >= 20) beside.push_back(towards.sun_share[i]);
        }
    JAGE_CHECK(near_sun.size() > 5000 && beside.size() > 50000 && opposite.size() > 50000);
    if (near_sun.empty() || beside.empty() || opposite.empty()) return;
    const auto brightest = [](std::vector<float>& v) {
        const std::size_t i = v.size() * 99 / 100;
        std::nth_element(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(i), v.end());
        return static_cast<double>(v[i]);
    };
    const double glow = brightest(near_sun), side = brightest(beside), lit = brightest(opposite);
    // the clear sky's own light around the disc, in the same unit
    const auto tables = wk::cached_tables(wk::atmosphere_of(sky, wk::resolve(we, 0, 1000)));
    const wk::Vec3 up{sun.x, sun.y + 0.12f, sun.z};
    const float l = std::sqrt(up.x * up.x + up.y * up.y + up.z * up.z);
    const wk::Vec3 ring = wk::sky_luminance(*tables, 3, {up.x / l, up.y / l, up.z / l}, sun, sky.sun_illuminance), t = wk::transmittance_towards(*tables, 2, sun);
    const double around = static_cast<double>(luminance_of(ring)) * kPi / static_cast<double>(sky.sun_illuminance * luminance_of(t));
    std::printf("    the brightest percent of the clouds over a white sheet facing the sun: %.3f at 3 to 10 degrees from it (the clear sky 6.5 degrees above it %.3f), %.3f from 20 degrees, %.3f opposite\n",
                glow, around, side, lit);
    JAGE_CHECK(glow < 3.0 && side < 0.85 && lit < 0.65 && lit > 0.3);
}

// Bug (manual 38, "The clouds' form"): the Field form's clouds had no air in front of them, so their undersides stood black before the
// sky. Their air against the medium's own at their distance, and their darkest tenth over the clear sky behind it.
JAGE_TEST(cloud_air, the_field_forms_clouds_have_the_air_in_front_of_them) {
    Rig rig;
    if (!rig.open("weather-cloud-field-air-test")) return;
    if (!jage::jobs::started()) jage::jobs::start(0);
    constexpr std::size_t kPixels = std::size_t{1280} * 720;
    struct Case { const char* name; wk::WaterWeatherTier tier; wk::CloudTier clouds; };
    constexpr Case kCases[] = {{"High, Volumetric", wk::WaterWeatherTier::High, wk::CloudTier::Volumetric},
                               {"High, Auto", wk::WaterWeatherTier::High, wk::CloudTier::Auto},
                               {"Medium, Auto", wk::WaterWeatherTier::Medium, wk::CloudTier::Auto}};
    // a Custom weather of before the types at its defaults: cover 0.3, density 0.4, 1800 m of clouds from 1500 m up
    const auto frame = [&](const Case& c, double hours, float coverage, const float* background, wk::CloudDebug debug, std::vector<float>& px) {
        e::World w;
        FloodView v;
        v.coverage = coverage;
        v.background = background;
        v.fog = 0.0002f;
        v.hours = hours;
        const wk::StageEntities st = flood_world(rig, w, v);
        wk::Weather& we = *w.get<wk::Weather>(st.weather);
        we.cloud_form = wk::CloudForm::Field;
        we.cloud_density = 0.4f;
        we.cloud_altitude = 1500;
        we.cloud_thickness = 1800;
        we.cloud_tier = c.clouds;
        we.tier = c.tier;
        wk::set_cloud_debug(*rig.rnd, debug);
        const bool ok = converged(rig, w, flood_settings(), px);
        wk::set_cloud_debug(*rig.rnd, wk::CloudDebug::Off);
        JAGE_CHECK(ok && wk::render_stats(*rig.rnd).volumetric_clouds == (coverage > 0));
        return ok;
    };
    wk::Sky sky;
    wk::Weather we;
    flood_look(sky, we, 0.3f, 0.0002f);
    const wk::Atmosphere a = wk::atmosphere_of(sky, wk::resolve(we, 0, 1000));
    const double aerosol = a.mie_scattering + a.mie_absorption, rayleigh = static_cast<double>(a.rayleigh_scattering.y);
    for (const Case& c : kCases) {
        std::vector<float> black, white, air, hits;
        if (!frame(c, 17, 0.3f, kBlack, wk::CloudDebug::Off, black) || !frame(c, 17, 0.3f, kWhite, wk::CloudDebug::Off, white) ||
            !frame(c, 17, 0.3f, kBlack, wk::CloudDebug::AerialTransmittance, air) || !frame(c, 17, 0.3f, kBlack, wk::CloudDebug::HitDistance, hits)) return;
        const std::vector<float> opacity = opacity_of(black, white);
        // the opaque clouds from 2 to 14 degrees over the horizon, 6 to 40 km out
        std::vector<std::size_t> clouds;
        std::vector<double> off;
        for (std::size_t i = 0; i < kPixels; ++i) {
            const double up = static_cast<double>(flood_ray(static_cast<std::uint32_t>(i % 1280), static_cast<std::uint32_t>(i / 1280)).y);
            if (opacity[i] < 0.98f || up < 0.035 || up > 0.242) continue;
            clouds.push_back(i);
            const double far = static_cast<double>(hits[i * 4 + 1] / opacity[i]) * 1000.0;
            const double depth = rayleigh * layer_depth(3.0, up, far, a.rayleigh_height) + aerosol * layer_depth(3.0, up, far, a.mie_height);
            off.push_back(std::fabs(static_cast<double>(air[i * 4 + 1] / opacity[i]) - std::exp(-depth)));
        }
        JAGE_CHECK(clouds.size() > 20000);
        if (clouds.size() < 100) return;
        std::nth_element(off.begin(), off.begin() + static_cast<std::ptrdiff_t>(off.size() / 2), off.end());
        const double apart = off[off.size() / 2];
        std::printf("    %s: %zu cloud pixels, the air in front of them lets %.3f more or less through than the medium does (the median)\n", c.name, clouds.size(), apart);
        JAGE_CHECK(apart < 0.03);
        for (const double hours : {12.0, 17.0}) {
            std::vector<float> clear, clouded;
            if (!frame(c, hours, 0, nullptr, wk::CloudDebug::Off, clear) || !frame(c, hours, 0.3f, nullptr, wk::CloudDebug::Off, clouded)) return;
            std::vector<std::pair<double, double>> light;
            for (const std::size_t i : clouds) light.emplace_back(static_cast<double>(luminance(&clouded[i * 4])), static_cast<double>(luminance(&clear[i * 4])));
            const std::size_t tenth = light.size() / 10;
            std::nth_element(light.begin(), light.begin() + static_cast<std::ptrdiff_t>(tenth), light.end());
            double cloud = 0, behind = 0;
            for (std::size_t k = 0; k < tenth; ++k) { cloud += light[k].first; behind += light[k].second; }
            std::printf("    %s at %.0f:00: the clouds' darkest tenth has %.3f of the light of the clear sky behind it\n", c.name, hours, cloud / std::max(behind, 1e-9));
            JAGE_CHECK(behind > 0 && cloud > 0.35 * behind);
        }
    }
}

// Bug: under broken cover the clouds' edges rose over a fifth of a kilometre alike all around, the outline of a balloon. The opacity's 10 to 90
// percent rise along the rows, its median: 18 pixels before and 11 after in the port.
JAGE_TEST(cloud_broken, the_clouds_edges_rise_within_a_real_clouds_rim) {
    Rig rig;
    if (!rig.open("weather-cloud-broken-edge-test")) return;
    if (!jage::jobs::started()) jage::jobs::start(0);
    BrokenView v;
    JAGE_CHECK(broken_view(rig, false, false, v));
    if (v.opacity.empty()) return;
    constexpr int kReach = 40;
    std::vector<int> rise;
    for (std::uint32_t y = 0; y < kBrokenRows; ++y) {
        const float* o = &v.opacity[std::size_t{y} * 1280];
        for (int x = 1; x + 1 < 1280; ++x) {
            if ((o[x] < 0.5f) == (o[x + 1] < 0.5f)) continue;
            const int step = o[x + 1] > o[x] ? 1 : -1;
            int low = x, high = x;
            while (low > 0 && low < 1279 && o[low] > 0.1f && std::abs(low - x) < kReach) low -= step;
            while (high > 0 && high < 1279 && o[high] < 0.9f && std::abs(high - x) < kReach) high += step;
            if (std::abs(low - x) < kReach && std::abs(high - x) < kReach) rise.push_back(std::abs(high - low));
        }
    }
    JAGE_CHECK(rise.size() > 300);
    if (rise.empty()) return;
    std::sort(rise.begin(), rise.end());
    const int median = rise[rise.size() / 2];
    std::printf("    %zu edges, the opacity's 10 to 90 percent rise: median %d pixels, a quarter under %d, a quarter over %d\n", rise.size(), median, rise[rise.size() / 4], rise[rise.size() * 3 / 4]);
    JAGE_CHECK(median >= 3 && median < 15);
}

namespace {
// a frame's row (or column) patterns: `pairing` the mean step from an even index to the next over the one from an odd index, `alternation` the
// mean step to the next row over the one to the row after it, `lift` how much brighter the odd indices are than their neighbours, over the mean light
struct RowPattern { double pairing = 1, alternation = 1, lift = 0; };
RowPattern row_pattern(const std::vector<float>& px, std::uint32_t w, std::uint32_t h, bool rows) {
    const std::uint32_t n = rows ? h : w, m = rows ? w : h;
    const auto at = [&](std::uint32_t a, std::uint32_t b) { return static_cast<double>(luminance(texel(px, w, rows ? b : a, rows ? a : b))); };
    double step[2] = {0, 0}, second = 0, odd = 0, mean = 0;
    std::uint64_t count[2] = {0, 0};
    for (std::uint32_t a = 1; a + 1 < n; ++a)
        for (std::uint32_t b = 0; b < m; ++b) {
            const double before = at(a - 1, b), here = at(a, b), after = at(a + 1, b);
            step[a & 1u] += std::fabs(here - after);
            ++count[a & 1u];
            second += std::fabs(before - after);
            odd += ((a & 1u) != 0 ? 1.0 : -1.0) * (here - 0.5 * (before + after));
            mean += here;
        }
    const double even_step = step[0] / static_cast<double>(std::max<std::uint64_t>(count[0], 1)), odd_step = step[1] / static_cast<double>(std::max<std::uint64_t>(count[1], 1));
    RowPattern r;
    if (odd_step > 0) r.pairing = even_step / odd_step;
    if (second > 0) r.alternation = (step[0] + step[1]) / second;
    if (mean > 0) r.lift = odd / mean;
    return r;
}
}  // namespace

// Bug: a cloud still from below paired its rows, the steps from even to odd rows apart from those from odd to even ones (1.26): the light march's
// jitter stepped every frame, a pixel's own samples come every fourth. The march at full resolution is the reference.
JAGE_TEST(cloud_rows, the_reconstruction_leaves_no_row_pattern) {
    Rig rig;
    if (!rig.open("weather-cloud-rows-test")) return;
    constexpr std::uint32_t kDivisor[3] = {1, 2, 4};
    rn::RenderSettings s = small(960, 540, 40);
    s.cloud_cirrus = false;
    e::World w;
    const wk::StageEntities st = cloud_stage(rig, w, wk::CaptureWeather::Scattered, 2.0f, 89.0f);
    wk::Weather& we = *w.get<wk::Weather>(st.weather);
    wk::make_custom(we);
    we.cloud_coverage = 0.75f;  // the preset's clouds leave the zenith free
    // the clouds alone: a zenith's sky changes by less than a half float's step from row to row, and that rounding has a pattern of its own
    w.get<rn::Camera>(st.camera)->layers = 0;
    w.get<rn::Camera>(st.camera)->clear_flags = rn::CameraClearFlags::SolidColor;
    w.get<rn::Camera>(st.camera)->clear_color = jage::schema::Color{0, 0, 0, 1};
    RowPattern pattern[3][2];
    std::vector<float> full;
    for (std::size_t k = 0; k < 3; ++k) {
        s.clouds_full_resolution = k == 0;
        s.cloud_march_divisor = k == 0 ? 0 : kDivisor[k];
        std::vector<float> px;
        JAGE_CHECK(converged(rig, w, s, px));
        if (px.empty()) return;
        if (k == 0) full = px;
        // a sky without a cloud is the same picture at every resolution
        else JAGE_CHECK(px != full);
        for (std::size_t a = 0; a < 2; ++a) pattern[k][a] = row_pattern(px, s.width, s.height, a == 0);
        std::printf("    a march texel of %u: pairing rows %.4f, columns %.4f; alternation %.4f, %.4f; the odd ones' lift %.5f, %.5f\n", kDivisor[k],
                    pattern[k][0].pairing, pattern[k][1].pairing, pattern[k][0].alternation, pattern[k][1].alternation, pattern[k][0].lift, pattern[k][1].lift);
    }
    for (std::size_t k = 1; k < 3; ++k)
        for (std::size_t a = 0; a < 2; ++a) JAGE_CHECK(std::fabs(pattern[k][a].pairing - 1.0) < 0.04);
    for (std::size_t a = 0; a < 2; ++a) JAGE_CHECK(pattern[1][a].alternation < pattern[0][a].alternation * 1.15);
}

// Acceptance: Weather.cloud_light multiplies the volumetric clouds' own light: 0.5 halves it on the cloud pixels and leaves the
// clear sky's pixels their bits; the default 1 is the picture without the field.
JAGE_TEST(cloud_light_scale, the_clouds_light_halves_and_the_clear_sky_keeps_its_bits) {
    const struct Release { ~Release() { g_cloud.reset(); } } release;  // its own ctest entry: the shared renderer goes with it
    CloudShared* shared = cloud_shared();
    if (shared == nullptr) return;
    Rig& rig = shared->rig;
    const auto frame = [&](float scale, std::vector<float>& px) {
        e::World w;
        FloodView v;
        v.background = kBlack;
        const wk::StageEntities st = flood_world(rig, w, v);
        w.get<wk::Weather>(st.weather)->cloud_light = scale;
        wk::set_cloud_debug(*rig.rnd, wk::CloudDebug::OwnLight);
        const bool ok = converged(rig, w, flood_settings(), px);
        wk::set_cloud_debug(*rig.rnd, wk::CloudDebug::Off);
        return ok;
    };
    std::vector<float> one, half;
    JAGE_CHECK(frame(1.0f, one) && frame(0.5f, half));
    const std::vector<float>& before = cloud_frame(*shared, CloudFrame::OwnLight);
    if (one.empty() || half.empty() || before.empty()) return;
    // the field at 1 draws the suite's own-light frame without it
    JAGE_CHECK(std::memcmp(one.data(), before.data(), one.size() * sizeof(float)) == 0);
    double worst = 0;
    std::size_t clouds = 0, clear = 0, clear_same = 0;
    for (std::uint32_t y = 0; y < 430; ++y)
        for (std::uint32_t x = 0; x < 1280; ++x) {
            const float a = luminance(texel(one, 1280, x, y)), b = luminance(texel(half, 1280, x, y));
            if (a == 0.0f) { ++clear; clear_same += std::memcmp(texel(one, 1280, x, y), texel(half, 1280, x, y), 16) == 0 ? 1u : 0u; continue; }
            if (a < 0.05f) continue;
            worst = std::max(worst, static_cast<double>(std::fabs(b / a - 0.5f)));
            ++clouds;
        }
    std::printf("    %zu cloud pixels: half the light within %.4f; %zu clear sky pixels, %zu with their bits\n", clouds, worst, clear, clear_same);
    JAGE_CHECK(clouds > 20000 && worst < 0.003 && clear > 10000 && clear_same == clear);
}

namespace {
// the attract tour's flight: from 60 m it rises to 600 m while travelling a kilometre in three seconds, then flies on at 600 m
void tour(e::World& w, const wk::StageEntities& st, std::uint32_t frame) {
    const float t = std::min(1.0f, static_cast<float>(frame) / 180.0f), ease = t * t * (3.0f - 2.0f * t);
    const float x = 1000.0f * ease + (frame > 180 ? 5.5f * static_cast<float>(frame - 180) : 0.0f);
    w.get<Transform>(st.camera)->position = {x, 60.0f + 540.0f * ease, 0};
    w.get<Transform>(st.camera)->rotation = look_along({0.8f, -0.25f, -0.55f});
}
// the tablet's keys: medium tier, the march at a quarter in 24 steps, the history at half
rn::RenderSettings tablet(std::uint32_t frame, bool gpu = false) {
    rn::RenderSettings s = small(820, 614, static_cast<float>(frame) / 60.0f);
    s.msaa = 2;
    s.environment_amortised = true;
    s.water_weather_tier = rn::WaterWeatherTier::Medium;
    s.cloud_march_divisor = 4;
    s.cloud_march_steps = 24;
    s.cloud_history_divisor = 2;
    s.sky_gpu_tables = gpu;  // without it the CPU path's cadence
    return s;
}
struct TourFrame {
    double ms = 0, wait_ms = 0, gpu_ms = 0;
    bool baked = false, switched = false, gpu = false, pending = false;
    std::uint32_t builds = 0, waits = 0, hits = 0, yields = 0, gpu_builds = 0, stair_builds = 0, stair_waits = 0;
    float altitude = 0;
};
// the frame thread's time per frame at 60 Hz, frames in flight as a player has them (no read back)
std::vector<TourFrame> fly(Rig& rig, e::World& w, const wk::StageEntities& st, std::uint32_t frames, bool gpu = false) {
    std::vector<TourFrame> out;
    jage::rhi::Device& dev = *rig.dev;
    jage::rhi::TextureDesc td;
    td.width = 820;
    td.height = 614;
    td.format = jage::rhi::Format::RGBA16Float;
    td.usage = jage::rhi::TextureUsage::CopyDest | jage::rhi::TextureUsage::CopySource;
    td.name = "weather-tour-target";
    const jage::rhi::TextureHandle target = dev.create_texture(td);
    jage::rendergraph::Graph graph(dev);
    wk::RenderStats last = wk::render_stats(*rig.rnd);
    std::uint32_t stair_builds = wk::tables_built_in_frame(), stair_waits = wk::tables_waited_in_frame();
    const auto start = std::chrono::steady_clock::now();
    for (std::uint32_t f = 0; f < frames; ++f) {
        tour(w, st, f);
        std::this_thread::sleep_until(start + std::chrono::microseconds(16667) * f);
        const auto t0 = std::chrono::steady_clock::now();
        dev.begin_frame();
        graph.begin();
        const jage::rendergraph::TextureId id = graph.import_texture(target, jage::rhi::ResourceState::Common, "weather-tour-target");
        rig.rnd->render(w, graph, id, tablet(f, gpu));
        graph.export_resource(id, jage::rhi::ResourceState::Common);
        if (!graph.compile()) break;
        graph.execute();
        dev.end_frame();
        TourFrame fr;
        fr.ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        const wk::RenderStats now = wk::render_stats(*rig.rnd);
        fr.baked = rig.rnd->stats().environment_baked;
        fr.switched = rig.rnd->stats().environment_switched;
        fr.builds = now.table_builds - last.table_builds;
        fr.waits = now.table_blocking - last.table_blocking;
        fr.hits = now.table_hits - last.table_hits;
        fr.yields = now.table_yields - last.table_yields;
        fr.wait_ms = fr.waits > 0 ? now.table_wait_ms : 0.0;
        fr.altitude = now.table_altitude;
        fr.gpu = now.gpu_tables;
        fr.pending = now.table_pending;
        fr.gpu_builds = now.gpu_table_builds - last.gpu_table_builds;
        fr.gpu_ms = now.table_gpu_ms;
        fr.stair_builds = wk::tables_built_in_frame() - stair_builds;
        fr.stair_waits = wk::tables_waited_in_frame() - stair_waits;
        stair_builds = wk::tables_built_in_frame();
        stair_waits = wk::tables_waited_in_frame();
        last = now;
        out.push_back(fr);
    }
    dev.wait_idle();
    graph.release();
    dev.destroy(target);
    return out;
}
}  // namespace

// Acceptance: the tour's climb at 60 Hz on four workers with the tablet's keys waits for no sky-view table and bakes the environment only
// on the coarse steps (manual 38, "The table's cadence")
JAGE_TEST(sky_tour, the_tour_climb_on_four_workers_waits_for_no_table_and_bakes_on_coarse_steps) {
    if (!jage::jobs::started()) jage::jobs::start(4);
    Rig rig;
    if (!rig.open("weather-sky-tour-test")) return;
    e::World w;
    const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 17.68, wk::WeatherPreset::Clear, wk::CloudTier::Volumetric);
    harbour_sky(w, st);
    w.get<wk::Weather>(st.weather)->cloud_tier = wk::CloudTier::Auto;
    const std::vector<TourFrame> run = fly(rig, w, st, 360);
    const bool each = std::getenv("JAGE_SKY_TOUR_FRAMES") != nullptr;
    std::uint32_t bakes = 0, builds = 0, waits = 0, slow = 0, bake_starts = 0;
    double worst = 0, sum = 0;
    for (std::size_t i = 0; i < run.size(); ++i) {
        const TourFrame& f = run[i];
        if (each) std::printf("    F %zu %.2f ms baked %d switched %d builds %u waits %u (%.2f ms) yields %u hits %u table %.1f\n", i, f.ms, f.baked ? 1 : 0, f.switched ? 1 : 0, f.builds, f.waits, f.wait_ms, f.yields, f.hits, static_cast<double>(f.altitude));
        if (i < 30) continue;
        bakes += f.baked ? 1 : 0;
        bake_starts += f.baked && !run[i - 1].baked ? 1 : 0;
        builds += f.builds;
        waits += f.waits;
        slow += f.ms > 16.7 ? 1 : 0;
        worst = std::max(worst, f.ms);
        sum += f.ms;
    }
    std::printf("tour on %u workers, frames 30 to %zu: frame thread mean %.2f ms, worst %.2f ms, %u over 16.7 ms; %u tables built, %u waited for, %u bakes in %u frames\n", jage::jobs::worker_count(),
                run.size(), sum / static_cast<double>(run.size() - 30), worst, slow, builds, waits, bake_starts, bakes);
    // the climb from 60 to 600 m crosses the layer's scale heights at 150, 300, 450 and 600 m; under load late builds may skip intermediate steps
    JAGE_CHECK(run.size() == 360 && waits == 0 && builds >= 1 && bake_starts >= 1 && bake_starts <= 5);
}

// Acceptance: the same climb on the GPU path draws every frame from the GPU table, builds no CPU table, waits for none and makes no
// stair table in the frame, builds at most one GPU table a frame and bakes on the coarse steps as the CPU path does
JAGE_TEST(sky_tour, the_tour_climb_on_the_gpu_path_builds_no_cpu_table_and_waits_for_nothing) {
    if (!jage::jobs::started()) jage::jobs::start(4);
    Rig rig;
    if (!rig.open("weather-sky-tour-gpu-test")) return;
    e::World w;
    const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 17.68, wk::WeatherPreset::Clear, wk::CloudTier::Volumetric);
    harbour_sky(w, st);
    w.get<wk::Weather>(st.weather)->cloud_tier = wk::CloudTier::Auto;
    const std::vector<TourFrame> run = fly(rig, w, st, 360, true);
    std::uint32_t cpu_frames = 0, builds = 0, waits = 0, stairs = 0, pending = 0, most_gpu = 0, bake_starts = 0;
    double worst = 0, sum = 0, gpu_ms = 0;
    for (std::size_t i = 30; i < run.size(); ++i) {
        const TourFrame& f = run[i];
        cpu_frames += f.gpu ? 0 : 1;
        builds += f.builds;
        waits += f.waits;
        stairs += f.stair_builds + f.stair_waits;
        pending += f.pending ? 1 : 0;
        most_gpu = std::max(most_gpu, f.gpu_builds);
        bake_starts += f.baked && !run[i - 1].baked ? 1 : 0;
        worst = std::max(worst, f.ms);
        sum += f.ms;
        gpu_ms = std::max(gpu_ms, f.gpu_ms);
    }
    std::printf("GPU path tour, frames 30 to %zu: frame thread mean %.2f ms, worst %.2f ms, table GPU at most %.3f ms; %u frames off the GPU table, %u CPU tables, %u waits,"
                " %u stair tables in frame, at most %u GPU builds a frame, %u bakes\n",
                run.size(), sum / static_cast<double>(run.size() - 30), worst, gpu_ms, cpu_frames, builds, waits, stairs, most_gpu, bake_starts);
    JAGE_CHECK(run.size() == 360 && cpu_frames == 0 && builds == 0 && waits == 0 && pending == 0 && stairs == 0 && most_gpu <= 1 && bake_starts >= 3 && bake_starts <= 5);
}

namespace {
struct Climb { bool device = false, shadowed = false; Pop pop; double fade_ms = 0; std::uint32_t bakes = 0, tables = 0; float ms = 0; };
// `stops`: a third of the climb, its camera's exposure a whole stop on every 50 frames, the picture measured without it; `flight`: at the same
// speed over the land under scattered clouds of that tier instead
Climb climb(bool gpu, bool up, bool stops = false, const rn::WaterWeatherTier* flight = nullptr) {
    Climb out;
    Rig rig;
    if (!rig.open("weather-climb-test")) return out;
    out.device = true;
    out.shadowed = flight != nullptr && takes_cloud_shadows(rig);
    if (flight != nullptr && !out.shadowed) return out;
    e::World w;
    const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 10, wk::WeatherPreset::Clear, wk::CloudTier::Layer);
    const bool level = flight != nullptr;
    if (level) {
        wk::apply_capture_weather(*w.get<wk::Weather>(st.weather), wk::CaptureWeather::Scattered);
        w.get<wk::Weather>(st.weather)->cloud_tier = wk::CloudTier::Auto;
    }
    // a white box that climbs with the camera shows the ambient and the reflections alone
    rn::GpuMaterial white;
    white.sampler = rig.rnd->textures().sampler();
    white.base_color[0] = white.base_color[1] = white.base_color[2] = 0.8f;
    const std::uint32_t material = rig.rnd->materials().add("weather-test/climb-white", white, "Lit", false, false);
    const e::Entity box = w.create<Transform, rn::MeshRenderer>();
    w.get<Transform>(box)->scale = {4, 2, 1};
    rn::MeshRenderer& mr = *w.get<rn::MeshRenderer>(box);
    mr.mesh.id = 9000301;
    mr.material.id = 9000302;
    rig.rnd->bind_mesh(mr.mesh.id, rig.rnd->meshes().find("weather/cube"));
    rig.rnd->bind_material(mr.material.id, material);
    std::vector<float> px, last;
    std::vector<double> change;
    bool baked = false;
    // 12 to 3012 m at 50 m/s; a CPU rasteriser climbs over the first two steps only, and a flight at 300 m passes 625 m of land
    const std::uint32_t kStill = 90, kFrames = level || rig.dev->capabilities().software ? 750 : stops ? 1200 : 3600;
    const auto t0 = std::chrono::steady_clock::now();
    for (std::uint32_t f = 0; f < kStill + kFrames; ++f) {
        const float run = f < kStill ? 0.0f : 50.0f * static_cast<float>(f - kStill) / 60.0f, x = level ? run : 0.0f, y = level ? 300.0f : 12.0f + run;
        const float tilt = up ? 0.42f : -0.42f;
        const wk::Vec3 ahead{std::cos(tilt), std::sin(tilt), 0};
        w.get<Transform>(st.camera)->position = {x, y, 0};
        w.get<Transform>(st.camera)->rotation = look_along(ahead);
        w.get<Transform>(box)->position = {x + ahead.x * 6, y + ahead.y * 6 - (up ? 2.2f : 0.0f), ahead.z * 6};
        rn::RenderSettings s = small(160, 90, static_cast<float>(f) / 60.0f);
        s.environment_amortised = s.fixed_frames = true;
        s.sky_gpu_tables = gpu;
        if (level) s.water_weather_tier = *flight;
        const std::uint32_t turn = (f / 50) % 4;
        if (stops) w.get<wk::Sky>(st.sky)->exposure_ev100 = 15.0f - static_cast<float>(turn == 3 ? 1u : turn);
        if (!draw(rig, w, s, px)) return out;
        for (float& v : px) v /= rig.rnd->frame_pre_exposure();
        const bool now = rig.rnd->stats().environment_baked;
        if (f > kStill) {
            change.push_back(frame_change(last, px, s.width));
            if (level) JAGE_CHECK(wk::render_stats(*rig.rnd).cloud_shadow != 0);
            out.bakes += now && !baked ? 1 : 0;
        }
        baked = now;
        last = px;
    }
    out.ms = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - t0).count() / static_cast<float>(kStill + kFrames);
    out.tables = wk::render_stats(*rig.rnd).table_builds;
    out.fade_ms = wk::render_stats(*rig.rnd).table_fade_ms;
    out.pop = worst_pop(change);
    return out;
}
}  // namespace

// Bug: the sky's table on the CPU path and the ambient and reflections on both changed whole at every altitude step, so a climb popped at each.
// Acceptance: no frame of a climb from 12 to 3012 m changes the picture by more than three times the frames around it, a thousandth at least.
JAGE_TEST(sky_climb, no_frame_of_a_climb_pops) {
    for (const bool gpu : {true, false}) for (const bool up : {true, false}) {
        const Climb c = climb(gpu, up);
        if (!c.device) return;
        std::printf("climb, %s path, looking %s: the worst frame %zu changes %.3f%% of the picture, %.2f times the frames around it (%.3f%%), the largest change %.3f%%; %u bakes, %u CPU tables, %.2f ms a frame, %.3f ms the last step of a table's fade\n",
                    gpu ? "GPU" : "CPU", up ? "up" : "down", c.pop.frame, c.pop.worst_change * 100, c.pop.worst, c.pop.median * 100, c.pop.largest * 100, c.bakes, c.tables, static_cast<double>(c.ms), c.fade_ms);
        JAGE_CHECK(c.pop.worst > 0 && c.pop.worst < 3.0 && c.bakes >= 1 && c.bakes <= 16);
    }
}

// Bug: the clouds' shadow map took a new middle every 512 m, and the shadows on the land under a flight jumped with it.
// Acceptance: no frame of a flight at 300 m over 625 m of land changes the picture by more than three times the frames around it, at any tier
JAGE_TEST(sky_climb, no_frame_of_a_flight_over_land_pops) {
    for (const rn::WaterWeatherTier tier : {rn::WaterWeatherTier::Low, rn::WaterWeatherTier::Medium, rn::WaterWeatherTier::High}) {
        const Climb c = climb(true, false, false, &tier);
        if (!c.shadowed) return;
        std::printf("flight over land, tier %d: the worst frame %zu changes %.3f%% of the picture, %.2f times the frames around it (%.3f%%), the largest change %.3f%%; %.2f ms a frame\n", static_cast<int>(tier), c.pop.frame,
                    c.pop.worst_change * 100, c.pop.worst, c.pop.median * 100, c.pop.largest * 100, static_cast<double>(c.ms));
        JAGE_CHECK(c.pop.worst > 0 && c.pop.worst < 3.0);
    }
}

// Bug: a table of another whole stop ended the CPU path's fade at once, and a bake of one the ambient's and the reflections' on both paths.
// The same climb while the exposure passes a stop every 50 frames: without the exposure no frame changes the picture more than its neighbours
JAGE_TEST(sky_climb, no_frame_of_a_climb_pops_while_the_exposure_passes_its_stops) {
    for (const bool gpu : {true, false}) {
        const Climb c = climb(gpu, true, true);
        if (!c.device) return;
        std::printf("climb over stops, %s path: the worst frame %zu changes %.3f%% of the picture, %.2f times the frames around it (%.3f%%), the largest change %.3f%%; %u bakes, %u CPU tables\n",
                    gpu ? "GPU" : "CPU", c.pop.frame, c.pop.worst_change * 100, c.pop.worst, c.pop.median * 100, c.pop.largest * 100, c.bakes, c.tables);
        JAGE_CHECK(c.pop.worst > 0 && c.pop.worst < 3.0 && c.bakes >= 1);
    }
}

// A step of the altitude fades its bake in; a jump of the camera, of the sun and a cover's wait take the bake as soon as it is whole, and a
// jump back to a kept table shows it in that frame.
JAGE_TEST(sky_climb, a_jump_and_a_cover_take_the_new_sky_without_a_fade) {
    for (const bool gpu : {true, false}) {
        Rig rig;
        if (!rig.open("jage-weather-jump-test")) return;
        e::World w;
        const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 10, wk::WeatherPreset::Clear, wk::CloudTier::Layer);
        std::vector<float> px;
        std::uint32_t frame = 0;
        const auto step = [&] {
            rn::RenderSettings s = small(64, 36, static_cast<float>(frame++) / 60.0f);
            s.environment_amortised = s.fixed_frames = true;
            s.sky_gpu_tables = gpu;
            return draw(rig, w, s, px);
        };
        const auto at = [&](float y) { w.get<Transform>(st.camera)->position = {0, y, 0}; };
        // the frames from the change to a sky and an environment that are both whole
        const auto settle = [&](bool cover) -> std::uint32_t {
            const std::uint32_t before = rig.rnd->environment_change();
            for (std::uint32_t f = 1; f < 400; ++f) {
                if (cover) rig.rnd->stand_environment();
                if (!step()) return 0;
                if (rig.rnd->environment_change() != before && rig.rnd->environment_shown() == rig.rnd->environment_change() && !wk::render_stats(*rig.rnd).table_pending) return f;
            }
            return 400;
        };
        at(240);
        for (int i = 0; i < 90; ++i) if (!step()) { JAGE_CHECK(false); return; }
        at(300);
        for (int i = 0; i < 90; ++i) if (!step()) { JAGE_CHECK(false); return; }
        at(330);
        const std::uint32_t climbed = settle(false);
        at(1900);
        const std::uint32_t jumped = settle(false);
        const std::uint32_t hits = wk::render_stats(*rig.rnd).table_hits;
        at(330);
        JAGE_CHECK(step());
        const wk::RenderStats back = wk::render_stats(*rig.rnd);
        if (!gpu) JAGE_CHECK(back.table_hits == hits + 1 && !back.table_pending && back.table_altitude < 400);
        for (int i = 0; i < 90; ++i) if (!step()) { JAGE_CHECK(false); return; }
        w.get<wk::Sky>(st.sky)->time_of_day = 23;
        const std::uint32_t night = settle(false);
        at(300);
        for (int i = 0; i < 90; ++i) if (!step()) { JAGE_CHECK(false); return; }
        at(240);
        for (int i = 0; i < 90; ++i) if (!step()) { JAGE_CHECK(false); return; }
        at(180);
        const std::uint32_t covered = settle(true);
        std::printf("    %s path: %u frames to the new sky after a step of the altitude, %u after a jump, %u from day to night, %u under a cover\n", gpu ? "GPU" : "CPU", climbed, jumped, night, covered);
        JAGE_CHECK(climbed < 400 && jumped > 0 && night > 0 && covered > 0);  // the CPU table alone fades up to 240 frames
        JAGE_CHECK(jumped + 10 <= climbed && night + 10 <= climbed && covered + 10 <= climbed);
    }
}

// Bug: on the GPU path the bake key took the raw coarse altitude step, so a camera hovering at a step's boundary rebaked the environment
// at every crossing; the shown bake keeps its step until the camera is a quarter of it past, on both paths
JAGE_TEST(sky_sweep, a_camera_hovering_at_a_bake_step_on_the_gpu_path_bakes_once) {
    Rig rig;
    if (!rig.open("weather-sky-hover-test")) return;
    e::World w;
    const wk::StageEntities st = wk::build_stage(*rig.rnd, w, 17.68, wk::WeatherPreset::Clear, wk::CloudTier::Layer);
    harbour_sky(w, st);
    std::vector<float> px;
    std::uint32_t bake_starts = 0, gpu_frames = 0;
    bool baked_before = false;
    for (std::uint32_t f = 0; f < 120; ++f) {
        // a tenth of the layer's 150 m step about the 300 m boundary, a crossing every 10 frames
        const float y = 300.0f + 15.0f * std::sin(static_cast<float>(f) * static_cast<float>(kPi) / 10.0f + 0.5f);
        w.get<Transform>(st.camera)->position = {0, y, 0};
        w.get<Transform>(st.camera)->rotation = look_along({0.8f, -0.1f, -0.55f});
        rn::RenderSettings s = small(320, 180, static_cast<float>(f) / 60.0f);
        s.environment_amortised = true;
        s.sky_gpu_tables = true;
        JAGE_CHECK(draw(rig, w, s, px));
        const bool baked = rig.rnd->stats().environment_baked;
        bake_starts += baked && !baked_before ? 1 : 0;
        baked_before = baked;
        gpu_frames += wk::render_stats(*rig.rnd).gpu_tables ? 1 : 0;
    }
    std::printf("hovering about 300 m on the GPU path: %u bake starts in 120 frames, %u frames from the GPU table\n", bake_starts, gpu_frames);
    JAGE_CHECK(gpu_frames == 120 && bake_starts == 1);
}

namespace {
// every worker but the frame thread spins in a job until release: the pool runs none of the frame thread's queued jobs
class HeldWorkers {
public:
    [[nodiscard]] bool hold() {
        const unsigned others = jage::jobs::worker_count() - 1;
        for (unsigned i = 0; i < others; ++i)
            jage::jobs::run({"sky-held-worker", "weather", [this] { entered_.fetch_add(1); while (!open_.load()) std::this_thread::yield(); }, &held_});
        jage::test::HangDeadline wait(10.0);
        while (entered_.load() < others && wait.open()) std::this_thread::yield();
        return others >= 1 && entered_.load() == others;
    }
    void release() { open_ = true; }
    ~HeldWorkers() { open_ = true; jage::jobs::wait(held_); }
private:
    std::atomic<unsigned> entered_{0};
    std::atomic<bool> open_{false};
    jage::jobs::Counter held_;
};
// a rig and the harbour's sky with the camera at 60 m
struct SkyStage {
    Rig rig;
    e::World w;
    wk::StageEntities st;
    std::uint32_t frame = 0;
    std::vector<float> px;
    [[nodiscard]] bool open(const char* name) {
        if (!rig.open(name)) return false;
        st = wk::build_stage(*rig.rnd, w, 17.68, wk::WeatherPreset::Clear, wk::CloudTier::Layer);
        harbour_sky(w, st);
        w.get<Transform>(st.camera)->position = {0, 60, 0};
        return true;
    }
    [[nodiscard]] bool next() { return draw(rig, w, following(frame++), px); }
    [[nodiscard]] wk::RenderStats stats() const { return wk::render_stats(*rig.rnd); }
    // frames until the pending table has landed under a hang deadline; 0 when it did not
    std::uint32_t until_landed(double seconds = 30.0) {
        jage::test::HangDeadline wait(seconds);
        for (std::uint32_t f = 1; wait.open(); ++f) {
            if (!next()) return 0;
            if (!stats().table_pending) return f;
            std::this_thread::yield();
        }
        return 0;
    }
};
}  // namespace

// Acceptance: the start keeps db3db67a's wait: the first frame builds the table of 2 m (no camera yet), the first table of the real camera
// is waited for at its frame, and from then on no frame waits for the pool (manual 38, "The table's cadence")
JAGE_TEST(sky_tour, the_first_table_of_a_real_camera_is_waited_for_and_no_later_one) {
    if (!jage::jobs::started()) jage::jobs::start(4);
    SkyStage s;
    if (!s.open("weather-sky-start-test")) return;
    s.w.set_enabled(s.st.camera, false);
    JAGE_CHECK(s.next());
    JAGE_CHECK(s.stats().table_blocking == 1 && s.stats().table_altitude == 2.0f);
    s.w.set_enabled(s.st.camera, true);
    HeldWorkers held;
    JAGE_CHECK(held.hold());
    bool start = true;
    for (std::uint32_t f = 2; f <= 17; ++f) {
        JAGE_CHECK(s.next());
        const wk::RenderStats rs = s.stats();
        start = start && rs.table_blocking == 1 && rs.table_pending && rs.table_altitude == 2.0f;
    }
    JAGE_CHECK(start && s.next());
    const wk::RenderStats due = s.stats();
    std::printf("start: frame 18 shows the table of %.1f m, %u tables waited for, %u late\n", static_cast<double>(due.table_altitude), due.table_blocking, due.table_late);
    JAGE_CHECK(due.table_blocking == 2 && !due.table_pending && due.table_altitude == 37.5f && due.table_late == 0);
    s.w.get<Transform>(s.st.camera)->position = {0, 905, 555};
    bool kept = true;
    for (std::uint32_t f = 1; f <= 16 + 24; ++f) {
        JAGE_CHECK(s.next());
        kept = kept && s.stats().table_blocking == 2 && s.stats().table_altitude == 37.5f;
    }
    JAGE_CHECK(kept && s.stats().table_late == 1);
    held.release();
    JAGE_CHECK(s.until_landed() >= 1);
    JAGE_CHECK(s.stats().table_altitude == 900.0f && s.stats().table_blocking == 2);
}

// Acceptance: with every worker but the frame thread held, frames that follow each other never wait for the table of a new altitude; the
// last table shows until the pool has finished the new one, which lands at the first frame after that (manual 38, "The table's cadence")
JAGE_TEST(sky_tour, a_held_pool_makes_no_frame_wait_and_the_table_lands_late) {
    if (!jage::jobs::started()) jage::jobs::start(4);
    SkyStage s;
    if (!s.open("weather-sky-held-test")) return;
    JAGE_CHECK(s.next());
    JAGE_CHECK(s.until_landed() >= 1);
    const wk::RenderStats before = s.stats();
    JAGE_CHECK(!before.table_pending);
    HeldWorkers held;
    JAGE_CHECK(held.hold());
    s.w.get<Transform>(s.st.camera)->position = {0, 905, 555};
    constexpr std::uint32_t kHeld = 16 + 24;
    double worst = 0;
    bool kept = true;
    for (std::uint32_t f = 1; f <= kHeld; ++f) {
        const auto t0 = std::chrono::steady_clock::now();
        JAGE_CHECK(s.next());
        worst = std::max(worst, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
        const wk::RenderStats rs = s.stats();
        kept = kept && rs.table_blocking == before.table_blocking && rs.table_altitude == before.table_altitude && rs.table_pending;
    }
    const wk::RenderStats late = s.stats();
    held.release();
    const std::uint32_t landed = s.until_landed();
    const wk::RenderStats after = s.stats();
    std::printf("held pool: %u frames held, worst frame %.2f ms, the table %u frames late; it showed %u frames after the workers ran again\n", kHeld, worst, late.table_late_frames,
                landed);
    // the build starts in the first held frame (upcoming_camera reads this frame's camera), its frame is 16 later
    JAGE_CHECK(kept && late.table_late == before.table_late + 1 && late.table_late_frames == kHeld - 16 && late.table_wait_worst_ms == before.table_wait_worst_ms);
    JAGE_CHECK(landed >= 1 && after.table_altitude == 900.0f && after.table_blocking == before.table_blocking && after.table_builds == before.table_builds + 1);
}

// A pool of one worker, the frame thread, finishes every table at its frame: no other worker would take its rows (manual 38, "The table's cadence")
JAGE_TEST(sky_tour, a_pool_of_one_worker_finishes_every_table_at_its_frame) {
    const unsigned workers = jage::jobs::started() ? jage::jobs::worker_count() : 0;
    jage::jobs::stop();
    jage::jobs::start(1);
    {
        SkyStage s;
        if (s.open("weather-sky-one-worker-test")) {
            s.w.set_enabled(s.st.camera, false);
            JAGE_CHECK(s.next());
            s.w.set_enabled(s.st.camera, true);
            const std::uint32_t first = s.until_landed();
            s.w.get<Transform>(s.st.camera)->position = {0, 905, 555};
            JAGE_CHECK(s.next());
            const std::uint32_t second = s.until_landed();
            std::printf("one worker: the table of the start camera showed %u frames after the first, the one of 905 m %u frames after the move's first; %u late\n", first, second,
                        s.stats().table_late);
            // the start camera's build begins in the first frame after enable (16 frames later = 17th call); the move's begins in s.next() (16 frames later)
            JAGE_CHECK(first == 17 && second == 16 && s.stats().table_altitude == 900.0f && s.stats().table_late == 0);
        }
    }
    jage::jobs::stop();
    if (workers != 0) jage::jobs::start(workers);
}

JAGE_TEST(regions, moving_the_camera_drives_sky_fog_sun_and_post_without_editing_the_world) {
    const auto* type = jage::schema::find_type("EnvironmentRegion");
    JAGE_CHECK(type != nullptr);
    if (!type) return;
    jage::spline::link_spline_components();
    Rig rig;
    if (!rig.open("jage-region-test")) return;
    e::World world;
    const auto stage = wk::build_stage(*rig.rnd, world, 12, wk::WeatherPreset::Clear, wk::CloudTier::Layer);
    auto settings = small(64, 36, 0);
    settings.post = true;
    world.get<rn::Camera>(stage.camera)->post_processing = true;
    const auto entity = world.create<Transform, jage::spline::Spline>();
    JAGE_CHECK(world.add(entity, type->hash));
    auto& polygon = *world.get<jage::spline::Spline>(entity);
    polygon.points = {{-10,0,-10},{10,0,-10},{10,0,10},{-10,0,10}};
    polygon.closed = true;
    polygon.tension = 0;
    json::Value look;
    json::ParseError error;
    std::vector<jage::schema::Issue> issues;
    JAGE_CHECK(json::parse(R"({"blend":4,"time_of_day":8,"sun_azimuth":30,"sun_light_scale":0,"ambient_scale":0.5,"fog_density":0.002,"exposure":2,"profile":"123"})", look, error));
    JAGE_CHECK(jage::schema::from_json(*type, look, world.get(entity, type->hash), issues));
    rn::VolumeProfile profile;
    profile.settings.color_adjustments.contrast = {40, true};
    rig.rnd->volumes().bind_profile(123, profile);
    const auto check = [&](float x, float share) {
        world.get<Transform>(stage.camera)->position = {x, 2, 0};
        std::vector<float> pixels;
        JAGE_CHECK(draw(rig, world, settings, pixels));
        const auto& frame = rig.rnd->frame_override();
        const auto& grade = rig.rnd->post_settings().color_adjustments;
        JAGE_CHECK(frame.active && frame.sky && frame.fog && frame.light);
        JAGE_CHECK(std::fabs(frame.fog_density - (0.00015f + 0.00185f * share)) < 1e-7f);
        JAGE_CHECK(grade.post_exposure.value == 2 * share && grade.contrast.value == 40 * share);
        JAGE_CHECK((frame.light_intensity == 0) == (share == 1));
        JAGE_CHECK(frame.ambient_scale == 1 - share * 0.5f);
        wk::Sky local;
        local.sun_azimuth = 30;
        if (share == 1) JAGE_CHECK(std::fabs(frame.light_direction[0] + wk::sun_direction(local, 8).x) < 1e-5f);
        JAGE_CHECK(wk::find_sky(world)->time_of_day == 12 && wk::find_weather(world)->preset == wk::WeatherPreset::Clear);
    };
    check(15, 0);
    check(10, 0.5f);
    check(0, 1);
    check(10, 0.5f);
    const auto zone = zone_box(world, {0, 0, 0}, {40, 40, 40}, 2, *world.get<wk::Weather>(stage.weather));
    world.get<wk::WeatherZone>(zone)->sun_light_scale = 0.5f;
    auto& place = *world.get<wk::Sky>(stage.sky);
    place.sun_by_location = true;
    place.latitude = 47.3f;
    place.day_of_year = 172;
    world.get<Transform>(stage.camera)->position = {0, 2, 0};
    for (const bool mirror : {false, true}) {
        place.mirror_east = mirror;
        std::vector<float> pixels;
        JAGE_CHECK(draw(rig, world, settings, pixels));
        const auto& frame = rig.rnd->frame_override();
        const auto sun = wk::sun_direction(place, 8);
        JAGE_CHECK(std::fabs(frame.light_direction[0] + sun.x) < 1e-5f && std::fabs(frame.light_direction[2] + sun.z) < 1e-5f);
        const auto axis = frame.skybox.color("_StarAxis");
        JAGE_CHECK(axis[1] > 0.73f && axis[2] < -0.67f && frame.skybox.number("_StarAngle") == (mirror ? 120.0f : -120.0f));
    }
    place.sun_by_location = false;
    world.destroy(zone);
    world.set_enabled(entity, false);
    check(0, 0);
}

JAGE_TEST(regions, each_post_override_keeps_its_family_share_at_a_shared_edge) {
    const auto* type = jage::schema::find_type("EnvironmentRegion");
    JAGE_CHECK(type != nullptr);
    if (!type) return;
    jage::spline::link_spline_components();
    e::World world;
    rn::VolumeStack stack;
    rn::VolumeProfile base, left, right;
    base.settings.color_adjustments.contrast = {10, true};
    left.settings.color_adjustments.contrast = {40, true};
    right.settings.color_adjustments.saturation = {-30, true};
    stack.bind_profile(1, base);
    stack.bind_profile(2, left);
    stack.bind_profile(3, right);
    const auto global = world.create<Transform, rn::Volume>();
    world.get<rn::Volume>(global)->global = true;
    world.get<rn::Volume>(global)->profile.id = 1;
    const auto add = [&](float x, const char* text) {
        const auto entity = world.create<Transform, jage::spline::Spline>();
        JAGE_CHECK(world.add(entity, type->hash));
        world.get<Transform>(entity)->position.x = x;
        auto& outline = *world.get<jage::spline::Spline>(entity);
        outline.closed = true;
        outline.tension = 0;
        outline.points = {{-10,0,-10},{10,0,-10},{10,0,10},{-10,0,10}};
        json::Value look;
        json::ParseError error;
        std::vector<jage::schema::Issue> issues;
        JAGE_CHECK(json::parse(text, look, error) && jage::schema::from_json(*type, look, world.get(entity, type->hash), issues));
    };
    add(-10, R"({"priority":1,"profile":"2"})");
    add(10, R"({"priority":2,"profile":"3"})");
    const auto grade = stack.evaluate(world, {0, 0, 0}).color_adjustments;
    JAGE_CHECK(std::fabs(grade.contrast.value - 20) < 1e-5f && std::fabs(grade.saturation.value + 20) < 1e-5f);
}

JAGE_TEST(regions, a_viewer_relative_fog_layer_follows_the_camera_up_to_six_hundred_metres) {
    const auto* type = jage::schema::find_type("EnvironmentRegion");
    JAGE_CHECK(type != nullptr);
    if (!type) return;
    jage::spline::link_spline_components();
    e::World world;
    const auto entity = world.create<Transform, jage::spline::Spline>();
    JAGE_CHECK(world.add(entity, type->hash));
    auto& shape = *world.get<jage::spline::Spline>(entity);
    shape.closed = true;
    shape.tension = 0;
    shape.points = {{-10,0,-10},{10,0,-10},{10,0,10},{-10,0,10}};
    json::Value look;
    json::ParseError error;
    std::vector<jage::schema::Issue> issues;
    JAGE_CHECK(json::parse(R"({"fog_layer_at_viewer":true,"fog_layer_density":0.001,"fog_layer_height":150,"fog_density":0})", look, error));
    JAGE_CHECK(jage::schema::from_json(*type, look, world.get(entity, type->hash), issues));
    const auto sample = [&](float y) { return wk::resolve(world, 0, 60, {0, y, 0}); };
    for (float y : {0.0f, 90.0f, 348.0f, 600.0f})
        JAGE_CHECK(std::fabs(wk::fog_extinction_at(sample(y), y) - 0.001f) < 1e-8f);
    JAGE_CHECK(sample(900).fog_layer_density == sample(600).fog_layer_density);
    JAGE_CHECK(sample(-30).fog_layer_density == sample(0).fog_layer_density);
}

JAGE_TEST(regions, a_walk_across_a_band_changes_the_air_in_stairs_and_the_light_every_frame) {
    const auto* type = jage::schema::find_type("EnvironmentRegion");
    JAGE_CHECK(type != nullptr);
    if (!type) return;
    jage::spline::link_spline_components();
    Rig rig;
    if (!rig.open("jage-region-walk")) return;
    e::World world;
    const auto stage = wk::build_stage(*rig.rnd, world, 12, wk::WeatherPreset::Clear, wk::CloudTier::Layer);
    const auto entity = world.create<Transform, jage::spline::Spline>();
    JAGE_CHECK(world.add(entity, type->hash));
    auto& polygon = *world.get<jage::spline::Spline>(entity);
    polygon.points = {{-10,0,-10},{10,0,-10},{10,0,10},{-10,0,10}};
    polygon.closed = true;
    polygon.tension = 0;
    json::Value look;
    json::ParseError error;
    std::vector<jage::schema::Issue> issues;
    JAGE_CHECK(json::parse(R"({"blend":4,"turbidity":3,"fog_density":0.002,"ambient_scale":0.5,"fog_layer_at_viewer":true,"fog_layer_density":0.001})", look, error));
    JAGE_CHECK(jage::schema::from_json(*type, look, world.get(entity, type->hash), issues));
    int air = 0, light = 0;
    float last_air = -1, last_light = -1;
    for (int i = 0; i <= 96; ++i) {
        const float t = static_cast<float>(i) / 96;
        world.get<Transform>(stage.camera)->position = {12.0f - 4.0f * t, 2.0f + 0.5f * t, 0};
        std::vector<float> pixels;
        JAGE_CHECK(draw(rig, world, small(32, 18, static_cast<float>(i) / 60), pixels));
        const auto& frame = rig.rnd->frame_override();
        air += frame.fog_air[3] != last_air;
        light += frame.ambient_scale != last_light;
        last_air = frame.fog_air[3];
        last_light = frame.ambient_scale;
    }
    JAGE_CHECK(air >= 20 && air <= static_cast<int>(wk::kTransitionSteps) + 1);
    JAGE_CHECK(light > 90);
}

// The fog layer, a zone's fog, the volumetric clouds with their shadow map and the shafts stay where they are across a Flat origin's move.
JAGE_TEST(fog_layer, fog_layer_zone_and_clouds_stay_invariant_across_a_flat_origin_shift) {
    struct Case { const char* name; LayerLook look; wk::Vec3 eye, forward; double y; };
    Case cases[4];
    cases[0] = {"fog", {}, {0, 40, 2000}, {0, -0.05f, -1}, 40.0};
    cases[0].look.layer = 0.0039f;
    cases[0].look.zone = true;
    cases[1] = {"clouds", {}, {0, 40, 2000}, {0, 0.35f, -1}, 600.0};
    cases[1].look.coverage = 0.55f;
    cases[1].look.tier = wk::CloudTier::Volumetric;
    cases[1].look.tower = false;
    cases[2] = cases[1];
    cases[2].name = "layer";
    cases[2].look.tier = wk::CloudTier::Layer;
    // a zone's fog before the march's clouds, the move longer than the zone is high above the camera
    cases[3] = cases[1];
    cases[3].y = 1500.0;
    cases[3].name = "clouds with a zone";
    cases[3].look.layer = 0.0039f;
    cases[3].look.zone = true;
    for (const Case& c : cases) {
        Rig rig;
        if (!rig.open("weather-fog-flat-origin-shift")) return;
        const rn::RenderSettings s = small(128, 72, 3);
        e::World w;
        layer_world(rig, w, c.look, c.eye, c.forward);
        const e::Entity origin = wk::test::flat_origin(w);
        std::vector<float> before, after;
        JAGE_CHECK(converged(rig, w, s, before) && !before.empty());
        wk::test::move_flat_origin(w, origin, {517.0, c.y, -313.0});
        JAGE_CHECK(converged(rig, w, s, after) && after.size() == before.size());
        double apart = 0.0, whole = 0.0;
        for (std::size_t i = 0; i < before.size(); ++i) {
            if (i % 4 == 3) continue;
            apart += std::fabs(static_cast<double>(before[i]) - static_cast<double>(after[i]));
            whole += std::fabs(static_cast<double>(before[i]));
        }
        std::printf("    %s across a shift of (517, %.0f, -313): %.6f of the light apart\n", c.name, c.y, apart / std::max(whole, 1e-6));
        JAGE_CHECK(whole > 0 && apart < 0.003 * whole);
    }
}
