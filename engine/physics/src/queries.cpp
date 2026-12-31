// Ray, sweep and overlap queries, the character moves on sweeps, and queries against the recorded history (manual 35).
#include "jolt.hpp"
#include "mesh_reads.hpp"

#include <Jolt/Geometry/ConvexSupport.h>
#include <Jolt/Geometry/GJKClosestPoint.h>
#include <Jolt/Physics/Collision/AABoxCast.h>
#include <Jolt/Physics/Collision/Shape/TriangleShape.h>

#include <algorithm>
#include <cmath>
#include <compare>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <type_traits>
#include <utility>

#include "jage/animation/constraint.hpp"
#include "jage/animation/system.hpp"
#include "jage/scene/transform.hpp"
#include "jage/core/profiler.hpp"
#include "jage/ecs/hierarchy.hpp"

namespace jage::physics::detail {

bool own_bone(const ecs::World& w, ecs::Entity body, ecs::Entity caster) {
    if (!caster.valid() || !w.alive(body)) return false;
    const auto* bone = w.get_read<animation::RagdollBone>(body);
    if (bone == nullptr) return false;
    for (ecs::Entity p = ecs::Entity::from_id(bone->character.id); p.valid() && w.alive(p); p = ecs::parent_of(w, p)) {
        if (p == caster) return true;
        if (w.has<RigidBody>(p) || w.has<CharacterMotor>(p)) return false;
    }
    return false;
}

bool BodyFilterOf::ShouldCollideLocked(const JPH::Body& b) const {
    if (planar(b.GetObjectLayer()) != f_.plane_2d) return false;
    if (f_.motor_2d && (b.GetObjectLayer() & kOneWay) != 0 && (f_.pass_one_way || f_.rise_2d > b.GetLinearVelocity().GetY() || f_.foot_y + 0.02f < b.GetWorldSpaceBounds().mMax.GetY())) return false;
    if (f_.ignore.valid() && b.GetUserData() == f_.ignore.id()) return false;
    if (!b.IsStatic() && own_bone(w_, ecs::Entity::from_id(b.GetUserData()), f_.ignore)) return false;
    if (f_.ignore_also.valid() && b.GetUserData() == f_.ignore_also.id()) return false;
    if (b.IsSensor() && !f_.triggers) return false;
    if (!(b.IsStatic() ? f_.statics : b.IsKinematic() ? f_.kinematics : f_.dynamics)) return false;
    return !hangs_below(w_, b.GetUserData(), f_.ignore_below);
}

bool hit_less(const Hit& a, const Hit& b) {
    if (a.distance != b.distance) return a.distance < b.distance;
    if (a.entity.id() != b.entity.id()) return a.entity.id() < b.entity.id();
    if (a.body.id() != b.body.id()) return a.body.id() < b.body.id();
    if (a.chunk != b.chunk) return a.chunk < b.chunk;
    return a.stable_id < b.stable_id;
}

bool hit_world_less(const HitWorld& a, const HitWorld& b) {
    if (a.distance != b.distance) return a.distance < b.distance;
    if (a.entity.id() != b.entity.id()) return a.entity.id() < b.entity.id();
    if (a.body.id() != b.body.id()) return a.body.id() < b.body.id();
    if (a.chunk != b.chunk) return a.chunk < b.chunk;
    return a.stable_id < b.stable_id;
}

// overlaps name each collider or block record once
bool same_collider(const Hit& a, const Hit& b) { return a.entity.id() == b.entity.id() && a.chunk == b.chunk && a.stable_id == b.stable_id; }
bool same_collider_world(const HitWorld& a, const HitWorld& b) { return a.entity.id() == b.entity.id() && a.chunk == b.chunk && a.stable_id == b.stable_id; }
bool collider_less(const Hit& a, const Hit& b) {
    if (a.entity.id() != b.entity.id()) return a.entity.id() < b.entity.id();
    if (a.chunk != b.chunk) return a.chunk < b.chunk;
    if (a.stable_id != b.stable_id) return a.stable_id < b.stable_id;
    if (hit_less(a, b) || hit_less(b, a)) return hit_less(a, b);
    const float x[6] = {a.point.x, a.point.y, a.point.z, a.normal.x, a.normal.y, a.normal.z}, y[6] = {b.point.x, b.point.y, b.point.z, b.normal.x, b.normal.y, b.normal.z};
    return std::lexicographical_compare(x, x + 6, y, y + 6);  // one collider's equally near points: the same pick on every standard library
}
bool collider_world_less(const HitWorld& a, const HitWorld& b) {
    if (a.entity.id() != b.entity.id()) return a.entity.id() < b.entity.id();
    if (a.chunk != b.chunk) return a.chunk < b.chunk;
    if (a.stable_id != b.stable_id) return a.stable_id < b.stable_id;
    if (hit_world_less(a, b) || hit_world_less(b, a)) return hit_world_less(a, b);
    const double x[6] = {a.point.x, a.point.y, a.point.z, static_cast<double>(a.normal.x), static_cast<double>(a.normal.y), static_cast<double>(a.normal.z)};
    const double y[6] = {b.point.x, b.point.y, b.point.z, static_cast<double>(b.normal.x), static_cast<double>(b.normal.y), static_cast<double>(b.normal.z)};
    return std::lexicographical_compare(x, x + 6, y, y + 6);
}

bool trigger_leaf(const Table& t, std::uint64_t collider) {
    const auto it = t.leaf_of.find(collider);
    return it != t.leaf_of.end() && it->second->trigger;
}

HitWorld make_hit_world(const Table& t, const JPH::Body& b, const JPH::SubShapeID& sub, double distance, JPH::RVec3Arg point, JPH::Vec3Arg normal) {
    HitWorld h;
    if ((b.GetUserData() & kBlockTag) != 0) {
        (void)block_leaf(t, b.GetShape(), sub, h.stable_id, h.chunk);
    } else {
        h.body = ecs::Entity::from_id(b.GetUserData());
        const std::uint64_t collider = b.GetShape()->GetSubShapeUserData(sub);
        h.entity = collider != 0 ? ecs::Entity::from_id(collider) : h.body;
    }
    h.distance = distance;
    h.point = from_jolt_r(point);
    h.normal = from_jolt(normal);
    return h;
}

LocalShape::LocalShape(const QueryShape& s) {
    ensure_jolt();
    const JPH::Vec3 size = to_jolt(s.size).Abs();
    switch (s.kind) {
        case QueryShapeKind::Box: {
            const JPH::Vec3 half = JPH::Vec3::sMax(size * 0.5f, JPH::Vec3::sReplicate(1e-3f));
            shape_.emplace<JPH::BoxShape>(half, std::min(JPH::cDefaultConvexRadius, half.ReduceMin() * 0.5f));
            break;
        }
        case QueryShapeKind::Capsule: {
            const float r = std::max(1e-3f, size.GetX() * 0.5f);
            const float half = size.GetY() * 0.5f - r;
            if (half <= 1e-4f) shape_.emplace<JPH::SphereShape>(r);
            else shape_.emplace<JPH::CapsuleShape>(half, r);
            break;
        }
        case QueryShapeKind::Sphere:
        default: shape_.emplace<JPH::SphereShape>(std::max(1e-3f, size.GetX() * 0.5f)); break;
    }
    get().SetEmbedded();
}

const JPH::Shape& LocalShape::get() const {
    if (const auto* box = std::get_if<JPH::BoxShape>(&shape_)) return *box;
    if (const auto* capsule = std::get_if<JPH::CapsuleShape>(&shape_)) return *capsule;
    return *std::get_if<JPH::SphereShape>(&shape_);
}

}  // namespace jage::physics::detail

namespace jage::physics {
namespace {

using namespace detail;

// What a collider the cast starts inside of is to it: met, met only when the cast goes deeper into it, or passed through.
enum class Inside : std::uint8_t { Meet, LeaveUnlessDeeper, Pass };

// What a shape cast meets besides Jolt's own back-face rule (manual 35, "Characters").
struct CastRule {
    bool any_convex = false;     // a convex collider whose contact normal points against the cast too (a push-out finding what it is inside of)
    float skip_below = -2;       // contacts whose push out points no higher than this (y of the unit push) are left out
    Inside inside = Inside::Meet;
    LightBodies* light = nullptr;  // passed through when the cast starts inside of them
};

bool lighter(const JPH::Body& b, const LightBodies& light) {
    return b.IsDynamic() && b.GetUserData() != light.ground && b.GetMotionProperties()->GetInverseMass() * light.mass > 1;
}

bool figure_part(const ecs::World& w, ecs::Entity e) {
    for (; e.valid() && w.alive(e); e = ecs::parent_of(w, e))
        if (w.has<CharacterMotor>(e) || w.has<animation::RagdollBone>(e) || w.has<animation::Attachment>(e) || w.has<animation::FootPlacement>(e) || w.has<animation::FootLock>(e)) return true;
    return false;
}

struct HitKey {
    float fraction;
    bool block;
    std::uint64_t collider;
    auto operator<=>(const HitKey&) const = default;
};

struct SweepContact {
    JPH::RVec3 com;
    JPH::Vec3 point, axis;
    HitKey key;
    JPH::BodyID body;
    JPH::SubShapeID sub;
    float fraction, depth;

    SweepContact(HitKey k, JPH::RVec3Arg c, const JPH::ShapeCastResult& r)
        : com(c), point(r.mContactPointOn2), axis(r.mPenetrationAxis), key(k), body(r.mBodyID2), sub(r.mSubShapeID2), fraction(r.mFraction), depth(r.mPenetrationDepth) {}
};

struct GroundTest {
    float min_floor;
    Vec3d center;
    const OriginFrame* local = nullptr;
    Vec3 normal{};
    double barrier = std::numeric_limits<double>::infinity();

    std::vector<SweepContact>* edges = nullptr;

    void remember(HitKey key, JPH::RVec3Arg com, const JPH::ShapeCastResult& hit) {
        if (!edges) {
            thread_local std::vector<SweepContact> scratch;
            scratch.clear();
            edges = &scratch;
        }
        edges->emplace_back(key, com, hit);
    }

    bool accepts(ecs::World& world, const HitWorld& h, JPH::Vec3 up, const QueryFilter& filter);
};

// The first hit of a cast: the smallest early-out fraction (a penetration counts as its negative depth), a tie to the lower collider
// id, triggers skipped unless asked. It narrows the cast as it goes, where collecting every hit and sorting them does not.
template <class Base, class Result>
class FirstHit final : public Base {
public:
    FirstHit(const Table& t, bool triggers, CastRule rule = {}, JPH::Vec3 direction = JPH::Vec3::sZero(), JPH::Vec3 up = JPH::Vec3::sAxisY())
        : t_(t), triggers_(triggers), rule_(rule), direction_(direction), up_(up) {}
    const ecs::World* foot_world = nullptr;
    GroundTest* ground = nullptr;
    HitKey best{};
    void set_com(JPH::RVec3Arg com) noexcept { current_com_ = com; }
    void AddHit(const Result& r) override {
        // the tie key: the collider's entity id, or a block record's stable id with the block bit
        std::uint64_t collider = 0;
        std::uint32_t chunk = 0;
        bool block = false;
        const JPH::Shape* root = this->GetContext()->mShape.GetPtr();
        if (block_leaf(t_, root, r.mSubShapeID2, collider, chunk) != nullptr) {
            if (terrain_discards(t_, root, r.mSubShapeID2)) return;
            block = true;
        } else {
            collider = this->GetContext()->GetSubShapeUserData(r.mSubShapeID2);
            if (!triggers_ && trigger_leaf(t_, collider)) return;
            if (foot_world && figure_part(*foot_world, ecs::Entity::from_id(collider))) return;
        }
        const double at = from_ + static_cast<double>(r.GetEarlyOutFraction()) * span_;
        const HitKey key{near_ ? static_cast<float>(at) : r.GetEarlyOutFraction(), block, collider};
        if constexpr (std::is_same_v<Result, JPH::ShapeCastResult>) {
            // the direction that moves the shape out of the collider; a contact within 0.06 degrees of the cast's normal plane is along it
            const JPH::Vec3 out = -r.mPenetrationAxis.NormalizedOr(JPH::Vec3::sZero());
            if (out.Dot(up_) <= rule_.skip_below) return;
            const bool started_inside = r.mFraction <= 0;
            if (started_inside && rule_.light != nullptr && out.Dot(up_) < rule_.light->floor) {
                const JPH::Body* b = t_.system->GetBodyLockInterfaceNoLock().TryGetBody(r.mBodyID2);
                if (b != nullptr && lighter(*b, *rule_.light)) { rule_.light->met = true; return; }
            }
            if (started_inside && (rule_.inside == Inside::Pass || (rule_.inside == Inside::LeaveUnlessDeeper && out.Dot(direction_) >= -1e-3f))) return;
            if (found && key >= best) return;
            // A steep contact can be a ledge. Check its faces after the cast, before letting it hide a floor.
            if (ground && ((ground->local ? ground->local->dir_to_local(out).y : out.Dot(up_)) < ground->min_floor || terrain_rim(t_, root, r.mSubShapeID2))) {
                ground->remember(key, current_com_, r);
                return;
            }
        } else if (found && key >= best) return;
        found = true;
        best = key;
        hit = r;
        hit_com = current_com_;
        distance = at;
        hit_from = from_;
        hit_span = span_;
        // Jolt reports only hits strictly nearer than this, so one float step past the best keeps a tied hit coming to the id comparison
        const float e = near_ ? back(key.fraction) : std::nextafter(key.fraction, kUp);
        if (e < this->GetEarlyOutFraction()) this->UpdateEarlyOutFraction(e);
    }
    // A ray's part [from, from + span] near the next body: the key becomes the reported distance, Jolt's early out that part's fraction.
    void near_body(double from, double span) {
        near_ = true;
        from_ = from;
        span_ = span;
        if (found) this->ResetEarlyOutFraction(back(best.fraction));
        else this->ResetEarlyOutFraction();
    }
    bool found = false;
    Result hit{};
    JPH::RVec3 hit_com = JPH::RVec3::sZero();
    double distance = 0, hit_from = 0, hit_span = 1;  // near_body: the hit's distance and its part
private:
    static constexpr float kUp = std::numeric_limits<float>::infinity();
    // the part's fraction one float step past a reported distance, a step more for the rounding back
    float back(float key) const {
        const double d = static_cast<double>(std::nextafter(key, kUp));
        return std::nextafter(static_cast<float>(span_ > 0 ? (d - from_) / span_ : 0), kUp);
    }
    bool near_ = false;
    double from_ = 0, span_ = 1;
    const Table& t_;
    bool triggers_ = false;
    CastRule rule_;
    JPH::Vec3 direction_;
    JPH::Vec3 up_ = JPH::Vec3::sAxisY();
    JPH::RVec3 current_com_ = JPH::RVec3::sZero();
};

// Queries near each body (manual 35, "Long queries"): the narrow phase gets the part within kNear of the body's bounds.
constexpr double kNear = 1.0;

struct D3 {
    double x = 0, y = 0, z = 0;
};
double dbl(float v) { return static_cast<double>(v); }
D3 dvec(JPH::Vec3Arg v) { return {dbl(v.GetX()), dbl(v.GetY()), dbl(v.GetZ())}; }
D3 dvec(const Vec3d& v) { return {v.x, v.y, v.z}; }
D3 dvec_r(JPH::RVec3Arg v) { return {v.GetX(), v.GetY(), v.GetZ()}; }
D3 along(D3 o, D3 d, double t) { return {o.x + d.x * t, o.y + d.y * t, o.z + d.z * t}; }
JPH::Vec3 fvec(D3 v) { return JPH::Vec3(static_cast<float>(v.x), static_cast<float>(v.y), static_cast<float>(v.z)); }
JPH::RVec3 rvec(D3 v) { return JPH::RVec3(v.x, v.y, v.z); }
JPH::Vec3 minus(D3 a, JPH::RVec3Arg b) { return fvec({a.x - b.GetX(), a.y - b.GetY(), a.z - b.GetZ()}); }
JPH::RVec3 plus_r(JPH::Vec3Arg a, JPH::RVec3Arg com) { return JPH::RVec3(dbl(a.GetX()) + com.GetX(), dbl(a.GetY()) + com.GetY(), dbl(a.GetZ()) + com.GetZ()); }

// The broad phase's float slack in metres: a centimetre, float ULP margin at large coordinates, and a millionth of the length.
double slack(double length, D3 o = {}) {
    const double far = std::max({std::fabs(o.x), std::fabs(o.y), std::fabs(o.z)});
    return 0.01 + 1e-6 * length + 2e-6 * far;
}

// The part [from, to] of o + d t, t in [0, length], inside `box` grown by `grow` (per axis) and kNear; false when it misses.
bool span_near(const JPH::AABox& box, JPH::Vec3Arg grow, D3 o, D3 d, double length, double& from, double& to) {
    from = 0;
    to = length;
    const double oo[3] = {o.x, o.y, o.z}, dd[3] = {d.x, d.y, d.z};
    for (unsigned i = 0; i < 3; ++i) {
        const double lo = dbl(box.mMin[i]) - dbl(grow[i]) - kNear, hi = dbl(box.mMax[i]) + dbl(grow[i]) + kNear;
        if (dd[i] == 0) {
            if (oo[i] < lo || oo[i] > hi) return false;
            continue;
        }
        double a = (lo - oo[i]) / dd[i], b = (hi - oo[i]) / dd[i];
        if (a > b) std::swap(a, b);
        from = std::max(from, a);
        to = std::min(to, b);
        if (from > to) return false;
    }
    return true;
}

// Every body the broad phase passes to it goes to `f(collector, result)`.
template <class Base, class F>
class EachBody final : public Base {
public:
    explicit EachBody(F f) : f_(std::move(f)) {}
    void AddHit(const typename Base::ResultType& r) override { f_(*this, r); }
    void finish() { this->ForceEarlyOut(); }
    void lower_early_out(float fraction) {
        if (fraction < this->GetEarlyOutFraction()) this->UpdateEarlyOutFraction(fraction);
    }
private:
    F f_;
};
template <class Base, class F>
EachBody<Base, F> each_body(F f) { return EachBody<Base, F>(std::move(f)); }

// The body behind a broad-phase result, locked, when the filter takes it.
template <class Filter, class Use>
void with_body(const Table& t, const Filter& bodyf, JPH::BodyID id, Use&& use) {
    if (!bodyf.ShouldCollide(id)) return;
    JPH::BodyLockRead lock(t.system->GetBodyLockInterfaceNoLock(), id);
    if (!lock.SucceededAndIsInBroadPhase() || !bodyf.ShouldCollideLocked(lock.GetBody())) return;
    use(lock.GetBody());
}

// A ray's part [from, from + span] in the frame of a body's centre of mass, scaled as Jolt's TransformedShape does.
JPH::RayCast near_ray(const JPH::TransformedShape& ts, D3 o, D3 d, JPH::Vec3Arg dir, double from, double span) {
    const JPH::Quat inv = ts.mShapeRotation.Conjugated();
    const JPH::Vec3 scale = ts.GetShapeScale().Reciprocal();
    return {inv * minus(along(o, d, from), ts.mShapePositionCOM) * scale, inv * (dir * static_cast<float>(span)) * scale};
}

#if defined(_MSC_VER) && !defined(__clang__)
#pragma warning(push)
#pragma warning(disable : 4324)  // Jolt's aligned support buffers pad it
#endif
// A convex shape and the leaf its start contact names, in the frame at the body's centre of mass (manual 35, "Starts in contact").
class Touch {
public:
    Touch(const JPH::TransformedShape& body, const JPH::ShapeCast& cast, const JPH::CollideShapeResult& r) : shape_(static_cast<const JPH::ConvexShape&>(*cast.mShape)), at_(cast.mCenterOfMassStart) {
        JPH::TransformedShape local = body;
        local.mShapePositionCOM = JPH::RVec3::sZero();
        JPH::SubShapeID rest;
        convex_ = local.GetSubShapeTransformedShape(r.mSubShapeID2, rest);
        if (convex_.mShape->GetType() == JPH::EShapeType::Convex) {
            leaf_ = static_cast<const JPH::ConvexShape*>(convex_.mShape.GetPtr());
            leaf_at_ = convex_.GetCenterOfMassTransform().ToMat44();
            scale_ = convex_.GetShapeScale();
        } else {
            Face face;
            local.GetSupportingFace(r.mSubShapeID2, r.mPenetrationAxis, JPH::RVec3::sZero(), face);
            if (face.size() != 3) return;
            triangle_.emplace(face[0], face[1], face[2]);
            triangle_->SetEmbedded();
            leaf_ = &*triangle_;
        }
        own_ = shape_.GetSupportFunction(kWhole, own_buffer_, JPH::Vec3::sOne());
        other_ = leaf_->GetSupportFunction(kWhole, other_buffer_, scale_);
    }
    Touch(const Touch&) = delete;
    Touch& operator=(const Touch&) = delete;
    [[nodiscard]] bool known() const { return leaf_ != nullptr; }
    // each point on its shape, as far apart as the depth says, and no deeper than the shapes overlap along the normal
    [[nodiscard]] bool holds(const JPH::CollideShapeResult& r) const {
        const JPH::Vec3 out = outward(r), p1 = r.mContactPointOn1, p2 = r.mContactPointOn2;
        const JPH::TransformedConvexObject own(at_, *own_), other(leaf_at_, *other_);
        const float top = out.Dot(other.GetSupport(out)), low = out.Dot(own.GetSupport(-out));
        if (r.mPenetrationDepth > std::max(0.0f, top - low) + kOff || std::fabs((p2 - p1).Length() - r.mPenetrationDepth) > kOff) return false;
        // deeper, the search's own normal leans a little; a triangle's may be its face's where the points are an edge's
        const bool exact = top - low < 0.01f && !triangle_;
        if (exact && (top - out.Dot(p2) > kOff || out.Dot(p1) - low > kOff || !(p1 + out * r.mPenetrationDepth).IsClose(p2, kOff * kOff))) return false;
        return nearest(own, at_.GetTranslation(), p1).IsClose(p1, kOff * kOff) && nearest(other, leaf_at_.GetTranslation(), p2).IsClose(p2, kOff * kOff);
    }
    // Asked with rounded corners, whose cores stay apart at no depth; a triangle's normal is known already.
    bool ask_rounded(JPH::CollideShapeResult& r) const {
        JPH::ClosestHitCollisionCollector<JPH::CollideShapeCollector> hit;
        JPH::CollideShapeSettings settings;
        settings.mMaxSeparationDistance = 0.074f;  // two corners rounded by 0.05 m stand back by 0.05 * (sqrt(3) - 1) each
        settings.mBackFaceMode = JPH::EBackFaceMode::CollideWithBackFaces;
        JPH::CollisionDispatch::sCollideShapeVsShape(&shape_, leaf_, JPH::Vec3::sOne(), scale_, at_, leaf_at_, JPH::SubShapeIDCreator(), JPH::SubShapeIDCreator(), settings, hit);
        if (!hit.HadHit()) return false;
        if (!triangle_) r.mPenetrationAxis = hit.mHit.mPenetrationAxis;
        r.mPenetrationDepth = std::max(0.0f, hit.mHit.mPenetrationDepth);
        r.mContactPointOn1 = hit.mHit.mContactPointOn1;
        r.mContactPointOn2 = hit.mHit.mContactPointOn2;
        return true;
    }
    // The corner, edge or face of each that touches, laid into the contact's plane: from one to the other and back leads to what both share.
    void share(JPH::CollideShapeResult& r) const {
        JPH::Vec3 out = outward(r);
        const JPH::TransformedConvexObject own(at_, *own_), other(leaf_at_, *other_);
        Face mine, theirs;
        shape_.GetSupportingFace(JPH::SubShapeID(), at_.Multiply3x3Transposed(out), JPH::Vec3::sOne(), at_, mine);
        leaf_->GetSupportingFace(JPH::SubShapeID(), leaf_at_.Multiply3x3Transposed(-out), scale_, leaf_at_, theirs);
        // a face's own plane, in double: at a corner kilometres away the least lean of a normal is centimetres
        Plane plane{dvec(other.GetSupport(out)), dvec(out)};
        if (!along_face(theirs, plane)) (void)along_face(mine, plane);
        out = fvec(plane.normal);
        const JPH::Vec3 high = other.GetSupport(out), deep = own.GetSupport(-out);
        const float depth = static_cast<float>(std::max(0.0, -plane.height(deep)));
        keep_touching(mine, plane, -1, deep);
        keep_touching(theirs, plane, 1, high);
        JPH::Vec3 p = mine[0];
        for (int i = 0; i < 64; ++i) {
            const JPH::Vec3 next = nearest(JPH::PolygonConvexSupport(mine), mine[0], nearest(JPH::PolygonConvexSupport(theirs), theirs[0], p));
            const bool there = next.IsClose(p, 1e-10f);
            p = next;
            if (there) break;
        }
        r.mPenetrationAxis = -out;
        r.mPenetrationDepth = depth;
        r.mContactPointOn2 = p;
        r.mContactPointOn1 = p - out * depth;
    }
private:
    using Face = JPH::Shape::SupportingFace;
    static constexpr float kOff = 0.5e-3f;
    static constexpr auto kWhole = JPH::ConvexShape::ESupportMode::IncludeConvexRadius;
    static JPH::Vec3 outward(const JPH::CollideShapeResult& r) { return -r.mPenetrationAxis.NormalizedOr(JPH::Vec3::sZero()); }
    struct Plane {
        D3 at, normal;
        [[nodiscard]] double height(JPH::Vec3Arg p) const { return (dbl(p.GetX()) - at.x) * normal.x + (dbl(p.GetY()) - at.y) * normal.y + (dbl(p.GetZ()) - at.z) * normal.z; }
    };
    // the plane becomes the face's where the two lie along each other
    static bool along_face(const Face& face, Plane& plane) {
        if (face.size() < 3) return false;
        const D3 o = dvec(face[0]), a = dvec(face[1]), b = dvec(face[2]);
        const D3 u{a.x - o.x, a.y - o.y, a.z - o.z}, v{b.x - o.x, b.y - o.y, b.z - o.z}, n{u.y * v.z - u.z * v.y, u.z * v.x - u.x * v.z, u.x * v.y - u.y * v.x};
        const double along = n.x * plane.normal.x + n.y * plane.normal.y + n.z * plane.normal.z, length = std::sqrt(n.x * n.x + n.y * n.y + n.z * n.z);
        if (!(std::fabs(along) > 0.9999 * length)) return false;
        const double unit = (along < 0 ? -1 : 1) / length;
        plane = {o, {n.x * unit, n.y * unit, n.z * unit}};
        return true;
    }
    // of a face the vertices as far to `side` of the plane as the shape's farthest point, that point where it has none, all moved into the plane
    static void keep_touching(Face& face, const Plane& plane, double side, JPH::Vec3Arg farthest) {
        const double reach = side * plane.height(farthest) - dbl(kOff);
        Face kept;
        for (const JPH::Vec3& v : face)
            if (side * plane.height(v) > reach) kept.push_back(v);
        if (kept.empty()) kept.push_back(farthest);
        for (JPH::Vec3& v : kept) v -= fvec(plane.normal) * static_cast<float>(plane.height(v));
        face = kept;
    }
    // the point of a convex object nearest to p, p itself inside of it
    template <typename Object>
    static JPH::Vec3 nearest(const Object& object, JPH::Vec3Arg inside, JPH::Vec3Arg p) {
        JPH::GJKClosestPoint gjk;
        JPH::Vec3 axis = p - inside, on, same;
        if (axis.IsNearZero()) return p;
        const float d = gjk.GetClosestPoints(object, JPH::PointConvexSupport{p}, 1e-5f, FLT_MAX, axis, on, same);
        return d > 0 && d < FLT_MAX ? on : JPH::Vec3(p);
    }
    const JPH::ConvexShape& shape_;
    JPH::Mat44 at_, leaf_at_ = JPH::Mat44::sIdentity();
    JPH::Vec3 scale_ = JPH::Vec3::sOne();
    std::optional<JPH::TriangleShape> triangle_;
    JPH::TransformedShape convex_;
    const JPH::ConvexShape* leaf_ = nullptr;
    JPH::ConvexShape::SupportBuffer own_buffer_, other_buffer_;
    const JPH::ConvexShape::Support* own_ = nullptr;
    const JPH::ConvexShape::Support* other_ = nullptr;
};
#if defined(_MSC_VER) && !defined(__clang__)
#pragma warning(pop)
#endif

// A cast that starts in contact, put right: at no depth Jolt's search finds no normal, takes the cast's direction for one and leaves points beside the shapes.
// False: the cast leaves the body.
bool settle_start(const JPH::TransformedShape& body, const JPH::ShapeCast& cast, bool back_faces, JPH::ShapeCastResult& r) {
    const float length = cast.mDirection.Length();
    const bool no_normal = r.mPenetrationAxis.IsClose(cast.mDirection, JPH::Square(1e-4f * length));
    const Touch touch(body, cast, r);
    if (!touch.known() || (!no_normal && touch.holds(r))) return true;
    if (!touch.ask_rounded(r) || !touch.holds(r)) touch.share(r);
    return back_faces || r.mPenetrationAxis.NormalizedOr(JPH::Vec3::sZero()).Dot(cast.mDirection) >= -1e-3f * length;
}

// A shape cast's hits from the frame at a body's centre of mass, handed to `out` in the whole cast's terms: its fraction; points stay relative to com.
class CastBack final : public JPH::CastShapeCollector {
public:
    CastBack(JPH::CastShapeCollector& out, const JPH::TransformedShape& body, const JPH::ShapeCast& cast, bool back_faces, double from, double span, double length)
        : out_(out), body_(body), cast_(cast), back_faces_(back_faces), from_(from), span_(span), length_(length) {
        follow();
    }
    void AddHit(const JPH::ShapeCastResult& r) override {
        JPH::ShapeCastResult m = r;
        if (r.mFraction <= 0 && from_ <= 0 && !settle_start(body_, cast_, back_faces_, m)) return;
        m.mFraction = static_cast<float>((from_ + static_cast<double>(r.mFraction) * span_) / length_);
        out_.AddHit(m);
        follow();
        if (out_.ShouldEarlyOut()) ForceEarlyOut();
    }
private:
    // the whole cast's early out in this part's terms; a penetration key stays as it is
    void follow() {
        const float e = out_.GetEarlyOutFraction();
        const float back = e <= 0 ? e : std::nextafter(static_cast<float>((static_cast<double>(e) * length_ - from_) / span_), std::numeric_limits<float>::infinity());
        if (back < GetEarlyOutFraction()) UpdateEarlyOutFraction(back);
    }
    JPH::CastShapeCollector& out_;
    const JPH::TransformedShape& body_;
    const JPH::ShapeCast& cast_;
    bool back_faces_;
    double from_, span_, length_;
};

// Jolt's CastShape for a cast in double world space, each body's narrow phase near the body.
void cast_near(const Table& t, const JPH::RShapeCast& cast, const JPH::ShapeCastSettings& settings, FirstHit<JPH::CastShapeCollector, JPH::ShapeCastResult>& out, const BroadFilterOf& bf,
               const ObjectFilterOf& of, const BodyFilterOf& bodyf) {
    const double length = dbl(cast.mDirection.Length());
    const JPH::Vec3 unit = length > 0 ? cast.mDirection / static_cast<float>(length) : JPH::Vec3::sAxisY();
    const JPH::RVec3 start_r = cast.mCenterOfMassStart.GetTranslation();
    const JPH::Vec3 start(start_r);
    const D3 o = dvec_r(start_r), d = dvec(unit);
    JPH::AABox bounds = cast.mShapeWorldBounds;
    bounds.ExpandBy(JPH::Vec3::sReplicate(settings.mExtraConvexRadius + static_cast<float>(slack(0.0, o))));
    const JPH::Vec3 grow = JPH::Vec3::sMax(start - bounds.mMin, bounds.mMax - start);
    const JPH::ShapeFilter shapes;
    auto bodies = each_body<JPH::CastShapeBodyCollector>([&](auto& self, const JPH::BroadPhaseCastResult& r) {
        with_body(t, bodyf, r.mBodyID, [&](const JPH::Body& b) {
            double from = 0, to = 0;
            if (!span_near(b.GetWorldSpaceBounds(), grow, o, d, length, from, to)) return;
            const JPH::TransformedShape ts = b.GetTransformedShape();
            const JPH::RVec3 com = ts.mShapePositionCOM;
            const double span = to - from;
            JPH::Mat44 at = cast.mCenterOfMassStart.ToMat44();
            at.SetTranslation(minus(along(o, d, from), com));
            const JPH::ShapeCast near(cast.mShape, cast.mScale, at, unit * static_cast<float>(span));
            out.SetContext(&ts);
            out.set_com(com);
            out.OnBody(b);
            CastBack back(out, ts, near, settings.mBackFaceModeConvex == JPH::EBackFaceMode::CollideWithBackFaces, from, span > 0 ? span : 1, length > 0 ? length : 1);
            back.SetContext(&ts);
            shapes.mBodyID2 = ts.mBodyID;
            JPH::CollisionDispatch::sCastShapeVsShapeWorldSpace(near, settings, ts.mShape, ts.GetShapeScale(), shapes, JPH::Mat44::sRotation(ts.mShapeRotation), JPH::SubShapeIDCreator(), ts.mSubShapeIDCreator, back);
            out.OnBodyEnd();
        });
        // a body whose bounds start later than the best hit cannot hold one as near
        if (length > 0) self.lower_early_out(static_cast<float>((dbl(std::max(0.0f, out.GetEarlyOutFraction())) * length + slack(length, o)) / length));
    });
    t.system->GetBroadPhaseQuery().CastAABox({bounds, cast.mDirection}, bodies, bf, of);
}

// A ray's hit at `at` metres in a body's part [from, from + span]: the point along the ray in double, the normal from the part's frame.
HitWorld near_hit(const Table& t, const JPH::Body& b, const JPH::RayCastResult& h, D3 o, D3 d, JPH::Vec3Arg dir, double at, double from, double span, const JPH::TransformedShape* drawn = nullptr) {
    const JPH::TransformedShape ts = drawn ? *drawn : b.GetTransformedShape();
    const JPH::RayCast ray = near_ray(ts, o, d, dir, from, span);
    const JPH::Vec3 normal = (ts.mShapeRotation * ts.mShape->GetSurfaceNormal(h.mSubShapeID2, ray.GetPointOnRay(h.mFraction))).Normalized();
    return make_hit_world(t, b, h.mSubShapeID2, at, rvec(along(o, d, at)), normal);
}

D3 add(D3 a, D3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
D3 sub(D3 a, D3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }

// Passes a compound's own calls and hands each child Jolt's walk reaches to `child` instead of letting Jolt cast it.
template <class F>
class EachChild final : public JPH::ShapeFilter {
public:
    EachChild(const JPH::Shape* root, const JPH::Shape* compound, F& child) : root_(root), compound_(compound), child_(child) {}
    using JPH::ShapeFilter::ShouldCollide;
    bool ShouldCollide(const JPH::Shape* shape, const JPH::SubShapeID& id) const override {
        if (shape == root_ || shape == compound_) return true;
        child_(id);
        return false;
    }
private:
    const JPH::Shape* root_;
    const JPH::Shape* compound_;
    F& child_;
};

// A ray's part [from, from + span] against a body's shape (manual 35, "Long queries"): a compound's children each get the part within
// kNear of their own bounds in a frame at their own centre; `part(from, span)` names the part the hits that follow belong to.
template <class Collector, class Part>
void cast_ray_near(const JPH::TransformedShape& ts, D3 o, D3 d, JPH::Vec3Arg dir, double length, double from, double span, const JPH::RayCastSettings& settings,
                   Collector& out, Part&& part) {
    const JPH::ShapeFilter plain;
    plain.mBodyID2 = ts.mBodyID;
    const JPH::Shape* root = ts.mShape.GetPtr();
    const JPH::Shape* inner = root;
    JPH::Vec3 offset = JPH::Vec3::sZero();
    if (inner->GetSubType() == JPH::EShapeSubType::OffsetCenterOfMass) {
        offset = static_cast<const JPH::OffsetCenterOfMassShape*>(inner)->GetOffset();
        inner = static_cast<const JPH::DecoratedShape*>(inner)->GetInnerShape();
    }
    part(from, span);
    if (inner->GetSubType() != JPH::EShapeSubType::StaticCompound) {
        root->CastRay(near_ray(ts, o, d, dir, from, span), settings, ts.mSubShapeIDCreator, out, plain);
        return;
    }
    // a body's shape: unit scale and an empty sub-shape path, which GetSubShapeIndexFromID reads from the lowest bits
    const auto* compound = static_cast<const JPH::StaticCompoundShape*>(inner);
    const D3 com = dvec_r(ts.mShapePositionCOM);
    auto child = [&](const JPH::SubShapeID& id) {
        JPH::SubShapeID rest;
        const JPH::uint index = compound->GetSubShapeIndexFromID(id, rest);
        const JPH::CompoundShape::SubShape& s = compound->GetSubShape(index);
        const JPH::Quat rotation = ts.mShapeRotation * s.GetRotation();
        const D3 at = add(com, dvec(ts.mShapeRotation * (s.GetPositionCOM() - offset)));
        double near_from = 0, near_to = 0;
        if (!span_near(s.mShape->GetWorldSpaceBounds(JPH::Mat44::sRotationTranslation(rotation, fvec(at)), JPH::Vec3::sOne()), JPH::Vec3::sZero(), o, d, length, near_from, near_to)) return;
        const double near_span = near_to - near_from;
        const JPH::Quat inv = rotation.Conjugated();
        part(near_from, near_span);
        s.mShape->CastRay(JPH::RayCast{inv * fvec(sub(along(o, d, near_from), at)), inv * (dir * static_cast<float>(near_span))}, settings,
                          compound->GetSubShapeIDFromIndex(static_cast<int>(index), ts.mSubShapeIDCreator), out, plain);
        part(from, span);
    };
    const EachChild<decltype(child)> children(root, inner, child);
    children.mBodyID2 = ts.mBodyID;
    root->CastRay(near_ray(ts, o, d, dir, from, span), settings, ts.mSubShapeIDCreator, out, children);
}

// One body's part of a ray into `first`; false when the ray passes farther than kNear from its bounds.
bool first_near(const JPH::Body& b, D3 o, D3 d, JPH::Vec3Arg dir, double length, const JPH::RayCastSettings& settings, FirstHit<JPH::CastRayCollector, JPH::RayCastResult>& first) {
    double from = 0, to = 0;
    if (!span_near(b.GetWorldSpaceBounds(), JPH::Vec3::sZero(), o, d, length, from, to)) return false;
    const JPH::TransformedShape ts = b.GetTransformedShape();
    first.SetContext(&ts);
    cast_ray_near(ts, o, d, dir, length, from, to - from, settings, first, [&](double f, double s) { first.near_body(f, s); });
    return true;
}

// A broad phase over the shapes as drawn. A miss skips the entire subtree, including at the root.
struct DrawnFloors {
    struct Floor {
        animation::Bone pose;
        JPH::TransformedShape shape;
        JPH::AABox bounds;
        JPH::ObjectLayer layer;
        float rise;
        std::uint64_t id;
    };
    struct Node { JPH::AABox bounds; std::size_t end; const Floor* floor; };
    std::map<std::uint64_t, Floor> moving;
    std::vector<Node> nodes;
    bool statics = false;

    void build(std::span<const Floor*> parts) {
        const auto start = nodes.size();
        JPH::AABox bounds = parts.front()->bounds;
        for (const auto* f : parts.subspan(1)) bounds.Encapsulate(f->bounds);
        nodes.push_back({bounds, start + 1, parts.size() == 1 ? parts.front() : nullptr});
        if (parts.size() == 1) return;
        const JPH::Vec3 size = bounds.mMax - bounds.mMin;
        const unsigned axis = size.GetX() > size.GetZ() ? (size.GetX() > size.GetY() ? 0u : 1u) : (size.GetZ() > size.GetY() ? 2u : 1u);
        const auto mid = parts.size() / 2;
        std::nth_element(parts.begin(), parts.begin() + static_cast<std::ptrdiff_t>(mid), parts.end(), [axis](const Floor* a, const Floor* b) {
            const float x = a->bounds.GetCenter()[axis], y = b->bounds.GetCenter()[axis];
            return x == y ? a->id < b->id : x < y;
        });
        build(parts.first(mid));
        build(parts.subspan(mid));
        nodes[start].end = nodes.size();
    }

    const Floor* cast(const QueryFilter& filter, D3 o, D3 d, JPH::Vec3Arg dir, double length, const JPH::RayCastSettings& settings,
                      FirstHit<JPH::CastRayCollector, JPH::RayCastResult>& first) const {
        const ObjectFilterOf layers(filter);
        const Floor* nearest = nullptr;
        for (std::size_t i = 0; i < nodes.size();) {
            const Node& n = nodes[i++];
            double from = 0, to = 0;
            if (!span_near(n.bounds, JPH::Vec3::sZero(), o, d, length, from, to)) { i = n.end; continue; }
            const Floor* f = n.floor;
            if (!f || !layers.ShouldCollide(f->layer) || (filter.ignore.valid() && f->id == filter.ignore.id())) continue;
            if (filter.motor_2d && (f->layer & kOneWay) != 0 && (filter.pass_one_way || filter.rise_2d > f->rise || filter.foot_y + 0.02f < n.bounds.mMax.GetY())) continue;
            first.SetContext(&f->shape);
            cast_ray_near(f->shape, o, d, dir, length, from, to - from, settings, first, [&](double a, double b) { first.near_body(a, b); });
            if (first.found && first.hit.mBodyID == f->shape.mBodyID) nearest = f;
        }
        return nearest;
    }
};

bool ray_hits_world(ecs::World& world, Vec3d origin, Vec3 direction, double max_distance, const QueryFilter& filter, std::vector<HitWorld>* all, HitWorld* first_hit, const DrawnFloors* floors = nullptr, bool moving = false) {
    JAGE_PROFILE_ZONE("physics.raycast", "physics");
    Table* t = find_table(world);
    if (t == nullptr || !t->system) return false;
    const JPH::Vec3 dir = detail::unit_direction(direction);
    const D3 o = dvec(origin), d = dvec(dir);
    const double length = max_distance;
    JPH::RayCastSettings settings;
    settings.mTreatConvexAsSolid = true;
    const BroadFilterOf bf(filter);
    const ObjectFilterOf of(filter);
    const BodyFilterOf bodyf(world, filter);
    FirstHit<JPH::CastRayCollector, JPH::RayCastResult> first(*t, filter.triggers);
    if (floors) first.foot_world = &world;
    thread_local JPH::AllHitCollisionCollector<JPH::CastRayCollector> collector;
    auto visit_body = [&](auto& self, const JPH::BroadPhaseCastResult& r) {
        with_body(*t, bodyf, r.mBodyID, [&](const JPH::Body& b) {
            if (all == nullptr) {
                (void)first_near(b, o, d, dir, length, settings, first);
                return;
            }
            double from = 0, to = 0;
            if (!span_near(b.GetWorldSpaceBounds(), JPH::Vec3::sZero(), o, d, length, from, to)) return;
            const JPH::TransformedShape ts = b.GetTransformedShape();
            double part_from = from, part_span = to - from;
            const auto flush = [&] {
                for (const JPH::RayCastResult& h : collector.mHits) {
                    if (!filter.triggers && (b.GetUserData() & kBlockTag) == 0 && trigger_leaf(*t, b.GetShape()->GetSubShapeUserData(h.mSubShapeID2))) continue;
                    if (terrain_discards(*t, b.GetShape(), h.mSubShapeID2)) continue;
                    all->push_back(near_hit(*t, b, h, o, d, dir, part_from + dbl(h.mFraction) * part_span, part_from, part_span));
                }
                collector.Reset();
            };
            collector.Reset();
            collector.SetContext(&ts);
            cast_ray_near(ts, o, d, dir, length, from, to - from, settings, collector, [&](double f, double s) {
                flush();
                part_from = f;
                part_span = s;
            });
            flush();
        });
        // a body whose bounds start later than the best hit cannot hold one as near
        if (all == nullptr && first.found && length > 0) self.lower_early_out(static_cast<float>((first.distance + slack(length, o)) / length));
    };
    const double far = std::max({std::fabs(origin.x), std::fabs(origin.y), std::fabs(origin.z)});
    const JPH::Vec3 fo = fvec(o);
    if (far > 1e4) {
        const float pad = static_cast<float>(std::max(0.25, slack(0.0, o)));
        const JPH::AABox box(fo - JPH::Vec3::sReplicate(pad), fo + JPH::Vec3::sReplicate(pad));
        auto bodies = each_body<JPH::CastShapeBodyCollector>(visit_body);
        t->system->GetBroadPhaseQuery().CastAABox({box, dir * static_cast<float>(length)}, bodies, bf, of);
    } else {
        auto bodies = each_body<JPH::RayCastBodyCollector>(visit_body);
        t->system->GetBroadPhaseQuery().CastRay(JPH::RayCast{fo, dir * static_cast<float>(length)}, bodies, bf, of);
    }
    if (all == nullptr) {
        if (moving && floors) {
            if (const auto* deck = floors->cast(filter, o, d, dir, length, settings, first)) {
                const auto* b = t->system->GetBodyLockInterfaceNoLock().TryGetBody(deck->shape.mBodyID);
                if (!b) return false;
                *first_hit = near_hit(*t, *b, first.hit, o, d, dir, first.distance, first.hit_from, first.hit_span, &deck->shape);
                return true;
            }
        }
        bool made = false;
        if (first.found) with_body(*t, bodyf, first.hit.mBodyID, [&](const JPH::Body& b) { *first_hit = near_hit(*t, b, first.hit, o, d, dir, first.distance, first.hit_from, first.hit_span); made = true; });
        return made;
    }
    std::sort(all->begin(), all->end(), hit_world_less);
    return !all->empty();
}

// the first hit of a shape moved along a direction in double world space, as `rule` meets them; one it starts inside of has its depth as a negative distance, the deepest first
bool first_sweep_world(ecs::World& world, const JPH::Shape& shape, JPH::QuatArg rotation, Vec3d origin, Vec3 direction, double max_distance, const QueryFilter& filter, HitWorld& hit,
                       const CastRule& rule = {}, JPH::Vec3 up = JPH::Vec3::sAxisY(), bool* at_start = nullptr, GroundTest* ground = nullptr) {
    JAGE_PROFILE_ZONE("physics.sweep", "physics");
    Table* t = find_table(world);
    if (t == nullptr || !t->system) return false;
    const JPH::Vec3 dir = detail::unit_direction(direction);
    const float cast_len = static_cast<float>(std::max(max_distance, 1e-6));
    const JPH::RShapeCast cast(&shape, JPH::Vec3::sOne(), JPH::RMat44::sRotationTranslation(rotation, to_jolt_r(origin)), dir * cast_len);
    JPH::ShapeCastSettings settings;
    settings.mReturnDeepestPoint = true;
    settings.mBackFaceModeTriangles = JPH::EBackFaceMode::IgnoreBackFaces;
    settings.mBackFaceModeConvex = rule.any_convex ? JPH::EBackFaceMode::CollideWithBackFaces : JPH::EBackFaceMode::IgnoreBackFaces;
    settings.mActiveEdgeMovementDirection = rule.any_convex ? JPH::Vec3::sZero() : dir;
    const BroadFilterOf bf(filter);
    const ObjectFilterOf of(filter);
    const BodyFilterOf bodyf(world, filter);
    const auto read = [&](const SweepContact& r, HitWorld& h) {
        JPH::BodyLockRead lock(t->system->GetBodyLockInterfaceNoLock(), r.body);
        if (!lock.Succeeded()) return false;
        const double distance = r.fraction <= 0 && r.depth > 0 ? -dbl(r.depth) : dbl(r.fraction) * max_distance;
        h = make_hit_world(*t, lock.GetBody(), r.sub, distance, plus_r(r.point, r.com), -r.axis.NormalizedOr(-dir));
        // at a hole's rim the cast's own normal counts, not the face normal Jolt puts on an inactive edge
        if (terrain_rim(*t, lock.GetBody().GetShape(), r.sub)) {
            auto edges = settings;
            edges.mActiveEdgeMode = JPH::EActiveEdgeMode::CollideWithAll;
            FirstHit<JPH::CastShapeCollector, JPH::ShapeCastResult> again(*t, filter.triggers, rule, dir, up);
            t->system->GetNarrowPhaseQueryNoLock().CastShape(cast, edges, r.com, again, bf, of, bodyf);
            if (again.found && again.hit.mBodyID2 == r.body && again.hit.mSubShapeID2 == r.sub) h.normal = from_jolt(-again.hit.mPenetrationAxis.NormalizedOr(-dir));
        }
        return true;
    };
    FirstHit<JPH::CastShapeCollector, JPH::ShapeCastResult> first(*t, filter.triggers, rule, dir, up);
    first.ground = ground;
    if (ground) ground->edges = nullptr;
    cast_near(*t, cast, settings, first, bf, of, bodyf);
    if (first.found && !read({first.best, first.hit_com, first.hit}, hit)) return false;
    if (!ground) {
        if (first.found && at_start) *at_start = first.hit.mFraction <= 0;
        return first.found;
    }
    bool found = first.found && ground->accepts(world, hit, up, filter);
    if (ground->edges) {
        for (const auto& edge : *ground->edges) {
            if (found && edge.key >= first.best) continue;
            HitWorld h;
            if (read(edge, h) && ground->accepts(world, h, up, filter)) {
                first.best = edge.key;
                found = true;
                hit = h;
            }
        }
    }
    return found;
}

// The push leaving a contact (outward normal n, by need) without going back into those left before, shortest first; none within `limit`: pinched.
bool squeeze(JPH::Vec3 n, float need, std::span<const JPH::Vec3> left, float limit, JPH::Vec3& push) {
    auto keeps_out = [&](JPH::Vec3 d) { return std::ranges::all_of(left, [&](JPH::Vec3 p) { return d.Dot(p) >= -1e-5f; }); };
    if (keeps_out(n * need)) { push = n * need; return true; }
    bool found = false;
    float best = std::nextafter(limit, std::numeric_limits<float>::infinity());
    auto consider = [&](JPH::Vec3 d) {
        const float len = d.Length();
        if (len < best && keeps_out(d)) { push = d; best = len; found = true; }
    };
    for (const JPH::Vec3 p : left) {
        const JPH::Vec3 u = n - p * n.Dot(p);
        const float uu = u.LengthSq();
        if (uu > 1e-6f) consider(u * (need / uu));
    }
    for (std::size_t a = 0; a < left.size(); ++a)
        for (std::size_t b = a + 1; b < left.size(); ++b) {
            const JPH::Vec3 crease = left[a].Cross(left[b]).NormalizedOr(JPH::Vec3::sZero());
            const float along = n.Dot(crease);
            if (std::fabs(along) > 1e-3f) consider(crease * (need / along));
        }
    return found;
}

// the capsule of a move, kept per thread while its size stays: a server moves many characters of one size
JPH::RefConst<JPH::Shape> move_capsule(float radius, float height) {
    thread_local float cached_radius = -1, cached_height = -1;
    thread_local JPH::RefConst<JPH::Shape> cached;
    if (cached == nullptr || cached_radius != radius || cached_height != height) {
        cached = (height - 2 * radius) > 1e-4f ? static_cast<JPH::Shape*>(new JPH::CapsuleShape((height - 2 * radius) * 0.5f, radius)) : static_cast<JPH::Shape*>(new JPH::SphereShape(radius));
        cached_radius = radius;
        cached_height = height;
    }
    return cached;
}

// the move's capsule and what its sweeps meet
struct MoveShape {
    QueryFilter filter;
    float radius = 0, height = 0, skin = 0;
    JPH::RefConst<JPH::Shape> capsule;
    JPH::Quat rotation = JPH::Quat::sIdentity();
    JPH::Vec3 up = JPH::Vec3::sAxisY();
};
MoveShape move_shape(const MoveSettings& ms, JPH::QuatArg rotation, JPH::Vec3Arg up) {
    MoveShape m;
    m.rotation = rotation;
    m.up = up;
    m.filter = ms.filter;
    if (ms.statics_only) { m.filter.kinematics = false; m.filter.dynamics = false; }
    m.filter.triggers = false;
    m.radius = std::max(0.01f, ms.radius);
    m.height = std::max(2 * m.radius, ms.height);
    m.skin = std::max(1e-4f, ms.skin);
    m.capsule = move_capsule(m.radius, m.height);
    return m;
}

// A slide's cast from centre `from` along `d`: the first hit within its length and the skin.
bool move_cast(ecs::World& world, const MoveShape& m, const CastRule& rule, Vec3d from, JPH::Vec3 d, HitWorld& hit, GroundTest* ground = nullptr) {
    const float len = d.Length();
    if (len <= 1e-6f) return false;
    return first_sweep_world(world, *m.capsule, m.rotation, from, from_jolt(d / len), dbl(len + m.skin), m.filter, hit, rule, m.up, nullptr, ground);
}

// what a move starts inside of: any convex collider and a triangle met from its front
constexpr CastRule kInsideRule{true, -2, Inside::Meet};

// What the capsule at centre `c` starts inside of, deepest first: a cast that starts in contact starts inside, at depth 0 or more.
bool start_inside(ecs::World& world, const MoveShape& m, Vec3d c, const CastRule& rule, HitWorld& inside) {
    bool at_start = false;
    return first_sweep_world(world, *m.capsule, m.rotation, c, from_jolt(-m.up), 1e-5, m.filter, inside, rule, m.up, &at_start) && at_start;
}

Vec3d add_f(Vec3d a, JPH::Vec3 v) { return {a.x + dbl(v.GetX()), a.y + dbl(v.GetY()), a.z + dbl(v.GetZ())}; }

}  // namespace

bool raycast_world(ecs::World& world, Vec3d origin, Vec3 direction, double max_distance, HitWorld& hit, const QueryFilter& filter) {
    return ray_hits_world(world, origin, direction, max_distance, filter, nullptr, &hit);
}

std::vector<HitWorld> raycast_all_world(ecs::World& world, Vec3d origin, Vec3 direction, double max_distance, const QueryFilter& filter) {
    std::vector<HitWorld> out;
    (void)ray_hits_world(world, origin, direction, max_distance, filter, &out, nullptr);
    return out;
}

bool raycast(ecs::World& world, Vec3 origin, Vec3 direction, float max_distance, Hit& hit, const QueryFilter& filter) {
    const OriginFrame frame(world, filter.plane_2d);
    HitWorld hw;
    if (!ray_hits_world(world, from_jolt_r(frame.pos_to_world(origin)), from_jolt(frame.dir_to_world(direction)), dbl(max_distance), filter, nullptr, &hw)) return false;
    hit = frame.to_local_hit(hw);
    return true;
}

bool static_ray(const ecs::World& world, Vec3 origin, Vec3 direction, float max_distance, std::uint32_t layers, Hit& hit) {
    QueryFilter f;
    f.layers = static_cast<std::uint16_t>(layers & kAllLayers);
    f.kinematics = f.dynamics = false;
    return f.layers != 0 && raycast(const_cast<ecs::World&>(world), origin, direction, max_distance, hit, f);
}

namespace {
// Cloth keeps the static ray.
animation::GroundProbe static_ground(const ecs::World& world) {
    if (!has_statics(world)) return {};
    return [&world](animation::Vec3 from, animation::Vec3 to, animation::Vec3& hit, animation::Vec3& normal) {
        const Vec3 d{to.x - from.x, to.y - from.y, to.z - from.z};
        const float len = std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z);
        Hit h;
        if (len <= 0 || !static_ray(world, {from.x, from.y, from.z}, {d.x / len, d.y / len, d.z / len}, len, kAllLayers, h)) return false;
        hit = {h.point.x, h.point.y, h.point.z};
        normal = {h.normal.x, h.normal.y, h.normal.z};
        return true;
    };
}

animation::detail::FootGround world_ground(const ecs::World& world, std::span<const animation::detail::FootArea> areas,
                                           std::span<const std::uint64_t> carriers) {
    auto& w = const_cast<ecs::World&>(world);
    const Table* t = find_table(w);
    if (!t || !t->system) return {};
    const OriginFrame origin(w);
    auto floors = std::make_shared<DrawnFloors>();
    const auto& broad = t->system->GetBroadPhaseQuery();
    // Stop at the first solid static. Even in a world of movers alone this never visits the moving layer.
    QueryFilter fixed;
    fixed.kinematics = fixed.dynamics = false;
    auto solid = each_body<JPH::CollideShapeBodyCollector>([&](auto& self, const JPH::BodyID& body) {
        const auto* b = t->system->GetBodyLockInterfaceNoLock().TryGetBody(body);
        if (!b || b->IsSensor()) return;
        floors->statics = true;
        self.finish();
    });
    broad.CollideAABox(JPH::AABox::sBiggest(), solid, BroadFilterOf(fixed), {});
    std::vector<const DrawnFloors::Floor*> parts;
    const auto keep = [&](const JPH::BodyID& body) {
        const auto* b = t->system->GetBodyLockInterfaceNoLock().TryGetBody(body);
        if (!b || b->IsStatic() || b->IsSensor()) return;
        const auto id = b->GetUserData();
        if (floors->moving.contains(id)) return;
        const auto e = ecs::Entity::from_id(id);
        if (!w.alive(e) || figure_part(w, e)) return;
        const auto pose = animation::bone_of(scene::world_of(w, e));
        const auto& frame = frame_of(origin, planar(b->GetObjectLayer()));
        auto shape = b->GetTransformedShape();
        shape.mShapeRotation = frame.rot_to_world(pose.r);
        shape.mShapePositionCOM = frame.pos_to_world(pose.t) + JPH::RVec3(shape.mShapeRotation * shape.mShape->GetCenterOfMass());
        const auto at = floors->moving.emplace(id, DrawnFloors::Floor{pose, shape, shape.GetWorldSpaceBounds(), b->GetObjectLayer(), b->GetLinearVelocity().GetY(), id});
        parts.push_back(&at.first->second);
    };
    QueryFilter movers;
    movers.statics = false;
    for (const auto& area : areas) {
        bool plane = false;
        for (auto e = area.actor; e.valid() && w.alive(e); e = ecs::parent_of(w, e))
            if (w.has<CharacterMotor>(e)) { plane = w.has<Body2D>(e); break; }
        const auto pos = dvec_r(frame_of(origin, plane).pos_to_world(area.center));
        const auto center = fvec(pos);
        // Allow two metres between a step and the picture. Known supports are included at any distance.
        const auto radius = JPH::Vec3::sReplicate(area.reach + 2.0f + static_cast<float>(slack(0.0, pos)));
        auto gather = each_body<JPH::CollideShapeBodyCollector>([&](auto&, const JPH::BodyID& body) { keep(body); });
        broad.CollideAABox({center - radius, center + radius}, gather, BroadFilterOf(movers), {});
    }
    for (const auto id : carriers) {
        if (floors->moving.contains(id)) continue;
        const auto it = t->bodies.find(id);
        if (it != t->bodies.end()) keep(it->second.id);
    }
    core::counter("foot-ground-movers", "physics", static_cast<std::int64_t>(parts.size()));
    if (!parts.empty()) floors->build(parts);
    if (!floors->statics && parts.empty()) return {};
    animation::detail::FootGround result;
    result.pose = [floors](std::uint64_t id) -> const animation::Bone* {
        const auto at = floors->moving.find(id);
        return at == floors->moving.end() ? nullptr : &at->second.pose;
    };
    result.probe = [&w, floors](ecs::Entity actor, std::uint32_t layers, std::uint64_t& support) -> animation::GroundProbe {
        QueryFilter filter;
        filter.kinematics = filter.dynamics = false;
        filter.layers = static_cast<std::uint16_t>(layers & kAllLayers);
        bool moving = !floors->nodes.empty();
        for (auto e = actor; e.valid() && w.alive(e); e = ecs::parent_of(w, e)) {
            const auto* motor = w.get_read<CharacterMotor>(e);
            if (!motor) continue;
            filter.ignore = caster_of(w, e);
            moving = moving && !motor->statics_only;
            if (const auto* plane = w.get_read<Body2D>(e)) {
                filter.plane_2d = filter.motor_2d = true;
                filter.pass_one_way = plane->drop_through;
                filter.foot_y = animation::bone_of(scene::world_of(w, e)).t.y;
                filter.rise_2d = motor->vertical_velocity;
            }
            break;
        }
        if (!moving && !floors->statics) return {};
        return [&w, floors, filter, moving, &support](Vec3 from, Vec3 to, Vec3& hit, Vec3& normal) {
            const Vec3 delta{to.x - from.x, to.y - from.y, to.z - from.z};
            const float len = std::sqrt(delta.x * delta.x + delta.y * delta.y + delta.z * delta.z);
            support = 0;
            if (len <= 0 || !filter.layers) return false;
            const OriginFrame frame(w, filter.plane_2d);
            const Vec3 dir{delta.x / len, delta.y / len, delta.z / len};
            HitWorld h;
            if (!ray_hits_world(w, from_jolt_r(frame.pos_to_world(from)), from_jolt(frame.dir_to_world(dir)), dbl(len), filter, nullptr, &h, floors.get(), moving)) return false;
            const Hit local = frame.to_local_hit(h);
            hit = local.point;
            normal = local.normal;
            if (moving && h.body.valid() && floors->moving.contains(h.body.id())) support = h.body.id();
            return true;
        };
    };
    return result;
}
[[maybe_unused]] const bool g_world_ground = (animation::detail::register_foot_ground(&world_ground, &static_ground), true);
}  // namespace

ecs::Entity parts_of_target(const ecs::World& world, ecs::Entity target) {
    for (ecs::Entity e = target; e.valid(); e = ecs::parent_of(world, e)) if (world.has<CharacterMotor>(e)) return parts_of(world, e);
    return {};
}

std::vector<Hit> raycast_all(ecs::World& world, Vec3 origin, Vec3 direction, float max_distance, const QueryFilter& filter) {
    std::vector<Hit> out;
    detail::raycast_all_into(world, origin, direction, max_distance, filter, out);
    return out;
}

void detail::raycast_all_into(ecs::World& world, Vec3 origin, Vec3 direction, float max_distance, const QueryFilter& filter, std::vector<Hit>& out) {
    out.clear();
    const OriginFrame frame(world, filter.plane_2d);
    thread_local std::vector<HitWorld> raw;
    raw.clear();
    (void)ray_hits_world(world, from_jolt_r(frame.pos_to_world(origin)), from_jolt(frame.dir_to_world(direction)), dbl(max_distance), filter, &raw, nullptr);
    out.reserve(raw.size());
    for (const HitWorld& hw : raw) out.push_back(frame.to_local_hit(hw));
}

bool detail::ray_body_world(const Table& t, const JPH::Body& b, Vec3d origin, Vec3 direction, double max_distance, bool triggers, HitWorld& hit) {
    const JPH::Vec3 dir = detail::unit_direction(direction);
    const D3 o = dvec(origin), d = dvec(dir);
    JPH::RayCastSettings settings;
    settings.mTreatConvexAsSolid = true;
    FirstHit<JPH::CastRayCollector, JPH::RayCastResult> first(t, triggers);
    if (!first_near(b, o, d, dir, max_distance, settings, first) || !first.found) return false;
    hit = near_hit(t, b, first.hit, o, d, dir, first.distance, first.hit_from, first.hit_span);
    return true;
}

bool sweep_world(ecs::World& world, const QueryShape& shape, Vec3d origin, Vec3 direction, double max_distance, HitWorld& hit, const QueryFilter& filter) {
    JPH::Quat rotation;
    if (!detail::unit_rotation(shape.rotation, rotation)) return false;
    const LocalShape s(shape);
    if (!first_sweep_world(world, s.get(), rotation, origin, direction, max_distance, filter, hit)) return false;
    hit.distance = std::max(0.0, hit.distance);
    return true;
}

bool sweep(ecs::World& world, const QueryShape& shape, Vec3 origin, Vec3 direction, float max_distance, Hit& hit, const QueryFilter& filter) {
    JPH::Quat rotation;
    if (!detail::unit_rotation(shape.rotation, rotation)) return false;
    const OriginFrame frame(world, filter.plane_2d);
    const LocalShape s(shape);
    HitWorld hw;
    if (!first_sweep_world(world, s.get(), frame.rot_to_world(shape.rotation), from_jolt_r(frame.pos_to_world(origin)), from_jolt(frame.dir_to_world(direction)), dbl(max_distance), filter, hw)) return false;
    hw.distance = std::max(0.0, hw.distance);
    hit = frame.to_local_hit(hw);
    return true;
}

void detail::collide_near_world(const Table& t, const JPH::Shape& shape, JPH::QuatArg rotation, JPH::RVec3Arg center, const JPH::CollideShapeSettings& settings, const QueryFilter& filter,
                                const JPH::BodyFilter& bodyf, bool depth, std::vector<HitWorld>& out) {
    thread_local JPH::AllHitCollisionCollector<JPH::CollideShapeCollector> collector;
    collector.Reset();
    const BroadFilterOf bf(filter);
    const ObjectFilterOf of(filter);
    const D3 c = dvec_r(center);
    JPH::AABox bounds = shape.GetWorldSpaceBounds(JPH::Mat44::sRotationTranslation(rotation, JPH::Vec3(center)), JPH::Vec3::sOne());
    bounds.ExpandBy(JPH::Vec3::sReplicate(settings.mMaxSeparationDistance + static_cast<float>(slack(0.0, c))));
    const JPH::ShapeFilter shapes;
    // each body in a frame at its centre of mass, the query's centre placed in it in double
    auto bodies = each_body<JPH::CollideShapeBodyCollector>([&](auto&, const JPH::BodyID& id) {
        with_body(t, bodyf, id, [&](const JPH::Body& b) {
            const JPH::TransformedShape ts = b.GetTransformedShape();
            const JPH::RVec3 com = ts.mShapePositionCOM;
            const std::size_t first = collector.mHits.size();
            collector.SetContext(&ts);
            shapes.mBodyID2 = ts.mBodyID;
            JPH::CollisionDispatch::sCollideShapeVsShape(&shape, ts.mShape, JPH::Vec3::sOne(), ts.GetShapeScale(), JPH::Mat44::sRotationTranslation(rotation, minus(c, com)), JPH::Mat44::sRotation(ts.mShapeRotation),
                                                         JPH::SubShapeIDCreator(), ts.mSubShapeIDCreator, settings, collector, shapes);
            for (std::size_t i = first; i < collector.mHits.size(); ++i) {
                const JPH::CollideShapeResult& r = collector.mHits[i];
                if (!filter.triggers && (b.GetUserData() & kBlockTag) == 0 && trigger_leaf(t, b.GetShape()->GetSubShapeUserData(r.mSubShapeID2))) continue;
                if (terrain_discards(t, b.GetShape(), r.mSubShapeID2)) continue;
                out.push_back(make_hit_world(t, b, r.mSubShapeID2, depth ? -static_cast<double>(r.mPenetrationDepth) : 0.0, plus_r(r.mContactPointOn2, com), -r.mPenetrationAxis.NormalizedOr(JPH::Vec3::sAxisY())));
            }
        });
    });
    t.system->GetBroadPhaseQuery().CollideAABox(bounds, bodies, bf, of);
    std::sort(out.begin(), out.end(), collider_world_less);
    out.erase(std::unique(out.begin(), out.end(), same_collider_world), out.end());
}

std::vector<HitWorld> overlap_world(ecs::World& world, const QueryShape& shape, Vec3d center, const QueryFilter& filter) {
    JAGE_PROFILE_ZONE("physics.overlap", "physics");
    std::vector<HitWorld> out;
    Table* t = find_table(world);
    JPH::Quat rotation;
    if (t == nullptr || !t->system || !detail::unit_rotation(shape.rotation, rotation)) return out;
    const LocalShape s(shape);
    const BodyFilterOf bodyf(world, filter);
    collide_near_world(*t, s.get(), rotation, to_jolt_r(center), JPH::CollideShapeSettings{}, filter, bodyf, false, out);
    return out;
}

std::vector<Hit> overlap(ecs::World& world, const QueryShape& shape, Vec3 center, const QueryFilter& filter) {
    std::vector<Hit> out;
    detail::overlap_into(world, shape, center, filter, out);
    return out;
}

void detail::overlap_into(ecs::World& world, const QueryShape& shape, Vec3 center, const QueryFilter& filter, std::vector<Hit>& out) {
    JAGE_PROFILE_ZONE("physics.overlap", "physics");
    out.clear();
    Table* t = find_table(world);
    JPH::Quat rotation;
    if (t == nullptr || !t->system || !unit_rotation(shape.rotation, rotation)) return;
    const OriginFrame frame(world, filter.plane_2d);
    const LocalShape s(shape);
    const BodyFilterOf bodyf(world, filter);
    thread_local std::vector<HitWorld> raw;
    raw.clear();
    collide_near_world(*t, s.get(), frame.rot_to_world(shape.rotation), frame.pos_to_world(center), JPH::CollideShapeSettings{}, filter, bodyf, false, raw);
    out.reserve(raw.size());
    for (const HitWorld& hw : raw) out.push_back(frame.to_local_hit(hw));
}

namespace detail {
namespace {
template <class H>
bool same_body(ecs::World& world, const H& a, const H& b) {
    if (a.body != b.body || a.chunk != b.chunk) return false;
    if (a.chunk == kNoChunk) return true;
    const Table* t = find_table(world);
    if (t == nullptr || t->blocks.size() <= a.chunk || !t->blocks[a.chunk]) return false;
    const PreparedBlock::Impl& block = *t->blocks[a.chunk];
    auto part = [&](std::uint64_t id) -> std::uint32_t {
        const auto it = std::lower_bound(block.stable_ids.begin(), block.stable_ids.end(), id);
        if (it != block.stable_ids.end() && *it == id) return block.record_part[static_cast<std::size_t>(it - block.stable_ids.begin())];
        return 0;
    };
    return part(a.stable_id) == part(b.stable_id);
}

// a hit on a block's terrain: the terrain of two chunks is one ground across their border
bool terrain_of(ecs::World& world, std::uint32_t chunk, std::uint64_t stable_id) {
    const Table* t = find_table(world);
    return chunk != kNoChunk && t != nullptr && chunk < t->blocks.size() && t->blocks[chunk] && t->blocks[chunk]->terrain_id != 0 && t->blocks[chunk]->terrain_id == stable_id;
}
}  // namespace

bool terrain_hit_world(ecs::World& world, const HitWorld& h) { return terrain_of(world, h.chunk, h.stable_id); }

// the most upward face at a contact point: a capsule resting on an edge stands on the face beside it, as a character controller
// judges the slope of the touched face and not of the contact
Vec3 support_normal_world_up(ecs::World& world, const HitWorld& hit, Vec3d center, JPH::Vec3 up, const QueryFilter& filter) {
    const JPH::Vec3 hn = to_jolt(hit.normal);
    if (hn.Dot(up) > 0.985f) return hit.normal;
    const JPH::Vec3 diff(static_cast<float>(center.x - hit.point.x), static_cast<float>(center.y - hit.point.y), static_cast<float>(center.z - hit.point.z));
    const JPH::Vec3 flat = diff - up * diff.Dot(up);
    const JPH::Vec3 toward = flat.NormalizedOr(JPH::Vec3::sZero()) * 0.01f;
    QueryFilter f = filter;
    f.triggers = false;
    Vec3 best = hit.normal;
    float best_up = hn.Dot(up);
    const Vec3 down = from_jolt(-up);
    for (const float side : {1.0f, -1.0f}) {
        HitWorld face;
        const Vec3d from{hit.point.x + dbl(toward.GetX() * side + up.GetX() * 0.02f), hit.point.y + dbl(toward.GetY() * side + up.GetY() * 0.02f),
                         hit.point.z + dbl(toward.GetZ() * side + up.GetZ() * 0.02f)};
        if (raycast_world(world, from, down, 0.05, face, f) && (same_body(world, face, hit) || (terrain_hit_world(world, face) && terrain_hit_world(world, hit)))) {
            const float fu = to_jolt(face.normal).Dot(up);
            if (fu > best_up) { best = face.normal; best_up = fu; }
        }
    }
    return best;
}

Vec3 support_normal(ecs::World& world, const Hit& hit, Vec3 center, const QueryFilter& filter) {
    // within 10 degrees of up the contact is on a walkable face or a gentle crease of one: no face beside it stands steeper
    if (hit.normal.y > 0.985f) return hit.normal;
    const JPH::Vec3 toward = JPH::Vec3(center.x - hit.point.x, 0, center.z - hit.point.z).NormalizedOr(JPH::Vec3::sZero()) * 0.01f;
    QueryFilter f = filter;
    f.triggers = false;
    Vec3 best = hit.normal;
    for (const float side : {1.0f, -1.0f}) {
        Hit face;
        const Vec3 from{hit.point.x + toward.GetX() * side, hit.point.y + 0.02f, hit.point.z + toward.GetZ() * side};
        if (raycast(world, from, {0, -1, 0}, 0.05f, face, f) && (same_body(world, face, hit) || (is_terrain_hit(world, face) && is_terrain_hit(world, hit))) && face.normal.y > best.y) best = face.normal;
    }
    return best;
}
}  // namespace detail

namespace {

constexpr float kStepSlack = 1e-3f;  // m a step may be higher than step_height
constexpr float kEdge = 0.02f;  // how much flatter than a contact the face beside it is where the contact is an edge

bool GroundTest::accepts(ecs::World& world, const HitWorld& h, JPH::Vec3 up, const QueryFilter& filter) {
    const Vec3 n = local ? support_normal(world, local->to_local_hit(h), local->pos_to_local(center), filter) : support_normal_world_up(world, h, center, up, filter);
    if ((local ? n.y : to_jolt(n).Dot(up)) >= min_floor) {
        normal = n;
        return true;
    }
    barrier = std::min(barrier, h.distance);
    return false;
}

// a move in double world space; `carried` is the motor's carry: no push-out, and what the capsule starts inside of is passed through; `light` is the motor's too
MoveResultWorld move_capsule_world_by(ecs::World& world, Vec3d position, Vec3 displacement, JPH::Quat capsule_rot, JPH::Vec3 up, const MoveSettings& ms, bool carried, LightBodies* light = nullptr) {
    JAGE_PROFILE_ZONE("physics.move", "physics");
    // a move before the first step still needs Jolt's allocator for its capsule
    ensure_jolt();
    MoveResultWorld res;
    if (detail::mesh_waits.load(std::memory_order_acquire) != 0 && detail::awaiting_collider(world)) {
        res.position = position;
        return res;
    }
    const MoveShape shape = move_shape(ms, capsule_rot, up);
    const QueryFilter& f = shape.filter;
    const float radius = shape.radius;
    const float height = shape.height;
    const JPH::RefConst<JPH::Shape>& capsule = shape.capsule;
    const float half = height * 0.5f;
    const float min_floor = JPH::Cos(JPH::DegreesToRadians(ms.max_slope));
    const float skin = shape.skin;
    Vec3d center = add_f(position, up * half);
    // what is in the capsule at a centre, deepest first
    CastRule inside_rule = kInsideRule;
    inside_rule.light = light;
    auto deepest = [&](Vec3d c, const CastRule& rule, HitWorld& inside) { return start_inside(world, shape, c, rule, inside); };
    // a push crosses nothing but what it leaves or its pass leaves out: the collider it would meet first within its length and skin, into `met`
    auto crosses = [&](Vec3d c, JPH::Vec3 push, float skip_below, JPH::Vec3& met) {
        CastRule sweep_rule;
        sweep_rule.any_convex = true;
        sweep_rule.inside = Inside::LeaveUnlessDeeper;
        sweep_rule.skip_below = skip_below;
        sweep_rule.light = light;
        const float len = push.Length();
        HitWorld h;
        if (!first_sweep_world(world, *capsule, capsule_rot, c, from_jolt(push / len), dbl(len + skin), f, h, sweep_rule, up) || h.distance - dbl(skin) >= dbl(len)) return false;
        met = to_jolt(h.normal);
        return true;
    };
    // push out of what the capsule starts inside of, deepest first, sliding along left contacts and what a push meets; no push, or opposed at the end: pinched
    enum class Out : std::uint8_t { Clear, Pinched, Inside };
    auto push_out = [&](Vec3d c, float skip_below, Out& why) {
        CastRule rule = inside_rule;
        rule.skip_below = skip_below;
        JPH::Vec3 left[3];
        std::size_t count = 0;
        for (std::uint32_t i = 0;; ++i) {
            HitWorld inside;
            if (!deepest(c, rule, inside)) { why = Out::Clear; return c; }
            const float need = static_cast<float>(-inside.distance) + skin;
            const JPH::Vec3 n = to_jolt(inside.normal);
            const std::span<const JPH::Vec3> was(left, count);
            const bool opposed = std::ranges::any_of(was, [&](JPH::Vec3 p) { return n.Dot(p) < -1e-5f; });
            JPH::Vec3 push;
            why = Out::Pinched;
            if (i == ms.iterations) { why = opposed ? Out::Pinched : Out::Inside; return c; }
            JPH::Vec3 planes[5];
            std::ranges::copy(was, planes);
            std::size_t k = count;
            bool found = squeeze(n, need, was, radius, push);
            for (JPH::Vec3 met; found && crosses(c, push, skip_below, met);) {
                if (k == count + 2) return c;
                planes[k++] = met;
                found = squeeze(n, need, std::span<const JPH::Vec3>(planes, k), radius, push);
            }
            if (!found) return c;
            c = add_f(c, push);
            if (count == 3) { left[0] = left[1]; left[1] = left[2]; count = 2; }
            left[count++] = n;
        }
    };
    // pinched: from the start, out of all but what presses it down, so it keeps its footing; pinched again: out of what is under it alone
    bool overlapping = false;
    if (!carried) {
        Out why = Out::Clear;
        const Vec3d out = push_out(center, -2, why);
        res.pinched = why == Out::Pinched;
        if (res.pinched) {
            const Vec3d held = push_out(center, -min_floor, why);
            center = why == Out::Pinched ? push_out(center, 1e-3f, why) : held;
        } else {
            center = out;
        }
        overlapping = res.pinched || why != Out::Clear;
        // what it is still inside of hides a light body from the casts
        if (overlapping && light != nullptr) light->met = true;
    }
    // a capsule left overlapping moves along and out of what it overlaps, never deeper; the carry passes through it
    CastRule slide_rule;
    slide_rule.inside = carried ? Inside::Pass : overlapping ? Inside::LeaveUnlessDeeper : Inside::Meet;
    slide_rule.light = light;
    auto cast = [&](Vec3d from, JPH::Vec3 d, HitWorld& hit) { return move_cast(world, shape, slide_rule, from, d, hit); };
    auto walkable = [&](Vec3 n) { return to_jolt(n).Dot(up) >= min_floor; };
    auto rise_by = [&](JPH::Vec3 way, float gap) {
        if (gap <= JPH::cDefaultCollisionTolerance || carried || res.pinched) return;  // one at rest keeps its bits
        HitWorld above;
        center = add_f(center, way * (cast(center, way * gap, above) ? std::clamp(static_cast<float>(above.distance) - skin, 0.0f, gap) : gap));
    };
    // heights count along `up` from where the move began
    const auto level = [up, began = center](Vec3d p) { return JPH::Vec3(static_cast<float>(p.x - began.x), static_cast<float>(p.y - began.y), static_cast<float>(p.z - began.z)).Dot(up); };
    const auto flat = [up](JPH::Vec3 v) { return v - up * v.Dot(up); };
    // the highest contact a step may end on, from the ground a skin off the contact `n`: the flank is nearer to an edge than to the floor
    const auto step_limit = [&](Vec3 n) {
        const JPH::Vec3 off = flat(to_jolt(n)).NormalizedOr(JPH::Vec3::sZero()) * skin;
        HitWorld under;
        for (const Vec3d from : {add_f(center, off), center}) {
            GroundTest floor{min_floor, from};
            if (move_cast(world, shape, slide_rule, from, -up * (skin * 2), under, &floor)) return level(under.point) + ms.step_height + kStepSlack;
        }
        return level(center) - half - skin + ms.step_height + kStepSlack;
    };
    // an edge higher than a step is a wall, though the round foot could roll over it; the first test is step_limit's least
    const auto too_high = [&](const HitWorld& h) {
        const float steep = to_jolt(h.normal).Dot(up);
        return ms.step_height > 0 && level(h.point) > level(center) - half - skin * 2 + ms.step_height && steep > 1e-3f && level(h.point) > step_limit(h.normal) &&
               to_jolt(support_normal_world_up(world, h, center, up, f)).Dot(up) - steep > kEdge;
    };
    JPH::Vec3 remaining = to_jolt(displacement);
    const JPH::Vec3 vertical = up * remaining.Dot(up);
    JPH::Vec3 horizontal = remaining - vertical;
    JPH::Vec3 planes[3];
    std::uint32_t plane_count = 0;
    auto slide = [&](JPH::Vec3 d, bool allow_step) {
        for (std::uint32_t i = 0; i < ms.iterations && d.LengthSq() > 1e-12f; ++i) {
            HitWorld hit;
            if (!cast(center, d, hit)) { center = add_f(center, d); return; }
            const float len = d.Length();
            const float travel = std::clamp(static_cast<float>(hit.distance) - skin, 0.0f, len);
            center = add_f(center, d / len * travel);
            JPH::Vec3 n = to_jolt(hit.normal);
            ++res.hits;
            if (!allow_step && n.Dot(up) < -0.1f) res.ceiling = true;
            // falling onto a walkable face (an edge's top beside it included) ends the fall there instead of sliding off
            if (!allow_step && d.Dot(up) < 0 && walkable(support_normal_world_up(world, hit, center, up, f))) return;
            // a step: up, across, down onto a walkable floor no higher than step_height; the round foot on an edge is on one, not on a slope
            const auto edge = [&] { return to_jolt(support_normal_world_up(world, hit, center, up, f)).Dot(up) - n.Dot(up) > kEdge; };
            if (allow_step && ms.step_height > 0 && std::fabs(d.Dot(up)) < 1e-6f && (!walkable(hit.normal) || edge())) {
                HitWorld h2;
                const float rise = cast(center, up * ms.step_height, h2) ? std::max(0.0f, static_cast<float>(h2.distance) - skin) : ms.step_height;
                const Vec3d raised = add_f(center, up * rise);
                const JPH::Vec3 way = d / len;
                HitWorld h3;
                const bool met = cast(raised, way * (len - travel), h3);
                if (!met || h3.distance > dbl(skin * 2)) {
                    const float room = met ? static_cast<float>(h3.distance) - skin : len - travel;
                    Vec3d moved = add_f(raised, way * room);
                    HitWorld h4;
                    const auto lands = [&] { return cast(moved, -up * (rise + skin), h4) && h4.distance > dbl(skin) && walkable(support_normal_world_up(world, h4, add_f(moved, way), up, f)); };
                    bool on = lands();
                    if (const float most = on ? step_limit(hit.normal) : 0; on && level(h4.point) > most) {
                        // the round foot hangs on an edge too high to step onto: back until the capsule passes beside it, onto what lies before it
                        const JPH::Vec3 off = flat(to_jolt(h4.normal)).NormalizedOr(JPH::Vec3::sZero());
                        const JPH::Vec3 from_edge(static_cast<float>(moved.x - h4.point.x), static_cast<float>(moved.y - h4.point.y), static_cast<float>(moved.z - h4.point.z));
                        const float into = -way.Dot(off), back = radius + skin - from_edge.Dot(off);
                        on = into * room > back;
                        if (on) moved = add_f(moved, way * -(back / into));
                        on = on && lands() && level(h4.point) <= most;
                    }
                    if (on) {
                        center = add_f(moved, -up * std::max(0.0f, static_cast<float>(h4.distance) - skin));
                        res.stepped = true;
                        return;
                    }
                }
            }
            const bool wall = allow_step && too_high(hit);
            if (wall) n = flat(n).NormalizedOr(n);
            // back to the skin's distance from a floor and such an edge, or the next face's edge stops the slide at every try
            const bool floor = !wall && walkable(hit.normal);
            if (allow_step && (wall || floor)) rise_by(n, skin + d.Dot(n) / len * static_cast<float>(hit.distance - dbl(travel)));
            d = d / len * (len - travel);
            const float rest = d.Length();
            d -= n * d.Dot(n);
            // a walkable slope met while walking: follow it up at the same speed
            if (allow_step && floor) d = d.NormalizedOr(JPH::Vec3::sZero()) * rest;
            if (plane_count < 3) planes[plane_count++] = n;
            if (plane_count >= 2) {
                const JPH::Vec3 crease = planes[plane_count - 2].Cross(planes[plane_count - 1]).NormalizedOr(JPH::Vec3::sZero());
                if (crease.LengthSq() > 0 && d.Dot(planes[plane_count - 2]) < 0) d = crease * d.Dot(crease);
            }
        }
    };
    slide(horizontal, true);
    plane_count = 0;
    slide(vertical, false);
    // a carry leaves the carrier out of its casts: what lies under that is not its ground
    if (carried) { res.position = add_f(center, -up * half); return res; }
    // the ground: snap down when walking off a step, then read what is under the capsule
    HitWorld ground;
    const bool rising = remaining.Dot(up) > 1e-5f;
    const float probe = (rising ? 0.0f : ms.ground_snap) + skin * 2;
    GroundTest floor{min_floor, center};
    const auto find_floor = [&](float reach) {
        if (!move_cast(world, shape, slide_rule, center, -up * reach, ground, &floor)) return false;
        if (ground.distance >= dbl(skin - JPH::cDefaultCollisionTolerance) || !too_high(ground)) return true;
        const Vec3d from = add_f(center, flat(to_jolt(ground.normal)).NormalizedOr(JPH::Vec3::sZero()) * skin);
        return move_cast(world, shape, slide_rule, from, -up * reach, ground, &floor);
    };
    bool under = find_floor(probe);
    // Slide past a steep face on the way down, then read the floor at the new place within the original reach.
    if (under && !rising && floor.barrier < ground.distance && ground.distance > dbl(skin + JPH::cDefaultCollisionTolerance)) {
        const float before = level(center);
        plane_count = 0;
        slide(-up * std::min(probe, static_cast<float>(ground.distance)), false);
        floor = GroundTest{min_floor, center};
        under = find_floor(probe - (before - level(center)));
    }
    if (under) {
        if (!rising && ground.distance > dbl(skin)) {
            const float distance = static_cast<float>(std::min(floor.barrier, ground.distance));
            center = add_f(center, -up * std::max(0.0f, distance - skin));
        } else if (!rising) rise_by(up, skin - static_cast<float>(ground.distance));
        res.grounded = ground.distance <= dbl(skin * 2) || !rising;
        res.ground_normal = floor.normal;
        res.ground = ground.body;
        res.ground_stable_id = ground.stable_id;
        res.ground_velocity = velocity_at_world(world, ground.body, ground.point);
        res.ground_terrain = terrain_hit_world(world, ground);
        res.ground_material = material_of_world(world, ground).material;
    }
    // what pinches it: the body it overlaps deepest at the end of the move, and the floor that holds it
    if (HitWorld inside; res.pinched && deepest(center, inside_rule, inside)) {
        res.pinch_body = inside.body;
        res.pinch_stable_id = inside.stable_id;
        res.pinch_depth = static_cast<float>(-inside.distance);
    }
    if (res.pinched) res.pinch_floor = res.ground;
    res.position = add_f(center, -up * half);
    return res;
}

// how an upright shape of the caller's frame stands in the world
JPH::Quat level_rotation(const OriginFrame& frame) noexcept { return frame.active && !frame.flat ? frame.local_to_world : JPH::Quat::sIdentity(); }

bool ground_sweep(ecs::World& world, const QueryShape& shape, JPH::QuatArg rotation, JPH::Vec3Arg up, Vec3d origin, double max_distance, HitWorld& hit, const QueryFilter& filter,
                  LightBodies& light, GroundTest& floor) {
    CastRule rule;
    rule.light = &light;
    if (!first_sweep_world(world, LocalShape(shape).get(), rotation, origin, from_jolt(-up), max_distance, filter, hit, rule, up, nullptr, &floor)) return false;
    hit.distance = std::max(0.0, hit.distance);
    return true;
}

MoveResult to_local_move(const OriginFrame& frame, const MoveResultWorld& rw) noexcept {
    MoveResult r;
    r.position = frame.pos_to_local(rw.position);
    r.grounded = rw.grounded;
    r.ground_normal = frame.dir_to_local(rw.ground_normal);
    r.ground = rw.ground;
    r.ground_stable_id = rw.ground_stable_id;
    r.ground_velocity = frame.dir_to_local(rw.ground_velocity);
    r.hits = rw.hits;
    r.stepped = rw.stepped;
    r.ceiling = rw.ceiling;
    r.pinched = rw.pinched;
    r.pinch_floor = rw.pinch_floor;
    r.pinch_body = rw.pinch_body;
    r.pinch_stable_id = rw.pinch_stable_id;
    r.pinch_depth = rw.pinch_depth;
    r.ground_material = rw.ground_material;
    r.ground_terrain = rw.ground_terrain;
    return r;
}

}  // namespace

MoveResultWorld detail::move_world(ecs::World& world, Vec3d position, Vec3 displacement, const MoveSettings& ms) {
    return move_capsule_world_by(world, position, displacement, JPH::Quat::sIdentity(), JPH::Vec3::sAxisY(), ms, false);
}

MoveResultWorld detail::carry_world(ecs::World& world, Vec3d position, Vec3 displacement, const MoveSettings& ms) {
    return move_capsule_world_by(world, position, displacement, JPH::Quat::sIdentity(), JPH::Vec3::sAxisY(), ms, true);
}

MoveResultWorld detail::motor_move_world(ecs::World& world, Vec3d position, Vec3 displacement, const MoveSettings& ms, LightBodies& light) {
    return move_capsule_world_by(world, position, displacement, JPH::Quat::sIdentity(), JPH::Vec3::sAxisY(), ms, false, &light);
}

namespace {
MoveResult move_capsule_by(ecs::World& world, Vec3 position, Vec3 displacement, const MoveSettings& ms, bool carried, LightBodies* light = nullptr) {
    const OriginFrame frame(world, ms.filter.plane_2d);
    const JPH::Vec3 up = frame.dir_to_world({0, 1, 0});
    return to_local_move(frame, move_capsule_world_by(world, from_jolt_r(frame.pos_to_world(position)), from_jolt(frame.dir_to_world(displacement)), level_rotation(frame), up, ms, carried, light));
}
}  // namespace

MoveResult move(ecs::World& world, Vec3 position, Vec3 displacement, const MoveSettings& ms) { return move_capsule_by(world, position, displacement, ms, false); }

MoveResult detail::carry(ecs::World& world, Vec3 position, Vec3 displacement, const MoveSettings& ms) { return move_capsule_by(world, position, displacement, ms, true); }

MoveResult detail::motor_move(ecs::World& world, Vec3 position, Vec3 displacement, const MoveSettings& ms, LightBodies& light) {
    return move_capsule_by(world, position, displacement, ms, false, &light);
}

bool detail::motor_ground_world(ecs::World& world, const QueryShape& shape, Vec3d origin, double max_distance, HitWorld& hit, const QueryFilter& filter, LightBodies& light) {
    GroundTest floor{light.floor, origin};
    if (!ground_sweep(world, shape, JPH::Quat::sIdentity(), JPH::Vec3::sAxisY(), origin, max_distance, hit, filter, light, floor)) return false;
    hit.normal = floor.normal;
    return true;
}

bool detail::motor_ground(ecs::World& world, const QueryShape& shape, Vec3 origin, float max_distance, Hit& hit, const QueryFilter& filter, LightBodies& light) {
    const OriginFrame frame(world, filter.plane_2d);
    GroundTest floor{light.floor, from_jolt_r(frame.pos_to_world(origin)), &frame};
    HitWorld met;
    if (!ground_sweep(world, shape, level_rotation(frame), frame.dir_to_world({0, 1, 0}), floor.center, dbl(max_distance), met, filter, light, floor)) return false;
    hit = frame.to_local_hit(met);
    hit.normal = floor.normal;
    return true;
}

namespace {
MoveShape local_shape(const OriginFrame& frame, const MoveSettings& ms) {
    return move_shape(ms, level_rotation(frame), frame.dir_to_world({0, 1, 0}));
}
Vec3d local_center(const OriginFrame& frame, const MoveShape& shape, Vec3 position) { return add_f(from_jolt_r(frame.pos_to_world(position)), shape.up * (shape.height * 0.5f)); }

class LightFilter final : public JPH::BodyFilter {
public:
    LightFilter(const ecs::World& w, const QueryFilter& f, const LightBodies& light) : all_(w, f), light_(light) {}
    bool ShouldCollideLocked(const JPH::Body& b) const override { return lighter(b, light_) && all_.ShouldCollideLocked(b); }
private:
    BodyFilterOf all_;
    const LightBodies& light_;
};
constexpr float kBounceFrom = 1;     // m/s: a slower body comes to rest against it, as Jolt has it
constexpr float kLeaveTime = 0.1f;   // s in which one without a bounce is out again

// position, up, velocity and the answer in the world's axes, as the bodies are
JPH::Vec3 push_light_by(ecs::World& world, ecs::Entity character, Vec3d position, JPH::QuatArg rotation, JPH::Vec3Arg up, JPH::Vec3Arg velocity, const MoveSettings& ms, const LightBodies& light) {
    Table* t = find_table(world);
    if (t == nullptr || !t->system || (!light.met && t->motor_pushes.load(std::memory_order_relaxed) == 0)) return JPH::Vec3::sZero();
    JAGE_PROFILE_ZONE("physics.push_light", "physics");
    thread_local std::vector<HitWorld> hits;
    thread_local std::vector<QueuedForce> pushes;
    hits.clear();
    pushes.clear();
    if (light.met) {
        const MoveShape shape = move_shape(ms, rotation, up);
        QueryFilter f = shape.filter;
        f.statics = f.kinematics = false;
        collide_near_world(*t, *shape.capsule, rotation, to_jolt_r(add_f(position, up * (shape.height * 0.5f))), JPH::CollideShapeSettings{}, f, LightFilter(world, f, light), true, hits);
    }
    JPH::Vec3 way = JPH::Vec3::sZero();
    const std::lock_guard<std::mutex> lock(t->forces_mutex);
    for (std::size_t i = 0; i < hits.size(); ++i) {
        const HitWorld& h = hits[i];
        const float depth = static_cast<float>(-h.distance);
        const JPH::Vec3 n = to_jolt(h.normal);
        bool deepest = true;
        for (std::size_t k = 0; k < hits.size(); ++k)
            if (hits[k].body == h.body && (hits[k].distance < h.distance || (hits[k].distance == h.distance && k < i))) deepest = false;
        const auto entry = t->bodies.find(h.body.id());
        if (!(depth > 0) || !deepest || n.Dot(up) >= light.floor || entry == t->bodies.end()) continue;
        const JPH::Body* b = t->system->GetBodyLockInterfaceNoLock().TryGetBody(entry->second.id);
        if (b == nullptr) continue;
        const JPH::Vec3 arm(to_jolt_r(h.point) - b->GetCenterOfMassPosition());
        const float approach = (b->GetPointVelocityCOM(arm) - velocity).Dot(n);
        const auto leaf = t->leaf_of.find(h.entity.id());
        const float bounce = approach > kBounceFrom && leaf != t->leaf_of.end() ? leaf->second->restitution * approach : 0.0f;
        const float change = approach + std::max(bounce, depth / kLeaveTime);
        if (!(change > 0)) continue;
        const float inverse = b->GetMotionProperties()->GetInverseMass();
        const float turning = b->GetInverseInertia().Multiply3x3(arm.Cross(n)).Cross(arm).Dot(n);
        // a push of this physics step is there already: its share of the way was taken with it
        const bool again = std::ranges::any_of(t->forces, [&](const QueuedForce& q) { return q.source == character.id() && q.entity == h.body.id(); });
        if (approach > 0 && !again) way += n * (depth / (1 + light.mass * inverse));
        pushes.push_back({h.body.id(), 1, ForceMode::Impulse, from_jolt(n * (-change / (inverse + turning))), h.point, character.id()});
    }
    std::erase_if(t->forces, [&](const QueuedForce& q) { return q.source == character.id(); });
    t->forces.insert(t->forces.end(), pushes.begin(), pushes.end());
    t->motor_pushes.store(static_cast<std::uint32_t>(std::ranges::count_if(t->forces, [](const QueuedForce& q) { return q.source != 0; })), std::memory_order_relaxed);
    return way;
}
}  // namespace

Vec3 detail::push_light_world(ecs::World& world, ecs::Entity character, Vec3d position, Vec3 velocity, const MoveSettings& ms, const LightBodies& light) {
    return from_jolt(push_light_by(world, character, position, JPH::Quat::sIdentity(), JPH::Vec3::sAxisY(), to_jolt(velocity), ms, light));
}

Vec3 detail::push_light(ecs::World& world, ecs::Entity character, Vec3 position, Vec3 velocity, const MoveSettings& ms, const LightBodies& light) {
    const OriginFrame frame(world, ms.filter.plane_2d);
    return frame.dir_to_local(push_light_by(world, character, from_jolt_r(frame.pos_to_world(position)), level_rotation(frame), frame.dir_to_world({0, 1, 0}), frame.dir_to_world(velocity), ms, light));
}

bool detail::start_contact(ecs::World& world, Vec3 position, const MoveSettings& ms, float& depth, Vec3& normal) {
    ensure_jolt();
    const OriginFrame frame(world, ms.filter.plane_2d);
    const MoveShape shape = local_shape(frame, ms);
    HitWorld inside;
    if (!start_inside(world, shape, local_center(frame, shape, position), kInsideRule, inside)) return false;
    depth = std::max(0.0f, static_cast<float>(-inside.distance));
    normal = frame.dir_to_local(inside.normal);
    return true;
}

bool detail::slide_cast(ecs::World& world, Vec3 position, Vec3 displacement, const MoveSettings& ms, Hit& hit) {
    ensure_jolt();
    const OriginFrame frame(world, ms.filter.plane_2d);
    const MoveShape shape = local_shape(frame, ms);
    HitWorld met;
    if (!move_cast(world, shape, CastRule{}, local_center(frame, shape, position), frame.dir_to_world(displacement), met)) return false;
    hit = frame.to_local_hit(met);
    return true;
}

namespace {

std::vector<HitWorld> live_statics_world(ecs::World& world, const QueryFilter& filter, auto&& query) {
    QueryFilter statics = filter;
    statics.kinematics = statics.dynamics = false;
    return query(world, statics);
}

}  // namespace

bool rewind_raycast_world(ecs::World& world, std::uint64_t step, Vec3d origin, Vec3 direction, double max_distance, HitWorld& hit, const QueryFilter& filter) {
    JAGE_PROFILE_ZONE("physics.rewind", "physics");
    Table* t = find_table(world);
    if (t == nullptr) return false;
    const HistoryRecord* rec = nullptr;
    for (const HistoryRecord& r : t->history) if (r.key == step) rec = &r;
    if (rec == nullptr) return false;
    std::vector<HitWorld> hits = live_statics_world(world, filter, [&](ecs::World& w, const QueryFilter& f) { return raycast_all_world(w, origin, direction, max_distance, f); });
    const JPH::Vec3 dir = detail::unit_direction(direction);
    const D3 o = dvec(origin), d = dvec(dir);
    JPH::RayCastSettings settings;
    settings.mTreatConvexAsSolid = true;
    settings.mBackFaceModeTriangles = JPH::EBackFaceMode::CollideWithBackFaces;  // a rewound ray meets back faces too
    for (const HistoryBody& b : rec->bodies) {
        if ((filter.ignore.valid() && b.entity == filter.ignore.id()) || (filter.ignore_also.valid() && b.entity == filter.ignore_also.id()) || own_bone(world, ecs::Entity::from_id(b.entity), filter.ignore) || hangs_below(world, b.entity, filter.ignore_below)) continue;
        if ((b.motion == MotionType::Dynamic && !filter.dynamics) || (b.motion == MotionType::Kinematic && !filter.kinematics)) continue;
        if (b.trigger && !filter.triggers) continue;
        if (planar(b.layer) != filter.plane_2d || ((filter.layers >> layer_of(b.layer)) & 1u) == 0) continue;
        const JPH::RVec3 com = b.position;
        double from = 0, to = 0;
        if (!span_near(b.shape->GetWorldSpaceBounds(JPH::Mat44::sRotationTranslation(b.rotation, JPH::Vec3(com)), JPH::Vec3::sOne()), JPH::Vec3::sZero(), o, d, max_distance, from, to)) continue;
        const JPH::TransformedShape ts(JPH::RVec3(com), b.rotation, b.shape, JPH::BodyID());
        JPH::ClosestHitCollisionCollector<JPH::CastRayCollector> closest;
        JPH::RayCastResult r;
        double part_from = from, part_span = to - from, at = std::numeric_limits<double>::infinity();
        const auto flush = [&] {
            if (closest.HadHit() && part_from + dbl(closest.mHit.mFraction) * part_span < at) {
                r = closest.mHit;
                at = part_from + dbl(r.mFraction) * part_span;
            }
            closest.Reset();
        };
        cast_ray_near(ts, o, d, dir, max_distance, from, to - from, settings, closest, [&](double f, double s) {
            flush();
            part_from = f;
            part_span = s;
        });
        flush();
        if (at == std::numeric_limits<double>::infinity()) continue;
        HitWorld h;
        h.body = ecs::Entity::from_id(b.entity);
        const std::uint64_t collider = b.shape->GetSubShapeUserData(r.mSubShapeID2);
        h.entity = collider != 0 ? ecs::Entity::from_id(collider) : h.body;
        h.distance = at;
        const D3 pt = along(o, d, at);
        h.point = {pt.x, pt.y, pt.z};
        h.normal = from_jolt((b.rotation * b.shape->GetSurfaceNormal(r.mSubShapeID2, b.rotation.Conjugated() * minus(along(o, d, at), com))).Normalized());
        hits.push_back(h);
    }
    if (hits.empty()) return false;
    std::sort(hits.begin(), hits.end(), hit_world_less);
    hit = hits.front();
    return true;
}

bool rewind_raycast(ecs::World& world, std::uint64_t step, Vec3 origin, Vec3 direction, float max_distance, Hit& hit, const QueryFilter& filter) {
    const OriginFrame frame(world, filter.plane_2d);
    HitWorld hw;
    if (!rewind_raycast_world(world, step, from_jolt_r(frame.pos_to_world(origin)), from_jolt(frame.dir_to_world(direction)), dbl(max_distance), hw, filter)) return false;
    hit = frame.to_local_hit(hw);
    return true;
}

std::vector<HitWorld> rewind_overlap_world(ecs::World& world, std::uint64_t step, const QueryShape& shape, Vec3d center, const QueryFilter& filter) {
    JAGE_PROFILE_ZONE("physics.rewind", "physics");
    Table* t = find_table(world);
    if (t == nullptr) return {};
    const HistoryRecord* rec = nullptr;
    for (const HistoryRecord& r : t->history) if (r.key == step) rec = &r;
    if (rec == nullptr) return {};
    std::vector<HitWorld> hits = live_statics_world(world, filter, [&](ecs::World& w, const QueryFilter& f) { return overlap_world(w, shape, center, f); });
    JPH::Quat qr;
    if (!detail::unit_rotation(shape.rotation, qr)) return hits;
    const LocalShape q(shape);
    const D3 c = dvec(center);
    for (const HistoryBody& b : rec->bodies) {
        if ((filter.ignore.valid() && b.entity == filter.ignore.id()) || (filter.ignore_also.valid() && b.entity == filter.ignore_also.id()) || own_bone(world, ecs::Entity::from_id(b.entity), filter.ignore) || hangs_below(world, b.entity, filter.ignore_below)) continue;
        if ((b.motion == MotionType::Dynamic && !filter.dynamics) || (b.motion == MotionType::Kinematic && !filter.kinematics)) continue;
        if (b.trigger && !filter.triggers) continue;
        if (planar(b.layer) != filter.plane_2d || ((filter.layers >> layer_of(b.layer)) & 1u) == 0) continue;
        const JPH::RVec3 com = b.position;
        JPH::AllHitCollisionCollector<JPH::CollideShapeCollector> collector;
        JPH::CollideShapeSettings settings;
        JPH::CollisionDispatch::sCollideShapeVsShape(&q.get(), b.shape.GetPtr(), JPH::Vec3::sOne(), JPH::Vec3::sOne(), JPH::Mat44::sRotationTranslation(qr, minus(c, com)), JPH::Mat44::sRotation(b.rotation),
                                                     JPH::SubShapeIDCreator(), JPH::SubShapeIDCreator(), settings, collector);
        for (const JPH::CollideShapeResult& r : collector.mHits) {
            HitWorld h;
            h.body = ecs::Entity::from_id(b.entity);
            const std::uint64_t collider = b.shape->GetSubShapeUserData(r.mSubShapeID2);
            h.entity = collider != 0 ? ecs::Entity::from_id(collider) : h.body;
            h.point = from_jolt_r(plus_r(r.mContactPointOn2, com));
            h.normal = from_jolt(-r.mPenetrationAxis.NormalizedOr(JPH::Vec3::sAxisY()));
            hits.push_back(h);
        }
    }
    std::sort(hits.begin(), hits.end(), collider_world_less);
    hits.erase(std::unique(hits.begin(), hits.end(), same_collider_world), hits.end());
    return hits;
}

bool is_terrain_hit(ecs::World& world, const Hit& hit) {
    return detail::terrain_of(world, hit.chunk, hit.stable_id);
}

std::vector<Hit> rewind_overlap(ecs::World& world, std::uint64_t step, const QueryShape& shape, Vec3 center, const QueryFilter& filter) {
    JPH::Quat rotation;
    if (!detail::unit_rotation(shape.rotation, rotation)) return {};
    const OriginFrame frame(world, filter.plane_2d);
    QueryShape ws = shape;
    ws.rotation = from_jolt(frame.rot_to_world(shape.rotation));
    const std::vector<HitWorld> raw = rewind_overlap_world(world, step, ws, from_jolt_r(frame.pos_to_world(center)), filter);
    std::vector<Hit> out;
    out.reserve(raw.size());
    for (const HitWorld& hw : raw) out.push_back(frame.to_local_hit(hw));
    return out;
}

}  // namespace jage::physics
