// The floating-origin functions of the script ABI (manual 18, 22).
#include <cstdint>
#include <memory>
#include <mutex>
#include <unordered_map>

#include "jage/ecs/ecs.hpp"
#include "jage/geo/geo.hpp"
#include "jage/scene/origin.hpp"
#include "jage/scripting/scripting.hpp"

namespace jage::geo {
namespace {

std::mutex& origins_mutex() {
    static auto* m = new std::mutex();
    return *m;
}

std::unordered_map<const ecs::World*, std::unique_ptr<FloatingOrigin>>& attached_origins() {
    static auto* m = new std::unordered_map<const ecs::World*, std::unique_ptr<FloatingOrigin>>();
    return *m;
}

void release_origin(ecs::World& w) {
    std::unique_ptr<FloatingOrigin> dead;
    {
        std::lock_guard lock(origins_mutex());
        const auto it = attached_origins().find(&w);
        if (it == attached_origins().end()) return;
        dead = std::move(it->second);
        attached_origins().erase(it);
    }
}

FloatingOrigin* find_attached(const ecs::World& w) {
    std::lock_guard lock(origins_mutex());
    const auto it = attached_origins().find(&w);
    return it == attached_origins().end() ? nullptr : it->second.get();
}

WorldOrigin* find_world_origin(ecs::World& w) {
    ecs::Query q(w, ecs::QueryDesc{{ecs::type_id<WorldOrigin>()}, {}, {}, {}, true});
    WorldOrigin* found = nullptr;
    for (ecs::ChunkView& v : q.chunks()) {
        if (v.count > 0) {
            found = &v.get<WorldOrigin>()[0];
            break;
        }
    }
    return found;
}

std::int32_t geo_origin_attach(JageSim* sim, std::uint32_t space, const double* start, double shift_distance) {
    if (sim == nullptr) return 0;
    sim::Simulation& s = scripting::simulation(sim);
    ecs::World& w = s.world();
    const WorldSpace sp = space == static_cast<std::uint32_t>(WorldSpace::Flat) ? WorldSpace::Flat : WorldSpace::Geodetic;
    const core::Vec3d pos = start != nullptr ? core::Vec3d{start[0], start[1], start[2]}
                                             : (sp == WorldSpace::Flat ? core::Vec3d{0.0, 0.0, 0.0} : core::Vec3d{6378137.0, 0.0, 0.0});
    const double dist = shift_distance > 0 ? shift_distance : 1000.0;
    {
        std::lock_guard lock(origins_mutex());
        if (attached_origins().contains(&w)) return 0;
    }
    auto fo = std::make_unique<FloatingOrigin>(s, pos, dist, sp);
    if (!fo->valid()) return 0;
    fo->sync_transforms();
    std::lock_guard lock(origins_mutex());
    attached_origins().emplace(&w, std::move(fo));
    return 1;
}

std::int32_t geo_origin_set_focus(JageWorld* w, std::uint64_t entity) {
    if (w == nullptr) return 0;
    ecs::World& world = scripting::world_of(w);
    const ecs::Entity e = entity != 0 ? ecs::Entity::from_id(entity) : ecs::kNullEntity;
    if (FloatingOrigin* fo = find_attached(world)) {
        fo->set_focus(e);
        return 1;
    }
    if (WorldOrigin* wo = find_world_origin(world)) {
        wo->focus.id = e.valid() ? e.id() : 0;
        return 1;
    }
    return 0;
}

std::int32_t geo_origin_request(JageWorld* w, const double* position) {
    if (w == nullptr || position == nullptr) return 0;
    ecs::World& world = scripting::world_of(w);
    const core::Vec3d target{position[0], position[1], position[2]};
    if (FloatingOrigin* fo = find_attached(world)) {
        fo->request(target);
        return 1;
    }
    if (WorldOrigin* wo = find_world_origin(world)) {
        wo->request = target;
        wo->requested = true;
        return 1;
    }
    return 0;
}

std::int32_t geo_origin_sync_transforms(JageWorld* w) {
    if (w == nullptr) return 0;
    ecs::World& world = scripting::world_of(w);
    if (FloatingOrigin* fo = find_attached(world)) {
        fo->sync_transforms();
        return 1;
    }
    scene::sync_world_transforms(world);
    return 1;
}

std::int32_t geo_origin_to_world(JageWorld* w, const float* local, double* out) {
    if (w == nullptr || local == nullptr || out == nullptr) return 0;
    const ecs::World& world = scripting::world_of(w);
    const schema::Vec3 l{local[0], local[1], local[2]};
    const scene::SceneOrigin* origin = scene::find_scene_origin(world);
    const core::Vec3d p = origin != nullptr ? scene::to_world(*origin, l) : core::Vec3d{static_cast<double>(l.x), static_cast<double>(l.y), static_cast<double>(l.z)};
    out[0] = p.x;
    out[1] = p.y;
    out[2] = p.z;
    return 1;
}

std::int32_t geo_origin_to_local(JageWorld* w, const double* pos, float* out) {
    if (w == nullptr || pos == nullptr || out == nullptr) return 0;
    const ecs::World& world = scripting::world_of(w);
    const core::Vec3d wp{pos[0], pos[1], pos[2]};
    const scene::SceneOrigin* origin = scene::find_scene_origin(world);
    const schema::Vec3 p = origin != nullptr ? scene::to_local(*origin, wp) : schema::Vec3{static_cast<float>(wp.x), static_cast<float>(wp.y), static_cast<float>(wp.z)};
    out[0] = p.x;
    out[1] = p.y;
    out[2] = p.z;
    return 1;
}

std::int32_t geo_origin_pose_to_world(JageWorld* w, const float* pose, double* out) {
    if (w == nullptr || pose == nullptr || out == nullptr) return 0;
    const scene::WorldPosition at = scene::to_world(scene::find_scene_origin(scripting::world_of(w)), {pose[0], pose[1], pose[2]}, {pose[3], pose[4], pose[5], pose[6]});
    const double values[7] = {at.ecef.x, at.ecef.y, at.ecef.z, at.rotation.x, at.rotation.y, at.rotation.z, at.rotation.w};
    for (int i = 0; i < 7; ++i) out[i] = values[i];
    return 1;
}

void fill(JageApi& t) {
    t.geo_origin_attach = &geo_origin_attach;
    t.geo_origin_set_focus = &geo_origin_set_focus;
    t.geo_origin_request = &geo_origin_request;
    t.geo_origin_sync_transforms = &geo_origin_sync_transforms;
    t.geo_origin_to_world = &geo_origin_to_world;
    t.geo_origin_to_local = &geo_origin_to_local;
    t.geo_origin_pose_to_world = &geo_origin_pose_to_world;
}

const schema::Registration g_geo_abi{[] {
    scripting::provide(&fill);
    ecs::on_world_destroy(&release_origin);
}};

}  // namespace
}  // namespace jage::geo
