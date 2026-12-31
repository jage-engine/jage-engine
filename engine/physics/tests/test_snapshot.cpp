// Physics in world snapshots and body holds (manual 35, "Snapshots"): one test per acceptance line, and the costs.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <vector>

#include "jage/animation/components.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/json.hpp"
#include "jage/csg/body.hpp"
#include "jage/csg/brush.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/ecs/determinism.hpp"
#include "jage/ecs/snapshot.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/physics/joints.hpp"
#include "jage/physics/physics.hpp"
#include "jage/physics/snapshot.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/replication/components.hpp"
#include "jage/replication/replication.hpp"
#include "jage/replication/session.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/origin.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/project_loader.hpp"
#include "jage/sim/run.hpp"
#include "jage/sim/sim.hpp"
#include "jage/test/test.hpp"
#include "snapshot_cases.hpp"
#include "snapshot_walk.hpp"

namespace p = jage::physics;
namespace e = jage::ecs;
namespace r = jage::replication;
namespace cases = jage::physics::cases;
using jage::scene::Transform;

struct PhysWalker {
    std::uint32_t steps = 0;
};
JAGE_SCHEMA_TRAITS(PhysWalker);
JAGE_COMPONENT_IMPL(PhysWalker, 1) {
    b.internal();
    JAGE_FIELD(steps).predicted();
}

namespace {

enum class Scene : std::uint8_t { Free, Jointed, Block };
const char* name(Scene s) { return s == Scene::Free ? "free" : s == Scene::Jointed ? "jointed" : "streamed block"; }

e::Entity box(e::World& w, p::Vec3 at, p::Vec3 size, bool sleeps) {
    p::link_physics_components();
    const e::Entity b = w.create<Transform, p::Collider, p::RigidBody>();
    w.get<Transform>(b)->position = at;
    w.get<p::Collider>(b)->size = size;
    w.get<p::RigidBody>(b)->allow_sleep = sleeps;
    return b;
}

// chunk 0 of the block scene: a flat terrain at y 0 and a low wall, 16 m along x and z
struct Block {
    std::vector<p::StaticRecord> records;
    std::vector<float> heights;
    p::StaticBlockDesc desc;
};
std::unique_ptr<Block> block() {
    auto b = std::make_unique<Block>();
    p::StaticRecord wall;
    wall.stable_id = 0x4000'0001;
    wall.size = {0.5f, 1, 16};
    wall.matrix[9] = 1;
    wall.matrix[10] = 0.5f;
    wall.matrix[11] = 8;
    b->records.push_back(wall);
    b->heights.assign(9 * 9, 0.0f);
    b->desc.records = b->records;
    b->desc.terrain.stable_id = 0x4000'00FF;
    b->desc.terrain.samples = 9;
    b->desc.terrain.spacing = 2;
    b->desc.terrain.heights = b->heights;
    return b;
}
bool commit(e::World& w, const Block& b) {
    p::PreparedBlock prepared;
    std::string error;
    return p::prepare_static_block(b.desc, prepared, error) && p::commit_static_blocks(w, std::span<p::PreparedBlock>(&prepared, 1), error);
}

struct World {
    e::World w;
    std::vector<e::Entity> boxes, links;
    std::unique_ptr<Block> chunk;
};

void build(World& s, Scene scene) {
    e::World& w = s.w;
    p::link_physics_components();
    const e::Entity settings = w.create<p::PhysicsSettings>();
    w.get<p::PhysicsSettings>(settings)->parallel_bodies = 1;
    if (scene == Scene::Block) {
        std::string error;
        s.chunk = block();
        JAGE_CHECK(p::reserve_static_blocks(w, 2, 1, error) && commit(w, *s.chunk));
    } else {
        const e::Entity floor = w.create<Transform, p::Collider>();
        w.get<Transform>(floor)->position = {0, -0.5f, 0};
        w.get<p::Collider>(floor)->size = {60, 1, 60};
    }
    if (scene == Scene::Jointed)
        for (int c = 0; c < 3; ++c) {
            e::Entity previous{};
            for (int k = 0; k < 10; ++k) {
                const e::Entity link = box(w, {static_cast<float>(k) * 0.7f, 0.5f + 0.5f * static_cast<float>(c), static_cast<float>(c) * 2}, {0.6f, 0.25f, 0.25f}, false);
                if (k > 0) {
                    w.add(link, e::type_id<p::Joint>());
                    p::Joint& j = *w.get<p::Joint>(link);
                    j.kind = static_cast<p::JointKind>(k % 4);
                    j.body_b = jage::schema::EntityRef{previous.id()};
                    j.anchor_a = {-0.35f, 0, 0};
                    j.anchor_b = {0.35f, 0, 0};
                    j.limit_min = -45;
                    j.limit_max = 60;
                    j.swing_limit = 35;
                    j.friction = 0.4f;
                }
                s.links.push_back(link);
                previous = link;
            }
        }
    if (scene == Scene::Jointed) {
        // the hips of a ragdoll: two thighs overlap on one bone, which only the joints' filter allows
        const e::Entity hips = box(w, {-3, 1.2f, 0}, {0.3f, 0.2f, 0.2f}, false);
        w.add(hips, e::type_id<jage::animation::RagdollBone>());
        for (const float side : {-0.05f, 0.05f}) {
            const e::Entity thigh = box(w, {-3 + side, 0.85f, 0}, {0.16f, 0.45f, 0.16f}, false);
            w.add(thigh, e::type_id<jage::animation::RagdollBone>());
            w.add(thigh, e::type_id<p::Joint>());
            p::Joint& j = *w.get<p::Joint>(thigh);
            j.kind = p::JointKind::SwingTwist;
            j.body_b = jage::schema::EntityRef{hips.id()};
            j.anchor_a = {0, 0.25f, 0};
            j.anchor_b = {side, -0.1f, 0};
            j.swing_limit = 40;
            j.friction = 2;
            s.links.push_back(thigh);
        }
    }
    const float x0 = scene == Scene::Block ? 4.0f : 0.0f, z0 = scene == Scene::Block ? 4.0f : -3.0f;
    for (int i = 0; i < 20; ++i)
        s.boxes.push_back(box(w, {x0 + static_cast<float>(i % 5) * 1.1f, 0.5f + 0.6f * static_cast<float>(i / 5), z0 + static_cast<float>(i % 3) * 0.2f}, {0.5f, 0.5f, 0.5f}, true));
}

void steps(e::World& w, int n) { for (int i = 0; i < n; ++i) p::step(w, 1.0f / 60); }

// what a detour does to the world it leaves: bodies destroyed and made, a body woken, a joint dropped, the block streamed out and in
void wander(World& s, Scene scene, int away) {
    e::World& w = s.w;
    w.destroy(s.boxes[3]);
    w.destroy(s.boxes[7]);
    (void)box(w, {2, 3, 2}, {0.4f, 0.4f, 0.4f}, true);
    (void)box(w, {-2, 4, 1}, {0.3f, 0.6f, 0.3f}, true);
    p::add_force(w, s.boxes[0], {0, 4, 1}, p::ForceMode::VelocityChange);
    if (scene == Scene::Free) {
        w.add(s.boxes[10], e::type_id<p::Joint>());
        w.get<p::Joint>(s.boxes[10])->body_b = jage::schema::EntityRef{s.boxes[5].id()};
    }
    if (scene == Scene::Jointed) w.remove(s.links[5], e::type_id<p::Joint>());
    if (scene == Scene::Block) {
        const std::uint32_t chunk = 0;
        JAGE_CHECK(p::remove_static_blocks(w, std::span<const std::uint32_t>(&chunk, 1)) == 1);
    }
    steps(w, away);
    if (scene == Scene::Block) JAGE_CHECK(commit(w, *s.chunk));
}

struct Hashes { std::uint64_t physics = 0, world = 0; std::uint32_t asleep = 0; };

Hashes finish(World& s) {
    Hashes h;
    h.physics = p::state_hash(s.w);
    h.world = e::world_hash(s.w);
    const p::Stats st = p::stats(s.w);
    h.asleep = st.dynamic + st.kinematic - st.active;
    p::release(s.w);
    return h;
}

// a world steps `at`, then 30 more, straight or through a snapshot taken at `at`, a detour of `away` steps and its restore, or a restore
// into a new world whose host made the same static blocks resident
Hashes run(Scene scene, int at, int away, bool fresh = false) {
    World s;
    build(s, scene);
    steps(s.w, at);
    if (away > 0) {
        std::vector<std::uint8_t> bytes;
        std::string error;
        JAGE_CHECK(e::capture(s.w, bytes, error));
        const std::shared_ptr<const e::Snapshot> snap = e::Snapshot::open(std::move(bytes), error);
        JAGE_CHECK(snap != nullptr && snap->has(p::kSnapshotSection));
        if (fresh) {
            p::release(s.w);
            World f;
            if (scene == Scene::Block) {
                f.chunk = block();
                JAGE_CHECK(p::reserve_static_blocks(f.w, 2, 1, error) && commit(f.w, *f.chunk));
            }
            JAGE_CHECK(e::restore(f.w, *snap, error));
            steps(f.w, 30);
            return finish(f);
        }
        wander(s, scene, away);
        JAGE_CHECK(e::restore(s.w, *snap, error));
    }
    steps(s.w, 30);
    return finish(s);
}

struct Lines { std::mutex mutex; std::vector<std::string> lines; };
void collect(const jage::core::Diagnostic& d, void* user) {
    Lines& l = *static_cast<Lines*>(user);
    const std::lock_guard<std::mutex> lock(l.mutex);
    l.lines.emplace_back(d.message);
}
class Collect {
public:
    Collect() : previous_(jage::core::diagnostic_sink(&previous_user_)) { jage::core::set_diagnostic_sink(&collect, &lines_); }
    ~Collect() { jage::core::set_diagnostic_sink(previous_, previous_user_); }
    Collect(const Collect&) = delete;
    Collect& operator=(const Collect&) = delete;
    [[nodiscard]] bool has(const std::string& part) {
        const std::lock_guard<std::mutex> lock(lines_.mutex);
        for (const std::string& l : lines_.lines) if (l.find(part) != std::string::npos) return true;
        return false;
    }
private:
    void* previous_user_ = nullptr;
    jage::core::DiagnosticSink previous_;
    Lines lines_;
};

void workers(unsigned n) {
    if (jage::jobs::started()) jage::jobs::stop();
    jage::jobs::start(n);
}

std::vector<std::uint8_t> world_only(const e::World& w) {
    std::vector<e::SnapshotSection> sections(1, e::SnapshotSection{e::kWorldSection, e::kWorldSectionVersion, {}});
    std::string error;
    JAGE_CHECK(e::capture_world(w, sections.front().bytes, error));
    return e::build_snapshot(sections);
}

// The prediction scene: a floor, a box resting on it, and an owner-predicted walker that walks along x and stands on what a ray finds
struct Walk {
    std::unique_ptr<e::Query> walkers;
    float top = 0;  // the highest the walker stood
};
void walk(e::World& w, const jage::sim::Tick& tick, void* user) {
    auto& s = *static_cast<Walk*>(user);
    const float dt = static_cast<float>(tick.dt);
    s.walkers->each_chunk([&](e::ChunkView& v) {
        const std::span<Transform> tr = v.get<Transform>();
        const std::span<PhysWalker> wk = v.get<PhysWalker>();
        for (std::uint32_t i = 0; i < v.count; ++i) {
            tr[i].position.x += 2.0f * dt;
            p::Hit hit;
            const float ground = p::raycast(w, {tr[i].position.x, 5, tr[i].position.z}, {0, -1, 0}, 10, hit) ? hit.point.y : 0.0f;
            tr[i].position.y = ground + 0.9f;
            s.top = std::max(s.top, tr[i].position.y);
            ++wk[i].steps;
        }
    });
}
std::shared_ptr<Walk> g_walk[2];
void install_walker(r::Session& session) {
    p::link_physics_components();
    e::World& w = session.world();
    const e::Entity floor = w.create<Transform, p::Collider>();
    w.get<Transform>(floor)->position = {0, -0.5f, 0};
    w.get<p::Collider>(floor)->size = {40, 1, 40};
    (void)box(w, {3, 0.5f, 0}, {1, 1, 1}, true);
    r::GhostConfig walker;
    walker.name = "phys.walker";
    walker.mode = r::NetGhostMode::OwnerPredicted;
    walker.always_relevant = true;
    const e::Entity prefab = w.create<Transform, PhysWalker, r::NetOwner>();
    if (session.server() != nullptr) (void)session.server()->register_prefab(prefab, walker);
    else {
        (void)session.client()->register_prefab(prefab, walker);
        w.add(session.client()->connection(), e::type_id<r::NetInGame>());
    }
    auto s = std::make_shared<Walk>();
    s->walkers = std::make_unique<e::Query>(w, e::QueryDesc{{e::type_id<PhysWalker>(), e::type_id<Transform>(), e::type_id<r::Simulated>()}, {e::type_id<r::NetGhostPrefab>()}, {}, {}, false});
    jage::sim::System sys;
    sys.name = "physics-test.walk";
    sys.subsystem = "physics";
    sys.group = jage::sim::Group::Predicted;
    sys.main = &walk;
    sys.user = s.get();
    (void)session.simulation().add(std::move(sys));
    g_walk[session.server() != nullptr ? 0 : 1] = s;
    session.attach(std::move(s));
}
void run(r::LocalHost& host, std::int64_t& now, double seconds) {
    const std::int64_t end = now + static_cast<std::int64_t>(seconds * 1e9);
    while (now < end) {
        now += 1'000'000'000 / 60;
        host.update(now);
    }
}
// The tail of the Warning of every cold restore.
constexpr const char* kColdTail = ": bodies, joints, contacts and sleep start cold from the components at the next sync";

std::shared_ptr<const e::Snapshot> sealed(std::span<const std::uint8_t> world, std::span<const std::uint8_t> physics) {
    std::vector<e::SnapshotSection> sections;
    sections.push_back(e::SnapshotSection{e::kWorldSection, e::kWorldSectionVersion, std::vector<std::uint8_t>(world.begin(), world.end())});
    sections.push_back(e::SnapshotSection{p::kSnapshotSection, p::kSnapshotSectionVersion, std::vector<std::uint8_t>(physics.begin(), physics.end())});
    std::string error;
    return e::Snapshot::open(e::build_snapshot(sections), error);
}

bool finite_transforms(e::World& w) {
    bool finite = true;
    e::Query q(w, e::QueryDesc{{e::type_id<Transform>()}, {}, {}, {}, false});
    for (e::ChunkView& v : q.chunks())
        for (const Transform& t : v.get<Transform>())
            finite = finite && std::isfinite(t.position.x) && std::isfinite(t.position.y) && std::isfinite(t.position.z) && std::isfinite(t.rotation.x) && std::isfinite(t.rotation.y) &&
                     std::isfinite(t.rotation.z) && std::isfinite(t.rotation.w);
    return finite;
}

// The damage scene captured, stepped five steps on, and its section with one field damaged sealed beside its world section.
struct Damaged {
    e::World w;
    std::shared_ptr<const e::Snapshot> snapshot;
    std::uint64_t world_before = 0, physics_before = 0;
    explicit Damaged(cases::Damage d) {
        std::string error;
        JAGE_CHECK(cases::build_scene(w, error));
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(e::capture(w, bytes, error));
        const std::shared_ptr<const e::Snapshot> good = e::Snapshot::open(std::move(bytes), error);
        JAGE_CHECK(good != nullptr);
        const std::vector<std::uint8_t> bad = cases::damaged(good->section(p::kSnapshotSection), d);
        JAGE_CHECK(!bad.empty());
        snapshot = sealed(good->section(e::kWorldSection), bad);
        steps(w, 5);
        world_before = e::world_hash(w);
        physics_before = p::state_hash(w);
    }
};

// What the restore does with each damaged section: refused with the check's reason, or restored cold with the Warning that names it.
struct Expect {
    cases::Damage damage;
    bool refused;
    const char* says;  // refused: the reason after "snapshot: physics section: "; cold: a part of the Warning
};
constexpr const char* kJointCold = "'s joint does not come back from its component as captured";
constexpr Expect kExpect[] = {
    {cases::Damage::StaticActive, true, "a static body saved as active"},
    {cases::Damage::BodyIdBit, true, "truncated or inconsistent"},
    {cases::Damage::ActiveNoBool, true, "a saved body's active flag that is no bool"},
    {cases::Damage::SleepingMoving, true, "a sleeping body saved with a velocity"},
    {cases::Damage::SleepFlag, true, "a moving body's sleep flag that is no bool"},
    {cases::Damage::JointTwice, true, "a joint named twice"},
    {cases::Damage::JointKindUnknown, true, "a joint of no known kind"},
    {cases::Damage::JointKindSwapped, true, "the saved constraints do not match the joint table"},
    {cases::Damage::ConstraintEnabled, true, "a saved constraint's enabled flag that is no bool"},
    {cases::Damage::ConstraintIndexTwice, true, "a saved constraint index named twice"},
    {cases::Damage::ConstraintIndexBeyond, true, "a saved constraint index beyond the joint table"},
    {cases::Damage::HingeMotorOn, true, "a saved constraint's motor that is not Off"},
    {cases::Damage::SwingMotorOn, true, "a saved constraint's motor that is not Off"},
    {cases::Damage::TwistMotorOn, true, "a saved constraint's motor that is not Off"},
    {cases::Damage::SlotTwice, true, "a body id slot named twice"},
    {cases::Damage::FreeSlotTwice, true, "a free body id slot that is named twice or in use"},
    {cases::Damage::FreeSlotUsed, true, "a free body id slot that is named twice or in use"},
    {cases::Damage::SlotInBlocks, true, "a body id slot inside the static block reservation"},
    {cases::Damage::FreeSlotInBlocks, true, "a free body id slot inside the static block reservation"},
    {cases::Damage::NextSlotInBlocks, true, "the next body id slot inside the static block reservation"},
    {cases::Damage::ResidentUnsorted, true, "the resident blocks out of order"},
    {cases::Damage::HistoryUnsorted, true, "the pose history out of order"},
    {cases::Damage::PairCountZero, true, "a touching pair of colliders counted with no contact"},
    {cases::Damage::HistoryLayer, true, "a history pose with an object layer the engine never writes"},
    {cases::Damage::PairTwice, true, "the saved contact pairs out of Jolt's order or named twice"},
    {cases::Damage::PairSelf, true, "a saved contact pair of one body with itself"},
    {cases::Damage::ManifoldTwice, true, "the saved manifolds of a pair out of Jolt's order or named twice"},
    {cases::Damage::ManifoldNoPoints, true, "a saved manifold of no or more than four points"},
    {cases::Damage::ManifoldForeignBodies, true, "a saved manifold of other bodies than its pair"},
    {cases::Damage::CcdIsManifold, true, "a saved CCD contact that is a manifold of its pair too"},
    {cases::Damage::CcdBodyIdBit, true, "the saved contacts are inconsistent"},
    {cases::Damage::PairsBeyond, true, "more saved contact pairs than Jolt's cache holds"},
    {cases::Damage::ManifoldsBeyond, true, "more saved manifolds and CCD contacts than Jolt's cache holds"},
    {cases::Damage::ContactsBeyond, true, "more saved manifolds and CCD contacts than Jolt's cache holds"},
    {cases::Damage::ShapeDataMissing, true, "shape data naming arrays the snapshot does not hold"},
    {cases::Damage::RecipeOfAnotherShape, true, "a body's shape inputs that are not its shape's"},
    {cases::Damage::CarriedJointKind, true, "a joint's component of another kind than the joint"},
    {cases::Damage::RebuiltUnknown, true, "a reshaped body that is not in the body table"},
    {cases::Damage::RetiredPoseTwice, true, "the history poses of former shapes out of order or named twice"},
    {cases::Damage::RetiredPoseKept, true, "a body with two poses in one record of the history"},
    {cases::Damage::RotationScaled, false, "holds a body rotation that is no unit quaternion"},
    {cases::Damage::RotationNaN, false, "holds a body rotation that is no unit quaternion"},
    {cases::Damage::StepTimeTiny, false, "holds a previous step time that is neither 0 nor 1e-4 to 1 s"},
    {cases::Damage::StepTimeDenormal, false, "holds a previous step time that is neither 0 nor 1e-4 to 1 s"},
    {cases::Damage::StepTimeShort, false, "holds a previous step time that is neither 0 nor 1e-4 to 1 s"},
    {cases::Damage::StepTimeLong, false, "holds a previous step time that is neither 0 nor 1e-4 to 1 s"},
    {cases::Damage::GravityBeyond, false, "holds a gravity that is not finite or beyond 1e9"},
    {cases::Damage::PositionBeyond, false, "holds a body position that is not finite or beyond 1e9"},
    {cases::Damage::VelocityBeyond, false, "holds a body velocity that is not finite or beyond 1e9"},
    {cases::Damage::ForceBeyond, false, "holds a body force or torque that is not finite or beyond 1e12"},
    {cases::Damage::SleepRadiusNegative, false, "holds a body sleep test that is not finite, negative or beyond 1e9"},
    {cases::Damage::PairDeltaBeyond, false, "holds a cached contact pair whose deltas are not finite, beyond 1e9 or no rotation"},
    {cases::Damage::PairDeltaRotation, false, "holds a cached contact pair whose deltas are not finite, beyond 1e9 or no rotation"},
    {cases::Damage::ContactNormalZero, false, "holds a cached contact normal that is no unit vector"},
    {cases::Damage::FrictionBeyond, false, "holds a cached contact impulse that is not finite or beyond 1e12"},
    {cases::Damage::ContactPointBeyond, false, "holds a cached contact point that is not finite or beyond 1e5 from its body"},
    {cases::Damage::ContactImpulseBeyond, false, "holds a cached contact impulse that is not finite or beyond 1e12"},
    {cases::Damage::ConstraintImpulseBeyond, false, "holds a constraint impulse that is not finite or beyond 1e12"},
    {cases::Damage::ConstraintTargetBeyond, false, "holds a constraint motor target that is not finite or beyond 1e9"},
    {cases::Damage::ConstraintTargetRotation, false, "holds a constraint target rotation that is no unit quaternion"},
    {cases::Damage::TablePoseBeyond, false, "holds a body's compared pose or velocity that is not finite or beyond 1e9"},
    {cases::Damage::TableRotation, false, "holds a body's compared rotation that is no unit quaternion"},
    {cases::Damage::QueuedForceBeyond, false, "holds a queued force that is not finite or beyond its limit"},
    {cases::Damage::EventBeyond, false, "holds a contact event that is not finite or beyond 1e9"},
    {cases::Damage::HistoryPoseBeyond, false, "holds a history pose that is not finite, beyond 1e9 or no unit rotation"},
    {cases::Damage::ShapeInputBeyond, false, "holds a shape's inputs that are not finite or beyond 1e9"},
    {cases::Damage::ShapeArrayBeyond, false, "holds a shape's arrays that are not finite or beyond 1e9"},
    {cases::Damage::CarriedJointBeyond, false, "holds a joint's component that is not finite or beyond 1e9"},
    {cases::Damage::RetiredPoseBeyond, false, "holds a history pose that is not finite, beyond 1e9 or no unit rotation"},
    {cases::Damage::SubShapeMissing, false, "holds a contact naming a sub-shape its body does not have"},
    {cases::Damage::JointOtherKind, false, kJointCold},
};
static_assert(std::size(kExpect) == static_cast<std::size_t>(cases::Damage::Count), "every damage has its expected outcome");

// Each damage of `from` to `to` (in the enumeration's order), sealed: refused with the world unchanged, or cold with five finite steps.
void expect_range(cases::Damage from, cases::Damage to) {
    workers(1);
    for (std::size_t i = static_cast<std::size_t>(from); i <= static_cast<std::size_t>(to); ++i) {
        const Expect& x = kExpect[i];
        JAGE_CHECK(static_cast<std::size_t>(x.damage) == i);
        Damaged c(x.damage);
        std::string error;
        if (x.refused) {
            JAGE_CHECK(c.snapshot != nullptr && !e::restore(c.w, *c.snapshot, error));
            std::printf("    refused: %s\n", error.c_str());
            JAGE_CHECK(error == "snapshot: physics section: " + std::string(x.says));
            JAGE_CHECK(e::world_hash(c.w) == c.world_before && p::state_hash(c.w) == c.physics_before);
        } else {
            bool cold = false;
            {
                Collect got;
                JAGE_CHECK(c.snapshot != nullptr && e::restore(c.w, *c.snapshot, error));
                cold = got.has(x.says) && got.has(kColdTail);
            }
            std::printf("    cold: %s\n", x.says);
            JAGE_CHECK(cold);
            steps(c.w, 5);
            JAGE_CHECK(finite_transforms(c.w));
        }
        p::release(c.w);
    }
}

e::Entity resting_box(e::World& w) {
    e::Entity found{};
    e::Query q(w, e::QueryDesc{{e::type_id<p::RigidBody>()}, {}, {}, {}, false});
    q.each_chunk([&](e::ChunkView& v) { if (v.count != 0) found = v.entities()[0]; });
    return found;
}

}  // namespace

JAGE_TEST(snapshot, positioned_roots_retain_the_captured_local_pose_and_pending_teleport) {
    workers(1);
    for (const bool edited : {false, true}) {
        World source;
        const auto origin = source.w.create<jage::scene::SceneOrigin>();
        source.w.get<jage::scene::SceneOrigin>(origin)->ecef = {6378137, 0, 0};
        const auto body = box(source.w, {}, {1, 1, 1}, false);
        source.w.add(body, e::type_id<jage::scene::WorldPosition>());
        source.w.get<jage::scene::WorldPosition>(body)->ecef = {6378137, 0, 0};
        auto* rb = source.w.get<p::RigidBody>(body);
        rb->gravity_scale = 0;
        rb->linear_velocity.y = 1e-8f;
        steps(source.w, 1);
        if (edited) source.w.get<Transform>(body)->position.x = 24;
        const auto captured = e::world_hash(source.w);
        std::vector<std::uint8_t> bytes;
        std::string error;
        JAGE_CHECK(e::capture(source.w, bytes, error));
        const auto snapshot = e::Snapshot::open(std::move(bytes), error);
        JAGE_CHECK(snapshot && snapshot->has(p::kSnapshotSection));
        steps(source.w, 3);
        if (edited) JAGE_CHECK(source.w.get_read<Transform>(body)->position.x == 24);
        const Hashes straight = finish(source);
        World restored;
        if (!snapshot || !e::restore(restored.w, *snapshot, error)) { JAGE_CHECK(false); return; }
        JAGE_CHECK(e::world_hash(restored.w) == captured);
        steps(restored.w, 3);
        const Hashes back = finish(restored);
        JAGE_CHECK(straight.physics == back.physics && straight.world == back.world);
    }
}

// Acceptance: a world that detours through a snapshot (bodies destroyed and made, a body woken, a joint dropped, the block streamed out
// and in) steps on to the bits of the world that never left, free, jointed and on a streamed block, on 1 and 8 workers, 1, 30, 300 away.
JAGE_TEST(snapshot, a_restored_world_steps_on_as_the_world_that_never_left) {
    for (const Scene scene : {Scene::Free, Scene::Jointed, Scene::Block}) {
        Hashes first{};
        for (const unsigned n : {1u, 8u}) {
            workers(n);
            const Hashes straight = run(scene, 30, 0);
            if (n == 1) first = straight;
            JAGE_CHECK(straight.physics == first.physics && straight.world == first.world);
            for (const int away : {1, 30, 300}) {
                const Hashes back = run(scene, 30, away);
                std::printf("    %s, %u workers, %3d away: straight %016llx %016llx, after the detour %016llx %016llx\n", name(scene), n, away, static_cast<unsigned long long>(straight.physics),
                            static_cast<unsigned long long>(straight.world), static_cast<unsigned long long>(back.physics), static_cast<unsigned long long>(back.world));
                JAGE_CHECK(back.physics == straight.physics && back.world == straight.world);
            }
            const Hashes fresh = run(scene, 30, 30, true);
            std::printf("    %s, %u workers, into a new world: %016llx %016llx\n", name(scene), n, static_cast<unsigned long long>(fresh.physics), static_cast<unsigned long long>(fresh.world));
            JAGE_CHECK(fresh.physics == straight.physics && fresh.world == straight.world);
        }
    }
    workers(1);
}

// Acceptance: a snapshot restored after the floating origin moved brings back the origin, the bodies and physics: the world steps on as the one that never left.
JAGE_TEST(snapshot, a_restore_across_a_floating_origin_move_steps_on_as_the_world_that_never_left) {
    workers(1);
    const auto run_origin = [](bool detour) {
        World s;
        const e::Entity origin = s.w.create<jage::scene::SceneOrigin>();
        s.w.get<jage::scene::SceneOrigin>(origin)->ecef = {6378137.0, 0, 0};
        build(s, Scene::Block);
        steps(s.w, 30);
        if (detour) {
            p::Vec3 block_origin{};
            std::vector<p::Vec3> block_triangles;
            JAGE_CHECK(p::static_block_origin(s.w, 0, block_origin) && p::static_block_triangles(s.w, 0, block_triangles));
            std::vector<std::uint8_t> bytes;
            std::string error;
            JAGE_CHECK(e::capture(s.w, bytes, error));
            const std::shared_ptr<const e::Snapshot> snap = e::Snapshot::open(std::move(bytes), error);
            JAGE_CHECK(snap != nullptr);
            // the origin 1 km east and every root in the new frame, as geo-origin writes them; physics follows at its next sync
            jage::scene::OriginWatch watch(s.w);
            (void)watch.moved();
            s.w.get<jage::scene::SceneOrigin>(origin)->ecef = {6378137.0, 1000.0, 0};
            (void)watch.moved();
            e::Query roots(s.w, e::QueryDesc{{e::type_id<Transform>()}, {}, {}, {}, false});
            for (e::ChunkView& v : roots.chunks())
                for (Transform& t : v.get<Transform>()) {
                    t.position = watch.map(t.position);
                    t.rotation = watch.map_rotation(t.rotation);
                }
            steps(s.w, 30);
            JAGE_CHECK(e::restore(s.w, *snap, error));
            p::Vec3 restored_origin{};
            std::vector<p::Vec3> restored_triangles;
            JAGE_CHECK(p::static_block_origin(s.w, 0, restored_origin) && p::static_block_triangles(s.w, 0, restored_triangles));
            JAGE_CHECK(std::memcmp(&restored_origin, &block_origin, sizeof block_origin) == 0);
            JAGE_CHECK(restored_triangles.size() == block_triangles.size() &&
                       std::memcmp(restored_triangles.data(), block_triangles.data(), block_triangles.size() * sizeof(p::Vec3)) == 0);
        }
        steps(s.w, 30);
        return finish(s);
    };
    const Hashes straight = run_origin(false), back = run_origin(true);
    std::printf("    straight %016llx %016llx, after a detour across an origin move %016llx %016llx\n", static_cast<unsigned long long>(straight.physics), static_cast<unsigned long long>(straight.world),
                static_cast<unsigned long long>(back.physics), static_cast<unsigned long long>(back.world));
    JAGE_CHECK(back.physics == straight.physics && back.world == straight.world);
}

// A collider reshaped and synced by the host between steps: Jolt drops that body's contact cache in the next step, after a detour too.
JAGE_TEST(snapshot, a_shape_set_between_steps_drops_its_contacts_after_a_detour_too) {
    workers(1);
    Hashes h[2];
    for (int way = 0; way < 2; ++way) {
        World s;
        build(s, Scene::Free);
        steps(s.w, 30);
        s.w.get<p::Collider>(s.boxes[2])->size = {0.55f, 0.5f, 0.5f};
        p::sync(s.w);
        if (way == 1) {
            std::vector<std::uint8_t> bytes;
            std::string error;
            JAGE_CHECK(e::capture(s.w, bytes, error));
            const std::shared_ptr<const e::Snapshot> snap = e::Snapshot::open(std::move(bytes), error);
            wander(s, Scene::Free, 30);
            JAGE_CHECK(snap != nullptr && e::restore(s.w, *snap, error));
        }
        steps(s.w, 30);
        h[way] = finish(s);
    }
    std::printf("    straight %016llx, after the detour %016llx\n", static_cast<unsigned long long>(h[0].physics), static_cast<unsigned long long>(h[1].physics));
    JAGE_CHECK(h[1].physics == h[0].physics && h[1].world == h[0].world);
}

// Bodies asleep at the capture sleep again after a detour that woke them, with their sleep tests as they were.
JAGE_TEST(snapshot, sleeping_bodies_sleep_again_after_a_detour_that_woke_them) {
    for (const unsigned n : {1u, 8u}) {
        workers(n);
        const Hashes straight = run(Scene::Free, 150, 0);
        const Hashes back = run(Scene::Free, 150, 30);
        std::printf("    %u workers: %u of the 20 boxes asleep straight, %u after the detour; %016llx and %016llx\n", n, straight.asleep, back.asleep, static_cast<unsigned long long>(straight.physics),
                    static_cast<unsigned long long>(back.physics));
        JAGE_CHECK(straight.asleep >= 15);
        JAGE_CHECK(back.physics == straight.physics && back.world == straight.world && back.asleep == straight.asleep);
    }
    workers(1);
}

// The simulation's capture and restore carry physics too, restored in place and as a fork.
JAGE_TEST(snapshot, sim_capture_and_restore_carry_physics) {
    workers(8);
    std::uint64_t hashes[3] = {};
    for (int way = 0; way < 3; ++way) {
        World s;
        build(s, Scene::Jointed);
        jage::sim::Simulation sim(s.w, 60);
        (void)sim.run(30);
        std::shared_ptr<const e::Snapshot> snap;
        if (way > 0) {
            std::vector<std::uint8_t> bytes;
            std::string error;
            JAGE_CHECK(jage::sim::capture(sim, nullptr, bytes, error));
            snap = e::Snapshot::open(std::move(bytes), error);
            JAGE_CHECK(snap != nullptr && snap->has(p::kSnapshotSection));
            wander(s, Scene::Jointed, 30);
            jage::sim::RestoreOptions o;
            o.fork = way == 2;
            JAGE_CHECK(jage::sim::restore(snap, sim, nullptr, error, o));
        }
        (void)sim.run(30);
        hashes[way] = p::state_hash(s.w);
    }
    std::printf("    straight %016llx, restored %016llx, forked %016llx\n", static_cast<unsigned long long>(hashes[0]), static_cast<unsigned long long>(hashes[1]), static_cast<unsigned long long>(hashes[2]));
    JAGE_CHECK(hashes[1] == hashes[0] && hashes[2] == hashes[0]);
    workers(1);
}

// Bug: the project's gravity was read from the process at every step, so a recording replayed under another project diverged without a cause.
JAGE_TEST(snapshot, a_recorded_run_keeps_the_projects_gravity_it_started_with) {
    namespace sim = jage::sim;
    workers(1);
    const p::Vec3 engine = p::PhysicsSettings{}.gravity;
    std::string error;
    sim::Recording recording;
    p::set_project_gravity({0, -3.5f, 0});
    {
        e::World w;
        (void)box(w, {0, 100, 0}, {1, 1, 1}, false);
        sim::Simulation s(w, 60);
        const std::unique_ptr<sim::Recorder> rec = sim::Recorder::start(s, nullptr, sim::RecordOptions{}, error);
        JAGE_CHECK(rec != nullptr);
        (void)s.run(30);
        p::set_project_gravity(engine);
        (void)s.run(30);
        JAGE_CHECK(rec->finish(recording, error));
        JAGE_CHECK(p::gravity(w).y == -3.5f);
    }
    e::World w;
    sim::Simulation s(w, 60);
    const std::unique_ptr<sim::Replay> replay = sim::Replay::open(std::move(recording), sim::ReplayOptions{}, error);
    JAGE_CHECK(replay != nullptr && replay->attach(s, nullptr, error));
    if (replay == nullptr) return;
    (void)replay->run_to_end();
    std::printf("    replayed under the engine's gravity: %llu steps match, first difference at step %llu\n", static_cast<unsigned long long>(replay->checked_steps()),
                static_cast<unsigned long long>(replay->divergence().step));
    JAGE_CHECK(!replay->diverged() && replay->checked_steps() == 60 && p::gravity(w).y == -3.5f);

    // a world on the engine's gravity writes no section and gets that gravity back, whatever the project names by then
    e::World plain, back;
    (void)box(plain, {0, 100, 0}, {1, 1, 1}, false);
    p::step(plain, 1.0f / 60);
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(e::capture(plain, bytes, error));
    const auto snap = e::Snapshot::open(std::move(bytes), error);
    p::set_project_gravity({0, -3.5f, 0});
    JAGE_CHECK(snap != nullptr && !snap->has(p::kGravitySection) && e::restore(back, *snap, error) && p::gravity(back).y == engine.y);
    p::set_project_gravity(engine);
}

// Bug: physics.gravity values beyond float range became infinite and made snapshots fail check_gravity.
JAGE_TEST(snapshot, out_of_range_project_gravity_is_refused_and_leaves_default) {
    namespace j = jage::core::json;
    const jage::test::TempDir dir("physics-gravity-range", false);
    std::string error;
    JAGE_CHECK(jage::scene::Project::create(dir.path(), "GravityRange", error));
    jage::scene::Project proj;
    JAGE_CHECK(proj.open(dir.path(), error));
    proj.settings().set("physics", j::Value(j::Object{{"gravity", j::Value(j::Array{j::Value(0.0), j::Value(1e300), j::Value(0.0)})}}));
    const std::vector<std::string> issues = jage::scene::load_project(jage::scene::ProjectHost::Play, proj);
    JAGE_CHECK(issues.size() == 1 && issues[0].find("physics.gravity") != std::string::npos);
    JAGE_CHECK(p::project_gravity().y == p::PhysicsSettings{}.gravity.y);
    e::World w;
    (void)box(w, {0, 10, 0}, {1, 1, 1}, false);
    p::step(w, 1.0f / 60);
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(e::capture(w, bytes, error) && e::Snapshot::open(std::move(bytes), error) != nullptr);
    jage::scene::unload_project();
}

JAGE_TEST(snapshot, a_cold_restore_keeps_a_non_finite_transform_out_of_physics) {
    e::World w;
    const auto bad = box(w, {std::numeric_limits<float>::quiet_NaN(), 0, 0}, {1, 1, 1}, false);
    const auto good = box(w, {4, 5, 0}, {1, 1, 1}, false);
    std::string error;
    const auto snap = e::Snapshot::open(world_only(w), error);
    Collect got;
    JAGE_CHECK(snap != nullptr && e::restore(w, *snap, error));
    p::sync(w);
    JAGE_CHECK(p::stats(w).bodies == 1);
    JAGE_CHECK(got.has("invalid physics transform"));
    JAGE_CHECK(std::isnan(w.get_read<Transform>(bad)->position.x));
    if (p::stats(w).bodies != 1) return;
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(e::capture(w, bytes, error));
    const auto full = e::Snapshot::open(std::move(bytes), error);
    {
        Collect quiet;
        JAGE_CHECK(full != nullptr && full->has(p::kSnapshotSection) && e::restore(w, *full, error));
        JAGE_CHECK(!quiet.has(kColdTail) && !quiet.has("invalid physics transform"));
        JAGE_CHECK(!p::body_state(w, bad).exists && p::body_state(w, good).exists);
    }
    steps(w, 5);
    JAGE_CHECK(w.get_read<Transform>(good)->position.y < 5);
    w.get<Transform>(bad)->position.x = 0;
    p::sync(w);
    JAGE_CHECK(p::stats(w).bodies == 2);
}

// Without the physics section (an older snapshot) physics restores cold and says so; the detour then differs: the section is what holds it.
JAGE_TEST(snapshot, a_snapshot_without_the_physics_section_restores_physics_cold_and_says_so) {
    workers(1);
    const Hashes straight = run(Scene::Free, 30, 0);
    World s;
    build(s, Scene::Free);
    steps(s.w, 30);
    std::string error;
    const std::shared_ptr<const e::Snapshot> snap = e::Snapshot::open(world_only(s.w), error);
    JAGE_CHECK(snap != nullptr && !snap->has(p::kSnapshotSection));
    wander(s, Scene::Free, 30);
    {
        Collect got;
        JAGE_CHECK(e::restore(s.w, *snap, error));
        JAGE_CHECK(got.has("the snapshot holds no physics section: bodies, joints, contacts and sleep start cold"));
    }
    steps(s.w, 30);
    const Hashes cold = finish(s);
    std::printf("    straight %016llx, cold after the detour %016llx\n", static_cast<unsigned long long>(straight.physics), static_cast<unsigned long long>(cold.physics));
    JAGE_CHECK(cold.physics != straight.physics);
}

// A world without colliders captures no section and restores into a world with bodies without a word; one with colliders that never
// synced captures an empty section, restores without a word and steps on as the world that never left, on 1 and 8 workers.
JAGE_TEST(snapshot, a_world_without_bodies_adds_nothing_and_an_unsynced_one_restores_as_it_was) {
    std::string error;
    e::World plain;
    p::link_physics_components();
    (void)plain.create<Transform>();
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(e::capture(plain, bytes, error));
    std::shared_ptr<const e::Snapshot> snap = e::Snapshot::open(std::move(bytes), error);
    JAGE_CHECK(snap != nullptr && !snap->has(p::kSnapshotSection));
    {
        const e::Entity floor = plain.create<Transform, p::Collider>();
        plain.get<p::Collider>(floor)->size = {10, 1, 10};
        steps(plain, 5);
        Collect got;
        JAGE_CHECK(e::restore(plain, *snap, error));
        JAGE_CHECK(!got.has("physics"));
        steps(plain, 1);
        JAGE_CHECK(p::stats(plain).bodies == 0);
        p::release(plain);
    }
    for (const unsigned n : {1u, 8u}) {
        workers(n);
        Hashes h[2];
        for (int way = 0; way < 2; ++way) {
            World s;
            build(s, Scene::Free);
            if (way == 1) {
                JAGE_CHECK(e::capture(s.w, bytes, error));
                snap = e::Snapshot::open(std::move(bytes), error);
                JAGE_CHECK(snap != nullptr && snap->has(p::kSnapshotSection) && snap->section(p::kSnapshotSection).size() == 9);
                wander(s, Scene::Free, 30);
                Collect got;
                JAGE_CHECK(e::restore(s.w, *snap, error));
                JAGE_CHECK(!got.has("physics"));
            }
            steps(s.w, 60);
            h[way] = finish(s);
        }
        std::printf("    %u workers: never synced, straight %016llx, after a capture, a detour and its restore %016llx\n", n, static_cast<unsigned long long>(h[0].physics), static_cast<unsigned long long>(h[1].physics));
        JAGE_CHECK(h[1].physics == h[0].physics && h[1].world == h[0].world);
    }
    workers(1);
}

// A capture a few steps after a body went (its poses still in the history) restores without a word and steps on as the world that never left.
JAGE_TEST(snapshot, a_capture_soon_after_a_body_went_restores_without_a_word) {
    workers(1);
    Hashes h[2];
    for (int way = 0; way < 2; ++way) {
        World s;
        build(s, Scene::Free);
        steps(s.w, 30);
        s.w.destroy(s.boxes[4]);
        steps(s.w, 5);
        if (way == 1) {
            std::vector<std::uint8_t> bytes;
            std::string error;
            JAGE_CHECK(e::capture(s.w, bytes, error));
            const std::shared_ptr<const e::Snapshot> snap = e::Snapshot::open(std::move(bytes), error);
            wander(s, Scene::Free, 30);
            Collect got;
            JAGE_CHECK(snap != nullptr && e::restore(s.w, *snap, error));
            JAGE_CHECK(!got.has("physics"));
        }
        steps(s.w, 30);
        h[way] = finish(s);
    }
    std::printf("    straight %016llx, after the detour %016llx\n", static_cast<unsigned long long>(h[0].physics), static_cast<unsigned long long>(h[1].physics));
    JAGE_CHECK(h[1].physics == h[0].physics && h[1].world == h[0].world);
}

namespace {

// What a game does after the last step and before the capture: bodies and joints go, change their shape, quality or tuning.
void edit(World& s, Scene scene) {
    e::World& w = s.w;
    w.destroy(s.boxes[2]);
    w.set_enabled(s.boxes[6], false);
    w.remove(s.boxes[12], e::type_id<p::Collider>());
    w.get<p::Collider>(s.boxes[8])->size = {0.6f, 0.5f, 0.5f};
    w.get<p::RigidBody>(s.boxes[11])->quality = p::MotionQuality::Continuous;
    if (scene != Scene::Jointed) return;
    w.remove(s.links[15], e::type_id<p::Joint>());
    w.set_enabled(s.links[21], false);
    w.destroy(s.links[28]);
    p::Joint& hinge = *w.get<p::Joint>(s.links[2]);
    hinge.motor = p::JointMotorMode::Velocity;
    hinge.motor_speed = 90;
    hinge.motor_force = 5;
    w.get<p::Joint>(s.links[6])->friction = 0;
}

std::shared_ptr<const e::Snapshot> captured(const e::World& w) {
    std::vector<std::uint8_t> bytes;
    std::string error;
    JAGE_CHECK(e::capture(w, bytes, error));
    std::shared_ptr<const e::Snapshot> snap = e::Snapshot::open(std::move(bytes), error);
    JAGE_CHECK(snap != nullptr && snap->has(p::kSnapshotSection));
    return snap;
}

}  // namespace

// Acceptance: what a game removes or changes after the last step and before the capture leaves the simulation in the restored world's next
// step as in the world that never left, after a detour and in a new world, on 1 and 8 workers.
JAGE_TEST(snapshot, edits_after_the_last_step_take_effect_in_the_restored_world_too) {
    for (const Scene scene : {Scene::Free, Scene::Jointed}) {
        Hashes first{};
        for (const unsigned n : {1u, 8u}) {
            workers(n);
            Hashes h[3];
            for (int way = 0; way < 3; ++way) {
                World s;
                build(s, scene);
                steps(s.w, 30);
                edit(s, scene);
                if (way != 0) {
                    const std::shared_ptr<const e::Snapshot> snap = captured(s.w);
                    World f;
                    if (way == 1) wander(s, scene, 30);
                    std::string error;
                    Collect got;
                    JAGE_CHECK(snap != nullptr && e::restore(way == 1 ? s.w : f.w, *snap, error));
                    JAGE_CHECK(!got.has(kColdTail));
                    if (way == 2) {
                        p::release(s.w);
                        const auto again = captured(f.w);
                        JAGE_CHECK(std::ranges::equal(again->section(p::kSnapshotSection), snap->section(p::kSnapshotSection)));
                        steps(f.w, 30);
                        h[way] = finish(f);
                        continue;
                    }
                }
                steps(s.w, 30);
                h[way] = finish(s);
            }
            if (n == 1) first = h[0];
            std::printf("    %s, %u workers: straight %016llx, after the detour %016llx, in a new world %016llx\n", name(scene), n, static_cast<unsigned long long>(h[0].physics), static_cast<unsigned long long>(h[1].physics),
                        static_cast<unsigned long long>(h[2].physics));
            for (const Hashes& x : h) JAGE_CHECK(x.physics == first.physics && x.world == first.world);
        }
    }
    workers(1);
}

namespace {

constexpr std::uint64_t kRampMesh = 0x7261'6D70'0001;
void bind_ramp() {
    const p::Vec3 points[4] = {{-3, 0, -3}, {3, 0, -3}, {3, 1.2f, 3}, {-3, 1.2f, 3}};
    const std::uint32_t indices[6] = {0, 2, 1, 0, 3, 2};
    p::bind_mesh(kRampMesh, points, indices);
}

// Ground and bodies of every source outside the components: a heightfield and a hull of shape data, a bound mesh, a carved body and one whose collider keeps.
struct Sources {
    e::World w;
    e::Entity ground{}, ramp{}, slab{}, kept{}, wedge{};
};
void build_sources(Sources& s) {
    e::World& w = s.w;
    p::link_physics_components();
    jage::csg::link_csg_components();
    s.ground = w.create<Transform, p::Collider>();
    w.get<p::Collider>(s.ground)->shape = p::ShapeKind::Heightfield;
    p::ShapeData field;
    field.samples = 17;
    field.spacing = 2;
    for (std::uint32_t i = 0; i < 17 * 17; ++i) field.heights.push_back(0.1f * static_cast<float>((i * 7) % 5));
    p::set_shape_data(w, s.ground, std::move(field));
    s.ramp = w.create<Transform, p::Collider>();
    w.get<Transform>(s.ramp)->position = {-8, 0.5f, 0};
    w.get<p::Collider>(s.ramp)->shape = p::ShapeKind::Mesh;
    w.get<p::Collider>(s.ramp)->mesh.id = kRampMesh;
    for (e::Entity* slab : {&s.slab, &s.kept}) {
        *slab = w.create<Transform, jage::csg::CsgBody, p::Collider>();
        w.get<Transform>(*slab)->position = {slab == &s.slab ? 0.0f : 8.0f, 1, 0};
        w.get<jage::csg::CsgBody>(*slab)->source = {jage::csg::CsgShapeKind::Box, {5, 1, 5}, 24, {}};
        w.get<p::Collider>(*slab)->shape = p::ShapeKind::Csg;
    }
    jage::csg::update(w, true);
    w.get<jage::csg::CsgBody>(s.kept)->collider = jage::csg::CsgColliderMode::Keep;
    for (const e::Entity slab : {s.slab, s.kept}) {
        const float x = slab == s.slab ? 0.0f : 8.0f;
        JAGE_CHECK(jage::csg::carve(w, slab, jage::csg::CsgOp::Subtract, {jage::csg::CsgShapeKind::Box, {1.5f, 2, 1.5f}, 24, {}}, jage::csg::Mat4d::translation({static_cast<double>(x), 1, 0})) == 1);
    }
    jage::csg::update(w, true);
    s.wedge = box(w, {1.5f, 3, 1}, {1, 1, 1}, true);
    w.get<p::Collider>(s.wedge)->shape = p::ShapeKind::Convex;
    p::set_shape_data(w, s.wedge, p::ShapeData{{{-0.3f, -0.3f, -0.3f}, {0.4f, -0.3f, -0.3f}, {0, 0.4f, -0.2f}, {0, 0, 0.5f}}, {}, {}, 0, 1});
    for (int i = 0; i < 9; ++i) (void)box(w, {-8.0f + 2.0f * static_cast<float>(i), 2.5f + 0.1f * static_cast<float>(i % 3), 0.2f * static_cast<float>(i % 4)}, {0.5f, 0.5f, 0.5f}, true);
}
Hashes finish(Sources& s) {
    Hashes h;
    h.physics = p::state_hash(s.w);
    h.world = e::world_hash(s.w);
    p::release(s.w);
    jage::csg::release(s.w);
    return h;
}

}  // namespace

// Acceptance: bodies on shape data, a bound mesh and CSG results restore by what these hold: into the world after its sources changed, and
// into a new world whose process bound the mesh anew; both step on as the world that never left, on 1 and 8 workers.
JAGE_TEST(snapshot, shape_data_meshes_and_csg_results_restore_by_their_content) {
    for (const unsigned n : {1u, 8u}) {
        workers(n);
        Hashes h[3];
        for (int way = 0; way < 3; ++way) {
            bind_ramp();
            Sources s;
            build_sources(s);
            steps(s.w, 40);
            if (way != 0) {
                const std::shared_ptr<const e::Snapshot> snap = captured(s.w);
                std::string error;
                // the mesh of another content, then the same content bound anew
                const p::Vec3 flat[3] = {{-3, 0, -3}, {3, 0, -3}, {0, 0, 3}};
                const std::uint32_t one[3] = {0, 2, 1};
                p::bind_mesh(kRampMesh, flat, one);
                if (way == 1) {
                    p::set_shape_data(s.w, s.wedge, p::ShapeData{{{-1, -1, -1}, {1, -1, -1}, {0, 1, -1}, {0, 0, 1}}, {}, {}, 0, 1});
                    p::clear_shape_data(s.w, s.ground);
                    (void)jage::csg::carve(s.w, s.slab, jage::csg::CsgOp::Subtract, {jage::csg::CsgShapeKind::Box, {1, 2, 1}, 24, {}}, jage::csg::Mat4d::translation({2, 1, 2}));
                    jage::csg::reset(s.w, s.kept);
                    jage::csg::update(s.w, true);
                    const Collect quiet;
                    steps(s.w, 20);
                }
                bind_ramp();
                Sources f;
                Collect got;
                JAGE_CHECK(snap != nullptr && e::restore(way == 1 ? s.w : f.w, *snap, error));
                JAGE_CHECK(!got.has(kColdTail) && !got.has("CSG"));
                if (way == 2) {
                    p::release(s.w);
                    jage::csg::release(s.w);
                    for (int i = 0; i < 40; ++i) { jage::csg::update(f.w, true); steps(f.w, 1); }
                    h[way] = finish(f);
                    continue;
                }
            }
            for (int i = 0; i < 40; ++i) { jage::csg::update(s.w, true); steps(s.w, 1); }
            h[way] = finish(s);
        }
        std::printf("    %u workers: straight %016llx, after the detour %016llx, in a new world %016llx\n", n, static_cast<unsigned long long>(h[0].physics), static_cast<unsigned long long>(h[1].physics), static_cast<unsigned long long>(h[2].physics));
        JAGE_CHECK(h[1].physics == h[0].physics && h[1].world == h[0].world && h[2].physics == h[0].physics && h[2].world == h[0].world);
    }
    workers(1);
}

// Acceptance: the history of a body that went and of one that was reshaped before the capture comes back: a rewound ray finds both where and
// as large as they were, in the world after a detour and in a new one.
JAGE_TEST(snapshot, rewound_rays_find_bodies_that_went_or_changed_before_the_capture) {
    workers(1);
    World s;
    build(s, Scene::Free);
    const e::Entity gone = box(s.w, {10, 5, 0}, {1, 1, 1}, false), grown = box(s.w, {14, 5, 0}, {1, 1, 1}, false);
    steps(s.w, 20);
    const std::uint64_t then = p::history_newest(s.w);
    s.w.destroy(gone);
    s.w.get<p::Collider>(grown)->size = {3, 1, 1};
    steps(s.w, 5);
    struct Seen { float distance[2] = {}; std::uint64_t body[2] = {}; };
    const auto look = [&](e::World& w) {
        Seen seen;
        for (int i = 0; i < 2; ++i) {
            p::Hit hit;
            if (p::rewind_raycast(w, then, {i == 0 ? 7.0f : 17.0f, 4.6f, 0}, {i == 0 ? 1.0f : -1.0f, 0, 0}, 10, hit)) { seen.distance[i] = hit.distance; seen.body[i] = hit.body.id(); }
        }
        return seen;
    };
    const Seen before = look(s.w);
    JAGE_CHECK(before.body[0] == gone.id() && before.body[1] == grown.id() && std::fabs(before.distance[0] - 2.5f) < 0.01f && std::fabs(before.distance[1] - 2.5f) < 0.01f);
    const std::shared_ptr<const e::Snapshot> snap = captured(s.w);
    steps(s.w, 60);
    std::string error;
    JAGE_CHECK(snap != nullptr && e::restore(s.w, *snap, error));
    e::World fresh;
    JAGE_CHECK(e::restore(fresh, *snap, error));
    for (e::World* w : {&s.w, &fresh}) {
        const Seen after = look(*w);
        std::printf("    before %.4f and %.4f m, after %.4f and %.4f m\n", static_cast<double>(before.distance[0]), static_cast<double>(before.distance[1]), static_cast<double>(after.distance[0]), static_cast<double>(after.distance[1]));
        JAGE_CHECK(std::memcmp(&after, &before, sizeof after) == 0);
        // a second capture carries them on
        const std::shared_ptr<const e::Snapshot> again = captured(*w);
        const std::span<const std::uint8_t> a = snap->section(p::kSnapshotSection), b = again->section(p::kSnapshotSection);
        JAGE_CHECK(std::equal(a.begin(), a.end(), b.begin(), b.end()));
        p::release(*w);
    }
}

// Every copy of a section with a byte cut off or a bit flipped is refused with the world unchanged, restores physics cold or is taken
// warm; a world that took one steps on finite.
JAGE_TEST(snapshot, a_malformed_physics_section_is_refused_and_leaves_the_world_unchanged) {
    workers(1);
    World s;
    build(s, Scene::Jointed);
    steps(s.w, 30);
    std::string error;
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(e::capture(s.w, bytes, error));
    const std::shared_ptr<const e::Snapshot> good = e::Snapshot::open(std::move(bytes), error);
    JAGE_CHECK(good != nullptr);
    const std::span<const std::uint8_t> world = good->section(e::kWorldSection), phys = good->section(p::kSnapshotSection);
    steps(s.w, 5);
    const std::uint64_t world_before = e::world_hash(s.w), physics_before = p::state_hash(s.w);
    std::uint32_t copies = 0, refused = 0, cold = 0, warm = 0, unfinite = 0;
    const auto attempt = [&](std::vector<std::uint8_t> section) {
        ++copies;
        const std::shared_ptr<const e::Snapshot> bad = sealed(world, section);
        JAGE_CHECK(bad != nullptr);
        std::string why;
        bool taken = false, went_cold = false;
        {
            Collect got;
            taken = e::restore(s.w, *bad, why);
            went_cold = got.has(kColdTail);
        }
        if (!taken) {
            ++refused;
            JAGE_CHECK(why.find("physics section") != std::string::npos);
            JAGE_CHECK(e::world_hash(s.w) == world_before && p::state_hash(s.w) == physics_before);
            return;
        }
        ++(went_cold ? cold : warm);
        {
            Collect quiet;
            steps(s.w, 5);
            if (!finite_transforms(s.w)) ++unfinite;
            JAGE_CHECK(e::restore(s.w, *good, why));
            steps(s.w, 5);
        }
        JAGE_CHECK(e::world_hash(s.w) == world_before && p::state_hash(s.w) == physics_before);
    };
    for (std::size_t cut = 0; cut < phys.size(); cut += 1 + cut / 4) attempt(std::vector<std::uint8_t>(phys.begin(), phys.begin() + static_cast<std::ptrdiff_t>(cut)));
    for (std::size_t at = 0; at < phys.size(); at += 101) {
        std::vector<std::uint8_t> flipped(phys.begin(), phys.end());
        flipped[at] ^= 0x80;
        attempt(std::move(flipped));
    }
    std::printf("    %zu-byte section, %u damaged copies: %u refused, %u cold, %u warm; %u taken worlds not finite after five steps\n", phys.size(), copies, refused, cold, warm, unfinite);
    JAGE_CHECK(refused + cold + warm == copies && refused > 0 && cold > 0);
    JAGE_CHECK(unfinite == 0);
    p::release(s.w);
}

// A physics section of another version restores physics cold and says so; the world section is restored.
JAGE_TEST(snapshot, a_section_of_another_version_restores_cold_and_says_so) {
    workers(1);
    World s;
    build(s, Scene::Jointed);
    steps(s.w, 30);
    std::string error;
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(e::capture(s.w, bytes, error));
    const std::shared_ptr<const e::Snapshot> good = e::Snapshot::open(std::move(bytes), error);
    JAGE_CHECK(good != nullptr);
    const std::span<const std::uint8_t> world = good->section(e::kWorldSection), phys = good->section(p::kSnapshotSection);
    std::vector<e::SnapshotSection> sections;
    sections.push_back(e::SnapshotSection{e::kWorldSection, e::kWorldSectionVersion, std::vector<std::uint8_t>(world.begin(), world.end())});
    sections.push_back(e::SnapshotSection{p::kSnapshotSection, p::kSnapshotSectionVersion + 1, std::vector<std::uint8_t>(phys.begin(), phys.end())});
    const std::shared_ptr<const e::Snapshot> other = e::Snapshot::open(e::build_snapshot(sections), error);
    JAGE_CHECK(other != nullptr);
    steps(s.w, 5);
    {
        Collect got;
        JAGE_CHECK(e::restore(s.w, *other, error));
        JAGE_CHECK(got.has("the snapshot's physics section is of version " + std::to_string(p::kSnapshotSectionVersion + 1) + ", this build reads " + std::to_string(p::kSnapshotSectionVersion) + kColdTail));
    }
    steps(s.w, 5);
    JAGE_CHECK(finite_transforms(s.w));
    p::release(s.w);
}

// Every rule of section "Untrusted input" has a sealed case here, in the order of cases::Damage; the bit-flip loop above attacks them all.
JAGE_TEST(snapshot, a_body_record_jolt_could_not_have_written_is_refused) { expect_range(cases::Damage::StaticActive, cases::Damage::SleepFlag); }

JAGE_TEST(snapshot, a_joint_table_that_contradicts_its_constraints_is_refused) { expect_range(cases::Damage::JointTwice, cases::Damage::JointKindSwapped); }

JAGE_TEST(snapshot, a_constraint_record_that_is_no_record_is_refused) { expect_range(cases::Damage::ConstraintEnabled, cases::Damage::TwistMotorOn); }

JAGE_TEST(snapshot, a_table_that_contradicts_itself_is_refused) { expect_range(cases::Damage::SlotTwice, cases::Damage::HistoryLayer); }

JAGE_TEST(snapshot, a_contact_cache_that_is_no_cache_is_refused) { expect_range(cases::Damage::PairTwice, cases::Damage::ContactsBeyond); }

JAGE_TEST(snapshot, shape_inputs_that_contradict_the_tables_are_refused) { expect_range(cases::Damage::ShapeDataMissing, cases::Damage::RetiredPoseKept); }

JAGE_TEST(snapshot, values_outside_their_ranges_restore_cold) { expect_range(cases::Damage::RotationScaled, cases::Damage::RetiredPoseBeyond); }

// A manifold naming a sub-shape a static block's compound does not have restores cold, and the contact listener finds no record for it.
JAGE_TEST(snapshot, a_contact_naming_a_sub_shape_its_body_does_not_have_restores_cold) {
    expect_range(cases::Damage::SubShapeMissing, cases::Damage::SubShapeMissing);
    e::World w;
    std::string error;
    JAGE_CHECK(cases::build_scene(w, error));
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(e::capture(w, bytes, error));
    const std::shared_ptr<const e::Snapshot> snap = e::Snapshot::open(std::move(bytes), error);
    JAGE_CHECK(snap != nullptr);
    const std::span<const std::uint8_t> phys = snap->section(p::kSnapshotSection);
    p::detail::WalkedSection walked;
    JAGE_CHECK(p::detail::walk_section(phys, &walked, error) == p::detail::SectionVerdict::Sound);
    std::uint32_t found = 0;
    for (const p::detail::WalkedManifold& m : walked.manifolds)
        for (std::size_t side = 0; side < 16; side += 8) {
            std::uint32_t body = 0, sub = 0;
            std::memcpy(&body, phys.data() + m.at + side, 4);
            std::memcpy(&sub, phys.data() + m.at + side + 4, 4);
            if (!p::detail::block_leaf_found(w, body, sub)) continue;
            ++found;
            JAGE_CHECK(!p::detail::block_leaf_found(w, body, 0xFFFF'FFFFu));
        }
    std::printf("    %u contacts with a static block's record found by the listener, none with a sub-shape beyond the block's records\n", found);
    JAGE_CHECK(found > 0);
    p::release(w);
}

JAGE_TEST(snapshot, a_live_joint_of_another_kind_restores_cold) { expect_range(cases::Damage::JointOtherKind, cases::Damage::JointOtherKind); }

// A snapshot written to a file and read back restores into a new world that steps on bit for bit as the world that never left.
JAGE_TEST(snapshot, a_world_read_from_a_file_steps_on_as_the_world_that_never_left) {
    workers(1);
    World straight;
    build(straight, Scene::Jointed);
    steps(straight.w, 30);
    std::string error;
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(e::capture(straight.w, bytes, error));
    const jage::test::TempDir snap_dir("physics-snapshot");
    const std::string file = snap_dir.child("world.jagesnap");
    JAGE_CHECK(jage::platform::write_file(file, bytes));
    std::vector<std::uint8_t> read;
    JAGE_CHECK(jage::platform::read_file(file, read) && read == bytes);
    const std::shared_ptr<const e::Snapshot> snap = e::Snapshot::open(std::move(read), error);
    JAGE_CHECK(snap != nullptr);
    World fresh;
    {
        Collect got;
        JAGE_CHECK(e::restore(fresh.w, *snap, error));
        JAGE_CHECK(!got.has("physics"));
    }
    std::uint32_t same = 0;
    for (int i = 0; i < 120; ++i) {
        steps(straight.w, 1);
        steps(fresh.w, 1);
        if (p::state_hash(straight.w) == p::state_hash(fresh.w) && e::world_hash(straight.w) == e::world_hash(fresh.w)) ++same;
    }
    std::printf("    %u of 120 steps after the file's restore with the straight run's state and world hashes, last %016llx\n", same, static_cast<unsigned long long>(p::state_hash(fresh.w)));
    JAGE_CHECK(same == 120);
    p::release(straight.w);
    p::release(fresh.w);
}

// The pin of Jolt's saved layout: what the walker decodes is what the bodies and joints hold, for every motion, sleep state and joint
// kind; the motors set through the hook are decoded in full and refused.
JAGE_TEST(snapshot, the_walker_reads_jolts_layout_as_jolt_wrote_it) {
    workers(1);
    e::World w;
    p::link_physics_components();
    const e::Entity floor = w.create<Transform, p::Collider>();
    w.get<Transform>(floor)->position = {0, -0.5f, 0};
    w.get<p::Collider>(floor)->size = {40, 1, 40};
    const e::Entity kinematic = box(w, {-4, 2, 0}, {0.5f, 0.5f, 0.5f}, true);
    w.get<p::RigidBody>(kinematic)->motion = p::MotionType::Kinematic;
    const e::Entity awake = box(w, {4, 30, 0}, {0.5f, 0.5f, 0.5f}, true);
    w.get<p::RigidBody>(awake)->linear_velocity = {0.5f, 0, 0.25f};
    w.get<p::RigidBody>(awake)->angular_velocity = {1, 2, 3};
    const e::Entity sleeping = box(w, {0, 0.25f, 4}, {0.5f, 0.5f, 0.5f}, true);
    std::vector<e::Entity> jointed;
    for (std::uint8_t k = 0; k < 6; ++k) {
        const p::Vec3 at{static_cast<float>(k) * 3 - 4.5f, 10, -6};
        const e::Entity b = box(w, at, {0.5f, 0.5f, 0.5f}, false);
        w.add(b, e::type_id<p::Joint>());
        w.get<p::Joint>(b)->kind = static_cast<p::JointKind>(k);
        w.get<p::Joint>(b)->anchor_a = {0, 0.5f, 0};
        if (k > 3) w.get<p::Joint>(b)->anchor_b = {at.x, at.y + 0.75f, at.z};
        jointed.push_back(b);
    }
    steps(w, 90);
    p::detail::JointMotor hinge, swing, slider;
    slider.state = 2;
    slider.velocity[0] = 0.5f;
    slider.angle = 0.375f;
    hinge.state = 1;
    hinge.velocity[0] = 0.75f;
    hinge.angle = 0.25f;
    swing.state = 2;
    swing.second_state = 3;
    swing.velocity[0] = 0.125f;
    swing.velocity[1] = -0.375f;
    swing.velocity[2] = 0.625f;
    swing.rotation[0] = 0.0499792f;
    swing.rotation[3] = 0.9987503f;
    JAGE_CHECK(p::detail::set_joint_motor(w, jointed[2], hinge) && p::detail::set_joint_motor(w, jointed[3], swing) && p::detail::set_joint_motor(w, jointed[4], slider));
    std::string error;
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(e::capture(w, bytes, error));
    const std::shared_ptr<const e::Snapshot> snap = e::Snapshot::open(std::move(bytes), error);
    JAGE_CHECK(snap != nullptr);
    p::detail::WalkedSection walked;
    std::string why;
    JAGE_CHECK(p::detail::walk_section(snap->section(p::kSnapshotSection), &walked, why) == p::detail::SectionVerdict::Malformed);
    JAGE_CHECK(why == "a saved constraint's motor that is not Off");
    JAGE_CHECK(walked.bodies.size() == 4 + jointed.size());
    std::uint32_t checked = 0;
    for (const p::detail::WalkedBody& b : walked.bodies) {
        const e::Entity entity = e::Entity::from_id(b.entity);
        const Transform* t = w.get_read<Transform>(entity);
        const p::BodyStateWorld state = p::body_state_world(w, entity);
        JAGE_CHECK(t != nullptr && state.exists);
        const double position[3] = {state.position.x, state.position.y, state.position.z};
        const float rotation[4] = {t->rotation.x, t->rotation.y, t->rotation.z, t->rotation.w};
        const float linear[3] = {state.linear_velocity.x, state.linear_velocity.y, state.linear_velocity.z}, angular[3] = {state.angular_velocity.x, state.angular_velocity.y, state.angular_velocity.z};
        JAGE_CHECK(std::memcmp(b.position, position, sizeof position) == 0 && std::memcmp(b.rotation, rotation, sizeof rotation) == 0);
        JAGE_CHECK(b.moving == (entity != floor));
        if (b.moving) JAGE_CHECK(std::memcmp(b.linear, linear, sizeof linear) == 0 && std::memcmp(b.angular, angular, sizeof angular) == 0 && b.allow_sleeping <= 1);
        if (entity == floor || entity == sleeping) JAGE_CHECK(b.active == 0);
        if (entity == awake) JAGE_CHECK(b.active == 1 && b.allow_sleeping == 1 && linear[1] < -5 && angular[2] != 0);
        if (entity == sleeping) JAGE_CHECK(state.sleeping && b.allow_sleeping == 1);
        ++checked;
    }
    JAGE_CHECK(checked == walked.bodies.size());
    JAGE_CHECK(walked.constraints.size() == 6);
    std::uint32_t kinds = 0;
    for (const p::detail::WalkedConstraint& c : walked.constraints) {
        kinds |= 1u << c.kind;
        JAGE_CHECK(c.enabled == 1);
        if (c.kind == static_cast<std::uint8_t>(p::JointKind::Hinge)) {
            const float targets[2] = {hinge.velocity[0], hinge.angle};
            JAGE_CHECK(c.motor[0] == 1 && std::memcmp(c.targets, targets, sizeof targets) == 0);
        } else if (c.kind == static_cast<std::uint8_t>(p::JointKind::Slider)) {
            const float targets[2] = {slider.velocity[0], slider.angle};
            JAGE_CHECK(c.motor[0] == 2 && std::memcmp(c.targets, targets, sizeof targets) == 0);
        } else if (c.kind == static_cast<std::uint8_t>(p::JointKind::SwingTwist)) {
            JAGE_CHECK(c.motor[0] == 2 && c.motor[1] == 3 && std::memcmp(c.targets, swing.velocity, sizeof swing.velocity) == 0 && std::memcmp(c.target_rotation, swing.rotation, sizeof swing.rotation) == 0);
        } else {
            JAGE_CHECK(c.motor[0] == 0 && c.motor[1] == 0);
        }
    }
    JAGE_CHECK(kinds == 63);
    // the contact cache as Jolt's writer orders it: the damage scene's pairs, one of them with a manifold on each of two block records
    e::World scene;
    JAGE_CHECK(cases::build_scene(scene, error));
    std::vector<std::uint8_t> scene_bytes;
    JAGE_CHECK(e::capture(scene, scene_bytes, error));
    const std::shared_ptr<const e::Snapshot> scene_snap = e::Snapshot::open(std::move(scene_bytes), error);
    JAGE_CHECK(scene_snap != nullptr);
    p::detail::WalkedSection contacts;
    JAGE_CHECK(p::detail::walk_section(scene_snap->section(p::kSnapshotSection), &contacts, why) == p::detail::SectionVerdict::Sound);
    bool two = false;
    for (std::size_t m = 1; m < contacts.manifolds.size(); ++m) two = two || contacts.manifolds[m].pair == contacts.manifolds[m - 1].pair;
    std::printf("    the damage scene's cache: %zu pairs, %zu manifolds, a pair with two: %s\n", contacts.pairs.size(), contacts.manifolds.size(), two ? "yes" : "no");
    JAGE_CHECK(contacts.pairs.size() >= 3 && two);
    p::release(scene);
    std::printf("    %zu bodies and %zu constraints decoded as the world holds them; records of %zu, %zu, %zu, %zu, %zu and %zu bytes for Fixed, Point, Hinge, SwingTwist, Slider and Distance\n", walked.bodies.size(),
                walked.constraints.size(), p::detail::kConstraintLayouts[0].bytes, p::detail::kConstraintLayouts[1].bytes, p::detail::kConstraintLayouts[2].bytes, p::detail::kConstraintLayouts[3].bytes,
                p::detail::kConstraintLayouts[4].bytes, p::detail::kConstraintLayouts[5].bytes);
    p::release(w);
}

// Acceptance: motors, springs, lengths and breaking joints replay: a detour of 60 steps past a break comes back to the straight run's bits.
JAGE_TEST(snapshot, driven_sprung_and_breaking_joints_step_on_as_the_world_that_never_left) {
    workers(1);
    struct Driven { World s; e::Entity lift, door, bob, hung; };
    const auto make = [](Driven& d) {
        const auto join = [&d](e::Entity b, p::JointKind kind, p::Vec3 at) -> p::Joint& {
            d.s.w.add(b, e::type_id<p::Joint>());
            p::Joint& j = *d.s.w.get<p::Joint>(b);
            j.kind = kind;
            j.anchor_b = at;
            return j;
        };
        d.lift = box(d.s.w, {0, 2, 0}, {1, 0.2f, 1}, false);
        p::Joint& lift = join(d.lift, p::JointKind::Slider, {0, 2, 0});
        lift.rotation_a = lift.rotation_b = {0, 0, 0.70710678f, 0.70710678f};
        lift.motor = p::JointMotorMode::Velocity;
        lift.motor_speed = 0.5f;
        lift.travel_max = 1.5f;
        d.door = box(d.s.w, {4, 2, 0}, {1, 0.2f, 0.2f}, false);
        p::Joint& door = join(d.door, p::JointKind::Hinge, {3.5f, 2, 0});
        door.anchor_a = {-0.5f, 0, 0};
        door.rotation_a = door.rotation_b = {0, 0.70710678f, 0, 0.70710678f};
        door.motor = p::JointMotorMode::Position;
        door.motor_target = 30;
        d.bob = box(d.s.w, {8, 3, 0}, {0.2f, 0.2f, 0.2f}, false);
        p::Joint& bob = join(d.bob, p::JointKind::Distance, {8, 4, 0});
        bob.travel_min = bob.travel_max = 1;
        bob.spring_frequency = 1;
        bob.spring_damping = 0.1f;
        d.hung = box(d.s.w, {12, 3, 0}, {0.2f, 0.2f, 0.2f}, false);
        join(d.hung, p::JointKind::Fixed, {12, 3, 0}).break_force = 200;
    };
    // the hung box is pulled harder every step: about 78 N at first, over 200 N near step 62
    const auto on = [](Driven& d, int from, int to) {
        for (int i = from; i < to; ++i) {
            p::add_force(d.s.w, d.hung, {0, -2.0f * static_cast<float>(i), 0});
            p::step(d.s.w, 1.0f / 60);
        }
    };
    Driven straight, back;
    make(straight);
    make(back);
    on(straight, 0, 40);
    on(back, 0, 40);
    std::vector<std::uint8_t> bytes;
    std::string error;
    JAGE_CHECK(e::capture(back.s.w, bytes, error));
    const std::shared_ptr<const e::Snapshot> snap = e::Snapshot::open(std::move(bytes), error);
    JAGE_CHECK(snap != nullptr);
    const float force = p::joint_state(back.s.w, back.hung).force;
    on(back, 40, 100);
    JAGE_CHECK(back.s.w.get_read<p::Joint>(back.hung)->broken && !p::joint_active(back.s.w, back.hung));
    {
        Collect got;
        JAGE_CHECK(e::restore(back.s.w, *snap, error) && !got.has("physics"));
    }
    JAGE_CHECK(!back.s.w.get_read<p::Joint>(back.hung)->broken && p::joint_active(back.s.w, back.hung) && p::joint_state(back.s.w, back.hung).force == force);
    std::uint32_t same = 0;
    int broke_at[2] = {-1, -1};
    for (int i = 40; i < 160; ++i) {
        on(straight, i, i + 1);
        on(back, i, i + 1);
        if (broke_at[0] < 0 && straight.s.w.get_read<p::Joint>(straight.hung)->broken) broke_at[0] = i;
        if (broke_at[1] < 0 && back.s.w.get_read<p::Joint>(back.hung)->broken) broke_at[1] = i;
        if (p::state_hash(straight.s.w) == p::state_hash(back.s.w) && e::world_hash(straight.s.w) == e::world_hash(back.s.w)) ++same;
    }
    std::printf("    %u of 120 steps equal after the detour, the hung box broke off at step %d and %d\n", same, broke_at[0], broke_at[1]);
    JAGE_CHECK(same == 120 && broke_at[0] > 40 && broke_at[0] == broke_at[1]);
    // a saved direction that is no unit vector is a value, not a shape: the restore starts physics cold
    p::detail::WalkedSection walked;
    std::string why;
    const std::span<const std::uint8_t> section = snap->section(p::kSnapshotSection);
    JAGE_CHECK(p::detail::walk_section(section, &walked, why) == p::detail::SectionVerdict::Sound);
    std::vector<std::uint8_t> damaged(section.begin(), section.end());
    for (const p::detail::WalkedConstraint& c : walked.constraints)
        if (c.kind == static_cast<std::uint8_t>(p::JointKind::Distance)) std::memset(damaged.data() + c.at + 4 + p::detail::kConstraintLayouts[5].direction_at, 0, 3 * sizeof(float));
    JAGE_CHECK(p::detail::walk_section(damaged, nullptr, why) == p::detail::SectionVerdict::ColdValues && why == "a constraint direction that is no unit vector");
    p::release(straight.s.w);
    p::release(back.s.w);
}

// A body held, posed elsewhere through a sync (which wakes it and restarts its sleep test) and restored steps on as one never posed;
// putting the Transform back alone leaves the restarted sleep test and the round trip through the centre of mass behind.
JAGE_TEST(snapshot, a_held_body_steps_on_as_if_it_never_moved) {
    workers(1);
    std::uint64_t hashes[3] = {};
    std::size_t capacity_before = 0, capacity_after = 0;
    for (int way = 0; way < 3; ++way) {
        e::World w;
        p::link_physics_components();
        const e::Entity floor = w.create<Transform, p::Collider>();
        w.get<Transform>(floor)->position = {0, -0.5f, 0};
        w.get<p::Collider>(floor)->size = {40, 1, 40};
        std::vector<e::Entity> boxes;
        for (int i = 0; i < 6; ++i) boxes.push_back(box(w, {static_cast<float>(i) * 1.5f, 0.3f, 0}, {0.6f, 0.6f, 0.6f}, true));
        w.get<p::RigidBody>(boxes[2])->center_of_mass = {0.13f, 0.07f, -0.05f};
        steps(w, 20);
        if (way > 0) {
            p::BodyHold hold;
            hold.reserve(boxes.size());
            if (way == 1) {
                capacity_before = hold.state.capacity() + hold.bodies.capacity() * sizeof(p::HeldBody);
                p::hold_bodies(w, boxes, hold);
                capacity_after = hold.state.capacity() + hold.bodies.capacity() * sizeof(p::HeldBody);
                JAGE_CHECK(hold.bodies.size() == boxes.size());
            }
            std::vector<Transform> was;
            for (const e::Entity b : boxes) {
                was.push_back(*w.get_read<Transform>(b));
                w.get<Transform>(b)->position.x += 3;
            }
            p::sync(w);
            for (std::size_t i = 0; i < boxes.size(); ++i) *w.get<Transform>(boxes[i]) = was[i];
            if (way == 1) p::restore_bodies(w, hold);
            else p::sync(w);
        }
        steps(w, 300);
        hashes[way] = p::state_hash(w);
        p::release(w);
    }
    std::printf("    never posed %016llx, held and restored %016llx, Transform put back %016llx; hold capacity %zu bytes before, %zu after\n", static_cast<unsigned long long>(hashes[0]),
                static_cast<unsigned long long>(hashes[1]), static_cast<unsigned long long>(hashes[2]), capacity_before, capacity_after);
    JAGE_CHECK(hashes[1] == hashes[0]);
    JAGE_CHECK(hashes[2] != hashes[0]);
    JAGE_CHECK(capacity_after == capacity_before);
}

// Costs (manual 35, "Snapshots"): capture, bytes and restore for 100, 1 000 and 10 000 boxes resting on a floor, three rounds each.
JAGE_TEST(snapshot_cost, capture_and_restore_of_resting_boxes) {
    workers(8);
    for (const int n : {100, 1000, 10000}) {
        e::World w;
        p::link_physics_components();
        const int side = static_cast<int>(std::ceil(std::sqrt(static_cast<double>(n))));
        const e::Entity floor = w.create<Transform, p::Collider>();
        w.get<Transform>(floor)->position = {0, -0.5f, 0};
        w.get<p::Collider>(floor)->size = {static_cast<float>(side) * 1.5f + 4, 1, static_cast<float>(side) * 1.5f + 4};
        for (int i = 0; i < n; ++i) (void)box(w, {(static_cast<float>(i % side) - static_cast<float>(side) / 2) * 1.5f, 0.5f, (static_cast<float>(i / side) - static_cast<float>(side) / 2) * 1.5f}, {1, 1, 1}, true);
        steps(w, 10);
        const std::uint64_t at_capture = p::state_hash(w);
        for (int round = 0; round < 3; ++round) {
            std::vector<std::uint8_t> bytes;
            std::string error;
            const std::int64_t t0 = jage::platform::monotonic_ns();
            const std::vector<std::uint8_t> plain = world_only(w);
            const std::int64_t t1 = jage::platform::monotonic_ns();
            JAGE_CHECK(e::capture(w, bytes, error));
            const std::int64_t t2 = jage::platform::monotonic_ns();
            const std::shared_ptr<const e::Snapshot> snap = e::Snapshot::open(std::move(bytes), error);
            const std::shared_ptr<const e::Snapshot> cold = e::Snapshot::open(std::vector<std::uint8_t>(plain), error);
            JAGE_CHECK(snap != nullptr && cold != nullptr);
            steps(w, 2);
            const std::int64_t t3 = jage::platform::monotonic_ns();
            JAGE_CHECK(e::restore(w, *snap, error));
            const std::int64_t t4 = jage::platform::monotonic_ns();
            JAGE_CHECK(p::state_hash(w) == at_capture);
            {
                Collect quiet;
                JAGE_CHECK(e::restore(w, *cold, error));
            }
            const std::int64_t t5 = jage::platform::monotonic_ns();
            JAGE_CHECK(e::restore(w, *snap, error));
            e::World fresh;
            const std::int64_t t6 = jage::platform::monotonic_ns();
            JAGE_CHECK(e::restore(fresh, *snap, error));
            const std::int64_t t7 = jage::platform::monotonic_ns();
            JAGE_CHECK(p::state_hash(fresh) == at_capture);
            p::release(fresh);
            std::string why;
            const std::int64_t t8 = jage::platform::monotonic_ns();
            JAGE_CHECK(p::detail::walk_section(snap->section(p::kSnapshotSection), nullptr, why) == p::detail::SectionVerdict::Sound);
            const std::int64_t t9 = jage::platform::monotonic_ns();
            const std::size_t history = static_cast<std::size_t>(p::history_newest(w) - p::history_oldest(w) + 1) * (12 + static_cast<std::size_t>(n) * 42);
            std::printf("    %5d boxes, round %d: world section %zu bytes in %.0f us; physics section %zu bytes (%.0f per body, %zu of them the pose history of %llu steps) in %.0f us more; "
                        "restore %.0f us in place, %.0f us into a new world; the world section alone (physics cold) %.0f us; one parse of the section %.0f us\n",
                        n, round + 1, plain.size(), static_cast<double>(t1 - t0) / 1e3, snap->section(p::kSnapshotSection).size(),
                        static_cast<double>(snap->section(p::kSnapshotSection).size()) / n, history, static_cast<unsigned long long>(p::history_newest(w) - p::history_oldest(w) + 1),
                        static_cast<double>(t2 - t1 - (t1 - t0)) / 1e3, static_cast<double>(t4 - t3) / 1e3, static_cast<double>(t7 - t6) / 1e3, static_cast<double>(t5 - t4) / 1e3, static_cast<double>(t9 - t8) / 1e3);
        }
        p::release(w);
    }
    workers(1);
}

// The client's reconciliation (manual 27): a corrected walker replays through the Predicted group, whose rays read the bodies as the
// last step left them; the replay steps no body, the walker then agrees with the server, the box it stands on is the server's bit for bit.
JAGE_TEST(prediction, a_replayed_correction_reads_the_bodies_and_steps_none) {
    workers(1);
    std::int64_t now = 0;
    r::LocalHostOptions o;
    o.clients = 1;
    o.profile = "lan";
    o.clock = [&now] { return now; };
    o.setup = [](r::Session& s) { install_walker(s); };
    r::LocalHost host(o);
    run(host, now, 1);
    e::World& sw = host.server().world();
    e::World& cw = host.client(0).world();
    r::ServerReplication& server = *host.server().server();
    r::ClientReplication& client = *host.client(0).client();
    const std::vector<e::Entity> connections = server.connections();
    JAGE_CHECK(connections.size() == 1);
    const e::Entity walker = server.spawn(jage::core::fnv1a64("phys.walker"), sw.get_read<r::NetConnectionId>(connections.front())->value);
    run(host, now, 0.8);
    const e::Entity mine = client.ghost_entity(sw.get_read<r::NetGhost>(walker)->id);
    JAGE_CHECK(cw.alive(mine) && cw.has<r::NetPredicted>(mine));
    const std::uint64_t before = client.stats().corrections, replayed = client.stats().resimulated_ticks;
    sw.get<Transform>(walker)->position.z += 0.2f;
    run(host, now, 0.5);
    const std::uint64_t corrected = client.stats().corrections;
    run(host, now, 2.5);
    const p::BodyState a = p::body_state(sw, resting_box(sw)), b = p::body_state(cw, resting_box(cw));
    const bool same_box = a.exists && b.exists && std::memcmp(&a.position, &b.position, sizeof a.position) == 0 && std::memcmp(&a.rotation, &b.rotation, sizeof a.rotation) == 0 &&
                          std::memcmp(&a.linear_velocity, &b.linear_velocity, sizeof a.linear_velocity) == 0 && a.sleeping == b.sleeping;
    std::printf("    corrections %llu before the push, %llu after it, %llu at the end; %llu ticks replayed; walker stood up to %.3f m on the server, %.3f m on the client; "
                "client physics steps %llu of %llu simulation steps; the box %s\n",
                static_cast<unsigned long long>(before), static_cast<unsigned long long>(corrected), static_cast<unsigned long long>(client.stats().corrections),
                static_cast<unsigned long long>(client.stats().resimulated_ticks - replayed), static_cast<double>(g_walk[0]->top), static_cast<double>(g_walk[1]->top),
                static_cast<unsigned long long>(p::stats(cw).steps), static_cast<unsigned long long>(host.client(0).simulation().stats().steps), same_box ? "the same bits on both" : "differs");
    JAGE_CHECK(corrected > before && client.stats().resimulated_ticks > replayed);
    JAGE_CHECK(client.stats().corrections == corrected);
    JAGE_CHECK(g_walk[0]->top > 1.8f && g_walk[1]->top > 1.8f);
    JAGE_CHECK(p::stats(cw).steps == host.client(0).simulation().stats().steps);
    JAGE_CHECK(same_box && a.sleeping);
    const Transform* st = sw.get_read<Transform>(walker);
    const Transform* ct = cw.get_read<Transform>(mine);
    JAGE_CHECK(st != nullptr && ct != nullptr && std::fabs(ct->position.z - st->position.z) < 0.001f);
    g_walk[0].reset();
    g_walk[1].reset();
}
