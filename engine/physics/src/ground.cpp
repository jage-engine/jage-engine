// The static bodies as ground heights on a grid, and where they changed (manual 35, "Ground heights").
#include "jolt.hpp"

#include <Jolt/Physics/Collision/CollideShape.h>
#include <Jolt/Physics/Collision/CollisionCollectorImpl.h>
#include <Jolt/Physics/Collision/Shape/HeightFieldShape.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <limits>
#include <span>
#include <vector>

#include "jage/core/profiler.hpp"

namespace jage::physics::detail {

std::uint64_t next_ground_start() noexcept {
    static std::atomic<std::uint64_t> tables{0};
    return (tables.fetch_add(1, std::memory_order_relaxed) + 1) << 40;
}

void ground_changed(Table& t, const JPH::AABox& bounds) {
    constexpr std::size_t kKept = 256;
    if (t.ground_changes.size() >= kKept) {
        t.ground_changes.erase(t.ground_changes.begin(), t.ground_changes.begin() + kKept / 2);
        t.ground_first += kKept / 2;
    }
    t.ground_changes.push_back(bounds);
}
void ground_changed(Table& t, JPH::BodyID id) {
    if (id.IsInvalid() || !t.system) return;
    const JPH::BodyInterface& bi = t.system->GetBodyInterfaceNoLock();
    if (!planar(bi.GetObjectLayer(id))) ground_changed(t, bi.GetTransformedShape(id).GetWorldSpaceBounds());
}

}  // namespace jage::physics::detail

namespace jage::physics {

using namespace detail;

namespace {

// A box between the caller's frame and the world, a float step of the world's coordinates wider.
JPH::AABox grown(const JPH::AABox& box, JPH::RVec3Arg far) {
    JPH::AABox out = box;
    const JPH::RVec3 a = far.Abs();
    out.ExpandBy(JPH::Vec3::sReplicate(static_cast<float>(std::max({a.GetX(), a.GetY(), a.GetZ()}) * 2.4e-7)));
    return out;
}
JPH::AABox box_to_world(const OriginFrame& frame, const JPH::AABox& box) {
    if (!frame.active) return box;
    JPH::AABox out;
    for (unsigned c = 0; c < 8; ++c) {
        const Vec3 corner{(c & 1u) != 0 ? box.mMax.GetX() : box.mMin.GetX(), (c & 2u) != 0 ? box.mMax.GetY() : box.mMin.GetY(), (c & 4u) != 0 ? box.mMax.GetZ() : box.mMin.GetZ()};
        out.Encapsulate(JPH::Vec3(frame.pos_to_world(corner)));
    }
    return grown(out, frame.pos_to_world(from_jolt(box.GetCenter())));
}
GroundBox box_to_local(const OriginFrame& frame, const JPH::AABox& box) {
    if (!frame.active) return {from_jolt(box.mMin), from_jolt(box.mMax)};
    JPH::AABox out;
    const JPH::AABox wide = grown(box, JPH::RVec3(box.GetCenter()));
    for (unsigned c = 0; c < 8; ++c)
        out.Encapsulate(to_jolt(frame.pos_to_local(JPH::RVec3(JPH::Vec3((c & 1u) != 0 ? wide.mMax.GetX() : wide.mMin.GetX(), (c & 2u) != 0 ? wide.mMax.GetY() : wide.mMin.GetY(), (c & 4u) != 0 ? wide.mMax.GetZ() : wide.mMin.GetZ())))));
    return {from_jolt(out.mMin), from_jolt(out.mMax)};
}

}  // namespace

bool has_static_ground(ecs::World& world) {
    const Table* t = find_table(world);
    return t != nullptr && (t->ground_first != t->ground_start || !t->ground_changes.empty());
}

std::uint64_t static_ground_changes(ecs::World& world, std::uint64_t since, std::vector<GroundBox>& out) {
    out.clear();
    const Table* t = find_table(world);
    if (t == nullptr) return 0;
    const std::uint64_t now = t->ground_first + t->ground_changes.size();
    if (since == now) return now;
    if (since < t->ground_first || since > now) {
        constexpr float all = std::numeric_limits<float>::max();
        out.push_back({{-all, -all, -all}, {all, all, all}});
        return now;
    }
    const OriginFrame frame(world);
    for (auto it = t->ground_changes.begin() + static_cast<std::ptrdiff_t>(since - t->ground_first); it != t->ground_changes.end(); ++it) out.push_back(box_to_local(frame, *it));
    return now;
}

void static_ground_heights(ecs::World& world, double x, double z, float spacing, std::uint32_t side, float low, float high, std::span<float> out) {
    JAGE_PROFILE_ZONE("physics.ground", "physics");
    const std::size_t cells = std::size_t{side} * side;
    if (out.size() < cells) return;
    std::fill_n(out.begin(), cells, std::numeric_limits<float>::quiet_NaN());
    Table* t = find_table(world);
    if (t == nullptr || !t->system || side == 0 || !(low < high)) return;
    const float reach = static_cast<float>(side) * spacing;
    const auto x0 = static_cast<float>(x), z0 = static_cast<float>(z);
    const OriginFrame frame(world);
    const JPH::Vec3 down = frame.dir_to_world({0, -1, 0});
    QueryFilter filter;
    filter.kinematics = filter.dynamics = false;
    const BroadFilterOf broad(filter);
    const ObjectFilterOf object(filter);
    const BodyFilterOf bodies(world, filter);
    JPH::AllHitCollisionCollector<JPH::CollideShapeBodyCollector> near;
    t->system->GetBroadPhaseQuery().CollideAABox(box_to_world(frame, JPH::AABox(JPH::Vec3(x0, low, z0), JPH::Vec3(x0 + reach, high, z0 + reach))), near, broad, object);
    std::sort(near.mHits.begin(), near.mHits.end(), [](const JPH::BodyID& a, const JPH::BodyID& b) { return a.GetIndex() < b.GetIndex(); });
    const auto at = [&](std::uint32_t i, std::uint32_t k) {
        return Vec3{static_cast<float>(x + (static_cast<double>(i) + 0.5) * static_cast<double>(spacing)), high, static_cast<float>(z + (static_cast<double>(k) + 0.5) * static_cast<double>(spacing))};
    };
    const auto keep = [&](std::size_t cell, float y) { if (!(out[cell] >= y)) out[cell] = std::clamp(y, low, high); };
    // level terrain answers from its samples; the other bodies are asked only where no terrain lies
    std::vector<JPH::BodyID> others;
    for (const JPH::BodyID& id : near.mHits) {
        const JPH::BodyLockRead lock(t->system->GetBodyLockInterfaceNoLock(), id);
        if (!lock.Succeeded() || !bodies.ShouldCollideLocked(lock.GetBody())) continue;
        const JPH::Body& b = lock.GetBody();
        const JPH::Shape* shape = b.GetShape();
        if (shape->GetSubType() != JPH::EShapeSubType::HeightField || b.GetRotation().RotateAxisY().Dot(-down) < 0.9999999f) { others.push_back(id); continue; }
        const auto& field = static_cast<const JPH::HeightFieldShape&>(*shape);
        const JPH::Vec3 position = to_jolt(frame.pos_to_local(b.GetPosition()));
        const JPH::Quat turn = to_jolt(frame.rot_to_local(b.GetRotation())), back = turn.Conjugated();
        for (std::uint32_t k = 0; k < side; ++k)
            for (std::uint32_t i = 0; i < side; ++i) {
                JPH::Vec3 surface;
                JPH::SubShapeID sub;
                if (!field.ProjectOntoSurface(back * (to_jolt(at(i, k)) - position), surface, sub) || terrain_discards(*t, shape, sub)) continue;
                keep(std::size_t{k} * side + i, (position + turn * surface).GetY());
            }
    }
    if (others.empty()) return;
    std::vector<std::uint8_t> open(cells);
    for (std::size_t c = 0; c < cells; ++c) open[c] = std::isnan(out[c]) ? 1 : 0;
    for (const JPH::BodyID& id : others) {
        const JPH::BodyLockRead lock(t->system->GetBodyLockInterfaceNoLock(), id);
        if (!lock.Succeeded()) continue;
        const JPH::Body& b = lock.GetBody();
        const JPH::Quat turn = to_jolt(frame.rot_to_local(b.GetRotation()));
        const JPH::AABox box = b.GetShape()->GetWorldSpaceBounds(JPH::Mat44::sRotationTranslation(turn, to_jolt(frame.pos_to_local(b.GetCenterOfMassPosition()))), JPH::Vec3::sOne());
        for (std::uint32_t k = 0; k < side; ++k)
            for (std::uint32_t i = 0; i < side; ++i) {
                const std::size_t cell = std::size_t{k} * side + i;
                const Vec3 from = at(i, k);
                if (open[cell] == 0 || from.x < box.mMin.GetX() || from.x > box.mMax.GetX() || from.z < box.mMin.GetZ() || from.z > box.mMax.GetZ()) continue;
                HitWorld hit;
                if (ray_body_world(*t, b, from_jolt_r(frame.pos_to_world(from)), from_jolt(down), static_cast<double>(high - low), false, hit)) keep(cell, high - static_cast<float>(hit.distance));
            }
    }
}

}  // namespace jage::physics
