// A ray against one body, closest points, and Jolt's allocation count for the allocation test (manual 35, "Queries").
#include "jolt.hpp"

#include <algorithm>
#include <atomic>
#include <functional>
#include <span>
#include <utility>
#include <vector>

#include "jage/core/profiler.hpp"

namespace jage::physics::detail {
namespace {

std::atomic<std::uint64_t> g_jolt_allocations{0};
JPH::AllocateFunction g_allocate = nullptr;
JPH::ReallocateFunction g_reallocate = nullptr;
JPH::AlignedAllocateFunction g_aligned_allocate = nullptr;
JPH::FreeFunction g_free = nullptr;
JPH::AlignedFreeFunction g_aligned_free = nullptr;

std::atomic<bool> g_inside{false};
std::function<void()>& inside_call() {
    static auto* fn = new std::function<void()>;
    return *fn;
}
void run_inside() {
    if (g_inside.load(std::memory_order_relaxed) && g_inside.exchange(false, std::memory_order_acq_rel)) inside_call()();
}
void count() {
    g_jolt_allocations.fetch_add(1, std::memory_order_relaxed);
    run_inside();
}

void* counted_allocate(std::size_t size) { count(); return g_allocate(size); }
void* counted_reallocate(void* block, std::size_t old_size, std::size_t new_size) { count(); return g_reallocate(block, old_size, new_size); }
void* counted_aligned_allocate(std::size_t size, std::size_t alignment) { count(); return g_aligned_allocate(size, alignment); }
void noted_free(void* block) { run_inside(); g_free(block); }
void noted_aligned_free(void* block) { run_inside(); g_aligned_free(block); }

// a body filter that also leaves one body out: the body whose shape asks
class AllBut final : public JPH::BodyFilter {
public:
    AllBut(const BodyFilterOf& inner, JPH::BodyID self) : inner_(inner), self_(self) {}
    bool ShouldCollide(const JPH::BodyID& id) const override { return id != self_; }
    bool ShouldCollideLocked(const JPH::Body& b) const override { return inner_.ShouldCollideLocked(b); }
private:
    const BodyFilterOf& inner_;
    JPH::BodyID self_;
};

// the closest point of each collider within reach of a shape, by distance and id, in a list kept per thread
const std::vector<Hit>& closest(const Table& t, const OriginFrame& frame, const JPH::Shape& shape, JPH::QuatArg rotation, JPH::RVec3Arg center, float max_distance, const QueryFilter& filter, const JPH::BodyFilter& bodies) {
    JAGE_PROFILE_ZONE("physics.closest", "physics");
    thread_local std::vector<HitWorld> raw;
    thread_local std::vector<Hit> found;
    raw.clear();
    found.clear();
    JPH::CollideShapeSettings settings;
    settings.mMaxSeparationDistance = std::max(0.0f, max_distance);
    settings.mBackFaceMode = JPH::EBackFaceMode::CollideWithBackFaces;
    collide_near_world(t, shape, rotation, center, settings, filter, bodies, true, raw);
    found.reserve(raw.size());
    for (const HitWorld& hw : raw) found.push_back(frame.to_local_hit(hw));
    std::sort(found.begin(), found.end(), hit_less);
    return found;
}

const std::vector<Hit>& none() {
    thread_local const std::vector<Hit> empty;
    return empty;
}

std::size_t copy_out(const std::vector<Hit>& found, std::span<Hit> out) {
    std::copy_n(found.begin(), std::min(found.size(), out.size()), out.begin());
    return found.size();
}

}  // namespace

const std::vector<Hit>& closest_points_list(ecs::World& world, const QueryShape& shape, Vec3 center, float max_distance, const QueryFilter& filter) {
    Table* t = find_table(world);
    JPH::Quat rotation;
    if (t == nullptr || !t->system || !unit_rotation(shape.rotation, rotation)) return none();
    const OriginFrame frame(world, filter.plane_2d);
    const LocalShape s(shape);
    const BodyFilterOf bodies(world, filter);
    return closest(*t, frame, s.get(), frame.rot_to_world(shape.rotation), frame.pos_to_world(center), max_distance, filter, bodies);
}

const std::vector<Hit>& closest_points_of_list(ecs::World& world, ecs::Entity body, float max_distance, const QueryFilter& filter) {
    Table* t = find_table(world);
    if (t == nullptr || !t->system) return none();
    const auto it = t->bodies.find(body.id());
    if (it == t->bodies.end()) return none();
    JPH::RefConst<JPH::Shape> shape;
    JPH::RMat44 com;
    {
        JPH::BodyLockRead lock(t->system->GetBodyLockInterfaceNoLock(), it->second.id);
        if (!lock.Succeeded()) return none();
        shape = lock.GetBody().GetShape();
        com = lock.GetBody().GetCenterOfMassTransform();
    }
    // Jolt collides no mesh or height field with another: such a body's own shape finds nothing
    if (shape->MustBeStatic()) return none();
    const OriginFrame frame(world, it->second.recipe->plane_2d);
    const BodyFilterOf inner(world, filter);
    const AllBut bodies(inner, it->second.id);
    return closest(*t, frame, *shape, com.GetQuaternion(), com.GetTranslation(), max_distance, filter, bodies);
}

std::uint64_t jolt_allocations() noexcept { return g_jolt_allocations.load(std::memory_order_relaxed); }

void count_jolt_allocations() {
    ensure_jolt();
    if (g_allocate != nullptr) return;
    g_allocate = JPH::Allocate;
    g_reallocate = JPH::Reallocate;
    g_aligned_allocate = JPH::AlignedAllocate;
    g_free = JPH::Free;
    g_aligned_free = JPH::AlignedFree;
    JPH::Allocate = &counted_allocate;
    JPH::Reallocate = &counted_reallocate;
    JPH::AlignedAllocate = &counted_aligned_allocate;
    JPH::Free = &noted_free;
    JPH::AlignedFree = &noted_aligned_free;
}

void inside_next_jolt_allocation(std::function<void()> fn) {
    g_inside.store(false, std::memory_order_release);
    inside_call() = std::move(fn);
    g_inside.store(static_cast<bool>(inside_call()), std::memory_order_release);
}

}  // namespace jage::physics::detail

namespace jage::physics {

using namespace detail;

bool raycast_body_world(ecs::World& world, ecs::Entity body, Vec3d origin, Vec3 direction, double max_distance, HitWorld& hit, const QueryFilter& filter) {
    JAGE_PROFILE_ZONE("physics.raycast", "physics");
    Table* t = find_table(world);
    if (t == nullptr || !t->system) return false;
    const auto it = t->bodies.find(body.id());
    if (it == t->bodies.end()) return false;
    JPH::BodyLockRead lock(t->system->GetBodyLockInterfaceNoLock(), it->second.id);
    if (!lock.Succeeded()) return false;
    const JPH::Body& b = lock.GetBody();
    if (!BodyFilterOf(world, filter).ShouldCollideLocked(b) || !ObjectFilterOf(filter).ShouldCollide(b.GetObjectLayer())) return false;
    return ray_body_world(*t, b, origin, direction, max_distance, filter.triggers, hit);
}

bool raycast_body(ecs::World& world, ecs::Entity body, Vec3 origin, Vec3 direction, float max_distance, Hit& hit, const QueryFilter& filter) {
    const OriginFrame frame(world, filter.plane_2d);
    HitWorld hw;
    if (!raycast_body_world(world, body, from_jolt_r(frame.pos_to_world(origin)), from_jolt(frame.dir_to_world(direction)), static_cast<double>(max_distance), hw, filter)) return false;
    hit = frame.to_local_hit(hw);
    return true;
}

std::size_t closest_points(ecs::World& world, const QueryShape& shape, Vec3 center, float max_distance, std::span<Hit> out, const QueryFilter& filter) {
    return copy_out(closest_points_list(world, shape, center, max_distance, filter), out);
}

std::size_t closest_points_of(ecs::World& world, ecs::Entity body, float max_distance, std::span<Hit> out, const QueryFilter& filter) {
    return copy_out(closest_points_of_list(world, body, max_distance, filter), out);
}

bool point_depth(ecs::World& world, ecs::Entity entity, Vec3 point, float& depth) {
    depth = 0;
    Table* t = find_table(world);
    if (t == nullptr || !t->system) return false;
    const ecs::Entity body = body_of(world, entity);
    const auto it = t->bodies.find(body.id());
    if (it == t->bodies.end()) return false;
    JPH::BodyLockRead lock(t->system->GetBodyLockInterfaceNoLock(), it->second.id);
    if (!lock.Succeeded()) return false;
    const JPH::TransformedShape ts = lock.GetBody().GetTransformedShape();
    // a mesh or height field has no inside
    if (ts.mShape == nullptr || ts.mShape->MustBeStatic()) return false;
    // a tiny sphere at the point: its penetration less its radius is the depth below the nearest face
    constexpr float kProbe = 0.01f;
    JPH::SphereShape probe(kProbe);
    probe.SetEmbedded();
    const JPH::Vec3 local(OriginFrame(world, it->second.recipe->plane_2d).pos_to_world(point) - ts.mShapePositionCOM);
    JPH::CollideShapeSettings settings;
    settings.mBackFaceMode = JPH::EBackFaceMode::CollideWithBackFaces;
    JPH::ClosestHitCollisionCollector<JPH::CollideShapeCollector> hit;
    JPH::CollisionDispatch::sCollideShapeVsShape(&probe, ts.mShape, JPH::Vec3::sOne(), ts.GetShapeScale(), JPH::Mat44::sTranslation(local), JPH::Mat44::sRotation(ts.mShapeRotation),
                                                 JPH::SubShapeIDCreator(), ts.mSubShapeIDCreator, settings, hit);
    if (hit.HadHit()) depth = hit.mHit.mPenetrationDepth - kProbe;
    else depth = -1;
    return true;
}

}  // namespace jage::physics
