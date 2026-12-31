#pragma once
// The worlds a motor's test runs in: without an origin, Flat 806 km from the world's zero with the character in doubles, and on the equator.
#include <cstdint>

#include "jage/ecs/ecs.hpp"
#include "jage/scene/components.hpp"

namespace jage::physics::cases {

enum class World : std::uint8_t { Near, Flat, Geodetic };
inline constexpr World kWorlds[] = {World::Near, World::Flat, World::Geodetic};
inline const char* name_of(World v) noexcept { return v == World::Near ? "near" : v == World::Flat ? "flat, 806 km out" : "geodetic"; }

inline void put_origin(ecs::World& w, World v) {
    if (v == World::Near) return;
    scene::SceneOrigin& o = *w.get<scene::SceneOrigin>(w.create<scene::SceneOrigin>());
    o.space = v == World::Flat ? scene::WorldSpace::Flat : scene::WorldSpace::Geodetic;
    if (v == World::Flat) o.ecef = {700000.3, 0, 400000.7};
    else o.ecef = {6378137.0, 0, 0};
    o.frame_ecef = o.ecef;
}
// A character of the Flat world lives in its WorldPosition: `by` moves it there, elsewhere its Transform.
inline void put_character(ecs::World& w, World v, ecs::Entity character, schema::Vec3 by) {
    schema::Vec3& local = w.get<scene::Transform>(character)->position;
    if (v != World::Flat) { local = {local.x + by.x, local.y + by.y, local.z + by.z}; return; }
    if (!w.has<scene::WorldPosition>(character)) {
        const schema::Vec3 from = local;
        w.add(character, ecs::type_id<scene::WorldPosition>());
        w.get<scene::WorldPosition>(character)->ecef = {700000.3 + static_cast<double>(from.x), static_cast<double>(from.y), 400000.7 + static_cast<double>(from.z)};
    }
    schema::Vec3d& at = w.get<scene::WorldPosition>(character)->ecef;
    at = {at.x + static_cast<double>(by.x), at.y + static_cast<double>(by.y), at.z + static_cast<double>(by.z)};
}

}  // namespace jage::physics::cases
