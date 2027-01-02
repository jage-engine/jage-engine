// Physics in world snapshots (manual 35, "Snapshots"): the table and Jolt's saved state as a section of every capture; exact body holds.
#include "bodies.hpp"
#include "jolt.hpp"
#include "snapshot_walk.hpp"
#include "step.hpp"

#include <Jolt/Physics/Body/BodyPair.h>
#include <Jolt/Physics/Collision/Shape/SubShapeIDPair.h>
#include <Jolt/Physics/StateRecorder.h>

#include <algorithm>
#include <bit>
#include <cstring>
#include <iterator>
#include <string>
#include <unordered_map>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/csg/snapshot.hpp"
#include "jage/ecs/section_bytes.hpp"
#include "jage/physics/joints.hpp"
#include "jage/physics/snapshot.hpp"

namespace jage::physics::detail {
namespace {

static_assert(sizeof(Vec3) == 12 && sizeof(Vec3d) == 24 && sizeof(Quat) == 16, "poses travel as packed floats and doubles");
static_assert(kTableBodyBytes == 8 + 8 + 4 + 2 + 3 * sizeof(Vec3) + sizeof(Vec3d) + 2 * sizeof(Quat) && kTableWorldRotationAt == kTableSeenPositionAt + 3 * sizeof(Vec3) + sizeof(Vec3d) + sizeof(Quat));
static_assert(kHistoryLayerAt == kHistoryPositionAt + sizeof(Vec3d) + sizeof(Quat) && kHistoryRecordBytes == 8 + sizeof(Vec3d) + sizeof(Quat) + 6 && kPairCountBytes == 8 + 8 + sizeof(PairCount::count) + 1 + sizeof(PairCount::trigger_entity) && kPairCountAt == 16);
static_assert(JPH_VERSION_MAJOR == 5 && JPH_VERSION_MINOR == 6 && JPH_VERSION_PATCH == 0,
              "the section walker reads Jolt's saved layout: read Body::SaveState, MotionProperties::SaveState and the SaveState of the constraint types again, then move this assert");
static_assert(sizeof(JPH::Real) == sizeof(double), "the section walker reads double precision positions");

using JPH::uint64;
constexpr std::uint64_t kJoltVersion = JPH_VERSION_ID;
constexpr auto kBodiesState = JPH::EStateRecorderState::Global | JPH::EStateRecorderState::Bodies;
// Jolt's saved body (double precision): BodyID, active flag, double position, rotation; a moving body adds velocities, force, torque, sleep offset and sleep test
constexpr std::size_t kBodyBytes = sizeof(JPH::BodyID) + sizeof(bool) + 3 * sizeof(double) + sizeof(JPH::Quat);
constexpr std::size_t kMotionBytes = 2 * 3 * sizeof(float) + 2 * sizeof(JPH::Float3) + sizeof(JPH::Double3) + 3 * sizeof(JPH::Sphere) + sizeof(float) + sizeof(bool);
constexpr std::size_t kHeldBytes = kBodyBytes - sizeof(JPH::BodyID) + kMotionBytes;
static_assert(kBodyActiveAt == sizeof(JPH::BodyID) && kBodyPositionAt == kBodyActiveAt + sizeof(bool) && kBodyRotationAt == kBodyPositionAt + 3 * sizeof(double));
static_assert(kBodyLinearAt == kBodyBytes && kBodyAngularAt == kBodyLinearAt + 3 * sizeof(float) && kBodyAllowSleepingAt == kBodyBytes + kMotionBytes - sizeof(bool));
static_assert(sizeof(JPH::EMotorState) == sizeof(std::int32_t) && sizeof(JPH::HingeRotationConstraintPart::Vec2) == 2 * sizeof(float));
// Jolt's saved constraints: the enabled flag, then each constraint part's accumulated impulse and the type's motor state and targets
static_assert(kConstraintLayouts[0].bytes == sizeof(bool) + 2 * 3 * sizeof(float));
static_assert(kConstraintLayouts[1].bytes == sizeof(bool) + 3 * sizeof(float));
static_assert(kConstraintLayouts[2].bytes == sizeof(bool) + sizeof(float) + sizeof(JPH::HingeRotationConstraintPart::Vec2) + 3 * sizeof(float) + sizeof(float) + sizeof(JPH::EMotorState) + 2 * sizeof(float));
static_assert(kConstraintLayouts[3].bytes == sizeof(bool) + 3 * sizeof(float) + 3 * sizeof(float) + 3 * sizeof(float) + 2 * sizeof(JPH::EMotorState) + 3 * sizeof(float) + sizeof(JPH::Quat));
static_assert(kConstraintLayouts[4].bytes == sizeof(bool) + sizeof(float) + sizeof(JPH::DualAxisConstraintPart::Vec2) + 3 * sizeof(float) + sizeof(float) + sizeof(JPH::EMotorState) + 2 * sizeof(float));
static_assert(kConstraintLayouts[5].bytes == sizeof(bool) + sizeof(float) + 3 * sizeof(float) && kConstraintLayouts[5].direction_at == sizeof(bool) + sizeof(float));
static_assert(std::size(kConstraintLayouts) == static_cast<std::size_t>(JointKind::Distance) + 1);
static_assert(kConstraintLayouts[2].motor_at[0] == kConstraintLayouts[2].bytes - 3 * sizeof(float) && kConstraintLayouts[4].motor_at[0] == kConstraintLayouts[4].bytes - 3 * sizeof(float));
static_assert(kConstraintLayouts[3].motor_at[0] == kConstraintLayouts[3].bytes - 9 * sizeof(float) && kConstraintLayouts[3].motor_at[1] == kConstraintLayouts[3].bytes - 8 * sizeof(float));

// Jolt's state streams over bytes: appended on save, read with a bound on restore
class Recorder final : public JPH::StateRecorder {
public:
    explicit Recorder(std::vector<std::uint8_t>& out) : out_(&out) {}
    explicit Recorder(std::span<const std::uint8_t> in) : in_(in) {}
    void WriteBytes(const void* data, size_t n) override { const auto* c = static_cast<const std::uint8_t*>(data); out_->insert(out_->end(), c, c + n); }
    void ReadBytes(void* data, size_t n) override {
        if (n > in_.size() - at_) { failed_ = true; std::memset(data, 0, n); return; }
        std::memcpy(data, in_.data() + at_, n);
        at_ += n;
    }
    bool IsEOF() const override { return failed_; }  // Jolt's sense: a read went past the end
    bool IsFailed() const override { return failed_; }
    [[nodiscard]] bool read_all() const noexcept { return !failed_ && at_ == in_.size(); }
private:
    std::vector<std::uint8_t>* out_ = nullptr;
    std::span<const std::uint8_t> in_;
    std::size_t at_ = 0;
    bool failed_ = false;
};

// static blocks are the host's; their canonical side table follows a restored origin, while their bodies stay out of the saved state
class SaveFilter final : public JPH::StateRecorderFilter {
public:
    bool ShouldSaveBody(const JPH::Body& b) const override { return (b.GetUserData() & kBlockTag) == 0; }
};

class NoContacts final : public JPH::StateRecorderFilter {
public:
    bool ShouldSaveContact(const JPH::BodyID&, const JPH::BodyID&) const override { return false; }
};

// a contact restores when both bodies exist: a static block the host has not made resident again loses its contacts
class RestoreFilter final : public JPH::StateRecorderFilter {
public:
    explicit RestoreFilter(const JPH::BodyLockInterface& locks) : locks_(locks) {}
    bool ShouldRestoreContact(const JPH::BodyID& a, const JPH::BodyID& b) const override { return locks_.TryGetBody(a) != nullptr && locks_.TryGetBody(b) != nullptr; }
private:
    const JPH::BodyLockInterface& locks_;
};

using Out = ecs::SectionWriter;
using In = ecs::SectionReader;

bool valid_body_id_bits(std::uint32_t id) noexcept {
    return id == JPH::BodyID::cInvalidBodyID || (id & JPH::BodyID::cBroadPhaseBit) == 0;
}

// The value tier by a float's bits (NaN and infinity order above every limit): lengths, positions and velocities, points relative to
// a body, forces and impulses; the product of three limited values stays finite. A rotation Jolt reads is a unit quaternion by its own test.
constexpr std::uint32_t kLength = std::bit_cast<std::uint32_t>(1.0e9f), kLocal = std::bit_cast<std::uint32_t>(1.0e5f), kImpulse = std::bit_cast<std::uint32_t>(1.0e12f);
constexpr std::uint64_t kLengthDouble = std::bit_cast<std::uint64_t>(1.0e9);
constexpr std::uint32_t kOne = std::bit_cast<std::uint32_t>(1.0f);
bool within(float v, std::uint32_t limit) noexcept { return (std::bit_cast<std::uint32_t>(v) & 0x7FFF'FFFFu) <= limit; }
bool within(double v, std::uint64_t limit) noexcept { return (std::bit_cast<std::uint64_t>(v) & 0x7FFF'FFFF'FFFF'FFFFull) <= limit; }
bool within(const float* v, std::size_t n, std::uint32_t limit) noexcept { return std::all_of(v, v + n, [limit](float x) { return within(x, limit); }); }
bool within(const double* v, std::size_t n, std::uint64_t limit) noexcept { return std::all_of(v, v + n, [limit](double x) { return within(x, limit); }); }
bool within(const Vec3& v, std::uint32_t limit) noexcept { return within(v.x, limit) && within(v.y, limit) && within(v.z, limit); }
bool within(const Vec3d& v, std::uint64_t limit) noexcept { return within(v.x, limit) && within(v.y, limit) && within(v.z, limit); }
bool within(const Quat& q, std::uint32_t limit) noexcept { return within(q.x, limit) && within(q.y, limit) && within(q.z, limit) && within(q.w, limit); }
bool unit(const float q[4]) noexcept { return within(q, 4, kLength) && JPH::Quat(q[0], q[1], q[2], q[3]).IsNormalized(); }
bool unit(const Quat& q) noexcept { const float f[4] = {q.x, q.y, q.z, q.w}; return unit(f); }
// Jolt divides the next step's time by the previous one when it is above 0
bool step_time(float v) noexcept { return v == 0.0f || (v >= 1.0e-4f && v <= 1.0f); }

// The first value outside the limits; the walk goes on, so a malformed section is refused even behind such a value.
struct Values {
    const char* why = nullptr;
    void check(bool ok, const char* what) noexcept { if (!ok && why == nullptr) why = what; }
};

constexpr std::uint8_t kStale = 1, kPut = 4;
struct BodyRec {
    std::uint64_t entity = 0, shape_hash = 0;
    std::uint32_t id = 0;
    std::uint8_t motion = 0, marks = 0;  // kStale: Jolt drops the body's contact cache in the next step (a shape set since the last); kPut: a game's write put it elsewhere in the last, from `put_position` and `put_rotation`
    Vec3 seen_position{}, written_linear{}, written_angular{};
    Vec3d world_position{}, put_position{};
    Quat seen_rotation{}, world_rotation{}, put_rotation{};
};
struct HistoryRec {
    std::uint64_t entity = 0;
    Vec3d position{};
    Quat rotation{};
    std::uint32_t layer = 0;
    std::uint8_t motion = 0, trigger = 0;
};
struct JointRec {
    std::uint64_t entity = 0, hash = 0;
    std::uint8_t kind = 0;  // JointKind, the type of its Jolt constraint
};
// A joint whose component no longer gives it: what it was made and tuned from, by its place in the joint table.
struct CarriedJoint {
    std::uint32_t joint = 0;
    Joint component{};
    Vec3 scale_a{}, scale_b{};
};
// A pose of the history whose body has another shape now or is gone; layer, motion and trigger are its recipe's.
struct RetiredPose {
    std::uint32_t record = 0, recipe = 0;
    std::uint64_t entity = 0;
    Vec3d position{};
    Quat rotation{};
};
// The section's first byte.
constexpr std::uint8_t kLive = 1, kGeometry = 2;

// The joint kind of a constraint the engine made, kNoKind for any other.
constexpr std::uint8_t kNoKind = 0xFF;
std::uint8_t kind_of(const JPH::Constraint& c) noexcept {
    switch (c.GetSubType()) {
        case JPH::EConstraintSubType::Fixed: return static_cast<std::uint8_t>(JointKind::Fixed);
        case JPH::EConstraintSubType::Point: return static_cast<std::uint8_t>(JointKind::Point);
        case JPH::EConstraintSubType::Hinge: return static_cast<std::uint8_t>(JointKind::Hinge);
        case JPH::EConstraintSubType::SwingTwist: return static_cast<std::uint8_t>(JointKind::SwingTwist);
        case JPH::EConstraintSubType::Slider: return static_cast<std::uint8_t>(JointKind::Slider);
        case JPH::EConstraintSubType::Distance: return static_cast<std::uint8_t>(JointKind::Distance);
        default: return kNoKind;
    }
}

struct Parsed {
    std::uint8_t state = 0;  // kLive missing: the world had colliders or shape data and no physics yet
    std::vector<Geometry> geometry;
    std::vector<std::pair<std::uint64_t, std::uint32_t>> data;  // set_shape_data's, by collider entity id
    std::uint64_t jolt = 0, steps = 0;
    std::uint32_t history_capacity = 0, next_slot = 0, block_base = 0, block_stride = 0, block_chunks = 0;
    std::vector<std::pair<std::uint64_t, std::uint32_t>> slots;
    std::vector<std::uint32_t> free_slots;
    std::vector<std::uint8_t> sequence;
    std::vector<BodyRec> bodies;
    std::vector<JointRec> joints;  // in Jolt's constraint order
    std::vector<std::uint32_t> resident;
    std::vector<std::pair<std::pair<std::uint64_t, std::uint64_t>, SubPair>> sub_pairs;
    std::vector<std::pair<std::pair<std::uint64_t, std::uint64_t>, PairCount>> pairs;
    std::vector<ContactEventWorld> events;
    std::vector<QueuedForce> forces;
    std::vector<std::pair<std::uint64_t, ShapeFailure>> failures;
    std::vector<std::uint64_t> full, refused, clamped;
    std::vector<std::pair<std::uint64_t, std::vector<HistoryRec>>> history;
    std::vector<std::shared_ptr<const ShapeRecipe>> recipes;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> leaving;  // (body, recipe): the bodies the components do not give
    std::vector<CarriedJoint> carried;
    std::vector<std::uint32_t> rebuilt;
    std::vector<RetiredPose> retired;
    std::span<const std::uint8_t> jolt_bodies, jolt_contacts, jolt_constraints;
    std::vector<std::uint64_t> scratch;  // the uniqueness tests' marks, one allocation a parse
};

template <typename T> void put_list(Out& o, const T& list) {
    o.count(list.size());
    for (const auto& v : list) o.put(v);
}
// One mark a bit; `mark` answers whether the bit was set before.
void marks(std::vector<std::uint64_t>& scratch, std::size_t n) { scratch.assign((n + 63) / 64, 0); }
bool mark(std::vector<std::uint64_t>& scratch, std::size_t i) noexcept {
    const std::uint64_t bit = std::uint64_t{1} << (i % 64);
    const bool was = (scratch[i / 64] & bit) != 0;
    scratch[i / 64] |= bit;
    return was;
}

void put_floats(Out& o, JPH::Vec3Arg v) { o.put(from_jolt(v)); }
bool get_floats(In& in, JPH::Vec3& v, Values& values, const char* what) {
    Vec3 f;
    if (!in.get(f)) return false;
    values.check(within(f, kLength), what);
    v = to_jolt(f);
    return true;
}

// The arrays recipes and shape data name, each once; a geometry's number is its place from 1, 0 none.
class Pool {
public:
    std::uint32_t add(const Geometry& g) {
        if (g.id == 0) return 0;
        const auto [it, made] = places_.try_emplace({g.csg != nullptr, g.id}, static_cast<std::uint32_t>(list_.size() + 1));
        if (made) list_.push_back(&g);
        return it->second;
    }
    [[nodiscard]] bool empty() const noexcept { return list_.empty(); }
    void write(Out& o) const {
        o.count(list_.size());
        for (const Geometry* g : list_) {
            o.put(static_cast<std::uint8_t>(g->csg != nullptr));
            if (g->csg != nullptr) { csg::write_collider(o, *g->csg); continue; }
            const ShapeData& d = *g->data;
            o.array(d.points);
            o.array(d.indices);
            o.array(d.heights);
            o.put(d.samples);
            o.put(d.spacing);
        }
    }
private:
    std::map<std::pair<bool, std::uint64_t>, std::uint32_t> places_;
    std::vector<const Geometry*> list_;
};
bool read_geometry(In& in, Geometry& g, Values& values) {
    bool csg = false;
    if (!in.flag(csg)) return false;
    if (csg) {
        auto c = std::make_shared<csg::ColliderShapes>();
        if (!csg::read_collider(in, *c)) return false;
        g = geometry_of(std::shared_ptr<const csg::ColliderShapes>(std::move(c)));
        return true;
    }
    ShapeData d;
    if (!in.array(d.points) || !in.array(d.indices) || !in.array(d.heights) || !in.get(d.samples) || !in.get(d.spacing)) return false;
    const bool sound = std::all_of(d.points.begin(), d.points.end(), [](const Vec3& v) { return within(v, kLength); }) && within(d.heights.data(), d.heights.size(), kLength) && within(d.spacing, kLength);
    values.check(sound, "a shape's arrays that are not finite or beyond 1e9");
    g = geometry_of(std::move(d));
    return true;
}

// The recipes a section names, each once in the order they are first named.
class Recipes {
public:
    std::uint32_t add(const std::shared_ptr<const ShapeRecipe>& r) {
        const auto [it, made] = places_.try_emplace(r.get(), static_cast<std::uint32_t>(list.size()));
        if (made) list.push_back(r);
        return it->second;
    }
    std::vector<std::shared_ptr<const ShapeRecipe>> list;
private:
    std::unordered_map<const ShapeRecipe*, std::uint32_t> places_;
};

constexpr std::size_t kRecipeInputBytes = 8 + 1 + 12 + 12 + 16 + 8 + 4 + 8 + 1 + 2 + 1 + 8 + 64 + 4;
static_assert(kPlainRecipeBytes == 2 + 2 * 4 + 2 * sizeof(Vec3) + 2 + 4 + kRecipeInputBytes);
constexpr std::uint8_t kRecipeSheared = 1, kRecipePlane = 2, kRecipeOneWay = 4;
void write_recipe(Out& o, const ShapeRecipe& r, Pool& pool) {
    o.put(static_cast<std::uint8_t>(r.motion));
    o.put(static_cast<std::uint8_t>(r.quality));
    o.put(r.mass);
    o.put(r.extra_mass);
    o.put(r.center_of_mass);
    put_floats(o, r.scale);
    o.put(static_cast<std::uint8_t>((r.static_sheared ? kRecipeSheared : 0u) | (r.plane_2d ? kRecipePlane : 0u) | (r.one_way ? kRecipeOneWay : 0u)));
    o.put(static_cast<std::uint8_t>(r.affine_chain));
    if (r.static_sheared || r.affine_chain) for (JPH::uint c = 0; c < 3; ++c) put_floats(o, r.linear.GetColumn3(c));
    o.count(r.inputs.size());
    for (const ShapeInput& in : r.inputs) {
        const Collider& c = in.c;
        o.put(in.collider.id());
        o.put(static_cast<std::uint8_t>(c.shape));
        o.put(c.size); o.put(c.center); o.put(c.rotation);
        o.put(c.mesh.id);
        o.put(c.density);
        o.put(c.material.id);
        o.put(c.layer);
        o.put(c.collides_with);
        o.put(static_cast<std::uint8_t>(c.trigger));
        o.put(in.material.friction);
        o.put(in.material.restitution);
        for (JPH::uint k = 0; k < 4; ++k) { JPH::Float4 column; in.local.GetColumn4(k).StoreFloat4(&column); o.put(column); }
        o.put(pool.add(in.geometry));
    }
}
bool read_recipe(In& in, std::span<const Geometry> pool, ShapeRecipe& r, Values& values, std::string& why) {
    constexpr const char* what = "a shape's inputs that are not finite or beyond 1e9";
    const auto bad = [&why](const char* reason) { why = reason; return false; };
    std::uint32_t n = 0;
    std::uint8_t kind = 0;
    if (!in.choice(r.motion, MotionType::Dynamic) || !in.choice(r.quality, MotionQuality::Continuous) || !in.get(r.mass) || !in.get(r.extra_mass) || !in.get(r.center_of_mass)) return false;
    if (!get_floats(in, r.scale, values, what) || !in.get(kind) || !in.flag(r.affine_chain)) return false;
    r.static_sheared = (kind & kRecipeSheared) != 0;
    r.plane_2d = (kind & kRecipePlane) != 0;
    r.one_way = (kind & kRecipeOneWay) != 0;
    if (kind > (kRecipeSheared | kRecipePlane | kRecipeOneWay) || (r.one_way && !r.plane_2d)) return bad("a shape of a kind the engine never writes");
    values.check(within(r.mass, kLength) && within(r.extra_mass, kLength) && within(r.center_of_mass, kLength), what);
    if (r.static_sheared && r.motion != MotionType::Static) return bad("a moving body's shape inputs with a shear");
    if (r.static_sheared || r.affine_chain)
        for (JPH::uint c = 0; c < 3; ++c) {
            JPH::Vec3 column;
            if (!get_floats(in, column, values, what)) return false;
            r.linear.SetColumn3(c, column);
        }
    if (!in.count(n, kRecipeInputBytes)) return false;
    if (n == 0) return bad("a shape of no collider");
    r.inputs.resize(n);
    std::uint64_t last = 0;
    for (std::uint32_t i = 0; i < n; ++i) {
        ShapeInput& input = r.inputs[i];
        Collider& c = input.c;
        std::uint64_t id = 0;
        std::uint32_t geometry = 0;
        if (!in.get(id) || !in.choice(c.shape, ShapeKind::Csg) || !in.get(c.size) || !in.get(c.center) || !in.get(c.rotation) || !in.get(c.mesh.id) || !in.get(c.density) || !in.get(c.material.id) || !in.get(c.layer) ||
            !in.get(c.collides_with) || !in.flag(c.trigger) || !in.get(input.material.friction) || !in.get(input.material.restitution))
            return false;
        if (i > 0 && id <= last) return bad("a shape's colliders out of order or named twice");
        if (c.layer >= kLayers) return bad("a shape's collider on a layer beyond 15");
        last = id;
        input.collider = ecs::Entity::from_id(id);
        values.check(within(c.size, kLength) && within(c.center, kLength) && within(c.rotation, kLength) && within(c.density, kLength) && within(input.material.friction, kLength) && within(input.material.restitution, kLength), what);
        for (JPH::uint k = 0; k < 4; ++k) {
            JPH::Float4 column;
            if (!in.get(column)) return false;
            values.check(within(&column.x, 4, kLength), what);
            input.local.SetColumn4(k, JPH::Vec4::sLoadFloat4(&column));
        }
        if (!in.get(geometry)) return false;
        if (geometry > pool.size()) return bad("a shape naming arrays the snapshot does not hold");
        if (geometry != 0) input.geometry = pool[geometry - 1];
        if (!fits(c.shape, input.geometry)) return bad("a shape whose arrays are not of its kind");
    }
    return true;
}

// A joint component's fields in their order, by one function for both ways.
template <typename F> bool joint_fields(Joint& j, F&& f) {
    return f(j.body_a.id) && f(j.body_b.id) && f(j.anchor_a) && f(j.rotation_a) && f(j.anchor_b) && f(j.rotation_b) && f(j.limit_min) && f(j.limit_max) && f(j.swing_limit) && f(j.travel_min) && f(j.travel_max) &&
           f(j.spring_frequency) && f(j.spring_damping) && f(j.motor_target) && f(j.motor_speed) && f(j.motor_force) && f(j.motor_frequency) && f(j.motor_damping) && f(j.break_force) && f(j.break_torque) && f(j.friction);
}
constexpr std::size_t kCarriedJointBytes = 4 + 3 + 2 * 8 + 2 * 12 + 2 * 16 + 15 * 4 + 2 * 12;
void write_joint(Out& o, std::uint32_t place, const JointEntry& entry) {
    Joint j = entry.joint;
    o.put(place);
    o.put(static_cast<std::uint8_t>(j.kind));
    o.put(static_cast<std::uint8_t>(j.motor));
    o.put(static_cast<std::uint8_t>(j.collide_connected));
    (void)joint_fields(j, [&o](const auto& v) { o.put(v); return true; });
    put_floats(o, entry.scale_a);
    put_floats(o, entry.scale_b);
}
bool read_joint(In& in, CarriedJoint& c, Values& values) {
    Joint& j = c.component;
    if (!in.get(c.joint) || !in.choice(j.kind, JointKind::Distance) || !in.choice(j.motor, JointMotorMode::Position) || !in.flag(j.collide_connected)) return false;
    bool sound = true;
    const auto read = [&](auto& v) {
        if (!in.get(v)) return false;
        if constexpr (!std::is_same_v<std::remove_cvref_t<decltype(v)>, std::uint64_t>) sound = sound && within(v, kLength);
        return true;
    };
    if (!joint_fields(j, read) || !in.get(c.scale_a) || !in.get(c.scale_b)) return false;
    values.check(sound && within(c.scale_a, kLength) && within(c.scale_b, kLength), "a joint's component that is not finite or beyond 1e9");
    return true;
}

// Jolt's saved bodies part names exactly the captured bodies, by index, with their records' sizes and flags: Jolt reads nothing out of
// bounds, activates no static body and finds no sleeping body moving; its poses, velocities and sleep tests go to the value tier.
bool walk_bodies(std::span<const std::uint8_t> blob, std::size_t base, std::span<const BodyRec> bodies, Values& values, WalkedSection* out, std::string& why) {
    std::vector<const BodyRec*> expected;
    expected.reserve(bodies.size());
    for (const BodyRec& b : bodies) expected.push_back(&b);
    std::sort(expected.begin(), expected.end(), [](const BodyRec* a, const BodyRec* b) { return JPH::BodyID(a->id).GetIndex() < JPH::BodyID(b->id).GetIndex(); });
    In in(blob);
    std::uint8_t state = 0;
    float global[4] = {};
    std::uint32_t n = 0;
    const auto bad = [&why](const char* what) { why = what; return false; };
    if (!in.get(state) || state != static_cast<std::uint8_t>(kBodiesState) || !in.get(global) || !in.get(n) || n != expected.size()) return bad("the saved bodies do not match the body table");
    values.check(step_time(global[0]), "a previous step time that is neither 0 nor 1e-4 to 1 s");
    values.check(within(global + 1, 3, kLength), "a gravity that is not finite or beyond 1e9");
    if (out != nullptr) out->bodies.reserve(n);
    for (const BodyRec* r : expected) {
        const bool moving = r->motion != static_cast<std::uint8_t>(MotionType::Static);
        WalkedBody w;
        w.entity = r->entity;
        w.at = base + in.at();
        w.moving = moving;
        if (!in.get(w.id) || w.id != r->id || !in.get(w.active) || !in.get(w.position) || !in.get(w.rotation)) return bad("the saved bodies do not match the body table");
        if (w.active > 1) return bad("a saved body's active flag that is no bool");
        if (!moving && w.active != 0) return bad("a static body saved as active");
        values.check(within(w.position, 3, kLengthDouble), "a body position that is not finite or beyond 1e9");
        values.check(unit(w.rotation), "a body rotation that is no unit quaternion");
        if (moving) {
            float force[6] = {}, sleep[13] = {};  // force and torque; the sleep test's three spheres (centre, radius) and its timer
            double sleep_offset[3] = {};
            if (!in.get(w.linear) || !in.get(w.angular) || !in.get(force) || !in.get(sleep_offset) || !in.get(sleep) || !in.get(w.allow_sleeping)) return bad("the saved bodies do not match the body table");
            if (w.allow_sleeping > 1) return bad("a moving body's sleep flag that is no bool");
            if (w.active == 0 && !(JPH::Vec3(w.linear[0], w.linear[1], w.linear[2]).IsNearZero() && JPH::Vec3(w.angular[0], w.angular[1], w.angular[2]).IsNearZero()))
                return bad("a sleeping body saved with a velocity");
            values.check(within(w.linear, 3, kLength) && within(w.angular, 3, kLength), "a body velocity that is not finite or beyond 1e9");
            values.check(within(force, 6, kImpulse), "a body force or torque that is not finite or beyond 1e12");
            bool spheres = within(sleep_offset, 3, kLengthDouble) && within(sleep[12], kLength) && sleep[12] >= 0.0f;
            for (std::size_t s = 0; s < 3; ++s) spheres = spheres && within(sleep + 4 * s, 3, kLength) && within(sleep[4 * s + 3], kLength) && sleep[4 * s + 3] >= 0.0f;
            values.check(spheres, "a body sleep test that is not finite, negative or beyond 1e9");
        }
        if (out != nullptr) out->bodies.push_back(w);
    }
    return in.done() || bad("the saved bodies do not match the body table");
}

// A key of Jolt's contact cache: a manifold's two bodies and sub-shapes, compared and hashed by Jolt as its memory.
struct ContactKey {
    std::uint32_t body1 = 0, sub1 = 0, body2 = 0, sub2 = 0;
    // Jolt's SubShapeIDPair::operator<
    [[nodiscard]] bool operator<(const ContactKey& o) const noexcept {
        if (body1 != o.body1) return body1 < o.body1;
        if (sub1 != o.sub1) return sub1 < o.sub1;
        if (body2 != o.body2) return body2 < o.body2;
        return sub2 < o.sub2;
    }
    [[nodiscard]] bool operator==(const ContactKey& o) const noexcept = default;
};
static_assert(sizeof(ContactKey) == sizeof(JPH::SubShapeIDPair) && sizeof(JPH::BodyPair) == 8);

// Jolt's saved layout as its writer keeps it, which a capture checks; a restore adds what the engine's worlds hold: the cache's capacity, motors Off.
enum class Rules : std::uint8_t { Layout, Restore };
constexpr const char* kContactsFull = "more saved manifolds and CCD contacts than Jolt's cache holds";
// The saved contact cache by the rules of Jolt's own writer: pairs and their manifolds in key order, 1 to 4 points, CCD keys in order and
// none a manifold's, within the cache's capacity; floats to the value tier; `visit` sees every manifold and CCD key.
template <typename Visit>
bool walk_contacts(std::span<const std::uint8_t> blob, std::size_t base, Rules rules, Values& values, WalkedSection* out, std::string& why, Visit&& visit) {
    In in(blob);
    std::uint8_t state = 0;
    std::uint32_t pairs = 0, keys = 0;
    std::uint64_t last_pair = 0, contacts = 0;
    bool finite = true, normals = true, local = true, impulses = true;
    const auto bad = [&why](const char* what) { why = what; return false; };
    if (!in.get(state) || state != static_cast<std::uint8_t>(JPH::EStateRecorderState::Contacts) || !in.count(pairs, kPairBytes + 4)) return bad("the saved contacts are inconsistent");
    if (rules == Rules::Restore && pairs > kMaxBodyPairs) return bad("more saved contact pairs than Jolt's cache holds");
    for (std::uint32_t i = 0; i < pairs; ++i) {
        std::uint32_t body[2] = {}, manifolds = 0;
        float delta[6] = {};
        if (out != nullptr) out->pairs.push_back(base + in.at());
        if (!in.get(body) || !in.get(delta) || !in.count(manifolds, kManifoldBytes)) return bad("the saved contacts are inconsistent");
        if (!valid_body_id_bits(body[0]) || !valid_body_id_bits(body[1])) return bad("the saved contacts are inconsistent");
        contacts += manifolds;
        if (rules == Rules::Restore && contacts > kMaxContacts) return bad(kContactsFull);
        std::uint64_t pair = 0;
        std::memcpy(&pair, body, sizeof pair);
        if (body[0] == body[1]) return bad("a saved contact pair of one body with itself");
        if (i > 0 && !(last_pair < pair)) return bad("the saved contact pairs out of Jolt's order or named twice");
        last_pair = pair;
        finite = finite && within(delta, 3, kLength);
        finite = finite && within(delta + 3, 3, kOne);
        ContactKey previous;
        for (std::uint32_t m = 0; m < manifolds; ++m) {
            WalkedManifold wm;
            wm.at = base + in.at();
            wm.pair = i;
            ContactKey key;
            float f[6] = {};  // normal, two friction impulses, the angular friction impulse
            if (!in.get(key) || !in.get(wm.points) || !in.get(f)) return bad("the saved contacts are inconsistent");
            if (key.body1 != body[0] || key.body2 != body[1]) return bad("a saved manifold of other bodies than its pair");
            if (m > 0 && !(previous < key)) return bad("the saved manifolds of a pair out of Jolt's order or named twice");
            if (wm.points < 1 || wm.points > 4) return bad("a saved manifold of no or more than four points");
            previous = key;
            normals = normals && within(f, 3, kLength) && JPH::Vec3(f[0], f[1], f[2]).IsNormalized(1.0e-4f);
            impulses = impulses && within(f + 3, 3, kImpulse);
            for (std::uint16_t c = 0; c < wm.points; ++c) {
                float point[7] = {};  // position on body 1, on body 2, the impulse
                if (!in.get(point)) return bad("the saved contacts are inconsistent");
                local = local && within(point, 6, kLocal);
                impulses = impulses && within(point[6], kImpulse);
            }
            if (!visit(key)) return bad("a contact naming a sub-shape its body does not have");
            if (out != nullptr) out->manifolds.push_back(wm);
        }
    }
    if (out != nullptr) out->ccd_at = base + in.at();
    if (!in.count(keys, sizeof(ContactKey))) return bad("the saved contacts are inconsistent");
    if (rules == Rules::Restore && contacts + keys > kMaxContacts) return bad(kContactsFull);
    const std::size_t ccd_at = in.at();
    ContactKey previous;
    for (std::uint32_t k = 0; k < keys; ++k) {
        ContactKey key;
        if (!in.get(key) || !valid_body_id_bits(key.body1) || !valid_body_id_bits(key.body2)) return bad("the saved contacts are inconsistent");
        if (k > 0 && !(previous < key)) return bad("the saved CCD contacts out of Jolt's order or named twice");
        previous = key;
        if (!visit(key)) return bad("a contact naming a sub-shape its body does not have");
    }
    if (!in.done()) return bad("the saved contacts are inconsistent");
    if (keys > 0) {
        std::vector<ContactKey> manifold_keys;
        In again(blob);
        (void)again.skip(1 + 4);
        for (std::uint32_t i = 0; i < pairs; ++i) {
            std::uint32_t manifolds = 0;
            (void)again.skip(kPairBytes);
            (void)again.get(manifolds);
            for (std::uint32_t m = 0; m < manifolds; ++m) {
                ContactKey key;
                std::uint16_t points = 0;
                (void)again.get(key);
                (void)again.get(points);
                (void)again.skip(kManifoldBytes - kManifoldNormalAt + static_cast<std::size_t>(points) * kPointBytes);
                manifold_keys.push_back(key);
            }
        }
        std::sort(manifold_keys.begin(), manifold_keys.end());
        std::size_t m = 0;
        for (std::uint32_t k = 0; k < keys; ++k) {
            ContactKey key;
            std::memcpy(&key, blob.data() + ccd_at + k * sizeof(ContactKey), sizeof key);
            while (m < manifold_keys.size() && manifold_keys[m] < key) ++m;
            if (m < manifold_keys.size() && manifold_keys[m] == key) return bad("a saved CCD contact that is a manifold of its pair too");
        }
    }
    values.check(finite, "a cached contact pair whose deltas are not finite, beyond 1e9 or no rotation");
    values.check(normals, "a cached contact normal that is no unit vector");
    values.check(local, "a cached contact point that is not finite or beyond 1e5 from its body");
    values.check(impulses, "a cached contact impulse that is not finite or beyond 1e12");
    return true;
}

// The saved constraints: the record of index i is joints[i]'s, of its kind's length, each index once; the enabled flag a bool and every
// motor Off as the engine makes them, decoded to the end first; the impulses and targets go to the value tier.
bool walk_constraints(std::span<const std::uint8_t> blob, std::size_t base, Rules rules, std::span<const JointRec> joints, std::vector<std::uint64_t>& scratch, Values& values, WalkedSection* out, std::string& why) {
    In in(blob);
    std::uint8_t state = 0;
    std::uint32_t n = 0;
    const auto bad = [&why](const char* what) { why = what; return false; };
    if (!in.get(state) || state != static_cast<std::uint8_t>(JPH::EStateRecorderState::Constraints) || !in.get(n) || n != joints.size()) return bad("the saved constraints do not match the joint table");
    marks(scratch, n);
    if (out != nullptr) out->constraints.reserve(n);
    bool impulses = true, targets = true, rotation = true, direction = true, motors_off = true;
    for (std::uint32_t i = 0; i < n; ++i) {
        WalkedConstraint w;
        w.at = base + in.at();
        if (!in.get(w.index)) return bad("the saved constraints do not match the joint table");
        if (w.index >= n) return bad("a saved constraint index beyond the joint table");
        if (mark(scratch, w.index)) return bad("a saved constraint index named twice");
        w.kind = joints[w.index].kind;
        const ConstraintLayout& layout = kConstraintLayouts[w.kind];
        std::span<const std::uint8_t> record;
        if (!in.take(record, layout.bytes)) return bad("the saved constraints do not match the joint table");
        w.enabled = record[kConstraintEnabledAt];
        if (w.enabled > 1) return bad("a saved constraint's enabled flag that is no bool");
        for (std::uint8_t m = 0; m < layout.motors; ++m) {
            std::memcpy(&w.motor[m], record.data() + layout.motor_at[m], sizeof(std::int32_t));
            motors_off = motors_off && w.motor[m] == static_cast<std::int32_t>(JPH::EMotorState::Off);
        }
        const std::size_t impulses_end = layout.motors > 0 ? layout.motor_at[0] : layout.direction_at != 0 ? layout.direction_at : layout.bytes;
        for (std::size_t at = kConstraintEnabledAt + sizeof(bool); at < impulses_end; at += sizeof(float)) {
            float v = 0;
            std::memcpy(&v, record.data() + at, sizeof v);
            impulses = impulses && within(v, kImpulse);
        }
        std::memcpy(w.targets, record.data() + layout.targets_at, layout.targets * sizeof(float));
        targets = targets && within(w.targets, layout.targets, kLength);
        if (layout.orientation) {
            std::memcpy(w.target_rotation, record.data() + layout.bytes - sizeof(JPH::Quat), sizeof w.target_rotation);
            rotation = rotation && unit(w.target_rotation);
        }
        if (layout.direction_at != 0) {
            float d[3] = {};
            std::memcpy(d, record.data() + layout.direction_at, sizeof d);
            direction = direction && within(d, 3, kLength) && JPH::Vec3(d[0], d[1], d[2]).IsNormalized(1.0e-4f);
        }
        if (out != nullptr) out->constraints.push_back(w);
    }
    if (!in.done()) return bad("the saved constraints do not match the joint table");
    if (rules == Rules::Restore && !motors_off) return bad("a saved constraint's motor that is not Off");
    values.check(impulses, "a constraint impulse that is not finite or beyond 1e12");
    values.check(targets, "a constraint motor target that is not finite or beyond 1e9");
    values.check(rotation, "a constraint target rotation that is no unit quaternion");
    values.check(direction, "a constraint direction that is no unit vector");
    return true;
}

SectionVerdict parse(std::span<const std::uint8_t> s, Parsed& p, std::string& why, WalkedSection* out) {
    JAGE_PROFILE_ZONE("physics.snapshot.parse", "physics");
    In in(s);
    Values values;
    const auto bad = [&why](const char* what) { why = what; return SectionVerdict::Malformed; };
    why = "truncated or inconsistent";
    if (!in.get(p.state) || p.state > (kLive | kGeometry) || !in.get(p.jolt)) return SectionVerdict::Malformed;
    std::uint32_t n = 0;
    if ((p.state & kGeometry) != 0) {
        if (out != nullptr) out->geometry_at = in.at();
        if (!in.count(n, 1)) return SectionVerdict::Malformed;
        // a geometry is no smaller than its kind and an empty collider's counts, so the list grows with what is read
        for (std::uint32_t i = 0; i < n; ++i) if (!read_geometry(in, p.geometry.emplace_back(), values)) return bad("a shape's arrays that are truncated or inconsistent");
        if (out != nullptr) out->shape_data_at = in.at();
        if (!in.count(n, kShapeDataBytes)) return SectionVerdict::Malformed;
        p.data.resize(n);
        for (auto& [e, g] : p.data) {
            if (!in.get(e) || !in.get(g)) return SectionVerdict::Malformed;
            if (g == 0 || g > p.geometry.size() || p.geometry[g - 1].data == nullptr) return bad("shape data naming arrays the snapshot does not hold");
        }
        if (std::adjacent_find(p.data.begin(), p.data.end(), [](const auto& a, const auto& b) { return a.first >= b.first; }) != p.data.end()) return bad("the shape data out of order or named twice");
    }
    if ((p.state & kLive) == 0) return in.done() ? SectionVerdict::Sound : bad("bytes after an empty physics state");
    if (!in.get(p.steps) || !in.get(p.history_capacity)) return SectionVerdict::Malformed;
    if (out != nullptr) out->next_slot_at = in.at();
    if (!in.get(p.next_slot) || !in.get(p.block_base) || !in.get(p.block_stride) || !in.get(p.block_chunks)) return SectionVerdict::Malformed;
    if (p.next_slot > kMaxBodies) return SectionVerdict::Malformed;
    const std::uint64_t block_end = std::uint64_t{p.block_base} + std::uint64_t{p.block_stride} * p.block_chunks;
    if (block_end > kMaxBodies) return bad("a static block reservation beyond the body table");
    if (block_end > p.block_base && p.next_slot < block_end) return bad("the next body id slot inside the static block reservation");
    if (out != nullptr) out->slots_at = in.at();
    if (!in.count(n, kSlotBytes)) return SectionVerdict::Malformed;
    p.slots.resize(n);
    for (auto& [e, index] : p.slots) if (!in.get(e) || !in.get(index) || index >= p.next_slot) return SectionVerdict::Malformed;
    if (!std::is_sorted(p.slots.begin(), p.slots.end()) || std::adjacent_find(p.slots.begin(), p.slots.end(), [](const auto& a, const auto& b) { return a.first == b.first; }) != p.slots.end()) return SectionVerdict::Malformed;
    if (out != nullptr) out->free_slots_at = in.at();
    if (!in.array(p.free_slots) || !in.array(p.sequence) || p.sequence.size() > kMaxBodies) return SectionVerdict::Malformed;
    marks(p.scratch, p.next_slot);
    for (const auto& [e, index] : p.slots) if (mark(p.scratch, index)) return bad("a body id slot named twice");
    for (const std::uint32_t f : p.free_slots) {
        if (f >= p.next_slot) return SectionVerdict::Malformed;
        if (mark(p.scratch, f)) return bad("a free body id slot that is named twice or in use");
    }
    if (block_end > p.block_base) {
        const auto inside = [&p, block_end](std::uint32_t index) { return index >= p.block_base && index < block_end; };
        for (const auto& [e, index] : p.slots) if (inside(index)) return bad("a body id slot inside the static block reservation");
        for (const std::uint32_t f : p.free_slots) if (inside(f)) return bad("a free body id slot inside the static block reservation");
    }
    if (out != nullptr) out->table_bodies_at = in.at();
    if (!in.count(n, kTableBodyBytes)) return SectionVerdict::Malformed;
    p.bodies.resize(n);
    for (BodyRec& b : p.bodies) {
        if (!in.get(b.entity) || !in.get(b.shape_hash) || !in.get(b.id) || !in.get(b.motion) || b.motion > 2 || !in.get(b.marks) || (b.marks & ~(kStale | kPut)) != 0) return SectionVerdict::Malformed;
        if (!in.get(b.seen_position) || !in.get(b.written_linear) || !in.get(b.written_angular) || !in.get(b.world_position) || !in.get(b.seen_rotation) || !in.get(b.world_rotation)) return SectionVerdict::Malformed;
        if ((b.marks & kPut) != 0 && (!in.get(b.put_position) || !in.get(b.put_rotation))) return SectionVerdict::Malformed;
        if (!valid_body_id_bits(b.id)) return SectionVerdict::Malformed;
        const auto slot = std::lower_bound(p.slots.begin(), p.slots.end(), std::pair<std::uint64_t, std::uint32_t>{b.entity, 0});
        const JPH::BodyID id(b.id);
        if (slot == p.slots.end() || slot->first != b.entity || slot->second != id.GetIndex() || id.GetIndex() >= p.sequence.size() || p.sequence[id.GetIndex()] != id.GetSequenceNumber()) return SectionVerdict::Malformed;
        values.check(within(b.seen_position, kLength) && within(b.written_linear, kLength) && within(b.written_angular, kLength) && within(b.world_position, kLengthDouble) && within(b.seen_rotation, kLength) && within(b.put_position, kLengthDouble),
                     "a body's compared pose or velocity that is not finite or beyond 1e9");
        values.check(unit(b.world_rotation) && unit(b.put_rotation), "a body's compared rotation that is no unit quaternion");
    }
    if (std::adjacent_find(p.bodies.begin(), p.bodies.end(), [](const BodyRec& a, const BodyRec& b) { return a.entity >= b.entity; }) != p.bodies.end()) return SectionVerdict::Malformed;
    if (out != nullptr) out->joints_at = in.at();
    if (!in.count(n, kJointRecordBytes)) return SectionVerdict::Malformed;
    p.joints.resize(n);
    for (JointRec& j : p.joints) {
        if (!in.get(j.entity) || !in.get(j.hash) || !in.get(j.kind)) return SectionVerdict::Malformed;
        if (j.kind > static_cast<std::uint8_t>(JointKind::Distance)) return bad("a joint of no known kind");
    }
    p.scratch.resize(p.joints.size());
    std::transform(p.joints.begin(), p.joints.end(), p.scratch.begin(), [](const JointRec& j) { return j.entity; });
    std::sort(p.scratch.begin(), p.scratch.end());
    if (std::adjacent_find(p.scratch.begin(), p.scratch.end()) != p.scratch.end()) return bad("a joint named twice");
    if (out != nullptr) out->resident_at = in.at();
    if (!in.array(p.resident)) return SectionVerdict::Malformed;
    if (std::adjacent_find(p.resident.begin(), p.resident.end(), [](std::uint32_t a, std::uint32_t b) { return a >= b; }) != p.resident.end()) return bad("the resident blocks out of order");
    if (!in.count(n, 34)) return SectionVerdict::Malformed;
    p.sub_pairs.resize(n);
    for (auto& [k, sp] : p.sub_pairs) {
        std::uint8_t trigger = 0;
        if (!in.get(k.first) || !in.get(k.second) || !in.get(sp.collider_a) || !in.get(sp.collider_b) || !in.get(trigger) || !in.get(sp.dormant) || trigger > 1) return SectionVerdict::Malformed;
        sp.trigger = trigger != 0;
    }
    if (out != nullptr) out->pair_counts_at = in.at();
    if (!in.count(n, kPairCountBytes)) return SectionVerdict::Malformed;
    p.pairs.resize(n);
    for (auto& [k, pc] : p.pairs) {
        std::uint8_t trigger = 0;
        if (!in.get(k.first) || !in.get(k.second) || !in.get(pc.count) || !in.get(trigger) || !in.get(pc.trigger_entity) || trigger > 1) return SectionVerdict::Malformed;
        if (pc.count == 0) return bad("a touching pair of colliders counted with no contact");
        pc.trigger = trigger != 0;
    }
    if (out != nullptr) out->events_at = in.at();
    if (!in.count(n, 1 + 16 + sizeof(Vec3d) + sizeof(Vec3) + 4)) return SectionVerdict::Malformed;
    p.events.resize(n);
    for (ContactEventWorld& e : p.events) {
        std::uint8_t kind = 0;
        std::uint64_t a = 0, b = 0;
        if (!in.get(kind) || kind > static_cast<std::uint8_t>(ContactEvent::Kind::JointBreak) || !in.get(a) || !in.get(b) || !in.get(e.point) || !in.get(e.normal) || !in.get(e.speed)) return SectionVerdict::Malformed;
        e.kind = static_cast<ContactEvent::Kind>(kind);
        e.a = ecs::Entity::from_id(a);
        e.b = ecs::Entity::from_id(b);
        values.check(within(e.point, kLengthDouble) && within(e.normal, kLength) && within(e.speed, kLength), "a contact event that is not finite or beyond 1e9");
    }
    if (out != nullptr) out->forces_at = in.at();
    if (!in.count(n, 10 + sizeof(Vec3) + sizeof(Vec3d))) return SectionVerdict::Malformed;
    p.forces.resize(n);
    for (QueuedForce& f : p.forces) {
        std::uint8_t mode = 0;
        if (!in.get(f.entity) || !in.get(f.kind) || f.kind > 2 || !in.get(mode) || mode > 3 || !in.get(f.value) || !in.get(f.point)) return SectionVerdict::Malformed;
        f.mode = static_cast<ForceMode>(mode);
        values.check(within(f.value, kImpulse) && within(f.point, kLengthDouble), "a queued force that is not finite or beyond its limit");
    }
    if (!in.count(n, 24)) return SectionVerdict::Malformed;
    p.failures.resize(n);
    for (auto& [e, f] : p.failures) {
        std::span<const std::uint8_t> text;
        if (!in.get(e) || !in.get(f.hash) || !in.get(f.waits) || !in.blob(text)) return SectionVerdict::Malformed;
        f.error.assign(reinterpret_cast<const char*>(text.data()), text.size());
    }
    if (!in.array(p.full) || !in.array(p.refused) || !in.array(p.clamped)) return SectionVerdict::Malformed;
    if (out != nullptr) out->history_at = in.at();
    if (!in.count(n, 12)) return SectionVerdict::Malformed;
    p.history.resize(n);
    for (auto& [key, bodies] : p.history) {
        std::uint32_t m = 0;
        if (!in.get(key) || !in.count(m, kHistoryRecordBytes)) return SectionVerdict::Malformed;
        bodies.resize(m);
        for (HistoryRec& h : bodies) {
            if (!in.get(h.entity) || !in.get(h.position) || !in.get(h.rotation) || !in.get(h.layer) || !in.get(h.motion) || !in.get(h.trigger) || h.motion > 2 || h.trigger > 1) return SectionVerdict::Malformed;
            const auto b = std::lower_bound(p.bodies.begin(), p.bodies.end(), h.entity, [](const BodyRec& r, std::uint64_t e) { return r.entity < e; });
            if (b == p.bodies.end() || b->entity != h.entity) return SectionVerdict::Malformed;
            if ((h.layer & ~kObjectLayerBits) != 0 || ((h.layer & kOneWay) != 0 && !planar(h.layer))) return bad("a history pose with an object layer the engine never writes");
            values.check(within(h.position, kLengthDouble) && unit(h.rotation), "a history pose that is not finite, beyond 1e9 or no unit rotation");
        }
        if (std::adjacent_find(bodies.begin(), bodies.end(), [](const HistoryRec& a, const HistoryRec& b) { return a.entity >= b.entity; }) != bodies.end()) return bad("the poses of a history record out of order or named twice");
    }
    if (std::adjacent_find(p.history.begin(), p.history.end(), [](const auto& a, const auto& b) { return a.first >= b.first; }) != p.history.end()) return bad("the pose history out of order");
    if (out != nullptr) out->recipes_at = in.at();
    if (!in.count(n, kRecipeInputBytes)) return SectionVerdict::Malformed;
    std::vector<std::uint64_t> identities(n);
    p.recipes.reserve(n);
    for (std::uint32_t i = 0; i < n; ++i) {
        ShapeRecipe r;
        if (!read_recipe(in, p.geometry, r, values, why)) return SectionVerdict::Malformed;
        identities[i] = identity(r);
        p.recipes.push_back(std::make_shared<const ShapeRecipe>(std::move(r)));
    }
    if (out != nullptr) out->leaving_at = in.at();
    if (!in.count(n, kLeavingBytes)) return SectionVerdict::Malformed;
    p.leaving.resize(n);
    for (auto& [body, recipe] : p.leaving) {
        if (!in.get(body) || !in.get(recipe) || body >= p.bodies.size() || recipe >= p.recipes.size()) return SectionVerdict::Malformed;
        if (identities[recipe] != p.bodies[body].shape_hash || static_cast<std::uint8_t>(p.recipes[recipe]->motion) != p.bodies[body].motion) return bad("a body's shape inputs that are not its shape's");
    }
    if (std::adjacent_find(p.leaving.begin(), p.leaving.end(), [](const auto& a, const auto& b) { return a.first >= b.first; }) != p.leaving.end()) return bad("the bodies' shape inputs out of order or named twice");
    if (out != nullptr) out->carried_joints_at = in.at();
    if (!in.count(n, kCarriedJointBytes)) return SectionVerdict::Malformed;
    p.carried.resize(n);
    for (CarriedJoint& c : p.carried) {
        if (!read_joint(in, c, values) || c.joint >= p.joints.size()) return SectionVerdict::Malformed;
        if (static_cast<std::uint8_t>(c.component.kind) != p.joints[c.joint].kind) return bad("a joint's component of another kind than the joint");
    }
    if (std::adjacent_find(p.carried.begin(), p.carried.end(), [](const CarriedJoint& a, const CarriedJoint& b) { return a.joint >= b.joint; }) != p.carried.end()) return bad("the joints' components out of order or named twice");
    if (out != nullptr) out->rebuilt_at = in.at();
    if (!in.array(p.rebuilt)) return SectionVerdict::Malformed;
    if (std::adjacent_find(p.rebuilt.begin(), p.rebuilt.end(), [](std::uint32_t a, std::uint32_t b) { return a >= b; }) != p.rebuilt.end()) return bad("the reshaped bodies out of order or named twice");
    marks(p.scratch, p.next_slot);
    for (const BodyRec& b : p.bodies) (void)mark(p.scratch, JPH::BodyID(b.id).GetIndex());
    for (const std::uint32_t index : p.rebuilt) if (index >= p.next_slot || !mark(p.scratch, index)) return bad("a reshaped body that is not in the body table");
    if (out != nullptr) out->retired_at = in.at();
    if (!in.count(n, kRetiredPoseBytes)) return SectionVerdict::Malformed;
    p.retired.resize(n);
    for (std::size_t i = 0; i < p.retired.size(); ++i) {
        RetiredPose& r = p.retired[i];
        if (!in.get(r.record) || !in.get(r.entity) || !in.get(r.position) || !in.get(r.rotation) || !in.get(r.recipe) || r.record >= p.history.size() || r.recipe >= p.recipes.size()) return SectionVerdict::Malformed;
        if (p.recipes[r.recipe]->motion == MotionType::Static) return bad("a history pose of a static body");
        if (i > 0 && std::pair{r.record, r.entity} <= std::pair{p.retired[i - 1].record, p.retired[i - 1].entity}) return bad("the history poses of former shapes out of order or named twice");
        const std::vector<HistoryRec>& kept = p.history[r.record].second;
        const auto same = std::lower_bound(kept.begin(), kept.end(), r.entity, [](const HistoryRec& h, std::uint64_t e) { return h.entity < e; });
        if (same != kept.end() && same->entity == r.entity) return bad("a body with two poses in one record of the history");
        values.check(within(r.position, kLengthDouble) && unit(r.rotation), "a history pose that is not finite, beyond 1e9 or no unit rotation");
    }
    if (!in.blob(p.jolt_bodies) || !in.blob(p.jolt_contacts) || !in.blob(p.jolt_constraints) || !in.done()) return SectionVerdict::Malformed;
    if (p.jolt != kJoltVersion) return SectionVerdict::Sound;  // another Jolt: restored cold, its state is not read
    const auto offset = [&s](std::span<const std::uint8_t> part) { return static_cast<std::size_t>(part.data() - s.data()); };
    if (out != nullptr) {
        out->bodies_at = offset(p.jolt_bodies);
        out->contacts_at = offset(p.jolt_contacts);
        out->constraints_at = offset(p.jolt_constraints);
    }
    if (!walk_bodies(p.jolt_bodies, offset(p.jolt_bodies), p.bodies, values, out, why) ||
        !walk_contacts(p.jolt_contacts, offset(p.jolt_contacts), Rules::Restore, values, out, why, [](const ContactKey&) { return true; }) ||
        !walk_constraints(p.jolt_constraints, offset(p.jolt_constraints), Rules::Restore, p.joints, p.scratch, values, out, why))
        return SectionVerdict::Malformed;
    if (values.why == nullptr) return SectionVerdict::Sound;
    why = values.why;
    return SectionVerdict::ColdValues;
}

bool has_colliders(ecs::World& world) {
    ecs::Query q(world, ecs::QueryDesc{{ecs::type_id<Collider>()}, {}, {}, {}, false});
    for (ecs::ChunkView& v : q.chunks()) if (v.count != 0) return true;
    return false;
}

const BodyRec* captured_body(const Parsed& p, std::uint64_t entity) {
    const auto b = std::lower_bound(p.bodies.begin(), p.bodies.end(), entity, [](const BodyRec& r, std::uint64_t e) { return r.entity < e; });
    return b != p.bodies.end() && b->entity == entity ? &*b : nullptr;
}

// Drops the entity bodies and joints the capture does not name as they are (all without one) and what the steps derived from them;
// the host's shape data and static blocks stay.
void drop_entity_state(Table& t, const Parsed* keep) {
    const Changing changing(t);
    if (t.system) {
        std::vector<JointRec> joints = keep != nullptr ? keep->joints : std::vector<JointRec>{};
        std::sort(joints.begin(), joints.end(), [](const JointRec& a, const JointRec& b) { return a.entity < b.entity; });
        std::vector<std::uint64_t> gone;
        for (const auto& [e, j] : t.joints) {
            const auto it = std::lower_bound(joints.begin(), joints.end(), e, [](const JointRec& r, std::uint64_t x) { return r.entity < x; });
            if (it == joints.end() || it->entity != e || it->hash != j.hash) gone.push_back(e);
        }
        for (const std::uint64_t e : gone) drop_joint(t, e);
        std::vector<JPH::BodyID> ids;
        for (auto it = t.bodies.begin(); it != t.bodies.end();) {
            const BodyRec* r = keep != nullptr ? captured_body(*keep, it->first) : nullptr;
            if (r != nullptr && r->id == it->second.id.GetIndexAndSequenceNumber() && r->shape_hash == it->second.shape_hash && r->motion == static_cast<std::uint8_t>(it->second.motion)) { ++it; continue; }
            drop_joints_of(t, it->first);
            ids.push_back(it->second.id);
            if (it->second.motion == MotionType::Static) { weld_dirty(t, it->second.id); ground_changed(t, it->second.id); }
            t.by_index.erase(it->second.id.GetIndex());
            it = t.bodies.erase(it);
        }
        if (!ids.empty()) {
            JPH::BodyInterface& bi = t.system->GetBodyInterfaceNoLock();
            bi.RemoveBodies(ids.data(), static_cast<int>(ids.size()));
            bi.DestroyBodies(ids.data(), static_cast<int>(ids.size()));
        }
    }
    t.leaf_of.clear();
    t.sub_pairs.clear();
    t.pairs.clear();
    t.events.clear();
    // the contact log's pair state is presentation: it starts again from the restored contacts, the ring keeps its records
    t.kept.clear();
    t.block_subs.clear();
    t.block_pairs.clear();
    t.history.clear();
    t.retired.clear();
    t.rebuilt_bodies.clear();
    t.shape_failures.clear();
    t.full_reported.clear();
    t.joint_refused.clear();
    t.joint_clamped.clear();
    t.joints_waiting = 0;
    t.joint_pairs_dirty = t.joint_pairs_dirty || !t.joints.empty();
    {
        const std::lock_guard<std::mutex> lock(t.contacts_mutex);
        t.contacts.clear();
        t.kept_updates.clear();
    }
    const std::lock_guard<std::mutex> lock(t.forces_mutex);
    t.forces.clear();
    t.motor_pushes.store(0, std::memory_order_relaxed);
}

void cold(ecs::World& world, const std::string& why) {
    Table* t = find_table(world);
    const bool had = t != nullptr && !t->bodies.empty();
    if (t != nullptr) {
        drop_entity_state(*t, nullptr);
        // every index back to the free list in entity order: the next sync makes the bodies again with new sequence numbers
        for (const auto& [entity, index] : t->slots) t->free_slots.push_back(index);
        t->slots.clear();
    }
    if (had || has_colliders(world))
        core::emit(core::Severity::Warning, "physics", why + ": bodies, joints, contacts and sleep start cold from the components at the next sync");
}

// The world as before its first sync: no entity body or slot, no step, Jolt's contact cache empty and no previous step time.
void pristine(ecs::World& world) {
    Table* t = find_table(world);
    if (t == nullptr) return;
    if (t->block_stride != 0 && t->block_base != 0) { cold(world, "the world's static blocks are reserved behind entity bodies"); return; }
    drop_entity_state(*t, nullptr);
    t->slots.clear();
    t->free_slots.clear();
    t->slot_sequence.clear();
    t->next_slot = t->block_stride * static_cast<std::uint32_t>(t->blocks.size());
    t->steps = 0;
    if (!t->system) return;
    std::vector<std::uint8_t> bytes;
    Recorder out(bytes);
    const NoContacts none;
    t->system->SaveState(out, JPH::EStateRecorderState::Global | JPH::EStateRecorderState::Contacts, &none);
    const float zero = 0;
    std::memcpy(bytes.data() + 1, &zero, sizeof(zero));
    Recorder in(bytes);
    (void)t->system->RestoreState(in);
}

bool capture_physics(const ecs::World& cw, std::vector<std::uint8_t>& out, std::string& error) {
    auto& world = const_cast<ecs::World&>(cw);
    Table* t = find_table(world);
    Out o{out};
    Pool pool;
    std::vector<std::pair<std::uint64_t, std::uint32_t>> data;
    if (t != nullptr) for (const auto& [e, g] : t->data) if (world.alive(ecs::Entity::from_id(e))) data.emplace_back(e, pool.add(g));
    const auto head = [&](std::uint8_t live) {
        o.put(static_cast<std::uint8_t>(live | (pool.empty() ? 0 : kGeometry)));
        o.put(kJoltVersion);
        if (pool.empty()) return;
        pool.write(o);
        o.count(data.size());
        for (const auto& [e, g] : data) { o.put(e); o.put(g); }
    };
    if (t == nullptr || !t->system) {
        if (!pool.empty() || has_colliders(world)) head(0);
        return true;
    }
    if (t->changing.load(std::memory_order_acquire) != 0) { error = "physics: a sync or step of this world is under way"; return false; }
    JAGE_PROFILE_ZONE("physics.snapshot.capture", "physics");
    std::size_t poses = 0;
    for (const HistoryRecord& r : t->history) poses += r.bodies.size();
    out.reserve(out.size() + 256 + t->bodies.size() * 400 + t->sub_pairs.size() * 300 + poses * kHistoryRecordBytes);
    // the bodies the next sync takes out or reshapes carry what they are made of; the others come from their components again
    Recipes recipes;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> leaving;
    {
        const OriginFrame of(world);
        std::map<std::uint64_t, Pending> pending = pending_bodies(world, *t, true);
        std::uint32_t place = 0;
        for (const auto& [e, b] : t->bodies) {
            const auto p = pending.find(e);
            BodyPlan plan;
            if (p == pending.end() || !plan_body(of, world, *t, p->second, false, plan) || plan.hash != b.shape_hash) leaving.emplace_back(place, recipes.add(b.recipe));
            ++place;
        }
    }
    struct Pose { std::uint32_t record, recipe; const HistoryBody* body; };
    std::vector<Pose> retired;
    const auto kept = [t](const HistoryBody& h) { const auto b = t->bodies.find(h.entity); return b != t->bodies.end() && b->second.shape.GetPtr() == h.shape.GetPtr(); };
    for (std::size_t r = 0; r < t->history.size(); ++r)
        for (const HistoryBody& h : t->history[r].bodies) {
            if (kept(h)) continue;
            const auto was = t->retired.find(h.shape.GetPtr());
            if (was == t->retired.end()) { error = "physics: a pose of the history whose shape has no inputs"; return false; }
            retired.push_back({static_cast<std::uint32_t>(r), recipes.add(was->second.recipe), &h});
        }
    std::vector<std::uint8_t> recipe_bytes;
    Out recipe_out{recipe_bytes};
    recipe_out.count(recipes.list.size());
    for (const std::shared_ptr<const ShapeRecipe>& r : recipes.list) write_recipe(recipe_out, *r, pool);
    head(kLive);
    o.put(t->steps);
    o.put(t->history_capacity);
    o.put(t->next_slot);
    o.put(t->block_base);
    o.put(t->block_stride);
    o.put(static_cast<std::uint32_t>(t->blocks.size()));
    o.count(t->slots.size());
    for (const auto& [e, index] : t->slots) { o.put(e); o.put(index); }
    put_list(o, t->free_slots);
    put_list(o, t->slot_sequence);
    o.count(t->bodies.size());
    const JPH::BodyLockInterface& locks = t->system->GetBodyLockInterfaceNoLock();
    for (const auto& [e, b] : t->bodies) {
        const JPH::Body* body = locks.TryGetBody(b.id);
        o.put(e);
        o.put(b.shape_hash);
        o.put(b.id.GetIndexAndSequenceNumber());
        o.put(static_cast<std::uint8_t>(b.motion));
        const bool put = b.put != 0 && b.put >= t->steps;
        o.put(static_cast<std::uint8_t>((body != nullptr && body->IsCollisionCacheInvalid() ? kStale : 0) | (put ? kPut : 0)));
        o.put(b.seen_position); o.put(b.written_linear); o.put(b.written_angular); o.put(b.world_position);
        o.put(b.seen_rotation); o.put(b.world_rotation);
        if (put) { o.put(b.put_position); o.put(b.put_rotation); }
    }
    std::vector<JointRec> joints;
    std::vector<std::pair<std::uint32_t, const JointEntry*>> carried;
    {
        std::unordered_map<const JPH::Constraint*, std::pair<std::uint64_t, const JointEntry*>> joint_of;
        for (const auto& [e, j] : t->joints) joint_of.emplace(j.constraint.GetPtr(), std::pair{e, &j});
        const JPH::Constraints all = t->system->GetConstraints();
        if (all.size() != t->joints.size()) { error = "physics: a constraint that is no joint"; return false; }
        o.count(all.size());
        joints.reserve(all.size());
        for (const JPH::Ref<JPH::Constraint>& c : all) {
            const auto it = joint_of.find(c.GetPtr());
            const std::uint8_t kind = kind_of(*c);
            if (it == joint_of.end() || kind == kNoKind) { error = "physics: a constraint that is no joint"; return false; }
            const auto& [entity, entry] = it->second;
            if (!joint_current(world, *t, entity, *entry)) carried.emplace_back(static_cast<std::uint32_t>(joints.size()), entry);
            joints.push_back(JointRec{entity, entry->hash, kind});
            o.put(entity);
            o.put(entry->hash);
            o.put(kind);
        }
    }
    std::vector<std::uint32_t> resident;
    for (std::size_t c = 0; c < t->blocks.size(); ++c) if (t->blocks[c]) resident.push_back(static_cast<std::uint32_t>(c));
    put_list(o, resident);
    o.count(t->sub_pairs.size());
    for (const auto& [k, sp] : t->sub_pairs) { o.put(k.first); o.put(k.second); o.put(sp.collider_a); o.put(sp.collider_b); o.put(static_cast<std::uint8_t>(sp.trigger)); o.put(sp.dormant); }
    o.count(t->pairs.size());
    for (const auto& [k, pc] : t->pairs) { o.put(k.first); o.put(k.second); o.put(pc.count); o.put(static_cast<std::uint8_t>(pc.trigger)); o.put(pc.trigger_entity); }
    o.count(t->events.size());
    for (const ContactEventWorld& e : t->events) { o.put(static_cast<std::uint8_t>(e.kind)); o.put(e.a.id()); o.put(e.b.id()); o.put(e.point); o.put(e.normal); o.put(e.speed); }
    {
        const std::lock_guard<std::mutex> lock(t->forces_mutex);
        o.count(t->forces.size());
        for (const QueuedForce& f : t->forces) { o.put(f.entity); o.put(f.kind); o.put(static_cast<std::uint8_t>(f.mode)); o.put(f.value); o.put(f.point); }
    }
    o.count(t->shape_failures.size());
    for (const auto& [e, f] : t->shape_failures) {
        o.put(e); o.put(f.hash); o.put(f.waits);
        o.blob(std::vector<std::uint8_t>(f.error.begin(), f.error.end()));
    }
    put_list(o, std::vector<std::uint64_t>(t->full_reported.begin(), t->full_reported.end()));
    put_list(o, std::vector<std::uint64_t>(t->joint_refused.begin(), t->joint_refused.end()));
    put_list(o, std::vector<std::uint64_t>(t->joint_clamped.begin(), t->joint_clamped.end()));
    // the poses of the bodies that still have the shape they had then; the others follow with their recipes: no snapshot carries Jolt's shape bytes
    o.count(t->history.size());
    for (const HistoryRecord& r : t->history) {
        o.put(r.key);
        o.count(static_cast<std::size_t>(std::count_if(r.bodies.begin(), r.bodies.end(), kept)));
        for (const HistoryBody& h : r.bodies) {
            if (!kept(h)) continue;
            o.put(h.entity);
            o.put(from_jolt_r(h.position));
            o.put(from_jolt(h.rotation));
            o.put(static_cast<std::uint32_t>(h.layer));
            o.put(static_cast<std::uint8_t>(h.motion));
            o.put(static_cast<std::uint8_t>(h.trigger));
        }
    }
    out.insert(out.end(), recipe_bytes.begin(), recipe_bytes.end());
    o.count(leaving.size());
    for (const auto& [body, recipe] : leaving) { o.put(body); o.put(recipe); }
    o.count(carried.size());
    for (const auto& [place, entry] : carried) write_joint(o, place, *entry);
    {
        std::vector<std::uint32_t> rebuilt;
        for (const auto& [e, b] : t->bodies) if (t->rebuilt_bodies.contains(b.id.GetIndex())) rebuilt.push_back(b.id.GetIndex());
        std::sort(rebuilt.begin(), rebuilt.end());
        o.array(rebuilt);
    }
    o.count(retired.size());
    for (const Pose& r : retired) { o.put(r.record); o.put(r.body->entity); o.put(from_jolt_r(r.body->position)); o.put(from_jolt(r.body->rotation)); o.put(r.recipe); }
    // Jolt's parts are written in place behind their sizes
    const auto part = [&](JPH::EStateRecorderState state, const JPH::StateRecorderFilter* filter) {
        const std::size_t at = out.size();
        o.put(std::uint32_t{0});
        Recorder r(out);
        t->system->SaveState(r, state, filter);
        const auto n = static_cast<std::uint32_t>(out.size() - at - 4);
        std::memcpy(out.data() + at, &n, 4);
        return std::pair{at + 4, static_cast<std::size_t>(n)};
    };
    const SaveFilter filter;
    const auto [bodies_at, bodies_bytes] = part(kBodiesState, &filter);
    const auto [contacts_at, contacts_bytes] = part(JPH::EStateRecorderState::Contacts, nullptr);
    const auto [constraints_at, constraints_bytes] = part(JPH::EStateRecorderState::Constraints, nullptr);
    // the capture reads Jolt's three parts back by Jolt's layout; a live world's values are what they are, so only the structure counts
    std::vector<BodyRec> bodies;
    bodies.reserve(t->bodies.size());
    for (const auto& [e, b] : t->bodies) bodies.push_back(BodyRec{e, 0, b.id.GetIndexAndSequenceNumber(), static_cast<std::uint8_t>(b.motion), 0, {}, {}, {}, {}, {}, {}});
    std::string why;
    Values values;
    std::vector<std::uint64_t> scratch;
    if (!walk_bodies(std::span<const std::uint8_t>(out.data() + bodies_at, bodies_bytes), 0, bodies, values, nullptr, why) ||
        !walk_contacts(std::span<const std::uint8_t>(out.data() + contacts_at, contacts_bytes), 0, Rules::Layout, values, nullptr, why, [](const ContactKey&) { return true; }) ||
        !walk_constraints(std::span<const std::uint8_t>(out.data() + constraints_at, constraints_bytes), 0, Rules::Layout, joints, scratch, values, nullptr, why)) {
        error = "physics: " + why + " (Jolt's saved layout is not the one this build reads)";
        return false;
    }
    return true;
}

bool check_physics(std::span<const std::uint8_t> section, std::uint32_t version, std::string& error) {
    if (section.empty() || version != kSnapshotSectionVersion) return true;
    Parsed p;
    std::string why;
    if (parse(section, p, why, nullptr) != SectionVerdict::Malformed) return true;
    error = "snapshot: physics section: " + why;
    return false;
}

// The shape data becomes the snapshot's; what the world has already keeps its arrays.
void take_shape_data(Table& t, const Parsed& p) {
    std::map<std::uint64_t, Geometry> data;
    for (const auto& [e, g] : p.data) {
        const auto had = t.data.find(e);
        data.emplace_hint(data.end(), e, had != t.data.end() && had->second.id == p.geometry[g - 1].id ? had->second : p.geometry[g - 1]);
    }
    t.data = std::move(data);
}

// The captured bodies that are not there, with their captured ids, from what the section carries or the components; false with the reason.
bool make_missing(ecs::World& world, Table& t, const Parsed& p, std::string& why) {
    std::map<std::uint64_t, Pending> pending;
    const OriginFrame of(world);
    bool gathered = false;
    std::uint32_t made = 0;
    auto carried = p.leaving.begin();
    for (std::uint32_t i = 0; i < p.bodies.size(); ++i) {
        const BodyRec& b = p.bodies[i];
        while (carried != p.leaving.end() && carried->first < i) ++carried;
        if (t.bodies.contains(b.entity)) continue;
        const ecs::Entity e = ecs::Entity::from_id(b.entity);
        BodyPlan plan;
        std::shared_ptr<const ShapeRecipe> recipe;
        if (carried != p.leaving.end() && carried->first == i) {
            recipe = p.recipes[carried->second];
        } else {
            if (!gathered) { pending = pending_bodies(world, t, true); gathered = true; }
            const auto from = pending.find(b.entity);
            if (from == pending.end() || !plan_body(of, world, t, from->second, true, plan) || plan.hash != b.shape_hash) {
                why = "entity " + std::to_string(e.index) + "'s body does not come back as captured: its shape's source, a bound mesh or a CSG result, is missing or differs";
                return false;
            }
            recipe = std::make_shared<const ShapeRecipe>(std::move(plan.recipe));
        }
        std::string error;
        JPH::RefConst<JPH::Shape> shape = build_shape(*recipe, error, "entity " + std::to_string(e.index));
        const RigidBody* rb = world.alive(e) ? world.get_read<RigidBody>(e) : nullptr;
        BodyEntry* entry = shape != nullptr ? make_body(of, t, b.entity, JPH::BodyID(b.id), rb != nullptr ? *rb : RigidBody{recipe->motion}, to_jolt_r(b.world_position), to_jolt(b.world_rotation), recipe, b.shape_hash, shape) : nullptr;
        if (entry == nullptr) { why = "entity " + std::to_string(e.index) + "'s body does not come back as captured: " + (error.empty() ? "Jolt has no room for it" : error); return false; }
        entry->parented = plan.parented;
        ++t.shape_builds;
        ++made;
    }
    if (made > kOptimizeFrom) t.system->OptimizeBroadPhase();
    return true;
}

void restore_physics(ecs::World& world, std::span<const std::uint8_t> section, std::uint32_t version) {
    JAGE_PROFILE_ZONE("physics.snapshot.restore", "physics");
    if (section.empty()) {
        if (has_colliders(world)) { cold(world, "the snapshot holds no physics section"); return; }
        if (Table* t = find_table(world)) t->data.clear();
        pristine(world);
        return;
    }
    if (version != kSnapshotSectionVersion) { cold(world, "the snapshot's physics section is of version " + std::to_string(version) + ", this build reads " + std::to_string(kSnapshotSectionVersion)); return; }
    Parsed p;
    std::string why;
    const SectionVerdict verdict = parse(section, p, why, nullptr);
    if (verdict == SectionVerdict::Malformed) { cold(world, "the snapshot's physics section is malformed (" + why + ")"); return; }
    if (verdict == SectionVerdict::ColdValues) { cold(world, "the snapshot's physics section holds " + why); return; }
    if (Table* t = p.data.empty() ? find_table(world) : &table(world)) take_shape_data(*t, p);
    if ((p.state & kLive) == 0) { pristine(world); return; }
    if (p.jolt != kJoltVersion) { cold(world, "the snapshot's physics state is of Jolt " + std::to_string(p.jolt) + ", this build runs " + std::to_string(kJoltVersion)); return; }
    Table& t = table(world);
    if (t.block_stride != 0 && (t.block_base != p.block_base || t.block_stride != p.block_stride || t.blocks.size() != p.block_chunks)) {
        cold(world, "the world's static blocks are reserved at other body ids than the snapshot's");
        return;
    }
    const Changing changing(t);
    ensure_system(t);
    drop_entity_state(t, &p);
    follow_origin(world, t);
    read_settings(world, t);
    t.slots.clear();
    for (const auto& [e, index] : p.slots) t.slots.emplace_hint(t.slots.end(), e, index);
    t.free_slots = p.free_slots;
    t.next_slot = p.next_slot;
    t.slot_sequence = p.sequence;
    for (const auto& [e, f] : p.failures) t.shape_failures.emplace(e, f);
    t.full_reported.insert(p.full.begin(), p.full.end());
    t.joint_refused.insert(p.refused.begin(), p.refused.end());
    t.joint_clamped.insert(p.clamped.begin(), p.clamped.end());
    // the bodies and joints the last sync left, not what the next one makes of the components
    if (!make_missing(world, t, p, why)) { cold(world, why); return; }
    for (const BodyRec& b : p.bodies) {
        BodyEntry& e = t.bodies.find(b.entity)->second;
        e.seen_position = b.seen_position;
        e.seen_rotation = b.seen_rotation;
        e.written_linear = b.written_linear;
        e.written_angular = b.written_angular;
        e.world_position = b.world_position;
        e.world_rotation = b.world_rotation;
        e.put = (b.marks & kPut) != 0 ? std::max<std::uint64_t>(p.steps, 1) : 0;
        e.put_position = b.put_position;
        e.put_rotation = b.put_rotation;
        e.seen_origin_moves = t.origin_moves;
        e.seen = true;
        for (const Leaf& l : e.leaves) t.leaf_of[l.entity] = &l;
    }
    t.rebuilt_bodies.insert(p.rebuilt.begin(), p.rebuilt.end());
    const OriginFrame of(world);
    std::vector<JPH::Constraint*> order;
    order.reserve(p.joints.size());
    auto carried = p.carried.begin();
    for (std::uint32_t i = 0; i < p.joints.size(); ++i) {
        const JointRec& j = p.joints[i];
        Joint component;
        JPH::Vec3 scale_a = JPH::Vec3::sOne(), scale_b = JPH::Vec3::sOne();
        bool sourced = false;
        if (carried != p.carried.end() && carried->joint == i) {
            component = carried->component;
            scale_a = to_jolt(carried->scale_a);
            scale_b = to_jolt(carried->scale_b);
            sourced = true;
            ++carried;
        } else {
            sourced = joint_source(world, j.entity, component, scale_a, scale_b);
        }
        JPH::TwoBodyConstraint* c = sourced ? restore_joint(of, t, j.entity, component, scale_a, scale_b, j.hash) : nullptr;
        if (c == nullptr || kind_of(*c) != j.kind) {
            cold(world, "entity " + std::to_string(ecs::Entity::from_id(j.entity).index) + "'s joint does not come back from its component as captured");
            return;
        }
        order.push_back(c);
    }
    apply_joint_pairs(world, t);
    // Jolt saves its constraints by their places
    if (!order.empty()) {
        t.system->RemoveConstraints(order.data(), static_cast<int>(order.size()));
        t.system->AddConstraints(order.data(), static_cast<int>(order.size()));
    }
    {
        // the sub-shapes a contact names are looked up in the live shapes of its bodies, by Jolt and by the contact listener
        const JPH::BodyLockInterface& locks = t.system->GetBodyLockInterfaceNoLock();
        const auto lives = [&locks](const ContactKey& k) {
            const JPH::Body* a = locks.TryGetBody(JPH::BodyID(k.body1));
            const JPH::Body* b = locks.TryGetBody(JPH::BodyID(k.body2));
            return a == nullptr || b == nullptr || (sub_shape_ok(a->GetShape(), sub_shape(k.sub1)) && sub_shape_ok(b->GetShape(), sub_shape(k.sub2)));
        };
        Values ignored;
        if (!walk_contacts(p.jolt_contacts, 0, Rules::Restore, ignored, nullptr, why, lives)) {
            cold(world, "the snapshot's physics section holds " + why);
            return;
        }
    }
    Recorder bodies(p.jolt_bodies), contacts(p.jolt_contacts), constraints(p.jolt_constraints);
    const RestoreFilter filter(t.system->GetBodyLockInterfaceNoLock());
    // the static bodies the snapshot puts elsewhere change the ground at both places
    struct Placed { JPH::BodyID id; JPH::RVec3 position; JPH::Quat rotation; JPH::AABox bounds; };
    std::vector<Placed> placed;
    for (const auto& [e, b] : t.bodies)
        if (const JPH::Body* body = b.motion == MotionType::Static ? t.system->GetBodyLockInterfaceNoLock().TryGetBody(b.id) : nullptr; body != nullptr)
            placed.push_back({b.id, body->GetPosition(), body->GetRotation(), body->GetWorldSpaceBounds()});
    if (!t.system->RestoreState(bodies) || !bodies.read_all() || !t.system->RestoreState(contacts, &filter) || !contacts.read_all() || !t.system->RestoreState(constraints) || !constraints.read_all()) {
        cold(world, "Jolt refused the snapshot's physics state");
        return;
    }
    for (const Placed& was : placed) {
        const JPH::Body* body = t.system->GetBodyLockInterfaceNoLock().TryGetBody(was.id);
        if (body == nullptr || (body->GetPosition() == was.position && body->GetRotation() == was.rotation)) continue;
        if (!planar(body->GetObjectLayer())) ground_changed(t, was.bounds);
        ground_changed(t, was.id);
        weld_dirty(t, was.id);
    }
    update_welds(t);
    // a contact cache Jolt was to drop is dropped
    JPH::BodyInterface& bi = t.system->GetBodyInterfaceNoLock();
    for (const BodyRec& b : p.bodies) {
        JPH::Body* body = t.system->GetBodyLockInterfaceNoLock().TryGetBody(JPH::BodyID(b.id));
        if (body == nullptr || body->IsCollisionCacheInvalid() == ((b.marks & kStale) != 0)) continue;
        if ((b.marks & kStale) != 0) bi.InvalidateContactCache(body->GetID());
        else body->ValidateContactCacheInternal();
    }
    std::memcpy(&t.joint_seconds, p.jolt_bodies.data() + sizeof(std::uint8_t), sizeof t.joint_seconds);  // Jolt saves the last step's length first
    for (const auto& [k, sp] : p.sub_pairs) t.sub_pairs.emplace_hint(t.sub_pairs.end(), k, sp);
    for (const auto& [k, pc] : p.pairs) t.pairs.emplace_hint(t.pairs.end(), k, pc);
    t.events = p.events;
    {
        const std::lock_guard<std::mutex> lock(t.forces_mutex);
        t.forces = p.forces;
        t.motor_pushes.store(0, std::memory_order_relaxed);
    }
    // the shapes bodies had before they changed or went, each built once
    std::vector<JPH::RefConst<JPH::Shape>> former(p.recipes.size());
    std::vector<Surfaces> surfaces(p.recipes.size());
    for (const RetiredPose& r : p.retired) {
        if (former[r.recipe] != nullptr) continue;
        std::string error;
        former[r.recipe] = build_shape(*p.recipes[r.recipe], error, "entity " + std::to_string(ecs::Entity::from_id(r.entity).index));
        if (former[r.recipe] == nullptr) { cold(world, "a pose of the history does not come back as captured: " + error); return; }
        surfaces[r.recipe] = surfaces_of(*p.recipes[r.recipe]);
        ++t.shape_builds;
        t.retired.emplace(former[r.recipe].GetPtr(), RetiredShape{former[r.recipe], p.recipes[r.recipe]});
    }
    auto pose = p.retired.begin();
    for (std::uint32_t i = 0; i < p.history.size(); ++i) {
        const auto& [key, bodies_at] = p.history[i];
        HistoryRecord r;
        r.key = key;
        r.bodies.reserve(bodies_at.size());
        const auto retired_before = [&](std::uint64_t entity) {
            for (; pose != p.retired.end() && pose->record == i && pose->entity < entity; ++pose)
                r.bodies.push_back(HistoryBody{pose->entity, to_jolt_r(pose->position), to_jolt(pose->rotation), former[pose->recipe], body_layer(*p.recipes[pose->recipe]), p.recipes[pose->recipe]->motion, surfaces[pose->recipe].all_triggers});
        };
        for (const HistoryRec& h : bodies_at) {
            retired_before(h.entity);
            r.bodies.push_back(HistoryBody{h.entity, to_jolt_r(h.position), to_jolt(h.rotation), t.bodies.find(h.entity)->second.shape, static_cast<JPH::ObjectLayer>(h.layer), static_cast<MotionType>(h.motion), h.trigger != 0});
        }
        retired_before(UINT64_MAX);
        t.history.push_back(std::move(r));
    }
    t.history_capacity = p.history_capacity;
    t.steps = p.steps;
    std::vector<std::uint32_t> missing, extra;
    for (const std::uint32_t c : p.resident) if (c >= t.blocks.size() || !t.blocks[c]) missing.push_back(c);
    for (std::size_t c = 0; c < t.blocks.size(); ++c)
        if (t.blocks[c] && !std::binary_search(p.resident.begin(), p.resident.end(), static_cast<std::uint32_t>(c))) extra.push_back(static_cast<std::uint32_t>(c));
    if (!missing.empty() || !extra.empty())
        core::emit(core::Severity::Warning, "physics", "the snapshot's static blocks differ from the resident ones (" + std::to_string(missing.size()) + " captured and not resident, first chunk " +
                                                           (missing.empty() ? std::string("none") : std::to_string(missing.front())) + "; " + std::to_string(extra.size()) +
                                                           " resident and not captured): a block's contacts start cold");
}

}  // namespace

const std::uint32_t kBodyIdBroadPhaseBit = JPH::BodyID::cBroadPhaseBit;

SectionVerdict walk_section(std::span<const std::uint8_t> section, WalkedSection* out, std::string& why) {
    Parsed p;
    return parse(section, p, why, out);
}

bool set_joint_motor(ecs::World& world, ecs::Entity joint, JointMotor& m) {
    Table* t = find_table(world);
    if (t == nullptr) return false;
    const auto it = t->joints.find(joint.id());
    if (it == t->joints.end()) return false;
    JPH::TwoBodyConstraint* c = it->second.constraint.GetPtr();
    if (c->GetSubType() == JPH::EConstraintSubType::Hinge) {
        auto* h = static_cast<JPH::HingeConstraint*>(c);
        h->SetMotorState(static_cast<JPH::EMotorState>(m.state));
        h->SetTargetAngularVelocity(m.velocity[0]);
        h->SetTargetAngle(m.angle);
        m.state = static_cast<std::int32_t>(h->GetMotorState());
        m.velocity[0] = h->GetTargetAngularVelocity();
        m.angle = h->GetTargetAngle();
        return true;
    }
    if (c->GetSubType() == JPH::EConstraintSubType::Slider) {
        auto* s = static_cast<JPH::SliderConstraint*>(c);
        s->SetMotorState(static_cast<JPH::EMotorState>(m.state));
        s->SetTargetVelocity(m.velocity[0]);
        s->SetTargetPosition(m.angle);
        m.state = static_cast<std::int32_t>(s->GetMotorState());
        m.velocity[0] = s->GetTargetVelocity();
        m.angle = s->GetTargetPosition();
        return true;
    }
    if (c->GetSubType() == JPH::EConstraintSubType::SwingTwist) {
        auto* s = static_cast<JPH::SwingTwistConstraint*>(c);
        s->SetSwingMotorState(static_cast<JPH::EMotorState>(m.state));
        s->SetTwistMotorState(static_cast<JPH::EMotorState>(m.second_state));
        s->SetTargetAngularVelocityCS(JPH::Vec3(m.velocity[0], m.velocity[1], m.velocity[2]));
        s->SetTargetOrientationCS(JPH::Quat(m.rotation[0], m.rotation[1], m.rotation[2], m.rotation[3]));
        m.state = static_cast<std::int32_t>(s->GetSwingMotorState());
        m.second_state = static_cast<std::int32_t>(s->GetTwistMotorState());
        const JPH::Vec3 v = s->GetTargetAngularVelocityCS();
        const JPH::Quat q = s->GetTargetOrientationCS();
        m.velocity[0] = v.GetX(); m.velocity[1] = v.GetY(); m.velocity[2] = v.GetZ();
        m.rotation[0] = q.GetX(); m.rotation[1] = q.GetY(); m.rotation[2] = q.GetZ(); m.rotation[3] = q.GetW();
        return true;
    }
    return false;
}

bool block_leaf_found(ecs::World& world, std::uint32_t body_id, std::uint32_t sub) {
    Table* t = find_table(world);
    if (t == nullptr || !t->system) return false;
    const JPH::Body* body = t->system->GetBodyLockInterfaceNoLock().TryGetBody(JPH::BodyID(body_id));
    std::uint64_t stable_id = 0;
    std::uint32_t chunk = 0;
    return body != nullptr && block_leaf(*t, body->GetShape(), sub_shape(sub), stable_id, chunk) != nullptr;
}

void register_snapshot() {
    ecs::register_snapshot_section(ecs::SnapshotSectionHooks{kSnapshotSection, kSnapshotSectionVersion, &capture_physics, &check_physics, &restore_physics});
}

}  // namespace jage::physics::detail

namespace jage::physics {

using namespace detail;

void BodyHold::reserve(std::size_t count) {
    bodies.reserve(count);
    state.reserve(count * kHeldBytes);
}

void hold_bodies(ecs::World& world, std::span<const ecs::Entity> entities, BodyHold& out) {
    Table* t = find_table(world);
    if (t == nullptr || !t->system) return;
    const JPH::BodyLockInterface& locks = t->system->GetBodyLockInterfaceNoLock();
    Recorder r(out.state);
    for (const ecs::Entity e : entities) {
        const ecs::Entity body = body_of(world, e);
        const auto it = body.valid() ? t->bodies.find(body.id()) : t->bodies.end();
        if (it == t->bodies.end() || !it->second.seen) continue;
        if (std::any_of(out.bodies.begin(), out.bodies.end(), [&](const HeldBody& h) { return h.body == body.id(); })) continue;
        const JPH::Body* b = locks.TryGetBody(it->second.id);
        if (b == nullptr) continue;
        const std::size_t before = out.state.size();
        t->system->SaveBodyState(*b, r);
        const BodyEntry& s = it->second;
        out.bodies.push_back(HeldBody{body.id(), it->second.id.GetIndexAndSequenceNumber(), static_cast<std::uint32_t>(out.state.size() - before), s.seen_position, s.written_linear, s.written_angular, s.world_position, s.seen_rotation, s.world_rotation});
    }
}

void restore_bodies(ecs::World& world, const BodyHold& held) {
    Table* t = find_table(world);
    if (t == nullptr || !t->system) return;
    const Changing changing(*t);
    const JPH::BodyLockInterface& locks = t->system->GetBodyLockInterfaceNoLock();
    std::size_t at = 0;
    for (const HeldBody& h : held.bodies) {
        const std::span<const std::uint8_t> bytes(held.state.data() + at, h.bytes);
        at += h.bytes;
        const auto it = t->bodies.find(h.body);
        JPH::Body* b = it != t->bodies.end() && it->second.id.GetIndexAndSequenceNumber() == h.id ? locks.TryGetBody(it->second.id) : nullptr;
        if (b == nullptr) continue;
        Recorder r(bytes);
        BodyEntry& s = it->second;
        if (s.motion == MotionType::Static) ground_changed(*t, s.id);
        t->system->RestoreBodyState(*b, r);
        if (s.motion == MotionType::Static) { weld_dirty(*t, s.id); ground_changed(*t, s.id); }
        s.seen_position = h.seen_position;
        s.seen_rotation = h.seen_rotation;
        s.written_linear = h.written_linear;
        s.written_angular = h.written_angular;
        s.world_position = h.world_position;
        s.world_rotation = h.world_rotation;
        t->standing.touch(h.body);
    }
    update_welds(*t);
}

}  // namespace jage::physics
