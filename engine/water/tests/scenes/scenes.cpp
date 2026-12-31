// The row's acceptance scenes (manual 37, "Acceptance scenes"): crates down the canal city's canal and a boat beaching on the coast.
#include "coast.hpp"

#include <algorithm>
#include <cmath>
#include <memory>
#include <string>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/saturate.hpp"
#include "jage/csg/body.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/transform.hpp"
#include "jage/sim/sim.hpp"
#include "jage/spline/spline.hpp"
#include "jage/water/water.hpp"
#include "jage/weather/weather.hpp"

namespace jage::water {
namespace {

namespace dm = core::detmath;
namespace sp = spline;

Vec3 add(Vec3 a, Vec3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
Vec3 scale(Vec3 a, float s) { return {a.x * s, a.y * s, a.z * s}; }
Vec3 rotate(schema::Quat q, Vec3 v) {
    const Vec3 u{q.x, q.y, q.z};
    const float s = q.w;
    const Vec3 c1{u.y * v.z - u.z * v.y, u.z * v.x - u.x * v.z, u.x * v.y - u.y * v.x};
    const Vec3 c2{u.y * c1.z - u.z * c1.y, u.z * c1.x - u.x * c1.z, u.x * c1.y - u.y * c1.x};
    return add(v, add(scale(c1, 2 * s), scale(c2, 2)));
}
schema::Quat yaw_quat(double yaw) { return {0, static_cast<float>(dm::sin(yaw * 0.5)), 0, static_cast<float>(dm::cos(yaw * 0.5))}; }

ecs::Entity csg_box(ecs::World& w, Vec3 at, Vec3 size) {
    const ecs::Entity e = w.create<scene::Transform, csg::CsgBody, physics::Collider>();
    w.get<scene::Transform>(e)->position = at;
    w.add(e, ecs::type_id<scene::LocalToWorld>());
    w.get<scene::LocalToWorld>(e)->value = scene::local_matrix(*w.get_read<scene::Transform>(e));
    w.get<csg::CsgBody>(e)->source = {csg::CsgShapeKind::Box, size, 24, {}};
    w.get<physics::Collider>(e)->shape = physics::ShapeKind::Csg;
    return e;
}

// a buoyant crate: a cube on eight corner spheres whose volumes make the cube's
ecs::Entity crate(ecs::World& w, Vec3 at, float side, float mass, double yaw) {
    const ecs::Entity e = w.create<scene::Transform, physics::RigidBody, physics::Collider, Buoyant>();
    w.get<scene::Transform>(e)->position = at;
    w.get<scene::Transform>(e)->rotation = yaw_quat(yaw);
    w.get<physics::RigidBody>(e)->mass = mass;
    w.get<physics::RigidBody>(e)->allow_sleep = false;
    w.get<physics::Collider>(e)->size = {side, side, side};
    Buoyant& b = *w.get<Buoyant>(e);
    b.density = 1000;
    const float r = static_cast<float>(dm::cbrt(static_cast<double>(side * side * side) / 8.0 * 3.0 / (4.0 * 3.14159265358979323846)));
    const float q = side * 0.25f;
    for (const float x : {-q, q})
        for (const float y : {-q, q})
            for (const float z : {-q, q}) b.points.push_back(BuoyancyPoint{{x, y, z}, r});
    return e;
}

bool afloat(ecs::World& w, ecs::Entity e, std::uint64_t step, std::uint32_t hz) {
    const Vec3 p = w.get_read<scene::Transform>(e)->position;
    SurfaceSample s;
    return sample_water(w, p, step, hz, s) && p.y > s.height - 1.0f && p.y < s.height + 1.5f;
}

// ---- canal city ------------------------------------------------------------------------------------------------------------------

// The canal through the city: an S of 280 m, 12 m wide and 3 m deep, its water 2 m below the quays.
constexpr Vec3 kCanal[6] = {{-140, 0, -8}, {-80, 0, -10}, {-30, 0, 4}, {20, 0, 12}, {70, 0, 4}, {140, 0, -6}};
constexpr float kCanalWidth = 12, kCanalDepth = 3, kQuay = 2, kFlow = 1.5f;
constexpr Vec3 kPool{0, 1.2f, -42};

struct Neo {
    ecs::Entity canal, pool, ball;
    std::vector<ecs::Entity> crates;
    double start = 0;
};

// the arc length of the canal's curve nearest a point (the frames every metre, refined on the segment)
double along(const sp::Curve& curve, Vec3 p) {
    double best = 0, best_d = 1e300;
    for (double d = 0; d <= curve.length(); d += 1.0) {
        const sp::Curve::Sample s = curve.evaluate(d);
        const double dx = s.position.x - static_cast<double>(p.x), dz = s.position.z - static_cast<double>(p.z);
        if (dx * dx + dz * dz < best_d) { best_d = dx * dx + dz * dz; best = d; }
    }
    return best;
}

// the plaza pool's floating ball
void add_ball(ecs::World& w, Neo& n) {
    n.ball = w.create<scene::Transform, physics::RigidBody, physics::Collider, Buoyant>();
    w.get<scene::Transform>(n.ball)->position = {kPool.x + 3, 2.4f, kPool.z + 2};
    w.get<physics::RigidBody>(n.ball)->mass = 60;
    w.get<physics::RigidBody>(n.ball)->allow_sleep = false;
    w.get<physics::Collider>(n.ball)->shape = physics::ShapeKind::Sphere;
    w.get<physics::Collider>(n.ball)->size = {0.8f, 0.8f, 0.8f};
    w.get<Buoyant>(n.ball)->density = 1000;
    w.get<Buoyant>(n.ball)->points.push_back(BuoyancyPoint{{0, 0, 0}, 0.4f});
}

// `bodies` false: the city's ground, water and towers alone, without its weather, sky, ball and crates
ecs::Entity build_neo(ecs::World& w, Neo& n, bool bodies) {
    if (bodies) {
        const ecs::Entity we = w.create<weather::Weather>();
        w.get<weather::Weather>(we)->preset = weather::WeatherPreset::Rain;
        const ecs::Entity sky = w.create<weather::Sky>();
        w.get<weather::Sky>(sky)->time_of_day = 17.0f;
    }
    // the canal: a river on a spline sweep, its ribbon the water surface
    n.canal = w.create<scene::Transform, sp::Spline, sp::SplineSweep, Water>();
    sp::Spline& spline = *w.get<sp::Spline>(n.canal);
    spline.points.clear();
    for (const Vec3& p : kCanal) spline.points.push_back(p);
    sp::SplineSweep& sweep = *w.get<sp::SplineSweep>(n.canal);
    sweep.profile.clear();
    sweep.profile.push_back(schema::Vec2{-kCanalWidth / 2, 0});
    sweep.profile.push_back(schema::Vec2{kCanalWidth / 2, 0});
    sweep.colliders = sp::SweepColliders::None;
    Water& river = *w.get<Water>(n.canal);
    river.kind = WaterKind::River;
    river.flow_speed = kFlow;
    river.depth = kCanalDepth;
    // the city ground: one slab with the canal and the plaza pool carved out, the quays its walls
    const ecs::Entity slab = csg_box(w, {0, kQuay - 3, 0}, {320, 6, 140});
    const sp::Curve curve = sp::Curve::from(spline);
    for (double d = -4.0; d < curve.length() + 8.0; d += 8.0) {
        const sp::Curve::Sample s = curve.evaluate(std::clamp(d, 0.0, curve.length()));
        const double over = d - std::clamp(d, 0.0, curve.length());
        const csg::Vec3d at{s.position.x + s.tangent.x * over, 0, s.position.z + s.tangent.z * over};
        const schema::Quat q = yaw_quat(dm::atan2(s.tangent.x, s.tangent.z));
        (void)csg::carve(w, slab, csg::CsgOp::Subtract, csg::CsgShape{csg::CsgShapeKind::Box, {kCanalWidth, kCanalDepth * 2, 9}, 24, {}}, csg::Mat4d::trs(at, {q.x, q.y, q.z, q.w}, {1, 1, 1}));
    }
    (void)csg::carve(w, slab, csg::CsgOp::Subtract, csg::CsgShape{csg::CsgShapeKind::Box, {20, 2.4f, 20}, 24, {}}, csg::Mat4d::translation({static_cast<double>(kPool.x), 2.0, static_cast<double>(kPool.z)}));
    // the plaza pool and a ball floating in it
    n.pool = w.create<scene::Transform, Water>();
    w.get<scene::Transform>(n.pool)->position = kPool;
    w.get<Water>(n.pool)->size = {20, 0.8f, 20};
    if (bodies) add_ball(w, n);
    // the towers on both banks
    constexpr float kNorth[5] = {46, 70, 34, 58, 80}, kSouth[4] = {52, 38, 66, 44};
    constexpr float kSouthX[4] = {-110, -60, 60, 110};
    for (int i = 0; i < 5; ++i) (void)csg_box(w, {-110.0f + 50.0f * static_cast<float>(i), kQuay + kNorth[i] / 2, 40}, {18, kNorth[i], 18});
    for (int i = 0; i < 4; ++i) (void)csg_box(w, {kSouthX[i], kQuay + kSouth[i] / 2, -52}, {18, kSouth[i], 18});
    csg::update(w, true);
    if (!bodies) return slab;
    // four crates upstream, staggered across the canal
    for (int i = 0; i < 4; ++i) {
        const double d = 12.0 + 10.0 * i;
        const sp::Curve::Sample s = curve.evaluate(d);
        const double side = (i % 2 == 0 ? 2.0 : -2.0);
        const Vec3 at{static_cast<float>(s.position.x - s.tangent.z * side), 0.2f, static_cast<float>(s.position.z + s.tangent.x * side)};
        n.crates.push_back(crate(w, at, 1.2f, 350, dm::atan2(s.tangent.x, s.tangent.z)));
    }
    n.start = along(curve, w.get_read<scene::Transform>(n.crates[0])->position);
    return n.crates[0];
}

// ---- coast ----------------------------------------------------------------------------------------------------------------

constexpr float kCoastSea = 48.8284187f;
constexpr Vec3 kBoatStart{224, kCoastSea + 0.2f, -44};
constexpr Vec3 kBeach{84, 0, -44};
constexpr Vec3 kHull{2.2f, 0.9f, 5.0f};

struct Coast {
    ecs::Entity ground, boat, ocean;
    std::vector<ecs::Entity> crates;
    const CoastGround* heights = nullptr;
    bool hit = false;
};

ecs::Entity build_coast(ecs::World& w, Coast& s, const CoastGround& ground) {
    s.heights = &ground;
    const ecs::Entity we = w.create<weather::Weather>();
    weather::Weather& wt = *w.get<weather::Weather>(we);
    wt.preset = weather::WeatherPreset::Overcast;
    wt.target = weather::WeatherPreset::Rain;
    wt.transition_start = 300;
    wt.transition_seconds = 40;
    const ecs::Entity sky = w.create<weather::Sky>();
    w.get<weather::Sky>(sky)->time_of_day = 17.5f;
    s.ocean = w.create<scene::Transform, Ocean>();
    w.get<scene::Transform>(s.ocean)->position = {0, kCoastSea, 0};
    // the ground: the tile's heights as a static heightfield, centred on the origin
    s.ground = w.create<scene::Transform, physics::Collider>();
    w.get<physics::Collider>(s.ground)->shape = physics::ShapeKind::Heightfield;
    physics::ShapeData data;
    data.heights = ground.heights;
    data.samples = ground.samples;
    data.spacing = ground.spacing;
    physics::set_shape_data(w, s.ground, std::move(data));
    // the boat offshore, bow to the west and the beach
    s.boat = w.create<scene::Transform, physics::RigidBody, physics::Collider, Buoyant>();
    w.get<scene::Transform>(s.boat)->position = kBoatStart;
    w.get<scene::Transform>(s.boat)->rotation = yaw_quat(-3.14159265358979323846 / 2);
    physics::RigidBody& rb = *w.get<physics::RigidBody>(s.boat);
    rb.mass = 900;
    rb.center_of_mass = {0, -0.3f, 0};
    rb.angular_damping = 0.2f;
    w.get<physics::Collider>(s.boat)->size = kHull;
    Buoyant& b = *w.get<Buoyant>(s.boat);
    for (const float z : {-1.9f, 0.0f, 1.9f})
        for (const float x : {-0.75f, 0.75f}) b.points.push_back(BuoyancyPoint{{x, -0.35f, z}, 0.5f});
    b.roll_limit = 25;
    // three crates drifting offshore
    for (const Vec3 at : {Vec3{200, kCoastSea + 0.3f, 40}, Vec3{230, kCoastSea + 0.3f, 70}, Vec3{180, kCoastSea + 0.3f, 120}}) s.crates.push_back(crate(w, at, 1.2f, 350, 0.4));
    return s.boat;
}

// the bow of the boat (its +z end)
Vec3 bow(const scene::Transform& t) { return add(t.position, rotate(t.rotation, {0, 0, kHull.z * 0.5f})); }

// the pilot: towards the beach, easing off as the water shoals under the bow, then holding the bow on the sand at a third of the thrust
void coast_step(ecs::World& w, Coast& s) {
    const scene::Transform tr = *w.get_read<scene::Transform>(s.boat);
    for (const physics::ContactEvent& e : physics::take_events(w))
        if (e.kind == physics::ContactEvent::Kind::CollisionEnter && ((e.a == s.boat && e.b == s.ground) || (e.a == s.ground && e.b == s.boat))) s.hit = true;
    const float depth = kCoastSea - detail::ground_height(*s.heights, bow(tr).x, bow(tr).z);
    const float throttle = s.hit && depth <= 1.0f ? 0.35f : std::clamp(depth / 10.0f, 0.35f, 1.0f);
    const Vec3 forward = rotate(tr.rotation, {0, 0, 1});
    const double dx = static_cast<double>(kBeach.x - tr.position.x), dz = static_cast<double>(kBeach.z - tr.position.z);
    double err = dm::atan2(dx, dz) - dm::atan2(static_cast<double>(forward.x), static_cast<double>(forward.z));
    while (err > 3.14159265358979323846) err -= 2 * 3.14159265358979323846;
    while (err < -3.14159265358979323846) err += 2 * 3.14159265358979323846;
    const float flat = std::sqrt(forward.x * forward.x + forward.z * forward.z);
    if (flat > 0.1f) physics::add_force(w, s.boat, {forward.x / flat * 3600 * throttle, 0, forward.z / flat * 3600 * throttle});
    physics::add_torque(w, s.boat, {0, static_cast<float>(std::clamp(err * 2.0, -1.0, 1.0)) * 2000, 0});
}

struct Run {
    Neo neo;
    Coast coast;
    AcceptanceScene scene = AcceptanceScene::CanalCity;
};

void link_all() {
    physics::link_physics_components();
    csg::link_csg_components();
    link_water_components();
    weather::link_weather_components();
    sp::link_spline_components();
}

ecs::Entity build(ecs::World& w, Run& r, const CoastGround* ground) {
    link_all();
    if (r.scene == AcceptanceScene::Coast) return ground != nullptr ? build_coast(w, r.coast, *ground) : ecs::Entity{};
    return build_neo(w, r.neo, true);
}

bool add_pilot(sim::Simulation& sim, Run& r) {
    if (r.scene != AcceptanceScene::Coast) return true;
    sim::System game;
    game.name = "water.coast";
    game.subsystem = "water";
    game.group = sim::Group::Simulation;
    game.user = &r;
    game.main = [](ecs::World& w, const sim::Tick&, void* user) { coast_step(w, static_cast<Run*>(user)->coast); };
    std::string error;
    if (sim.add(std::move(game), &error) == sim::kNoSystem) { core::emit(core::Severity::Error, "water", error); return false; }
    return true;
}

}  // namespace

namespace detail {
float ground_height(const CoastGround& g, float x, float z) {
    const float half = static_cast<float>(g.samples - 1) * g.spacing * 0.5f;
    const float fx = std::clamp((x + half) / g.spacing, 0.0f, static_cast<float>(g.samples - 1)), fz = std::clamp((z + half) / g.spacing, 0.0f, static_cast<float>(g.samples - 1));
    const auto ix = std::min(core::saturate_cast<std::uint32_t>(fx), g.samples - 2), iz = std::min(core::saturate_cast<std::uint32_t>(fz), g.samples - 2);
    const float tx = fx - static_cast<float>(ix), tz = fz - static_cast<float>(iz);
    auto h = [&](std::uint32_t a, std::uint32_t b) { return g.heights[std::size_t{b} * g.samples + a]; };
    return (h(ix, iz) * (1 - tx) + h(ix + 1, iz) * tx) * (1 - tz) + (h(ix, iz + 1) * (1 - tx) + h(ix + 1, iz + 1) * tx) * tz;
}
}  // namespace detail

void build_canal_city(ecs::World& world) {
    link_all();
    Neo n;
    (void)build_neo(world, n, false);
}

std::string data_path(std::string_view name) {
    std::string dir;
    if (platform::get_env("JAGE_WATER_DATA", dir)) return platform::join(dir, std::string(name));
    const std::string exe = platform::executable_directory();
    for (const char* rel : {"../../../engine/water/tests/scenes/data", "../../../../engine/water/tests/scenes/data", "../../../../../engine/water/tests/scenes/data"}) {
        const auto path = platform::normalize(platform::join(platform::join(exe, rel), std::string(name)));
        if (platform::exists(path)) return path;
    }
    return {};
}

std::string coast_path() { return data_path("coast.png"); }

bool load_coast(CoastGround& out, std::string& error) {
    const std::string path = coast_path();
    std::vector<std::uint8_t> bytes;
    if (!platform::read_file(path, bytes)) { error = "cannot read the coast heights " + path + " (set JAGE_WATER_DATA to the fixture folder)"; return false; }
    assets::Image img;
    if (!assets::decode_png(bytes, img, error)) return false;
    if (img.format != assets::PixelFormat::RGBA16 || img.width != img.height || img.width < 4) { error = path + ": the coast is a square 16-bit PNG"; return false; }
    // The tile's rows run along its +z, JAGE's along -z (right-handed): the rows reverse, metres are uint16 over 1000 m
    out.samples = img.width;
    out.spacing = 2;
    out.heights.resize(std::size_t{out.samples} * out.samples);
    const auto* px = reinterpret_cast<const std::uint16_t*>(img.pixels.data());
    for (std::uint32_t z = 0; z < out.samples; ++z)
        for (std::uint32_t x = 0; x < out.samples; ++x)
            out.heights[std::size_t{z} * out.samples + x] = static_cast<float>(px[(std::size_t{out.samples - 1 - z} * out.samples + x) * 4]) * (1000.0f / 65535.0f);
    return true;
}

ecs::Entity simulate_scene(ecs::World& world, AcceptanceScene scene, std::uint32_t steps, std::uint32_t base_hz, const CoastGround* ground, const AfterRun& then) {
    if (scene == AcceptanceScene::OpenSea) return simulate_open_sea(world, 1, steps, base_hz, then);
    auto r = std::make_unique<Run>();
    r->scene = scene;
    const ecs::Entity subject = build(world, *r, ground);
    if (!world.alive(subject)) return subject;
    sim::Simulation sim(world, base_hz);
    if (!add_pilot(sim, *r)) return subject;
    (void)sim.run(steps);
    if (then) then(world);
    return subject;
}

SceneReport run_scene(AcceptanceScene scene, std::uint32_t steps, std::uint32_t base_hz) {
    SceneReport rep;
    if (scene == AcceptanceScene::OpenSea) {
        const OpenSeaReport o = run_open_sea(steps, 1, base_hz);
        rep.hash = o.hash;
        rep.steps = o.steps;
        rep.buoyant = 1;
        rep.afloat = o.afloat ? 1 : 0;
        rep.reached = o.boat_hit_dock;
        rep.significant_wave_height = o.significant_wave_height;
        rep.step_us = o.step_us;
        rep.buoyancy_us = o.buoyancy_us;
        return rep;
    }
    CoastGround ground;
    if (scene == AcceptanceScene::Coast) {
        std::string error;
        if (!load_coast(ground, error)) { core::emit(core::Severity::Error, "water", error); return rep; }
    }
    ecs::World w;
    auto r = std::make_unique<Run>();
    r->scene = scene;
    (void)build(w, *r, &ground);
    {
        sim::Simulation sim(w, base_hz);
        if (!add_pilot(sim, *r)) return rep;
        std::uint64_t ns0 = 0, runs0 = 0, ns1 = 0, runs1 = 0;
        buoyancy_stats(ns0, runs0);
        const std::int64_t t0 = platform::monotonic_ns();
        rep.steps = static_cast<std::uint32_t>(sim.run(steps));
        rep.step_us = static_cast<double>(platform::monotonic_ns() - t0) / 1000.0 / std::max<std::uint32_t>(1, rep.steps);
        buoyancy_stats(ns1, runs1);
        rep.buoyancy_us = runs1 > runs0 ? static_cast<double>(ns1 - ns0) / 1000.0 / static_cast<double>(runs1 - runs0) : 0;
        rep.hash = physics::state_hash(w);
        const std::uint64_t at = sim.step();
        rep.rain = weather::resolve(w, at, base_hz).rain;
        const OceanBinding ob = ocean_at(w, at, base_hz);
        rep.significant_wave_height = ob.sampler ? ob.sampler->significant_wave_height() : 0;
        if (scene == AcceptanceScene::CanalCity) {
            for (const ecs::Entity c : r->neo.crates) rep.afloat += afloat(w, c, at, base_hz) ? 1u : 0u;
            rep.buoyant = static_cast<std::uint32_t>(r->neo.crates.size()) + 1;
            const bool ball = afloat(w, r->neo.ball, at, base_hz);
            rep.afloat += ball ? 1u : 0u;
            const sp::Curve curve = sp::Curve::from(*w.get_read<sp::Spline>(r->neo.canal));
            rep.travelled = static_cast<float>(along(curve, w.get_read<scene::Transform>(r->neo.crates[0])->position) - r->neo.start);
            rep.reached = ball;
        } else {
            for (const ecs::Entity c : r->coast.crates) rep.afloat += afloat(w, c, at, base_hz) ? 1u : 0u;
            rep.buoyant = static_cast<std::uint32_t>(r->coast.crates.size());
            const Vec3 p = w.get_read<scene::Transform>(r->coast.boat)->position;
            rep.travelled = kBoatStart.x - p.x;
            rep.ground = detail::ground_height(ground, p.x, p.z);
            rep.subject = p;
            // aground: the hull touched the heightfield, its bow on the beach at the waterline, the hull above the ground, not under it
            const scene::Transform& bt = *w.get_read<scene::Transform>(r->coast.boat);
            rep.reached = r->coast.hit && detail::ground_height(ground, bow(bt).x, bow(bt).z) >= kCoastSea - 1.0f && p.y > rep.ground - 0.5f;
        }
    }
    physics::release(w);
    csg::release(w);
    sp::release(w);
    return rep;
}

}  // namespace jage::water
