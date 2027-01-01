// water.render.surf, the shore surf (manual 37, "Shore surf"): the swash's front and its foam, the breaking band, the wet sand, the
// water clock, surf 0, the ground the swash may not reach, every surf program, the world terrain, and a Lake's surf against the Ocean's.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <numeric>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/core/geo.hpp"
#include "jage/core/json.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/dynamic_mesh.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/runtime_material.hpp"
#include "jage/renderer/water_material.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/project.hpp"
#include "jage/shadergraph/tools.hpp"
#include "jage/terrain/render.hpp"
#include "jage/spline/spline.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "jage/water/capture.hpp"
#include "jage/water/water.hpp"
#include "jage/weather/render.hpp"
#include "jage/weather/weather.hpp"
#include "shore_foam.hpp"
#include "surf.hpp"

namespace wa = jage::water;
namespace rn = jage::renderer;
namespace e = jage::ecs;
using jage::scene::Transform;

namespace {
constexpr std::uint32_t kSide = 320;
constexpr double kHalf = 40;       // the orthographic camera's half height: 0.25 m a pixel
constexpr double kSlope = 0.1;    // the beach rises 1 m in 10 along +x from the still-water line at x 0
constexpr double kCentreX = 10;    // the view's centre: 30 m of water offshore, 50 m of beach

struct Surf { double height = 1, wavelength = 60, speed = 3, band = 12, reach = 12, foam = 1, variation = 0, breakup = 0, channels = 0, drying = 0; };

using Ground = double (*)(double x);
double plane(double x) { return kSlope * x; }
// a dune over the swash's cap (2 m at a height of 1 m) 2 to 7 m up the beach, behind it a hollow 0.3 m over the sea inside the reach
double dune(double x) {
    if (x < 2) return kSlope * x;
    if (x < 5) return 0.2 + 0.8 * (x - 2);
    if (x < 7) return 2.6 - 1.15 * (x - 5);
    if (x < 11) return 0.3;
    return 0.3 + kSlope * (x - 11);
}

struct Rig {
    std::unique_ptr<jage::rhi::Device> dev;
    std::unique_ptr<rn::Renderer> r;
    e::World w;
    e::Entity body, camera, sun, beach;
    std::uint64_t mesh = 0, deck = 0, material = 0;
};
template <class T> void put(T& b, const Surf& s) {
    b.surf_height = static_cast<float>(s.height); b.surf_wavelength = static_cast<float>(s.wavelength); b.surf_speed = static_cast<float>(s.speed);
    b.surf_band = static_cast<float>(s.band); b.surf_reach = static_cast<float>(s.reach); b.surf_foam = static_cast<float>(s.foam);
    b.surf_variation = static_cast<float>(s.variation); b.surf_breakup = static_cast<float>(s.breakup); b.surf_channels = static_cast<float>(s.channels); b.surf_drying = static_cast<float>(s.drying);
}
bool mesh(rn::Renderer& r, std::uint64_t id, const std::vector<jage::schema::Vec3>& p, const std::vector<jage::schema::Vec3>& nn, const std::vector<std::uint32_t>& idx) {
    rn::DynamicMesh* dm = r.dynamic_mesh(id);
    if (dm == nullptr) return false;
    std::vector<jage::schema::Vec2> uv;
    for (const auto& q : p) uv.push_back({q.x / 8, q.z / 8});
    dm->clear();
    (void)dm->set_index_format(rn::IndexFormat::UInt32);
    (void)dm->set_positions(p);
    (void)dm->set_normals(nn);
    (void)dm->set_tangents(std::vector<jage::schema::Vec4>(p.size(), {1, 0, 0, 1}));
    (void)dm->set_uvs(0, uv);
    dm->set_submesh_count(1);
    (void)dm->set_indices(idx, 0);
    return true;
}
e::Entity place(Rig& g, std::uint64_t id) {
    const e::Entity m = g.w.create<Transform, rn::MeshRenderer>();
    g.w.get<rn::MeshRenderer>(m)->mesh.id = rn::Renderer::submesh_id(id, 0);
    g.w.get<rn::MeshRenderer>(m)->material.id = g.material;
    return m;
}
// a sandy beach of `ground` along +x, a still water at y 0 over it (a Lake, or the Ocean), a camera straight down, the sun 40 degrees
// up; with `deck` a deck 0.4 m over the water 4 to 12 m offshore
bool rig(Rig& g, bool ocean, const Surf& s, Ground ground = &plane, bool deck = false, bool validation = false) {
    g.dev = jage::test::create_native_device("water-surf-test", validation, "shore surf rendering");
    if (!g.dev) return false;
    g.r = std::make_unique<rn::Renderer>(*g.dev);
    std::string error;
    if (!g.r->init(error)) return false;
    wa::attach_renderer(*g.r);
    wa::link_water_components();
    rn::link_renderer_components();
    const e::Entity cam = g.w.create<Transform, rn::Camera>();
    g.camera = cam;
    g.w.get<Transform>(cam)->position = {static_cast<float>(kCentreX), 60, 0};
    g.w.get<Transform>(cam)->rotation = {-0.70710678f, 0, 0, 0.70710678f};
    rn::Camera& c = *g.w.get<rn::Camera>(cam);
    c.main = true;
    c.orthographic = true;
    c.ortho_size = static_cast<float>(kHalf);
    c.far_plane = 200;
    const e::Entity sun = g.w.create<Transform, rn::Light>();
    g.sun = sun;
    g.w.get<Transform>(sun)->rotation = {-0.5f, 0.2f, 0, 0.84f};
    g.w.get<rn::Light>(sun)->kind = rn::LightKind::Directional;
    rn::set_reference_intensity(*g.w.get<rn::Light>(sun), 2);
    g.w.get<rn::Light>(sun)->shadows = false;
    rn::RuntimeMaterial m("Lit");
    (void)m.set_color("_BaseColor", {0.52f, 0.47f, 0.36f, 1});
    (void)m.set_float("_Smoothness", 0.15f);
    g.material = g.r->create_material("surf-sand", m);
    g.mesh = g.r->create_mesh("surf-beach");
    constexpr std::uint32_t n = 161;
    std::vector<jage::schema::Vec3> p, nn;
    std::vector<std::uint32_t> idx;
    for (std::uint32_t z = 0; z < n; ++z)
        for (std::uint32_t x = 0; x < n; ++x) {
            const double wx = static_cast<double>(x) - 70, rise = ground(wx + 0.5) - ground(wx - 0.5), len = std::sqrt(1 + rise * rise);
            p.push_back({static_cast<float>(wx), static_cast<float>(ground(wx)), static_cast<float>(z) - 80});
            nn.push_back({static_cast<float>(-rise / len), static_cast<float>(1 / len), 0});
        }
    for (std::uint32_t z = 0; z + 1 < n; ++z)
        for (std::uint32_t x = 0; x + 1 < n; ++x) { const std::uint32_t a = z * n + x, b = a + n; idx.insert(idx.end(), {a, b, a + 1, a + 1, b, b + 1}); }
    if (!mesh(*g.r, g.mesh, p, nn, idx)) return false;
    g.beach = place(g, g.mesh);
    if (deck) {
        g.deck = g.r->create_mesh("surf-deck");
        if (!mesh(*g.r, g.deck, {{-12, 0.4f, -8}, {-4, 0.4f, -8}, {-12, 0.4f, 8}, {-4, 0.4f, 8}}, std::vector<jage::schema::Vec3>(4, {0, 1, 0}), {0, 2, 1, 1, 2, 3})) return false;
        (void)place(g, g.deck);
    }
    if (ocean) {
        g.body = g.w.create<Transform, wa::Ocean>();
        wa::Ocean& o = *g.w.get<wa::Ocean>(g.body);
        o.preset = wa::OceanPreset::Calm;
        o.weather = wa::WeatherLink::Manual;
        put(o, s);
    } else {
        g.body = g.w.create<Transform, wa::Water>();
        g.w.get<Transform>(g.body)->position = {0, -1, 0};
        g.w.get<wa::Water>(g.body)->size = {200, 2, 200};
        put(*g.w.get<wa::Water>(g.body), s);
    }
    return true;
}
void set_surf(Rig& g, const Surf& s) {
    if (wa::Ocean* o = g.w.get<wa::Ocean>(g.body)) put(*o, s);
    if (wa::Water* w = g.w.get<wa::Water>(g.body)) put(*w, s);
}
rn::RenderSettings settings(rn::WaterWeatherTier tier, double presentation = 10) {
    rn::RenderSettings s;
    s.width = kSide;
    s.height = kSide;
    s.time_seconds = presentation;
    s.post = false;
    s.water_weather_tier = tier;
    return s;
}
// the third frame of one moment as RGBA8 (the ground reads the shore field of the frame before), on the water clock's `surface` seconds
bool frame(Rig& g, const rn::RenderSettings& s, double surface, std::vector<std::uint8_t>& px) {
    wa::set_surface_time(g.w, surface);
    std::string error;
    for (int k = 0; k < 3; ++k)
        if (!g.r->render_to_image(g.w, s, px, error)) { std::printf("    render failed: %s\n", error.c_str()); return false; }
    return true;
}
bool frame(Rig& g, rn::WaterWeatherTier tier, double surface, std::vector<std::uint8_t>& px, double presentation = 10) { return frame(g, settings(tier, presentation), surface, px); }
// the frame of `s` at `surface` seconds without surf (height 0) and with it
bool pair(Rig& g, const Surf& s, const rn::RenderSettings& rs, double surface, std::vector<std::uint8_t>& off, std::vector<std::uint8_t>& on) {
    Surf none = s;
    none.height = 0;
    set_surf(g, none);
    if (!frame(g, rs, surface, off)) return false;
    set_surf(g, s);
    return frame(g, rs, surface, on);
}
double luma(const std::vector<std::uint8_t>& px, std::size_t i) { return 0.2126 * px[i * 4] + 0.7152 * px[i * 4 + 1] + 0.0722 * px[i * 4 + 2]; }
// the world x of a column (the image's columns run along +x) and z of a row
double column_x(std::uint32_t col) { return kCentreX + (static_cast<double>(col) + 0.5 - kSide / 2.0) * (2.0 * kHalf / kSide); }
double row_z(std::uint32_t row) { return (static_cast<double>(row) + 0.5 - kSide / 2.0) * (2.0 * kHalf / kSide); }
void finish(Rig& g) {
    (void)g.r->destroy_mesh(g.mesh);
    if (g.deck != 0) (void)g.r->destroy_mesh(g.deck);
    (void)g.r->destroy_material(g.material);
    wa::detach_renderer(*g.r);
}
// the rig's ground as a static heightfield, a sample a metre, which the sampler reads its shore from
void collide(Rig& g, Ground ground) {
    namespace ph = jage::physics;
    ph::link_physics_components();
    const e::Entity field = g.w.create<Transform, ph::Collider>();
    g.w.get<Transform>(field)->position = {10, 0, 0};
    g.w.get<ph::Collider>(field)->shape = ph::ShapeKind::Heightfield;
    ph::ShapeData d;
    d.samples = 160;
    d.spacing = 1;
    for (int z = 0; z < 160; ++z) for (int x = 0; x < 160; ++x) d.heights.push_back(static_cast<float>(ground(10 - 79.5 + x)));
    ph::set_shape_data(g.w, field, d);
    ph::sync(g.w);
}
bool slots(const Rig& g) { return g.dev->capabilities().binding == jage::rhi::BindingModel::TextureSlots; }

// The CPU twin of shore_surf.slang's swash: the wave on the shore at a moment, its reach and the share of the swash's time gone
std::uint32_t surf_hash(std::uint32_t n) {
    n = (n ^ 61u) ^ (n >> 16u);
    n *= 9u;
    n = n ^ (n >> 4u);
    n *= 0x27d4eb2du;
    n = n ^ (n >> 15u);
    return n & 0xFFFFu;
}
double hashf(std::uint32_t n) { return static_cast<double>(surf_hash(n)) / 65535.0; }
double noise(double qx, double qz, std::uint32_t seed) {
    const double ix = std::floor(qx), iz = std::floor(qz);
    double fx = qx - ix, fz = qz - iz;
    fx = fx * fx * (3 - 2 * fx);
    fz = fz * fz * (3 - 2 * fz);
    const auto cx = static_cast<std::uint32_t>(static_cast<std::int32_t>(ix) + 32768), cz = static_cast<std::uint32_t>(static_cast<std::int32_t>(iz) + 32768);
    const std::uint32_t s = seed * 83492791u;
    const auto h = [&](std::uint32_t x, std::uint32_t z) { return hashf((x * 73856093u) ^ (z * 19349663u) ^ s); };
    const double a = h(cx, cz), b = h(cx + 1, cz), d = h(cx, cz + 1), q = h(cx + 1, cz + 1);
    const double lo = a + (b - a) * fx, hi = d + (q - d) * fx;
    return lo + (hi - lo) * fz;
}
double alongshore(double x, double z) { return 0.25 * std::sin(x * 0.0181 + z * 0.0102) + 0.12 * std::sin(-x * 0.0143 + z * 0.0322 + 1.3); }
struct Swash { double front = 0, reach = 0, x = 0; };
Swash swash(const Surf& s, double seconds, double wx, double wz) {
    const double t = seconds * s.speed / s.wavelength + alongshore(wx, wz);
    const double k = std::floor(t);
    const auto n = static_cast<std::uint32_t>(static_cast<std::int64_t>(k));
    Swash o;
    o.x = (t - k) / 0.9;
    o.reach = s.reach * (0.5 + 0.5 * noise(wx / 20 + hashf(n * 2 + 1) * 64, wz / 20 + hashf(n * 2 + 2) * 64, n));
    const double ebb = std::clamp((o.x - 0.6) / 0.4, 0.0, 1.0);
    const double soak = std::min(0.14, 0.6 * s.speed / (0.9 * s.wavelength));
    const double up = std::min(o.x, 0.5);
    o.front = o.x < 0.5 + 0.5 * soak ? o.reach * 4 * up * (1 - up) : o.reach * (1 - ebb * ebb) / 3;
    return o;
}
// the water clock's seconds at which the wave on the shore at (x, z) has run `share` of its swash
double seconds_at(const Surf& s, double share, double wx, double wz, double cycle) { return (cycle + share * 0.9 - alongshore(wx, wz)) * s.wavelength / s.speed; }
// the twin's front along the row at z: the furthest column up the beach its own phase covers
double twin_front(const Surf& s, double seconds, double wz, double origin = 0) {
    double want = 0;
    for (std::uint32_t col = 0; col < kSide; ++col) {
        const double d = column_x(col);
        if (d > 0.5 && d < swash(s, seconds, d + origin, wz).front) want = std::max(want, d);
    }
    return want;
}
}  // namespace

JAGE_TEST(surf, the_depth_and_foam_of_a_lake_follow_the_notch_over_a_slope) {
    Rig g;
    Surf calm;
    calm.height = 0;
    if (!rig(g, false, calm)) return;
    if (!g.w.add(g.body, e::type_id<wa::LakeOutline>())) { JAGE_CHECK(false); finish(g); return; }
    auto& shape = *g.w.get<wa::LakeOutline>(g.body);
    shape.points = {{-28,-20},{-4,-20},{-4,0},{-16,0},{-16,20},{-28,20}, {-24,4},{-20,4},{-20,8},{-24,8}};
    shape.islands = {6};
    auto& body = *g.w.get<wa::Water>(g.body);
    body.foam = 0;
    std::vector<std::uint8_t> bare, foam;
    std::vector<float> depth;
    std::uint32_t width = 0, height = 0;
    JAGE_CHECK(frame(g, rn::WaterWeatherTier::High, 3, bare));
    body.foam = 4;
    JAGE_CHECK(frame(g, rn::WaterWeatherTier::High, 3, foam));
    JAGE_CHECK(wa::read_front_depth(*g.r, depth, width, height));
    finish(g);
    if (depth.size() != kSide * kSide || foam.size() != kSide * kSide * 4 || bare.size() != foam.size()) { JAGE_CHECK(false); return; }
    std::size_t leaks = 0, missed = 0, white = 0;
    for (std::uint32_t r = 0; r < kSide; ++r) for (std::uint32_t c = 0; c < kSide; ++c) {
        const double x = column_x(c), z = row_z(r);
        const auto i = std::size_t{r} * kSide + c;
        const bool island = x > -24 && x < -20 && z > 4 && z < 8;
        const bool wet = x > -28 && x < -4 && std::abs(z) < 20 && (x < -16 || z < 0) && !island;
        const bool front = std::abs(depth[i] - 60) < 0.01f;
        if (!wet && front) ++leaks;
        if (wet && !front) ++missed;
        if (x < -16 && x > -16.75 && z > 1 && z < 19 && luma(foam, i) > luma(bare, i) + 2) ++white;
    }
    std::printf("    outside %zu, missing %zu, foam at the notch %zu\n", leaks, missed, white);
    JAGE_CHECK(leaks == 0 && missed == 0 && white > 0);
}

JAGE_TEST(surf, lake_front_depth_follows_the_crest_and_runup) {
    Rig g;
    const Surf s;
    if (!rig(g, false, s)) return;
    if (slots(g)) { finish(g); return; }
    g.w.get<wa::Water>(g.body)->size = {1200, 2, 1200};
    std::vector<std::uint8_t> px;
    std::vector<float> depth;
    std::uint32_t width = 0, height = 0;
    const auto sample = [&](double t, std::uint32_t col) {
        if (!frame(g, rn::WaterWeatherTier::High, t, px) || !wa::read_front_depth(*g.r, depth, width, height) || width != kSide || height != kSide) return -1000.0;
        return 60.0 - static_cast<double>(depth[kSide / 2 * kSide + col]);
    };
    constexpr std::uint32_t sea = 71, sand = 124;
    const double period = s.wavelength / s.speed;
    const double peak = seconds_at(s, 0, column_x(sea), row_z(kSide / 2), 3) - (s.band - column_x(sea)) / s.speed;
    const double high = sample(peak, sea), low = sample(peak + 0.65 * period, sea);
    auto& lake = *g.w.get<wa::Water>(g.body);
    lake.foam = 0;
    lake.surf_foam = 0;
    lake.clarity = 0.05f;
    lake.deep_color = lake.shallow_color = {0, 0, 0, 1};
    const double time = seconds_at(s, 0.44, 1, 0, 3);
    const double rush = sample(time, sand);
    std::vector<std::uint8_t> dark = px;
    lake.deep_color = lake.shallow_color = {1, 1, 1, 1};
    JAGE_CHECK(frame(g, rn::WaterWeatherTier::High, time, px));
    if (dark.size() != kSide * kSide * 4 || px.size() != dark.size() || depth.size() != kSide * kSide) { finish(g); return; }
    std::uint32_t front = 0, colour = 0;
    for (std::uint32_t col = 0; col < kSide && column_x(col) < 1.9; ++col) {
        const auto i = std::size_t{kSide / 2} * kSide + col;
        if (60.0 - static_cast<double>(depth[i]) > plane(column_x(col))) front = col;
        if (std::fabs(luma(px, i) - luma(dark, i)) > 1) colour = col;
    }
    std::printf("    depth reaches column %u, water colour %u\n", front, colour);
    JAGE_CHECK(front >= sand && colour + 1 >= front && colour <= front + 1);
    const double ebb = sample(seconds_at(s, 1.05, 1, 0, 3), sand);
    finish(g);
    JAGE_CHECK(high > 0.4 && high < 0.75 && low < -0.15 && low > -0.45);
    JAGE_CHECK(rush > kSlope * column_x(sand) && rush < 0.4 && std::fabs(ebb) < 0.02);
}

JAGE_TEST(surf, the_breaker_reaches_the_bank_as_the_sheet_starts) {
    Rig g;
    const Surf s{0.56, 16, 4, 12, 6, 0.82};
    if (!rig(g, false, s)) return;
    if (slots(g)) { finish(g); return; }
    std::vector<std::uint8_t> px;
    std::vector<float> depth;
    std::uint32_t width = 0, height = 0;
    constexpr std::uint32_t row = kSide / 2, breaker = 115, sand = 121;
    const double contact = seconds_at(s, 0, 0, row_z(row), 3);
    const auto level = [&](double offset, std::uint32_t col) {
        if (!frame(g, rn::WaterWeatherTier::High, contact + offset, px) || !wa::read_front_depth(*g.r, depth, width, height) || width != kSide || height != kSide) return -1000.0;
        return 60.0 - static_cast<double>(depth[row * kSide + col]);
    };
    const double early = level(-1.6, breaker), approach = level(-0.25, breaker), arriving = level(-0.06, breaker);
    const double before = level(-0.25, sand), after = level(0.25, sand);
    std::vector<std::uint8_t> foam;
    JAGE_CHECK(frame(g, rn::WaterWeatherTier::High, contact + 0.06, foam));
    g.w.get<wa::Water>(g.body)->surf_foam = 0;
    JAGE_CHECK(frame(g, rn::WaterWeatherTier::High, contact + 0.06, px));
    if (foam.size() != kSide * kSide * 4 || px.size() != foam.size()) { finish(g); return; }
    double offshore = 0, ashore = 0;
    for (std::uint32_t y = row - 4; y <= row + 4; ++y) {
        for (std::uint32_t x = 116; x < 124; ++x) {
            const auto i = std::size_t{y} * kSide + x;
            double& peak = column_x(x) < 0 ? offshore : ashore;
            peak = std::max(peak, luma(foam, i) - luma(px, i));
        }
    }
    std::printf("    foam at contact: offshore %.2f and ashore %.2f of 255\n", offshore, ashore);
    JAGE_CHECK(offshore > 5 && ashore > 5);
    finish(g);
    std::printf("    breaker %.3f to %.3f to %.3f m, first sheet %.3f to %.3f m\n", early, approach, arriving, before, after);
    JAGE_CHECK(early > -0.2 && arriving > 0.07 && arriving > early + 0.05);
    JAGE_CHECK(approach > -0.2 && arriving > approach + 0.03);
    JAGE_CHECK(std::fabs(before) < 0.02 && after > kSlope * column_x(sand));
}

// Three phases of one period put the sheet's front at three distances up the beach, each where the twin puts it within half a metre
// and none beyond the set reach (Low: the sheet alone, no wet sand behind it; no foam, so the sheet's own look is what changes)
JAGE_TEST(surf, the_swash_front_runs_up_and_back_within_the_reach) {
    Surf s{};
    s.foam = 0;
    Rig g;
    if (!rig(g, false, s)) return;
    if (slots(g)) { std::printf("    the device reads no shore field: no surf (manual 37, \"Shore surf\")\n"); finish(g); return; }
    std::vector<std::uint8_t> dry, wet;
    constexpr std::uint32_t row = kSide / 2;
    double fronts[3] = {0, 0, 0};
    const double shares[3] = {0.2, 0.5, 0.75};
    for (int p = 0; p < 3; ++p) {
        const double t = seconds_at(s, shares[p], kCentreX, 0, 7);
        JAGE_CHECK(pair(g, s, settings(rn::WaterWeatherTier::Low), t, dry, wet));
        if (dry.empty() || wet.empty()) return;
        double furthest = 0;
        for (std::uint32_t col = 0; col < kSide; ++col) {
            const std::size_t i = std::size_t{row} * kSide + col;
            if (column_x(col) > 0.5 && std::fabs(luma(wet, i) - luma(dry, i)) > 3) furthest = std::max(furthest, column_x(col));
        }
        const double want = twin_front(s, t, row_z(row));
        fronts[p] = furthest;
        std::printf("    share %.2f of the swash (water clock %.2f s): the front %.2f m up the beach, the twin's %.2f m, the wave's reach %.2f m of %.1f\n", shares[p], t, furthest, want,
                    swash(s, t, want, row_z(row)).reach, s.reach);
        JAGE_CHECK(std::fabs(furthest - want) <= 0.5 && furthest <= s.reach);
    }
    JAGE_CHECK(fronts[1] > fronts[0] + 1 && fronts[0] > fronts[2] + 1 && fronts[2] > 0.5);
    JAGE_CHECK(wa::render_stats(*g.r).shore_fields > 0);
    finish(g);
}

JAGE_TEST(surf, surface_foam_fades_at_the_sand_intersection) {
    Rig g;
    Surf s;
    s.height = 0;
    if (!rig(g, false, s)) return;
    std::vector<std::uint8_t> bare, foam;
    g.w.get<wa::Water>(g.body)->foam = 0;
    JAGE_CHECK(frame(g, rn::WaterWeatherTier::High, 0, bare));
    g.w.get<wa::Water>(g.body)->foam = 2;
    JAGE_CHECK(frame(g, rn::WaterWeatherTier::High, 0, foam));
    finish(g);
    if (bare.size() != kSide * kSide * 4 || foam.size() != bare.size()) return;
    double contact = 0, band = 0;
    for (std::uint32_t row = 10; row < kSide - 10; ++row) {
        for (std::uint32_t col = 0; col < kSide; ++col) {
            // The overhead camera measures the view-depth gap directly.
            const double depth = -plane(column_x(col));
            const auto i = std::size_t{row} * kSide + col;
            const double change = std::fabs(luma(foam, i) - luma(bare, i));
            if (depth > 0 && depth < 0.02) contact = std::max(contact, change);
            if (depth > 0.14 && depth < 0.25) band = std::max(band, change);
        }
    }
    std::printf("    surface foam luma change at contact %.2f and in the band %.2f\n", contact, band);
    JAGE_CHECK(contact < 5 && band > 12);
}

// The foam rides the swash's leading edge up the beach, within 1.5 m behind the twin's front at two moments of the run-up, and on the
// backwash lies as a trail on the sand the sheet just left; beyond the reach it lays none
JAGE_TEST(surf, the_foam_leads_the_swash_and_trails_its_backwash) {
    const Surf s{};
    Rig g;
    if (!rig(g, false, s)) return;
    if (slots(g)) { finish(g); return; }
    Surf bare = s;
    bare.foam = 0;
    std::vector<std::uint8_t> a, b;
    // the mean lift of the foam over 4 m of rows around z 0, per column
    const auto lift = [&](double share, std::vector<double>& out) {
        const double t = seconds_at(s, share, kCentreX, 0, 9);
        set_surf(g, bare);
        if (!frame(g, rn::WaterWeatherTier::High, t, a)) return t;
        set_surf(g, s);
        if (!frame(g, rn::WaterWeatherTier::High, t, b)) return t;
        out.assign(kSide, 0.0);
        for (std::uint32_t row = kSide / 2 - 8; row < kSide / 2 + 8; ++row)
            for (std::uint32_t col = 0; col < kSide; ++col) out[col] += (luma(b, std::size_t{row} * kSide + col) - luma(a, std::size_t{row} * kSide + col)) / 16.0;
        return t;
    };
    std::vector<double> up1, up2, back;
    const double t1 = lift(0.12, up1), t2 = lift(0.3, up2), t3 = lift(0.8, back);
    if (up1.size() != kSide || up2.size() != kSide || back.size() != kSide) return;
    const auto peak = [&](const std::vector<double>& v) {
        std::uint32_t best = 0;
        for (std::uint32_t col = 0; col < kSide; ++col) if (column_x(col) > 0.5 && v[col] > v[best]) best = col;
        return column_x(best);
    };
    const double f1 = twin_front(s, t1, 0), f2 = twin_front(s, t2, 0), f3 = twin_front(s, t3, 0), reach = swash(s, t3, f3, 0).reach;
    const double p1 = peak(up1), p2 = peak(up2);
    double trail = 0, beyond = 0;
    std::uint32_t trail_n = 0, beyond_n = 0;
    for (std::uint32_t col = 0; col < kSide; ++col) {
        const double x = column_x(col);
        if (x > f3 + 0.5 && x < f3 + 0.6 * (reach - f3)) { trail += back[col]; ++trail_n; }
        if (x > reach + 1) { beyond = std::max(beyond, std::fabs(back[col])); ++beyond_n; }
    }
    trail /= std::max(trail_n, 1u);
    std::printf("    run-up: foam peaks at %.2f and %.2f m, the twin's fronts %.2f and %.2f m; backwash: front %.2f m, the trail behind it lifts %.1f of 255, beyond the reach %.2f m at most %.1f\n",
                p1, p2, f1, f2, f3, trail, reach, beyond);
    JAGE_CHECK(p1 > f1 - 1.5 && p1 < f1 + 0.3 && p2 > f2 - 1.5 && p2 < f2 + 0.3 && p2 > p1 + 1);
    JAGE_CHECK(trail_n > 0 && trail >= 2 && beyond_n > 0 && beyond <= 0.5);
    finish(g);
}

// The breaking band foams inside its width and the water offshore of it carries none: the foam's gain changes no bit there, and lifts
// the water inside half the band
JAGE_TEST(surf, the_band_breaks_inside_its_width) {
    const Surf s{};
    Rig g;
    if (!rig(g, false, s)) return;
    if (slots(g)) { finish(g); return; }
    std::vector<std::uint8_t> bare, foam;
    Surf off = s;
    off.foam = 0;
    double inside = 0;
    std::size_t offshore = 0, changed = 0;
    for (const double t : {101.0, 104.5, 108.25}) {
        set_surf(g, off);
        JAGE_CHECK(frame(g, rn::WaterWeatherTier::High, t, bare));
        set_surf(g, s);
        JAGE_CHECK(frame(g, rn::WaterWeatherTier::High, t, foam));
        if (bare.empty() || foam.empty()) return;
        for (std::uint32_t y = 0; y < kSide; ++y)
            for (std::uint32_t col = 0; col < kSide; ++col) {
                const std::size_t i = std::size_t{y} * kSide + col;
                const double x = column_x(col);
                if (x < -1 && x > -0.5 * s.band) inside = std::max(inside, luma(foam, i) - luma(bare, i));
                if (x < -s.band - 0.5) {
                    ++offshore;
                    changed += std::memcmp(&foam[i * 4], &bare[i * 4], 4) != 0 ? 1 : 0;
                }
            }
    }
    std::printf("    the foam lifts the water inside half the band by up to %.1f of 255; offshore of the band's %.1f m %zu of %zu pixels differ\n", inside, s.band, changed, offshore);
    JAGE_CHECK(inside >= 8 && offshore > 1000 && changed == 0);
    finish(g);
}

// The sand the sheet drew back from stays wet and dries over seconds at Medium and High; Low keeps no wet sand
JAGE_TEST(surf, the_wet_sand_dries_over_seconds_and_not_at_low) {
    Surf s{};
    s.foam = 0;
    Rig g;
    if (!rig(g, false, s)) return;
    if (slots(g)) { finish(g); return; }
    constexpr std::uint32_t row = kSide / 2;
    const std::uint32_t col = static_cast<std::uint32_t>(std::lround((5.0 - kCentreX) / (2.0 * kHalf / kSide) + kSide / 2.0 - 0.5));
    const double x = column_x(col), z = row_z(row);
    // a wave that runs well past the point
    double cycle = 11;
    while (cycle < 40 && swash(s, seconds_at(s, 0.5, x, z, cycle), x, z).reach < 8) cycle += 1;
    const Swash on = swash(s, seconds_at(s, 0.5, x, z, cycle), x, z);
    // the sheet leaves the point at this share of the swash; one, two and three seconds later, before the next wave
    const double gone = seconds_at(s, 0.5, x, z, cycle);
    std::vector<std::uint8_t> dry, wet;
    double dark[3] = {0, 0, 0}, low[3] = {0, 0, 0};
    for (int k = 0; k < 3; ++k) {
        const double t = gone + 1.0 + k;
        for (const auto tier : {rn::WaterWeatherTier::High, rn::WaterWeatherTier::Low}) {
            JAGE_CHECK(pair(g, s, settings(tier), t, dry, wet));
            if (dry.empty() || wet.empty()) return;
            const std::size_t i = std::size_t{row} * kSide + col;
            (tier == rn::WaterWeatherTier::High ? dark : low)[k] = luma(dry, i) - luma(wet, i);
        }
    }
    std::printf("    %.2f m up the beach (the wave's reach %.2f m): darker by %.1f, %.1f and %.1f of 255 one, two and three seconds after the sheet drew back; at Low %.1f, %.1f, %.1f\n",
                x, on.reach, dark[0], dark[1], dark[2], low[0], low[1], low[2]);
    JAGE_CHECK(on.reach > x && dark[0] > dark[1] && dark[1] > dark[2] && dark[2] > 1 && dark[0] >= 8);
    JAGE_CHECK(std::fabs(low[0]) <= 1 && std::fabs(low[1]) <= 1 && std::fabs(low[2]) <= 1);
    finish(g);
}

// the wet bed runs out under the water at every break-up: the picture's columns step nowhere between 1 and 2.6 m of depth
JAGE_TEST(surf, the_wet_bed_ends_without_a_line_under_the_water) {
    Rig g;
    Surf s;
    s.foam = 0;
    if (!rig(g, false, s)) return;
    double worst = 0;
    for (const double breakup : {0.0, 0.5, 1.0}) {
        s.breakup = breakup;
        set_surf(g, s);
        std::vector<std::uint8_t> px;
        JAGE_CHECK(frame(g, settings(rn::WaterWeatherTier::High), 20, px));
        if (px.size() < std::size_t{kSide} * kSide * 4) return;
        const auto column = [&](double x) {
            const auto c = static_cast<std::size_t>((x - kCentreX + kHalf) / (2 * kHalf) * kSide);
            double sum = 0;
            for (std::uint32_t row = 0; row < kSide; ++row) for (std::size_t k = 0; k < 3; ++k) sum += px[(std::size_t{row} * kSide + c) * 4 + k];
            return sum / (3.0 * kSide);
        };
        double step = 0, at = 0;
        for (double x = -26; x < -10; x += 0.25) {
            const double here = column(x + 0.375) - column(x - 0.125), beside = 0.5 * (column(x - 0.375) - column(x - 0.875) + column(x + 1.125) - column(x + 0.625));
            if (const double jump = std::fabs(here - beside) / column(x); jump > step) { step = jump; at = x; }
        }
        std::printf("    break-up %.1f: the largest step between columns %.2f percent, at %.2f m of depth\n", breakup, 100 * step, -kSlope * at);
        worst = std::max(worst, step);
    }
    JAGE_CHECK(worst < 0.012);
    wa::detach_renderer(*g.r);
}

// The sand shows through the sheet: a quarter of the way up a sheet without foam at its highest the sand is darker than dry and
// keeps its hue, red over blue within a tenth of the dry sand's
JAGE_TEST(surf, the_sand_shows_through_the_film) {
    Surf s{};
    s.foam = 0;
    Rig g;
    if (!rig(g, false, s)) return;
    if (slots(g)) { finish(g); return; }
    const double t = seconds_at(s, 0.5, kCentreX, 0, 7);
    std::vector<std::uint8_t> dry, wet;
    JAGE_CHECK(pair(g, s, settings(rn::WaterWeatherTier::High), t, dry, wet));
    if (dry.empty() || wet.empty()) return;
    const double front = twin_front(s, t, 0);
    const std::uint32_t col = static_cast<std::uint32_t>(std::lround((0.25 * front - kCentreX) / (2.0 * kHalf / kSide) + kSide / 2.0 - 0.5));
    // the mean of 2 m of rows, so a ripple's glint does not decide it
    double sum[2][3] = {{0, 0, 0}, {0, 0, 0}};
    for (std::uint32_t row = kSide / 2 - 4; row < kSide / 2 + 4; ++row) {
        const std::size_t i = std::size_t{row} * kSide + col;
        for (std::size_t c = 0; c < 3; ++c) { sum[0][c] += dry[i * 4 + c] / 8.0; sum[1][c] += wet[i * 4 + c] / 8.0; }
    }
    const double hue_dry = sum[0][0] / std::max(sum[0][2], 1.0), hue_wet = sum[1][0] / std::max(sum[1][2], 1.0);
    std::printf("    %.2f m up the beach under a sheet to %.2f m: the sand's red %.1f of 255 (dry %.1f), red over blue %.3f (dry %.3f)\n", column_x(col), front, sum[1][0], sum[0][0], hue_wet, hue_dry);
    JAGE_CHECK(front > 4 && sum[1][0] < sum[0][0] - 8 && hue_wet > 0.9 * hue_dry && hue_wet < 1.1 * hue_dry);
    finish(g);
}

// At a shallow viewing angle the last thin film still shows the sand under the crest.
JAGE_TEST(surf, thin_runup_keeps_the_sand_visible_at_a_low_angle) {
    Surf s{};
    s.foam = 0;
    Rig g;
    if (!rig(g, false, s)) return;
    if (slots(g)) { finish(g); return; }
    Transform& view = *g.w.get<Transform>(g.camera);
    view.position = {44.30127f, 25.1f, 0};
    view.rotation = {-0.61237244f, 0.35355339f, -0.35355339f, 0.61237244f};
    g.w.get<rn::Camera>(g.camera)->ortho_size = 8;
    const double t = seconds_at(s, 0.5, 1, 0, 7);
    std::vector<std::uint8_t> dry, wet;
    JAGE_CHECK(pair(g, s, settings(rn::WaterWeatherTier::High), t, dry, wet));
    if (dry.empty() || wet.empty()) { finish(g); return; }
    const double front = twin_front(s, t, 0);
    // The camera looks down 30 degrees from uphill, centred 1 m up the beach.
    constexpr double projected = 0.5 - 0.8660254 * kSlope;
    double base = 0, film = 0;
    for (std::uint32_t col = 0; col < kSide; ++col) {
        const double x = 1 + ((col + 0.5) * 16 / kSide - 8) / projected;
        if (x < front - 1 || x > front - 0.5) continue;
        for (std::size_t row = kSide / 2 - 8; row < kSide / 2 + 8; ++row) {
            const std::size_t i = row * kSide + col;
            base += luma(dry, i);
            film += luma(wet, i);
        }
    }
    const double retained = film / std::max(base, 1.0);
    std::printf("    half a metre behind the %.2f m front the film keeps %.1f percent of the dry sand's luma\n", front, retained * 100);
    JAGE_CHECK(front > 4 && base > 0 && retained > 0.90 && retained < 0.99);
    double cycle = 11;
    while (cycle < 40 && swash(s, seconds_at(s, 0.56, 5, 0, cycle), 5, 0).reach < 8) cycle += 1;
    const double drying = seconds_at(s, 0.56, 5, 0, cycle);
    JAGE_CHECK(pair(g, s, settings(rn::WaterWeatherTier::Medium), drying, dry, wet));
    if (dry.empty() || wet.empty()) { finish(g); return; }
    double shade = 0;
    std::size_t samples = 0;
    for (std::uint32_t col = 0; col < kSide; ++col) {
        const double x = 1 + ((col + 0.5) * 16 / kSide - 8) / projected;
        for (std::uint32_t row = kSide / 2 - 8; row < kSide / 2 + 8; ++row) {
            const double z = (row + 0.5) * 16 / kSide - 8;
            const auto back = swash(s, drying, x, z);
            if (x < back.front + 2 || x > back.front + 3 || x > back.reach - 0.5) continue;
            const std::size_t i = std::size_t{row} * kSide + col;
            shade += luma(dry, i) - luma(wet, i);
            ++samples;
        }
    }
    const double mean = shade / static_cast<double>(std::max<std::size_t>(samples, 1));
    std::printf("    drying sand behind the return: %zu samples darker by %.2f of 255\n", samples, mean);
    JAGE_CHECK(samples > 20 && mean >= 8);
    finish(g);
}

// Lit's alpha clip under the swash: the prepass clips at the uv the film shifted, as the forward pass does, so a frame whose prepass
// fills the scene's depth is the frame of the prepass's own buffer, byte for byte (unshifted, the prepass kept texels the forward pass discards).
JAGE_TEST(surf, a_clipped_ground_is_clipped_alike_in_the_prepass_under_the_swash) {
    Surf s{};
    s.foam = 0;  // the film alone shifts the sand
    Rig g;
    if (!rig(g, false, s)) return;
    if (slots(g)) { finish(g); return; }
    // sand in squares of 3.4 cm, every second one cut out: the film's shift of centimetres moves a pixel into the square beside it
    constexpr std::uint32_t kStripes = 32;
    const std::uint64_t stripes = g.r->create_texture("surf-stripes", kStripes, kStripes, rn::TextureFormat::RGBA8, true, false);
    std::vector<rn::Color32> texels(std::size_t{kStripes} * kStripes);
    for (std::uint32_t y = 0; y < kStripes; ++y) for (std::uint32_t x = 0; x < kStripes; ++x) texels[std::size_t{y} * kStripes + x] = rn::Color32{255, 255, 255, static_cast<std::uint8_t>(((x + y) & 1u) != 0 ? 255 : 0)};
    JAGE_CHECK(g.r->runtime_texture(stripes)->set_pixels32(texels) && g.r->apply_texture(stripes));
    rn::RuntimeMaterial* sand = g.r->runtime_material(g.material);
    JAGE_CHECK(sand != nullptr && sand->set_texture("_BaseMap", rn::Renderer::texture_reference(stripes)) && sand->set_vector("_BaseMap_ST", {7.3f, 7.3f, 0, 0}) && sand->set_float("_AlphaClip", 1) && sand->set_float("_Cutoff", 0.5f));
    // red rock 2 m under the beach, seen through the cuts: a prepass that kept a texel the forward pass cuts would hide it
    rn::RuntimeMaterial red("Lit");
    (void)red.set_color("_BaseColor", {0.9f, 0.05f, 0.05f, 1});
    const std::uint64_t rock_material = g.r->create_material("surf-rock", red), rock = g.r->create_mesh("surf-rock");
    JAGE_CHECK(mesh(*g.r, rock, {{-70, -9, -80}, {90, 7, -80}, {-70, -9, 80}, {90, 7, 80}}, std::vector<jage::schema::Vec3>(4, {-0.0995f, 0.995f, 0}), {0, 2, 1, 1, 2, 3}));
    g.w.get<rn::MeshRenderer>(place(g, rock))->material.id = rock_material;
    rn::RenderSettings rs = settings(rn::WaterWeatherTier::High);
    rs.msaa = 1;
    rs.depth_normals_prepass = true;
    const double t = seconds_at(s, 0.5, kCentreX, 0, 7);
    std::vector<std::uint8_t> filled, own;
    // the shore field takes its heights from this ground's own depth, whose cuts follow the film: a cell settles in the fourth frame, so the first moment is left out
    JAGE_CHECK(frame(g, rs, t, filled) && frame(g, rs, t, filled) && g.r->stats().prepass_fills_depth == rn::prepass_depth_proven(g.dev->capabilities().backend));
    rs.prepass_depth = false;
    // the water's frames alternate between two states and a moment is three frames: the second moment after has the first one's state
    JAGE_CHECK(frame(g, rs, t, own) && frame(g, rs, t, own) && !g.r->stats().prepass_fills_depth);
    // the first path once more: what differs here comes from the frames between, not from the prepass
    std::vector<std::uint8_t> again;
    rs.prepass_depth = true;
    JAGE_CHECK(frame(g, rs, t, again) && frame(g, rs, t, again));
    std::size_t differing = 0;
    std::size_t later = 0, x0 = kSide, y0 = kSide, x1 = 0, y1 = 0;
    int most = 0;
    for (std::size_t i = 0; i < filled.size() && i < own.size() && i < again.size(); ++i) {
        differing += again[i] != own[i] ? 1u : 0u;
        if (filled[i] == again[i]) continue;
        const std::size_t x = i / 4 % kSide, y = i / 4 / kSide;
        ++later;
        x0 = std::min(x0, x); x1 = std::max(x1, x); y0 = std::min(y0, y); y1 = std::max(y1, y);
        most = std::max(most, std::abs(int{filled[i]} - int{again[i]}));
    }
    if (later != 0) std::printf("    the first path's two frames differ by up to %d in %zu,%zu to %zu,%zu\n", most, x0, y0, x1, y1);
    // the cuts over the dry beach show the rock
    std::size_t rock_pixels = 0;
    for (std::size_t i = 0; i + 3 < own.size(); i += 4) rock_pixels += own[i] > 2 * own[i + 1] + 20 ? 1u : 0u;
    std::printf("    a sheet to %.2f m, the rock in %zu pixels: %zu of %zu bytes differ between the scene's depth and the prepass's own, %zu between the first path's two frames\n", twin_front(s, t, 0), rock_pixels, differing, filled.size(), later);
    JAGE_CHECK(!filled.empty() && filled.size() == own.size() && again.size() == own.size() && differing == 0 && later == 0 && twin_front(s, t, 0) > 4 && rock_pixels > 1000);
    (void)g.r->destroy_mesh(rock);
    (void)g.r->destroy_material(rock_material);
    (void)g.r->destroy_texture(stripes);
    finish(g);
}

// The foam texture: a density leaves that share of the lace and of the bubbles (each tenth of the values holds a tenth of the texels
// within half a hundredth), the tile closes at its seam, and each level halves the one over it down to one texel
JAGE_TEST(surf, the_foam_texture_is_even_and_tiles) {
    const std::vector<jage::assets::Image> mips = wa::detail::shore_foam_mips();
    JAGE_CHECK(mips.size() == 10 && mips[0].width == 512 && mips[0].height == 512 && mips[9].width == 1 && !mips[0].srgb);
    if (mips.empty() || mips[0].width != 512 || mips[0].pixels.size() != std::size_t{512} * 512 * 4) return;
    const std::vector<std::uint8_t>& px = mips[0].pixels;
    double worst = 0;
    for (std::size_t c = 0; c < 2; ++c) {
        std::size_t bins[10] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
        for (std::size_t i = 0; i < std::size_t{512} * 512; ++i) ++bins[std::min<std::size_t>(px[i * 4 + c] * 10u / 256u, 9)];
        for (const std::size_t n : bins) worst = std::max(worst, std::fabs(static_cast<double>(n) / (512.0 * 512.0) - 0.1));
    }
    // the step across the seam against the step between neighbours everywhere, over the four channels
    double seam = 0, step = 0;
    for (std::size_t y = 0; y < 512; ++y)
        for (std::size_t c = 0; c < 4; ++c) {
            seam += std::abs(px[(y * 512 + 511) * 4 + c] - px[(y * 512) * 4 + c]) + std::abs(px[(511 * 512 + y) * 4 + c] - px[y * 4 + c]);
            for (std::size_t x = 0; x + 1 < 512; ++x) step += std::abs(px[(y * 512 + x + 1) * 4 + c] - px[(y * 512 + x) * 4 + c]) + std::abs(px[((x + 1) * 512 + y) * 4 + c] - px[(x * 512 + y) * 4 + c]);
        }
    seam /= 512.0 * 4 * 2;
    step /= 512.0 * 511 * 4 * 2;
    std::printf("    a tenth of the values holds a tenth of the texels within %.4f; the step across the seam %.2f of 255, between neighbours %.2f\n", worst, seam, step);
    JAGE_CHECK(worst <= 0.005 && seam <= 1.5 * step);
}

// The surf runs on the water clock: two presentation times on one water clock draw the same bits (a lake alone, whose ripples run on
// the water clock too), another water clock other bits
JAGE_TEST(surf, the_surf_runs_on_the_water_clock) {
    const Surf s{};
    Rig g;
    if (!rig(g, false, s)) return;
    std::vector<std::uint8_t> a, b, c;
    JAGE_CHECK(frame(g, rn::WaterWeatherTier::High, 52.5, a, 10) && frame(g, rn::WaterWeatherTier::High, 52.5, b, 731.25) && frame(g, rn::WaterWeatherTier::High, 54.0, c, 10));
    std::size_t moved = 0;
    for (std::size_t i = 0; i < a.size() && a.size() == c.size(); ++i) moved += a[i] != c[i] ? 1 : 0;
    std::printf("    the same water clock at 10 s and 731.25 s: %s; 1.5 s on along the water clock %zu bytes differ\n", a == b ? "the same bits" : "different bits", moved);
    JAGE_CHECK(!a.empty() && a == b && moved > 1000);
    finish(g);
}

// Surf 0 is the frame without surf: the other five values change no bit, on a lake and on the ocean
JAGE_TEST(surf, surf_zero_changes_no_bit) {
    for (const bool ocean : {false, true}) {
        Surf base;
        base.height = 0;
        Rig g;
        if (!rig(g, ocean, base)) return;
        std::vector<std::uint8_t> a, b;
        JAGE_CHECK(frame(g, rn::WaterWeatherTier::High, 33, a));
        const Surf other{0, 13, 9, 40, 30, 3};
        set_surf(g, other);
        JAGE_CHECK(frame(g, rn::WaterWeatherTier::High, 33, b));
        std::printf("    %s: surf 0 with the other values changed draws %s\n", ocean ? "the ocean" : "a lake", a == b ? "the same bits" : "other bits");
        JAGE_CHECK(!a.empty() && a == b);
        finish(g);
    }
}

JAGE_TEST(surf, the_shore_walk_covers_the_picture_and_its_filters_after_a_pan) {
    Rig g;
    const Surf s{};
    if (!rig(g, false, s)) return;
    if (slots(g)) { finish(g); return; }
    const auto check = [&](bool ground, double x, double z, bool low) {
        rn::ShoreSurfFrame::Field area;
        std::vector<float> field;
        JAGE_CHECK(wa::read_shore_field(*g.r, g.camera.id(), ground, area, field));
        if (area.cell <= 0) return;
        const auto n = static_cast<std::size_t>(std::lround(area.extent / area.cell));
        JAGE_CHECK(n > 0 && field.size() == n * n * 4);
        if (field.size() != n * n * 4) return;
        const double cell = static_cast<double>(area.cell);
        const double margin = 8 * cell + 2 * std::max(1.0, 2 * s.height);
        std::size_t skipped = 0, missing = 0, sea = 0;
        unsigned sides = 0;
        for (std::size_t i = 0; i < n * n; ++i) {
            const double dx = area.corner[0] + (static_cast<double>(i % n) + 0.5) * cell - x;
            const double dz = area.corner[1] + (static_cast<double>(i / n) + 0.5) * cell - z;
            const double beyond = std::max(std::abs(dx), std::abs(dz)) - kHalf;
            const float distance = field[4 * i + 1];
            if (distance < 0 && distance > -2048 && beyond <= 0) ++sea;
            if (distance != 8192) continue;
            ++skipped;
            if (beyond <= margin) ++missing;
            if (beyond < margin + cell) sides |= std::abs(dx) > std::abs(dz) ? (dx < 0 ? 1u : 2u) : (dz < 0 ? 4u : 8u);
        }
        std::printf("    %s: %zu sea cells, %zu walks skipped, %zu inside the margin, sides %u\n", ground ? "retained" : "current", sea, skipped, missing, sides);
        JAGE_CHECK(sea > 0 && missing == 0);
        JAGE_CHECK(low ? skipped == 0 : skipped > 0 && sides == 15u);
    };
    std::vector<std::uint8_t> px;
    JAGE_CHECK(frame(g, rn::WaterWeatherTier::Low, 33, px));
    check(false, kCentreX, 0, true);
    JAGE_CHECK(frame(g, rn::WaterWeatherTier::High, 33, px));
    check(false, kCentreX, 0, false);
    g.w.get<Transform>(g.camera)->position = {-6, 60, 12};
    std::string error;
    JAGE_CHECK(g.r->render_to_image(g.w, settings(rn::WaterWeatherTier::High), px, error));
    check(true, -6, 12, false);
    check(false, -6, 12, false);
    finish(g);
}

// On the same connected sand bank only the taller wave reaches the crest and the far slope.
JAGE_TEST(surf, a_short_wave_turns_on_the_slope_before_the_crest) {
    const auto bank = [](double x) {
        if (x < 0) return plane(x);
        return 0.1 * x + 1.45 * std::max(0.0, 1.0 - std::abs(x - 4.0) / 3.0);
    };
    Surf s{};
    s.foam = 0;
    Rig g;
    if (!rig(g, false, s, bank)) return;
    if (slots(g)) { finish(g); return; }
    const double t = seconds_at(s, 0.5, 4, 0, 7);
    std::vector<std::uint8_t> dry, wet;
    for (double height : {1.0, 1.8}) {
        s.height = height;
        JAGE_CHECK(pair(g, s, settings(rn::WaterWeatherTier::Low), t, dry, wet));
        if (dry.empty() || wet.empty()) { finish(g); return; }
        double foot = 0, crest = 0, lee = 0;
        for (std::uint32_t row = kSide / 2 - 4; row < kSide / 2 + 4; ++row) {
            for (std::uint32_t col = 0; col < kSide; ++col) {
                const double x = column_x(col);
                const std::size_t i = std::size_t{row} * kSide + col;
                const double change = std::fabs(luma(wet, i) - luma(dry, i));
                if (x > 1.25 && x < 2.0) foot = std::max(foot, change);
                if (x > 3.75 && x < 4.25) crest = std::max(crest, change);
                if (x > 5.0 && x < 6.0) lee = std::max(lee, change);
            }
        }
        std::printf("    %.1f m wave on sand bank: foot %.2f crest %.2f lee %.2f of 255\n", height, foot, crest, lee);
        JAGE_CHECK(foot > 8);
        if (height == 1.0) JAGE_CHECK(crest < 1 && lee < 1);
        else JAGE_CHECK(crest > 8 && lee > 8);
    }
    finish(g);
}

// A low ridge admits the wave but stops the return in the hollow, even on its flat floor.
JAGE_TEST(surf, backwash_cannot_climb_out_of_a_hollow) {
    const Ground bank = [](double x) {
        if (x < 0) return plane(x);
        if (x < 2) return 0.35 * x;
        if (x < 3) return 0.7 - 0.45 * (x - 2);
        return 0.25 + 0.1 * std::max(0.0, x - 5);
    };
    Surf s{};
    s.foam = 0;
    s.height = 2.5;
    s.reach = 28;
    constexpr std::uint32_t row = kSide / 2, col = 136;
    const double x = column_x(col), z = row_z(row);
    double cycle = 7;
    while (cycle < 40 && swash(s, seconds_at(s, 0.5, x, z, cycle), x, z).reach < 20) cycle += 1;
    for (const Ground ground : {&plane, bank}) {
        Rig g;
        if (!rig(g, false, s, ground)) return;
        if (slots(g)) { finish(g); return; }
        std::vector<std::uint8_t> dry, wet;
        for (const double phase : {0.5, 0.72}) {
            const double t = seconds_at(s, phase, x, z, cycle);
            JAGE_CHECK(pair(g, s, settings(rn::WaterWeatherTier::Low), t, dry, wet));
            if (dry.empty() || wet.empty()) { finish(g); return; }
            const std::size_t i = std::size_t{row} * kSide + col;
            const double change = std::fabs(luma(wet, i) - luma(dry, i));
            std::printf("    %s at %.2f m, phase %.2f: film changes luma by %.2f of 255\n", ground == bank ? "hollow" : "slope", x, phase, change);
            JAGE_CHECK(ground == bank && phase > 0.5 ? change < 1 : change > 8);
        }
        finish(g);
    }
}

// The swash reaches only ground joined to the sea: a deck 0.4 m over the water and a hollow behind a dune higher than the swash's cap
// keep every bit at three phases, while the beach before the dune takes the sheet
JAGE_TEST(surf, a_deck_and_a_hollow_behind_a_dune_stay_dry) {
    const Surf s{};
    Rig g;
    if (!rig(g, false, s, &dune, true)) return;
    if (slots(g)) { finish(g); return; }
    std::vector<std::uint8_t> dry, wet;
    std::size_t deck = 0, deck_changed = 0, hollow = 0, hollow_changed = 0;
    double beach = 0;
    const double shares[3] = {0.2, 0.5, 0.8};
    for (int p = 0; p < 3; ++p) {
        const double t = seconds_at(s, shares[p], 1, 0, 5);
        JAGE_CHECK(pair(g, s, settings(rn::WaterWeatherTier::High), t, dry, wet));
        if (dry.empty() || wet.empty()) return;
        for (std::uint32_t row = 0; row < kSide; ++row)
            for (std::uint32_t col = 0; col < kSide; ++col) {
                const std::size_t i = std::size_t{row} * kSide + col;
                const double x = column_x(col), z = row_z(row);
                const bool differs = std::memcmp(&dry[i * 4], &wet[i * 4], 4) != 0;
                if (x > -11.5 && x < -4.5 && std::fabs(z) < 7.5) { ++deck; deck_changed += differs ? 1 : 0; }
                if (x > 7.5 && x < 10.5) { ++hollow; hollow_changed += differs ? 1 : 0; }
                if (p == 1 && x > 0.3 && x < 1.5 && std::fabs(z) < 4) beach = std::max(beach, std::fabs(luma(wet, i) - luma(dry, i)));
            }
    }
    std::printf("    the deck: %zu of %zu pixels differ; the hollow behind the dune: %zu of %zu; the beach before it changes by up to %.1f of 255\n", deck_changed, deck, hollow_changed, hollow, beach);
    JAGE_CHECK(deck > 1000 && deck_changed == 0 && hollow > 1000 && hollow_changed == 0 && beach >= 8);
    finish(g);
}

// Each surf program draws its surf: flow field, wake field and low surface detail in all eight forms change the frame with surf and
// show the field, the wake and the detail they stand for; a device that reads no shore field draws none of them (manual 37)
JAGE_TEST(surf, every_surf_program_draws_the_surf) {
    const Surf s{};
    Rig g;
    if (!rig(g, false, s)) return;
    wa::FlowField field;
    field.min = {-100, -100};
    field.max = {100, 100};
    field.width = field.height = 50;
    field.cells.assign(2500, wa::FlowCell{0.4f, 0.1f, 0.0f});
    std::vector<std::uint8_t> off, on;
    for (std::uint32_t v = 0; v < 8; ++v) {
        if ((v & 1u) != 0) JAGE_CHECK(wa::set_flow_field(g.w, g.body, field));
        else wa::clear_flow_field(g.w, g.body);
        wa::clear_wakes(g.w);
        if ((v & 2u) != 0) wa::submit_wake(g.w, wa::steady_wake(-20, 0, 80, 3.6f, 0.15f, 60, 10, 30, 6, 0.85f, 0.6f));
        rn::RenderSettings rs = settings(rn::WaterWeatherTier::High);
        rs.water_surface_detail = (v & 4u) != 0 ? rn::WaterSurfaceDetail::Low : rn::WaterSurfaceDetail::Full;
        JAGE_CHECK(pair(g, s, rs, seconds_at(s, 0.4, kCentreX, 0, 3), off, on));
        if (off.empty() || on.empty()) return;
        const wa::RenderStats st = wa::render_stats(*g.r);
        std::size_t bytes = 0;
        for (std::size_t i = 0; i < off.size() && i < on.size(); ++i) bytes += off[i] != on[i] ? 1u : 0u;
        std::printf("    program %u (flow %u, wake %u, low detail %u): the surf changes %zu bytes\n", 8 + v, v & 1u, (v >> 1) & 1u, (v >> 2) & 1u, bytes);
        JAGE_CHECK(((v & 1u) != 0) == (st.flow_fields > 0) && ((v & 2u) != 0) == (st.wake_levels > 0) && ((v & 4u) != 0) == (st.surface_detail == 1));
        JAGE_CHECK(slots(g) ? bytes == 0 && st.shore_fields == 0 : bytes > 1000);
    }
    finish(g);
}

// The shore field's fill and flood read no parameter block, its other passes do: a validating device reports no binding
JAGE_TEST(surf, the_shore_passes_bind_only_the_buffers_their_entries_read) {
    const Surf s{};
    Rig g;
    if (!rig(g, false, s, &plane, false, true)) return;
    const jage::test::RhiErrors errors;
    std::vector<std::uint8_t> off, on;
    JAGE_CHECK(pair(g, s, settings(rn::WaterWeatherTier::High), seconds_at(s, 0.4, kCentreX, 0, 3), off, on));
    std::printf("%s", errors.text().c_str());
    JAGE_CHECK(errors.text().empty() && (slots(g) || wa::render_stats(*g.r).shore_fields > 0));
    finish(g);
}

namespace {
float beach_height(std::int64_t qx, std::int64_t, const void*) { return static_cast<float>(kSlope * (static_cast<double>(qx) - 64.0)); }
std::uint8_t sand(std::int64_t, std::int64_t, const void*) { return 0; }
// the world terrain's beach rising along +x from the still-water line at x 64 of a chunk of 128 m under a Lake at y 0, from straight down
// over x 74, z 64 at Low, the third frame; with `graph_dir` through a Lit surface graph written there that hands one sand layer on
enum class Cover { None, Actor, Deck };
bool terrain_frame(jage::rhi::Device& dev, const Surf& s, double surface, std::vector<std::uint8_t>& px, const std::string& graph_dir = {}, Cover cover = Cover::None, std::vector<float>* front = nullptr, double centre = kCentreX, double half = kHalf, rn::WaterWeatherTier tier = rn::WaterWeatherTier::Low, bool banks = true) {
    std::string error;
    rn::Renderer rnd(dev);
    if (!rnd.init(error)) return false;
    wa::attach_renderer(rnd);
    wa::link_water_components();
    rn::link_renderer_components();
    jage::scene::WorldTerrain t;
    t.set = true; t.samples = 129; t.base = -10; t.quantum = 1.0 / 1024.0; t.layers = {"sand"};
    jage::scene::WorldGrid grid;
    grid.cell = 128; grid.count_x = 1; grid.count_z = 1;
    jage::terrain::WorldTiles tiles;
    if (!tiles.open_function(t, grid, &beach_height, nullptr, error)) { std::printf("    terrain: %s\n", error.c_str()); wa::detach_renderer(rnd); return false; }
    tiles.set_quads(&sand, nullptr);
    jage::terrain::TerrainMaterial m;
    m.color = {0.52f, 0.47f, 0.36f, 1};
    if (!graph_dir.empty()) {
        namespace sg = jage::shadergraph;
        namespace j = jage::core::json;
        sg::Graph g = sg::new_graph("surf-terrain", sg::TargetMaterial::Lit);
        std::string surface_node, base;
        if (!sg::add_node(g, "TerrainSurface", 0, 0, j::Value(j::Object{}), surface_node, error)) return false;
        for (const std::string& b : g.fragment_blocks) if (g.find_node(b)->setting("descriptor") == "SurfaceDescription.BaseColor") base = b;
        if (!sg::connect(g, surface_node, 0, base, 0, error)) return false;
        j::Object file;
        file.emplace_back("shader", j::Value("ShaderGraph"));
        file.emplace_back("graph", j::Value("surf-terrain.shadergraph.json"));
        file.emplace_back("properties", j::Value(j::Object{}));
        if (!jage::platform::write_text(jage::platform::join(graph_dir, "surf-terrain.shadergraph.json"), g.write()) ||
            !jage::platform::write_text(jage::platform::join(graph_dir, "surf-terrain.material.json"), j::write(j::Value(std::move(file))))) return false;
        jage::terrain::TerrainLayer layer;
        layer.albedo.width = layer.albedo.height = 32;
        layer.albedo.format = jage::assets::PixelFormat::RGBA8;
        layer.albedo.pixels.resize(32u * 32u * 4u);
        for (std::size_t i = 0; i < layer.albedo.pixels.size(); i += 4) { layer.albedo.pixels[i] = 190; layer.albedo.pixels[i + 1] = 182; layer.albedo.pixels[i + 2] = 160; layer.albedo.pixels[i + 3] = 255; }
        layer.tile_x = layer.tile_z = 16.0f;
        m.layers.push_back(std::move(layer));
        m.compression = jage::terrain::LayerCompression::None;
        m.surface_material = "surf-terrain.material.json";
        m.assets_dir = graph_dir;
    }
    bool ok = false;
    {
        std::unique_ptr<jage::terrain::TerrainRenderer> terrain = jage::terrain::TerrainRenderer::create(rnd, tiles.terrain(), tiles.grid(), 1, m, error);
        jage::terrain::RenderTile tile;
        if (terrain != nullptr && tiles.bake(0, 0, tile, error) && terrain->add(std::move(tile), error)) {
            e::World w;
            const e::Entity cam = w.create<Transform, rn::Camera>();
            w.get<Transform>(cam)->position = {static_cast<float>(64 + centre), cover == Cover::Deck ? 25.f : 60.f, 64};
            w.get<Transform>(cam)->rotation = {-0.70710678f, 0, 0, 0.70710678f};
            rn::Camera& c = *w.get<rn::Camera>(cam);
            c.main = true; c.orthographic = true; c.ortho_size = static_cast<float>(half); c.far_plane = 200;
            const e::Entity sun = w.create<Transform, rn::Light>();
            w.get<Transform>(sun)->rotation = {-0.5f, 0.2f, 0, 0.84f};
            w.get<rn::Light>(sun)->kind = rn::LightKind::Directional;
            rn::set_reference_intensity(*w.get<rn::Light>(sun), 2);
            w.get<rn::Light>(sun)->shadows = false;
            const e::Entity lake = w.create<Transform, wa::Water>();
            w.get<Transform>(lake)->position = {64, -1, 64};
            w.get<wa::Water>(lake)->size = {200, 2, 200};
            put(*w.get<wa::Water>(lake), s);
            if (cover != Cover::None) {
                const bool deck = cover == Cover::Deck;
                const float left = deck ? 48.f : 65.f, right = deck ? 61.f : 67.f, y = deck ? 0.4f : 1.9f, radius = deck ? 8.f : 1.f;
                const auto top = rnd.create_mesh("surf-actor");
                if (!mesh(rnd, top, {{left, y, 64 - radius}, {right, y, 64 - radius}, {left, y, 64 + radius}, {right, y, 64 + radius}},
                          std::vector<jage::schema::Vec3>(4, {0, 1, 0}), {0, 2, 1, 1, 2, 3})) return false;
                const e::Entity body = w.create<Transform, rn::MeshRenderer>();
                auto& mesh_renderer = *w.get<rn::MeshRenderer>(body);
                mesh_renderer.mesh.id = rn::Renderer::submesh_id(top, 0);
                mesh_renderer.material.id = rnd.create_material("surf-actor", rn::RuntimeMaterial("Lit"));
            }
            w.advance_tick();
            wa::set_surface_time(w, surface);
            rnd.set_wet_surfaces_packed(banks);
            rn::RenderSettings rs = settings(cover == Cover::Deck ? rn::WaterWeatherTier::Medium : tier);
            rs.scene_clipmap = rn::SceneClipmapTier::Off;
            ok = true;
            for (int k = 0; k < 3 && ok; ++k) ok = rnd.render_to_image(w, rs, px, error);
            if (ok && front != nullptr) {
                std::uint32_t width = 0, height = 0;
                ok = wa::read_front_depth(rnd, *front, width, height) && width == kSide && height == kSide;
            }
        }
        if (!ok) std::printf("    terrain frame: %s\n", error.c_str());
    }
    wa::detach_renderer(rnd);
    return ok;
}
}  // namespace

JAGE_TEST(surf, a_surf_crest_stays_under_a_low_deck_over_terrain) {
    const auto dev = jage::test::create_native_device("water-surf-deck", false, "low deck over terrain");
    if (!dev || dev->capabilities().binding == jage::rhi::BindingModel::TextureSlots) return;
    Surf s{};
    s.height = 1.1;
    Surf calm = s;
    calm.height = 0;
    const double t = seconds_at(s, 0, 52, 64, 3) - (s.band + 12) / s.speed;
    std::vector<std::uint8_t> bare, crest;
    JAGE_CHECK(terrain_frame(*dev, calm, t, bare, {}, Cover::Deck));
    std::vector<float> depths;
    JAGE_CHECK(terrain_frame(*dev, s, t, crest, {}, Cover::Deck, &depths));
    if (bare.empty() || crest.empty() || depths.size() != kSide * kSide) return;
    double deck = 0, waves = 0, peak = -100, sea = -100;
    for (std::uint32_t row = 0; row < kSide; ++row) {
        for (std::uint32_t col = 0; col < kSide; ++col) {
            const double x = column_x(col), z = std::fabs(row_z(row));
            if (x < -14 || x > -6) continue;
            const auto i = std::size_t{row} * kSide + col;
            const double delta = std::fabs(luma(bare, i) - luma(crest, i));
            if (z < 5) { deck = std::max(deck, delta); peak = std::max(peak, 25.0 - static_cast<double>(depths[i])); }
            if (z > 10) sea = std::max(sea, 25.0 - static_cast<double>(depths[i]));
            if (z > 10) waves = std::max(waves, delta);
        }
    }
    std::printf("    surf luma change on the deck %.2f of 255, open water %.2f\n", deck, waves);
    std::printf("    highest crest under deck %.3f m, open water %.3f m\n", peak, sea);
    JAGE_CHECK(deck < 1 && waves > 8 && peak < 0.4 && sea > 0.4);
}

JAGE_TEST(surf, an_opaque_actor_does_not_cut_a_hole_in_terrain_swash) {
    const auto dev = jage::test::create_native_device("water-surf-actor", false, "terrain under an actor");
    if (!dev || dev->capabilities().binding == jage::rhi::BindingModel::TextureSlots) return;
    Surf s{};
    s.foam = 0;
    const double t = seconds_at(s, 0.5, 68, 64, 7);
    std::vector<std::uint8_t> bare, actor;
    JAGE_CHECK(terrain_frame(*dev, s, t, bare));
    JAGE_CHECK(terrain_frame(*dev, s, t, actor, {}, Cover::Actor));
    if (bare.empty() || actor.empty()) return;
    double visible = 0, behind = 0;
    for (std::uint32_t row = kSide / 2 - 3; row < kSide / 2 + 3; ++row) {
        for (std::uint32_t col = 0; col < kSide; ++col) {
            const double x = column_x(col);
            const std::size_t i = std::size_t{row} * kSide + col;
            const double delta = std::abs(luma(actor, i) - luma(bare, i));
            if (x > 1.25 && x < 2.75) visible = std::max(visible, delta);
            if (x > 3.5 && x < 6.0) behind = std::max(behind, delta);
        }
    }
    std::printf("    actor luma change %.2f of 255, exposed sand behind the actor %.2f\n", visible, behind);
    JAGE_CHECK(visible > 5 && behind < 1);
}

// Up close, the sand beyond the reach is as bare with a full surf as without one, in every phase of the wave
JAGE_TEST(surf, the_sand_beyond_the_reach_carries_no_foam) {
    const std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("water-surf-dry-sand", false, "the dry sand");
    if (!dev || dev->capabilities().binding == jage::rhi::BindingModel::TextureSlots) return;
    const Surf s{};
    Surf none = s;
    none.height = 0;
    constexpr double half = 1.5;
    const double centre = s.reach + 1 + half;
    for (const double share : {0.2, 0.5, 0.75}) {
        const double t = seconds_at(s, share, 64 + centre, 64, 7);
        std::vector<std::uint8_t> bare, surf;
        JAGE_CHECK(terrain_frame(*dev, none, t, bare, {}, Cover::None, nullptr, centre, half) && terrain_frame(*dev, s, t, surf, {}, Cover::None, nullptr, centre, half));
        if (bare.size() != std::size_t{kSide} * kSide * 4 || surf.size() != bare.size()) return;
        std::size_t foam = 0;
        for (std::size_t i = 0; i < surf.size(); i += 4) foam += std::memcmp(&bare[i], &surf[i], 4) != 0 ? 1 : 0;
        std::printf("    share %.2f: %zu of %zu pixels of dry sand differ\n", share, foam, surf.size() / 4);
        JAGE_CHECK(foam == 0);
    }
}

// The world terrain takes the swash as Lit does: three phases put the sheet's front on the terrain where the twin puts it within half
// a metre, and the terrain beyond the reach keeps its bits
JAGE_TEST(surf, the_world_terrain_takes_the_swash) {
    const std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("water-surf-terrain", false, "the terrain's swash");
    if (!dev) return;
    if (dev->capabilities().binding == jage::rhi::BindingModel::TextureSlots) { std::printf("    the device reads no shore field: no surf\n"); return; }
    Surf s{};
    s.foam = 0;
    Surf none = s;
    none.height = 0;
    constexpr std::uint32_t row = kSide / 2;
    double fronts[3] = {0, 0, 0};
    std::size_t beyond = 0;
    const double shares[3] = {0.2, 0.5, 0.75};
    for (int p = 0; p < 3; ++p) {
        const double t = seconds_at(s, shares[p], 64 + kCentreX, 64, 7);
        std::vector<std::uint8_t> dry, wet;
        JAGE_CHECK(terrain_frame(*dev, none, t, dry) && terrain_frame(*dev, s, t, wet));
        if (dry.size() != std::size_t{kSide} * kSide * 4 || wet.size() != dry.size()) return;
        double furthest = 0;
        for (std::uint32_t col = 0; col < kSide; ++col) {
            const std::size_t i = std::size_t{row} * kSide + col;
            if (column_x(col) > 0.5 && std::fabs(luma(wet, i) - luma(dry, i)) > 3) furthest = std::max(furthest, column_x(col));
        }
        for (std::uint32_t y = 0; y < kSide; ++y)
            for (std::uint32_t col = 0; col < kSide; ++col)
                if (column_x(col) > s.reach + 1) beyond += std::memcmp(&dry[(std::size_t{y} * kSide + col) * 4], &wet[(std::size_t{y} * kSide + col) * 4], 4) != 0 ? 1 : 0;
        const double want = twin_front(s, t, 64 + row_z(row), 64);
        fronts[p] = furthest;
        std::printf("    share %.2f: the front on the terrain %.2f m up the beach, the twin's %.2f m\n", shares[p], furthest, want);
        JAGE_CHECK(std::fabs(furthest - want) <= 0.5);
    }
    std::printf("    beyond the reach %zu pixels differ\n", beyond);
    JAGE_CHECK(fronts[1] > fronts[0] + 1 && fronts[0] > fronts[2] + 1 && fronts[2] > 0.5 && beyond == 0);
}

namespace {
// The coast's still at 320 x 180, Medium, with the surf on the Ocean or on the Lake at 48.83 m, or without (height 0)
bool coast_still(bool lake, bool surf, jage::assets::Image& img, double clock = 40) {
    wa::CaptureOptions o;
    o.scene = wa::AcceptanceScene::Coast;
    o.tier = wa::OceanTier::Medium;
    o.width = 320;
    o.height = 180;
    o.timing_frames = 0;
    o.surf_time = clock;
    o.surf_lake = lake;
    // Across the bay's 1 in 10 beach, a quarter wavelength spans two blocks of eight pixels.
    o.view = true;
    o.eye[0] = 78; o.eye[1] = 92; o.eye[2] = 80;
    o.target[0] = 48; o.target[1] = 49; o.target[2] = 80;
    if (!surf) o.surf_height = 0;
    const jage::test::TempDir out_dir("water-surf-coast", false);
    o.out_dir = out_dir.path();
    o.tag = std::string(lake ? "lake" : "ocean") + (surf ? "-surf" : "-calm");
    std::vector<wa::CaptureShot> shots;
    std::string error;
    if (!wa::capture_open_sea(o, shots, error) || shots.empty()) { std::printf("    capture: %s\n", error.c_str()); return false; }
    std::vector<std::uint8_t> bytes;
    return jage::platform::read_file(shots[0].path, bytes) && jage::assets::decode_png(bytes, img, error);
}
}  // namespace

// A world terrain that draws through a surface graph takes the swash as the built-in surface does, with no node for it: three
// phases put the sheet's front where the twin puts it within half a metre, and the terrain beyond the reach keeps its bits
JAGE_TEST(surf, a_terrain_surface_graph_takes_the_swash) {
    const std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("water-surf-terrain-graph", false, "the swash on a terrain surface graph");
    if (!dev) return;
    if (dev->capabilities().binding == jage::rhi::BindingModel::TextureSlots) { std::printf("    the device reads no shore field: no surf\n"); return; }
    const jage::test::TempDir dir("water-surf-terrain-graph", true);
    Surf s{};
    s.foam = 0;
    Surf none = s;
    none.height = 0;
    constexpr std::uint32_t row = kSide / 2;
    double fronts[3] = {0, 0, 0};
    std::size_t beyond = 0;
    const double shares[3] = {0.2, 0.5, 0.75};
    for (int p = 0; p < 3; ++p) {
        const double t = seconds_at(s, shares[p], 64 + kCentreX, 64, 7);
        std::vector<std::uint8_t> dry, wet;
        JAGE_CHECK(terrain_frame(*dev, none, t, dry, dir.path()) && terrain_frame(*dev, s, t, wet, dir.path()));
        if (dry.size() != std::size_t{kSide} * kSide * 4 || wet.size() != dry.size()) return;
        double furthest = 0;
        for (std::uint32_t col = 0; col < kSide; ++col) {
            const std::size_t i = std::size_t{row} * kSide + col;
            if (column_x(col) > 0.5 && std::fabs(luma(wet, i) - luma(dry, i)) > 3) furthest = std::max(furthest, column_x(col));
        }
        for (std::uint32_t y = 0; y < kSide; ++y)
            for (std::uint32_t col = 0; col < kSide; ++col)
                if (column_x(col) > s.reach + 1) beyond += std::memcmp(&dry[(std::size_t{y} * kSide + col) * 4], &wet[(std::size_t{y} * kSide + col) * 4], 4) != 0 ? 1 : 0;
        const double want = twin_front(s, t, 64 + row_z(row), 64);
        fronts[p] = furthest;
        std::printf("    share %.2f: the front on the graph's terrain %.2f m up the beach, the twin's %.2f m\n", shares[p], furthest, want);
        JAGE_CHECK(std::fabs(furthest - want) <= 0.5);
    }
    std::printf("    beyond the reach %zu pixels differ\n", beyond);
    JAGE_CHECK(fronts[1] > fronts[0] + 1 && fronts[0] > fronts[2] + 1 && fronts[2] > 0.5 && beyond == 0);
}

// A calm Ocean and a Lake at its level over one beach draw one surf: the sand above the Ocean's waves changes alike within 2 of 255
// in 99 of 100 changed pixels, and of the water pixels either surf changes 8 in 10 both change, at three phases
JAGE_TEST(surf, a_calm_ocean_and_a_lake_draw_one_surf) {
    const Surf s{};
    Rig sea, lake;
    if (!rig(sea, true, s) || !rig(lake, false, s)) return;
    if (slots(lake)) { finish(sea); finish(lake); return; }
    std::size_t ground = 0, alike = 0, either = 0, both = 0;
    for (const double share : {0.2, 0.45, 0.7}) {
        const double t = seconds_at(s, share, kCentreX, 0, 13);
        std::vector<std::uint8_t> o0, o, l0, l;
        JAGE_CHECK(pair(sea, s, settings(rn::WaterWeatherTier::High), t, o0, o) && pair(lake, s, settings(rn::WaterWeatherTier::High), t, l0, l));
        if (o.size() != l.size() || o0.size() != o.size() || l0.size() != o.size() || o.empty()) return;
        for (std::uint32_t row = 0; row < kSide; ++row)
            for (std::uint32_t col = 0; col < kSide; ++col) {
                const std::size_t i = std::size_t{row} * kSide + col;
                const double x = column_x(col);
                int lift_o = 0, lift_l = 0, gap = 0;
                for (std::size_t c = 0; c < 3; ++c) {
                    const int a = o[i * 4 + c] - o0[i * 4 + c], b = l[i * 4 + c] - l0[i * 4 + c];
                    lift_o = std::max(lift_o, std::abs(a));
                    lift_l = std::max(lift_l, std::abs(b));
                    gap = std::max(gap, std::abs(a - b));
                }
                if (x > 3 && std::max(lift_o, lift_l) > 4) { ++ground; alike += gap <= 2 ? 1 : 0; }
                if (x < -3 && (lift_o > 4 || lift_l > 4)) { ++either; both += lift_o > 4 && lift_l > 4 ? 1 : 0; }
            }
    }
    const double share = ground == 0 ? 0.0 : static_cast<double>(alike) / static_cast<double>(ground);
    const double overlap = either == 0 ? 0.0 : static_cast<double>(both) / static_cast<double>(either);
    std::printf("    the sand: %zu pixels the surf changes, %zu alike: %.3f; the water: %zu changed by either surf, %zu by both: %.3f\n", ground, alike, share, either, both, overlap);
    JAGE_CHECK(ground > 2000 && share >= 0.99 && either > 2000 && overlap >= 0.8);
    finish(sea);
    finish(lake);
}

// On the beach a Lake at 48.83 m shows the Ocean's surf, whose rough sea moves its foam some pixels on the screen: either surf
// lifts the picture as much (within 15 percent) and in the same blocks of 8, where the lake's surf of three seconds later does not
JAGE_TEST(surf, a_lake_at_the_sea_level_shows_the_oceans_surf) {
    const std::unique_ptr<jage::rhi::Device> dev = jage::test::create_native_device("water-surf-coast", false, "the coast's surf");
    if (!dev) return;
    if (dev->capabilities().binding == jage::rhi::BindingModel::TextureSlots) { std::printf("    the device reads no shore field: no surf\n"); return; }
    jage::assets::Image oc, oc0, lk, lk0, late, late0;
    JAGE_CHECK(coast_still(false, true, oc) && coast_still(false, false, oc0) && coast_still(true, true, lk) && coast_still(true, false, lk0) && coast_still(true, true, late, 43) && coast_still(true, false, late0, 43));
    if (oc.pixels.empty() || oc.pixels.size() != lk.pixels.size() || oc.pixels.size() != oc0.pixels.size() || lk.pixels.size() != lk0.pixels.size() || late.pixels.size() != oc.pixels.size() || late0.pixels.size() != oc.pixels.size()) return;
    constexpr std::size_t kBlock = 8;
    const std::size_t across = (oc.width + kBlock - 1) / kBlock;
    const auto cover = [&](const jage::assets::Image& with, const jage::assets::Image& without) {
        std::vector<std::size_t> blocks(across * ((oc.height + kBlock - 1) / kBlock), 0);
        for (std::size_t i = 0; i < with.pixels.size() / 4; ++i) {
            int lift = 0;
            for (std::size_t c = 0; c < 3; ++c) lift = std::max(lift, std::abs(with.pixels[i * 4 + c] - without.pixels[i * 4 + c]));
            // the lift itself: rain and haze before the beach take the same share of it everywhere
            blocks[i / oc.width / kBlock * across + i % oc.width / kBlock] += static_cast<std::size_t>(lift);
        }
        return blocks;
    };
    const auto together = [](const std::vector<std::size_t>& a, const std::vector<std::size_t>& b) {
        std::size_t both = 0, either = 0;
        for (std::size_t k = 0; k < a.size(); ++k) { both += std::min(a[k], b[k]); either += std::max(a[k], b[k]); }
        return either == 0 ? 0.0 : static_cast<double>(both) / static_cast<double>(either);
    };
    const auto o = cover(oc, oc0), l = cover(lk, lk0), later = cover(late, late0);
    const std::size_t ocean = std::accumulate(o.begin(), o.end(), std::size_t{0}), lake = std::accumulate(l.begin(), l.end(), std::size_t{0});
    const double ratio = ocean == 0 ? 0.0 : static_cast<double>(lake) / static_cast<double>(ocean), same = together(o, l), moved = together(o, later);
    std::printf("    the surf lifts the picture by %zu steps on the Ocean, %zu on the Lake (%.3f); in the same blocks %.3f, with the Lake three seconds later %.3f\n", ocean, lake, ratio, same, moved);
    JAGE_CHECK(ocean > 10000 && ratio >= 0.85 && ratio <= 1.0 / 0.85 && same >= 0.7 && moved < same - 0.1);
}

// The height WaterSampler gives is the drawn surface's: the pre-pass depth over the beach and offshore, at each tier, with every wave
// the same and with waves in sets and channels, across the clock's 256 s and the sets' eight periods
JAGE_TEST(surf, the_sampler_gives_the_drawn_height) {
    for (const double look : {0.0, 1.0}) {
        Surf s{1, 24, 4, 14, 10, 1};
        s.variation = s.channels = s.breakup = look;
        Rig g;
        if (!rig(g, false, s)) return;
        if (slots(g)) { finish(g); return; }
        collide(g, &plane);
        std::vector<std::uint8_t> px;
        std::vector<float> depth;
        std::uint32_t width = 0, height = 0;
        for (const auto tier : {rn::WaterWeatherTier::Low, rn::WaterWeatherTier::Medium, rn::WaterWeatherTier::High}) {
            double worst = 0, sum = 0, highest = -10;
            std::size_t count = 0, apart = 0;
            // six periods of 6 s in steps of 1.7 s, the ends of the sets' eight periods and of the clock's 256 s
            for (const double t : {100.0, 101.7, 103.4, 105.1, 106.8, 108.5, 47.99, 48.01, 255.99, 256.01, 86400.5}) {
                if (!frame(g, tier, t, px) || !wa::read_front_depth(*g.r, depth, width, height) || width != kSide || height != kSide) { JAGE_CHECK(false); finish(g); return; }
                for (std::uint32_t row = 60; row < 260; row += 10)
                    for (std::uint32_t col = 20; col < 200; col += 3) {
                        const double drawn = 60.0 - static_cast<double>(depth[row * kSide + col]);
                        wa::SurfaceSample at;
                        if (!wa::sample_water(g.w, {static_cast<float>(column_x(col)), 0, static_cast<float>(row_z(row))}, 600, 60, at)) { JAGE_CHECK(false); finish(g); return; }
                        const double gap = std::fabs(drawn - static_cast<double>(at.height));
                        worst = std::max(worst, gap);
                        highest = std::max(highest, static_cast<double>(at.height));
                        sum += gap * gap;
                        ++count;
                        apart += gap > 0.1 ? 1 : 0;
                    }
            }
            const double rms = std::sqrt(sum / static_cast<double>(count));
            std::printf("    look %.0f tier %d: %zu points, rms %.4f m, worst %.3f m, %zu apart by over 0.1 m, highest %.2f m\n", look, static_cast<int>(tier), count, rms, worst, apart, highest);
            // Low's field and mesh are half as fine across a crest's front
            JAGE_CHECK(rms < 0.04 && apart * (tier == rn::WaterWeatherTier::Low ? 25u : 50u) < count && highest > 0.4);
        }
        finish(g);
    }
}

namespace {
// a map of `side` x `side` texels over the square of 60 m around the origin, `value` of a texel's place, named by the rig's water
void expose(Rig& g, std::uint64_t asset, std::uint32_t side, const std::function<double(double, double)>& value) {
    wa::ExposureTexels t{side, side, {}};
    for (std::uint32_t z = 0; z < side; ++z)
        for (std::uint32_t x = 0; x < side; ++x) t.values.push_back(static_cast<std::uint8_t>(std::lround(255 * std::clamp(value((x + 0.5) / side * 120 - 60, (z + 0.5) / side * 120 - 60), 0.0, 1.0))));
    JAGE_CHECK(wa::bind_surf_exposure(asset, std::move(t)));
    const auto name = [&](auto& body) { body.surf_exposure.id = asset; body.surf_exposure_min = {-60, -60}; body.surf_exposure_max = {60, 60}; };
    if (wa::Ocean* o = g.w.get<wa::Ocean>(g.body)) name(*o);
    if (wa::Water* w = g.w.get<wa::Water>(g.body)) name(*w);
}
void unname(Rig& g) {
    if (wa::Ocean* o = g.w.get<wa::Ocean>(g.body)) o->surf_exposure.id = 0;
    if (wa::Water* w = g.w.get<wa::Water>(g.body)) w->surf_exposure.id = 0;
}
}  // namespace

// The surf exposure map: the drawn water is as near to the sampler's from the open side of a beach into its lee as without a map (Low's coarser
// mesh leaves a few places apart where the sea's own waves ride on the surf), the lee lies flat, and a map of ones is no map to the bit
JAGE_TEST(surf, an_exposure_map_scales_the_drawn_wave_as_the_sampler) {
    Surf s{1, 24, 4, 14, 10, 1};
    s.variation = s.channels = s.breakup = 1;
    for (const bool ocean : {false, true}) {
        Rig g;
        if (!rig(g, ocean, s)) return;
        if (slots(g)) { finish(g); return; }
        collide(g, &plane);
        std::vector<std::uint8_t> px, plain, ones;
        std::vector<float> depth;
        std::uint32_t width = 0, height = 0;
        for (const auto tier : {rn::WaterWeatherTier::Low, rn::WaterWeatherTier::High}) {
            unname(g);
            const bool drawn = frame(g, tier, 103.4, plain);
            expose(g, 43001, 8, [](double, double) { return 1.0; });
            JAGE_CHECK(drawn && frame(g, tier, 103.4, ones) && plain == ones);
            double rms[2] = {0, 0}, open[2] = {10, -10}, lee[2] = {10, -10};
            std::size_t count = 0, apart[2] = {0, 0};
            const auto gaps = [&](std::size_t mapped) {
                double sum = 0;
                count = 0;
                for (const double t : {100.0, 101.7, 103.4, 105.1, 106.8, 108.5}) {
                    if (!frame(g, tier, t, px) || !wa::read_front_depth(*g.r, depth, width, height) || width != kSide || height != kSide) return false;
                    for (std::uint32_t row = 20; row < 300; row += 8)
                        for (std::uint32_t col = 20; col < 200; col += 3) {
                            wa::SurfaceSample at;
                            const double z = row_z(row), level = 60.0 - static_cast<double>(depth[row * kSide + col]);
                            if (!wa::sample_water(g.w, {static_cast<float>(column_x(col)), 0, static_cast<float>(z)}, 600, 60, at)) return false;
                            const double gap = std::fabs(level - static_cast<double>(at.height));
                            sum += gap * gap;
                            ++count;
                            apart[mapped] += gap > 0.1 ? 1u : 0u;
                            double* side = mapped == 0 ? nullptr : z < -15 ? open : z > 15 ? lee : nullptr;
                            if (side != nullptr) { side[0] = std::min(side[0], level); side[1] = std::max(side[1], level); }
                        }
                }
                rms[mapped] = std::sqrt(sum / static_cast<double>(count));
                return true;
            };
            unname(g);
            const bool whole = gaps(0);
            expose(g, 43002, 40, [](double, double z) { return 0.5 - z / 24; });
            if (!whole || !gaps(1)) { JAGE_CHECK(false); finish(g); return; }
            std::printf("    %s tier %d: %zu points, rms %.4f m, %zu apart by over 0.1 m, without a map %.4f m and %zu; the water moves over %.2f m in the open and %.2f m in the lee\n", ocean ? "sea" : "lake",
                        static_cast<int>(tier), count, rms[1], apart[1], rms[0], apart[0], open[1] - open[0], lee[1] - lee[0]);
            JAGE_CHECK(rms[1] < 0.05 && rms[1] <= rms[0] * 1.05 && apart[1] <= apart[0] + apart[0] / 20 && open[1] - open[0] > 0.4 && lee[1] - lee[0] < (ocean ? 0.3 : 0.05));
        }
        finish(g);
    }
}

// A sandbar whose crest breaks the surface: in the open the surf closes a ring of foam around it, in the lee it is the bar of a water without surf
JAGE_TEST(surf, a_sandbar_in_the_lee_has_no_ring_of_surf) {
    const Ground bar = [](double x) { return 0.35 - 0.0016 * x * x; };
    Surf s{1, 24, 4, 14, 10, 1};
    s.variation = s.channels = s.breakup = 0.5;
    Rig g;
    if (!rig(g, true, s, bar)) return;
    if (slots(g)) { finish(g); return; }
    std::vector<std::uint8_t> off, open, lee;
    for (const auto tier : {rn::WaterWeatherTier::Low, rn::WaterWeatherTier::High}) {
        unname(g);
        JAGE_CHECK(pair(g, s, settings(tier), 104, off, open));
        expose(g, 43003, 64, [](double, double) { return 0.0; });
        JAGE_CHECK(frame(g, tier, 104, lee));
        std::size_t ring = 0, left = 0;
        for (std::size_t i = 0; i < off.size() / 4; ++i) {
            ring += luma(open, i) > luma(off, i) + 20 ? 1 : 0;
            left += std::fabs(luma(lee, i) - luma(off, i)) > 4 ? 1 : 0;
        }
        std::printf("    tier %d: of %zu pixels the open bar's surf brightens %zu, the lee differs from no surf at %zu\n", static_cast<int>(tier), off.size() / 4, ring, left);
        JAGE_CHECK(ring > off.size() / 4 / 50 && left < off.size() / 4 / 1000);
        if (const char* folder = std::getenv("JAGE_SURF_STILLS"))
            for (const auto& [px, name] : {std::pair{&open, "open"}, std::pair{&lee, "lee"}}) {
                jage::assets::Image img;
                img.width = img.height = kSide;
                img.pixels = *px;
                JAGE_CHECK(jage::platform::write_file(std::string(folder) + "/bar-" + name + (tier == rn::WaterWeatherTier::Low ? "-low.png" : "-high.png"), jage::assets::encode_png(img)));
            }
    }
    finish(g);
}

// Bug: on a mesh beach the wave ended in a jagged step where the ground under the water left the picture. A low camera over a steep bed looks
// straight at the beach, the bed under the near water out of view, the waterline in it: the drawn height there is the sampler's
JAGE_TEST(surf, the_wave_goes_on_where_the_ground_leaves_the_picture) {
    const Ground steep = [](double x) { return (x < 0 ? 0.6 : 0.1) * x; };
    constexpr double kReach = 30, kFov = 58, kPitch = 12, kYaw = 90, kTurn = 3.14159265358979 / 180;
    const jage::schema::Vec3 eye{-14, 3.5f, 20};
    const Surf s{1, 24, 4, 14, 10, 1};
    // the view looks along -z, turned towards the beach and down
    const double cp = std::cos(kPitch * kTurn), sp = std::sin(kPitch * kTurn), cy = std::cos(kYaw * kTurn), sy = std::sin(kYaw * kTurn), half = std::tan(0.5 * kFov * kTurn);
    const double ahead[3] = {sy * cp, -sp, -cy * cp}, right[3] = {cy, 0, sy}, up[3] = {sy * sp, cp, -cy * sp};
    for (const auto tier : {rn::WaterWeatherTier::Low, rn::WaterWeatherTier::High}) {
        std::size_t count = 0, apart = 0;
        double worst = 0;
        for (const double t : {100.0, 101.7, 103.4, 105.1}) {
            Rig g;
            if (!rig(g, false, s, steep)) return;
            if (slots(g)) { finish(g); return; }
            collide(g, steep);
            const double hp = -0.5 * kPitch * kTurn, hy = -0.5 * kYaw * kTurn;
            g.w.get<Transform>(g.camera)->position = eye;
            g.w.get<Transform>(g.camera)->rotation = {static_cast<float>(std::cos(hy) * std::sin(hp)), static_cast<float>(std::sin(hy) * std::cos(hp)), static_cast<float>(-std::sin(hy) * std::sin(hp)), static_cast<float>(std::cos(hy) * std::cos(hp))};
            rn::Camera& c = *g.w.get<rn::Camera>(g.camera);
            c.orthographic = false;
            c.fov = static_cast<float>(kFov);
            std::vector<std::uint8_t> px;
            std::vector<float> depth;
            std::uint32_t width = 0, height = 0;
            if (!frame(g, tier, t, px) || !wa::read_front_depth(*g.r, depth, width, height) || width != kSide || height != kSide) { JAGE_CHECK(false); finish(g); return; }
            for (std::uint32_t row = 0; row < kSide; row += 5)
                for (std::uint32_t col = 0; col < kSide; col += 5) {
                    const double d = static_cast<double>(depth[row * kSide + col]);
                    if (d <= 0 || d > kReach) continue;
                    const double nx = (2.0 * (col + 0.5) / kSide - 1) * half, ny = (1 - 2.0 * (row + 0.5) / kSide) * half;
                    double p[3];
                    for (int k = 0; k < 3; ++k) p[k] = static_cast<double>(k == 0 ? eye.x : k == 1 ? eye.y : eye.z) + d * (ahead[k] + nx * right[k] + ny * up[k]);
                    if (p[0] > -1 || std::hypot(p[0] - static_cast<double>(eye.x), p[2] - static_cast<double>(eye.z)) > kReach) continue;
                    wa::SurfaceSample at;
                    if (!wa::sample_water(g.w, {static_cast<float>(p[0]), 0, static_cast<float>(p[2])}, 600, 60, at)) { JAGE_CHECK(false); finish(g); return; }
                    // the ground under the point, seen from the eye, lies under the picture's lower edge
                    const double g0 = p[0] - static_cast<double>(eye.x), g1 = steep(p[0]) - static_cast<double>(eye.y), g2 = p[2] - static_cast<double>(eye.z);
                    const bool out = g0 * up[0] + g1 * up[1] + g2 * up[2] < -half * (g0 * ahead[0] + g1 * ahead[1] + g2 * ahead[2]);
                    if (!out) continue;
                    const double gap = std::fabs(p[1] - static_cast<double>(at.height));
                    worst = std::max(worst, gap);
                    ++count;
                    apart += gap > 0.1 ? 1 : 0;
                }
            finish(g);
        }
        std::printf("    tier %d: %zu points over ground out of the picture, %zu apart from the sampler by over 0.1 m, worst %.3f m\n", static_cast<int>(tier), count, apart, worst);
        JAGE_CHECK(count > 500 && apart * 25 < count);
    }
}

// Keep the beach in the frame so the shore field can find the waterline.
JAGE_TEST(surf, a_wave_before_the_sun_is_lit_under_its_crest) {
    const Ground beach = [](double x) { return (x < 0 ? 0.24 : 0.1) * x; };
    constexpr double kTurn = 3.14159265358979 / 180, kFov = 50, kPitch = 22;
    constexpr int kBins = 10;
    const jage::schema::Vec3 eye{7, 5, 0};
    const auto turned = [](double yaw, double pitch) {
        const double hp = -0.5 * pitch * kTurn, hy = -0.5 * yaw * kTurn;
        return jage::schema::Quat{static_cast<float>(std::cos(hy) * std::sin(hp)), static_cast<float>(std::sin(hy) * std::cos(hp)), static_cast<float>(-std::sin(hy) * std::sin(hp)), static_cast<float>(std::cos(hy) * std::cos(hp))};
    };
    for (const auto tier : {rn::WaterWeatherTier::Low, rn::WaterWeatherTier::High}) {
        double most[2] = {0, 0};
        for (int high = 0; high < 2; ++high) {
            const Surf s{high != 0 ? 2.0 : 1.0, 24, 4, 14, 10, 0};
            Rig g;
            if (!rig(g, false, s, beach)) return;
            if (slots(g)) { finish(g); return; }
            g.w.get<Transform>(g.camera)->position = eye;
            g.w.get<Transform>(g.camera)->rotation = turned(-90, kPitch);
            rn::Camera& c = *g.w.get<rn::Camera>(g.camera);
            c.orthographic = false;
            c.fov = static_cast<float>(kFov);
            g.w.get<Transform>(g.sun)->rotation = turned(90, 30);
            double sum[kBins] = {}, count[kBins] = {};
            rn::RenderSettings rs = settings(tier);
            rs.msaa = 1;
            for (const double t : {100.0, 101.0, 102.0, 103.0, 104.0, 105.0}) {
                std::vector<float> px[2];
                std::string error;
                wa::set_surface_time(g.w, t);
                for (int lit = 0; lit < 2; ++lit) {
                    g.w.get<wa::Water>(g.body)->scatter = lit != 0 ? 1.0f : 0.0f;
                    for (int k = 0; k < 3; ++k)
                        if (!g.r->render_to_float(g.w, rs, px[lit], error)) { JAGE_CHECK(false); finish(g); return; }
                }
                std::vector<float> depth;
                std::uint32_t width = 0, height = 0;
                if (!wa::read_front_depth(*g.r, depth, width, height) || width != kSide || height != kSide || px[0].size() != px[1].size() || px[0].size() != std::size_t{kSide} * kSide * 4) { JAGE_CHECK(false); finish(g); return; }
                // Reconstruct height and offshore distance from the water depth looking along -x.
                const double half = std::tan(0.5 * kFov * kTurn), cp = std::cos(kPitch * kTurn), sp = std::sin(kPitch * kTurn);
                const auto at = [&](std::uint32_t row, std::uint32_t col, double& offshore) {
                    const double d = static_cast<double>(depth[row * kSide + col]), ny = (1 - 2.0 * (row + 0.5) / kSide) * half;
                    offshore = d * (cp + ny * sp) - static_cast<double>(eye.x);
                    return d <= 0 ? -100.0 : static_cast<double>(eye.y) + d * (ny * cp - sp);
                };
                for (std::uint32_t row = 1; row + 1 < kSide; ++row)
                    for (std::uint32_t col = 0; col < kSide; col += 3) {
                        double off = 0, off_up = 0;
                        const double y = at(row, col, off), y_up = at(row - 1, col, off_up);
                        // the wave's face towards the beach, inside the breaking band
                        if (off < 2 || off > s.band || off_up > off + 1 || y_up - y < 0.04 * (off_up - off) || y_up <= y) continue;
                        const double amplitude = s.height * (0.4 + 0.6 * std::sqrt(off / s.band)), share = (y / amplitude + 0.35);
                        const std::size_t i = (row * kSide + col) * 4;
                        const int bin = std::clamp(static_cast<int>(share * kBins), 0, kBins - 1);
                        sum[bin] += static_cast<double>(px[1][i + 1] - px[0][i + 1]);
                        count[bin] += 1;
                    }
            }
            finish(g);
            int best = 0;
            std::printf("    %s, a wave of %.0f m: the green its scatter adds from foot to crest", std::string(rn::water_weather_tier_name(tier)).c_str(), s.height);
            for (int b = 0; b < kBins; ++b) {
                JAGE_CHECK(count[b] > 20);
                sum[b] /= std::max(count[b], 1.0);
                std::printf(" %.4f (%.0f)", sum[b], count[b]);
                if (sum[b] > sum[best]) best = b;
            }
            most[high] = sum[best];
            const double foot = (sum[0] + sum[1]) / 2;
            std::printf(", the most in tenth %d\n", best + 1);
            JAGE_CHECK(most[high] > 0.03 && best >= 6 && sum[kBins - 1] < 0.95 * most[high] && foot < 0.4 * most[high]);
        }
        JAGE_CHECK(most[1] < 1.5 * most[0]);
    }
}

// A scene origin 1 km from the authored one: the pre-pass draws the sampler's heights, and the picture is the one the authored origin
// gives of the same ground, the swash, the wet sand and the foam included
JAGE_TEST(surf, a_moved_origin_draws_the_same_surf) {
    namespace geo = jage::core::geo;
    const jage::core::Vec3d authored = geo::to_ecef({54.5, 10.5, 0});
    const geo::GeodesicDirect east = geo::geodesic_direct(54.5, 10.5, 60, 1000);
    const jage::core::Vec3d moved = geo::to_ecef({east.lat2, east.lon2, 0});
    std::vector<std::vector<std::uint8_t>> shown[2];
    jage::core::Vec3d step{};
    for (const int k : {0, 1}) {
        Rig g;
        if (!rig(g, false, Surf{1, 24, 4, 14, 10, 1})) return;
        if (slots(g)) { finish(g); return; }
        const jage::core::Vec3d& at = k == 0 ? moved : authored;
        const e::Entity o = g.w.create<jage::scene::SceneOrigin>();
        g.w.get<jage::scene::SceneOrigin>(o)->frame_ecef = {authored.x, authored.y, authored.z};
        g.w.get<jage::scene::SceneOrigin>(o)->ecef = {at.x, at.y, at.z};
        if (k == 0) {
            collide(g, &plane);
            step = wa::ocean_at(g.w, 600, 60, false).phase_offset;
        } else {
            e::Query q(g.w, e::QueryDesc{{e::type_id<Transform>()}, {}, {}, {}, false});
            for (e::ChunkView& v : q.chunks())
                for (Transform& t : v.get<Transform>()) { t.position.x += static_cast<float>(step.x); t.position.z += static_cast<float>(step.z); }
        }
        for (const double t : {100.0, 101.7, 103.4, 105.1}) {
            std::vector<std::uint8_t> px;
            if (!frame(g, rn::WaterWeatherTier::High, t, px)) { JAGE_CHECK(false); finish(g); return; }
            shown[k].push_back(px);
            if (k != 0) continue;
            std::vector<float> depth;
            std::uint32_t width = 0, height = 0;
            JAGE_CHECK(wa::read_front_depth(*g.r, depth, width, height) && width == kSide && height == kSide);
            if (depth.size() != std::size_t{kSide} * kSide) { finish(g); return; }
            double sum = 0;
            int count = 0;
            for (std::uint32_t row = 60; row < 260; row += 10)
                for (std::uint32_t col = 20; col < 200; col += 3) {
                    wa::SurfaceSample s;
                    JAGE_CHECK(wa::sample_water(g.w, {static_cast<float>(column_x(col)), 0, static_cast<float>(row_z(row))}, 600, 60, s));
                    const double gap = 60.0 - static_cast<double>(depth[row * kSide + col]) - static_cast<double>(s.height);
                    sum += gap * gap;
                    ++count;
                }
            std::printf("    %.1f s: the drawn height is within %.4f m rms of the sampler's\n", t, std::sqrt(sum / count));
            JAGE_CHECK(std::sqrt(sum / count) < 0.04);
        }
        // the ground reads the swash in Lit's form for it, and only while the camera has a shore field
        const auto forms = [&] { return std::count_if(g.r->buckets().begin(), g.r->buckets().end(), [](const rn::Bucket& b) { return (b.variant & rn::kLitShore) != 0; }); };
        JAGE_CHECK(forms() > 0);
        set_surf(g, Surf{0, 24, 4, 14, 10, 1});
        std::vector<std::uint8_t> none;
        JAGE_CHECK(frame(g, rn::WaterWeatherTier::High, 100, none) && forms() == 0);
        finish(g);
    }
    std::size_t apart = 0, all = 0;
    for (std::size_t f = 0; f < shown[0].size() && f < shown[1].size(); ++f)
        for (std::size_t i = 0; i < std::size_t{kSide} * kSide; ++i) { ++all; apart += std::fabs(luma(shown[0][f], i) - luma(shown[1][f], i)) > 24 ? 1 : 0; }
    std::printf("    from the two origins, %.0f m apart, %.4f of the pixels differ by over 24 of 255\n", std::sqrt(step.x * step.x + step.z * step.z), static_cast<double>(apart) / static_cast<double>(all));
    JAGE_CHECK(all > 0 && static_cast<double>(apart) < 0.02 * static_cast<double>(all));
}

// The camera's first shore field while the worker makes Lit's form for it: the ground keeps the form it drew with, then takes the swash
JAGE_TEST(surf, the_ground_stays_while_the_shore_form_is_made) {
    Rig g;
    const Surf on{1, 24, 4, 14, 10, 1};
    if (!rig(g, false, Surf{0, 24, 4, 14, 10, 1})) return;
    if (slots(g)) { finish(g); return; }
    std::vector<std::uint8_t> before, px;
    if (!frame(g, rn::WaterWeatherTier::High, 100, before)) { JAGE_CHECK(false); finish(g); return; }
    g.r->set_threaded_pipelines(true, 0, 100'000'000);
    set_surf(g, on);
    const auto forms = [&] { return std::count_if(g.r->buckets().begin(), g.r->buckets().end(), [](const rn::Bucket& b) { return (b.variant & rn::kLitShore) != 0; }); };
    // the sand above the wash, which no part of the surf changes
    std::uint32_t first = kSide;
    for (std::uint32_t col = kSide; col-- > 0;) if (column_x(col) > on.reach + 6) first = col;
    std::string error;
    int frames = 0, bare = 0, waited = 0;
    bool field = false;
    for (const jage::test::HangDeadline deadline(120.0); deadline.open() && (forms() == 0 || g.r->threaded_jobs_unfinished() != 0); ++frames) {
        wa::set_surface_time(g.w, 100);
        if (!g.r->render_to_image(g.w, settings(rn::WaterWeatherTier::High), px, error)) { JAGE_CHECK(false); break; }
        field = field || g.r->shore_frame();
        waited += g.r->shore_frame() && forms() == 0 ? 1 : 0;
        std::size_t gone = 0;
        for (std::uint32_t row = 0; row < kSide; ++row)
            for (std::uint32_t col = first; col < kSide; ++col) gone += std::fabs(luma(px, row * std::size_t{kSide} + col) - luma(before, row * std::size_t{kSide} + col)) > 24 ? 1 : 0;
        bare += gone > 0 ? 1 : 0;
        jage::platform::sleep_ns(5'000'000);
    }
    std::printf("    %d frames until the ground's shore form drew, %d with the field and without the form, %d without the ground (%u columns read)\n", frames, waited, bare, kSide - first);
    JAGE_CHECK(first < kSide && field && forms() > 0 && bare == 0);
    g.r->set_threaded_pipelines(false);
    finish(g);
}

// Live over a surf coast at Medium and High no frame makes a program of the water: those of the shore's field and of the screen-space
// reflection come from the worker, and what they draw with a later frame
JAGE_TEST(surf, a_live_start_makes_no_program_of_the_water_on_a_frame) {
    for (const rn::WaterWeatherTier tier : {rn::WaterWeatherTier::Medium, rn::WaterWeatherTier::High}) {
        Rig g;
        if (!rig(g, false, Surf{1, 24, 4, 14, 10, 1})) return;
        if (slots(g)) { finish(g); return; }
        // from 6 m over the lake towards the beach, 8 degrees down: the water mirrors what stands on the screen
        rn::Camera& c = *g.w.get<rn::Camera>(g.camera);
        c.orthographic = false;
        g.w.get<Transform>(g.camera)->position = {-40, 6, 0};
        g.w.get<Transform>(g.camera)->rotation = {-0.04934f, -0.70538f, -0.04934f, 0.70538f};
        g.r->set_threaded_pipelines(true, 0, 0);
        jage::rhi::note_objects(true);
        (void)jage::rhi::take_noted_objects();
        std::vector<std::uint8_t> px;
        std::string error;
        std::size_t frames = 0, water_here = 0, water_beside = 0, others_here = 0;
        bool shore = false, mirror = false;
        for (const jage::test::HangDeadline deadline(240); deadline.open() && !(shore && mirror && g.r->off_frame_work().unfinished == 0); ++frames) {
            wa::set_surface_time(g.w, 100);
            if (!g.r->render_to_image(g.w, settings(tier), px, error)) { JAGE_CHECK(false); break; }
            const wa::RenderStats st = wa::render_stats(*g.r);
            shore = st.shore_fields > 0;
            mirror = st.reflection_passes > 0;
            for (const jage::rhi::NotedObject& o : jage::rhi::take_noted_objects()) {
                if (o.kind != "shader" && !o.kind.ends_with("pipeline")) continue;
                const bool here = o.thread == jage::platform::current_thread_id();
                const bool water = o.name.contains("water") || o.name.contains("fsShore") || o.name.contains("fsReflect");
                if (water) ++(here ? water_here : water_beside);
                else if (here) ++others_here;
                if (here && water) std::printf("    on frame %zu: %s %s\n", frames, o.kind.c_str(), o.name.c_str());
            }
            jage::platform::sleep_ns(2'000'000);
        }
        jage::rhi::note_objects(false);
        std::printf("    %s: the surf and the mirror after %zu frames, programs of the water on a frame %zu, beside %zu; others on a frame %zu\n", tier == rn::WaterWeatherTier::High ? "High" : "Medium", frames, water_here,
                    water_beside, others_here);
        JAGE_CHECK(shore && mirror && water_here == 0 && water_beside >= 14);
        g.r->set_threaded_pipelines(false);
        finish(g);
    }
}

// The material's code and the sampler hold one look, in steps of 1/63
JAGE_TEST(surf, the_sampler_and_the_material_hold_one_look) {
    for (const float v : {-1.0f, 0.0f, 0.004f, 0.01f, 0.33f, 0.5f, 0.777f, 1.0f, 3.0f, std::nanf("")}) {
        wa::Ocean o;
        o.surf_height = 1;
        o.surf_variation = v;
        o.surf_channels = v;
        const std::uint32_t code = rn::surf_look_code(v, v, v, 5);
        const wa::SurfShape shape = wa::surf_shape(o);
        JAGE_CHECK(shape.variation == static_cast<double>(code & 63u) / 63.0 && shape.channels == static_cast<double>((code >> 12u) & 63u) / 63.0);
    }
}

// The breaking band's foam: broken along each crest where a closed band ran, and steady: at 60 and at 20 frames a second no more of
// the band's pixels jump from one frame to the next than with closed bands, through a whole period and so through each change of crest
JAGE_TEST(surf, crest_foam_breaks_up_along_the_crest_and_does_not_blink) {
    double uneven[2] = {0, 0}, jumps[2][2] = {{0, 0}, {0, 0}};
    for (int look = 0; look < 2; ++look) {
        Surf s{0.8, 24, 6, 16, 8, 1};
        s.breakup = look;
        Surf bare = s;
        bare.foam = 0;
        Rig g;
        if (!rig(g, false, s)) return;
        if (slots(g)) { finish(g); return; }
        const auto settled = settings(rn::WaterWeatherTier::High);
        double rows = 0, spread = 0;
        for (int k = 0; k < 8; ++k) {
            std::vector<std::uint8_t> with, without;
            set_surf(g, s);
            JAGE_CHECK(frame(g, settled, 40 + 0.5 * k, with));
            set_surf(g, bare);
            JAGE_CHECK(frame(g, settled, 40 + 0.5 * k, without));
            if (with.size() != without.size() || with.empty()) return;
            // the foam of each 2 m of the shore, over the whole width of the band
            std::vector<double> part;
            for (std::uint32_t row = 0; row < kSide; row += 8) {
                double sum = 0;
                for (std::uint32_t y = row; y < row + 8; ++y)
                    for (std::uint32_t col = 0; col < kSide; ++col)
                        if (column_x(col) > -16 && column_x(col) < -2) sum += luma(with, std::size_t{y} * kSide + col) - luma(without, std::size_t{y} * kSide + col);
                part.push_back(sum);
            }
            for (std::size_t i = 0; i + 1 < part.size(); ++i) { spread += std::fabs(part[i + 1] - part[i]); rows += std::fabs(part[i]); }
        }
        uneven[look] = spread / rows;
        set_surf(g, s);
        for (int rate = 0; rate < 2; ++rate) {
            const double step = rate == 0 ? 1.0 / 60 : 1.0 / 20;
            std::vector<std::uint8_t> was, now;
            for (double t = 60; t < 64; t += step) {
                JAGE_CHECK(frame(g, settled, t, now));
                if (!was.empty() && was.size() == now.size()) {
                    std::size_t far = 0, all = 0;
                    for (std::uint32_t row = 0; row < kSide; ++row)
                        for (std::uint32_t col = 0; col < kSide; ++col) {
                            if (column_x(col) < -16 || column_x(col) > -2) continue;
                            const std::size_t i = std::size_t{row} * kSide + col;
                            ++all;
                            far += std::fabs(luma(now, i) - luma(was, i)) > (rate == 0 ? 24 : 48) ? 1 : 0;
                        }
                    jumps[look][rate] = std::max(jumps[look][rate], static_cast<double>(far) / static_cast<double>(all));
                }
                was.swap(now);
            }
        }
        finish(g);
    }
    std::printf("    the foam from one 2 m of shore to the next differs by %.3f of itself in closed bands, %.3f broken up; the widest jump in one frame: %.4f and %.4f of the band at 60, %.4f and %.4f at 20 a second\n",
                uneven[0], uneven[1], jumps[0][0], jumps[1][0], jumps[0][1], jumps[1][1]);
    JAGE_CHECK(uneven[1] > 1.5 * uneven[0]);
    JAGE_CHECK(jumps[1][0] <= jumps[0][0] + 0.005 && jumps[1][1] <= jumps[0][1] + 0.005);
}

// The wet sand dries in the seconds asked for: after a wave that ran past the point it is darker for longer with 12 s than with 2 s
JAGE_TEST(surf, the_wet_sand_dries_in_the_seconds_asked_for) {
    Rig g;
    Surf s{1, 60, 3, 12, 12, 0};
    if (!rig(g, false, s)) return;
    if (slots(g)) { finish(g); return; }
    constexpr std::uint32_t row = kSide / 2, col = 141;
    const double x = column_x(col), z = row_z(row);
    double cycle = 11;
    while (cycle < 40 && swash(s, seconds_at(s, 0.5, x, z, cycle), x, z).reach < 8) cycle += 1;
    double dark[2] = {0, 0};
    for (int k = 0; k < 2; ++k) {
        s.drying = k == 0 ? 2 : 12;
        std::vector<std::uint8_t> dry, wet;
        JAGE_CHECK(pair(g, s, settings(rn::WaterWeatherTier::High), seconds_at(s, 0.5, x, z, cycle) + 5, dry, wet));
        if (dry.empty() || wet.empty()) return;
        const std::size_t i = std::size_t{row} * kSide + col;
        dark[k] = luma(dry, i) - luma(wet, i);
    }
    std::printf("    five seconds after the crest of the swash %.2f m up the beach the sand is darker by %.1f of 255 drying in 2 s, %.1f in 12 s\n", x, dark[0], dark[1]);
    JAGE_CHECK(dark[1] > dark[0] + 5);
    finish(g);
}

// On a bank of 35 degrees the swash's foam stays in the wash instead of on the rock above it; along the beach the generic foam
// outline gives way to the breaker's own foam
JAGE_TEST(surf, a_steep_bank_keeps_its_foam_in_the_wash_and_the_outline_gives_way) {
    const auto bank = [](double x) { return 0.7 * x; };
    double above[2] = {0, 0}, lace[2] = {0, 0}, outline[2] = {0, 0};
    for (int look = 0; look < 2; ++look) {
        Surf s{1, 24, 4, 14, 8, 1};
        s.breakup = look;
        Surf bare = s;
        bare.foam = 0;
        {
            Rig g;
            if (!rig(g, false, s, +bank)) return;
            if (slots(g)) { finish(g); return; }
            for (int k = 0; k < 12; ++k) {
                std::vector<std::uint8_t> with, without;
                set_surf(g, s);
                JAGE_CHECK(frame(g, rn::WaterWeatherTier::High, 60 + 0.5 * k, with));
                set_surf(g, bare);
                JAGE_CHECK(frame(g, rn::WaterWeatherTier::High, 60 + 0.5 * k, without));
                if (with.size() != without.size() || with.empty()) return;
                for (std::uint32_t row = 0; row < kSide; ++row)
                    for (std::uint32_t col = 0; col < kSide; ++col) {
                        const std::size_t i = std::size_t{row} * kSide + col;
                        const double x = column_x(col), d = luma(with, i) - luma(without, i);
                        if (0.7 * x > 0.6 && x < 8) above[look] = std::max(above[look], d);
                        if (x > -2 && x < -0.5) lace[look] += std::max(0.0, d) / (12.0 * kSide * 6);
                    }
            }
            finish(g);
        }
        Rig g;
        if (!rig(g, false, s)) return;
        wa::Water& w = *g.w.get<wa::Water>(g.body);
        for (int k = 0; k < 6; ++k) {
            std::vector<std::uint8_t> with, without;
            w.foam = 1;
            JAGE_CHECK(frame(g, rn::WaterWeatherTier::High, 60 + k, with));
            w.foam = 0;
            JAGE_CHECK(frame(g, rn::WaterWeatherTier::High, 60 + k, without));
            if (with.size() != without.size() || with.empty()) return;
            for (std::uint32_t row = 0; row < kSide; ++row)
                for (std::uint32_t col = 0; col < kSide; ++col) {
                    const std::size_t i = std::size_t{row} * kSide + col;
                    if (column_x(col) > -8 && column_x(col) < 2) outline[look] += std::max(0.0, luma(with, i) - luma(without, i)) / (6.0 * kSide * 40);
                }
        }
        finish(g);
    }
    std::printf("    foam on the rock 0.6 m and more over the sea: %.1f of 255 at most in closed bands, %.1f broken up; on the water before the bank %.2f and %.2f on average; the beach's outline %.3f and %.3f\n", above[0],
                above[1], lace[0], lace[1], outline[0], outline[1]);
    JAGE_CHECK(above[1] < 0.35 * above[0] && above[0] > 20);
    JAGE_CHECK(outline[0] > 0.1 && outline[1] < 0.1 * outline[0]);
}

// A steep rock that stands in the band keeps a narrow broken contact, though the outline gives way along the beach
JAGE_TEST(surf, a_rock_in_the_surf_keeps_a_narrow_contact) {
    Rig g;
    const Surf s{1, 24, 4, 14, 8, 1, 1, 1, 1, 5};
    if (!rig(g, false, s)) return;
    if (slots(g)) { finish(g); return; }
    const std::uint64_t rock = g.r->create_mesh("surf-rock");
    std::vector<jage::schema::Vec3> p, nn;
    std::vector<std::uint32_t> idx;
    // four sides rising three in one from 1.2 m around x -8 under the water
    const jage::schema::Vec3 base[4] = {{-9.2f, -1.6f, -1.2f}, {-9.2f, -1.6f, 1.2f}, {-6.8f, -1.6f, 1.2f}, {-6.8f, -1.6f, -1.2f}}, out[4] = {{-0.949f, 0.316f, 0}, {0, 0.316f, 0.949f}, {0.949f, 0.316f, 0}, {0, 0.316f, -0.949f}};
    for (std::uint32_t k = 0; k < 4; ++k) {
        p.insert(p.end(), {base[k], base[(k + 1) % 4], {-8, 2, 0}});
        nn.insert(nn.end(), 3, out[k]);
        idx.insert(idx.end(), {k * 3, k * 3 + 1, k * 3 + 2});
    }
    JAGE_CHECK(mesh(*g.r, rock, p, nn, idx));
    (void)place(g, rock);
    wa::Water& w = *g.w.get<wa::Water>(g.body);
    rn::Camera& c = *g.w.get<rn::Camera>(g.camera);
    double at_rock = 0, around = 0;
    for (int k = 0; k < 8; ++k) {
        // the beach in view first: the field keeps the ground it has seen
        std::vector<std::uint8_t> with, without;
        g.w.get<Transform>(g.camera)->position.x = static_cast<float>(kCentreX);
        c.ortho_size = static_cast<float>(kHalf);
        JAGE_CHECK(frame(g, rn::WaterWeatherTier::High, 60 + 0.7 * k, with));
        g.w.get<Transform>(g.camera)->position.x = -8;
        c.ortho_size = 3;
        w.foam = 1;
        JAGE_CHECK(frame(g, rn::WaterWeatherTier::High, 60 + 0.7 * k, with));
        w.foam = 0;
        JAGE_CHECK(frame(g, rn::WaterWeatherTier::High, 60 + 0.7 * k, without));
        if (with.size() != without.size() || with.empty()) return;
        for (std::uint32_t row = 0; row < kSide; ++row)
            for (std::uint32_t col = 0; col < kSide; ++col) {
                const std::size_t i = std::size_t{row} * kSide + col;
                const double x = (col + 0.5 - kSide / 2.0) * 6 / kSide, z = (row + 0.5 - kSide / 2.0) * 6 / kSide, r = std::max(std::fabs(x), std::fabs(z)), d = std::fabs(luma(with, i) - luma(without, i));
                (r < 1.2 ? at_rock : around) = std::max(r < 1.2 ? at_rock : around, d);
            }
    }
    std::printf("    the contact at the rock %.1f of 255 at most, on the water around it %.1f\n", at_rock, around);
    JAGE_CHECK(at_rock > 15 && around < 1);
    (void)g.r->destroy_mesh(rock);
    finish(g);
}

namespace {
using BankTier = rn::WaterWeatherTier;
constexpr BankTier kBankTiers[] = {BankTier::Low, BankTier::Medium, BankTier::High};
using Shot = std::vector<std::uint8_t>;

double bank_light(const Shot& px, double x, double z = 0) {
    if (px.size() != std::size_t{kSide} * kSide * 4) { JAGE_CHECK(false); return 0; }
    const auto col = static_cast<std::uint32_t>((x - kCentreX) * kSide / (2 * kHalf) + kSide / 2);
    const auto row = static_cast<std::uint32_t>(z * kSide / (2 * kHalf) + kSide / 2);
    double sum = 0;
    for (std::size_t y = row - 2; y <= row + 2; ++y) sum += luma(px, y * kSide + col);
    return sum / 5;
}
}  // namespace

JAGE_TEST(banks, a_tier_without_wet_banks_draws_every_surface_dry) {
    Rig g;
    if (!rig(g, false, Surf{0})) return;
    rn::RenderSettings with = settings(BankTier::High, 10), without = with;
    without.water_wet_banks = false;
    Shot dry, off, on;
    JAGE_CHECK(frame(g, without, 1, off));
    g.r->set_wet_surfaces_packed(false);
    JAGE_CHECK(frame(g, with, 1, dry));
    g.r->set_wet_surfaces_packed(true);
    JAGE_CHECK(frame(g, with, 1, on));
    JAGE_CHECK(off == dry && bank_light(on, 0.125) + 3 < bank_light(off, 0.125));
    // and the tier's census asks for no wet form
    rn::ShaderCensus game;
    game.content_known = true;
    game.content_components.emplace("Water");
    game.list_only = true;
    const auto wet_forms = [&](const rn::RenderSettings& s) {
        (void)g.r->census(s, game);
        return std::ranges::count_if(g.r->census_forms(), [](const auto& f) { return f.reason.starts_with("wet"); });
    };
    const auto of_with = wet_forms(with), of_without = wet_forms(without);
    std::printf("    wet forms in the census: %td with wet banks, %td without\n", of_with, of_without);
    JAGE_CHECK(of_with > 0 && of_without == 0);
    finish(g);
}

// The same sloping soil under a lake, on its bank and past its short side.
JAGE_TEST(banks, the_lake_wets_the_soil_and_adds_to_the_rain) {
    Rig g;
    if (!rig(g, false, Surf{0})) return;
    const auto groups = rn::shader_census_set_groups();
    JAGE_CHECK(std::find(groups.begin(), groups.end(), rn::census_feature_group({"Ocean", "Water"})) != groups.end());
    jage::weather::link_weather_components();
    jage::weather::attach_renderer(*g.r);
    const auto wetness = g.w.create<jage::weather::Wetness>();
    auto& w = *g.w.get<wa::Water>(g.body);
    w.size.z = 8;
    w.ripple_strength = 0;
    for (const auto tier : kBankTiers) {
        Shot dry, bank, both, rain;
        g.r->set_wet_surfaces_packed(false);
        JAGE_CHECK(frame(g, tier, 1, dry));
        g.r->set_wet_surfaces_packed(true);
        JAGE_CHECK(frame(g, tier, 1, bank));
        g.w.get<jage::weather::Wetness>(wetness)->level = 0.5f;
        JAGE_CHECK(frame(g, tier, 1, both));
        g.w.set_enabled(g.body, false);
        JAGE_CHECK(frame(g, tier, 1, rain));
        g.w.set_enabled(g.body, true);
        g.w.get<jage::weather::Wetness>(wetness)->level = 0;
        const double foot = bank_light(bank, 0.125), midway = bank_light(bank, 0.625);
        std::printf("    tier %u: soil %.1f, foot %.1f, middle %.1f, middle in rain %.1f\n", static_cast<unsigned>(tier), bank_light(dry, 0.125), foot, midway, bank_light(both, 0.625));
        JAGE_CHECK(foot + 3 < midway && midway + 3 < bank_light(dry, 0.625));
        JAGE_CHECK(std::abs(bank_light(both, 0.125) - foot) <= 1);
        JAGE_CHECK(bank_light(both, 0.625) < std::min(midway, bank_light(rain, 0.625)));
        JAGE_CHECK(std::abs(bank_light(bank, 1.125) - bank_light(dry, 1.125)) <= 1);
        JAGE_CHECK(std::abs(bank_light(bank, 0.125, 6) - bank_light(dry, 0.125, 6)) <= 1);
    }
    jage::weather::detach_renderer(*g.r);
    finish(g);
}

JAGE_TEST(banks, a_falling_lake_leaves_a_mark_that_drains_at_the_weather_rate) {
    Rig g;
    if (!rig(g, false, Surf{0})) return;
    g.w.get<wa::Water>(g.body)->ripple_strength = 0;
    for (const auto tier : kBankTiers) {
        Shot high, fresh, faded, dry;
        g.w.get<Transform>(g.body)->position.y = -1;
        JAGE_CHECK(frame(g, tier, 0, high));
        g.w.get<Transform>(g.body)->position.y = -1.5f;
        JAGE_CHECK(frame(g, tier, 1, fresh) && frame(g, tier, 1801, faded) && frame(g, tier, 9001, dry));
        const double a = bank_light(fresh, -1.125), b = bank_light(faded, -1.125), c = bank_light(dry, -1.125);
        std::printf("    tier %u: exposed bed %.1f, after half an hour %.1f, dry %.1f\n", static_cast<unsigned>(tier), a, b, c);
        JAGE_CHECK(a + 3 < b && b + 3 < c);
        JAGE_CHECK(bank_light(dry, -4.875) + 3 < c);
    }
    finish(g);
}

JAGE_TEST(banks, wind_lifts_the_ripples_and_drains_exposed_soil_unless_drying_is_zero) {
    namespace weather = jage::weather;
    Rig g;
    if (!rig(g, false, Surf{0})) return;
    weather::link_weather_components();
    const auto wind = g.w.create<weather::Weather, weather::Wetness>();
    g.w.get<weather::Weather>(wind)->preset = weather::WeatherPreset::Custom;
    g.w.get<weather::Weather>(wind)->wind_speed = 20;
    g.w.get<weather::Wetness>(wind)->drying = 0;
    Shot still, chop, fresh, held, dry;
    g.w.get<wa::Water>(g.body)->ripple_strength = 0;
    JAGE_CHECK(frame(g, BankTier::Medium, 0, still));
    g.w.get<wa::Water>(g.body)->ripple_strength = 4;
    JAGE_CHECK(frame(g, BankTier::Medium, 0, chop));
    JAGE_CHECK(bank_light(chop, 1.125) + 3 < bank_light(still, 1.125));
    g.w.get<wa::Water>(g.body)->ripple_strength = 0;
    g.w.get<Transform>(g.body)->position.y = -1.5f;
    JAGE_CHECK(frame(g, BankTier::Medium, 1, fresh) && frame(g, BankTier::Medium, 1801, held));
    g.w.get<weather::Wetness>(wind)->drying = 1;
    JAGE_CHECK(frame(g, BankTier::Medium, 3601, dry));
    JAGE_CHECK(std::abs(bank_light(held, -1.125) - bank_light(fresh, -1.125)) <= 1);
    JAGE_CHECK(std::abs(bank_light(dry, -1.125) - bank_light(still, 1.125)) <= 1);
    finish(g);
}

JAGE_TEST(banks, a_current_map_changes_only_the_bank_it_reaches) {
    Rig g;
    if (!rig(g, false, Surf{0})) return;
    g.w.get<wa::Water>(g.body)->ripple_strength = 0;
    Shot still, fast, cleared;
    JAGE_CHECK(frame(g, BankTier::Low, 1, still));
    JAGE_CHECK(wa::set_flow_field(g.w, g.body, {{-16, -16}, {16, 16}, 1, 1, {{20, 0, 0}}}));
    JAGE_CHECK(frame(g, BankTier::Low, 1, fast));
    wa::clear_flow_field(g.w, g.body);
    JAGE_CHECK(frame(g, BankTier::Low, 1, cleared));
    JAGE_CHECK(bank_light(fast, 2.125) + 3 < bank_light(still, 2.125));
    JAGE_CHECK(std::abs(bank_light(fast, 2.125, 22) - bank_light(still, 2.125, 22)) <= 1);
    JAGE_CHECK(std::abs(bank_light(fast, 6.125) - bank_light(still, 6.125)) <= 1);
    JAGE_CHECK(std::abs(bank_light(cleared, 2.125) - bank_light(still, 2.125)) <= 1);
    finish(g);
}

JAGE_TEST(banks, a_rivers_current_reaches_higher_up_the_bank) {
    namespace sp = jage::spline;
    Rig g;
    if (!rig(g, false, Surf{0})) return;
    g.w.set_enabled(g.body, false);
    sp::link_spline_components();
    const auto river = g.w.create<Transform, sp::Spline, sp::SplineSweep, wa::Water>();
    auto& line = *g.w.get<sp::Spline>(river);
    line.points.clear();
    line.points.push_back({0, 0.8f, -40});
    line.points.push_back({0, -0.8f, 40});
    auto& sweep = *g.w.get<sp::SplineSweep>(river);
    sweep.profile.clear();
    sweep.profile.push_back({-4, 0});
    sweep.profile.push_back({4, 0});
    auto& w = *g.w.get<wa::Water>(river);
    w.kind = wa::WaterKind::River;
    w.ripple_strength = 0;
    for (const auto tier : kBankTiers) {
        Shot still, fast;
        g.w.get<wa::Water>(river)->flow_speed = 0;
        JAGE_CHECK(frame(g, tier, 1, still));
        g.w.get<wa::Water>(river)->flow_speed = 5;
        JAGE_CHECK(frame(g, tier, 1, fast));
        JAGE_CHECK(bank_light(fast, 1.375) + 3 < bank_light(still, 1.375));
        JAGE_CHECK(bank_light(still, 1.375, -6) + 3 < bank_light(still, 1.375, 6));
        JAGE_CHECK(std::abs(bank_light(fast, 3.625) - bank_light(still, 3.625)) <= 1);
    }
    sp::release(g.w);
    finish(g);
}

JAGE_TEST(banks, a_stone_and_a_swaying_stem_take_the_film_only_at_the_foot) {
    Rig g;
    if (!rig(g, false, Surf{0})) return;
    g.w.get<wa::Water>(g.body)->ripple_strength = 0;
    g.deck = g.r->create_mesh("bank-rock");
    JAGE_CHECK(mesh(*g.r, g.deck, {{-8, -0.1f, -2}, {-4, 0.3f, -2}, {-8, -0.1f, 2}, {-4, 0.3f, 2}},
                    std::vector<jage::schema::Vec3>(4, {-0.1f, 0.995f, 0}), {0, 2, 1, 1, 2, 3}));
    (void)place(g, g.deck);
    rn::RuntimeMaterial leaves("Lit");
    JAGE_CHECK(leaves.set_float("_WindSway", 0.1f));
    (void)leaves.set_color("_BaseColor", {0.24f, 0.42f, 0.14f, 1});
    (void)leaves.set_float("_Smoothness", 0.15f);
    const auto green = g.r->create_material("bank-stem", leaves);
    const auto stem = place(g, g.deck);
    g.w.get<Transform>(stem)->position.z = 6;
    g.w.get<Transform>(stem)->scale.z = 0.5f;
    g.w.get<rn::MeshRenderer>(stem)->material.id = green;
    for (const auto tier : kBankTiers) {
        Shot dry, wet;
        g.r->set_wet_surfaces_packed(false);
        JAGE_CHECK(frame(g, tier, 1, dry));
        g.r->set_wet_surfaces_packed(true);
        JAGE_CHECK(frame(g, tier, 1, wet));
        for (const double z : {0.0, 6.0}) {
            JAGE_CHECK(bank_light(wet, -6.875, z) + 3 < bank_light(dry, -6.875, z));
            JAGE_CHECK(std::abs(bank_light(wet, -5.125, z) - bank_light(dry, -5.125, z)) <= 1);
        }
    }
    (void)g.r->destroy_material(green);
    finish(g);
}

// Bug: one lake anywhere drew every surface of the picture with the dear wet form
JAGE_TEST(banks, only_a_draw_that_meets_a_bank_takes_the_wet_form) {
    for (const auto stage : {rn::CullStage::Cpu, rn::CullStage::Gpu}) {
        Rig g;
        if (!rig(g, false, Surf{0})) return;
        g.w.get<wa::Water>(g.body)->ripple_strength = 0;
        g.deck = g.r->create_mesh("bank-stones");
        JAGE_CHECK(mesh(*g.r, g.deck, {{-8, -0.1f, -2}, {-4, 0.3f, -2}, {-8, -0.1f, 2}, {-4, 0.3f, 2}},
                        std::vector<jage::schema::Vec3>(4, {-0.1f, 0.995f, 0}), {0, 2, 1, 1, 2, 3}));
        rn::RenderSettings s = settings(BankTier::Medium, 10);
        s.cull_stage = stage;
        using Forms = std::array<std::size_t, 2>;  // the meshes drawn dry and those drawn wet
        const auto forms = [&] {
            Shot px;
            JAGE_CHECK(frame(g, s, 1, px));
            std::array<std::set<std::uint32_t>, 2> seen;
            for (const rn::Bucket& b : g.r->buckets())
                if (b.program == rn::Renderer::kLitProgram) seen[(b.variant & rn::Renderer::wet_bit(b.program)) != 0 ? 1 : 0].insert(b.mesh);
            return Forms{seen[0].size(), seen[1].size()};
        };
        const auto height = [&](e::Entity e, float y) { g.w.get<Transform>(e)->position.y = y; };
        const auto stone = place(g, g.deck);
        height(stone, 3);
        JAGE_CHECK(forms() == (Forms{1, 1}));  // the soil alone
        height(stone, 0);
        JAGE_CHECK(forms() == (Forms{0, 2}));
        height(stone, 3);
        JAGE_CHECK(forms() == (Forms{1, 1}));
        // two stones share a draw: one at the water is enough
        const auto second = place(g, g.deck);
        JAGE_CHECK(forms() == (Forms{0, 2}));
        // at the water, but not in the picture
        const auto along = [&](float z) { g.w.get<Transform>(second)->position.z = z; };
        along(60);
        JAGE_CHECK(forms() == (Forms{1, 1}));
        along(0);
        JAGE_CHECK(forms() == (Forms{0, 2}));
        height(second, 3);
        JAGE_CHECK(forms() == (Forms{1, 1}));
        g.r->set_wet_surfaces_packed(false);
        height(second, 0);
        JAGE_CHECK(forms() == (Forms{2, 0}));
        g.r->set_wet_surfaces_packed(true);
        height(second, 3);
        // the lake rises to them, and its mark stays there when it falls
        const float level = g.w.get<Transform>(g.body)->position.y;
        for (const float up : {3.0f, 0.0f}) {
            height(g.body, level + up);
            JAGE_CHECK(forms() == (Forms{0, 2}));
        }
        finish(g);
    }
}

// A stone that comes to the water while its wet form is not made yet: it stays in the picture dry, and no frame waits for the form
JAGE_TEST(banks, a_stone_that_comes_to_the_bank_is_drawn_dry_until_its_wet_form_is_made) {
    Rig g;
    if (!rig(g, false, Surf{0})) return;
    if (slots(g)) { finish(g); return; }
    g.w.get<wa::Water>(g.body)->ripple_strength = 0;
    g.deck = g.r->create_mesh("bank-comer");
    JAGE_CHECK(mesh(*g.r, g.deck, {{-8, -0.1f, -2}, {-4, 0.3f, -2}, {-8, -0.1f, 2}, {-4, 0.3f, 2}},
                    std::vector<jage::schema::Vec3>(4, {-0.1f, 0.995f, 0}), {0, 2, 1, 1, 2, 3}));
    rn::RuntimeMaterial look("Lit");  // drawn from both sides: the soil's wet form is not its own
    (void)look.set_color("_BaseColor", {0.52f, 0.47f, 0.36f, 1});
    (void)look.set_float("_Smoothness", 0.15f);
    (void)look.set_float("_Cull", 0);
    const auto material = g.r->create_material("bank-comer", look);
    const auto stone = place(g, g.deck);
    g.w.get<rn::MeshRenderer>(stone)->material.id = material;
    const auto s = settings(BankTier::Medium, 10);
    const auto forms = [&] {  // the stone's draws, and those of them in the wet form
        std::array<int, 2> n{};
        for (const rn::Bucket& b : g.r->buckets())
            if (b.program == rn::Renderer::kLitProgram && b.double_sided && !b.undrawn) { ++n[0]; n[1] += (b.variant & rn::kLitWet) != 0 ? 1 : 0; }
        return n;
    };
    using Forms = std::array<int, 2>;
    g.w.get<Transform>(stone)->position.y = 3;
    Shot before, px;
    JAGE_CHECK(frame(g, s, 1, before) && forms() == (Forms{1, 0}));
    g.r->set_threaded_pipelines(true, 0, rn::Renderer::kWorkerSteps);
    g.w.get<Transform>(stone)->position.y = 0;
    std::string error;
    int frames = 0, dry = 0;
    {
        const jage::core::FrameThread drawing("bank-test");
        jage::core::reset_frame_load_waits();
        const jage::test::HangDeadline deadline(120.0);
        do {
            JAGE_CHECK(g.r->render_to_image(g.w, s, px, error) && forms()[0] == 1);
            JAGE_CHECK(std::abs(bank_light(px, -5.125) - bank_light(before, -5.125)) <= 1);
            if (forms()[1] == 0) { ++dry; JAGE_CHECK(std::abs(bank_light(px, -6.875) - bank_light(before, -6.875)) <= 1); }
            ++frames;
        } while (forms()[1] == 0 && (g.r->step_threaded_pipelines() || frames < 4) && deadline.open());
        JAGE_CHECK(jage::core::frame_load_waits().count == 0);
    }
    std::printf("    %d frames, the stone dry in %d of them: foot %.1f, then %.1f\n", frames, dry, bank_light(before, -6.875), bank_light(px, -6.875));
    JAGE_CHECK(dry > 0 && forms() == (Forms{1, 1}) && bank_light(px, -6.875) + 3 < bank_light(before, -6.875));
    g.r->set_threaded_pipelines(false);
    (void)g.r->destroy_material(material);
    finish(g);
}

// A soil in the wet form meets a dry neighbour without a line: past the strip both forms draw the same picture
JAGE_TEST(banks, the_wet_form_draws_a_dry_place_as_the_dry_form_does) {
    Rig g;
    if (!rig(g, false, Surf{0})) return;
    g.w.get<wa::Water>(g.body)->ripple_strength = 0;
    for (const auto tier : kBankTiers) {
        Shot dry, wet;
        g.r->set_wet_surfaces_packed(false);
        JAGE_CHECK(frame(g, tier, 1, dry));
        g.r->set_wet_surfaces_packed(true);
        JAGE_CHECK(frame(g, tier, 1, wet) && wet.size() == dry.size());
        std::size_t read = 0, other = 0;
        int most = 0;
        for (std::uint32_t row = 0; row < kSide; ++row)
            for (std::uint32_t col = 0; col < kSide; ++col) {
                if (column_x(col) < 2) continue;
                const std::size_t i = (std::size_t{row} * kSide + col) * 4;
                int apart = 0;
                for (std::size_t c = 0; c < 3; ++c) apart = std::max(apart, std::abs(int{wet[i + c]} - int{dry[i + c]}));
                ++read;
                other += apart != 0 ? 1 : 0;
                most = std::max(most, apart);
            }
        std::printf("    tier %u: %zu of %zu pixels past the strip differ, by %d of 255 at most\n", static_cast<unsigned>(tier), other, read, most);
        JAGE_CHECK(read > 10000 && most <= 1);
    }
    finish(g);
}

JAGE_TEST(banks, world_terrain_takes_the_band_without_surf) {
    const auto dev = jage::test::create_native_device("water-bank-terrain", false, "terrain at a lake");
    if (!dev) return;
    for (const auto tier : kBankTiers) {
        Shot shore, dry;
        JAGE_CHECK(terrain_frame(*dev, Surf{0}, 1, shore, {}, Cover::None, nullptr, kCentreX, kHalf, tier, true));
        JAGE_CHECK(terrain_frame(*dev, Surf{0}, 1, dry, {}, Cover::None, nullptr, kCentreX, kHalf, tier, false));
        JAGE_CHECK(bank_light(shore, 0.125) + 3 < bank_light(dry, 0.125));
        JAGE_CHECK(std::abs(bank_light(shore, 2.125) - bank_light(dry, 2.125)) <= 1);
    }
}

// The shore overrides a red volume. Both ambient records precede the lake in the same frame.
JAGE_TEST(banks, the_shore_keeps_its_own_ambient_and_the_wet_band_after_two_ambient_records) {
    Rig g;
    if (!rig(g, false, Surf{0}, &plane, true)) return;
    g.w.set_enabled(g.sun, false);
    g.w.get<wa::Water>(g.body)->ripple_strength = 0;
    const auto sky = g.w.create<rn::Environment>();
    auto& env = *g.w.get<rn::Environment>(sky);
    env.ambient_mode = rn::AmbientMode::Flat;
    env.ambient_sky_color = {0, 0, 1, 1};
    env.reflection_intensity = 0;
    const auto box = g.w.create<Transform, rn::AmbientVolume>();
    auto& volume = *g.w.get<rn::AmbientVolume>(box);
    volume.box_size = {400, 40, 400};
    constexpr jage::schema::Color red{1, 0, 0, 1}, green{0, 1, 0, 1};
    rn::set_trilight(volume, red, red, red);
    if (!g.w.add(g.beach, e::type_id<rn::RendererAmbient>())) { JAGE_CHECK(false); finish(g); return; }
    rn::set_trilight(*g.w.get<rn::RendererAmbient>(g.beach), green, green, green);

    auto rs = settings(BankTier::Medium);
    rs.msaa = 1;
    rs.scene_clipmap = rn::SceneClipmapTier::Off;
    rs.ambient_occlusion = rn::AmbientOcclusionForm::Off;
    Shot px;
    if (!frame(g, rs, 1, px) || px.size() != std::size_t{kSide} * kSide * 4) { JAGE_CHECK(false); finish(g); return; }
    const auto sample = [&](double x) {
        const auto col = static_cast<std::uint32_t>((x - kCentreX) * kSide / (2 * kHalf) + kSide / 2);
        return &px[(std::size_t{kSide / 2} * kSide + col) * 4];
    };
    const auto* deck = sample(-7.875);
    const auto* foot = sample(0.125);
    const auto* dry = sample(2.125);
    std::printf("    deck RGB %d %d %d, wet shore %d %d %d, dry shore %d %d %d\n",
                deck[0], deck[1], deck[2], foot[0], foot[1], foot[2], dry[0], dry[1], dry[2]);
    JAGE_CHECK(deck[0] > std::max(deck[1], deck[2]) + 20);
    JAGE_CHECK(foot[1] > std::max(foot[0], foot[2]) + 20);
    JAGE_CHECK(dry[1] > std::max(dry[0], dry[2]) + 20);
    JAGE_CHECK(foot[1] + 5 < dry[1]);
    finish(g);
}
