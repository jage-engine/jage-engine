#pragma once
// A Flat world whose origin moves: the scene's origin goes to `to` and every root goes back by the same way, as an origin shift leaves them.
#include "jage/ecs/ecs.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/origin.hpp"

namespace jage::weather::test {

inline ecs::Entity flat_origin(ecs::World& w) {
    const ecs::Entity e = w.create<scene::SceneOrigin>();
    w.get<scene::SceneOrigin>(e)->space = scene::WorldSpace::Flat;
    return e;
}
inline void move_flat_origin(ecs::World& w, ecs::Entity origin, const schema::Vec3d& to) {
    schema::Vec3d& at = w.get<scene::SceneOrigin>(origin)->ecef;
    const double by[3] = {to.x - at.x, to.y - at.y, to.z - at.z};
    at = to;
    ecs::Query roots(w, ecs::QueryDesc{{ecs::type_id<scene::Transform>()}, {}, {}, {}, true});
    for (ecs::ChunkView& v : roots.chunks())
        for (scene::Transform& t : v.get<scene::Transform>())
            t.position = {static_cast<float>(static_cast<double>(t.position.x) - by[0]), static_cast<float>(static_cast<double>(t.position.y) - by[1]), static_cast<float>(static_cast<double>(t.position.z) - by[2])};
    w.advance_tick();
}

}  // namespace jage::weather::test
