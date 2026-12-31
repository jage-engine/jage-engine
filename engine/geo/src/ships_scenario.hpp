#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

#include "jage/geo/geo.hpp"

struct GeoShip {
    double speed = 0;    // metres per second over ground
    double heading = 0;  // degrees clockwise from north
};

struct GeoChase {
    jage::schema::EntityRef target{};
    double back = 100;  // metres behind the target along its heading
    double up = 30;     // metres above it
};

namespace jage::geo::detail {

inline constexpr double kStartLat = 54.5, kStartLon = 10.5;  // the western Baltic

struct Ships final : public sim::ScenarioData {
    explicit Ships(ecs::World& w);
    ecs::Query ships, chasers;
    std::unique_ptr<FloatingOrigin> origin;
};

[[nodiscard]] bool add_ship_systems(sim::Simulation& sim, Ships& d, std::string& error);
[[nodiscard]] ecs::Entity make_ship(ecs::World& w, double lat, double lon, double heading, double speed);
[[nodiscard]] ecs::Entity make_chase(ecs::World& w, ecs::Entity target);
[[nodiscard]] std::unique_ptr<sim::ScenarioData> create_ships(sim::Simulation& sim, ecs::World& w, std::uint64_t seed, std::size_t entities, std::string& error);

}  // namespace jage::geo::detail
