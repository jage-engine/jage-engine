// Deterministic boat, canal, coast and buoyancy checks (manual 37).
#include "ocean_options.hpp"
#include "jage/water/acceptance.hpp"
#include "jage/core/command_part.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "jage/core/command.hpp"
#include "jage/core/detmath.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/json.hpp"
#include "jage/core/saturate.hpp"
#include "jage/core/probes.hpp"
#include "jage/csg/body.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/transform.hpp"
#include "jage/sim/sim.hpp"
#include "jage/water/water.hpp"
#include "jage/weather/weather.hpp"

namespace jage::water {
namespace {

using core::json::Array;
using core::json::Object;
using core::json::Value;
namespace dm = core::detmath;
constexpr double kPi = 3.14159265358979323846;

Vec3 add(Vec3 a, Vec3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
Vec3 scale(Vec3 a, float s) { return {a.x * s, a.y * s, a.z * s}; }
Vec3 rotate(schema::Quat q, Vec3 v) {
    const Vec3 u{q.x, q.y, q.z};
    const float s = q.w;
    const Vec3 c1{u.y * v.z - u.z * v.y, u.z * v.x - u.x * v.z, u.x * v.y - u.y * v.x};
    const Vec3 c2{u.y * c1.z - u.z * c1.y, u.z * c1.x - u.x * c1.z, u.x * c1.y - u.y * c1.x};
    return add(v, add(scale(c1, 2 * s), scale(c2, 2)));
}

constexpr weather::WeatherPreset kSceneWeather[3] = {weather::WeatherPreset::Clear, weather::WeatherPreset::Overcast, weather::WeatherPreset::Rain};
constexpr float kBoatMass = 900;
constexpr Vec3 kHull{2.2f, 0.9f, 5.0f};
constexpr Vec3 kWaypoints[4] = {{-24, 0, -14}, {-24, 0, 22}, {4, 0, 34}, {22, 0, 34}};

struct Scene {
    ecs::Entity boat, tower, dock, ocean;
    std::uint32_t waypoint = 0;
    bool motor = true, hit = false;
    float max_roll = 0, max_pitch = 0, turn_roll = 0, wave_roll = 0;
    double freeboard = 0;
    std::uint32_t freeboard_samples = 0;
};

ecs::Entity csg_body(ecs::World& w, Vec3 at, Vec3 size) {
    const ecs::Entity e = w.create<scene::Transform, csg::CsgBody, physics::Collider>();
    w.get<scene::Transform>(e)->position = at;
    w.add(e, ecs::type_id<scene::LocalToWorld>());
    w.get<scene::LocalToWorld>(e)->value = scene::local_matrix(*w.get_read<scene::Transform>(e));
    w.get<csg::CsgBody>(e)->source = {csg::CsgShapeKind::Box, size, 24, {}};
    w.get<physics::Collider>(e)->shape = physics::ShapeKind::Csg;
    return e;
}

// the boat: a hull box on six buoyancy points, its centre of mass low, the 25 degree soft roll limit
ecs::Entity make_boat(ecs::World& w, Vec3 at) {
    const ecs::Entity boat = w.create<scene::Transform, physics::RigidBody, physics::Collider, Buoyant>();
    w.get<scene::Transform>(boat)->position = at;
    physics::RigidBody& rb = *w.get<physics::RigidBody>(boat);
    rb.mass = kBoatMass;
    rb.center_of_mass = {0, -0.3f, 0};
    rb.angular_damping = 0.2f;
    w.get<physics::Collider>(boat)->size = kHull;
    Buoyant& b = *w.get<Buoyant>(boat);
    for (const float z : {-1.9f, 0.0f, 1.9f})
        for (const float x : {-0.75f, 0.75f}) b.points.push_back(BuoyancyPoint{{x, -0.35f, z}, 0.5f});
    b.roll_limit = 25;
    return boat;
}

ecs::Entity build(ecs::World& w, Scene& s, std::uint32_t preset) {
    physics::link_physics_components();
    csg::link_csg_components();
    link_water_components();
    weather::link_weather_components();
    const ecs::Entity we = w.create<weather::Weather>();
    w.get<weather::Weather>(we)->preset = kSceneWeather[std::min<std::uint32_t>(preset, 2)];
    const ecs::Entity sky = w.create<weather::Sky>();
    w.get<weather::Sky>(sky)->time_of_day = 10;
    s.ocean = w.create<scene::Transform, Ocean>();
    s.boat = make_boat(w, {0, 0.2f, -60});
    // the graybox tower with a doorway carved at the waterline, and the dock with its mooring notch
    s.tower = csg_body(w, {0, 10, 0}, {12, 40, 12});
    (void)csg::carve(w, s.tower, csg::CsgOp::Subtract, csg::CsgShape{csg::CsgShapeKind::Box, {3, 4, 4}, 24, {}}, csg::Mat4d::translation({0, 1.5, -6}));
    s.dock = csg_body(w, {28, 0.5f, 34}, {6, 1.4f, 12});
    (void)csg::carve(w, s.dock, csg::CsgOp::Subtract, csg::CsgShape{csg::CsgShapeKind::Box, {1.5f, 2, 2}, 24, {}}, csg::Mat4d::translation({25, 0.5, 30}));
    csg::update(w, true);
    return s.boat;
}

// the game's step: a waypoint pilot with thrust at the centre of mass and a speed-scaled rudder torque, the dock contact, the stats
void game_step(ecs::World& w, Scene& s, const sim::Tick& tick) {
    const scene::Transform tr = *w.get_read<scene::Transform>(s.boat);
    const Vec3 forward = rotate(tr.rotation, {0, 0, 1});
    bool turning = false;
    if (s.motor) {
        const Vec3 target = kWaypoints[s.waypoint];
        const double dx = static_cast<double>(target.x - tr.position.x), dz = static_cast<double>(target.z - tr.position.z);
        if (dx * dx + dz * dz < 36.0 && s.waypoint + 1 < 4) ++s.waypoint;
        double err = dm::atan2(dx, dz) - dm::atan2(static_cast<double>(forward.x), static_cast<double>(forward.z));
        while (err > kPi) err -= 2 * kPi;
        while (err < -kPi) err += 2 * kPi;
        turning = std::fabs(err) > 10.0 * kPi / 180.0;
        const float flat = std::sqrt(forward.x * forward.x + forward.z * forward.z);
        const Vec3 thrust = flat > 0.1f ? Vec3{forward.x / flat * 3600, 0, forward.z / flat * 3600} : Vec3{};
        physics::add_force(w, s.boat, thrust);
        const physics::BodyState st = physics::body_state(w, s.boat);
        const float speed = std::sqrt(st.linear_velocity.x * st.linear_velocity.x + st.linear_velocity.z * st.linear_velocity.z);
        const float steer = static_cast<float>(std::clamp(err * 2.0, -1.0, 1.0));
        physics::add_torque(w, s.boat, {0, steer * 2600 * std::clamp(speed / 3.0f, 0.3f, 1.5f), 0});
    }
    for (const physics::ContactEvent& e : physics::take_events(w))
        if (e.kind == physics::ContactEvent::Kind::CollisionEnter && ((e.a == s.boat && e.b == s.dock) || (e.a == s.dock && e.b == s.boat))) { s.hit = true; s.motor = false; }
    if (tick.step > core::saturate_cast<std::uint64_t>(3.0 / tick.dt)) {
        const double qx = static_cast<double>(tr.rotation.x), qy = static_cast<double>(tr.rotation.y), qz = static_cast<double>(tr.rotation.z), qw = static_cast<double>(tr.rotation.w);
        const float roll = static_cast<float>(std::fabs(dm::asin(std::clamp(2.0 * (qw * qz + qx * qy), -1.0, 1.0)) * 180.0 / kPi));
        s.max_roll = std::max(s.max_roll, roll);
        // the pilot turning the hull to a waypoint more than 10 degrees off its heading, or holding its course (the waves alone)
        float& part = turning ? s.turn_roll : s.wave_roll;
        part = std::max(part, roll);
        s.max_pitch = std::max(s.max_pitch, static_cast<float>(std::fabs(dm::asin(std::clamp(2.0 * (qw * qx - qy * qz), -1.0, 1.0)) * 180.0 / kPi)));
        SurfaceSample water;
        if (sample_water(w, tr.position, tick.step, core::saturate_cast<std::uint32_t>(std::round(1.0 / tick.dt)), water)) {
            const Vec3 deck = add(tr.position, rotate(tr.rotation, {0, kHull.y * 0.5f, 0}));
            s.freeboard += static_cast<double>(deck.y - water.height);
            ++s.freeboard_samples;
        }
    }
}

}  // namespace

ecs::Entity build_open_sea(ecs::World& world, std::uint32_t weather_preset) {
    Scene s;
    return build(world, s, weather_preset);
}

ecs::Entity simulate_open_sea(ecs::World& world, std::uint32_t weather_preset, std::uint32_t steps, std::uint32_t base_hz, const AfterRun& then) {
    Scene s;
    const ecs::Entity boat = build(world, s, weather_preset);
    sim::Simulation sim(world, base_hz);
    sim::System game;
    game.name = "water.open_sea";
    game.subsystem = "water";
    game.group = sim::Group::Simulation;
    game.user = &s;
    game.main = [](ecs::World& w, const sim::Tick& tick, void* user) { game_step(w, *static_cast<Scene*>(user), tick); };
    std::string error;
    if (sim.add(std::move(game), &error) == sim::kNoSystem) { core::emit(core::Severity::Error, "water", error); return boat; }
    (void)sim.run(steps);
    if (then) then(world);
    return boat;
}

OpenSeaReport run_open_sea(std::uint32_t steps, std::uint32_t weather_preset, std::uint32_t base_hz) {
    OpenSeaReport r;
    ecs::World w;
    Scene s;
    build(w, s, weather_preset);
    {
        sim::Simulation sim(w, base_hz);
        sim::System game;
        game.name = "water.open_sea";
        game.subsystem = "water";
        game.group = sim::Group::Simulation;
        game.user = &s;
        game.main = [](ecs::World& world, const sim::Tick& tick, void* user) { game_step(world, *static_cast<Scene*>(user), tick); };
        std::string error;
        if (sim.add(std::move(game), &error) == sim::kNoSystem) { core::emit(core::Severity::Error, "water", error); return r; }
        std::uint64_t ns0 = 0, runs0 = 0, ns1 = 0, runs1 = 0;
        buoyancy_stats(ns0, runs0);
        const std::int64_t t0 = platform::monotonic_ns();
        r.steps = static_cast<std::uint32_t>(sim.run(steps));
        r.step_us = static_cast<double>(platform::monotonic_ns() - t0) / 1000.0 / std::max<std::uint32_t>(1, r.steps);
        buoyancy_stats(ns1, runs1);
        r.buoyancy_us = runs1 > runs0 ? static_cast<double>(ns1 - ns0) / 1000.0 / static_cast<double>(runs1 - runs0) : 0;
        r.hash = physics::state_hash(w);
        r.boat = w.get_read<scene::Transform>(s.boat)->position;
        r.max_roll = s.max_roll;
        r.turn_roll = s.turn_roll;
        r.wave_roll = s.wave_roll;
        r.max_pitch = s.max_pitch;
        r.boat_hit_dock = s.hit;
        r.mean_freeboard = s.freeboard_samples > 0 ? static_cast<float>(s.freeboard / s.freeboard_samples) : 0;
        SurfaceSample water;
        r.afloat = sample_water(w, r.boat, sim.step(), base_hz, water) && r.boat.y > water.height - 1.0f;
        const OceanBinding ob = ocean_at(w, sim.step(), base_hz);
        r.significant_wave_height = ob.sampler ? ob.sampler->significant_wave_height() : 0;
    }
    physics::release(w);
    return r;
}

namespace {
// a debris crate's buoyancy points in its space: one at the centre, four at the bottom corners, or six in two rows of three
void debris_points(Buoyant& b, std::uint32_t points) {
    if (points >= 6) {
        for (const float z : {-0.3f, 0.0f, 0.3f})
            for (const float x : {-0.3f, 0.3f}) b.points.push_back(BuoyancyPoint{{x, -0.1f, z}, 0.18f});
    } else if (points >= 4) {
        for (const float z : {-0.3f, 0.3f})
            for (const float x : {-0.3f, 0.3f}) b.points.push_back(BuoyancyPoint{{x, -0.1f, z}, 0.2f});
    } else {
        b.points.push_back(BuoyancyPoint{{0, 0, 0}, 0.32f});
    }
}
}  // namespace

DebrisReport run_debris(std::uint32_t bodies, std::uint32_t points, std::uint32_t steps, std::uint32_t base_hz, DebrisPlace place) {
    DebrisReport r;
    r.bodies = bodies;
    r.points = points >= 6 ? 6 : points >= 4 ? 4 : 1;
    r.workers = jobs::started() ? jobs::worker_count() : 1;
    ecs::World w;
    physics::link_physics_components();
    link_water_components();
    weather::link_weather_components();
    weather::Weather& x = *w.get<weather::Weather>(w.create<weather::Weather>());
    x.preset = weather::WeatherPreset::Custom;
    x.wind_speed = 6;
    x.wind_direction = 40;
    x.gustiness = 0.3f;
    x.cloud_coverage = 0.45f;
    x.fog_density = 0.0045f;
    Ocean& o = *w.get<Ocean>(w.create<scene::Transform, Ocean>());
    o.preset = OceanPreset::Swell;
    o.seed = 2026;
    o.weather = WeatherLink::Follow;
    const OceanBinding sea = ocean_at(w, 0, base_hz);
    r.crest = crest_bound(sea);
    constexpr float kCrateHalf = 0.25f, kDockTop = 5.0f - kCrateHalf;
    if (place == DebrisPlace::Dock) {
        // the dock under the route, its top 4.75 m up: the crates' centres rest 5 m up
        const ecs::Entity dock = w.create<scene::Transform, physics::Collider>();
        w.get<scene::Transform>(dock)->position = {500, kDockTop - 0.5f, -120};
        w.get<physics::Collider>(dock)->size = {1040, 1, 40};
    }
    if (place == DebrisPlace::Lake) {
        // a lake along the route, its surface 5 m over the sea
        const ecs::Entity lake = w.create<scene::Transform, Water>();
        w.get<scene::Transform>(lake)->position = {500, 3, -120};
        w.get<Water>(lake)->size = {1040, 4, 40};
    }
    const float y0 = place == DebrisPlace::Dock ? kDockTop + kCrateHalf : place == DebrisPlace::Lake ? 5.0f : place == DebrisPlace::Drop ? r.crest + 1.0f + kCrateHalf + 0.1f : 0.0f;
    std::vector<ecs::Entity> crates;
    for (std::uint32_t i = 0; i < bodies; ++i) {
        const ecs::Entity e = w.create<scene::Transform, physics::RigidBody, physics::Collider, Buoyant>();
        scene::Transform& t = *w.get<scene::Transform>(e);
        t.position = {1000.0f * (static_cast<float>(i) + 0.5f) / static_cast<float>(bodies), y0, -120.0f + 6.0f * static_cast<float>(static_cast<int>((i * 7) % 5) - 2)};
        const double yaw = static_cast<double>(i * 37 % 360) * kPi / 360.0;
        t.rotation = {0, static_cast<float>(dm::sin(yaw)), 0, static_cast<float>(dm::cos(yaw))};
        physics::RigidBody& rb = *w.get<physics::RigidBody>(e);
        rb.mass = 40;
        rb.angular_damping = 0.3f;
        w.get<physics::Collider>(e)->size = {0.8f, 2 * kCrateHalf, 0.8f};
        debris_points(*w.get<Buoyant>(e), r.points);
        crates.push_back(e);
    }
    {
        sim::Simulation sim(w, base_hz);
        const std::uint32_t block = 60, blocks = std::max<std::uint32_t>(1, (steps + block - 1) / block);
        const BuoyancyCost start = buoyancy_cost();
        BuoyancyCost sum, last = start;
        std::uint64_t runs = 0;
        std::vector<double> means;
        for (std::uint32_t k = 0; k < blocks; ++k) {
            r.steps += static_cast<std::uint32_t>(sim.run(std::min(block, steps - std::min(steps, k * block))));
            const BuoyancyCost now = buoyancy_cost();
            const std::uint64_t n = now.runs - last.runs;
            // the first block builds the sampler and warms the caches: kept out of the means when there are others
            if (n > 0 && (k > 0 || blocks == 1)) {
                runs += n;
                sum.total_ns += now.total_ns - last.total_ns;
                sum.time_terms_ns += now.time_terms_ns - last.time_terms_ns;
                sum.points_ns += now.points_ns - last.points_ns;
                means.push_back(static_cast<double>(now.total_ns - last.total_ns) / 1000.0 / static_cast<double>(n));
            }
            last = now;
        }
        const double per = runs > 0 ? 1.0 / 1000.0 / static_cast<double>(runs) : 0;
        r.buoyancy_us = static_cast<double>(sum.total_ns) * per;
        r.time_terms_us = static_cast<double>(sum.time_terms_ns) * per;
        r.points_us = static_cast<double>(sum.points_ns) * per;
        r.forces_us = std::max(0.0, r.buoyancy_us - r.time_terms_us - r.points_us);
        r.sampled = last.points - start.points;
        r.dry = last.dry_points - start.dry_points;
        std::sort(means.begin(), means.end());
        r.median_us = means.empty() ? 0 : means.size() % 2 == 1 ? means[means.size() / 2] : 0.5 * (means[means.size() / 2 - 1] + means[means.size() / 2]);
        r.hash = physics::state_hash(w);
        // afloat: the crate's uppermost face over the water at its position (a capsized crate floats on its top)
        for (const ecs::Entity e : crates) {
            const scene::Transform& t = *w.get_read<scene::Transform>(e);
            const float up = std::max({std::fabs(rotate(t.rotation, {1, 0, 0}).y) * 0.4f, std::fabs(rotate(t.rotation, {0, 1, 0}).y) * kCrateHalf, std::fabs(rotate(t.rotation, {0, 0, 1}).y) * 0.4f});
            const Vec3 top{t.position.x, t.position.y + up, t.position.z};
            SurfaceSample s;
            if (sample_water(w, t.position, sim.step(), base_hz, s) && top.y > s.height) ++r.afloat;
        }
    }
    physics::release(w);
    return r;
}

ecs::Entity highest_sea(ecs::World& w) {
    link_water_components();
    weather::link_weather_components();
    weather::Weather& x = *w.get<weather::Weather>(w.create<weather::Weather>());
    x.preset = weather::WeatherPreset::Custom;
    x.wind_speed = 14;
    x.wind_direction = 40;
    x.gustiness = 0.3f;
    x.cloud_coverage = 0.45f;
    x.fog_density = 0.0045f;
    const ecs::Entity oe = w.create<scene::Transform, Ocean>();
    Ocean& o = *w.get<Ocean>(oe);
    o.preset = OceanPreset::Swell;
    o.seed = 2026;
    o.weather = WeatherLink::Follow;
    return oe;
}

namespace {
// the deck scene's state: the boat, the character on its deck and what the steps measured
struct Deck {
    ecs::Entity boat, character;
    bool drive = false, settled = false, on_deck = true, finite = true;
    float rest = 0, low = 0, high = 0, max_penetration = 0, max_roll = 0, heading0 = 0, heading = 0;
    double speed_sum = 0;
    std::uint32_t speed_samples = 0;
    std::uint64_t speed_from = 0;
};
constexpr double kDeckSettle = 3, kDeckTurnAt = 23, kDeckSpeed = 3;

float heading_of(schema::Quat q) {
    const Vec3 f = rotate(q, {0, 0, 1});
    return static_cast<float>(dm::atan2(static_cast<double>(f.x), static_cast<double>(f.z)) * 180.0 / kPi);
}
bool finite3(Vec3 v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); }

// the game's step: driven, the speed and heading held by thrust and a rudder torque; the character's idle motor step; the measures
void deck_step(ecs::World& w, Deck& d, const sim::Tick& tick) {
    const scene::Transform tr = *w.get_read<scene::Transform>(d.boat);
    const double t = static_cast<double>(tick.step) * tick.dt;
    const physics::BodyState st = physics::body_state(w, d.boat);
    const float speed = std::sqrt(st.linear_velocity.x * st.linear_velocity.x + st.linear_velocity.z * st.linear_velocity.z);
    d.heading = heading_of(tr.rotation);
    if (d.drive && t >= kDeckSettle) {
        if (t < kDeckSettle + 0.5 * tick.dt) d.heading0 = d.heading;
        const Vec3 forward = rotate(tr.rotation, {0, 0, 1});
        const float flat = std::sqrt(forward.x * forward.x + forward.z * forward.z);
        const float push = std::clamp((static_cast<float>(kDeckSpeed) - speed) * 8000.0f, -3000.0f, 8000.0f);
        if (flat > 0.1f) physics::add_force(w, d.boat, {forward.x / flat * push, 0, forward.z / flat * push});
        double err = static_cast<double>(d.heading0) + (t >= kDeckTurnAt ? 90.0 : 0.0) - static_cast<double>(d.heading);
        while (err > 180) err -= 360;
        while (err < -180) err += 360;
        const float steer = static_cast<float>(std::clamp(err / 90.0 * 4.0, -1.0, 1.0));
        physics::add_torque(w, d.boat, {0, steer * 2600 * std::clamp(speed / 3.0f, 0.3f, 1.5f), 0});
    }
    physics::MotorInput idle;
    idle.gait = physics::Gait::Idle;
    (void)physics::motor_step(w, d.character, idle, static_cast<float>(tick.dt));
    // the character in the boat's space against the deck, the top of the hull
    const Vec3 c = w.get_read<scene::Transform>(d.character)->position;
    const Vec3 rel{c.x - tr.position.x, c.y - tr.position.y, c.z - tr.position.z};
    const Vec3 local = rotate({-tr.rotation.x, -tr.rotation.y, -tr.rotation.z, tr.rotation.w}, rel);
    const float height = local.y - kHull.y * 0.5f;
    d.finite = d.finite && finite3(c) && finite3(tr.position) && finite3(st.linear_velocity) && finite3(st.angular_velocity) && std::isfinite(tr.rotation.w);
    if (t < kDeckSettle) return;
    const physics::CharacterMotor& m = *w.get_read<physics::CharacterMotor>(d.character);
    if (!d.settled) { d.settled = true; d.rest = d.low = d.high = height; }
    d.low = std::min(d.low, height);
    d.high = std::max(d.high, height);
    d.max_penetration = std::max(d.max_penetration, -height);
    d.on_deck = d.on_deck && std::fabs(local.x) <= kHull.x * 0.5f && std::fabs(local.z) <= kHull.z * 0.5f && m.grounded && m.ground.id == d.boat.id();
    const double qx = static_cast<double>(tr.rotation.x), qy = static_cast<double>(tr.rotation.y), qz = static_cast<double>(tr.rotation.z), qw = static_cast<double>(tr.rotation.w);
    d.max_roll = std::max(d.max_roll, static_cast<float>(std::fabs(dm::asin(std::clamp(2.0 * (qw * qz + qx * qy), -1.0, 1.0)) * 180.0 / kPi)));
    if (tick.step >= d.speed_from) { d.speed_sum += static_cast<double>(speed); ++d.speed_samples; }
}
}  // namespace

DeckReport run_deck(std::uint32_t steps, bool drive, std::uint32_t base_hz) {
    DeckReport r;
    r.workers = jobs::started() ? jobs::worker_count() : 1;
    ecs::World w;
    physics::link_physics_components();
    const ecs::Entity oe = highest_sea(w);
    (void)oe;
    Deck d;
    d.drive = drive;
    d.boat = make_boat(w, {0, 0.2f, 0});
    d.character = w.create<scene::Transform, physics::CharacterMotor>();
    w.get<scene::Transform>(d.character)->position = {0, 0.2f + kHull.y * 0.5f + 0.05f, 0};
    d.speed_from = steps > 10 * base_hz ? steps - 10 * base_hz : 0;
    {
        sim::Simulation sim(w, base_hz);
        sim::System game;
        game.name = "water.deck";
        game.subsystem = "water";
        game.group = sim::Group::Simulation;
        game.user = &d;
        game.main = [](ecs::World& world, const sim::Tick& tick, void* user) { deck_step(world, *static_cast<Deck*>(user), tick); };
        std::string error;
        if (sim.add(std::move(game), &error) == sim::kNoSystem) { core::emit(core::Severity::Error, "water", error); return r; }
        r.steps = static_cast<std::uint32_t>(sim.run(steps));
        const scene::Transform& ct = *w.get_read<scene::Transform>(d.character);
        const physics::CharacterMotor& m = *w.get_read<physics::CharacterMotor>(d.character);
        const float pose[10] = {ct.position.x, ct.position.y, ct.position.z, m.planar_velocity.x, m.planar_velocity.y, m.planar_velocity.z, m.vertical_velocity, m.yaw, m.ground_local.y, m.grounded ? 1.0f : 0.0f};
        r.hash = core::xxh64(pose, sizeof pose, physics::state_hash(w));
        // afloat: the deck's centre over the water at the boat
        const scene::Transform& bt = *w.get_read<scene::Transform>(d.boat);
        const Vec3 deck = add(bt.position, rotate(bt.rotation, {0, kHull.y * 0.5f, 0}));
        SurfaceSample water;
        r.afloat = sample_water(w, bt.position, sim.step(), base_hz, water) && deck.y > water.height;
        const OceanBinding ob = ocean_at(w, sim.step(), base_hz);
        r.significant_wave_height = ob.sampler ? ob.sampler->significant_wave_height() : 0;
        r.peak_period = ob.present ? static_cast<float>(peak_period(ob.state)) : 0;
    }
    r.finite = d.finite;
    r.on_deck = d.on_deck && d.settled;
    r.max_roll = d.max_roll;
    r.rest_height = d.rest;
    r.height_low = d.low;
    r.height_high = d.high;
    r.max_penetration = d.max_penetration;
    r.speed = d.speed_samples > 0 ? static_cast<float>(d.speed_sum / d.speed_samples) : 0;
    double turned = static_cast<double>(d.heading) - static_cast<double>(d.heading0);
    while (turned > 180) turned -= 360;
    while (turned < -180) turned += 360;
    r.heading_change = drive ? static_cast<float>(turned) : 0;
    physics::release(w);
    return r;
}

namespace {

using command::hex;
using command::option;
using command::print;
using command::vec;
bool has_flag(std::span<const std::string_view> args, std::string_view name) { return std::find(args.begin(), args.end(), name) != args.end(); }
std::uint32_t weather_index(std::string_view s) { return s == "calm" ? 0u : s == "rough" ? 2u : 1u; }
Value report_value(const OpenSeaReport& r) {
    return Value(Object{{"steps", Value(static_cast<std::int64_t>(r.steps))}, {"hash", Value(hex(r.hash))}, {"boat", vec(r.boat)}, {"max_roll", Value(static_cast<double>(r.max_roll))},
                        {"turn_roll", Value(static_cast<double>(r.turn_roll))}, {"wave_roll", Value(static_cast<double>(r.wave_roll))}, {"max_pitch", Value(static_cast<double>(r.max_pitch))}, {"mean_freeboard", Value(static_cast<double>(r.mean_freeboard))}, {"boat_hit_dock", Value(r.boat_hit_dock)},
                        {"afloat", Value(r.afloat)}, {"significant_wave_height", Value(static_cast<double>(r.significant_wave_height))}, {"step_us", Value(r.step_us)}, {"buoyancy_us", Value(r.buoyancy_us)}});
}

bool scene_from(std::string_view s, AcceptanceScene& out) {
    if (s == "open-sea") out = AcceptanceScene::OpenSea;
    else if (s == "canal-city") out = AcceptanceScene::CanalCity;
    else if (s == "coast") out = AcceptanceScene::Coast;
    else return false;
    return true;
}
Value scene_value(const SceneReport& r) {
    return Value(Object{{"steps", Value(static_cast<std::int64_t>(r.steps))}, {"hash", Value(hex(r.hash))}, {"buoyant", Value(static_cast<std::int64_t>(r.buoyant))},
                        {"afloat", Value(static_cast<std::int64_t>(r.afloat))}, {"travelled", Value(static_cast<double>(r.travelled))}, {"reached", Value(r.reached)},
                        {"ground", Value(static_cast<double>(r.ground))}, {"subject", vec(r.subject)}, {"rain", Value(static_cast<double>(r.rain))},
                        {"significant_wave_height", Value(static_cast<double>(r.significant_wave_height))}, {"step_us", Value(r.step_us)}, {"buoyancy_us", Value(r.buoyancy_us)}});
}

int cmd_scene(std::span<const std::string_view> args) {
    if (args.empty()) { std::fputs(core::usage_text(*core::find_command("ocean")).c_str(), stdout); return 2; }
    const std::string_view sub = args[0];
    const std::span<const std::string_view> rest = args.subspan(1);
    if (sub == "scene") {
        const unsigned threads = static_cast<unsigned>(std::atoi(option(rest, "--threads", "0").c_str()));
        if (!jobs::started()) jobs::start(threads);
        const auto hz = static_cast<std::uint32_t>(std::max(1, std::atoi(option(rest, "--hz", "30").c_str())));
        const std::string name = option(rest, "--scene", "open-sea");
        AcceptanceScene scene = AcceptanceScene::OpenSea;
        if (!scene_from(name, scene)) { std::printf("unknown scene %s: open-sea, canal-city or coast\n", name.c_str()); return 2; }
        const auto steps = static_cast<std::uint32_t>(std::max(1, std::atoi(option(rest, "--steps", scene == AcceptanceScene::OpenSea ? "1200" : "1800").c_str())));
        Value v = scene == AcceptanceScene::OpenSea ? report_value(run_open_sea(steps, weather_index(option(rest, "--weather", "medium")), hz)) : scene_value(run_scene(scene, steps, hz));
        v.as_object().push_back({"scene", Value(scene == AcceptanceScene::Coast ? std::string("coast") : name)});
        v.as_object().push_back({"workers", Value(static_cast<std::int64_t>(jobs::worker_count()))});
        print(v);
        return 0;
    }
    if (sub == "debris") {
        const unsigned threads = static_cast<unsigned>(std::atoi(option(rest, "--threads", "0").c_str()));
        if (!jobs::started()) jobs::start(threads);
        const auto bodies = static_cast<std::uint32_t>(std::max(1, std::atoi(option(rest, "--bodies", "50").c_str())));
        const auto points = static_cast<std::uint32_t>(std::max(1, std::atoi(option(rest, "--points", "4").c_str())));
        const auto steps = static_cast<std::uint32_t>(std::max(1, std::atoi(option(rest, "--steps", "600").c_str())));
        const auto hz = static_cast<std::uint32_t>(std::max(1, std::atoi(option(rest, "--hz", "60").c_str())));
        const std::string where = option(rest, "--place", "sea");
        const DebrisPlace place = where == "dock" ? DebrisPlace::Dock : where == "drop" ? DebrisPlace::Drop : where == "lake" ? DebrisPlace::Lake : DebrisPlace::Sea;
        if (where != "sea" && where != "dock" && where != "drop" && where != "lake") { std::printf("unknown place %s: sea, dock, drop or lake\n", where.c_str()); return 2; }
        buoyancy_short_path(option(rest, "--short-path", "on") != "off");
        const DebrisReport d = run_debris(bodies, points, steps, hz, place);
        buoyancy_short_path(true);
        print(Value(Object{{"bodies", Value(static_cast<std::int64_t>(d.bodies))}, {"points", Value(static_cast<std::int64_t>(d.points))}, {"workers", Value(static_cast<std::int64_t>(d.workers))},
                           {"steps", Value(static_cast<std::int64_t>(d.steps))}, {"hash", Value(hex(d.hash))}, {"afloat", Value(static_cast<std::int64_t>(d.afloat))}, {"buoyancy_us", Value(d.buoyancy_us)},
                           {"median_us", Value(d.median_us)}, {"sampled", Value(static_cast<std::int64_t>(d.sampled))}, {"dry", Value(static_cast<std::int64_t>(d.dry))}, {"crest_bound", Value(static_cast<double>(d.crest))}, {"place", Value(where)}, {"time_terms_us", Value(d.time_terms_us)}, {"points_us", Value(d.points_us)}, {"forces_us", Value(d.forces_us)}}));
        return 0;
    }
    if (sub == "deck") {
        const unsigned threads = static_cast<unsigned>(std::atoi(option(rest, "--threads", "0").c_str()));
        if (!jobs::started()) jobs::start(threads);
        const bool drive = has_flag(rest, "--drive");
        const auto hz = static_cast<std::uint32_t>(std::max(1, std::atoi(option(rest, "--hz", "60").c_str())));
        const auto steps = static_cast<std::uint32_t>(std::max(1, std::atoi(option(rest, "--steps", drive ? "3600" : "36000").c_str())));
        const DeckReport d = run_deck(steps, drive, hz);
        print(Value(Object{{"steps", Value(static_cast<std::int64_t>(d.steps))}, {"workers", Value(static_cast<std::int64_t>(d.workers))}, {"hash", Value(hex(d.hash))},
                           {"afloat", Value(d.afloat)}, {"finite", Value(d.finite)}, {"on_deck", Value(d.on_deck)}, {"max_roll", Value(static_cast<double>(d.max_roll))},
                           {"rest_height", Value(static_cast<double>(d.rest_height))}, {"height_low", Value(static_cast<double>(d.height_low))}, {"height_high", Value(static_cast<double>(d.height_high))},
                           {"max_penetration", Value(static_cast<double>(d.max_penetration))}, {"speed", Value(static_cast<double>(d.speed))}, {"heading_change", Value(static_cast<double>(d.heading_change))},
                           {"significant_wave_height", Value(static_cast<double>(d.significant_wave_height))}, {"peak_period_s", Value(static_cast<double>(d.peak_period))}}));
        return 0;
    }
    std::printf("unknown ocean command %.*s\n", static_cast<int>(sub.size()), sub.data());
    return 2;
}

// the open sea: the boat floats around the tower into the dock in medium weather, and two runs give one hash
bool probe_open_sea() {
    const OpenSeaReport a = run_open_sea(900, 1), b = run_open_sea(900, 1);
    if (a.hash != b.hash) { core::emit(core::Severity::Error, "water", "two runs of the open-sea scene differ"); return false; }
    if (!a.afloat || !a.boat_hit_dock) { core::emit(core::Severity::Error, "water", "the boat sank or did not reach the dock"); return false; }
    return true;
}

// the canal city: the crates float down the canal with its flow, the ball floats in the plaza pool, two runs give one hash
bool probe_canal_city() {
    const SceneReport a = run_scene(AcceptanceScene::CanalCity, 900), b = run_scene(AcceptanceScene::CanalCity, 900);
    if (a.hash != b.hash) { core::emit(core::Severity::Error, "water", "two runs of the canal city differ"); return false; }
    if (a.afloat != a.buoyant || a.travelled < 10 || a.rain <= 0) { core::emit(core::Severity::Error, "water", "a crate sank, the canal did not carry it or it did not rain"); return false; }
    return true;
}

// the coast: the boat runs aground on the heightfield and lies on it, the crates float as the rain comes in, one hash
bool probe_coast() {
    const SceneReport a = run_scene(AcceptanceScene::Coast, 1800), b = run_scene(AcceptanceScene::Coast, 1800);
    if (a.hash != b.hash) { core::emit(core::Severity::Error, "water", "two runs of the coast differ"); return false; }
    if (!a.reached || a.afloat != a.buoyant) { core::emit(core::Severity::Error, "water", "the boat did not beach on the coast or a crate sank"); return false; }
    return true;
}

// the deck: a character stands on the idle boat at the slice's highest sea for five seconds, carried, two runs give one hash
bool probe_deck() {
    const DeckReport a = run_deck(300, false), b = run_deck(300, false);
    if (a.hash != b.hash) { core::emit(core::Severity::Error, "water", "two runs of the deck differ"); return false; }
    if (!a.afloat || !a.finite || !a.on_deck) { core::emit(core::Severity::Error, "water", "the boat sank or the character left its deck"); return false; }
    return true;
}

// the drift debris: fifty crates of four points float for two seconds, two runs give one hash; on the dock no point is sampled
bool probe_debris() {
    const DebrisReport a = run_debris(50, 4, 120), b = run_debris(50, 4, 120), dock = run_debris(50, 4, 120, 60, DebrisPlace::Dock);
    if (a.hash != b.hash) { core::emit(core::Severity::Error, "water", "two runs of the drift debris differ"); return false; }
    if (a.afloat != a.bodies || a.steps != 120) { core::emit(core::Severity::Error, "water", "a debris crate sank"); return false; }
    if (dock.sampled != 0 || dock.dry != 200u * 119u) { core::emit(core::Severity::Error, "water", "the crates on the dock went through the sampler"); return false; }
    return true;
}

}  // namespace
}  // namespace jage::water

JAGE_REGISTER(::jage::core::command_parts, ::jage::core::CommandPart{"ocean", "scene", "[--scene open-sea|canal-city|coast] [--weather calm|medium|rough] [--steps n] [--hz n] [--threads n]", &jage::water::cmd_scene,
              {.values = "scene weather steps hz threads"}});
JAGE_REGISTER(::jage::core::command_parts, ::jage::core::CommandPart{"ocean", "debris", "[--bodies n] [--points 1|4|6] [--place sea|dock|drop|lake] [--short-path on|off] [--steps n] [--hz n] [--threads n]", &jage::water::cmd_scene,
              {.values = "bodies place short-path"}});
JAGE_REGISTER(::jage::core::command_parts, ::jage::core::CommandPart{"ocean", "deck", "[--drive] [--steps n] [--hz n] [--threads n]", &jage::water::cmd_scene,
              {.flags = "drive"}});
JAGE_TEST_SCENE_PROBE("open_sea", "water", &jage::water::probe_open_sea);
JAGE_TEST_SCENE_PROBE("canal_city", "water", &jage::water::probe_canal_city);
JAGE_TEST_SCENE_PROBE("coast", "water", &jage::water::probe_coast);
JAGE_TEST_SCENE_PROBE("debris", "water", &jage::water::probe_debris);
JAGE_TEST_SCENE_PROBE("deck", "water", &jage::water::probe_deck);
