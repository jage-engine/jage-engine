// Flow fields and the water clock in the water's shading (manual 37, "Flow fields", "The water clock"): the ripples ride the field
// without a pulse at the field's speed, a still part stands, turbulence makes foam, the surface time alone moves lakes and rivers.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "jage/core/frame_thread.hpp"
#include "jage/core/geo.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/memory.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/ids.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/runtime_material.hpp"
#include "jage/renderer/test_scene.hpp"
#include "jage/renderer/water_material.hpp"
#include "jage/spline/spline.hpp"
#include "jage/test/reference.hpp"
#include "jage/water/fall.hpp"
#include "jage/water/river_current.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/transform.hpp"
#include "jage/scene/origin.hpp"
#include "jage/spline/spline.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "jage/water/render.hpp"
#include "jage/water/water.hpp"

#include "at_rest.hpp"
#include "fall_capture.hpp"
#include "neighbours.hpp"
#include "ripple_map.hpp"
#include "ripple_tile.hpp"

namespace wa = jage::water;
namespace rn = jage::renderer;
namespace e = jage::ecs;
namespace sp = jage::spline;
using jage::scene::Transform;

namespace {
constexpr std::uint32_t kSide = 256;
constexpr double kHeight = 20, kFov = 40;
// metres a pixel spans on the water straight below a camera `height` up
double metres_per_pixel(double height) { return 2.0 * height * std::tan(kFov * 0.5 * 3.14159265358979 / 180.0) / kSide; }
const double kMetresPerPixel = metres_per_pixel(kHeight);

struct Rig {
    std::unique_ptr<jage::rhi::Device> dev;
    std::unique_ptr<rn::Renderer> r;
    e::World w;
    e::Entity lake, cam;
};
// a 200 m lake at y 0 under a camera 20 m up looking straight down (image right +x, down +z), a sun; `frozen`: a Calm ocean 500 m
// below whose clock (the presentation time, held) the ripples' cascades evolve on, so only the flow moves them
bool rig(Rig& g, bool frozen, float height = static_cast<float>(kHeight)) {
    g.dev = jage::test::create_native_device("water-flow-test", false, "water flow rendering");
    if (!g.dev) {
        if (!jage::test::graphics_device_declared()) jage::test::skip("water flow rendering needs a graphics device");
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
    const e::Entity cam = g.w.create<Transform, rn::Camera>();
    g.w.get<Transform>(cam)->position = {0, height, 0};
    g.w.get<Transform>(cam)->rotation = {-0.70710678f, 0, 0, 0.70710678f};
    g.w.get<rn::Camera>(cam)->main = true;
    g.w.get<rn::Camera>(cam)->fov = static_cast<float>(kFov);
    g.cam = cam;
    const e::Entity sun = g.w.create<Transform, rn::Light>();
    g.w.get<Transform>(sun)->rotation = {-0.5f, 0.2f, 0, 0.84f};
    g.w.get<rn::Light>(sun)->kind = rn::LightKind::Directional;
    rn::set_reference_intensity(*g.w.get<rn::Light>(sun), 2);
    g.w.get<rn::Light>(sun)->shadows = false;
    if (frozen) {
        const e::Entity oe = g.w.create<Transform, wa::Ocean>();
        g.w.get<Transform>(oe)->position = {0, -500, 0};
        g.w.get<wa::Ocean>(oe)->preset = wa::OceanPreset::Calm;
        g.w.get<wa::Ocean>(oe)->weather = wa::WeatherLink::Manual;
    }
    g.lake = g.w.create<Transform, wa::Water>();
    g.w.get<Transform>(g.lake)->position = {0, -1, 0};
    g.w.get<wa::Water>(g.lake)->size = {200, 2, 200};
    g.w.get<wa::Water>(g.lake)->detail = 0;  // the fine ripples run on their own over the ones measured here
    return true;
}
rn::RenderSettings settings(double seconds, std::uint32_t side = kSide) {
    rn::RenderSettings s;
    s.width = side;
    s.height = side;
    s.time_seconds = seconds;
    s.post = false;
    s.water_weather_tier = rn::WaterWeatherTier::High;
    return s;
}
// a field over the lake in cells of 1 m from a function of the cell centre
template <typename F> wa::FlowField field(F cell) {
    wa::FlowField f;
    f.min = {-100, -100};
    f.max = {100, 100};
    f.width = f.height = 200;
    for (std::uint32_t j = 0; j < 200; ++j)
        for (std::uint32_t i = 0; i < 200; ++i) f.cells.push_back(cell(static_cast<float>(i) - 99.5f, static_cast<float>(j) - 99.5f));
    return f;
}
// the water's slopes per pixel (x and z) from the pre-pass normal, the surface at `surface` seconds on the water clock
bool slopes(Rig& g, double presentation, double surface, std::vector<double>& sx, std::vector<double>& sz) {
    wa::set_surface_time(g.w, surface);
    std::vector<std::uint8_t> px;
    std::string error;
    // the first frame of a lake makes its runtime material, the next draws it
    if (wa::render_stats(*g.r).surfaces == 0 && !g.r->render_to_image(g.w, settings(presentation), px, error)) return false;
    if (!g.r->render_to_image(g.w, settings(presentation), px, error)) { std::printf("    render failed: %s\n", error.c_str()); return false; }
    std::vector<float> n;
    std::uint32_t w = 0, h = 0;
    if (!wa::read_front_normal(*g.r, n, w, h) || w != kSide || h != kSide) { const wa::RenderStats st = wa::render_stats(*g.r); std::printf("    no front normal: %u x %u, tier %u reflection %u surfaces %u\n", w, h, st.tier, st.reflection, st.surfaces); return false; }
    sx.assign(std::size_t{w} * h, 0);
    sz.assign(sx.size(), 0);
    for (std::size_t i = 0; i < sx.size(); ++i) { sx[i] = -static_cast<double>(n[i * 4]) / static_cast<double>(n[i * 4 + 1]); sz[i] = -static_cast<double>(n[i * 4 + 2]) / static_cast<double>(n[i * 4 + 1]); }
    return true;
}
double energy(const std::vector<double>& sx, const std::vector<double>& sz) {
    double sum = 0;
    for (std::size_t i = 0; i < sx.size(); ++i) sum += sx[i] * sx[i] + sz[i] * sz[i];
    return sum / static_cast<double>(sx.size());
}
// the shift in pixels (x, z) that carries frame a onto frame b over columns x0 to x1, by normalised correlation and a parabola at its peak
void shift(const std::vector<double>& a, const std::vector<double>& b, std::uint32_t x0, std::uint32_t x1, double& dx, double& dz) {
    constexpr int kReach = 14;
    std::vector<double> c((2 * kReach + 1) * (2 * kReach + 1), -2);
    const auto at = [&](int x, int z) -> double& { return c[static_cast<std::size_t>((z + kReach) * (2 * kReach + 1) + x + kReach)]; };
    int bx = 0, bz = 0;
    for (int z = -kReach; z <= kReach; ++z)
        for (int x = -kReach; x <= kReach; ++x) {
            double ab = 0, aa = 0, bb = 0;
            for (std::uint32_t row = kReach; row < kSide - kReach; ++row)
                for (std::uint32_t col = std::max<std::uint32_t>(x0, kReach); col < std::min<std::uint32_t>(x1, kSide - kReach); ++col) {
                    const double va = a[static_cast<std::size_t>(static_cast<int>(row) - z) * kSide + static_cast<std::size_t>(static_cast<int>(col) - x)], vb = b[std::size_t{row} * kSide + col];
                    ab += va * vb; aa += va * va; bb += vb * vb;
                }
            at(x, z) = ab / std::sqrt(aa * bb + 1e-30);
            if (at(x, z) > at(bx, bz)) { bx = x; bz = z; }
        }
    // then the translation that carries a onto b in the least squares, a bilinear between its pixels (Lucas and Kanade's step)
    dx = bx;
    dz = bz;
    const auto sample = [&](double x, double z) {
        const double fx = std::floor(x), fz = std::floor(z), u = x - fx, v = z - fz;
        const auto ix = static_cast<std::size_t>(fx), iz = static_cast<std::size_t>(fz);
        return (1 - v) * ((1 - u) * a[iz * kSide + ix] + u * a[iz * kSide + ix + 1]) + v * ((1 - u) * a[(iz + 1) * kSide + ix] + u * a[(iz + 1) * kSide + ix + 1]);
    };
    for (int it = 0; it < 12; ++it) {
        double gxx = 0, gxz = 0, gzz = 0, ex = 0, ez = 0;
        for (std::uint32_t row = kReach + 1; row < kSide - kReach - 1; ++row)
            for (std::uint32_t col = std::max<std::uint32_t>(x0, kReach + 1); col < std::min<std::uint32_t>(x1, kSide - kReach - 1); ++col) {
                const double x = col - dx, z = row - dz;
                const double gx = (sample(x + 0.5, z) - sample(x - 0.5, z)), gz = (sample(x, z + 0.5) - sample(x, z - 0.5));
                const double err = b[std::size_t{row} * kSide + col] - sample(x, z);
                gxx += gx * gx; gxz += gx * gz; gzz += gz * gz;
                ex += err * gx; ez += err * gz;
            }
        const double det = gxx * gzz - gxz * gxz;
        if (std::fabs(det) < 1e-30) return;
        // b(p) = a(p - d): a step of d moves the sample against the gradient
        const double sx = -(gzz * ex - gxz * ez) / det, sz = -(gxx * ez - gxz * ex) / det;
        dx += sx;
        dz += sz;
        if (std::fabs(sx) + std::fabs(sz) < 1e-4) break;
    }
}
double mean_difference(const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b) {
    double sum = 0;
    for (std::size_t i = 0; i < a.size(); ++i) sum += std::fabs(static_cast<double>(a[i]) - static_cast<double>(b[i]));
    return sum / static_cast<double>(a.size());
}
}  // namespace

JAGE_TEST(river_current, the_falling_sheet_has_moving_streaks_and_meets_both_reaches) {
    Rig g;
    if (!rig(g, true)) return;
    auto& world = g.w;
    world.destroy(g.lake);
    world.get<Transform>(g.cam)->position = {0, 5, 12};
    world.get<Transform>(g.cam)->rotation = {-0.12186934f, 0, 0, 0.99254615f};
    namespace sp = jage::spline;
    sp::link_spline_components();
    const auto body = world.create<Transform, sp::Spline, sp::SplineSweep, wa::Water>();
    world.get<wa::Water>(body)->kind = wa::WaterKind::River;
    world.get<wa::Water>(body)->flow_speed = 2;
    auto& line = *world.get<sp::Spline>(body);
    line.points.clear();
    line.tension = 0;
    for (const float z : {-25.0f, 25.0f}) {
        line.points.push_back({0, z < 0 ? 4.0f : 0.0f, z});
        world.get<sp::SplineSweep>(body)->widths.push_back(8);
    }
    const wa::RiverSection path[] = {
        {{4, 4, -25}, {-4, 4, -25}}, {{4, 4, 0}, {-4, 4, 0}},
        {{4, 0, 0}, {-4, 0, 0}, wa::RiverStep{{0, 4, 0}, {0, 0, 0}, 8, 4}}, {{4, 0, 25}, {-4, 0, 25}}};
    wa::RiverCurrent river;
    wa::RiverInput input;
    input.infer_drops = false;
    input.fit_sheet = true;
    input.depth = 2;
    input.speed = 2;
    input.cell = 0.25f;
    std::string error;
    if (!wa::river_current(path, input, river, error)) { JAGE_CHECK(false); return; }
    river.field.drops = river.drops;
    std::vector<std::uint8_t> bytes;
    wa::FlowField loaded;
    if (!wa::encode_flow_field(river.field, bytes, error) || !wa::decode_flow_field(bytes, loaded, error) ||
        !wa::set_flow_field(world, body, loaded)) { JAGE_CHECK(false); return; }
    for (const auto tier : {rn::WaterSurfaceDetail::Full, rn::WaterSurfaceDetail::Low}) {
        auto setup = settings(1.0);
        setup.msaa = 1;
        setup.water_surface_detail = tier;
        const auto draw = [&](double time, std::vector<std::uint8_t>& image) {
            wa::set_surface_time(world, time);
            return g.r->render_to_image(world, setup, image, error) && g.r->render_to_image(world, setup, image, error);
        };
        std::vector<std::uint8_t> a, b;
        std::vector<float> depths;
        std::uint32_t width = 0, height = 0;
        if (!draw(1.0, a) || !draw(1.12, b) || !wa::read_front_depth(*g.r, depths, width, height) ||
            width != kSide || height != kSide || a.size() != kSide * kSide * 4 || a.size() != b.size()) {
            std::printf("    sheet rendering failed %s\n", error.c_str());
            JAGE_CHECK(false);
            break;
        }
        int holes = 0, moving = 0;
        for (std::size_t y = 55; y < 205; ++y) for (std::size_t x = 89; x < 167; ++x) {
            const auto pixel = y * kSide + x;
            if (!(depths[pixel] > 4 && depths[pixel] < 30)) ++holes;
            if (y < 95 || y >= 160) continue;
            const auto off = pixel * 4;
            if (std::abs(int(a[off]) - int(b[off])) + std::abs(int(a[off + 1]) - int(b[off + 1])) > 8) ++moving;
        }
        const float centre = depths[kSide * (kSide / 2) + kSide / 2];
        std::printf("    detail %u, depth %.3f, gaps %d, moving %d of 5070\n", static_cast<unsigned>(tier), static_cast<double>(centre), holes, moving);
        JAGE_CHECK(holes == 0 && moving > 900);
        JAGE_CHECK(centre > 12.2f && centre < 12.6f);
    }
    wa::detach_renderer(*g.r);
}

JAGE_TEST(river_current, a_ribbon_narrows_around_a_rock_and_turns_white_below_a_step) {
    Rig g;
    if (!rig(g, true, 24)) return;
    namespace sp = jage::spline;
    sp::link_spline_components();
    g.w.destroy(g.lake);
    const auto body = g.w.create<Transform, sp::Spline, sp::SplineSweep, wa::Water, wa::WaterFall>();
    g.w.get<wa::Water>(body)->kind = wa::WaterKind::River;
    g.w.get<wa::WaterFall>(body)->falls = false;  // the ribbon alone; the step as a fall comes last
    g.w.get<wa::Water>(body)->flow_speed = 2;
    auto& line = *g.w.get<sp::Spline>(body);
    line.points.clear();
    line.tension = 0;
    auto& sweep = *g.w.get<sp::SplineSweep>(body);
    sweep.step = 0.125f;
    std::vector<wa::RiverSection> sections;
    const auto ring = [&](float z, float y, float half) {
        line.points.push_back({0, y, z});
        sweep.widths.push_back(2 * half);
        sections.push_back({{-half, y, z}, {half, y, z}});
    };
    ring(-12, 1, 5);
    ring(-8, 1, 5);
    ring(-6, 1, 2.5f);
    ring(-5, 1, 2.5f);
    ring(-3, 1, 5);
    ring(0, 1, 5);
    ring(1, 0, 5);
    ring(12, 0, 5);
    const auto object = [&](std::uint64_t id, const char* name, jage::assets::MeshPrimitive primitive, wa::Vec3 at, wa::Vec3 scale, jage::schema::Color colour) {
        g.r->bind_mesh(id, g.r->meshes().add_primitive(name, std::move(primitive)));
        rn::RuntimeMaterial mat("Lit");
        (void)mat.set_color("_BaseColor", colour);
        (void)mat.set_float("_Smoothness", 0);
        const auto row = g.w.create<Transform, rn::MeshRenderer>();
        g.w.get<Transform>(row)->position = at;
        g.w.get<Transform>(row)->scale = scale;
        g.w.get<rn::MeshRenderer>(row)->mesh.id = id;
        g.w.get<rn::MeshRenderer>(row)->material.id = g.r->create_material(name, mat);
    };
    object(881, "bed", rn::make_cube(2), {0, -3, 0}, {20, 1, 20}, {0.19f, 0.15f, 0.07f, 1});
    object(882, "rock", rn::make_sphere(1, 12, 8), {1.5f, 1, -2}, {1, 0.8f, 1.25f}, {0.1f, 0.07f, 0.04f, 1});
    wa::RiverInput input;
    input.cell = 0.125f;
    input.speed = 2;
    input.depth = 2;
    input.wet_depth = [](wa::Vec3 p, float) {
        const float x = p.x - 1.5f, z = (p.z + 2) / 1.25f;
        return x * x + z * z <= 1 ? 0.0f : p.y + 2;
    };
    std::string error;
    wa::RiverCurrent river;
    if (!wa::river_current(sections, input, river, error)) { JAGE_CHECK(false); return; }
    const auto white = river.field.white_water;
    using Picture = std::vector<std::uint8_t>;
    const auto render = [&](rn::WaterSurfaceDetail mode, bool foam, Picture& pixels) {
        river.field.white_water = foam ? white : Picture{};
        if (!wa::set_flow_field(g.w, body, river.field)) return false;
        g.w.advance_tick();
        auto s = settings(1.0);
        s.water_surface_detail = mode;
        s.scene_clipmap = rn::SceneClipmapTier::Off;
        s.msaa = 1;
        return g.r->render_to_image(g.w, s, pixels, error) && g.r->render_to_image(g.w, s, pixels, error);
    };
    for (const auto mode : {rn::WaterSurfaceDetail::Full, rn::WaterSurfaceDetail::Low}) {
        Picture dry, wet;
        if (!render(mode, false, dry) || !render(mode, true, wet) || wet.size() != dry.size() || wet.size() != kSide * kSide * 4) {
            std::printf("    %s\n", error.c_str());
            JAGE_CHECK(false);
            return;
        }
        int whiter = 0, far = 0;
        for (std::size_t i = 0; i < wet.size(); i += 4) {
            const float down = (static_cast<float>(i / (4 * kSide)) + 0.5f - kSide / 2) * 17.47f / kSide;
            const int gain = wet[i] + wet[i + 1] + wet[i + 2] - dry[i] - dry[i + 1] - dry[i + 2];
            if (gain > 30 && down >= 1 && down <= 3) ++whiter;
            if (std::abs(gain) > 30 && (down < 0 || down > 4)) ++far;
        }
        std::printf("    detail %u, %d paler pixels in the apron, %d changes outside\n", static_cast<unsigned>(mode), whiter, far);
        JAGE_CHECK(whiter > 150 && far < 50);
        if (mode == rn::WaterSurfaceDetail::Low) continue;
        Picture reference;
        const auto backend = g.dev->capabilities().backend;
        const std::string path = std::string(JAGE_WATER_REFS) + "/river-current.rgba";
        if (!jage::test::load_reference(path, wet, reference, backend == jage::rhi::Backend::Metal)) continue;
        const auto n = jage::rhi::compare_reference(wet, reference, 8);
        if (n > wet.size() / 50) jage::test::keep_actual(path, wet);
        JAGE_CHECK(n <= wet.size() / 50);
    }
    // as a fall the step is white below by the fall's own foam, and with that off by the field's, from the landing on
    for (const float foam : {1.0f, 0.0f}) {
        wa::WaterFall& fall = *g.w.get<wa::WaterFall>(body);
        fall.falls = true;
        fall.foam = foam;
        fall.spray = fall.mist = fall.wet = 0;
        Picture dry, wet;
        const bool drawn = render(rn::WaterSurfaceDetail::Full, false, dry) && render(rn::WaterSurfaceDetail::Full, true, wet) && wet.size() == dry.size();
        const auto all = wa::falls_of(g.w, body);
        JAGE_CHECK(drawn && all != nullptr && all->falls.size() == 1);
        if (!drawn || all == nullptr || all->falls.size() != 1) return;
        const double landing = all->falls[0].landing.z;
        double without = 0, with = 0;
        int n = 0;
        for (std::size_t i = 0; i < wet.size(); i += 4) {
            const double down = (static_cast<double>(i / (4 * kSide)) + 0.5 - kSide / 2) * 17.47 / kSide, side = (static_cast<double>(i / 4 % kSide) + 0.5 - kSide / 2) * 17.47 / kSide;
            if (down < landing + 0.1 || down > landing + 1 || std::fabs(side) > 4) continue;
            without += dry[i] + dry[i + 1] + dry[i + 2];
            with += wet[i] + wet[i + 1] + wet[i + 2];
            ++n;
        }
        without /= std::max(n, 1);
        with /= std::max(n, 1);
        std::printf("    as a fall with foam %.0f, landing %.2f m down: light %.0f behind it, %.0f with the field's white water\n", static_cast<double>(foam), landing, without, with);
        JAGE_CHECK(foam > 0 ? without > 600 : without < 400 && with > without + 200);
    }
    wa::detach_renderer(*g.r);
}


// Acceptance: over two flow cycles the ripples' mean slope energy under a field of 1 m/s varies by less than 5 percent
// over a 116 m patch: no pulse where the two phases cross-fade
JAGE_TEST(flow, advection_keeps_the_ripple_energy_over_two_cycles) {
    Rig g;
    // 160 m up the patch is 116 m wide: many ripples, so it measures the cross-fade and not which ripples pass through it
    if (!rig(g, true, 160)) return;
    JAGE_CHECK(wa::set_flow_field(g.w, g.lake, field([](float, float) { return wa::FlowCell{1.0f, 0.0f, 0.0f}; })));
    std::vector<double> sx, sz, all;
    const double cycle = static_cast<double>(g.w.get_read<wa::Water>(g.lake)->flow_cycle);
    for (int k = 0; k <= 32; ++k) {
        JAGE_CHECK(slopes(g, 5.0, 40.0 + 2.0 * cycle * k / 32.0, sx, sz));
        all.push_back(energy(sx, sz));
    }
    const double lo = *std::min_element(all.begin(), all.end()), hi = *std::max_element(all.begin(), all.end());
    double mean = 0;
    for (const double v : all) mean += v / static_cast<double>(all.size());
    std::printf("    slope energy over two cycles: mean %.6f, %.6f to %.6f, spread %.2f percent\n", mean, lo, hi, 100 * (hi - lo) / mean);
    JAGE_CHECK(mean > 1e-5 && (hi - lo) / mean < 0.05);
    wa::detach_renderer(*g.r);
}

// Acceptance: the ripple pattern moves by the field's velocity per second within 5 percent, measured by correlating two
// renders 1 s apart over a 44 m patch
JAGE_TEST(flow, the_pattern_moves_at_the_fields_velocity) {
    Rig g;
    if (!rig(g, true, 60)) return;
    JAGE_CHECK(wa::set_flow_field(g.w, g.lake, field([](float, float) { return wa::FlowCell{1.0f, 0.6f, 0.0f}; })));
    std::vector<double> ax, az, bx, bz;
    constexpr double kGap = 1.0;
    JAGE_CHECK(slopes(g, 5.0, 40.0, ax, az) && slopes(g, 5.0, 40.0 + kGap, bx, bz));
    double dx = 0, dz = 0;
    shift(ax, bx, 0, kSide, dx, dz);
    const double vx = dx * metres_per_pixel(60) / kGap, vz = dz * metres_per_pixel(60) / kGap;
    std::printf("    the pattern moved %.3f, %.3f px in %.1f s: %.4f, %.4f m/s against 1.0, 0.6\n", dx, dz, kGap, vx, vz);
    JAGE_CHECK(std::fabs(vx - 1.0) < 0.05 && std::fabs(vz - 0.6) < 0.05 * 0.6);
    wa::detach_renderer(*g.r);
}

// Acceptance: a field of 1 m/s along x in its left half and still water in its right half moves the left half's ripples
// at 1 m/s and leaves the right half's standing, the same bits at either time (renders 1 s apart from 60 m up)
JAGE_TEST(flow, the_moving_half_moves_and_the_still_half_stands) {
    Rig g;
    if (!rig(g, true, 60)) return;
    JAGE_CHECK(wa::set_flow_field(g.w, g.lake, field([](float x, float) { return wa::FlowCell{x < 0 ? 1.0f : 0.0f, 0.0f, 0.0f}; })));
    std::vector<double> ax, az, bx, bz;
    constexpr double kGap = 1.0;
    const double mpp = metres_per_pixel(60);
    JAGE_CHECK(slopes(g, 5.0, 40.0, ax, az) && slopes(g, 5.0, 40.0 + kGap, bx, bz));
    double ldx = 0, ldz = 0, rdx = 0, rdz = 0;
    // the halves meet at column 128: each side keeps 20 columns (3.5 m) off the cell the field blends in
    shift(ax, bx, 0, 108, ldx, ldz);
    shift(ax, bx, 148, kSide, rdx, rdz);
    std::size_t moved = 0;
    for (std::uint32_t row = 0; row < kSide; ++row)
        for (std::uint32_t col = 148; col < kSide; ++col) moved += ax[std::size_t{row} * kSide + col] != bx[std::size_t{row} * kSide + col] ? 1 : 0;
    std::printf("    left half %.4f m/s (x), %.3f px across, right half %.3f, %.3f px and %zu pixels changed\n", ldx * mpp / kGap, ldz, rdx, rdz, moved);
    JAGE_CHECK(std::fabs(ldx * mpp / kGap - 1.0) < 0.05 && std::fabs(ldz * mpp / kGap) < 0.05);
    JAGE_CHECK(moved == 0 && std::fabs(rdx) < 0.01 && std::fabs(rdz) < 0.01);
    wa::detach_renderer(*g.r);
}

// Acceptance (manual 37, "Flow foam"): turbulence 1 in a 6 m square of still water stirs its ripples there and nowhere else, and
// draws no foam: the same bits with flow_foam 0 and 1, the square no paler than a pale patch's 20 of 255 over the still field
JAGE_TEST(flow, a_mask_without_drops_lights_a_riffle_at_both_detail_levels) {
    Rig g;
    if (!rig(g, true)) return;
    sp::link_spline_components();
    g.w.destroy(g.lake);
    const auto body = g.w.create<Transform, sp::Spline, sp::SplineSweep, wa::Water>();
    g.w.get<wa::Water>(body)->kind = wa::WaterKind::River;
    auto& line = *g.w.get<sp::Spline>(body);
    line.points.clear();
    for (float z : {-20.0f, 0.0f, 20.0f}) line.points.push_back({0, 0, z});
    auto& sweep = *g.w.get<sp::SplineSweep>(body);
    sweep.profile.clear();
    sweep.profile.push_back({-10, 0});
    sweep.profile.push_back({10, 0});
    std::string error;
    for (const auto mode : {rn::WaterSurfaceDetail::Full, rn::WaterSurfaceDetail::Low}) {
        auto setup = settings(1.0);
        setup.water_surface_detail = mode;
        const auto draw = [&](std::uint8_t foam, std::vector<std::uint8_t>& image) {
            wa::FlowField input{{-8, -8}, {8, 8}, 1, 1, {{0, 1, 0}}}, loaded;
            input.white_water.push_back(foam);
            std::vector<std::uint8_t> bytes;
            if (!wa::encode_flow_field(input, bytes, error) || !wa::decode_flow_field(bytes, loaded, error) ||
                !loaded.drops.empty() || !wa::set_flow_field(g.w, body, std::move(loaded))) return false;
            g.w.advance_tick();
            return g.r->render_to_image(g.w, setup, image, error) && g.r->render_to_image(g.w, setup, image, error);
        };
        std::vector<std::uint8_t> clear, white;
        if (!draw(0, clear) || !draw(255, white) || clear.size() != white.size()) { JAGE_CHECK(false); break; }
        std::size_t brighter = 0;
        for (std::size_t i = 0; i + 2 < white.size(); i += 4)
            if (white[i] + white[i + 1] + white[i + 2] > 30 + clear[i] + clear[i + 1] + clear[i + 2]) ++brighter;
        JAGE_CHECK(brighter > 150);
    }
    wa::detach_renderer(*g.r);
}

JAGE_TEST(flow, turbulence_stirs_where_it_lies_and_draws_no_foam) {
    Rig g;
    if (!rig(g, true)) return;
    const auto patch = [](float x, float z) { return std::fabs(x) < 3 && std::fabs(z) < 3; };
    std::string error;
    std::vector<std::uint8_t> calm, churned, unfoamed;
    JAGE_CHECK(wa::set_flow_field(g.w, g.lake, field([](float, float) { return wa::FlowCell{}; })));
    JAGE_CHECK(g.r->render_to_image(g.w, settings(5.0), calm, error) && g.r->render_to_image(g.w, settings(5.0), calm, error));
    JAGE_CHECK(wa::set_flow_field(g.w, g.lake, field([&](float x, float z) { return wa::FlowCell{0, 0, patch(x, z) ? 1.0f : 0.0f}; })));
    JAGE_CHECK(g.r->render_to_image(g.w, settings(5.0), churned, error) && g.r->render_to_image(g.w, settings(5.0), churned, error));
    g.w.get<wa::Water>(g.lake)->flow_foam = 0;
    JAGE_CHECK(g.r->render_to_image(g.w, settings(5.0), unfoamed, error) && g.r->render_to_image(g.w, settings(5.0), unfoamed, error));
    g.w.get<wa::Water>(g.lake)->flow_foam = 1;
    double inside = 0, inside_calm = 0;
    std::size_t inside_changed = 0, outside_changed = 0, n = 0;
    for (std::uint32_t row = 0; row < kSide; ++row)
        for (std::uint32_t col = 0; col < kSide; ++col) {
            const double x = (col + 0.5 - kSide / 2.0) * kMetresPerPixel, z = (row + 0.5 - kSide / 2.0) * kMetresPerPixel;
            const std::size_t p = (std::size_t{row} * kSide + col) * 4;
            if (std::fabs(x) < 2.5 && std::fabs(z) < 2.5) {
                for (int c = 0; c < 3; ++c) {
                    inside += churned[p + static_cast<std::size_t>(c)];
                    inside_calm += calm[p + static_cast<std::size_t>(c)];
                    inside_changed += churned[p + static_cast<std::size_t>(c)] != calm[p + static_cast<std::size_t>(c)] ? 1 : 0;
                }
                n += 3;
            } else if (std::fabs(x) > 4.5 || std::fabs(z) > 4.5) {
                for (int c = 0; c < 4; ++c) outside_changed += churned[p + static_cast<std::size_t>(c)] != calm[p + static_cast<std::size_t>(c)] ? 1 : 0;
            }
        }
    std::printf("    the square's mean colour %.2f against %.2f still, %zu channel values changed in it, %zu outside; flow_foam 0 the same bits %d\n", inside / static_cast<double>(n), inside_calm / static_cast<double>(n),
                inside_changed, outside_changed, unfoamed == churned ? 1 : 0);
    JAGE_CHECK(inside_changed > 0 && outside_changed == 0 && unfoamed == churned);
    JAGE_CHECK(inside / static_cast<double>(n) < inside_calm / static_cast<double>(n) + 20);
    wa::detach_renderer(*g.r);
}

// Acceptance: a lake with a flow field (the program's variant 1) takes the camera's pre-exposure once, as the ground's sea does: at
// EV100 14 every pixel is twice the one at 15 (a variant writing through forward_out exposes twice: four times)
JAGE_TEST(flow, a_lake_with_a_flow_field_doubles_from_ev100_15_to_14) {
    Rig g;
    if (!rig(g, true)) return;
    JAGE_CHECK(wa::set_flow_field(g.w, g.lake, field([](float, float) { return wa::FlowCell{1.0f, 0.0f, 0.0f}; })));
    std::string error;
    std::vector<float> a, b;
    JAGE_CHECK(g.r->render_to_float(g.w, settings(5.0, 96), a, error) && g.r->render_to_float(g.w, settings(5.0, 96), a, error));
    g.w.get<rn::Camera>(g.cam)->ev100 = 14;
    g.w.advance_tick();
    JAGE_CHECK(g.r->render_to_float(g.w, settings(5.0, 96), b, error));
    std::size_t other = 0;
    double sa = 0, sb = 0;
    for (std::size_t i = 0; i < a.size() && a.size() == b.size(); ++i) {
        if ((i & 3) == 3) continue;
        if (std::fabs(b[i] - 2 * a[i]) > 2e-3f * std::fabs(a[i]) + 2e-6f) ++other;
        sa += static_cast<double>(a[i]);
        sb += static_cast<double>(b[i]);
    }
    std::printf("    %zu of %zu channels not doubled, the sums' ratio %.4f, flow fields %u\n", other, a.size() / 4 * 3, sa > 0 ? sb / sa : 0.0, wa::render_stats(*g.r).flow_fields);
    JAGE_CHECK(!a.empty() && other == 0 && wa::render_stats(*g.r).flow_fields == 1);
    wa::detach_renderer(*g.r);
}

// Acceptance: without a field and a surface time no field texture exists; a field uploads once and again only when it
// changes; a frame with a field renders the same bits twice
JAGE_TEST(flow, a_field_uploads_once_and_renders_deterministically) {
    Rig g;
    if (!rig(g, true)) return;
    std::string error;
    std::vector<std::uint8_t> a, b;
    JAGE_CHECK(g.r->render_to_image(g.w, settings(5.0, 96), a, error) && g.r->render_to_image(g.w, settings(5.0, 96), a, error));
    wa::RenderStats st = wa::render_stats(*g.r);
    JAGE_CHECK(st.flow_fields == 0 && st.flow_uploads == 0 && !st.surface_time && st.surfaces == 2);
    JAGE_CHECK(wa::set_flow_field(g.w, g.lake, field([](float x, float z) { return wa::FlowCell{1.5f, 0.2f, std::fabs(x) < 10 && std::fabs(z) < 10 ? 0.8f : 0.0f}; })));
    JAGE_CHECK(g.r->render_to_image(g.w, settings(5.0, 96), a, error) && g.r->render_to_image(g.w, settings(5.0, 96), a, error) && g.r->render_to_image(g.w, settings(5.0, 96), b, error));
    st = wa::render_stats(*g.r);
    JAGE_CHECK(a == b && st.flow_fields == 1 && st.flow_uploads == 1);
    JAGE_CHECK(wa::set_flow_field(g.w, g.lake, field([](float, float) { return wa::FlowCell{0.5f, 0, 0}; })));
    // the material takes the new texture with the frame after the upload
    JAGE_CHECK(g.r->render_to_image(g.w, settings(5.0, 96), b, error) && g.r->render_to_image(g.w, settings(5.0, 96), b, error) && wa::render_stats(*g.r).flow_uploads == 2 && a != b);
    wa::clear_flow_field(g.w, g.lake);
    JAGE_CHECK(g.r->render_to_image(g.w, settings(5.0, 96), b, error) && wa::render_stats(*g.r).flow_fields == 0);
    wa::detach_renderer(*g.r);
}

// Acceptance: lakes and rivers on the water clock: the same surface time is the same picture whatever the presentation
// clock says
JAGE_TEST(surface_time, the_same_surface_time_is_the_same_picture) {
    Rig g;
    if (!rig(g, false)) return;
    JAGE_CHECK(wa::set_flow_field(g.w, g.lake, field([](float x, float) { return wa::FlowCell{1.2f, 0.3f, x < 0 ? 0.7f : 0.0f}; })));
    wa::set_surface_time(g.w, 37.25);
    std::string error;
    std::vector<std::uint8_t> a, b, c;
    JAGE_CHECK(g.r->render_to_image(g.w, settings(3.0, 128), a, error) && g.r->render_to_image(g.w, settings(3.0, 128), a, error));
    JAGE_CHECK(g.r->render_to_image(g.w, settings(911.5, 128), b, error));
    JAGE_CHECK(wa::render_stats(*g.r).surface_time && a == b);
    // without the field (the body's own flow) as well
    wa::clear_flow_field(g.w, g.lake);
    JAGE_CHECK(g.r->render_to_image(g.w, settings(3.0, 128), a, error) && g.r->render_to_image(g.w, settings(3.0, 128), a, error));
    JAGE_CHECK(g.r->render_to_image(g.w, settings(70.0, 128), c, error) && a == c);
    wa::detach_renderer(*g.r);
}

// Acceptance: the water clock reaches the shader split in double, so a lake's flow a day in (a whole number of its 4 s and 12 s phase
// cycles later) draws the picture it drew at the start; a float of the seconds steps by 7.8 ms there
JAGE_TEST(surface_time, the_water_clock_a_day_in_moves_as_it_does_at_the_start) {
    Rig g;
    if (!rig(g, true)) return;
    JAGE_CHECK(wa::set_flow_field(g.w, g.lake, field([](float x, float) { return wa::FlowCell{1.2f, 0.3f, x < 0 ? 0.7f : 0.0f}; })));
    std::string error;
    std::vector<std::uint8_t> start, day;
    wa::set_surface_time(g.w, 37.25);
    JAGE_CHECK(g.r->render_to_image(g.w, settings(3.0, 128), start, error) && g.r->render_to_image(g.w, settings(3.0, 128), start, error));
    wa::set_surface_time(g.w, 37.25 + 86400.0);
    JAGE_CHECK(g.r->render_to_image(g.w, settings(3.0, 128), day, error) && g.r->render_to_image(g.w, settings(3.0, 128), day, error));
    std::size_t differ = 0;
    for (std::size_t i = 0; i < std::min(start.size(), day.size()); ++i) differ += start[i] != day[i] ? 1 : 0;
    std::printf("    a day in: %zu of %zu channel values differ, mean difference %.5f\n", differ, start.size(), mean_difference(start, day));
    JAGE_CHECK(!start.empty() && start.size() == day.size() && mean_difference(start, day) < 0.01);
    wa::detach_renderer(*g.r);
}

// Acceptance: a replay that doubles its playback speed with a continuous surface time changes the picture at the step
// no more than its neighbouring frames differ
JAGE_TEST(surface_time, a_change_of_playback_speed_moves_nothing_by_a_jump) {
    Rig g;
    if (!rig(g, false)) return;
    JAGE_CHECK(wa::set_flow_field(g.w, g.lake, field([](float, float) { return wa::FlowCell{1.5f, 0.0f, 0.5f}; })));
    std::string error;
    std::vector<std::vector<std::uint8_t>> frames;
    double surface = 20.0;
    for (int f = 0; f < 12; ++f) {
        surface += f <= 6 ? 1.0 / 60 : 2.0 / 60;
        wa::set_surface_time(g.w, surface);
        std::vector<std::uint8_t> px;
        JAGE_CHECK(g.r->render_to_image(g.w, settings(1.0 + f / 60.0, 128), px, error));
        if (f == 0) JAGE_CHECK(g.r->render_to_image(g.w, settings(1.0, 128), px, error));
        frames.push_back(std::move(px));
    }
    double slow = 0, fast = 0;
    for (int f = 1; f <= 6; ++f) slow = std::max(slow, mean_difference(frames[static_cast<std::size_t>(f - 1)], frames[static_cast<std::size_t>(f)]));
    for (int f = 8; f < 12; ++f) fast = std::max(fast, mean_difference(frames[static_cast<std::size_t>(f - 1)], frames[static_cast<std::size_t>(f)]));
    const double step = mean_difference(frames[6], frames[7]);
    std::printf("    mean change a frame: %.4f at 1x, %.4f at the step, %.4f at 2x\n", slow, step, fast);
    JAGE_CHECK(step <= fast * 1.1 + 1e-9 && step > 0);
    wa::detach_renderer(*g.r);
}

namespace {
// the slopes with the drift (surface time) and the ripples' evolution set apart
bool slopes_at(Rig& g, double drift, double evolution, std::vector<double>& sx, std::vector<double>& sz) {
    wa::set_surface_evolution_time(g.w, evolution);
    return slopes(g, 5.0, drift, sx, sz);
}
// the correlation of b with a carried by (dx, dz) pixels, rounded to whole pixels
double correlation_after(const std::vector<double>& a, const std::vector<double>& b, double dx, double dz) {
    const int ix = static_cast<int>(std::lround(dx)), iz = static_cast<int>(std::lround(dz));
    double ab = 0, aa = 0, bb = 0;
    for (int row = 20; row < static_cast<int>(kSide) - 20; ++row)
        for (int col = 20; col < static_cast<int>(kSide) - 20; ++col) {
            const double va = a[static_cast<std::size_t>((row - iz) * static_cast<int>(kSide) + col - ix)], vb = b[static_cast<std::size_t>(row * static_cast<int>(kSide) + col)];
            ab += va * vb; aa += va * va; bb += vb * vb;
        }
    return ab / std::sqrt(aa * bb + 1e-30);
}
}  // namespace

// Acceptance: the ripples' evolution alone moves nothing downstream: with the cascades on an ocean's standing clock a change of the
// evolution time alone changes no bit under a field of 1 m/s (no advection follows it), and on lakes alone it changes the picture
JAGE_TEST(surface_time, evolution_alone_moves_nothing_downstream) {
    for (const bool frozen : {true, false}) {
        Rig g;
        if (!rig(g, frozen)) return;
        JAGE_CHECK(wa::set_flow_field(g.w, g.lake, field([](float, float) { return wa::FlowCell{1.0f, 0.0f, 0.0f}; })));
        std::vector<double> ax, az, bx, bz;
        JAGE_CHECK(slopes_at(g, 40.0, 10.0, ax, az) && slopes_at(g, 40.0, 13.0, bx, bz));
        std::size_t changed = 0;
        for (std::size_t i = 0; i < ax.size(); ++i) changed += ax[i] != bx[i] ? 1 : 0;
        std::printf("    %s: three seconds of evolution change %zu of %zu slopes\n", frozen ? "the cascades on the ocean's clock" : "lakes alone", changed, ax.size());
        JAGE_CHECK(frozen ? changed == 0 : changed > ax.size() / 2);
        wa::detach_renderer(*g.r);
    }
}

// Acceptance: drift alone, evolution held, slides the pattern at the field's velocity within 5 percent, read where it coincides with
// itself: a drift of ten pixels, the peak of the correlation over whole pixels and a parabola through it (manual 37)
JAGE_TEST(surface_time, drift_alone_slides_a_frozen_pattern) {
    Rig g;
    if (!rig(g, true, 60)) return;
    g.w.get<wa::Water>(g.lake)->flow_cycle = 60;
    JAGE_CHECK(wa::set_flow_field(g.w, g.lake, field([](float, float) { return wa::FlowCell{1.0f, 0.0f, 0.0f}; })));
    const double mpp = metres_per_pixel(60), gap = 10.0 * mpp;
    std::vector<double> ax, az, bx, bz;
    JAGE_CHECK(slopes_at(g, 40.0, 10.0, ax, az) && slopes_at(g, 40.0 + gap, 10.0, bx, bz));
    int px = 0, pz = 0;
    double best = -2;
    for (int z = -3; z <= 3; ++z)
        for (int x = 4; x <= 16; ++x)
            if (const double c = correlation_after(ax, bx, x, z); c > best) { best = c; px = x; pz = z; }
    const auto vertex = [](double m, double c, double p) { const double d = m - 2.0 * c + p; return std::fabs(d) > 1e-12 ? 0.5 * (m - p) / d : 0.0; };
    const double sx = px + vertex(correlation_after(ax, bx, px - 1, pz), best, correlation_after(ax, bx, px + 1, pz));
    const double sz = pz + vertex(correlation_after(ax, bx, px, pz - 1), best, correlation_after(ax, bx, px, pz + 1));
    const double v = sx * mpp / gap, across = sz * mpp / gap;
    std::printf("    %.3f s of drift (ten pixels at 1 m/s): peak at %d, %d px (correlation %.3f), %.4f m/s along, %.4f across\n", gap, px, pz, best, v, across);
    JAGE_CHECK(px == 10 && pz == 0 && best > 0.8 && std::fabs(v - 1.0) < 0.05 && std::fabs(across) < 0.05);
    wa::detach_renderer(*g.r);
}

// Acceptance: without an evolution time the ripples evolve on the surface time, else the presentation clock, as before: setting the
// evolution time to the clock it follows changes no bit, in a world with a surface time and in one without
JAGE_TEST(surface_time, the_evolution_follows_the_surface_time_unless_set) {
    Rig g;
    if (!rig(g, false)) return;
    JAGE_CHECK(wa::set_flow_field(g.w, g.lake, field([](float x, float) { return wa::FlowCell{1.2f, 0.3f, x < 0 ? 0.6f : 0.0f}; })));
    std::string error;
    std::vector<std::uint8_t> a, b, c, d;
    JAGE_CHECK(g.r->render_to_image(g.w, settings(7.0, 128), a, error) && g.r->render_to_image(g.w, settings(7.0, 128), a, error));
    wa::set_surface_evolution_time(g.w, 7.0);
    JAGE_CHECK(g.r->render_to_image(g.w, settings(7.0, 128), b, error) && a == b);
    wa::clear_surface_evolution_time(g.w);
    wa::set_surface_time(g.w, 23.5);
    JAGE_CHECK(g.r->render_to_image(g.w, settings(7.0, 128), c, error));
    wa::set_surface_evolution_time(g.w, 23.5);
    JAGE_CHECK(g.r->render_to_image(g.w, settings(7.0, 128), d, error) && c == d && a != c);
    // determinism: both clocks set, the same bits twice
    wa::set_surface_evolution_time(g.w, 3.0);
    JAGE_CHECK(g.r->render_to_image(g.w, settings(7.0, 128), a, error) && g.r->render_to_image(g.w, settings(7.0, 128), b, error) && a == b);
    wa::detach_renderer(*g.r);
}

// Acceptance: a replay at four times (drift four times the film's seconds) keeps the ripples' slope energy within 5 percent over two
// flow cycles of drift: no pulse at the faster cycle (the cascades held by an ocean's standing clock, so the drift alone varies)
JAGE_TEST(surface_time, four_times_drift_keeps_the_ripple_energy) {
    Rig g;
    if (!rig(g, true, 160)) return;
    JAGE_CHECK(wa::set_flow_field(g.w, g.lake, field([](float, float) { return wa::FlowCell{1.0f, 0.0f, 0.0f}; })));
    std::vector<double> sx, sz, all;
    const double cycle = static_cast<double>(g.w.get_read<wa::Water>(g.lake)->flow_cycle);
    for (int k = 0; k <= 32; ++k) {
        const double film = 2.0 * cycle * k / 32.0 / 4.0;
        JAGE_CHECK(slopes_at(g, 40.0 + 4.0 * film, 10.0 + film, sx, sz));
        all.push_back(energy(sx, sz));
    }
    const double lo = *std::min_element(all.begin(), all.end()), hi = *std::max_element(all.begin(), all.end());
    double mean = 0;
    for (const double v : all) mean += v / static_cast<double>(all.size());
    std::printf("    slope energy at four times drift: mean %.6f, %.6f to %.6f, spread %.2f percent\n", mean, lo, hi, 100 * (hi - lo) / mean);
    JAGE_CHECK(mean > 1e-5 && (hi - lo) / mean < 0.05);
    wa::detach_renderer(*g.r);
}

// the mean pre-pass roughness over the image's centre half, the water seen from `height` metres
bool centre_roughness(Rig& g, float height, double& mean) {
    g.w.get<Transform>(g.cam)->position = {0, height, 0};
    std::vector<std::uint8_t> px;
    std::string error;
    if (!g.r->render_to_image(g.w, settings(0), px, error) || !g.r->render_to_image(g.w, settings(0), px, error)) { std::printf("    render failed: %s\n", error.c_str()); return false; }
    std::vector<float> n;
    std::uint32_t w = 0, h = 0;
    if (!wa::read_front_normal(*g.r, n, w, h) || w != kSide || h != kSide) return false;
    mean = 0;
    for (std::uint32_t y = kSide / 4; y < kSide * 3 / 4; ++y)
        for (std::uint32_t x = kSide / 4; x < kSide * 3 / 4; ++x) mean += static_cast<double>(n[(std::size_t{y} * kSide + x) * 4 + 3]) / (kSide * kSide / 4.0);
    return true;
}

// ripples finer than a pixel roughen the pre-pass (the reflection's kernel and fade, the sky's mip) where resolved ones do not
JAGE_TEST(roughness, sub_pixel_ripples_roughen_the_pre_pass) {
    Rig g;
    if (!rig(g, true)) return;
    g.w.get<wa::Water>(g.lake)->size = {4000, 2, 4000};
    g.w.get<wa::Water>(g.lake)->detail = 1;
    double near = 0, far = 0;
    JAGE_CHECK(centre_roughness(g, 4, near));
    JAGE_CHECK(centre_roughness(g, 600, far));
    std::printf("    pre-pass roughness: %.4f with the ripples resolved (4 m up), %.4f with them below a pixel (600 m up)\n", near, far);
    JAGE_CHECK(far > near + 0.05);
    wa::detach_renderer(*g.r);
}

// Acceptance (manual 37, "Surface detail"): the key's default per tier draws each tier's own picture; low detail at Medium reads the
// flow at the vertices in the colour pass and the pre-pass and binds one wake level, full detail the per-pixel path and two
JAGE_TEST(surface_detail, the_default_keeps_each_tier_and_low_detail_reads_the_vertices) {
    Rig g;
    if (!rig(g, true)) return;
    (void)wa::set_flow_field(g.w, g.lake, field([](float x, float) { return wa::FlowCell{x < 0 ? 1.2f : 0.0f, 0.0f, x < 0 ? 0.6f : 0.0f}; }));
    wa::submit_wake(g.w, wa::steady_wake(6, 2, 270, 4, 0, 60, 10, 10, 3, 0.5f, 0.6f));
    const auto frame = [&](rn::WaterWeatherTier tier, rn::WaterSurfaceDetail detail, std::vector<std::uint8_t>& px, wa::RenderStats& st) {
        rn::RenderSettings s = settings(10);
        s.water_weather_tier = tier;
        s.water_surface_detail = detail;
        std::string error;
        // the first frame takes the look (the variant), the second draws it
        const bool ok = g.r->render_to_image(g.w, s, px, error) && g.r->render_to_image(g.w, s, px, error) && g.r->render_to_image(g.w, s, px, error);
        if (!ok) std::printf("    render failed: %s\n", error.c_str());
        st = wa::render_stats(*g.r);
        return ok;
    };
    using WT = rn::WaterWeatherTier;
    using WD = rn::WaterSurfaceDetail;
    for (const WT tier : {WT::Low, WT::Medium, WT::High}) {
        std::vector<std::uint8_t> automatic, own;
        wa::RenderStats a, o;
        const WD default_detail = tier == WT::Low ? WD::Low : WD::Full;
        JAGE_CHECK(frame(tier, WD::Auto, automatic, a) && frame(tier, default_detail, own, o));
        std::printf("    %s: detail %u (auto) and %u, wake levels %u, pre-pass at low detail %d, same bits %d\n", std::string(rn::water_weather_tier_name(tier)).c_str(), a.surface_detail, o.surface_detail, a.wake_levels,
                    a.front_low ? 1 : 0, automatic == own ? 1 : 0);
        JAGE_CHECK(automatic == own && a.surface_detail == static_cast<std::uint8_t>(default_detail) && a.wake_levels == (tier == WT::Low ? 1u : 2u) && a.flow_fields == 1 && a.wake_tracks == 1);
    }
    std::vector<std::uint8_t> full, low;
    wa::RenderStats f, l;
    JAGE_CHECK(frame(WT::Medium, WD::Full, full, f) && frame(WT::Medium, WD::Low, low, l));
    std::printf("    medium: full detail %u wake levels, pre-pass low %d; low detail %u wake levels, pre-pass low %d, reflection %u\n", f.wake_levels, f.front_low ? 1 : 0, l.wake_levels, l.front_low ? 1 : 0, l.reflection);
    JAGE_CHECK(f.wake_levels == 2 && !f.front_low && l.wake_levels == 1 && l.front_low && l.surface_detail == 1 && l.reflection == 1 && l.tier == 2 && full != low);
    wa::clear_wakes(g.w);
    wa::detach_renderer(*g.r);
}

namespace {
// the share of a slope image's energy at wavelengths under about `width` pixels: the image less its box mean of that width
double fine_share(const std::vector<double>& s, std::uint32_t width) {
    const std::uint32_t r = width / 2;
    std::vector<double> rows(s.size(), 0);
    for (std::uint32_t y = 0; y < kSide; ++y)
        for (std::uint32_t x = r; x + r < kSide; ++x) {
            double sum = 0;
            for (std::uint32_t k = x - r; k <= x + r; ++k) sum += s[std::size_t{y} * kSide + k];
            rows[std::size_t{y} * kSide + x] = sum / (2 * r + 1);
        }
    double fine = 0, all = 0;
    for (std::uint32_t y = r; y + r < kSide; ++y)
        for (std::uint32_t x = r; x + r < kSide; ++x) {
            double box = 0;
            for (std::uint32_t k = y - r; k <= y + r; ++k) box += rows[std::size_t{k} * kSide + x];
            const double v = s[std::size_t{y} * kSide + x];
            fine += (v - box / (2 * r + 1)) * (v - box / (2 * r + 1));
            all += v * v;
        }
    return fine / std::max(all, 1e-30);
}
// the smallest cascade's modes (18 m tile) of a table of `n` a side from 8 to 11 rad/m: their energy by lattice index (li, lj)
std::vector<double> band_modes(const std::vector<float>& spectra, std::size_t at, std::uint32_t n, std::vector<double>& k) {
    std::vector<double> e;
    const double dk = 2.0 * 3.14159265358979323846 / 18.0;
    for (int lj = -32; lj < 32; ++lj)
        for (int li = -32; li < 32; ++li) {
            const double kk = std::sqrt(static_cast<double>(li * li + lj * lj)) * dk;
            if (kk < 8.0 || kk >= 11.0) continue;
            const std::size_t i = at + (static_cast<std::size_t>(lj + static_cast<int>(n / 2)) * n + static_cast<std::size_t>(li + static_cast<int>(n / 2))) * 4;
            const double re = static_cast<double>(spectra[i]), im = static_cast<double>(spectra[i + 1]);
            e.push_back(re * re + im * im);
            k.push_back(kk);
        }
    return e;
}
}  // namespace

// Acceptance (manual 37, "Lakes and rivers' ripple tables"): lakes and rivers alone evolve their smallest cascade at the tier's table
// size, and above Low undamped, so from 3 m up a default lake at High carries ripples shorter than Medium's tables hold
JAGE_TEST(surface_detail, lakes_alone_take_the_tiers_ripple_tables) {
    Rig g;
    if (!rig(g, false, 3)) return;
    g.w.get<wa::Water>(g.lake)->detail = 0;
    using WT = rn::WaterWeatherTier;
    // 0.28 m: the Medium table's shortest wave (18 m over 128 texels, twice a texel); a pixel is 8.5 mm from 3 m up
    const auto width = static_cast<std::uint32_t>(0.28 / metres_per_pixel(3));
    double share[3] = {0, 0, 0};
    std::vector<float> low_spectra, medium_spectra;
    const std::uint64_t builds = wa::sampler_builds();
    for (const WT tier : {WT::Low, WT::Medium, WT::High}) {
        rn::RenderSettings s = settings(10);
        s.water_weather_tier = tier;
        std::vector<std::uint8_t> px;
        std::string error;
        const bool ok = g.r->render_to_image(g.w, s, px, error) && g.r->render_to_image(g.w, s, px, error);
        JAGE_CHECK(ok);
        if (!ok) { std::printf("    render failed: %s\n", error.c_str()); break; }
        const wa::RenderStats st = wa::render_stats(*g.r);
        const std::uint32_t small = tier == WT::Low ? 64u : tier == WT::Medium ? 128u : 256u;
        const auto i = static_cast<std::size_t>(tier) - 1;
        // Low draws no normal pre-pass: its share is the colour pass's business; its spectrum is checked below
        if (tier != WT::Low) {
            std::vector<float> n;
            std::uint32_t w = 0, h = 0;
            const bool read = wa::read_front_normal(*g.r, n, w, h);
            JAGE_CHECK(read && w == kSide && h == kSide);
            if (!read || w != kSide || h != kSide) { std::printf("    no front normal: read %d, %u x %u, tier %u reflection %u\n", read ? 1 : 0, w, h, st.tier, st.reflection); break; }
            std::vector<double> sx(std::size_t{w} * h), sz(sx.size());
            for (std::size_t k = 0; k < sx.size(); ++k) { sx[k] = -static_cast<double>(n[k * 4]) / static_cast<double>(n[k * 4 + 1]); sz[k] = -static_cast<double>(n[k * 4 + 2]) / static_cast<double>(n[k * 4 + 1]); }
            share[i] = 0.5 * (fine_share(sx, width) + fine_share(sz, width));
        }
        if (tier == WT::Low) JAGE_CHECK(wa::read_ocean_buffer(*g.r, wa::OceanBuffer::Spectrum, low_spectra, 0));
        if (tier == WT::Medium) JAGE_CHECK(wa::read_ocean_buffer(*g.r, wa::OceanBuffer::Spectrum, medium_spectra, 1));
        std::printf("    %s: tables %u and %u (small expected %u), slope energy under 0.28 m %.4f of the whole, tables %.2f MiB on the GPU and %.2f MiB on the CPU\n",
                    std::string(rn::water_weather_tier_name(tier)).c_str(), st.table_size, st.small_table_size, small, share[i], static_cast<double>(st.table_gpu_bytes) / 1048576.0, static_cast<double>(st.table_cpu_bytes) / 1048576.0);
        JAGE_CHECK(st.table_size == 64 && st.small_table_size == small);
        // the sets' bytes: two 64 cascades and the tier's smallest (one set of three at Low)
        const std::uint64_t gpu = tier == WT::Low ? 1343472u : tier == WT::Medium ? 2686960u : 8060912u, cpu = tier == WT::Low ? 344064u : tier == WT::Medium ? 688128u : 2064384u;
        std::printf("    %s: table bytes %llu on the GPU (expected %llu), %llu on the CPU (expected %llu)\n", std::string(rn::water_weather_tier_name(tier)).c_str(), static_cast<unsigned long long>(st.table_gpu_bytes),
                    static_cast<unsigned long long>(gpu), static_cast<unsigned long long>(st.table_cpu_bytes), static_cast<unsigned long long>(cpu));
        JAGE_CHECK(st.table_gpu_bytes == gpu && st.table_cpu_bytes == cpu);
    }
    std::printf("    High against Medium under 0.28 m: %.2f times; gameplay samplers built %llu\n", share[2] / std::max(share[1], 1e-30), static_cast<unsigned long long>(wa::sampler_builds() - builds));
    JAGE_CHECK(share[1] > 0.02 && share[2] > 2 * share[1]);
    // the tables of lakes and rivers are the renderer's alone: no tier builds a gameplay sampler for them
    JAGE_CHECK(wa::sampler_builds() == builds);
    // Low keeps the calm sea's damping exp(-0.04 k^2) of the energy that Medium's undamped modes carry, mode by mode
    if (low_spectra.size() == std::size_t{64} * 64 * 4 * 3 && medium_spectra.size() == std::size_t{128} * 128 * 4) {
        std::vector<double> k_low, k_medium;
        const std::vector<double> low = band_modes(low_spectra, std::size_t{64} * 64 * 4 * 2, 64, k_low), medium = band_modes(medium_spectra, 0, 128, k_medium);
        double got = 0, damped = 0;
        for (std::size_t m = 0; m < low.size(); ++m) { got += low[m]; damped += medium[m] * std::exp(-0.04 * k_low[m] * k_low[m]); }
        std::printf("    Low's smallest cascade from 8 to 11 rad/m over Medium's damped as the calm sea: %.4f (%zu modes)\n", got / damped, low.size());
        JAGE_CHECK(!low.empty() && std::fabs(got / damped - 1.0) < 0.01);
    } else {
        std::printf("    spectra read: %zu and %zu floats\n", low_spectra.size(), medium_spectra.size());
        JAGE_CHECK(false);
    }
    wa::detach_renderer(*g.r);
}

// The fine ripples' tile: each channel level, its slopes one step of the byte scale apart from their unit, few cut off, no seam
JAGE_TEST(surface_detail, the_fine_ripples_tile_is_level_and_tiles) {
    const std::vector<jage::assets::Image> mips = wa::detail::ripple_tile_mips();
    JAGE_CHECK(mips.size() == 10 && mips[0].width == 512 && mips[0].height == 512 && mips[9].width == 1 && !mips[0].srgb);
    if (mips.size() != 10 || mips[0].pixels.size() != std::size_t{512} * 512 * 4) return;
    const std::vector<std::uint8_t>& px = mips[0].pixels;
    for (std::size_t pattern = 0; pattern < 2; ++pattern) {
        double mean[2] = {0, 0}, square = 0, seam = 0, step = 0;
        std::size_t cut = 0;
        for (std::size_t y = 0; y < 512; ++y)
            for (std::size_t x = 0; x < 512; ++x)
                for (std::size_t c = 0; c < 2; ++c) {
                    const auto at = [&](std::size_t i, std::size_t j) { return static_cast<double>(px[((j % 512) * 512 + i % 512) * 4 + pattern * 2 + c]) - 128.0; };
                    const double v = at(x, y) * static_cast<double>(wa::detail::kRippleTileStep);
                    mean[c] += v / (512.0 * 512.0);
                    square += v * v / (2.0 * 512.0 * 512.0);
                    cut += std::fabs(at(x, y)) >= 127 ? 1 : 0;
                    (x == 511 ? seam : step) += std::fabs(at(x + 1, y) - at(x, y)) / (x == 511 ? 512.0 * 2 : 512.0 * 511 * 2);
                }
        std::printf("    pattern %zu: mean slope %.4f and %.4f of its root mean square %.3f, %zu values cut off, the step across the seam %.1f of 255, between neighbours %.1f\n", pattern, mean[0], mean[1], std::sqrt(square), cut, seam, step);
        JAGE_CHECK(std::fabs(mean[0]) < 0.02 && std::fabs(mean[1]) < 0.02 && std::fabs(std::sqrt(square) - 1.0) < 0.02 && cut < 500 && seam <= 1.5 * step);
    }
}

// Bug: a lake and a river drew no ripple shorter than their tables hold, so water close by was coarse. Near the camera both carry
// ripples of 3 to 30 cm unless told otherwise, stronger in a current, and where a pixel spans them the water is rougher instead
JAGE_TEST(surface_detail, lakes_and_rivers_ripple_finely_near_the_camera) {
    Rig g;
    if (!rig(g, false, 3)) return;
    // llvmpipe takes the mip of a long footprint's long side, so the blur along the current takes ripples across it too (manual 37, "Fine ripples")
    const bool llvmpipe = g.dev->capabilities().software && g.dev->capabilities().device_name.find("llvmpipe") != std::string::npos;
    const auto width = static_cast<std::uint32_t>(0.3 / metres_per_pixel(3));
    // the root mean square slope (a component's) of the waves shorter than 0.3 m, 3 m above the water
    const auto fine = [&](rn::WaterWeatherTier tier) {
        rn::RenderSettings s = settings(10);
        s.water_weather_tier = tier;
        std::vector<std::uint8_t> px;
        std::string error;
        std::vector<float> n;
        std::uint32_t w = 0, h = 0;
        if (!g.r->render_to_image(g.w, s, px, error) || !g.r->render_to_image(g.w, s, px, error) || !wa::read_front_normal(*g.r, n, w, h) || w != kSide || h != kSide) { std::printf("    no slopes: %s\n", error.c_str()); return -1.0; }
        double sum = 0;
        for (const std::size_t c : {std::size_t{0}, std::size_t{2}}) {
            std::vector<double> v(std::size_t{w} * h);
            for (std::size_t k = 0; k < v.size(); ++k) v[k] = -static_cast<double>(n[k * 4 + c]) / static_cast<double>(n[k * 4 + 1]);
            double all = 0;
            for (const double x : v) all += x * x / static_cast<double>(v.size());
            sum += 0.5 * all * fine_share(v, width);
        }
        return std::sqrt(sum);
    };
    for (const rn::WaterWeatherTier tier : {rn::WaterWeatherTier::Medium, rn::WaterWeatherTier::High}) {
        wa::clear_flow_field(g.w, g.lake);
        g.w.get<wa::Water>(g.lake)->detail = wa::Water{}.detail;
        const double lake = fine(tier);
        g.w.get<wa::Water>(g.lake)->detail = 0;
        const double none = fine(tier);
        g.w.get<wa::Water>(g.lake)->detail = wa::Water{}.detail;
        (void)wa::set_flow_field(g.w, g.lake, field([](float, float) { return wa::FlowCell{1.5f, 0.0f, 0.0f}; }));
        const double stream = fine(tier);
        std::printf("    %s: waves under 0.3 m have a slope of %.4f on a lake (%.4f without them) and %.4f on a stream of 1.5 m/s\n", std::string(rn::water_weather_tier_name(tier)).c_str(), lake, none, stream);
        JAGE_CHECK(lake > 1.5 * none && lake > 0.035 && stream > (llvmpipe ? 1.1 * lake : 0.06));
    }
    wa::clear_flow_field(g.w, g.lake);
    double near = 0, far = 0, bare = 0;
    JAGE_CHECK(centre_roughness(g, 3, near) && centre_roughness(g, 60, far));
    g.w.get<wa::Water>(g.lake)->detail = 0;
    JAGE_CHECK(centre_roughness(g, 60, bare));
    std::printf("    roughness %.4f from 3 m, %.4f from 60 m, %.4f there without the fine ripples\n", near, far, bare);
    JAGE_CHECK(near < 0.07 && far > 0.2 && far < 0.35 && bare < 0.07);
    wa::detach_renderer(*g.r);
}

// a slope image's mean energy and its wavenumber (rad/m) over columns x0 to x1: the root of the gradient's energy over the slope's
void ripple_measure(const std::vector<double>& sx, const std::vector<double>& sz, std::uint32_t x0, std::uint32_t x1, double metres, double& energy, double& wavenumber) {
    double e = 0, g = 0;
    std::size_t count = 0;
    for (std::uint32_t y = 1; y + 1 < kSide; ++y)
        for (std::uint32_t x = std::max(x0, 1u); x + 1 < std::min(x1, kSide); ++x) {
            const std::size_t i = std::size_t{y} * kSide + x;
            e += sx[i] * sx[i] + sz[i] * sz[i];
            const double ax = sx[i + 1] - sx[i - 1], az = sz[i + 1] - sz[i - 1], bx = sx[i + kSide] - sx[i - kSide], bz = sz[i + kSide] - sz[i - kSide];
            g += (ax * ax + az * az + bx * bx + bz * bz) / (4.0 * metres * metres);
            ++count;
        }
    energy = e / static_cast<double>(count);
    wavenumber = std::sqrt(g / std::max(e, 1e-30));
}

// a river body at x < 0 and a basin body at x > 0 under the rig's camera, `height` up; the basin's own ripples, band and the bodies' field
e::Entity basin_beside_river(Rig& g, float scale, float strength, float edge, bool field_on, float detail) {
    g.w.get<Transform>(g.lake)->position = {-50, -1, 0};
    g.w.get<wa::Water>(g.lake)->size = {100, 2, 200};
    g.w.get<wa::Water>(g.lake)->detail = detail;
    const e::Entity basin = g.w.create<Transform, wa::Water>();
    g.w.get<Transform>(basin)->position = {50, -1, 0};
    wa::Water& b = *g.w.get<wa::Water>(basin);
    b.size = {100, 2, 200};
    b.detail = detail;
    b.ripple_scale = scale;
    b.ripple_strength = strength;
    b.ripple_edge = edge;
    if (field_on)
        for (const e::Entity body : {g.lake, basin}) (void)wa::set_flow_field(g.w, body, field([](float, float) { return wa::FlowCell{0.0f, 0.0f, 0.0f}; }));
    return basin;
}
// a river `half` m either side of its line along +x from x -40 to its end at x 0, its surface at y 0 and its water still, with its own
// ripples and band
e::Entity river_to_x0(Rig& g, float scale, float strength, float edge, float half = 4) {
    jage::spline::link_spline_components();
    const e::Entity river = g.w.create<Transform, jage::spline::Spline, jage::spline::SplineSweep, wa::Water>();
    jage::spline::Spline& s = *g.w.get<jage::spline::Spline>(river);
    s.points.clear();
    for (const jage::schema::Vec3 p : {jage::schema::Vec3{-40, 0, 0}, jage::schema::Vec3{0, 0, 0}}) s.points.push_back(p);
    jage::spline::SplineSweep& sweep = *g.w.get<jage::spline::SplineSweep>(river);
    sweep.profile.clear();
    sweep.profile.push_back(jage::schema::Vec2{-half, 0});
    sweep.profile.push_back(jage::schema::Vec2{half, 0});
    wa::Water& w = *g.w.get<wa::Water>(river);
    w.kind = wa::WaterKind::River;
    w.flow_speed = 0;
    w.ripple_scale = scale;
    w.ripple_strength = strength;
    w.ripple_edge = edge;
    return river;
}
// the pre-pass slopes of one moment at High and a surface detail
bool slopes_at(Rig& g, rn::WaterSurfaceDetail detail, std::vector<double>& sx, std::vector<double>& sz, std::vector<std::uint8_t>* image = nullptr) {
    rn::RenderSettings s = settings(5.0);
    s.water_surface_detail = detail;
    wa::set_surface_time(g.w, 40.0);
    std::vector<std::uint8_t> px;
    std::string error;
    for (int k = 0; k < 2; ++k)
        if (!g.r->render_to_image(g.w, s, px, error)) { std::printf("    render failed: %s\n", error.c_str()); return false; }
    if (image != nullptr) *image = px;
    std::vector<float> n;
    std::uint32_t w = 0, h = 0;
    if (!wa::read_front_normal(*g.r, n, w, h) || w != kSide || h != kSide) { std::printf("    no front normal: %u x %u\n", w, h); return false; }
    sx.assign(std::size_t{w} * h, 0);
    sz.assign(sx.size(), 0);
    for (std::size_t i = 0; i < sx.size(); ++i) { sx[i] = -static_cast<double>(n[i * 4]) / static_cast<double>(n[i * 4 + 1]); sz[i] = -static_cast<double>(n[i * 4 + 2]) / static_cast<double>(n[i * 4 + 1]); }
    return true;
}

JAGE_TEST(surface_time, a_due_mirror_preserves_the_fall_interval_for_the_main_and_reference_pictures) {
    namespace wd = jage::water::detail;
    Rig g;
    if (!rig(g, false, 5)) return;
    e::World w;
    const auto sc = wd::build_fall_scene(w, *g.r, {wd::FallSite::Lake, wa::OceanTier::Low, 20, 0.5f, false, false});
    for (const auto& eye : wd::fall_eyes(20)) if (eye.name == "foot") wd::look_from(w, sc, eye);
    const auto mirror = w.create<Transform, rn::PlanarReflectionProbe>();
    w.get<Transform>(mirror)->position = {0, 0, 4};
    w.get<rn::PlanarReflectionProbe>(mirror)->resolution = 64;
    jage::scene::TransformSystem transforms;
    (void)transforms.update(w);
    auto s = wd::fall_settings(128, 72, wa::OceanTier::Low);
    s.reflection_probe_blending = s.reflection_probe_box_projection = true;
    s.sim_base_hz = 30;
    s.sim_step = 360;
    s.time_seconds = 12;
    std::string error;
    std::vector<std::uint8_t> px;
    const auto draw = [&] { return g.r->render_to_image(w, s, px, error); };
    JAGE_CHECK(draw() && draw());
    const auto mirrors = g.r->planar_pictures();
    ++s.sim_step;
    s.sim_alpha = 0.5;
    JAGE_CHECK(draw() && g.r->planar_pictures() > mirrors && wa::render_stats(*g.r).fall_draws > 0);
    const auto camera = g.r->camera();
    JAGE_CHECK(std::fabs(g.r->water_frame().flow_step - 1.0f / 60) < 1e-7f);
    s.reference_offset = true;
    JAGE_CHECK(draw() && std::fabs(g.r->water_frame().flow_step - 1.0f / 60) < 1e-7f);
    s.reference_offset = false;
    s.planar_probes = 0;
    auto other = camera;
    other.entity = mirror.id();
    s.view = &other;
    for (int i = 0; i < 7; ++i) JAGE_CHECK(draw());
    s.view = &camera;
    s.sim_alpha = 0.75;
    JAGE_CHECK(draw() && g.r->water_frame().flow_step == 0);
    s.sim_alpha = 1;
    JAGE_CHECK(g.r->render_to_image(g.w, s, px, error) && g.r->water_frame().flow_step == 0);
    wd::release_fall_scene(*g.r, sc);
    wa::detach_renderer(*g.r);
}

JAGE_TEST(surface_time, the_river_advances_every_picture_and_remembers_the_last_draw) {
    Rig g;
    if (!rig(g, false, 5)) return;
    g.w.destroy(g.lake);
    const auto river = river_to_x0(g, 1, 1, 0, 10);
    g.w.get<wa::Water>(river)->flow_speed = 3;
    g.w.get<Transform>(g.cam)->position.x = -12;
    auto s = settings(12, 128);
    s.sim_base_hz = 30;
    s.sim_step = 360;
    std::string error;
    std::vector<std::uint8_t> previous, px, reference;
    const auto draw = [&](std::vector<std::uint8_t>& out) { return g.r->render_to_image(g.w, s, out, error); };
    JAGE_CHECK(draw(previous) && draw(previous));
    for (std::uint64_t i = 1; i <= 4; ++i) {
        s.sim_step = 361 + i / 2;
        s.sim_alpha = i % 2 == 0 ? 0 : 0.5;
        JAGE_CHECK(draw(px) && !px.empty() && px != previous);
        const auto& frame = g.r->water_frame();
        JAGE_CHECK(std::fabs(frame.flow_time - (12 + static_cast<double>(i) / 60)) < 1.1e-9);
        JAGE_CHECK(std::fabs(frame.flow_step - 1.0f / 60) < 1e-7f);
        previous = px;
    }
    s.sim_alpha = 0.75;
    JAGE_CHECK(draw(px) && std::fabs(g.r->water_frame().flow_step - 0.025f) < 1e-7f);
    s.reference_offset = true;
    JAGE_CHECK(draw(reference) && std::fabs(g.r->water_frame().flow_step - 0.025f) < 1e-7f);
    s.reference_offset = false;
    s.fixed_frames = true;
    s.sim_step = 363;
    s.time_seconds = 12.1;
    JAGE_CHECK(draw(px) && !px.empty());
    s.sim_alpha = 1;
    JAGE_CHECK(draw(previous) && previous == px);
    s.sim_base_hz = 0;
    JAGE_CHECK(draw(reference) && reference == px);
    std::printf("    fixed river %016llx\n", static_cast<unsigned long long>(jage::core::xxh64(px.data(), px.size())));
    wa::detach_renderer(*g.r);
}

JAGE_TEST(flow, a_mesh_reports_the_requested_water_program_while_drawing_its_old_record) {
    const jage::jobs::ScopedStart own_jobs;
    Rig g;
    if (!rig(g, false, 5)) return;
    g.w.destroy(g.lake);
    g.r->run_start_work();
    g.r->start_is_over();
    g.r->bind_mesh(101, g.r->meshes().add_primitive("water/box", rn::make_cube(3)));
    const e::Entity box = g.w.create<Transform, rn::MeshRenderer>();
    g.w.get<rn::MeshRenderer>(box)->mesh.id = 101;
    g.w.get<rn::MeshRenderer>(box)->material.id = 102;
    g.w.advance_tick();
    rn::RenderSettings s = settings(1, 48);
    s.msaa = 1;
    s.scene_clipmap = rn::SceneClipmapTier::Off;
    std::vector<std::uint8_t> px;
    std::vector<std::string> issues;
    std::string error;
    rn::MaterialAsset m;
    m.shader = rn::kJageWater;
    m.water.surface_detail = 1;
    const auto bind = [&] {
        const auto handle = rn::add_material_asset(g.r->materials(), g.r->textures(), "water/mesh", m, {}, issues);
        g.r->bind_material(102, handle);
        return handle;
    };
    const auto handle = bind();
    g.r->set_threaded_pipelines(true, 0, rn::Renderer::kWorkerSteps);
    const auto draw = [&] { return g.r->render_to_image(g.w, s, px, error); };
    JAGE_CHECK(wa::tests::draws_until_rest(*g.r, draw));
    const auto settle = [&] {
        for (const jage::test::HangDeadline limit(120.0); limit.open();) {
            if (!draw()) return false;
            if (!g.r->step_threaded_pipelines() && g.r->programs_in_making() == 0) return true;
        }
        return false;
    };
    JAGE_CHECK(settle() && g.r->material_programs(102) == rn::MaterialPrograms::Made);
    const auto old = px;
    const auto asked = g.r->threaded_jobs_asked();
    m.water.surface_detail = 2;
    m.water.deep_color = {0.8f, 0.02f, 0.02f, 1};
    JAGE_CHECK(bind() == handle && issues.empty());
    const auto variant = [&] {
        const auto* rec = g.r->materials().record(handle);
        return rec != nullptr ? rec->variant : rn::kWaterVariants;
    };
    JAGE_CHECK(draw() && px == old && g.r->threaded_jobs_asked() == asked);
    JAGE_CHECK(g.r->programs_in_making() != 0 && g.r->material_programs(102) == rn::MaterialPrograms::Making);
    JAGE_CHECK(draw() && px == old && variant() == 4);
    JAGE_CHECK(settle() && g.r->material_programs(102) == rn::MaterialPrograms::Made);
    JAGE_CHECK(px != old && variant() == 0 && g.dev->gpu_errors() == 0);
    g.r->set_threaded_pipelines(false);
    wa::detach_renderer(*g.r);
}

// Stop the worker for longer than a texture's retirement and a body's idle lifetime.
JAGE_TEST(flow, a_river_keeps_its_picture_until_the_last_look_is_ready) {
    const jage::jobs::ScopedStart own_jobs;
    Rig g;
    if (!rig(g, false, 5)) return;
    g.w.destroy(g.lake);
    g.w.get<Transform>(g.cam)->position = {-16, 5, 0};
    g.r->run_start_work();
    g.r->start_is_over();
    wa::set_screen_reflection(*g.r, false);
    wa::set_surface_time(g.w, 5.0);
    rn::RenderSettings s = settings(5.0, 48);
    s.msaa = 1;
    s.scene_clipmap = rn::SceneClipmapTier::Off;
    std::string error;
    std::vector<std::uint8_t> px;
    const auto draw = [&] {
        const jage::core::FrameThread frame("water");
        return g.r->render_to_image(g.w, s, px, error) && px.size() == 48u * 48u * 4u;
    };
    g.w.advance_tick();
    JAGE_CHECK(g.r->render_to_image(g.w, s, px, error));
    const auto dry = px;
    g.r->set_threaded_pipelines(true, 0, rn::Renderer::kWorkerSteps);
    JAGE_CHECK(wa::tests::draws_until_rest(*g.r, draw));
    const e::Entity river = river_to_x0(g, 1, 1, 0);
    wa::Water& body = *g.w.get<wa::Water>(river);
    body.caustics = 1;
    body.deep_color = {0.01f, 0.08f, 0.65f, 1};
    JAGE_CHECK(wa::set_flow_field(g.w, river, field([](float, float) { return wa::FlowCell{1, 0, 0.6f}; })));
    g.w.advance_tick();
    const auto waits = jage::core::frame_load_waits().count;
    int dry_frames = 0, mixed = 0;
    const auto water = [&] {
        if (!draw() || px == dry) ++dry_frames;
    };
    const auto settle = [&] {
        int settled = 0;
        for (const jage::test::HangDeadline limit(120.0); limit.open() && settled < 3;) {
            water();
            const bool worked = g.r->step_threaded_pipelines();
            settled = worked || g.r->programs_in_making() != 0 ? 0 : settled + 1;
        }
        return settled == 3;
    };
    water();
    JAGE_CHECK(g.r->programs_in_making() != 0 && g.r->stats().stand_in_draws > 0);
    JAGE_CHECK(settle());
    const auto old = px;
    const auto asked = g.r->threaded_jobs_asked();
    // Two intervening variants, each for one frame. Replace the old field while its program still draws.
    if (g.dev->capabilities().binding != jage::rhi::BindingModel::TextureSlots) {
        wa::clear_flow_field(g.w, river);
        water();
        JAGE_CHECK(px == old && g.r->programs_in_making() != 0);
        g.w.get<wa::Water>(river)->caustics = 0;
        JAGE_CHECK(wa::set_flow_field(g.w, river, field([](float, float) { return wa::FlowCell{0, 1, 0}; })));
        water();
        JAGE_CHECK(px == old && g.r->threaded_jobs_asked() == asked);
    }
    g.w.get<wa::Water>(river)->scatter = 0;
    g.w.get<wa::Water>(river)->deep_color = {0.7f, 0.03f, 0.01f, 1};
    wa::clear_flow_field(g.w, river);
    for (int i = 0; i < 125; ++i) {
        water();
        if (px != old || g.r->programs_in_making() == 0) ++mixed;
    }
    JAGE_CHECK(g.r->threaded_jobs_asked() > asked);
    JAGE_CHECK(settle());
    const auto last = px;
    const auto waited = jage::core::frame_load_waits().count - waits;
    std::printf("    dry frames %d, changed before ready %d, frame load waits %llu\n", dry_frames, mixed, static_cast<unsigned long long>(waited));
    JAGE_CHECK(dry_frames == 0 && mixed == 0 && old != dry && last != old && last != dry);
    JAGE_CHECK(waited == 0 && g.r->threaded_waits() == 0 && g.r->programs_in_making() == 0);
    g.r->set_threaded_pipelines(false);
    JAGE_CHECK(g.r->render_to_image(g.w, s, px, error) && px == last && g.dev->gpu_errors() == 0);
    wa::detach_renderer(*g.r);
}

// Acceptance (manual 37, "A body's own ripples"): a basin beside the river with ripples three times shorter at half their slope shows
// them: its ripples' wavenumber three times the river's, their slope energy a quarter, while the river keeps its own
JAGE_TEST(flow, a_basin_draws_its_own_ripples_beside_the_river) {
    Rig g;
    if (!rig(g, true, 5)) return;
    const e::Entity basin = basin_beside_river(g, 1.0f, 1.0f, 0.0f, false, 0.0f);
    const double m = metres_per_pixel(5);
    std::vector<double> sx, sz;
    double river_e[2] = {}, river_k[2] = {}, basin_e[2] = {}, basin_k[2] = {};
    for (int own = 0; own < 2; ++own) {
        g.w.get<wa::Water>(basin)->ripple_scale = own == 1 ? 3.0f : 1.0f;
        g.w.get<wa::Water>(basin)->ripple_strength = own == 1 ? 0.5f : 1.0f;
        JAGE_CHECK(slopes_at(g, rn::WaterSurfaceDetail::Full, sx, sz));
        ripple_measure(sx, sz, 8, kSide / 2 - 8, m, river_e[own], river_k[own]);
        ripple_measure(sx, sz, kSide / 2 + 8, kSide - 8, m, basin_e[own], basin_k[own]);
    }
    const double k_ratio = basin_k[1] / basin_k[0], e_ratio = basin_e[1] / basin_e[0];
    std::printf("    the basin %.2f to %.2f rad/m, %.3f times, its slope energy %.3f times; the river %.4f and %.4f\n", basin_k[0], basin_k[1], k_ratio, e_ratio, river_k[1] / river_k[0], river_e[1] / river_e[0]);
    JAGE_CHECK(std::fabs(k_ratio - 3.0) < 0.3 && std::fabs(e_ratio - 0.25) < 0.05);
    JAGE_CHECK(river_k[1] == river_k[0] && river_e[1] == river_e[0]);
    wa::detach_renderer(*g.r);
}

// Acceptance (manual 37, "A body's own ripples"): on the flow field's paths the scale is the world's pattern read smaller, its footprint
// with it: a lake at scale 3 from 5 m up draws the slopes the same lake at scale 1 draws from 15 m up, with the fine band, at full and low detail
JAGE_TEST(flow, scale_three_from_5_m_is_scale_one_from_15_m) {
    using WD = rn::WaterSurfaceDetail;
    struct Path { const char* name; bool field; float detail; WD surface; };
    const Path paths[] = {{"a still field and the fine band, full detail", true, 1.0f, WD::Full}, {"a still field, low detail", true, 1.0f, WD::Low}};
    for (const Path& p : paths) {
        std::vector<double> slopes[2][2];
        for (int k = 0; k < 2; ++k) {
            Rig g;
            if (!rig(g, true, k == 0 ? 5.0f : 15.0f)) return;
            wa::Water& wa_ = *g.w.get<wa::Water>(g.lake);
            wa_.size = {600, 2, 600};
            wa_.detail = p.detail;
            wa_.ripple_scale = k == 0 ? 3.0f : 1.0f;
            wa_.ripple_edge = 0;
            if (p.field) (void)wa::set_flow_field(g.w, g.lake, field([](float, float) { return wa::FlowCell{0.0f, 0.0f, 0.0f}; }));
            JAGE_CHECK(slopes_at(g, p.surface, slopes[k][0], slopes[k][1]));
            wa::detach_renderer(*g.r);
        }
        double ab = 0, aa = 0, bb = 0;
        for (int c = 0; c < 2; ++c)
            for (std::size_t i = 0; i < slopes[0][c].size() && i < slopes[1][c].size(); ++i) { ab += slopes[0][c][i] * slopes[1][c][i]; aa += slopes[0][c][i] * slopes[0][c][i]; bb += slopes[1][c][i] * slopes[1][c][i]; }
        const double correlation = ab / std::sqrt(aa * bb + 1e-30);
        std::printf("    %s: correlation %.5f, slope energy %.3f of scale 1's\n", p.name, correlation, aa / std::max(bb, 1e-30));
        JAGE_CHECK(correlation > 0.98 && std::fabs(aa / std::max(bb, 1e-30) - 1.0) < 0.05);
    }
}

// Acceptance (manual 37, "A body's own ripples"): the basin's ripples blend in over its band, no step at its edge: from 9 m up, the
// wavenumber's step across the border against the change, in still water and under a still field with the fine band
JAGE_TEST(flow, the_basins_ripples_blend_in_over_its_edge) {
    const double m = metres_per_pixel(9);
    for (const bool field_on : {false, true}) {
        double hard[3] = {}, band[3] = {};
        // the wavenumbers of the river beside the border, the basin's first 12 columns and 2.7 to 3.2 m in, for a hard seam and a band of 2 m
        for (double* out : {hard, band}) {
            Rig g;
            if (!rig(g, true, 9)) return;
            (void)basin_beside_river(g, 3.0f, 0.5f, out == hard ? 0.0f : 2.0f, field_on, field_on ? 1.0f : 0.0f);
            std::vector<double> sx, sz;
            const bool read = slopes_at(g, rn::WaterSurfaceDetail::Full, sx, sz);
            double e = 0;
            if (read) {
                ripple_measure(sx, sz, kSide / 2 - 12, kSide / 2 - 1, m, e, out[0]);
                ripple_measure(sx, sz, kSide / 2 + 1, kSide / 2 + 12, m, e, out[1]);
                ripple_measure(sx, sz, kSide - 24, kSide - 2, m, e, out[2]);
            }
            wa::detach_renderer(*g.r);
            JAGE_CHECK(read);
            if (!read) return;
        }
        const double change = hard[2] - hard[0], step_band = (band[1] - band[0]) / change, deep = (band[2] - band[0]) / change;
        std::printf("    %s: a hard seam %.2f rad/m in the river, %.2f in the basin's first 0.3 m, %.2f 2.7 to 3.2 m in (a step of %.2f of the change); "
                    "a band of 2 m: %.2f, %.2f, %.2f (a step of %.2f, %.2f of the change 2.7 to 3.2 m in)\n", field_on ? "a still field and the fine band" : "still water",
                    hard[0], hard[1], hard[2], (hard[1] - hard[0]) / change, band[0], band[1], band[2], step_band, deep);
        JAGE_CHECK(change > 0 && step_band < 0.25 && deep > 0.75);
    }
}

// Acceptance (manual 37, "A body's own ripples"): the box's edge reads the world's ripples wherever the band's noise falls: from 80 m
// up (58 m of border), the two border columns carry a world-ripple basin's slopes within a hundredth of their size
JAGE_TEST(flow, the_box_edge_reads_the_worlds_ripples) {
    std::vector<double> own[2], world[2];
    for (int k = 0; k < 2; ++k) {
        Rig g;
        if (!rig(g, true, 80)) return;
        (void)basin_beside_river(g, k == 0 ? 3.0f : 1.0f, k == 0 ? 0.5f : 1.0f, 15.0f, false, 0.0f);
        JAGE_CHECK(slopes_at(g, rn::WaterSurfaceDetail::Full, k == 0 ? own[0] : world[0], k == 0 ? own[1] : world[1]));
        wa::detach_renderer(*g.r);
    }
    double worst = 0, energy = 0;
    std::size_t count = 0;
    for (int c = 0; c < 2; ++c)
        for (std::uint32_t y = 0; y < kSide; ++y)
            for (const std::uint32_t x : {kSide / 2 - 1, kSide / 2}) {
                const std::size_t i = std::size_t{y} * kSide + x;
                if (i >= own[c].size() || i >= world[c].size()) continue;
                worst = std::max(worst, std::fabs(own[c][i] - world[c][i]));
                energy += world[c][i] * world[c][i];
                ++count;
            }
    const double rms = std::sqrt(energy / static_cast<double>(std::max<std::size_t>(count, 1)));
    std::printf("    the border's two columns (%zu values): the largest difference from the world's ripples %.2e, %.4f of their rms slope %.2e\n", count, worst, worst / rms, rms);
    JAGE_CHECK(count == 4u * kSide && worst < 0.01 * rms);
}

// Acceptance (manual 37, "A body's own ripples"): a neighbour 8 m along the basin's side between two of 15 evenly spread points,
// and one at its corner, are found: the edge beside them reads the world's ripples, within a hundredth of the slopes' size
JAGE_TEST(flow, a_narrow_neighbour_mid_side_or_at_a_corner_is_found) {
    for (const float z0 : {1.5f, 96.0f}) {
        std::vector<double> edge[2][2];
        for (int k = 0; k < 2; ++k) {
            Rig g;
            if (!rig(g, true, 5)) return;
            g.w.get<Transform>(g.lake)->position = {-2, -1, z0 + 4};
            g.w.get<wa::Water>(g.lake)->size = {4, 2, 8};
            g.w.get<wa::Water>(g.lake)->detail = 1;
            const e::Entity basin = g.w.create<Transform, wa::Water>();
            g.w.get<Transform>(basin)->position = {50, -1, 0};
            wa::Water& b = *g.w.get<wa::Water>(basin);
            b.size = {100, 2, 200};
            b.ripple_scale = k == 0 ? 3.0f : 1.0f;
            b.ripple_strength = k == 0 ? 0.5f : 1.0f;
            g.w.get<Transform>(g.cam)->position = {0, 5, z0 + 2};
            JAGE_CHECK(slopes_at(g, rn::WaterSurfaceDetail::Full, edge[k][0], edge[k][1]));
            wa::detach_renderer(*g.r);
        }
        double worst = 0, energy = 0;
        std::size_t count = 0;
        for (int c = 0; c < 2; ++c)
            for (std::uint32_t y = 0; y < kSide; ++y) {
                const std::size_t i = std::size_t{y} * kSide + kSide / 2;
                if (i >= edge[0][c].size() || i >= edge[1][c].size()) continue;
                worst = std::max(worst, std::fabs(edge[0][c][i] - edge[1][c][i]));
                energy += edge[1][c][i] * edge[1][c][i];
                ++count;
            }
        const double rms = std::sqrt(energy / static_cast<double>(std::max<std::size_t>(count, 1)));
        std::printf("    a neighbour at z %.1f to %.1f: the basin's edge column %.2e off the world's ripples, %.4f of their rms slope\n", static_cast<double>(z0), static_cast<double>(z0 + 8), worst, worst / rms);
        JAGE_CHECK(count == 2u * kSide && worst < 0.01 * rms);
    }
}

// Acceptance (manual 37, "A body's own ripples"): a side no other body meets (a quay, a bank) has no band: 3 m inside the basin's far
// side its ripples are its own, the bits of a basin without a band
JAGE_TEST(flow, a_quay_side_keeps_the_basins_own_ripples) {
    std::vector<double> sides[2][2];
    for (int k = 0; k < 2; ++k) {
        Rig g;
        if (!rig(g, true, 5)) return;
        (void)basin_beside_river(g, 3.0f, 0.5f, k == 0 ? 15.0f : 0.0f, false, 0.0f);
        g.w.get<Transform>(g.cam)->position = {97, 5, 0};
        JAGE_CHECK(slopes_at(g, rn::WaterSurfaceDetail::Full, sides[k][0], sides[k][1]));
        wa::detach_renderer(*g.r);
    }
    std::size_t differ = 0;
    for (int c = 0; c < 2; ++c)
        for (std::size_t i = 0; i < sides[0][c].size() && i < sides[1][c].size(); ++i) differ += sides[0][c][i] != sides[1][c][i] ? 1u : 0u;
    std::printf("    3 m inside the basin's far side: %zu of %zu slopes differ from a basin without a band\n", differ, sides[0][0].size() * 2);
    JAGE_CHECK(!sides[0][0].empty() && differ == 0);
}

namespace {
double slope_rms(const std::vector<double>& ax, const std::vector<double>& az, const std::vector<double>& bx, const std::vector<double>& bz) {
    double sum = 0;
    for (std::size_t i = 0; i < ax.size(); ++i) {
        const double dx = ax[i] - bx[i], dz = az[i] - bz[i];
        sum += dx * dx + dz * dz;
    }
    return std::sqrt(sum / static_cast<double>(std::max<std::size_t>(1, ax.size())));
}
bool render_frame_and_slopes(Rig& g, double presentation, double surface, std::vector<std::uint8_t>& px, std::vector<double>& sx, std::vector<double>& sz, std::uint32_t side = kSide, bool clipmap_off = false) {
    wa::set_surface_time(g.w, surface);
    rn::RenderSettings s = settings(presentation, side);
    if (clipmap_off) s.scene_clipmap = rn::SceneClipmapTier::Off;
    std::string error;
    if (wa::render_stats(*g.r).surfaces == 0 && !g.r->render_to_image(g.w, s, px, error)) return false;
    if (!g.r->render_to_image(g.w, s, px, error)) { std::printf("    render failed: %s\n", error.c_str()); return false; }
    std::vector<float> n;
    std::uint32_t w = 0, h = 0;
    if (!wa::read_front_normal(*g.r, n, w, h) || w != side || h != side) return false;
    sx.assign(std::size_t{w} * h, 0);
    sz.assign(sx.size(), 0);
    for (std::size_t i = 0; i < sx.size(); ++i) { sx[i] = -static_cast<double>(n[i * 4]) / static_cast<double>(n[i * 4 + 1]); sz[i] = -static_cast<double>(n[i * 4 + 2]) / static_cast<double>(n[i * 4 + 1]); }
    return true;
}
}  // namespace

// Acceptance: changing Water.flow at run time does not shift the surface: at time t and across the next step the
// pre-pass slopes and colour image change by no more than adjacent frames differ, and the ripples then drift at the new flow.
JAGE_TEST(flow, a_runtime_uniform_flow_change_does_not_shift_the_surface) {
    Rig g;
    if (!rig(g, true)) return;
    g.w.get<rn::Camera>(g.cam)->exposure_mode = rn::ExposureMode::Fixed;
    g.w.get<wa::Water>(g.lake)->flow = {1.5f, 0.0f};
    g.w.get<wa::Water>(g.lake)->detail = 1.0f;
    constexpr double kDt = 1.0 / 60.0, kChange = 41.3;
    std::vector<std::uint8_t> p0, p1, p2, p3, p4, p5, p6, plater;
    std::vector<double> sx0, sz0, sx1, sz1, sx2, sz2, sx3, sz3, sx4, sz4, sx5, sz5, sx6, sz6, sxl, szl;
    JAGE_CHECK(render_frame_and_slopes(g, 5.0, kChange - 2 * kDt, p0, sx0, sz0));
    JAGE_CHECK(render_frame_and_slopes(g, 5.0, kChange - kDt, p1, sx1, sz1));
    JAGE_CHECK(render_frame_and_slopes(g, 5.0, kChange, p2, sx2, sz2));
    g.w.get<wa::Water>(g.lake)->flow = {-1.0f, 1.5f};
    JAGE_CHECK(render_frame_and_slopes(g, 5.0, kChange, p3, sx3, sz3));
    JAGE_CHECK(render_frame_and_slopes(g, 5.0, kChange + kDt, p4, sx4, sz4));
    JAGE_CHECK(render_frame_and_slopes(g, 5.0, kChange + 2 * kDt, p5, sx5, sz5));
    JAGE_CHECK(render_frame_and_slopes(g, 5.0, kChange + 3 * kDt, p6, sx6, sz6));
    JAGE_CHECK(render_frame_and_slopes(g, 5.0, kChange + 0.5, plater, sxl, szl));
    const double base_s = std::max(slope_rms(sx0, sz0, sx1, sz1), slope_rms(sx1, sz1, sx2, sz2));
    const double change_s = slope_rms(sx2, sz2, sx3, sz3);
    const double step_s = slope_rms(sx3, sz3, sx4, sz4);
    const double after_s = std::max(slope_rms(sx4, sz4, sx5, sz5), slope_rms(sx5, sz5, sx6, sz6));
    const double base_i = std::max(mean_difference(p0, p1), mean_difference(p1, p2));
    const double change_i = mean_difference(p2, p3);
    const double step_i = mean_difference(p3, p4);
    const double after_i = std::max(mean_difference(p4, p5), mean_difference(p5, p6));
    double dx = 0, dz = 0;
    shift(sx3, sxl, 0, kSide, dx, dz);
    const double vx = dx * kMetresPerPixel / 0.5, vz = dz * kMetresPerPixel / 0.5;
    std::printf("    slope rms: base %.5f, at change %.5f, step %.5f, after %.5f; image diff: base %.4f, at change %.4f, step %.4f, after %.4f; post velocity %.3f, %.3f m/s\n",
                base_s, change_s, step_s, after_s, base_i, change_i, step_i, after_i, vx, vz);
    JAGE_CHECK(base_s > 1e-5 && after_s > 1e-5 && change_s <= base_s * 1.1 + 1e-6 && step_s <= after_s * 1.1 + 1e-6);
    JAGE_CHECK(base_i > 1e-3 && after_i > 1e-3 && change_i <= base_i * 1.1 + 1e-6 && step_i <= after_i * 1.1 + 1e-6);
    JAGE_CHECK(vx < -0.5 && vz > 0.75);
    wa::detach_renderer(*g.r);
}

// Bug: a view without motion, drawn at second 0 between two frames of a moving one, took the change of the flow out of the history both
// kept, and the moving view's ripples jumped: with the still view between them the same frame is the same bits
JAGE_TEST(flow, a_view_without_motion_leaves_the_other_views_drift) {
    Rig g;
    if (!rig(g, true)) return;
    g.w.get<rn::Camera>(g.cam)->exposure_mode = rn::ExposureMode::Fixed;
    g.w.get<wa::Water>(g.lake)->flow = {1.5f, 0.0f};
    g.w.get<wa::Water>(g.lake)->detail = 1.0f;
    constexpr double kChange = 41.3, kNext = kChange + 1.0 / 60.0;
    std::vector<std::uint8_t> px, before, after;
    std::vector<double> sx, sz, bx, bz, ax, az;
    JAGE_CHECK(render_frame_and_slopes(g, 5.0, kChange, px, sx, sz));
    g.w.get<wa::Water>(g.lake)->flow = {-1.0f, 1.5f};
    JAGE_CHECK(render_frame_and_slopes(g, 5.0, kChange, px, sx, sz) && render_frame_and_slopes(g, 5.0, kNext, before, bx, bz));
    rn::RenderSettings still = settings(5.0);
    still.effects.motion = false;
    std::string error;
    JAGE_CHECK(g.r->render_to_image(g.w, still, px, error));
    JAGE_CHECK(render_frame_and_slopes(g, 5.0, kNext, after, ax, az));
    std::printf("    slope rms over the still view's frame: %.5f, image diff %.4f\n", slope_rms(bx, bz, ax, az), mean_difference(before, after));
    JAGE_CHECK(!before.empty() && before == after && bx == ax && bz == az);
    wa::detach_renderer(*g.r);
}

// Acceptance: replaying the same flow change history produces bit-identical images and pre-pass slopes regardless of
// intermediate frame sampling rate (no per-frame accumulation error).
JAGE_TEST(flow, uniform_flow_drift_is_deterministic_across_replayed_history) {
    Rig a, b;
    if (!rig(a, true) || !rig(b, true)) return;
    a.w.get<rn::Camera>(a.cam)->exposure_mode = rn::ExposureMode::Fixed;
    b.w.get<rn::Camera>(b.cam)->exposure_mode = rn::ExposureMode::Fixed;
    a.w.get<wa::Water>(a.lake)->flow = {1.5f, 0.0f};
    b.w.get<wa::Water>(b.lake)->flow = {1.5f, 0.0f};
    std::vector<std::uint8_t> pa, pb;
    std::vector<double> sxa, sza, sxb, szb;
    // a: 60 Hz across two flow changes (scene clipmap off so frame count alone does not differ from its temporal convergence)
    for (int f = 0; f <= 168; ++f) {
        const double t = 40.0 + f / 60.0;
        if (f == 78) a.w.get<wa::Water>(a.lake)->flow = {-1.0f, 1.5f};   // 41.3 s
        if (f == 126) a.w.get<wa::Water>(a.lake)->flow = {0.4f, -1.2f};  // 42.1 s
        JAGE_CHECK(render_frame_and_slopes(a, 5.0, t, pa, sxa, sza, kSide, true));
    }
    // b: only the initial observation, the two change times and the final time (no intermediate frames)
    JAGE_CHECK(render_frame_and_slopes(b, 5.0, 40.0, pb, sxb, szb, kSide, true));
    b.w.get<wa::Water>(b.lake)->flow = {-1.0f, 1.5f};
    JAGE_CHECK(render_frame_and_slopes(b, 5.0, 40.0 + 78 / 60.0, pb, sxb, szb, kSide, true));
    b.w.get<wa::Water>(b.lake)->flow = {0.4f, -1.2f};
    JAGE_CHECK(render_frame_and_slopes(b, 5.0, 40.0 + 126 / 60.0, pb, sxb, szb, kSide, true));
    JAGE_CHECK(render_frame_and_slopes(b, 5.0, 40.0 + 168 / 60.0, pb, sxb, szb, kSide, true));
    std::printf("    replayed 60 Hz vs sparse timestamps: image equal %d, slopes equal %d\n", pa == pb ? 1 : 0, (sxa == sxb && sza == szb) ? 1 : 0);
    JAGE_CHECK(!pa.empty() && pa == pb && sxa == sxb && sza == szb);
    wa::detach_renderer(*a.r);
    wa::detach_renderer(*b.r);
}

// Acceptance: changing a river's Water.flow_speed at run time does not shift the surface along V.
JAGE_TEST(flow, a_runtime_river_flow_speed_change_does_not_shift_the_surface) {
    Rig g;
    if (!rig(g, true)) return;
    g.w.get<rn::Camera>(g.cam)->exposure_mode = rn::ExposureMode::Fixed;
    g.w.destroy(g.lake);
    const e::Entity river = g.w.create<Transform, jage::spline::Spline, jage::spline::SplineSweep, wa::Water>();
    g.w.get<Transform>(river)->position = {0, 0, 0};
    jage::spline::Spline& sp = *g.w.get<jage::spline::Spline>(river);
    sp.points = {{0, 0, -40}, {0, 0, 0}, {0, 0, 40}};
    jage::spline::SplineSweep& sw = *g.w.get<jage::spline::SplineSweep>(river);
    sw.profile = {{-40, 0}, {40, 0}};
    sw.u_scale = 1.0f;
    sw.v_scale = 1.0f;
    g.w.get<wa::Water>(river)->kind = wa::WaterKind::River;
    g.w.get<wa::Water>(river)->flow_speed = 1.5f;
    g.w.get<wa::Water>(river)->detail = 1.0f;
    constexpr double kDt = 1.0 / 60.0, kChange = 41.3;
    std::vector<std::uint8_t> p0, p1, p2, p3, p4, p5, p6;
    std::vector<double> sx0, sz0, sx1, sz1, sx2, sz2, sx3, sz3, sx4, sz4, sx5, sz5, sx6, sz6;
    JAGE_CHECK(render_frame_and_slopes(g, 5.0, kChange - 2 * kDt, p0, sx0, sz0, kSide, true));
    JAGE_CHECK(render_frame_and_slopes(g, 5.0, kChange - kDt, p1, sx1, sz1, kSide, true));
    JAGE_CHECK(render_frame_and_slopes(g, 5.0, kChange, p2, sx2, sz2, kSide, true));
    g.w.get<wa::Water>(river)->flow_speed = 4.0f;
    JAGE_CHECK(render_frame_and_slopes(g, 5.0, kChange, p3, sx3, sz3, kSide, true));
    JAGE_CHECK(render_frame_and_slopes(g, 5.0, kChange + kDt, p4, sx4, sz4, kSide, true));
    JAGE_CHECK(render_frame_and_slopes(g, 5.0, kChange + 2 * kDt, p5, sx5, sz5, kSide, true));
    JAGE_CHECK(render_frame_and_slopes(g, 5.0, kChange + 3 * kDt, p6, sx6, sz6, kSide, true));
    const double base_s = std::max(slope_rms(sx0, sz0, sx1, sz1), slope_rms(sx1, sz1, sx2, sz2));
    const double change_s = slope_rms(sx2, sz2, sx3, sz3);
    const double step_s = slope_rms(sx3, sz3, sx4, sz4);
    const double after_s = std::max(slope_rms(sx4, sz4, sx5, sz5), slope_rms(sx5, sz5, sx6, sz6));
    const double base_i = std::max(mean_difference(p0, p1), mean_difference(p1, p2));
    const double change_i = mean_difference(p2, p3);
    const double step_i = mean_difference(p3, p4);
    const double after_i = std::max(mean_difference(p4, p5), mean_difference(p5, p6));
    std::printf("    river slope rms: base %.5f, at change %.5f, step %.5f, after %.5f; image diff: base %.4f, at change %.4f, step %.4f, after %.4f\n",
                base_s, change_s, step_s, after_s, base_i, change_i, step_i, after_i);
    JAGE_CHECK(base_s > 1e-5 && after_s > 1e-5 && change_s <= base_s * 1.1 + 1e-6 && step_s <= after_s * 1.1 + 1e-6);
    JAGE_CHECK(base_i > 1e-3 && after_i > 1e-3 && change_i <= base_i * 1.1 + 1e-6 && step_i <= after_i * 1.1 + 1e-6);
    wa::detach_renderer(*g.r);
}

// Rebuilding a water material's store record after drift settles leaves its drift rows settled.
JAGE_TEST(flow, uniform_flow_drift_repairs_record_rebuild_after_settle) {
    Rig g, ref;
    if (!rig(g, true) || !rig(ref, true)) return;
    g.w.get<rn::Camera>(g.cam)->exposure_mode = rn::ExposureMode::Fixed;
    ref.w.get<rn::Camera>(ref.cam)->exposure_mode = rn::ExposureMode::Fixed;
    g.w.get<wa::Water>(g.lake)->flow = {1.5f, 0.0f};
    g.w.get<wa::Water>(g.lake)->detail = 1.0f;
    ref.w.get<wa::Water>(ref.lake)->flow = {-1.0f, 1.5f};
    ref.w.get<wa::Water>(ref.lake)->detail = 1.0f;
    std::vector<std::uint8_t> px, pref;
    std::vector<double> sx, sz, srx, srz;
    JAGE_CHECK(render_frame_and_slopes(g, 5.0, 40.0, px, sx, sz, kSide, true));
    g.w.get<wa::Water>(g.lake)->flow = {-1.0f, 1.5f};
    JAGE_CHECK(render_frame_and_slopes(g, 5.0, 41.3, px, sx, sz, kSide, true));
    JAGE_CHECK(render_frame_and_slopes(g, 5.0, 41.5, px, sx, sz, kSide, true));
    // past both phase resets the drift has settled
    JAGE_CHECK(render_frame_and_slopes(g, 5.0, 46.5, px, sx, sz, kSide, true));
    rn::RuntimeMaterial* water_rm = nullptr;
    std::uint64_t water_id = 0;
    for (std::uint64_t seq = 1; seq <= 64 && water_rm == nullptr; ++seq) {
        const std::uint64_t id = jage::core::runtime_asset_id("material", "water", seq);
        if (rn::RuntimeMaterial* rm = g.r->runtime_material(id); rm != nullptr && rm->shader() == rn::kJageWater) {
            float kind = 0;
            if (rm->get_float("_Kind", kind) && kind == static_cast<float>(rn::WaterSurfaceKind::Lake)) { water_rm = rm; water_id = id; }
        }
    }
    JAGE_CHECK(water_rm != nullptr && water_id != 0);
    // force sync_runtime_assets to re-record the water RuntimeMaterial into MaterialStore after settle
    water_rm->set_render_queue(water_rm->render_queue());
    JAGE_CHECK(render_frame_and_slopes(g, 5.0, 47.0, px, sx, sz, kSide, true));
    JAGE_CHECK(render_frame_and_slopes(ref, 5.0, 47.0, pref, srx, srz, kSide, true));
    const std::uint32_t water_mat = g.r->bound_material(water_id);
    JAGE_CHECK(water_mat != 0xFFFFFFFFu);
    const rn::GpuMaterial* rec = g.r->materials().record(water_mat);
    JAGE_CHECK(rec != nullptr && rec->extension + sizeof(rn::GpuWaterSurface) <= g.r->materials().extensions().size());
    rn::GpuWaterSurface gpu{};
    std::memcpy(&gpu, g.r->materials().extensions().data() + rec->extension, sizeof(gpu));
    const double diff_i = mean_difference(px, pref), diff_s = slope_rms(sx, sz, srx, srz);
    std::printf("    post-settle rebuild: gpu drift_active %.0f, image diff %.4f, slope rms %.5f\n", static_cast<double>(gpu.flow_drift_active), diff_i, diff_s);
    JAGE_CHECK(gpu.flow_drift_active == 0.0f && px == pref && sx == srx && sz == srz);
    wa::detach_renderer(*g.r);
    wa::detach_renderer(*ref.r);
}

namespace {
// a slope image's mean energy and its wavenumber (rad/m) over rows y0 to y1
void ripple_measure_rows(const std::vector<double>& sx, const std::vector<double>& sz, std::uint32_t y0, std::uint32_t y1, double metres, double& energy, double& wavenumber) {
    double e = 0, g = 0;
    std::size_t count = 0;
    for (std::uint32_t y = std::max(y0, 1u); y + 1 < std::min(y1, kSide); ++y)
        for (std::uint32_t x = 1; x + 1 < kSide; ++x) {
            const std::size_t i = std::size_t{y} * kSide + x;
            e += sx[i] * sx[i] + sz[i] * sz[i];
            const double ax = sx[i + 1] - sx[i - 1], az = sz[i + 1] - sz[i - 1], bx = sx[i + kSide] - sx[i - kSide], bz = sz[i + kSide] - sz[i - kSide];
            g += (ax * ax + az * az + bx * bx + bz * bz) / (4.0 * metres * metres);
            ++count;
        }
    energy = e / static_cast<double>(count);
    wavenumber = std::sqrt(g / std::max(e, 1e-30));
}

// a river along +x from x0 to x1 at height y, half-width `half`
e::Entity river_span(Rig& g, float x0, float x1, float y, float scale, float strength, float edge, float half = 4) {
    jage::spline::link_spline_components();
    const e::Entity river = g.w.create<Transform, jage::spline::Spline, jage::spline::SplineSweep, wa::Water>();
    jage::spline::Spline& s = *g.w.get<jage::spline::Spline>(river);
    s.points.clear();
    for (const jage::schema::Vec3 p : {jage::schema::Vec3{x0, y, 0}, jage::schema::Vec3{x1, y, 0}}) s.points.push_back(p);
    jage::spline::SplineSweep& sweep = *g.w.get<jage::spline::SplineSweep>(river);
    sweep.profile.clear();
    sweep.profile.push_back(jage::schema::Vec2{-half, 0});
    sweep.profile.push_back(jage::schema::Vec2{half, 0});
    wa::Water& w = *g.w.get<wa::Water>(river);
    w.kind = wa::WaterKind::River;
    w.flow_speed = 0;
    w.ripple_scale = scale;
    w.ripple_strength = strength;
    w.ripple_edge = edge;
    return river;
}

// the pre-pass slopes and the colour image from 5 m over each point, with `place` building the bodies; per point, how many slopes and
// colour bytes differ from the same bodies with the river's band at 0
template <typename Place>
bool band_differs(const jage::schema::Vec3* points, std::size_t n, Place place, std::vector<std::size_t>& differ, std::size_t& count, std::vector<std::size_t>* colour = nullptr) {
    differ.assign(n, 0);
    if (colour != nullptr) colour->assign(n, 0);
    count = 0;
    for (std::size_t at = 0; at < n; ++at) {
        std::vector<double> slopes[2][2];
        std::vector<std::uint8_t> image[2];
        for (int k = 0; k < 2; ++k) {
            Rig g;
            if (!rig(g, true, 5)) return false;
            place(g, k == 0);
            g.w.get<Transform>(g.cam)->position = points[at];
            const bool ok = ::slopes_at(g, rn::WaterSurfaceDetail::Full, slopes[k][0], slopes[k][1], &image[k]);
            jage::spline::release(g.w);
            wa::detach_renderer(*g.r);
            JAGE_CHECK(ok);
            if (!ok) return false;
        }
        count = slopes[0][0].size() * 2;
        for (int c = 0; c < 2; ++c)
            for (std::size_t i = 0; i < slopes[0][c].size() && i < slopes[1][c].size(); ++i) differ[at] += slopes[0][c][i] != slopes[1][c][i] ? 1u : 0u;
        if (colour != nullptr)
            for (std::size_t i = 0; i < image[0].size() && i < image[1].size(); ++i) (*colour)[at] += image[0][i] != image[1][i] ? 1u : 0u;
    }
    return true;
}
}  // namespace

// Acceptance (manual 37, "A body's own ripples"): a river ribbon reaching inside a lake's box blends both sides along the overlapping
// stretch: no hard step, slopes and colour bytes differ inside the band only
JAGE_TEST(flow, a_lake_blends_along_a_river_ribbon_reaching_inside_its_box) {
    // Part A: wavenumber step across the overlapping ribbon's +z bank inside the lake (from 9 m up over (15, 0, 4))
    const double m = metres_per_pixel(9);
    const auto bank_profile = [&](float edge, double& river_k, double& lake_near, double& lake_deep) {
        Rig g;
        if (!rig(g, true, 9)) return false;
        g.w.get<Transform>(g.lake)->position = {50, -1, 0};
        wa::Water& lw = *g.w.get<wa::Water>(g.lake);
        lw.size = {100, 2, 200};
        lw.ripple_scale = 3.0f;
        lw.ripple_strength = 0.5f;
        lw.ripple_edge = edge;
        (void)river_span(g, -40.0f, 30.0f, 0.02f, 1.0f, 1.0f, 0.0f, 4.0f);
        g.w.get<Transform>(g.cam)->position = {15, 9, 4};
        std::vector<double> sx, sz;
        const bool ok = slopes_at(g, rn::WaterSurfaceDetail::Full, sx, sz);
        double e = 0;
        if (ok) {
            ripple_measure_rows(sx, sz, kSide / 2 - 12, kSide / 2 - 1, m, e, river_k);
            ripple_measure_rows(sx, sz, kSide / 2 + 1, kSide / 2 + 12, m, e, lake_near);
            ripple_measure_rows(sx, sz, kSide - 24, kSide - 2, m, e, lake_deep);
        }
        jage::spline::release(g.w);
        wa::detach_renderer(*g.r);
        JAGE_CHECK(ok);
        return ok;
    };
    double hard[3] = {}, band[3] = {};
    if (!bank_profile(0.0f, hard[0], hard[1], hard[2]) || !bank_profile(2.0f, band[0], band[1], band[2])) return;
    const double change = hard[2] - hard[0], step_hard = (hard[1] - hard[0]) / change, step_band = (band[1] - band[0]) / change, deep = (band[2] - band[0]) / change;
    std::printf("    overlapping ribbon +z bank inside lake (river, lake 0.3 m, lake 2.7..3.2 m): hard %.2f, %.2f, %.2f rad/m (step %.2f); band 2 m %.2f, %.2f, %.2f (step %.2f, deep %.2f)\n",
                hard[0], hard[1], hard[2], step_hard, band[0], band[1], band[2], step_band, deep);
    JAGE_CHECK(change > 0 && step_band < 0.25 && deep > 0.75);

    // Part B: lake side and river side band locations (pre-pass slopes and colour bytes) for an overlapping mouth (x -40..30 into x 0..100)
    const jage::schema::Vec3 lake_pts[] = {{15, 5, 5.2f}, {31.2f, 5, 0}, {15, 5, 30}, {60, 5, 0}, {1.2f, 5, 40}};
    const char* lake_names[] = {"lake beside ribbon", "lake past ribbon end", "lake far in z", "lake far in x", "lake quay far from mouth"};
    std::vector<std::size_t> ld, lc;
    std::size_t count = 0;
    if (!band_differs(lake_pts, 5, [](Rig& g, bool on) {
        g.w.get<Transform>(g.lake)->position = {50, -1, 0};
        wa::Water& lw = *g.w.get<wa::Water>(g.lake);
        lw.size = {100, 2, 200}; lw.ripple_scale = 3.0f; lw.ripple_strength = 0.5f; lw.ripple_edge = on ? 2.0f : 0.0f;
        (void)river_span(g, -40.0f, 30.0f, 0.02f, 2.0f, 1.0f, 2.0f, 4.0f);
    }, ld, count, &lc)) return;
    for (std::size_t i = 0; i < ld.size(); ++i) std::printf("    %s: %zu of %zu slopes, %zu colour bytes\n", lake_names[i], ld[i], count, lc[i]);
    JAGE_CHECK(count > 0 && ld[0] > 0 && lc[0] > 0 && ld[1] > 0 && lc[1] > 0 && ld[2] == 0 && lc[2] == 0 && ld[3] == 0 && lc[3] == 0 && ld[4] == 0 && lc[4] == 0);

    const jage::schema::Vec3 river_pts[] = {{15, 5, 3.0f}, {29.0f, 5, 0}, {-25, 5, 3.0f}};
    const char* river_names[] = {"river bank inside lake", "river end inside lake", "river upstream outside lake"};
    std::vector<std::size_t> rd, rc;
    if (!band_differs(river_pts, 3, [](Rig& g, bool on) {
        g.w.get<Transform>(g.lake)->position = {50, -1, 0};
        wa::Water& lw = *g.w.get<wa::Water>(g.lake);
        lw.size = {100, 2, 200}; lw.ripple_scale = 3.0f; lw.ripple_strength = 0.5f; lw.ripple_edge = 2.0f;
        (void)river_span(g, -40.0f, 30.0f, 0.02f, 2.0f, 1.0f, on ? 2.0f : 0.0f, 4.0f);
    }, rd, count, &rc)) return;
    for (std::size_t i = 0; i < rd.size(); ++i) std::printf("    %s: %zu of %zu slopes, %zu colour bytes\n", river_names[i], rd[i], count, rc[i]);
    JAGE_CHECK(count > 0 && rd[0] > 0 && rc[0] > 0 && rd[1] > 0 && rc[1] > 0 && rd[2] == 0 && rc[2] == 0);

    // Part C: a river 10 m under the lake or with the lake's drawn ripples (2.6 is drawn as 3) leaves it as it is
    const jage::schema::Vec3 beside[] = {{15, 5, 5.2f}};
    std::vector<std::size_t> deep_d, same_d;
    const auto left_alone = [&](float height, float scale, float strength, std::vector<std::size_t>& differ) {
        return band_differs(beside, 1, [&](Rig& g, bool on) {
            g.w.get<Transform>(g.lake)->position = {50, -1, 0};
            wa::Water& lw = *g.w.get<wa::Water>(g.lake);
            lw.size = {100, 2, 200}; lw.ripple_scale = 3.0f; lw.ripple_strength = 0.5f; lw.ripple_edge = on ? 2.0f : 0.0f;
            (void)river_span(g, -40.0f, 30.0f, height, scale, strength, 0.0f, 4.0f);
        }, differ, count);
    };
    if (!left_alone(-10.0f, 1.0f, 1.0f, deep_d) || !left_alone(0.02f, 2.6f, 0.5f, same_d)) return;
    std::printf("    a river 10 m under the lake %zu, one with its ripples %zu of %zu slopes\n", deep_d[0], same_d[0], count);
    JAGE_CHECK(deep_d[0] == 0 && same_d[0] == 0);
}

// Acceptance (manual 37, "A body's own ripples"): a 45-degree rotated, non-uniformly scaled lake with a river reaching inside its box
// blends beside the river inside the lake and keeps its own ripples far from the river
JAGE_TEST(flow, a_rotated_scaled_lake_blends_along_an_overlapping_river) {
    constexpr float kAngle = 0.7853981633974483f;
    const float half = kAngle * 0.5f, c = std::cos(kAngle), s = std::sin(kAngle);
    const jage::schema::Quat rot{0, std::sin(half), 0, std::cos(half)};
    const auto world_pt = [&](float lx, float lz) -> jage::schema::Vec3 { return {lx * c + lz * s, 5.0f, -lx * s + lz * c}; };
    const jage::schema::Vec3 pts[] = {world_pt(-15.0f, 5.5f), world_pt(-15.0f, 35.0f)};
    std::vector<std::size_t> differ;
    std::size_t count = 0;
    if (!band_differs(pts, 2, [&](Rig& g, bool on) {
        g.w.get<Transform>(g.lake)->position = {0, -1, 0};
        g.w.get<Transform>(g.lake)->rotation = rot;
        g.w.get<Transform>(g.lake)->scale = {10, 1, 4};
        wa::Water& lw = *g.w.get<wa::Water>(g.lake);
        lw.size = {10, 2, 25}; lw.ripple_scale = 3.0f; lw.ripple_strength = 0.5f; lw.ripple_edge = on ? 1.5f : 0.0f;
        const e::Entity rv = river_span(g, -80.0f, 0.0f, 0.02f, 1.0f, 1.0f, 0.0f, 4.0f);
        g.w.get<Transform>(rv)->rotation = rot;
    }, differ, count)) return;
    std::printf("    rotated 45 deg 10x4 lake with overlapping river: beside ribbon %zu, far from ribbon %zu of %zu\n", differ[0], differ[1], count);
    JAGE_CHECK(count > 0 && differ[0] > 0 && differ[1] == 0);
}

// Bug: water raised a little every frame made the lake's distance map to the river inside it anew in each of them. The map is made again
// only when another part of a ribbon is seen at the lake's surface, and the picture is a new renderer's
JAGE_TEST(flow, a_raised_lake_keeps_its_map_of_the_river_inside_it) {
    Rig g;
    if (!rig(g, true, 9)) return;
    g.w.get<Transform>(g.lake)->position = {50, -1, 0};
    wa::Water& lw = *g.w.get<wa::Water>(g.lake);
    lw.size = {100, 2, 200};
    lw.ripple_scale = 3.0f;
    lw.ripple_strength = 0.5f;
    lw.ripple_edge = 2.0f;
    const e::Entity river = river_span(g, -40.0f, 30.0f, 0.02f, 1.0f, 1.0f, 0.0f, 4.0f);
    g.w.get<Transform>(g.cam)->position = {15, 9, 4};
    std::vector<double> sx, sz, new_x, new_z;
    const auto maps = [&] { JAGE_CHECK(slopes_at(g, rn::WaterSurfaceDetail::Full, sx, sz)); return wa::render_stats(*g.r).ripple_maps; };
    const std::uint32_t first = maps();
    std::uint32_t tide = 0, lake_alone = 0;
    for (int k = 1; k <= 5; ++k) {
        g.w.get<Transform>(g.lake)->position.y = -1 + 0.013f * static_cast<float>(k);
        g.w.get<Transform>(river)->position.y = 0.013f * static_cast<float>(k);
        tide = maps();
    }
    g.w.get<Transform>(river)->position.y = 0;
    lake_alone = maps();
    wa::detach_renderer(*g.r);
    wa::attach_renderer(*g.r);
    JAGE_CHECK(slopes_at(g, rn::WaterSurfaceDetail::Full, new_x, new_z) && sx == new_x && sz == new_z);
    g.w.get<Transform>(g.lake)->position.y = 0.5f;
    const std::uint32_t flooded = maps();
    g.w.get<Transform>(g.lake)->position.y = -1;
    const std::uint32_t back = maps();
    std::printf("    maps made: %u at first, %u after five steps of a tide, %u with the lake alone 0.065 m up; anew %u with the river under it, %u back\n", first, tide, lake_alone, flooded, back);
    JAGE_CHECK(first == 1 && tide == 1 && lake_alone == 1 && flooded == 1 && back == 2 && !sx.empty());
    jage::spline::release(g.w);
    wa::detach_renderer(*g.r);
}

// Acceptance (manual 37, "A body's own ripples"): every texel of the map holds the distance to the ribbon's outline, below 0 on the
// ribbon, as one that measures every edge of it: a winding river in a lake of 600 by 300 m, a band of 140 m and one of 15 m
JAGE_TEST(flow, a_lakes_river_map_holds_the_distance_to_the_ribbon) {
    jage::spline::link_spline_components();
    e::World w;
    const e::Entity lake = w.create<Transform, wa::Water>(), river = w.create<Transform, jage::spline::Spline, jage::spline::SplineSweep, wa::Water>();
    w.get<Transform>(lake)->position = {0, -1, 0};
    wa::Water& lw = *w.get<wa::Water>(lake);
    lw.size = {600, 2, 300};
    lw.ripple_scale = 3;
    wa::Water& rw = *w.get<wa::Water>(river);
    rw.kind = wa::WaterKind::River;
    for (int i = 0; i <= 24; ++i) {
        const float x = -360 + 30 * static_cast<float>(i);
        w.get<jage::spline::Spline>(river)->points.push_back({x, 0, 70 * std::sin(x * 0.02f) + 0.1f * x});
    }
    jage::spline::SplineSweep& sweep = *w.get<jage::spline::SplineSweep>(river);
    sweep.profile.clear();
    sweep.profile.push_back(jage::schema::Vec2{-6, 0});
    sweep.profile.push_back(jage::schema::Vec2{6, 0});
    const std::shared_ptr<const jage::spline::SweepMesh> m = jage::spline::sweep_of(w, river);
    JAGE_CHECK(m != nullptr && m->ring_stride == 2 && m->ring_count > 400);
    if (m == nullptr || m->ring_stride != 2) return;
    struct Line { double ax, az, bx, bz; };
    const auto line = [&](std::size_t a, std::size_t b) {
        const auto &p = m->positions[a], &q = m->positions[b];
        return Line{static_cast<double>(p.x), static_cast<double>(p.z), static_cast<double>(q.x), static_cast<double>(q.z)};
    };
    std::vector<Line> outline{line(0, 1), line(std::size_t{m->ring_count - 1} * 2, std::size_t{m->ring_count - 1} * 2 + 1)};
    for (std::size_t r = 0; r + 1 < m->ring_count; ++r) for (std::size_t k = 0; k < 2; ++k) outline.push_back(line(2 * r + k, 2 * r + 2 + k));
    const auto half = [](std::uint16_t h) {
        const int exponent = (h >> 10) & 31, mantissa = h & 1023;
        const double v = exponent == 0 ? std::ldexp(mantissa, -24) : std::ldexp(mantissa | 1024, exponent - 25);
        return (h & 0x8000) != 0 ? -v : v;
    };
    for (const float edge : {140.0f, 15.0f}) {
        const wa::detail::Neighbours all = wa::detail::read_neighbours(w);
        const auto own = std::ranges::find(all.bodies, lake, &wa::detail::Neighbours::Body::entity);
        JAGE_CHECK(own != all.bodies.end());
        if (own == all.bodies.end()) return;
        std::uint64_t shape = 0;
        wa::detail::RippleMap map, again;
        JAGE_CHECK(wa::detail::ripple_map(w, all.bodies, *own, edge, shape, map) == wa::detail::RippleMapState::Made && wa::detail::ripple_map(w, all.bodies, *own, edge, shape, again) == wa::detail::RippleMapState::Same);
        constexpr std::uint32_t kMap = wa::detail::kRippleMapSize;
        const auto part = [](float packed, double& lo, double& hi) { const auto q = static_cast<std::uint32_t>(packed); lo = (q >> 12) / 4095.0; hi = (q & 4095u) / 4095.0; };
        double x0 = 0, x1 = 0, z0 = 0, z1 = 0, worst = 0, off = 0;
        part(map.range.x, x0, x1);
        part(map.range.y, z0, z1);
        std::size_t sides = 0, on = 0;
        for (std::uint32_t j = 0; j < kMap; j += 3)
            for (std::uint32_t i = 0; i < kMap; i += 3) {
                const double x = (x0 + (x1 - x0) * i / (kMap - 1.0) - 0.5) * 600, z = (z0 + (z1 - z0) * j / (kMap - 1.0) - 0.5) * 300;
                double least = 1.5 * static_cast<double>(edge);
                int crossed = 0;
                for (std::size_t k = 0; k < outline.size(); ++k) {
                    const Line& l = outline[k];
                    const double dx = l.bx - l.ax, dz = l.bz - l.az, t = std::clamp(((x - l.ax) * dx + (z - l.az) * dz) / std::max(dx * dx + dz * dz, 1e-12), 0.0, 1.0);
                    least = std::min(least, std::hypot(x - l.ax - dx * t, z - l.az - dz * t));
                    if ((l.az <= z) != (l.bz <= z) && x < l.ax + dx * (z - l.az) / dz) ++crossed;
                }
                const double got = half(map.texels[std::size_t{j} * kMap + i]) * 1.5 * static_cast<double>(edge);
                worst = std::max(worst, std::fabs(std::fabs(got) - least));
                off = std::max(off, (got < 0) != (crossed % 2 == 1) ? least : 0.0);
                on += got < 0 ? 1u : 0u;
                ++sides;
            }
        std::printf("    band %.0f m: %zu texels read, %zu on the ribbon, the distance at most %.4f m off, the bank at most %.4f m\n", static_cast<double>(edge), sides, on, worst, off);
        // a half float keeps 1/2048 of the 1.5 bands
        JAGE_CHECK(on > 100 && worst < 1.5 * static_cast<double>(edge) / 2048 + 0.01 && off < 0.01);
    }
    jage::spline::release(w);
}

// Bug: a river with a baked sheet is drawn by it, and the lake's map kept the wider ribbon of its sweep: a river 12 m wide by its sweep and
// 6 m wide by its bake, through a lake of 120 by 120 m
JAGE_TEST(flow, a_lakes_river_map_lies_around_the_baked_sheet) {
    jage::spline::link_spline_components();
    e::World w;
    const e::Entity lake = w.create<Transform, wa::Water>(), river = w.create<Transform, jage::spline::Spline, jage::spline::SplineSweep, wa::Water>();
    w.get<Transform>(lake)->position = {0, -1, 0};
    w.get<wa::Water>(lake)->size = {120, 2, 120};
    w.get<wa::Water>(lake)->ripple_scale = 3;
    w.get<wa::Water>(river)->kind = wa::WaterKind::River;
    for (int i = 0; i <= 8; ++i) w.get<jage::spline::Spline>(river)->points.push_back({-80 + 20 * static_cast<float>(i), 0, 0});
    jage::spline::SplineSweep& sweep = *w.get<jage::spline::SplineSweep>(river);
    sweep.profile.clear();
    sweep.profile.push_back(jage::schema::Vec2{-6, 0});
    sweep.profile.push_back(jage::schema::Vec2{6, 0});
    constexpr float kEdge = 10;
    std::uint64_t shape = 0, before = 0;
    // the map's distance to the bank in metres at a place of the lake, below 0 on the river
    const auto metres = [&](const wa::detail::RippleMap& map, double x, double z) {
        const auto place = [](float packed, double at) {
            const auto q = static_cast<std::uint32_t>(packed);
            const double lo = (q >> 12) / 4095.0, hi = (q & 4095u) / 4095.0;
            return static_cast<std::size_t>(std::lround((at / 120 + 0.5 - lo) / (hi - lo) * (wa::detail::kRippleMapSize - 1.0)));
        };
        const std::uint16_t h = map.texels[place(map.range.y, z) * wa::detail::kRippleMapSize + place(map.range.x, x)];
        const int exponent = (h >> 10) & 31, mantissa = h & 1023;
        const double v = exponent == 0 ? std::ldexp(mantissa, -24) : std::ldexp(mantissa | 1024, exponent - 25);
        return ((h & 0x8000) != 0 ? -v : v) * 1.5 * static_cast<double>(kEdge);
    };
    for (const bool baked : {false, true}) {
        if (baked) {
            std::vector<wa::RiverSection> sections;
            for (float x = -80; x <= 80; x += 0.5f) sections.push_back({{x, 0, -3}, {x, 0, 3}});
            wa::RiverInput input;
            input.cell = 0.5f;
            input.infer_drops = false;
            input.fit_sheet = true;
            wa::RiverCurrent made;
            std::string error;
            JAGE_CHECK(wa::river_current(sections, input, made, error) && wa::set_flow_field(w, river, std::move(made.field)));
        }
        const wa::detail::Neighbours all = wa::detail::read_neighbours(w);
        const auto own = std::ranges::find(all.bodies, lake, &wa::detail::Neighbours::Body::entity);
        JAGE_CHECK(own != all.bodies.end());
        if (own == all.bodies.end()) return;
        const std::uint64_t key = all.beside_key(*own);
        JAGE_CHECK(key != before);
        before = key;
        wa::detail::RippleMap map;
        const wa::detail::RippleMapState state = wa::detail::ripple_map(w, all.bodies, *own, kEdge, shape, map);
        JAGE_CHECK(state == wa::detail::RippleMapState::Made);
        if (state != wa::detail::RippleMapState::Made) return;
        const double half = baked ? 3 : 6, off[] = {metres(map, 5, 1) - (1 - half), metres(map, 5, 4.5) - (4.5 - half), metres(map, 5, -4.5) - (4.5 - half), metres(map, -31, 9) - (9 - half)};
        double worst = 0;
        for (const double o : off) worst = std::max(worst, std::fabs(o));
        std::printf("    %s: the banks stand %.0f m from the middle, the map at most %.3f m off\n", baked ? "baked" : "swept", half, worst);
        JAGE_CHECK(worst < 0.3);  // a texel is at most 0.47 m, read at its middle
    }
    jage::spline::release(w);
}

// Acceptance (manual 37, "A body's own ripples"): a lake's sides are asked once, not in every frame and view; a body that changes has
// its own and its neighbours' asked again, no other lake's, and the picture is the one of a renderer that asks for the first time
JAGE_TEST(flow, a_lakes_sides_are_asked_again_only_when_a_body_near_it_changes) {
    Rig g;
    if (!rig(g, true, 5)) return;
    const auto lake = [&](e::Entity body, float x, float side, float scale) {
        g.w.get<Transform>(body)->position = {x, -1, 0};
        wa::Water& w = *g.w.get<wa::Water>(body);
        w.size = {side, 2, side};
        w.ripple_scale = scale;
        w.ripple_strength = 0.5f;
    };
    const e::Entity basin = g.w.create<Transform, wa::Water>(), distant = g.w.create<Transform, wa::Water>();
    lake(g.lake, -50, 100, 3);
    lake(basin, 50, 100, 2);
    lake(distant, 400, 40, 3);
    std::vector<double> sx, sz;
    const auto asked = [&]() -> std::uint64_t {
        const std::uint64_t before = wa::render_stats(*g.r).ripple_probes;
        JAGE_CHECK(slopes_at(g, rn::WaterSurfaceDetail::Full, sx, sz));  // two frames
        return wa::render_stats(*g.r).ripple_probes - before;
    };
    // the far lake meets nothing: 21 points on each of its four sides; 51 on each of the others'
    constexpr std::uint64_t kFar = 4 * 21, kNear = 4 * 51;
    const std::uint64_t first = asked(), again = asked();
    const e::Entity second = g.w.create<Transform, rn::Camera>();
    g.w.get<Transform>(second)->position = {50, 5, 0};
    g.w.get<Transform>(second)->rotation = {-0.70710678f, 0, 0, 0.70710678f};
    g.w.get<rn::Camera>(second)->target_texture.id = g.r->create_render_texture("second-view", 64, 64);
    const std::uint64_t two_views = asked();
    g.w.get<wa::Water>(basin)->deep_color.g = 0.2f;
    const std::uint64_t colour = asked();
    g.w.get<Transform>(distant)->position.z = 3;
    const std::uint64_t far_moved = asked();
    g.w.get<Transform>(g.lake)->position.x = -50.25f;
    const std::uint64_t lake_moved = asked();
    g.w.get<Transform>(g.lake)->position.x = -300;
    const std::uint64_t lake_left = asked();
    g.w.get<Transform>(g.lake)->position.x = -50;
    const std::uint64_t lake_back = asked();
    const std::vector<double> kept_x = sx, kept_z = sz;
    wa::detach_renderer(*g.r);
    wa::attach_renderer(*g.r);
    const std::uint64_t anew = asked();
    JAGE_CHECK(!sx.empty() && sx == kept_x && sz == kept_z);
    g.w.destroy(g.lake);
    const std::uint64_t lake_gone = asked();
    // a river ends at its end sections: a change far from every lake asks nothing, one that lays it through the far lake asks that lake alone
    jage::spline::link_spline_components();
    const e::Entity river = g.w.create<Transform, wa::Water, jage::spline::Spline, jage::spline::SplineSweep>();
    g.w.get<Transform>(river)->position = {0, 0, 5000};
    g.w.get<wa::Water>(river)->kind = wa::WaterKind::River;
    for (const float z : {0.0f, 40.0f}) g.w.get<jage::spline::Spline>(river)->points.push_back({1000, 0, z});
    (void)asked();
    const std::uint64_t river_rests = asked();
    g.w.get<jage::spline::Spline>(river)->points[1] = {1000, 0, 60};
    const std::uint64_t river_changed = asked();
    g.w.get<jage::spline::Spline>(river)->points[0] = {400, 0, -5040};
    g.w.get<jage::spline::Spline>(river)->points[1] = {400, 0, -4960};
    const std::uint64_t river_met = asked();
    std::printf("    points asked beside three lakes: first %llu, again %llu, two views %llu, a colour %llu, the far lake moved %llu, one of the pair moved %llu, left %llu, back %llu, a new renderer %llu, gone %llu; a river at rest %llu, changed %llu, through the far lake %llu\n",
                static_cast<unsigned long long>(first), static_cast<unsigned long long>(again), static_cast<unsigned long long>(two_views), static_cast<unsigned long long>(colour), static_cast<unsigned long long>(far_moved),
                static_cast<unsigned long long>(lake_moved), static_cast<unsigned long long>(lake_left), static_cast<unsigned long long>(lake_back), static_cast<unsigned long long>(anew), static_cast<unsigned long long>(lake_gone),
                static_cast<unsigned long long>(river_rests), static_cast<unsigned long long>(river_changed), static_cast<unsigned long long>(river_met));
    JAGE_CHECK(first == 2 * kNear + kFar && anew == first);
    JAGE_CHECK(again == 0 && two_views == 0 && colour == 0 && river_rests == 0);
    JAGE_CHECK(far_moved == kFar && lake_moved == 2 * kNear && lake_left == 2 * kNear && lake_back == 2 * kNear);
    JAGE_CHECK(lake_gone == kNear && river_changed == 0 && river_met == kFar);
    jage::spline::release(g.w);
    wa::detach_renderer(*g.r);
}

// Acceptance (manual 37, "A body's own ripples"): a river with its own ripples ends in a lake with the world's without a step: from 9 m
// up, the wavenumber of the river's last 12 columns against the lake's first, as a share of the change from the river's own
JAGE_TEST(flow, a_river_with_its_own_ripples_meets_a_lake_without_a_step) {
    const double m = metres_per_pixel(9);
    const auto profile = [&](float edge, double& lake, double& last, double& deep) {
        Rig g;
        if (!rig(g, true, 9)) return false;
        g.w.get<Transform>(g.lake)->position = {50, -1, 0};
        g.w.get<wa::Water>(g.lake)->size = {100, 2, 200};
        (void)river_to_x0(g, 3.0f, 0.5f, edge);
        std::vector<double> sx, sz;
        const bool ok = slopes_at(g, rn::WaterSurfaceDetail::Full, sx, sz);
        double e = 0;
        if (ok) {
            ripple_measure(sx, sz, kSide / 2 + 1, kSide / 2 + 12, m, e, lake);
            ripple_measure(sx, sz, kSide / 2 - 12, kSide / 2 - 1, m, e, last);
            ripple_measure(sx, sz, 2, 24, m, e, deep);
        }
        jage::spline::release(g.w);
        wa::detach_renderer(*g.r);
        JAGE_CHECK(ok);
        return ok;
    };
    double hard[3] = {}, band[3] = {};
    if (!profile(0.0f, hard[0], hard[1], hard[2]) || !profile(2.0f, band[0], band[1], band[2])) return;
    const double change = hard[2] - hard[0], step_hard = (hard[1] - hard[0]) / change, step_band = (band[1] - band[0]) / change, deep = (band[2] - band[0]) / change;
    std::printf("    the lake's first 0.3 m, the river's last 0.3 m and 2.7 to 3.2 m up the river: a hard line %.2f, %.2f, %.2f rad/m (a step of %.2f of the change); "
                "a band of 2 m %.2f, %.2f, %.2f (a step of %.2f, %.2f of the change 2.7 m up)\n", hard[0], hard[1], hard[2], step_hard, band[0], band[1], band[2], step_band, deep);
    JAGE_CHECK(change > 0 && step_band < 0.25 && deep > 0.75);
}

// Acceptance (manual 37, "A body's own ripples"): a river meets the basin's side over its 8 m: the band lies at the mouth, and 40 m
// along that side, 3 m inside it, the quay stretch keeps the basin's own ripples, the bits of a basin without a band
JAGE_TEST(flow, a_quay_stretch_beside_the_mouth_keeps_the_basins_own_ripples) {
    std::size_t differ[2] = {}, count[2] = {};
    const float along[2] = {0.0f, 40.0f};
    for (int at = 0; at < 2; ++at) {
        std::vector<double> slopes[2][2];
        for (int k = 0; k < 2; ++k) {
            Rig g;
            if (!rig(g, true, 5)) return;
            g.w.get<Transform>(g.lake)->position = {50, -1, 0};
            wa::Water& b = *g.w.get<wa::Water>(g.lake);
            b.size = {100, 2, 200};
            b.ripple_scale = 3;
            b.ripple_strength = 0.5f;
            b.ripple_edge = k == 0 ? 15.0f : 0.0f;
            (void)river_to_x0(g, 1.0f, 1.0f, 15.0f);
            g.w.get<Transform>(g.cam)->position = {3, 5, along[at]};
            JAGE_CHECK(slopes_at(g, rn::WaterSurfaceDetail::Full, slopes[k][0], slopes[k][1]));
            jage::spline::release(g.w);
            wa::detach_renderer(*g.r);
        }
        for (int c = 0; c < 2; ++c)
            for (std::size_t i = 0; i < slopes[0][c].size() && i < slopes[1][c].size(); ++i) { differ[at] += slopes[0][c][i] != slopes[1][c][i] ? 1u : 0u; ++count[at]; }
    }
    std::printf("    3 m inside the basin's side, against a basin without a band: at the mouth %zu of %zu slopes differ, 40 m along it %zu of %zu\n", differ[0], count[0], differ[1], count[1]);
    JAGE_CHECK(count[0] > 0 && count[1] > 0 && differ[0] > count[0] / 2 && differ[1] == 0);
}

// Acceptance (manual 37, "A body's own ripples"): a river from one lake into another blends at both ends and keeps its own ripples
// along its length: each bank carries two stretches, not one from end to end
JAGE_TEST(flow, a_river_between_two_lakes_keeps_its_own_ripples_mid_length) {
    const jage::schema::Vec3 points[] = {{-20, 5, 1}, {-1, 5, 0}};
    std::vector<std::size_t> differ;
    std::size_t count = 0;
    if (!band_differs(points, 2, [](Rig& g, bool band) {
        g.w.get<Transform>(g.lake)->position = {50, -1, 0};
        g.w.get<wa::Water>(g.lake)->size = {100, 2, 200};
        const e::Entity upstream = g.w.create<Transform, wa::Water>();
        g.w.get<Transform>(upstream)->position = {-90, -1, 0};
        g.w.get<wa::Water>(upstream)->size = {100, 2, 200};
        (void)river_to_x0(g, 3.0f, 0.5f, band ? 15.0f : 0.0f);
    }, differ, count)) return;
    std::printf("    a river from x -40 to 0 between two lakes, against no band: mid-length 3 m from a bank %zu of %zu slopes differ, 1 m from its end %zu\n", differ[0], count, differ[1]);
    JAGE_CHECK(count > 0 && differ[0] == 0 && differ[1] > count / 2);
}

// Acceptance (manual 37, "A body's own ripples"): a 20 m river's band lies by a lake beside one bank (x -30 to -20), not 15 m downstream
// of it or by the other bank, and on the half of its end a lake meets (z 0 to 10), not 6 m beyond it (distances to the views' centres)
JAGE_TEST(flow, a_rivers_bank_and_end_carry_the_band_only_where_a_lake_meets_them) {
    const jage::schema::Vec3 points[] = {{-25, 5, 8}, {-25, 5, -8}, {-10, 5, 8}, {-1, 5, 0}};
    const char* names[] = {"by the met bank", "by the other bank", "15 m downstream by the met bank", "at the met end"};
    std::vector<std::size_t> differ;
    std::size_t count = 0;
    if (!band_differs(points, 4, [](Rig& g, bool band) {
        g.w.get<Transform>(g.lake)->position = {50, -1, 50};
        g.w.get<wa::Water>(g.lake)->size = {100, 2, 100};
        const e::Entity beside = g.w.create<Transform, wa::Water>();
        g.w.get<Transform>(beside)->position = {-25, -1, 25};
        g.w.get<wa::Water>(beside)->size = {10, 2, 30};
        (void)river_to_x0(g, 3.0f, 0.5f, band ? 2.0f : 0.0f, 10.0f);
    }, differ, count)) return;
    for (std::size_t i = 0; i < differ.size(); ++i) std::printf("    %s: %zu of %zu slopes differ from no band\n", names[i], differ[i], count);
    JAGE_CHECK(count > 0 && differ[0] > 0 && differ[1] == 0 && differ[2] == 0 && differ[3] > 0);
}

// Acceptance (manual 37, "A body's own ripples"): two lakes beside one bank of a 20 m river whose ends meet nothing give that bank two
// stretches: the band lies by each lake, in the pre-pass and the colour pass, and not on the bank between them
JAGE_TEST(flow, two_lakes_beside_one_bank_give_it_two_stretches) {
    const jage::schema::Vec3 points[] = {{-33, 5, 8}, {-11, 5, 8}, {-22, 5, 8}};
    const char* names[] = {"by the upstream lake", "by the downstream lake", "between them"};
    std::vector<std::size_t> differ, colour;
    std::size_t count = 0;
    if (!band_differs(points, 3, [](Rig& g, bool band) {
        g.w.get<Transform>(g.lake)->position = {500, -1, 500};
        g.w.get<wa::Water>(g.lake)->size = {100, 2, 100};
        for (const float x : {-33.0f, -11.0f}) {
            const e::Entity beside = g.w.create<Transform, wa::Water>();
            g.w.get<Transform>(beside)->position = {x, -1, 25};
            g.w.get<wa::Water>(beside)->size = {6, 2, 30};
        }
        (void)river_to_x0(g, 3.0f, 0.5f, band ? 2.0f : 0.0f, 10.0f);
    }, differ, count, &colour)) return;
    for (std::size_t i = 0; i < differ.size(); ++i) std::printf("    %s: %zu of %zu slopes and %zu colour bytes differ from no band\n", names[i], differ[i], count, colour[i]);
    JAGE_CHECK(count > 0 && differ[0] > 0 && differ[1] > 0 && differ[2] == 0 && colour[0] > 0 && colour[1] > 0 && colour[2] == 0);
}

// Acceptance (manual 37, "A body's own ripples"): neighbour comparison and probe gating use the drawn (rounded and clamped) ripple scale and strength
JAGE_TEST(flow, drawn_ripple_scale_and_strength_control_side_flagging) {
    const jage::schema::Vec3 pt[] = {{3, 5, 0}};
    std::vector<std::size_t> differ_scale, differ_strength, differ_pos;
    std::size_t count = 0;
    // 2.6 beside 3.0: both draw scale 3, so no band
    if (!band_differs(pt, 1, [](Rig& g, bool band) {
        g.w.get<Transform>(g.lake)->position = {-50, -1, 0};
        wa::Water& nb = *g.w.get<wa::Water>(g.lake);
        nb.size = {100, 2, 200}; nb.ripple_scale = 2.6f; nb.ripple_strength = 0.5f;
        const e::Entity b = g.w.create<Transform, wa::Water>();
        g.w.get<Transform>(b)->position = {50, -1, 0};
        wa::Water& bw = *g.w.get<wa::Water>(b);
        bw.size = {100, 2, 200}; bw.ripple_scale = 3.0f; bw.ripple_strength = 0.5f; bw.ripple_edge = band ? 15.0f : 0.0f;
    }, differ_scale, count)) return;
    // 2.6 / 5.0 beside 3.0 / 4.0: both draw scale 3 and clamped strength 4.0, so no band
    if (!band_differs(pt, 1, [](Rig& g, bool band) {
        g.w.get<Transform>(g.lake)->position = {-50, -1, 0};
        wa::Water& nb = *g.w.get<wa::Water>(g.lake);
        nb.size = {100, 2, 200}; nb.ripple_scale = 2.6f; nb.ripple_strength = 5.0f;
        const e::Entity b = g.w.create<Transform, wa::Water>();
        g.w.get<Transform>(b)->position = {50, -1, 0};
        wa::Water& bw = *g.w.get<wa::Water>(b);
        bw.size = {100, 2, 200}; bw.ripple_scale = 3.0f; bw.ripple_strength = 4.0f; bw.ripple_edge = band ? 15.0f : 0.0f;
    }, differ_strength, count)) return;
    // positive control: 2.0 beside 3.0 (different drawn scales) flags a band
    if (!band_differs(pt, 1, [](Rig& g, bool band) {
        g.w.get<Transform>(g.lake)->position = {-50, -1, 0};
        wa::Water& nb = *g.w.get<wa::Water>(g.lake);
        nb.size = {100, 2, 200}; nb.ripple_scale = 2.0f; nb.ripple_strength = 0.5f;
        const e::Entity b = g.w.create<Transform, wa::Water>();
        g.w.get<Transform>(b)->position = {50, -1, 0};
        wa::Water& bw = *g.w.get<wa::Water>(b);
        bw.size = {100, 2, 200}; bw.ripple_scale = 3.0f; bw.ripple_strength = 0.5f; bw.ripple_edge = band ? 15.0f : 0.0f;
    }, differ_pos, count)) return;
    // a lake with scale 1.2 (draws 1) and strength 1 runs 0 probes even beside a body with scale 3
    Rig g;
    if (!rig(g, true, 5)) return;
    g.w.get<Transform>(g.lake)->position = {-50, -1, 0};
    wa::Water& nb = *g.w.get<wa::Water>(g.lake);
    nb.size = {100, 2, 100}; nb.ripple_scale = 3.0f; nb.ripple_edge = 0.0f;
    const e::Entity near_one = g.w.create<Transform, wa::Water>();
    g.w.get<Transform>(near_one)->position = {50, -1, 0};
    wa::Water& nw = *g.w.get<wa::Water>(near_one);
    nw.size = {100, 2, 100}; nw.ripple_scale = 1.2f; nw.ripple_strength = 1.0f; nw.ripple_edge = 15.0f;
    g.w.get<Transform>(g.cam)->position = {3, 5, 0};
    rn::RenderSettings s = settings(5.0);
    s.water_surface_detail = rn::WaterSurfaceDetail::Full;
    wa::set_surface_time(g.w, 40.0);
    std::vector<std::uint8_t> px;
    std::string error;
    JAGE_CHECK(g.r->render_to_image(g.w, s, px, error));
    const std::uint64_t near_one_probes = wa::render_stats(*g.r).ripple_probes;
    wa::detach_renderer(*g.r);
    std::printf("    drawn scale/strength: 2.6 vs 3.0 differ %zu, 2.6/5.0 vs 3.0/4.0 differ %zu, 2.0 vs 3.0 differ %zu of %zu, scale 1.2 probes %llu\n",
                differ_scale[0], differ_strength[0], differ_pos[0], count, static_cast<unsigned long long>(near_one_probes));
    JAGE_CHECK(count > 0 && differ_scale[0] == 0 && differ_strength[0] == 0 && differ_pos[0] > count / 2 && near_one_probes == 0);
}

// Acceptance (manual 37, "A body's own ripples"): ripple probes are bounded in height, so a lower lake 10 m under a lake side or river bank does not flag a band
JAGE_TEST(flow, a_lower_lake_under_a_side_does_not_flag_a_band) {
    const jage::schema::Vec3 lake_pt[] = {{3, 5, 0}};
    const jage::schema::Vec3 river_pt[] = {{-20, 5, 8}};
    std::vector<std::size_t> lake_lower, river_lower, lake_same;
    std::size_t count = 0;
    if (!band_differs(lake_pt, 1, [](Rig& g, bool band) {
        g.w.get<Transform>(g.lake)->position = {-50, -11, 0};
        g.w.get<wa::Water>(g.lake)->size = {100, 2, 200};
        const e::Entity b = g.w.create<Transform, wa::Water>();
        g.w.get<Transform>(b)->position = {50, -1, 0};
        wa::Water& bw = *g.w.get<wa::Water>(b);
        bw.size = {100, 2, 200}; bw.ripple_scale = 3.0f; bw.ripple_strength = 0.5f; bw.ripple_edge = band ? 15.0f : 0.0f;
    }, lake_lower, count)) return;
    if (!band_differs(river_pt, 1, [](Rig& g, bool band) {
        g.w.get<Transform>(g.lake)->position = {-20, -11, 25};
        g.w.get<wa::Water>(g.lake)->size = {40, 2, 30};
        (void)river_to_x0(g, 3.0f, 0.5f, band ? 2.0f : 0.0f, 10.0f);
    }, river_lower, count)) return;
    if (!band_differs(lake_pt, 1, [](Rig& g, bool band) {
        g.w.get<Transform>(g.lake)->position = {-50, -1.3f, 0};
        g.w.get<wa::Water>(g.lake)->size = {100, 2, 200};
        const e::Entity b = g.w.create<Transform, wa::Water>();
        g.w.get<Transform>(b)->position = {50, -1, 0};
        wa::Water& bw = *g.w.get<wa::Water>(b);
        bw.size = {100, 2, 200}; bw.ripple_scale = 3.0f; bw.ripple_strength = 0.5f; bw.ripple_edge = band ? 15.0f : 0.0f;
    }, lake_same, count)) return;
    std::printf("    height bound: lake over -10 m differ %zu, river bank over -10 m differ %zu, lake beside -0.3 m differ %zu of %zu\n",
                lake_lower[0], river_lower[0], lake_same[0], count);
    JAGE_CHECK(count > 0 && lake_lower[0] == 0 && river_lower[0] == 0 && lake_same[0] > count / 2);
}

// Acceptance (manual 37, "A body's own ripples"): a non-uniformly scaled lake probes 0.5 m (not 0.5 box units) outside both its x and z sides
JAGE_TEST(flow, a_scaled_basin_probes_half_a_metre_outside_its_sides) {
    const jage::schema::Vec3 gap_pts[] = {{3, 5, 0}, {50, 5, -47}};
    const jage::schema::Vec3 mouth_pts[] = {{3, 5, 0}, {3, 5, 40}, {97, 5, 0}};
    std::vector<std::size_t> across_quay, at_mouth;
    std::size_t count = 0;
    // non-uniform scale {10, 1, 4} on a 10 x 25 box = 100 x 100 m basin; 0.5 box units would reach 5 m across the -x quay and 2 m across -z
    if (!band_differs(gap_pts, 2, [](Rig& g, bool band) {
        g.w.get<Transform>(g.lake)->position = {-52, -1, 0};
        g.w.get<wa::Water>(g.lake)->size = {100, 2, 200};
        const e::Entity south = g.w.create<Transform, wa::Water>();
        g.w.get<Transform>(south)->position = {50, -1, -101.5f};
        g.w.get<wa::Water>(south)->size = {100, 2, 100};
        const e::Entity b = g.w.create<Transform, wa::Water>();
        g.w.get<Transform>(b)->position = {50, -1, 0};
        g.w.get<Transform>(b)->scale = {10, 1, 4};
        wa::Water& bw = *g.w.get<wa::Water>(b);
        bw.size = {10, 2, 25}; bw.ripple_scale = 3.0f; bw.ripple_strength = 0.5f; bw.ripple_edge = band ? 1.5f : 0.0f;
    }, across_quay, count)) return;
    if (!band_differs(mouth_pts, 3, [](Rig& g, bool band) {
        g.w.get<Transform>(g.lake)->position = {-50, -1, 0};
        g.w.get<wa::Water>(g.lake)->size = {100, 2, 20};
        const e::Entity b = g.w.create<Transform, wa::Water>();
        g.w.get<Transform>(b)->position = {50, -1, 0};
        g.w.get<Transform>(b)->scale = {10, 1, 4};
        wa::Water& bw = *g.w.get<wa::Water>(b);
        bw.size = {10, 2, 25}; bw.ripple_scale = 3.0f; bw.ripple_strength = 0.5f; bw.ripple_edge = band ? 1.5f : 0.0f;
    }, at_mouth, count)) return;
    std::printf("    scaled 10x4 basin: across -x quay %zu, across -z quay %zu, met mouth %zu, quay beside mouth %zu, far side %zu of %zu\n",
                across_quay[0], across_quay[1], at_mouth[0], at_mouth[1], at_mouth[2], count);
    JAGE_CHECK(count > 0 && across_quay[0] == 0 && across_quay[1] == 0 && at_mouth[0] > count / 2 && at_mouth[1] == 0 && at_mouth[2] == 0);
}

// Acceptance (manual 37, "A body's own ripples"): a 45-degree rotated, non-uniformly scaled basin flags only the stretch its rotated neighbour meets
JAGE_TEST(flow, a_rotated_basin_flags_only_its_met_stretch) {
    constexpr float kAngle = 0.7853981633974483f;  // 45 degrees about +y
    const float half = kAngle * 0.5f;
    const jage::schema::Quat rot{0, std::sin(half), 0, std::cos(half)};
    const float c = std::cos(kAngle), s = std::sin(kAngle);
    const auto world_pt = [&](float lx, float lz) -> jage::schema::Vec3 { return {lx * c + lz * s, 5.0f, -lx * s + lz * c}; };
    const jage::schema::Vec3 pts[] = {world_pt(-47.0f, 0.0f), world_pt(-47.0f, 40.0f), world_pt(47.0f, 0.0f)};
    std::vector<std::size_t> differ;
    std::size_t count = 0;
    if (!band_differs(pts, 3, [&](Rig& g, bool band) {
        // neighbour flush outside local -x (centre at local x = -100, width 20 m along local z)
        g.w.get<Transform>(g.lake)->position = {-100.0f * c, -1.0f, 100.0f * s};
        g.w.get<Transform>(g.lake)->rotation = rot;
        g.w.get<wa::Water>(g.lake)->size = {100, 2, 20};
        const e::Entity b = g.w.create<Transform, wa::Water>();
        g.w.get<Transform>(b)->position = {0, -1, 0};
        g.w.get<Transform>(b)->rotation = rot;
        g.w.get<Transform>(b)->scale = {10, 1, 4};
        wa::Water& bw = *g.w.get<wa::Water>(b);
        bw.size = {10, 2, 25}; bw.ripple_scale = 3.0f; bw.ripple_strength = 0.5f; bw.ripple_edge = band ? 1.5f : 0.0f;
    }, differ, count)) return;
    std::printf("    rotated 45 deg 10x4 basin: met mouth %zu, quay beside mouth %zu, far side %zu of %zu\n", differ[0], differ[1], differ[2], count);
    JAGE_CHECK(count > 0 && differ[0] > count / 2 && differ[1] == 0 && differ[2] == 0);
}

// Acceptance (manual 37, "A body's own ripples"): at scale 3 the pattern does not move when the render origin does: the same camera
// at x 1000 with the origin at 0 and at 1024 draws the same slopes
JAGE_TEST(flow, the_own_ripples_stay_put_when_the_render_origin_moves) {
    Rig g;
    if (!rig(g, true, 5)) return;
    g.w.get<Transform>(g.lake)->position = {1000, -1, 0};
    g.w.get<wa::Water>(g.lake)->ripple_scale = 3;
    g.w.get<wa::Water>(g.lake)->ripple_edge = 0;
    const auto at = [&](float x, std::vector<double>& sx, std::vector<double>& sz) {
        g.w.get<Transform>(g.cam)->position = {x, 5, 0};
        return slopes_at(g, rn::WaterSurfaceDetail::Full, sx, sz);
    };
    std::vector<double> ax, az, bx, bz;
    JAGE_CHECK(at(1000, ax, az));
    const float first = g.r->render_origin().x;
    JAGE_CHECK(at(1100, bx, bz) && at(1000, bx, bz));
    const float second = g.r->render_origin().x;
    double ab = 0, aa = 0, bb = 0, worst = 0;
    for (std::size_t i = 0; i < ax.size(); ++i) {
        ab += ax[i] * bx[i] + az[i] * bz[i];
        aa += ax[i] * ax[i] + az[i] * az[i];
        bb += bx[i] * bx[i] + bz[i] * bz[i];
        worst = std::max({worst, std::fabs(ax[i] - bx[i]), std::fabs(az[i] - bz[i])});
    }
    const double correlation = ab / std::sqrt(aa * bb + 1e-30);
    std::printf("    origins %.0f and %.0f: the slopes' correlation %.6f, the largest difference %.2e (slope energy %.2e)\n", static_cast<double>(first), static_cast<double>(second), correlation, worst, aa / static_cast<double>(ax.size()));
    JAGE_CHECK(first == 0.0f && second == 1024.0f && correlation > 0.999);
    wa::detach_renderer(*g.r);
}

JAGE_TEST(flow, an_origin_move_keeps_the_current_in_the_prepass_and_colour) {
    Rig g;
    if (!rig(g, true, 5)) return;
    namespace geo = jage::core::geo;
    const auto origin = g.w.create<jage::scene::SceneOrigin>();
    const auto authored = geo::to_ecef({0, 0, 0});
    g.w.get<jage::scene::SceneOrigin>(origin)->frame_ecef = g.w.get<jage::scene::SceneOrigin>(origin)->ecef = {authored.x, authored.y, authored.z};
    jage::scene::OriginWatch watch(g.w);
    (void)watch.moved();
    JAGE_CHECK(wa::set_flow_field(g.w, g.lake, {{-100, -100}, {100, 100}, 2, 2, std::vector<wa::FlowCell>(4, {3, 1, 0.9f})}));
    const auto moved = geo::to_ecef({0, 0.01, 0});
    g.w.advance_tick();
    g.w.get<jage::scene::SceneOrigin>(origin)->ecef = {moved.x, moved.y, moved.z};
    JAGE_CHECK(watch.moved());
    e::Query roots(g.w, e::QueryDesc{{e::type_id<Transform>()}, {e::type_id<e::Parent>()}, {}, {}, true});
    for (auto& v : roots.chunks())
        for (auto& t : v.get<Transform>()) { t.position = watch.map(t.position); t.rotation = watch.map_rotation(t.rotation); }
    std::vector<double> ax, az, bx, bz;
    std::vector<std::uint8_t> a, b;
    std::string error;
    const auto picture = [&](std::vector<double>& x, std::vector<double>& z, std::vector<std::uint8_t>& image) {
        return slopes_at(g, rn::WaterSurfaceDetail::Full, x, z) && g.r->render_to_image(g.w, settings(5.0), image, error);
    };
    JAGE_CHECK(picture(ax, az, a));
    const auto centre = g.w.get_read<Transform>(g.lake)->position;
    JAGE_CHECK(wa::set_flow_field(g.w, g.lake, {{centre.x - 100, centre.z - 100}, {centre.x + 100, centre.z + 100},
                                               2, 2, std::vector<wa::FlowCell>(4, {3, 1, 0.9f})}));
    JAGE_CHECK(picture(bx, bz, b));
    double diff = 0, energy = 0, colour = 0;
    for (std::size_t i = 0; i < std::min(ax.size(), bx.size()); ++i) {
        diff += std::fabs(ax[i] - bx[i]) + std::fabs(az[i] - bz[i]);
        energy += std::fabs(bx[i]) + std::fabs(bz[i]);
    }
    for (std::size_t i = 0; i < std::min(a.size(), b.size()); ++i) colour += std::abs(int(a[i]) - int(b[i]));
    std::printf("    shifted field against reinstalled field: relative slope error %.5f, mean colour difference %.4f\n",
                diff / std::max(energy, 1e-9), colour / static_cast<double>(std::max<std::size_t>(1, a.size())));
    JAGE_CHECK(energy > 0 && ax.size() == bx.size() && diff < energy * 0.025);
    JAGE_CHECK(!a.empty() && a.size() == b.size() && colour < static_cast<double>(a.size()) * 0.35);
    wa::detach_renderer(*g.r);
}

JAGE_TEST(flow, the_own_ripples_stay_put_when_the_scene_origin_moves) {
    Rig g;
    if (!rig(g, true, 5)) return;
    g.w.get<Transform>(g.lake)->position = {1000, -1, 0};
    g.w.get<wa::Water>(g.lake)->ripple_scale = 3;
    g.w.get<wa::Water>(g.lake)->ripple_edge = 0;
    g.w.get<Transform>(g.cam)->position = {1000, 5, 0};
    const e::Entity origin = g.w.create<jage::scene::SceneOrigin>();
    const jage::core::Vec3d authored{6378137.0, 0, 0};
    g.w.get<jage::scene::SceneOrigin>(origin)->ecef = {authored.x, authored.y, authored.z};
    g.w.get<jage::scene::SceneOrigin>(origin)->frame_ecef = {authored.x, authored.y, authored.z};
    jage::scene::OriginWatch watch(g.w);
    (void)watch.moved();
    std::vector<double> ax, az, bx, bz;
    JAGE_CHECK(slopes_at(g, rn::WaterSurfaceDetail::Full, ax, az));
    const jage::schema::Vec3 before_render_origin = g.r->render_origin();
    const jage::renderer::WaterFrame before_frame = g.r->water_frame();
    const jage::scene::Transform before_lake = *g.w.get_read<Transform>(g.lake);

    e::Query roots(g.w, e::QueryDesc{{e::type_id<Transform>()}, {e::type_id<e::Parent>()}, {}, {}, true});
    g.w.advance_tick();
    const jage::core::geo::GeodesicDirect east = jage::core::geo::geodesic_direct(0, 0, 90, 100000);
    const jage::core::Vec3d current = jage::core::geo::to_ecef({east.lat2, east.lon2, 0});
    g.w.get<jage::scene::SceneOrigin>(origin)->ecef = {current.x, current.y, current.z};
    JAGE_CHECK(watch.moved());
    for (e::ChunkView& v : roots.chunks())
        for (Transform& t : v.get<Transform>()) { t.position = watch.map(t.position); t.rotation = watch.map_rotation(t.rotation); }
    JAGE_CHECK(slopes_at(g, rn::WaterSurfaceDetail::Full, bx, bz));
    const jage::schema::Vec3 after_render_origin = g.r->render_origin();
    const jage::renderer::WaterFrame after_frame = g.r->water_frame();
    const jage::scene::Transform after_lake = *g.w.get_read<Transform>(g.lake);
    const jage::core::Vec3d before_phase = jage::renderer::water_phase_position(before_frame, {static_cast<double>(before_lake.position.x - before_render_origin.x), static_cast<double>(before_lake.position.y - before_render_origin.y), static_cast<double>(before_lake.position.z - before_render_origin.z)});
    const jage::core::Vec3d after_phase = jage::renderer::water_phase_position(after_frame, {static_cast<double>(after_lake.position.x - after_render_origin.x), static_cast<double>(after_lake.position.y - after_render_origin.y), static_cast<double>(after_lake.position.z - after_render_origin.z)});
    std::printf("    phase before %.9g %.9g %.9g, after %.9g %.9g %.9g; render origins %.9g %.9g to %.9g %.9g\n", before_phase.x, before_phase.y, before_phase.z, after_phase.x, after_phase.y, after_phase.z,
                static_cast<double>(before_render_origin.x), static_cast<double>(before_render_origin.z), static_cast<double>(after_render_origin.x), static_cast<double>(after_render_origin.z));

    double ab = 0, aa = 0, bb = 0, worst = 0;
    for (std::size_t i = 0; i < ax.size(); ++i) {
        ab += ax[i] * bx[i] + az[i] * bz[i];
        aa += ax[i] * ax[i] + az[i] * az[i];
        bb += bx[i] * bx[i] + bz[i] * bz[i];
        worst = std::max({worst, std::fabs(ax[i] - bx[i]), std::fabs(az[i] - bz[i])});
    }
    const double correlation = ab / std::sqrt(aa * bb + 1e-30);
    double dx = 0, dz = 0;
    shift(ax, bx, 0, kSide, dx, dz);
    std::printf("    scene-origin move 100 km east: slope correlation %.6f, largest difference %.2e, shift %.4f %.4f px\n", correlation, worst, dx, dz);
    JAGE_CHECK(std::fabs(after_phase.x - before_phase.x) < 0.004 && std::fabs(after_phase.z - before_phase.z) < 0.004);
    JAGE_CHECK(correlation > 0.7 && std::fabs(dx) < 0.3 && std::fabs(dz) < 0.3);
    wa::detach_renderer(*g.r);
}

namespace {
// a river along +z between the banks x 0 and 10, seen through the rig: in the lake (2 cm over it, which runs on along both banks) or
// beside it (the lake ends at the bank x 0, at the river's level); every body's look its default
e::Entity river_at_lake(Rig& g, bool inside, float speed) {
    if (!inside) {
        g.w.get<Transform>(g.lake)->position = {-50, -1, 0};
        g.w.get<wa::Water>(g.lake)->size = {100, 2, 200};
    }
    const e::Entity river = g.w.create<Transform, sp::Spline, sp::SplineSweep, wa::Water>();
    g.w.get<Transform>(river)->position = {5, inside ? 0.02f : 0.0f, 0};
    sp::Spline& course = *g.w.get<sp::Spline>(river);
    course.points.clear();
    course.points.push_back({0, 0, -40});
    course.points.push_back({0, 0, 40});
    sp::SplineSweep& sweep = *g.w.get<sp::SplineSweep>(river);
    sweep.profile.clear();
    sweep.profile.push_back(jage::schema::Vec2{-5, 0});
    sweep.profile.push_back(jage::schema::Vec2{5, 0});
    wa::Water& w = *g.w.get<wa::Water>(river);
    w.kind = wa::WaterKind::River;
    w.flow_speed = speed;
    return river;
}
// the root mean square step from one pixel to the next across the border between the image's two halves (the largest within 2 pixels of it:
// far from the origin a vertex lies 4 mm off), and the largest of the borders 8 to 80 pixels off it on either side
struct Seam { double at = 0, away = 0; };
Seam seam(const std::vector<double>& a, const std::vector<double>& b) {
    Seam s;
    if (a.size() != std::size_t{kSide} * kSide || b.size() != a.size()) return s;
    for (std::uint32_t x = kSide / 2 - 81; x < kSide / 2 + 80; ++x) {
        const std::uint32_t off = x > kSide / 2 - 1 ? x - (kSide / 2 - 1) : kSide / 2 - 1 - x;
        if (off > 2 && off < 8) continue;
        double sum = 0;
        for (std::uint32_t y = 0; y < kSide; ++y) {
            const std::size_t i = std::size_t{y} * kSide + x;
            sum += (a[i + 1] - a[i]) * (a[i + 1] - a[i]) + (b[i + 1] - b[i]) * (b[i + 1] - b[i]);
        }
        const double step = std::sqrt(sum / kSide);
        double& of = off <= 2 ? s.at : s.away;
        of = std::max(of, step);
    }
    return s;
}
// 256 rows hold some ten ripples, so one border's figure stands up to a quarter over the others by chance; two unrelated patterns step
// about ten times theirs
bool no_line(const Seam& s) { return s.away > 0 && s.at <= 1.25 * s.away; }
}  // namespace

// Acceptance (manual 37, "Where a river meets a lake"): standing or running, the slope steps no more across a river's bank than
// between neighbouring pixels away from it, and the still water's height and normal are the same on both sides
JAGE_TEST(flow, a_river_has_no_line_at_the_bank_of_a_lake) {
    struct Case { const char* what; bool inside; float speed; jage::schema::Vec2 drift; float cycle, river, lake; };
    const Case cases[] = {
        {"standing in the lake", true, 0, {0, 0}, 4, 1, 1},
        {"1 m/s in the lake", true, 1, {0, 0}, 4, 1, 1},
        {"1 m/s beside a drifting lake", false, 1, {0.2f, 0.1f}, 3, 1, 1},
        {"1 m/s in the lake, both at scale 3", true, 1, {0, 0}, 4, 3, 3},
        {"1 m/s in the lake, the river at scale 3", true, 1, {0, 0}, 4, 3, 1},
    };
    for (const Case& c : cases) {
        Rig g;
        if (!rig(g, true, 10)) return;
        const e::Entity river = river_at_lake(g, c.inside, c.speed);
        g.w.get<wa::Water>(river)->flow_cycle = c.cycle;
        g.w.get<wa::Water>(river)->ripple_scale = c.river;
        g.w.get<wa::Water>(g.lake)->ripple_scale = c.lake;
        g.w.get<wa::Water>(g.lake)->flow = c.drift;
        for (const rn::WaterSurfaceDetail detail : {rn::WaterSurfaceDetail::Full, rn::WaterSurfaceDetail::Low}) {
            std::vector<double> sx, sz;
            JAGE_CHECK(slopes_at(g, detail, sx, sz));
            const Seam s = seam(sx, sz);
            std::printf("    %s, %s detail: the slope steps %.4f across the bank, at most %.4f away from it (%.2f)\n", c.what, detail == rn::WaterSurfaceDetail::Low ? "low" : "full", s.at, s.away, s.at / s.away);
            JAGE_CHECK(no_line(s));
        }
        wa::SurfaceSample left, right;
        const wa::OceanBinding none;
        JAGE_CHECK(wa::sample_surface(g.w, none, {-0.01f, 0, 0}, 40.0, left) && wa::sample_surface(g.w, none, {0.01f, 0, 0}, 40.0, right));
        JAGE_CHECK(left.surface == g.lake && right.surface == river);
        JAGE_CHECK(std::fabs(right.height - left.height - (c.inside ? 0.02f : 0.0f)) < 1e-4f && std::fabs(right.normal.x - left.normal.x) < 1e-5f && std::fabs(right.normal.z - left.normal.z) < 1e-5f);
        wa::detach_renderer(*g.r);
    }
}

// Acceptance (manual 37, "Uniform flow drift"): the flow of a lake beside a river changes in play and the river's bank carries the
// lake's drift on, so no line shows there 0.2 s and 1 s later
JAGE_TEST(flow, a_river_carries_a_changed_lakes_drift_at_its_bank) {
    Rig g;
    if (!rig(g, true, 10)) return;
    (void)river_at_lake(g, false, 1);
    std::vector<std::uint8_t> px;
    std::vector<double> sx, sz;
    g.w.get<wa::Water>(g.lake)->flow = {1.5f, 0.0f};
    JAGE_CHECK(render_frame_and_slopes(g, 5.0, 41.3, px, sx, sz));
    g.w.get<wa::Water>(g.lake)->flow = {-1.0f, 1.5f};
    JAGE_CHECK(render_frame_and_slopes(g, 5.0, 41.3, px, sx, sz));
    for (const double at : {41.5, 42.3}) {
        JAGE_CHECK(render_frame_and_slopes(g, 5.0, at, px, sx, sz));
        const Seam s = seam(sx, sz);
        std::printf("    %.1f s after the lake's flow changed: the slope steps %.4f across the bank, at most %.4f away from it (%.2f)\n", at - 41.3, s.at, s.away, s.at / s.away);
        JAGE_CHECK(no_line(s));
    }
    wa::detach_renderer(*g.r);
}

// Acceptance (manual 37, "Where a river meets a lake"): between its banks' bands the river keeps its current: its ripples go
// 0.25 m downstream in 0.25 s at 1 m/s
JAGE_TEST(flow, a_river_in_a_lake_keeps_its_current_between_the_banks) {
    Rig g;
    if (!rig(g, true, 10)) return;
    g.w.get<wa::Water>(river_at_lake(g, true, 1))->detail = 0;  // the fine ripples also drift on their own
    g.w.get<Transform>(g.cam)->position = {5, 10, 0};
    std::vector<double> ax, az, bx, bz;
    // evenly about the first phase's peak at 42 s: the cross-fade weighs the same in both, or its change would pass for a slower current
    JAGE_CHECK(slopes(g, 5.0, 41.875, ax, az) && slopes(g, 5.0, 42.125, bx, bz));
    double dx = 0, dz = 0;
    // 3.4 m and more from both banks: outside the bands of 2.5 m and their waver
    shift(ax, bx, 74, 182, dx, dz);
    std::printf("    the river's middle moved %.3f, %.3f px in 0.25 s: %.4f, %.4f m against 0, 0.25\n", dx, dz, dx * metres_per_pixel(10), dz * metres_per_pixel(10));
    JAGE_CHECK(std::fabs(dx * metres_per_pixel(10)) < 0.02 && std::fabs(dz * metres_per_pixel(10) - 0.25) < 0.02);
    wa::detach_renderer(*g.r);
}

// Acceptance (manual 37, "Where a river meets a lake"): foam and colour run on across the bank, with one shearing flow field on
// both bodies and with the lake's alone; the foam's own step is that of the frame less the one without foam
JAGE_TEST(flow, a_fields_foam_runs_on_across_a_rivers_bank) {
    for (const bool both : {true, false}) {
        Rig g;
        if (!rig(g, true, 10)) return;
        const e::Entity river = river_at_lake(g, true, 1);
        const wa::FlowField shearing = field([](float x, float) { return wa::FlowCell{0.0f, 1.0f + 0.5f * std::clamp(x, -4.0f, 4.0f), 0.0f}; });
        JAGE_CHECK(wa::set_flow_field(g.w, g.lake, shearing) && (!both || wa::set_flow_field(g.w, river, shearing)));
        std::vector<double> image[2];
        for (int k = 0; k < 2; ++k) {
            for (const e::Entity body : {g.lake, river}) g.w.get<wa::Water>(body)->flow_foam = k == 0 ? 1.0f : 0.0f;
            wa::set_surface_time(g.w, 40.0);
            std::vector<std::uint8_t> px;
            std::string error;
            for (int pass = 0; pass < 3; ++pass) JAGE_CHECK(g.r->render_to_image(g.w, settings(5.0), px, error));
            for (std::size_t i = 0; i + 3 < px.size(); i += 4) image[k].push_back(0.2126 * px[i] + 0.7152 * px[i + 1] + 0.0722 * px[i + 2]);
        }
        std::vector<double> foam(image[0].size()), none(image[0].size(), 0.0);
        for (std::size_t i = 0; i < std::min(foam.size(), image[1].size()); ++i) foam[i] = image[0][i] - image[1][i];
        std::size_t foamed[2] = {0, 0};
        for (std::size_t i = 0; i < foam.size(); ++i) {
            const std::size_t x = i % kSide;
            if (x >= kSide / 2 - 24 && x < kSide / 2 + 24 && foam[i] > 4) ++foamed[x < kSide / 2 ? 0 : 1];
        }
        const Seam colour = seam(image[0], none), foams = seam(foam, none);
        std::printf("    the field on %s: the luma steps %.3f across the bank, at most %.3f away from it (%.2f), the foam alone %.3f and %.3f (%.2f); %zu and %zu foamed pixels within 24 columns\n",
                    both ? "both" : "the lake alone", colour.at, colour.away, colour.at / colour.away, foams.at, foams.away, foams.at / foams.away, foamed[0], foamed[1]);
        JAGE_CHECK(foamed[0] >= 100 && foamed[1] >= 100);
        JAGE_CHECK(no_line(colour) && no_line(foams));
        wa::detach_renderer(*g.r);
    }
}

// Acceptance (manual 37, "Where a river meets a lake"): the bank has no line in a world whose origin has moved: the render origin
// from 0 to 1024 (the same slopes as before it), then the scene's origin 100 km east
JAGE_TEST(flow, a_river_has_no_line_at_the_bank_after_the_origin_moved) {
    Rig g;
    if (!rig(g, true, 10)) return;
    const e::Entity river = river_at_lake(g, true, 1);
    g.w.get<Transform>(g.lake)->position.x += 1000;
    g.w.get<Transform>(river)->position.x += 1000;
    const e::Entity origin = g.w.create<jage::scene::SceneOrigin>();
    const jage::core::Vec3d authored{6378137.0, 0, 0};
    g.w.get<jage::scene::SceneOrigin>(origin)->ecef = {authored.x, authored.y, authored.z};
    g.w.get<jage::scene::SceneOrigin>(origin)->frame_ecef = {authored.x, authored.y, authored.z};
    jage::scene::OriginWatch watch(g.w);
    (void)watch.moved();
    std::vector<double> sx[3], sz[3];
    const auto look = [&](float x, int k) {
        g.w.get<Transform>(g.cam)->position = {x, 10, 0};
        return slopes_at(g, rn::WaterSurfaceDetail::Full, sx[k], sz[k]);
    };
    JAGE_CHECK(look(1000, 0));
    const float first = g.r->render_origin().x;
    JAGE_CHECK(look(1100, 1) && look(1000, 1));
    const float second = g.r->render_origin().x;
    double ab = 0, aa = 0, bb = 0;
    for (std::size_t i = 0; i < std::min(sx[0].size(), sx[1].size()); ++i) {
        ab += sx[0][i] * sx[1][i] + sz[0][i] * sz[1][i];
        aa += sx[0][i] * sx[0][i] + sz[0][i] * sz[0][i];
        bb += sx[1][i] * sx[1][i] + sz[1][i] * sz[1][i];
    }
    const double correlation = ab / std::sqrt(aa * bb + 1e-30);
    e::Query roots(g.w, e::QueryDesc{{e::type_id<Transform>()}, {e::type_id<e::Parent>()}, {}, {}, true});
    g.w.advance_tick();
    const jage::core::geo::GeodesicDirect east = jage::core::geo::geodesic_direct(0, 0, 90, 100000);
    const jage::core::Vec3d current = jage::core::geo::to_ecef({east.lat2, east.lon2, 0});
    g.w.get<jage::scene::SceneOrigin>(origin)->ecef = {current.x, current.y, current.z};
    JAGE_CHECK(watch.moved());
    for (e::ChunkView& v : roots.chunks())
        for (Transform& t : v.get<Transform>()) { t.position = watch.map(t.position); t.rotation = watch.map_rotation(t.rotation); }
    JAGE_CHECK(slopes_at(g, rn::WaterSurfaceDetail::Full, sx[2], sz[2]));
    for (int k = 0; k < 3; ++k) {
        const Seam s = seam(sx[k], sz[k]);
        std::printf("    %s: the slope steps %.4f across the bank, at most %.4f away from it (%.2f)\n", k == 0 ? "the origin at 0" : k == 1 ? "the render origin at 1024" : "the scene's origin 100 km east", s.at, s.away, s.at / s.away);
        JAGE_CHECK(no_line(s));
    }
    std::printf("    render origins %.0f and %.0f: the slopes' correlation %.6f\n", static_cast<double>(first), static_cast<double>(second), correlation);
    JAGE_CHECK(first == 0.0f && second == 1024.0f && correlation > 0.999);
    wa::detach_renderer(*g.r);
}

// Acceptance (manual 37, "Where a river meets a lake"): a river that meets no lake draws the bits of a river without a band: no
// lake at all, one 3 m under it, one 30 m beside it
JAGE_TEST(flow, a_river_without_a_lake_beside_it_keeps_its_bits) {
    std::vector<double> sx[4], sz[4];
    for (int k = 0; k < 4; ++k) {
        Rig g;
        if (!rig(g, true, 10)) return;
        const e::Entity river = river_at_lake(g, true, 1);
        g.w.get<Transform>(g.cam)->position = {5, 10, 0};
        if (k < 2) g.w.set_enabled(g.lake, false);
        if (k == 0) g.w.get<wa::Water>(river)->ripple_edge = 0;
        if (k == 2) g.w.get<Transform>(g.lake)->position.y -= 3;
        if (k == 3) g.w.get<Transform>(g.lake)->position.x = 140;
        JAGE_CHECK(slopes_at(g, rn::WaterSurfaceDetail::Full, sx[k], sz[k]));
        wa::detach_renderer(*g.r);
    }
    for (int k = 1; k < 4; ++k) {
        std::size_t differ = 0;
        for (std::size_t i = 0; i < std::min(sx[0].size(), sx[k].size()); ++i) differ += sx[0][i] != sx[k][i] || sz[0][i] != sz[k][i] ? 1u : 0u;
        std::printf("    %s: %zu of %zu pixels differ from a river without a band\n", k == 1 ? "no lake" : k == 2 ? "a lake 3 m under it" : "a lake 30 m beside it", differ, sx[0].size());
        JAGE_CHECK(!sx[0].empty() && sx[0].size() == sx[k].size() && differ == 0);
    }
}

// the sub-pixel roughness follows the shorter waves: from 600 m up a lake at scale 3 is rougher in the pre-pass than at scale 1
JAGE_TEST(roughness, shorter_own_ripples_roughen_the_pre_pass_more) {
    Rig g;
    if (!rig(g, true)) return;
    g.w.get<wa::Water>(g.lake)->size = {4000, 2, 4000};
    g.w.get<wa::Water>(g.lake)->detail = 1;
    g.w.get<wa::Water>(g.lake)->ripple_edge = 0;
    double one = 0, three = 0;
    JAGE_CHECK(centre_roughness(g, 600, one));
    g.w.get<wa::Water>(g.lake)->ripple_scale = 3;
    JAGE_CHECK(centre_roughness(g, 600, three));
    std::printf("    pre-pass roughness from 600 m up: %.4f at scale 1, %.4f at scale 3\n", one, three);
    JAGE_CHECK(three > one + 0.01);
    wa::detach_renderer(*g.r);
}

JAGE_TEST(river_memory, owners_before_water_and_after_each_of_two_rivers) {
    Rig g;
    if (!rig(g, false)) return;
    g.w.destroy(g.lake);
    auto setup = settings(1, 1280);
    setup.height = 800;
    setup.water_weather_tier = rn::WaterWeatherTier::Medium;
    std::string error;
    std::vector<std::uint8_t> image;
    for (unsigned count = 0; count <= 2; ++count) {
        if (count) {
            const auto body = river_to_x0(g, 1, 1, 0);
            g.w.get<Transform>(body)->position.x = count == 1 ? 0.0f : 40.0f;
        }
        for (int i = 0; i < 6; ++i) {
            g.w.advance_tick();
            if (!g.r->render_to_image(g.w, setup, image, error)) { JAGE_CHECK(false); return; }
        }
        g.dev->wait_idle();
        const auto report = jage::core::memory_report();
        const auto stats = wa::render_stats(*g.r);
        const auto bytes = [](std::uint64_t n) { return static_cast<unsigned long long>(n); };
        std::printf("river-total %u footprint %llu heap %llu committed %llu device %llu tables %llu spectra %llu\n", count,
                    bytes(report.footprint), bytes(report.heap_in_use), bytes(report.committed), bytes(report.device_allocated),
                    bytes(stats.table_gpu_bytes), bytes(stats.table_cpu_bytes));
        for (const auto& owner : report.rows)
            if (owner.bytes) std::printf("river-owner %u %llu %u %d %d %s/%s\n", count, bytes(owner.bytes), static_cast<unsigned>(owner.kind),
                                         int(owner.texture), int(owner.deferred), owner.subsystem.c_str(), owner.name.c_str());
        JAGE_CHECK(stats.surfaces == count);
        if (count) JAGE_CHECK(stats.table_gpu_bytes > 0 && stats.reflection_width == 640 && stats.reflection_height == 400);
    }
    wa::detach_renderer(*g.r);
}

JAGE_TEST(river_views, a_half_turn_sees_the_prepared_current_in_the_first_frame) {
    Rig g;
    if (!rig(g, false, 6)) return;
    g.w.destroy(g.lake);
    wa::FlowField current{{-24, 14}, {24, 30}, 1, 1, {{2, 0, 0}}};
    current.white_water.push_back(255);
    const auto river = [&] {
        const auto e = river_to_x0(g, 1, 1, 0, 6);
        g.w.get<Transform>(e)->position = {20, 0, 22};
        JAGE_CHECK(wa::set_flow_field(g.w, e, current));
        return e;
    };
    const jage::schema::Quat away{-0.1391731f, 0, 0, 0.9902681f}, toward{0, 0.9902681f, 0.1391731f, 0};
    auto setup = settings(5);
    setup.water_weather_tier = rn::WaterWeatherTier::Medium;
    std::string error;
    const auto draw = [&](std::vector<std::uint8_t>& image) {
        g.w.advance_tick();
        return g.r->render_to_image(g.w, setup, image, error);
    };
    std::vector<std::uint8_t> hidden, first, steady;
    // the frame that first asks makes the programs here: another river asks before the turn, which is judged by its current alone
    const auto asks = river();
    g.w.get<Transform>(g.cam)->rotation = toward;
    for (int i = 0; i < 5; ++i) JAGE_CHECK(draw(steady));  // a new material is bound a frame after it was made
    const auto warmed = wa::render_stats(*g.r);
    JAGE_CHECK(warmed.surfaces == 1 && warmed.reflection_width == kSide / 2);
    const std::uint32_t uploads = warmed.flow_uploads;
    g.w.destroy(asks);
    const auto body = river();
    g.w.get<Transform>(g.cam)->rotation = away;
    wa::SurfaceSample before, after;
    JAGE_CHECK(wa::sample_water(g.w, {0, -1, 22}, 300, 60, before) && before.surface == body);
    for (int i = 0; i < 5; ++i) JAGE_CHECK(draw(hidden));
    const auto prepared = wa::render_stats(*g.r);
    JAGE_CHECK(prepared.surfaces == 0 && prepared.flow_uploads == uploads + 1 && prepared.reflection_width == 0);
    g.w.get<Transform>(g.cam)->rotation = toward;
    jage::core::reset_frame_load_waits();
    {
        const jage::core::FrameThread frame("river view");
        JAGE_CHECK(draw(first));
    }
    const auto shown = wa::render_stats(*g.r);
    std::printf("    missing reaches %u, frame load waits %llu\n", shown.surfaces == 1 ? 0u : 1u,
                static_cast<unsigned long long>(jage::core::frame_load_waits().count));
    JAGE_CHECK(jage::core::frame_load_waits().count == 0);
    JAGE_CHECK(shown.surfaces == 1 && shown.reflection_width == kSide / 2 && shown.flow_fields == 1 && shown.flow_uploads == uploads + 1);
    JAGE_CHECK(draw(steady) && first == steady && first != hidden);
    JAGE_CHECK(wa::sample_water(g.w, {0, -1, 22}, 300, 60, after) && before.height == after.height &&
               before.velocity.x == after.velocity.x && before.velocity.z == after.velocity.z);
    const auto other = g.w.create<Transform, rn::Camera>();
    *g.w.get<Transform>(other) = *g.w.get_read<Transform>(g.cam);
    g.w.get<Transform>(g.cam)->rotation = away;
    setup.frame_camera = g.cam.id();
    JAGE_CHECK(draw(hidden) && wa::render_stats(*g.r).surfaces == 0);
    setup.frame_camera = other.id();
    JAGE_CHECK(draw(steady) && wa::render_stats(*g.r).surfaces == 1);
    current.white_water.front() = 0;
    JAGE_CHECK(wa::set_flow_field(g.w, body, current));
    JAGE_CHECK(draw(steady) && wa::render_stats(*g.r).flow_uploads == uploads + 2);
    JAGE_CHECK(draw(steady) && first.size() == steady.size());
    std::size_t brighter = 0;
    for (std::size_t i = 0; i + 2 < std::min(first.size(), steady.size()); i += 4)
        if (first[i] + first[i + 1] + first[i + 2] > 30 + steady[i] + steady[i + 1] + steady[i + 2]) ++brighter;
    JAGE_CHECK(brighter > 100);
    for (auto& point : g.w.get<sp::Spline>(body)->points) point.x += 5000;
    JAGE_CHECK(draw(hidden) && wa::render_stats(*g.r).surfaces == 0);
    JAGE_CHECK(!wa::sample_water(g.w, {0, -1, 22}, 300, 60, after));
    JAGE_CHECK(wa::sample_water(g.w, {5000, -1, 22}, 300, 60, after) && after.surface == body);
    wa::detach_renderer(*g.r);
}

// Bug: a reach behind the camera prepared its material but nobody asked for its programs before the turn that showed it.
JAGE_TEST(river_views, a_river_behind_the_camera_has_its_programs_before_a_half_turn) {
    const jage::jobs::ScopedStart own_jobs;
    for (const bool ahead : {false, true}) {
        Rig g;
        if (!rig(g, false, 6)) return;
        g.w.destroy(g.lake);
        const auto body = river_to_x0(g, 1, 1, 0, 6);
        g.w.get<Transform>(body)->position = {20, 0, 22};
        g.w.get<Transform>(g.cam)->rotation = {-0.1391731f, 0, 0, 0.9902681f};
        auto setup = settings(5);
        setup.water_weather_tier = rn::WaterWeatherTier::Medium;
        std::string error;
        std::vector<std::uint8_t> image;
        const auto draw = [&] {
            g.w.advance_tick();
            return g.r->render_to_image(g.w, setup, image, error);
        };
        g.r->run_start_work();
        g.r->set_world_programs_ahead(ahead);
        g.r->set_threaded_pipelines(true, 0, rn::Renderer::kWorkerSteps);  // nothing the turn asks for is made within its frame
        g.r->start_is_over();
        JAGE_CHECK(wa::tests::draws_until_world_is_made(*g.r, draw));
        const std::uint64_t named = g.r->world_programs().asked;
        JAGE_CHECK((named != 0) == ahead && g.r->stats().water_draws == 0);
        g.w.get<Transform>(g.cam)->rotation = {0, 0.9902681f, 0.1391731f, 0};
        JAGE_CHECK(draw());
        std::printf("    %s: %llu draws named, %u water draws after the turn, %u of them plain\n", ahead ? "with what the world holds" : "with what is in view alone",
                    static_cast<unsigned long long>(named), g.r->stats().water_draws, g.r->stats().stand_in_draws);
        JAGE_CHECK(g.r->stats().water_draws != 0 && (g.r->stats().stand_in_draws == 0) == ahead);
        g.r->set_threaded_pipelines(false);
        wa::detach_renderer(*g.r);
    }
}

JAGE_TEST(river_cost, distant_reaches_leave_the_view_alone_at_each_tier) {
    Rig g;
    if (!rig(g, false)) return;
    auto setup = settings(1, 64);
    setup.msaa = 1;
    std::string error;
    std::vector<std::uint8_t> image;
    unsigned bodies = 0;
    std::int64_t baseline[4]{};
    for (unsigned count : {0u, 1u, 14u, 43u, 200u}) {
        while (bodies < count) {
            const auto river = river_to_x0(g, 1, 1, 0);
            g.w.get<Transform>(river)->position.x = 5000 + 300 * static_cast<float>(bodies++);
            JAGE_CHECK(wa::set_flow_field(g.w, river, wa::FlowField{{-1, -1}, {1, 1}, 1, 1, {{1, 0, 0}}}));
        }
        using Tier = rn::WaterWeatherTier;
        for (const auto tier : {Tier::Low, Tier::Medium, Tier::High}) {
            setup.water_weather_tier = tier;
            const auto measure = [&]() -> double {
                std::vector<std::int64_t> checks, full;
                for (int frame = 0; frame < 14; ++frame) {
                    g.w.advance_tick();
                    g.w.get<Transform>(g.cam)->position.x = static_cast<float>(frame % 2);
                    if (!g.r->render_to_image(g.w, setup, image, error)) { JAGE_CHECK(false); return 1e9; }
                    if (frame < 3) continue;
                    const auto zone = [](const char* name) { return jage::core::latest_value(name, false); };
                    checks.push_back(zone("water.render.river_views"));
                    full.push_back(zone("water.render.collect") + std::max<std::int64_t>(0, zone("spline.render")));
                }
                std::sort(checks.begin(), checks.end());
                std::sort(full.begin(), full.end());
                const auto total = full[full.size() / 2];
                auto& base = baseline[static_cast<unsigned>(tier)];
                if (!count) { base = total; return 0; }
                const auto ns = checks[checks.size() / 2];
                JAGE_CHECK(ns != -1);
                const double view = static_cast<double>(ns) / count;
                const double delta = static_cast<double>(total - base) / count;
                std::printf("    %s %u distant, view %.1f ns per reach, water and spline %lld ns against %lld ns (%.1f ns per reach)\n",
                            std::string(rn::water_weather_tier_name(tier)).c_str(), count, view,
                            static_cast<long long>(total), static_cast<long long>(base), delta);
                return count == 1 ? view : std::max(view, delta);
            };
            if (count) jage::test::timing_bound("distant river per reach", jage::test::Bound::Below, 2000, "ns", measure);
            else (void)measure();
            const auto stats = wa::render_stats(*g.r);
            JAGE_CHECK(stats.surfaces == 1 && stats.flow_uploads == 0 && stats.flow_fields == 0);
        }
    }
    wa::detach_renderer(*g.r);
}

JAGE_TEST(bank, a_moving_lake_uses_the_instance_store_without_touching_gameplay_rows) {
    Rig g;
    if (!rig(g,false)) return;
    auto* water = g.w.get<wa::Water>(g.lake);
    water->size = {10,2,10};
    water->bank_rule = jage::schema::intern("built-quay");
    const auto entities = g.w.entity_count();
    std::vector<std::uint8_t> pixels;
    std::string error;
    const auto settled = [&](float centre) {
        for (int attempt = 0; attempt < 120; ++attempt) {
            if (!g.r->render_to_image(g.w,settings(0,64),pixels,error)) return false;
            const auto& groups = g.r->extractor().lod_groups;
            if (groups.empty()) continue;
            bool near = true;
            for (const auto& group : groups) {
                near &= std::abs(group.world.m[12]-centre) < 9;
                JAGE_CHECK(group.group.levels.size() == 3);
            }
            if (!near) continue;
            std::size_t levels[3]{};
            for (const auto& row : g.r->extracted()) if (row.lod_group && row.lod_level < 3) {
                ++levels[row.lod_level];
                JAGE_CHECK(row.mesh_key && row.material_key);
            }
            for (auto count : levels) JAGE_CHECK(count == groups.size());
            return true;
        }
        return false;
    };
    JAGE_CHECK(settled(0));
    JAGE_CHECK(g.r->render_to_image(g.w,settings(0,64),pixels,error));
    JAGE_CHECK(g.r->stats().extract.rebuilt_chunks == 0);
    g.w.get<Transform>(g.lake)->position.x = 24;
    JAGE_CHECK(settled(24));
    g.w.get<wa::Water>(g.lake)->bank_rule = {};
    JAGE_CHECK(g.r->render_to_image(g.w,settings(0,64),pixels,error));
    JAGE_CHECK(g.r->extractor().lod_groups.empty() && g.w.entity_count() == entities);
    wa::detach_renderer(*g.r);
}
