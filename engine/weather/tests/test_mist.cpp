// The mist (manual 38, "Mist"): the march against the volume the blended surfaces read, the wind, the sun's shadow in a bank, the zones,
// the sources, and the picture without any.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "../../rhi/tests/forwarding_device.hpp"
#include "flat_origin.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/thread.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/rendergraph/graph.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/components.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "jage/weather/render.hpp"
#include "jage/weather/weather.hpp"

namespace wk = jage::weather;
namespace rn = jage::renderer;
namespace r = jage::rhi;
namespace e = jage::ecs;
using jage::scene::Transform;

namespace {
constexpr std::uint32_t kWidth = 320, kHeight = 180, kFrames = 36;
constexpr float kEyeZ = 2000;  // m, beside the stage's buildings

class NotedTextures final : public r::testing::ForwardingDevice {
public:
    NotedTextures(std::unique_ptr<r::Device> inner, r::Capabilities caps) : ForwardingDevice(std::move(inner), "mist"), caps_(std::move(caps)) {}
    const r::Capabilities& capabilities() const noexcept override { return caps_; }
    r::TextureHandle create_texture(const r::TextureDesc& d, std::span<const std::uint8_t> data) override {
        const r::TextureHandle t = ForwardingDevice::create_texture(d, data);
        if (t.valid() && d.name.starts_with("weather-mist")) r::note_object("mist texture", d.name);
        return t;
    }
private:
    r::Capabilities caps_;
};

struct Rig {
    std::unique_ptr<jage::rhi::Device> dev;
    std::unique_ptr<rn::Renderer> rnd;
    ~Rig() { if (rnd) wk::detach_renderer(*rnd); }
    [[nodiscard]] bool open(const char* name, bool note_textures = false) {
        dev = jage::test::create_native_device(name);
        if (!dev || dev->capabilities().binding == jage::rhi::BindingModel::TextureSlots) return false;
        if (note_textures) {
            const r::Capabilities caps = dev->capabilities();
            dev = std::make_unique<NotedTextures>(std::move(dev), caps);
        }
        if (!jage::jobs::started()) jage::jobs::start(0);
        rnd = std::make_unique<rn::Renderer>(*dev);
        std::string error;
        if (!rnd->init(error)) { std::printf("    renderer: %s\n", error.c_str()); return false; }
        wk::attach_renderer(*rnd);
        return true;
    }
};

jage::schema::Quat look_along(wk::Vec3 f) {
    const float yaw = std::atan2(-f.x, -f.z), pitch = std::asin(std::clamp(f.y, -1.0f, 1.0f));
    const float cy = std::cos(yaw / 2), sy = std::sin(yaw / 2), cp = std::cos(pitch / 2), sp = std::sin(pitch / 2);
    return {cy * sp, sy * cp, -sy * sp, cy * cp};
}

struct Stage { wk::StageEntities st; wk::Weather* weather = nullptr; rn::Camera* camera = nullptr; };
// a clear morning over flat ground, the camera `up` metres over it looking along `forward`
Stage misty(Rig& rig, e::World& w, float up, wk::Vec3 forward, double hours = 9) {
    Stage s;
    s.st = wk::build_stage(*rig.rnd, w, hours, wk::WeatherPreset::Clear, wk::CloudTier::Layer);
    s.weather = w.get<wk::Weather>(s.st.weather);
    s.weather->preset = wk::WeatherPreset::Custom;
    s.weather->cloud_coverage = 0;
    s.weather->cirrus = 0;
    s.weather->mist = 1;
    wk::set_mist(*s.weather, wk::mist_settings()[1]);
    s.camera = w.get<rn::Camera>(s.st.camera);
    s.camera->ev100 = w.get<wk::Sky>(s.st.sky)->exposure_ev100;
    s.camera->far_plane = 20000;
    w.get<Transform>(s.st.camera)->position = {0, up, kEyeZ};
    w.get<Transform>(s.st.camera)->rotation = look_along(forward);
    return s;
}
rn::RenderSettings settings(float seconds, rn::WaterWeatherTier tier = rn::WaterWeatherTier::High) {
    rn::RenderSettings s;
    s.width = kWidth;
    s.height = kHeight;
    s.msaa = 1;
    s.post = false;
    s.shadow_distance = 200;
    s.time_seconds = static_cast<double>(seconds);
    s.water_weather_tier = tier;
    return s;
}
bool drawn(Rig& rig, e::World& w, const rn::RenderSettings& s, std::vector<float>& px, std::uint32_t frames = kFrames) {
    wk::reset_cloud_history(*rig.rnd);
    std::string error;
    for (std::uint32_t f = 0; f < frames; ++f)
        if (!rig.rnd->render_to_float(w, s, px, error)) { std::printf("    render failed: %s\n", error.c_str()); return false; }
    return true;
}
const float* texel(const std::vector<float>& px, std::uint32_t x, std::uint32_t y) { return &px[(std::size_t{y} * kWidth + x) * 4]; }
double luminance(const float* c) { return 0.2126 * static_cast<double>(c[0]) + 0.7152 * static_cast<double>(c[1]) + 0.0722 * static_cast<double>(c[2]); }
double mean_luminance(const std::vector<float>& px, std::uint32_t x0, std::uint32_t x1, std::uint32_t y0, std::uint32_t y1) {
    double sum = 0;
    for (std::uint32_t y = y0; y < y1; ++y) for (std::uint32_t x = x0; x < x1; ++x) sum += luminance(texel(px, x, y));
    return sum / (static_cast<double>(x1 - x0) * static_cast<double>(y1 - y0));
}
// an unlit wall across the view `away` metres ahead (towards -z), black or white, opaque or blended whole over what stands behind it
e::Entity wall(Rig& rig, e::World& w, float away, bool blended, bool white = false) {
    const char* key = blended ? "mist-test/black-blended" : white ? "mist-test/white" : "mist-test/black";
    std::uint32_t material = rig.rnd->materials().find(key);
    if (material == 0xFFFFFFFFu) {
        rn::GpuMaterial m;
        m.sampler = rig.rnd->textures().sampler();
        m.base_color[0] = m.base_color[1] = m.base_color[2] = white ? 1.0f : 0.0f;
        m.base_color[3] = 1;
        m.flags = blended ? rn::kUnlit | rn::kTransparent : rn::kUnlit;
        material = rig.rnd->materials().add(key, m, "Lit", blended, false);
    }
    const e::Entity plate = w.create<Transform, rn::MeshRenderer>();
    w.get<Transform>(plate)->position = {0, 0, kEyeZ - away - 0.5f};
    w.get<Transform>(plate)->scale = {4 * away, 4 * away, 1};
    rn::MeshRenderer& mr = *w.get<rn::MeshRenderer>(plate);
    mr.mesh.id = 9100001;
    mr.material.id = blended ? 9100003 : white ? 9100004 : 9100002;
    rig.rnd->bind_mesh(mr.mesh.id, rig.rnd->meshes().find("weather/cube"));
    rig.rnd->bind_material(mr.material.id, material);
    return plate;
}
}  // namespace

JAGE_TEST(mist, without_strength_every_bit_is_the_fogs) {
    Rig rig;
    if (!rig.open("mist-off-test")) return;
    e::World w;
    Stage s = misty(rig, w, 3, {0, 0, -1});
    s.weather->mist = 0;
    std::vector<float> plain, set;
    JAGE_CHECK(drawn(rig, w, settings(3), plain, 2));
    s.weather->mist_density = 0.1f; s.weather->mist_height = 90; s.weather->mist_patches = 0; s.weather->mist_gather = 0;
    JAGE_CHECK(drawn(rig, w, settings(3), set, 2));
    JAGE_CHECK(plain.size() == set.size() && !plain.empty() && std::memcmp(plain.data(), set.data(), plain.size() * sizeof(float)) == 0);
    // the Low tier keeps the even fog whatever the mist asks
    std::vector<float> low, low_misty;
    JAGE_CHECK(drawn(rig, w, settings(3, rn::WaterWeatherTier::Low), low, 2));
    s.weather->mist = 1;
    JAGE_CHECK(drawn(rig, w, settings(3, rn::WaterWeatherTier::Low), low_misty, 2));
    JAGE_CHECK(low.size() == low_misty.size() && std::memcmp(low.data(), low_misty.data(), low.size() * sizeof(float)) == 0);
    JAGE_CHECK(drawn(rig, w, settings(3), set));
    JAGE_CHECK(std::memcmp(plain.data(), set.data(), plain.size() * sizeof(float)) != 0);
}

// Acceptance (manual 38, "Mist"): a new Weather shows the thin haze over the land without a field set
JAGE_TEST(mist, a_new_weather_has_the_haze) {
    Rig rig;
    if (!rig.open("mist-new-weather-test")) return;
    double seen[2] = {};
    for (int k = 0; k < 2; ++k) {
        e::World w;
        Stage s = misty(rig, w, 6, {0, 0, -1});
        *s.weather = wk::Weather{};
        if (k == 1) s.weather->mist = 0;
        wall(rig, w, 1500, false);
        std::vector<float> px;
        JAGE_CHECK(drawn(rig, w, settings(3), px, 1));
        seen[k] = mean_luminance(px, 100, 220, 60, 88);
    }
    std::printf("mist: a black wall 1500 m away shows %.4f in a new weather, %.4f without its mist\n", seen[0], seen[1]);
    JAGE_CHECK(seen[1] > 0 && seen[0] > 1.25 * seen[1]);
}

// an opaque wall takes the mist in front of it from the march, a blended one from the volume: the same air either way, near and far
JAGE_TEST(mist, the_volume_and_the_march_show_one_mist) {
    Rig rig;
    if (!rig.open("mist-seam-test")) return;
    for (const float away : {12.0f, 60.0f, 250.0f, 900.0f, 2500.0f}) {
        std::vector<float> px[2];
        for (int blended = 0; blended < 2; ++blended) {
            e::World w;
            Stage s = misty(rig, w, 6, {0, 0, -1});
            s.weather->fog_density = 0;
            s.weather->mist_density = 0.004f;
            wall(rig, w, away, blended != 0);
            JAGE_CHECK(drawn(rig, w, settings(3), px[blended]));
            // the mist's read is in the blended wall's forward fragment alone
            std::size_t reads = 0;
            for (const rn::Bucket& b : rig.rnd->buckets()) {
                reads += (b.debug_group & rn::kBlendedStages) != 0 ? 1u : 0u;
                JAGE_CHECK(((b.debug_group & rn::kBlendedStages) != 0) == b.transparent);
            }
            JAGE_CHECK((reads > 0) == (blended != 0));
        }
        const double march = mean_luminance(px[0], 100, 220, 60, 88), volume = mean_luminance(px[1], 100, 220, 60, 88);
        double worst = 0;
        for (std::uint32_t x = 20; x < 300; x += 20) {
            const double a = mean_luminance(px[0], x, x + 20, 60, 88), b = mean_luminance(px[1], x, x + 20, 60, 88);
            worst = std::max(worst, std::fabs(a - b) / std::max(march, 1e-6));
        }
        std::printf("mist: a wall %.0f m away: march %.5f, volume %.5f, a 20 pixel block differs by %.3f of the mean at most\n", static_cast<double>(away), march, volume, worst);
        JAGE_CHECK(march > 0.001);
        JAGE_CHECK(std::fabs(volume / march - 1.0) < 0.05);
        JAGE_CHECK(worst < 0.12);
    }
}

JAGE_TEST(mist, the_wind_carries_the_banks) {
    Rig rig;
    if (!rig.open("mist-wind-test")) return;
    // straight down from 900 m: a picture of the banks in metres
    constexpr float kUp = 900, kWind = 10, kSeconds = 40;
    std::vector<float> px[2];
    float metres = 1;
    for (int k = 0; k < 2; ++k) {
        e::World w;
        Stage s = misty(rig, w, kUp, {0, -0.99999f, -0.0044f});
        s.weather->fog_density = 0;
        s.weather->mist_patches = 1;
        s.weather->mist_patch_size = 200;
        s.weather->wind_speed = kWind;
        s.weather->wind_direction = 90;  // towards +x, the picture's right
        metres = 2 * kUp * std::tan(s.camera->fov * 3.14159265f / 360.0f) / static_cast<float>(kHeight);
        JAGE_CHECK(drawn(rig, w, settings(k == 0 ? 100.0f : 100.0f + kSeconds), px[k]));
    }
    // the shift that lays the first picture over the second
    double best = 1e30;
    int at = 0;
    for (int lag = -40; lag <= 40; ++lag) {
        double sum = 0;
        for (std::uint32_t y = 30; y < 150; y += 2)
            for (int x = 60; x < 260; x += 2) { const double d = luminance(texel(px[0], static_cast<std::uint32_t>(x), y)) - luminance(texel(px[1], static_cast<std::uint32_t>(x + lag), y)); sum += d * d; }
        if (sum < best) { best = sum; at = lag; }
    }
    const double moved = static_cast<double>(at) * static_cast<double>(metres), gone = static_cast<double>(kWind * kSeconds);
    std::printf("mist: %.0f m of wind move the banks %.0f m (a pixel is %.1f m)\n", gone, moved, static_cast<double>(metres));
    JAGE_CHECK(moved > 0.12 * gone && moved < 0.45 * gone);
}

// Bug: the banks' noise, the ground without a terrain and the air's heights followed the frame's coordinates, so an origin that moved in a Flat
// world moved every bank. The first frames after the move keep their history: none of them may show another picture either
JAGE_TEST(mist, a_moved_flat_origin_leaves_the_banks_where_they_lie) {
    for (const double rise : {0.0, 240.0}) {
        Rig rig;
        if (!rig.open("mist-flat-origin-test")) return;
        e::World w;
        Stage s = misty(rig, w, 900, {0, -0.99999f, -0.0044f});
        // black ground from high above, 5 m over the stage's: at 900 m the depth test tells surfaces half a metre apart
        Transform& ground = *w.get<Transform>(wall(rig, w, 500, false));
        ground.position = {0, 4, kEyeZ};
        ground.scale = {4000, 2, 4000};
        s.weather->fog_density = 0.0002f;
        s.weather->mist_patches = 0.8f;  // at 1 dry land keeps none
        s.weather->mist_patch_size = 200;
        s.weather->wind_speed = 0;
        const e::Entity origin = wk::test::flat_origin(w);
        std::vector<float> before, clear, elsewhere, px;
        s.weather->mist = 0;
        JAGE_CHECK(drawn(rig, w, settings(3), clear));
        s.weather->mist = 1;
        // what banks that follow the frame would show after the move
        const auto walk = [&](float x, float z) { Transform& eye = *w.get<Transform>(s.st.camera); eye.position.x += x; eye.position.z += z; };
        walk(517, -313);
        JAGE_CHECK(drawn(rig, w, settings(3), elsewhere));
        walk(-517, 313);
        JAGE_CHECK(drawn(rig, w, settings(3), before));
        if (before.empty() || clear.size() != before.size() || elsewhere.size() != before.size()) { JAGE_CHECK(false); return; }
        const auto apart = [&](const std::vector<float>& a, const std::vector<float>& b) {
            double off = 0, whole = 0;
            for (std::size_t k = 0; k < a.size(); k += 4) { off += std::fabs(luminance(&a[k]) - luminance(&b[k])); whole += luminance(&a[k]); }
            return off / std::max(whole, 1e-9);
        };
        std::string error;
        const auto worst_of = [&](int frames) {
            double worst = 0;
            for (int k = 0; k < frames; ++k) {
                JAGE_CHECK(rig.rnd->render_to_float(w, settings(3), px, error));
                worst = std::max(worst, apart(before, px));
            }
            return worst;
        };
        const double misted = apart(before, clear), wrong = apart(before, elsewhere), standing = worst_of(10);
        wk::test::move_flat_origin(w, origin, {517, rise, -313});
        const double moved = worst_of(10);
        JAGE_CHECK(drawn(rig, w, settings(3), px));
        const double anew = apart(before, px);
        std::printf("mist: the banks are %.4f of the light and %.4f apart from those (517, -313) further; %.5f apart over 10 frames that stand, %.5f over 10 after a move of (517, %.0f, -313), %.5f drawn anew\n", misted, wrong, standing, moved, rise, anew);
        JAGE_CHECK(misted > 0.05 && wrong > 0.005);
        JAGE_CHECK(moved < 0.2 * wrong && anew < 0.2 * wrong);
    }
}

// an even sheet far below the camera is thin along every ray: a step that jumps it leaves a grid of dots
JAGE_TEST(mist, a_sheet_far_below_has_no_grain) {
    Rig rig;
    if (!rig.open("mist-grain-test")) return;
    // over the ground behind the stage's buildings and hills, first without mist: what is there already is no grain
    for (const std::uint32_t frames : {0u, 1u, kFrames}) {
        e::World w;
        Stage s = misty(rig, w, 1700, {0, -0.42f, 0.9075f});
        s.weather->fog_density = 0;
        s.weather->mist_patches = 0;
        s.weather->mist_patch_size = 5000;  // its detail is wider than a pixel
        if (frames == 0) s.weather->mist = 0;
        std::vector<float> px;
        JAGE_CHECK(drawn(rig, w, settings(3), px, std::max(frames, 1u)));
        double worst = 0;
        std::uint32_t at[2] = {0, 0};
        for (std::uint32_t y = 88; y < 170; ++y)  // farther out the mist fades towards its end
            for (std::uint32_t x = 100; x < 220; ++x) {
                const double here = luminance(texel(px, x, y)), beside = luminance(texel(px, x + 1, y)), apart = std::fabs(here - beside) / std::max(here, 1e-6);
                if (apart > worst) { worst = apart; at[0] = x; at[1] = y; }
            }
        std::printf("mist: %s after %u frames a pixel differs from its neighbour by %.4f at most, at %u, %u\n", frames == 0 ? "the bare ground" : "an even sheet", std::max(frames, 1u), worst, at[0], at[1]);
        JAGE_CHECK(worst < (frames == 0 ? 0.006 : frames == 1 ? 0.03 : 0.006));
    }
}

// the haze is read from its volume at every pixel's distance: whole in the first frame, the same before an opaque and a blended wall
JAGE_TEST(mist, a_haze_is_whole_in_one_frame_and_takes_what_its_density_says) {
    Rig rig;
    if (!rig.open("mist-haze-test")) return;
    for (const float away : {60.0f, 400.0f, 1500.0f}) {
        std::vector<float> px[4];
        for (int k = 0; k < 4; ++k) {
            e::World w;
            Stage s = misty(rig, w, 6, {0, 0, -1});
            wk::set_mist(*s.weather, wk::mist_settings()[0]);
            s.weather->fog_density = 0;
            wall(rig, w, away, k == 1, k == 3);
            JAGE_CHECK(drawn(rig, w, settings(3), px[k], k == 2 ? kFrames : 1));
        }
        const double dark = mean_luminance(px[0], 100, 220, 60, 88), blended = mean_luminance(px[1], 100, 220, 60, 88), white = mean_luminance(px[3], 100, 220, 60, 88);
        double worst = 0;
        for (std::uint32_t y = 60; y < 88; ++y) for (std::uint32_t x = 100; x < 220; ++x) worst = std::max(worst, std::fabs(luminance(texel(px[0], x, y)) - luminance(texel(px[2], x, y))));
        // on land it holds 0.6 of its density, which thins with the height; a white wall loses what a black one's haze hides
        double bare = 0, said = 0, least = 0, most = 0;
        {
            e::World w;
            Stage s = misty(rig, w, 6, {0, 0, -1});
            const double up = std::tan(static_cast<double>(s.camera->fov) * 3.14159265 / 360.0) / (kHeight / 2), high = static_cast<double>(wk::mist_settings()[0].height);
            for (std::uint32_t y = 60; y < 88; ++y) {
                double depth = 0;
                for (int k = 0; k < 64; ++k) depth += (1 + std::exp(-0.5)) / (1 + std::exp((6 + up * (kHeight / 2 - y - 0.5) * static_cast<double>(away) * (k + 0.5) / 64) / (0.3 * high) - 0.5)) / 64;
                depth *= 0.6 * 0.00045 * static_cast<double>(away);
                said += std::exp(-depth) / 28; least += std::exp(-1.15 * depth) / 28; most += std::exp(-0.85 * depth) / 28;
            }
            s.weather->mist = 0;
            s.weather->fog_density = 0;
            wall(rig, w, away, false, true);
            std::vector<float> clear;
            JAGE_CHECK(drawn(rig, w, settings(3), clear, 1));
            bare = mean_luminance(clear, 100, 220, 60, 88);
        }
        const double through = (white - dark) / bare;
        std::printf("mist: a haze lets %.4f of a wall %.0f m away through (%.4f by its density), adds %.5f, %.5f before a blended wall, and moves by %.6f over %u frames\n", through, static_cast<double>(away), said, dark, blended, worst, kFrames);
        JAGE_CHECK(through > least - 0.005 && through < most + 0.005);
        JAGE_CHECK(dark > 0 && std::fabs(blended / dark - 1.0) < 0.02);
        JAGE_CHECK(worst < 0.01 * dark + 1e-5);
    }
}

JAGE_TEST(mist, a_returning_source_reuses_the_targets_but_no_samples) {
    Rig rig;
    if (!rig.open("mist-return-test", true)) return;
    e::World w;
    // Keep the entire view on an unlit wall above the ground.
    constexpr float height = 90;
    Stage s = misty(rig, w, height, {0, 0, -1});
    wall(rig, w, 100, false);
    wk::set_mist(*s.weather, wk::mist_settings()[0]);
    s.weather->wind_speed = 0;
    s.weather->mist = 0;
    const auto held = [&](std::string_view prefix) {
        std::uint32_t count = 0;
        for (const r::MemoryUse& u : rig.dev->memory_by_name())
            if (!u.deferred && u.kind == r::MemoryUse::Kind::Texture && u.name.starts_with(prefix)) count += u.count;
        return count;
    };
    const auto made = [] {
        std::uint32_t count = 0;
        for (const r::NotedObject& o : r::take_noted_objects()) if (o.kind == "mist texture") ++count;
        return count;
    };
    std::string error;
    std::vector<float> px, first;
    auto view = settings(3);
    view.shadows = false;
    const auto draw = [&] { return rig.rnd->render_to_float(w, view, px, error); };
    r::note_objects(true);
    (void)r::take_noted_objects();
    JAGE_CHECK(draw());
    const auto cold = held("weather-mist");
    JAGE_CHECK(cold == 0 && made() == 0);
    s.weather->mist = 1;
    JAGE_CHECK(draw());
    JAGE_CHECK(held("weather-mist-history") == 0);
    const e::Entity at = w.create<Transform, wk::MistSource>();
    wk::MistSource& source = *w.get<wk::MistSource>(at);
    source.radius = 3; source.amount = 40; source.velocity = {0, 1, 0}; source.life = 5;
    Transform& place = *w.get<Transform>(at);
    place.position = {0, height, kEyeZ - 60};
    (void)made();
    JAGE_CHECK(draw());
    first = px;
    const auto plume = [&] { return px.size() == kWidth * kHeight * 4 ? mean_luminance(px, 155, 165, 70, 88) : 0.0; };
    const double visible = plume();
    const auto entry = made();
    JAGE_CHECK(entry > 0 && held("weather-mist-history") == 4);
    place.position.z = kEyeZ + 60;
    JAGE_CHECK(draw());
    const auto away = held("weather-mist-history");
    const double hidden = plume();
    JAGE_CHECK(visible > hidden);
    place.position.z = kEyeZ - 60;
    JAGE_CHECK(draw());
    const auto again = made();
    r::note_objects(false);
    std::printf("mist textures: cold %u, first entry %u, history while away %u, made on exit and return %u\n", cold, entry, away, again);
    std::printf("mist plume: first %.6f, away %.6f, back %.6f, identical picture %d\n", visible, hidden, plume(), first == px ? 1 : 0);
    JAGE_CHECK(away == 4 && again == 0);
    JAGE_CHECK(!first.empty() && first == px);
    rig.rnd->rest();
    JAGE_CHECK(held("weather-mist-history") == 0);
}

JAGE_TEST(mist, the_detail_tile_goes_up_beside_the_frame) {
    for (const bool threaded : {true, false}) {
        Rig rig;
        if (!rig.open("mist-detail-test")) return;
        e::World w;
        Stage s = misty(rig, w, 6, {0, 0, -1});
        s.weather->mist = 0;
        std::vector<float> px;
        JAGE_CHECK(drawn(rig, w, settings(3), px, 1));
        s.weather->mist = 1;
        rig.rnd->set_await_assets(true);
        if (threaded) rig.rnd->set_threaded_pipelines(true, 0, 0);
        r::note_objects(true);
        (void)r::take_noted_objects();
        jage::core::reset_frame_load_waits();
        std::size_t here = 0, beside = 0;
        const jage::test::HangDeadline deadline(120);
        while (here + beside == 0 && deadline.open()) {
            const jage::core::FrameThread frame("mist test");
            JAGE_CHECK(drawn(rig, w, settings(3), px, 1));
            for (const r::NotedObject& o : r::take_noted_objects())
                if ((o.kind == "create with data" && o.name == "weather-mist-detail") || (o.kind == "texture upload" && o.name == "weather/mist-detail"))
                    ++(o.thread == jage::platform::current_thread_id() ? here : beside);
        }
        r::note_objects(false);
        std::size_t waits = 0;
        for (const std::string& cause : jage::core::frame_load_waits().causes) if (cause.contains("mist")) ++waits;
        std::printf("mist detail: threaded pipelines %d, uploads on frame %zu, beside %zu, mist waits %zu\n", threaded ? 1 : 0, here, beside, waits);
        JAGE_CHECK(here == 0 && beside == 1 && waits == 0);
        if (threaded) rig.rnd->set_threaded_pipelines(false);
        rig.rnd->set_await_assets(false);
    }
}

// a source near by is marched and laid into the haze: beside the plume the haze stays as it was
JAGE_TEST(mist, a_source_stands_in_the_haze) {
    Rig rig;
    if (!rig.open("mist-haze-source-test")) return;
    std::vector<float> px[2];
    for (int k = 0; k < 2; ++k) {
        e::World w;
        Stage s = misty(rig, w, 6, {0, 0, -1});
        wk::set_mist(*s.weather, wk::mist_settings()[0]);
        s.weather->wind_speed = 0;
        wall(rig, w, 1000, false);
        if (k == 1) {
            const e::Entity at = w.create<Transform, wk::MistSource>();
            w.get<Transform>(at)->position = {0, 6, kEyeZ - 60};
            wk::MistSource& m = *w.get<wk::MistSource>(at);
            m.radius = 3; m.amount = 40; m.velocity = {0, 1, 0}; m.life = 5;
        }
        JAGE_CHECK(drawn(rig, w, settings(3), px[k]));
    }
    const double haze = mean_luminance(px[0], 4, 40, 60, 88), beside = mean_luminance(px[1], 4, 40, 60, 88);
    const double before = mean_luminance(px[0], 155, 165, 70, 88), plume = mean_luminance(px[1], 155, 165, 70, 88);
    std::printf("mist: a source in the haze: %.5f to %.5f in its plume, %.5f to %.5f beside it\n", before, plume, haze, beside);
    JAGE_CHECK(haze > 0 && std::fabs(beside / haze - 1.0) < 0.002);
    JAGE_CHECK(plume > 1.2 * before);
}

// two tiers cut the same banks into steps of other lengths: where the steps show, as level lines, the pictures part
JAGE_TEST(mist, the_tiers_show_one_mist) {
    Rig rig;
    if (!rig.open("mist-tiers-test")) return;
    std::vector<float> shown[2][2];
    for (const int tier : {0, 1})
        for (const int on : {0, 1}) {
            e::World w;
            Stage s = misty(rig, w, 270, {0, -0.2588f, -0.9659f});
            s.weather->fog_density = 0;
            s.weather->mist = static_cast<float>(on);
            JAGE_CHECK(drawn(rig, w, settings(3, tier == 0 ? rn::WaterWeatherTier::High : rn::WaterWeatherTier::Medium), shown[tier][on]));
        }
    double apart = 0, mist = 0;
    for (std::uint32_t y = 10; y < kHeight - 10; ++y)
        for (std::uint32_t x = 10; x < kWidth - 10; ++x) {
            const double high = luminance(texel(shown[0][1], x, y)) - luminance(texel(shown[0][0], x, y));
            const double medium = luminance(texel(shown[1][1], x, y)) - luminance(texel(shown[1][0], x, y));
            apart += std::fabs(high - medium);
            mist += std::fabs(high);
        }
    std::printf("mist: the banks of Medium stand %.4f of their light apart from High's\n", apart / std::max(mist, 1e-9));
    JAGE_CHECK(mist > 0);
    JAGE_CHECK(apart < 0.02 * mist);
}

// a terrain of one square whose heights are not there: the block names its place and size
struct SquareTerrain final : rn::TerrainSampleSource {
    float edge = 1024, centre_z = kEyeZ;
    [[nodiscard]] std::string_view key() const noexcept override { return "mist-test-square"; }
    void write_terrain_sample(rn::Renderer& renderer, const rn::RenderSettings&, std::vector<std::uint32_t>& words) override {
        const auto bits = [](float v) { std::uint32_t b = 0; std::memcpy(&b, &v, sizeof b); return b; };
        const wk::Vec3 origin = renderer.render_origin();
        words.assign(112 + 2, 0xFFFFFFFFu);
        std::fill(words.begin(), words.begin() + 112, 0u);
        words[0] = 1; words[1] = 1; words[3] = 1; words[4] = 1u | 1u << 16u;
        words[32 + 1] = 131; words[32 + 2] = 128;
        words[32 + 4] = bits(edge / 128);
        words[32 + 10] = bits(-0.5f * edge - origin.x); words[32 + 11] = bits(centre_z - 0.5f * edge - origin.z);
    }
};

JAGE_TEST(mist, two_cameras_keep_their_maps) {
    namespace r = jage::rhi;
    namespace rg = jage::rendergraph;
    Rig rig;
    if (!rig.open("mist-maps-test")) return;
    rig.rnd->set_whole_frames(true);
    e::World w;
    const Stage stage = misty(rig, w, 6, {0, 0, -1});
    const rn::RenderSettings s = settings(3);
    const e::Entity other = w.create<Transform, rn::Camera>();
    *w.get<rn::Camera>(other) = *w.get_read<rn::Camera>(stage.st.camera);
    w.get<rn::Camera>(other)->target_texture.id = 91;
    w.get<Transform>(other)->position = {500, 6, kEyeZ};
    JAGE_CHECK(rig.rnd->bind_render_texture(91, 128, 72));
    r::TextureDesc td;
    td.width = s.width;
    td.height = s.height;
    td.format = r::Format::RGBA16Float;
    td.usage = r::TextureUsage::CopyDest | r::TextureUsage::CopySource;
    td.name = "mist-maps-test";
    const r::TextureHandle target = rig.dev->create_texture(td);
    JAGE_CHECK(target.valid());
    if (!target.valid()) return;
    rg::Graph graph(*rig.dev);
    const auto frame = [&](unsigned other_maps, unsigned main_maps, unsigned body_only = 0) {
        rig.dev->begin_frame();
        graph.begin();
        const auto id = graph.import_texture(target, r::ResourceState::Common, td.name);
        rig.rnd->render(w, graph, id, s);
        graph.export_resource(id, r::ResourceState::Common);
        const bool ok = graph.compile();
        JAGE_CHECK(ok);
        if (ok) graph.execute();
        rig.dev->end_frame();
        unsigned views = 0;
        const auto check = [&](const rg::Graph& view, unsigned maps) {
            std::array<unsigned, 4> count{};
            unsigned composites = 0;
            for (const rg::PassStats& p : view.frame_data().passes) {
                if (p.culled) continue;
                if (p.name == "weather-mist-ground") ++count[0];
                if (p.name == "weather-mist-pool") ++count[1];
                if (p.name == "weather-mist-map") ++count[2];
                if (p.name == "weather-mist-body") ++count[3];
                if (p.name == "weather-mist-composite") ++composites;
            }
            if (composites == 0) return;
            ++views;
            const auto index = rig.rnd->frame_index();
            if (index <= 2 || (index >= 31 && index <= 36) || index >= 66)
                std::printf("mist maps frame %u %s: ground %u pool %u map %u body %u\n", index, &view == &graph ? "screen" : "texture", count[0], count[1], count[2], count[3]);
            JAGE_CHECK(composites == 1);
            JAGE_CHECK(count[0] == maps && count[1] == maps && count[2] == maps && count[3] == maps + body_only);
        };
        for (const auto& camera : rig.rnd->camera_graphs()) check(*camera, other_maps);
        check(graph, main_maps);
        JAGE_CHECK(views == 2);
    };
    frame(1, 1);
    for (unsigned i = 0; i < 30; ++i) frame(0, 0);
    w.get<Transform>(other)->position.x += 64;
    frame(1, 0);
    w.get<wk::Weather>(stage.st.weather)->mist_height += 5;
    frame(0, 0, 1);
    w.get<Transform>(other)->position.x = 0;
    frame(0, 0);
    w.get<Transform>(other)->position.x = 500;
    frame(1, 0);
    SquareTerrain square;
    rig.rnd->add_terrain_sample_source(&square);
    frame(1, 1);
    JAGE_CHECK(rig.rnd->terrain_sample_buffer() != 0);
    for (unsigned i = 0; i < 30; ++i) frame(0, 0);
    square.edge *= 2;
    frame(1, 1);
    rig.rnd->remove_terrain_sample_source(&square);
    rig.dev->wait_idle();
    rig.dev->destroy(target);
}

// beyond the terrain no height is known: the mist ends there, and over a way, not along a line
JAGE_TEST(mist, it_ends_softly_beyond_the_terrain) {
    Rig rig;
    if (!rig.open("mist-edge-test")) return;
    SquareTerrain square;
    rig.rnd->add_terrain_sample_source(&square);
    e::World w;
    constexpr float kUp = 2600;
    Stage s = misty(rig, w, kUp, {0, -0.99999f, -0.0044f});
    s.weather->fog_density = 0;
    s.weather->mist_patches = 0;
    s.weather->mist_density = 0.02f;
    std::vector<float> with, none;
    JAGE_CHECK(drawn(rig, w, settings(3), with));
    s.weather->mist = 0;
    JAGE_CHECK(drawn(rig, w, settings(3), none, 2));
    rig.rnd->remove_terrain_sample_source(&square);
    // along the picture's middle row, x from the square's middle to 1900 m out
    const double metres = 2 * static_cast<double>(kUp) * std::tan(static_cast<double>(s.camera->fov) * 3.14159265 / 360.0) / kHeight;
    std::vector<double> gain;
    for (std::uint32_t x = kWidth / 2; x + 4 <= kWidth; x += 4) gain.push_back(mean_luminance(with, x, x + 4, 88, 92) - mean_luminance(none, x, x + 4, 88, 92));
    const auto at = [&](double away) { return gain[std::min(gain.size() - 1, static_cast<std::size_t>(away / metres / 4))]; };
    double jump = 0;
    for (std::size_t i = 1; i < gain.size(); ++i) jump = std::max(jump, std::fabs(gain[i] - gain[i - 1]));
    std::printf("mist: a terrain's mist gives %.4f inside, %.4f 350 m beyond its edge, %.4f 900 m beyond, %.4f from one block of %.0f m to the next at most\n", at(200), at(512 + 350), at(512 + 900), jump, metres * 4);
    JAGE_CHECK(at(200) > 0.002);
    JAGE_CHECK(at(512 + 350) > 0.15 * at(200) && at(512 + 350) < 0.9 * at(200));
    JAGE_CHECK(std::fabs(at(512 + 900)) < 0.05 * at(200));
    JAGE_CHECK(jump < 0.35 * at(200));
}

JAGE_TEST(mist, the_clouds_shade_the_banks) {
    Rig rig;
    if (!rig.open("mist-cloud-test")) return;
    // an even sheet from above under broken clouds, with their map and without
    double spread[2] = {0, 0};
    for (int k = 0; k < 2; ++k) {
        e::World w;
        Stage s = misty(rig, w, 900, {0, -0.6f, -0.8f}, 12);
        s.weather->fog_density = 0;
        s.weather->mist_patches = 0;
        s.weather->mist_density = 0.2f;  // the shaded ground under it does not show
        s.weather->mist_height = 88;
        s.weather->cloud_coverage = 0.5f;
        s.weather->cloud_altitude = 1500;
        rn::RenderSettings set = settings(3);
        set.light_shafts = set.cloud_shadows = k == 1;
        std::vector<float> px;
        JAGE_CHECK(drawn(rig, w, set, px));
        double low = 1e30, high = 0;
        for (std::uint32_t y = 20; y < 180; y += 20)
            for (std::uint32_t x = 0; x < kWidth; x += 20) { const double v = mean_luminance(px, x, x + 20, y, y + 20); low = std::min(low, v); high = std::max(high, v); }
        spread[k] = high / std::max(low, 1e-6);
    }
    std::printf("mist: under broken clouds the brightest part of a sheet is %.2f times the darkest, %.2f without their map\n", spread[1], spread[0]);
    JAGE_CHECK(spread[1] > 1.15 * spread[0]);
}

JAGE_TEST(mist, a_wall_shades_the_bank_behind_it) {
    Rig rig;
    if (!rig.open("mist-shade-test")) return;
    std::vector<float> px[2];
    for (int shadows = 0; shadows < 2; ++shadows) {
        e::World w;
        const wk::Sky sky;
        const wk::Vec3 sun = wk::sun_direction(sky, 8);
        const float flat = std::sqrt(sun.x * sun.x + sun.z * sun.z);
        const wk::Vec3 along{sun.x / flat, 0, sun.z / flat};
        // the camera looks across the shadow a lit wall throws, the wall out of the picture
        Stage s = misty(rig, w, 4, {along.z, 0, -along.x}, 8);
        s.weather->fog_density = 0;
        s.weather->mist_patches = 0;
        s.weather->mist_height = 60;
        std::uint32_t grey = rig.rnd->materials().find("mist-test/grey");
        if (grey == 0xFFFFFFFFu) {
            rn::GpuMaterial m;
            m.sampler = rig.rnd->textures().sampler();
            m.base_color[0] = m.base_color[1] = m.base_color[2] = 0.5f;
            grey = rig.rnd->materials().add("mist-test/grey", m, "Lit", false, false);
        }
        const e::Entity wall = w.create<Transform, rn::MeshRenderer>();
        w.get<Transform>(wall)->position = {along.x * 12, 30, kEyeZ + along.z * 12};
        w.get<Transform>(wall)->rotation = look_along(along);
        w.get<Transform>(wall)->scale = {360, 60, 2};
        rn::MeshRenderer& mr = *w.get<rn::MeshRenderer>(wall);
        mr.mesh.id = 9100011;
        mr.material.id = 9100012;
        rig.rnd->bind_mesh(mr.mesh.id, rig.rnd->meshes().find("weather/cube"));
        rig.rnd->bind_material(mr.material.id, grey);
        rn::RenderSettings set = settings(3);
        set.shadow_distance = 600;
        set.shadows = shadows != 0;
        JAGE_CHECK(drawn(rig, w, set, px[shadows]));
    }
    const double lit = mean_luminance(px[0], 150, 170, 60, 80), shaded = mean_luminance(px[1], 150, 170, 60, 80);
    std::printf("mist: a bank in a wall's shadow keeps %.3f of its light\n", shaded / lit);
    JAGE_CHECK(lit > 0.001 && shaded < 0.8 * lit && shaded > 0.05 * lit);
}

JAGE_TEST(mist, every_pixel_is_finite_inside_a_bank) {
    Rig rig;
    if (!rig.open("mist-inside-test")) return;
    for (const double hours : {0.0, 6.0, 12.0}) {
        for (const float up : {0.0f, 2.0f, 27.0f, 45.0f}) {
            for (const wk::Vec3 forward : {wk::Vec3{0, 0, -1}, wk::Vec3{0, 1, 0}, wk::Vec3{0, -1, 0}}) {
                e::World w;
                Stage s = misty(rig, w, up, forward, hours);
                s.weather->mist_density = 0.2f;
                std::vector<float> px;
                JAGE_CHECK(drawn(rig, w, settings(3), px, 6));
                std::size_t bad = 0;
                for (const float v : px) if (!std::isfinite(v) || v < 0) ++bad;
                JAGE_CHECK(!px.empty() && bad == 0);
            }
        }
    }
}

JAGE_TEST(mist, a_zone_sets_its_own_mist) {
    Rig rig;
    if (!rig.open("mist-zone-test")) return;
    std::vector<float> px[4];
    // no mist anywhere, a zone's alone, the world's without the zone's, and (bug: the picture held no numbers) a zone's patches of no size
    for (int k = 0; k < 4; ++k) {
        e::World w;
        Stage s = misty(rig, w, 6, {0, 0, -1});
        s.weather->mist = k == 1 ? 0.0f : k == 2 ? 1.0f : 0.0f;
        s.weather->mist_patches = 0;
        const e::Entity zone = w.create<Transform, wk::WeatherZone>();
        w.get<Transform>(zone)->position = {0, 0, kEyeZ - 300};
        wk::WeatherZone& z = *w.get<wk::WeatherZone>(zone);
        z.size = {4000, 400, 300};
        z.blend = 10;
        z.preset = wk::WeatherPreset::Custom;
        z.wind_speed = s.weather->wind_speed; z.wind_direction = s.weather->wind_direction; z.gustiness = s.weather->gustiness;
        z.cloud_coverage = 0; z.cirrus = 0; z.rain = 0; z.fog_density = s.weather->fog_density;
        z.mist = k == 1 || k == 3 ? 1.0f : 0.0f;
        z.mist_patches = k == 3 ? 0.5f : 0.0f;
        if (k == 3) z.mist_patch_size = 0;
        wall(rig, w, 500, false);
        JAGE_CHECK(drawn(rig, w, settings(3), px[k]));
    }
    const double none = mean_luminance(px[0], 140, 180, 70, 88), own = mean_luminance(px[1], 140, 180, 70, 88), around = mean_luminance(px[2], 140, 180, 70, 88);
    std::printf("mist: before a wall: %.4f without, %.4f with a zone's, %.4f with a hole of 300 m in the world's\n", none, own, around);
    JAGE_CHECK(own > 1.5 * none);
    JAGE_CHECK(around > 1.5 * none);
    JAGE_CHECK(!px[3].empty() && std::all_of(px[3].begin(), px[3].end(), [](float v) { return std::isfinite(v); }));
}

JAGE_TEST(mist, a_source_gives_off_mist_that_goes_with_the_wind) {
    Rig rig;
    if (!rig.open("mist-source-test")) return;
    std::vector<float> none;
    double centre[2] = {0, 0};
    for (int k = 0; k < 3; ++k) {
        e::World w;
        Stage s = misty(rig, w, 6, {0, 0, -1});
        s.weather->mist = 0;
        s.weather->fog_density = 0;
        s.weather->wind_speed = 8;
        s.weather->wind_direction = k == 2 ? -90.0f : 90.0f;
        wall(rig, w, 100, false);
        if (k > 0) {
            const e::Entity at = w.create<Transform, wk::MistSource>();
            w.get<Transform>(at)->position = {0, 6, kEyeZ - 60};
            wk::MistSource& m = *w.get<wk::MistSource>(at);
            m.radius = 3; m.amount = 40; m.velocity = {0, 1, 0}; m.life = 5;
        }
        std::vector<float> px;
        JAGE_CHECK(drawn(rig, w, settings(3), px));
        if (k == 0) { none = px; continue; }
        double sum = 0, at = 0;
        for (std::uint32_t y = 40; y < 140; ++y)
            for (std::uint32_t x = 0; x < kWidth; ++x) { const double d = std::max(0.0, luminance(texel(px, x, y)) - luminance(texel(none, x, y))); sum += d; at += d * static_cast<double>(x); }
        JAGE_CHECK(sum > 1);
        centre[k - 1] = at / std::max(sum, 1e-9) - 0.5 * kWidth;
    }
    std::printf("mist: a source's plume stands %.1f pixels right of it in a wind to the right, %.1f in one to the left\n", centre[0], centre[1]);
    JAGE_CHECK(centre[0] > 5 && centre[1] < -5);
}
