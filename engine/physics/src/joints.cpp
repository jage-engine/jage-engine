// Joints (manual 35, "Joints"): Joint components as Jolt constraints, made and dropped with their bodies at every sync.
#include "jolt.hpp"
#include "step.hpp"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstring>
#include <span>
#include <string>
#include <vector>

#include "jage/animation/components.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/probes.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/physics/joints.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/transform.hpp"
#include "jage/schema/schema.hpp"

using JointKind = jage::physics::JointKind;
using JointMotorMode = jage::physics::JointMotorMode;
using Joint = jage::physics::Joint;
JAGE_ENUM(JointKind, {"Fixed", 0}, {"Point", 1}, {"Hinge", 2}, {"SwingTwist", 3}, {"Slider", 4}, {"Distance", 5});
JAGE_ENUM(JointMotorMode, {"Off", 0}, {"Velocity", 1}, {"Position", 2});
JAGE_COMPONENT_IMPL(Joint, 1) {
    b.doc("holds two bodies together at a frame on each: fixed, a point, a hinge, a cone with a twist, a slide along an axis or a distance; limits give as springs, motors drive and a load breaks it (manual 35)");
    JAGE_FIELD(kind).doc("Fixed holds the frames together, Point their points, Hinge turns about +x, SwingTwist swings in a cone and twists about +x, Slider moves along +x without turning, Distance keeps the points between two lengths apart");
    JAGE_FIELD(body_a).doc("the first body; none: the joint's own entity");
    JAGE_FIELD(body_b).doc("the second body; none: the world");
    JAGE_FIELD(anchor_a).doc("the joint's point in body A's entity space");
    JAGE_FIELD(rotation_a).doc("the joint's frame in body A's entity space: +x the hinge, twist or slide axis, +y the normal");
    JAGE_FIELD(anchor_b).doc("the joint's point in body B's entity space; world space without body B");
    JAGE_FIELD(rotation_b).doc("the joint's frame in body B's entity space; world space without body B");
    JAGE_FIELD(limit_min).shown_when("kind=Hinge|SwingTwist").range(-180, 0).doc("degrees about +x: the lowest hinge angle or twist");
    JAGE_FIELD(limit_max).shown_when("kind=Hinge|SwingTwist").range(0, 180).doc("degrees about +x: the highest hinge angle or twist");
    JAGE_FIELD(swing_limit).shown_when("kind=SwingTwist").range(0, 180).doc("degrees: SwingTwist's cone half angle");
    JAGE_FIELD(collide_connected).doc("the two bodies collide with each other");
    JAGE_FIELD(travel_min).shown_when("kind=Slider|Distance").doc("metres: the Slider's way back along +x, up to 0; the Distance's shortest length, below 0 reads as 0");
    JAGE_FIELD(travel_max).shown_when("kind=Slider|Distance").doc("metres: the Slider's way along +x, from 0; the Distance's longest length");
    JAGE_FIELD(spring_frequency).shown_when("kind=Hinge|Slider|Distance").range(0, 60).doc("Hz: past its limits the joint gives as a spring; 0: hard limits. A Slider or Hinge from 0 to 0 and a Distance of one length are the spring alone");
    JAGE_FIELD(spring_damping).shown_when("kind=Hinge|Slider|Distance").range(0, 10).doc("of critical damping: 0 swings on, 1 comes to rest without a swing");
    JAGE_FIELD(motor).shown_when("kind=Hinge|Slider").doc("Velocity holds motor_speed, Position pulls to motor_target as a spring");
    JAGE_FIELD(motor_target).shown_when("motor=Position").doc("degrees or metres from where the frames meet, within the limits");
    JAGE_FIELD(motor_speed).shown_when("motor=Velocity").doc("degrees or metres a second");
    JAGE_FIELD(motor_force).shown_when("motor=Velocity|Position").doc("the most the motor pushes with, N m or N; 0: no bound");
    JAGE_FIELD(motor_frequency).shown_when("motor=Position").range(0, 60).doc("Hz: how stiff the Position motor pulls; 0: it does not");
    JAGE_FIELD(motor_damping).shown_when("motor=Position").range(0, 10).doc("of critical damping");
    JAGE_FIELD(break_force).doc("N: a step that loads the joint more breaks it; 0: never");
    JAGE_FIELD(break_torque).doc("N m: a step that loads the joint more breaks it; 0: never");
    JAGE_FIELD(broken).doc("the joint broke and holds nothing; set to false it holds again");
    JAGE_FIELD(friction).min(0).doc("N m that resist the turning of a Hinge or SwingTwist joint, so what hangs on it comes to rest");
}

namespace jage::physics::detail {
namespace {

constexpr float kDegrees = 0.017453292519943295f;
constexpr float kTravel = 1e6f;  // metres, as far as an anchor may lie from its body

// jointed bodies that do not collide: a sorted list of their body index pairs, read by the step's narrow phase
class JointPairs final : public JPH::GroupFilter {
public:
    bool CanCollide(const JPH::CollisionGroup& a, const JPH::CollisionGroup& b) const override {
        const JPH::CollisionGroup::GroupID x = a.GetGroupID(), y = b.GetGroupID();
        if (x == JPH::CollisionGroup::cInvalidGroup || y == JPH::CollisionGroup::cInvalidGroup) return true;
        return !std::binary_search(pairs.begin(), pairs.end(), key(x, y));
    }
    static std::uint64_t key(std::uint32_t x, std::uint32_t y) noexcept { return (static_cast<std::uint64_t>(std::min(x, y)) << 32) | std::max(x, y); }
    std::vector<std::uint64_t> pairs;
};

struct Wanted {
    ecs::Entity entity{};
    Joint joint{};
};

struct Frame {
    JPH::RVec3 point = JPH::RVec3::sZero();
    JPH::Vec3 x = JPH::Vec3::sAxisX(), y = JPH::Vec3::sAxisY();
};

JPH::Quat unit(Quat q) {
    const JPH::Quat j = to_jolt(q);
    return j.LengthSq() > 1e-12f ? j.Normalized() : JPH::Quat::sIdentity();
}

JPH::Vec3 body_scale(const OriginFrame& of, ecs::World& w, ecs::Entity e) {
    JPH::RVec3 position;
    JPH::Vec3 scale;
    JPH::Quat rotation;
    bool parented = false, has_wp = false;
    world_pose(of, w, e, position, rotation, scale, parented, has_wp);
    return scale;
}

// a frame in Jolt's space of the body's centre of mass: the anchor scaled as the entity's shapes are, less the shape's centre
Frame frame_on(const JPH::Body* body, const OriginFrame& frame, JPH::Vec3 scale, Vec3 anchor, Quat rotation) {
    Frame f;
    const JPH::Quat r = body != nullptr ? unit(rotation) : frame.rot_to_world(rotation);
    f.x = r.RotateAxisX();
    f.y = r.RotateAxisY();
    f.point = body != nullptr ? JPH::RVec3(to_jolt(anchor) * scale - body->GetShape()->GetCenterOfMass()) : frame.pos_to_world(anchor);
    return f;
}

// a hinge or slider without room and without a spring: held as Fixed
bool rigid(const Joint& j) {
    if (j.spring_frequency > 0) return false;
    if (j.kind == JointKind::Hinge) return std::clamp(j.limit_min, -180.0f, 0.0f) == std::clamp(j.limit_max, 0.0f, 180.0f);
    return j.kind == JointKind::Slider && std::clamp(j.travel_min, -kTravel, 0.0f) == std::clamp(j.travel_max, 0.0f, kTravel);
}

JointTuning tuning_of(const Joint& j) {
    JointTuning u;
    const bool hinge = j.kind == JointKind::Hinge, slider = j.kind == JointKind::Slider, distance = j.kind == JointKind::Distance;
    if (slider) {
        u.travel_min = std::clamp(j.travel_min, -kTravel, 0.0f);
        u.travel_max = std::clamp(j.travel_max, 0.0f, kTravel);
    } else if (distance) {
        u.travel_min = std::clamp(j.travel_min, 0.0f, kTravel);
        u.travel_max = std::clamp(j.travel_max, u.travel_min, kTravel);
    }
    if (hinge || slider || distance) {
        u.spring_frequency = std::clamp(j.spring_frequency, 0.0f, 1000.0f);
        u.spring_damping = std::clamp(j.spring_damping, 0.0f, 1000.0f);
    }
    if ((hinge || slider) && !rigid(j) && j.motor != JointMotorMode::Off) {
        const float scale = hinge ? kDegrees : 1.0f;
        u.motor = static_cast<std::uint8_t>(j.motor);
        u.target = std::clamp(j.motor_target, -kTravel, kTravel) * scale;
        u.speed = std::clamp(j.motor_speed, -kTravel, kTravel) * scale;
        u.strength = j.motor_force > 0 ? j.motor_force : FLT_MAX;
        u.frequency = std::clamp(j.motor_frequency, 0.0f, 1000.0f);
        u.damping = std::clamp(j.motor_damping, 0.0f, 1000.0f);
    }
    u.break_force = std::max(j.break_force, 0.0f);
    u.break_torque = std::max(j.break_torque, 0.0f);
    if (hinge || j.kind == JointKind::SwingTwist) u.friction = std::max(j.friction, 0.0f);
    return u;
}

JPH::SpringSettings limit_spring(const JointTuning& u) { return JPH::SpringSettings(JPH::ESpringMode::FrequencyAndDamping, u.spring_frequency, u.spring_damping); }

void tune(JPH::TwoBodyConstraint& c, const JointTuning& u) {
    if (c.GetSubType() == JPH::EConstraintSubType::Hinge) {
        auto& h = static_cast<JPH::HingeConstraint&>(c);
        h.SetLimitsSpringSettings(limit_spring(u));
        h.SetMaxFrictionTorque(u.friction);
    } else if (c.GetSubType() == JPH::EConstraintSubType::SwingTwist) {
        static_cast<JPH::SwingTwistConstraint&>(c).SetMaxFrictionTorque(u.friction);
    } else if (c.GetSubType() == JPH::EConstraintSubType::Slider) {
        auto& s = static_cast<JPH::SliderConstraint&>(c);
        s.SetLimits(u.travel_min, u.travel_max);
        s.SetLimitsSpringSettings(limit_spring(u));
    } else if (c.GetSubType() == JPH::EConstraintSubType::Distance) {
        auto& d = static_cast<JPH::DistanceConstraint&>(c);
        d.SetDistance(u.travel_min, u.travel_max);
        d.SetLimitsSpringSettings(limit_spring(u));
    }
}

// the force and the torque of the last collision step, from the impulses the solver put on the joint's axes
struct Load { float force = 0, torque = 0; };
Load load_of(const JPH::TwoBodyConstraint& c, float seconds) {
    if (!(seconds > 0)) return {};
    JPH::Vec3 push = JPH::Vec3::sZero(), turn = JPH::Vec3::sZero();
    if (c.GetSubType() == JPH::EConstraintSubType::Fixed) {
        const auto& f = static_cast<const JPH::FixedConstraint&>(c);
        push = f.GetTotalLambdaPosition();
        turn = f.GetTotalLambdaRotation();
    } else if (c.GetSubType() == JPH::EConstraintSubType::Point) {
        push = static_cast<const JPH::PointConstraint&>(c).GetTotalLambdaPosition();
    } else if (c.GetSubType() == JPH::EConstraintSubType::Hinge) {
        const auto& h = static_cast<const JPH::HingeConstraint&>(c);
        const JPH::Vector<2> across = h.GetTotalLambdaRotation();
        push = h.GetTotalLambdaPosition();
        turn = JPH::Vec3(across[0], across[1], h.GetTotalLambdaRotationLimits() + h.GetTotalLambdaMotor());
    } else if (c.GetSubType() == JPH::EConstraintSubType::SwingTwist) {
        const auto& s = static_cast<const JPH::SwingTwistConstraint&>(c);
        push = s.GetTotalLambdaPosition();
        turn = JPH::Vec3(s.GetTotalLambdaTwist(), s.GetTotalLambdaSwingY(), s.GetTotalLambdaSwingZ()) + s.GetTotalLambdaMotor();
    } else if (c.GetSubType() == JPH::EConstraintSubType::Slider) {
        const auto& s = static_cast<const JPH::SliderConstraint&>(c);
        const JPH::Vector<2> across = s.GetTotalLambdaPosition();
        push = JPH::Vec3(across[0], across[1], s.GetTotalLambdaPositionLimits() + s.GetTotalLambdaMotor());
        turn = s.GetTotalLambdaRotation();
    } else if (c.GetSubType() == JPH::EConstraintSubType::Distance) {
        push = JPH::Vec3(static_cast<const JPH::DistanceConstraint&>(c).GetTotalLambdaPosition(), 0, 0);
    }
    return {push.Length() / seconds, turn.Length() / seconds};
}

// where a joint's anchor on its body stands in the world
JPH::RVec3 anchor_at(const JPH::Body& body, const JPH::Mat44& frame) { return body.GetCenterOfMassTransform() * frame.GetTranslation(); }

std::uint64_t joint_hash(const Joint& j, std::uint64_t a, std::uint64_t b, const BodyEntry& ea, const BodyEntry* eb, JPH::Vec3 sa, JPH::Vec3 sb) {
    float f[27] = {j.anchor_a.x, j.anchor_a.y, j.anchor_a.z, j.rotation_a.x, j.rotation_a.y, j.rotation_a.z, j.rotation_a.w,
                   j.anchor_b.x, j.anchor_b.y, j.anchor_b.z, j.rotation_b.x, j.rotation_b.y, j.rotation_b.z, j.rotation_b.w,
                   j.limit_min, j.limit_max, j.swing_limit, sa.GetX(), sa.GetY(), sa.GetZ(), sb.GetX(), sb.GetY(), sb.GetZ(), 0, 0, 0, 0};
    std::uint64_t h = core::xxh64(f, sizeof f);
    const std::uint64_t ints[8] = {static_cast<std::uint64_t>(j.kind), (j.collide_connected ? 1u : 0u) | (rigid(j) ? 2u : 0u), a, b, ea.id.GetIndexAndSequenceNumber(), ea.shape_hash,
                                   eb != nullptr ? eb->id.GetIndexAndSequenceNumber() : 0u, eb != nullptr ? eb->shape_hash : 0u};
    return core::xxh64(ints, sizeof ints, h);
}

// Jolt turns body 2 against body 1: B is body 1, so a limit is A's angle against B
JPH::Ref<JPH::TwoBodyConstraint> make_constraint(const Joint& j, JPH::Body& a, JPH::Body& b, const Frame& fa, const Frame& fb, const JointTuning& u, std::uint32_t priority) {
    const float lo = std::clamp(j.limit_min, -180.0f, 0.0f) * kDegrees, hi = std::clamp(j.limit_max, 0.0f, 180.0f) * kDegrees;
    JPH::Constraint* made = nullptr;
    if (j.kind == JointKind::Fixed || rigid(j)) {
        JPH::FixedConstraintSettings s;
        s.mSpace = JPH::EConstraintSpace::LocalToBodyCOM;
        s.mPoint1 = JPH::RVec3(fb.point); s.mAxisX1 = fb.x; s.mAxisY1 = fb.y;
        s.mPoint2 = JPH::RVec3(fa.point); s.mAxisX2 = fa.x; s.mAxisY2 = fa.y;
        s.mConstraintPriority = priority;
        made = s.Create(b, a);
    } else if (j.kind == JointKind::Point) {
        JPH::PointConstraintSettings s;
        s.mSpace = JPH::EConstraintSpace::LocalToBodyCOM;
        s.mPoint1 = JPH::RVec3(fb.point);
        s.mPoint2 = JPH::RVec3(fa.point);
        s.mConstraintPriority = priority;
        made = s.Create(b, a);
    } else if (j.kind == JointKind::Hinge) {
        JPH::HingeConstraintSettings s;
        s.mSpace = JPH::EConstraintSpace::LocalToBodyCOM;
        s.mPoint1 = JPH::RVec3(fb.point); s.mHingeAxis1 = fb.x; s.mNormalAxis1 = fb.y;
        s.mPoint2 = JPH::RVec3(fa.point); s.mHingeAxis2 = fa.x; s.mNormalAxis2 = fa.y;
        s.mLimitsMin = lo;
        s.mLimitsMax = hi;
        s.mLimitsSpringSettings = limit_spring(u);
        s.mMaxFrictionTorque = u.friction;
        s.mConstraintPriority = priority;
        made = s.Create(b, a);
    } else if (j.kind == JointKind::Slider) {
        JPH::SliderConstraintSettings s;
        s.mSpace = JPH::EConstraintSpace::LocalToBodyCOM;
        s.mPoint1 = JPH::RVec3(fb.point); s.mSliderAxis1 = fb.x; s.mNormalAxis1 = fb.y;
        s.mPoint2 = JPH::RVec3(fa.point); s.mSliderAxis2 = fa.x; s.mNormalAxis2 = fa.y;
        s.mLimitsMin = u.travel_min;
        s.mLimitsMax = u.travel_max;
        s.mLimitsSpringSettings = limit_spring(u);
        s.mConstraintPriority = priority;
        made = s.Create(b, a);
    } else if (j.kind == JointKind::Distance) {
        JPH::DistanceConstraintSettings s;
        s.mSpace = JPH::EConstraintSpace::LocalToBodyCOM;
        s.mPoint1 = JPH::RVec3(fb.point);
        s.mPoint2 = JPH::RVec3(fa.point);
        s.mMinDistance = u.travel_min;
        s.mMaxDistance = u.travel_max;
        s.mLimitsSpringSettings = limit_spring(u);
        s.mConstraintPriority = priority;
        made = s.Create(b, a);
    } else {
        JPH::SwingTwistConstraintSettings s;
        s.mSpace = JPH::EConstraintSpace::LocalToBodyCOM;
        s.mPosition1 = JPH::RVec3(fb.point); s.mTwistAxis1 = fb.x; s.mPlaneAxis1 = fb.y;
        s.mPosition2 = JPH::RVec3(fa.point); s.mTwistAxis2 = fa.x; s.mPlaneAxis2 = fa.y;
        s.mNormalHalfConeAngle = s.mPlaneHalfConeAngle = std::clamp(j.swing_limit, 0.0f, 180.0f) * kDegrees;
        s.mTwistMinAngle = lo;
        s.mTwistMaxAngle = hi;
        s.mMaxFrictionTorque = u.friction;
        s.mConstraintPriority = priority;
        made = s.Create(b, a);
    }
    return JPH::Ref<JPH::TwoBodyConstraint>(static_cast<JPH::TwoBodyConstraint*>(made));
}

void remove_joint(Table& t, std::map<std::uint64_t, JointEntry>::iterator it) {
    t.joints_by_body.erase({it->second.body_a, it->first});
    if (it->second.body_b != 0) t.joints_by_body.erase({it->second.body_b, it->first});
    JPH::BodyInterface& bi = t.system->GetBodyInterfaceNoLock();
    // what hung on the joint moves on once it goes
    bi.ActivateConstraint(it->second.constraint.GetPtr());
    t.system->RemoveConstraint(it->second.constraint.GetPtr());
    t.joints.erase(it);
}

// jointed bodies kept apart carry the filter with their body index as group; every other entity body carries none
void apply_pairs(ecs::World& world, Table& t) {
    if (t.joint_pairs == nullptr) t.joint_pairs = new JointPairs;
    auto& filter = static_cast<JointPairs&>(*t.joint_pairs);
    filter.pairs.clear();
    std::vector<std::pair<std::uint32_t, std::uint32_t>> bones;  // the bone, what hangs on it
    const auto bone = [&](std::uint64_t id) { return world.has<animation::RagdollBone>(ecs::Entity::from_id(id)); };
    for (const auto& [id, j] : t.joints) {
        if (!j.apart) continue;
        const auto a = t.bodies.find(j.body_a), b = t.bodies.find(j.body_b);
        if (a == t.bodies.end() || b == t.bodies.end()) continue;
        const std::uint32_t x = a->second.id.GetIndex(), y = b->second.id.GetIndex();
        filter.pairs.push_back(JointPairs::key(x, y));
        if (bone(j.body_a) && bone(j.body_b)) bones.emplace_back(y, x);
    }
    // limbs on one bone overlap there: two thighs at the hips
    std::sort(bones.begin(), bones.end());
    for (std::size_t i = 0; i < bones.size(); ++i)
        for (std::size_t k = i + 1; k < bones.size() && bones[k].first == bones[i].first; ++k)
            if (bones[k].second != bones[i].second) filter.pairs.push_back(JointPairs::key(bones[i].second, bones[k].second));
    std::sort(filter.pairs.begin(), filter.pairs.end());
    filter.pairs.erase(std::unique(filter.pairs.begin(), filter.pairs.end()), filter.pairs.end());
    std::vector<std::uint32_t> grouped;
    for (const std::uint64_t k : filter.pairs) { grouped.push_back(static_cast<std::uint32_t>(k >> 32)); grouped.push_back(static_cast<std::uint32_t>(k)); }
    std::sort(grouped.begin(), grouped.end());
    JPH::BodyInterface& bi = t.system->GetBodyInterfaceNoLock();
    for (const auto& [id, b] : t.bodies) {
        const bool in = std::binary_search(grouped.begin(), grouped.end(), b.id.GetIndex());
        const bool has = bi.GetCollisionGroup(b.id).GetGroupFilter() == t.joint_pairs.GetPtr();
        if (in && !has) bi.SetCollisionGroup(b.id, JPH::CollisionGroup(t.joint_pairs, b.id.GetIndex(), 0));
        else if (!in && has) bi.SetCollisionGroup(b.id, JPH::CollisionGroup());
    }
}

void refuse_once(Table& t, ecs::Entity e, const std::string& why) {
    if (t.joint_refused.insert(e.id()).second) core::emit(core::Severity::Error, "physics", "entity " + std::to_string(e.index) + ": " + why);
}

bool finite(const Joint& j) {
    const float f[] = {j.anchor_a.x, j.anchor_a.y, j.anchor_a.z, j.rotation_a.x, j.rotation_a.y, j.rotation_a.z, j.rotation_a.w, j.anchor_b.x, j.anchor_b.y, j.anchor_b.z,
                       j.rotation_b.x, j.rotation_b.y, j.rotation_b.z, j.rotation_b.w, j.limit_min, j.limit_max, j.swing_limit, j.travel_min, j.travel_max, j.spring_frequency, j.spring_damping,
                       j.motor_target, j.motor_speed, j.motor_force, j.motor_frequency, j.motor_damping, j.break_force, j.break_torque, j.friction};
    return std::all_of(std::begin(f), std::end(f), [](float v) { return std::isfinite(v); });
}

// a frame the solver can take: finite axes and a point within the solver limit (1e6 m body-local, 1e9 m world-anchored)
bool finite(const Frame& f, bool world_anchor) {
    const double limit = world_anchor ? 1e9 : 1e6;
    const double p[3] = {f.point.GetX(), f.point.GetY(), f.point.GetZ()};
    for (const double v : p) if (!std::isfinite(v) || std::fabs(v) > limit) return false;
    const JPH::Vec3 v[2] = {f.x, f.y};
    return std::all_of(std::begin(v), std::end(v), [](JPH::Vec3 a) { return std::isfinite(a.GetX()) && std::isfinite(a.GetY()) && std::isfinite(a.GetZ()); });
}

ecs::Entity body_a_of(const Joint& j, ecs::Entity joint) { return j.body_a.id != 0 ? ecs::Entity::from_id(j.body_a.id) : joint; }
ecs::Entity body_b_of(const Joint& j) { return j.body_b.id != 0 ? ecs::Entity::from_id(j.body_b.id) : ecs::Entity{}; }

// The solver keeps an anchor in float and subtracts centres in doubles: far out the world's half is a body at the anchor's cell.
JPH::Body* world_half(Table& t, JointEntry& e, Frame& f) {
    constexpr double kCell = 1024;  // metres: a step under 0.1 mm for the anchor, and no body near zero
    const JPH::RVec3 cell(std::round(f.point.GetX() / kCell) * kCell, std::round(f.point.GetY() / kCell) * kCell, std::round(f.point.GetZ() / kCell) * kCell);
    if (cell == JPH::RVec3::sZero()) return &JPH::Body::sFixedToWorld;
    const JPH::BodyInterface& bodies = t.system->GetBodyInterfaceNoLock();
    const JPH::RefConst<JPH::Shape> nothing = new JPH::EmptyShape;
    e.stand = std::unique_ptr<JPH::Body, LooseBody>(bodies.CreateBodyWithoutID(JPH::BodyCreationSettings(nothing.GetPtr(), cell, JPH::Quat::sIdentity(), JPH::EMotionType::Static, object_layer(0, 0, false))), LooseBody{&bodies});
    f.point -= cell;
    return e.stand.get();
}

// The constraint between two bodies there are, its bodies left asleep; null when a frame is one the solver cannot take.
JointEntry* add_joint(const OriginFrame& of, Table& t, std::uint64_t id, JointEntry e) {
    const JPH::BodyLockInterface& locks = t.system->GetBodyLockInterfaceNoLock();
    const BodyEntry& body = t.bodies.find(e.body_a)->second;
    const OriginFrame& frame = frame_of(of, body.recipe->plane_2d);
    JPH::Body* a = locks.TryGetBody(body.id);
    JPH::Body* b = e.body_b != 0 ? locks.TryGetBody(t.bodies.find(e.body_b)->second.id) : &JPH::Body::sFixedToWorld;
    if (a == nullptr || b == nullptr) return nullptr;
    const Frame fa = frame_on(a, frame, e.scale_a, e.joint.anchor_a, e.joint.rotation_a);
    Frame fb = frame_on(e.body_b != 0 ? b : nullptr, frame, e.scale_b, e.joint.anchor_b, e.joint.rotation_b);
    if (!finite(fa, false) || !finite(fb, e.body_b == 0)) return nullptr;
    if (e.body_b == 0) b = world_half(t, e, fb);
    e.tuning = tuning_of(e.joint);
    e.constraint = make_constraint(e.joint, *a, *b, fa, fb, e.tuning, ecs::Entity::from_id(id).index);
    e.apart = e.body_b != 0 && !e.joint.collide_connected;
    t.system->AddConstraint(e.constraint.GetPtr());
    t.joints_by_body.insert({e.body_a, id});
    if (e.body_b != 0) t.joints_by_body.insert({e.body_b, id});
    JointEntry& made = t.joints[id];
    made = std::move(e);
    return &made;
}

void report_clamp(Table& t, ecs::Entity e, const Joint& j) {
    if (j.kind == JointKind::Slider || j.kind == JointKind::Distance) {
        const bool slider = j.kind == JointKind::Slider;
        if (slider ? j.travel_min >= -kTravel && j.travel_min <= 0 && j.travel_max >= 0 && j.travel_max <= kTravel : j.travel_max >= std::max(j.travel_min, 0.0f) && j.travel_max <= kTravel) return;
        if (t.joint_clamped.insert(e.id()).second)
            core::emit(core::Severity::Warning, "physics", "entity " + std::to_string(e.index) + ": a joint's travel " + std::to_string(j.travel_min) + " to " + std::to_string(j.travel_max) +
                                                                 (slider ? " m is clamped to hold 0; move frame B so the way starts there" : " m is clamped: the longest length lies under the shortest"));
        return;
    }
    if (j.kind != JointKind::Hinge && j.kind != JointKind::SwingTwist) return;
    if (j.limit_min >= -180 && j.limit_min <= 0 && j.limit_max >= 0 && j.limit_max <= 180) return;
    if (t.joint_clamped.insert(e.id()).second)
        core::emit(core::Severity::Warning, "physics", "entity " + std::to_string(e.index) + ": a joint's limits " + std::to_string(j.limit_min) + " to " + std::to_string(j.limit_max) +
                                                             " are clamped to -180..0 and 0..180 degrees; turn frame B so the range holds 0");
}

}  // namespace

MotorBatch start_motors(ecs::World& w, Table& t) {
    constexpr unsigned kLimbSteps = 40;  // solver steps in which a light neck passes on what holds the head
    MotorBatch batch;
    std::erase_if(t.invalid_motors, [&](std::uint64_t id) { return !t.motor_targets.contains(id); });
    if (t.motor_targets.empty()) return batch;
    JAGE_PROFILE_ZONE("physics.ragdoll_motors", "physics");
    const OriginFrame of(w);
    std::int64_t powered = 0;
    for (const auto& [id, goal] : t.motor_targets) {
        const auto e = ecs::Entity::from_id(id);
        const auto body = t.bodies.find(id);
        if (body == t.bodies.end() || body->second.motion != MotionType::Dynamic) continue;
        const auto* drive = w.get_read<animation::RagdollDrive>(e);
        if (!drive || !w.enabled(e)) continue;
        const auto turn = [&](JPH::QuatArg target, const JPH::MotorSettings& settings, unsigned steps = 0) {
            const auto link = t.joints.find(id);
            if (link == t.joints.end() || link->second.body_a != id) return;
            auto* c = link->second.constraint.GetPtr();
            if (c->GetSubType() == JPH::EConstraintSubType::SwingTwist) {
                auto& swing = static_cast<JPH::SwingTwistConstraint&>(*c);
                swing.GetSwingMotorSettings() = swing.GetTwistMotorSettings() = settings;
                swing.SetSwingMotorState(JPH::EMotorState::Position);
                swing.SetTwistMotorState(JPH::EMotorState::Position);
                swing.SetTargetOrientationBS(target);
            } else if (c->GetSubType() == JPH::EConstraintSubType::Hinge) {
                auto& hinge = static_cast<JPH::HingeConstraint&>(*c);
                hinge.GetMotorSettings() = settings;
                hinge.SetMotorState(JPH::EMotorState::Position);
                hinge.SetTargetOrientationBS(target);
            } else return;
            c->SetNumVelocityStepsOverride(steps);
            batch.push_back(c);
        };
        if (goal.torque > 0) {
            turn(unit(goal.rotation), JPH::MotorSettings(JPH::ESpringMode::StiffnessAndDamping, goal.stiffness, goal.damping, goal.torque, goal.torque), kLimbSteps);
            t.system->GetBodyInterfaceNoLock().ActivateBody(body->second.id);
            ++powered;
            continue;
        }
        const auto& d = *drive;
        if (!(d.strength >= 0 && d.strength <= 60 && d.damping >= 0 && d.damping <= 4 && d.max_force >= 0 && d.max_force <= 1e6f)) {
            if (t.invalid_motors.insert(id).second)
                core::emit(core::Severity::Warning, "physics", "motor settings outside the supported range on entity " + std::to_string(e.index));
            continue;
        }
        t.invalid_motors.erase(id);
        if (!d.powered || d.strength == 0 || d.max_force == 0 || !(goal.muscles > 0)) continue;
        // a spring's stiffness goes by the square of its frequency
        const float force = d.max_force * std::min(goal.muscles, 4.0f);
        const JPH::MotorSettings settings(goal.muscles == 1 ? d.strength : std::min(60.0f, d.strength * std::sqrt(goal.muscles)), d.damping, force, force);
        constexpr auto on = JPH::EMotorState::Position;
        auto* body_ptr = t.system->GetBodyLockInterfaceNoLock().TryGetBody(body->second.id);
        if (!body_ptr) continue;
        const bool root = !w.has<Joint>(e);
        JPH::SixDOFConstraintSettings spec;
        spec.mSpace = JPH::EConstraintSpace::LocalToBodyCOM;
        spec.mConstraintPriority = e.index;
        spec.mNumVelocityStepsOverride = 16;
        const OriginFrame& frame = frame_of(of, body->second.recipe->plane_2d);
        const auto rotation = frame.rot_to_world(goal.rotation);
        const auto to_com = rotation * body_ptr->GetShape()->GetCenterOfMass();
        JPH::Vec3 target_offset = to_jolt(goal.position) + to_com;
        if (frame.active) {
            // the anchor holds the rounded world position and the target the rest, both exact in float
            const JPH::RVec3 at = frame.pos_to_world(goal.position) + JPH::RVec3(to_com);
            const JPH::Vec3 anchor(at);
            spec.mPosition1 = JPH::RVec3(anchor);
            target_offset = JPH::Vec3(at - JPH::RVec3(anchor));
        }
        auto* motor = static_cast<JPH::SixDOFConstraint*>(spec.Create(JPH::Body::sFixedToWorld, *body_ptr));
        using Axis = JPH::SixDOFConstraint::EAxis;
        const int count = root ? Axis::Num : Axis::NumTranslation;
        for (int i = 0; i < count; ++i) {
            const auto axis = static_cast<Axis>(i);
            motor->GetMotorSettings(axis) = settings;
            motor->SetMotorState(axis, on);
        }
        motor->SetTargetPositionCS(target_offset);
        if (root) motor->SetTargetOrientationCS(rotation);
        t.system->AddConstraint(motor);
        batch.push_back(motor);
        t.system->GetBodyInterfaceNoLock().ActivateBody(body->second.id);
        ++powered;
        if (!root) {
            const auto link = t.joints.find(id);
            if (link == t.joints.end() || link->second.body_a != id) continue;
            const auto parent = t.motor_targets.find(link->second.body_b);
            if (parent == t.motor_targets.end()) continue;
            turn(unit(parent->second.rotation).Conjugated() * unit(goal.rotation), settings);
        }
    }
    t.motor_targets.clear();
    core::counter("ragdoll.motors", "physics", powered);
    return batch;
}

// Snapshots between steps contain the assembly's own joints with all motors off.
void stop_motors(Table& t, const MotorBatch& batch) {
    for (auto it = batch.rbegin(); it != batch.rend(); ++it) {
        auto& c = **it;
        c.SetNumVelocityStepsOverride(0);
        if (c.GetSubType() == JPH::EConstraintSubType::SixDOF) t.system->RemoveConstraint(&c);
        else if (c.GetSubType() == JPH::EConstraintSubType::Hinge) static_cast<JPH::HingeConstraint&>(c).SetMotorState(JPH::EMotorState::Off);
        else {
            auto& swing = static_cast<JPH::SwingTwistConstraint&>(c);
            swing.SetSwingMotorState(JPH::EMotorState::Off);
            swing.SetTwistMotorState(JPH::EMotorState::Off);
        }
    }
}

namespace {
void map_world_anchor(Joint& j, const scene::OriginMap& m) noexcept {
    j.anchor_b = m.point(j.anchor_b);
    if (m.space == scene::WorldSpace::Geodetic) j.rotation_b = m.rotation(j.rotation_b);
}

// A record's joint to the world and its body's velocities, read under another origin: physics builds from the mapped numbers.
void map_record_body(ecs::World& world, ecs::Entity e, std::span<const ecs::TypeId> written, bool, const scene::OriginMap* map, std::vector<std::string>& names) {
    const auto wrote = [&](ecs::TypeId type) { return std::find(written.begin(), written.end(), type) != written.end() && world.has(e, type); };
    const bool turns = (map != nullptr ? map->space : scene::world_space(world)) == scene::WorldSpace::Geodetic;
    if (turns && wrote(ecs::type_id<RigidBody>())) {
        names.emplace_back("RigidBody.linear_velocity");
        names.emplace_back("RigidBody.angular_velocity");
        if (map != nullptr) {
            RigidBody& b = *world.get<RigidBody>(e);
            b.linear_velocity = map->direction(b.linear_velocity);
            b.angular_velocity = map->direction(b.angular_velocity);
        }
    }
    if (!wrote(ecs::type_id<Joint>())) return;
    const Joint held = *world.get_read<Joint>(e);
    if (held.body_b.id != 0 || !finite(held)) return;
    names.emplace_back("Joint.anchor_b");
    if (turns) names.emplace_back("Joint.rotation_b");
    if (map != nullptr) map_world_anchor(*world.get<Joint>(e), *map);
}
[[maybe_unused]] const bool g_body_mapper = scene::add_place_mapper(&map_record_body);
}  // namespace

namespace {
void map_world_anchors(ecs::World& world, Table* t, const scene::OriginMap& m) {
    ecs::Query q(world, ecs::QueryDesc{{ecs::type_id<Joint>()}, {ecs::type_id<scene::PrefabTemplate>()}, {}, {}, true});
    for (ecs::ChunkView& v : q.chunks())
        for (std::uint32_t r = 0; r < v.count; ++r)
            if (const Joint& was = v.get_read<Joint>()[r]; was.body_b.id == 0 && finite(was)) map_world_anchor(v.get<Joint>()[r], m);
    if (t == nullptr) return;
    // the constraints stand in the world's doubles: what they were made from and its hash follow the anchors' new numbers
    for (auto& [id, held] : t->joints) {
        const auto body = t->bodies.find(held.body_a);
        // a planar body's joint to the world stands at the anchor's old numbers: the next sync makes it again
        if (held.body_b != 0 || body == t->bodies.end() || body->second.recipe->plane_2d) continue;
        map_world_anchor(held.joint, m);
        held.hash = joint_hash(held.joint, held.body_a, 0, body->second, nullptr, held.scale_a, held.scale_b);
    }
}

// What waits for the next step on a planar body stands in the scene's numbers.
void map_planar_forces(const ecs::World& world, Table& t, const scene::OriginMap& m) {
    const std::lock_guard<std::mutex> lock(t.forces_mutex);
    for (QueuedForce& f : t.forces) {
        const ecs::Entity e = ecs::Entity::from_id(f.entity);
        if (!world.alive(e) || !world.has<Body2D>(e)) continue;
        f.value = m.direction(f.value);
        if (f.kind == 1) f.point = m.point(f.point);
    }
}

// Joints to the world, planar forces and follow cameras into the frame of a moved origin; the table says which origin they stand under now.
void map_places(ecs::World& world, Table* t, const scene::OriginMap& m) {
    JAGE_PROFILE_ZONE("physics.origin", "physics");
    map_world_anchors(world, t, m);
    if (t != nullptr) map_planar_forces(world, *t, m);
    if (m.space == scene::WorldSpace::Geodetic) {
        ecs::Query cameras(world, ecs::QueryDesc{{ecs::type_id<FollowCamera>()}, {}, {}, {}, false});
        for (ecs::ChunkView& v : cameras.chunks())
            for (FollowCamera& f : v.get<FollowCamera>()) turn_follow_camera(f, m);
    }
}
void stand_under(const ecs::World& world, Table& t, const scene::SceneOrigin& now) noexcept {
    t.places_under = now.ecef;
    t.places_restores = world.restores();
    t.places_known = true;
}

}  // namespace

// physics.origin: a move no follower mapped, an origin written by hand. A restore brought the components in its own frame.
void follow_places(ecs::World& world, Table& t) {
    const scene::SceneOrigin* now = scene::find_scene_origin(world);
    if (now == nullptr) {
        t.places_known = false;
        return;
    }
    const bool moved = t.places_known && world.restores() == t.places_restores && std::memcmp(&t.places_under, &now->ecef, sizeof now->ecef) != 0;
    if (moved) map_places(world, &t, scene::origin_map(now->space, t.places_under, now->ecef));
    stand_under(world, t, *now);
}

namespace {
// The origin's move right at the move: what a record brings before the next step is then mapped once, by its place mapper.
void follow_move(ecs::World& world, const scene::OriginMap& m) {
    Table* t = find_table(world);
    if (t != nullptr && t->places_known && t->places_restores == world.restores()) {
        follow_places(world, *t);
        return;
    }
    map_places(world, t, m);
    const scene::SceneOrigin* now = scene::find_scene_origin(world);
    if (t != nullptr && now != nullptr) stand_under(world, *t, *now);
}
[[maybe_unused]] const bool g_places_follower = scene::add_origin_follower(&follow_move);
}  // namespace

void sync_joints(ecs::World& world, Table& t) {
    JAGE_PROFILE_ZONE("physics.joints", "physics");
    std::vector<Wanted> wanted;
    {
        ecs::Query q(world, ecs::QueryDesc{{ecs::type_id<Joint>()}, {}, {}, {}, false});
        for (ecs::ChunkView& v : q.chunks())
            for (std::uint32_t r = 0; r < v.count; ++r)
                if (v.enabled(r)) wanted.push_back(Wanted{v.entities()[r], *world.get_read<Joint>(v.entities()[r])});
    }
    if (wanted.empty() && t.joints.empty() && !t.joint_pairs_dirty) {
        t.joints_waiting = t.joints_powered = t.joints_breakable = 0;
        t.joint_refused.clear();
        t.joint_clamped.clear();
        return;
    }
    const auto by_id = [](const Wanted& a, const Wanted& b) { return a.entity.id() < b.entity.id(); };
    std::sort(wanted.begin(), wanted.end(), by_id);
    const auto gone = [&](std::uint64_t id) { return !std::binary_search(wanted.begin(), wanted.end(), Wanted{ecs::Entity::from_id(id), {}}, by_id); };
    std::erase_if(t.joint_refused, gone);
    std::erase_if(t.joint_clamped, gone);
    struct Plan { std::size_t wanted = 0; std::uint64_t a = 0, b = 0, hash = 0; JPH::Vec3 sa, sb; };
    std::vector<Plan> plans;
    plans.reserve(wanted.size());
    const OriginFrame frame(world);
    t.joints_waiting = 0;
    for (std::size_t i = 0; i < wanted.size(); ++i) {
        Wanted& w = wanted[i];
        if (w.joint.broken) continue;
        const ecs::Entity a = body_a_of(w.joint, w.entity);
        const ecs::Entity b = body_b_of(w.joint);
        if (a == b) { refuse_once(t, w.entity, "a joint joins body " + std::to_string(a.index) + " to itself"); continue; }
        if (!finite(w.joint)) { refuse_once(t, w.entity, "a joint's anchor, motor, breaking load, rotation or limit is not finite"); continue; }
        report_clamp(t, w.entity, w.joint);
        const auto ea = t.bodies.find(a.id());
        const auto eb = b.valid() ? t.bodies.find(b.id()) : t.bodies.end();
        if (ea == t.bodies.end() || (b.valid() && eb == t.bodies.end())) { ++t.joints_waiting; continue; }
        const bool plane = world.has<Body2D>(a);
        if (b.valid() && plane != world.has<Body2D>(b)) { refuse_once(t, w.entity, "a joint cannot mix 2D and 3D bodies"); continue; }
        if (plane) {
            w.joint.anchor_a.z = w.joint.anchor_b.z = 0;
            if (w.joint.kind == JointKind::SwingTwist) { refuse_once(t, w.entity, "a planar joint cannot swing out of plane"); continue; }
            w.joint.rotation_a = from_jolt(rotation_xy(unit(w.joint.rotation_a)));
            w.joint.rotation_b = from_jolt(rotation_xy(unit(w.joint.rotation_b)));
            if (w.joint.kind == JointKind::Hinge) w.joint.rotation_a = w.joint.rotation_b = Quat{0, -0.70710678f, 0, 0.70710678f};
        }
        Plan p{i, a.id(), b.valid() ? b.id() : 0, 0, body_scale(frame, world, a), b.valid() ? body_scale(frame, world, b) : JPH::Vec3::sOne()};
        p.hash = joint_hash(w.joint, p.a, p.b, ea->second, b.valid() ? &eb->second : nullptr, p.sa, p.sb);
        plans.push_back(p);
    }
    if (t.system == nullptr) {
        t.joint_pairs_dirty = false;
        core::counter("joints", "physics", 0);
        return;
    }
    bool changed = t.joint_pairs_dirty;
    t.joint_pairs_dirty = false;
    // joints whose component went, changed or lost a body go first, in entity order; plans and joints are both by entity id
    auto plan = plans.begin();
    for (auto it = t.joints.begin(); it != t.joints.end();) {
        while (plan != plans.end() && wanted[plan->wanted].entity.id() < it->first) ++plan;
        if (plan != plans.end() && wanted[plan->wanted].entity.id() == it->first && plan->hash == it->second.hash) { ++it; continue; }
        const auto next = std::next(it);
        remove_joint(t, it);
        it = next;
        changed = true;
    }
    JPH::BodyInterface& bi = t.system->GetBodyInterfaceNoLock();
    t.joints_powered = t.joints_breakable = 0;
    for (const Plan& p : plans) {
        const Wanted& w = wanted[p.wanted];
        const JointTuning tuning = tuning_of(w.joint);
        if (tuning.motor != 0) ++t.joints_powered;
        if (tuning.break_force > 0 || tuning.break_torque > 0) ++t.joints_breakable;
        if (const auto held = t.joints.find(w.entity.id()); held != t.joints.end()) {
            if (tuning == held->second.tuning) continue;
            tune(*held->second.constraint, tuning);
            held->second.tuning = tuning;
            held->second.joint = w.joint;
            bi.ActivateConstraint(held->second.constraint.GetPtr());
            continue;
        }
        JointEntry e;
        e.hash = p.hash;
        e.body_a = p.a;
        e.body_b = p.b;
        e.joint = w.joint;
        e.scale_a = p.sa;
        e.scale_b = p.sb;
        const JointEntry* made = add_joint(frame, t, w.entity.id(), std::move(e));
        if (made == nullptr) { refuse_once(t, w.entity, "a joint's anchor is not finite or lies more than 1e6 m from its body"); continue; }
        bi.ActivateConstraint(made->constraint.GetPtr());
        ++t.joints_made;
        changed = true;
    }
    if (changed) apply_pairs(world, t);
    core::counter("joints", "physics", static_cast<std::int64_t>(t.joints.size()));
}

void power_joints(Table& t, bool on) {
    if (t.joints_powered == 0) return;
    for (auto& [id, j] : t.joints) {
        const JointTuning& u = j.tuning;
        if (u.motor == 0) continue;
        const JPH::EMotorState state = !on ? JPH::EMotorState::Off : u.motor == static_cast<std::uint8_t>(JointMotorMode::Velocity) ? JPH::EMotorState::Velocity : JPH::EMotorState::Position;
        const JPH::MotorSettings settings(u.frequency, u.damping, u.strength, u.strength);
        if (j.constraint->GetSubType() == JPH::EConstraintSubType::Hinge) {
            auto& h = static_cast<JPH::HingeConstraint&>(*j.constraint);
            h.GetMotorSettings() = settings;
            h.SetTargetAngularVelocity(u.speed);
            h.SetTargetAngle(u.target);
            h.SetMotorState(state);
        } else if (j.constraint->GetSubType() == JPH::EConstraintSubType::Slider) {
            auto& s = static_cast<JPH::SliderConstraint&>(*j.constraint);
            s.GetMotorSettings() = settings;
            s.SetTargetVelocity(u.speed);
            s.SetTargetPosition(u.target);
            s.SetMotorState(state);
        }
    }
}

void break_joints(ecs::World& world, Table& t, float seconds) {
    t.joint_seconds = seconds;
    if (t.joints_breakable == 0) return;
    std::vector<std::uint64_t> gone;
    for (const auto& [id, j] : t.joints) {
        if (!(j.tuning.break_force > 0) && !(j.tuning.break_torque > 0)) continue;
        const Load load = load_of(*j.constraint, seconds);
        if (!(j.tuning.break_force > 0 && load.force > j.tuning.break_force) && !(j.tuning.break_torque > 0 && load.torque > j.tuning.break_torque)) continue;
        ContactEventWorld e;
        e.kind = ContactEvent::Kind::JointBreak;
        e.a = ecs::Entity::from_id(id);
        e.b = ecs::Entity::from_id(j.body_b);
        e.point = from_jolt_r(anchor_at(*j.constraint->GetBody2(), j.constraint->GetConstraintToBody2Matrix()));
        if (planar(j.constraint->GetBody2()->GetObjectLayer())) e.point = OriginFrame(world).place_to_world(e.point);
        e.speed = std::min(load.force, 1e9f);
        t.events.push_back(e);
        gone.push_back(id);
    }
    for (const std::uint64_t id : gone) {
        if (Joint* joint = world.get<Joint>(ecs::Entity::from_id(id))) joint->broken = true;
        drop_joint(t, id);
    }
}

void drop_joints_of(Table& t, std::uint64_t body) {
    for (auto at = t.joints_by_body.lower_bound({body, 0}); at != t.joints_by_body.end() && at->first == body; at = t.joints_by_body.lower_bound({body, 0})) {
        remove_joint(t, t.joints.find(at->second));
        t.joint_pairs_dirty = true;
    }
}

bool joint_current(ecs::World& world, const Table& t, std::uint64_t id, const JointEntry& entry) {
    const ecs::Entity e = ecs::Entity::from_id(id);
    const Joint* j = world.alive(e) && world.enabled(e) ? world.get_read<Joint>(e) : nullptr;
    if (j == nullptr || j->broken || !finite(*j)) return false;
    const ecs::Entity a = body_a_of(*j, e), b = body_b_of(*j);
    if (a.id() != entry.body_a || (b.valid() ? b.id() : 0) != entry.body_b || !world.alive(a) || (b.valid() && !world.alive(b))) return false;
    const auto ea = t.bodies.find(entry.body_a), eb = t.bodies.find(entry.body_b);
    if (ea == t.bodies.end() || (entry.body_b != 0 && eb == t.bodies.end())) return false;
    const OriginFrame frame(world);
    const std::uint64_t hash = joint_hash(*j, entry.body_a, entry.body_b, ea->second, entry.body_b != 0 ? &eb->second : nullptr, body_scale(frame, world, a), entry.body_b != 0 ? body_scale(frame, world, b) : JPH::Vec3::sOne());
    return hash == entry.hash && tuning_of(*j) == entry.tuning;
}

bool joint_source(ecs::World& world, std::uint64_t id, Joint& joint, JPH::Vec3& scale_a, JPH::Vec3& scale_b) {
    const ecs::Entity e = ecs::Entity::from_id(id);
    const Joint* j = world.alive(e) ? world.get_read<Joint>(e) : nullptr;
    if (j == nullptr) return false;
    const ecs::Entity a = body_a_of(*j, e), b = body_b_of(*j);
    if (!world.alive(a) || (b.valid() && !world.alive(b))) return false;
    joint = *j;
    const OriginFrame frame(world);
    scale_a = body_scale(frame, world, a);
    scale_b = b.valid() ? body_scale(frame, world, b) : JPH::Vec3::sOne();
    return true;
}

JPH::TwoBodyConstraint* restore_joint(const OriginFrame& frame, Table& t, std::uint64_t id, const Joint& joint, JPH::Vec3 scale_a, JPH::Vec3 scale_b, std::uint64_t hash) {
    if (const auto held = t.joints.find(id); held != t.joints.end()) {
        JointEntry& j = held->second;
        if (j.hash != hash) return nullptr;
        const JointTuning tuning = tuning_of(joint);
        if (!(tuning == j.tuning)) tune(*j.constraint, tuning);
        j.tuning = tuning;
        j.joint = joint;
        return j.constraint.GetPtr();
    }
    const ecs::Entity a = body_a_of(joint, ecs::Entity::from_id(id)), b = body_b_of(joint);
    const auto ea = t.bodies.find(a.id()), eb = b.valid() ? t.bodies.find(b.id()) : t.bodies.end();
    if (a == b || !finite(joint) || ea == t.bodies.end() || (b.valid() && eb == t.bodies.end())) return nullptr;
    JointEntry e;
    e.hash = joint_hash(joint, a.id(), b.valid() ? b.id() : 0, ea->second, b.valid() ? &eb->second : nullptr, scale_a, scale_b);
    if (e.hash != hash) return nullptr;
    e.body_a = a.id();
    e.body_b = b.valid() ? b.id() : 0;
    e.joint = joint;
    e.scale_a = scale_a;
    e.scale_b = scale_b;
    const JointEntry* made = add_joint(frame, t, id, std::move(e));
    return made != nullptr ? made->constraint.GetPtr() : nullptr;
}

void apply_joint_pairs(ecs::World& world, Table& t) {
    t.joint_pairs_dirty = false;
    apply_pairs(world, t);
}

void drop_all_joints(Table& t) {
    for (auto& [id, j] : t.joints) t.system->RemoveConstraint(j.constraint.GetPtr());
    t.joints.clear();
    t.joints_by_body.clear();
}

void drop_joint(Table& t, std::uint64_t joint) {
    const auto it = t.joints.find(joint);
    if (it == t.joints.end()) return;
    remove_joint(t, it);
    t.joint_pairs_dirty = true;
}

}  // namespace jage::physics::detail

namespace jage::physics {

using namespace detail;

Quat joint_space_rotation(ecs::World& world, ecs::Entity entity) {
    JPH::RVec3 position;
    JPH::Vec3 scale;
    JPH::Quat rotation;
    bool parented = false, has_wp = false;
    const OriginFrame of(world);
    world_pose(of, world, entity, position, rotation, scale, parented, has_wp);
    return frame_of(of, world.has<Body2D>(entity)).rot_to_local(rotation);
}

JointStats joint_stats(ecs::World& world) {
    JointStats s;
    const Table* t = find_table(world);
    if (t == nullptr) return s;
    s.joints = static_cast<std::uint32_t>(t->joints.size());
    s.waiting = t->joints_waiting;
    s.made = t->joints_made;
    return s;
}

bool joint_active(ecs::World& world, ecs::Entity joint) {
    const Table* t = find_table(world);
    return t != nullptr && t->joints.contains(joint.id());
}

JointState joint_state(ecs::World& world, ecs::Entity joint) {
    JointState s;
    const Table* t = find_table(world);
    if (t == nullptr) return s;
    const auto it = t->joints.find(joint.id());
    if (it == t->joints.end()) return s;
    const JPH::TwoBodyConstraint& c = *it->second.constraint;
    s.active = true;
    if (c.GetSubType() == JPH::EConstraintSubType::Hinge) s.position = static_cast<const JPH::HingeConstraint&>(c).GetCurrentAngle() / kDegrees;
    else if (c.GetSubType() == JPH::EConstraintSubType::Slider) s.position = static_cast<const JPH::SliderConstraint&>(c).GetCurrentPosition();
    else if (c.GetSubType() == JPH::EConstraintSubType::Distance)
        s.position = static_cast<float>((anchor_at(*c.GetBody2(), c.GetConstraintToBody2Matrix()) - anchor_at(*c.GetBody1(), c.GetConstraintToBody1Matrix())).Length());
    const Load load = load_of(c, t->joint_seconds);
    s.force = load.force;
    s.torque = load.torque;
    return s;
}

namespace {

ecs::Entity bench_box(ecs::World& w, Vec3 at, Vec3 size, bool dynamic) {
    const ecs::Entity e = w.create<scene::Transform, Collider>();
    w.get<scene::Transform>(e)->position = at;
    w.get<Collider>(e)->size = size;
    if (dynamic) {
        w.add(e, ecs::type_id<RigidBody>());
        w.get<RigidBody>(e)->allow_sleep = false;  // every body stays active: the cost of a busy scene
    }
    return e;
}

}  // namespace

// Chains of ten 0.6 m links along +x, 0.1 m apart, four metres above a floor; link k joins link k - 1 by kind k % 4 with limits.
JointBenchReport run_joint_bench(std::uint32_t bodies, std::uint32_t steps, bool jointed, std::uint32_t parallel_bodies, bool staged) {
    JointBenchReport r;
    r.bodies = bodies;
    r.steps = steps;
    link_physics_components();
    if (!jobs::started()) jobs::start();
    ecs::World w;
    const ecs::Entity settings = w.create<PhysicsSettings>();
    w.get<PhysicsSettings>(settings)->parallel_bodies = parallel_bodies;
    (void)bench_box(w, {0, -0.5f, 0}, {400, 1, 400}, false);
    constexpr std::uint32_t kLinks = 10;
    const std::uint32_t chains = (bodies + kLinks - 1) / kLinks;
    std::uint32_t side = 1;
    while (std::uint64_t{side} * side < chains) ++side;
    std::vector<ecs::Entity> links;
    std::vector<std::pair<ecs::Entity, Joint>> joints;
    links.reserve(bodies);
    for (std::uint32_t i = 0; i < bodies; ++i) {
        const std::uint32_t chain = i / kLinks, link = i % kLinks;
        const Vec3 at{static_cast<float>(chain % side) * 8.0f + static_cast<float>(link) * 0.7f, 4.0f + 0.3f * static_cast<float>(chain % 3), static_cast<float>(chain / side) * 2.0f};
        links.push_back(bench_box(w, at, {0.6f, 0.25f, 0.25f}, true));
        if (!jointed || link == 0) continue;
        Joint j;
        j.kind = static_cast<JointKind>(link % 4);
        j.body_b = schema::EntityRef{links[i - 1].id()};
        j.anchor_a = {-0.35f, 0, 0};
        j.anchor_b = {0.35f, 0, 0};
        j.rotation_a = j.rotation_b = j.kind == JointKind::Hinge ? Quat{0, 0.70710678f, 0, 0.70710678f} : Quat{};
        j.limit_min = -45;
        j.limit_max = 60;
        j.swing_limit = 35;
        joints.emplace_back(links[i], j);
    }
    auto add = [&](int parity) {
        for (std::size_t k = 0; k < joints.size(); ++k) {
            if (parity >= 0 && static_cast<int>(k % 2) != parity) continue;
            w.add(joints[k].first, ecs::type_id<Joint>());
            *w.get<Joint>(joints[k].first) = joints[k].second;
        }
        sync(w);
    };
    if (staged && joints.size() > 1) {
        add(1);
        add(0);
        // one mid-chain joint goes and comes back: Jolt moves its last constraint into the gap
        const std::size_t k = std::min(joints.size() - 1, joints.size() / 2 + 4);
        w.remove(joints[k].first, ecs::type_id<Joint>());
        sync(w);
        w.add(joints[k].first, ecs::type_id<Joint>());
        *w.get<Joint>(joints[k].first) = joints[k].second;
        sync(w);
    } else {
        add(-1);
    }
    r.joints = joint_stats(w).joints;
    const std::int64_t t0 = platform::monotonic_ns();
    for (std::uint32_t s = 0; s < steps; ++s) step(w, 1.0f / 60);
    r.step_us = static_cast<double>(platform::monotonic_ns() - t0) / 1000.0 / std::max<std::uint32_t>(1, steps);
    r.hash = state_hash(w);
    r.job_steps = stats(w).job_steps;
    release(w);
    return r;
}

double run_joint_removal_bench(std::uint32_t joints, std::uint32_t removed) {
    link_physics_components();
    ecs::World w;
    std::vector<ecs::Entity> gone;
    ecs::Entity previous{};
    for (std::uint32_t i = 0, made = 0; made < joints; ++i) {
        const ecs::Entity link = bench_box(w, {static_cast<float>(i % 10) * 0.7f, 4, static_cast<float>(i / 10) * 2.0f}, {0.6f, 0.25f, 0.25f}, true);
        if (i % 10 != 0) {
            w.add(link, ecs::type_id<Joint>());
            Joint& j = *w.get<Joint>(link);
            j.body_b = schema::EntityRef{previous.id()};
            j.anchor_a = {-0.35f, 0, 0};
            j.anchor_b = {0.35f, 0, 0};
            ++made;
        }
        previous = link;
    }
    for (std::uint32_t i = 0; i < removed; ++i) gone.push_back(bench_box(w, {-50.0f - static_cast<float>(i % 40), 4, static_cast<float>(i / 40) * 2.0f}, {0.5f, 0.5f, 0.5f}, true));
    sync(w);
    for (const ecs::Entity e : gone) w.destroy(e);
    const std::int64_t t0 = platform::monotonic_ns();
    sync(w);
    const double us = static_cast<double>(platform::monotonic_ns() - t0) / 1000.0;
    release(w);
    return us;
}

namespace {

// joints: two runs of the bench's falling chains give one hash, and a point pendulum keeps its length
bool probe_joints() {
    const JointBenchReport a = run_joint_bench(40, 120, true), b = run_joint_bench(40, 120, true);
    if (a.joints != 36 || a.hash != b.hash) { core::emit(core::Severity::Error, "physics", "two runs of the joint bench differ or it made the wrong joints"); return false; }
    link_physics_components();
    ecs::World w;
    const ecs::Entity bob = bench_box(w, {1, 5, 0}, {0.2f, 0.2f, 0.2f}, true);
    w.add(bob, ecs::type_id<Joint>());
    w.get<Joint>(bob)->anchor_a = {-1, 0, 0};
    w.get<Joint>(bob)->anchor_b = {0, 5, 0};
    for (int i = 0; i < 120; ++i) step(w, 1.0f / 60);
    const Vec3 p = w.get_read<scene::Transform>(bob)->position;
    const float length = std::sqrt(p.x * p.x + (p.y - 5) * (p.y - 5) + p.z * p.z);
    release(w);
    if (std::fabs(length - 1) > 0.01f) { core::emit(core::Severity::Error, "physics", "a pendulum's point joint did not hold its length: " + std::to_string(length)); return false; }
    return true;
}

}  // namespace
}  // namespace jage::physics

JAGE_TEST_SCENE_PROBE("joints", "physics", &jage::physics::probe_joints);
