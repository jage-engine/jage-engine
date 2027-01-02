// The side table of bodies per world, the step and its write-back, forces, contacts and the Simulation system (manual 35).
#include "bodies.hpp"
#include "jolt.hpp"
#include "mesh_reads.hpp"
#include "step.hpp"

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <atomic>
#include <limits>
#include <shared_mutex>

#include "jage/core/detmath.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/json.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/saturate.hpp"
#include "jage/csg/body.hpp"
#include "jage/csg/brush.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/transform.hpp"
#include "jage/sim/sim.hpp"

using MotionType = jage::physics::MotionType;
using ShapeKind = jage::physics::ShapeKind;
using ForceMode = jage::physics::ForceMode;
using MotionQuality = jage::physics::MotionQuality;
using Body2D = jage::physics::Body2D;
using RigidBody = jage::physics::RigidBody;
using Collider = jage::physics::Collider;
using PhysicsSettings = jage::physics::PhysicsSettings;
using CollisionEnter = jage::physics::CollisionEnter;
using CollisionExit = jage::physics::CollisionExit;
using TriggerEnter = jage::physics::TriggerEnter;
using TriggerExit = jage::physics::TriggerExit;
JAGE_ENUM(MotionType, {"Static", 0}, {"Kinematic", 1}, {"Dynamic", 2});
JAGE_ENUM(ShapeKind, {"Box", 0}, {"Sphere", 1}, {"Capsule", 2}, {"Cylinder", 3}, {"Convex", 4}, {"Mesh", 5}, {"Heightfield", 6}, {"Csg", 7});
JAGE_ENUM(ForceMode, {"Force", 0}, {"Impulse", 1}, {"Acceleration", 2}, {"VelocityChange", 3});
JAGE_ENUM(MotionQuality, {"Discrete", 0}, {"Continuous", 1});
JAGE_COMPONENT_IMPL(Body2D, 1) {
    b.doc("Constrain a collider body or a character motor to XY, with rotation about Z");
    JAGE_FIELD(one_way).doc("horizontal platform supporting bodies and characters from above");
    JAGE_FIELD(drop_through).doc("let the character motor descend through one-way platforms");
}
JAGE_COMPONENT_IMPL(RigidBody, 1) {
    b.doc("a simulated body: its Transform is its pose, the Colliders on it and on its children without a RigidBody are its shape (manual 35)");
    JAGE_FIELD(motion).doc("Static never moves, Kinematic follows its Transform and pushes, Dynamic is simulated");
    JAGE_FIELD(mass).min(0).doc("kg; 0: the colliders' density times their volume");
    JAGE_FIELD(center_of_mass).doc("moves the centre of mass from the shapes' own, in the body's space");
    JAGE_FIELD(linear_damping).min(0).doc("fraction of the linear velocity lost per second");
    JAGE_FIELD(angular_damping).min(0).doc("fraction of the angular velocity lost per second");
    JAGE_FIELD(gravity_scale).doc("multiplies the world's gravity for this body");
    JAGE_FIELD(quality).doc("Continuous sweeps fast bodies so they never pass through thin walls");
    JAGE_FIELD(allow_sleep).doc("a body at rest stops simulating until something touches it");
    JAGE_FIELD(linear_velocity).doc("m/s in world space; physics writes it every step, a write applies before the next");
    JAGE_FIELD(angular_velocity).doc("rad/s in world space; physics writes it every step, a write applies before the next");
    JAGE_FIELD(sleeping).read_only().doc("the body is at rest and not simulated");
}
JAGE_COMPONENT_IMPL(Collider, 2) {
    b.doc("a shape of a body, or a static body by itself (manual 35); sizes are full extents in the entity's space");
    JAGE_FIELD(shape).doc("Box, Sphere, Capsule, Cylinder, Convex, Mesh, Heightfield, or Csg (the entity's CsgBody or CSG combine)");
    JAGE_FIELD(size).doc("box: size; sphere: diameter in x; capsule and cylinder: diameter in x, height in y");
    JAGE_FIELD(center).doc("offset in the entity's space");
    JAGE_FIELD(rotation).doc("rotation in the entity's space");
    JAGE_FIELD(mesh).doc("Convex and Mesh: a mesh asset (data set from code wins)");
    JAGE_FIELD(density).min(0).doc("kg per cubic metre");
    JAGE_FIELD(material).doc("a physics material: surface, friction (combined as the square root of the product) and restitution (the larger applies); empty: friction 0.5, restitution 0");
    JAGE_FIELD(layer).range(0, 15).doc("the collision layer, 0 to 15; the body's: the colliders of one body share it");
    JAGE_FIELD(collides_with).doc("bit mask of the layers it collides with; a pair collides when each mask holds the other's layer; the body's: the colliders of one body share it");
    JAGE_FIELD(trigger).doc("reports overlaps as trigger events and never pushes");
}
// friction and restitution became a physics material: the default pair none, any other the material derived from the pair, bound in memory
JAGE_MIGRATION(Collider, 1)(jage::core::json::Value& v) {
    const auto number = [&](const char* name, double fallback) {
        const jage::core::json::Value* n = v.find(name);
        return n != nullptr && n->is_number() ? n->as_double() : fallback;
    };
    const auto friction = static_cast<float>(number("friction", 0.5)), restitution = static_cast<float>(number("restitution", 0));
    v.erase("friction");
    v.erase("restitution");
    if (friction == 0.5f && restitution == 0) return;
    const std::uint64_t id = jage::physics::derived_material_id(friction, restitution);
    jage::physics::MaterialValues values;
    values.friction = friction;
    values.restitution = restitution;
    jage::physics::bind_migrated_material(id, values);
    char text[17];
    std::snprintf(text, sizeof text, "%016llx", static_cast<unsigned long long>(id));
    v.set("material", jage::core::json::Value(std::string(text)));
}
namespace {
namespace json = jage::core::json;
std::string hex_id(std::uint64_t id) {
    char text[17];
    std::snprintf(text, sizeof text, "%016llx", static_cast<unsigned long long>(id));
    return text;
}
// "<prefix>Collider/friction" and "<prefix>Collider/restitution" overrides as one "<prefix>Collider/material"
void migrate_collider_overrides(json::Value& overrides, const std::string& where) {
    struct Pair { std::string prefix; const json::Value* friction = nullptr; const json::Value* restitution = nullptr; };
    std::vector<Pair> pairs;
    const auto field_of = [](const std::string& path, std::string& prefix) -> std::string {
        const std::size_t at = path.rfind("Collider/");
        if (at == std::string::npos || (at > 0 && path[at - 1] != '/')) return {};
        prefix = path.substr(0, at);
        return path.substr(at + 9);
    };
    for (const auto& [path, value] : overrides.as_object()) {
        std::string prefix;
        const std::string field = field_of(path, prefix);
        if (field != "friction" && field != "restitution") continue;
        auto it = std::find_if(pairs.begin(), pairs.end(), [&](const Pair& p) { return p.prefix == prefix; });
        if (it == pairs.end()) { pairs.push_back(Pair{prefix}); it = pairs.end() - 1; }
        (field == "friction" ? it->friction : it->restitution) = &value;
    }
    if (pairs.empty()) return;
    json::Object out;
    for (const Pair& p : pairs) {
        const auto number = [](const json::Value* v, double fallback) { return v != nullptr && v->is_number() ? v->as_double() : fallback; };
        const auto friction = static_cast<float>(number(p.friction, 0.5)), restitution = static_cast<float>(number(p.restitution, 0));
        std::uint64_t id = 0;
        if (friction != 0.5f || restitution != 0) {
            id = jage::physics::derived_material_id(friction, restitution);
            jage::physics::MaterialValues values;
            values.friction = friction;
            values.restitution = restitution;
            jage::physics::bind_migrated_material(id, values);
        }
        out.emplace_back(p.prefix + "Collider/material", json::Value(id != 0 ? hex_id(id) : std::string()));
        if (p.friction == nullptr || p.restitution == nullptr)
            jage::core::emit(jage::core::Severity::Warning, "physics", "the override of " + p.prefix + "Collider in " + where + " names only its " + (p.friction != nullptr ? "friction" : "restitution") +
                                                                           "; the other took its default: run jage physics materials migrate, which resolves it against the prefab");
    }
    for (auto& [path, value] : overrides.as_object()) {
        std::string prefix;
        const std::string field = field_of(path, prefix);
        if (field == "friction" || field == "restitution") continue;
        out.emplace_back(path, std::move(value));
    }
    overrides = json::Value(std::move(out));
}
void migrate_collider_entity(json::Value& entity) {
    if (entity.type() != json::Type::Object) return;
    if (json::Value* prefab = entity.find("prefab"))
        if (json::Value* ov = prefab->find("overrides"); ov != nullptr && ov->type() == json::Type::Object) {
            const json::Value* id = entity.find("id");
            migrate_collider_overrides(*ov, "entity " + (id != nullptr && id->type() == json::Type::String ? id->as_string() : std::string("?")));
        }
    if (json::Value* children = entity.find("children"); children != nullptr && children->type() == json::Type::Array)
        for (json::Value& c : children->as_array()) migrate_collider_entity(c);
}
void migrate_scene_format_3(json::Value& file, bool is_scene_file) {
    if (!is_scene_file) migrate_collider_entity(file);
}
[[maybe_unused]] const bool kColliderOverridesMigrate = (jage::scene::register_format_migration(3, &migrate_scene_format_3), true);
}  // namespace

JAGE_COMPONENT_IMPL(PhysicsSettings, 1) {
    b.doc("the physics world's settings; one entity of the world carries them (manual 35)");
    JAGE_FIELD(gravity).doc("m/s2");
    JAGE_FIELD(collision_steps).range(0, 16).doc("collision steps per simulation step; 0: one per 1/60 s of the step");
    JAGE_FIELD(history_steps).range(0, 3600).doc("steps of body poses kept for rewound queries; 0: one second at the step rate");
    JAGE_FIELD(parallel_bodies).doc("active bodies from which a step runs on the job system; 0: 512");
}
JAGE_EVENT_IMPL(CollisionEnter, 1) {
    b.doc("two colliders started touching");
    JAGE_FIELD(a).doc("the collider with the lower entity id");
    JAGE_FIELD(b).doc("the other collider");
    JAGE_FIELD(point).doc("a contact point in world space");
    JAGE_FIELD(normal).doc("the contact normal from a to b");
    JAGE_FIELD(speed).doc("m/s the two approached along the normal");
}
JAGE_EVENT_IMPL(CollisionExit, 1) {
    b.doc("two colliders stopped touching");
    JAGE_FIELD(a).doc("the collider with the lower entity id");
    JAGE_FIELD(b).doc("the other collider");
}
JAGE_EVENT_IMPL(TriggerEnter, 1) {
    b.doc("a collider entered a trigger");
    JAGE_FIELD(trigger).doc("the trigger collider");
    JAGE_FIELD(other).doc("the collider that entered it");
}
JAGE_EVENT_IMPL(TriggerExit, 1) {
    b.doc("a collider left a trigger");
    JAGE_FIELD(trigger).doc("the trigger collider");
    JAGE_FIELD(other).doc("the collider that left it");
}

namespace jage::physics {
void link_physics_components() noexcept {}
std::string_view backend_version() noexcept { return "Jolt " JAGE_JOLT_VERSION_STRING; }
}  // namespace jage::physics

namespace jage::physics::detail {
namespace {

#if defined(__clang__) || defined(__GNUC__)
__attribute__((format(printf, 1, 2)))
#endif
void trace(const char* fmt, ...) {
    char text[512];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(text, sizeof text, fmt, args);
    va_end(args);
    core::emit(core::Severity::Info, "physics", text);
}

// A velocity no longer than `max`, scaled as BodyInterface::SetLinearVelocity and SetAngularVelocity clamp a later write.
JPH::Vec3 clamped(JPH::Vec3 v, float max) {
    const float len_sq = v.LengthSq();
    return len_sq > max * max ? v * (max / std::sqrt(len_sq)) : v;
}

}  // namespace

bool jolt_assert_failed(const char* expression, const char* message, const char* file, JPH::uint line) {
    char text[1024];
    std::snprintf(text, sizeof text, "Jolt assert failed: %s%s%s at %s:%u", expression, message != nullptr ? ": " : "", message != nullptr ? message : "", file, line);
    core::emit(core::Severity::Error, "physics", text);
    return true;
}

bool jolt_asserts_routed() {
    ensure_jolt();
#ifdef JPH_ENABLE_ASSERTS
    return JPH::AssertFailed == &jolt_assert_failed;
#else
    return true;
#endif
}

void ensure_jolt() {
    static std::once_flag once;
    std::call_once(once, [] {
        JPH::RegisterDefaultAllocator();
        JPH::Trace = &trace;
#ifdef JPH_ENABLE_ASSERTS
        JPH::AssertFailed = &jolt_assert_failed;
#endif
        JPH::Factory::sInstance = new JPH::Factory();
        JPH::RegisterTypes();
    });
}

Jobs::Jobs(bool parallel) : parallel_(parallel) {
    Init(JPH::cMaxPhysicsBarriers);
    jobs_.Init(JPH::cMaxPhysicsJobs, JPH::cMaxPhysicsJobs);
}

// a worker may still release a job the barrier already ran: its free list must outlive that
Jobs::~Jobs() { jobs::wait(in_flight_); }

int Jobs::GetMaxConcurrency() const { return parallel_ && jobs::started() ? static_cast<int>(jobs::worker_count()) : 1; }

JPH::JobHandle Jobs::CreateJob(const char* name, JPH::ColorArg color, const JobFunction& fn, JPH::uint32 dependencies) {
    JPH::uint32 index = 0;
    const auto made = [&] {
        index = jobs_.ConstructObject(name, color, this, fn, dependencies);
        return index != JPH::FixedSizeFreeList<Job>::cInvalidObjectIndex;
    };
    if (!made()) jobs::wait_until(&jobs_, made);  // every slot is taken: until FreeJob gives one back
    Job* job = &jobs_.Get(index);
    JPH::JobHandle handle(job);
    if (dependencies == 0) QueueJob(job);
    return handle;
}

// without workers a job waits in its barrier, whose waiter runs it (Jolt's own thread pool with no threads does the same)
void Jobs::QueueJob(Job* job) {
    if (!parallel_ || !jobs::started() || jobs::worker_count() <= 1) return;
    job->AddRef();
    queued_.fetch_add(1, std::memory_order_relaxed);
    jobs::run(jobs::JobDesc{"physics.job", "physics", [job] { job->Execute(); job->Release(); }, &in_flight_, nullptr, false});
}

void Jobs::QueueJobs(Job** jobs, JPH::uint count) { for (JPH::uint i = 0; i < count; ++i) QueueJob(jobs[i]); }

void Jobs::FreeJob(Job* job) {
    jobs_.DestructObject(job);
    jobs::wake(&jobs_);
}

// Jolt's barrier runs what it can and then blocks: the step's jobs on the workers run at the stepping thread's priority meanwhile
void Jobs::WaitForJobs(Barrier* barrier) {
    const jobs::LendPriority lent(in_flight_);
    JobSystemWithBarrier::WaitForJobs(barrier);
}

// Contacts arrive on Jolt's workers: recorded under a lock and sorted after the step; materials and triggers per collider here.
class Listener final : public JPH::ContactListener {
public:
    explicit Listener(Table& t) : t_(t) {}
    float substep = 0;
    OriginFrame frame;  // the world's
    // A terrain's apron and cut quads are never ground, nor a welded edge; any other pair is accepted once for all its contacts.
    JPH::ValidateResult OnContactValidate(const JPH::Body& b1, const JPH::Body& b2, JPH::RVec3Arg base, const JPH::CollideShapeResult& r) override {
        const auto pass = [this, &b1, &b2](const JPH::Body& floor, const JPH::Body& other) {
            if ((floor.GetObjectLayer() & kOneWay) == 0) return false;
            const float top = floor.GetWorldSpaceBounds().mMax.GetY();
            const float speed = other.GetLinearVelocity().GetY() - floor.GetLinearVelocity().GetY();
            if ((speed <= 0.01f || other.GetCenterOfMassPosition().GetY() > static_cast<double>(top)) && supported(b1.GetID(), b2.GetID())) return false;
            const float feet = other.GetWorldSpaceBounds().mMin.GetY();
            return speed > 0.01f || feet - speed * substep < top - 0.02f;
        };
        if (((b1.GetObjectLayer() | b2.GetObjectLayer()) & kOneWay) != 0 && !sensor(b1, b2, r.mSubShapeID1, r.mSubShapeID2) && (pass(b1, b2) || pass(b2, b1))) return JPH::ValidateResult::RejectContact;
        const bool blk1 = (b1.GetUserData() & kBlockTag) != 0, blk2 = (b2.GetUserData() & kBlockTag) != 0;
        const bool t1 = blk1 && terrain_filters(t_, b1.GetShape()), t2 = blk2 && terrain_filters(t_, b2.GetShape());
        const BodyWelds* w1 = t_.welds.of(b1.GetID().GetIndex());
        const BodyWelds* w2 = t_.welds.of(b2.GetID().GetIndex());
        if (!t1 && !t2 && w1 == nullptr && w2 == nullptr && t_.seen == nullptr) return JPH::ValidateResult::AcceptAllContactsForThisBodyPair;
        if ((t2 && terrain_discards(t_, b2.GetShape(), r.mSubShapeID2)) || (t1 && terrain_discards(t_, b1.GetShape(), r.mSubShapeID1))) return JPH::ValidateResult::RejectContact;
        const bool weld2 = w2 != nullptr || (t_.seen != nullptr && b2.IsStatic());
        const bool weld1 = !weld2 && (w1 != nullptr || (t_.seen != nullptr && b1.IsStatic()));
        if (!weld1 && !weld2) return JPH::ValidateResult::AcceptContact;
        if (b1.IsSensor() || b2.IsSensor()) return JPH::ValidateResult::AcceptContact;
        if (!blk1)
            if (const Leaf* l1 = leaf(b1, r.mSubShapeID1); l1 != nullptr && l1->trigger) return JPH::ValidateResult::AcceptContact;
        if (!blk2)
            if (const Leaf* l2 = leaf(b2, r.mSubShapeID2); l2 != nullptr && l2->trigger) return JPH::ValidateResult::AcceptContact;
        const JPH::Vec3 axis = r.mPenetrationAxis;
        if (weld2) {
            if (welded(b2, b1, w2, r.mSubShapeID2, r.mSubShapeID1, base + r.mContactPointOn2, -axis) != WeldClause::None) return JPH::ValidateResult::RejectContact;
        } else {
            if (welded(b1, b2, w1, r.mSubShapeID1, r.mSubShapeID2, base + r.mContactPointOn1, axis) != WeldClause::None) return JPH::ValidateResult::RejectContact;
        }
        return JPH::ValidateResult::AcceptContact;
    }
    void OnContactAdded(const JPH::Body& b1, const JPH::Body& b2, const JPH::ContactManifold& m, JPH::ContactSettings& s) override {
        const bool sensor = apply(b1, b2, m, s);
        RawContact r;
        r.added = true;
        r.body1 = b1.GetID();
        r.body2 = b2.GetID();
        r.sub1 = m.mSubShapeID1;
        r.sub2 = m.mSubShapeID2;
        r.key1 = key(b1.GetID(), m.mSubShapeID1);
        r.key2 = key(b2.GetID(), m.mSubShapeID2);
        r.normal = from_jolt(m.mWorldSpaceNormal);
        if (!m.mRelativeContactPointsOn1.empty()) {
            const JPH::RVec3 p = m.GetWorldSpaceContactPointOn1(0);
            r.point = from_jolt_r(p);
            r.speed = (b1.GetPointVelocity(p) - b2.GetPointVelocity(p)).Dot(m.mWorldSpaceNormal);
        }
        planar_to_world(b1, r.point, r.normal);
        r.sensor = sensor;
        const std::lock_guard<std::mutex> lock(t_.contacts_mutex);
        t_.contacts.push_back(r);
        if (!sensor && ((b1.GetObjectLayer() | b2.GetObjectLayer()) & kOneWay) != 0) t_.landed.insert(body_pair(r.body1, r.body2));
        if (!sensor && !t_.log.ring.empty()) t_.kept_updates.push_back(KeptUpdate{r.key1, r.key2, KeptPoint{r.body1, r.body2, r.sub1, r.sub2, r.point, r.normal}});
    }
    void OnContactPersisted(const JPH::Body& b1, const JPH::Body& b2, const JPH::ContactManifold& m, JPH::ContactSettings& s) override {
        if (t_.rebuilt_bodies.contains(b1.GetID().GetIndex()) || t_.rebuilt_bodies.contains(b2.GetID().GetIndex())) {
            OnContactAdded(b1, b2, m, s);
            return;
        }
        const bool sensor = apply(b1, b2, m, s);
        // the kept point of a pair while the contact log is on (active_contacts)
        if (sensor || t_.log.ring.empty() || m.mRelativeContactPointsOn1.empty()) return;
        KeptUpdate u{key(b1.GetID(), m.mSubShapeID1), key(b2.GetID(), m.mSubShapeID2), KeptPoint{b1.GetID(), b2.GetID(), m.mSubShapeID1, m.mSubShapeID2, from_jolt_r(m.GetWorldSpaceContactPointOn1(0)), from_jolt(m.mWorldSpaceNormal)}};
        planar_to_world(b1, u.kept.point, u.kept.normal);
        const std::lock_guard<std::mutex> lock(t_.contacts_mutex);
        t_.kept_updates.push_back(u);
    }
    void OnContactRemoved(const JPH::SubShapeIDPair& p) override {
        RawContact r;
        r.added = false;
        r.body1 = p.GetBody1ID();
        r.body2 = p.GetBody2ID();
        r.sub1 = p.GetSubShapeID1();
        r.sub2 = p.GetSubShapeID2();
        r.key1 = key(r.body1, r.sub1);
        r.key2 = key(r.body2, r.sub2);
        const std::lock_guard<std::mutex> lock(t_.contacts_mutex);
        t_.contacts.push_back(r);
    }
    static std::uint64_t key(JPH::BodyID b, JPH::SubShapeID s) noexcept { return (static_cast<std::uint64_t>(b.GetIndexAndSequenceNumber()) << 32) | s.GetValue(); }

private:
    // The bodies of a planar contact stand in the scene's axes; what leaves the step is in the world's.
    void planar_to_world(const JPH::Body& body, Vec3d& point, Vec3& normal) const noexcept {
        if (!frame.active || !planar(body.GetObjectLayer())) return;
        point = frame.place_to_world(point);
        normal = from_jolt(frame.dir_to_world(normal));
    }
    struct ResolvedLeaf {
        const JPH::ConvexShape* shape = nullptr;
        JPH::Vec3 pos = JPH::Vec3::sZero();
        JPH::Quat rot = JPH::Quat::sIdentity();
        JPH::Vec3 scale = JPH::Vec3::sReplicate(1.0f);
        bool resolved = false;
    };
    // positions relative to origin, so a leaf far out in a large world keeps its millimetres
    static bool resolve_leaf(const JPH::Body& d, const JPH::SubShapeID& sub, JPH::RVec3Arg origin, ResolvedLeaf& out) noexcept {
        if (out.resolved) return out.shape != nullptr;
        out.resolved = true;
        const JPH::Shape* s = d.GetShape();
        if (s == nullptr) return false;
        JPH::Vec3 pos(d.GetCenterOfMassPosition() - origin);
        JPH::Quat rot = d.GetRotation();
        JPH::Vec3 scale = JPH::Vec3::sReplicate(1.0f);
        JPH::SubShapeID cur = sub;
        while (s != nullptr && (s->GetType() == JPH::EShapeType::Compound || s->GetType() == JPH::EShapeType::Decorated)) {
            JPH::SubShapeID rem;
            const JPH::TransformedShape ts = s->GetSubShapeTransformedShape(cur, pos, rot, scale, rem);
            if (ts.mShape == nullptr || ts.mShape.GetPtr() == s) return false;
            s = ts.mShape.GetPtr();
            pos = JPH::Vec3(ts.mShapePositionCOM);
            rot = ts.mShapeRotation;
            scale = ts.GetShapeScale();
            cur = rem;
        }
        if (s == nullptr || s->GetType() != JPH::EShapeType::Convex) return false;
        out.shape = static_cast<const JPH::ConvexShape*>(s);
        out.pos = pos;
        out.rot = rot;
        out.scale = scale;
        return true;
    }
    static bool leaf_support(const ResolvedLeaf& l, JPH::Vec3Arg world_dir, JPH::Vec3& out) noexcept {
        if (l.shape == nullptr) return false;
        JPH::ConvexShape::SupportBuffer buffer;
        const JPH::ConvexShape::Support* support = l.shape->GetSupportFunction(JPH::ConvexShape::ESupportMode::IncludeConvexRadius, buffer, l.scale);
        if (support == nullptr) return false;
        out = l.pos + l.rot * support->GetSupport(l.rot.Conjugated() * world_dir);
        return true;
    }
    WeldClause welded(const JPH::Body& t, const JPH::Body& d, const BodyWelds* bw, const JPH::SubShapeID& sub_t, const JPH::SubShapeID& sub_d, JPH::RVec3Arg p, JPH::Vec3Arg towards) const {
        const F3 axis{towards.GetX(), towards.GetY(), towards.GetZ()};
        const float len_sq = dot(axis, axis);
        WeldClause c = WeldClause::None;
        WeldClause matched = WeldClause::None;
        float reach = 0.0f;
        std::uint32_t reach_evals = 0;
        if (bw != nullptr && len_sq > 0) {
            const WeldedEdge* first = bw->edges.data();
            const WeldedEdge* last = first + bw->edges.size();
            const std::uint32_t id = sub_t.GetValue();
            const WeldedEdge* e = std::lower_bound(first, last, id, [](const WeldedEdge& w, std::uint32_t v) { return w.sub < v; });
            if (e != last && e->sub == id) {
                const JPH::RVec3 com = t.GetCenterOfMassPosition();
                const JPH::Vec3 rel_p(p - com);
                const JPH::Quat q = t.GetRotation();
                const float qx = -q.GetX(), qy = -q.GetY(), qz = -q.GetZ(), qw = q.GetW();
                const F3 local_p = rotate(qx, qy, qz, qw, F3{rel_p.GetX(), rel_p.GetY(), rel_p.GetZ()});
                const F3 local_n = rotate(qx, qy, qz, qw, axis * (1.0f / std::sqrt(len_sq)));
                const JPH::ObjectLayer layer = d.GetObjectLayer();
                ResolvedLeaf leaf_d;
                for (; e != last && e->sub == id && c == WeldClause::None; ++e) {
                    if (!t_.layers.ShouldCollide(layer, static_cast<JPH::ObjectLayer>(e->layer))) continue;
                    const WeldClause m = weld_clause(*e, local_p, local_n);
                    if (m == WeldClause::None) continue;
                    if (!resolve_leaf(d, sub_d, com, leaf_d)) continue;
                    JPH::Vec3 rel_s;
                    if (!leaf_support(leaf_d, q * JPH::Vec3(-e->a[0], -e->a[1], -e->a[2]), rel_s)) continue;
                    ++reach_evals;
                    const F3 local_s = rotate(qx, qy, qz, qw, F3{rel_s.GetX(), rel_s.GetY(), rel_s.GetZ()});
                    const float r = weld_reach(*e, local_s);
                    if (matched == WeldClause::None) {
                        matched = m;
                        reach = r;
                    }
                    if (std::isfinite(r) && r <= kWeldSunk) {
                        c = m;
                        matched = m;
                        reach = r;
                    }
                }
            }
        }
        if (t_.seen != nullptr && len_sq > 0) {
            const JPH::Vec3 n = towards / std::sqrt(len_sq);
            const std::lock_guard<std::mutex> lock(t_.seen_mutex);
            t_.seen->push_back(ContactSeen{from_jolt(JPH::Vec3(p)), from_jolt(n), t.GetID().GetIndex(), matched, c, reach, reach_evals});
        }
        return c;
    }
    const Leaf* leaf(const JPH::Body& b, const JPH::SubShapeID& s) const {
        std::uint64_t stable_id = 0;
        std::uint32_t chunk = 0;
        if ((b.GetUserData() & kBlockTag) != 0) return block_leaf_at(t_, b.GetShape(), s, stable_id, chunk);
        if (!sub_shape_ok(b.GetShape(), s)) return nullptr;
        const auto it = t_.leaf_of.find(b.GetShape()->GetSubShapeUserData(s));
        return it != t_.leaf_of.end() ? it->second : nullptr;
    }
    bool apply(const JPH::Body& b1, const JPH::Body& b2, const JPH::ContactManifold& m, JPH::ContactSettings& s) const {
        const Leaf* l1 = leaf(b1, m.mSubShapeID1);
        const Leaf* l2 = leaf(b2, m.mSubShapeID2);
        if (l1 != nullptr && l2 != nullptr) {
            s.mCombinedFriction = std::sqrt(l1->friction * l2->friction);
            s.mCombinedRestitution = std::max(l1->restitution, l2->restitution);
        }
        const bool sensor = b1.IsSensor() || b2.IsSensor() || (l1 != nullptr && l1->trigger) || (l2 != nullptr && l2->trigger);
        if (sensor) s.mIsSensor = true;
        return sensor;
    }
    bool sensor(const JPH::Body& b1, const JPH::Body& b2, const JPH::SubShapeID& s1, const JPH::SubShapeID& s2) const {
        if (b1.IsSensor() || b2.IsSensor()) return true;
        const Leaf* l1 = leaf(b1, s1);
        const Leaf* l2 = leaf(b2, s2);
        return (l1 != nullptr && l1->trigger) || (l2 != nullptr && l2->trigger);
    }
    static std::uint64_t body_pair(JPH::BodyID a, JPH::BodyID b) noexcept { return (std::uint64_t{a.GetIndexAndSequenceNumber()} << 32) | b.GetIndexAndSequenceNumber(); }
    // touching at the end of the last step, or since an earlier collision step of this one; both records hold the lower body ID first
    bool supported(JPH::BodyID a, JPH::BodyID b) const {
        if (b < a) std::swap(a, b);
        const std::uint64_t first = std::uint64_t{a.GetIndexAndSequenceNumber()} << 32;
        for (auto it = t_.sub_pairs.lower_bound({first, 0}); it != t_.sub_pairs.end() && it->first.first >> 32 == first >> 32; ++it)
            if (it->first.second >> 32 == b.GetIndexAndSequenceNumber() && !it->second.trigger) return true;
        const std::lock_guard<std::mutex> lock(t_.contacts_mutex);
        return t_.landed.contains(body_pair(a, b));
    }
    Table& t_;
};

// The classes this library derives from Jolt's carry type info, which a sanitized caller's vptr check reads; false in a build without RTTI.
bool type_info_complete() noexcept {
#if defined(__cpp_rtti) || defined(__GXX_RTTI) || defined(_CPPRTTI)
    ensure_jolt();
    Layers layers;
    Jobs jobs(false);
    Table scratch;
    Listener listener(scratch);
    const JPH::ObjectLayerPairFilter* as_filter = &layers;
    const JPH::BroadPhaseLayerInterface* as_interface = dynamic_cast<const JPH::BroadPhaseLayerInterface*>(as_filter);
    return dynamic_cast<const Layers*>(as_interface) == &layers && dynamic_cast<Jobs*>(static_cast<JPH::JobSystem*>(&jobs)) == &jobs && dynamic_cast<Listener*>(static_cast<JPH::ContactListener*>(&listener)) == &listener;
#else
    return false;
#endif
}

void Table::set_importing_mesh(bool importing) {
    if (importing_mesh == importing) return;
    if (importing) ++mesh_waits;
    else --mesh_waits;
    importing_mesh = importing;
}

Table::Table() = default;
Table::~Table() {
    set_importing_mesh(false);
    if (system) {
        drop_all_joints(*this);
        JPH::BodyInterface& bi = system->GetBodyInterfaceNoLock();
        for (auto& [id, b] : bodies) { bi.RemoveBody(b.id); bi.DestroyBody(b.id); }
        for (const auto& block : blocks)
            if (block) for (const BlockPart& p : block->parts) { bi.RemoveBody(p.id); bi.DestroyBody(p.id); }
    }
}

namespace {

// never destroyed: a World that outlives the statics of this file still calls release from its destructor
struct Tables {
    std::shared_mutex mutex;  // queries from many jobs read it at once
    std::atomic<std::uint64_t> epoch{0};  // bumped when a table goes: every thread's cached lookup is stale then
    std::unordered_map<const ecs::World*, std::unique_ptr<Table>> map;
};
Tables& tables() {
    static Tables* t = new Tables;
    return *t;
}

constexpr std::uint32_t kParallelBodies = 512;

// The index of an entity's body, reserved when the entity first shows colliders to a sync (entity order within one) and held until they are gone.
bool reserve_slot(Table& t, std::uint64_t entity) {
    if (t.slots.contains(entity)) return true;
    const std::uint32_t limit = t.slot_limit != 0 ? std::min<std::uint32_t>(t.slot_limit, kMaxBodies) : kMaxBodies;
    std::uint32_t index;
    if (!t.free_slots.empty()) { index = t.free_slots.back(); t.free_slots.pop_back(); }
    else if (t.next_slot < limit) index = t.next_slot++;
    else return false;
    t.slots.emplace(entity, index);
    return true;
}

// "the physics world is full" goes out once per body entity, until its body is made or the entity goes (as a shape's error does).
void report_full(Table& t, std::uint64_t entity) {
    if (t.full_reported.insert(entity).second) core::emit(core::Severity::Error, "physics", "entity " + std::to_string(ecs::Entity::from_id(entity).index) + ": the physics world is full");
}

void release_slot(Table& t, std::uint64_t entity) {
    const auto it = t.slots.find(entity);
    if (it == t.slots.end()) return;
    t.free_slots.push_back(it->second);
    t.slots.erase(it);
}

// The id of the next body made at an index: the index and the next sequence number there, as Jolt would hand them out.
JPH::BodyID next_body_id(Table& t, std::uint32_t index) {
    if (t.slot_sequence.size() <= index) t.slot_sequence.resize(static_cast<std::size_t>(index) + 1, 0);
    t.slot_sequence[index] = static_cast<std::uint8_t>(t.slot_sequence[index] + 1);  // wraps at 255 like Jolt's
    return JPH::BodyID(index, t.slot_sequence[index]);
}

JPH::Mat44 to_mat44(const scene::Mat4& m) {
    return JPH::Mat44(JPH::Vec4(m.m[0], m.m[1], m.m[2], m.m[3]), JPH::Vec4(m.m[4], m.m[5], m.m[6], m.m[7]), JPH::Vec4(m.m[8], m.m[9], m.m[10], m.m[11]), JPH::Vec4(m.m[12], m.m[13], m.m[14], m.m[15]));
}

JPH::Mat44 local_of(const scene::Transform& tr) { return JPH::Mat44::sRotationTranslation(to_jolt(tr.rotation).Normalized(), to_jolt(tr.position)) * JPH::Mat44::sScale(to_jolt(tr.scale)); }

// Position, rotation and scale of an affine matrix (no shear).
void decompose(const JPH::Mat44& m, JPH::Vec3& position, JPH::Quat& rotation, JPH::Vec3& scale) {
    position = m.GetTranslation();
    const JPH::Vec3 c0 = m.GetAxisX(), c1 = m.GetAxisY(), c2 = m.GetAxisZ();
    float sx = c0.Length(), sy = c1.Length(), sz = c2.Length();
    if (c0.Cross(c1).Dot(c2) < 0) sx = -sx;
    scale = JPH::Vec3(sx, sy, sz);
    if (sx == 0 || sy == 0 || sz == 0) { rotation = JPH::Quat::sIdentity(); return; }
    const JPH::Mat44 r(JPH::Vec4(c0 / sx, 0), JPH::Vec4(c1 / sy, 0), JPH::Vec4(c2 / sz, 0), JPH::Vec4(0, 0, 0, 1));
    rotation = r.GetQuaternion().Normalized();
}

}  // namespace

ecs::Entity owner_of(ecs::World& w, ecs::Entity e) {
    if (w.has<RigidBody>(e)) return e;
    for (ecs::Entity p = ecs::parent_of(w, e); p.valid() && w.alive(p); p = ecs::parent_of(w, p)) if (w.has<RigidBody>(p)) return p;
    return e;
}

namespace {

bool finite(JPH::Vec3 v) {
    return std::isfinite(v.GetX()) && std::isfinite(v.GetY()) && std::isfinite(v.GetZ());
}

bool finite(JPH::DVec3Arg v) {
    return std::isfinite(v.GetX()) && std::isfinite(v.GetY()) && std::isfinite(v.GetZ());
}

bool valid_rotation(Quat q) {
    const float norm = to_jolt(q).LengthSq();
    return norm > 0 && std::isfinite(norm);
}

bool valid_transform(const scene::Transform& tr) {
    return finite(to_jolt(tr.position)) && finite(to_jolt(tr.scale)) && valid_rotation(tr.rotation);
}

bool finite(const JPH::Mat44& m) {
    return finite(m.GetAxisX()) && finite(m.GetAxisY()) && finite(m.GetAxisZ()) && finite(m.GetTranslation());
}

// The collider entity in the body's space, scale and AffineTransform included.
bool in_body(ecs::World& w, ShapeInput& in, ecs::Entity body) {
    for (ecs::Entity e = in.collider; e.valid() && e != body; e = ecs::parent_of(w, e)) {
        if (const scene::AffineTransform* a = w.get_read<scene::AffineTransform>(e)) {
            in.has_affine = true;
            in.local = to_mat44(scene::local_matrix(*a)) * in.local;
        } else if (const scene::Transform* tr = w.get_read<scene::Transform>(e)) {
            if (!valid_transform(*tr)) return false;
            in.local = local_of(*tr) * in.local;
        }
    }
    return finite(in.local);
}

JPH::Quat wp_rotation_to_world(const OriginFrame& of, const scene::WorldPosition& wp) noexcept {
    if (of.space == scene::WorldSpace::Geodetic) {
        const core::geo::Mat3d r = core::geo::engine_rotation(core::geo::enu_frame_at(wp.ecef));
        return (to_jolt_d(core::geo::to_quat(core::geo::transpose(r))) * to_jolt_d(wp.rotation)).Normalized();
    }
    return to_jolt_d(wp.rotation);
}

Quatd wp_rotation_from_world(const OriginFrame& of, const Vec3d& ecef, JPH::QuatArg q) noexcept {
    if (of.space == scene::WorldSpace::Geodetic) {
        const core::geo::Mat3d r = core::geo::engine_rotation(core::geo::enu_frame_at(ecef));
        return core::geo::normalize(core::geo::mul(core::geo::to_quat(r), from_jolt_d(q)));
    }
    return from_jolt_d(q);
}

}  // namespace

JPH::Quat rotation_xy(JPH::QuatArg q) {
    if (q.GetZ() == 0 && q.GetW() == 0) return JPH::Quat::sIdentity();
    return JPH::Quat(0, 0, q.GetZ(), q.GetW()).Normalized();
}

OriginFrame::OriginFrame(const ecs::World& world) noexcept {
    thread_local OriginFrame last;  // the frame's trigonometry once per origin, not per query
    if (const scene::SceneOrigin* o = scene::find_scene_origin(world)) {
        if (!last.active || last.space != o->space || std::memcmp(&last.origin.ecef, &o->ecef, sizeof(Vec3d)) != 0) last.set(*o);
        *this = last;
        origin = *o;
        return;
    }
    space = scene::world_space(world);
}

// `plane`: the entity's place in the scene's own axes, `of` the scene's frame; a WorldPosition is the world's word and is not asked.
static void pose_in(const OriginFrame& of, bool plane, ecs::World& w, ecs::Entity e, JPH::RVec3& position, JPH::Quat& rotation, JPH::Vec3& scale, bool& parented, bool& has_wp) {
    parented = ecs::parent_of(w, e).valid();
    const scene::WorldPosition* wp = !parented && !plane ? w.get_read<scene::WorldPosition>(e) : nullptr;
    has_wp = wp != nullptr;
    const scene::Transform* tr = w.get_read<scene::Transform>(e);
    if (has_wp) {
        position = to_jolt_r(wp->ecef);
        rotation = wp_rotation_to_world(of, *wp);
        scale = tr != nullptr ? to_jolt(tr->scale) : JPH::Vec3::sOne();
        return;
    }
    // A rotating child's column lengths round differently each step. Preserve the authored scale under uniform parents.
    const auto authored_scale = [&] {
        if (!parented || !tr || w.has<scene::AffineTransform>(e) || tr->scale.x <= 0 || tr->scale.y <= 0 || tr->scale.z <= 0) return;
        JPH::Vec3 above = JPH::Vec3::sReplicate(1);
        for (auto parent = ecs::parent_of(w, e); parent.valid(); parent = ecs::parent_of(w, parent)) {
            if (w.has<scene::AffineTransform>(parent)) return;
            const auto* t = w.get_read<scene::Transform>(parent);
            if (!t) continue;
            // a scale taken out of a matrix, as a model's node has it, is uniform but for its last bits
            const float x = t->scale.x;
            if (x <= 0 || std::fabs(t->scale.y - x) > x * 1e-5f || std::fabs(t->scale.z - x) > x * 1e-5f) return;
            above *= to_jolt(t->scale);
        }
        scale = to_jolt(tr->scale) * above;
    };
    if (!parented && !w.has<scene::AffineTransform>(e)) {
        if (tr != nullptr) {
            position = of.pos_to_world(tr->position);
            rotation = of.rot_to_world(tr->rotation);
            scale = to_jolt(tr->scale);
        } else {
            position = JPH::RVec3::sZero();
            rotation = JPH::Quat::sIdentity();
            scale = JPH::Vec3::sOne();
        }
        return;
    }
    ecs::Entity root = e;
    for (ecs::Entity p = ecs::parent_of(w, root); p.valid() && w.alive(p); p = ecs::parent_of(w, root)) root = p;
    if (const scene::WorldPosition* rwp = plane ? nullptr : w.get_read<scene::WorldPosition>(root)) {
        JPH::Mat44 m = JPH::Mat44::sIdentity();
        for (ecs::Entity cur = e; cur.valid() && cur != root; cur = ecs::parent_of(w, cur))
            if (const scene::AffineTransform* ca = w.get_read<scene::AffineTransform>(cur)) m = to_mat44(scene::local_matrix(*ca)) * m;
            else if (const scene::Transform* ctr = w.get_read<scene::Transform>(cur)) m = local_of(*ctr) * m;
        if (const scene::Transform* rtr = w.get_read<scene::Transform>(root)) m = JPH::Mat44::sScale(to_jolt(rtr->scale)) * m;
        JPH::Vec3 lp;
        JPH::Quat lq;
        decompose(m, lp, lq, scale);
        authored_scale();
        const JPH::RVec3 rpos = to_jolt_r(rwp->ecef);
        const JPH::Quat rrot = wp_rotation_to_world(of, *rwp);
        position = rpos + JPH::RVec3(rrot * lp);
        rotation = (rrot * lq).Normalized();
        return;
    }
    JPH::Vec3 lp;
    JPH::Quat lq;
    decompose(to_mat44(scene::world_matrix(w, e)), lp, lq, scale);
    authored_scale();
    position = of.pos_to_world(from_jolt(lp));
    rotation = of.rot_to_world(from_jolt(lq));
}

void world_pose(const OriginFrame& of, ecs::World& w, ecs::Entity e, JPH::RVec3& position, JPH::Quat& rotation, JPH::Vec3& scale, bool& parented, bool& has_wp) {
    const bool plane = w.has<Body2D>(e);
    pose_in(frame_of(of, plane), plane, w, e, position, rotation, scale, parented, has_wp);
    if (!plane) return;
    position.SetZ(0);
    rotation = rotation_xy(rotation);
    scale.SetZ(1);
}

namespace {

bool checked_pose(const OriginFrame& of, ecs::World& w, ecs::Entity e, JPH::RVec3& position, JPH::Quat& rotation, JPH::Vec3& scale, bool& parented, bool& has_wp, bool& affine_chain) {
    for (ecs::Entity cur = e; cur.valid() && w.alive(cur); cur = ecs::parent_of(w, cur)) {
        if (w.has<scene::AffineTransform>(cur)) affine_chain = true;
        else if (const auto* tr = w.get_read<scene::Transform>(cur); tr != nullptr && !valid_transform(*tr)) return false;
    }
    world_pose(of, w, e, position, rotation, scale, parented, has_wp);
    return finite(position) && finite(scale) && rotation.IsNormalized();
}

// A collider's material values; an id that names no material takes the default's with one Error per collider and id.
MaterialValues collider_material(Table& t, ecs::Entity collider, std::uint64_t id, bool quiet) {
    bool bound = true;
    const MaterialValues v = resolve_material(id, bound);
    if (!bound && !quiet && t.unbound_reported.insert({collider.id(), id}).second) {
        char text[17];
        std::snprintf(text, sizeof text, "%016llx", static_cast<unsigned long long>(id));
        core::emit(core::Severity::Error, "physics", "entity " + std::to_string(collider.index) + ": the collider's physics material " + text + " is not bound; it collides with the default material");
    }
    return v;
}

bool collider_transforms(const Pending& p, const JPH::Mat44& linear, bool& affine_chain, bool& sheared) {
    if (!finite(linear)) return false;
    sheared = linear_shear(linear) > 1e-5f;
    for (const ShapeInput& in : p.inputs) {
        if (in.has_affine) affine_chain = true;
        if (!valid_rotation(in.c.rotation) || !finite(to_jolt(in.c.center))) return false;
        const JPH::Mat44 rt = JPH::Mat44::sRotationTranslation(to_jolt(in.c.rotation).Normalized(), to_jolt(in.c.center));
        const JPH::Mat44 m = linear * in.local * rt;
        if (!finite(m)) return false;
        if (linear_shear(m) > 1e-5f) sheared = true;
    }
    return true;
}

ContactEventWorld exit_event(std::pair<std::uint64_t, std::uint64_t> pair, const PairCount& pc) {
    ContactEventWorld e;
    e.kind = pc.trigger ? ContactEvent::Kind::TriggerExit : ContactEvent::Kind::CollisionExit;
    const std::uint64_t a = pc.trigger ? pc.trigger_entity : pair.first;
    e.a = ecs::Entity::from_id(a);
    e.b = ecs::Entity::from_id(a == pair.first ? pair.second : pair.first);
    return e;
}

void emit_exits_of(Table& t, const BodyEntry& b) {
    std::vector<std::uint64_t> colliders;
    for (const Leaf& l : b.leaves) colliders.push_back(l.entity);
    for (auto it = t.sub_pairs.begin(); it != t.sub_pairs.end();) {
        const bool mine = std::find(colliders.begin(), colliders.end(), it->second.collider_a) != colliders.end() || std::find(colliders.begin(), colliders.end(), it->second.collider_b) != colliders.end();
        it = mine ? t.sub_pairs.erase(it) : std::next(it);
    }
    std::vector<ContactEventWorld> out;
    for (auto it = t.pairs.begin(); it != t.pairs.end();) {
        const bool mine = std::find(colliders.begin(), colliders.end(), it->first.first) != colliders.end() || std::find(colliders.begin(), colliders.end(), it->first.second) != colliders.end();
        if (!mine) { ++it; continue; }
        out.push_back(exit_event(it->first, it->second));
        it = t.pairs.erase(it);
    }
    t.events.insert(t.events.end(), out.begin(), out.end());
}

// A pose of the history keeps the shape it was filed with; what that shape is made of stays as long.
void retire(Table& t, const BodyEntry& b) {
    if (b.motion != MotionType::Static && !t.history.empty()) t.retired.emplace(b.shape.GetPtr(), RetiredShape{b.shape, b.recipe});
}

// The body's leaves are about to go; one another body took over stays.
void forget_leaves(Table& t, const BodyEntry& b) {
    for (const Leaf& l : b.leaves)
        if (const auto at = t.leaf_of.find(l.entity); at != t.leaf_of.end() && at->second == &l) t.leaf_of.erase(at);
}

void remove_body(Table& t, std::map<std::uint64_t, BodyEntry>::iterator it) {
    JPH::BodyInterface& bi = t.system->GetBodyInterfaceNoLock();
    retire(t, it->second);
    forget_leaves(t, it->second);
    drop_joints_of(t, it->first);
    emit_exits_of(t, it->second);
    if (it->second.motion == MotionType::Static) { weld_dirty(t, it->second.id); ground_changed(t, it->second.id); }
    t.by_index.erase(it->second.id.GetIndex());
    // Jolt wakes nothing on a removal: what slept on this body would hang in the air
    JPH::AABox bounds = bi.GetTransformedShape(it->second.id).GetWorldSpaceBounds();
    bounds.ExpandBy(JPH::Vec3::sReplicate(0.05f));
    bi.RemoveBody(it->second.id);
    bi.DestroyBody(it->second.id);
    bi.ActivateBodiesInAABox(bounds, {}, {});
    t.bodies.erase(it);
}

MotionType motion_of(ecs::World& w, ecs::Entity body) {
    const RigidBody* rb = w.get_read<RigidBody>(body);
    return rb != nullptr ? rb->motion : MotionType::Static;
}

JPH::EMotionType jolt_motion(MotionType m) { return m == MotionType::Dynamic ? JPH::EMotionType::Dynamic : m == MotionType::Kinematic ? JPH::EMotionType::Kinematic : JPH::EMotionType::Static; }

JPH::EMotionQuality jolt_quality(MotionQuality q) { return q == MotionQuality::Continuous ? JPH::EMotionQuality::LinearCast : JPH::EMotionQuality::Discrete; }

void apply_mass(JPH::Body& body, const ShapeRecipe& recipe) {
    if (body.GetMotionType() != JPH::EMotionType::Dynamic) return;
    const float mass = recipe.mass > 0 ? recipe.mass : recipe.extra_mass;
    if (mass <= 0) return;
    JPH::MassProperties mp = body.GetShape()->GetMassProperties();
    mp.ScaleToMass(mass);
    body.GetMotionProperties()->SetMassProperties(body.GetMotionProperties()->GetAllowedDOFs(), mp);
}

float csg_mass(ecs::World& w, ecs::Entity e) {
    const csg::CsgBody* cb = w.get_read<csg::CsgBody>(e);
    return cb != nullptr ? cb->mass : 0.0f;
}

}  // namespace

Surfaces surfaces_of(const ShapeRecipe& recipe) {
    Surfaces s;
    for (const ShapeInput& in : recipe.inputs) {
        s.leaves.push_back(Leaf{in.collider.id(), in.material.friction, in.material.restitution, in.c.trigger, in.c.material.id});
        s.all_triggers = s.all_triggers && in.c.trigger;
        s.any_triggers = s.any_triggers || in.c.trigger;
    }
    return s;
}
JPH::ObjectLayer body_layer(const ShapeRecipe& recipe) {
    const Collider& first = recipe.inputs.front().c;
    return object_layer(first.layer, first.collides_with, recipe.motion != MotionType::Static) | (recipe.plane_2d ? kPlane2D : 0u) | (recipe.one_way ? kOneWay : 0u);
}

namespace {

// A planar body turns about z and moves in XY only.
void flatten(RigidBody& rb) {
    rb.linear_velocity.z = 0;
    rb.angular_velocity.x = rb.angular_velocity.y = 0;
}
void flatten(ShapeInput& in) {
    in.c.center.z = 0;
    in.c.rotation = from_jolt(rotation_xy(to_jolt(in.c.rotation)));
    if (in.c.shape == ShapeKind::Box) in.c.size.z = 1;
    JPH::Vec3 offset = in.local.GetTranslation();
    offset.SetZ(0);
    in.local.SetTranslation(offset);
}

// The planar bodies and their history into the origin's new frame: they keep the scene's numbers, every other body the world's.
void map_planar(Table& t, const scene::OriginWatch& o) {
    const auto place = [&o](JPH::RVec3Arg p) { const Vec3d m = o.map(from_jolt_r(p)); return JPH::RVec3(m.x, m.y, 0); };
    const auto turn = [&o](JPH::QuatArg q) { return rotation_xy(to_jolt(o.map_rotation(from_jolt(q)))); };
    for (HistoryRecord& r : t.history)
        for (HistoryBody& b : r.bodies)
            if (planar(b.layer)) { b.position = place(b.position); b.rotation = turn(b.rotation); }
    JPH::BodyInterface& bi = t.system->GetBodyInterfaceNoLock();
    for (auto& [id, b] : t.bodies) {
        (void)id;
        if (!b.recipe->plane_2d || b.id.IsInvalid() || !bi.IsAdded(b.id)) continue;
        const Vec3 v = from_jolt(bi.GetLinearVelocity(b.id)), w = from_jolt(bi.GetAngularVelocity(b.id));
        bi.SetPositionAndRotation(b.id, place(bi.GetPosition(b.id)), turn(bi.GetRotation(b.id)), JPH::EActivation::DontActivate);
        if (b.motion != MotionType::Static) bi.SetLinearAndAngularVelocity(b.id, to_jolt(o.map_direction(v)), to_jolt(o.map_direction(w)));
        b.seen_position = o.map(b.seen_position);
        b.seen_rotation = o.map_rotation(b.seen_rotation);
        b.world_position = o.map(b.world_position);
        b.world_rotation = o.map_rotation(b.world_rotation);
        b.put_position = o.map(b.put_position);
        b.put_rotation = o.map_rotation(b.put_rotation);
        if (b.motion == MotionType::Dynamic) b.seen_origin_moves = t.origin_moves;  // the sync weighs the others against where they stand
    }
}

}  // namespace

void follow_origin(ecs::World& world, Table& t) {
    // a caller's ground heights are relative to the origin: with it they are all read again
    const auto ground_anew = [&t] {
        t.ground_first += t.ground_changes.size() + 1;
        t.ground_changes.clear();
    };
    if (const scene::SceneOrigin* so = scene::find_scene_origin(world)) {
        if (t.origin_seen && (std::memcmp(&t.origin_last_ecef, &so->ecef, sizeof(Vec3d)) != 0 || t.origin_last_space != so->space)) {
            ++t.origin_moves;
            ground_anew();
        }
        t.origin_last_ecef = so->ecef;
        t.origin_last_space = so->space;
        t.origin_seen = true;
    } else {
        t.origin_seen = false;
    }
    const OriginFrame now(world);
    if (const std::uint8_t kind = !now.active ? 0 : now.flat ? 1 : 2; kind != t.blocks_placed) {
        t.blocks_placed = kind;
        ground_anew();
        if (t.system) {
            const Changing changing(t);
            map_static_blocks(t, now);
        }
    }
    if (!t.origin) t.origin = std::make_unique<scene::OriginWatch>(world);
    if (t.origin->moved() && t.system) {
        JAGE_PROFILE_ZONE("physics.origin", "physics");
        const Changing changing(t);
        map_planar(t, *t.origin);
        t.standing.touch_all();
    }
    follow_places(world, t);
}

void read_settings(ecs::World& world, Table& t) {
    ecs::Query q(world, ecs::QueryDesc{{ecs::type_id<PhysicsSettings>()}, {}, {}, {}, false});
    ecs::Entity first{};
    for (ecs::ChunkView& v : q.chunks()) for (std::uint32_t r = 0; r < v.count; ++r) if (v.enabled(r) && (!first.valid() || v.entities()[r].id() < first.id())) first = v.entities()[r];
    t.settings = first.valid() ? *world.get_read<PhysicsSettings>(first) : PhysicsSettings{};
    if (!t.own_gravity) t.own_gravity = project_gravity();
    if (!first.valid()) t.settings.gravity = *t.own_gravity;
}

bool awaiting_collider(ecs::World& world) {
    const Table* t = find_table(world);
    if (t && t->importing_mesh) return true;
    ecs::Query q(world, ecs::QueryDesc{{ecs::type_id<Collider>()}, {}, {}, {}, false});
    for (ecs::ChunkView& v : q.chunks())
        for (std::uint32_t r = 0; r < v.count; ++r) {
            if (!v.enabled(r)) continue;
            const ecs::Entity e = v.entities()[r];
            const auto& c = *world.get_read<Collider>(e);
            if ((c.shape != ShapeKind::Mesh && c.shape != ShapeKind::Convex) || !reading_mesh(c.mesh.id)) continue;
            if (t) {
                const auto data = t->data.find(e.id());
                if (data != t->data.end() && !data->second.data->points.empty()) continue;
            }
            if (world.enabled(owner_of(world, e))) return true;
        }
    return false;
}

static void add_collider(ecs::World& world, Table& t, Pending& p, ecs::Entity e, bool quiet) {
    ShapeInput in;
    in.collider = e;
    in.c = *world.get_read<Collider>(e);
    in.material = collider_material(t, e, in.c.material.id, quiet);
    if (p.body != e && !in_body(world, in, p.body)) p.valid = false;
    p.inputs.push_back(std::move(in));
}

std::map<std::uint64_t, Pending> pending_bodies(ecs::World& world, Table& t, bool quiet) {
    std::map<std::uint64_t, Pending> pending;
    ecs::Query q(world, ecs::QueryDesc{{ecs::type_id<Collider>()}, {}, {}, {}, false});
    for (ecs::ChunkView& v : q.chunks())
        for (std::uint32_t r = 0; r < v.count; ++r) {
            if (!v.enabled(r)) continue;
            const ecs::Entity e = v.entities()[r];
            const ecs::Entity body = owner_of(world, e);
            if (body != e && !world.enabled(body)) continue;
            Pending& p = pending[body.id()];
            p.body = body;
            add_collider(world, t, p, e, quiet);
        }
    return pending;
}

bool plan_body(const OriginFrame& of, ecs::World& world, const Table& t, Pending& p, bool ask, BodyPlan& plan) {
    ShapeRecipe& r = plan.recipe;
    r.motion = motion_of(world, p.body);
    if (const RigidBody* rb = world.get_read<RigidBody>(p.body)) {
        r.quality = rb->quality;
        r.mass = rb->mass;
        r.center_of_mass = rb->center_of_mass;
    }
    const JPH::Mat44 body_world = to_mat44(scene::world_matrix(world, p.body));
    r.linear = JPH::Mat44(body_world.GetColumn4(0), body_world.GetColumn4(1), body_world.GetColumn4(2), JPH::Vec4(0, 0, 0, 1));
    if (!p.valid || !checked_pose(of, world, p.body, plan.position, plan.rotation, r.scale, plan.parented, plan.has_wp, r.affine_chain) || !collider_transforms(p, r.linear, r.affine_chain, plan.sheared)) return false;
    r.extra_mass = csg_mass(world, p.body);
    if (const Body2D* flat = world.get_read<Body2D>(p.body)) {
        r.plane_2d = true;
        r.one_way = flat->one_way;
        r.center_of_mass.z = 0;
        for (ShapeInput& in : p.inputs) flatten(in);
    }
    r.static_sheared = r.motion == MotionType::Static && plan.sheared;
    if (r.static_sheared) {
        const OriginFrame& on = frame_of(of, r.plane_2d);
        if (!plan.has_wp) plan.position = on.pos_to_world(from_jolt(body_world.GetTranslation()));
        if (r.plane_2d) plan.position.SetZ(0);
        plan.rotation = on.rot_to_world(Quat{0, 0, 0, 1});
    }
    r.inputs = std::move(p.inputs);
    std::sort(r.inputs.begin(), r.inputs.end(), [](const ShapeInput& a, const ShapeInput& b) { return a.collider.id() < b.collider.id(); });
    for (ShapeInput& in : r.inputs) {
        read_source(world, t, in, ask);
        if (in.importing) plan.importing = true;
    }
    plan.hash = identity(r);
    return true;
}

JPH::RefConst<JPH::Shape> build_planned(const BodyPlan& plan, std::string& error, std::string_view owner_name) {
    if (plan.recipe.motion != MotionType::Static && plan.sheared && plan.recipe.affine_chain) {
        error = "sheared AffineTransform on a kinematic or dynamic body is not supported";
        return nullptr;
    }
    return build_shape(plan.recipe, error, owner_name);
}

BodyEntry* make_body(const OriginFrame& of, Table& t, std::uint64_t entity, JPH::BodyID id, const RigidBody& rb, JPH::RVec3 position, JPH::Quat rotation, std::shared_ptr<const ShapeRecipe> recipe, std::uint64_t hash,
                     JPH::RefConst<JPH::Shape> shape) {
    const MotionType motion = recipe->motion;
    Surfaces surfaces = surfaces_of(*recipe);
    const MaterialValues& material = recipe->inputs.front().material;
    JPH::BodyCreationSettings s(shape, position, rotation, jolt_motion(motion), body_layer(*recipe));
    if (recipe->plane_2d) s.mAllowedDOFs = JPH::EAllowedDOFs::Plane2D;
    s.mUserData = entity;
    s.mFriction = material.friction;
    s.mRestitution = material.restitution;
    s.mLinearDamping = rb.linear_damping;
    s.mAngularDamping = rb.angular_damping;
    s.mGravityFactor = rb.gravity_scale;
    s.mAllowSleeping = rb.allow_sleep;
    s.mMotionQuality = jolt_quality(recipe->quality);
    s.mIsSensor = surfaces.all_triggers;
    s.mCollideKinematicVsNonDynamic = surfaces.all_triggers;
    s.mUseManifoldReduction = surfaces.reduce_manifolds();
    s.mEnhancedInternalEdgeRemoval = motion != MotionType::Dynamic && has_mesh_or_heightfield(*shape);
    s.mMaxLinearVelocity = detail::kMaxLinearVelocity;
    RigidBody start = rb;
    if (recipe->plane_2d) flatten(start);
    const OriginFrame& on = frame_of(of, recipe->plane_2d);
    s.mLinearVelocity = clamped(on.dir_to_world(start.linear_velocity), s.mMaxLinearVelocity);
    s.mAngularVelocity = clamped(on.dir_to_world(start.angular_velocity), s.mMaxAngularVelocity);
    JPH::BodyInterface& bi = t.system->GetBodyInterfaceNoLock();
    JPH::Body* body = bi.CreateBodyWithID(id, s);
    if (body == nullptr) return nullptr;
    apply_mass(*body, *recipe);
    bi.AddBody(id, motion == MotionType::Static ? JPH::EActivation::DontActivate : JPH::EActivation::Activate);
    BodyEntry& b = t.bodies[entity];
    b.id = id;
    b.entity = entity;
    b.motion = motion;
    b.shape = std::move(shape);
    b.recipe = std::move(recipe);
    b.shape_hash = hash;
    b.leaves = std::move(surfaces.leaves);
    b.all_triggers = surfaces.all_triggers;
    if (motion == MotionType::Static) { weld_dirty(t, id); ground_changed(t, id); }
    t.by_index[id.GetIndex()] = entity;
    return &b;
}

namespace {

JPH::AABox local_query_box(const JPH::AABox& world_box, JPH::RVec3Arg com, JPH::QuatArg rotation) {
    const JPH::Quat inv = rotation.Conjugated();
    const JPH::Vec3 lo(JPH::RVec3(world_box.mMin) - com), hi(JPH::RVec3(world_box.mMax) - com);
    JPH::AABox out;
    for (int ix = 0; ix < 2; ++ix)
        for (int iy = 0; iy < 2; ++iy)
            for (int iz = 0; iz < 2; ++iz)
                out.Encapsulate(inv * JPH::Vec3(ix ? hi.GetX() : lo.GetX(), iy ? hi.GetY() : lo.GetY(), iz ? hi.GetZ() : lo.GetZ()));
    return out;
}

void extract_shape_leaves(const JPH::Shape& shape, const JPH::AABox& local_query, bool check_triggers, const Table* t, bool count_over,
                          std::vector<Polytope>& out, std::uint32_t& over) {
    out.clear();
    over = 0;
    JPH::AllHitCollisionCollector<JPH::TransformedShapeCollector> leaves;
    shape.CollectTransformedShapes(local_query, JPH::Vec3::sZero(), JPH::Quat::sIdentity(), JPH::Vec3::sOne(), JPH::SubShapeIDCreator(), leaves, {});
    for (const JPH::TransformedShape& l : leaves.mHits) {
        if (check_triggers && t != nullptr) {
            const auto found = t->leaf_of.find(l.mShape->GetUserData());
            if (found != t->leaf_of.end() && found->second->trigger) continue;
        }
        if (!l.GetShapeScale().IsClose(JPH::Vec3::sOne(), 0)) continue;
        Polytope poly;
        bool is_over = false;
        if (leaf_polytope(*l.mShape, JPH::Vec3(l.mShapePositionCOM), l.mShapeRotation, l.mSubShapeIDCreator.GetID().GetValue(), poly, is_over))
            out.push_back(std::move(poly));
        if (count_over && is_over) ++over;
    }
    std::sort(out.begin(), out.end(), [](const Polytope& a, const Polytope& b) { return a.sub < b.sub; });
}

bool static_weld_body(const Table& t, std::uint32_t index, JPH::BodyID& out) {
    if (const auto it = t.by_index.find(index); it != t.by_index.end()) {
        const auto bt = t.bodies.find(it->second);
        if (bt == t.bodies.end() || bt->second.motion != MotionType::Static || bt->second.all_triggers || bt->second.id.IsInvalid()) return false;
        out = bt->second.id;
        return !out.IsInvalid();
    }
    if (t.block_stride == 0 || index < t.block_base) return false;
    const std::uint32_t rel = index - t.block_base;
    const std::uint32_t chunk = rel / t.block_stride;
    const std::uint32_t slot = rel % t.block_stride;
    if (slot == 0 || chunk >= t.blocks.size() || !t.blocks[chunk]) return false;
    for (const BlockPart& p : t.blocks[chunk]->parts)
        if (p.slot == slot && !p.terrain && !p.id.IsInvalid()) {
            out = p.id;
            return true;
        }
    return false;
}

bool touch(const Polytope& a, const Polytope& b) noexcept {
    return a.lo.x <= b.hi.x + kWeldOn && b.lo.x <= a.hi.x + kWeldOn && a.lo.y <= b.hi.y + kWeldOn && b.lo.y <= a.hi.y + kWeldOn &&
           a.lo.z <= b.hi.z + kWeldOn && b.lo.z <= a.hi.z + kWeldOn;
}

bool box_touches(const Polytope& a, const JPH::AABox& b) noexcept {
    return a.lo.x <= b.mMax.GetX() + kWeldOn && b.mMin.GetX() <= a.hi.x + kWeldOn && a.lo.y <= b.mMax.GetY() + kWeldOn && b.mMin.GetY() <= a.hi.y + kWeldOn &&
           a.lo.z <= b.mMax.GetZ() + kWeldOn && b.mMin.GetZ() <= a.hi.z + kWeldOn;
}

WeldedEdge make_welded_edge(const WeldInterval& w, std::uint32_t sub, JPH::ObjectLayer layer, std::uint32_t other) noexcept {
    return WeldedEdge{{w.start.x, w.start.y, w.start.z}, {w.dir.x, w.dir.y, w.dir.z}, w.length, {w.a.x, w.a.y, w.a.z}, {w.b.x, w.b.y, w.b.z}, w.depth, sub, layer, other};
}

// Intra-body 1D sweep-and-prune along X: emits each touching pair of leaves once.
template <class Emit>
void weld_sap_same(const std::vector<Polytope>& leaves, std::vector<WeldInterval>& out_a, std::vector<WeldInterval>& out_b, Emit&& emit) {
    if (leaves.size() < 2) return;
    std::vector<std::size_t> sap(leaves.size());
    for (std::size_t i = 0; i < sap.size(); ++i) sap[i] = i;
    std::sort(sap.begin(), sap.end(), [&](std::size_t a, std::size_t b) {
        const float ax = leaves[a].lo.x, bx = leaves[b].lo.x;
        return ax != bx ? ax < bx : a < b;
    });
    for (std::size_t i = 0; i < sap.size(); ++i) {
        const std::size_t si = sap[i];
        const float hi_x = leaves[si].hi.x + kWeldOn;
        for (std::size_t j = i + 1; j < sap.size() && leaves[sap[j]].lo.x <= hi_x; ++j) {
            const std::size_t a = std::min(si, sap[j]), b = std::max(si, sap[j]);
            if (!touch(leaves[a], leaves[b])) continue;
            out_a.clear();
            out_b.clear();
            weld_pair(leaves[a], leaves[b], out_a, out_b);
            if (!out_a.empty()) emit(leaves[a].sub, out_a);
            if (!out_b.empty()) emit(leaves[b].sub, out_b);
        }
    }
}

// Cross-body 1D sweep-and-prune along X in low's space: places each high leaf once and emits each touching pair once.
template <class EmitLow, class EmitHigh>
void weld_sap_cross(const std::vector<Polytope>& low, const std::vector<std::size_t>& low_idx,
                    const std::vector<Polytope>& high, const WeldPlacement& r,
                    std::vector<WeldInterval>& out_a, std::vector<WeldInterval>& out_b,
                    EmitLow&& emit_low, EmitHigh&& emit_high) {
    if (low_idx.empty() || high.empty()) return;
    std::vector<Polytope> placed;
    placed.reserve(high.size());
    for (const Polytope& hp : high) {
        placed.push_back(hp);
        place(placed.back(), r);
    }
    struct Item { float lo; std::uint8_t side; std::size_t idx; };
    std::vector<Item> items;
    items.reserve(low_idx.size() + placed.size());
    for (const std::size_t i : low_idx) items.push_back({low[i].lo.x, 0, i});
    for (std::size_t j = 0; j < placed.size(); ++j) items.push_back({placed[j].lo.x, 1, j});
    std::sort(items.begin(), items.end(), [](const Item& a, const Item& b) {
        if (a.lo != b.lo) return a.lo < b.lo;
        if (a.side != b.side) return a.side < b.side;
        return a.idx < b.idx;
    });
    std::vector<std::size_t> active_low, active_high;
    const auto run_pair = [&](std::size_t li, std::size_t hj) {
        const Polytope& lp = low[li];
        const Polytope& hp = placed[hj];
        if (!touch(lp, hp)) return;
        out_a.clear();
        out_b.clear();
        weld_pair(lp, hp, out_a, out_b);
        if (!out_a.empty()) emit_low(lp.sub, out_a);
        if (!out_b.empty()) {
            for (WeldInterval& w : out_b) w = unplace(w, r);
            emit_high(high[hj].sub, out_b);
        }
    };
    for (const Item& it : items) {
        if (it.side == 0) {
            std::erase_if(active_high, [&](std::size_t hj) { return placed[hj].hi.x + kWeldOn < it.lo; });
            for (const std::size_t hj : active_high) run_pair(it.idx, hj);
            active_low.push_back(it.idx);
        } else {
            std::erase_if(active_low, [&](std::size_t li) { return low[li].hi.x + kWeldOn < it.lo; });
            for (const std::size_t li : active_low) run_pair(li, it.idx);
            active_high.push_back(it.idx);
        }
    }
}

void push_body_edges(WeldTable& wt, std::uint32_t body, std::uint32_t sub, std::uint32_t other, JPH::ObjectLayer layer,
                     const std::vector<WeldInterval>& in, std::vector<std::uint32_t>& touched) {
    if (in.empty()) return;
    if (wt.bodies.size() <= body) wt.bodies.resize(static_cast<std::size_t>(body) + 1);
    BodyWelds& bw = wt.bodies[body];
    for (const WeldInterval& w : in) bw.edges.push_back(make_welded_edge(w, sub, layer, other));
    wt.edge_count += in.size();
    if (other != body) bw.peers.push_back(other);
    touched.push_back(body);
}

}  // namespace

// Precomputes all intra-part and inter-part welds of a static block off the frame thread (prepare and restore).
void prepare_block_welds(PreparedBlock::Impl& block) {
    block.own_welds.clear();
    const std::size_t n = block.parts.size();
    std::vector<std::vector<Polytope>> part_leaves(n);
    std::vector<JPH::AABox> part_bounds(n);
    std::vector<JPH::Vec3> part_com(n, JPH::Vec3::sZero());
    for (std::size_t k = 0; k < n; ++k) {
        BlockPart& p = block.parts[k];
        p.unwelded_hulls = 0;
        if (p.terrain || p.shape == nullptr) continue;
        extract_shape_leaves(*p.shape, JPH::AABox::sBiggest(), false, nullptr, true, part_leaves[k], p.unwelded_hulls);
        part_com[k] = p.shape->GetCenterOfMass();
        for (const Polytope& poly : part_leaves[k]) {
            part_bounds[k].Encapsulate(JPH::Vec3(poly.lo.x, poly.lo.y, poly.lo.z) + part_com[k]);
            part_bounds[k].Encapsulate(JPH::Vec3(poly.hi.x, poly.hi.y, poly.hi.z) + part_com[k]);
        }
    }
    std::vector<WeldInterval> out_a, out_b;
    std::vector<std::size_t> low_idx;
    for (std::size_t k = 0; k < n; ++k) {
        if (part_leaves[k].size() < 2) continue;
        const JPH::ObjectLayer layer = object_layer(block.parts[k].layer, block.parts[k].mask, false);
        weld_sap_same(part_leaves[k], out_a, out_b, [&](std::uint32_t sub, const std::vector<WeldInterval>& in) {
            for (const WeldInterval& w : in)
                block.own_welds.push_back(BlockWeld{static_cast<std::uint16_t>(k), static_cast<std::uint16_t>(k), make_welded_edge(w, sub, layer, 0)});
        });
    }
    for (std::size_t k1 = 0; k1 < n; ++k1) {
        if (part_leaves[k1].empty()) continue;
        JPH::AABox b1 = part_bounds[k1];
        b1.ExpandBy(JPH::Vec3::sReplicate(kWeldOn));
        const JPH::ObjectLayer layer1 = object_layer(block.parts[k1].layer, block.parts[k1].mask, false);
        for (std::size_t k2 = k1 + 1; k2 < n; ++k2) {
            if (part_leaves[k2].empty()) continue;
            JPH::AABox b2 = part_bounds[k2];
            b2.ExpandBy(JPH::Vec3::sReplicate(kWeldOn));
            if (!b1.Overlaps(b2)) continue;
            const JPH::ObjectLayer layer2 = object_layer(block.parts[k2].layer, block.parts[k2].mask, false);
            WeldPlacement r;
            r.t[0] = static_cast<double>(part_com[k2].GetX()) - static_cast<double>(part_com[k1].GetX());
            r.t[1] = static_cast<double>(part_com[k2].GetY()) - static_cast<double>(part_com[k1].GetY());
            r.t[2] = static_cast<double>(part_com[k2].GetZ()) - static_cast<double>(part_com[k1].GetZ());
            low_idx.resize(part_leaves[k1].size());
            for (std::size_t i = 0; i < low_idx.size(); ++i) low_idx[i] = i;
            weld_sap_cross(
                part_leaves[k1], low_idx, part_leaves[k2], r, out_a, out_b,
                [&](std::uint32_t sub, const std::vector<WeldInterval>& in) {
                    for (const WeldInterval& w : in)
                        block.own_welds.push_back(BlockWeld{static_cast<std::uint16_t>(k1), static_cast<std::uint16_t>(k2), make_welded_edge(w, sub, layer2, 0)});
                },
                [&](std::uint32_t sub, const std::vector<WeldInterval>& in) {
                    for (const WeldInterval& w : in)
                        block.own_welds.push_back(BlockWeld{static_cast<std::uint16_t>(k2), static_cast<std::uint16_t>(k1), make_welded_edge(w, sub, layer1, 0)});
                });
        }
    }
    std::sort(block.own_welds.begin(), block.own_welds.end(), [](const BlockWeld& a, const BlockWeld& b) {
        if (a.part != b.part) return a.part < b.part;
        if (a.edge.sub != b.edge.sub) return a.edge.sub < b.edge.sub;
        for (int k = 0; k < 3; ++k) if (a.edge.start[k] != b.edge.start[k]) return a.edge.start[k] < b.edge.start[k];
        for (int k = 0; k < 3; ++k) if (a.edge.a[k] != b.edge.a[k]) return a.edge.a[k] < b.edge.a[k];
        for (int k = 0; k < 3; ++k) if (a.edge.b[k] != b.edge.b[k]) return a.edge.b[k] < b.edge.b[k];
        if (a.other_part != b.other_part) return a.other_part < b.other_part;
        if (a.edge.length != b.edge.length) return a.edge.length < b.edge.length;
        return a.edge.depth < b.edge.depth;
    });
}

// Incrementally updates welds for dirty static entity and static block bodies without rebuilding untouched bodies.
void update_welds(Table& t) {
    WeldTable& wt = t.welds;
    if (wt.dirty.empty() || !t.system) return;
    JAGE_PROFILE_ZONE("physics.weld", "physics");
    std::sort(wt.dirty.begin(), wt.dirty.end());
    wt.dirty.erase(std::unique(wt.dirty.begin(), wt.dirty.end()), wt.dirty.end());
    const auto is_dirty = [&](std::uint32_t index) { return std::binary_search(wt.dirty.begin(), wt.dirty.end(), index); };
    for (const std::uint32_t b : wt.dirty) {
        if (b >= wt.bodies.size()) continue;
        BodyWelds& bw = wt.bodies[b];
        wt.edge_count -= bw.edges.size();
        bw.edges.clear();
        wt.unwelded_hulls -= bw.unwelded_hulls;
        bw.unwelded_hulls = 0;
        for (const std::uint32_t peer : bw.peers) {
            if (peer >= wt.bodies.size() || is_dirty(peer)) continue;
            BodyWelds& pw = wt.bodies[peer];
            const std::size_t removed = std::erase_if(pw.edges, [&](const WeldedEdge& e) { return e.other == b; });
            wt.edge_count -= removed;
            std::erase(pw.peers, b);
        }
        bw.peers.clear();
    }
    const JPH::BodyLockInterface& locks = t.system->GetBodyLockInterfaceNoLock();
    std::vector<Polytope> mine_leaves, other_leaves;
    std::vector<WeldInterval> out_a, out_b;
    std::vector<std::size_t> mine_near;
    std::vector<std::uint32_t> touched;
    struct StaticOnly final : JPH::BroadPhaseLayerFilter { bool ShouldCollide(JPH::BroadPhaseLayer l) const override { return l == kStaticLayer; } };
    const StaticOnly statics;
    for (const std::uint32_t mine_idx : wt.dirty) {
        JPH::BodyID mine_id;
        if (!static_weld_body(t, mine_idx, mine_id)) continue;
        JPH::BodyLockRead lock(locks, mine_id);
        if (!lock.Succeeded()) continue;
        const JPH::Body& body = lock.GetBody();
        const JPH::RVec3 mine_com = body.GetCenterOfMassPosition();
        const JPH::Quat mine_rot = body.GetRotation();
        const JPH::ObjectLayer mine_layer = body.GetObjectLayer();
        const std::uint64_t user = body.GetUserData();
        const bool is_block = (user & kBlockTag) != 0;
        std::uint32_t chunk_lo = 0, chunk_hi = 0;
        if (is_block) {
            const auto chunk = static_cast<std::uint32_t>(user >> 8);
            const auto part_idx = static_cast<std::uint32_t>(user & 0xFFu);
            chunk_lo = t.block_base + chunk * t.block_stride;
            chunk_hi = chunk_lo + t.block_stride;
            const PreparedBlock::Impl& blk = *t.blocks[chunk];
            const BlockPart& part = blk.parts[part_idx];
            if (part.unwelded_hulls != 0) {
                if (wt.bodies.size() <= mine_idx) wt.bodies.resize(static_cast<std::size_t>(mine_idx) + 1);
                wt.bodies[mine_idx].unwelded_hulls = part.unwelded_hulls;
                wt.unwelded_hulls += part.unwelded_hulls;
            }
            const auto first = std::lower_bound(blk.own_welds.begin(), blk.own_welds.end(), part_idx,
                                                [](const BlockWeld& w, std::uint32_t p) { return w.part < p; });
            const auto last = std::upper_bound(first, blk.own_welds.end(), part_idx,
                                               [](std::uint32_t p, const BlockWeld& w) { return p < w.part; });
            if (first != last) {
                if (wt.bodies.size() <= mine_idx) wt.bodies.resize(static_cast<std::size_t>(mine_idx) + 1);
                BodyWelds& bw = wt.bodies[mine_idx];
                const auto count = static_cast<std::size_t>(last - first);
                bw.edges.reserve(bw.edges.size() + count);
                // own_welds is pre-sorted in welded_edge_less order (slot order matches body index order); only peers need dedup.
                std::vector<std::uint8_t> peer_seen(blk.parts.size(), 0);
                for (auto it = first; it != last; ++it) {
                    WeldedEdge e = it->edge;
                    const std::uint32_t other_body = blk.parts[it->other_part].id.GetIndex();
                    e.other = other_body;
                    bw.edges.push_back(e);
                    if (other_body != mine_idx && peer_seen[it->other_part] == 0) {
                        peer_seen[it->other_part] = 1;
                        bw.peers.push_back(other_body);
                    }
                }
                std::sort(bw.peers.begin(), bw.peers.end());
                wt.edge_count += count;
            }
        } else {
            std::uint32_t over = 0;
            extract_shape_leaves(*body.GetShape(), JPH::AABox::sBiggest(), true, &t, true, mine_leaves, over);
            if (over != 0) {
                if (wt.bodies.size() <= mine_idx) wt.bodies.resize(static_cast<std::size_t>(mine_idx) + 1);
                wt.bodies[mine_idx].unwelded_hulls = over;
                wt.unwelded_hulls += over;
            }
            weld_sap_same(mine_leaves, out_a, out_b, [&](std::uint32_t sub, const std::vector<WeldInterval>& in) {
                push_body_edges(wt, mine_idx, sub, mine_idx, mine_layer, in, touched);
            });
        }
        JPH::AABox bounds = body.GetWorldSpaceBounds();
        bounds.ExpandBy(JPH::Vec3::sReplicate(kWeldOn));
        JPH::AllHitCollisionCollector<JPH::CollideShapeBodyCollector> near;
        t.system->GetBroadPhaseQuery().CollideAABox(bounds, near, statics, {});
        std::vector<std::pair<std::uint32_t, JPH::BodyID>> neighbours;
        for (const JPH::BodyID& id : near.mHits) {
            const std::uint32_t index = id.GetIndex();
            if (index == mine_idx) continue;
            if (is_block && index >= chunk_lo && index < chunk_hi) continue;
            if (is_dirty(index) && index < mine_idx) continue;
            JPH::BodyID resolved;
            if (!static_weld_body(t, index, resolved) || resolved != id) continue;
            neighbours.emplace_back(index, resolved);
        }
        std::sort(neighbours.begin(), neighbours.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
        for (const auto& [other_idx, other_id] : neighbours) {
            JPH::BodyLockRead other_lock(locks, other_id);
            if (!other_lock.Succeeded()) continue;
            const JPH::Body& obody = other_lock.GetBody();
            JPH::AABox ob = obody.GetWorldSpaceBounds();
            ob.ExpandBy(JPH::Vec3::sReplicate(kWeldOn));
            const JPH::AABox overlap(JPH::Vec3::sMax(bounds.mMin, ob.mMin), JPH::Vec3::sMin(bounds.mMax, ob.mMax));
            if (!overlap.IsValid()) continue;
            const JPH::AABox mine_local = local_query_box(overlap, mine_com, mine_rot);
            mine_near.clear();
            if (is_block) {
                std::uint32_t dummy = 0;
                extract_shape_leaves(*body.GetShape(), mine_local, false, nullptr, false, mine_leaves, dummy);
                mine_near.resize(mine_leaves.size());
                for (std::size_t i = 0; i < mine_near.size(); ++i) mine_near[i] = i;
            } else {
                for (std::size_t i = 0; i < mine_leaves.size(); ++i)
                    if (box_touches(mine_leaves[i], mine_local)) mine_near.push_back(i);
            }
            if (mine_near.empty()) continue;
            const JPH::RVec3 other_com = obody.GetCenterOfMassPosition();
            const JPH::Quat other_rot = obody.GetRotation();
            const JPH::ObjectLayer other_layer = obody.GetObjectLayer();
            const bool other_block = (obody.GetUserData() & kBlockTag) != 0;
            const JPH::AABox other_local = local_query_box(overlap, other_com, other_rot);
            std::uint32_t dummy = 0;
            extract_shape_leaves(*obody.GetShape(), other_local, !other_block, &t, false, other_leaves, dummy);
            if (other_leaves.empty()) continue;
            if (mine_idx < other_idx) {
                const WeldPlacement r = weld_placement(mine_com, mine_rot, other_com, other_rot);
                weld_sap_cross(
                    mine_leaves, mine_near, other_leaves, r, out_a, out_b,
                    [&](std::uint32_t sub, const std::vector<WeldInterval>& in) { push_body_edges(wt, mine_idx, sub, other_idx, other_layer, in, touched); },
                    [&](std::uint32_t sub, const std::vector<WeldInterval>& in) { push_body_edges(wt, other_idx, sub, mine_idx, mine_layer, in, touched); });
            } else {
                const WeldPlacement r = weld_placement(other_com, other_rot, mine_com, mine_rot);
                std::vector<Polytope> mine_sub;
                mine_sub.reserve(mine_near.size());
                for (const std::size_t i : mine_near) mine_sub.push_back(mine_leaves[i]);
                std::vector<std::size_t> other_idx_all(other_leaves.size());
                for (std::size_t i = 0; i < other_idx_all.size(); ++i) other_idx_all[i] = i;
                weld_sap_cross(
                    other_leaves, other_idx_all, mine_sub, r, out_a, out_b,
                    [&](std::uint32_t sub, const std::vector<WeldInterval>& in) { push_body_edges(wt, other_idx, sub, mine_idx, mine_layer, in, touched); },
                    [&](std::uint32_t sub, const std::vector<WeldInterval>& in) { push_body_edges(wt, mine_idx, sub, other_idx, other_layer, in, touched); });
            }
        }
    }
    std::sort(touched.begin(), touched.end());
    touched.erase(std::unique(touched.begin(), touched.end()), touched.end());
    for (const std::uint32_t b : touched) {
        BodyWelds& bw = wt.bodies[b];
        std::sort(bw.edges.begin(), bw.edges.end(), welded_edge_less);
        std::sort(bw.peers.begin(), bw.peers.end());
        bw.peers.erase(std::unique(bw.peers.begin(), bw.peers.end()), bw.peers.end());
    }
    wt.dirty.clear();
    core::counter("welded-edges", "physics", static_cast<std::int64_t>(wt.edge_count));
}

namespace {

bool within_shift_rounding(const Vec3d& a, const Vec3d& b, const Quat& qa, const Quat& qb, Vec3 tpos, Vec3 seen) noexcept {
    const double scale = std::max({1.0, std::fabs(static_cast<double>(tpos.x)), std::fabs(static_cast<double>(tpos.y)), std::fabs(static_cast<double>(tpos.z)),
                                   std::fabs(static_cast<double>(seen.x)), std::fabs(static_cast<double>(seen.y)), std::fabs(static_cast<double>(seen.z))});
    const double tol = 4.0 * static_cast<double>(std::numeric_limits<float>::epsilon()) * scale;
    if (std::fabs(a.x - b.x) > tol || std::fabs(a.y - b.y) > tol || std::fabs(a.z - b.z) > tol) return false;
    const float dot = std::fabs(qa.x * qb.x + qa.y * qb.y + qa.z * qb.z + qa.w * qb.w);
    return dot >= 1.0f - 1e-5f;
}

// A Transform the game changed beside an untouched WorldPosition is a teleport too: the absolute pose follows it.
void take_local_edit(const OriginFrame& of, ecs::World& world, const Table& t, ecs::Entity e) {
    const auto* wp = world.get_read<scene::WorldPosition>(e);
    const auto* tr = world.get_read<scene::Transform>(e);
    const auto held = t.bodies.find(e.id());
    if (wp == nullptr || tr == nullptr || held == t.bodies.end() || !held->second.seen || ecs::parent_of(world, e).valid() || world.has<scene::AffineTransform>(e)) return;
    const BodyEntry& b = held->second;
    const Quat stands = from_jolt(wp_rotation_to_world(of, *wp));
    if (b.seen_origin_moves != t.origin_moves || std::memcmp(&wp->ecef, &b.world_position, sizeof(Vec3d)) != 0 || std::memcmp(&stands, &b.world_rotation, sizeof stands) != 0) return;
    const auto close = [](float v, float seen) { return std::fabs(static_cast<double>(v) - static_cast<double>(seen)) <= 2e-8 + 1.2e-7 * std::fabs(static_cast<double>(seen)); };
    const Vec3 p = tr->position;
    const Quat q = tr->rotation;
    if (close(p.x, b.seen_position.x) && close(p.y, b.seen_position.y) && close(p.z, b.seen_position.z) && close(q.x, b.seen_rotation.x) && close(q.y, b.seen_rotation.y) &&
        close(q.z, b.seen_rotation.z) && close(q.w, b.seen_rotation.w))
        return;
    if (!finite(to_jolt(p)) || !valid_rotation(q)) return;
    scene::WorldPosition& to = *world.get<scene::WorldPosition>(e);
    to.ecef = from_jolt_r(of.pos_to_world(p));
    to.rotation = wp_rotation_from_world(of, to.ecef, of.rot_to_world(q));
}

// No stamp tells when a CSG result changes: each Csg collider of a standing body is asked for the one its shape is of.
bool csg_stands(ecs::World& world, const Table& t, const ShapeRecipe& recipe) {
    for (const ShapeInput& in : recipe.inputs) {
        if (in.c.shape != ShapeKind::Csg) continue;
        ShapeInput now;
        now.collider = in.collider;
        now.c = in.c;
        read_source(world, t, now, false);
        if (now.importing || now.missing != nullptr || now.geometry.id != in.geometry.id) return false;
    }
    return true;
}

// The bodies to plan: the moving ones, those without a body yet and the standing ones something was written for. `gone`: those without a collider now.
std::map<std::uint64_t, Pending> due_bodies(ecs::World& world, Table& t, const OriginFrame& of, std::vector<std::uint64_t>& gone) {
    const Table::Place under{of.active, of.space, of.active ? of.origin.ecef : Vec3d{}, t.origin_moves};
    if (!(under == t.planned_under)) t.standing.touch_all();
    t.planned_under = under;
    if (t.standing.look(world, material_changes(), mesh_changes())) {
        for (const auto& [id, index] : t.slots) if (!t.standing.holds(id)) gone.push_back(id);
    } else {
        gone = t.standing.gone();
    }
    std::vector<std::uint64_t> changed;
    for (const std::uint64_t id : t.standing.csg())
        if (const auto b = t.bodies.find(id); b == t.bodies.end() || !csg_stands(world, t, *b->second.recipe)) changed.push_back(id);
    for (const std::uint64_t id : changed) t.standing.touch(id);
    std::map<std::uint64_t, Pending> pending;
    for (const std::uint64_t id : t.standing.due()) {
        Pending& p = pending.try_emplace(pending.end(), id)->second;
        p.body = ecs::Entity::from_id(id);
        t.standing.each_collider(id, [&](ecs::Entity e) { add_collider(world, t, p, e, false); });
    }
    return pending;
}

void sync_impl(ecs::World& world, Table& t, float dt) {
    JAGE_PROFILE_ZONE("physics.sync", "physics");
    const Changing changing(t);
    follow_origin(world, t);
    core::counter("collider-meshes", "physics", static_cast<std::int64_t>(bound_mesh_count()));
    read_settings(world, t);
    bool importing = false;
    const OriginFrame of(world);
    std::vector<std::uint64_t> gone;
    std::map<std::uint64_t, Pending> pending;
    t.moving.clear();
    if (t.plan_every_body) {
        t.standing.forget();
        pending = pending_bodies(world, t, false);
        for (const auto& [id, index] : t.slots) if (!pending.contains(id)) gone.push_back(id);
        t.leaf_of.clear();
    } else {
        pending = due_bodies(world, t, of, gone);
    }
    t.planned = static_cast<std::uint32_t>(pending.size());
    core::counter("planned-bodies", "physics", t.planned);
    const auto has_colliders = [&](std::uint64_t id) { return t.plan_every_body ? pending.contains(id) : t.standing.holds(id); };
    std::erase_if(t.shape_failures, [&](const auto& f) { return !has_colliders(f.first); });
    std::erase_if(t.full_reported, [&](std::uint64_t id) { return !has_colliders(id); });
    if (pending.empty() && t.slots.empty()) { t.set_importing_mesh(false); sync_joints(world, t); update_welds(t); return; }
    ensure_system(t);
    t.system->SetGravity(of.dir_to_world(t.settings.gravity));
    JPH::BodyInterface& bi = t.system->GetBodyInterfaceNoLock();
    const JPH::BodyLockInterface& locks = t.system->GetBodyLockInterfaceNoLock();

    for (const std::uint64_t id : gone) {
        if (const auto b = t.bodies.find(id); b != t.bodies.end()) remove_body(t, b);
        release_slot(t, id);
    }
    std::uint32_t added = 0;
    for (auto& [id, p] : pending) {
        // the index is reserved before the shape is tried: a CSG result that arrives in a following sync finds it waiting, whatever order the jobs finish in
        if (!reserve_slot(t, id)) { report_full(t, id); continue; }
        const MotionType motion = motion_of(world, p.body);
        const bool plane = world.has<Body2D>(p.body);
        RigidBody rb = world.has<RigidBody>(p.body) ? *world.get_read<RigidBody>(p.body) : RigidBody{MotionType::Static};
        if (motion == MotionType::Dynamic && of.active && !plane) take_local_edit(of, world, t, p.body);
        BodyPlan plan;
        constexpr const char* invalid = "invalid physics transform on the body, a parent or a collider";
        if (!plan_body(of, world, t, p, true, plan)) {
            ShapeFailure& f = t.shape_failures[id];
            if (f.error != invalid) {
                f = {0, invalid, 0};
                core::emit(core::Severity::Error, "physics", "entity " + std::to_string(p.body.index) + ": " + invalid);
            }
            if (const auto b = t.bodies.find(id); b != t.bodies.end()) remove_body(t, b);
            continue;
        }
        if (plan.importing) {
            importing = true;
            if (const auto b = t.bodies.find(id); b != t.bodies.end()) forget_leaves(t, b->second);
            continue;
        }
        if (plane) flatten(rb);
        const OriginFrame& on = frame_of(of, plane);
        JPH::RVec3 position = plan.position;
        JPH::Quat rotation = plan.rotation;
        const bool has_wp = plan.has_wp;
        auto found = t.bodies.find(id);
        if (found != t.bodies.end() && (found->second.motion != motion || planar(bi.GetObjectLayer(found->second.id)) != plane)) { remove_body(t, found); found = t.bodies.end(); }
        const bool rebuild = found == t.bodies.end() || found->second.shape_hash != plan.hash;
        // a shape that did not build is tried again only when its inputs change; one that waits that long for a CSG result says once which system has not run
        if (const auto failed = t.shape_failures.find(id); rebuild && found == t.bodies.end() && failed != t.shape_failures.end() && failed->second.hash == plan.hash && failed->second.error != invalid) {
            const std::vector<ShapeInput>& inputs = plan.recipe.inputs;
            const auto csg_in = std::find_if(inputs.begin(), inputs.end(), [](const ShapeInput& in) { return in.c.shape == ShapeKind::Csg; });
            const bool body_source = csg_in != inputs.end() && world.has<csg::CsgBody>(csg_in->collider);
            const bool waiting = csg_in != inputs.end() && (body_source ? csg::body_collider(world, csg_in->collider) == nullptr : csg::combine_status(world, csg_in->collider) == csg::CombineStatus::Pending);
            if (failed->second.error.empty() && waiting && ++failed->second.waits == kCsgWaitSyncs)
                core::emit(core::Severity::Warning, "physics", "entity " + std::to_string(p.body.index) + ": a Csg collider waits for its CSG result: " + (body_source ? "csg.bodies" : "csg.combines") + " has not evaluated it in " + std::to_string(kCsgWaitSyncs) + " syncs");
            continue;
        }
        if (rebuild) {
            std::string error;
            JPH::RefConst<JPH::Shape> shape = build_planned(plan, error, "entity " + std::to_string(p.body.index));
            if (shape == nullptr) {
                // no error: the shape waits for its source (a CSG result); an error is reported once until it changes or the shape builds
                ShapeFailure& f = t.shape_failures[id];
                if (!error.empty() && error != f.error) core::emit(core::Severity::Error, "physics", "entity " + std::to_string(p.body.index) + ": " + error);
                if (f.hash != plan.hash) f.waits = 0;
                f.hash = plan.hash;
                f.error = error;
                if (found != t.bodies.end()) remove_body(t, found);
                continue;
            }
            t.shape_failures.erase(id);
            ++t.shape_builds;
            auto recipe = std::make_shared<const ShapeRecipe>(std::move(plan.recipe));
            if (found == t.bodies.end()) {
                if (make_body(of, t, id, next_body_id(t, t.slots.find(id)->second), rb, position, rotation, std::move(recipe), plan.hash, std::move(shape)) == nullptr) { report_full(t, id); continue; }
                t.full_reported.erase(id);
                found = t.bodies.find(id);
                ++added;
            } else {
                BodyEntry& b = found->second;
                Surfaces surfaces = surfaces_of(*recipe);
                retire(t, b);
                // a leaf that left the shape wakes what slept on it, as a removed body does
                JPH::AABox bounds = bi.GetTransformedShape(b.id).GetWorldSpaceBounds();
                bi.SetShape(b.id, shape, true, JPH::EActivation::Activate);
                bounds.Encapsulate(bi.GetTransformedShape(b.id).GetWorldSpaceBounds());
                if (motion == MotionType::Static && !plane) ground_changed(t, bounds);
                bounds.ExpandBy(JPH::Vec3::sReplicate(0.05f));
                bi.ActivateBodiesInAABox(bounds, {}, {});
                bool leaves_changed = b.leaves.size() != surfaces.leaves.size();
                for (std::size_t li = 0; !leaves_changed && li < surfaces.leaves.size(); ++li)
                    leaves_changed = b.leaves[li].entity != surfaces.leaves[li].entity || b.leaves[li].trigger != surfaces.leaves[li].trigger;
                if (leaves_changed) t.rebuilt_bodies.insert(b.id.GetIndex());
                bi.SetObjectLayer(b.id, body_layer(*recipe));
                bi.SetUseManifoldReduction(b.id, surfaces.reduce_manifolds());
                bi.SetMotionQuality(b.id, jolt_quality(recipe->quality));
                if (motion == MotionType::Static) weld_dirty(t, b.id);
                {
                    JPH::BodyLockWrite lock(locks, b.id);
                    if (lock.Succeeded()) {
                        apply_mass(lock.GetBody(), *recipe);
                        lock.GetBody().SetIsSensor(surfaces.all_triggers);
                        lock.GetBody().SetCollideKinematicVsNonDynamic(surfaces.all_triggers);
                        lock.GetBody().SetEnhancedInternalEdgeRemoval(motion != MotionType::Dynamic && has_mesh_or_heightfield(*shape));
                    }
                }
                b.shape = std::move(shape);
                b.recipe = std::move(recipe);
                b.shape_hash = plan.hash;
                forget_leaves(t, b);
                b.leaves = std::move(surfaces.leaves);
                b.all_triggers = surfaces.all_triggers;
            }
        }
        BodyEntry& b = found->second;
        b.parented = plan.parented;
        // a pose or a velocity different from what physics wrote is a game's write: teleport or set it
        const scene::Transform* trc = world.get_read<scene::Transform>(p.body);
        Vec3 tpos = trc != nullptr ? trc->position : Vec3{};
        Quat trot = trc != nullptr ? trc->rotation : Quat{};
        Vec3d wpos = from_jolt_r(position);
        Quat wrot = from_jolt(rotation);
        const bool origin_shifted = !has_wp && b.seen && b.seen_origin_moves != t.origin_moves;
        const auto wide = [](Vec3 v) { return Vec3d{static_cast<double>(v.x), static_cast<double>(v.y), static_cast<double>(v.z)}; };
        bool moved = false;
        JPH::RVec3 stood = position;
        JPH::Quat faced = rotation;
        if (has_wp) {
            moved = std::memcmp(&wpos, &b.world_position, sizeof wpos) != 0 || std::memcmp(&wrot, &b.world_rotation, sizeof wrot) != 0;
        } else if (origin_shifted && plane && motion == MotionType::Dynamic) {
            moved = !within_shift_rounding(wide(tpos), wide(b.seen_position), trot, b.seen_rotation, tpos, b.seen_position);
        } else if (origin_shifted) {
            bi.GetPositionAndRotation(b.id, stood, faced);
            moved = !within_shift_rounding(wpos, from_jolt_r(stood), wrot, from_jolt(faced), tpos, b.seen_position);
            // a sheared shape holds the entity's rotation: its body turns with the frame alone and says nothing about the Transform's
            const bool sheared = b.recipe->static_sheared;
            if (!moved && sheared && faced != rotation) bi.SetPositionAndRotation(b.id, stood, rotation, JPH::EActivation::DontActivate);
            if (!moved && motion == MotionType::Static && !plane && !b.parented && trc != nullptr && !world.has<scene::AffineTransform>(p.body)) {
                // the body holds its place in doubles: its Transform is taken from it again, so the roundings of many shifts never add up
                scene::Transform& again = *world.get<scene::Transform>(p.body);
                again.position = tpos = of.pos_to_local(stood);
                wpos = from_jolt_r(of.pos_to_world(tpos));
                if (!sheared) {
                    again.rotation = trot = of.rot_to_local(faced);
                    wrot = from_jolt(of.rot_to_world(trot));
                }
            }
        } else if (motion == MotionType::Dynamic) {
            moved = std::memcmp(&tpos, &b.seen_position, sizeof tpos) != 0 || std::memcmp(&trot, &b.seen_rotation, sizeof trot) != 0;
        } else {
            moved = std::memcmp(&wpos, &b.world_position, sizeof wpos) != 0 || std::memcmp(&wrot, &b.world_rotation, sizeof wrot) != 0;
        }
        if (moved && b.seen && (motion != MotionType::Kinematic || dt <= 0)) {
            JPH::RVec3 from;
            JPH::Quat turned;
            bi.GetPositionAndRotation(b.id, from, turned);
            b.put = t.steps + 1;
            b.put_position = from_jolt_r(from);
            b.put_rotation = from_jolt(turned);
        }
        if (motion == MotionType::Kinematic && dt > 0 && b.seen) {
            // in the shift step an unmoved body is told to stay, or it would keep the step before's speed
            const bool stays = origin_shifted && !moved;
            bi.MoveKinematic(b.id, stays ? stood : position, stays ? faced : rotation, dt);
        } else if (moved && b.seen && motion != MotionType::Static) {
            bi.SetPositionAndRotation(b.id, position, rotation, JPH::EActivation::Activate);
        } else if (moved && b.seen) {
            // a moved static body wakes what slept on it where it stood and where it stands now
            JPH::AABox bounds = bi.GetTransformedShape(b.id).GetWorldSpaceBounds();
            bi.SetPositionAndRotation(b.id, position, rotation, JPH::EActivation::DontActivate);
            bounds.Encapsulate(bi.GetTransformedShape(b.id).GetWorldSpaceBounds());
            if (!plane) ground_changed(t, bounds);
            bounds.ExpandBy(JPH::Vec3::sReplicate(0.05f));
            bi.ActivateBodiesInAABox(bounds, {}, {});
            weld_dirty(t, b.id);
        }
        if (motion == MotionType::Dynamic) {
            if (b.seen && std::memcmp(&rb.linear_velocity, &b.written_linear, sizeof(Vec3)) != 0) bi.SetLinearVelocity(b.id, on.dir_to_world(rb.linear_velocity));
            if (b.seen && std::memcmp(&rb.angular_velocity, &b.written_angular, sizeof(Vec3)) != 0) bi.SetAngularVelocity(b.id, on.dir_to_world(rb.angular_velocity));
            JPH::BodyLockWrite lock(locks, b.id);
            if (lock.Succeeded()) {
                JPH::MotionProperties* mp = lock.GetBody().GetMotionProperties();
                mp->SetLinearDamping(rb.linear_damping);
                mp->SetAngularDamping(rb.angular_damping);
                mp->SetGravityFactor(plane && of.turned() ? 0.0f : rb.gravity_scale);
                if (lock.GetBody().GetAllowSleeping() != rb.allow_sleep) lock.GetBody().SetAllowSleeping(rb.allow_sleep);
            }
            b.written_linear = rb.linear_velocity;
            b.written_angular = rb.angular_velocity;
        }
        b.seen_position = tpos;
        b.seen_rotation = trot;
        b.world_position = wpos;
        b.world_rotation = wrot;
        b.seen_origin_moves = t.origin_moves;
        b.seen = true;
        for (const Leaf& l : b.leaves) t.leaf_of[l.entity] = &l;
        if (motion != MotionType::Static) { t.moving.emplace_back(id, &b); continue; }
        const auto of_shape = [&b](ShapeKind a, ShapeKind c) { return std::ranges::any_of(b.recipe->inputs, [&](const ShapeInput& in) { return in.c.shape == a || in.c.shape == c; }); };
        t.standing.settle(id, of_shape(ShapeKind::Mesh, ShapeKind::Convex), of_shape(ShapeKind::Csg, ShapeKind::Csg));
    }
    t.set_importing_mesh(importing);
    sync_joints(world, t);
    if (added > kOptimizeFrom) t.system->OptimizeBroadPhase();
    update_welds(t);
}

void apply_forces(Table& t, float dt) {
    std::vector<QueuedForce> forces;
    {
        const std::lock_guard<std::mutex> lock(t.forces_mutex);
        forces.swap(t.forces);
        t.motor_pushes.store(0, std::memory_order_relaxed);
    }
    if (forces.empty() || !t.system) return;
    // a total order on the content: the sums are the same whatever order jobs queued them in
    std::sort(forces.begin(), forces.end(), [](const QueuedForce& a, const QueuedForce& b) {
        if (a.entity != b.entity) return a.entity < b.entity;
        if (a.kind != b.kind) return a.kind < b.kind;
        if (a.mode != b.mode) return a.mode < b.mode;
        if (const int c = std::memcmp(&a.value, &b.value, sizeof(Vec3)); c != 0) return c < 0;
        return std::memcmp(&a.point, &b.point, sizeof(Vec3d)) < 0;
    });
    const JPH::BodyLockInterface& locks = t.system->GetBodyLockInterfaceNoLock();
    JPH::BodyInterface& bi = t.system->GetBodyInterfaceNoLock();
    for (const QueuedForce& f : forces) {
        const auto it = t.bodies.find(f.entity);
        if (it == t.bodies.end() || it->second.motion != MotionType::Dynamic) continue;
        const JPH::BodyID id = it->second.id;
        JPH::Vec3 v = to_jolt(f.value);
        bool impulse = f.mode == ForceMode::Impulse || f.mode == ForceMode::VelocityChange;
        {
            JPH::BodyLockRead lock(locks, id);
            if (!lock.Succeeded()) continue;
            const JPH::Body& body = lock.GetBody();
            const JPH::MotionProperties* mp = body.GetMotionProperties();
            if (f.kind != 2 && (f.mode == ForceMode::Acceleration || f.mode == ForceMode::VelocityChange)) {
                const float inv = mp->GetInverseMass();
                v = inv > 0 ? v / inv : JPH::Vec3::sZero();
            } else if (f.kind == 2 && (f.mode == ForceMode::Acceleration || f.mode == ForceMode::VelocityChange)) {
                const JPH::Quat axes = body.GetRotation() * mp->GetInertiaRotation();
                const JPH::Vec3 inv = mp->GetInverseInertiaDiagonal();
                JPH::Vec3 local = axes.Conjugated() * v;
                local = JPH::Vec3(inv.GetX() > 0 ? local.GetX() / inv.GetX() : 0, inv.GetY() > 0 ? local.GetY() / inv.GetY() : 0, inv.GetZ() > 0 ? local.GetZ() / inv.GetZ() : 0);
                v = axes * local;
            }
        }
        (void)dt;
        if (f.kind == 0) { if (impulse) bi.AddImpulse(id, v); else bi.AddForce(id, v); }
        else if (f.kind == 1) { if (impulse) bi.AddImpulse(id, v, to_jolt_r(f.point)); else bi.AddForce(id, v, to_jolt_r(f.point)); }
        else { if (impulse) bi.AddAngularImpulse(id, v); else bi.AddTorque(id, v); }
    }
}

// Jolt pulls along the world's one gravity; where the scene's axes are turned from the world's, a planar body gets the scene's as a force.
void pull_planar(ecs::World& world, Table& t) {
    if (!OriginFrame(world).turned()) return;
    const JPH::BodyLockInterface& locks = t.system->GetBodyLockInterfaceNoLock();
    for (const auto& [id, moving] : t.moving) {
        const BodyEntry& b = *moving;
        if (b.motion != MotionType::Dynamic || !b.recipe->plane_2d) continue;
        const RigidBody* rb = world.get_read<RigidBody>(ecs::Entity::from_id(id));
        const JPH::BodyLockWrite lock(locks, b.id);
        if (rb == nullptr || !lock.Succeeded() || !lock.GetBody().IsActive()) continue;
        JPH::Body& body = lock.GetBody();
        const float inverse = body.GetMotionProperties()->GetInverseMass();
        if (inverse > 0) body.AddForce(to_jolt(t.settings.gravity) * (rb->gravity_scale / inverse));
    }
}

}  // namespace

std::uint64_t collider_of(const Table& t, JPH::BodyID body, JPH::SubShapeID sub) {
    const auto b = t.by_index.find(body.GetIndex());
    if (b == t.by_index.end()) return 0;
    const auto e = t.bodies.find(b->second);
    if (e == t.bodies.end() || e->second.shape == nullptr) return 0;
    return e->second.shape->GetSubShapeUserData(sub);
}

// both bodies still in the world and neither simulating: a static body counts as asleep
bool asleep(Table& t, JPH::BodyID a, JPH::BodyID b) {
    const JPH::BodyInterface& bi = t.system->GetBodyInterfaceNoLock();
    return bi.IsAdded(a) && bi.IsAdded(b) && !bi.IsActive(a) && !bi.IsActive(b);
}

namespace {

void process_contacts(Table& t, std::uint64_t step, std::size_t first_event) {
    JAGE_PROFILE_ZONE("physics.events", "physics");
    std::vector<RawContact> records;
    {
        const std::lock_guard<std::mutex> lock(t.contacts_mutex);
        records.swap(t.contacts);
    }
    // Stable sort keeps the first collision step's record first when a rebuilt body forwards persisted contacts over multiple sub-steps.
    std::stable_sort(records.begin(), records.end(), [](const RawContact& a, const RawContact& b) {
        if (a.added != b.added) return a.added;  // additions first: a contact moving between triangles stays one contact
        const auto ka = std::minmax(a.key1, a.key2), kb = std::minmax(b.key1, b.key2);
        return ka < kb;
    });
    std::vector<ContactEventWorld> out;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> replaced_pairs;
    for (const RawContact& r : records) {
        const auto key = std::minmax(r.key1, r.key2);
        if (r.added) {
            const std::uint64_t c1 = collider_of(t, r.body1, r.sub1), c2 = collider_of(t, r.body2, r.sub2);
            if (c1 == 0 || c2 == 0) continue;
            const auto l1 = t.leaf_of.find(c1), l2 = t.leaf_of.find(c2);
            const bool t1 = l1 != t.leaf_of.end() && l1->second->trigger, t2 = l2 != t.leaf_of.end() && l2->second->trigger;
            const std::uint64_t ca = std::min(c1, c2), cb = std::max(c1, c2);
            const bool trig = r.sensor || t1 || t2;
            auto enter = [&](PairCount& opened) {
                opened.trigger = trig;
                opened.trigger_entity = t1 ? c1 : t2 ? c2 : ca;
                ContactEventWorld e;
                if (opened.trigger) {
                    e.kind = ContactEvent::Kind::TriggerEnter;
                    e.a = ecs::Entity::from_id(opened.trigger_entity);
                    e.b = ecs::Entity::from_id(opened.trigger_entity == c1 ? c2 : c1);
                } else {
                    e.kind = ContactEvent::Kind::CollisionEnter;
                    e.a = ecs::Entity::from_id(ca);
                    e.b = ecs::Entity::from_id(cb);
                    e.point = r.point;
                    e.normal = c1 != ca ? Vec3{-r.normal.x, -r.normal.y, -r.normal.z} : r.normal;
                    e.speed = r.speed;
                }
                out.push_back(e);
            };
            // a trigger flag flip ends the whole collider pair in its old kind and opens it in the new one, all its sub-pairs with it
            const auto live = t.pairs.find({ca, cb});
            if (live != t.pairs.end() && live->second.trigger != trig) {
                out.push_back(exit_event(live->first, live->second));
                enter(live->second);
                for (auto& entry : t.sub_pairs)
                    if (entry.second.collider_a == ca && entry.second.collider_b == cb) entry.second.trigger = trig;
            }
            // a contact Jolt dropped when its bodies slept and found again on waking is the same contact
            const auto known = t.sub_pairs.find(key);
            if (known != t.sub_pairs.end()) {
                if (known->second.collider_a == ca && known->second.collider_b == cb) {
                    known->second.dormant = 0;
                    continue;
                }
                replaced_pairs.emplace_back(known->second.collider_a, known->second.collider_b);
                t.sub_pairs.erase(known);
            }
            SubPair sp;
            sp.collider_a = ca;
            sp.collider_b = cb;
            sp.trigger = trig;
            t.sub_pairs[key] = sp;
            PairCount& pc = t.pairs[{ca, cb}];
            if (pc.count++ == 0) enter(pc);
        } else {
            const auto it = t.sub_pairs.find(key);
            if (it == t.sub_pairs.end()) continue;
            // Jolt removes the contacts of a body falling asleep; a sleeping pile still touches, so the pair stays
            if (asleep(t, r.body1, r.body2)) { it->second.dormant = 1; continue; }
            const auto pit = t.pairs.find({it->second.collider_a, it->second.collider_b});
            t.sub_pairs.erase(it);
            if (pit == t.pairs.end()) continue;
            if (--pit->second.count == 0) {
                out.push_back(exit_event(pit->first, pit->second));
                t.pairs.erase(pit);
            }
        }
    }
    for (const auto& rp : replaced_pairs) {
        const auto pit = t.pairs.find(rp);
        if (pit != t.pairs.end() && --pit->second.count == 0) {
            out.push_back(exit_event(pit->first, pit->second));
            t.pairs.erase(pit);
        }
    }
    t.rebuilt_bodies.clear();
    // a dormant contact whose body woke and did not find it again within two steps has ended
    for (auto it = t.sub_pairs.begin(); it != t.sub_pairs.end();) {
        SubPair& sp = it->second;
        if (sp.dormant == 0) { ++it; continue; }
        const JPH::BodyID b1(static_cast<std::uint32_t>(it->first.first >> 32)), b2(static_cast<std::uint32_t>(it->first.second >> 32));
        if (asleep(t, b1, b2)) { sp.dormant = 1; ++it; continue; }
        if (++sp.dormant < 3) { ++it; continue; }
        const auto pit = t.pairs.find({sp.collider_a, sp.collider_b});
        it = t.sub_pairs.erase(it);
        if (pit != t.pairs.end() && --pit->second.count == 0) {
            out.push_back(exit_event(pit->first, pit->second));
            t.pairs.erase(pit);
        }
    }
    std::stable_sort(out.begin(), out.end(), [](const ContactEventWorld& a, const ContactEventWorld& b) {
        if (a.kind != b.kind) return a.kind < b.kind;
        if (a.a.id() != b.a.id()) return a.a.id() < b.a.id();
        return a.b.id() < b.b.id();
    });
    t.events.insert(t.events.end(), out.begin(), out.end());
    if (!t.log.ring.empty()) log_contacts(t, std::span<const ContactEventWorld>(t.events).subspan(std::min(first_event, t.events.size())), records, step);
}

void write_back(ecs::World& world, Table& t) {
    JAGE_PROFILE_ZONE("physics.write", "physics");
    const OriginFrame of(world);
    const JPH::BodyLockInterface& locks = t.system->GetBodyLockInterfaceNoLock();
    for (const auto& [id, moving] : t.moving) {
        BodyEntry& b = *moving;
        if (b.motion != MotionType::Dynamic) continue;
        const ecs::Entity e = ecs::Entity::from_id(id);
        JPH::BodyLockRead lock(locks, b.id);
        if (!lock.Succeeded()) continue;
        const JPH::Body& body = lock.GetBody();
        RigidBody* rb = world.get<RigidBody>(e);
        scene::Transform* tr = world.get<scene::Transform>(e);
        if (rb == nullptr) continue;
        const bool plane = b.recipe->plane_2d;
        const OriginFrame& on = frame_of(of, plane);
        const JPH::RVec3 position = body.GetPosition();
        const JPH::Quat rotation = body.GetRotation();
        b.written_linear = on.dir_to_local(body.GetLinearVelocity());
        b.written_angular = on.dir_to_local(body.GetAngularVelocity());
        rb->linear_velocity = b.written_linear;
        rb->angular_velocity = b.written_angular;
        rb->sleeping = !body.IsActive();
        const float depth = tr != nullptr ? tr->position.z : 0;
        b.world_position = from_jolt_r(position);
        b.world_rotation = from_jolt(rotation);
        b.seen_origin_moves = t.origin_moves;
        if (!b.parented) {
            if (scene::WorldPosition* wp = plane ? nullptr : world.get<scene::WorldPosition>(e)) {
                wp->ecef = b.world_position;
                wp->rotation = wp_rotation_from_world(of, wp->ecef, rotation);
                b.world_rotation = from_jolt(wp_rotation_to_world(of, *wp));  // as the next sync reads it back, so a body at rest is no moved one
            }
            if (tr != nullptr) {
                tr->position = on.pos_to_local(position);
                tr->rotation = on.rot_to_local(rotation);
                b.seen_position = tr->position;
                b.seen_rotation = tr->rotation;
            }
        } else if (tr != nullptr) {
            const ecs::Entity parent = ecs::parent_of(world, e);
            const JPH::Vec3 lpos = to_jolt(on.pos_to_local(position));
            const JPH::Quat lrot = to_jolt(on.rot_to_local(rotation)).Normalized();
            const JPH::Mat44 local = to_mat44(scene::world_matrix(world, parent)).Inversed() * JPH::Mat44::sRotationTranslation(lrot, lpos);
            JPH::Vec3 p, s;
            JPH::Quat q;
            decompose(local, p, q, s);
            tr->position = from_jolt(p);
            tr->rotation = from_jolt(q);
            b.seen_position = tr->position;
            b.seen_rotation = tr->rotation;
        }
        if (!plane || tr == nullptr) continue;
        // the depth is the game's, and a WorldPosition follows what the plane gave
        tr->position.z = b.seen_position.z = depth;
        scene::WorldPosition* wp = of.names_world() && !b.parented ? world.get<scene::WorldPosition>(e) : nullptr;
        if (wp == nullptr) continue;
        wp->ecef = from_jolt_r(of.pos_to_world(tr->position));
        wp->rotation = wp_rotation_from_world(of, wp->ecef, of.rot_to_world(tr->rotation));
    }
}

void record_history(Table& t, std::uint64_t key, float dt) {
    const std::uint32_t capacity = t.settings.history_steps != 0 ? t.settings.history_steps : std::max<std::uint32_t>(1, static_cast<std::uint32_t>(1.0f / dt + 0.5f));
    t.history_capacity = capacity;
    while (!t.history.empty() && t.history.back().key >= key) t.history.pop_back();
    HistoryRecord rec;
    rec.key = key;
    const JPH::BodyLockInterface& locks = t.system->GetBodyLockInterfaceNoLock();
    for (const auto& [id, moving] : t.moving) {
        const BodyEntry& b = *moving;
        JPH::BodyLockRead lock(locks, b.id);
        if (!lock.Succeeded()) continue;
        const JPH::Body& body = lock.GetBody();
        rec.bodies.push_back(HistoryBody{id, body.GetCenterOfMassPosition(), body.GetRotation(), body.GetShape(), body.GetObjectLayer(), b.motion, b.all_triggers});
    }
    t.history.push_back(std::move(rec));
    while (t.history.size() > capacity) t.history.erase(t.history.begin());
    std::erase_if(t.retired, [](const auto& r) { return r.second.shape->GetRefCount() == 1; });
}

void step_impl(ecs::World& world, float dt, std::uint64_t key) {
    JAGE_PROFILE_ZONE("physics.step", "physics");
    Table& t = table(world);
    const Changing changing(t);
    const std::size_t first_event = t.events.size();
    sync_impl(world, t, dt);
    if (!t.system || t.importing_mesh) return;
    power_joints(t, true);
    const auto motors = start_motors(world, t);
    apply_forces(t, dt);
    pull_planar(world, t);
    const std::uint32_t collision_steps = t.settings.collision_steps != 0 ? t.settings.collision_steps : std::max<std::uint32_t>(1, jage::core::saturate_cast<std::uint32_t>(std::ceil(dt * 60.0f - 1e-3f)));
    {
        JAGE_PROFILE_ZONE("physics.simulate", "physics");
        // a small world steps inline: waking the workers for Jolt's jobs costs more than its few bodies (manual 35, "Threads")
        const std::uint32_t from = t.settings.parallel_bodies != 0 ? t.settings.parallel_bodies : kParallelBodies;
        const bool parallel = t.system->GetNumActiveBodies(JPH::EBodyType::RigidBody) >= from;
        t.listener->substep = dt / static_cast<float>(collision_steps);
        t.listener->frame = OriginFrame(world);
        t.landed.clear();
        const JPH::EPhysicsUpdateError err = t.system->Update(dt, static_cast<int>(collision_steps), t.temp.get(), parallel ? t.jobs.get() : t.inline_jobs.get());
        if (parallel) ++t.job_steps;
        if (err != JPH::EPhysicsUpdateError::None) core::emit(core::Severity::Warning, "physics", "the step ran out of room: increase the body pair or contact limits");
    }
    stop_motors(t, motors);
    power_joints(t, false);
    process_contacts(t, key != 0 ? key : t.steps + 1, first_event);
    break_joints(world, t, dt / static_cast<float>(collision_steps));
    write_back(world, t);
    ++t.steps;
    record_history(t, key != 0 ? key : t.steps, dt);
}

}  // namespace

void ensure_system(Table& t) {
    if (t.system) return;
    ensure_jolt();
    t.jobs = std::make_unique<Jobs>(true);
    t.inline_jobs = std::make_unique<Jobs>(false);
    t.temp = std::make_unique<JPH::TempAllocatorImplWithMallocFallback>(4u * 1024u * 1024u);
    t.system = std::make_unique<JPH::PhysicsSystem>();
    t.system->Init(kMaxBodies, 0, kMaxBodyPairs, kMaxContacts, t.layers, t.layers, t.layers);
    t.listener = std::make_unique<Listener>(t);
    t.system->SetContactListener(t.listener.get());
}

void simulation_step(ecs::World& world, float dt, std::uint64_t key) { step_impl(world, dt, key); }
void follow_world_origin(ecs::World& world) { if (Table* t = find_table(world)) follow_origin(world, *t); }

Table& table(ecs::World& w JAGE_LIFETIMEBOUND) {
    Tables& all = tables();
    {
        const std::shared_lock<std::shared_mutex> read(all.mutex);
        const auto it = all.map.find(&w);
        if (it != all.map.end()) return *it->second;
    }
    const std::lock_guard<std::shared_mutex> lock(all.mutex);
    std::unique_ptr<Table>& t = all.map[&w];
    if (!t) t = std::make_unique<Table>();
    return *t;
}

std::vector<ecs::World*> table_worlds() {
    Tables& all = tables();
    const std::shared_lock<std::shared_mutex> read(all.mutex);
    std::vector<ecs::World*> out;
    out.reserve(all.map.size());
    for (const auto& [world, t] : all.map) if (!t->of_bake) out.push_back(const_cast<ecs::World*>(world));
    std::sort(out.begin(), out.end(), std::less<>());
    return out;
}

// queries of many jobs look their world's table up once per thread, not under the shared lock each time
Table* find_table(ecs::World& w JAGE_LIFETIMEBOUND) {
    thread_local const ecs::World* cached_world = nullptr;
    thread_local Table* cached = nullptr;
    thread_local std::uint64_t cached_epoch = 0;
    Tables& all = tables();
    const std::uint64_t epoch = all.epoch.load(std::memory_order_acquire);
    if (cached_world == &w && cached_epoch == epoch && cached != nullptr) return cached;
    const std::shared_lock<std::shared_mutex> lock(all.mutex);
    const auto it = all.map.find(&w);
    if (it == all.map.end()) return nullptr;
    cached_world = &w;
    cached = it->second.get();
    cached_epoch = epoch;
    return cached;
}

std::uint32_t body_id_of(ecs::World& world, ecs::Entity entity) {
    const Table* t = find_table(world);
    if (t == nullptr) return JPH::BodyID::cInvalidBodyID;
    const auto it = t->bodies.find(entity.id());
    return it == t->bodies.end() ? JPH::BodyID::cInvalidBodyID : it->second.id.GetIndexAndSequenceNumber();
}

bool save_body_shape_with_children(ecs::World& world, ecs::Entity entity, std::vector<std::uint8_t>& out) {
    out.clear();
    const Table* t = find_table(world);
    if (t == nullptr) return false;
    const auto it = t->bodies.find(entity.id());
    if (it == t->bodies.end() || it->second.shape == nullptr) return false;
    class VecOut final : public JPH::StreamOut {
    public:
        explicit VecOut(std::vector<std::uint8_t>& b) : b_(b) {}
        void WriteBytes(const void* data, std::size_t n) override {
            const auto* p = static_cast<const std::uint8_t*>(data);
            b_.insert(b_.end(), p, p + n);
        }
        bool IsFailed() const override { return false; }
    private:
        std::vector<std::uint8_t>& b_;
    };
    VecOut stream(out);
    JPH::Shape::ShapeToIDMap shapes;
    JPH::Shape::MaterialToIDMap materials;
    it->second.shape->SaveWithChildren(stream, shapes, materials);
    return !out.empty();
}

void limit_body_ids(ecs::World& world, std::uint32_t limit) { table(world).slot_limit = limit; }

void plan_every_body(ecs::World& world, bool every) { table(world).plan_every_body = every; }

std::uint32_t planned_bodies(ecs::World& world) {
    const Table* t = find_table(world);
    return t != nullptr ? t->planned : 0;
}

void trace_static_contacts(ecs::World& world, std::vector<ContactSeen>* out) { table(world).seen = out; }

std::size_t weld_bodies_capacity(ecs::World& world) {
    const Table* t = find_table(world);
    return t != nullptr ? t->welds.bodies.capacity() : 0;
}

std::vector<WeldedEdge> welded_edges_of_block(ecs::World& world, std::uint32_t chunk, std::uint32_t part) {
    const Table* t = find_table(world);
    if (t == nullptr || chunk >= t->blocks.size() || !t->blocks[chunk] || part >= t->blocks[chunk]->parts.size()) return {};
    const BodyWelds* bw = t->welds.of(t->blocks[chunk]->parts[part].id.GetIndex());
    return bw != nullptr ? bw->edges : std::vector<WeldedEdge>{};
}

}  // namespace jage::physics::detail

namespace jage::physics {

using namespace detail;

bool script_may_query(ecs::World& world) {
    const Table* t = find_table(world);
    if (t == nullptr || t->changing.load(std::memory_order_acquire) == 0) return true;
    core::emit(core::Severity::Error, "physics", "a script query ran while the world's physics synced or stepped, or its static blocks or bodies changed; it queried nothing (manual 35, \"Script queries\")");
    return false;
}

void set_shape_data(ecs::World& world, ecs::Entity entity, ShapeData data) {
    Table& t = table(world);
    t.data[entity.id()] = geometry_of(std::move(data));
    t.standing.touch_collider(entity);
}

void clear_shape_data(ecs::World& world, ecs::Entity entity) {
    Table& t = table(world);
    t.data.erase(entity.id());
    t.standing.touch_collider(entity);
}

void sync(ecs::World& world) { sync_impl(world, table(world), 0); }

void pose_bodies(ecs::World& world, std::span<const ecs::Entity> entities) {
    Table* t = find_table(world);
    if (t == nullptr || t->system == nullptr) return;
    const Changing changing(*t);
    const OriginFrame of(world);
    JPH::BodyInterface& bi = t->system->GetBodyInterfaceNoLock();
    for (const ecs::Entity e : entities) {
        const ecs::Entity body = body_of(world, e);
        const auto it = body.valid() ? t->bodies.find(body.id()) : t->bodies.end();
        if (it == t->bodies.end() || !it->second.seen) continue;
        t->standing.touch(it->first);
        JPH::RVec3 position;
        JPH::Vec3 scale;
        JPH::Quat rotation;
        bool parented = false, has_wp = false, affine_chain = false;
        if (!checked_pose(of, world, body, position, rotation, scale, parented, has_wp, affine_chain)) continue;
        if (it->second.motion == MotionType::Static) ground_changed(*t, it->second.id);
        bi.SetPositionAndRotation(it->second.id, position, rotation, JPH::EActivation::DontActivate);
        if (it->second.motion == MotionType::Static) { weld_dirty(*t, it->second.id); ground_changed(*t, it->second.id); }
        if (it->second.motion != MotionType::Dynamic) {
            it->second.world_position = from_jolt_r(position);
            it->second.world_rotation = from_jolt(rotation);
        }
    }
    update_welds(*t);
}

void step(ecs::World& world, float dt) { step_impl(world, dt, 0); }

void mark_bake_world(ecs::World& world, bool quiet_csg) {
    Tables& all = tables();
    const std::lock_guard<std::shared_mutex> lock(all.mutex);
    std::unique_ptr<Table>& t = all.map[&world];
    if (!t) t = std::make_unique<Table>();
    t->of_bake = true;
    t->quiet_csg = quiet_csg;
}

void release(ecs::World& world) {
    Tables& all = tables();
    {
        // every World's destructor asks: a world that never had physics takes no exclusive lock
        const std::shared_lock<std::shared_mutex> read(all.mutex);
        if (!all.map.contains(&world)) return;
    }
    std::unique_ptr<Table> gone;
    {
        const std::lock_guard<std::shared_mutex> lock(all.mutex);
        const auto it = all.map.find(&world);
        if (it == all.map.end()) return;
        gone = std::move(it->second);
        all.map.erase(it);
        all.epoch.fetch_add(1, std::memory_order_acq_rel);
    }
}

namespace {
// The frame `body` stands in, by its component: the force may come before the sync that makes the body.
const OriginFrame& frame_for(const OriginFrame& of, ecs::World& world, ecs::Entity body) { return frame_of(of, world.alive(body) && world.has<Body2D>(body)); }
void queue(ecs::World& world, QueuedForce f) {
    Table& t = table(world);
    const std::lock_guard<std::mutex> lock(t.forces_mutex);
    t.forces.push_back(f);
}
}  // namespace

void add_force(ecs::World& world, ecs::Entity body, Vec3 force, ForceMode mode) {
    const OriginFrame of(world);
    queue(world, QueuedForce{body.id(), 0, mode, from_jolt(frame_for(of, world, body).dir_to_world(force)), {}});
}
void add_force_at(ecs::World& world, ecs::Entity body, Vec3 force, Vec3 point, ForceMode mode) {
    const OriginFrame of(world);
    const OriginFrame& on = frame_for(of, world, body);
    queue(world, QueuedForce{body.id(), 1, mode, from_jolt(on.dir_to_world(force)), from_jolt_r(on.pos_to_world(point))});
}
void add_force_at_world(ecs::World& world, ecs::Entity body, Vec3 force, Vec3d point, ForceMode mode) {
    const OriginFrame of(world);
    const bool turned = of.active && &frame_for(of, world, body) != &of;
    queue(world, QueuedForce{body.id(), 1, mode, turned ? of.dir_to_local(force) : force, turned ? from_jolt_r(OriginFrame().pos_to_world(of.pos_to_local(point))) : point});
}
void add_torque(ecs::World& world, ecs::Entity body, Vec3 torque, ForceMode mode) {
    const OriginFrame of(world);
    queue(world, QueuedForce{body.id(), 2, mode, from_jolt(frame_for(of, world, body).dir_to_world(torque)), {}});
}

BodyStateWorld body_state_world(ecs::World& world, ecs::Entity body) {
    BodyStateWorld s;
    Table* t = find_table(world);
    if (t == nullptr || !t->system) return s;
    const auto it = t->bodies.find(body.id());
    if (it == t->bodies.end()) return s;
    JPH::BodyLockRead lock(t->system->GetBodyLockInterfaceNoLock(), it->second.id);
    if (!lock.Succeeded()) return s;
    const JPH::Body& b = lock.GetBody();
    s.exists = true;
    s.motion = it->second.motion;
    s.position = from_jolt_r(b.GetPosition());
    s.rotation = from_jolt(b.GetRotation());
    s.center_of_mass = from_jolt_r(b.GetCenterOfMassPosition());
    s.linear_velocity = from_jolt(b.GetLinearVelocity());
    s.angular_velocity = from_jolt(b.GetAngularVelocity());
    s.sleeping = !b.IsActive();
    if (b.IsDynamic()) {
        const JPH::MotionProperties* mp = b.GetMotionProperties();
        s.mass = mp->GetInverseMass() > 0 ? 1.0f / mp->GetInverseMass() : 0.0f;
        const JPH::Vec3 inv = mp->GetInverseInertiaDiagonal();
        s.inertia = {inv.GetX() > 0 ? 1 / inv.GetX() : 0, inv.GetY() > 0 ? 1 / inv.GetY() : 0, inv.GetZ() > 0 ? 1 / inv.GetZ() : 0};
    }
    const OriginFrame of(world);
    if (!it->second.recipe->plane_2d || !of.active) return s;
    s.position = of.place_to_world(s.position);
    s.rotation = from_jolt(of.rot_to_world(s.rotation));
    s.center_of_mass = of.place_to_world(s.center_of_mass);
    s.linear_velocity = from_jolt(of.dir_to_world(s.linear_velocity));
    s.angular_velocity = from_jolt(of.dir_to_world(s.angular_velocity));
    return s;
}

bool detail::put_elsewhere_world(ecs::World& world, ecs::Entity body, Vec3 local, Vec3d& at) {
    const Table* t = find_table(world);
    const auto it = t != nullptr ? t->bodies.find(body.id()) : decltype(t->bodies.find(0)){};
    if (t == nullptr || it == t->bodies.end() || it->second.put == 0 || it->second.put < t->steps) return false;
    at = from_jolt_r(to_jolt_r(it->second.put_position) + to_jolt(it->second.put_rotation) * to_jolt(local));
    if (it->second.recipe->plane_2d) at = OriginFrame(world).place_to_world(at);
    return true;
}

bool detail::put_elsewhere(ecs::World& world, ecs::Entity body, Vec3 local, Vec3& at) {
    Vec3d there{};
    if (!put_elsewhere_world(world, body, local, there)) return false;
    at = OriginFrame(world).pos_to_local(there);
    return true;
}

BodyState body_state(ecs::World& world, ecs::Entity body) {
    const BodyStateWorld sw = body_state_world(world, body);
    BodyState s;
    if (!sw.exists) return s;
    const OriginFrame of(world);
    s.exists = true;
    s.motion = sw.motion;
    s.mass = sw.mass;
    s.center_of_mass = of.pos_to_local(sw.center_of_mass);
    s.position = of.pos_to_local(sw.position);
    s.rotation = of.rot_to_local(to_jolt(sw.rotation));
    s.linear_velocity = of.dir_to_local(sw.linear_velocity);
    s.angular_velocity = of.dir_to_local(sw.angular_velocity);
    s.inertia = sw.inertia;
    s.sleeping = sw.sleeping;
    return s;
}

Vec3 velocity_at_world(ecs::World& world, ecs::Entity body, Vec3d point) {
    Table* t = find_table(world);
    if (t == nullptr || !t->system) return {};
    const auto it = t->bodies.find(body.id());
    if (it == t->bodies.end()) return {};
    JPH::BodyLockRead lock(t->system->GetBodyLockInterfaceNoLock(), it->second.id);
    if (!lock.Succeeded()) return {};
    const OriginFrame of(world);
    if (!it->second.recipe->plane_2d || !of.active) return from_jolt(lock.GetBody().GetPointVelocity(to_jolt_r(point)));
    return from_jolt(of.dir_to_world(from_jolt(lock.GetBody().GetPointVelocity(JPH::RVec3(to_jolt(of.pos_to_local(point)))))));
}

Vec3 velocity_at(ecs::World& world, ecs::Entity body, Vec3 point) {
    const OriginFrame of(world);
    return of.dir_to_local(velocity_at_world(world, body, from_jolt_r(of.pos_to_world(point))));
}

ecs::Entity body_of(ecs::World& world, ecs::Entity entity) {
    if (!world.alive(entity)) return {};
    if (world.has<RigidBody>(entity)) return entity;
    for (ecs::Entity p = ecs::parent_of(world, entity); p.valid() && world.alive(p); p = ecs::parent_of(world, p)) if (world.has<RigidBody>(p)) return p;
    return world.has<Collider>(entity) ? entity : ecs::Entity{};
}

bool has_collider(ecs::World& world, ecs::Entity body) {
    if (!world.alive(body)) return false;
    const bool off = !world.enabled(body);  // a hidden object's colliders are hidden with it
    std::vector<ecs::Entity> walk{body};
    while (!walk.empty()) {
        const ecs::Entity e = walk.back();
        walk.pop_back();
        if (!world.alive(e) || owner_of(world, e) != body) continue;
        if (world.component_enabled(e, ecs::type_id<Collider>()) && (off || world.enabled(e))) return true;
        for (const schema::EntityRef child : ecs::children_of(world, e)) walk.push_back(ecs::Entity::from_id(child.id));
    }
    return false;
}

std::vector<ContactEventWorld> take_events_world(ecs::World& world) {
    Table* t = find_table(world);
    if (t == nullptr) return {};
    std::vector<ContactEventWorld> out;
    out.swap(t->events);
    return out;
}

bool has_statics(const ecs::World& world) {
    const Table* t = find_table(const_cast<ecs::World&>(world));
    if (t == nullptr || !t->system) return false;
    return t->block_bodies != 0 || std::any_of(t->bodies.begin(), t->bodies.end(), [](const auto& kv) { return kv.second.motion == MotionType::Static && !kv.second.all_triggers; });
}

std::vector<ContactEvent> take_events(ecs::World& world) {
    const std::vector<ContactEventWorld> raw = take_events_world(world);
    if (raw.empty()) return {};
    const OriginFrame of(world);
    std::vector<ContactEvent> out;
    out.reserve(raw.size());
    for (const ContactEventWorld& e : raw) {
        ContactEvent l;
        l.kind = e.kind;
        l.a = e.a;
        l.b = e.b;
        if (placed(e.kind)) l.point = of.pos_to_local(e.point);
        l.normal = of.dir_to_local(e.normal);
        l.speed = e.speed;
        out.push_back(l);
    }
    return out;
}

Stats stats(ecs::World& world) {
    Stats s;
    Table* t = find_table(world);
    if (t == nullptr) return s;
    s.steps = t->steps;
    s.job_steps = t->job_steps;
    if (t->jobs) s.jobs_queued = t->jobs->queued();
    s.shape_builds = t->shape_builds;
    s.contacts = static_cast<std::uint32_t>(t->pairs.size());
    s.body_slots = static_cast<std::uint32_t>(t->slots.size());
    s.blocks = t->blocks_resident;
    s.block_bodies = t->block_bodies;
    s.welded_edges = static_cast<std::uint32_t>(t->welds.edge_count);
    s.unwelded_hulls = t->welds.unwelded_hulls;
    if (!t->system) return s;
    for (const auto& [id, b] : t->bodies) {
        ++s.bodies;
        if (b.motion == MotionType::Dynamic) ++s.dynamic;
        else if (b.motion == MotionType::Kinematic) ++s.kinematic;
        else ++s.statics;
        if (b.all_triggers) ++s.triggers;
    }
    s.active = t->system->GetNumActiveBodies(JPH::EBodyType::RigidBody);
    return s;
}

std::uint64_t state_hash(ecs::World& world) {
    Table* t = find_table(world);
    std::uint64_t h = 0;
    if (t == nullptr || !t->system) return h;
    bool one_way = false;
    for (const auto& [id, b] : t->bodies) {
        JPH::BodyLockRead lock(t->system->GetBodyLockInterfaceNoLock(), b.id);
        if (!lock.Succeeded()) continue;
        const JPH::Body& body = lock.GetBody();
        const Vec3d p = from_jolt_r(body.GetPosition());
        const Vec3 lv = from_jolt(body.GetLinearVelocity()), av = from_jolt(body.GetAngularVelocity());
        const Quat q = from_jolt(body.GetRotation());
        h = core::xxh64(&id, sizeof id, h);
        h = core::xxh64(&p, sizeof p, h);
        h = core::xxh64(&q, sizeof q, h);
        h = core::xxh64(&lv, sizeof lv, h);
        h = core::xxh64(&av, sizeof av, h);
        one_way = one_way || (body.GetObjectLayer() & kOneWay) != 0;
    }
    if (!one_way) return h;
    // what stands on a one-way platform decides whether the next step holds it
    const auto platform = [t](std::uint64_t key) {
        const JPH::Body* body = t->system->GetBodyLockInterfaceNoLock().TryGetBody(JPH::BodyID(static_cast<std::uint32_t>(key >> 32)));
        return body != nullptr && (body->GetObjectLayer() & kOneWay) != 0;
    };
    for (const auto& [k, pair] : t->sub_pairs)
        if (!pair.trigger && (platform(k.first) || platform(k.second))) h = core::xxh64(&k, sizeof k, h);
    return h;
}

std::uint64_t history_oldest(ecs::World& world) {
    Table* t = find_table(world);
    return t != nullptr && !t->history.empty() ? t->history.front().key : 0;
}

std::uint64_t history_newest(ecs::World& world) {
    Table* t = find_table(world);
    return t != nullptr && !t->history.empty() ? t->history.back().key : 0;
}

bool history_pose_world(ecs::World& world, std::uint64_t step, ecs::Entity body, Vec3d& position, Quat& rotation) {
    Table* t = find_table(world);
    if (t == nullptr) return false;
    for (const HistoryRecord& r : t->history) {
        if (r.key != step) continue;
        for (const HistoryBody& b : r.bodies) {
            if (b.entity != body.id()) continue;
            position = from_jolt_r(b.position - JPH::RVec3(b.rotation * b.shape->GetCenterOfMass()));
            rotation = from_jolt(b.rotation);
            if (const OriginFrame of(world); of.active && planar(b.layer)) {
                position = of.place_to_world(position);
                rotation = from_jolt(of.rot_to_world(rotation));
            }
            return true;
        }
    }
    return false;
}

bool history_pose(ecs::World& world, std::uint64_t step, ecs::Entity body, Vec3& position, Quat& rotation) {
    Vec3d pw;
    Quat rw;
    if (!history_pose_world(world, step, body, pw, rw)) return false;
    const OriginFrame of(world);
    position = of.pos_to_local(pw);
    rotation = of.rot_to_local(to_jolt(rw));
    return true;
}

}  // namespace jage::physics

// physics.step joins every simulation; the attach lives in simulation.cpp, which this reference links wherever physics is
static const jage::schema::Registration jage_physics_registration{[] { jage::sim::register_world_systems(&jage::physics::detail::attach_simulation); }};
// a destroyed world takes its bodies, events and history with it: none reaches a later world built at its address; snapshots carry them
static const jage::schema::Registration jage_physics_world_hook{[] { jage::ecs::on_world_destroy(&jage::physics::release); jage::physics::detail::register_snapshot(); }};
