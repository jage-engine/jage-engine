// The geo-ships simulation scenario (kept separate from probe.cpp so shipped players do not link CLI/test-scene probes).
#include "ships_scenario.hpp"

#include <algorithm>
#include <vector>

#include "jage/core/rng.hpp"
#include "jage/scene/components.hpp"

#if defined(__clang__)
#pragma STDC FP_CONTRACT OFF
#pragma clang fp contract(off)
#elif defined(_MSC_VER)
#pragma fp_contract(off)
#else
#pragma STDC FP_CONTRACT OFF
#endif

JAGE_COMPONENT(GeoShip, 1) { b.internal(); JAGE_FIELD(speed); JAGE_FIELD(heading); }
JAGE_COMPONENT(GeoChase, 1) { b.internal(); JAGE_FIELD(target); JAGE_FIELD(back); JAGE_FIELD(up); }

namespace jage::geo {
namespace g = core::geo;
namespace {

core::Quatd heading_rotation(double heading) noexcept {
    double s = 0, c = 0;
    g::sincosd(-heading / 2, s, c);
    return {0, s, 0, c};
}

// chunks, Simulation: every ship moves speed * dt along its heading in the level frame at its position
void sys_motion(ecs::World&, ecs::ChunkView& v, const sim::Tick& t, void*) {
    const std::span<const GeoShip> ship = v.get_read<GeoShip>();
    const std::span<WorldPosition> pos = v.get<WorldPosition>();
    for (std::uint32_t i = 0; i < v.count; ++i) {
        double s = 0, c = 0;
        g::sincosd(ship[i].heading, s, c);
        const double d = ship[i].speed * t.dt;
        const g::LocalFrame here = g::enu_frame_at(pos[i].ecef);
        pos[i].ecef = g::from_enu(here, core::Vec3d{s * d, c * d, 0});
        pos[i].rotation = heading_rotation(ship[i].heading);
    }
}

// main thread, Simulation after the motion: a chase camera behind and above its target
void sys_chase(ecs::World& w, const sim::Tick&, void* user) {
    detail::Ships& d = *static_cast<detail::Ships*>(user);
    for (ecs::ChunkView& v : d.chasers.chunks()) {
        const std::span<const GeoChase> chase = v.get_read<GeoChase>();
        const std::span<const ecs::Entity> ents = v.entities();
        for (std::uint32_t i = 0; i < v.count; ++i) {
            const ecs::Entity target = ecs::Entity::from_id(chase[i].target.id);
            const WorldPosition* tp = w.alive(target) ? w.get_read<WorldPosition>(target) : nullptr;
            if (tp == nullptr) continue;
            const GeoShip* ts = w.get_read<GeoShip>(target);
            const double heading = ts != nullptr ? ts->heading : 0;
            double s = 0, c = 0;
            g::sincosd(heading, s, c);
            const g::LocalFrame here = g::enu_frame_at(tp->ecef);
            WorldPosition& cam = *w.get<WorldPosition>(ents[i]);
            cam.ecef = g::from_enu(here, core::Vec3d{-s * chase[i].back, -c * chase[i].back, chase[i].up});
            cam.rotation = heading_rotation(heading);
        }
    }
}

JAGE_SYSTEM("ship-motion", "geo-ships") {
    s.internal();
    s.reads<GeoShip, WorldPosition>().writes<WorldPosition>().doc("geo ships scenario: every ship moves speed times dt along its heading in the level frame at its position");
}
JAGE_SYSTEM("chase-camera", "geo-ships") {
    s.internal();
    s.order(100).reads<GeoChase, GeoShip, WorldPosition>().writes<WorldPosition>().doc("geo ships scenario, main thread: a chase camera behind and above its target");
}

}  // namespace

namespace detail {

Ships::Ships(ecs::World& w)
    : ships(w, ecs::QueryDesc{{ecs::type_id<GeoShip>(), ecs::type_id<WorldPosition>()}, {}, {}, {}, false}),
      chasers(w, ecs::QueryDesc{{ecs::type_id<GeoChase>(), ecs::type_id<WorldPosition>()}, {}, {}, {}, false}) {}

bool add_ship_systems(sim::Simulation& sim, Ships& d, std::string& error) {
    sim::System motion = sim::declared("ship-motion");
    motion.query = &d.ships;
    motion.each = &sys_motion;
    sim::System chase = sim::declared("chase-camera");
    chase.main = &sys_chase;
    chase.user = &d;
    return sim.add(motion, &error) != sim::kNoSystem && sim.add(chase, &error) != sim::kNoSystem;
}

ecs::Entity make_ship(ecs::World& w, double lat, double lon, double heading, double speed) {
    scene::link_builtin_components();
    const ecs::Entity e = w.create<WorldPosition, scene::Transform, GeoShip>();
    *w.get<WorldPosition>(e) = from_geodetic(g::Geodetic{lat, lon, 0}, heading);
    *w.get<GeoShip>(e) = GeoShip{speed, heading};
    return e;
}

ecs::Entity make_chase(ecs::World& w, ecs::Entity target) {
    scene::link_builtin_components();
    const ecs::Entity cam = w.create<WorldPosition, scene::Transform, GeoChase>();
    w.get<GeoChase>(cam)->target.id = target.id();
    return cam;
}

// `geo-ships`: random courses within 100 km of 54.5 N 10.5 E; the origin follows the chase camera
std::unique_ptr<sim::ScenarioData> create_ships(sim::Simulation& sim, ecs::World& w, std::uint64_t seed, std::size_t entities, std::string& error) {
    auto d = std::make_unique<Ships>(w);
    std::vector<ecs::Entity> ships;
    const std::size_t n = std::max<std::size_t>(entities, 1);
    for (std::size_t i = 0; i < n; ++i) {
        core::Rng r = core::Rng::stream(seed, "geo-ships", i, 0);
        const double bearing = r.uniform(0, 360), distance = r.uniform(0, 100000);
        const g::GeodesicDirect at = g::geodesic_direct(kStartLat, kStartLon, bearing, distance);
        const double heading = r.uniform(0, 360), speed = r.uniform(2, 12);
        ships.push_back(make_ship(w, at.lat2, at.lon2, heading, speed));
    }
    const ecs::Entity cam = w.create<WorldPosition, scene::Transform, GeoChase>();
    w.get<GeoChase>(cam)->target.id = ships[0].id();
    *w.get<WorldPosition>(cam) = *w.get_read<WorldPosition>(ships[0]);
    if (!add_ship_systems(sim, *d, error)) return nullptr;
    d->origin = std::make_unique<FloatingOrigin>(sim, w.get_read<WorldPosition>(ships[0])->ecef, 1000);
    if (!d->origin->valid()) { error = d->origin->error(); return nullptr; }
    d->origin->set_focus(cam);
    d->origin->sync_transforms();
    return d;
}

}  // namespace detail

void link_ships_scenario() noexcept {}

}  // namespace jage::geo

static const jage::sim::ScenarioRegistration jage_geo_ships_scenario{jage::sim::Scenario{
    "geo-ships", "ships on WorldPosition (ECEF double) within 100 km of 54.5 N 10.5 E on random courses at 2 to 12 m/s, a chase camera behind ship 0 and the floating origin following it", 100,
    &jage::geo::detail::create_ships, nullptr, {}}};
