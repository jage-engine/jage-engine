#include "jage/renderer/scene_clipmap_scene.hpp"
// The lamps in the fog (manual 15, "Lights in the fog").
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "scenes/fog_lights_scene.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/renderer/math.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/renderer/scene_clipmap.hpp"
#include "jage/scene/components.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"

namespace rn = jage::renderer;

namespace {
jage::rhi::Device* native() {
    static std::unique_ptr<jage::rhi::Device> device = jage::test::try_create_native_device("fog-light-tests", true);
    if (device && !jage::jobs::started()) jage::jobs::start();
    return device && rn::fog_lights_capable(*device) ? device.get() : nullptr;
}

struct Stage {
    std::unique_ptr<rn::Renderer> renderer;
    jage::ecs::World world;
    rn::FogLightStage at;
    rn::RenderSettings settings = rn::test_scene_settings();
    std::vector<float> px;
    explicit Stage(rn::FogLightScene kind = rn::FogLightScene::Wall) {
        renderer = std::make_unique<rn::Renderer>(*native());
        std::string error;
        const bool ok = renderer->init(error) && rn::build_fog_light_scene(*renderer, world, kind, at, error);
        if (!ok) std::printf("    %s\n", error.c_str());
        JAGE_CHECK(ok);
        settings.width = 192; settings.height = 108; settings.msaa = 1; settings.post = false; settings.fog_lights = rn::FogLightsMode::On;
    }
    bool draw(int frames = 1) {
        std::string error;
        bool ok = true;
        for (int i = 0; i < frames && ok; ++i) ok = renderer->render_to_float(world, settings, px, error);
        if (!ok) std::printf("    %s\n", error.c_str());
        return ok;
    }
    template <typename T> T& of(jage::ecs::Entity e) { world.advance_tick(); return *world.get<T>(e); }
    // the green of a point's pixel, the camera at the origin along -z with 60 degrees up and down
    [[nodiscard]] float seen(float x, float y, float z) const {
        const float half = 0.57735027f, h = static_cast<float>(settings.height), w = static_cast<float>(settings.width);
        const int col = static_cast<int>((x / (-z * half * w / h) * 0.5f + 0.5f) * w), row = static_cast<int>((0.5f - y / (-z * half) * 0.5f) * h);
        return px[(static_cast<std::size_t>(row) * settings.width + static_cast<std::size_t>(col)) * 4 + 1];
    }
};
}  // namespace

JAGE_TEST(foglights, the_tiers_grids_and_lamp_limits) {
    const rn::FogLightsGrid high = rn::fog_lights_grid(2), medium = rn::fog_lights_grid(1), low = rn::fog_lights_grid(0);
    JAGE_CHECK(high.width == 128 && high.height == 72 && high.slices == 64 && medium.width == 80 && medium.height == 45 && medium.slices == 32 && low.froxels() == 0);
    JAGE_CHECK(rn::fog_lights_limit(2) == 8 && rn::fog_lights_limit(1) == 4 && rn::fog_lights_limit(0) == 0);
}

JAGE_TEST(foglights, a_wall_blocks_the_beam_and_off_is_the_fog_of_before) {
    if (native() == nullptr) return;
    Stage s;
    JAGE_CHECK(s.draw());
    const float before = s.seen(-3, 0, -10), behind = s.seen(3, 0, -10);
    std::printf("    before the wall %.5f, behind it %.7f\n", static_cast<double>(before), static_cast<double>(behind));
    JAGE_CHECK(s.renderer->stats().fog_lights.slices == 64 && before > 0.0005f && behind < 0.01f * before);
    s.settings.water_weather_tier = rn::WaterWeatherTier::Medium;
    JAGE_CHECK(s.draw() && s.renderer->stats().fog_lights.slices == 32);
    JAGE_CHECK(std::abs(s.seen(-3, 0, -10) - before) < 0.25f * before && s.seen(3, 0, -10) < 0.02f * before);
    // off and Low draw the frame a renderer without the lamps in its fog draws, bit for bit
    s.settings.water_weather_tier = rn::WaterWeatherTier::Low;
    JAGE_CHECK(s.draw() && s.renderer->stats().fog_lights.slices == 0);
    const std::vector<float> low = s.px;
    s.settings.water_weather_tier = rn::WaterWeatherTier::Auto;
    s.settings.fog_lights = rn::FogLightsMode::Off;
    JAGE_CHECK(s.draw() && s.renderer->stats().fog_lights.slices == 0 && s.px == low);
    JAGE_CHECK(s.seen(-3, 0, -10) == 0.0f);
    s.settings.fog_lights = rn::FogLightsMode::On;
    s.of<rn::Light>(s.at.lamp).fog_scatter = 0;
    JAGE_CHECK(s.draw() && s.renderer->stats().fog_lights.slices == 0 && s.px == low);
    // the wall gone, the beam goes on
    s.of<rn::Light>(s.at.lamp).fog_scatter = 1;
    s.of<jage::scene::Transform>(s.at.wall).position = {0, 40, -10};
    JAGE_CHECK(s.draw() && s.seen(3, 0, -10) > 0.1f * before);
}

JAGE_TEST(foglights, the_beam_is_the_single_scattering_integral_along_the_view_ray) {
    if (native() == nullptr) return;
    Stage s;
    rn::Light& l = s.of<rn::Light>(s.at.lamp);
    l.unit = rn::LightUnit::Candela; l.intensity = 1000; l.spot_blend = 1;
    s.of<rn::Environment>(s.at.environment).fog_mode = rn::FogMode::ExponentialSquared;
    const double range = static_cast<double>(l.range), cos_outer = std::cos(12.0 * 3.14159265358979 / 180);
    JAGE_CHECK(s.draw());
    const double measured = static_cast<double>(s.seen(-3, 0, -10));
    // the pixel's own ray, the fog exp(-(0.05 z)^2) over the view depth z
    const double w = 192, h = 108, half = 0.57735026919;
    const double px = (std::floor((-3.0 / (10 * half * w / h) * 0.5 + 0.5) * w) + 0.5) / w * 2 - 1, py = 1 - (std::floor(0.5 * h) + 0.5) / h * 2;
    double d[3] = {px * half * w / h, py * half, -1.0};
    const double len = std::sqrt(d[0] * d[0] + d[1] * d[1] + 1);
    for (double& v : d) v /= len;
    double sum = 0;
    const double step = 0.002;
    for (double t = 0.5; t < 40; t += step) {
        const double q[3] = {d[0] * t + 6, d[1] * t, d[2] * t + 10}, r2 = q[0] * q[0] + q[1] * q[1] + q[2] * q[2], r = std::sqrt(r2);
        const double edge = std::clamp((q[0] / r - cos_outer) / (1 - cos_outer), 0.0, 1.0), win = std::clamp(1 - r2 * r2 / (range * range * range * range), 0.0, 1.0);
        const double mu = -(q[0] * d[0] + q[1] * d[1] + q[2] * d[2]) / r, phase = 0.25 * 0.75 / std::pow(1.25 - mu, 1.5);
        const double z = t / len - 0.1;  // the fog counts from the near plane
        sum += 1000 / r2 * win * win * edge * edge * phase / 3.14159265358979 * std::exp(-0.0025 * z * z) * 0.005 * z / len * step;
    }
    sum /= 1.2 * 32;
    std::printf("    measured %.6f, the integral %.6f\n", measured, sum);
    JAGE_CHECK(std::abs(measured - sum) < 0.1 * sum);
}

JAGE_TEST(foglights, a_moved_spot_moves_its_beam_and_leaves_no_trail) {
    if (native() == nullptr) return;
    Stage s;
    JAGE_CHECK(s.draw(14) && s.renderer->stats().fog_lights_standing == 1);
    const float there = s.seen(-3, 0, -10);
    s.of<jage::scene::Transform>(s.at.lamp).position = {-6, 3.5f, -10};
    JAGE_CHECK(s.draw() && s.renderer->stats().fog_lights_standing == 0);
    Stage fresh;
    fresh.of<jage::scene::Transform>(fresh.at.lamp).position = {-6, 3.5f, -10};
    JAGE_CHECK(fresh.draw());
    float off = 0;
    for (std::size_t i = 0; i < s.px.size(); ++i) off = std::max(off, std::abs(s.px[i] - fresh.px[i]));
    std::printf("    the old place %.6f, the new one %.5f (was %.5f), against a fresh frame %.7f\n", static_cast<double>(s.seen(-3, 0, -10)), static_cast<double>(s.seen(-3, 3.5f, -10)), static_cast<double>(there), static_cast<double>(off));
    JAGE_CHECK(s.seen(-3, 3.5f, -10) > 0.5f * there && s.seen(-3, 0, -10) < 0.05f * there && off < 1e-4f);
}

JAGE_TEST(foglights, a_standing_lamp_keeps_its_light_under_the_history_while_the_camera_moves) {
    if (native() == nullptr) return;
    Stage s;
    JAGE_CHECK(s.draw());
    const float first = s.seen(-3, 0, -10);
    for (int i = 0; i < 30; ++i) {
        s.of<jage::scene::Transform>(s.at.camera).position.x = 0.02f * static_cast<float>(i + 1);
        JAGE_CHECK(s.draw());
    }
    JAGE_CHECK(s.renderer->stats().fog_lights_standing == 1);
    const float later = s.seen(-3.6f, 0, -10), behind = s.seen(2.4f, 0, -10);
    std::printf("    first %.5f, after the walk %.5f, behind the wall %.7f\n", static_cast<double>(first), static_cast<double>(later), static_cast<double>(behind));
    JAGE_CHECK(std::abs(later - first) < 0.1f * first && behind < 0.02f * first);
}

JAGE_TEST(foglights, a_camera_cut_starts_the_lamps_history_again) {
    if (native() == nullptr) return;
    // the wall that cut the beam goes away: the history lets the light behind it in slowly, a cut shows it at once
    float behind[2] = {};
    for (const bool cut : {false, true}) {
        Stage s;
        JAGE_CHECK(s.draw(14) && s.renderer->stats().fog_lights_standing == 1 && s.seen(3, 0, -10) < 0.01f * s.seen(-3, 0, -10));
        s.of<jage::scene::Transform>(s.at.wall).position = {0, 40, -10};
        if (cut) s.renderer->cut_camera();
        JAGE_CHECK(s.draw() && s.renderer->stats().fog_lights_standing == 1);
        behind[cut ? 1 : 0] = s.seen(3, 0, -10);
    }
    Stage fresh;
    fresh.of<jage::scene::Transform>(fresh.at.wall).position = {0, 40, -10};
    JAGE_CHECK(fresh.draw());
    const float open = fresh.seen(3, 0, -10);
    std::printf("    behind the wall's old place %.6f with the history, %.6f after a cut, %.6f in a first frame\n", static_cast<double>(behind[0]), static_cast<double>(behind[1]), static_cast<double>(open));
    JAGE_CHECK(behind[0] < 0.5f * open && std::abs(behind[1] - open) < 0.1f * open);
}

JAGE_TEST(foglights, every_fog_mode_carries_the_beam_and_no_fog_carries_none) {
    if (native() == nullptr) return;
    Stage s;
    for (const rn::FogMode mode : {rn::FogMode::Linear, rn::FogMode::Exponential, rn::FogMode::ExponentialSquared}) {
        rn::Environment& env = s.of<rn::Environment>(s.at.environment);
        env.fog_mode = mode; env.fog_start = 0; env.fog_end = 40;
        JAGE_CHECK(s.draw() && s.seen(-3, 0, -10) > 0.0005f && s.seen(3, 0, -10) < 0.01f * s.seen(-3, 0, -10));
    }
    s.of<rn::Environment>(s.at.environment).fog = false;
    JAGE_CHECK(s.draw() && s.renderer->stats().fog_lights.slices == 0 && s.seen(-3, 0, -10) == 0.0f);
}

JAGE_TEST(foglights, auto_lights_the_lamps_in_volumetric_fog_and_leaves_every_other_fog_as_it_was) {
    if (native() == nullptr) return;
    Stage s;
    struct Mode { const char* name; rn::FogMode mode; float height; bool medium; };
    for (const Mode m : {Mode{"linear", rn::FogMode::Linear, 0, false}, Mode{"exponential", rn::FogMode::Exponential, 0, false}, Mode{"exponential squared", rn::FogMode::ExponentialSquared, 0, false},
                         Mode{"height", rn::FogMode::Exponential, 20, false}, Mode{"the Weather's", rn::FogMode::Exponential, 0, true}}) {
        rn::Environment& env = s.of<rn::Environment>(s.at.environment);
        env.fog_mode = m.mode; env.fog_start = 0; env.fog_end = 40; env.fog_height_scale = m.height;
        rn::FrameOverride air;
        air.active = air.fog = air.fog_medium = m.medium;
        air.fog_air[3] = 0.05f;
        s.renderer->set_frame_override(air);
        std::vector<float> px[3];
        std::uint32_t slices[3] = {};
        for (const rn::FogLightsMode mode : {rn::FogLightsMode::Auto, rn::FogLightsMode::Off, rn::FogLightsMode::On}) {
            const std::size_t k = static_cast<std::size_t>(mode);
            s.settings.fog_lights = mode;
            JAGE_CHECK(s.draw());
            px[k] = s.px;
            slices[k] = s.renderer->stats().fog_lights.slices;
            if (mode == rn::FogLightsMode::On || (mode == rn::FogLightsMode::Auto && m.medium)) { JAGE_CHECK(s.seen(-3, 0, -10) > 0.0005f); }
        }
        std::printf("    %s fog: %u slices at auto, %u off, %u on\n", m.name, slices[0], slices[1], slices[2]);
        JAGE_CHECK(slices[1] == 0 && slices[2] == 64 && slices[0] == (m.medium ? 64u : 0u) && (px[0] == px[1]) == !m.medium);
    }
}

JAGE_TEST(foglights, the_beam_stands_before_a_clear_colour_in_every_form_of_the_frame) {
    if (native() == nullptr) return;
    Stage s;
    JAGE_CHECK(s.draw());
    const float plain = s.seen(-3, 0, -10);
    s.of<rn::Camera>(s.at.camera).msaa = 4;
    s.settings.msaa = 4;
    JAGE_CHECK(s.draw() && std::abs(s.seen(-3, 0, -10) - plain) < 0.02f * plain);
    s.of<rn::Camera>(s.at.camera).msaa = 1;
    s.settings.msaa = 1;
    s.settings.depth_normals_prepass = true;
    JAGE_CHECK(s.draw() && std::abs(s.seen(-3, 0, -10) - plain) < 0.02f * plain);
    s.of<rn::Camera>(s.at.camera).orthographic = true;
    JAGE_CHECK(s.draw() && s.renderer->stats().fog_lights.slices == 0);
}

JAGE_TEST(foglights, the_players_lamp_leaves_the_wall_ahead_readable) {
    if (native() == nullptr) return;
    Stage s;
    // the lamp in the hand, a quarter metre beside the eye, a wall 8 m ahead
    jage::scene::Transform& t = s.of<jage::scene::Transform>(s.at.lamp);
    t.position = {0.2f, -0.2f, 0}; t.rotation = {};
    s.of<rn::Light>(s.at.lamp).spot_angle = 50;
    s.of<jage::scene::Transform>(s.at.wall).position = {0, 0, -8};
    s.settings.fog_lights = rn::FogLightsMode::Off;
    JAGE_CHECK(s.draw());
    const float wall = s.seen(0, 0, -7.8f);
    s.settings.fog_lights = rn::FogLightsMode::On;
    JAGE_CHECK(s.draw());
    const float veiled = s.seen(0, 0, -7.8f), veil = veiled - wall;
    std::printf("    the wall %.5f, the lamp's own fog before it %.5f\n", static_cast<double>(wall), static_cast<double>(veil));
    JAGE_CHECK(veil > 0 && veil < 0.5f * wall);
}

JAGE_TEST(foglights, a_street_of_thirty_lamps_glows_warm_in_the_cold_haze) {
    if (native() == nullptr) return;
    Stage s(rn::FogLightScene::Street);
    s.settings.fog_lights = rn::FogLightsMode::Off;
    JAGE_CHECK(s.draw(10));
    const std::vector<float> off = s.px;
    s.settings.fog_lights = rn::FogLightsMode::On;
    JAGE_CHECK(s.draw(10) && s.renderer->stats().fog_lights.slices == 64 && s.renderer->stats().fog_lights_standing == 30);
    // around a lamp over a door, the middle lamp of each string and the haze low over the street between them
    const auto rise = [&](float x, float y, float z, int channel) {
        const float half = 0.57735027f, h = static_cast<float>(s.settings.height), w = static_cast<float>(s.settings.width);
        const auto col = static_cast<std::size_t>((x / (-z * half * w / h) * 0.5f + 0.5f) * w), row = static_cast<std::size_t>((0.5f - (y - 1.7f) / (-z * half) * 0.5f) * h);
        const std::size_t i = (row * s.settings.width + col) * 4 + static_cast<std::size_t>(channel);
        return s.px[i] - off[i];
    };
    const float at[4][3] = {{-5.2f, 2.4f, -6}, {0, 5.2f, -12}, {0, 5.2f, -26}, {0, 0.3f, -10}};
    float red[4] = {}, blue[4] = {};
    for (int i = 0; i < 4; ++i) { red[i] = rise(at[i][0], at[i][1], at[i][2], 0); blue[i] = rise(at[i][0], at[i][1], at[i][2], 2); }
    std::printf("    red the lamps add: at the door %.4f, the strings %.4f and %.4f, low over the street %.4f\n", static_cast<double>(red[0]), static_cast<double>(red[1]), static_cast<double>(red[2]), static_cast<double>(red[3]));
    for (int i = 0; i < 3; ++i) JAGE_CHECK(red[i] > 2 * red[3] && red[i] > 3 * blue[i]);
}

JAGE_TEST(foglights, a_froxel_takes_the_tiers_number_of_lamps) {
    if (native() == nullptr) return;
    Stage s;
    const rn::Light lamp = *s.world.get<rn::Light>(s.at.lamp);
    const jage::scene::Transform at = *s.world.get<jage::scene::Transform>(s.at.lamp);
    s.of<rn::Light>(s.at.lamp).shadows = false;
    JAGE_CHECK(s.draw());
    const float one = s.seen(-3, 0, -10);
    float eight = 0;
    for (int n = 2; n <= 12; ++n) {
        const jage::ecs::TypeId types[] = {jage::ecs::type_id<jage::scene::Transform>(), jage::ecs::type_id<rn::Light>()};
        const jage::ecs::Entity e = s.world.create(types);
        *s.world.get<jage::scene::Transform>(e) = at;
        *s.world.get<rn::Light>(e) = lamp;
        s.world.get<rn::Light>(e)->shadows = false;
        s.world.advance_tick();
        if (n == 8) { JAGE_CHECK(s.draw()); eight = s.seen(-3, 0, -10); }
    }
    JAGE_CHECK(s.draw() && std::abs(eight - 8 * one) < 0.02f * eight && std::abs(s.seen(-3, 0, -10) - eight) < 0.001f * eight);
}

JAGE_TEST(foglights, a_moving_caster_and_a_point_lights_faces_shade_the_fog) {
    if (native() == nullptr) return;
    Stage s;
    for (int i = 0; i < 4; ++i) {
        s.of<jage::scene::Transform>(s.at.wall).position = {0, 0.01f * static_cast<float>(i), -10};
        JAGE_CHECK(s.draw() && s.seen(3, 0, -10) < 0.01f * s.seen(-3, 0, -10));
    }
    // a point light's six faces: the air behind the wall that the lamp reaches past its edge stays lit
    s.of<rn::Light>(s.at.lamp).kind = rn::LightKind::Point;
    JAGE_CHECK(s.draw());
    const float shaded = s.seen(3, 0, -10), before = s.seen(-3, 0, -10);
    s.of<jage::scene::Transform>(s.at.wall).position = {0, 40, -10};
    JAGE_CHECK(s.draw());
    const float open = s.seen(3, 0, -10);
    std::printf("    the old wall's side: behind %.6f, open %.6f, before %.6f and %.6f\n", static_cast<double>(shaded), static_cast<double>(open), static_cast<double>(before), static_cast<double>(s.seen(-3, 0, -10)));
    JAGE_CHECK(shaded < 0.75f * open && std::abs(before - s.seen(-3, 0, -10)) < 0.1f * before);
}

// The gather's picture of the room holds its surfaces alone: the lamps' light in the fog before them is no light a wall sends on.
JAGE_TEST(foglights, the_final_gather_takes_no_light_from_the_beams_in_the_fog) {
    if (native() == nullptr || !rn::feature_refusal(native()->capabilities(), "gi.bounce").empty()) return;
    Stage s(rn::FogLightScene::Corridor);
    s.of<rn::Environment>(s.at.environment).dynamic_gi = true;
    s.settings.dynamic_gi = true;
    s.settings.depth_normals_prepass = true;
    s.settings.scene_clipmap = rn::SceneClipmapTier::Medium;
    s.settings.gi_bounce = rn::GiBounce::Pixel;
    s.settings.final_gather = rn::FinalGather::Medium;
    s.settings.debug_view = 42;  // the gather's irradiance
    std::uint32_t frames = 0;
    std::string error;
    JAGE_CHECK(rn::settle_clipmap(*s.renderer, s.world, s.settings, 1800, frames, error));
    double mean[2]{};
    for (unsigned lamps = 0; lamps < 2; ++lamps) {
        s.settings.fog_lights = lamps == 1 ? rn::FogLightsMode::On : rn::FogLightsMode::Off;
        s.renderer->reset_history();
        JAGE_CHECK(s.draw(64));
        JAGE_CHECK(s.renderer->stats().final_gather == rn::FinalGather::Medium && (s.renderer->stats().fog_lights.slices > 0) == (lamps == 1));
        for (std::size_t i = 1; i < s.px.size(); i += 4) mean[lamps] += static_cast<double>(s.px[i]) * 4 / static_cast<double>(s.px.size());
    }
    std::printf("    gathered light %.6f without the lamps in the fog, %.6f with them\n", mean[0], mean[1]);
    JAGE_CHECK(mean[0] > 0 && std::abs(mean[1] / mean[0] - 1) < 0.02);
}
