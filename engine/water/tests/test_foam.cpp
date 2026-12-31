// The water's flow foam (manual 37, "Flow foam"): it follows the field's shear, never its turbulence; at low surface detail there is none.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "jage/core/hash.hpp"
#include "jage/core/json.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/renderer/runtime_material.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/components.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/spline/spline.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/water/render.hpp"
#include "jage/water/river_current.hpp"
#include "jage/water/water.hpp"
#include "jage/weather/weather.hpp"
#include "flow_shear.hpp"

namespace wa = jage::water;
namespace rn = jage::renderer;
namespace e = jage::ecs;
namespace sp = jage::spline;
using jage::scene::Transform;

namespace {
constexpr std::uint32_t kSide = 256;

struct Rig {
    std::unique_ptr<jage::rhi::Device> dev;
    std::unique_ptr<rn::Renderer> r;
    e::World w;
    e::Entity lake, cam, ocean;
};
// a 200 m lake at y 0 under a camera `height` up looking straight down, a sun 40 degrees up, a Calm ocean 500 m below for its cascades
bool rig(Rig& g, float height) {
    g.dev = jage::test::create_native_device("water-foam-test", false, "water foam rendering");
    if (!g.dev) {
        if (!jage::test::graphics_device_declared()) jage::test::skip("water foam rendering needs a graphics device");
        return false;
    }
    g.r = std::make_unique<rn::Renderer>(*g.dev);
    std::string error;
    const bool ready = g.r->init(error);
    JAGE_CHECK(ready);
    if (!ready) return false;
    wa::attach_renderer(*g.r);
    wa::link_water_components();
    rn::link_renderer_components();
    g.cam = g.w.create<Transform, rn::Camera>();
    g.w.get<Transform>(g.cam)->position = {0, height, 0};
    g.w.get<Transform>(g.cam)->rotation = {-0.70710678f, 0, 0, 0.70710678f};
    g.w.get<rn::Camera>(g.cam)->main = true;
    g.w.get<rn::Camera>(g.cam)->fov = 40;
    const e::Entity sun = g.w.create<Transform, rn::Light>();
    g.w.get<Transform>(sun)->rotation = {-0.5f, 0.2f, 0, 0.84f};
    g.w.get<rn::Light>(sun)->kind = rn::LightKind::Directional;
    rn::set_reference_intensity(*g.w.get<rn::Light>(sun), 2);
    g.w.get<rn::Light>(sun)->shadows = false;
    const e::Entity oe = g.ocean = g.w.create<Transform, wa::Ocean>();
    g.w.get<Transform>(oe)->position = {0, -500, 0};
    g.w.get<wa::Ocean>(oe)->preset = wa::OceanPreset::Calm;
    g.w.get<wa::Ocean>(oe)->weather = wa::WeatherLink::Manual;
    g.lake = g.w.create<Transform, wa::Water>();
    g.w.get<Transform>(g.lake)->position = {0, -1, 0};
    g.w.get<wa::Water>(g.lake)->size = {200, 2, 200};
    g.w.get<wa::Water>(g.lake)->detail = 1;
    return true;
}
// a field over the lake in cells of `cell` metres from a function of the cell centre
template <typename F> wa::FlowField field(float cell, F at) {
    wa::FlowField f;
    f.min = {-100, -100};
    f.max = {100, 100};
    f.width = f.height = static_cast<std::uint32_t>(200 / cell);
    for (std::uint32_t j = 0; j < f.height; ++j)
        for (std::uint32_t i = 0; i < f.width; ++i) f.cells.push_back(at(-100 + (static_cast<float>(i) + 0.5f) * cell, -100 + (static_cast<float>(j) + 0.5f) * cell));
    return f;
}
// the frame's luma per pixel at a tier and surface detail, the third frame of one moment (the first takes the look)
bool frame(Rig& g, rn::WaterWeatherTier tier, rn::WaterSurfaceDetail detail, std::vector<double>& luma, double seconds = 10) {
    rn::RenderSettings s;
    s.width = kSide;
    s.height = kSide;
    s.time_seconds = seconds;
    s.post = false;
    s.water_weather_tier = tier;
    s.water_surface_detail = detail;
    std::vector<std::uint8_t> px;
    std::string error;
    for (int k = 0; k < 3; ++k)
        if (!g.r->render_to_image(g.w, s, px, error)) { std::printf("    render failed: %s\n", error.c_str()); return false; }
    luma.assign(std::size_t{kSide} * kSide, 0);
    for (std::size_t i = 0; i < luma.size(); ++i) luma[i] = 0.2126 * px[i * 4] + 0.7152 * px[i * 4 + 1] + 0.0722 * px[i * 4 + 2];
    return true;
}
}  // namespace

// Bug (the tablet, Medium at low surface detail): turbulence drew pale blobs of foam along a basin's mouth. Low detail draws none:
// turbulence 1 over a velocity step lifts the mean luma by less than kTurbulentLift of 255 (glints move; the old foam lifted 152)
JAGE_TEST(foam, low_detail_draws_no_foam_from_turbulence_or_shear) {
    constexpr double kTurbulentLift = 12;
    Rig g;
    if (!rig(g, 40)) return;
    std::vector<double> calm, churned;
    for (const float turbulence : {0.0f, 1.0f}) {
        (void)wa::set_flow_field(g.w, g.lake, field(1, [&](float, float z) { return wa::FlowCell{z < 0 ? 1.5f : 0.0f, 0, turbulence}; }));
        JAGE_CHECK(frame(g, rn::WaterWeatherTier::Medium, rn::WaterSurfaceDetail::Low, turbulence == 0 ? calm : churned));
    }
    std::vector<double> lifts(calm.size());
    double mean = 0;
    for (std::size_t i = 0; i < calm.size(); ++i) { lifts[i] = churned[i] - calm[i]; mean += lifts[i] / static_cast<double>(calm.size()); }
    std::sort(lifts.begin(), lifts.end());
    const double lift = lifts[lifts.size() * 99 / 100];
    std::printf("    low detail: turbulence 1 against 0 over a 1.5 m/s step lifts 99 percent of the pixels by less than %.1f of 255, the mean by %.2f, the most %.1f\n", lift, mean, lifts.back());
    JAGE_CHECK(lift > 0 && mean < kTurbulentLift);
    wa::detach_renderer(*g.r);
}

namespace {
// the foam alone at High: the frame with Water.flow_foam 1 less the one with 0, per pixel (luma, 0 to 255)
bool foam_mask(Rig& g, std::vector<double>& foam, double seconds = 10) {
    std::vector<double> with, without;
    g.w.get<wa::Water>(g.lake)->flow_foam = 1;
    if (!frame(g, rn::WaterWeatherTier::High, rn::WaterSurfaceDetail::Full, with, seconds)) return false;
    g.w.get<wa::Water>(g.lake)->flow_foam = 0;
    if (!frame(g, rn::WaterWeatherTier::High, rn::WaterSurfaceDetail::Full, without, seconds)) return false;
    g.w.get<wa::Water>(g.lake)->flow_foam = 1;
    foam.resize(with.size());
    for (std::size_t i = 0; i < with.size(); ++i) foam[i] = with[i] - without[i];
    return true;
}
// a step of 1.5 m/s along +x across z 0 (river at negative z, still water beyond), over one cell of 0.5 m: a shear of 3 per second
wa::FlowCell step(float, float z) { return wa::FlowCell{z < 0 ? 1.5f : 0.0f, 0, 0}; }
}  // namespace

// Acceptance (manual 37, "Flow foam"): foam follows the shear alone: a uniform stream has none, a velocity step a line along it and
// nothing 20 m off it (100 m up, 0.28 m a pixel; image rows run along +z)
JAGE_TEST(foam, only_a_velocity_step_foams_along_it) {
    Rig g;
    if (!rig(g, 100)) return;
    std::vector<double> foam;
    (void)wa::set_flow_field(g.w, g.lake, field(0.5f, [](float, float) { return wa::FlowCell{1.5f, 0, 1}; }));
    JAGE_CHECK(foam_mask(g, foam));
    double uniform = 0;
    for (const double f : foam) uniform = std::max(uniform, f);
    (void)wa::set_flow_field(g.w, g.lake, field(0.5f, step));
    JAGE_CHECK(foam_mask(g, foam));
    const double metres = 2.0 * 100.0 * std::tan(20.0 * 3.14159265358979 / 180.0) / kSide;
    double near = 0, far = 0;
    for (std::uint32_t y = 0; y < kSide; ++y) {
        const double z = (static_cast<double>(y) + 0.5 - kSide / 2.0) * metres;
        for (std::uint32_t x = 0; x < kSide; ++x) {
            const double f = foam[std::size_t{y} * kSide + x];
            if (std::abs(z) < 3) near = std::max(near, f);
            if (std::abs(z) > 20) far = std::max(far, f);
        }
    }
    std::printf("    the brightest foam: a uniform stream with turbulence 1 %.1f; a step %.1f within 3 m of it, %.1f beyond 20 m (of 255)\n", uniform, near, far);
    JAGE_CHECK(uniform <= 1 && near >= 20 && far <= 1);
    wa::detach_renderer(*g.r);
}

// Acceptance: foam is thin lines and flecks: from 15 m up (4.3 cm a pixel) no run of foam at half its full brightness or more (100 of
// 255 over the water; full foam lifts it by about 205) across the flow is wider than 0.5 m
JAGE_TEST(foam, no_patch_is_wider_than_half_a_metre) {
    Rig g;
    if (!rig(g, 15)) return;
    (void)wa::set_flow_field(g.w, g.lake, field(0.5f, step));
    std::vector<double> foam;
    JAGE_CHECK(foam_mask(g, foam));
    const double metres = 2.0 * 15.0 * std::tan(20.0 * 3.14159265358979 / 180.0) / kSide;
    std::uint32_t widest = 0, foamed = 0;
    for (std::uint32_t x = 0; x < kSide; ++x) {
        std::uint32_t run = 0;
        for (std::uint32_t y = 0; y < kSide; ++y) {
            const bool on = foam[std::size_t{y} * kSide + x] > 100;
            run = on ? run + 1 : 0;
            if (on) ++foamed;
            widest = std::max(widest, run);
        }
    }
    std::printf("    %u foam pixels; the widest run across the flow %u pixels, %.2f m\n", foamed, widest, widest * metres);
    JAGE_CHECK(foamed > 0 && widest * metres <= 0.5);
    wa::detach_renderer(*g.r);
}

// Bug: a calm river lay under white ropes of foam. A stream 10 m wide at 1.5 m/s that winds between its banks stays clear 300 m from its
// field's corner, though its banks slow it by over 0.4 per second; a stone in it leaves foam behind it and nowhere else
JAGE_TEST(foam, a_calm_stream_stays_clear_and_foams_behind_a_stone) {
    Rig g;
    if (!rig(g, 25)) return;
    const auto middle = [](double x) { return 4.0 * std::sin(x / 14.0); };
    std::vector<wa::RiverSection> banks;
    for (int k = 0; k <= 160; ++k) {
        const double x = -300 + 2.0 * k, slope = 4.0 / 14.0 * std::cos(x / 14.0), s = 5.0 / std::sqrt(1 + slope * slope);
        const auto bank = [&](double side) { return wa::Vec3{static_cast<float>(x - side * slope * s), 0, static_cast<float>(middle(x) + side * s)}; };
        banks.push_back({bank(-1), bank(1)});
    }
    const double metres = 2.0 * 25.0 * std::tan(20.0 * 3.14159265358979 / 180.0) / kSide;
    double clear[2] = {0, 0}, lee = 0;
    for (const bool stone : {false, true}) {
        wa::RiverInput in;
        in.cell = 0.5f;
        in.speed = 1.5f;
        in.depth = 0.8f;
        in.infer_drops = false;
        if (stone) in.wet_depth = [&](wa::Vec3 p, float bed) { return std::hypot(static_cast<double>(p.x) + 4.0, static_cast<double>(p.z) - middle(-4)) < 1 ? 0.0f : bed; };
        wa::RiverCurrent river;
        std::string error;
        JAGE_CHECK(wa::river_current(banks, in, river, error) && wa::set_flow_field(g.w, g.lake, river.field));
        std::vector<double> foam;
        JAGE_CHECK(foam_mask(g, foam));
        if (foam.empty()) return;
        std::size_t water = 0, white = 0, behind = 0, foamed = 0;
        for (std::uint32_t row = 0; row < kSide; ++row)
            for (std::uint32_t col = 0; col < kSide; ++col) {
                const double x = (col + 0.5 - kSide / 2.0) * metres, z = (row + 0.5 - kSide / 2.0) * metres, f = foam[std::size_t{row} * kSide + col];
                if (std::fabs(z - middle(x)) > 5) continue;
                const bool after = stone && x > -4.5 && x < 2 && std::fabs(z - middle(x)) < 2.5;
                ++(after ? behind : water);
                if (f > 20) ++(after ? foamed : white);
            }
        clear[stone] = static_cast<double>(white) / static_cast<double>(water);
        if (stone) lee = static_cast<double>(foamed) / static_cast<double>(behind);
    }
    std::printf("    foam covers %.4f of a calm stream 10 m wide at 1.5 m/s; with a stone in it %.4f of the 6 m behind the stone and %.4f of the rest\n", clear[0], lee, clear[1]);
    JAGE_CHECK(clear[0] < 0.005 && clear[1] < 0.005 && lee > 0.02);
    wa::detach_renderer(*g.r);
}

// Bug: a calm river's flat bank lay under foam up to its last water, white dots between the stones. A straight river 10 m wide over a bed 10 cm
// under it, still beside its left bank where a corner upstream leaves the bake's turbulence: foam lies where the field is set by hand and nowhere on the baked one
JAGE_TEST(foam, a_calm_river_has_no_foam_at_a_shallow_bank) {
    Rig g;
    if (!rig(g, 25)) return;
    (void)g.w.destroy(g.lake);
    sp::link_spline_components();
    g.lake = g.w.create<Transform, sp::Spline, sp::SplineSweep, wa::Water>();
    sp::Spline& line = *g.w.get<sp::Spline>(g.lake);
    line.points.clear();
    for (const float x : {-40.0f, 40.0f}) line.points.push_back(jage::schema::Vec3{x, 0, 0});
    sp::SplineSweep& sweep = *g.w.get<sp::SplineSweep>(g.lake);
    sweep.profile.clear();
    for (const float side : {-5.0f, 5.0f}) sweep.profile.push_back(jage::schema::Vec2{side, 0});
    g.w.get<wa::Water>(g.lake)->kind = wa::WaterKind::River;
    g.w.get<wa::Water>(g.lake)->flow_speed = 1.5f;
    g.r->bind_mesh(883, g.r->meshes().add_primitive("foam-bed", rn::make_cube(2)));
    rn::RuntimeMaterial grey("Lit");
    (void)grey.set_color("_BaseColor", {0.19f, 0.15f, 0.07f, 1});
    const e::Entity bed = g.w.create<Transform, rn::MeshRenderer>();
    g.w.get<Transform>(bed)->position = {0, -1.1f, 0};
    g.w.get<Transform>(bed)->scale = {60, 1, 60};
    g.w.get<rn::MeshRenderer>(bed)->mesh.id = 883;
    g.w.get<rn::MeshRenderer>(bed)->material.id = g.r->create_material("foam-bed", grey);
    double share[2] = {0, 0};
    for (const bool baked : {false, true}) {
        wa::FlowField f = field(0.5f, [](float, float z) { return z < -3 ? wa::FlowCell{0.03f, 0, 0.9f} : wa::FlowCell{1.5f, 0, 0}; });
        f.from_banks = baked;
        JAGE_CHECK(wa::set_flow_field(g.w, g.lake, f));
        std::vector<double> with, without;
        for (const bool foam : {true, false}) {
            g.w.get<wa::Water>(g.lake)->foam = foam ? 1.0f : 0.0f;
            g.w.get<wa::Water>(g.lake)->flow_foam = foam ? 1.0f : 0.0f;
            if (!frame(g, rn::WaterWeatherTier::High, rn::WaterSurfaceDetail::Full, foam ? with : without)) return;
        }
        std::size_t white = 0;
        for (std::size_t i = 0; i < with.size(); ++i) white += with[i] - without[i] > 8 ? 1u : 0u;
        share[baked] = static_cast<double>(white) / static_cast<double>(with.size());
    }
    std::printf("    10 cm of water: foam on %.4f of the picture with the field set by hand, on %.4f with it baked from the banks\n", share[0], share[1]);
    JAGE_CHECK(share[0] > 0.01 && share[1] < 0.002);
    wa::detach_renderer(*g.r);
}

namespace {
// a stream of 1.5 m/s baked between banks 10 m apart, round a stone 3 m up from the middle
wa::FlowField stone_river(float cell) {
    std::vector<wa::RiverSection> banks;
    for (int k = 0; k <= 60; ++k) banks.push_back({wa::Vec3{static_cast<float>(-60 + 2 * k), 0, -5}, wa::Vec3{static_cast<float>(-60 + 2 * k), 0, 5}});
    wa::RiverInput in;
    in.cell = cell;
    in.speed = 1.5f;
    in.depth = 0.8f;
    in.infer_drops = false;
    in.wet_depth = [](wa::Vec3 p, float bed) { return std::hypot(static_cast<double>(p.x) + 3.0, static_cast<double>(p.z)) < 1 ? 0.0f : bed; };
    wa::RiverCurrent river;
    std::string error;
    JAGE_CHECK(wa::river_current(banks, in, river, error));
    return river.field;
}
void stone_stream(Rig& g) { JAGE_CHECK(wa::set_flow_field(g.w, g.lake, stone_river(0.5f))); }
// a stream of 1.5 m/s baked round a stone, seen from `height` m up over six moments: how much of its foam lies in a closed patch `side` pixels wide
double closed_foam(float height, std::uint32_t side, std::size_t& foamed) {
    Rig g;
    if (!rig(g, height)) return -1;
    stone_stream(g);
    std::size_t closed = 0;
    foamed = 0;
    for (int moment = 0; moment < 6; ++moment) {
        std::vector<double> foam;
        JAGE_CHECK(foam_mask(g, foam, 10.0 + 2.0 * moment));
        if (foam.empty()) return -1;
        for (std::uint32_t row = 0; row + side <= kSide; ++row)
            for (std::uint32_t col = 0; col + side <= kSide; ++col) {
                if (foam[(std::size_t{row} + side / 2) * kSide + col + side / 2] <= 20) continue;
                ++foamed;
                bool full = true;
                for (std::uint32_t y = 0; y < side && full; ++y) for (std::uint32_t x = 0; x < side; ++x) full = full && foam[(std::size_t{row} + y) * kSide + col + x] > 40;
                closed += full ? 1u : 0u;
            }
    }
    wa::detach_renderer(*g.r);
    return foamed != 0 ? static_cast<double>(closed) / static_cast<double>(foamed) : 1.0;
}
}  // namespace

// the lee of a stone from 10 m up (28 mm a pixel): foam lies there as threads, hardly any of it in a closed patch of 0.2 m, at any of six moments
JAGE_TEST(foam, foam_behind_a_stone_is_torn_and_not_a_closed_strip) {
    std::size_t foamed = 0;
    const double share = closed_foam(10, 7, foamed);
    if (share < 0) return;
    std::printf("    behind a stone: %zu foamed pixels over six moments, %.3f of them in a closed patch 0.2 m wide\n", foamed, share);
    JAGE_CHECK(foamed > 2000 && share < 0.035);
}

// Bug: the bake's lee is as wide as its stone and ends straight, so the foam behind a stone filled a rectangle. It narrows downstream
JAGE_TEST(foam, the_foam_behind_a_stone_narrows_downstream) {
    const wa::FlowField river = stone_river(0.25f);
    const std::vector<float> breaks = wa::detail::breaking_water(river);
    const float cell = (river.max.x - river.min.x) / static_cast<float>(river.width);
    // the lee's width at so many metres behind the stone's middle, by its cells and by the cells before the cure
    const auto width = [&](float behind, bool before) {
        const auto i = static_cast<std::uint32_t>((-3.0f + behind - river.min.x) / cell);
        float sum = 0;
        for (std::uint32_t j = 0; j < river.height; ++j) {
            const std::size_t c = std::size_t{j} * river.width + i;
            if ((before ? wa::detail::water_breaks(river.cells[c]) : breaks[c]) > 0.2f) sum += cell;
        }
        return sum;
    };
    std::printf("    the lee of a stone 2 m wide, 1.5, 2.5, 3.5 and 4.5 m behind its middle: %.2f, %.2f, %.2f and %.2f m; as baked %.2f, %.2f, %.2f and %.2f m\n", static_cast<double>(width(1.5f, false)), static_cast<double>(width(2.5f, false)), static_cast<double>(width(3.5f, false)), static_cast<double>(width(4.5f, false)),
                static_cast<double>(width(1.5f, true)), static_cast<double>(width(2.5f, true)), static_cast<double>(width(3.5f, true)), static_cast<double>(width(4.5f, true)));
    JAGE_CHECK(width(1.5f, false) >= 1.0f && width(3.5f, false) <= 0.8f * width(1.5f, false) && width(4.5f, false) <= 0.6f * width(1.5f, false));
}

// Bug: river foam was cut from a noise, so seen close it was white from edge to edge. From 3 m up (8.5 mm a pixel) it is bubbles and holes
JAGE_TEST(foam, foam_seen_close_is_bubbles_and_holes) {
    std::size_t foamed = 0;
    const double share = closed_foam(3, 9, foamed);
    if (share < 0) return;
    std::printf("    behind a stone from close: %zu foamed pixels over six moments, %.3f of them in a closed patch 8 cm wide\n", foamed, share);
    JAGE_CHECK(foamed > 12000 && share < 0.1);
}

// Acceptance: one moment of shear foam renders the same bits twice
JAGE_TEST(foam, a_moment_renders_the_same_bits_twice) {
    Rig g;
    if (!rig(g, 40)) return;
    (void)wa::set_flow_field(g.w, g.lake, field(0.5f, step));
    std::vector<double> a, b;
    JAGE_CHECK(frame(g, rn::WaterWeatherTier::High, rn::WaterSurfaceDetail::Full, a) && frame(g, rn::WaterWeatherTier::High, rn::WaterSurfaceDetail::Full, b));
    JAGE_CHECK(a == b);
    wa::detach_renderer(*g.r);
}

// the share along the flow of the foam's gradient energy, its shape without the lace (the mean of 5 x 5 pixels, 0.57 m), within 4 m of a layer 4 m wide,
// from 40 m up, over six moments 2 s apart from 10 s
bool layer_foam(Rig& g, double& along, std::uint32_t& foamed) {
    (void)wa::set_flow_field(g.w, g.lake, field(0.5f, [](float, float z) { return wa::FlowCell{0.75f * (1.0f - std::tanh(z / 2.0f)), 0, 0}; }));
    const double metres = 2.0 * 40.0 * std::tan(20.0 * 3.14159265358979 / 180.0) / kSide;
    double gxx = 0, all = 0;
    foamed = 0;
    for (int moment = 0; moment < 6; ++moment) {
        std::vector<double> foam;
        if (!foam_mask(g, foam, 10.0 + 2.0 * moment)) return false;
        std::vector<double> soft(foam.size());
        for (std::size_t y = 2; y + 2 < kSide; ++y)
            for (std::size_t x = 2; x + 2 < kSide; ++x) {
                double sum = 0;
                for (std::size_t v = y - 2; v <= y + 2; ++v)
                    for (std::size_t u = x - 2; u <= x + 2; ++u) sum += foam[v * kSide + u];
                soft[y * kSide + x] = sum / 25;
            }
        for (std::size_t y = 3; y + 3 < kSide; ++y) {
            if (std::fabs((static_cast<double>(y) + 0.5 - kSide / 2.0) * metres) > 4) continue;
            for (std::size_t x = 3; x + 3 < kSide; ++x) {
                const std::size_t i = y * kSide + x;
                const double gx = soft[i + 1] - soft[i - 1], gz = soft[i + kSide] - soft[i - kSide];
                gxx += gx * gx;
                all += gx * gx + gz * gz;
                if (foam[i] > 20) ++foamed;
            }
        }
    }
    wa::detach_renderer(*g.r);
    along = gxx / std::max(all, 1e-30);
    return true;
}

// Acceptance (manual 37, "Flow foam"): the foam winds into the eddies a layer rolls up: across a layer 4 m wide (1.5 m/s to still
// water) its shape runs along the flow at 0.153, at 0.050 where the lines stay straight
JAGE_TEST(foam, the_lines_wind_into_the_layers_eddies) {
    Rig g;
    if (!rig(g, 40)) return;
    double along = 0;
    std::uint32_t foamed = 0;
    JAGE_CHECK(layer_foam(g, along, foamed));
    std::printf("    %u foam pixels in the layer; the share of its shape's gradient energy along the flow %.4f\n", foamed, along);
    JAGE_CHECK(foamed > 5000 && along > 0.1);
}

namespace {
// One probe of eddy_wound as the shader library compiles it (fixtures/eddy_probe.slang): a pixel per sample point of a grid from
// `corner` in steps of `step` metres, at a vorticity and age; the RGBA16F values row by row
bool eddy_probe(Rig& g, const char* entry, float corner, float step, float vorticity, float age, std::vector<float>& out) {
    rn::FullscreenFeatureDesc d;
    d.name = "eddy-probe";
    d.shader = std::string(JAGE_WATER_FIXTURES) + "/eddy_probe.slang";
    d.entry = entry;
    d.event = rn::RenderPassEvent::AfterRendering;
    d.params[0] = d.params[1] = corner;
    d.params[2] = step;
    d.params[4] = vorticity;
    d.params[5] = age;
    auto made = std::make_unique<rn::FullscreenFeature>(d);
    const rn::FullscreenFeature& feature = *made;
    g.r->add_feature(std::move(made));
    // a compile reads no source outside the shader roots (manual 07, "Shader roots")
    const jage::shaders::ProjectRootScope project(JAGE_WATER_FIXTURES);
    rn::RenderSettings s;
    s.width = kSide;
    s.height = kSide;
    s.post = false;
    std::string error;
    bool ok = g.r->render_to_float(g.w, s, out, error);
    // without its program the pass stays out and the picture is the scene's
    if (ok && !feature.error().empty()) { ok = false; error = feature.error(); }
    if (!ok) std::printf("    probe %s failed: %s\n", entry, error.c_str());
    (void)g.r->remove_feature("eddy-probe");
    return ok && out.size() == std::size_t{kSide} * kSide * 4;
}
}  // namespace

// Acceptance (manual 37, "Flow foam"): a sample point turns against the vorticity (+0.4 and -0.4 per second, 4 s: 2.4 rad at a centre),
// so the image turns with the water; it keeps its distance to its cell's centre, and nothing beyond 2.4 m of a centre moves
JAGE_TEST(foam, the_sample_points_turn_against_the_vorticity) {
    Rig g;
    if (!rig(g, 40)) return;
    for (const float vorticity : {0.4f, -0.4f}) {
        std::vector<float> v;
        JAGE_CHECK(eddy_probe(g, "fsSense", -24, 48.0f / kSide, vorticity, 4, v));
        std::uint32_t moved = 0, wrong = 0, stretched = 0, far_moved = 0;
        for (std::size_t i = 0; i + 3 < v.size(); i += 4) {
            const double cross = static_cast<double>(v[i]), dot = static_cast<double>(v[i + 1]), r = static_cast<double>(v[i + 2]), shift = static_cast<double>(v[i + 3]);
            if (r > 2.41 && shift > 1e-4) ++far_moved;
            if (shift < 1e-3) continue;
            ++moved;
            if (vorticity > 0 ? cross >= 0 : cross <= 0) ++wrong;
            if (std::fabs(std::hypot(cross, dot) - r * r) > 2e-3 * r * r + 1e-4) ++stretched;
        }
        std::printf("    vorticity %+.1f: %u of %u points moved; %u turned the wrong way, %u changed their distance to the centre, %u beyond 2.41 m moved\n", static_cast<double>(vorticity), moved, kSide * kSide, wrong, stretched, far_moved);
        JAGE_CHECK(moved > kSide * kSide / 3 && wrong == 0 && stretched == 0 && far_moved == 0);
    }
    wa::detach_renderer(*g.r);
}

// Acceptance (manual 37, "Flow foam"): no seam at the eddy cells' borders: with the shader's hashed centres along 32 borders each way
// over 192 m and a turn of 6.75 rad (0.375 per second for 12 s), points 1 mm apart across a border land at most 1.5 mm apart
JAGE_TEST(foam, the_eddy_cells_meet_without_a_seam) {
    Rig g;
    if (!rig(g, 40)) return;
    std::vector<float> v;
    JAGE_CHECK(eddy_probe(g, "fsSeam", 0, 0, 0.375f, 12, v));
    double worst = 0, reach = 0;
    for (std::size_t i = 0; i + 3 < v.size(); i += 4) {
        worst = std::max({worst, static_cast<double>(v[i]), static_cast<double>(v[i + 1])});
        reach = std::max(reach, static_cast<double>(v[i + 2]));
    }
    std::printf("    the largest jump across a cell border %.2e m (the points 1e-3 m apart); the most a point 0.5 mm from a border moves %.2e m\n", worst, reach);
    JAGE_CHECK(worst > 0 && worst < 1.5e-3 && reach < 1e-4);
    wa::detach_renderer(*g.r);
}

// Acceptance (manual 37, "Flow foam"): the footprint eddy_wound returns is its Jacobian: over 4 x 4 cells at a turn of 6.75 rad its
// columns match central differences of the returned point within 0.01 plus half a percent
JAGE_TEST(foam, the_wound_footprint_is_the_warps_jacobian) {
    Rig g;
    if (!rig(g, 40)) return;
    std::vector<float> j, fd;
    JAGE_CHECK(eddy_probe(g, "fsFootprint", -12, 24.0f / kSide, 0.375f, 12, j) && eddy_probe(g, "fsDifference", -12, 24.0f / kSide, 0.375f, 12, fd));
    double worst = 0, largest = 0;
    std::uint32_t off = 0, warped = 0;
    for (std::size_t i = 0; i + 3 < j.size() && i + 3 < fd.size(); i += 4) {
        double err = 0, size = 0;
        for (std::size_t c = 0; c < 4; ++c) {
            err = std::max(err, std::fabs(static_cast<double>(j[i + c]) - static_cast<double>(fd[i + c])));
            size = std::max(size, std::fabs(static_cast<double>(j[i + c])));
        }
        if (std::fabs(static_cast<double>(j[i]) - 1) + std::fabs(static_cast<double>(j[i + 1])) + std::fabs(static_cast<double>(j[i + 2])) + std::fabs(static_cast<double>(j[i + 3]) - 1) > 1e-3) ++warped;
        worst = std::max(worst, err);
        largest = std::max(largest, size);
        if (err > 0.01 + 0.005 * size) ++off;
    }
    std::printf("    %u of %u points warped; the footprint against central differences: largest entry %.3f, worst difference %.2e, %u off\n", warped, kSide * kSide, largest, worst, off);
    JAGE_CHECK(warped > kSide * kSide / 3 && off == 0);
    wa::detach_renderer(*g.r);
}

// Acceptance (manual 37, "Flow foam"): the turn clamps at plus or minus 4 pi (vorticity 3 per second, age 12 s: unclamped 54 rad), and
// the clamped footprint matches central differences of the clamped warp
JAGE_TEST(foam, the_turn_clamps_at_four_pi_and_keeps_the_jacobian_consistent) {
    constexpr double kPi = 3.14159265358979323846;
    Rig g;
    if (!rig(g, 40)) return;
    std::vector<float> v;
    JAGE_CHECK(eddy_probe(g, "fsSense", -24, 48.0f / kSide, 3.0f, 12.0f, v));
    std::uint32_t mid = 0, angle_off = 0, stretched = 0, far_moved = 0;
    double worst_angle = 0;
    for (std::size_t i = 0; i + 3 < v.size(); i += 4) {
        const double cross = static_cast<double>(v[i]), dot = static_cast<double>(v[i + 1]), r = static_cast<double>(v[i + 2]), shift = static_cast<double>(v[i + 3]);
        if (r > 2.41 && shift > 1e-4) ++far_moved;
        if (r <= 0.4 || r >= 2.0) continue;
        ++mid;
        const double w = 1.0 - r / 2.4;
        const double diff = std::fabs(std::remainder(std::atan2(cross, dot) - (-4.0 * kPi * w * w), 2.0 * kPi));
        worst_angle = std::max(worst_angle, diff);
        if (diff > 0.03) ++angle_off;
        if (std::fabs(std::hypot(cross, dot) - r * r) > 2e-3 * r * r + 1e-4) ++stretched;
    }
    std::printf("    4 pi clamp at 3 /s, 12 s: %u mid-radius points, worst angle diff %.4f rad (%u off), %u stretched, %u beyond 2.41 m moved\n", mid, worst_angle, angle_off, stretched, far_moved);
    JAGE_CHECK(mid > kSide * kSide / 5 && angle_off == 0 && stretched == 0 && far_moved == 0);
    std::vector<float> j, fd;
    JAGE_CHECK(eddy_probe(g, "fsFootprint", -12, 24.0f / kSide, 3.0f, 12.0f, j) && eddy_probe(g, "fsDifference", -12, 24.0f / kSide, 3.0f, 12.0f, fd));
    double worst = 0, largest = 0;
    std::uint32_t off = 0, warped = 0;
    for (std::size_t i = 0; i + 3 < j.size() && i + 3 < fd.size(); i += 4) {
        double err = 0, size = 0;
        for (std::size_t c = 0; c < 4; ++c) {
            err = std::max(err, std::fabs(static_cast<double>(j[i + c]) - static_cast<double>(fd[i + c])));
            size = std::max(size, std::fabs(static_cast<double>(j[i + c])));
        }
        if (std::fabs(static_cast<double>(j[i]) - 1) + std::fabs(static_cast<double>(j[i + 1])) + std::fabs(static_cast<double>(j[i + 2])) + std::fabs(static_cast<double>(j[i + 3]) - 1) > 1e-3) ++warped;
        worst = std::max(worst, err);
        largest = std::max(largest, size);
        if (err > 0.01 + 0.005 * size) ++off;
    }
    std::printf("    4 pi clamp footprint: %u warped, largest entry %.3f, worst diff %.2e, %u off\n", warped, largest, worst, off);
    JAGE_CHECK(warped > kSide * kSide / 3 && off == 0);
    wa::detach_renderer(*g.r);
}

// Acceptance (manual 37, "Flow foam"): drift_footprint is the Jacobian of x - v(x) t for a parallel shear layer
JAGE_TEST(foam, the_drift_footprint_is_the_parallel_layers_jacobian) {
    Rig g;
    if (!rig(g, 40)) return;
    std::vector<float> j, fd;
    JAGE_CHECK(eddy_probe(g, "fsDriftFootprint", -6, 12.0f / kSide, 0, 6.0f, j) && eddy_probe(g, "fsDriftDifference", -6, 12.0f / kSide, 0, 6.0f, fd));
    double worst = 0, largest = 0;
    std::uint32_t off = 0, sheared = 0;
    for (std::size_t i = 0; i + 3 < j.size() && i + 3 < fd.size(); i += 4) {
        double err = 0, size = 0;
        for (std::size_t c = 0; c < 4; ++c) {
            err = std::max(err, std::fabs(static_cast<double>(j[i + c]) - static_cast<double>(fd[i + c])));
            size = std::max(size, std::fabs(static_cast<double>(j[i + c])));
        }
        if (std::fabs(static_cast<double>(j[i]) - 1) + std::fabs(static_cast<double>(j[i + 1])) + std::fabs(static_cast<double>(j[i + 2])) + std::fabs(static_cast<double>(j[i + 3]) - 1) > 0.1) ++sheared;
        worst = std::max(worst, err);
        largest = std::max(largest, size);
        if (err > 0.01 + 0.005 * size) ++off;
    }
    std::printf("    drift Jacobian: %u of %u sheared points, largest entry %.3f, worst diff %.2e, %u off\n", sheared, kSide * kSide, largest, worst, off);
    JAGE_CHECK(sheared > kSide * kSide / 4 && off == 0);
    wa::detach_renderer(*g.r);
}

// Acceptance (manual 37, "Flow fields"): a field's texels are the same bits on every machine, on the solver's grid and over it.
JAGE_TEST(foam, a_flow_fields_texels_are_the_same_bits_on_every_machine) {
    const auto bits = [](std::uint32_t width, std::uint32_t height) {
        wa::FlowField f;
        f.min = {-31, 7};
        f.max = {112, 96};
        f.width = width;
        f.height = height;
        for (std::uint32_t j = 0; j < height; ++j)
            for (std::uint32_t i = 0; i < width; ++i) {
                const auto step = [&](std::uint32_t a, std::uint32_t b, std::uint32_t m) { return static_cast<float>(static_cast<int>((i * a + j * b) % m) - static_cast<int>(m / 2)) / 64.0f; };
                f.cells.push_back(wa::FlowCell{step(3, 5, 97), step(7, 2, 61), step(1, 1, 32) + 0.25f});
            }
        const std::vector<std::uint16_t> texels = wa::detail::flow_texels(f);
        return jage::core::xxh64(texels.data(), texels.size() * 2);
    };
    const std::uint64_t small = bits(150, 96), large = bits(230, 61);
    std::printf("    150 x 96 cells %016llx, 230 x 61 cells %016llx\n", static_cast<unsigned long long>(small), static_cast<unsigned long long>(large));
    JAGE_CHECK(small == 0x4dc46471e27c7fa8ull && large == 0xe932c6b8235b1b0full);
}

// Acceptance (manual 37, "Flow foam"): flow_shear computes vorticity dvz/dx - dvx/dz as +2 on a counter-clockwise solid rotation
JAGE_TEST(foam, flow_shear_vorticity_is_positive_on_a_counter_clockwise_rotation) {
    const auto solid = [](float sign) {
        wa::FlowField f;
        f.min = {-8, -8};
        f.max = {8, 8};
        f.width = f.height = 16;
        for (std::uint32_t j = 0; j < f.height; ++j)
            for (std::uint32_t i = 0; i < f.width; ++i) {
                const float x = -8.0f + (static_cast<float>(i) + 0.5f);
                const float z = -8.0f + (static_cast<float>(j) + 0.5f);
                f.cells.push_back(wa::FlowCell{-sign * z, sign * x, 0});
            }
        return f;
    };
    const float expected_shear = std::sqrt(2.0f);
    for (const float sign : {1.0f, -1.0f}) {
        const std::vector<float> sv = wa::detail::flow_shear(solid(sign));
        JAGE_CHECK(sv.size() == std::size_t{16} * 16 * 2);
        double max_shear_err = 0, max_vort_err = 0;
        for (std::size_t k = 0; k + 1 < sv.size(); k += 2) {
            max_shear_err = std::max(max_shear_err, std::fabs(static_cast<double>(sv[k]) - static_cast<double>(expected_shear)));
            max_vort_err = std::max(max_vort_err, std::fabs(static_cast<double>(sv[k + 1]) - static_cast<double>(2.0f * sign)));
        }
        std::printf("    solid rotation (%+.0f): shear err %.2e, vorticity err %.2e (expected %+.1f)\n", static_cast<double>(sign), max_shear_err, max_vort_err, static_cast<double>(2.0f * sign));
        JAGE_CHECK(max_shear_err < 1e-4 && max_vort_err < 1e-4);
    }
    const std::vector<float> layer = wa::detail::flow_shear(field(0.5f, [](float, float z) { return wa::FlowCell{0.75f * (1.0f - std::tanh(z / 2.0f)), 0, 0}; }));
    const std::size_t centre = (std::size_t{200} * 400 + 200) * 2;
    std::printf("    4 m shear layer centre: shear %.4f, vorticity %.4f\n", static_cast<double>(layer[centre]), static_cast<double>(layer[centre + 1]));
    JAGE_CHECK(layer[centre + 1] > 0.35f && layer[centre + 1] < 0.40f);
}

// ---- the bed under a clear lake (manual 37, "The bed under moving ripples") ----

namespace {
constexpr int kFine = 3;               // the true picture has this many samples a pixel along each axis
constexpr std::uint32_t kBed = 768;    // pixels a side: the ripples bend the bed by a share of the picture's width

void look_down(Rig& g, float degrees) {
    const float half = degrees * 0.00872664626f;
    g.w.get<Transform>(g.cam)->rotation = {-std::sin(half), 0, 0, std::cos(half)};
}
// a cube of `size` metres at `at` in a texture of 256 x 256 texels a repeat of `tile` metres, grey by `shade`(x, y)
template <typename F> void grained(Rig& g, const char* name, std::uint64_t id, jage::schema::Vec3 at, jage::schema::Vec3 size, float tile, F shade) {
    constexpr std::uint32_t kTexels = 256;
    const std::uint64_t texture = g.r->create_texture(name, kTexels, kTexels, rn::TextureFormat::RGBA8, true, false);
    std::vector<rn::Color32> texels(std::size_t{kTexels} * kTexels);
    for (std::uint32_t y = 0; y < kTexels; ++y) for (std::uint32_t x = 0; x < kTexels; ++x) { const std::uint8_t v = shade(x, y); texels[std::size_t{y} * kTexels + x] = rn::Color32{v, v, v, 255}; }
    JAGE_CHECK(g.r->runtime_texture(texture)->set_pixels32(texels) && g.r->apply_texture(texture));
    rn::RuntimeMaterial look("Lit");
    (void)look.set_texture("_BaseMap", rn::Renderer::texture_reference(texture));
    (void)look.set_vector("_BaseMap_ST", {size.x / tile, (size.z > size.y ? size.z : size.y) / tile, 0, 0});
    (void)look.set_float("_Smoothness", 0);
    g.r->bind_mesh(id, g.r->meshes().add_primitive(name, rn::make_cube(1)));
    const e::Entity body = g.w.create<Transform, rn::MeshRenderer>();
    g.w.get<Transform>(body)->position = at;
    g.w.get<Transform>(body)->scale = size;
    g.w.get<rn::MeshRenderer>(body)->mesh.id = id;
    g.w.get<rn::MeshRenderer>(body)->material.id = g.r->create_material(name, look);
}
// a stream of 1.6 m/s in a wind of 4 m/s over gravel 80 cm under it, grains of 5 mm, before a camera 1.7 m up that looks 35 degrees down
void stream(Rig& g) {
    (void)wa::set_flow_field(g.w, g.lake, field(1, [](float, float) { return wa::FlowCell{1.5f, 0.55f, 0}; }));
    g.w.get<wa::Water>(g.lake)->ripple_strength = 1;
}
bool gravel(Rig& g) {
    if (!rig(g, 1.7f)) return false;
    g.w.destroy(g.ocean);
    const e::Entity air = g.w.create<Transform, jage::weather::Weather>();
    g.w.get<jage::weather::Weather>(air)->preset = jage::weather::WeatherPreset::Custom;
    g.w.get<jage::weather::Weather>(air)->wind_speed = 4;
    stream(g);
    look_down(g, 35);
    grained(g, "bed-gravel", 884, {0, -1.3f, 0}, {102.4f, 1, 102.4f}, 1.28f, [](std::uint32_t x, std::uint32_t y) { return static_cast<std::uint8_t>(40 + jage::core::hash_combine(x + 1, y + 1) % 160); });
    return true;
}
// `frames` frames at 60 a second up to `seconds` with a method, their luma in `last` and what each differs from the one before over the last 30
bool film(Rig& g, rn::WaterWeatherTier tier, rn::AaMethod method, std::uint32_t copy, int frames, int fine, std::vector<double>& last, double* flicker = nullptr) {
    g.r->reset_history();
    const std::uint32_t side = kBed * static_cast<std::uint32_t>(fine);
    rn::RenderSettings s;
    s.width = s.height = side;
    s.msaa = 1;
    s.post = false;
    s.water_weather_tier = tier;
    s.opaque_downsampling = copy;
    s.aa_method = method;
    s.aa_sharpness = 0;
    std::vector<std::uint8_t> px;
    std::string error;
    std::vector<double> before;
    double sum = 0;
    int counted = 0;
    for (int k = 0; k < frames; ++k) {
        s.time_seconds = 10.0 + static_cast<double>(k + 1 - frames) / 60.0;
        if (!g.r->render_to_image(g.w, s, px, error)) { std::printf("    render failed: %s\n", error.c_str()); return false; }
        std::vector<double> luma(std::size_t{kBed} * kBed, 0);
        for (std::size_t i = 0; i < std::size_t{side} * side; ++i)
            luma[i / side / static_cast<std::size_t>(fine) * kBed + i % side / static_cast<std::size_t>(fine)] += (0.2126 * px[i * 4] + 0.7152 * px[i * 4 + 1] + 0.0722 * px[i * 4 + 2]) / (fine * fine);
        if (k >= frames - 30 && !before.empty()) {
            for (std::size_t i = 0; i < luma.size(); ++i) sum += std::fabs(luma[i] - before[i]) / static_cast<double>(luma.size());
            ++counted;
        }
        before = std::move(luma);
    }
    last = std::move(before);
    if (flicker != nullptr) *flicker = sum / std::max(counted, 1);
    return true;
}
// how much of the true picture's fine detail (a pixel against its 5 x 5 neighbours) another shows at the same place, over rows `from` to `to`
double kept(const std::vector<double>& truth, const std::vector<double>& other, std::uint32_t from, std::uint32_t to) {
    double both = 0, own = 0;
    for (std::uint32_t y = from; y < to; ++y)
        for (std::uint32_t x = 4; x + 4 < kBed; ++x) {
            double a = 0, b = 0;
            for (std::uint32_t j = y - 2; j <= y + 2; ++j) for (std::uint32_t i = x - 2; i <= x + 2; ++i) { a += truth[std::size_t{j} * kBed + i] / 25; b += other[std::size_t{j} * kBed + i] / 25; }
            const std::size_t at = std::size_t{y} * kBed + x;
            both += (truth[at] - a) * (other[at] - b);
            own += (truth[at] - a) * (truth[at] - a);
        }
    return both / std::max(own, 1e-9);
}
}  // namespace

// Bug: water read its bed from a copy of the scene at half size, so clear water softened every pebble. Above tier low the copy is the scene's size
JAGE_TEST(bed, clear_water_reads_its_bed_at_full_size) {
    JAGE_CHECK(rn::RenderSettings{}.opaque_downsampling == 0);
    for (const char* tier : {"low", "deck", "medium", "high"}) {
        const jage::core::json::Value preset = rn::quality_preset(tier);
        const jage::core::json::Value* copy = preset.find("opaque_downsampling");
        JAGE_CHECK((tier[0] == 'l' || tier[0] == 'd') == (copy != nullptr && copy->as_string() == "2x_bilinear"));
    }
    Rig g;
    if (!gravel(g)) return;
    std::vector<double> truth, full, half;
    if (!film(g, rn::WaterWeatherTier::High, rn::AaMethod::None, 0, 3, kFine, truth) || !film(g, rn::WaterWeatherTier::High, rn::AaMethod::None, rn::RenderSettings{}.opaque_downsampling, 3, 1, full) ||
        !film(g, rn::WaterWeatherTier::High, rn::AaMethod::None, 1, 3, 1, half)) return;
    std::printf("    the bed's fine detail in one frame: %.3f of the true picture's, %.3f from a copy at half size\n", kept(truth, full, 300, 750), kept(truth, half, 300, 750));
    JAGE_CHECK(kept(truth, full, 300, 750) > 0.85);
    wa::detach_renderer(*g.r);
}

// Bug: the temporal method held the bed still while the ripples moved it by a pixel or two, and averaged up to 32 frames of it. It follows
// the bed now: 48 frames of a stream keep the pebbles, and a pond that hardly moves does not flicker more than it did
JAGE_TEST(bed, the_temporal_method_follows_the_bed_under_moving_ripples) {
    Rig g;
    if (!gravel(g)) return;
    if (!rn::temporal_capable(g.dev->capabilities())) return;
    for (const rn::WaterWeatherTier tier : {rn::WaterWeatherTier::High, rn::WaterWeatherTier::Medium}) {
        std::vector<double> truth, plain, held, calm;
        double flicker[2] = {0, 0}, still[2] = {0, 0};
        stream(g);
        if (!film(g, tier, rn::AaMethod::None, 0, 3, kFine, truth) || !film(g, tier, rn::AaMethod::None, 0, 34, 1, plain, &flicker[0]) || !film(g, tier, rn::AaMethod::Temporal, 0, 48, 1, held, &flicker[1])) return;
        wa::clear_flow_field(g.w, g.lake);
        g.w.get<wa::Water>(g.lake)->ripple_strength = 0.1f;
        if (!film(g, tier, rn::AaMethod::None, 0, 34, 1, calm, &still[0]) || !film(g, tier, rn::AaMethod::Temporal, 0, 48, 1, calm, &still[1])) return;
        std::printf("    %s: the bed's fine detail %.3f of the true picture's under the temporal method, %.3f without it; a frame differs from the one before by %.3f and %.3f levels, over a still pond by %.3f and %.3f\n",
                    tier == rn::WaterWeatherTier::High ? "High" : "Medium", kept(truth, held, 300, 750), kept(truth, plain, 300, 750), flicker[1], flicker[0], still[1], still[0]);
        JAGE_CHECK(kept(truth, held, 300, 750) > (tier == rn::WaterWeatherTier::High ? 0.63 : 0.665));
        // a steady bed changes from frame to frame no more than the true picture, and the pond as before the cure (2.63 and 2.65 levels)
        // with all of the fine ripples' slope bending the bed 9.6 and 8.9 levels without the method
        JAGE_CHECK(flicker[1] < flicker[0] && flicker[0] < 7 && still[1] < 2.7);
    }
    wa::detach_renderer(*g.r);
}

// The mirror moves otherwise than the bed: a wall of bars 12 m away, mirrored in the rippled lake, keeps what the temporal method kept of it
JAGE_TEST(bed, a_mirror_under_ripples_is_not_smeared) {
    Rig g;
    if (!gravel(g)) return;
    if (!rn::temporal_capable(g.dev->capabilities())) return;
    look_down(g, 14);
    g.w.get<wa::Water>(g.lake)->detail = 0;  // the fine ripples break the bars themselves
    grained(g, "mirror-bars", 885, {0, 3, -14}, {40, 6, 1}, 8, [](std::uint32_t x, std::uint32_t) { return static_cast<std::uint8_t>((x / 16) % 2 != 0 ? 230 : 25); });
    for (const rn::WaterWeatherTier tier : {rn::WaterWeatherTier::High, rn::WaterWeatherTier::Medium}) {
        std::vector<double> truth, plain, held;
        if (!film(g, tier, rn::AaMethod::None, 0, 3, kFine, truth) || !film(g, tier, rn::AaMethod::None, 0, 3, 1, plain) || !film(g, tier, rn::AaMethod::Temporal, 0, 48, 1, held)) return;
        std::printf("    %s: the mirrored bars' fine detail %.3f of the true picture's under the temporal method, %.3f without it\n", tier == rn::WaterWeatherTier::High ? "High" : "Medium", kept(truth, held, 330, 600), kept(truth, plain, 330, 600));
        JAGE_CHECK(kept(truth, held, 330, 600) > (tier == rn::WaterWeatherTier::High ? 0.31 : 0.37));
    }
    wa::detach_renderer(*g.r);
}

// Bug: the temporal method held river foam still while the current carried it on, and drew its bubbles out into smooth bands
JAGE_TEST(bed, foam_on_a_stream_keeps_its_holes) {
    Rig g;
    if (!rig(g, 3)) return;
    if (!rn::temporal_capable(g.dev->capabilities())) return;
    stone_stream(g);
    for (const rn::WaterWeatherTier tier : {rn::WaterWeatherTier::High, rn::WaterWeatherTier::Medium}) {
        std::vector<double> truth, bare, plain, held;
        g.w.get<wa::Water>(g.lake)->flow_foam = 0;
        if (!film(g, tier, rn::AaMethod::None, 0, 3, kFine, bare)) return;
        g.w.get<wa::Water>(g.lake)->flow_foam = 1;
        if (!film(g, tier, rn::AaMethod::None, 0, 3, kFine, truth) || !film(g, tier, rn::AaMethod::None, 0, 3, 1, plain) || !film(g, tier, rn::AaMethod::Temporal, 0, 48, 1, held)) return;
        std::size_t foamed = 0;
        for (std::size_t i = 0; i < truth.size(); ++i) {
            if (truth[i] - bare[i] > 20) { ++foamed; continue; }
            truth[i] = plain[i] = held[i] = bare[i];
        }
        std::printf("    %s: %zu foamed pixels, their fine detail %.3f of the true picture's under the temporal method, %.3f without it\n", tier == rn::WaterWeatherTier::High ? "High" : "Medium", foamed, kept(truth, held, 4, kBed - 4), kept(truth, plain, 4, kBed - 4));
        JAGE_CHECK(foamed > 10000 && kept(truth, held, 4, kBed - 4) > 0.72);
    }
    wa::detach_renderer(*g.r);
}
